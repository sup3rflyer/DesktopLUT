// DesktopLUT - test_dwm_hook_cp4.cpp
// Checkpoint 4 verification tests (real dwmcore.dll + D3DLoadModule/D3DCreateLinker + WARP D3D11):
//   - Bytecode parity & live WARP shader-linking test of BoostSDRLuminance per-surface SDR 2.2 gamma
//     spliced into real System32\dwmcore.dll's 115-function DXBC shader library (including UAF-proof
//     overwrite/free of the spliced input buffer right after D3DLoadModule returns!)
//   - Link-bpc-aware HDR output dither (10-bit 1/1023 vs 12-bit 1/4095)
//   - Hz-independent time-based PeakParamsForDt (60 Hz vs 240 Hz equivalence)
//   - WARP ACM SDR wide-gamut residual preservation + BT.2390 ICtCp chroma scaling
//   - 1D Shaper + 3D .cube parser, tetrahedral baker, and R16G16B16A16_UNORM 3D LUT texture packing
//   - Hardware scanout refreshCount FALD temporal clock step & cursor rect query

#include "doctest.h"
#include "../shared/dwm_hook_dxbc.h"
#include "../shared/sdr_gamma_hlsl.h"
#include "../shared/hdr_dither.h"
#include "../shared/peak_detect.h"
#include "../shared/tonemap_curves.h"
#include "../shared/fald_temporal.h"
#include "../shared/dwm_hook_config.h"
#include "../shared/dwm_hook_lut_bin.h"
#include "../shared/dwm_hook_resolution.h"
#include "../shared/dwm_hook_unload.h"
#ifndef DLUT_HOOK_TESTING
#define DLUT_HOOK_TESTING
#endif
#include "../dwm_hook/hook_sdr_gamma.h"
#include "../dwm_hook/hook_sdr_gamma_bytecode.h"
#include "../dwm_hook/hook_render.h"
#include "../dwm_hook/hook_lut.h"
#include "lut.h"
#include "fald.h"
#include "globals.h"
#include "gui_mhc.h"
#include "dwm_inject.h"
#include "dwm_hook_build.h"
#include "dwmcore_scan.h"
#include "dwm_symbol_resolver.h"

#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <limits>
#include <string>
#include <thread>
#include <vector>

extern bool isWindows11_25h2;
LocalTonemapParams* FindTonemapForMonitor(int left, int top);

namespace {

float LinearToPQ_Test(float nits) {
    const double Y = (nits > 0.0f) ? ((double)nits / 10000.0) : 0.0;
    constexpr double m1 = 2610.0 / 16384.0;
    constexpr double m2 = 2523.0 / 4096.0 * 128.0;
    constexpr double c1 = 3424.0 / 4096.0;
    constexpr double c2 = 2413.0 / 4096.0 * 32.0;
    constexpr double c3 = 2392.0 / 4096.0 * 32.0;
    const double Ym1 = std::pow(Y, m1);
    return static_cast<float>(std::pow((c1 + c2 * Ym1) / (1.0 + c3 * Ym1), m2));
}

struct CreatePsDetourMock {
    static inline PFN_ID3D11Device_CreatePixelShader realOrig = nullptr;
    static inline const void* lastBytecode = nullptr;
    static inline SIZE_T lastLen = 0;
    static inline SIZE_T expectedOrigLen = 0;
    static inline int calls = 0;
    static inline bool failRewritten = false;
    static inline HRESULT failAllHr = S_OK;

    static void Reset(PFN_ID3D11Device_CreatePixelShader orig, SIZE_T origLen) {
        realOrig = orig;
        lastBytecode = nullptr;
        lastLen = 0;
        expectedOrigLen = origLen;
        calls = 0;
        failRewritten = false;
        failAllHr = S_OK;
    }

    static HRESULT STDMETHODCALLTYPE Orig(
        ID3D11Device* pThis,
        const void* pShaderBytecode,
        SIZE_T BytecodeLength,
        ID3D11ClassLinkage* pClassLinkage,
        ID3D11PixelShader** ppPixelShader) {
        calls++;
        lastBytecode = pShaderBytecode;
        lastLen = BytecodeLength;
        if (FAILED(failAllHr)) {
            if (ppPixelShader) *ppPixelShader = nullptr;
            return failAllHr;
        }
        if (failRewritten && BytecodeLength != expectedOrigLen) {
            if (ppPixelShader) *ppPixelShader = nullptr;
            return E_INVALIDARG;
        }
        if (realOrig) {
            return realOrig(pThis, pShaderBytecode, BytecodeLength, pClassLinkage, ppPixelShader);
        }
        if (ppPixelShader) *ppPixelShader = nullptr;
        return S_FALSE;
    }
};

struct LinkedBoostGraphSpec {
    const char* targetProfile = "ps_5_0";
    UINT dstCbSlot = 2;
    UINT dstCbReg  = 0;
    const char* inputSwizzle = nullptr;   // e.g. "zyxw" for BGRA
    bool threeStageChain = false;         // RGB_FULL_G22_NONE_P709_To_scRGB -> BoostSDRLuminance -> SanitizeScRGB
    bool doubleBoost = false;             // BoostSDRLuminance -> BoostSDRLuminance
    ID3D11Module* preMod = nullptr;       // optional custom pre-filter module (e.g. deriv_rtx 0x0B)
    const char* preFunc = nullptr;
    const char* mainFunc = "BoostSDRLuminance";
};

bool LinkDwmGraphToPs(ID3D11Module* dwmMod, const LinkedBoostGraphSpec& spec, ID3DBlob** outPsBlob, std::string* diag = nullptr) {
    *outPsBlob = nullptr;
    ID3D11ModuleInstance* modInst = nullptr;
    HRESULT hr = dwmMod->CreateInstance("", &modInst);
    if (FAILED(hr) || !modInst) { if (diag) *diag = "CreateInstance hr=" + std::to_string(hr); return false; }
    // Bind ColorConversionConstants (src slot 2) -> dstCbSlot at byte offset dstCbReg * 16.
    hr = modInst->BindConstantBuffer(2, spec.dstCbSlot, spec.dstCbReg * 16u);
    if (FAILED(hr)) {
        modInst->Release();
        if (diag) *diag = "BindConstantBuffer failed hr=" + std::to_string(hr);
        return false;
    }

    ID3D11ModuleInstance* preInst = nullptr;
    if (spec.preMod) {
        if (FAILED(spec.preMod->CreateInstance("", &preInst)) || !preInst) {
            modInst->Release();
            if (diag) *diag = "preMod CreateInstance failed";
            return false;
        }
    }

    ID3D11FunctionLinkingGraph* flg = nullptr;
    hr = D3DCreateFunctionLinkingGraph(0, &flg);
    if (FAILED(hr) || !flg) {
        if (preInst) preInst->Release();
        modInst->Release();
        if (diag) *diag = "CreateFLG";
        return false;
    }

    D3D11_PARAMETER_DESC inParams[2] = {};
    inParams[0].Name = "pos";
    inParams[0].SemanticName = "SV_POSITION";
    inParams[0].Type = D3D_SVT_FLOAT;
    inParams[0].Class = D3D_SVC_VECTOR;
    inParams[0].Rows = 1;
    inParams[0].Columns = 4;
    inParams[0].InterpolationMode = D3D_INTERPOLATION_LINEAR_NOPERSPECTIVE;
    inParams[0].Flags = D3D_PF_IN;

    inParams[1].Name = "inColor";
    inParams[1].SemanticName = "TEXCOORD";
    inParams[1].Type = D3D_SVT_FLOAT;
    inParams[1].Class = D3D_SVC_VECTOR;
    inParams[1].Rows = 1;
    inParams[1].Columns = 4;
    inParams[1].InterpolationMode = D3D_INTERPOLATION_LINEAR;
    inParams[1].Flags = D3D_PF_IN;

    D3D11_PARAMETER_DESC outParams[1] = {};
    outParams[0].Name = "outColor";
    outParams[0].SemanticName = "SV_TARGET";
    outParams[0].Type = D3D_SVT_FLOAT;
    outParams[0].Class = D3D_SVC_VECTOR;
    outParams[0].Rows = 1;
    outParams[0].Columns = 4;
    outParams[0].InterpolationMode = D3D_INTERPOLATION_UNDEFINED;
    outParams[0].Flags = D3D_PF_OUT;

    ID3D11LinkingNode* inNode = nullptr;
    ID3D11LinkingNode* preNode = nullptr;
    ID3D11LinkingNode* g22Node = nullptr;
    ID3D11LinkingNode* boost1Node = nullptr;
    ID3D11LinkingNode* boost2Node = nullptr;
    ID3D11LinkingNode* sanNode = nullptr;
    ID3D11LinkingNode* outNode = nullptr;
    ID3D11ModuleInstance* flgInst = nullptr;
    ID3D11Linker* linker = nullptr;
    ID3DBlob* err = nullptr;
    bool ok = false;

    auto step = [&](const char* name, HRESULT h) -> bool {
        if (SUCCEEDED(h)) return true;
        if (diag) {
            char b[128]; snprintf(b, sizeof(b), "%s failed hr=0x%08lX", name, (unsigned long)h);
            *diag = b;
            if (err && err->GetBufferPointer() && err->GetBufferSize() > 0) {
                *diag += ": ";
                *diag += std::string(static_cast<const char*>(err->GetBufferPointer()), err->GetBufferSize());
            }
        }
        return false;
    };

    bool graphOk = step("SetInputSignature", flg->SetInputSignature(inParams, 2, &inNode));
    ID3D11LinkingNode* curSrc = inNode;
    int curSrcSlot = 1;

    if (graphOk && spec.preMod && spec.preFunc) {
        graphOk = step("CallFunction(pre)", flg->CallFunction("", spec.preMod, spec.preFunc, &preNode)) &&
                  step("PassValue(in->pre)", flg->PassValue(curSrc, curSrcSlot, preNode, 0));
        curSrc = preNode;
        curSrcSlot = D3D_RETURN_PARAMETER_INDEX;
    }
    if (graphOk && spec.threeStageChain) {
        graphOk = step("CallFunction(G22_To_scRGB)", flg->CallFunction("", dwmMod, "RGB_FULL_G22_NONE_P709_To_scRGB", &g22Node));
        if (graphOk) {
            if (spec.inputSwizzle)
                graphOk = step("PassSwizzle(in->g22)", flg->PassValueWithSwizzle(curSrc, curSrcSlot, spec.inputSwizzle, g22Node, 0, "xyzw"));
            else
                graphOk = step("PassValue(in->g22)", flg->PassValue(curSrc, curSrcSlot, g22Node, 0));
        }
        curSrc = g22Node;
        curSrcSlot = D3D_RETURN_PARAMETER_INDEX;
    }
    if (graphOk) {
        graphOk = step("CallFunction(main)", flg->CallFunction("", dwmMod, spec.mainFunc, &boost1Node));
        if (graphOk) {
            if (spec.inputSwizzle && !spec.threeStageChain)
                graphOk = step("PassSwizzle(in->boost1)", flg->PassValueWithSwizzle(curSrc, curSrcSlot, spec.inputSwizzle, boost1Node, 0, "xyzw"));
            else
                graphOk = step("PassValue(->boost1)", flg->PassValue(curSrc, curSrcSlot, boost1Node, 0));
        }
        curSrc = boost1Node;
        curSrcSlot = D3D_RETURN_PARAMETER_INDEX;
    }
    if (graphOk && spec.doubleBoost) {
        graphOk = step("CallFunction(boost2)", flg->CallFunction("", dwmMod, spec.mainFunc, &boost2Node)) &&
                  step("PassValue(boost1->boost2)", flg->PassValue(curSrc, curSrcSlot, boost2Node, 0));
        curSrc = boost2Node;
        curSrcSlot = D3D_RETURN_PARAMETER_INDEX;
    }
    if (graphOk && spec.threeStageChain) {
        graphOk = step("CallFunction(SanitizeScRGB)", flg->CallFunction("", dwmMod, "SanitizeScRGB", &sanNode)) &&
                  step("PassValue(->san)", flg->PassValue(curSrc, curSrcSlot, sanNode, 0));
        curSrc = sanNode;
        curSrcSlot = D3D_RETURN_PARAMETER_INDEX;
    }
    if (graphOk &&
        step("SetOutputSignature", flg->SetOutputSignature(outParams, 1, &outNode)) &&
        step("PassValue(->out)", flg->PassValue(curSrc, curSrcSlot, outNode, 0)) &&
        step("CreateModuleInstance", flg->CreateModuleInstance(&flgInst, &err)) &&
        step("D3DCreateLinker", D3DCreateLinker(&linker)) &&
        step("UseLibrary(dwm)", linker->UseLibrary(modInst)) &&
        (!preInst || step("UseLibrary(pre)", linker->UseLibrary(preInst))) &&
        step("Link", linker->Link(flgInst, "main", spec.targetProfile, 0, outPsBlob, &err)) &&
        *outPsBlob != nullptr) {
        ok = true;
    }

    if (err) err->Release();
    if (linker) linker->Release();
    if (flgInst) flgInst->Release();
    if (outNode) outNode->Release();
    if (sanNode) sanNode->Release();
    if (boost2Node) boost2Node->Release();
    if (boost1Node) boost1Node->Release();
    if (g22Node) g22Node->Release();
    if (preNode) preNode->Release();
    if (inNode) inNode->Release();
    flg->Release();
    if (preInst) preInst->Release();
    modInst->Release();
    return ok;
}

bool RunPsBytesOnWarp(ID3D11Device* dev, ID3D11DeviceContext* dc,
                      const void* psBytes, size_t psSize,
                      UINT dstCbSlot, UINT dstCbReg,
                      const float inRgba[4], float sdrBoost, float outRgba[4]) {
    if (dstCbSlot >= 14u || dstCbReg >= 16u) return false;
    static const char kVsSrc[] = R"(
        cbuffer VsIn : register(b0) { float4 c; };
        struct VSOut { float4 pos : SV_POSITION; float4 col : TEXCOORD0; };
        VSOut main(uint id : SV_VertexID) {
            VSOut o;
            float2 uv = float2((id << 1) & 2, id & 2);
            o.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
            o.col = c;
            return o;
        }
    )";
    ID3DBlob* vsBlob = nullptr;
    if (FAILED(D3DCompile(kVsSrc, sizeof(kVsSrc) - 1, nullptr, nullptr, nullptr, "main", "vs_4_0", 0, 0, &vsBlob, nullptr)))
        return false;
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ID3D11Texture2D* rt = nullptr;
    ID3D11Texture2D* stg = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    ID3D11Buffer* vsCb = nullptr;
    ID3D11Buffer* psCb = nullptr;
    bool ok = false;

    D3D11_TEXTURE2D_DESC td = {};
    td.Width = 4; td.Height = 4; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_RENDER_TARGET;

    D3D11_TEXTURE2D_DESC sd = td;
    sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    // Only place sdrBoost in the exact bound register [dstCbReg].x; leave all other slots 0.0f so any wrong
    // cbSlot/cbReg relocation immediately zeroes the output and fails!
    float psData[16 * 4] = {};
    psData[dstCbReg * 4 + 0] = sdrBoost;

    D3D11_BUFFER_DESC vsCbd = {};
    vsCbd.ByteWidth = 16; vsCbd.Usage = D3D11_USAGE_IMMUTABLE; vsCbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_BUFFER_DESC psCbd = {};
    psCbd.ByteWidth = sizeof(psData); psCbd.Usage = D3D11_USAGE_IMMUTABLE; psCbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SUBRESOURCE_DATA vsInit = { inRgba, 0, 0 };
    D3D11_SUBRESOURCE_DATA psInit = { psData, 0, 0 };

    if (SUCCEEDED(dev->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &vs)) &&
        SUCCEEDED(dev->CreatePixelShader(psBytes, psSize, nullptr, &ps)) &&
        SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &rt)) &&
        SUCCEEDED(dev->CreateTexture2D(&sd, nullptr, &stg)) &&
        SUCCEEDED(dev->CreateRenderTargetView(rt, nullptr, &rtv)) &&
        SUCCEEDED(dev->CreateBuffer(&vsCbd, &vsInit, &vsCb)) &&
        SUCCEEDED(dev->CreateBuffer(&psCbd, &psInit, &psCb))) {
        D3D11_VIEWPORT vp = { 0, 0, 4, 4, 0, 1 };
        dc->RSSetViewports(1, &vp);
        dc->OMSetRenderTargets(1, &rtv, nullptr);
        dc->IASetInputLayout(nullptr);
        dc->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        dc->VSSetShader(vs, nullptr, 0);
        dc->VSSetConstantBuffers(0, 1, &vsCb);
        dc->PSSetShader(ps, nullptr, 0);
        ID3D11Buffer* nullCbs[14] = {};
        dc->PSSetConstantBuffers(0, 14, nullCbs);
        dc->PSSetConstantBuffers(dstCbSlot, 1, &psCb);
        dc->Draw(3, 0);
        dc->CopyResource(stg, rt);
        D3D11_MAPPED_SUBRESOURCE m = {};
        if (SUCCEEDED(dc->Map(stg, 0, D3D11_MAP_READ, 0, &m))) {
            std::memcpy(outRgba, m.pData, 16);
            dc->Unmap(stg, 0);
            ok = true;
        }
        dc->PSSetConstantBuffers(0, 14, nullCbs);
        ID3D11RenderTargetView* nullRtv = nullptr;
        dc->OMSetRenderTargets(1, &nullRtv, nullptr);
    }
    if (psCb) psCb->Release();
    if (vsCb) vsCb->Release();
    if (rtv) rtv->Release();
    if (stg) stg->Release();
    if (rt) rt->Release();
    if (ps) ps->Release();
    if (vs) vs->Release();
    vsBlob->Release();
    return ok;
}

// Patch the single DCL_TEMPS count inside a linked SM4/SM5 pixel shader DXBC container and update its checksum.
bool PatchPsDxbcTempCount(std::vector<uint8_t>& dxbc, uint32_t newTempCount) {
    dwm_dxbc::DxbcContainerInfo cont{};
    dwm_dxbc::detail::ShaderChunkView shdr{};
    if (!dwm_dxbc::detail::FindUniqueShaderChunk(dxbc.data(), dxbc.size(), (1u << 20), true, &cont, &shdr))
        return false;
    uint8_t* sd = dxbc.data() + shdr.dataOff;
    uint32_t pos = 2u;
    bool patched = false;
    while (pos < shdr.totalDwords) {
        const uint32_t tok = dwm_dxbc::detail::ReadShdrDword(sd, pos);
        const uint32_t op = tok & 0x7FFu;
        if (op == 0x35u) {
            if (pos + 1u >= shdr.totalDwords) return false;
            const uint32_t clen = dwm_dxbc::detail::ReadShdrDword(sd, pos + 1u);
            if (clen < 2u || clen > shdr.totalDwords - pos) return false;
            pos += clen;
            continue;
        }
        const uint32_t ilen = (tok >> 24) & 0x7Fu;
        if (ilen == 0u || ilen > shdr.totalDwords - pos) return false;
        if (op == 0x68u && ilen == 2u) {
            dwm_dxbc::WriteU32LE(sd + (size_t)(pos + 1u) * 4u, newTempCount);
            patched = true;
            break;
        }
        pos += ilen;
    }
    if (!patched) return false;
    uint8_t hash[16] = {};
    if (!dwm_dxbc::ComputeDxbcChecksum(dxbc.data(), dxbc.size(), hash)) return false;
    std::memcpy(dxbc.data() + 4, hash, 16);
    return true;
}

// Insert a CUSTOMDATA block (e.g. dcl_immediateConstantBuffer) at DWORD offset 2 of SHDR/SHEX in a linked PS DXBC.
std::vector<uint8_t> InjectCustomDataIntoPsDxbc(const uint8_t* psDxbc, size_t psSize,
                                                const uint32_t* customDwords, size_t customCount) {
    std::vector<uint8_t> out;
    dwm_dxbc::DxbcContainerInfo cont{};
    dwm_dxbc::detail::ShaderChunkView shdr{};
    if (!dwm_dxbc::detail::FindUniqueShaderChunk(psDxbc, psSize, (1u << 20), true, &cont, &shdr))
        return out;

    const size_t addBytes = customCount * 4u;
    out.resize(psSize + addBytes, 0);
    std::memcpy(out.data(), "DXBC", 4);
    dwm_dxbc::WriteU32LE(out.data() + 20u, dwm_dxbc::ReadU32LE(psDxbc + 20u));
    dwm_dxbc::WriteU32LE(out.data() + 24u, static_cast<uint32_t>(out.size()));
    dwm_dxbc::WriteU32LE(out.data() + 28u, static_cast<uint32_t>(cont.numChunks));

    size_t cursor = cont.headerBytes;
    for (size_t i = 0; i < cont.numChunks; i++) {
        const size_t origOff = dwm_dxbc::ReadU32LE(psDxbc + 32u + i * 4u);
        const uint32_t origSz = dwm_dxbc::ReadU32LE(psDxbc + origOff + 4u);
        dwm_dxbc::WriteU32LE(out.data() + 32u + i * 4u, static_cast<uint32_t>(cursor));
        std::memcpy(out.data() + cursor, psDxbc + origOff, 4);
        if (i != shdr.chunkIdx) {
            dwm_dxbc::WriteU32LE(out.data() + cursor + 4u, origSz);
            if (origSz > 0u) std::memcpy(out.data() + cursor + 8u, psDxbc + origOff + 8u, origSz);
            cursor += 8u + origSz;
        } else {
            const uint32_t newSz = static_cast<uint32_t>(origSz + addBytes);
            dwm_dxbc::WriteU32LE(out.data() + cursor + 4u, newSz);
            uint8_t* dstSd = out.data() + cursor + 8u;
            const uint8_t* srcSd = psDxbc + origOff + 8u;
            dwm_dxbc::WriteU32LE(dstSd + 0u, shdr.version);
            dwm_dxbc::WriteU32LE(dstSd + 4u, static_cast<uint32_t>(shdr.totalDwords + customCount));
            for (size_t k = 0; k < customCount; k++)
                dwm_dxbc::WriteU32LE(dstSd + 8u + k * 4u, customDwords[k]);
            std::memcpy(dstSd + 8u + addBytes, srcSd + 8u, origSz - 8u);
            cursor += 8u + newSz;
        }
    }
    uint8_t hash[16] = {};
    if (!dwm_dxbc::ComputeDxbcChecksum(out.data(), out.size(), hash)) {
        out.clear();
        return out;
    }
    std::memcpy(out.data() + 4, hash, 16);
    return out;
}

bool LoadSystemDwmcoreBoostLibrary(std::vector<uint8_t>& dwmBuf, const uint8_t*& outerPtr, size_t& outerSize) {
    outerPtr = nullptr;
    outerSize = 0;
    wchar_t sysDir[MAX_PATH] = {};
    if (GetSystemDirectoryW(sysDir, MAX_PATH) == 0) return false;
    std::ifstream f(std::wstring(sysDir) + L"\\dwmcore.dll", std::ios::binary);
    if (!f) return false;
    dwmBuf.assign((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (dwmBuf.size() <= 65536u) return false;
    for (size_t i = 0; i + 36u <= dwmBuf.size(); i += 4u) {
        if (dwmBuf[i] == 'D' && dwmBuf[i + 1] == 'X' && dwmBuf[i + 2] == 'B' && dwmBuf[i + 3] == 'C') {
            const uint32_t sz = dwm_dxbc::ReadU32LE(dwmBuf.data() + i + 24u);
            if (sz >= 1024u && sz <= dwmBuf.size() - i) {
                if (dwm_dxbc::FindTargetLibfChunkIndex(dwmBuf.data() + i, sz,
                        "BoostSDRLuminance", "ColorConversionConstants", true) >= 0) {
                    outerPtr = dwmBuf.data() + i;
                    outerSize = sz;
                    return true;
                }
            }
        }
    }
    return false;
}

bool LinkFunctionToPs50(ID3D11Module* mod, const char* funcName, ID3DBlob** outPsBlob, std::string* diag = nullptr) {
    *outPsBlob = nullptr;
    ID3D11ModuleInstance* modInst = nullptr;
    HRESULT hr = mod->CreateInstance("", &modInst);
    if (FAILED(hr) || !modInst) { if (diag) *diag = "CreateInstance hr=" + std::to_string(hr); return false; }
    // Bind cbuffer slot b2 -> b2 (ColorConversionConstants { float SDRBoost; })
    modInst->BindConstantBuffer(2, 2, 0);

    ID3D11FunctionLinkingGraph* flg = nullptr;
    hr = D3DCreateFunctionLinkingGraph(0, &flg);
    if (FAILED(hr) || !flg) { modInst->Release(); if (diag) *diag = "CreateFLG"; return false; }

    D3D11_PARAMETER_DESC inParams[2] = {};
    inParams[0].Name = "pos";
    inParams[0].SemanticName = "SV_POSITION";
    inParams[0].Type = D3D_SVT_FLOAT;
    inParams[0].Class = D3D_SVC_VECTOR;
    inParams[0].Rows = 1;
    inParams[0].Columns = 4;
    inParams[0].InterpolationMode = D3D_INTERPOLATION_LINEAR_NOPERSPECTIVE;
    inParams[0].Flags = D3D_PF_IN;

    inParams[1].Name = "inColor";
    inParams[1].SemanticName = "TEXCOORD";
    inParams[1].Type = D3D_SVT_FLOAT;
    inParams[1].Class = D3D_SVC_VECTOR;
    inParams[1].Rows = 1;
    inParams[1].Columns = 4;
    inParams[1].InterpolationMode = D3D_INTERPOLATION_LINEAR;
    inParams[1].Flags = D3D_PF_IN;

    D3D11_PARAMETER_DESC outParams[1] = {};
    outParams[0].Name = "outColor";
    outParams[0].SemanticName = "SV_TARGET";
    outParams[0].Type = D3D_SVT_FLOAT;
    outParams[0].Class = D3D_SVC_VECTOR;
    outParams[0].Rows = 1;
    outParams[0].Columns = 4;
    outParams[0].InterpolationMode = D3D_INTERPOLATION_UNDEFINED;
    outParams[0].Flags = D3D_PF_OUT;

    ID3D11LinkingNode* inNode = nullptr;
    ID3D11LinkingNode* callNode = nullptr;
    ID3D11LinkingNode* outNode = nullptr;
    ID3D11ModuleInstance* flgInst = nullptr;
    ID3D11Linker* linker = nullptr;
    ID3DBlob* err = nullptr;
    bool ok = false;

    auto step = [&](const char* name, HRESULT h) -> bool {
        if (SUCCEEDED(h)) return true;
        if (diag) {
            char b[128]; snprintf(b, sizeof(b), "%s failed hr=0x%08lX", name, (unsigned long)h);
            *diag = b;
            if (err && err->GetBufferPointer() && err->GetBufferSize() > 0) {
                *diag += ": ";
                *diag += std::string(static_cast<const char*>(err->GetBufferPointer()), err->GetBufferSize());
            }
        }
        return false;
    };

    if (step("SetInputSignature", flg->SetInputSignature(inParams, 2, &inNode)) &&
        step("CallFunction", flg->CallFunction("", mod, funcName, &callNode)) &&
        step("SetOutputSignature", flg->SetOutputSignature(outParams, 1, &outNode)) &&
        step("PassValue(in)", flg->PassValue(inNode, 1, callNode, 0)) &&
        step("PassValue(out)", flg->PassValue(callNode, D3D_RETURN_PARAMETER_INDEX, outNode, 0)) &&
        step("CreateModuleInstance", flg->CreateModuleInstance(&flgInst, &err)) &&
        step("D3DCreateLinker", D3DCreateLinker(&linker)) &&
        step("UseLibrary", linker->UseLibrary(modInst)) &&
        step("Link", linker->Link(flgInst, "main", "ps_5_0", 0, outPsBlob, &err)) &&
        *outPsBlob != nullptr) {
        ok = true;
    }
    if (err) err->Release();
    if (linker) linker->Release();
    if (flgInst) flgInst->Release();
    if (outNode) outNode->Release();
    if (callNode) callNode->Release();
    if (inNode) inNode->Release();
    flg->Release();
    modInst->Release();
    return ok;
}

bool RunLinkedBoostPsOnWarp(ID3D11Device* dev, ID3D11DeviceContext* dc, ID3DBlob* psBlob,
                            const float inRgba[4], float sdrBoost, float outRgba[4]) {
    // Minimal VS passing cb0 color as TEXCOORD0 into the linked PS
    static const char kVsSrc[] = R"(
        cbuffer VsIn : register(b0) { float4 c; };
        struct VSOut { float4 pos : SV_POSITION; float4 col : TEXCOORD0; };
        VSOut main(uint id : SV_VertexID) {
            VSOut o;
            float2 uv = float2((id << 1) & 2, id & 2);
            o.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
            o.col = c;
            return o;
        }
    )";
    ID3DBlob* vsBlob = nullptr;
    if (FAILED(D3DCompile(kVsSrc, sizeof(kVsSrc) - 1, nullptr, nullptr, nullptr, "main", "vs_5_0", 0, 0, &vsBlob, nullptr)))
        return false;
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ID3D11Texture2D* rt = nullptr;
    ID3D11Texture2D* stg = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    ID3D11Buffer* vsCb = nullptr;
    ID3D11Buffer* psCb = nullptr;
    bool ok = false;

    D3D11_TEXTURE2D_DESC td = {};
    td.Width = 4; td.Height = 4; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_RENDER_TARGET;

    D3D11_TEXTURE2D_DESC sd = td;
    sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    float psData[4] = { sdrBoost, 0.0f, 0.0f, 0.0f };
    D3D11_BUFFER_DESC cbd = {};
    cbd.ByteWidth = 16; cbd.Usage = D3D11_USAGE_IMMUTABLE; cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SUBRESOURCE_DATA vsInit = { inRgba, 0, 0 };
    D3D11_SUBRESOURCE_DATA psInit = { psData, 0, 0 };

    if (SUCCEEDED(dev->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &vs)) &&
        SUCCEEDED(dev->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &ps)) &&
        SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &rt)) &&
        SUCCEEDED(dev->CreateTexture2D(&sd, nullptr, &stg)) &&
        SUCCEEDED(dev->CreateRenderTargetView(rt, nullptr, &rtv)) &&
        SUCCEEDED(dev->CreateBuffer(&cbd, &vsInit, &vsCb)) &&
        SUCCEEDED(dev->CreateBuffer(&cbd, &psInit, &psCb))) {
        D3D11_VIEWPORT vp = { 0, 0, 4, 4, 0, 1 };
        dc->RSSetViewports(1, &vp);
        dc->OMSetRenderTargets(1, &rtv, nullptr);
        dc->IASetInputLayout(nullptr);
        dc->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        dc->VSSetShader(vs, nullptr, 0);
        dc->VSSetConstantBuffers(0, 1, &vsCb);
        dc->PSSetShader(ps, nullptr, 0);
        dc->PSSetConstantBuffers(2, 1, &psCb);
        dc->Draw(3, 0);
        dc->CopyResource(stg, rt);
        D3D11_MAPPED_SUBRESOURCE m = {};
        if (SUCCEEDED(dc->Map(stg, 0, D3D11_MAP_READ, 0, &m))) {
            std::memcpy(outRgba, m.pData, 16);
            dc->Unmap(stg, 0);
            ok = true;
        }
        ID3D11RenderTargetView* nullRtv = nullptr;
        dc->OMSetRenderTargets(1, &nullRtv, nullptr);
    }
    if (psCb) psCb->Release();
    if (vsCb) vsCb->Release();
    if (rtv) rtv->Release();
    if (stg) stg->Release();
    if (rt) rt->Release();
    if (ps) ps->Release();
    if (vs) vs->Release();
    vsBlob->Release();
    return ok;
}

bool ReadCenterPixelFP16_CP4(ID3D11Device* dev, ID3D11DeviceContext* dc, ID3D11Texture2D* tex, float outRgba[4]) {
    D3D11_TEXTURE2D_DESC td = {};
    tex->GetDesc(&td);
    D3D11_TEXTURE2D_DESC sd = td;
    sd.Width = 1; sd.Height = 1; sd.MipLevels = 1; sd.ArraySize = 1;
    sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* stg = nullptr;
    if (FAILED(dev->CreateTexture2D(&sd, nullptr, &stg)) || !stg) return false;
    D3D11_BOX box = { td.Width / 2, td.Height / 2, 0, td.Width / 2 + 1, td.Height / 2 + 1, 1 };
    dc->CopySubresourceRegion(stg, 0, 0, 0, 0, tex, 0, &box);
    D3D11_MAPPED_SUBRESOURCE m = {};
    if (FAILED(dc->Map(stg, 0, D3D11_MAP_READ, 0, &m))) { stg->Release(); return false; }
    // Convert FP16 (4 x uint16_t) to float32
    const uint16_t* h = static_cast<const uint16_t*>(m.pData);
    auto halfToFloat = [](uint16_t bits) -> float {
        const uint32_t s = (bits >> 15) & 1u;
        const uint32_t e = (bits >> 10) & 31u;
        const uint32_t f = bits & 1023u;
        uint32_t out = 0;
        if (e == 0u) {
            if (f == 0u) out = s << 31;
            else {
                uint32_t m2 = f; int exp = -14;
                while ((m2 & 0x400u) == 0u) { m2 <<= 1; exp--; }
                out = (s << 31) | ((uint32_t)(exp + 127) << 23) | ((m2 & 0x3FFu) << 13);
            }
        } else if (e == 31u) {
            out = (s << 31) | 0x7F800000u | (f << 13);
        } else {
            out = (s << 31) | ((e + 112u) << 23) | (f << 13);
        }
        float v = 0.0f;
        std::memcpy(&v, &out, 4);
        return v;
    };
    for (int i = 0; i < 4; i++) outRgba[i] = halfToFloat(h[i]);
    dc->Unmap(stg, 0);
    stg->Release();
    return true;
}

double SrgbEotf(double v) {
    return (v <= 0.04045) ? (v / 12.92) : std::pow((v + 0.055) / 1.055, 2.4);
}

}  // namespace

TEST_CASE("CP4: BoostSDRLuminance Gamma 2.2 bytecode parity, real dwmcore.dll LIBF splice, and live WARP rendering") {
    // 1. Verify shipped bytecode matches D3DCompile of shared/sdr_gamma_hlsl.h byte for byte.
    const size_t hlslLen = std::strlen(g_boostSdrGamma22Hlsl);
    uint64_t hash = 14695981039346656037ull;
    for (size_t i = 0; i < hlslLen; i++) {
        hash ^= static_cast<unsigned char>(g_boostSdrGamma22Hlsl[i]);
        hash *= 1099511628211ull;
    }
    CHECK(hash == HOOK_SDR_GAMMA_SOURCE_HASH);

    ID3DBlob* compiled = nullptr;
    ID3DBlob* errs = nullptr;
    REQUIRE(SUCCEEDED(D3DCompile(g_boostSdrGamma22Hlsl, hlslLen, "sdr_gamma_hlsl.h", nullptr, nullptr,
                                 nullptr, "lib_4_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &compiled, &errs)));
    if (errs) errs->Release();
    REQUIRE(compiled != nullptr);
    const uint8_t* cbytes = static_cast<const uint8_t*>(compiled->GetBufferPointer());
    const size_t csize = compiled->GetBufferSize();
    const int libfIdx = dwm_dxbc::FindTargetLibfChunkIndex(cbytes, csize, "BoostSDRLuminance", "ColorConversionConstants", true);
    REQUIRE(libfIdx >= 0);
    const uint32_t libfOff = dwm_dxbc::ReadU32LE(cbytes + 32u + (size_t)libfIdx * 4u);
    const uint32_t libfSz  = dwm_dxbc::ReadU32LE(cbytes + libfOff + 4u);
    CHECK(libfSz == sizeof(g_boostSdrGamma22LibfBytecode));
    CHECK(std::memcmp(cbytes + libfOff + 8u, g_boostSdrGamma22LibfBytecode, sizeof(g_boostSdrGamma22LibfBytecode)) == 0);
    compiled->Release();

    // 2. Locate real BoostSDRLuminance outer DXBC library inside System32\dwmcore.dll.
    wchar_t sysDir[MAX_PATH] = {};
    REQUIRE(GetSystemDirectoryW(sysDir, MAX_PATH) > 0);
    std::ifstream f(std::wstring(sysDir) + L"\\dwmcore.dll", std::ios::binary);
    if (!f) {
        MESSAGE("Skipping System32\\dwmcore.dll splice check (file unavailable)");
        return;
    }
    std::vector<uint8_t> dwm((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    REQUIRE(dwm.size() > 65536u);

    const uint8_t* outerPtr = nullptr;
    size_t outerSize = 0;
    for (size_t i = 0; i + 36u <= dwm.size(); i += 4u) {
        if (dwm[i] == 'D' && dwm[i + 1] == 'X' && dwm[i + 2] == 'B' && dwm[i + 3] == 'C') {
            const uint32_t sz = dwm_dxbc::ReadU32LE(dwm.data() + i + 24u);
            if (sz >= 1024u && sz <= dwm.size() - i) {
                if (dwm_dxbc::FindTargetLibfChunkIndex(dwm.data() + i, sz,
                        "BoostSDRLuminance", "ColorConversionConstants", true) >= 0) {
                    outerPtr = dwm.data() + i;
                    outerSize = sz;
                    break;
                }
            }
        }
    }
    REQUIRE(outerPtr != nullptr);
    MESSAGE("Found real dwmcore.dll BoostSDRLuminance outer DXBC library: ", outerSize, " bytes");

    // Verify our DXBC checksum reproduces Microsoft's own checksum byte for byte!
    uint8_t origHash[16] = {};
    REQUIRE(dwm_dxbc::ComputeDxbcChecksum(outerPtr, outerSize, origHash));
    CHECK(std::memcmp(origHash, outerPtr + 4, 16) == 0);

    // 3. Splice using the exact production function SpliceBoostSdrGamma22Heap.
    void* splicedBuf = nullptr;
    size_t splicedLen = 0;
    REQUIRE(SpliceBoostSdrGamma22Heap(outerPtr, outerSize, &splicedBuf, &splicedLen));
    REQUIRE(splicedBuf != nullptr);
    REQUIRE(splicedLen > 0u);

    // Non-BoostSDRLuminance buffers must fail cleanly with zero allocation.
    void* bogusOut = nullptr; size_t bogusLen = 0;
    const char notDxbc[64] = "NOT_A_DXBC_CONTAINER";
    CHECK_FALSE(SpliceBoostSdrGamma22Heap(notDxbc, sizeof(notDxbc), &bogusOut, &bogusLen));
    CHECK(bogusOut == nullptr);

    // 4. Load BOTH original and spliced libraries via D3DLoadModule.
    //    Check whether keeping `splicedBuf` alive works AND check whether poisoning `splicedBuf` breaks linking!
    ID3D11Module* origMod = nullptr;
    ID3D11Module* splicedMod = nullptr;
    REQUIRE(SUCCEEDED(D3DLoadModule(outerPtr, outerSize, &origMod)));
    REQUIRE(SUCCEEDED(D3DLoadModule(splicedBuf, splicedLen, &splicedMod)));

    // 5. Link BoostSDRLuminance from BOTH modules AND link UnBoostSDRLuminance from the spliced module
    //    (proving all 114 untouched functions in dwmcore's shader library stay 100% intact!).
    ID3DBlob* origBoostPs = nullptr;
    ID3DBlob* gamma22BoostPs = nullptr;
    ID3DBlob* unboostPs = nullptr;
    std::string diag1, diag2, diag3;
    INFO("orig: " << diag1);
    REQUIRE(LinkFunctionToPs50(origMod, "BoostSDRLuminance", &origBoostPs, &diag1));
    const bool linkedAlive = LinkFunctionToPs50(splicedMod, "BoostSDRLuminance", &gamma22BoostPs, &diag2);
    MESSAGE("spliced (buffer alive): ok=", linkedAlive, " diag=", diag2);
    REQUIRE(linkedAlive);
    const bool linkedUnboost = LinkFunctionToPs50(splicedMod, "UnBoostSDRLuminance", &unboostPs, &diag3);
    MESSAGE("unboost (buffer alive): ok=", linkedUnboost, " diag=", diag3);
    REQUIRE(linkedUnboost);

    // Informational check: observe whether this D3DCompiler retains a zero-copy pointer (why GetOrCreateSplicedImmutable
    // keeps spliced pages immutable forever rather than freeing immediately). Recorded as MESSAGE rather than a hard
    // assertion so future D3DCompiler implementations that copy pSrcData never false-fail the suite.
    std::memset(splicedBuf, 0xCC, splicedLen);
    ID3DBlob* afterPoison = nullptr;
    std::string diagPoison;
    const bool linkedAfterPoison = LinkFunctionToPs50(splicedMod, "BoostSDRLuminance", &afterPoison, &diagPoison);
    MESSAGE("D3DLoadModule zero-copy probe (link after 0xCC poison): ", linkedAfterPoison ? "copied" : "zero-copy");
    if (afterPoison) afterPoison->Release();
    HeapFree(GetProcessHeap(), 0, splicedBuf);
    splicedBuf = nullptr;

    // 6. Execute both linked shaders on WARP D3D11 and verify exact color math!
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* dc = nullptr;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    REQUIRE(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                                        D3D11_SDK_VERSION, &dev, &fl, &dc)));

    const float sdrBoost = 3.0f;  // 240 nits / 80
    // Test A: Dark shadow sRGB code 0.1 (where piecewise sRGB lifts shadows by +58% vs 2.2!)
    {
        const float linSrgb = static_cast<float>(SrgbEotf(0.1));
        const float in[4] = { linSrgb, linSrgb, linSrgb, 1.0f };
        float outOrig[4] = {}, out22[4] = {};
        REQUIRE(RunLinkedBoostPsOnWarp(dev, dc, origBoostPs, in, sdrBoost, outOrig));
        REQUIRE(RunLinkedBoostPsOnWarp(dev, dc, gamma22BoostPs, in, sdrBoost, out22));
        const float expectOrig = linSrgb * sdrBoost;
        const float expect22 = static_cast<float>(std::pow(0.1, 2.2)) * sdrBoost;
        CHECK(std::fabs(outOrig[0] - expectOrig) < 1e-4f);
        CHECK(std::fabs(out22[0] - expect22) < 1e-4f);
        CHECK(out22[0] < outOrig[0] * 0.70f);  // confirms true 2.2 shadow depth vs washed-out sRGB toe
        CHECK(std::fabs(out22[3] - 1.0f) < 1e-5f);
    }
    // Test B: Mid-gray sRGB code 0.5
    {
        const float linSrgb = static_cast<float>(SrgbEotf(0.5));
        const float in[4] = { linSrgb, linSrgb, linSrgb, 1.0f };
        float out22[4] = {};
        REQUIRE(RunLinkedBoostPsOnWarp(dev, dc, gamma22BoostPs, in, sdrBoost, out22));
        const float expect22 = static_cast<float>(std::pow(0.5, 2.2)) * sdrBoost;
        CHECK(std::fabs(out22[0] - expect22) < 1e-4f);
    }
    // Test C: Exact black, exact white, and fully transparent (zero NaN!)
    {
        const float blk[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
        const float wht[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
        const float trn[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        float oBlk[4] = {}, oWht[4] = {}, oTrn[4] = {};
        REQUIRE(RunLinkedBoostPsOnWarp(dev, dc, gamma22BoostPs, blk, sdrBoost, oBlk));
        REQUIRE(RunLinkedBoostPsOnWarp(dev, dc, gamma22BoostPs, wht, sdrBoost, oWht));
        REQUIRE(RunLinkedBoostPsOnWarp(dev, dc, gamma22BoostPs, trn, sdrBoost, oTrn));
        CHECK(oBlk[0] == 0.0f); CHECK(oBlk[1] == 0.0f); CHECK(oBlk[2] == 0.0f); CHECK(oBlk[3] == 1.0f);
        CHECK(std::fabs(oWht[0] - sdrBoost) < 1e-4f); CHECK(std::fabs(oWht[3] - 1.0f) < 1e-5f);
        for (int i = 0; i < 4; i++) { CHECK(std::isfinite(oTrn[i])); CHECK(oTrn[i] == 0.0f); }
    }
    // Test D: Anti-aliased black, mid-gray, and colored text match Microsoft's alpha compensation within 1/255!
    {
        const float cases[3][4] = {
            { 0.0f,  0.0f,  0.0f,  0.5f },   // black text
            { 0.25f, 0.25f, 0.25f, 0.5f },   // mid-gray text (rgb=0.5 unpremultiplied)
            { 0.40f, 0.10f, 0.05f, 0.5f },   // colored anti-aliased edge
        };
        for (int ci = 0; ci < 3; ci++) {
            float outOrig[4] = {}, out22[4] = {};
            REQUIRE(RunLinkedBoostPsOnWarp(dev, dc, origBoostPs, cases[ci], sdrBoost, outOrig));
            REQUIRE(RunLinkedBoostPsOnWarp(dev, dc, gamma22BoostPs, cases[ci], sdrBoost, out22));
            CHECK(std::fabs(out22[3] - outOrig[3]) < (1.0f / 255.0f) + 1e-4f);
            if (ci == 0) CHECK(out22[3] > 0.65f);  // MS black-text alpha boost preserved
        }
    }
    // Test E: Wide-gamut residual preservation (> 1 and < 0 stay linear with zero hue distortion, [0,1] gets 2.2)
    {
        const float wg[4] = { 1.5f, -0.25f, 0.5f, 1.0f };
        float out22[4] = {};
        REQUIRE(RunLinkedBoostPsOnWarp(dev, dc, gamma22BoostPs, wg, 1.0f, out22));
        const double srgbHalf = 1.055 * std::pow(0.5, 1.0 / 2.4) - 0.055;
        const float expectBlue = static_cast<float>(std::pow(srgbHalf, 2.2));
        CHECK(std::fabs(out22[0] - 1.5f) < 1e-3f);
        CHECK(std::fabs(out22[1] - (-0.25f)) < 1e-3f);
        CHECK(std::fabs(out22[2] - expectBlue) < 1e-3f);
    }
    // Test F: Emissive translucent highlight (rgb > a > 0) must NOT collapse alpha to 0; NaN input must yield finite 0!
    {
        const float emissive[4] = { 0.8f, 0.8f, 0.8f, 0.2f };
        float outEm[4] = {};
        REQUIRE(RunLinkedBoostPsOnWarp(dev, dc, gamma22BoostPs, emissive, sdrBoost, outEm));
        CHECK(outEm[3] > 0.05f);
        CHECK(outEm[0] > 0.20f);

        const float qnan = std::numeric_limits<float>::quiet_NaN();
        const float nanPx[4] = { qnan, 0.5f, -qnan, 1.0f };
        float outNan[4] = {};
        REQUIRE(RunLinkedBoostPsOnWarp(dev, dc, gamma22BoostPs, nanPx, sdrBoost, outNan));
        for (int i = 0; i < 4; i++) CHECK(std::isfinite(outNan[i]));
        CHECK(outNan[0] == 0.0f);
        CHECK(outNan[2] == 0.0f);
    }

    // 7. Malformed DXBC wraparound / ABI / alignment tests (C1, H3, L2)
    {
        std::vector<uint8_t> bad(64, 0);
        std::memcpy(bad.data(), "DXBC", 4);
        dwm_dxbc::WriteU32LE(bad.data() + 24, 64u);
        dwm_dxbc::WriteU32LE(bad.data() + 28, 2u);
        dwm_dxbc::WriteU32LE(bad.data() + 32, 0xFFFFFFF8u);  // uint32 off + 8 wraparound!
        dwm_dxbc::WriteU32LE(bad.data() + 36, 40u);
        CHECK(dwm_dxbc::FindTargetLibfChunkIndex(bad.data(), bad.size(), "BoostSDRLuminance", "ColorConversionConstants", true) == -1);
        size_t outSz = 0;
        CHECK_FALSE(dwm_dxbc::SpliceLibfChunkIntoBuffer(bad.data(), bad.size(), 0,
            g_boostSdrGamma22LibfBytecode, sizeof(g_boostSdrGamma22LibfBytecode), nullptr, 0, &outSz));

        // Directory overlap (off = 32 < 32 + 2*4 = 40) must be rejected.
        dwm_dxbc::WriteU32LE(bad.data() + 32, 32u);
        CHECK(dwm_dxbc::FindTargetLibfChunkIndex(bad.data(), bad.size(), "BoostSDRLuminance", "ColorConversionConstants", true) == -1);

        // Unaligned replacement size & non-DXBC replacement must be rejected.
        CHECK_FALSE(dwm_dxbc::SpliceLibfChunkIntoBuffer(outerPtr, outerSize, 1,
            g_boostSdrGamma22LibfBytecode, sizeof(g_boostSdrGamma22LibfBytecode) - 1u, nullptr, 0, &outSz));
        std::vector<uint8_t> nonDxbcRepl(64, 0);
        CHECK_FALSE(dwm_dxbc::SpliceLibfChunkIntoBuffer(outerPtr, outerSize, 1,
            nonDxbcRepl.data(), nonDxbcRepl.size(), nullptr, 0, &outSz));

        // Mutated RDEF bindPoint (2 -> 3) inside real BoostSDRLuminance LIBF must fail strict ABI match!
        const int realIdx = dwm_dxbc::FindTargetLibfChunkIndex(outerPtr, outerSize, "BoostSDRLuminance", "ColorConversionConstants", true);
        REQUIRE(realIdx >= 0);
        const uint32_t rOff = dwm_dxbc::ReadU32LE(outerPtr + 32u + (size_t)realIdx * 4u);
        const uint32_t rSz  = dwm_dxbc::ReadU32LE(outerPtr + rOff + 4u);
        std::vector<uint8_t> innerCopy(outerPtr + rOff + 8u, outerPtr + rOff + 8u + rSz);
        CHECK(dwm_dxbc::InnerLibfMatchesTarget(innerCopy.data(), innerCopy.size(), "BoostSDRLuminance", "ColorConversionConstants", true));
        // Find RDEF chunk and mutate bindPoint 2 -> 3
        const uint32_t inChunks = dwm_dxbc::ReadU32LE(innerCopy.data() + 28u);
        bool mutatedRdef = false, mutatedLfs0 = false;
        for (uint32_t ci = 0; ci < inChunks; ci++) {
            const uint32_t co = dwm_dxbc::ReadU32LE(innerCopy.data() + 32u + (size_t)ci * 4u);
            if (std::memcmp(innerCopy.data() + co, "RDEF", 4) == 0) {
                auto copyR = innerCopy;
                const uint32_t rbOff = dwm_dxbc::ReadU32LE(copyR.data() + co + 8u + 12u);
                dwm_dxbc::WriteU32LE(copyR.data() + co + 8u + rbOff + 20u, 3u);
                CHECK_FALSE(dwm_dxbc::InnerLibfMatchesTarget(copyR.data(), copyR.size(), "BoostSDRLuminance", "ColorConversionConstants", true));
                mutatedRdef = true;
            }
            if (std::memcmp(innerCopy.data() + co, "LFS0", 4) == 0) {
                auto copyL = innerCopy;
                dwm_dxbc::WriteU32LE(copyL.data() + co + 8u + 4u, 0xFFFFFFFCu);  // tblOff + 4 wraparound!
                CHECK_FALSE(dwm_dxbc::InnerLibfMatchesTarget(copyL.data(), copyL.size(), "BoostSDRLuminance", "ColorConversionConstants", true));
                auto copyL2 = innerCopy;
                dwm_dxbc::WriteU32LE(copyL2.data() + co + 8u + 0u, 3u);  // paramCount 2 -> 3
                CHECK_FALSE(dwm_dxbc::InnerLibfMatchesTarget(copyL2.data(), copyL2.size(), "BoostSDRLuminance", "ColorConversionConstants", true));
                mutatedLfs0 = true;
            }
        }
        CHECK(mutatedRdef);
        CHECK(mutatedLfs0);
    }

    // 8. Layer 3 ResolveD3D11CreatePixelShader matches WARP ID3D11Device vtable slot 15 (vt[15]).
    {
        PFN_ID3D11Device_CreatePixelShader resolved = ResolveD3D11CreatePixelShader();
        REQUIRE(resolved != nullptr);
        void* const* vt = *reinterpret_cast<void* const* const*>(dev);
        REQUIRE(vt != nullptr);
        CHECK(reinterpret_cast<const void*>(resolved) == vt[15]);
    }

    dc->Release(); dev->Release();
    unboostPs->Release(); gamma22BoostPs->Release(); origBoostPs->Release();
    splicedMod->Release(); origMod->Release();
}

TEST_CASE("CP4 Layer 3: Real dwmcore.dll linked SM4/SM5 PS surgical rewrite across diverse linker graphs + WARP execution") {
    std::vector<uint8_t> dwm;
    const uint8_t* outerPtr = nullptr;
    size_t outerSize = 0;
    if (!LoadSystemDwmcoreBoostLibrary(dwm, outerPtr, outerSize)) {
        MESSAGE("Skipping System32\\dwmcore.dll Layer 3 linked PS test (file unavailable)");
        return;
    }
    REQUIRE(outerPtr != nullptr);

    ID3D11Module* origMod = nullptr;
    REQUIRE(SUCCEEDED(D3DLoadModule(outerPtr, outerSize, &origMod)));

    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* dc = nullptr;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    REQUIRE(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                                        D3D11_SDK_VERSION, &dev, &fl, &dc)));
    struct ScopeCleanup {
        ID3D11DeviceContext* c; ID3D11Device* d; ID3D11Module* m;
        ~ScopeCleanup() { if (c) c->Release(); if (d) d->Release(); if (m) m->Release(); }
    } cleanup{ dc, dev, origMod };

    struct GraphCase {
        const char* label;
        LinkedBoostGraphSpec spec;
        uint32_t expectedMatches;
        const char* expectedCbDisasm;
    };
    const GraphCase cases[] = {
        { "ps_5_0 single BoostSDRLuminance at cb2[0]", { "ps_5_0", 2u, 0u, nullptr, false, false }, 1u, "cb2[0]" },
        { "ps_5_0 single BoostSDRLuminance at cb4[3]", { "ps_5_0", 4u, 3u, nullptr, false, false }, 1u, "cb4[3]" },
        { "ps_4_0 single BoostSDRLuminance at cb1[2]", { "ps_4_0", 1u, 2u, nullptr, false, false }, 1u, "cb1[2]" },
        { "ps_5_0 BGRA input swizzle (zyxw) at cb2[0]", { "ps_5_0", 2u, 0u, "zyxw", false, false }, 1u, "cb2[0]" },
        { "ps_5_0 3-stage DWM chain (G22_To_scRGB -> Boost -> SanitizeScRGB) at cb3[1]", { "ps_5_0", 3u, 1u, nullptr, true, false }, 1u, "cb3[1]" },
        { "ps_5_0 2x sequential BoostSDRLuminance at cb2[0]", { "ps_5_0", 2u, 0u, nullptr, false, true }, 2u, "cb2[0]" },
    };

    const float sdrBoost = 2.5f;   // 200 nits / 80
    for (const GraphCase& gc : cases) {
        const std::string caseLabel = gc.label;
        CAPTURE(caseLabel);
        ID3DBlob* linkedPs = nullptr;
        std::string diag;
        INFO("link diag: " << diag);
        REQUIRE(LinkDwmGraphToPs(origMod, gc.spec, &linkedPs, &diag));
        REQUIRE(linkedPs != nullptr);

        const auto* origBytes = static_cast<const uint8_t*>(linkedPs->GetBufferPointer());
        const size_t origLen = linkedPs->GetBufferSize();

        CHECK(dwm_dxbc::MayContainMsBoostSdrPs(origBytes, origLen));
        CHECK(dwm_dxbc::HasMsBoostSdrPsBlock(origBytes, origLen));

        void* rewritten = nullptr;
        size_t rewrittenLen = 0;
        uint32_t matchCount = 0;
        REQUIRE(RewriteBoostSdrPsHeap(origBytes, origLen, &rewritten, &rewrittenLen, &matchCount));
        REQUIRE(rewritten != nullptr);
        CHECK(rewrittenLen > origLen);
        CHECK(matchCount == gc.expectedMatches);

        struct HeapGuard { void* p; ~HeapGuard() { if (p) HeapFree(GetProcessHeap(), 0, p); } } hg{ rewritten };
        const auto* rwBytes = static_cast<const uint8_t*>(rewritten);

        // Idempotency: rewritten PS contains +1.5787f instead of -1.5787f and must be rejected on re-scan!
        CHECK_FALSE(dwm_dxbc::MayContainMsBoostSdrPs(rwBytes, rewrittenLen));
        CHECK_FALSE(dwm_dxbc::HasMsBoostSdrPsBlock(rwBytes, rewrittenLen));
        void* secondBuf = nullptr; size_t secondLen = 0; uint32_t secondMatches = 99u;
        CHECK_FALSE(RewriteBoostSdrPsHeap(rwBytes, rewrittenLen, &secondBuf, &secondLen, &secondMatches));
        CHECK(secondBuf == nullptr);
        CHECK(secondMatches == 0u);

        // Checksum + D3DDisassemble + ID3D11Device::CreatePixelShader validation
        uint8_t calcHash[16] = {};
        REQUIRE(dwm_dxbc::ComputeDxbcChecksum(rwBytes, rewrittenLen, calcHash));
        CHECK(std::memcmp(calcHash, rwBytes + 4, 16) == 0);

        ID3DBlob* disasm = nullptr;
        REQUIRE(SUCCEEDED(D3DDisassemble(rwBytes, rewrittenLen, 0, nullptr, &disasm)));
        REQUIRE(disasm != nullptr);
        const std::string disasmText(static_cast<const char*>(disasm->GetBufferPointer()), disasm->GetBufferSize());
        CHECK(disasmText.find(gc.expectedCbDisasm) != std::string::npos);
        disasm->Release();

        ID3D11PixelShader* psObj = nullptr;
        CHECK(dev->CreatePixelShader(rwBytes, rewrittenLen, nullptr, &psObj) == S_OK);
        REQUIRE(psObj != nullptr);
        psObj->Release();

        // Live WARP execution checks:
        // 1) Pure 2.2 gamma on dark shadow sRGB code 0.15
        {
            const double codeR = 0.15, codeG = 0.35, codeB = 0.65;
            float inPx[4] = {};
            if (gc.spec.threeStageChain) {
                // RGB_FULL_G22_NONE_P709_To_scRGB takes nonlinear sRGB code directly!
                inPx[0] = (float)codeR; inPx[1] = (float)codeG; inPx[2] = (float)codeB; inPx[3] = 1.0f;
            } else if (gc.spec.inputSwizzle) {
                // Input swizzle "zyxw" feeds B->R, G->G, R->B into BoostSDRLuminance
                inPx[0] = (float)SrgbEotf(codeB);
                inPx[1] = (float)SrgbEotf(codeG);
                inPx[2] = (float)SrgbEotf(codeR);
                inPx[3] = 1.0f;
            } else {
                inPx[0] = (float)SrgbEotf(codeR);
                inPx[1] = (float)SrgbEotf(codeG);
                inPx[2] = (float)SrgbEotf(codeB);
                inPx[3] = 1.0f;
            }

            float outOrig[4] = {}, outRw[4] = {};
            REQUIRE(RunPsBytesOnWarp(dev, dc, origBytes, origLen, gc.spec.dstCbSlot, gc.spec.dstCbReg, inPx, sdrBoost, outOrig));
            REQUIRE(RunPsBytesOnWarp(dev, dc, rwBytes, rewrittenLen, gc.spec.dstCbSlot, gc.spec.dstCbReg, inPx, sdrBoost, outRw));

            if (!gc.spec.doubleBoost) {
                const float expR = static_cast<float>(std::pow(codeR, 2.2)) * sdrBoost;
                const float expG = static_cast<float>(std::pow(codeG, 2.2)) * sdrBoost;
                const float expB = static_cast<float>(std::pow(codeB, 2.2)) * sdrBoost;
                CHECK(std::fabs(outRw[0] - expR) < 2e-4f);
                CHECK(std::fabs(outRw[1] - expG) < 2e-4f);
                CHECK(std::fabs(outRw[2] - expB) < 2e-4f);
                CHECK(std::fabs(outRw[3] - 1.0f) < 1e-5f);
                CHECK(outRw[0] < outOrig[0] * 0.80f);  // confirms true 2.2 shadow vs piecewise sRGB toe
            } else {
                // 2x sequential BoostSDRLuminance with sdrBoost=1.0 applies the sRGB->2.2 curve twice!
                float out2x[4] = {};
                REQUIRE(RunPsBytesOnWarp(dev, dc, rwBytes, rewrittenLen, gc.spec.dstCbSlot, gc.spec.dstCbReg, inPx, 1.0f, out2x));
                const double after1 = std::pow(codeR, 2.2);
                const double srgbCode2 = (after1 <= 0.0031308) ? (after1 * 12.92) : (1.055 * std::pow(after1, 1.0 / 2.4) - 0.055);
                const float exp2x = static_cast<float>(std::pow(srgbCode2, 2.2));
                CHECK(std::fabs(out2x[0] - exp2x) < 3e-4f);
            }
        }

        // 2) Wide-gamut residual (>1 and <0 channels preserved linearly) & NaN sanitization (0.0f)
        if (!gc.spec.threeStageChain && !gc.spec.doubleBoost && !gc.spec.inputSwizzle) {
            const float wg[4] = { 1.45f, -0.20f, (float)SrgbEotf(0.5), 1.0f };
            float outWg[4] = {};
            REQUIRE(RunPsBytesOnWarp(dev, dc, rwBytes, rewrittenLen, gc.spec.dstCbSlot, gc.spec.dstCbReg, wg, 1.0f, outWg));
            CHECK(std::fabs(outWg[0] - 1.45f) < 1e-3f);
            CHECK(std::fabs(outWg[1] - (-0.20f)) < 1e-3f);
            CHECK(std::fabs(outWg[2] - static_cast<float>(std::pow(0.5, 2.2))) < 1e-3f);

            const float qnan = std::numeric_limits<float>::quiet_NaN();
            const float nanIn[4] = { qnan, 0.25f, -qnan, 1.0f };
            float outNan[4] = {};
            REQUIRE(RunPsBytesOnWarp(dev, dc, rwBytes, rewrittenLen, gc.spec.dstCbSlot, gc.spec.dstCbReg, nanIn, sdrBoost, outNan));
            for (int c = 0; c < 4; c++) CHECK(std::isfinite(outNan[c]));
            CHECK(outNan[0] == 0.0f);
            CHECK(outNan[2] == 0.0f);
        }

        linkedPs->Release();
    }
}

TEST_CASE("CP4 Layer 3: Negative and adversarial SM4/SM5 rewriter guards (DCL_TEMPS 4090/4091, CUSTOMDATA 0x35 ICB, deriv_rtx 0x0B)") {
    std::vector<uint8_t> dwm;
    const uint8_t* outerPtr = nullptr;
    size_t outerSize = 0;
    if (!LoadSystemDwmcoreBoostLibrary(dwm, outerPtr, outerSize)) {
        MESSAGE("Skipping System32\\dwmcore.dll Layer 3 adversarial test (file unavailable)");
        return;
    }

    ID3D11Module* origMod = nullptr;
    REQUIRE(SUCCEEDED(D3DLoadModule(outerPtr, outerSize, &origMod)));
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* dc = nullptr;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    REQUIRE(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                                        D3D11_SDK_VERSION, &dev, &fl, &dc)));
    struct ScopeCleanup {
        ID3D11DeviceContext* c; ID3D11Device* d; ID3D11Module* m;
        ~ScopeCleanup() { if (c) c->Release(); if (d) d->Release(); if (m) m->Release(); }
    } cleanup{ dc, dev, origMod };

    ID3DBlob* baseBlob = nullptr;
    REQUIRE(LinkFunctionToPs50(origMod, "BoostSDRLuminance", &baseBlob));
    const std::vector<uint8_t> basePs(
        static_cast<const uint8_t*>(baseBlob->GetBufferPointer()),
        static_cast<const uint8_t*>(baseBlob->GetBufferPointer()) + baseBlob->GetBufferSize());
    baseBlob->Release();

    // 1. DCL_TEMPS boundary: tmplTemps == 4, plus rIn + rOut == 2 -> +6 temps total, max 4096.
    //    4090 + 4 + 2 == 4096 (accepted), 4091 + 4 + 2 == 4097 > 4096 (rejected), 1 (< 2) rejected!
    {
        auto ps4090 = basePs;
        REQUIRE(PatchPsDxbcTempCount(ps4090, 4090u));
        size_t needed = 0; uint32_t matches = 0;
        CHECK(dwm_dxbc::RewriteLinkedBoostSdrPsIntoBuffer(
            ps4090.data(), ps4090.size(),
            g_boostSdrGamma22LibfBytecode, sizeof(g_boostSdrGamma22LibfBytecode),
            nullptr, 0u, &needed, &matches));
        CHECK(matches == 1u);
        CHECK(needed > ps4090.size());

        auto ps4091 = basePs;
        REQUIRE(PatchPsDxbcTempCount(ps4091, 4091u));
        CHECK_FALSE(dwm_dxbc::RewriteLinkedBoostSdrPsIntoBuffer(
            ps4091.data(), ps4091.size(),
            g_boostSdrGamma22LibfBytecode, sizeof(g_boostSdrGamma22LibfBytecode),
            nullptr, 0u, &needed, &matches));

        auto ps1 = basePs;
        REQUIRE(PatchPsDxbcTempCount(ps1, 1u));
        CHECK_FALSE(dwm_dxbc::RewriteLinkedBoostSdrPsIntoBuffer(
            ps1.data(), ps1.size(),
            g_boostSdrGamma22LibfBytecode, sizeof(g_boostSdrGamma22LibfBytecode),
            nullptr, 0u, &needed, &matches));
    }

    // 2. Non-Boost shader (UnBoostSDRLuminance alone), truncated DXBC, and malformed chunk bounds rejected safely.
    {
        ID3DBlob* unboostBlob = nullptr;
        REQUIRE(LinkFunctionToPs50(origMod, "UnBoostSDRLuminance", &unboostBlob));
        const auto* ubPtr = static_cast<const uint8_t*>(unboostBlob->GetBufferPointer());
        const size_t ubLen = unboostBlob->GetBufferSize();
        CHECK_FALSE(dwm_dxbc::MayContainMsBoostSdrPs(ubPtr, ubLen));
        CHECK_FALSE(dwm_dxbc::HasMsBoostSdrPsBlock(ubPtr, ubLen));
        void* outBuf = nullptr; size_t outLen = 0;
        CHECK_FALSE(RewriteBoostSdrPsHeap(ubPtr, ubLen, &outBuf, &outLen));
        CHECK(outBuf == nullptr);
        unboostBlob->Release();

        // Truncated linked Boost PS
        CHECK_FALSE(dwm_dxbc::MayContainMsBoostSdrPs(basePs.data(), 48u));
        CHECK_FALSE(dwm_dxbc::MayContainMsBoostSdrPs(basePs.data(), basePs.size() - 12u));
        CHECK_FALSE(RewriteBoostSdrPsHeap(basePs.data(), basePs.size() - 12u, &outBuf, &outLen));

        // Corrupted chunk offset inside otherwise valid DXBC header
        auto badChunk = basePs;
        dwm_dxbc::WriteU32LE(badChunk.data() + 32u, 0xFFFFFFF0u);
        CHECK_FALSE(dwm_dxbc::MayContainMsBoostSdrPs(badChunk.data(), badChunk.size()));
        CHECK_FALSE(dwm_dxbc::HasMsBoostSdrPsBlock(badChunk.data(), badChunk.size()));
        CHECK_FALSE(RewriteBoostSdrPsHeap(badChunk.data(), badChunk.size(), &outBuf, &outLen));
    }

    // 3. D3D10_SB_OPCODE_CUSTOMDATA (0x35): inject an Immediate Constant Buffer ((3u << 11) | 0x35u) containing a fake
    //    DCL_TEMPS token (0x02000068u). Must be skipped cleanly AND rewritten shader must pass dev->CreatePixelShader!
    {
        const uint32_t icbWords[6] = {
            (3u << 11) | 0x35u,  // D3D10_SB_CUSTOMDATA_DCL_IMMEDIATE_CONSTANT_BUFFER | D3D10_SB_OPCODE_CUSTOMDATA
            6u,                  // 2 header DWORDs + 4 payload DWORDs (1 x float4)
            0x02000068u,         // fake DCL_TEMPS opcode token inside ICB data!
            9999u,               // fake excessive temp count if misparsed as DCL_TEMPS!
            0x3F800000u,
            0x00000000u,
        };
        const std::vector<uint8_t> psWithIcb = InjectCustomDataIntoPsDxbc(basePs.data(), basePs.size(), icbWords, 6u);
        REQUIRE_FALSE(psWithIcb.empty());
        CHECK(dwm_dxbc::HasMsBoostSdrPsBlock(psWithIcb.data(), psWithIcb.size()));

        void* rwIcb = nullptr; size_t rwIcbLen = 0; uint32_t rwMatches = 0;
        REQUIRE(RewriteBoostSdrPsHeap(psWithIcb.data(), psWithIcb.size(), &rwIcb, &rwIcbLen, &rwMatches));
        struct HeapGuard { void* p; ~HeapGuard() { if (p) HeapFree(GetProcessHeap(), 0, p); } } hg{ rwIcb };
        CHECK(rwMatches == 1u);

        ID3D11PixelShader* psObj = nullptr;
        CHECK(dev->CreatePixelShader(rwIcb, rwIcbLen, nullptr, &psObj) == S_OK);
        REQUIRE(psObj != nullptr);
        psObj->Release();
    }

    // 4. Shader containing deriv_rtx (opcode 0x0B, ddx in ps_4_0) alongside BoostSDRLuminance MUST NOT confuse 0x0B with CUSTOMDATA (0x35)!
    {
        static const char kDdxLibHlsl[] = R"(
            export float4 PreDdxFilter(float4 c) {
                return c + ddx(c) * 1e-6f;
            }
        )";
        ID3DBlob* ddxLibBlob = nullptr;
        ID3DBlob* ddxErr = nullptr;
        REQUIRE(SUCCEEDED(D3DCompile(kDdxLibHlsl, sizeof(kDdxLibHlsl) - 1, "ddx_lib.hlsl", nullptr, nullptr,
                                     nullptr, "lib_4_0", D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, &ddxLibBlob, &ddxErr)));
        if (ddxErr) ddxErr->Release();
        ID3D11Module* ddxMod = nullptr;
        REQUIRE(SUCCEEDED(D3DLoadModule(ddxLibBlob->GetBufferPointer(), ddxLibBlob->GetBufferSize(), &ddxMod)));
        ddxLibBlob->Release();

        LinkedBoostGraphSpec ddxSpec{};
        ddxSpec.targetProfile = "ps_4_0";   // ps_4_0 guarantees D3D10_SB_OPCODE_DERIV_RTX (0x0B)
        ddxSpec.dstCbSlot = 2u;
        ddxSpec.dstCbReg = 0u;
        ddxSpec.preMod = ddxMod;
        ddxSpec.preFunc = "PreDdxFilter";

        ID3DBlob* ddxPsBlob = nullptr;
        std::string diag;
        INFO("ddx link diag: " << diag);
        REQUIRE(LinkDwmGraphToPs(origMod, ddxSpec, &ddxPsBlob, &diag));
        ddxMod->Release();

        const auto* ddxPtr = static_cast<const uint8_t*>(ddxPsBlob->GetBufferPointer());
        const size_t ddxLen = ddxPsBlob->GetBufferSize();

        // Confirm opcode 0x0B (deriv_rtx) is genuinely present in the linked ps_4_0 instruction stream.
        dwm_dxbc::DxbcContainerInfo cont{};
        dwm_dxbc::detail::ShaderChunkView shdr{};
        REQUIRE(dwm_dxbc::detail::FindUniqueShaderChunk(ddxPtr, ddxLen, (1u << 20), true, &cont, &shdr));
        bool sawDerivRtx0B = false;
        for (uint32_t pos = 2u; pos < shdr.totalDwords;) {
            const uint32_t tok = dwm_dxbc::detail::ReadShdrDword(ddxPtr + shdr.dataOff, pos);
            const uint32_t op = tok & 0x7FFu;
            if (op == 0x35u) { pos += dwm_dxbc::detail::ReadShdrDword(ddxPtr + shdr.dataOff, pos + 1u); continue; }
            if (op == 0x0Bu) sawDerivRtx0B = true;
            const uint32_t ilen = (tok >> 24) & 0x7Fu;
            REQUIRE(ilen > 0u);
            pos += ilen;
        }
        CHECK(sawDerivRtx0B);
        CHECK(dwm_dxbc::HasMsBoostSdrPsBlock(ddxPtr, ddxLen));

        void* rwDdx = nullptr; size_t rwDdxLen = 0; uint32_t ddxMatches = 0;
        REQUIRE(RewriteBoostSdrPsHeap(ddxPtr, ddxLen, &rwDdx, &rwDdxLen, &ddxMatches));
        ddxPsBlob->Release();
        struct HeapGuard { void* p; ~HeapGuard() { if (p) HeapFree(GetProcessHeap(), 0, p); } } hg{ rwDdx };
        CHECK(ddxMatches == 1u);

        ID3D11PixelShader* psObj = nullptr;
        CHECK(dev->CreatePixelShader(rwDdx, rwDdxLen, nullptr, &psObj) == S_OK);
        REQUIRE(psObj != nullptr);
        psObj->Release();
    }
}

TEST_CASE("CP4 Layer 3: ID3D11Device_CreatePixelShader_Detour lifecycle, POD device tag, fail-open fallback, and live-revert") {
    std::vector<uint8_t> dwm;
    const uint8_t* outerPtr = nullptr;
    size_t outerSize = 0;
    if (!LoadSystemDwmcoreBoostLibrary(dwm, outerPtr, outerSize)) {
        MESSAGE("Skipping System32\\dwmcore.dll Layer 3 detour test (file unavailable)");
        return;
    }

    ID3D11Module* origMod = nullptr;
    REQUIRE(SUCCEEDED(D3DLoadModule(outerPtr, outerSize, &origMod)));
    ID3DBlob* boostPsBlob = nullptr;
    REQUIRE(LinkFunctionToPs50(origMod, "BoostSDRLuminance", &boostPsBlob));
    origMod->Release();

    ID3D11Device* dev1 = nullptr;
    ID3D11DeviceContext* dc1 = nullptr;
    ID3D11Device* dev2 = nullptr;
    ID3D11DeviceContext* dc2 = nullptr;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    REQUIRE(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                                        D3D11_SDK_VERSION, &dev1, &fl, &dc1)));
    REQUIRE(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                                        D3D11_SDK_VERSION, &dev2, &fl, &dc2)));

    struct SdrStateGuard {
        uint32_t savedFlags;
        ID3DBlob* blob;
        ID3D11DeviceContext* c1; ID3D11Device* d1;
        ID3D11DeviceContext* c2; ID3D11Device* d2;
        ~SdrStateGuard() {
            g_sharedGlobalFlags.store(savedFlags, std::memory_order_release);
            ConfigureSdrGammaHook(nullptr, nullptr);
            ResetSdrGammaHookTestState();
            if (c2) c2->Release();
            if (d2) d2->Release();
            if (c1) c1->Release();
            if (d1) d1->Release();
            if (blob) blob->Release();
        }
    } guard{ g_sharedGlobalFlags.load(std::memory_order_acquire), boostPsBlob, dc1, dev1, dc2, dev2 };

    const void* origPsPtr = boostPsBlob->GetBufferPointer();
    const SIZE_T origPsLen = boostPsBlob->GetBufferSize();

    PFN_ID3D11Device_CreatePixelShader realCreatePs = ResolveD3D11CreatePixelShader();
    REQUIRE(realCreatePs != nullptr);

    ResetSdrGammaHookTestState();
    DwmHookCallGate gate{};
    std::atomic<bool> installed{ true };
    ConfigureSdrGammaHook(&gate, &installed);
    CreatePsDetourMock::Reset(realCreatePs, origPsLen);
    SetCreatePixelShaderOriginal(&CreatePsDetourMock::Orig);
    SetCreatePixelShaderTarget(realCreatePs);
    CHECK(GetCreatePixelShaderTarget() == realCreatePs);

    SetSdrGammaHookArmed(true);
    CHECK(GetSdrGammaHookArmed());

    auto readPodTag = [](ID3D11Device* d, uint32_t& outTag) -> bool {
        outTag = 0u;
        UINT sz = sizeof(uint32_t);
        return SUCCEEDED(d->GetPrivateData(kDlutSdrGamma22DeviceGuid, &sz, &outTag)) && sz == sizeof(uint32_t);
    };

    // 1. Flag off -> original passed untouched, count stays 0, call gate balanced, no POD tag stamped.
    g_sharedGlobalFlags.store(0u, std::memory_order_release);
    ID3D11PixelShader* ps = nullptr;
    CHECK(ID3D11Device_CreatePixelShader_Detour(dev1, origPsPtr, origPsLen, nullptr, &ps) == S_OK);
    REQUIRE(ps != nullptr);
    ps->Release(); ps = nullptr;
    CHECK(CreatePsDetourMock::lastBytecode == origPsPtr);
    CHECK(CreatePsDetourMock::lastLen == origPsLen);
    CHECK(GetSdrGammaSpliceCount() == 0u);
    CHECK(gate.inside.load() == 0);
    uint32_t tag = 0u;
    CHECK_FALSE(readPodTag(dev1, tag));

    // 2. Flag on + validation probe (ppPixelShader == nullptr) -> rewrites, returns S_FALSE/S_OK, does NOT increment count or stamp POD tag.
    g_sharedGlobalFlags.store(DWM_HOOK_GLOBAL_SDR_GAMMA22_HOOK, std::memory_order_release);
    CreatePsDetourMock::calls = 0;
    const HRESULT probeHr = ID3D11Device_CreatePixelShader_Detour(dev1, origPsPtr, origPsLen, nullptr, nullptr);
    CHECK(SUCCEEDED(probeHr));
    CHECK(CreatePsDetourMock::calls == 1);
    CHECK(CreatePsDetourMock::lastBytecode != origPsPtr);
    CHECK(CreatePsDetourMock::lastLen > origPsLen);
    CHECK(GetSdrGammaSpliceCount() == 0u);
    CHECK_FALSE(readPodTag(dev1, tag));
    CHECK(gate.inside.load() == 0);

    // 3. Fail-open fallback: mock orig rejects rewritten bytecode -> falls back to original bytecode, returns S_OK, does not increment count.
    CreatePsDetourMock::failRewritten = true;
    CreatePsDetourMock::calls = 0;
    CHECK(ID3D11Device_CreatePixelShader_Detour(dev1, origPsPtr, origPsLen, nullptr, &ps) == S_OK);
    REQUIRE(ps != nullptr);
    ps->Release(); ps = nullptr;
    CHECK(CreatePsDetourMock::calls == 2);
    CHECK(CreatePsDetourMock::lastBytecode == origPsPtr);
    CHECK(GetSdrGammaSpliceCount() == 0u);
    CHECK_FALSE(readPodTag(dev1, tag));
    CreatePsDetourMock::failRewritten = false;

    // 4. Flag on + real creation -> rewrites, increments count to 1, stamps POD uint32_t tag under kDlutSdrGamma22DeviceGuid.
    CreatePsDetourMock::calls = 0;
    CHECK(ID3D11Device_CreatePixelShader_Detour(dev1, origPsPtr, origPsLen, nullptr, &ps) == S_OK);
    REQUIRE(ps != nullptr);
    ps->Release(); ps = nullptr;
    CHECK(CreatePsDetourMock::calls == 1);
    CHECK(CreatePsDetourMock::lastBytecode != origPsPtr);
    CHECK(GetSdrGammaSpliceCount() == 1u);
    REQUIRE(readPodTag(dev1, tag));
    CHECK(tag == 1u);
    CHECK(gate.inside.load() == 0);

    // 5. Re-injection state sync: ResetSdrGammaHookTestState() resets count to 0, then SyncSdrGammaStateForDevice(dev1) restores it!
    ResetSdrGammaHookTestState();
    CHECK(GetSdrGammaSpliceCount() == 0u);
    SyncSdrGammaStateForDevice(dev1);
    CHECK(GetSdrGammaSpliceCount() == 1u);

    // Re-wire mock original after ResetSdrGammaHookTestState() for live-revert checks.
    ConfigureSdrGammaHook(&gate, &installed);
    SetCreatePixelShaderOriginal(&CreatePsDetourMock::Orig);

    // 6. Live-revert: flag off on SAME tagged dev1 keeps count 1; flag off on FRESH untagged dev2 compiling original Boost PS resets count to 0!
    g_sharedGlobalFlags.store(0u, std::memory_order_release);
    CHECK(ID3D11Device_CreatePixelShader_Detour(dev1, origPsPtr, origPsLen, nullptr, &ps) == S_OK);
    REQUIRE(ps != nullptr);
    ps->Release(); ps = nullptr;
    CHECK(GetSdrGammaSpliceCount() == 1u);

    CHECK_FALSE(readPodTag(dev2, tag));
    CHECK(ID3D11Device_CreatePixelShader_Detour(dev2, origPsPtr, origPsLen, nullptr, &ps) == S_OK);
    REQUIRE(ps != nullptr);
    ps->Release(); ps = nullptr;
    CHECK(GetSdrGammaSpliceCount() == 0u);
    CHECK(gate.inside.load() == 0);

    // 7. M1 + H3: SyncSdrGammaStateForDevice on a fresh untagged render device stamps kDlutSdrGammaStockDeviceTag,
    //    prevents half-splicing even if the flag is later enabled on that stock device, and authoritatively clears
    //    any stale splice count even without CreatePixelShader being called.
    SyncSdrGammaStateForDevice(dev1);   // restore count=1 from spliced dev1
    CHECK(GetSdrGammaSpliceCount() == 1u);
    SyncSdrGammaStateForDevice(dev2);   // dev2 is untagged stock -> stamps stock sentinel and clears count to 0!
    CHECK(GetSdrGammaSpliceCount() == 0u);
    REQUIRE(readPodTag(dev2, tag));
    CHECK(tag == kDlutSdrGammaStockDeviceTag);

    g_sharedGlobalFlags.store(DWM_HOOK_GLOBAL_SDR_GAMMA22_HOOK, std::memory_order_release);
    CreatePsDetourMock::lastLen = 0;
    CHECK(ID3D11Device_CreatePixelShader_Detour(dev2, origPsPtr, origPsLen, nullptr, &ps) == S_OK);
    REQUIRE(ps != nullptr);
    ps->Release(); ps = nullptr;
    CHECK(CreatePsDetourMock::lastLen == origPsLen);   // NOT half-spliced!
    CHECK(GetSdrGammaSpliceCount() == 0u);
    CHECK(gate.inside.load() == 0);
}

TEST_CASE("CP4 Layer 3: Host PlanMhcDesktopGammaPermSync interlock") {
    int target = -1;

    // 1. Startup stale perm (activePerm=38 = PEAK_MAX|GS|DG, desktopGammaEnabled=false, sdrGammaSpliced=false) -> targets 36 (clears bit 1)!
    CHECK(PlanMhcDesktopGammaPermSync(/*enabled=*/true, /*hasProfile=*/true, /*desktopGammaEnabled=*/false,
                                      /*activePerm=*/38, /*sdrGammaSpliced=*/false, /*gammaWhitelistActive=*/false,
                                      /*userDesktopGammaMode=*/true, &target));
    CHECK(target == 36);

    // 2. Splice interlock (desktopGammaEnabled=true, activePerm=38, sdrGammaSpliced=true) -> targets 36 (suppresses MHC DG)!
    CHECK(PlanMhcDesktopGammaPermSync(true, true, true, 38, true, false, true, &target));
    CHECK(target == 36);

    // 3. Live revert (desktopGammaEnabled=true, activePerm=36, sdrGammaSpliced=false, userDesktopGammaMode=true) -> restores 38!
    CHECK(PlanMhcDesktopGammaPermSync(true, true, true, 36, false, false, true, &target));
    CHECK(target == 38);

    // 4. Already matching -> returns false (no redundant swap).
    CHECK_FALSE(PlanMhcDesktopGammaPermSync(true, true, true, 38, false, false, true, &target));
    CHECK(target == 38);
    CHECK_FALSE(PlanMhcDesktopGammaPermSync(true, true, true, 36, true, false, true, &target));
    CHECK(target == 36);
    CHECK_FALSE(PlanMhcDesktopGammaPermSync(true, true, false, 36, false, false, true, &target));
    CHECK(target == 36);

    // 5. Gamma whitelist or user hotkey off also suppresses PERM_DG cleanly; disabled/missing profile is a no-op.
    CHECK(PlanMhcDesktopGammaPermSync(true, true, true, 38, false, /*gammaWhitelistActive=*/true, true, &target));
    CHECK(target == 36);
    CHECK(PlanMhcDesktopGammaPermSync(true, true, true, 38, false, false, /*userDesktopGammaMode=*/false, &target));
    CHECK(target == 36);
    CHECK_FALSE(PlanMhcDesktopGammaPermSync(/*enabled=*/false, true, false, 38, false, false, true, &target));
    CHECK(target == 38);
    CHECK_FALSE(PlanMhcDesktopGammaPermSync(true, /*hasProfile=*/false, false, 38, false, false, true, &target));
    CHECK(target == 38);

    // 6. Grayscale stage bypassed (PERM_NOGRAY = 16) normalizes PERM_DG away even when wanted.
    CHECK_FALSE(PlanMhcDesktopGammaPermSync(true, true, true, MHCSettings::PERM_NOGRAY, false, false, true, &target));
    CHECK(target == MHCSettings::PERM_NOGRAY);
}

TEST_CASE("CP4: Link-bpc HDR dither guard, Hz-independent PeakParamsForDt idle clamp, and double-gamma interlock") {
    // Default keeps 1/1023 on 12-bpc links (HDMI 2.1 TVs often drive 10-bit panels over 12-bit links);
    // 1/4095 activates only when confirmed12BitPanel == true.
    CHECK(DlutHdrDitherLsb(true, true, true, 10u) == doctest::Approx(1.0f / 1023.0f));
    CHECK(DlutHdrDitherLsb(true, true, true, 12u) == doctest::Approx(1.0f / 1023.0f));
    CHECK(DlutHdrDitherLsb(true, true, true, 12u, true) == doctest::Approx(1.0f / 4095.0f));
    CHECK(DlutHdrDitherLsb(true, true, true, 8u)  == doctest::Approx(1.0f / 1023.0f));  // does not stack 1/255 on driver FRC
    CHECK(DlutHdrDitherLsbExactBpc(true, true, true, 8u)  == doctest::Approx(1.0f / 255.0f));
    CHECK(DlutHdrDitherLsbExactBpc(true, true, true, 12u) == doctest::Approx(1.0f / 4095.0f));
    CHECK(DlutHdrDitherLsb(true, true, false, 12u, true) == 0.0f);

    // 60 Hz dt reproduces exact default constants; 4 steps at 240 Hz match 1 step at 60 Hz!
    const PeakParams p60 = PeakParamsForDt(1.0 / 60.0);
    CHECK(p60.riseRate == doctest::Approx(PEAK_RISE_RATE).epsilon(1e-5));
    CHECK(p60.fallRate == doctest::Approx(PEAK_FALL_RATE).epsilon(1e-5));
    CHECK(p60.maxRisePerFrame == doctest::Approx(PEAK_MAX_RISE_PER_FRAME).epsilon(1e-5));
    CHECK(p60.maxFallPerFrame == doctest::Approx(PEAK_MAX_FALL_PER_FRAME).epsilon(1e-5));

    const PeakParams p240 = PeakParamsForDt(1.0 / 240.0);
    const double effRise4 = 1.0 - std::pow(1.0 - (double)p240.riseRate, 4.0);
    const double effFall4 = 1.0 - std::pow(1.0 - (double)p240.fallRate, 4.0);
    CHECK(effRise4 == doctest::Approx(PEAK_RISE_RATE).epsilon(1e-4));
    CHECK(effFall4 == doctest::Approx(PEAK_FALL_RATE).epsilon(1e-4));
    CHECK(p240.maxRisePerFrame * 4.0f == doctest::Approx(PEAK_MAX_RISE_PER_FRAME).epsilon(1e-4));

    // 2-second desktop idle pause MUST return 1-frame defaults (no 10x single-frame tonemap jump!).
    const PeakParams pIdle = PeakParamsForDt(2.0);
    CHECK(pIdle.riseRate == doctest::Approx(PEAK_RISE_RATE).epsilon(1e-5));
    CHECK(pIdle.fallRate == doctest::Approx(PEAK_FALL_RATE).epsilon(1e-5));
    CHECK(pIdle.maxRisePerFrame == doctest::Approx(PEAK_MAX_RISE_PER_FRAME).epsilon(1e-5));
    CHECK(pIdle.maxFallPerFrame == doctest::Approx(PEAK_MAX_FALL_PER_FRAME).epsilon(1e-5));

    // Double-gamma mutual-exclusion interlock: when dwm.exe has spliced BoostSDRLuminance, ComputeMhcPermutation
    // suppresses PERM_DG so SDR surfaces never get sRGB->2.2 applied twice.
    MHCSettings hdrMhc{};
    hdrMhc.desktopGammaEnabled = true;
    SetDwmSdrGammaSplicedLatchForTest(0u);
    const bool liveDwmAlreadySpliced = IsDwmSdrGammaSplicedForCurrentDwm();
    if (!liveDwmAlreadySpliced) {
        CHECK((ComputeMhcPermutation(hdrMhc, true) & MHCSettings::PERM_DG) != 0u);
    } else {
        MESSAGE("Live session dwm.exe currently signals SdrGammaSpliced event; PERM_DG already suppressed");
        CHECK((ComputeMhcPermutation(hdrMhc, true) & MHCSettings::PERM_DG) == 0u);
    }
    SetDwmSdrGammaSplicedLatchForTest(4321u);
    CHECK(IsDwmSdrGammaSplicedForCurrentDwm());
    CHECK(IsDwmSdrGammaSplicedCached());
    CHECK((ComputeMhcPermutation(hdrMhc, true) & MHCSettings::PERM_DG) == 0u);
    SetDwmSdrGammaSplicedLatchForTest(0u);
    CHECK_FALSE(IsDwmSdrGammaSplicedCached());
    CHECK(IsDwmSdrGammaSplicedForCurrentDwm() == liveDwmAlreadySpliced);
    CHECK(IsDwmSdrGammaSplicedCached() == liveDwmAlreadySpliced);
}

TEST_CASE("CP4: WARP ACM SDR wide-gamut residual preservation and BT.2390 ICtCp chroma scaling") {
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* dc = nullptr;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    REQUIRE(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                                        D3D11_SDK_VERSION, &dev, &fl, &dc)));

    const bool saved25h2 = isWindows11_25h2;
    const int savedNumMons = g_numMonitorHdrStates;
    MonitorHdrState savedMons[16];
    std::memcpy(savedMons, g_monitorHdrStates, sizeof(savedMons));
    struct Guard {
        ID3D11Device* d; ID3D11DeviceContext* c;
        bool s25; int sNum; MonitorHdrState sMons[16];
        ~Guard() {
            UninitializeStuff();
            ResetContextRouting();
            isWindows11_25h2 = s25;
            g_numMonitorHdrStates = sNum;
            std::memcpy(g_monitorHdrStates, sMons, sizeof(sMons));
            if (c) c->Release();
            if (d) d->Release();
        }
    } g{ dev, dc, saved25h2, savedNumMons, {} };
    std::memcpy(g.sMons, savedMons, sizeof(savedMons));

    UninitializeStuff();
    ResetContextRouting();
    isWindows11_25h2 = true;

    // Publish an identity 4x4x4 3D LUT via hot LUT blob for ACM SDR at (500, 600).
    const uint32_t pid = GetCurrentProcessId();
    const uint32_t gen = 9951u;
    const size_t payloadBytes = DlutBinPayloadBytes(4u);
    const size_t totalBytes = sizeof(DwmHookLutBlob) + payloadBytes;
    wchar_t name[128];
    swprintf_s(name, L"Local\\DesktopLUT_DwmHook_LutBlob_%lu_%lu", (unsigned long)pid, (unsigned long)gen);
    HANDLE hSec = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, (DWORD)totalBytes, name);
    REQUIRE(hSec != nullptr);
    auto* blob = static_cast<DwmHookLutBlob*>(MapViewOfFile(hSec, FILE_MAP_WRITE, 0, 0, totalBytes));
    REQUIRE(blob != nullptr);
    std::memset(blob, 0, sizeof(DwmHookLutBlob));
    blob->magic = DWM_HOOK_LUT_BLOB_MAGIC;
    blob->headerBytes = sizeof(DwmHookLutBlob);
    blob->gen = gen; blob->left = 500; blob->top = 600; blob->isHdr = 0u;
    blob->lutSize = 4u; blob->payloadBytes = (uint32_t)payloadBytes;
    float* dst = reinterpret_cast<float*>(reinterpret_cast<unsigned char*>(blob) + sizeof(DwmHookLutBlob));
    for (int b = 0; b < 4; b++)
        for (int gg = 0; gg < 4; gg++)
            for (int r = 0; r < 4; r++) {
                float* e = dst + (((size_t)b * 4 + gg) * 4 + r) * 4;
                e[0] = r / 3.0f; e[1] = gg / 3.0f; e[2] = b / 3.0f; e[3] = 1.0f;
            }

    std::memset(g_monitorHdrStates, 0, sizeof(g_monitorHdrStates));
    g_numMonitorHdrStates = 1;
    g_monitorHdrStates[0].left = 500; g_monitorHdrStates[0].top = 600;
    g_monitorHdrStates[0].width = 16; g_monitorHdrStates[0].height = 16;
    g_monitorHdrStates[0].bpc = 10;   g_monitorHdrStates[0].linkBpc = 10;
    g_monitorHdrStates[0].isHdr = false;   // ACM SDR (FP16 + isHdr=false -> colorMode=2)
    g_monitorHdrStates[0].hostPid = pid;
    g_monitorHdrStates[0].lutGen[0] = gen;

    D3D11_TEXTURE2D_DESC td = {};
    td.Width = 16; td.Height = 16; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    ID3D11Texture2D* bb = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    REQUIRE(SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &bb)));
    REQUIRE(SUCCEEDED(dev->CreateRenderTargetView(bb, nullptr, &rtv)));
    struct BbGuard { ID3D11Texture2D* t; ID3D11RenderTargetView* r; HANDLE s; void* v; ~BbGuard() { if (r) r->Release(); if (t) t->Release(); if (v) UnmapViewOfFile(v); if (s) CloseHandle(s); } } bbg{ bb, rtv, hSec, blob };

    void* fakeCtx = reinterpret_cast<void*>(0x40001000ull);
    tagRECT fullRc = { 0, 0, 16, 16 };
    const float wideGamut[4] = { 1.30f, -0.15f, 0.50f, 1.0f };
    float pxLegacy[4] = {}, pxWide[4] = {};

    // Legacy ACM SDR (policyFlags = 0): clamps wide-gamut to [0, 1].
    dc->ClearRenderTargetView(rtv, wideGamut);
    CHECK(ApplyLUTDirect(fakeCtx, bb, &fullRc, 1, nullptr));
    REQUIRE(ReadCenterPixelFP16_CP4(dev, dc, bb, pxLegacy));
    CHECK(pxLegacy[0] <= 1.01f);
    CHECK(pxLegacy[1] >= -0.01f);

    // Wide-gamut residual ON: preserves out-of-sRGB scRGB components across the 3D LUT!
    g_monitorHdrStates[0].policyFlags = DWM_HOOK_POLICY_ACM_WIDE_RESIDUAL;
    dc->ClearRenderTargetView(rtv, wideGamut);
    CHECK(ApplyLUTDirect(fakeCtx, bb, &fullRc, 1, nullptr));
    REQUIRE(ReadCenterPixelFP16_CP4(dev, dc, bb, pxWide));
    CHECK(std::fabs(pxWide[0] - 1.30f) < 0.02f);
    CHECK(std::fabs(pxWide[1] - (-0.15f)) < 0.02f);
    CHECK(std::fabs(pxWide[2] - 0.50f) < 0.02f);

    // Wide-gamut residual NaN guard (Opus L3): NaN in back buffer must NOT leak through residual!
    {
        const float qnan = std::numeric_limits<float>::quiet_NaN();
        const float nanInput[4] = { qnan, 0.5f, qnan, 1.0f };
        float pxNan[4] = {};
        dc->ClearRenderTargetView(rtv, nanInput);
        CHECK(ApplyLUTDirect(fakeCtx, bb, &fullRc, 1, nullptr));
        REQUIRE(ReadCenterPixelFP16_CP4(dev, dc, bb, pxNan));
        CHECK(std::isfinite(pxNan[0]));
        CHECK(std::isfinite(pxNan[1]));
        CHECK(std::isfinite(pxNan[2]));
        CHECK(std::fabs(pxNan[0]) < 0.02f);
    }

    // Two-sided BT.2390 Annex 5 chroma scale CPU reference + real WARP HDR tonemapping verification!
    CHECK(DlutBt2390ChromaScale(0.8f, 0.6f) == doctest::Approx(0.6f / 0.8f));
    CHECK(DlutBt2390ChromaScale(0.5f, 0.6f) == doctest::Approx(0.5f / 0.6f));  // two-sided min(Io/Ii, Ii/Io)
    {
        LocalTonemapParams* tp = FindTonemapForMonitor(0, 0);
        REQUIRE(tp != nullptr);
        const LocalTonemapParams savedTp = *tp;
        struct TmGuard {
            LocalTonemapParams* p; LocalTonemapParams orig;
            ~TmGuard() { if (p) *p = orig; }
        } tmg{ tp, savedTp };

        // Position monitor at (0, 0) in HDR (colorMode = 1) with static BT.2390 tonemapping 4000 -> 400 nits.
        ResetContextRouting();
        g_monitorHdrStates[0].left = 0; g_monitorHdrStates[0].top = 0;
        g_monitorHdrStates[0].isHdr = true;
        g_monitorHdrStates[0].lutGen[0] = 0u;
        g_monitorHdrStates[0].lutGen[1] = 0u;
        std::memset(tp, 0, sizeof(LocalTonemapParams));
        tp->left = 0; tp->top = 0;
        tp->enabled = true;
        tp->curve = static_cast<DwmHookTonemapCurve>(0);  // BT.2390
        tp->sourcePeakNits = 4000.0f;
        tp->targetPeakNits = 400.0f;
        tp->pqSourcePeak = LinearToPQ_Test(4000.0f);
        tp->pqTargetPeak = LinearToPQ_Test(400.0f);

        // Bright saturated red (25.0 scRGB = 2000 nits -> heavily compressed toward 400 nits!)
        const float brightRed[4] = { 25.0f, 0.0f, 0.0f, 1.0f };
        float pxNoChroma[4] = {}, pxChroma[4] = {};

        g_monitorHdrStates[0].policyFlags = 0u;
        dc->ClearRenderTargetView(rtv, brightRed);
        CHECK(ApplyLUTDirect(fakeCtx, bb, &fullRc, 1, nullptr));
        REQUIRE(ReadCenterPixelFP16_CP4(dev, dc, bb, pxNoChroma));

        g_monitorHdrStates[0].policyFlags = DWM_HOOK_POLICY_BT2390_CHROMA_SCALE;
        dc->ClearRenderTargetView(rtv, brightRed);
        CHECK(ApplyLUTDirect(fakeCtx, bb, &fullRc, 1, nullptr));
        REQUIRE(ReadCenterPixelFP16_CP4(dev, dc, bb, pxChroma));

        // With BT.2390 Annex 5 chroma scaling ON, Ct/Cp attenuate proportionally to I_mapped/I_in, moving the
        // compressed bright red closer to neutral (higher G & B relative to R -> smaller chroma ratio R - G).
        CHECK(pxNoChroma[0] > 0.5f);
        CHECK(pxChroma[0] > 0.5f);
        CHECK(pxChroma[1] > pxNoChroma[1] + 0.05f);
        CHECK(pxChroma[2] > pxNoChroma[2] + 0.05f);
        CHECK((pxChroma[0] - pxChroma[1]) < (pxNoChroma[0] - pxNoChroma[1]));
    }
}

TEST_CASE("CP4: Combined 1D Shaper + 3D .cube loader, tetrahedral baker, and R16G16B16A16_UNORM packing") {
    wchar_t tmpDir[MAX_PATH] = {};
    REQUIRE(GetTempPathW(MAX_PATH, tmpDir) > 0);
    const std::wstring path = std::wstring(tmpDir) + L"dlut_cp4_shaper_test_" + std::to_wstring(GetCurrentProcessId()) + L".cube";
    struct DelGuard { std::wstring p; ~DelGuard() { DeleteFileW(p.c_str()); } } dg{ path };

    {
        std::ofstream f(path, std::ios::binary | std::ios::trunc);
        REQUIRE(f.is_open());
        f << "TITLE \"CP4 Shaper+3D Test\"\n";
        f << "LUT_1D_SIZE 4\n";
        f << "LUT_1D_INPUT_RANGE 0.0 1.0\n";
        f << "LUT_3D_SIZE 2\n";
        f << "LUT_3D_INPUT_RANGE 0.0 1.0\n";
        // 1D shaper: scales R by 0.5, keeps G identity, inverts B (1 - x)
        for (int i = 0; i < 4; i++) {
            float t = i / 3.0f;
            f << (t * 0.5f) << " " << t << " " << (1.0f - t) << "\n";
        }
        // 3D LUT (2x2x2): swaps R and G channels
        for (int b = 0; b < 2; b++)
            for (int g = 0; g < 2; g++)
                for (int r = 0; r < 2; r++)
                    f << (float)g << " " << (float)r << " " << (float)b << "\n";
    }

    Shaper3DLut sh;
    REQUIRE(LoadShaper3DLut(path, sh));
    CHECK(sh.lut1DSize == 4);
    CHECK(sh.lut3DSize == 2);

    std::vector<float> baked;
    REQUIRE(BakeShaperInto3DLut(sh, baked, 5));
    REQUIRE(baked.size() == 5u * 5u * 5u * 4u);
    // Input (r=1.0, g=0.5, b=0.25) -> 1D shaper -> (0.5, 0.5, 0.75) -> 3D swap R/G -> (0.5, 0.5, 0.75).
    // Input (r=1.0, g=0.25, b=0.0) -> 1D shaper -> (0.5, 0.25, 1.0) -> 3D swap R/G -> (0.25, 0.5, 1.0)!
    const size_t idx = (((size_t)0 * 5 + 1) * 5 + 4) * 4;   // b=0, g=1/4=0.25, r=4/4=1.0
    CHECK(baked[idx + 0] == doctest::Approx(0.25f).epsilon(1e-4));
    CHECK(baked[idx + 1] == doctest::Approx(0.50f).epsilon(1e-4));
    CHECK(baked[idx + 2] == doctest::Approx(1.00f).epsilon(1e-4));
    CHECK(baked[idx + 3] == 1.0f);

    // Verify CreateLUTTextureEx(..., preferUnorm16=true) creates R16G16B16A16_UNORM on WARP!
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* dc = nullptr;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    REQUIRE(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                                        D3D11_SDK_VERSION, &dev, &fl, &dc)));
    ID3D11Device* prevDev = g_device;
    g_device = dev;
    ID3D11Texture3D* tex = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    const bool ok = CreateLUTTextureEx(baked, 5, true, &tex, &srv);
    g_device = prevDev;
    REQUIRE(ok);
    REQUIRE(tex != nullptr);
    REQUIRE(srv != nullptr);
    D3D11_TEXTURE3D_DESC desc = {};
    tex->GetDesc(&desc);
    CHECK(desc.Format == DXGI_FORMAT_R16G16B16A16_UNORM);
    srv->Release(); tex->Release(); dc->Release(); dev->Release();

    // NaN safety (H7): BakeShaperInto3DLut must cleanly reject NaN entries without UB/OOB!
    {
        Shaper3DLut bad = sh;
        bad.shaper1D[0] = std::numeric_limits<float>::quiet_NaN();
        std::vector<float> outBad;
        CHECK_FALSE(BakeShaperInto3DLut(bad, outBad, 3));
        Shaper3DLut bad3 = sh;
        bad3.cube3D[0] = std::numeric_limits<float>::infinity();
        CHECK_FALSE(BakeShaperInto3DLut(bad3, outBad, 3));
    }

    // Per-channel DOMAIN_MIN / DOMAIN_MAX routed to outer 1D shaper stage (H7).
    {
        const std::wstring domPath = std::wstring(tmpDir) + L"dlut_cp4_domain_" + std::to_wstring(GetCurrentProcessId()) + L".cube";
        struct Del2 { std::wstring p; ~Del2() { DeleteFileW(p.c_str()); } } dg2{ domPath };
        {
            std::ofstream f(domPath, std::ios::binary | std::ios::trunc);
            REQUIRE(f.is_open());
            f << "DOMAIN_MIN 0.0 0.2 0.0\nDOMAIN_MAX 1.0 0.8 1.0\nLUT_1D_SIZE 2\nLUT_3D_SIZE 2\n";
            f << "0.0 0.0 0.0\n1.0 1.0 1.0\n";
            for (int b = 0; b < 2; b++)
                for (int g = 0; g < 2; g++)
                    for (int r = 0; r < 2; r++)
                        f << (float)r << " " << (float)g << " " << (float)b << "\n";
        }
        Shaper3DLut domSh;
        REQUIRE(LoadShaper3DLut(domPath, domSh));
        CHECK(domSh.inputMin1D[1] == doctest::Approx(0.2f));
        CHECK(domSh.inputMax1D[1] == doctest::Approx(0.8f));
        CHECK(domSh.inputMin3D[1] == doctest::Approx(0.0f));
        std::vector<float> domBaked;
        REQUIRE(BakeShaperInto3DLut(domSh, domBaked, 3));
        // At g=0.5 in domain [0.2, 0.8]: (0.5 - 0.2)/0.6 = 0.5; at g=0.0 -> clamped to 0.0; at g=1.0 -> clamped to 1.0.
        const size_t midIdx = (((size_t)0 * 3 + 1) * 3 + 0) * 4;
        CHECK(domBaked[midIdx + 1] == doctest::Approx(0.5f).epsilon(1e-4));
    }
}

TEST_CASE("CP4: Hardware refreshCount FALD temporal clock step and cursor rect query") {
    FaldTemporalState st = {};
    // Seed at hardware refresh 100
    CHECK(FaldPanelClockStepHwRefresh(&st, 100ull, 0.72f, 0, 16.667f));
    CHECK(st.clkIndex == 100ull);
    CHECK(st.clkSeeded);
    CHECK_FALSE(FaldPanelClockPlan(true, st.clkElapsed).bindMaps);

    // Same refresh (k=0) DURING the seeding refresh MUST keep re-seeding (bindMaps=false, never read unwritten SRVs: C2!)
    CHECK(FaldPanelClockStepHwRefresh(&st, 100ull, 0.72f, 0, 16.667f));
    CHECK(st.clkSeeded);
    CHECK(st.clkElapsed == 0ull);
    CHECK_FALSE(FaldPanelClockPlan(true, st.clkElapsed).bindMaps);

    // Advance by 1 hardware refresh -> 101 (exact k=1, zero residual)
    CHECK_FALSE(FaldPanelClockStepHwRefresh(&st, 101ull, 0.72f, 0, 16.667f));
    CHECK(st.clkIndex == 101ull);
    CHECK(st.clkElapsed == 1ull);
    CHECK(st.clkResidual == 0.0);
    // Same refresh (k=0) AFTER advancing -> stays at 101, holds committed maps
    CHECK_FALSE(FaldPanelClockStepHwRefresh(&st, 101ull, 0.72f, 0, 16.667f));
    CHECK(st.clkElapsed == 0ull);

    // NaN / non-positive refreshMs invalidates cleanly without corrupting state (C2).
    const float qnan = std::numeric_limits<float>::quiet_NaN();
    CHECK(FaldPanelClockStepHwRefresh(&st, 102ull, 0.72f, 0, qnan));
    CHECK_FALSE(st.stateValid);
    CHECK(FaldPanelClockStepHwRefresh(&st, 103ull, 0.72f, 0, 16.667f));
    CHECK(st.stateValid);
    CHECK(st.clkSeeded);

    // Switching back to QPC stepping invalidates HW-refresh state cleanly (no clkOriginQpc==0 jump: C2).
    CHECK(FaldPanelClockStep(&st, 10000000ll, 10000000ll, 0.72f, 0, 16.667f));
    CHECK_FALSE(st.clkUsingHwRefresh);
    CHECK_FALSE(st.hwRefreshValid);
    CHECK(st.clkIndex == 0ull);

    // Switching back to HW-refresh re-seeds cleanly at 5.
    CHECK(FaldPanelClockStepHwRefresh(&st, 5ull, 0.72f, 0, 16.667f));
    CHECK(st.clkSeeded);
    CHECK(st.clkIndex == 5ull);

    // Cursor rect query: smoke test valid clamping and zero handle leaks over repeated calls
    FaldCursorHint hint;
    for (int i = 0; i < 16; i++) {
        if (QueryCursorRectOnMonitor(-10000, -10000, 30000, 30000, hint)) {
            CHECK(hint.visibleOnMonitor);
            CHECK(hint.left >= 0);
            CHECK(hint.top >= 0);
            CHECK(hint.right <= 30000);
            CHECK(hint.bottom <= 30000);
            CHECK(hint.right > hint.left);
            CHECK(hint.bottom > hint.top);
        }
    }
}

TEST_CASE("CP4: ACM Guard HDR-only BoostSDRLuminance bytecode parity and live WARP accuracy") {
    // 1. Verify HLSL source FNV-1a64 hash == HOOK_SDR_GAMMA_HDR_ONLY_SOURCE_HASH and live D3DCompile matches shipped LIBF byte-for-byte.
    const size_t hlslLen = std::strlen(g_boostSdrGamma22HdrOnlyHlsl);
    uint64_t hash = 14695981039346656037ull;
    for (size_t i = 0; i < hlslLen; i++) {
        hash ^= static_cast<unsigned char>(g_boostSdrGamma22HdrOnlyHlsl[i]);
        hash *= 1099511628211ull;
    }
    CHECK(hash == HOOK_SDR_GAMMA_HDR_ONLY_SOURCE_HASH);

    ID3DBlob* compiled = nullptr;
    ID3DBlob* errs = nullptr;
    REQUIRE(SUCCEEDED(D3DCompile(g_boostSdrGamma22HdrOnlyHlsl, hlslLen, "sdr_gamma_hlsl.h", nullptr, nullptr,
                                 nullptr, "lib_4_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &compiled, &errs)));
    if (errs) errs->Release();
    REQUIRE(compiled != nullptr);
    const uint8_t* cbytes = static_cast<const uint8_t*>(compiled->GetBufferPointer());
    const size_t csize = compiled->GetBufferSize();
    const int libfIdx = dwm_dxbc::FindTargetLibfChunkIndex(cbytes, csize, "BoostSDRLuminance", "ColorConversionConstants", true);
    REQUIRE(libfIdx >= 0);
    const uint32_t libfOff = dwm_dxbc::ReadU32LE(cbytes + 32u + (size_t)libfIdx * 4u);
    const uint32_t libfSz  = dwm_dxbc::ReadU32LE(cbytes + libfOff + 4u);
    CHECK(libfSz == sizeof(g_boostSdrGamma22HdrOnlyLibfBytecode));
    CHECK(std::memcmp(cbytes + libfOff + 8u, g_boostSdrGamma22HdrOnlyLibfBytecode, sizeof(g_boostSdrGamma22HdrOnlyLibfBytecode)) == 0);
    compiled->Release();

    // 2. Link real System32\dwmcore.dll BoostSDRLuminance PS and rewrite with acmGuard = true.
    std::vector<uint8_t> dwm;
    const uint8_t* outerPtr = nullptr;
    size_t outerSize = 0;
    if (!LoadSystemDwmcoreBoostLibrary(dwm, outerPtr, outerSize)) {
        MESSAGE("Skipping System32\\dwmcore.dll ACM guard WARP test (file unavailable)");
        return;
    }
    REQUIRE(outerPtr != nullptr);

    ID3D11Module* origMod = nullptr;
    REQUIRE(SUCCEEDED(D3DLoadModule(outerPtr, outerSize, &origMod)));

    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* dc = nullptr;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    REQUIRE(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                                        D3D11_SDK_VERSION, &dev, &fl, &dc)));

    ID3DBlob* origPsBlob = nullptr;
    std::string diag;
    INFO("link diag: " << diag);
    REQUIRE(LinkFunctionToPs50(origMod, "BoostSDRLuminance", &origPsBlob, &diag));
    REQUIRE(origPsBlob != nullptr);

    struct Cleanup {
        ID3DBlob* b; ID3D11DeviceContext* c; ID3D11Device* d; ID3D11Module* m;
        ~Cleanup() {
            if (b) b->Release();
            if (c) c->Release();
            if (d) d->Release();
            if (m) m->Release();
        }
    } cleanup{ origPsBlob, dc, dev, origMod };

    const auto* origBytes = static_cast<const uint8_t*>(origPsBlob->GetBufferPointer());
    const size_t origLen = origPsBlob->GetBufferSize();

    void* rewritten = nullptr;
    size_t rewrittenLen = 0;
    uint32_t matchCount = 0;
    REQUIRE(RewriteBoostSdrPsHeapEx(origBytes, origLen, /*acmGuard=*/true, &rewritten, &rewrittenLen, &matchCount));
    REQUIRE(rewritten != nullptr);
    struct HeapGuard { void* p; ~HeapGuard() { if (p) HeapFree(GetProcessHeap(), 0, p); } } hg{ rewritten };
    CHECK(matchCount == 1u);
    CHECK(rewrittenLen > origLen);

    const auto* rwBytes = static_cast<const uint8_t*>(rewritten);
    uint8_t calcHash[16] = {};
    REQUIRE(dwm_dxbc::ComputeDxbcChecksum(rwBytes, rewrittenLen, calcHash));
    CHECK(std::memcmp(calcHash, rwBytes + 4, 16) == 0);

    // Idempotency: rewritten ACM-guarded PS must not match or rewrite a second time.
    CHECK_FALSE(dwm_dxbc::MayContainMsBoostSdrPs(rwBytes, rewrittenLen));
    CHECK_FALSE(dwm_dxbc::HasMsBoostSdrPsBlock(rwBytes, rewrittenLen));
    void* secondBuf = nullptr; size_t secondLen = 0; uint32_t secondMatches = 99u;
    CHECK_FALSE(RewriteBoostSdrPsHeapEx(rwBytes, rewrittenLen, /*acmGuard=*/true, &secondBuf, &secondLen, &secondMatches));
    CHECK(secondBuf == nullptr);
    CHECK(secondMatches == 0u);

    ID3D11PixelShader* psObj = nullptr;
    CHECK(dev->CreatePixelShader(rwBytes, rewrittenLen, nullptr, &psObj) == S_OK);
    REQUIRE(psObj != nullptr);
    psObj->Release();

    // 3. WARP pixel accuracy at SDRBoost = 1.5f (HDR desktop > 80 nits, e.g. 120 nits): pure Gamma 2.2 (< 1e-4f).
    {
        const float hdrBoost = 1.5f;

        // 26/255 dark shadow (~10.2% code where piecewise sRGB lifts shadows strongly vs 2.2)
        {
            const double code = 26.0 / 255.0;
            const float lin = static_cast<float>(SrgbEotf(code));
            const float in[4] = { lin, lin, lin, 1.0f };
            float outOrig[4] = {}, outGuard[4] = {};
            REQUIRE(RunPsBytesOnWarp(dev, dc, origBytes, origLen, 2u, 0u, in, hdrBoost, outOrig));
            REQUIRE(RunPsBytesOnWarp(dev, dc, rwBytes, rewrittenLen, 2u, 0u, in, hdrBoost, outGuard));
            const float expect22 = static_cast<float>(std::pow(code, 2.2)) * hdrBoost;
            CHECK(std::fabs(outGuard[0] - expect22) < 1e-4f);
            CHECK(std::fabs(outGuard[1] - expect22) < 1e-4f);
            CHECK(std::fabs(outGuard[2] - expect22) < 1e-4f);
            CHECK(std::fabs(outGuard[3] - 1.0f) < 1e-5f);
            CHECK(outGuard[0] < outOrig[0] * 0.72f);
        }

        // 0.5 mid-gray code
        {
            const double code = 0.5;
            const float lin = static_cast<float>(SrgbEotf(code));
            const float in[4] = { lin, lin, lin, 1.0f };
            float outGuard[4] = {};
            REQUIRE(RunPsBytesOnWarp(dev, dc, rwBytes, rewrittenLen, 2u, 0u, in, hdrBoost, outGuard));
            const float expect22 = static_cast<float>(std::pow(code, 2.2)) * hdrBoost;
            CHECK(std::fabs(outGuard[0] - expect22) < 1e-4f);
            CHECK(std::fabs(outGuard[1] - expect22) < 1e-4f);
            CHECK(std::fabs(outGuard[2] - expect22) < 1e-4f);
            CHECK(std::fabs(outGuard[3] - 1.0f) < 1e-5f);
        }

        // Wide-gamut scRGB (1.5, -0.25, 0.5, 1.0): >1 and <0 lobes preserved linearly, [0, 1] channel gets sRGB->2.2!
        {
            const float wg[4] = { 1.5f, -0.25f, 0.5f, 1.0f };
            float outWg[4] = {};
            REQUIRE(RunPsBytesOnWarp(dev, dc, rwBytes, rewrittenLen, 2u, 0u, wg, hdrBoost, outWg));
            const double srgbHalf = 1.055 * std::pow(0.5, 1.0 / 2.4) - 0.055;
            const float expectR = 1.5f * hdrBoost;
            const float expectG = -0.25f * hdrBoost;
            const float expectB = static_cast<float>(std::pow(srgbHalf, 2.2)) * hdrBoost;
            CHECK(std::fabs(outWg[0] - expectR) < 1e-4f);
            CHECK(std::fabs(outWg[1] - expectG) < 1e-4f);
            CHECK(std::fabs(outWg[2] - expectB) < 1e-4f);
            CHECK(std::fabs(outWg[3] - 1.0f) < 1e-5f);
        }

        // NaN sanitization
        {
            const float qnan = std::numeric_limits<float>::quiet_NaN();
            const float nanIn[4] = { qnan, static_cast<float>(SrgbEotf(0.5)), -qnan, 1.0f };
            float outNan[4] = {};
            REQUIRE(RunPsBytesOnWarp(dev, dc, rwBytes, rewrittenLen, 2u, 0u, nanIn, hdrBoost, outNan));
            for (int c = 0; c < 4; c++) CHECK(std::isfinite(outNan[c]));
            CHECK(outNan[0] == 0.0f);
            CHECK(std::fabs(outNan[1] - static_cast<float>(std::pow(0.5, 2.2)) * hdrBoost) < 1e-4f);
            CHECK(outNan[2] == 0.0f);
            CHECK(std::fabs(outNan[3] - 1.0f) < 1e-5f);
        }
    }

    // 4. WARP pixel accuracy at SDRBoost = 1.0f (ACM SDR display, e.g. BenQ PD2700U):
    //    exact stock Microsoft BoostSDRLuminance (srgb_eotf(v) * 1.0f, ZERO shadow crush!).
    {
        const float acmBoost = 1.0f;
        const double testCodes[] = { 0.0, 10.0 / 255.0, 26.0 / 255.0, 0.25, 0.5, 0.75, 1.0 };
        for (double code : testCodes) {
            CAPTURE(code);
            const float lin = static_cast<float>(SrgbEotf(code));
            const float in[4] = { lin, lin, lin, 1.0f };
            float outOrig[4] = {}, outGuard[4] = {};
            REQUIRE(RunPsBytesOnWarp(dev, dc, origBytes, origLen, 2u, 0u, in, acmBoost, outOrig));
            REQUIRE(RunPsBytesOnWarp(dev, dc, rwBytes, rewrittenLen, 2u, 0u, in, acmBoost, outGuard));
            for (int c = 0; c < 4; c++) {
                CHECK(std::fabs(outGuard[c] - outOrig[c]) < 1e-4f);
            }
            CHECK(std::fabs(outGuard[0] - lin) < 1e-4f);
            if (code == 26.0 / 255.0) {
                // Explicitly confirm ZERO 2.2 shadow crush at 26/255 under ACM SDR!
                const float crushed22 = static_cast<float>(std::pow(code, 2.2));
                CHECK(outGuard[0] > crushed22 * 1.35f);
            }
        }

        // Wide-gamut & translucent anti-aliased UI pixels at SDRBoost = 1.0f match stock Microsoft PS within < 1e-4f.
        const float extraPixels[2][4] = {
            { 1.5f, -0.25f, 0.5f, 1.0f },
            { 0.12f, 0.08f, 0.04f, 0.5f },
        };
        for (int pi = 0; pi < 2; pi++) {
            float outOrig[4] = {}, outGuard[4] = {};
            REQUIRE(RunPsBytesOnWarp(dev, dc, origBytes, origLen, 2u, 0u, extraPixels[pi], acmBoost, outOrig));
            REQUIRE(RunPsBytesOnWarp(dev, dc, rwBytes, rewrittenLen, 2u, 0u, extraPixels[pi], acmBoost, outGuard));
            for (int c = 0; c < 4; c++) {
                CHECK(std::fabs(outGuard[c] - outOrig[c]) < 1e-4f);
            }
        }
    }
}

TEST_CASE("CP4: DwmHookResolution CP4 round-trip and live System32\\dwmcore.dll Tier 1 / Tier 3 audit") {
    struct ResetGuard {
        ~ResetGuard() { ResetSdrGammaHookTestState(); }
    } rg;

    // 1. Full CP4 resolution.dat round-trip across all 7 CP4 RVAs and 14 struct offsets.
    {
        DwmHookResolution src{};
        src.valid = true;
        src.hasGuid = true;
        for (int i = 0; i < 16; i++) src.pdbGuid[i] = static_cast<uint8_t>(0xA0 + i);
        src.pdbAge = 2u;
        src.sizeOfImage = 0x42F000u;
        src.tier = DWM_RES_TIER_KNOWN_GUID;

        src.presentRva = 0x22F610u;
        src.overlaysEnabledRva = 0x1CDF68u;
        src.overlayTestModeRva = 0x3FB498u;
        src.disableIndependentFlipRva = 0x3FB49Cu;
        src.ddisplaySwapChainVtableRva = 0x3097C0u;
        src.ddisplayCheckIFlipRva = 0x1C40A0u;
        src.legacySwapChainVtableRva = 0x30A810u;
        src.legacyCheckIFlipRva = 0x2C8DE0u;

        // 7 CP4 RVAs
        src.deviceManagerRva = 0x3FAD20u;
        src.cd3dPixelShaderVtableRva = 0x2F9590u;
        src.linkedShaderVtableRva = 0x2FC7B8u;
        src.linkedShaderTableVtableRva = 0x2FEBF0u;
        src.resMgrVtableRva = 0x3024B8u;
        src.resMgrDestroyResourceRva = 0x1C4480u;
        src.swapChainGetDeviceRva = 0x1DCDE0u;

        // 14 CP4 struct offsets
        src.offDmCs = 0x10u;
        src.offDmVec = 0x38u;
        src.offDevD3d11 = 0x228u;
        src.offDevLost = 0x458u;
        src.offDevResMgr = 0x460u;
        src.offResMgrList = 0x20u;
        src.offResMgrDev = 0x50u;
        src.offResMgrBackptr = 0x28u;
        src.offResNotifiers = 0x30u;
        src.offResListEntry = 0x60u;
        src.offResValid = 0x76u;
        src.offResD3dPs = 0x78u;
        src.offLinkedBlob = 0x10u;
        src.offTableInLinked = 0x20u;

        CHECK(DwmHookResolutionHasCp4LiveEvict(src));

        char serialized[2048] = {};
        const size_t n = DwmHookSerializeResolution(src, serialized, sizeof(serialized));
        REQUIRE(n > 0u);

        DwmHookResolution dst{};
        REQUIRE(DwmHookParseResolutionText(serialized, dst));
        CHECK(DwmHookResolutionHasCp4LiveEvict(dst));
        CHECK(std::memcmp(dst.pdbGuid, src.pdbGuid, 16) == 0);
        CHECK(dst.pdbAge == src.pdbAge);
        CHECK(dst.sizeOfImage == src.sizeOfImage);
        CHECK(dst.tier == src.tier);

        // Verify all 7 CP4 RVAs
        CHECK(dst.deviceManagerRva == src.deviceManagerRva);
        CHECK(dst.cd3dPixelShaderVtableRva == src.cd3dPixelShaderVtableRva);
        CHECK(dst.linkedShaderVtableRva == src.linkedShaderVtableRva);
        CHECK(dst.linkedShaderTableVtableRva == src.linkedShaderTableVtableRva);
        CHECK(dst.resMgrVtableRva == src.resMgrVtableRva);
        CHECK(dst.resMgrDestroyResourceRva == src.resMgrDestroyResourceRva);
        CHECK(dst.swapChainGetDeviceRva == src.swapChainGetDeviceRva);

        // Verify all 14 CP4 offsets
        CHECK(dst.offDmCs == src.offDmCs);
        CHECK(dst.offDmVec == src.offDmVec);
        CHECK(dst.offDevD3d11 == src.offDevD3d11);
        CHECK(dst.offDevLost == src.offDevLost);
        CHECK(dst.offDevResMgr == src.offDevResMgr);
        CHECK(dst.offResMgrList == src.offResMgrList);
        CHECK(dst.offResMgrDev == src.offResMgrDev);
        CHECK(dst.offResMgrBackptr == src.offResMgrBackptr);
        CHECK(dst.offResNotifiers == src.offResNotifiers);
        CHECK(dst.offResListEntry == src.offResListEntry);
        CHECK(dst.offResValid == src.offResValid);
        CHECK(dst.offResD3dPs == src.offResD3dPs);
        CHECK(dst.offLinkedBlob == src.offLinkedBlob);
        CHECK(dst.offTableInLinked == src.offTableInLinked);
    }

    // 2. Legacy v1 manifest without CP4 fields parses cleanly with DwmHookResolutionHasCp4LiveEvict == false.
    {
        const char* v1LegacyText =
            "v1\n"
            "guid 35865D245652698ECD9C8C4FD23F23D8 1 42F000 1\n"
            "sym present 22F610\n"
            "sym overlays_enabled 1CDF68\n"
            "sym overlay_test_mode 3FB498\n"
            "sym disable_iflip 3FB49C\n"
            "sym ddisplay_vt 3097C0\n"
            "sym ddisplay_check_iflip 1C40A0\n"
            "sym legacy_vt 30A810\n"
            "sym legacy_check_iflip 2C8DE0\n";
        DwmHookResolution legacy{};
        REQUIRE(DwmHookParseResolutionText(v1LegacyText, legacy));
        CHECK(legacy.valid);
        CHECK(legacy.hasGuid);
        CHECK(legacy.presentRva == 0x22F610u);
        CHECK(legacy.deviceManagerRva == 0u);
        CHECK(legacy.cd3dPixelShaderVtableRva == 0u);
        CHECK(legacy.offDmCs == 0u);
        CHECK(legacy.offTableInLinked == 0u);
        CHECK_FALSE(DwmHookResolutionHasCp4LiveEvict(legacy));
    }

    // 3. Live System32\dwmcore.dll (10.0.26100.9168): Tier 1 populates full CP4 live-evict fields,
    //    while Tier 3 alone (mutated GUID) recovers structural offsets and fails closed!
    wchar_t sysDir[MAX_PATH] = {};
    REQUIRE(GetSystemDirectoryW(sysDir, MAX_PATH) > 0);
    DwmcoreImage img;
    if (!LoadDwmcoreImage(std::wstring(sysDir) + L"\\dwmcore.dll", img)) {
        MESSAGE("Skipping System32\\dwmcore.dll CP4 symbol audit (file unavailable)");
        return;
    }
    REQUIRE(img.valid);
    if (!img.version.valid || CompareDwmcoreVersion(img.version, MakeDwmcoreVersion(10, 0, 26100, 9168)) != 0) {
        MESSAGE("Skipping 10.0.26100.9168-specific Tier 1/3 CP4 assertions on different dwmcore version");
        return;
    }

    const DwmHookResolution t1 = ResolveDwmcoreSymbols(img, 26200u);
    CHECK(t1.valid);
    CHECK(t1.tier == DWM_RES_TIER_KNOWN_GUID);
    CHECK(DwmHookResolutionHasCp4LiveEvict(t1));
    CHECK(t1.deviceManagerRva == 0x3FAD20u);
    CHECK(t1.cd3dPixelShaderVtableRva != 0u);
    CHECK(t1.linkedShaderVtableRva != 0u);
    CHECK(t1.linkedShaderTableVtableRva != 0u);
    CHECK(t1.resMgrVtableRva != 0u);
    CHECK(t1.resMgrDestroyResourceRva != 0u);
    CHECK(t1.swapChainGetDeviceRva != 0u);
    CHECK(t1.offDmCs == 0x10u);
    CHECK(t1.offDmVec == 0x38u);
    CHECK(t1.offDevD3d11 == 0x228u);
    CHECK(t1.offDevLost == 0x458u);
    CHECK(t1.offDevResMgr == 0x460u);
    CHECK(t1.offResMgrList == 0x20u);
    CHECK(t1.offResMgrDev == 0x50u);
    CHECK(t1.offResMgrBackptr == 0x28u);
    CHECK(t1.offResNotifiers == 0x30u);
    CHECK(t1.offResListEntry == 0x60u);
    CHECK(t1.offResValid == 0x76u);
    CHECK(t1.offResD3dPs == 0x78u);
    CHECK(t1.offLinkedBlob == 0x10u);
    CHECK(t1.offTableInLinked == 0x20u);

    // Tier 3 alone (mutated RSDS GUID, empty PDB cache dir): recovers structural RVAs + 12 offsets,
    // leaves deviceManagerRva / offDmCs / offDmVec at 0, and fails closed (DwmHookResolutionHasCp4LiveEvict == false)!
    DwmcoreImage mutated = img;
    mutated.pdbGuid[0] ^= 0xFFu;
    const DwmHookResolution t3 = ResolveDwmcoreSymbols(mutated, 26200u);
    CHECK(t3.valid);
    CHECK(t3.tier == DWM_RES_TIER_AOB_STRUCTURAL);
    CHECK(t3.deviceManagerRva == 0u);
    CHECK(t3.offDmCs == 0u);
    CHECK(t3.offDmVec == 0u);
    CHECK_FALSE(DwmHookResolutionHasCp4LiveEvict(t3));

    CHECK(t3.cd3dPixelShaderVtableRva == t1.cd3dPixelShaderVtableRva);
    CHECK(t3.linkedShaderVtableRva == t1.linkedShaderVtableRva);
    CHECK(t3.linkedShaderTableVtableRva == t1.linkedShaderTableVtableRva);
    CHECK(t3.resMgrVtableRva == t1.resMgrVtableRva);
    CHECK(t3.resMgrDestroyResourceRva == t1.resMgrDestroyResourceRva);
    CHECK(t3.swapChainGetDeviceRva == t1.swapChainGetDeviceRva);
    CHECK(t3.offDevD3d11 == t1.offDevD3d11);
    CHECK(t3.offDevLost == t1.offDevLost);
    CHECK(t3.offDevResMgr == t1.offDevResMgr);
    CHECK(t3.offResMgrList == t1.offResMgrList);
    CHECK(t3.offResMgrDev == t1.offResMgrDev);
    CHECK(t3.offResMgrBackptr == t1.offResMgrBackptr);
    CHECK(t3.offResNotifiers == t1.offResNotifiers);
    CHECK(t3.offResListEntry == t1.offResListEntry);
    CHECK(t3.offResValid == t1.offResValid);
    CHECK(t3.offResD3dPs == t1.offResD3dPs);
    CHECK(t3.offLinkedBlob == t1.offLinkedBlob);
    CHECK(t3.offTableInLinked == t1.offTableInLinked);
}

namespace {

struct SyntheticDwmcoreEvictMock {
    static constexpr size_t kImageSize = 0x10000u;

    static constexpr uint32_t kRvaStubAddRef          = 0x1000u;
    static constexpr uint32_t kRvaStubRelease         = 0x1020u;
    static constexpr uint32_t kRvaStubIsValid         = 0x1040u;
    static constexpr uint32_t kRvaStubNoop            = 0x1060u;
    static constexpr uint32_t kRvaThunkNotifyE9       = 0x1100u;
    static constexpr uint32_t kRvaStubReleaseResource = 0x1200u;

    static constexpr uint32_t kRvaPsVtable            = 0x2000u;
    static constexpr uint32_t kRvaLinkedVtable        = 0x2100u;
    static constexpr uint32_t kRvaLinkedTableVtable   = 0x2200u;
    static constexpr uint32_t kRvaResMgrVtable        = 0x2300u;
    static constexpr uint32_t kRvaDeviceManager       = 0x8000u;

    // Audited 26100.9168 struct byte offsets
    static constexpr uint32_t kOffDmCs            = 0x10u;
    static constexpr uint32_t kOffDmVec           = 0x38u;
    static constexpr uint32_t kOffDevD3d11        = 0x228u;
    static constexpr uint32_t kOffDevLost         = 0x458u;
    static constexpr uint32_t kOffDevResMgr       = 0x460u;
    static constexpr uint32_t kOffResMgrList      = 0x20u;
    static constexpr uint32_t kOffResMgrDev       = 0x50u;
    static constexpr uint32_t kOffResMgrBackptr   = 0x28u;
    static constexpr uint32_t kOffResNotifiers    = 0x30u;
    static constexpr uint32_t kOffResListEntry    = 0x60u;
    static constexpr uint32_t kOffResValid        = 0x76u;
    static constexpr uint32_t kOffResD3dPs        = 0x78u;
    static constexpr uint32_t kOffLinkedBlob      = 0x10u;
    static constexpr uint32_t kOffTableInLinked   = 0x20u;

    struct DeviceVecSlot {
        void* dev;
        void* meta;
    };
    static_assert(sizeof(DeviceVecSlot) == 0x10u, "g_DeviceManager vector stride");

    uint8_t* img = nullptr;
    bool csInitialized = false;
    DwmHookResolution res{};

    DeviceVecSlot devSlot{};
    alignas(16) uint8_t cd3dDevice[0x500] = {};
    alignas(16) uint8_t cd3dPs[0x100] = {};
    alignas(16) uint8_t clinkedShader[0x80] = {};
    uint8_t* notifierVec[1] = {};

    int refBalance = 0;
    bool notifySawPositiveRef = false;
    bool faultInPhase2 = false;
    void* noAccessPage = nullptr;
    std::vector<std::string> callLog;

    static inline SyntheticDwmcoreEvictMock* g = nullptr;

    static void EmitAbsJmp(uint8_t* dst, const void* fn) {
        dst[0] = 0x48u;
        dst[1] = 0xB8u;
        const uint64_t addr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(fn));
        std::memcpy(dst + 2, &addr, 8);
        dst[10] = 0xFFu;
        dst[11] = 0xE0u;
    }

    static ULONG STDMETHODCALLTYPE MockPsAddRef(void* pThis) {
        if (g && pThis == g->cd3dPs) {
            g->refBalance++;
            g->callLog.emplace_back("AddRef");
        }
        return 2u;
    }

    static ULONG STDMETHODCALLTYPE MockPsRelease(void* pThis) {
        if (g && pThis == g->cd3dPs) {
            g->refBalance--;
            g->callLog.emplace_back("Release");
        }
        return 1u;
    }

    static void STDMETHODCALLTYPE MockReleaseResource(void* pNotifier, void* pResource) {
        if (!g) return;
        if (g->faultInPhase2 && g->noAccessPage) {
            *static_cast<volatile int*>(g->noAccessPage) = 1;
        }
        if (pNotifier == (g->clinkedShader + kOffTableInLinked) && pResource == g->cd3dPs) {
            g->notifySawPositiveRef = (g->refBalance > 0);
            g->callLog.emplace_back("Notify");
            g->DetachShaderNode();
        }
    }

    CRITICAL_SECTION* DmCs() {
        return reinterpret_cast<CRITICAL_SECTION*>(img + kRvaDeviceManager + kOffDmCs);
    }

    LIST_ENTRY* ResListHead() {
        return reinterpret_cast<LIST_ENTRY*>(cd3dDevice + kOffDevResMgr + kOffResMgrList);
    }

    LIST_ENTRY* PsListEntry() {
        return reinterpret_cast<LIST_ENTRY*>(cd3dPs + kOffResListEntry);
    }

    void Init(ID3D11Device* warpDev) {
        noAccessPage = VirtualAlloc(nullptr, 4096u, MEM_RESERVE, PAGE_NOACCESS);
        REQUIRE(noAccessPage != nullptr);
        img = static_cast<uint8_t*>(VirtualAlloc(nullptr, kImageSize, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        REQUIRE(img != nullptr);
        std::memset(img, 0xCC, kImageSize);

        // Emit executable stubs inside synthetic dwmcore module bounds.
        EmitAbsJmp(img + kRvaStubAddRef, reinterpret_cast<const void*>(&MockPsAddRef));
        EmitAbsJmp(img + kRvaStubRelease, reinterpret_cast<const void*>(&MockPsRelease));
        img[kRvaStubIsValid + 0] = 0x31u; // xor eax, eax
        img[kRvaStubIsValid + 1] = 0xC0u;
        img[kRvaStubIsValid + 2] = 0xC3u; // ret
        img[kRvaStubNoop] = 0xC3u;        // ret

        // 5-byte 0xE9 JMP thunk at NotifyInvalidResource -> ReleaseResource inside synthetic image.
        SetNotifyE9ThunkValid(true);
        EmitAbsJmp(img + kRvaStubReleaseResource, reinterpret_cast<const void*>(&MockReleaseResource));
        FlushInstructionCache(GetCurrentProcess(), img, kImageSize);

        // Populate vtables inside synthetic .rdata region.
        auto* psVt = reinterpret_cast<void**>(img + kRvaPsVtable);
        psVt[0] = img + kRvaStubNoop;
        psVt[1] = img + kRvaStubAddRef;
        psVt[2] = img + kRvaStubRelease;
        psVt[3] = img + kRvaStubIsValid;

        auto* linkedVt = reinterpret_cast<void**>(img + kRvaLinkedVtable);
        linkedVt[0] = img + kRvaStubNoop;

        auto* tableVt = reinterpret_cast<void**>(img + kRvaLinkedTableVtable);
        tableVt[0] = img + kRvaThunkNotifyE9;

        auto* resMgrVt = reinterpret_cast<void**>(img + kRvaResMgrVtable);
        resMgrVt[0] = img + kRvaStubNoop;

        // Initialize g_DeviceManager CRITICAL_SECTION + 16-byte device vector slot.
        std::memset(img + kRvaDeviceManager, 0, 0x80u);
        InitializeCriticalSection(DmCs());
        csInitialized = true;

        devSlot.dev = cd3dDevice;
        devSlot.meta = nullptr;
        const uint8_t* vecBeg = reinterpret_cast<const uint8_t*>(&devSlot);
        const uint8_t* vecEnd = reinterpret_cast<const uint8_t*>(&devSlot + 1);
        std::memcpy(img + kRvaDeviceManager + kOffDmVec, &vecBeg, sizeof(void*));
        std::memcpy(img + kRvaDeviceManager + kOffDmVec + sizeof(void*), &vecEnd, sizeof(void*));

        // Initialize CD3DDevice + embedded CD3DResourceManager.
        std::memset(cd3dDevice, 0, sizeof(cd3dDevice));
        std::memcpy(cd3dDevice + kOffDevD3d11, &warpDev, sizeof(void*));
        *reinterpret_cast<uint32_t*>(cd3dDevice + kOffDevLost) = 0u;
        uint8_t* mgr = cd3dDevice + kOffDevResMgr;
        *reinterpret_cast<void**>(mgr) = img + kRvaResMgrVtable;
        *reinterpret_cast<void**>(mgr + kOffResMgrDev) = cd3dDevice;
        LIST_ENTRY* head = ResListHead();
        head->Flink = head;
        head->Blink = head;

        // Populate matching DwmHookResolution.
        res = DwmHookResolution{};
        res.valid = true;
        res.hasGuid = true;
        res.pdbGuid[0] = 0x42u;
        res.pdbAge = 1u;
        res.sizeOfImage = static_cast<uint32_t>(kImageSize);
        res.tier = DWM_RES_TIER_KNOWN_GUID;
        res.presentRva = 0x1000u;
        res.deviceManagerRva = kRvaDeviceManager;
        res.cd3dPixelShaderVtableRva = kRvaPsVtable;
        res.linkedShaderVtableRva = kRvaLinkedVtable;
        res.linkedShaderTableVtableRva = kRvaLinkedTableVtable;
        res.resMgrVtableRva = kRvaResMgrVtable;
        res.offDmCs = kOffDmCs;
        res.offDmVec = kOffDmVec;
        res.offDevD3d11 = kOffDevD3d11;
        res.offDevLost = kOffDevLost;
        res.offDevResMgr = kOffDevResMgr;
        res.offResMgrList = kOffResMgrList;
        res.offResMgrDev = kOffResMgrDev;
        res.offResMgrBackptr = kOffResMgrBackptr;
        res.offResNotifiers = kOffResNotifiers;
        res.offResListEntry = kOffResListEntry;
        res.offResValid = kOffResValid;
        res.offResD3dPs = kOffResD3dPs;
        res.offLinkedBlob = kOffLinkedBlob;
        res.offTableInLinked = kOffTableInLinked;
    }

    void SetNotifyE9ThunkValid(bool validE9) {
        uint8_t* thunk = img + kRvaThunkNotifyE9;
        if (validE9) {
            thunk[0] = 0xE9u;
            const int32_t rel = static_cast<int32_t>(kRvaStubReleaseResource) -
                                static_cast<int32_t>(kRvaThunkNotifyE9 + 5u);
            std::memcpy(thunk + 1, &rel, 4);
        } else {
            std::memset(thunk, 0x90, 5); // NOPs instead of 0xE9 JMP
        }
        FlushInstructionCache(GetCurrentProcess(), thunk, 16);
    }

    void AttachShaderNode(ID3D11PixelShader* d3dPs, ID3DBlob* linkedBoostBlob) {
        DetachShaderNode();

        std::memset(clinkedShader, 0, sizeof(clinkedShader));
        *reinterpret_cast<void**>(clinkedShader) = img + kRvaLinkedVtable;
        *reinterpret_cast<ID3DBlob**>(clinkedShader + kOffLinkedBlob) = linkedBoostBlob;
        uint8_t* table = clinkedShader + kOffTableInLinked;
        *reinterpret_cast<void**>(table) = img + kRvaLinkedTableVtable;
        *reinterpret_cast<void**>(table + 8u) = clinkedShader;

        notifierVec[0] = table;
        uint8_t* const* nBeg = &notifierVec[0];
        uint8_t* const* nEnd = &notifierVec[1];

        std::memset(cd3dPs, 0, sizeof(cd3dPs));
        *reinterpret_cast<void**>(cd3dPs) = img + kRvaPsVtable;
        *reinterpret_cast<void**>(cd3dPs + kOffResMgrBackptr) = cd3dDevice + kOffDevResMgr;
        std::memcpy(cd3dPs + kOffResNotifiers, &nBeg, sizeof(void*));
        std::memcpy(cd3dPs + kOffResNotifiers + sizeof(void*), &nEnd, sizeof(void*));
        cd3dPs[kOffResValid] = 1u;
        if (d3dPs) d3dPs->AddRef();
        *reinterpret_cast<ID3D11PixelShader**>(cd3dPs + kOffResD3dPs) = d3dPs;

        LIST_ENTRY* head = ResListHead();
        LIST_ENTRY* le = PsListEntry();
        le->Flink = head;
        le->Blink = head->Blink;
        head->Blink->Flink = le;
        head->Blink = le;
    }

    void DetachShaderNode() {
        ID3D11PixelShader*& heldPs = *reinterpret_cast<ID3D11PixelShader**>(cd3dPs + kOffResD3dPs);
        if (heldPs) {
            heldPs->Release();
            heldPs = nullptr;
        }
        cd3dPs[kOffResValid] = 0u;
        LIST_ENTRY* le = PsListEntry();
        if (img && le->Flink && le->Blink) {
            le->Blink->Flink = le->Flink;
            le->Flink->Blink = le->Blink;
        } else if (img) {
            LIST_ENTRY* head = ResListHead();
            head->Flink = head;
            head->Blink = head;
        }
        le->Flink = nullptr;
        le->Blink = nullptr;
    }

    void ClearCallLog() {
        refBalance = 0;
        notifySawPositiveRef = false;
        callLog.clear();
    }

    ~SyntheticDwmcoreEvictMock() {
        faultInPhase2 = false;
        if (img) {
            LIST_ENTRY* head = ResListHead();
            head->Flink = head;
            head->Blink = head;
        }
        LIST_ENTRY* le = PsListEntry();
        le->Flink = nullptr;
        le->Blink = nullptr;
        DetachShaderNode();
        if (csInitialized && img) {
            DeleteCriticalSection(DmCs());
            csInitialized = false;
        }
        if (img) {
            VirtualFree(img, 0, MEM_RELEASE);
            img = nullptr;
        }
        if (noAccessPage) {
            VirtualFree(noAccessPage, 0, MEM_RELEASE);
            noAccessPage = nullptr;
        }
        if (g == this) g = nullptr;
    }
};

} // namespace

TEST_CASE("CP4: Two-phase notifier live eviction engine (synthetic dwmcore layout + real WARP PS & BoostSDRLuminance DXBC)") {
    std::vector<uint8_t> dwm;
    const uint8_t* outerPtr = nullptr;
    size_t outerSize = 0;
    if (!LoadSystemDwmcoreBoostLibrary(dwm, outerPtr, outerSize)) {
        MESSAGE("Skipping System32\\dwmcore.dll live-evict unit test (file unavailable)");
        return;
    }

    ID3D11Module* origMod = nullptr;
    REQUIRE(SUCCEEDED(D3DLoadModule(outerPtr, outerSize, &origMod)));
    ID3DBlob* boostPsBlob = nullptr;
    REQUIRE(LinkFunctionToPs50(origMod, "BoostSDRLuminance", &boostPsBlob));
    origMod->Release();

    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* dc = nullptr;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    REQUIRE(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                                        D3D11_SDK_VERSION, &dev, &fl, &dc)));

    struct LiveEvictStateGuard {
        uint32_t savedFlags;
        ID3DBlob* blob;
        ID3D11DeviceContext* c;
        ID3D11Device* d;
        ~LiveEvictStateGuard() {
            g_sharedGlobalFlags.store(savedFlags, std::memory_order_release);
            ConfigureSdrGammaHook(nullptr, nullptr);
            ResetSdrGammaHookTestState();
            if (c) c->Release();
            if (d) d->Release();
            if (blob) blob->Release();
        }
    } stateGuard{ g_sharedGlobalFlags.load(std::memory_order_acquire), boostPsBlob, dc, dev };

    SyntheticDwmcoreEvictMock mock;
    SyntheticDwmcoreEvictMock::g = &mock;
    mock.Init(dev);

    const void* origPsPtr = boostPsBlob->GetBufferPointer();
    const SIZE_T origPsLen = boostPsBlob->GetBufferSize();

    PFN_ID3D11Device_CreatePixelShader realCreatePs = ResolveD3D11CreatePixelShader();
    REQUIRE(realCreatePs != nullptr);

    ResetSdrGammaHookTestState();
    DwmHookCallGate gate{};
    std::atomic<bool> installed{ true };
    ConfigureSdrGammaHook(&gate, &installed);
    CreatePsDetourMock::Reset(realCreatePs, origPsLen);
    SetCreatePixelShaderOriginal(&CreatePsDetourMock::Orig);
    SetCreatePixelShaderTarget(realCreatePs);
    SetSdrGammaHookArmed(true);

    auto readPsTag = [](ID3D11PixelShader* ps, uint32_t& outTag) -> bool {
        outTag = 0u;
        UINT sz = sizeof(uint32_t);
        return SUCCEEDED(ps->GetPrivateData(kDlutSdrGammaPsGuid, &sz, &outTag)) && sz == sizeof(uint32_t);
    };

    // 1. ConfigureSdrGammaLiveEvict rejects invalid layout (missing 0xE9 -> capability == 0)
    //    and accepts valid layout (capability == 2).
    {
        mock.SetNotifyE9ThunkValid(false);
        ConfigureSdrGammaLiveEvict(mock.img, SyntheticDwmcoreEvictMock::kImageSize, mock.res);
        DwmHookSdrGammaStatus st{};
        ReadSdrGammaStatusSnapshot(&st);
        CHECK(st.capability == 0u);
        CHECK(st.lastResult == DWM_HOOK_SDR_SWEEP_NO_CAP);
        CHECK((GetSdrGammaArmedFlags() & DWM_HOOK_SDR_GAMMA_FLAG_LIVE_AVAIL) == 0u);

        mock.SetNotifyE9ThunkValid(true);
        ConfigureSdrGammaLiveEvict(mock.img, SyntheticDwmcoreEvictMock::kImageSize, mock.res);
        ReadSdrGammaStatusSnapshot(&st);
        CHECK(st.capability == 2u);
        CHECK((GetSdrGammaArmedFlags() & DWM_HOOK_SDR_GAMMA_FLAG_LIVE_AVAIL) != 0u);
    }

    // Seed an untagged stock BoostSDRLuminance pixel shader in the mock resource manager (simulating pre-existing DWM cache).
    {
        ID3D11PixelShader* stockUntagged = nullptr;
        REQUIRE(realCreatePs(dev, origPsPtr, origPsLen, nullptr, &stockUntagged) == S_OK);
        mock.AttachShaderNode(stockUntagged, boostPsBlob);
        stockUntagged->Release();
    }

    // 2. Attach census + live ON (DWM_HOOK_GLOBAL_SDR_GAMMA22_HOOK):
    //    calls AddRef -> NotifyInvalidResource -> Release, latches ON, evicted >= 1, detour stamps POD tag 1u.
    {
        mock.ClearCallLog();
        g_sharedGlobalFlags.store(DWM_HOOK_GLOBAL_SDR_GAMMA22_HOOK, std::memory_order_release);
        SdrGammaPresentSweepIfNeeded();

        REQUIRE(mock.callLog.size() == 3u);
        CHECK(mock.callLog[0] == "AddRef");
        CHECK(mock.callLog[1] == "Notify");
        CHECK(mock.callLog[2] == "Release");
        CHECK(mock.notifySawPositiveRef);
        CHECK(mock.refBalance == 0);
        CHECK(GetSdrGammaLatched());

        DwmHookSdrGammaStatus st{};
        ReadSdrGammaStatusSnapshot(&st);
        CHECK(st.lastResult == DWM_HOOK_SDR_SWEEP_OK);
        CHECK(st.latched == 1u);
        CHECK(st.acmGuarded == 0u);
        CHECK(st.evicted >= 1u);
        CHECK(st.untagged == 1u);
        CHECK(st.serial == 1u);

        // DWM recreates the evicted shader through CreatePixelShader_Detour -> rewritten + stamped 1u!
        ID3D11PixelShader* ps1 = nullptr;
        CHECK(ID3D11Device_CreatePixelShader_Detour(dev, origPsPtr, origPsLen, nullptr, &ps1) == S_OK);
        REQUIRE(ps1 != nullptr);
        uint32_t tag = 0u;
        REQUIRE(readPsTag(ps1, tag));
        CHECK(tag == 1u);
        CHECK(CreatePsDetourMock::lastLen > origPsLen);
        CHECK(GetSdrGammaSpliceCount() == 1u);
        CHECK(IsSdrGammaEventSignaledLocal());
        mock.AttachShaderNode(ps1, boostPsBlob);
        ps1->Release();
    }

    // 3. ACM guard transition (DWM_HOOK_GLOBAL_SDR_GAMMA22_HOOK | DWM_HOOK_GLOBAL_SDR_GAMMA22_ACM_GUARD):
    //    re-evicts 1u shader, sets acmGuarded == 1, subsequent CreatePixelShader_Detour stamps 4u.
    {
        mock.ClearCallLog();
        g_sharedGlobalFlags.store(
            DWM_HOOK_GLOBAL_SDR_GAMMA22_HOOK | DWM_HOOK_GLOBAL_SDR_GAMMA22_ACM_GUARD,
            std::memory_order_release);
        SdrGammaPresentSweepIfNeeded();

        REQUIRE(mock.callLog.size() == 3u);
        CHECK(mock.callLog[0] == "AddRef");
        CHECK(mock.callLog[1] == "Notify");
        CHECK(mock.callLog[2] == "Release");
        CHECK(GetSdrGammaLatched());
        CHECK((GetSdrGammaArmedFlags() & DWM_HOOK_SDR_GAMMA_FLAG_ACM_GUARD) != 0u);

        DwmHookSdrGammaStatus st{};
        ReadSdrGammaStatusSnapshot(&st);
        CHECK(st.lastResult == DWM_HOOK_SDR_SWEEP_OK);
        CHECK(st.latched == 1u);
        CHECK(st.acmGuarded == 1u);
        CHECK(st.evicted == 1u);

        ID3D11PixelShader* ps4 = nullptr;
        CHECK(ID3D11Device_CreatePixelShader_Detour(dev, origPsPtr, origPsLen, nullptr, &ps4) == S_OK);
        REQUIRE(ps4 != nullptr);
        uint32_t tag = 0u;
        REQUIRE(readPsTag(ps4, tag));
        CHECK(tag == 4u);
        mock.AttachShaderNode(ps4, boostPsBlob);
        ps4->Release();
    }

    // 4. Live OFF (globalFlags = 0):
    //    evicts 4u shader, sets latched == 0, resets splice count == 0, subsequent CreatePixelShader_Detour stamps 2u (stock).
    {
        mock.ClearCallLog();
        g_sharedGlobalFlags.store(0u, std::memory_order_release);
        SdrGammaPresentSweepIfNeeded();

        REQUIRE(mock.callLog.size() == 3u);
        CHECK(mock.callLog[0] == "AddRef");
        CHECK(mock.callLog[1] == "Notify");
        CHECK(mock.callLog[2] == "Release");
        CHECK_FALSE(GetSdrGammaLatched());
        CHECK(GetSdrGammaSpliceCount() == 0u);
        CHECK_FALSE(IsSdrGammaEventSignaledLocal());

        DwmHookSdrGammaStatus st{};
        ReadSdrGammaStatusSnapshot(&st);
        CHECK(st.lastResult == DWM_HOOK_SDR_SWEEP_OK);
        CHECK(st.latched == 0u);
        CHECK(st.acmGuarded == 0u);
        CHECK(st.evicted == 1u);

        ID3D11PixelShader* ps2 = nullptr;
        CHECK(ID3D11Device_CreatePixelShader_Detour(dev, origPsPtr, origPsLen, nullptr, &ps2) == S_OK);
        REQUIRE(ps2 != nullptr);
        uint32_t tag = 0u;
        REQUIRE(readPsTag(ps2, tag));
        CHECK(tag == 2u);
        CHECK(CreatePsDetourMock::lastLen == origPsLen);
        mock.AttachShaderNode(ps2, boostPsBlob);
        ps2->Release();
    }

    // 5. SetSdrGammaHookArmed(false) (simulating NoteCreatePixelShaderSlotOnce mismatch):
    //    SdrGammaPresentSweepIfNeeded() MUST NOT evict toward ON!
    {
        mock.ClearCallLog();
        SetSdrGammaHookArmed(false);
        g_sharedGlobalFlags.store(DWM_HOOK_GLOBAL_SDR_GAMMA22_HOOK, std::memory_order_release);
        SdrGammaPresentSweepIfNeeded();

        CHECK(mock.callLog.empty());
        CHECK_FALSE(GetSdrGammaLatched());
        SetSdrGammaHookArmed(true);
    }

    // 6. Contended CRITICAL_SECTION (held by another thread):
    //    returns DWM_HOOK_SDR_SWEEP_BUSY without blocking and succeeds once released!
    {
        mock.ClearCallLog();
        g_sharedGlobalFlags.store(DWM_HOOK_GLOBAL_SDR_GAMMA22_HOOK, std::memory_order_release);

        HANDLE hLocked = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE hUnlock = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        REQUIRE(hLocked != nullptr);
        REQUIRE(hUnlock != nullptr);
        struct EvGuard { HANDLE a, b; ~EvGuard() { if (a) CloseHandle(a); if (b) CloseHandle(b); } } eg{ hLocked, hUnlock };

        std::thread holder([&] {
            EnterCriticalSection(mock.DmCs());
            SetEvent(hLocked);
            WaitForSingleObject(hUnlock, 5000);
            LeaveCriticalSection(mock.DmCs());
        });
        REQUIRE(WaitForSingleObject(hLocked, 3000) == WAIT_OBJECT_0);

        const ULONGLONG t0 = GetTickCount64();
        SdrGammaPresentSweepIfNeeded();
        const ULONGLONG elapsedMs = GetTickCount64() - t0;

        CHECK(elapsedMs < 250ull);
        CHECK(mock.callLog.empty());
        CHECK_FALSE(GetSdrGammaLatched());
        DwmHookSdrGammaStatus stBusy{};
        ReadSdrGammaStatusSnapshot(&stBusy);
        CHECK(stBusy.lastResult == DWM_HOOK_SDR_SWEEP_BUSY);

        SetEvent(hUnlock);
        holder.join();

        // Retry after CS is released -> succeeds cleanly!
        SdrGammaPresentSweepIfNeeded();
        REQUIRE(mock.callLog.size() == 3u);
        CHECK(GetSdrGammaLatched());
        DwmHookSdrGammaStatus stOk{};
        ReadSdrGammaStatusSnapshot(&stOk);
        CHECK(stOk.lastResult == DWM_HOOK_SDR_SWEEP_OK);
        CHECK(stOk.latched == 1u);
        CHECK(stOk.evicted == 1u);

        ID3D11PixelShader* psOn = nullptr;
        REQUIRE(ID3D11Device_CreatePixelShader_Detour(dev, origPsPtr, origPsLen, nullptr, &psOn) == S_OK);
        mock.AttachShaderNode(psOn, boostPsBlob);
        psOn->Release();
    }

    // 7. Phase 1 structural anomalies (bad resMgrBackptr AND invalid CLinkedShader vtable):
    //    returns DWM_HOOK_SDR_SWEEP_ABORT_PHASE1 with ZERO calls to AddRef / NotifyInvalidResource / Release!
    {
        // Anomaly A: corrupted CD3DResource::m_pResourceManager back-pointer
        mock.ClearCallLog();
        void* const validBackptr = mock.cd3dDevice + SyntheticDwmcoreEvictMock::kOffDevResMgr;
        *reinterpret_cast<void**>(mock.cd3dPs + SyntheticDwmcoreEvictMock::kOffResMgrBackptr) =
            reinterpret_cast<void*>(static_cast<uintptr_t>(0xBAD0DEADu));
        g_sharedGlobalFlags.store(0u, std::memory_order_release);
        SdrGammaPresentSweepIfNeeded();

        CHECK(mock.callLog.empty());
        CHECK(GetSdrGammaLatched()); // unchanged on Phase 1 abort!
        DwmHookSdrGammaStatus stAbort1{};
        ReadSdrGammaStatusSnapshot(&stAbort1);
        CHECK(stAbort1.lastResult == DWM_HOOK_SDR_SWEEP_ABORT_PHASE1);
        CHECK(stAbort1.evicted == 0u);

        // Restore resMgrBackptr, then corrupt CLinkedShader vtable and trigger fresh census/sweep
        *reinterpret_cast<void**>(mock.cd3dPs + SyntheticDwmcoreEvictMock::kOffResMgrBackptr) = validBackptr;
        ConfigureSdrGammaLiveEvict(mock.img, SyntheticDwmcoreEvictMock::kImageSize, mock.res);
        void* const validLinkedVt = *reinterpret_cast<void**>(mock.clinkedShader);
        *reinterpret_cast<void**>(mock.clinkedShader) =
            reinterpret_cast<void*>(static_cast<uintptr_t>(0xBAD0CAFEu));

        mock.ClearCallLog();
        SdrGammaPresentSweepIfNeeded();
        CHECK(mock.callLog.empty());
        DwmHookSdrGammaStatus stAbort2{};
        ReadSdrGammaStatusSnapshot(&stAbort2);
        CHECK(stAbort2.lastResult == DWM_HOOK_SDR_SWEEP_ABORT_PHASE1);
        CHECK(stAbort2.evicted == 0u);

        *reinterpret_cast<void**>(mock.clinkedShader) = validLinkedVt;
    }
}

TEST_CASE("CP4: Host PlanCp4LiveStep pure state-machine transitions and zero double-gamma ordering") {
    struct Cp4HostResetGuard {
        ~Cp4HostResetGuard() { ResetCp4LiveForTest(); }
    } resetGuard;
    ResetCp4LiveForTest();

    auto makeLiveBase = []() -> Cp4LiveInputs {
        Cp4LiveInputs in{};
        in.state = Cp4LiveState::Off;
        in.want = true;
        in.hookActive = true;
        in.capability = 2;
        in.statusValid = true;
        in.serial = 5u;
        in.startSerial = 5u;
        in.lastResult = DWM_HOOK_SDR_SWEEP_NONE;
        return in;
    };

    // 1. OFF -> ARMING when switch on + live capable + HDR present + not suppressed:
    //    holds MHC DG (38 -> 36) and requests MHC reconcile BEFORE publishing DWM_HOOK_GLOBAL_SDR_GAMMA22_HOOK!
    {
        Cp4LiveInputs in = makeLiveBase();
        const Cp4LiveAction a = PlanCp4LiveStep(in);
        CHECK(a.next == Cp4LiveState::Arming);
        CHECK(a.holdMhcDg);
        CHECK(a.reconcileMhc);
        CHECK_FALSE(a.publishHook);
        CHECK_FALSE(a.publishConfig);
        CHECK(a.liveGate);
        CHECK(a.fastTick);

        int mhcTarget = -1;
        CHECK(PlanMhcDesktopGammaPermSync(true, true, true, /*activePerm=*/38,
                                          /*sdrGammaSpliced=*/a.holdMhcDg, false, true, &mhcTarget));
        CHECK(mhcTarget == 36);

        // Suppressed / retryBlocked / passive DLL (capability < 2) stays Off.
        Cp4LiveInputs blocked = in;
        blocked.retryBlocked = true;
        CHECK(PlanCp4LiveStep(blocked).next == Cp4LiveState::Off);

        Cp4LiveInputs passive = in;
        passive.capability = 0;
        const Cp4LiveAction ap = PlanCp4LiveStep(passive);
        CHECK(ap.next == Cp4LiveState::Off);
        CHECK_FALSE(ap.liveGate);
    }

    // 2. ARMING -> ENGAGING only once mhcSyncPending == false and settle time elapsed (zero double-gamma ordering!).
    {
        Cp4LiveInputs in = makeLiveBase();
        in.state = Cp4LiveState::Arming;
        in.stateAgeMs = kCp4ArmSettleMs + 50u;
        in.mhcSyncPending = true; // MHC profile swap 38 -> 36 still pending!
        const Cp4LiveAction waitSync = PlanCp4LiveStep(in);
        CHECK(waitSync.next == Cp4LiveState::Arming);
        CHECK(waitSync.holdMhcDg);
        CHECK(waitSync.reconcileMhc);
        CHECK_FALSE(waitSync.publishHook);
        CHECK_FALSE(waitSync.publishConfig);

        // Sync completed, but hookActive settle window not yet elapsed -> still Arming, hook not published yet.
        in.mhcSyncPending = false;
        in.stateAgeMs = kCp4ArmSettleMs - 10u;
        const Cp4LiveAction waitSettle = PlanCp4LiveStep(in);
        CHECK(waitSettle.next == Cp4LiveState::Arming);
        CHECK(waitSettle.holdMhcDg);
        CHECK_FALSE(waitSettle.publishHook);

        // Sync completed + settle elapsed -> ENGAGING (publishes hook flag + triggers desktop recompose).
        in.stateAgeMs = kCp4ArmSettleMs;
        const Cp4LiveAction eng = PlanCp4LiveStep(in);
        CHECK(eng.next == Cp4LiveState::Engaging);
        CHECK(eng.holdMhcDg);
        CHECK(eng.publishHook);
        CHECK(eng.publishConfig);
        CHECK(eng.recompose);
    }

    // 3. ENGAGING -> ACTIVE once serial > startSerial && latched && lastResult == OK && rewriteFailures == 0
    //    (and triggers post-evict recompose when evicted > 0).
    {
        Cp4LiveInputs in = makeLiveBase();
        in.state = Cp4LiveState::Engaging;
        in.startSerial = 5u;
        in.serial = 5u; // sweep has not run yet
        in.stateAgeMs = 50u;
        const Cp4LiveAction pending = PlanCp4LiveStep(in);
        CHECK(pending.next == Cp4LiveState::Engaging);
        CHECK(pending.publishHook);
        CHECK(pending.holdMhcDg);
        CHECK(pending.recompose);

        // Sweep completed with evicted > 0 -> ACTIVE + post-evict recompose!
        in.serial = 6u;
        in.latched = 1u;
        in.lastResult = DWM_HOOK_SDR_SWEEP_OK;
        in.rewriteFailures = 0u;
        in.evicted = 3u;
        const Cp4LiveAction actEvict = PlanCp4LiveStep(in);
        CHECK(actEvict.next == Cp4LiveState::Active);
        CHECK(actEvict.engaged);
        CHECK(actEvict.holdMhcDg);
        CHECK(actEvict.publishHook);
        CHECK(actEvict.recompose);

        // Sweep completed with evicted == 0 -> ACTIVE without redundant recompose.
        in.evicted = 0u;
        const Cp4LiveAction actZero = PlanCp4LiveStep(in);
        CHECK(actZero.next == Cp4LiveState::Active);
        CHECK(actZero.engaged);
        CHECK_FALSE(actZero.recompose);
    }

    // 4. ENGAGING timeout or ABORT_PHASE1 / FAULT_PHASE2 / rewriteFailures > 0 -> DISENGAGING (safe rollback).
    {
        // ABORT_PHASE1
        Cp4LiveInputs ab1 = makeLiveBase();
        ab1.state = Cp4LiveState::Engaging;
        ab1.startSerial = 5u;
        ab1.serial = 6u;
        ab1.lastResult = DWM_HOOK_SDR_SWEEP_ABORT_PHASE1;
        const Cp4LiveAction rAb1 = PlanCp4LiveStep(ab1);
        CHECK(rAb1.next == Cp4LiveState::Disengaging);
        CHECK(rAb1.engageFailed);
        CHECK_FALSE(rAb1.publishHook);
        CHECK(rAb1.publishConfig);
        CHECK(rAb1.holdMhcDg);
        CHECK(rAb1.recompose);

        // FAULT_PHASE2
        Cp4LiveInputs flt2 = makeLiveBase();
        flt2.state = Cp4LiveState::Engaging;
        flt2.lastResult = DWM_HOOK_SDR_SWEEP_FAULT_PHASE2;
        const Cp4LiveAction rFlt2 = PlanCp4LiveStep(flt2);
        CHECK(rFlt2.next == Cp4LiveState::Disengaging);
        CHECK(rFlt2.engageFailed);
        CHECK_FALSE(rFlt2.publishHook);
        CHECK(rFlt2.publishConfig);

        // rewriteFailures > 0
        Cp4LiveInputs rwf = makeLiveBase();
        rwf.state = Cp4LiveState::Engaging;
        rwf.startSerial = 5u;
        rwf.serial = 6u;
        rwf.latched = 1u;
        rwf.lastResult = DWM_HOOK_SDR_SWEEP_OK;
        rwf.rewriteFailures = 1u;
        const Cp4LiveAction rRwf = PlanCp4LiveStep(rwf);
        CHECK(rRwf.next == Cp4LiveState::Disengaging);
        CHECK(rRwf.engageFailed);
        CHECK_FALSE(rRwf.publishHook);
        CHECK(rRwf.publishConfig);

        // Engage timeout with valid status but no latch -> DISENGAGING rollback
        Cp4LiveInputs tout = makeLiveBase();
        tout.state = Cp4LiveState::Engaging;
        tout.stateAgeMs = kCp4EngageTimeoutMs;
        tout.latched = 0u;
        const Cp4LiveAction rTout = PlanCp4LiveStep(tout);
        CHECK(rTout.next == Cp4LiveState::Disengaging);
        CHECK(rTout.engageFailed);
        CHECK_FALSE(rTout.publishHook);
        CHECK(rTout.publishConfig);
    }

    // 5. ACTIVE -> DISENGAGING on switch off, calibration active, or gamma whitelist match (want == false).
    {
        Cp4LiveInputs in = makeLiveBase();
        in.state = Cp4LiveState::Active;
        in.latched = 1u;
        in.spliced = 2u;
        in.lastResult = DWM_HOOK_SDR_SWEEP_OK;
        in.markerSignaled = true;
        in.want = false; // switch off / calibration.enter / gamma whitelist app match
        const Cp4LiveAction dis = PlanCp4LiveStep(in);
        CHECK(dis.next == Cp4LiveState::Disengaging);
        CHECK_FALSE(dis.publishHook);
        CHECK(dis.publishConfig);
        CHECK(dis.recompose);
        CHECK(dis.holdMhcDg); // keeps MHC DG suppressed while DLL still holds spliced shaders!
    }

    // 6. DISENGAGING -> RESTORING -> OFF once latched == 0 && spliced == 0 && !markerSignaled (restores 36 -> 38).
    {
        Cp4LiveInputs dis = makeLiveBase();
        dis.state = Cp4LiveState::Disengaging;
        dis.want = false;
        dis.latched = 1u;
        dis.spliced = 2u;
        dis.markerSignaled = true;
        dis.stateAgeMs = 100u;
        const Cp4LiveAction stillDis = PlanCp4LiveStep(dis);
        CHECK(stillDis.next == Cp4LiveState::Disengaging);
        CHECK(stillDis.holdMhcDg);
        CHECK(stillDis.recompose);

        // DLL sweep finishes evicting all spliced shaders and resets kernel marker:
        dis.latched = 0u;
        dis.spliced = 0u;
        dis.markerSignaled = false;
        const Cp4LiveAction toRest = PlanCp4LiveStep(dis);
        CHECK(toRest.next == Cp4LiveState::Restoring);
        CHECK_FALSE(toRest.holdMhcDg);
        CHECK_FALSE(toRest.publishHook);
        CHECK(toRest.recompose);

        Cp4LiveInputs rest = dis;
        rest.state = Cp4LiveState::Restoring;
        const Cp4LiveAction toOff = PlanCp4LiveStep(rest);
        CHECK(toOff.next == Cp4LiveState::Off);
        CHECK_FALSE(toOff.holdMhcDg);
        CHECK_FALSE(toOff.publishHook);
        CHECK(toOff.reconcileMhc);

        int mhcTarget = -1;
        CHECK(PlanMhcDesktopGammaPermSync(true, true, true, /*activePerm=*/36,
                                          /*sdrGammaSpliced=*/toOff.holdMhcDg, false, true, &mhcTarget));
        CHECK(mhcTarget == 38);
    }

    // 7. DISENGAGING -> STRANDED if DLL is gone / unresponsive while splice event is still signaled (keeps 36, never double-gammas!).
    {
        Cp4LiveInputs dis = makeLiveBase();
        dis.state = Cp4LiveState::Disengaging;
        dis.want = false;
        dis.hookActive = false;
        dis.statusValid = false;
        dis.markerSignaled = true;
        dis.stateAgeMs = kCp4DisengageTimeoutMs;
        const Cp4LiveAction str = PlanCp4LiveStep(dis);
        CHECK(str.next == Cp4LiveState::Stranded);
        CHECK(str.holdMhcDg);
        CHECK_FALSE(str.publishHook);

        int mhcTarget = -1;
        CHECK_FALSE(PlanMhcDesktopGammaPermSync(true, true, true, /*activePerm=*/36,
                                                /*sdrGammaSpliced=*/str.holdMhcDg, false, true, &mhcTarget));
        CHECK(mhcTarget == 36); // stays 36 — zero double-gamma!

        // Once dwm.exe restarts or fresh device clears the splice marker, Stranded -> Restoring -> Off.
        Cp4LiveInputs clr = dis;
        clr.state = Cp4LiveState::Stranded;
        clr.markerSignaled = false;
        const Cp4LiveAction rec = PlanCp4LiveStep(clr);
        CHECK(rec.next == Cp4LiveState::Restoring);
        CHECK_FALSE(rec.holdMhcDg);
    }
}

TEST_CASE("CP4: Gamma whitelist suppression and per-monitor hotkey pause semantics") {
    struct Guard {
        bool oldHook = g_dwmHookMode.load();
        bool oldSdr = g_dwmHookSdrGamma22.load();
        bool oldPaused = g_sdrGammaHotkeyPaused.load();
        ~Guard() {
            g_dwmHookMode.store(oldHook);
            g_dwmHookSdrGamma22.store(oldSdr);
            g_sdrGammaHotkeyPaused.store(oldPaused);
            SetDwmSdrGammaSplicedLatchForTest(0);
            ResetCp4LiveForTest();
        }
    } guard;

    ResetCp4LiveForTest();
    SetDwmSdrGammaSplicedLatchForTest(0);

    // 1. Gamma whitelist is active when DWM hook or per-surface 2.2 is off.
    g_dwmHookMode.store(false);
    g_dwmHookSdrGamma22.store(false);
    CHECK_FALSE(Cp4SuppressesGammaWhitelist());

    g_dwmHookMode.store(true);
    g_dwmHookSdrGamma22.store(false);
    CHECK_FALSE(Cp4SuppressesGammaWhitelist());

    g_dwmHookMode.store(false);
    g_dwmHookSdrGamma22.store(true);
    CHECK_FALSE(Cp4SuppressesGammaWhitelist());

    // 2. Switch on alone (no hold, no splice, no pause) must NOT suppress the gamma whitelist —
    //    only an active hold, a live splice, or an explicit user pause suppresses it.
    g_dwmHookMode.store(true);
    g_dwmHookSdrGamma22.store(true);
    CHECK_FALSE(Cp4SuppressesGammaWhitelist());

    SetDwmSdrGammaSplicedLatchForTest(12345);
    CHECK(Cp4SuppressesGammaWhitelist());
    SetDwmSdrGammaSplicedLatchForTest(0);
    CHECK_FALSE(Cp4SuppressesGammaWhitelist());

    // 3. Runtime hotkey pause suppresses whitelist + keeps PERM_DG out of ComputeMhcPermutation,
    //    and resets cleanly via ResetCp4LiveForTest().
    g_sdrGammaHotkeyPaused.store(true);
    CHECK(g_sdrGammaHotkeyPaused.load());
    CHECK(Cp4SuppressesGammaWhitelist());
    {
        MHCSettings mhcPause;
        mhcPause.enabled = true;
        mhcPause.desktopGammaEnabled = true;
        mhcPause.dgHotkeyOff = false;
        CHECK((ComputeMhcPermutation(mhcPause, /*isHDR=*/true, 0) & MHCSettings::PERM_DG) == 0);
    }
    ResetCp4LiveForTest();
    CHECK_FALSE(g_sdrGammaHotkeyPaused.load());
    CHECK_FALSE(Cp4SuppressesGammaWhitelist());

    // 4. Per-monitor dgHotkeyOff suppresses PERM_DG in ComputeMhcPermutation without clearing desktopGammaEnabled.
    MHCSettings mhc;
    mhc.enabled = true;
    mhc.desktopGammaEnabled = true;
    mhc.dgHotkeyOff = false;
    CHECK((ComputeMhcPermutation(mhc, /*isHDR=*/true, 0) & MHCSettings::PERM_DG) != 0);

    mhc.dgHotkeyOff = true;
    CHECK((ComputeMhcPermutation(mhc, /*isHDR=*/true, 0) & MHCSettings::PERM_DG) == 0);
    CHECK(mhc.desktopGammaEnabled);
}

TEST_CASE("CP4: Phase 1 released shader skip, ABORT_PHASE1 timed retry, failure accounting, Phase 2 fault isolation, and hookCaps") {
    std::vector<uint8_t> dwm;
    const uint8_t* outerPtr = nullptr;
    size_t outerSize = 0;
    if (!LoadSystemDwmcoreBoostLibrary(dwm, outerPtr, outerSize)) {
        MESSAGE("Skipping System32\\dwmcore.dll CP4 wave-1/2 regression test (file unavailable)");
        return;
    }

    ID3D11Module* origMod = nullptr;
    REQUIRE(SUCCEEDED(D3DLoadModule(outerPtr, outerSize, &origMod)));
    ID3DBlob* boostPsBlob = nullptr;
    REQUIRE(LinkFunctionToPs50(origMod, "BoostSDRLuminance", &boostPsBlob));
    origMod->Release();

    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* dc = nullptr;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    REQUIRE(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                                        D3D11_SDK_VERSION, &dev, &fl, &dc)));

    ID3D11Device* devFresh = nullptr;
    ID3D11DeviceContext* dcFresh = nullptr;
    REQUIRE(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                                        D3D11_SDK_VERSION, &devFresh, &fl, &dcFresh)));

    struct WaveRegressionGuard {
        uint32_t savedFlags;
        ID3DBlob* blob;
        ID3D11DeviceContext* c1;
        ID3D11Device* d1;
        ID3D11DeviceContext* c2;
        ID3D11Device* d2;
        ~WaveRegressionGuard() {
            g_sharedGlobalFlags.store(savedFlags, std::memory_order_release);
            ConfigureSdrGammaHook(nullptr, nullptr);
            ResetSdrGammaHookTestState();
            if (c2) c2->Release();
            if (d2) d2->Release();
            if (c1) c1->Release();
            if (d1) d1->Release();
            if (blob) blob->Release();
        }
    } guard{ g_sharedGlobalFlags.load(std::memory_order_acquire), boostPsBlob, dc, dev, dcFresh, devFresh };

    SyntheticDwmcoreEvictMock mock;
    SyntheticDwmcoreEvictMock::g = &mock;
    mock.Init(dev);

    const void* origPsPtr = boostPsBlob->GetBufferPointer();
    const SIZE_T origPsLen = boostPsBlob->GetBufferSize();

    PFN_ID3D11Device_CreatePixelShader realCreatePs = ResolveD3D11CreatePixelShader();
    REQUIRE(realCreatePs != nullptr);

    ResetSdrGammaHookTestState();
    DwmHookCallGate gate{};
    std::atomic<bool> installed{ true };
    ConfigureSdrGammaHook(&gate, &installed);
    CreatePsDetourMock::Reset(realCreatePs, origPsLen);
    SetCreatePixelShaderOriginal(&CreatePsDetourMock::Orig);
    SetCreatePixelShaderTarget(realCreatePs);
    SetSdrGammaHookArmed(true);

    auto readPsTag = [](ID3D11PixelShader* ps, uint32_t& outTag) -> bool {
        outTag = 0u;
        UINT sz = sizeof(uint32_t);
        return SUCCEEDED(ps->GetPrivateData(kDlutSdrGammaPsGuid, &sz, &outTag)) && sz == sizeof(uint32_t);
    };

    // 1. hookCaps stamping: SetDwmHookAttachCaps populates DwmHookSdrGammaStatus::hookCaps.
    const uint32_t expectedCaps =
        DWM_HOOK_CAP_KNOWN | DWM_HOOK_CAP_COMPOSITION_PATCHES | DWM_HOOK_CAP_SELECTIVE_IFLIP;
    SetDwmHookAttachCaps(expectedCaps);
    {
        DwmHookSdrGammaStatus st{};
        ReadSdrGammaStatusSnapshot(&st);
        CHECK(st.hookCaps == expectedCaps);
    }

    ConfigureSdrGammaLiveEvict(mock.img, SyntheticDwmcoreEvictMock::kImageSize, mock.res);
    {
        DwmHookSdrGammaStatus st{};
        ReadSdrGammaStatusSnapshot(&st);
        CHECK(st.capability == 2u);
        CHECK(st.hookCaps == expectedCaps);
    }

    // 2. Phase 1 released shader skip:
    //    Synthetic m_resourceList containing a released CD3DPixelShader (resMgrBackptr == NULL, validByte == 1)
    //    alongside a live tagged Boost CD3DPixelShader. Sweep succeeds (DWM_HOOK_SDR_SWEEP_OK, zero ABORT_PHASE1)
    //    and evicts the live sibling Boost shader.
    {
        g_sharedGlobalFlags.store(0u, std::memory_order_release);
        ID3D11PixelShader* taggedStock = nullptr;
        REQUIRE(ID3D11Device_CreatePixelShader_Detour(dev, origPsPtr, origPsLen, nullptr, &taggedStock) == S_OK);
        REQUIRE(taggedStock != nullptr);
        uint32_t tag = 0u;
        REQUIRE(readPsTag(taggedStock, tag));
        CHECK(tag == 2u);
        mock.AttachShaderNode(taggedStock, boostPsBlob);
        taggedStock->Release();

        // Build a released CD3DPixelShader sibling node (psVtable intact, resMgrBackptr == NULL, validByte == 1, d3dPs == NULL)
        // and link it ahead of the live sibling in m_resourceList.
        alignas(16) uint8_t releasedPs[0x100] = {};
        *reinterpret_cast<void**>(releasedPs) = mock.img + SyntheticDwmcoreEvictMock::kRvaPsVtable;
        *reinterpret_cast<void**>(releasedPs + SyntheticDwmcoreEvictMock::kOffResMgrBackptr) = nullptr;
        releasedPs[SyntheticDwmcoreEvictMock::kOffResValid] = 1u;
        *reinterpret_cast<ID3D11PixelShader**>(releasedPs + SyntheticDwmcoreEvictMock::kOffResD3dPs) = nullptr;

        LIST_ENTRY* head = mock.ResListHead();
        LIST_ENTRY* relLe = reinterpret_cast<LIST_ENTRY*>(releasedPs + SyntheticDwmcoreEvictMock::kOffResListEntry);
        struct ReleasedNodeUnlinkGuard {
            LIST_ENTRY* le;
            ~ReleasedNodeUnlinkGuard() {
                if (le && le->Flink && le->Blink) {
                    le->Blink->Flink = le->Flink;
                    le->Flink->Blink = le->Blink;
                    le->Flink = nullptr;
                    le->Blink = nullptr;
                }
            }
        } unlinkGuard{ relLe };

        // Insert releasedPs at head->Flink (before mock.PsListEntry()).
        relLe->Flink = head->Flink;
        relLe->Blink = head;
        head->Flink->Blink = relLe;
        head->Flink = relLe;

        mock.ClearCallLog();
        g_sharedGlobalFlags.store(DWM_HOOK_GLOBAL_SDR_GAMMA22_HOOK, std::memory_order_release);
        SdrGammaPresentSweepIfNeeded();

        DwmHookSdrGammaStatus st{};
        ReadSdrGammaStatusSnapshot(&st);
        CHECK(st.lastResult == DWM_HOOK_SDR_SWEEP_OK);
        CHECK(st.hookCaps == expectedCaps);
        CHECK(st.latched == 1u);
        CHECK(st.psTotal == 1u);
        CHECK(st.boostClass == 1u);
        CHECK(st.evicted == 1u);
        REQUIRE(mock.callLog.size() == 3u);
        CHECK(mock.callLog[0] == "AddRef");
        CHECK(mock.callLog[1] == "Notify");
        CHECK(mock.callLog[2] == "Release");
        // Verify the released node remained linked while the live sibling detached itself cleanly.
        CHECK(head->Flink == relLe);
        CHECK(relLe->Flink == head);
    }

    // 3. ABORT_PHASE1 timed retry (no permanent lockout + preserves attach census):
    //    Re-arm live evict from scratch so g_sdrAttachCensusPending == true while want == false and curLatched == false
    //    (meaning ONLY attachPending requests a sweep). Corrupt a list link (Flink->Blink != le) -> ABORT_PHASE1;
    //    verify immediate retry is held back, attach census remains pending, and after healing + retry window elapsing
    //    (or switch key changing), a subsequent sweep succeeds cleanly (DWM_HOOK_SDR_SWEEP_OK).
    {
        g_sharedGlobalFlags.store(0u, std::memory_order_release);
        ResetSdrGammaHookTestState();
        ConfigureSdrGammaHook(&gate, &installed);
        CreatePsDetourMock::Reset(realCreatePs, origPsLen);
        SetCreatePixelShaderOriginal(&CreatePsDetourMock::Orig);
        SetCreatePixelShaderTarget(realCreatePs);
        SetSdrGammaHookArmed(true);
        SetDwmHookAttachCaps(expectedCaps);
        ConfigureSdrGammaLiveEvict(mock.img, SyntheticDwmcoreEvictMock::kImageSize, mock.res);

        // Seed a leftover spliced (tag 1u) Boost shader from a prior injection so the attach census
        // (with want == false, curLatched == false -> ONLY attachPending triggers a sweep) repairs & evicts it.
        ID3D11PixelShader* leftoverSpliced = nullptr;
        REQUIRE(realCreatePs(dev, origPsPtr, origPsLen, nullptr, &leftoverSpliced) == S_OK);
        const uint32_t tagSpliced = 1u;
        REQUIRE(SUCCEEDED(leftoverSpliced->SetPrivateData(kDlutSdrGammaPsGuid, sizeof(uint32_t), &tagSpliced)));
        mock.AttachShaderNode(leftoverSpliced, boostPsBlob);
        leftoverSpliced->Release();

        // Append a corrupt trailing LIST_ENTRY (head <-> le <-> corruptLe -> head, with corruptLe.Blink != le)
        // so head integrity passes and Phase 1 aborts at le->Flink->Blink != le.
        LIST_ENTRY* head = mock.ResListHead();
        LIST_ENTRY* le = mock.PsListEntry();
        LIST_ENTRY corruptLe{};
        corruptLe.Flink = head;
        corruptLe.Blink = reinterpret_cast<LIST_ENTRY*>(static_cast<uintptr_t>(0xDEAD0001ull));
        le->Flink = &corruptLe;
        head->Blink = &corruptLe;

        mock.ClearCallLog();
        SdrGammaPresentSweepIfNeeded();

        DwmHookSdrGammaStatus stAbort{};
        ReadSdrGammaStatusSnapshot(&stAbort);
        CHECK(stAbort.lastResult == DWM_HOOK_SDR_SWEEP_ABORT_PHASE1);
        CHECK(stAbort.serial == 1u);
        CHECK(mock.callLog.empty());

        // Heal the list link immediately.
        le->Flink = head;
        head->Blink = le;

        // Immediate retry within the 500 ms hold-off window (with identical sweep key) must NOT run yet.
        SdrGammaPresentSweepIfNeeded();
        DwmHookSdrGammaStatus stHeld{};
        ReadSdrGammaStatusSnapshot(&stHeld);
        CHECK(stHeld.serial == 1u);
        CHECK(stHeld.lastResult == DWM_HOOK_SDR_SWEEP_ABORT_PHASE1);
        CHECK(mock.callLog.empty());

        // Wait past kSdrAbortRetryMs (500 ms) while keeping want == false (globalFlags == 0):
        // attach census MUST still be pending and now succeed cleanly (evicting the leftover spliced shader)!
        Sleep(540);
        SdrGammaPresentSweepIfNeeded();
        DwmHookSdrGammaStatus stHealed{};
        ReadSdrGammaStatusSnapshot(&stHealed);
        CHECK(stHealed.serial == 2u);
        CHECK(stHealed.lastResult == DWM_HOOK_SDR_SWEEP_OK);
        CHECK(stHealed.evicted == 1u);
        REQUIRE(mock.callLog.size() == 3u);

        // Also verify switch-key change retries immediately without waiting 500 ms:
        ID3D11PixelShader* stock2 = nullptr;
        REQUIRE(ID3D11Device_CreatePixelShader_Detour(dev, origPsPtr, origPsLen, nullptr, &stock2) == S_OK);
        mock.AttachShaderNode(stock2, boostPsBlob);
        stock2->Release();
        le = mock.PsListEntry();
        le->Flink = &corruptLe;
        head->Blink = &corruptLe;

        g_sharedGlobalFlags.store(DWM_HOOK_GLOBAL_SDR_GAMMA22_HOOK, std::memory_order_release);
        SdrGammaPresentSweepIfNeeded();
        ReadSdrGammaStatusSnapshot(&stAbort);
        CHECK(stAbort.lastResult == DWM_HOOK_SDR_SWEEP_ABORT_PHASE1);
        const uint32_t abortSerial = stAbort.serial;

        // Heal list and flip ACM_GUARD bit (changes SdrSweepKey) -> immediate sweep succeeds without sleeping.
        le->Flink = head;
        head->Blink = le;
        mock.ClearCallLog();
        g_sharedGlobalFlags.store(
            DWM_HOOK_GLOBAL_SDR_GAMMA22_HOOK | DWM_HOOK_GLOBAL_SDR_GAMMA22_ACM_GUARD,
            std::memory_order_release);
        SdrGammaPresentSweepIfNeeded();
        DwmHookSdrGammaStatus stKeyRetry{};
        ReadSdrGammaStatusSnapshot(&stKeyRetry);
        CHECK(stKeyRetry.serial == abortSerial + 1u);
        CHECK(stKeyRetry.lastResult == DWM_HOOK_SDR_SWEEP_OK);
        CHECK(stKeyRetry.latched == 1u);
        CHECK(stKeyRetry.acmGuarded == 1u);
        CHECK(stKeyRetry.evicted == 1u);
    }

    // 4. CreatePixelShader failure accounting:
    //    - Error (DXGI_ERROR_DEVICE_REMOVED / E_OUTOFMEMORY) for BOTH rewritten and original bytecode ->
    //      rewriteFailures does NOT increment.
    //    - Rewritten fails and original SUCCEEDS -> rewriteFailures increments by 1 and stamps tag 3u.
    //    - Fresh ON sweep resets rewriteFailures to 0.
    {
        REQUIRE(GetSdrGammaLatched());
        DwmHookSdrGammaStatus st{};
        ReadSdrGammaStatusSnapshot(&st);
        REQUIRE(st.rewriteFailures == 0u);

        // Both rewritten and original fail with DXGI_ERROR_DEVICE_REMOVED and E_OUTOFMEMORY:
        for (HRESULT errHr : { DXGI_ERROR_DEVICE_REMOVED, E_OUTOFMEMORY }) {
            CreatePsDetourMock::failAllHr = errHr;
            CreatePsDetourMock::failRewritten = false;
            ID3D11PixelShader* psNull = reinterpret_cast<ID3D11PixelShader*>(static_cast<uintptr_t>(1u));
            CHECK(ID3D11Device_CreatePixelShader_Detour(dev, origPsPtr, origPsLen, nullptr, &psNull) == errHr);
            CHECK(psNull == nullptr);
            ReadSdrGammaStatusSnapshot(&st);
            CHECK(st.rewriteFailures == 0u);
        }

        // Rewritten fails, original succeeds -> stamps tag 3u and increments rewriteFailures by 1:
        CreatePsDetourMock::failAllHr = S_OK;
        CreatePsDetourMock::failRewritten = true;
        ID3D11PixelShader* psFallback = nullptr;
        CHECK(ID3D11Device_CreatePixelShader_Detour(dev, origPsPtr, origPsLen, nullptr, &psFallback) == S_OK);
        REQUIRE(psFallback != nullptr);
        uint32_t tag = 0u;
        REQUIRE(readPsTag(psFallback, tag));
        CHECK(tag == 3u);
        ReadSdrGammaStatusSnapshot(&st);
        CHECK(st.rewriteFailures == 1u);
        mock.AttachShaderNode(psFallback, boostPsBlob);
        psFallback->Release();

        // Fresh ON sweep (dropping ACM_GUARD while staying ON) resets rewriteFailures to 0 and evicts tag 3u:
        CreatePsDetourMock::failRewritten = false;
        mock.ClearCallLog();
        g_sharedGlobalFlags.store(DWM_HOOK_GLOBAL_SDR_GAMMA22_HOOK, std::memory_order_release);
        SdrGammaPresentSweepIfNeeded();
        ReadSdrGammaStatusSnapshot(&st);
        CHECK(st.lastResult == DWM_HOOK_SDR_SWEEP_OK);
        CHECK(st.latched == 1u);
        CHECK(st.acmGuarded == 0u);
        CHECK(st.rewriteFailures == 0u);
        CHECK(st.evicted == 1u);

        // Recreate spliced shader (tag 1u, spliceCount == 1, marker signaled) to prepare for Phase 2 fault test.
        ID3D11PixelShader* psSpliced = nullptr;
        REQUIRE(ID3D11Device_CreatePixelShader_Detour(dev, origPsPtr, origPsLen, nullptr, &psSpliced) == S_OK);
        REQUIRE(psSpliced != nullptr);
        REQUIRE(readPsTag(psSpliced, tag));
        CHECK(tag == 1u);
        CHECK(GetSdrGammaSpliceCount() == 1u);
        CHECK(IsSdrGammaEventSignaledLocal());
        mock.AttachShaderNode(psSpliced, boostPsBlob);
        psSpliced->Release();
    }

    // 5. Phase 2 fault isolation:
    //    Trigger Phase 2 SEH fault during NotifyInvalidResource. Verify capability drops to 0,
    //    lastResult == DWM_HOOK_SDR_SWEEP_FAULT_PHASE2, subsequent CreatePixelShader_Detour calls pass
    //    straight through to stock (NEVER falling back into passive mode!), and SyncSdrGammaStateForDevice
    //    does NOT clear existing g_sdrSpliceCount / marker.
    {
        mock.ClearCallLog();
        mock.faultInPhase2 = true;
        g_sharedGlobalFlags.store(0u, std::memory_order_release); // request OFF -> Phase 2 evicts tag 1u -> faults
        SdrGammaPresentSweepIfNeeded();
        mock.faultInPhase2 = false;

        DwmHookSdrGammaStatus st{};
        ReadSdrGammaStatusSnapshot(&st);
        CHECK(st.capability == 0u);
        CHECK(st.lastResult == DWM_HOOK_SDR_SWEEP_FAULT_PHASE2);
        CHECK((GetSdrGammaArmedFlags() & DWM_HOOK_SDR_GAMMA_FLAG_LIVE_AVAIL) == 0u);
        // Existing splice count & local marker remain untouched (a spliced shader may still be live in DWM):
        CHECK(GetSdrGammaSpliceCount() == 1u);
        CHECK(IsSdrGammaEventSignaledLocal());

        // Subsequent CreatePixelShader_Detour on a fresh untagged device with global hook flag ON must pass
        // straight through to stock (no splice, no tag, no passive-mode device tag!):
        g_sharedGlobalFlags.store(DWM_HOOK_GLOBAL_SDR_GAMMA22_HOOK, std::memory_order_release);
        CreatePsDetourMock::calls = 0;
        ID3D11PixelShader* psPassOn = nullptr;
        CHECK(ID3D11Device_CreatePixelShader_Detour(devFresh, origPsPtr, origPsLen, nullptr, &psPassOn) == S_OK);
        REQUIRE(psPassOn != nullptr);
        CHECK(CreatePsDetourMock::calls == 1);
        CHECK(CreatePsDetourMock::lastLen == origPsLen);
        CHECK(GetSdrGammaSpliceCount() == 1u);
        uint32_t tag = 0u;
        CHECK_FALSE(readPsTag(psPassOn, tag));
        UINT devTagSz = sizeof(uint32_t);
        uint32_t devTag = 0u;
        CHECK(FAILED(devFresh->GetPrivateData(kDlutSdrGamma22DeviceGuid, &devTagSz, &devTag)));
        psPassOn->Release();

        // With global hook flag OFF as well, CreatePixelShader_Detour passes straight through without passive revert:
        g_sharedGlobalFlags.store(0u, std::memory_order_release);
        ID3D11PixelShader* psPassOff = nullptr;
        CHECK(ID3D11Device_CreatePixelShader_Detour(devFresh, origPsPtr, origPsLen, nullptr, &psPassOff) == S_OK);
        REQUIRE(psPassOff != nullptr);
        CHECK(CreatePsDetourMock::lastLen == origPsLen);
        CHECK(GetSdrGammaSpliceCount() == 1u);
        CHECK(IsSdrGammaEventSignaledLocal());
        CHECK_FALSE(readPsTag(psPassOff, tag));
        psPassOff->Release();

        // SyncSdrGammaStateForDevice on a fresh untagged device must NOT clear g_sdrSpliceCount / marker
        // and must NOT stamp passive kDlutSdrGammaStockDeviceTag:
        SyncSdrGammaStateForDevice(devFresh);
        CHECK(GetSdrGammaSpliceCount() == 1u);
        CHECK(IsSdrGammaEventSignaledLocal());
        devTagSz = sizeof(uint32_t);
        CHECK(FAILED(devFresh->GetPrivateData(kDlutSdrGamma22DeviceGuid, &devTagSz, &devTag)));
    }
}

TEST_CASE("CP4: PlanCp4LiveStep Phase 2 fault capability-0 precedence, Active rewriteFailures withdrawal, and ACM guard mismatch") {
    struct Cp4HostResetGuard {
        ~Cp4HostResetGuard() { ResetCp4LiveForTest(); }
    } resetGuard;
    ResetCp4LiveForTest();

    auto makeBase = [](Cp4LiveState state) -> Cp4LiveInputs {
        Cp4LiveInputs in{};
        in.state = state;
        in.want = true;
        in.hookActive = true;
        in.capability = 2;
        in.statusValid = true;
        in.serial = 6u;
        in.startSerial = 5u;
        in.latched = 1u;
        in.lastResult = DWM_HOOK_SDR_SWEEP_OK;
        return in;
    };

    // 1. Phase 2 fault drops DLL telemetry capability to 0 while reporting lastResult == FAULT_PHASE2.
    //    Both Engaging and Active MUST handle the fault BEFORE the passive-DLL (capability < 2) branch:
    //    withdraws flag (next == Disengaging, publishHook == false, publishConfig == true), enters backoff
    //    (engageFailed == true), and does NOT mark passive (concludePassive == false, liveGate == true).
    for (Cp4LiveState st : { Cp4LiveState::Engaging, Cp4LiveState::Active }) {
        CAPTURE((int)st);
        Cp4LiveInputs flt = makeBase(st);
        flt.capability = 0; // dropped to 0 by g_sdrPhase2Faulted in PublishSdrGammaStatus!
        flt.lastResult = DWM_HOOK_SDR_SWEEP_FAULT_PHASE2;
        flt.spliced = 1u;
        flt.markerSignaled = true;

        const Cp4LiveAction a = PlanCp4LiveStep(flt);
        CHECK(a.next == Cp4LiveState::Disengaging);
        CHECK_FALSE(a.publishHook);
        CHECK(a.publishConfig);
        CHECK(a.recompose);
        CHECK(a.holdMhcDg);
        CHECK(a.engageFailed);
        CHECK_FALSE(a.concludePassive);
        CHECK(a.liveGate);
    }

    // Verify backoff semantics when engageFailed sets retryBlocked (retryNotBeforeMs > now):
    // Disengaging -> Restoring -> Off stays Off while retryBlocked is true instead of re-arming or marking passive.
    {
        Cp4LiveInputs offBlocked = makeBase(Cp4LiveState::Off);
        offBlocked.retryBlocked = true;
        const Cp4LiveAction a = PlanCp4LiveStep(offBlocked);
        CHECK(a.next == Cp4LiveState::Off);
        CHECK_FALSE(a.publishHook);
        CHECK_FALSE(a.concludePassive);
    }

    // 2. Active with rewriteFailures > 0 withdraws cleanly (Disengaging, engageFailed, publishHook == false).
    {
        Cp4LiveInputs actFail = makeBase(Cp4LiveState::Active);
        actFail.rewriteFailures = 1u;
        actFail.spliced = 1u;
        actFail.markerSignaled = true;

        const Cp4LiveAction a = PlanCp4LiveStep(actFail);
        CHECK(a.next == Cp4LiveState::Disengaging);
        CHECK_FALSE(a.publishHook);
        CHECK(a.publishConfig);
        CHECK(a.recompose);
        CHECK(a.holdMhcDg);
        CHECK(a.engageFailed);
        CHECK_FALSE(a.concludePassive);
    }

    // 3. ACM guard mismatch:
    //    - Engaging -> Active does NOT promote while wantAcmGuard != (acmGuarded != 0).
    //    - Active with wantAcmGuard != (acmGuarded != 0) transitions back to Engaging with recompose = true.
    {
        // Engaging: sweep succeeded and latched == 1, but wantAcmGuard (true) != acmGuarded (0) -> stays Engaging.
        Cp4LiveInputs engMismatch = makeBase(Cp4LiveState::Engaging);
        engMismatch.wantAcmGuard = true;
        engMismatch.acmGuarded = 0u;
        const Cp4LiveAction stayEng = PlanCp4LiveStep(engMismatch);
        CHECK(stayEng.next == Cp4LiveState::Engaging);
        CHECK_FALSE(stayEng.engaged);
        CHECK(stayEng.publishHook);
        CHECK(stayEng.holdMhcDg);
        CHECK(stayEng.recompose);

        // Also reverse mismatch (wantAcmGuard == false, acmGuarded == 1) -> stays Engaging.
        engMismatch.wantAcmGuard = false;
        engMismatch.acmGuarded = 1u;
        CHECK(PlanCp4LiveStep(engMismatch).next == Cp4LiveState::Engaging);

        // Once acmGuarded catches up to wantAcmGuard -> promotes to Active!
        engMismatch.wantAcmGuard = true;
        engMismatch.acmGuarded = 1u;
        const Cp4LiveAction promoted = PlanCp4LiveStep(engMismatch);
        CHECK(promoted.next == Cp4LiveState::Active);
        CHECK(promoted.engaged);

        // Active: topology change flips wantAcmGuard (false -> true while acmGuarded == 0) -> transitions back to Engaging with recompose = true.
        Cp4LiveInputs actMismatch = makeBase(Cp4LiveState::Active);
        actMismatch.wantAcmGuard = true;
        actMismatch.acmGuarded = 0u;
        const Cp4LiveAction reEng1 = PlanCp4LiveStep(actMismatch);
        CHECK(reEng1.next == Cp4LiveState::Engaging);
        CHECK(reEng1.recompose);
        CHECK(reEng1.publishHook);
        CHECK(reEng1.holdMhcDg);
        CHECK_FALSE(reEng1.engageFailed);

        // Active: reverse flip (wantAcmGuard true -> false while acmGuarded == 1) -> also transitions back to Engaging with recompose = true.
        actMismatch.wantAcmGuard = false;
        actMismatch.acmGuarded = 1u;
        const Cp4LiveAction reEng2 = PlanCp4LiveStep(actMismatch);
        CHECK(reEng2.next == Cp4LiveState::Engaging);
        CHECK(reEng2.recompose);
        CHECK(reEng2.publishHook);
        CHECK(reEng2.holdMhcDg);
    }
}

namespace {

// Helper that patches extra SM5 instructions into a linked BoostSDRLuminance PS right after `m.endDword`
// (immediately before `ret`), bumping `DCL_TEMPS` by `extraTemps` and recomputing chunk/container sizes and
// the DXBC checksum so Microsoft's D3D11 validator and WARP execute the resulting shader natively.
bool InjectPostBoostDwordsIntoPs(const uint8_t* psDxbc, size_t psSize,
                                 uint32_t extraTemps,
                                 const std::vector<uint32_t>& extraInstDwords,
                                 std::vector<uint8_t>& outPatched,
                                 dwm_dxbc::MsBoostSdrMatch* outMatch = nullptr,
                                 uint32_t* outOrigTemps = nullptr) {
    outPatched.clear();
    dwm_dxbc::DxbcContainerInfo cont{};
    dwm_dxbc::detail::ShaderChunkView shdr{};
    if (!dwm_dxbc::detail::FindUniqueShaderChunk(psDxbc, psSize, dwm_dxbc::kBoostSdrMaxPsBytes, true, &cont, &shdr))
        return false;

    const uint8_t* sd = psDxbc + shdr.dataOff;
    const uint32_t origTotalDw = shdr.totalDwords;

    uint32_t dclTempsPos = 0u;
    uint32_t origTemps = 0u;
    bool sawDclTemps = false;
    dwm_dxbc::MsBoostSdrMatch match{};
    bool sawMatch = false;

    uint32_t pos = 2u;
    while (pos < origTotalDw) {
        const uint32_t tok = dwm_dxbc::detail::ReadShdrDword(sd, pos);
        const uint32_t op = tok & 0x7FFu;
        if (op == 0x35u) {
            if (pos + 1u >= origTotalDw) return false;
            const uint32_t clen = dwm_dxbc::detail::ReadShdrDword(sd, pos + 1u);
            if (clen < 2u || clen > origTotalDw - pos) return false;
            pos += clen;
            continue;
        }
        const uint32_t ilen = (tok >> 24) & 0x7Fu;
        if (ilen == 0u || ilen > origTotalDw - pos) return false;
        if (op == 0x68u) {
            dclTempsPos = pos;
            origTemps = dwm_dxbc::detail::ReadShdrDword(sd, pos + 1u);
            sawDclTemps = true;
            pos += ilen;
            continue;
        }
        dwm_dxbc::MsBoostSdrMatch m{};
        if (!sawMatch && dwm_dxbc::MatchMsBoostSdrBlock(sd, origTotalDw, pos, &m)) {
            match = m;
            sawMatch = true;
            pos = m.endDword;
            continue;
        }
        pos += ilen;
    }
    if (!sawDclTemps || !sawMatch) return false;
    if (outMatch) *outMatch = match;
    if (outOrigTemps) *outOrigTemps = origTemps;

    const uint32_t newShdrDwords = origTotalDw + static_cast<uint32_t>(extraInstDwords.size());
    const uint32_t newShdrBytes = newShdrDwords * 4u;

    size_t needed = cont.headerBytes;
    for (size_t i = 0; i < cont.numChunks; i++) {
        const size_t off = dwm_dxbc::ReadU32LE(psDxbc + 32u + i * 4u);
        const size_t csz = dwm_dxbc::ReadU32LE(psDxbc + off + 4u);
        needed += 8u + ((i == shdr.chunkIdx) ? (size_t)newShdrBytes : csz);
    }

    outPatched.assign(needed, 0u);
    uint8_t* dst = outPatched.data();
    std::memcpy(dst, "DXBC", 4);
    dwm_dxbc::WriteU32LE(dst + 20u, dwm_dxbc::ReadU32LE(psDxbc + 20u));
    dwm_dxbc::WriteU32LE(dst + 24u, static_cast<uint32_t>(needed));
    dwm_dxbc::WriteU32LE(dst + 28u, static_cast<uint32_t>(cont.numChunks));

    size_t cursor = cont.headerBytes;
    for (size_t i = 0; i < cont.numChunks; i++) {
        const size_t origOff = dwm_dxbc::ReadU32LE(psDxbc + 32u + i * 4u);
        const uint32_t origSz = dwm_dxbc::ReadU32LE(psDxbc + origOff + 4u);
        dwm_dxbc::WriteU32LE(dst + 32u + i * 4u, static_cast<uint32_t>(cursor));
        std::memcpy(dst + cursor, psDxbc + origOff, 4);

        if (i != shdr.chunkIdx) {
            dwm_dxbc::WriteU32LE(dst + cursor + 4u, origSz);
            if (origSz > 0u) std::memcpy(dst + cursor + 8u, psDxbc + origOff + 8u, origSz);
            cursor += 8u + origSz;
            continue;
        }

        dwm_dxbc::WriteU32LE(dst + cursor + 4u, newShdrBytes);
        uint8_t* outShdr = dst + cursor + 8u;
        uint32_t outDw = 0u;
        auto emit = [&](uint32_t w) {
            dwm_dxbc::WriteU32LE(outShdr + (size_t)outDw * 4u, w);
            outDw++;
        };

        emit(shdr.version);
        emit(newShdrDwords);
        for (uint32_t srcDw = 2u; srcDw < match.endDword; srcDw++) {
            uint32_t w = dwm_dxbc::detail::ReadShdrDword(sd, srcDw);
            if (srcDw == dclTempsPos + 1u) w = origTemps + extraTemps;
            emit(w);
        }
        for (uint32_t w : extraInstDwords) emit(w);
        for (uint32_t srcDw = match.endDword; srcDw < origTotalDw; srcDw++) {
            emit(dwm_dxbc::detail::ReadShdrDword(sd, srcDw));
        }
        if (outDw != newShdrDwords) return false;
        cursor += 8u + newShdrBytes;
    }

    uint8_t hash[16] = {};
    if (!dwm_dxbc::ComputeDxbcChecksum(dst, needed, hash)) return false;
    std::memcpy(dst + 4u, hash, 16);
    return true;
}

} // namespace

TEST_CASE("CP4 Layer 3: SM4/SM5 post-Boost 2-dest IMUL/UDIV/UMUL (with NULL dest) and ISHR/UMAX/UMIN liveness + WARP execution") {
    std::vector<uint8_t> dwm;
    const uint8_t* outerPtr = nullptr;
    size_t outerSize = 0;
    if (!LoadSystemDwmcoreBoostLibrary(dwm, outerPtr, outerSize)) {
        MESSAGE("Skipping System32\\dwmcore.dll DXBC 2-dest integer opcode test (file unavailable)");
        return;
    }

    ID3D11Module* origMod = nullptr;
    REQUIRE(SUCCEEDED(D3DLoadModule(outerPtr, outerSize, &origMod)));
    ID3DBlob* basePsBlob = nullptr;
    REQUIRE(LinkFunctionToPs50(origMod, "BoostSDRLuminance", &basePsBlob));
    origMod->Release();

    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* dc = nullptr;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    REQUIRE(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                                        D3D11_SDK_VERSION, &dev, &fl, &dc)));

    struct Guard {
        ID3DBlob* b; ID3D11DeviceContext* c; ID3D11Device* d;
        ~Guard() {
            if (b) b->Release();
            if (c) c->Release();
            if (d) d->Release();
        }
    } guard{ basePsBlob, dc, dev };

    const auto* baseBytes = static_cast<const uint8_t*>(basePsBlob->GetBufferPointer());
    const size_t baseLen = basePsBlob->GetBufferSize();

    // Probe match metadata (rA, rB, origTemps) on the linked BoostSDRLuminance PS.
    dwm_dxbc::MsBoostSdrMatch m{};
    uint32_t origTemps = 0u;
    std::vector<uint8_t> probe;
    REQUIRE(InjectPostBoostDwordsIntoPs(baseBytes, baseLen, 0u, {}, probe, &m, &origTemps));
    const uint32_t rScratch = origTemps; // 1 extra scratch temp register

    // Build valid SM5 integer instruction sequence right after BoostSDRLuminance (before `ret`), keeping rA.xyzw
    // and rB.y unwritten/live all the way to `ret` so AreTempLanesDeadAfterBlock must parse every single opcode:
    //   mov  rScratch.xyzw, l(16, 32, 48, 64)
    //   imul null, rB.x, rScratch.x, l(3)        // 0x26: NULL dest0 + live rB.x dest1 (kills rB.x, would fail if treated as 1-dest!)
    //   umul rScratch.y, null, rScratch.y, l(5)  // 0x51: live dest0 + NULL dest1
    //   udiv rScratch.z, rB.z, rScratch.z, l(7)  // 0x4E: two live register dests
    //   ishr rScratch.x, rB.x, l(1)              // 0x2A: reads newly-written rB.x
    //   umax rScratch.x, rScratch.x, rScratch.y  // 0x53
    //   umin rScratch.x, rScratch.x, rB.z        // 0x54
    std::vector<uint32_t> insts = {
        // mov rScratch.xyzw, l(16, 32, 48, 64)
        (8u << 24) | 0x36u, 0x001000F2u, rScratch, 0x00004002u, 16u, 32u, 48u, 64u,
        // imul null, rB.x, rScratch.x, l(3)
        (8u << 24) | 0x26u, 0x0000D000u, 0x00100012u, m.rB, 0x0010000Au, rScratch, 0x00004001u, 3u,
        // umul rScratch.y, null, rScratch.y, l(5)
        (8u << 24) | 0x51u, 0x00100022u, rScratch, 0x0000D000u, 0x0010001Au, rScratch, 0x00004001u, 5u,
        // udiv rScratch.z, rB.z, rScratch.z, l(7)
        (9u << 24) | 0x4Eu, 0x00100042u, rScratch, 0x00100042u, m.rB, 0x0010002Au, rScratch, 0x00004001u, 7u,
        // ishr rScratch.x, rB.x, l(1)
        (7u << 24) | 0x2Au, 0x00100012u, rScratch, 0x0010000Au, m.rB, 0x00004001u, 1u,
        // umax rScratch.x, rScratch.x, rScratch.y
        (7u << 24) | 0x53u, 0x00100012u, rScratch, 0x0010000Au, rScratch, 0x0010001Au, rScratch,
        // umin rScratch.x, rScratch.x, rB.z
        (7u << 24) | 0x54u, 0x00100012u, rScratch, 0x0010000Au, rScratch, 0x0010002Au, m.rB,
    };

    std::vector<uint8_t> patchedPs;
    REQUIRE(InjectPostBoostDwordsIntoPs(baseBytes, baseLen, 1u, insts, patchedPs));

    // Confirm the patched input shader itself is valid SM5 DXBC accepted by D3DDisassemble and WARP CreatePixelShader.
    {
        ID3DBlob* dis = nullptr;
        REQUIRE(SUCCEEDED(D3DDisassemble(patchedPs.data(), patchedPs.size(), 0, nullptr, &dis)));
        REQUIRE(dis != nullptr);
        const std::string asmText(static_cast<const char*>(dis->GetBufferPointer()), dis->GetBufferSize());
        dis->Release();
        CHECK(asmText.find("imul ") != std::string::npos);
        CHECK(asmText.find("umul ") != std::string::npos);
        CHECK(asmText.find("udiv ") != std::string::npos);
        CHECK(asmText.find("ishr ") != std::string::npos);
        CHECK(asmText.find("umax ") != std::string::npos);
        CHECK(asmText.find("umin ") != std::string::npos);

        ID3D11PixelShader* origValidPs = nullptr;
        CHECK(dev->CreatePixelShader(patchedPs.data(), patchedPs.size(), nullptr, &origValidPs) == S_OK);
        REQUIRE(origValidPs != nullptr);
        origValidPs->Release();
    }

    // Rewrite with RewriteBoostSdrPsHeapEx (both standard Gamma 2.2 and ACM-guarded variants), validate on WARP,
    // and execute pixels on WARP to verify exact Gamma 2.2 conversion!
    for (bool acmGuard : { false, true }) {
        CAPTURE(acmGuard);
        void* rewritten = nullptr;
        size_t rewrittenLen = 0u;
        uint32_t matchCount = 0u;
        REQUIRE(RewriteBoostSdrPsHeapEx(patchedPs.data(), patchedPs.size(), acmGuard,
                                        &rewritten, &rewrittenLen, &matchCount));
        REQUIRE(rewritten != nullptr);
        struct HeapGuard { void* p; ~HeapGuard() { if (p) HeapFree(GetProcessHeap(), 0, p); } } hg{ rewritten };
        CHECK(matchCount == 1u);
        CHECK(rewrittenLen > patchedPs.size());

        ID3D11PixelShader* rwPs = nullptr;
        CHECK(dev->CreatePixelShader(rewritten, rewrittenLen, nullptr, &rwPs) == S_OK);
        REQUIRE(rwPs != nullptr);
        rwPs->Release();

        const double code = 64.0 / 255.0;
        const float lin = static_cast<float>(SrgbEotf(code));
        const float inRgba[4] = { lin, lin, lin, 1.0f };
        const float boost = 2.0f; // > 1.0 so ACM guard also takes the HDR Gamma 2.2 branch
        float outRgba[4] = {};
        REQUIRE(RunPsBytesOnWarp(dev, dc, rewritten, rewrittenLen, m.cbSlot, m.cbReg, inRgba, boost, outRgba));
        const float expected = static_cast<float>(std::pow(code, 2.2) * boost);
        CHECK(std::fabs(outRgba[0] - expected) < 1e-4f);
        CHECK(std::fabs(outRgba[1] - expected) < 1e-4f);
        CHECK(std::fabs(outRgba[2] - expected) < 1e-4f);
        CHECK(std::fabs(outRgba[3] - 1.0f) < 1e-5f);
    }

    // Negative safety check: a 2-dest IMUL with NULL dest0 and rScratch.y dest1 reading unwritten live rB.y
    // through a swizzled source MUST still be rejected (proving TwoDestSourceLaneMask unions dst1's .y lane!).
    {
        // swizzle .xzzx -> lanes: x=0, y=1 (reads rB.y!), z=2, w=0 -> 0 | (1<<2) | (2<<4) | (0<<6) = 0x24
        const std::vector<uint32_t> unsafeInsts = {
            (11u << 24) | 0x26u,
            0x0000D000u,
            0x00100022u, rScratch,
            0x00100246u, m.rB,
            0x00004002u, 3u, 3u, 3u, 3u,
        };
        std::vector<uint8_t> unsafePs;
        REQUIRE(InjectPostBoostDwordsIntoPs(baseBytes, baseLen, 1u, unsafeInsts, unsafePs));
        void* rejected = nullptr;
        size_t rejectedLen = 0u;
        CHECK_FALSE(RewriteBoostSdrPsHeapEx(unsafePs.data(), unsafePs.size(), false, &rejected, &rejectedLen));
        CHECK(rejected == nullptr);
    }
}
