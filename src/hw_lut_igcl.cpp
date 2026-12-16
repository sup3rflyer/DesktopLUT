// DesktopLUT - src/hw_lut_igcl.cpp
// Experimental Intel Graphics Control Library (IGCL) hardware scanout 3D LUT sink (runtime-loaded ControlLib.dll).
#include "hw_lut_igcl.h"
#include <cstring>
#include <memory>

namespace dlut_igcl {

namespace {

struct IgclDisplayEntry {
    CtlDisplayOutputHandle handle = nullptr;
    uint32_t lutBlockId = 0;
    uint32_t lutPoints = 0;
    bool has3DLut = false;
};

class IgclHwLutSink final : public IHwLutSink {
public:
    IgclHwLutSink() : useRealDll_(true) {}
    explicit IgclHwLutSink(const IgclRuntimeOps& ops) : useRealDll_(false), ops_(ops) {}

    ~IgclHwLutSink() override { Shutdown(); }

    const char* VendorName() const override { return "Intel IGCL"; }

    HwLutProbeResult Probe() override {
        HwLutProbeResult res;
        res.vendor = VendorName();
        if (!EnsureInitialized(res)) return res;

        entries_.clear();
        uint32_t devCount = 0;
        if (!CtlSucceeded(ops_.enumDevices(api_, &devCount, nullptr)) || devCount == 0u) {
            res.detail = "IGCL initialized (0 Intel adapters enumerated)";
            return res;
        }
        if (devCount > 32u) devCount = 32u;
        std::vector<CtlDeviceAdapterHandle> devs(devCount, nullptr);
        if (!CtlSucceeded(ops_.enumDevices(api_, &devCount, devs.data()))) {
            res.detail = "IGCL ctlEnumerateDevices failed";
            return res;
        }
        if (devCount > devs.size()) devCount = static_cast<uint32_t>(devs.size());

        uint32_t globalIdx = 0;
        for (uint32_t d = 0; d < devCount; d++) {
            uint32_t outCount = 0;
            if (!devs[d] || !CtlSucceeded(ops_.enumOutputs(devs[d], &outCount, nullptr)) || outCount == 0u)
                continue;
            if (outCount > 32u) outCount = 32u;
            std::vector<CtlDisplayOutputHandle> outs(outCount, nullptr);
            if (!CtlSucceeded(ops_.enumOutputs(devs[d], &outCount, outs.data()))) continue;
            if (outCount > outs.size()) outCount = static_cast<uint32_t>(outs.size());

            for (uint32_t o = 0; o < outCount && globalIdx < 64u; o++, globalIdx++) {
                IgclDisplayEntry ent;
                ent.handle = outs[o];

                // Two-phase IGCL capability query: first query NumBlocks, then fetch block configs to find 3D LUT.
                CtlPixTxPipeGetConfig q = {};
                q.Size = sizeof(q);
                q.Version = 0;
                q.QueryType = CTL_PIXTX_CONFIG_QUERY_TYPE_CAPABILITY;
                q.InputPixelFormat.Size = sizeof(q.InputPixelFormat);
                q.InputPixelFormat.ColorPrimaries.Size = sizeof(q.InputPixelFormat.ColorPrimaries);
                q.OutputPixelFormat.Size = sizeof(q.OutputPixelFormat);
                q.OutputPixelFormat.ColorPrimaries.Size = sizeof(q.OutputPixelFormat.ColorPrimaries);

                if (outs[o] && CtlSucceeded(ops_.pixTxGet(outs[o], &q)) && q.NumBlocks > 0u && q.NumBlocks <= 64u) {
                    std::vector<CtlPixTxBlockConfig> blocks(q.NumBlocks);
                    for (auto& b : blocks) {
                        std::memset(&b, 0, sizeof(b));
                        b.Size = sizeof(b);
                        b.Version = 0;
                    }
                    q.pBlockConfigs = blocks.data();
                    if (CtlSucceeded(ops_.pixTxGet(outs[o], &q))) {
                        for (const auto& b : blocks) {
                            if (b.BlockType == CTL_PIXTX_BLOCK_TYPE_3D_LUT) {
                                const uint32_t pts = b.Config.ThreeDLutConfig.NumSamplesPerChannel;
                                if (pts >= 2u && pts <= 65u) {
                                    ent.has3DLut = true;
                                    ent.lutBlockId = b.BlockId;
                                    ent.lutPoints = pts;
                                    break;
                                }
                            }
                        }
                    }
                }

                HwLutDisplayTarget t;
                t.displayIndex = globalIdx;
                t.vendorUniqueId = ent.lutBlockId;
                t.hwLutPoints = ent.lutPoints ? ent.lutPoints : 17u;
                t.supports3DLut = ent.has3DLut;
                t.name = "Intel Display Output #" + std::to_string(globalIdx);
                if (t.supports3DLut) res.available = true;
                entries_.push_back(ent);
                res.displays.push_back(std::move(t));
            }
        }

        res.detail = res.available
            ? ("IGCL ready (" + std::to_string(res.displays.size()) + " output(s))")
            : ("IGCL initialized (" + std::to_string(res.displays.size()) + " output(s), none advertise 3D LUT block)");
        return res;
    }

    bool Apply3DLut(uint32_t displayIndex, const std::vector<float>& rgbaLut, int srcSize,
                    bool /*isHdr*/, std::string& outError) override {
        if (entries_.empty()) {
            const auto pr = Probe();
            if (!pr.initialized) { outError = pr.detail; return false; }
        }
        if (displayIndex >= entries_.size()) {
            outError = "IGCL: display index out of range";
            return false;
        }
        const IgclDisplayEntry& ent = entries_[displayIndex];
        if (!ent.has3DLut || !ent.handle || ent.lutPoints < 2u || ent.lutPoints > 65u) {
            outError = "IGCL: display does not advertise a 3D LUT hardware block";
            return false;
        }

        // Intel IGCL ctl_pixtx_3dlut_config_t specifies R outer, G middle, B inner -> blueFastest = true!
        std::vector<float> resampledRgb;
        if (!Resample3DLutTetrahedral(rgbaLut, srcSize, (int)ent.lutPoints, /*blueFastest=*/true, resampledRgb)) {
            outError = "IGCL: invalid source 3D LUT data or dimensions";
            return false;
        }

        const size_t nEntries = (size_t)ent.lutPoints * (size_t)ent.lutPoints * (size_t)ent.lutPoints;
        std::vector<CtlPixTx3DLutSample> samples(nEntries);
        for (size_t i = 0; i < nEntries; i++) {
            samples[i].Red   = (double)resampledRgb[i * 3u + 0u];
            samples[i].Green = (double)resampledRgb[i * 3u + 1u];
            samples[i].Blue  = (double)resampledRgb[i * 3u + 2u];
        }

        CtlPixTxBlockConfig blk = {};
        blk.Size = sizeof(blk);
        blk.Version = 0;
        blk.BlockId = ent.lutBlockId;
        blk.BlockType = CTL_PIXTX_BLOCK_TYPE_3D_LUT;
        blk.Config.ThreeDLutConfig.Size = sizeof(blk.Config.ThreeDLutConfig);
        blk.Config.ThreeDLutConfig.Version = 0;
        blk.Config.ThreeDLutConfig.NumSamplesPerChannel = ent.lutPoints;
        blk.Config.ThreeDLutConfig.pSampleValues = samples.data();

        CtlPixTxPipeSetConfig setCfg = {};
        setCfg.Size = sizeof(setCfg);
        setCfg.Version = 0;
        setCfg.OperationType = CTL_PIXTX_CONFIG_OPERATION_TYPE_SET_CUSTOM;
        setCfg.Flags = 0u;   // never persist across reboot/power event during experimental testing
        setCfg.NumBlocks = 1u;
        setCfg.pBlockConfigs = &blk;

        const CtlResult cr = ops_.pixTxSet(ent.handle, &setCfg);
        if (!CtlSucceeded(cr)) {
            if (cr == CTL_RESULT_ERROR_3DLUT_NOT_SUPPORTED_IN_HDR) {
                outError = "IGCL: hardware 3D LUT is not supported while HDR is active on this display output (0x48000010)";
            } else {
                outError = "IGCL: ctlPixelTransformationSetConfig failed (0x" + ToHex32((uint32_t)cr) + ")";
            }
            return false;
        }
        MarkHwLutSinkApplied();
        return true;
    }

    bool ResetToNeutral(uint32_t displayIndex, std::string& outError) override {
        if (entries_.empty()) {
            const auto pr = Probe();
            if (!pr.initialized) { outError = pr.detail; return false; }
        }
        if (displayIndex >= entries_.size() || !entries_[displayIndex].handle) {
            outError = "IGCL: display index out of range";
            return false;
        }
        const IgclDisplayEntry& ent = entries_[displayIndex];
        if (!ent.has3DLut) {
            // Never pass NumBlocks=0 RESTORE_DEFAULT: igcl_api.h defines that as resetting the ENTIRE display
            // pixel pipeline (1D LUT + matrix + 3D LUT), which could wipe unrelated color transforms.
            outError = "IGCL: display does not expose a 3D LUT block; refusing whole-pipeline restore";
            return false;
        }
        CtlPixTxBlockConfig blk = {};
        blk.Size = sizeof(blk);
        blk.Version = 0;
        blk.BlockId = ent.lutBlockId;
        blk.BlockType = CTL_PIXTX_BLOCK_TYPE_3D_LUT;
        blk.Config.ThreeDLutConfig.Size = sizeof(blk.Config.ThreeDLutConfig);
        blk.Config.ThreeDLutConfig.Version = 0;

        CtlPixTxPipeSetConfig setCfg = {};
        setCfg.Size = sizeof(setCfg);
        setCfg.Version = 0;
        setCfg.OperationType = CTL_PIXTX_CONFIG_OPERATION_TYPE_RESTORE_DEFAULT;
        setCfg.Flags = 0u;
        setCfg.NumBlocks = 1u;
        setCfg.pBlockConfigs = &blk;

        const CtlResult cr = ops_.pixTxSet(ent.handle, &setCfg);
        if (!CtlSucceeded(cr)) {
            outError = "IGCL: restore default failed (0x" + ToHex32((uint32_t)cr) + ")";
            return false;
        }
        return true;
    }

    bool ResetAll(std::string& outError) override {
        const HwLutProbeResult pr = Probe();
        if (!pr.initialized) { outError = pr.detail; return false; }
        bool allOk = true;
        for (const auto& d : pr.displays) {
            if (!d.supports3DLut) continue;
            std::string e;
            if (!ResetToNeutral(d.displayIndex, e)) {
                allOk = false;
                if (!outError.empty()) outError += "; ";
                outError += e;
            }
        }
        return allOk;
    }

private:
    static std::string ToHex32(uint32_t v) {
        char buf[16];
        snprintf(buf, sizeof(buf), "%08X", v);
        return std::string(buf);
    }

    bool EnsureInitialized(HwLutProbeResult& res) {
        if (initialized_) {
            res.dllLoaded = true;
            res.initialized = true;
            res.version = versionStr_;
            return true;
        }
        if (useRealDll_) {
            if (!dll_) {
                dll_ = LoadLibraryExW(L"ControlLib.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
                if (!dll_) {
                    res.detail = "ControlLib.dll not present in System32 (no Intel IGCL runtime)";
                    return false;
                }
            }
            ops_.init        = reinterpret_cast<PFN_ctlInit>(GetProcAddress(dll_, "ctlInit"));
            ops_.close       = reinterpret_cast<PFN_ctlClose>(GetProcAddress(dll_, "ctlClose"));
            ops_.enumDevices = reinterpret_cast<PFN_ctlEnumerateDevices>(GetProcAddress(dll_, "ctlEnumerateDevices"));
            ops_.enumOutputs = reinterpret_cast<PFN_ctlEnumerateDisplayOutputs>(GetProcAddress(dll_, "ctlEnumerateDisplayOutputs"));
            ops_.pixTxGet    = reinterpret_cast<PFN_ctlPixelTransformationGetConfig>(GetProcAddress(dll_, "ctlPixelTransformationGetConfig"));
            ops_.pixTxSet    = reinterpret_cast<PFN_ctlPixelTransformationSetConfig>(GetProcAddress(dll_, "ctlPixelTransformationSetConfig"));
        }
        res.dllLoaded = true;
        if (!ops_.init || !ops_.close || !ops_.enumDevices || !ops_.enumOutputs || !ops_.pixTxGet || !ops_.pixTxSet) {
            res.detail = "IGCL exports missing from ControlLib.dll";
            return false;
        }

        CtlInitArgs args = {};
        args.Size = sizeof(args);
        args.Version = 0;
        args.AppVersion = kCtlImplVersion;
        args.flags = 0u;
        const CtlResult cr = ops_.init(&args, &api_);
        if (!CtlSucceeded(cr) || !api_) {
            res.detail = "IGCL ctlInit failed (0x" + ToHex32((uint32_t)cr) + ")";
            api_ = nullptr;
            return false;
        }
        const uint32_t supMaj = (args.SupportedVersion >> 16) & 0xFFFFu;
        const uint32_t supMin = args.SupportedVersion & 0xFFFFu;
        versionStr_ = std::to_string(supMaj) + "." + std::to_string(supMin);
        res.version = versionStr_;
        if (args.SupportedVersion == 0u || supMaj != 1u) {
            ops_.close(api_);
            api_ = nullptr;
            res.detail = "Unsupported IGCL version " + versionStr_ + " (expected 1.x)";
            return false;
        }
        initialized_ = true;
        res.initialized = true;
        return true;
    }

    void Shutdown() {
        entries_.clear();
        if (initialized_ && api_) {
            if (ops_.close) ops_.close(api_);
            api_ = nullptr;
            initialized_ = false;
        }
        if (dll_) {
            FreeLibrary(dll_);
            dll_ = nullptr;
        }
    }

    bool useRealDll_ = true;
    HMODULE dll_ = nullptr;
    IgclRuntimeOps ops_{};
    CtlApiHandle api_ = nullptr;
    bool initialized_ = false;
    std::string versionStr_;
    std::vector<IgclDisplayEntry> entries_;
};

}  // namespace

std::unique_ptr<IHwLutSink> CreateIgclHwLutSinkWithOps(const IgclRuntimeOps& ops) {
    return std::make_unique<IgclHwLutSink>(ops);
}

}  // namespace dlut_igcl

std::unique_ptr<IHwLutSink> CreateIgclHwLutSink() {
    return std::make_unique<dlut_igcl::IgclHwLutSink>();
}
