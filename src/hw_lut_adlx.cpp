// DesktopLUT - src/hw_lut_adlx.cpp
// Experimental AMD ADLX hardware scanout 3D LUT sink (runtime-loaded amdadlx64.dll).
#include "hw_lut_adlx.h"
#include <cmath>
#include <cstddef>
#include <cstring>
#include <memory>
#include <mutex>

namespace dlut_adlx {

namespace {

std::mutex g_adlxLifecycleMutex;

// Process-global ADLX session bookkeeping (under g_adlxLifecycleMutex).
// ADLXInitialize / ADLXTerminate act on ONE session per process (per runtime), not per caller: every sink that
// initializes gets the same IADLXSystem, and ADLXTerminate ends it for all of them. A per-sink "I called
// ADLXInitialize first, so I terminate" flag is therefore wrong as soon as two sinks overlap: the temporary sink
// ResetAllActiveHwLutSinks makes could be the one that initialized, and its destructor then terminated the session
// under a longer-lived sink that had joined it (ADLX_ALREADY_INITIALIZED) — that sink's IADLXSystem dangled.
// So the session is counted: every sink still calls ADLXInitialize (the first gets ADLX_OK, the others
// ADLX_ALREADY_INITIALIZED and the same IADLXSystem), each one that succeeds is a holder, and only the LAST holder to
// leave terminates — and only when a call counted here is what initialized the session (some holder got ADLX_OK).
// A session something else in the process had already initialized (every holder saw ADLX_ALREADY_INITIALIZED) is
// never terminated here.
// Keyed by the runtime's entry points: the real amdadlx64.dll (every sink resolves the same exports while it is
// loaded, and it stays loaded while a holder lives), or a test's synthetic ops (sinks on the same mock functions
// share one count, as sinks on the real runtime do).
// A plain array (no destructor): a sink torn down during static destruction still finds it.
struct AdlxSession {
    PFN_ADLXInitialize initialize = nullptr;
    PFN_ADLXTerminate terminate = nullptr;
    unsigned holders = 0;          // 0 = free slot
    bool weInitialized = false;    // a counted call returned ADLX_OK: ours to terminate
};
constexpr size_t kMaxAdlxSessions = 8;   // distinct runtimes alive at once: 1 in the app, a few mocks in tests
AdlxSession g_adlxSessions[kMaxAdlxSessions];

// The live session of this runtime, or nullptr.
AdlxSession* FindAdlxSessionLocked(PFN_ADLXInitialize initialize, PFN_ADLXTerminate terminate) {
    for (AdlxSession& s : g_adlxSessions)
        if (s.holders > 0 && s.initialize == initialize && s.terminate == terminate) return &s;
    return nullptr;
}

AdlxSession* FreeAdlxSessionSlotLocked() {
    for (AdlxSession& s : g_adlxSessions)
        if (s.holders == 0) return &s;
    return nullptr;
}

class AdlxHwLutSink final : public IHwLutSink {
public:
    AdlxHwLutSink() : useRealDll_(true) {}
    explicit AdlxHwLutSink(const AdlxRuntimeOps& ops) : useRealDll_(false), ops_(ops) {}

    ~AdlxHwLutSink() override { Shutdown(); }

    const char* VendorName() const override { return "AMD ADLX"; }

    HwLutProbeResult Probe() override {
        HwLutProbeResult res;
        res.vendor = VendorName();
        if (!EnsureInitialized(res)) return res;

        IAdlxDisplayServices* dispSvc = nullptr;
        if (!sys_ || !sys_->pVtbl || !sys_->pVtbl->GetDisplaysServices ||
            !AdlxSucceeded(sys_->pVtbl->GetDisplaysServices(sys_, &dispSvc)) || !dispSvc) {
            res.detail = "IADLXSystem::GetDisplaysServices failed";
            return res;
        }
        struct ReleaseSvc { IAdlxDisplayServices* p; ~ReleaseSvc() { if (p && p->pVtbl && p->pVtbl->Release) p->pVtbl->Release(p); } } rs{ dispSvc };

        IAdlxDisplayList* list = nullptr;
        if (!dispSvc->pVtbl || !dispSvc->pVtbl->GetDisplays ||
            !AdlxSucceeded(dispSvc->pVtbl->GetDisplays(dispSvc, &list)) || !list) {
            res.detail = "IADLXDisplayServices::GetDisplays failed";
            return res;
        }
        struct ReleaseList { IAdlxDisplayList* p; ~ReleaseList() { if (p && p->pVtbl && p->pVtbl->Release) p->pVtbl->Release(p); } } rl{ list };

        const uint32_t begin = (list->pVtbl && list->pVtbl->Begin) ? list->pVtbl->Begin(list) : 0u;
        const uint32_t end   = (list->pVtbl && list->pVtbl->End)   ? list->pVtbl->End(list)   : 0u;
        uint32_t idx = 0;
        for (uint32_t it = begin; it < end && idx < 64u; it++, idx++) {
            IAdlxDisplay* disp = nullptr;
            if (!list->pVtbl->At_DisplayList || !AdlxSucceeded(list->pVtbl->At_DisplayList(list, it, &disp)) || !disp)
                continue;
            struct ReleaseDisp { IAdlxDisplay* p; ~ReleaseDisp() { if (p && p->pVtbl && p->pVtbl->Release) p->pVtbl->Release(p); } } rd{ disp };

            HwLutDisplayTarget t;
            t.displayIndex = idx;
            t.hwLutPoints = (uint32_t)kMaxUser3DLutPoints;
            if (disp->pVtbl && disp->pVtbl->Name) {
                const char* nm = nullptr;
                if (AdlxSucceeded(disp->pVtbl->Name(disp, &nm)) && nm) t.name = nm;
            }
            if (disp->pVtbl && disp->pVtbl->UniqueId) {
                size_t uid = 0;
                if (AdlxSucceeded(disp->pVtbl->UniqueId(disp, &uid))) t.vendorUniqueId = (uint64_t)uid;
            }
            IAdlxDisplay3DLut* lutIf = nullptr;
            if (dispSvc->pVtbl->Get3DLUT && AdlxSucceeded(dispSvc->pVtbl->Get3DLUT(dispSvc, disp, &lutIf)) && lutIf) {
                uint8_t supported = 0;
                if (lutIf->pVtbl && lutIf->pVtbl->IsSupportedUser3DLUT &&
                    AdlxSucceeded(lutIf->pVtbl->IsSupportedUser3DLUT(lutIf, &supported))) {
                    t.supports3DLut = (supported != 0);
                }
                if (lutIf->pVtbl && lutIf->pVtbl->Release) lutIf->pVtbl->Release(lutIf);
            }
            if (t.supports3DLut) res.available = true;
            res.displays.push_back(std::move(t));
        }

        res.detail = res.available
            ? ("ADLX ready (" + std::to_string(res.displays.size()) + " display(s))")
            : ("ADLX initialized (" + std::to_string(res.displays.size()) + " display(s), none advertise User 3D LUT)");
        return res;
    }

    bool Apply3DLut(uint32_t displayIndex, const std::vector<float>& rgbaLut, int srcSize,
                    bool isHdr, std::string& outError) override {
        HwLutProbeResult pr;
        if (!EnsureInitialized(pr)) { outError = pr.detail; return false; }

        std::vector<float> resampledRgb;
        if (!Resample3DLutTetrahedral(rgbaLut, srcSize, kMaxUser3DLutPoints, /*blueFastest=*/false, resampledRgb)) {
            outError = "ADLX: invalid source 3D LUT data or dimensions";
            return false;
        }

        IAdlxDisplay3DLut* lutIf = AcquireDisplay3DLut(displayIndex, outError);
        if (!lutIf) return false;
        struct ReleaseLut { IAdlxDisplay3DLut* p; ~ReleaseLut() { if (p && p->pVtbl && p->pVtbl->Release) p->pVtbl->Release(p); } } rl{ lutIf };

        uint8_t supported = 0;
        if (!lutIf->pVtbl || !lutIf->pVtbl->IsSupportedUser3DLUT ||
            !AdlxSucceeded(lutIf->pVtbl->IsSupportedUser3DLUT(lutIf, &supported)) || !supported) {
            outError = "ADLX: display does not support User 3D LUT";
            return false;
        }

        if (!lutIf->pVtbl->GetUser3DLUTIndex) {
            outError = "ADLX: GetUser3DLUTIndex slot unavailable (refusing unverified table layout)";
            return false;
        }

        auto data = std::make_unique<Adlx3DLutData>();
        std::memset(data.get(), 0, sizeof(Adlx3DLutData));
        bool seen[kMaxUser3DLutEntries] = {};

        for (int b = 0; b < kMaxUser3DLutPoints; b++) {
            for (int g = 0; g < kMaxUser3DLutPoints; g++) {
                for (int r = 0; r < kMaxUser3DLutPoints; r++) {
                    const size_t srcIdx = (((size_t)b * kMaxUser3DLutPoints + (size_t)g) * kMaxUser3DLutPoints + (size_t)r) * 3u;
                    const AdlxUint16Rgb coord = { (uint16_t)r, (uint16_t)g, (uint16_t)b };
                    int32_t hwIdx = -1;
                    const AdlxResult irIdx = lutIf->pVtbl->GetUser3DLUTIndex(lutIf, kMaxUser3DLutPoints, &coord, &hwIdx);
                    if (!AdlxSucceeded(irIdx) || hwIdx < 0 || hwIdx >= kMaxUser3DLutEntries) {
                        outError = "ADLX: GetUser3DLUTIndex failed or returned out-of-range index";
                        return false;
                    }
                    if (seen[hwIdx]) {
                        outError = "ADLX: GetUser3DLUTIndex returned duplicate index (non-bijective layout)";
                        return false;
                    }
                    seen[hwIdx] = true;
                    auto toU16 = [](float v) -> uint16_t {
                        if (!(v > 0.0f)) return 0u;
                        if (v >= 1.0f) return 65535u;
                        return static_cast<uint16_t>(std::lround(v * 65535.0));
                    };
                    data->data[hwIdx].red   = toU16(resampledRgb[srcIdx + 0u]);
                    data->data[hwIdx].green = toU16(resampledRgb[srcIdx + 1u]);
                    data->data[hwIdx].blue  = toU16(resampledRgb[srcIdx + 2u]);
                }
            }
        }

        const AdlxResult ar = isHdr
            ? (lutIf->pVtbl->SetHDRUser3DLUT
                ? lutIf->pVtbl->SetHDRUser3DLUT(lutIf, TF_PQ, CS_BT2020, kMaxUser3DLutPoints, data.get())
                : ADLX_NOT_SUPPORTED)
            : (lutIf->pVtbl->SetSDRUser3DLUT
                ? lutIf->pVtbl->SetSDRUser3DLUT(lutIf, TF_SRGB, CS_SRGB, kMaxUser3DLutPoints, data.get())
                : ADLX_NOT_SUPPORTED);

        if (!AdlxSucceeded(ar)) {
            outError = "ADLX: SetUser3DLUT failed (ADLX_RESULT=" + std::to_string((int)ar) + ")";
            return false;
        }
        MarkHwLutSinkApplied();
        return true;
    }

    bool ResetToNeutral(uint32_t displayIndex, std::string& outError) override {
        HwLutProbeResult pr;
        if (!EnsureInitialized(pr)) { outError = pr.detail; return false; }

        IAdlxDisplay3DLut* lutIf = AcquireDisplay3DLut(displayIndex, outError);
        if (!lutIf) return false;
        struct ReleaseLut { IAdlxDisplay3DLut* p; ~ReleaseLut() { if (p && p->pVtbl && p->pVtbl->Release) p->pVtbl->Release(p); } } rl{ lutIf };

        if (!lutIf->pVtbl || !lutIf->pVtbl->ClearUser3DLUT) {
            outError = "ADLX: ClearUser3DLUT slot unavailable";
            return false;
        }
        const AdlxResult ar = lutIf->pVtbl->ClearUser3DLUT(lutIf);
        if (!AdlxSucceeded(ar)) {
            outError = "ADLX: ClearUser3DLUT failed (ADLX_RESULT=" + std::to_string((int)ar) + ")";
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
    bool EnsureInitialized(HwLutProbeResult& res) {
        std::lock_guard<std::mutex> lk(g_adlxLifecycleMutex);
        if (initialized_) {
            res.dllLoaded = true;
            res.initialized = true;
            res.version = versionStr_;
            return true;
        }
        if (useRealDll_) {
            if (!dll_) {
                dll_ = LoadLibraryExW(L"amdadlx64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
                if (!dll_) {
                    res.detail = "amdadlx64.dll not present in System32 (no AMD ADLX runtime)";
                    return false;
                }
            }
            ops_.queryFullVersion = reinterpret_cast<PFN_ADLXQueryFullVersion>(GetProcAddress(dll_, "ADLXQueryFullVersion"));
            ops_.queryVersion     = reinterpret_cast<PFN_ADLXQueryVersion>(GetProcAddress(dll_, "ADLXQueryVersion"));
            ops_.initialize       = reinterpret_cast<PFN_ADLXInitialize>(GetProcAddress(dll_, "ADLXInitialize"));
            ops_.terminate        = reinterpret_cast<PFN_ADLXTerminate>(GetProcAddress(dll_, "ADLXTerminate"));
        }
        res.dllLoaded = true;
        if (!ops_.queryFullVersion || !ops_.initialize || !ops_.terminate) {
            res.detail = "ADLX exports missing from amdadlx64.dll";
            return false;
        }

        uint64_t fullVer = 0;
        if (!AdlxSucceeded(ops_.queryFullVersion(&fullVer))) {
            res.detail = "ADLXQueryFullVersion failed";
            return false;
        }
        const uint32_t major = static_cast<uint32_t>((fullVer >> 48) & 0xFFFFu);
        const uint32_t minor = static_cast<uint32_t>((fullVer >> 32) & 0xFFFFu);
        if (major != 1u) {
            // Fail closed on any future major ABI change so we never invoke mismatched vtable slots.
            res.detail = "Unsupported ADLX ABI major version " + std::to_string(major) + " (expected 1)";
            return false;
        }
        if (ops_.queryVersion) {
            const char* vs = nullptr;
            if (AdlxSucceeded(ops_.queryVersion(&vs)) && vs) versionStr_ = vs;
        }
        if (versionStr_.empty()) versionStr_ = std::to_string(major) + "." + std::to_string(minor);
        res.version = versionStr_;

        // Become a holder of the process's ADLX session (see g_adlxSessions): the slot is found BEFORE the call, so a
        // session is never initialized that could not be counted.
        AdlxSession* session = FindAdlxSessionLocked(ops_.initialize, ops_.terminate);
        const bool joining = (session != nullptr);
        if (!session) session = FreeAdlxSessionSlotLocked();
        if (!session) {
            res.detail = "ADLX: too many runtimes in use (session table full)";
            return false;
        }
        IAdlxSystem* sys = nullptr;
        const AdlxResult ir = ops_.initialize(fullVer, &sys);
        if (!AdlxSucceeded(ir) || !sys) {
            res.detail = "ADLXInitialize failed (ADLX_RESULT=" + std::to_string((int)ir) + ")";
            sys_ = nullptr;
            return false;
        }
        if (!joining) {
            session->initialize = ops_.initialize;
            session->terminate = ops_.terminate;
            session->weInitialized = false;
        }
        session->holders++;
        // Ours to terminate only if a counted call initialized it: ADLX_ALREADY_INITIALIZED on every holder means
        // something else in the process owns the session (never tear that down).
        if (ir == ADLX_OK) session->weInitialized = true;
        sys_ = sys;
        holdsSession_ = true;
        initialized_ = true;
        res.initialized = true;
        return true;
    }

    IAdlxDisplay3DLut* AcquireDisplay3DLut(uint32_t displayIndex, std::string& outError) {
        IAdlxDisplayServices* dispSvc = nullptr;
        if (!sys_ || !sys_->pVtbl || !sys_->pVtbl->GetDisplaysServices ||
            !AdlxSucceeded(sys_->pVtbl->GetDisplaysServices(sys_, &dispSvc)) || !dispSvc) {
            outError = "ADLX: GetDisplaysServices failed";
            return nullptr;
        }
        struct ReleaseSvc { IAdlxDisplayServices* p; ~ReleaseSvc() { if (p && p->pVtbl && p->pVtbl->Release) p->pVtbl->Release(p); } } rs{ dispSvc };

        IAdlxDisplayList* list = nullptr;
        if (!dispSvc->pVtbl || !dispSvc->pVtbl->GetDisplays ||
            !AdlxSucceeded(dispSvc->pVtbl->GetDisplays(dispSvc, &list)) || !list) {
            outError = "ADLX: GetDisplays failed";
            return nullptr;
        }
        struct ReleaseList { IAdlxDisplayList* p; ~ReleaseList() { if (p && p->pVtbl && p->pVtbl->Release) p->pVtbl->Release(p); } } rl{ list };

        const uint32_t begin = (list->pVtbl && list->pVtbl->Begin) ? list->pVtbl->Begin(list) : 0u;
        const uint32_t end   = (list->pVtbl && list->pVtbl->End)   ? list->pVtbl->End(list)   : 0u;
        const uint32_t pos = begin + displayIndex;
        if (pos < begin || pos >= end) {
            outError = "ADLX: display index out of range";
            return nullptr;
        }

        IAdlxDisplay* disp = nullptr;
        if (!list->pVtbl->At_DisplayList || !AdlxSucceeded(list->pVtbl->At_DisplayList(list, pos, &disp)) || !disp) {
            outError = "ADLX: At_DisplayList failed";
            return nullptr;
        }
        struct ReleaseDisp { IAdlxDisplay* p; ~ReleaseDisp() { if (p && p->pVtbl && p->pVtbl->Release) p->pVtbl->Release(p); } } rd{ disp };

        IAdlxDisplay3DLut* lutIf = nullptr;
        if (!dispSvc->pVtbl->Get3DLUT || !AdlxSucceeded(dispSvc->pVtbl->Get3DLUT(dispSvc, disp, &lutIf)) || !lutIf) {
            outError = "ADLX: Get3DLUT failed";
            return nullptr;
        }
        return lutIf;
    }

    void Shutdown() {
        std::lock_guard<std::mutex> lk(g_adlxLifecycleMutex);
        if (initialized_) {
            sys_ = nullptr;
            if (holdsSession_) {
                // Leave the session; the last holder out ends it (while the runtime is still loaded: before the
                // FreeLibrary below, which for the last holder is also the last reference to amdadlx64.dll).
                if (AdlxSession* s = FindAdlxSessionLocked(ops_.initialize, ops_.terminate)) {
                    if (--s->holders == 0) {
                        const bool ours = s->weInitialized;
                        const PFN_ADLXTerminate endSession = s->terminate;
                        *s = AdlxSession{};
                        if (ours && endSession) endSession();
                    }
                }
            }
            holdsSession_ = false;
            initialized_ = false;
        }
        if (dll_) {
            FreeLibrary(dll_);
            dll_ = nullptr;
        }
    }

    bool useRealDll_ = true;
    HMODULE dll_ = nullptr;
    AdlxRuntimeOps ops_{};
    IAdlxSystem* sys_ = nullptr;
    bool initialized_ = false;
    bool holdsSession_ = false;   // counted in g_adlxSessions (released in Shutdown)
    std::string versionStr_;
};

}  // namespace

std::unique_ptr<IHwLutSink> CreateAdlxHwLutSinkWithOps(const AdlxRuntimeOps& ops) {
    return std::make_unique<AdlxHwLutSink>(ops);
}

}  // namespace dlut_adlx

std::unique_ptr<IHwLutSink> CreateAdlxHwLutSink() {
    return std::make_unique<dlut_adlx::AdlxHwLutSink>();
}
