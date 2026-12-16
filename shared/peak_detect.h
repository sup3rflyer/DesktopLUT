// Dynamic-tonemap peak detection shared by the overlay (src/render.cpp) and the DWM hook
// (dwm_hook/hook_render.cpp): the two compute shaders, the constant-buffer layout, the smoothing
// constants and the dispatch. One copy, so the two paths cannot drift apart again.
//
// Two dispatches per frame:
//   1. g_peakReduceCSSource: every PEAK_STRIDE-th pixel in both axes (960x540 samples at 4K), one
//      16x16 group per 64x64-px tile, group max -> InterlockedMax into a 1x1 R32_UINT raw max
//      (non-negative floats order like their bit patterns). Replaced the 80x45 lattice that sampled
//      pixels (48k, 48m) at 4K: a highlight between its samples was shown uncompressed, and a
//      highlight's compression depended on its phase against a 48-px grid (up to x1.8 in luminance).
//      Found by the DLC FALD probe on 2026-09-11 (probe doc S21). A stride of 4 still misses
//      highlights smaller than 4 px in either axis; that is deliberate (1/16 of the bandwidth of an
//      every-pixel read, and a lone sparkle or noisy pixel cannot drive the whole frame's curve).
//   2. g_peakSmoothCSSource: one thread — temporal EMA + slew limit on the raw max, writes the
//      PQ-encoded peak the pixel shader reads, then resets the raw max for the next frame.
//
// Bindings: t0 = frame (scRGB FP16), b0 = PeakParams, u0 = smoothed PQ peak (R32_FLOAT),
// u1 = raw max (R32_UINT, must start at zero — CreatePeakRawTexture clears it).
//
// The u0/u1 pair is the detector's temporal state and must be PER MONITOR: a shared pair smooths one
// monitor's peak against another's frames (overlay: per-MonitorContext; hook: AcquirePeakSlot).
#pragma once

#include <d3d11.h>
#include <cmath>
#include <cstdint>
#include <cstring>

constexpr unsigned PEAK_STRIDE = 4;                        // must match PEAK_STRIDE in the HLSL below
constexpr unsigned PEAK_GROUP_SIZE = 16;                   // [numthreads(16, 16, 1)]
constexpr unsigned PEAK_TILE_PIXELS = PEAK_STRIDE * PEAK_GROUP_SIZE;  // 64x64 px per thread group

// Temporal smoothing (nits domain): exponential rise/fall + per-frame slew limits
constexpr float PEAK_RISE_RATE = 0.3f;         // 30% of the gap per frame when brightening
constexpr float PEAK_FALL_RATE = 0.05f;        // 5% of the gap per frame when darkening
constexpr float PEAK_MAX_RISE_PER_FRAME = 100.0f;  // nits/frame
constexpr float PEAK_MAX_FALL_PER_FRAME = 50.0f;   // nits/frame

inline unsigned PeakGroupCount(unsigned pixels) {
    return (pixels + PEAK_TILE_PIXELS - 1) / PEAK_TILE_PIXELS;
}

// b0 layout for both shaders (32 bytes)
struct PeakParams {
    uint32_t frameWidth;
    uint32_t frameHeight;
    float riseRate = PEAK_RISE_RATE;
    float fallRate = PEAK_FALL_RATE;
    float maxRisePerFrame = PEAK_MAX_RISE_PER_FRAME;
    float maxFallPerFrame = PEAK_MAX_FALL_PER_FRAME;
    float floorPQ = 0.0f;          // optional (0 = disabled): PS's pqSourcePeak floor; moved ignores steps below floor
    uint32_t rectVertCount = 0u;   // optional: vertex count for the complementary not-moved rect batch draw at offset 16
};
static_assert(sizeof(PeakParams) == 32, "PeakParams must match the 32-byte HLSL cbuffer");

// Refresh-rate-independent temporal smoothing parameters (CP4): scales the 60 Hz reference EMA constants
// (PEAK_RISE_RATE, PEAK_FALL_RATE) and nits/frame slews by elapsed wall-clock `dtSec` so dynamic tonemapping
// has identical physical rise/fall time on 24/48/60/120/240/480 Hz continuous cadences.
// Static desktop idle gaps (`dtSec > 0.10` s, i.e. < 10 Hz) are NOT treated as convergence time for a brand-new
// frame: they return the exact 1-frame (60 Hz) defaults so opening/closing an HDR window after sitting idle never
// causes a multi-frame brightness snap.
inline PeakParams PeakParamsForDt(double dtSec, double refHz = 60.0) {
    PeakParams p{};
    if (!(dtSec > 0.0) || !(refHz > 0.0) || dtSec > 0.10) return p;
    double frames = dtSec * refHz;
    if (frames < 0.05) frames = 0.05;
    if (frames > 2.5) frames = 2.5;
    p.riseRate = static_cast<float>(1.0 - std::pow(1.0 - (double)PEAK_RISE_RATE, frames));
    p.fallRate = static_cast<float>(1.0 - std::pow(1.0 - (double)PEAK_FALL_RATE, frames));
    p.maxRisePerFrame = static_cast<float>((double)PEAK_MAX_RISE_PER_FRAME * frames);
    p.maxFallPerFrame = static_cast<float>((double)PEAK_MAX_FALL_PER_FRAME * frames);
    return p;
}

inline const char* g_peakReduceCSSource = R"(
Texture2D<float4> inputTexture : register(t0);
RWTexture2D<uint> peakRaw : register(u1);

cbuffer PeakParams : register(b0) {
    uint frameWidth;
    uint frameHeight;
    float riseRate;
    float fallRate;
    float maxRisePerFrame;
    float maxFallPerFrame;
    float floorPQ;
    uint rectVertCount;
};

#define PEAK_STRIDE 4

groupshared float sharedMax[256];

[numthreads(16, 16, 1)]
void main(uint3 DTid : SV_DispatchThreadID, uint GI : SV_GroupIndex) {
    uint px = DTid.x * PEAK_STRIDE;
    uint py = DTid.y * PEAK_STRIDE;
    float nits = 0.0f;
    if (px < frameWidth && py < frameHeight) {
        float4 pixel = inputTexture.Load(int3(px, py, 0));
        float Y = dot(pixel.rgb, float3(0.2126f, 0.7152f, 0.0722f));
        // scRGB: 1.0 = 80 nits; reject NaN/Inf FP16 pixels and negative (out-of-gamut) Y
        nits = isfinite(Y) ? clamp(Y * 80.0f, 0.0f, 10000.0f) : 0.0f;
    }
    sharedMax[GI] = nits;
    GroupMemoryBarrierWithGroupSync();

    // Parallel reduction inside the group
    for (uint stride = 128; stride > 0; stride >>= 1) {
        if (GI < stride) {
            sharedMax[GI] = max(sharedMax[GI], sharedMax[GI + stride]);
        }
        GroupMemoryBarrierWithGroupSync();
    }

    // One atomic per group: non-negative floats compare like their bit patterns
    if (GI == 0) {
        InterlockedMax(peakRaw[uint2(0, 0)], asuint(sharedMax[0]));
    }
}
)";

inline const char* g_peakSmoothCSSource = R"(
RWTexture2D<float> peakOutput : register(u0);
RWTexture2D<uint> peakRaw : register(u1);
RWByteAddressBuffer peakArgs : register(u2);   // optional (unbound = the stores are dropped): the tone-map pass's
                                               // full-frame draw arguments for a change-driven caller — see below

cbuffer PeakParams : register(b0) {
    uint frameWidth;
    uint frameHeight;
    float riseRate;         // Exponential rise rate (e.g., 0.3)
    float fallRate;         // Exponential fall rate (e.g., 0.05)
    float maxRisePerFrame;  // Slew limit for rise (nits/frame, e.g., 100)
    float maxFallPerFrame;  // Slew limit for fall (nits/frame, e.g., 50)
    float floorPQ;          // PS's pqSourcePeak floor (0 = compare raw PQ directly)
    uint rectVertCount;     // vertex count for complementary not-moved rect draw at byte offset 16
};

// Dispatch with (1, 1, 1) groups after the reduction pass
[numthreads(1, 1, 1)]
void main() {
    float framePeak = asfloat(peakRaw[uint2(0, 0)]);  // nits: this frame's max over the sample lattice
    peakRaw[uint2(0, 0)] = 0;                          // reset for the next frame's reduction

    // Read previous smoothed peak (stored as PQ) and convert back to nits
    // peakOutput stores PQ-encoded values for the pixel shader, but smoothing
    // must happen in nits domain (slew limits are nits-based)
    float prevPQ = peakOutput[uint2(0, 0)];
    float prevPeak;
    if (prevPQ <= 0.0f) {
        prevPeak = framePeak;  // Initialize on first frame
    } else {
        // PQ EOTF: PQ -> linear -> nits (inverse of encoding below)
        float Np = pow(prevPQ, 1.0f / 78.84375f);
        float L = pow(max(Np - 0.8359375f, 0.0f) / max(18.8515625f - 18.6875f * Np, 1e-10f), 1.0f / 0.1593017578125f);
        prevPeak = L * 10000.0f;
    }

    // Hybrid: exponential smoothing + slew rate limiting (all in nits)
    // Exponential gives smooth small changes, slew limit prevents jarring jumps
    float target;
    float maxDelta;
    if (framePeak > prevPeak) {
        target = lerp(prevPeak, framePeak, riseRate);
        maxDelta = maxRisePerFrame;
    } else {
        target = lerp(prevPeak, framePeak, fallRate);
        maxDelta = maxFallPerFrame;
    }

    // Apply slew limit - smooth transitions even for large peak changes
    float smoothedPeak = clamp(target, prevPeak - maxDelta, prevPeak + maxDelta);

    // Upper clamp prevents overflow from corrupted frames
    smoothedPeak = clamp(smoothedPeak, 0.0f, 10000.0f);

    // Convert smoothed nits to PQ for storage (pixel shader reads as PQ)
    // PQ OETF: nits -> linear -> PQ (runs once per frame, 1 thread)
    float Y = max(smoothedPeak / 10000.0f, 1e-10f);
    float Ym = pow(Y, 0.1593017578125f);
    float newPQ = pow((0.8359375f + 18.8515625f * Ym) / (1.0f + 18.6875f * Ym), 78.84375f);
    peakOutput[uint2(0, 0)] = newPQ;
    // Did the EFFECTIVE value the pixel shader reads (max(peak, floorPQ)) MOVE this frame?
    // When both prevPQ and newPQ sit at or below floorPQ, the PS reads the identical floorPQ both frames, so
    // full-frame redraws and full FALD sweeps would change zero pixels. With floorPQ == 0 (overlay / tests), this
    // reduces identically to (newPQ != prevPQ). The first frame after a reset (prevPQ <= 0) always reports moved.
    // Slot 0 (offset 0):  full-frame strip quad (4 vertices; instance 1 iff moved).
    // Slot 1 (offset 16): complementary dirty-rect draw (rectVertCount vertices; instance 1 iff NOT moved), so a
    //                     moved frame never double-shades dirty rects on top of its full-frame pass.
    float effPrev = (prevPQ <= 0.0f) ? 0.0f : max(prevPQ, floorPQ);
    float effNew  = max(newPQ, floorPQ);
    uint moved = (prevPQ <= 0.0f || effNew != effPrev) ? 1u : 0u;
    peakArgs.Store4(0, uint4(4u, moved, 0u, 0u));
    peakArgs.Store4(16, uint4(rectVertCount, moved != 0u ? 0u : 1u, 0u, 0u));
}
)";

// The smoothing pass's draw-argument buffer (peakArgs above, u2): 32 bytes (two 16-byte DrawInstancedIndirect slots),
// raw, usable as DrawInstancedIndirect arguments and as a copy source. Starts as "moved = 1".
constexpr unsigned PEAK_ARGS_BYTES = 32;
inline HRESULT CreatePeakArgsBuffer(ID3D11Device* dev, ID3D11Buffer** buf, ID3D11UnorderedAccessView** uav) {
    const uint32_t init[8] = { 4u, 1u, 0u, 0u, 0u, 0u, 0u, 0u };
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = PEAK_ARGS_BYTES;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    bd.MiscFlags = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS | D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
    D3D11_SUBRESOURCE_DATA sd = {};
    sd.pSysMem = init;
    *buf = nullptr; *uav = nullptr;
    HRESULT hr = dev->CreateBuffer(&bd, &sd, buf);
    if (SUCCEEDED(hr)) {
        D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
        ud.Format = DXGI_FORMAT_R32_TYPELESS;
        ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        ud.Buffer.NumElements = 8;
        ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
        hr = dev->CreateUnorderedAccessView(*buf, &ud, uav);
    }
    if (FAILED(hr)) {
        if (*uav) { (*uav)->Release(); *uav = nullptr; }
        if (*buf) { (*buf)->Release(); *buf = nullptr; }
    }
    return hr;
}
// Byte offsets inside peakArgs: [4] = moved flag (FALD change flags), [16] = complementary not-moved rect draw args.
constexpr unsigned PEAK_ARGS_MOVED_OFFSET = 4;
constexpr unsigned PEAK_ARGS_RECTS_OFFSET = 16;

// 1x1 R32_UINT raw-max texture + UAV, cleared to zero (the smoothing pass reads, then resets it).
// On failure nothing is left allocated.
inline HRESULT CreatePeakRawTexture(ID3D11Device* dev, ID3D11DeviceContext* dc,
                                    ID3D11Texture2D** tex, ID3D11UnorderedAccessView** uav) {
    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = 1;
    desc.Height = 1;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R32_UINT;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    *tex = nullptr;
    *uav = nullptr;
    HRESULT hr = dev->CreateTexture2D(&desc, nullptr, tex);
    if (SUCCEEDED(hr)) hr = dev->CreateUnorderedAccessView(*tex, nullptr, uav);
    if (FAILED(hr)) {
        if (*uav) { (*uav)->Release(); *uav = nullptr; }
        if (*tex) { (*tex)->Release(); *tex = nullptr; }
        return hr;
    }
    const UINT zero[4] = { 0, 0, 0, 0 };
    dc->ClearUnorderedAccessViewUint(*uav, zero);
    return S_OK;
}

// Forget a detector's history: the next smoothing pass initializes from that frame's max (prevPQ
// <= 0 path) instead of slewing from a peak that belonged to another monitor.
inline void ResetPeakState(ID3D11DeviceContext* dc, ID3D11UnorderedAccessView* peakUAV,
                           ID3D11UnorderedAccessView* rawUAV) {
    const float zeroF[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    const UINT zeroU[4] = { 0, 0, 0, 0 };
    if (peakUAV) dc->ClearUnorderedAccessViewFloat(peakUAV, zeroF);
    if (rawUAV) dc->ClearUnorderedAccessViewUint(rawUAV, zeroU);
}

// Per-monitor peak-state slots (the DWM hook: one smoothed peak per monitor, keyed by the monitor's
// desktop position like its LUT/tonemap routing). Pure bookkeeping, no D3D — unit-tested.
struct PeakSlotKey {
    bool used;
    int left, top;
    unsigned long long lastUse;
};

// Returns the slot for (left, top) and stamps lastUse = now. A position without a slot takes the
// first unused one, else the least-recently-used (a monitor that moved or went away). *fresh is set
// when the slot was (re)assigned: its smoothing history belongs to nobody or to another monitor and
// must be reset before use. Returns -1 only when count <= 0.
inline int AcquirePeakSlot(PeakSlotKey* keys, int count, int left, int top,
                           unsigned long long now, bool* fresh) {
    *fresh = false;
    if (count <= 0) return -1;
    int freeSlot = -1, lruSlot = 0;
    for (int i = 0; i < count; i++) {
        if (keys[i].used) {
            if (keys[i].left == left && keys[i].top == top) {
                keys[i].lastUse = now;
                return i;
            }
            if (keys[lruSlot].used && keys[i].lastUse < keys[lruSlot].lastUse) lruSlot = i;
        } else if (freeSlot < 0) {
            freeSlot = i;
        }
    }
    int slot = freeSlot >= 0 ? freeSlot : lruSlot;
    keys[slot].used = true;
    keys[slot].left = left;
    keys[slot].top = top;
    keys[slot].lastUse = now;
    *fresh = true;
    return slot;
}

// Both passes for one frame. Writes the constant buffer every call (32 bytes): the buffer is
// shared by every monitor, so a per-monitor "dimensions changed" skip would reduce one monitor's
// frame with another monitor's size. Leaves no CS state bound (the hook runs on DWM's context).
// argsUAV: the smoothing pass's draw-argument buffer (CreatePeakArgsBuffer; null = not wanted).
// Returns false if Map(peakCB) fails so callers can skip stale indirect draw arguments.
inline bool DispatchPeakDetection(ID3D11DeviceContext* dc,
                                  ID3D11ComputeShader* reduceCS, ID3D11ComputeShader* smoothCS,
                                  ID3D11Buffer* peakCB, ID3D11ShaderResourceView* frameSRV,
                                  ID3D11UnorderedAccessView* peakUAV, ID3D11UnorderedAccessView* rawUAV,
                                  unsigned width, unsigned height,
                                  const PeakParams* paramsOverride = nullptr,
                                  ID3D11UnorderedAccessView* argsUAV = nullptr) {
    PeakParams params = paramsOverride ? *paramsOverride : PeakParams{};
    params.frameWidth = width;
    params.frameHeight = height;
    D3D11_MAPPED_SUBRESOURCE mapped;
    if (FAILED(dc->Map(peakCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return false;
    memcpy(mapped.pData, &params, sizeof(params));
    dc->Unmap(peakCB, 0);

    ID3D11UnorderedAccessView* uavs[3] = { peakUAV, rawUAV, argsUAV };
    dc->CSSetShader(reduceCS, nullptr, 0);
    dc->CSSetConstantBuffers(0, 1, &peakCB);
    dc->CSSetShaderResources(0, 1, &frameSRV);
    dc->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);
    dc->Dispatch(PeakGroupCount(width), PeakGroupCount(height), 1);
    dc->CSSetShader(smoothCS, nullptr, 0);
    dc->Dispatch(1, 1, 1);

    ID3D11UnorderedAccessView* nullUAVs[3] = { nullptr, nullptr, nullptr };
    dc->CSSetUnorderedAccessViews(0, 3, nullUAVs, nullptr);
    ID3D11ShaderResourceView* nullSRV = nullptr;
    dc->CSSetShaderResources(0, 1, &nullSRV);
    ID3D11Buffer* nullCB = nullptr;
    dc->CSSetConstantBuffers(0, 1, &nullCB);
    dc->CSSetShader(nullptr, nullptr, 0);
    return true;
}
