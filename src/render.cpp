// DesktopLUT - render.cpp
// Frame rendering, render loop, and overlay window procedure
// (Initialization code in render_init.cpp)

#include "render.h"
#include "shader.h"
#include "windows_tonemap.h"
#include "globals.h"
#include "gpu.h"
#include "color.h"
#include "capture.h"
#include "osd.h"
#include "analysis.h"
#include "displayconfig.h"
#include "processing.h"
#include "mhc.h"
#include "mhc_preview.h"
#include "gui_mhc.h"
#include "dwm_inject.h"
#include "fald.h"
#include "../shared/hdr_dither.h"  // DlutHdrDitherLsb
#include "../shared/peak_detect.h"
#include "../shared/tonemap_curves.h"   // DlutDynamicPeakFloorNits
#include <dwmapi.h>
#include <avrt.h>
#include <iostream>
#include <iomanip>
#include <algorithm>
#include <cstring>

#ifndef STATUS_GRAPHICS_PRESENT_OCCLUDED
#define STATUS_GRAPHICS_PRESENT_OCCLUDED ((DWORD)0xC01E05A1)
#endif

#ifndef WM_DWMCOMPOSITIONCHANGED
#define WM_DWMCOMPOSITIONCHANGED 0x031E
#endif

// ============================================================================
// SECTION: Render Monitor
// ============================================================================

// The regions of the acquired frame that changed since the previous acquired frame, for the FALD layer's change-driven path
// (fald.h FaldRunPasses rects): Desktop Duplication's move rects (destination AND source) and dirty rects, clipped to the
// frame. -1 = unknown (no metadata — Desktop Duplication then promises nothing —, a rotated output whose rects are not in
// texture pixels, a failed read): the layer runs every pass, as without rects. Called while the frame is held
// (between AcquireNextFrame and ReleaseFrame). The buffers keep their capacity (the render thread's own).
static int CollectFaldChangeRects(MonitorContext* ctx, const DXGI_OUTDUPL_FRAME_INFO& fi, std::vector<FaldChangeRect>& out) {
    out.clear();
    if (!ctx || !ctx->duplication) return -1;
    if (fi.AccumulatedFrames == 0) return -1;               // (a cursor-only frame rendered for a request: not a difference)
    if (fi.TotalMetadataBufferSize == 0) return -1;         // an image update without metadata: anything may have changed
    DXGI_OUTDUPL_DESC dd = {};
    ctx->duplication->GetDesc(&dd);
    if (dd.Rotation != DXGI_MODE_ROTATION_IDENTITY && dd.Rotation != DXGI_MODE_ROTATION_UNSPECIFIED) return -1;
    static thread_local std::vector<DXGI_OUTDUPL_MOVE_RECT> moves;
    static thread_local std::vector<RECT> dirty;
    const UINT bytes = fi.TotalMetadataBufferSize;
    if (moves.size() * sizeof(DXGI_OUTDUPL_MOVE_RECT) < bytes) moves.resize(bytes / sizeof(DXGI_OUTDUPL_MOVE_RECT) + 1);
    if (dirty.size() * sizeof(RECT) < bytes) dirty.resize(bytes / sizeof(RECT) + 1);
    const LONG W = (LONG)ctx->width, H = (LONG)ctx->height;
    auto add = [&out, W, H](LONG l, LONG t, LONG r, LONG b) {
        l = l > 0 ? l : 0; t = t > 0 ? t : 0; r = r < W ? r : W; b = b < H ? b : H;
        if (r > l && b > t) out.push_back(FaldChangeRect{ (int)l, (int)t, (int)r, (int)b });
    };
    UINT got = 0;
    if (FAILED(ctx->duplication->GetFrameMoveRects((UINT)(moves.size() * sizeof(DXGI_OUTDUPL_MOVE_RECT)), moves.data(), &got))) return -1;
    for (UINT i = 0, n = got / (UINT)sizeof(DXGI_OUTDUPL_MOVE_RECT); i < n; i++) {
        const DXGI_OUTDUPL_MOVE_RECT& mr = moves[i];
        const RECT& d = mr.DestinationRect;
        add(d.left, d.top, d.right, d.bottom);
        add(mr.SourcePoint.x, mr.SourcePoint.y, mr.SourcePoint.x + (d.right - d.left), mr.SourcePoint.y + (d.bottom - d.top));
    }
    got = 0;
    if (FAILED(ctx->duplication->GetFrameDirtyRects((UINT)(dirty.size() * sizeof(RECT)), dirty.data(), &got))) return -1;
    for (UINT i = 0, n = got / (UINT)sizeof(RECT); i < n; i++) add(dirty[i].left, dirty[i].top, dirty[i].right, dirty[i].bottom);
    return (int)out.size();
}

void RenderMonitor(MonitorContext* ctx, FramePacer* fp, bool bufferActive) {
    // Entry validation - skip if monitor is disabled
    if (!ctx || !ctx->enabled) return;

    // If resources are missing (failed reinit), try to recover with non-blocking backoff.
    // No Sleep() — returns immediately so other monitors keep rendering at full frame rate.
    if (!ctx->duplication) {
        // No duplication = this monitor's layer output is not reaching the panel (duplication lost to a UAC prompt / lock
        // screen / fullscreen-exclusive app, display off or asleep, a forced reinit after a wake or an HDR toggle): the
        // FALD temporal state describes a panel that showed OUR frames, so it is void (fald.h FaldLayerIdle). Without
        // this a recovery that rebuilds nothing would resume from the pre-loss state.
        FaldLayerIdle(ctx);
        if (DisplayOffOrOccluded()) {
            g_lastSuccessfulFrame = std::chrono::steady_clock::now();
            return;
        }

        // Non-blocking backoff: skip this monitor until enough time has passed
        auto now = std::chrono::steady_clock::now();
        if (ctx->recoveryBackoffMs > 0) {
            auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - ctx->lastRecoveryAttempt);
            if (elapsed.count() < ctx->recoveryBackoffMs) {
                // Keep watchdog alive during recovery — thread is actively recovering,
                // not stuck. Without this, display-off causes watchdog timeout when
                // GUID_CONSOLE_DISPLAY_STATE notification is delayed or absent.
                g_lastSuccessfulFrame = now;
                return;  // Not time yet — skip, don't block
            }
        }

        ctx->lastRecoveryAttempt = now;
        ctx->consecutiveFailures++;
        ctx->recoveryBackoffMs = (std::min)(50 * (1 << (std::min)(ctx->consecutiveFailures - 1, 7)), 5000);

        if (ctx->consecutiveFailures > MAX_RECOVERY_RETRIES) {
            std::cerr << "Monitor " << ctx->index << " exceeded " << MAX_RECOVERY_RETRIES
                      << " recovery attempts, disabling" << std::endl;
            ctx->enabled = false;
            return;
        }

        if (ctx->consecutiveFailures % 10 == 0) {
            std::cout << "Monitor " << ctx->index << " attempting recovery, attempt "
                      << ctx->consecutiveFailures << "..." << std::endl;
        }

        if (ReinitDesktopDuplication(ctx)) {
            std::cout << "Monitor " << ctx->index << " reinit success" << std::endl;
            ctx->consecutiveFailures = 0;
            ctx->recoveryBackoffMs = 0;
            ctx->lastCaptureTexture = nullptr;  // Invalidate SRV cache after reinit
            g_lastSuccessfulFrame = std::chrono::steady_clock::now();
            // ReinitDesktopDuplication handles HDR change + swapchain recreation internally.
            // Apply additional mode-switch steps not covered by reinit:
            if (ctx->isHDREnabled != ctx->wasHDREnabled) {
                RequestWindowsToneMap(true);   // a mode change drops a DisplayConfig peak override
                ctx->cbDirty = true;
                ReapplyMhcProfilesOnModeSwitch(ctx);
            }
            ctx->wasHDREnabled = ctx->isHDREnabled;
        }
        return;
    }

    if (!ctx->swapchain || !ctx->rtv) return;

    bool useFrameBuffer = bufferActive && ctx->bufferTexture && ctx->bufferRTV;

    // preAcquireQpc: taken just before AcquireNextFrame for clean composition offset
    // measurement. Buffer present has been hoisted to RenderAll (immediately after VBlank
    // wake), so there's no Present() blocking between this QPC and Acquire.
    // Blocking fallback re-takes QPC on success for accurate late-delivery measurement.
    LARGE_INTEGER preAcquireQpc;
    QueryPerformanceCounter(&preAcquireQpc);

    // Acquire next frame from desktop duplication.
    // Two-phase: instant try first (AcquireNextFrame(0)), then short blocking fallback
    // (2-3ms) if the pacer's predicted offset was slightly early. This catches frames
    // where variable DWM composition time shifts DD delivery past the prediction without
    // blocking for a full period. If both fail, desktop is genuinely static and
    // DirectComposition holds the last presented buffer (overlay stays visible).
    DXGI_OUTDUPL_FRAME_INFO frameInfo;
    IDXGIResource* desktopResource = nullptr;

    HRESULT hr = ctx->duplication->AcquireNextFrame(0, &frameInfo, &desktopResource);

    // Blocking fallback: catches frames where DD delivery is slightly later than
    // the pacer's predicted offset (e.g., variable DWM composition time under GPU load).
    // Without this, AcquireNextFrame(0) misses frames that arrive even 0.1ms late,
    // turning a clean 2:2 cadence into irregular 1:3 gaps → visible judder.
    // Direct mode: short timeout (period×0.15, cap 3ms) — blocking delays Present.
    // Buffer mode: longer timeout (period×0.40, cap 10ms) — previous frame already
    // presented at VBlank, we're filling the buffer for next cycle with no visual cost.
    // NOTE: preAcquireQpc is NOT re-taken on blocking success. The old approach (re-take
    // QPC to measure actual delivery time) created a positive feedback loop: inflated
    // offset measurements pushed the EMA up, causing more blocking fallbacks, causing
    // more inflation. At non-standard rates like 47.952Hz this produced ~1 missed frame
    // per 33 cycles (3.6ms jitter settling). The near-miss counter in RecordAcquisition
    // provides gentler upward pressure instead.
    bool blockingFallbackUsed = false;
    if (hr == DXGI_ERROR_WAIT_TIMEOUT && fp && fp->strategy != FramePacerStrategy::DwmFlushOnly) {
        // Buffer mode: previous frame already presented at VBlank, we're filling the buffer
        // for next cycle. Safe to wait longer — up to 40% of frame period (8.3ms at 48Hz).
        // Direct mode: keep short — blocking delays Present, missing DWM's sampling window.
        float fallbackFraction = useFrameBuffer ? 0.40f : 0.15f;
        float fallbackCap = useFrameBuffer ? 10.0f : 3.0f;
        UINT fallbackMs = (UINT)(std::min)(fallbackCap, fp->refreshPeriodMs * fallbackFraction);
        if (fallbackMs > 0) {
            hr = ctx->duplication->AcquireNextFrame(fallbackMs, &frameInfo, &desktopResource);
            if (SUCCEEDED(hr)) {
                blockingFallbackUsed = true;
            }
        }
    }

    // Re-process request (a setting that changes the rendered output landed while the desktop is
    // static — layer toggle, FALD params/debug/dump, tonemap): render the last captured frame again
    // instead of waiting for the next desktop change. Desktop Duplication hands out the same texture
    // object every frame and keeps the last desktop image in it, so the cached SRV IS the current
    // desktop. Only when a frame has been cached; otherwise the request waits for the first frame.
    bool reprocess = false;
    // Settle frame (FALD temporal drive state, fald.h FaldSettlePending): no desktop change, but the layer's per-cell
    // state has not settled. Re-run ONLY the FALD passes on the layer's own intermediate (the main pass output of the
    // last frame) and present. No Desktop Duplication read (the released frame texture is not a valid source: HW
    // 2026-09-17, re-processing it every frame flickered black), no main pass, no pacer bookkeeping.
    bool settleOnly = false;
    if (hr == DXGI_ERROR_WAIT_TIMEOUT && ctx->captureSRV && ctx->lastCaptureTexture &&
        ctx->redrawRequested.exchange(false)) {
        reprocess = true;   // fall through to the render with the cached frame (no ReleaseFrame)
    } else if (hr == DXGI_ERROR_WAIT_TIMEOUT && FaldSettlePending(ctx) && !g_dwmHookMode.load()) {
        settleOnly = true;
    } else if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
        // Truly no new content this cycle (content static or frame rate < display rate).
        if (fp && ctx->index == 0) FramePacerNotifyTimeout(fp);
        g_lastSuccessfulFrame = std::chrono::steady_clock::now();
        // A static screen still gets its readout (the last frame was measured when it arrived)
        if (ctx->index == 0 && g_analysisEnabled.load()) UpdateAnalysisDisplay(ctx);
        // Still need to handle initial visibility even without new frames
        if (ctx->dcompCommitted && ctx->hwnd && !IsWindowVisible(ctx->hwnd)
            && !g_vrrWhitelistActive.load() && !g_overlayAutoSleep.load()) {
            ctx->framesAfterCommit++;
            if (ctx->framesAfterCommit >= 1) {
                SetLayeredWindowAttributes(ctx->hwnd, 0, 255, LWA_ALPHA);
                ShowWindow(ctx->hwnd, SW_SHOWNA);
            }
        }
        return;
    } else if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
        std::cerr << "Monitor " << ctx->index << " device lost during AcquireNextFrame: 0x"
                  << std::hex << hr << std::dec << std::endl;
        if (g_device) {
            HRESULT reason = g_device->GetDeviceRemovedReason();
            std::cerr << "  Device removed reason: 0x" << std::hex << reason << std::dec << std::endl;
        }
        FaldLayerIdle(ctx);
        for (auto& m : g_monitors) {
            if (m.hwnd) ShowWindow(m.hwnd, SW_HIDE);
        }
        g_running = false;
        return;
    } else if (hr == DXGI_ERROR_ACCESS_LOST || FAILED(hr)) {
        // Desktop duplication lost — hide overlay, release, set up non-blocking recovery.
        // NO Sleep() here: return immediately so other monitors keep rendering.
        // Recovery will be attempted on next RenderMonitor call via the !ctx->duplication path.
        if (ctx->hwnd && IsWindowVisible(ctx->hwnd)) {
            ShowWindow(ctx->hwnd, SW_HIDE);
        }
        FaldLayerIdle(ctx);                // the overlay is gone from the panel: the FALD temporal state is void
        if (ctx->duplication) {
            ctx->duplication->Release();
            ctx->duplication = nullptr;
        }
        ctx->lastCaptureTexture = nullptr;  // Invalidate SRV cache

        if (DisplayOffOrOccluded()) {
            g_lastSuccessfulFrame = std::chrono::steady_clock::now();
            ctx->consecutiveFailures = 0;
            return;
        }

        ctx->consecutiveFailures++;
        ctx->recoveryBackoffMs = (std::min)(50 * (1 << (std::min)(ctx->consecutiveFailures - 1, 7)), 5000);
        ctx->lastRecoveryAttempt = std::chrono::steady_clock::now();

        if (ctx->consecutiveFailures > MAX_RECOVERY_RETRIES) {
            std::cerr << "Monitor " << ctx->index << " exceeded " << MAX_RECOVERY_RETRIES
                      << " recovery attempts after ACCESS_LOST, disabling" << std::endl;
            ctx->enabled = false;
            return;
        }

        if (ctx->consecutiveFailures == 1 || ctx->consecutiveFailures % 10 == 0) {
            std::cout << "Monitor " << ctx->index << " duplication lost (0x" << std::hex << hr << std::dec
                      << "), attempt " << ctx->consecutiveFailures << "..." << std::endl;
        }

        g_lastSuccessfulFrame = std::chrono::steady_clock::now();
        return;
    }

    // Skip mouse-only frames (no desktop pixels changed, just cursor position update).
    // Desktop Duplication delivers a frame for every cursor update even when no desktop
    // pixels changed. No additional sync needed — next iteration starts with compositor sync.
    // (a pending re-process request renders the cursor-only frame instead: its texture is the
    // desktop, and a continuously moving cursor would otherwise starve the request of timeouts)
    if (!reprocess && !settleOnly && frameInfo.LastPresentTime.QuadPart == 0 && frameInfo.AccumulatedFrames == 0
        && !ctx->redrawRequested.load()) {
        desktopResource->Release();
        ctx->duplication->ReleaseFrame();
        g_lastSuccessfulFrame = std::chrono::steady_clock::now();
        if (ctx->index == 0 && g_analysisEnabled.load()) UpdateAnalysisDisplay(ctx);   // as on WAIT_TIMEOUT
        return;
    }

    // Reset consecutive failures on successful frame acquisition
    if (!reprocess && !settleOnly) ctx->consecutiveFailures = 0;

    // Update frame pacer composition offset EMA.
    // Pass LastPresentTime as the preferred measurement point — it is the exact QPC when DWM
    // finished compositing, eliminating the variable latency between DD availability and our
    // AcquireNextFrame call. Falls back to preAcquireQpc when LastPresentTime is zero
    // (cursor-only updates with no desktop pixel change).
    // (cursor-only updates rendered because of a pending re-process request carry no present time: they would feed
    // the composition-offset EMA with phase-random samples, so the pacer sees only real desktop frames)
    if (fp && ctx->index == 0 && !reprocess && !settleOnly
        && !(frameInfo.LastPresentTime.QuadPart == 0 && frameInfo.AccumulatedFrames == 0))
        FramePacerRecordAcquisition(fp, preAcquireQpc.QuadPart, blockingFallbackUsed,
                                     frameInfo.LastPresentTime.QuadPart);

    if (!reprocess && !settleOnly) {
        // Got a new frame - get the texture
        ID3D11Texture2D* frameTexture = nullptr;
        hr = desktopResource->QueryInterface(IID_PPV_ARGS(&frameTexture));
        desktopResource->Release();

        if (FAILED(hr)) {
            FaldLayerMissedFrame(ctx);     // (this frame's changes never reach the layer: its next run is a full one)
            ctx->duplication->ReleaseFrame();
            return;
        }

        // Check if size changed
        D3D11_TEXTURE2D_DESC texDesc;
        frameTexture->GetDesc(&texDesc);

        if ((int)texDesc.Width != ctx->width || (int)texDesc.Height != ctx->height) {
            ctx->width = texDesc.Width;
            ctx->height = texDesc.Height;
            if (!ResizeSwapChain(ctx, ctx->width, ctx->height) && !RecreateSwapchain(ctx)) {
                FaldLayerMissedFrame(ctx);
                frameTexture->Release();
                ctx->duplication->ReleaseFrame();
                g_forceReinit = true;
                return;
            }

            // Also resize window
            SetWindowPos(ctx->hwnd, nullptr, 0, 0, ctx->width, ctx->height,
                SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        }

        // Check if capture format changed (Windows HDR toggle can change format without ACCESS_LOST)
        if (texDesc.Format != ctx->captureFormat) {
            std::cout << "Monitor " << ctx->index << " capture format changed, forcing full reinit..." << std::endl;
            FaldLayerIdle(ctx);            // a mode switch under the layer: its temporal state is void
            frameTexture->Release();
            ctx->duplication->ReleaseFrame();
            if (ctx->duplication) {
                ctx->duplication->Release();
                ctx->duplication = nullptr;
            }
            ctx->lastCaptureTexture = nullptr;  // Invalidate SRV cache
            if (ReinitDesktopDuplication(ctx)) {
                // HDR state changed - update swapchain and settings
                bool hasApplicableLUT = ctx->isHDREnabled
                    ? (ctx->lutSRV_HDR != nullptr)
                    : (ctx->lutSRV_SDR != nullptr);
                ctx->usePassthrough = !hasApplicableLUT;
                RecreateSwapchain(ctx);
                RequestWindowsToneMap(true);
                // Reapply MHC ICC profiles only if display mode actually changed
                if (ctx->isHDREnabled != ctx->wasHDREnabled) {
                    ReapplyMhcProfilesOnModeSwitch(ctx);
                }
                ctx->wasHDREnabled = ctx->isHDREnabled;
                ctx->cbDirty = true;
                std::cout << "Monitor " << ctx->index << " switched to " << (ctx->isHDREnabled ? "HDR" : "SDR") << " mode" << std::endl;
            }
            return;
        }

        // Create SRV for captured frame (reuse if same texture pointer — common case)
        if (frameTexture != ctx->lastCaptureTexture) {
            if (ctx->captureSRV) {
                ctx->captureSRV->Release();
                ctx->captureSRV = nullptr;
            }
            D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
            srvDesc.Format = texDesc.Format;
            srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            srvDesc.Texture2D.MipLevels = 1;
            hr = g_device->CreateShaderResourceView(frameTexture, &srvDesc, &ctx->captureSRV);
            // Only cache the weak ref on success. Caching it after a failed Create would
            // poison the comparison: DD reuses the same texture object every frame, so the
            // next frame would skip recreation, leave hr stale-success, and render with a
            // NULL captureSRV -> shader samples 0 -> opaque black TOPMOST overlay that
            // Present still succeeds on (watchdog never fires). Leave lastCaptureTexture
            // unchanged on failure so the next frame retries the Create.
            if (SUCCEEDED(hr)) {
                ctx->lastCaptureTexture = frameTexture;  // Weak ref for comparison (not AddRef'd)
            }
        }
        frameTexture->Release();

        if (FAILED(hr) || !ctx->captureSRV) {
            FaldLayerMissedFrame(ctx);
            ctx->duplication->ReleaseFrame();
            return;
        }
    }
    // Any rendered frame satisfies a pending re-process request. (A frame rendered FOR one — a cursor-only frame while a
    // setting changed — is no frame difference for the FALD layer: redrawFrame.)
    const bool redrawFrame = ctx->redrawRequested.load();
    ctx->redrawRequested.store(false);

    // Check if atomic toggles changed → mark constant buffer dirty
    // Cache values are updated only AFTER successful constant buffer write (below)
    // to ensure retries on Map failure
    bool curGamma = g_desktopGammaMode.load();
    // Hook mode: the overlay only previews what the DWM hook applies, and the hook is always
    // tetrahedral — so the overlay is too, or a cube verified through it renders differently in production.
    bool curTetrahedral = g_tetrahedralInterp.load() || g_dwmHookMode.load();
    bool curHdrDither = g_hdrDither.load();
    // The SDR white level is written from the GUI thread; comparing against the value last written keeps a
    // change from being lost to a concurrent cbDirty clear (a static monitor would never re-dirty the buffer).
    const float curSdrWhiteNits = ctx->sdrWhiteNits.load();
    const unsigned int curLinkBpc = ctx->linkBpc;
    const bool curAcmWide = g_dwmHookAcmWideResidual.load();
    const bool curBt2390Chroma = g_dwmHookBt2390ChromaScale.load();
    // M3: lock-free, syscall-free cached splice verdict on the overlay render thread (never open kernel events or
    // snapshot processes per frame), and only consult when HDR desktop gamma is actually enabled.
    const bool curSdrGammaSpliced = (ctx->isHDREnabled && curGamma) ? IsDwmSdrGammaSplicedCached() : false;
    if (curGamma != ctx->lastDesktopGamma || curTetrahedral != ctx->lastTetrahedralInterp
        || curHdrDither != ctx->lastHdrDither || curSdrWhiteNits != ctx->lastSdrWhiteNits
        || curLinkBpc != ctx->lastLinkBpc || curAcmWide != ctx->lastAcmWideResidual
        || curBt2390Chroma != ctx->lastBt2390ChromaScale || curSdrGammaSpliced != ctx->lastSdrGammaSpliced) {
        ctx->cbDirty = true;
    }

    // Motion bar position changes every frame — force CB update when enabled
    bool motionBar = g_showMotionBar.load() && !ctx->editHeld;   // a live edit's hold: nothing drawn over the patch
    if (motionBar) ctx->cbDirty = true;

    // Multi-monitor: always update CB since it's shared across monitors (272-byte Map/Unmap is ~1-5μs)
    if (g_monitors.size() > 1) ctx->cbDirty = true;

    // Update constant buffer only when dirty (avoids Map/Unmap overhead on static frames).
    // Atomically clear cbDirty BEFORE reading cross-thread atomics (e.g. sdrMhcPrimariesActive,
    // hdrMhcGrayscaleActive from UpdateMhcFlagsLive) so a concurrent dirtying is never lost.
    if (ctx->cbDirty.exchange(false)) {
    D3D11_MAPPED_SUBRESOURCE mapped;
    hr = g_context->Map(g_constantBuffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
    if (SUCCEEDED(hr)) {
        // Filled here via typed OverlayLutParamsCB, then copied into the mapping whole: its hash is the
        // main pass's settings in the FALD layer's frame key (FaldRunPasses' reach reuse).
        OverlayLutParamsCB cb = {};
        // Row 0: Core settings
        cb.isHDR = ctx->isHDREnabled ? 1.0f : 0.0f;
        cb.sdrWhiteNits = curSdrWhiteNits;   // Windows SDR white level (desktop gamma reference)
        cb.maxNits = ctx->maxDisplayNits;
        cb.lutSize = (float)(ctx->isHDREnabled ? ctx->lutSizeHDR : ctx->lutSizeSDR);
        // Row 1: Toggles
        // Suppress shader corrections when MHC ICC profile handles them at GPU scanout
        bool mhcPrim = ctx->isHDREnabled ? ctx->hdrMhcPrimariesActive.load() : ctx->sdrMhcPrimariesActive.load();
        bool mhcGs = ctx->isHDREnabled ? ctx->hdrMhcGrayscaleActive.load() : ctx->sdrMhcGrayscaleActive.load();
        cb.desktopGamma = (ctx->isHDREnabled && curGamma && !mhcGs && !ctx->editHeld && !curSdrGammaSpliced) ? 1.0f : 0.0f;
        cb.tetrahedralInterp = curTetrahedral ? 1.0f : 0.0f;
        cb.usePassthrough = ctx->usePassthrough ? 1.0f : 0.0f;
        // Select color correction based on HDR state
        auto& cc = ctx->isHDREnabled ? ctx->hdrColorCorrection : ctx->sdrColorCorrection;
        // Suppress primaries/grayscale/WB when MHC handles them
        bool shaderPrimaries = cc.primariesEnabled && !mhcPrim;
        bool shaderGrayscale = cc.grayscale.enabled && !mhcGs;
        bool shaderWhiteBalance = cc.primariesEnabled && !mhcPrim &&
            (cc.whiteBalanceGains[0] != 1.0f || cc.whiteBalanceGains[1] != 1.0f || cc.whiteBalanceGains[2] != 1.0f);
        cb.useManualCorrection = (shaderPrimaries || shaderGrayscale || shaderWhiteBalance) ? 1.0f : 0.0f;
        // Row 2: Grayscale control + tonemapping toggles
        cb.grayscalePoints = (float)cc.grayscale.pointCount;
        cb.grayscaleEnabled = shaderGrayscale ? 1.0f : 0.0f;
        cb.tonemapEnabled = (ctx->isHDREnabled && cc.tonemap.enabled && !g_dwmHookMode.load() && !ctx->editHeld) ? 1.0f : 0.0f;
        cb.tonemapCurve = (float)static_cast<int>(cc.tonemap.curve);
        // Row 3-5: Primaries matrix (xyz) + white balance gains (w)
        // Write identity when MHC handles primaries/WB — useManualCorrection may still be true
        // for grayscale, so the shader would apply non-identity matrix/WB if we wrote them.
        cb.primariesRow0[0] = shaderPrimaries ? cc.primariesMatrix[0] : 1.0f;
        cb.primariesRow0[1] = shaderPrimaries ? cc.primariesMatrix[1] : 0.0f;
        cb.primariesRow0[2] = shaderPrimaries ? cc.primariesMatrix[2] : 0.0f;
        cb.primariesRow0[3] = shaderWhiteBalance ? cc.whiteBalanceGains[0] : 1.0f;
        cb.primariesRow1[0] = shaderPrimaries ? cc.primariesMatrix[3] : 0.0f;
        cb.primariesRow1[1] = shaderPrimaries ? cc.primariesMatrix[4] : 1.0f;
        cb.primariesRow1[2] = shaderPrimaries ? cc.primariesMatrix[5] : 0.0f;
        cb.primariesRow1[3] = shaderWhiteBalance ? cc.whiteBalanceGains[1] : 1.0f;
        cb.primariesRow2[0] = shaderPrimaries ? cc.primariesMatrix[6] : 0.0f;
        cb.primariesRow2[1] = shaderPrimaries ? cc.primariesMatrix[7] : 0.0f;
        cb.primariesRow2[2] = shaderPrimaries ? cc.primariesMatrix[8] : 1.0f;
        cb.primariesRow2[3] = shaderWhiteBalance ? cc.whiteBalanceGains[2] : 1.0f;
        // Row 6: Tonemapping parameters
        // Slot [24]: PQ-encoded source peak (avoids per-pixel pow() in pixel shader)
        if (cc.tonemap.dynamicPeak) {
            // Dynamic: the detected peak, floored (shared/tonemap_curves.h DlutDynamicPeakFloorNits:
            // target x 1.1 for BT.2390/BT.2446A, which need a source above the target; the target
            // for the others — passthrough when detected <= target)
            const bool raisedFloor = cc.tonemap.curve == TonemapCurve::BT2390 || cc.tonemap.curve == TonemapCurve::BT2446A;
            float floorNits = DlutDynamicPeakFloorNits(cc.tonemap.targetPeakNits, raisedFloor);
            cb.pqSourcePeakCB = LinearToPQScalar(floorNits / 10000.0f);
        } else {
            // Static: PQ of user-specified source peak (fallback 1000 nits)
            float srcPeak = (cc.tonemap.sourcePeakNits > 0.0f) ? cc.tonemap.sourcePeakNits : 1000.0f;
            cb.pqSourcePeakCB = LinearToPQScalar(srcPeak / 10000.0f);
        }
        cb.tonemapTargetPeak = cc.tonemap.targetPeakNits;
        cb.tonemapDynamic = cc.tonemap.dynamicPeak ? 1.0f : 0.0f;
        cb.grayscale24 = (cc.grayscale.use24Gamma && !mhcGs) ? 1.0f : 0.0f;  // MHC bakes into 1D LUT
        // Row 7: Grayscale peak + ACM flag
        cb.grayscalePeakNits = cc.grayscale.peakNits;  // HDR only
        cb.isFP16SDR = ctx->isFP16SDR ? 1.0f : 0.0f;  // ACM: FP16 SDR, input is linear scRGB
        cb.pqTargetPeak = LinearToPQScalar(cc.tonemap.targetPeakNits / 10000.0f);
        cb.pqGrayscalePeak = LinearToPQScalar((std::max)(cc.grayscale.peakNits, 1.0f) / 10000.0f);
        // Rows 8-15: Red channel grayscale (32 floats)
        // Rows 16-23: Green channel grayscale (32 floats)
        // Rows 24-31: Blue channel grayscale (32 floats)
        // In ICtCp mode: R=deltaI, G=deltaCt, B=deltaCp (additive offsets)
        // In PQ mode: R/G/B = normalized PQ corrections (per-channel gains)
        bool useICtCp = ctx->isHDREnabled && cc.grayscale.enabled &&
                        ((cc.tonemap.enabled && !ctx->editHeld) || ctx->grayscaleICtCp);
        if (ctx->isHDREnabled && cc.grayscale.enabled) {
            if (useICtCp) {
                // ICtCp mode: send precomputed delta offsets
                // Compute if not yet valid (data changed since last compute)
                auto& gsRef = cc.grayscale;
                if (!gsRef.ictcpValid) ComputeGrayscaleICtCpOffsets(gsRef);
                for (int i = 0; i < 32; i++) {
                    if (i < cc.grayscale.pointCount) {
                        cb.grayscaleR[i] = cc.grayscale.ictcpI[i];   // delta I
                        cb.grayscaleG[i] = cc.grayscale.ictcpCt[i];  // delta Ct
                        cb.grayscaleB[i] = cc.grayscale.ictcpCp[i];  // delta Cp
                    } else {
                        cb.grayscaleR[i] = 0.0f;  // identity: zero delta
                        cb.grayscaleG[i] = 0.0f;
                        cb.grayscaleB[i] = 0.0f;
                    }
                }
            } else {
                // PQ mode: send normalized per-channel PQ corrections
                for (int i = 0; i < 32; i++) {
                    float t = (cc.grayscale.pointCount > 1) ? (float)i / (float)(cc.grayscale.pointCount - 1) : 0.0f;
                    auto safeVal = [&](float v) -> float { return (i > 0 && v == 0.0f) ? t : v; };
                    if (i < cc.grayscale.pointCount) {
                        cb.grayscaleR[i] = safeVal(cc.grayscale.pointsR[i]);
                        cb.grayscaleG[i] = safeVal(cc.grayscale.pointsG[i]);
                        cb.grayscaleB[i] = safeVal(cc.grayscale.pointsB[i]);
                    } else {
                        cb.grayscaleR[i] = t;
                        cb.grayscaleG[i] = t;
                        cb.grayscaleB[i] = t;
                    }
                }
            }
        } else {
            // SDR or grayscale disabled: write per-channel values directly
            // Safety: if pointsR/G/B are uninitialized (all zero), use identity ramp
            for (int i = 0; i < 32; i++) {
                float t = (float)i / (float)(cc.grayscale.pointCount > 1 ? cc.grayscale.pointCount - 1 : 31);
                float identity = t * t;  // SDR sqrt distribution identity
                auto safeVal = [&](float v) -> float { return (i > 0 && v == 0.0f) ? identity : v; };
                if (i < cc.grayscale.pointCount) {
                    cb.grayscaleR[i] = safeVal(cc.grayscale.pointsR[i]);
                    cb.grayscaleG[i] = safeVal(cc.grayscale.pointsG[i]);
                    cb.grayscaleB[i] = safeVal(cc.grayscale.pointsB[i]);
                } else {
                    cb.grayscaleR[i] = identity;
                    cb.grayscaleG[i] = identity;
                    cb.grayscaleB[i] = identity;
                }
            }
        }
        // Row 32: Motion bar (UFO test-style judder detection)
        if (motionBar) {
            if (!s_motionBarOriginSet) {
                s_motionBarOrigin = std::chrono::steady_clock::now();
                s_motionBarOriginSet = true;
            }
            float elapsed = std::chrono::duration<float>(
                std::chrono::steady_clock::now() - s_motionBarOrigin).count();
            cb.motionBarEnabled = 1.0f;
            cb.motionBarPosition = fmodf(elapsed * 0.5f, 1.0f);  // 0.5 traversals/sec
        } else {
            cb.motionBarEnabled = 0.0f;
            cb.motionBarPosition = 0.0f;
        }
        cb.grayscaleICtCp = useICtCp ? 1.0f : 0.0f;
        // Live edit preview (mhc_preview.h): the stage this context pulled, in the mode it is for.
        const bool mhcPreview = ctx->mhcPreviewOn && ctx->mhcPreviewHdr == ctx->isHDREnabled;
        // HDR output dither after the LUT (shared/hdr_dither.h): +-1 LSB of 10-bit PQ (1/1023) on every link depth.
        // The link depth is passed, but a 12-bpc link alone never selects 1/4095 (the link is not the panel: a
        // 12-bit HDMI link often feeds a 10-bit panel); that needs confirmed12BitPanel, which is not passed here.
        // 0 = off
        cb.hdrDitherLsb = DlutHdrDitherLsb(ctx->isHDREnabled,
                                           cb.usePassthrough < 0.5f || cb.tonemapEnabled > 0.5f || cb.useManualCorrection > 0.5f
                                               || cb.grayscaleEnabled > 0.5f || cb.desktopGamma > 0.5f || mhcPreview,
                                           curHdrDither,
                                           curLinkBpc > 0u ? curLinkBpc : 10u);
        // Rows 33-35: the preview's as-applied matrix rows; .w = on, LUT entries, reserved.
        for (int col = 0; col < 3; col++) {
            cb.mhcPreviewRow0[col] = ctx->mhcPreviewMatrix[0 * 3 + col];
            cb.mhcPreviewRow1[col] = ctx->mhcPreviewMatrix[1 * 3 + col];
            cb.mhcPreviewRow2[col] = ctx->mhcPreviewMatrix[2 * 3 + col];
        }
        cb.mhcPreviewRow0[3] = mhcPreview ? 1.0f : 0.0f;
        cb.mhcPreviewRow1[3] = (float)ctx->mhcPreviewLutSize;
        cb.mhcPreviewRow2[3] = 0.0f;
        // Row 36: desktop gamma reference white in scRGB units + its reciprocal + CP4 shader feature flags
        const float sdrWhiteScRGB = curSdrWhiteNits / 80.0f;
        cb.sdrWhiteScRGB = sdrWhiteScRGB;
        cb.sdrWhiteScRGBRcp = 1.0f / sdrWhiteScRGB;
        uint32_t ovFlags = 0u;
        if (curAcmWide) ovFlags |= 1u;
        if (curBt2390Chroma) ovFlags |= 2u;
        cb.featureFlags = ovFlags;
        cb._pad = 0.0f;
        std::memcpy(mapped.pData, &cb, sizeof(cb));
        g_context->Unmap(g_constantBuffer, 0);
        {
            unsigned long long h = 1469598103934665603ull;
            const unsigned char* b = reinterpret_cast<const unsigned char*>(&cb);
            for (size_t i = 0; i < sizeof(cb); i++) { h ^= b[i]; h *= 1099511628211ull; }
            ctx->mainCbHash = h;
        }

        // Update cached atomics after successful write (cbDirty was already cleared atomically before Map).
        ctx->lastDesktopGamma = curGamma;
        ctx->lastSdrWhiteNits = curSdrWhiteNits;
        ctx->lastTetrahedralInterp = curTetrahedral;
        ctx->lastHdrDither = curHdrDither;
        ctx->lastLinkBpc = curLinkBpc;
        ctx->lastAcmWideResidual = curAcmWide;
        ctx->lastBt2390ChromaScale = curBt2390Chroma;
        ctx->lastSdrGammaSpliced = curSdrGammaSpliced;
    } else {
        // Map failed — keep cbDirty set so we retry next frame.
        ctx->cbDirty = true;
    }
    } // end if cbDirty

    // shaderCorrActive is evaluated in RenderAll() before the auto-sleep check

    // Select the appropriate LUT based on HDR mode (no fallback - SDR/HDR LUTs are incompatible)
    // If no applicable LUT, usePassthrough is true and shader skips LUT sampling
    ID3D11ShaderResourceView* activeLUT = ctx->isHDREnabled ? ctx->lutSRV_HDR : ctx->lutSRV_SDR;

    // Run peak detection compute shader if dynamic tonemapping enabled
    const auto& cc = ctx->isHDREnabled ? ctx->hdrColorCorrection : ctx->sdrColorCorrection;
    if (ctx->isHDREnabled && cc.tonemap.enabled && cc.tonemap.dynamicPeak && !ctx->editHeld &&
        g_peakDetectCS && g_peakCB && ctx->captureSRV) {
        // Create peak resources on first use
        if (!ctx->peakTexture) {
            CreatePeakDetectionResources(ctx);
            ctx->lastPeakDispatchQpc = 0;
        }

        if (ctx->peakTexture && ctx->peakUAV && ctx->peakRawUAV && g_peakSmoothCS) {
            // Pass 1: dense reduction (every 4th pixel) -> raw max; pass 2: Hz-independent temporal smoothing -> PQ peak.
            LARGE_INTEGER nowQpc = {}, freqQpc = {};
            QueryPerformanceCounter(&nowQpc);
            QueryPerformanceFrequency(&freqQpc);
            double dtSec = 0.0;
            if (ctx->lastPeakDispatchQpc > 0 && freqQpc.QuadPart > 0 && nowQpc.QuadPart > ctx->lastPeakDispatchQpc) {
                dtSec = (double)(nowQpc.QuadPart - ctx->lastPeakDispatchQpc) / (double)freqQpc.QuadPart;
            }
            const PeakParams pp = PeakParamsForDt(dtSec);
            if (DispatchPeakDetection(g_context, g_peakDetectCS, g_peakSmoothCS, g_peakCB, ctx->captureSRV,
                                      ctx->peakUAV, ctx->peakRawUAV, (unsigned)ctx->width, (unsigned)ctx->height,
                                      &pp, ctx->peakArgsUAV)) {
                ctx->lastPeakDispatchQpc = nowQpc.QuadPart;
            }

            // Double-buffered peak readback: copy to staging[N], read staging[N-1] from previous frame.
            // This avoids GPU pipeline stalls by reading data that's guaranteed to be ready.
            bool needPeakReadback = g_analysisEnabled.load() || g_logPeakDetection.load();
            if (needPeakReadback) {
                auto now = std::chrono::steady_clock::now();

                if (std::chrono::duration_cast<std::chrono::milliseconds>(now - ctx->lastPeakReadbackTime).count() >= 500) {
                    // Create both staging textures on first use
                    auto createStaging = [&](ID3D11Texture2D** tex) {
                        if (*tex) return;
                        D3D11_TEXTURE2D_DESC stagingDesc = {};
                        stagingDesc.Width = 1;
                        stagingDesc.Height = 1;
                        stagingDesc.MipLevels = 1;
                        stagingDesc.ArraySize = 1;
                        stagingDesc.Format = DXGI_FORMAT_R32_FLOAT;
                        stagingDesc.SampleDesc.Count = 1;
                        stagingDesc.Usage = D3D11_USAGE_STAGING;
                        stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                        HRESULT hr = g_device->CreateTexture2D(&stagingDesc, nullptr, tex);
                        if (FAILED(hr)) {
                            std::cerr << "Monitor " << ctx->index
                                      << " peak staging texture failed: 0x"
                                      << std::hex << hr << std::dec << std::endl;
                        }
                    };
                    createStaging(&ctx->peakStagingTexture);
                    createStaging(&ctx->peakStagingTexture2);

                    if (ctx->peakStagingTexture && ctx->peakStagingTexture2) {
                        // Write: copy GPU result to current staging buffer
                        ID3D11Texture2D* writeTarget = (ctx->peakStagingReadIndex == 0)
                            ? ctx->peakStagingTexture : ctx->peakStagingTexture2;
                        g_context->CopyResource(writeTarget, ctx->peakTexture);

                        // Read: map the OTHER staging buffer (from previous readback cycle)
                        ID3D11Texture2D* readSource = (ctx->peakStagingReadIndex == 0)
                            ? ctx->peakStagingTexture2 : ctx->peakStagingTexture;
                        D3D11_MAPPED_SUBRESOURCE mapped;
                        if (SUCCEEDED(g_context->Map(readSource, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped))) {
                            float pqValue = *((float*)mapped.pData);
                            g_context->Unmap(readSource, 0);
                            // Convert PQ-encoded peak back to nits for analysis display
                            ctx->detectedPeakNits = PQToLinearScalar(pqValue) * 10000.0f;
                            if (g_logPeakDetection.load()) {
                                std::cout << "Monitor " << ctx->index << " detected peak: "
                                          << std::fixed << std::setprecision(1) << ctx->detectedPeakNits << " nits" << std::endl;
                            }
                        }
                        // Alternate for next cycle
                        ctx->peakStagingReadIndex = 1 - ctx->peakStagingReadIndex;
                    }
                    ctx->lastPeakReadbackTime = now;
                }
            }
        }
    }

    // Render — choose render target based on buffer mode
    // Buffer mode: render to intermediate texture (presented next cycle for consistent timing)
    // Normal mode: render directly to swapchain backbuffer
    ID3D11RenderTargetView* finalTarget = (useFrameBuffer) ? ctx->bufferRTV : ctx->rtv;

    // FALD correction layer (overlay path only — in hook mode the hook owns the panel-bound frame):
    // the main shader renders into the layer's intermediate, the layer's passes then write the
    // corrected frame to the real target. Falls back to the plain path when resources fail.
    // Runs in HDR and in SDR under Windows ACM (isFP16SDR: the duplicated frame is FP16 scRGB, the
    // domain the shader decodes); a plain 8-bit SDR desktop never enables it. The panel file's
    // transfer must match the mode (FaldEnsureResources refuses otherwise).
    // The swapchain must be FP16 too (the intermediate is created at its format; a stale R10G10B10A2 swapchain
    // would clamp scRGB at 1.0 — capture.cpp SwapchainModeChanged keeps them in step, this is the belt).
    bool faldOn = (ctx->isHDREnabled || ctx->isFP16SDR) && ctx->swapchainFormat == DXGI_FORMAT_R16G16B16A16_FLOAT &&
                  cc.fald.enabled && !g_dwmHookMode.load() && !ctx->editHeld && FaldEnsureResources(ctx, cc.fald);
    // The layer does not run this frame (disabled, refused file, hook mode, wrong format) — or it runs but its output does
    // not reach the panel because the overlay window is hidden (VRR whitelist, auto-sleep, the frames before the first
    // show after a (re)commit, a hide by the lost / watchdog paths): its temporal state is void (fald.h). With the
    // window hidden every run then re-seeds, and the first VISIBLE frame starts from a settled panel.
    if (!faldOn || !ctx->hwnd || !IsWindowVisible(ctx->hwnd)) FaldLayerIdle(ctx);
    if (settleOnly && !faldOn) return;     // nothing left to settle (layer switched off / refused meanwhile)
    ID3D11RenderTargetView* renderTarget = faldOn ? ctx->fald->interRTV : finalTarget;

    D3D11_VIEWPORT vp = { 0, 0, (float)ctx->width, (float)ctx->height, 0, 1 };
    g_context->RSSetViewports(1, &vp);
    g_context->VSSetShader(g_vs, nullptr, 0);
    g_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    if (settleOnly) {
        // the intermediate still holds the last main-pass output: only the FALD passes run (they bind their own targets);
        // its key says so — the same frame again, the change-driven path's cheapest case (fald.h FaldRunPasses)
        FaldRunPasses(ctx, finalTarget, false, ctx->faldLastFrameKey, nullptr, -1, nullptr, 0,
                      ctx->fald ? ctx->fald->lastPassKey : 0ull);   // (the same intermediate: the same pass made it)
    } else {
    float clearColor[4] = { 0, 0, 0, 0 };
    g_context->ClearRenderTargetView(renderTarget, clearColor);
    g_context->OMSetRenderTargets(1, &renderTarget, nullptr);
    g_context->PSSetShader(g_ps, nullptr, 0);
    g_context->PSSetConstantBuffers(0, 1, &g_constantBuffer);
    g_context->PSSetShaderResources(0, 1, &ctx->captureSRV);
    g_context->PSSetShaderResources(1, 1, &activeLUT);
    g_context->PSSetShaderResources(2, 1, &g_blueNoiseSRV);
    // Bind peak texture for dynamic tonemapping (t3)
    if (ctx->peakSRV) {
        g_context->PSSetShaderResources(3, 1, &ctx->peakSRV);
    }
    // Bind precomputed transfer function LUTs (t4-t6)
    g_context->PSSetShaderResources(4, 1, &g_desktopGammaSRV);   // sRGB->2.2 correction
    g_context->PSSetShaderResources(5, 1, &g_pqOetfSRV);         // PQ OETF (Linear->PQ)
    g_context->PSSetShaderResources(6, 1, &g_pqEotfSRV);         // PQ EOTF (PQ->Linear)
    g_context->PSSetShaderResources(7, 1, &g_srgbOetfSRV);       // sRGB OETF (Linear->sRGB)
    g_context->PSSetShaderResources(8, 1, &g_srgbEotfSRV);       // sRGB EOTF (sRGB->Linear)
    // (t9 unused: it held the 2.4 gamma ratio LUT; GAMMA 2.4 is a plain per-channel pow now)
    g_context->PSSetShaderResources(10, 1, &g_wbGammaSRV);       // pow(gain, 1/2.2) for WB
    // Live edit preview LUTs (t11; written by SyncMhcPreview). Harmless while the preview is off: unread.
    g_context->PSSetShaderResources(11, 1, &g_mhcPreviewLutSRV);

    ID3D11SamplerState* samplers[] = { g_samplerPoint, g_samplerLinear, g_samplerWrap };
    g_context->PSSetSamplers(0, 3, samplers);

    g_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g_context->Draw(3, 0);

    if (faldOn) {
        // newContent: a real desktop frame (not the cached-frame re-process, not a cursor-only update): the
        // temporal drive state re-arms its settle hold on it (fald.h FaldRunPasses)
        const bool newContent = !reprocess && frameInfo.LastPresentTime.QuadPart != 0;
        // The frame the main pass just drew into the layer's intermediate, as a key (fald.h FaldRunPasses frameKey): the
        // desktop image (its generation: a cursor-only frame keeps it), the main pass's constant buffer and cube. 0 = not
        // known to repeat: a re-process (a setting changed, maybe one the buffer does not show). The dynamic peak moves
        // frame by frame on the same image, but whether it moved THIS frame the smoothing pass decided on the GPU
        // (ctx->peakArgsBuf): the layer gets that word and takes everything as changed when it is set.
        if (newContent) ctx->faldImageGen++;
        const bool dynamicPeak = ctx->isHDREnabled && cc.tonemap.enabled && cc.tonemap.dynamicPeak;
        unsigned long long frameKey = 0;
        if (!reprocess && (!dynamicPeak || ctx->peakArgsBuf)) {
            frameKey = 1469598103934665603ull;
            const uintptr_t lut = (uintptr_t)activeLUT;
            for (unsigned long long v : { ctx->faldImageGen, ctx->mainCbHash, (unsigned long long)lut, dynamicPeak ? 1ull : 0ull })
                for (int i = 0; i < 8; i++) { frameKey ^= (v >> (8 * i)) & 0xFFu; frameKey *= 1099511628211ull; }
            if (frameKey == 0) frameKey = 1;
        }
        ctx->faldLastFrameKey = frameKey;
        // The regions that changed since the previous frame (Desktop Duplication's move + dirty rects; fald.h rects): the
        // change-driven path's input. Only for a captured frame whose main pass is the same function as the previous
        // run's (passKey: its constant buffer, cube and dynamic peak on / off; a re-process, a frame rendered for a
        // setting change or the live edit preview make it unknown = 0, the full path). The layer's pixel pass still draws
        // the whole target (this swap chain gets a whole frame per present).
        unsigned long long passKey = 0;
        static thread_local std::vector<FaldChangeRect> faldRects;
        int faldNumRects = -1;
        if (frameKey != 0 && !reprocess && !redrawFrame && !ctx->mhcPreviewOn) {
            passKey = 1469598103934665603ull;
            const uintptr_t lut = (uintptr_t)activeLUT;
            for (unsigned long long v : { ctx->mainCbHash, (unsigned long long)lut, dynamicPeak ? 1ull : 0ull })
                for (int i = 0; i < 8; i++) { passKey ^= (v >> (8 * i)) & 0xFFu; passKey *= 1099511628211ull; }
            if (passKey == 0 || passKey == FALD_PASS_KEY_TRUSTED) passKey = 1;
            faldNumRects = CollectFaldChangeRects(ctx, frameInfo, faldRects);
        }
        FaldRunPasses(ctx, finalTarget, newContent, frameKey, faldNumRects >= 0 ? faldRects.data() : nullptr, faldNumRects,
                      dynamicPeak ? ctx->peakArgsBuf : nullptr, PEAK_ARGS_MOVED_OFFSET, passKey);   // leaves finalTarget bound, PS SRVs cleared
    }
    }   // !settleOnly

    // Analysis overlay (primary monitor only) — always renders to backbuffer
    if (ctx->index == 0 && g_analysisEnabled.load()) {
        // If buffer mode, switch back to backbuffer for analysis (it's an overlay on the presented frame)
        if (useFrameBuffer) {
            g_context->OMSetRenderTargets(1, &ctx->rtv, nullptr);
        }
        // Measure only a frame this call acquired: a re-processed / settle frame reads the released
        // duplication texture, which is not a valid source.
        if (!reprocess && !settleOnly) DispatchAnalysisCompute(ctx);
        UpdateAnalysisDisplay(ctx);
    }

    if (useFrameBuffer) {
        // Buffer mode: mark buffer ready for next cycle's present.
        // No Present here — it was already done at the top of this function.
        ctx->bufferReady = true;
    }

    // Normal mode: present immediately — compositor sync at start of RenderAll handles frame pacing
    UINT presentFlags = g_tearingSupported ? DXGI_PRESENT_ALLOW_TEARING : 0;
    HRESULT presentHr = S_OK;
    if (!useFrameBuffer) {
        presentHr = ctx->swapchain->Present(0, presentFlags);
    }

    if (presentHr == DXGI_ERROR_DEVICE_REMOVED || presentHr == DXGI_ERROR_DEVICE_RESET) {
        std::cerr << "Monitor " << ctx->index << " device lost during Present: 0x"
                  << std::hex << presentHr << std::dec << std::endl;
        if (g_device) {
            HRESULT reason = g_device->GetDeviceRemovedReason();
            std::cerr << "  Device removed reason: 0x" << std::hex << reason << std::dec << std::endl;
        }
        // Device is shared — hide all overlays and stop (one removal means all are dead)
        for (auto& m : g_monitors) {
            if (m.hwnd) ShowWindow(m.hwnd, SW_HIDE);
        }
        g_running = false;
    } else {
        // Successful frame - update watchdog timestamp
        g_lastSuccessfulFrame = std::chrono::steady_clock::now();
        s_watchdogRecoveryAttempts = 0;

        // Track frame timing only when analysis overlay is active (avoid unnecessary work)
        if (g_analysisEnabled.load()) {
            if (ctx->lastFrameTime.time_since_epoch().count() > 0) {
                auto now = std::chrono::steady_clock::now();
                float frameMs = std::chrono::duration<float, std::milli>(now - ctx->lastFrameTime).count();
                ctx->lastFrameTime = now;

                ctx->frameTimeHistory[ctx->frameTimeIndex] = frameMs;
                ctx->frameTimeIndex = (ctx->frameTimeIndex + 1) % 64;
                if (ctx->frameTimeCount < 64) ctx->frameTimeCount++;
            } else {
                ctx->lastFrameTime = std::chrono::steady_clock::now();
            }
            // Feed frame pacer stats into FrameTimingStats for analysis overlay
            if (fp) {
                // Reset pacer diagnostics on analysis overlay toggle
                if (g_resetPacerStats.exchange(false)) {
                    fp->droppedFrameCount = 0;
                    fp->sleepOvershootEma = 0.5f;
                    fp->syncJitterMs = 0.0f;
                    fp->jitterCount = 0;
                    fp->jitterIndex = 0;
                    fp->consecutiveAcquireTimeouts = 0;
                }
                ctx->frameTimingStats.pacerStrategy = fp->strategy;
                ctx->frameTimingStats.syncJitterMs = fp->syncJitterMs;
                ctx->frameTimingStats.compositionOffsetMs =
                    (fp->cadenceLockState == CadenceLockState::Locked)
                    ? fp->lockedOffset : fp->compositionOffsetMs;
                ctx->frameTimingStats.spinWaitMs = fp->lastSpinWaitMs;
                ctx->frameTimingStats.sleepOvershootMs = fp->sleepOvershootEma;
                ctx->frameTimingStats.droppedFrameCount = fp->droppedFrameCount;
                ctx->frameTimingStats.cadenceLocked =
                    (fp->cadenceLockState == CadenceLockState::Locked);
                ctx->frameTimingStats.bufferJitterMs = ctx->bufferJitterEma;
            }
        } else {
            // Reset so we get a fresh baseline when analysis is toggled on
            ctx->lastFrameTime = {};
            ctx->frameTimeCount = 0;
        }

        // Two-phase visibility: first commit DirectComposition, then show window on next frame
        // This prevents black flash by ensuring DirectComposition has processed the visual
        if (!ctx->dcompCommitted && g_dcompDevice) {
            // First successful frame: commit DirectComposition but don't show yet
            g_context->Flush();
            g_dcompDevice->Commit();
            ctx->dcompCommitted = true;
            ctx->framesAfterCommit = 0;  // Start counting frames after commit
        } else if (ctx->dcompCommitted && ctx->hwnd && !IsWindowVisible(ctx->hwnd)
                   && !g_vrrWhitelistActive.load() && !g_overlayAutoSleep.load()) {
            // Wait one frame after commit for DirectComposition to process, then show
            // Skip if VRR whitelist or auto-sleep is hiding overlays
            ctx->framesAfterCommit++;
            if (ctx->framesAfterCommit >= 1) {
                SetLayeredWindowAttributes(ctx->hwnd, 0, 255, LWA_ALPHA);
                ShowWindow(ctx->hwnd, SW_SHOWNA);
            }
        }
    }

    // Release DD frame after rendering — SRV references DD's texture directly (not a copy),
    // so the frame must be held until all GPU draw commands are queued. (A re-process of the
    // cached frame acquired nothing, so there is nothing to release.)
    if (!reprocess && !settleOnly) ctx->duplication->ReleaseFrame();
}

// ============================================================================
// SECTION: Render Loop
// ============================================================================


// Live edit preview (mhc_preview.h): pull the stage when it changed since this context last looked, uploading its
// LUTs to t11. The stage is for one display in one mode; every other context runs without it. A failed Map leaves
// the generation untaken, so the next frame retries.
static void SyncMhcPreview(MonitorContext& ctx) {
    const unsigned gen = g_mhcPreviewStageGen.load(std::memory_order_acquire);
    if (gen == ctx.mhcPreviewGen) return;
    std::lock_guard<std::mutex> lk(g_mhcPreviewStageMutex);
    const MhcPreviewStage& st = g_mhcPreviewStage;
    bool on = st.mon == ctx.index && g_mhcPreviewLutTex && st.lutSize >= 2 && st.lutSize <= kMhcPreviewLutMax;
    for (int ch = 0; ch < 3 && on; ch++) on = (int)st.lut[ch].size() >= st.lutSize;
    if (on) {
        D3D11_MAPPED_SUBRESOURCE m;
        if (FAILED(g_context->Map(g_mhcPreviewLutTex, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return;
        for (int ch = 0; ch < 3; ch++)
            memcpy((uint8_t*)m.pData + (size_t)ch * m.RowPitch, st.lut[ch].data(), (size_t)st.lutSize * sizeof(float));
        g_context->Unmap(g_mhcPreviewLutTex, 0);
        memcpy(ctx.mhcPreviewMatrix, st.matrix, sizeof(st.matrix));
        ctx.mhcPreviewLutSize = st.lutSize;
        ctx.mhcPreviewHdr = st.hdr;
    }
    if (on || ctx.mhcPreviewOn) {
        ctx.cbDirty = true;
        ctx.redrawRequested.store(true);   // a static desktop (a measurement patch) shows the change too
    }
    ctx.mhcPreviewOn = on;
    ctx.mhcPreviewGen = gen;
}

void RenderAll(FramePacer* fp) {
    int activeCount = 0;

    // Device health is checked reactively when Present() or AcquireNextFrame() returns
    // DXGI_ERROR_DEVICE_REMOVED — no need for periodic proactive polling.
    // The watchdog below catches any case where rendering is silently stuck.

    // Watchdog: if no successful frame for N seconds, attempt recovery before exit.
    // Skip watchdog during display sleep — the display-off flag is set by the GUI
    // thread (always responsive) so this is reliable even when CompClock blocks.
    if (DisplayOffOrOccluded()) {
        g_lastSuccessfulFrame = std::chrono::steady_clock::now();
    } else {
        auto timeSinceLastFrame = std::chrono::steady_clock::now() - g_lastSuccessfulFrame.load();
        if (timeSinceLastFrame > std::chrono::seconds(WATCHDOG_TIMEOUT_SECONDS)) {
            if (s_watchdogRecoveryAttempts < MAX_WATCHDOG_RECOVERY_ATTEMPTS) {
                std::cerr << "Watchdog timeout (attempt " << (s_watchdogRecoveryAttempts + 1)
                          << "/" << MAX_WATCHDOG_RECOVERY_ATTEMPTS
                          << "), attempting recovery..." << std::endl;
                MessageBeep(MB_ICONWARNING);

                // Drop MMCSS priority during heavy recovery work
                if (fp && fp->mmcssHandle) {
                    AvRevertMmThreadCharacteristics(fp->mmcssHandle);
                    fp->mmcssHandle = nullptr;
                }

                // Prevent re-triggering during recovery sleep
                g_lastSuccessfulFrame = std::chrono::steady_clock::now();

                if (AttemptDeviceRecovery()) {
                    std::cout << "Watchdog recovery succeeded, resetting state..." << std::endl;
                    if (fp) {
                        ResetFramePacerState(fp, "watchdog recovery");
                    }
                    for (auto& ctx : g_monitors) {
                        ctx.enabled = true;
                        ctx.consecutiveFailures = 0;
                        ctx.recoveryBackoffMs = 0;
                        ctx.cbDirty = true;
                        ctx.dcompCommitted = false;
                        ctx.lastCaptureTexture = nullptr;
                    }
                    g_forceTopmostReassert.store(true);
                    g_lastSuccessfulFrame = std::chrono::steady_clock::now();
                } else {
                    std::cerr << "Watchdog recovery failed" << std::endl;
                    // Reset watchdog timer for next attempt
                    g_lastSuccessfulFrame = std::chrono::steady_clock::now();
                }

                // Re-acquire MMCSS after recovery
                if (fp && fp->strategy != FramePacerStrategy::DwmFlushOnly) {
                    fp->mmcssTaskIndex = 0;
                    fp->mmcssHandle = AvSetMmThreadCharacteristicsW(L"Pro Audio", &fp->mmcssTaskIndex);
                    if (fp->mmcssHandle) {
                        AvSetMmThreadPriority(fp->mmcssHandle, AVRT_PRIORITY_CRITICAL);
                    }
                }

                s_watchdogRecoveryAttempts++;
                return;  // Skip rendering this cycle
            }

            // Recovery attempts exhausted — exit
            std::cerr << "Watchdog timeout: recovery attempts exhausted, exiting" << std::endl;
            MessageBeep(MB_ICONERROR);
            for (auto& ctx : g_monitors) {
                if (ctx.hwnd) ShowWindow(ctx.hwnd, SW_HIDE);
                ctx.enabled = false;
            }
            g_running = false;
            return;
        }
    }

    // When auto-sleeping, skip rendering entirely — wait for wake event.
    // Must happen before compositor sync: WaitForCompositorClock keeps VBlank
    // interrupts active, wasting power when nobody needs frames.
    if (g_overlayAutoSleep.load()) {
        g_lastSuccessfulFrame = std::chrono::steady_clock::now();
        if (g_overlayWakeEvent) {
            WaitForSingleObject(g_overlayWakeEvent, 500);
        } else {
            Sleep(50);
        }
        // Fall through if reinit, pending corrections, analysis, live edit preview, desktop gamma
        // toggle, or a monitor needing duplication recovery / redraw requires processing.
        static unsigned s_sleepPreviewGen = 0;
        static bool s_sleepDesktopGamma = false;
        const unsigned previewGen = g_mhcPreviewStageGen.load(std::memory_order_acquire);
        const bool previewMoved = previewGen != s_sleepPreviewGen;
        s_sleepPreviewGen = previewGen;
        const bool curDg = g_desktopGammaMode.load();
        const bool dgMoved = curDg != s_sleepDesktopGamma;
        s_sleepDesktopGamma = curDg;
        bool anyMonWake = false;
        for (const auto& ctx : g_monitors) {
            if (!ctx.enabled) continue;
            if (!ctx.duplication || ctx.redrawRequested.load()) {
                anyMonWake = true;
                break;
            }
        }
        if (!g_forceReinit.load() && !g_hasPendingColorCorrections.load()
            && !g_analysisEnabled.load() && !previewMoved && !dgMoved
            && !MhcEditorNeedsOverlay() && !anyMonWake) {
            return;
        }
    }

    // Check for forced reinit (e.g., resume from sleep)
    if (g_forceReinit.exchange(false)) {
        // Reset frame pacer EMA and cadence lock (force re-convergence after wake)
        if (fp) {
            ResetFramePacerState(fp, "forced reinit");
        }
        // Temporarily drop MMCSS priority during heavy reinit work
        // (500ms Sleep + system API calls would exceed Pro Audio time quota)
        if (fp && fp->mmcssHandle) {
            AvRevertMmThreadCharacteristics(fp->mmcssHandle);
            fp->mmcssHandle = nullptr;
        }
        std::cout << "Forcing reinit of all monitors..." << std::endl;
        // Give system time to stabilize after wake
        Sleep(500);
        // Check overlay window validity — if destroyed externally, trigger restart
        for (auto& ctx : g_monitors) {
            if (ctx.hwnd && !IsWindow(ctx.hwnd)) {
                std::cerr << "Monitor " << ctx.index
                          << " overlay window destroyed externally, triggering restart" << std::endl;
                g_running = false;
                return;
            }
        }
        // Release all duplication interfaces to force reinit
        for (auto& ctx : g_monitors) {
            if (ctx.duplication) {
                ctx.duplication->Release();
                ctx.duplication = nullptr;
            }
            ctx.enabled = true;           // Re-enable monitors disabled by MAX_RECOVERY_RETRIES
            ctx.consecutiveFailures = 0;  // Reset backoff
            ctx.recoveryBackoffMs = 0;    // Reset non-blocking backoff
            ctx.cbDirty = true;           // Force constant buffer refresh
            ctx.lastCaptureTexture = nullptr;  // Invalidate SRV cache
        }
        // Reset watchdog to avoid timeout during recovery
        g_lastSuccessfulFrame = std::chrono::steady_clock::now();
        // The Windows tone map's DisplayConfig override (may be lost after sleep/wake)
        RequestWindowsToneMap(true);
        // Reapply MHC profiles only when specifically requested (sleep/wake, TDR)
        // — not for every reinit source (ImmersiveColorSet, device tree, DWM composition)
        if (g_forceMhcReapply.exchange(false)) {
            ReapplyAllMhcProfiles();
        }
        // Force TOPMOST reassert after wake (z-order most likely disrupted)
        g_forceTopmostReassert.store(true);
        // Re-acquire MMCSS after reinit
        if (fp && fp->strategy != FramePacerStrategy::DwmFlushOnly) {
            fp->mmcssTaskIndex = 0;
            fp->mmcssHandle = AvSetMmThreadCharacteristicsW(L"Pro Audio", &fp->mmcssTaskIndex);
            if (fp->mmcssHandle) {
                AvSetMmThreadPriority(fp->mmcssHandle, AVRT_PRIORITY_CRITICAL);
            }
        }
    }

    // Auto frame buffer: compute idle state BEFORE sync (GetLastInputInfo + GetTickCount
    // are ~0 cost reads from shared memory, no syscall overhead). Must be known before
    // buffer present pre-pass that fires immediately after VBlank wake.
    static bool s_frameBufferActive = false;
    bool frameBufferActive = false;
    if (g_frameBufferEnabled.load(std::memory_order_relaxed)) {
        LASTINPUTINFO lii = { sizeof(LASTINPUTINFO) };
        if (GetLastInputInfo(&lii)) {
            DWORD idleMs = GetTickCount() - lii.dwTime;
            int idleThreshold = (std::max)(0, g_frameBufferIdleMs.load(std::memory_order_relaxed));
            frameBufferActive = (idleThreshold == 0) || (idleMs >= (DWORD)idleThreshold);
            if (fp) fp->lastIdleMs = idleMs;
        }
    }
    // Reset buffer state on transitions
    if (frameBufferActive != s_frameBufferActive) {
        s_frameBufferActive = frameBufferActive;
        for (auto& ctx : g_monitors) {
            ctx.bufferReady = false;
            ctx.bufferJitterEma = 0.0f;
            ctx.lastBufferPresentQpc = {};
        }
    }

    // Communicate buffer state to frame pacer (for lock threshold selection)
    fp->bufferActive = frameBufferActive;

    // ── Frame sync ──
    // Buffer mode: split-phase — VBlank sync → buffer present → DD prediction wait.
    // Buffer present at VBlank + ~0.05ms ensures DWM picks it up for this composition
    // cycle instead of next (fixes 2:2 cadence breaks at 24fps@48Hz).
    // Non-buffer mode: combined VBlank sync + prediction (original behavior).
    if (frameBufferActive) {
        if (!FramePacerSyncToVBlank(fp, g_overlayWakeEvent)) {
            return;
        }

        // ── Buffer present pre-pass: IMMEDIATELY after VBlank wake ──
        // Present previously rendered buffer for all monitors before prediction wait.
        // This is the tightest possible wake-to-present path: only an if + loop + GPU submit.
        for (auto& ctx : g_monitors) {
            if (!ctx.enabled || !ctx.bufferReady || !ctx.swapchain || !ctx.bufferTexture)
                continue;

            ID3D11Texture2D* backBuffer = nullptr;
            HRESULT bufHr = ctx.swapchain->GetBuffer(0, IID_PPV_ARGS(&backBuffer));
            if (SUCCEEDED(bufHr) && backBuffer) {
                g_context->CopyResource(backBuffer, ctx.bufferTexture);
                backBuffer->Release();
                ctx.bufferReady = false;

                UINT presentFlags = g_tearingSupported ? DXGI_PRESENT_ALLOW_TEARING : 0;
                HRESULT presentHr = ctx.swapchain->Present(0, presentFlags);
                if (presentHr == DXGI_ERROR_DEVICE_REMOVED || presentHr == DXGI_ERROR_DEVICE_RESET) {
                    std::cerr << "Monitor " << ctx.index << " device lost during buffer Present: 0x"
                              << std::hex << presentHr << std::dec << std::endl;
                    for (auto& m : g_monitors) {
                        if (m.hwnd) ShowWindow(m.hwnd, SW_HIDE);
                    }
                    g_running = false;
                    return;
                }

                // Measure buffer present-to-present jitter (EMA of absolute deviation from expected period).
                if (g_analysisEnabled.load()) {
                    LARGE_INTEGER now;
                    QueryPerformanceCounter(&now);
                    if (ctx.lastBufferPresentQpc.QuadPart > 0 && fp) {
                        float intervalMs = (float)(now.QuadPart - ctx.lastBufferPresentQpc.QuadPart)
                                         / (float)fp->qpcFrequency * 1000.0f;
                        float deviation = fabsf(intervalMs - fp->refreshPeriodMs);
                        ctx.bufferJitterEma = ctx.bufferJitterEma * 0.875f + deviation * 0.125f;
                    }
                    ctx.lastBufferPresentQpc = now;
                }
            }
        }

        // Phase 2: prediction wait for DD readiness
        FramePacerWaitForDDReady(fp);
    } else {
        if (!FramePacerWaitForNextFrame(fp, g_overlayWakeEvent)) {
            return;
        }
    }

    // ── Housekeeping: timing no longer critical past this point ──

    // TOPMOST reassert: signal helper thread instead of blocking render loop.
    // The helper thread handles both on-demand (event-driven) and periodic (30s) reasserts.
    // exchange(false) prevents re-signaling from the same WM_WINDOWPOSCHANGING event.
    if (g_forceTopmostReassert.exchange(false, std::memory_order_relaxed)) {
        if (g_topmostEvent) SetEvent(g_topmostEvent);
    }

    // Gamma whitelist is now checked on a separate thread (see GammaWhitelistThreadFunc)
    // The render loop just reads the atomic g_gammaWhitelistActive flag via constant buffer

    // Consume visibility requests from whitelist thread (atomic flags → UI calls on render thread)
    for (auto& ctx : g_monitors) {
        int vis = ctx.requestedVisibility.exchange(0, std::memory_order_relaxed);
        if (vis == 1 && ctx.hwnd && ctx.enabled && ctx.dcompCommitted) {
            SetLayeredWindowAttributes(ctx.hwnd, 0, 255, LWA_ALPHA);
            ShowWindow(ctx.hwnd, SW_SHOWNA);
        } else if (vis == -1 && ctx.hwnd) {
            ShowWindow(ctx.hwnd, SW_HIDE);
        }
    }

    // Apply any pending color correction updates (fast path: skip mutex if no updates)
    // Swap-under-lock pattern: grab pending updates quickly, process without holding lock
    if (g_hasPendingColorCorrections.load(std::memory_order_acquire)) {
        std::vector<PendingColorCorrection> localUpdates;
        {
            std::lock_guard<std::mutex> lock(g_colorCorrectionMutex);
            localUpdates.swap(g_pendingColorCorrections);
            g_hasPendingColorCorrections.store(false, std::memory_order_release);
        }
        for (const auto& update : localUpdates) {
            bool matched = false;
            for (auto& ctx : g_monitors) {
                if (ctx.index == update.monitorIndex) {
                    if (update.isHDR) {
                        ctx.hdrColorCorrection = update.data;
                        ctx.hdrColorCorrection.grayscale.ictcpValid = false;  // Force recompute
                    } else {
                        ctx.sdrColorCorrection = update.data;
                    }
                    if (update.isHDR) ctx.grayscaleICtCp = update.ictcpMode;   // HDR-only flag: an SDR push must not
                                                                                  // knock an open HDR ICtCp preview out
                    if (update.clearMhcFlags) {
                        ctx.sdrMhcPrimariesActive = false;
                        ctx.sdrMhcGrayscaleActive = false;
                        ctx.hdrMhcPrimariesActive = false;
                        ctx.hdrMhcGrayscaleActive = false;
                    }
                    ctx.cbDirty = true;
                    ctx.redrawRequested.store(true);   // reach the screen on a static desktop too
                    std::cout << "[Render] Applied CC: mon=" << ctx.index
                              << " isHDR=" << update.isHDR
                              << " mhcPrim=" << (ctx.isHDREnabled ? ctx.hdrMhcPrimariesActive : ctx.sdrMhcPrimariesActive)
                              << " primEn=" << update.data.primariesEnabled
                              << " gsEn=" << update.data.grayscale.enabled
                              << " gsPts=" << update.data.grayscale.pointCount
                              << " clearMhc=" << update.clearMhcFlags
                              << " ictcpMode=" << update.ictcpMode
                              << std::endl;
                    matched = true;
                    break;
                }
            }
            if (!matched) {
                std::cout << "[Render] DROPPED CC: mon=" << update.monitorIndex
                          << " (no matching ctx, g_monitors.size=" << g_monitors.size() << ")" << std::endl;
            }
        }
    }

    // Evaluate shaderCorrActive for all monitors BEFORE auto-sleep decision.
    // Must run here (not inside RenderMonitor) so auto-sleep sees fresh state
    // after pending corrections are applied above.
    for (auto& ctx : g_monitors) {
        if (!ctx.enabled) continue;
        SyncMhcPreview(ctx);
        {   // A live edit's hold (mhc_preview.h): tone mapping and FALD off on this display while it edits.
            const bool held = MhcPreviewHolds(ctx.index, ctx.isHDREnabled);
            if (held != ctx.editHeld) {
                ctx.editHeld = held;
                ctx.cbDirty = true;
                ctx.redrawRequested.store(true);
            }
        }
        bool mhcP = ctx.isHDREnabled ? ctx.hdrMhcPrimariesActive.load() : ctx.sdrMhcPrimariesActive.load();
        bool mhcG = ctx.isHDREnabled ? ctx.hdrMhcGrayscaleActive.load() : ctx.sdrMhcGrayscaleActive.load();
        const auto& cc2 = ctx.isHDREnabled ? ctx.hdrColorCorrection : ctx.sdrColorCorrection;
        bool hasPrim = cc2.primariesEnabled && !mhcP;
        bool hasGs = cc2.grayscale.enabled && !mhcG;
        bool hasWB = cc2.primariesEnabled && !mhcP &&
            (cc2.whiteBalanceGains[0] != 1.0f || cc2.whiteBalanceGains[1] != 1.0f || cc2.whiteBalanceGains[2] != 1.0f);
        bool hasTonemap = ctx.isHDREnabled && cc2.tonemap.enabled && !g_dwmHookMode.load() && !ctx.editHeld;
        bool hasFald = (ctx.isHDREnabled || ctx.isFP16SDR) && cc2.fald.enabled && !cc2.fald.paramsPath.empty() && !ctx.editHeld &&
                       FaldShadersReady() && !g_dwmHookMode.load() &&   // never keep the overlay awake for a layer that cannot run:
                       !FaldLayerRefused(&ctx, cc2.fald);               // a panel file refused for this path/mode counts as "cannot"
        bool hasDG = ctx.isHDREnabled && g_desktopGammaMode.load() && !mhcG && !ctx.editHeld;  // DG is HDR-only
        bool has24 = cc2.grayscale.use24Gamma && !mhcG;
        bool hasAnalysis = (ctx.index == 0) && g_analysisEnabled.load();  // analysis runs on primary only
        // An MHC editor's live preview: this display's exact preview, or a dialog that previews through the overlay
        bool hasMhcPreview = (ctx.mhcPreviewOn && ctx.mhcPreviewHdr == ctx.isHDREnabled) || MhcEditorNeedsOverlay();
        ctx.shaderCorrActive = hasPrim || hasGs || hasWB || hasTonemap || hasDG || has24
                               || hasFald || hasAnalysis || hasMhcPreview;
    }

    // Auto-sleep: hide overlay when no monitor needs processing (e.g., only MHC ICC active)
    {
        bool anyMonitorNeedsOverlay = false;
        for (auto& ctx : g_monitors) {
            if (!ctx.enabled) continue;
            if (!ctx.usePassthrough || ctx.shaderCorrActive) {
                anyMonitorNeedsOverlay = true;
                break;
            }
        }

        if (!anyMonitorNeedsOverlay && !g_overlayAutoSleep.load()) {
            g_overlayAutoSleep.store(true);
            for (auto& ctx : g_monitors) {
                if (ctx.hwnd) ShowWindow(ctx.hwnd, SW_HIDE);
            }
            std::cout << "Auto-sleep: overlay has nothing to do, hiding" << std::endl;
        } else if (anyMonitorNeedsOverlay && g_overlayAutoSleep.load()) {
            g_overlayAutoSleep.store(false);
            if (g_overlayWakeEvent) SetEvent(g_overlayWakeEvent);
            // Reset frame pacer EMA and cadence lock on wake (force re-convergence)
            if (fp) {
                ResetFramePacerState(fp, "auto-sleep wake");
            }
            // Don't force-show here — RenderMonitor's two-phase visibility handles it
            // Just mark dcompCommitted = false so windows go through proper show sequence
            for (auto& ctx : g_monitors) {
                if (ctx.hwnd && ctx.enabled) {
                    ctx.dcompCommitted = false;
                    ctx.framesAfterCommit = 0;
                }
            }
            std::cout << "Auto-sleep: overlay needed again, waking" << std::endl;
        }

        // Update shader-active state from current frame's evaluation
        if (anyMonitorNeedsOverlay != g_shaderCorrectionsActive.load(std::memory_order_relaxed)) {
            g_shaderCorrectionsActive.store(anyMonitorNeedsOverlay, std::memory_order_relaxed);
            if (g_gui.hwndMain) PostMessage(g_gui.hwndMain, WM_SHADER_STATE_CHANGED, 0, 0);
        }
    }

    for (auto& ctx : g_monitors) {
        if (ctx.enabled) {
            RenderMonitor(&ctx, fp, frameBufferActive);
            activeCount++;
        }
    }
    // Only stop if ALL monitors have failed
    if (activeCount == 0 && !g_monitors.empty()) {
        std::cerr << "All monitors failed, stopping" << std::endl;
        g_running = false;
    }
}

// ============================================================================
// SECTION: Overlay Window Procedure
// ============================================================================

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_DESTROY:
        if (hwnd == g_mainHwnd) {
            g_running = false;
            PostQuitMessage(0);
        }
        return 0;
    case WM_OVERLAY_HDR_TOGGLED:
        // The HDR hotkey (the GUI thread's: act::OnHotkey) switched a display's HDR mode. On ACM displays HDR->SDR keeps
        // the FP16 format, so the format-change detection does not fire: a delayed reinit re-detects the HDR state
        // once Windows has finished the transition (no render thread blocking). This thread owns the timer's window.
        if (g_overlayWakeEvent) SetEvent(g_overlayWakeEvent);
        SetTimer(hwnd, HDR_REINIT_TIMER_ID, HDR_REINIT_DELAY_MS, nullptr);
        return 0;
    case WM_TIMER:
        if (wParam == HDR_REINIT_TIMER_ID) {
            KillTimer(hwnd, HDR_REINIT_TIMER_ID);
            // Release duplication so render loop re-detects HDR state and reapplies MHC profiles
            for (auto& ctx : g_monitors) {
                if (ctx.duplication) {
                    ctx.duplication->Release();
                    ctx.duplication = nullptr;
                }
                ctx.consecutiveFailures = 0;
            }
            g_lastSuccessfulFrame = std::chrono::steady_clock::now();
            if (g_overlayWakeEvent) SetEvent(g_overlayWakeEvent);
            return 0;
        }
        return 0;
    case WM_DWMCOMPOSITIONCHANGED:
        std::cout << "DWM composition changed, forcing reinit..." << std::endl;
        g_forceReinit.store(true);
        if (g_overlayWakeEvent) SetEvent(g_overlayWakeEvent);
        return 0;
    case WM_WINDOWPOSCHANGING: {
        // If an external window is changing our z-order, trigger TOPMOST reassertion.
        // Ignore our own reasserts: HWND_TOPMOST check catches direct calls,
        // g_selfReassertInProgress catches indirect z-order changes from our analysis/OSD windows.
        WINDOWPOS* wp = reinterpret_cast<WINDOWPOS*>(lParam);
        if (wp && !(wp->flags & SWP_NOZORDER) && wp->hwndInsertAfter != HWND_TOPMOST
            && !g_selfReassertInProgress.load(std::memory_order_acquire)) {
            g_forceTopmostReassert.store(true);
        }
        break;
    }
    case WM_POWERBROADCAST:
        // Handle power events for sleep/wake recovery
        if (wParam == PBT_APMRESUMEAUTOMATIC || wParam == PBT_APMRESUMESUSPEND) {
            std::cout << "System power resume detected, forcing reinit..." << std::endl;
            g_forceReinit.store(true);
            g_forceMhcReapply.store(true);
            // Wake the render thread in case it is auto-sleeping — g_forceReinit is
            // checked AFTER the auto-sleep wait, so without this signal the thread
            // would miss the reinit until the 500ms timeout expires AND fall through.
            if (g_overlayWakeEvent) SetEvent(g_overlayWakeEvent);
        }
        // Handle display power state changes (sleep/wake of monitor only)
        else if (wParam == PBT_POWERSETTINGCHANGE) {
            POWERBROADCAST_SETTING* pbs = reinterpret_cast<POWERBROADCAST_SETTING*>(lParam);
            if (pbs && pbs->PowerSetting == GUID_CONSOLE_DISPLAY_STATE_LOCAL) {
                // 0 = off, 1 = on, 2 = dimmed. The first notification after the registration is the state then
                // (on, at every start): not a wake — nor is a repeat or the way back from dimmed (display_power.h).
                // A time window after the registration used to stand in for that, and a late first notification
                // (a busy start) still read as a wake.
                const DWORD displayState = *reinterpret_cast<DWORD*>(pbs->Data);
                const DisplayPowerEvent ev = g_overlayDisplayPower.OnState(displayState);
                if (ev == DisplayPowerEvent::None) {
                    if (displayState == 1) g_displayOff.store(false);
                } else if (ev == DisplayPowerEvent::Wake) {
                    std::cout << "Display waking from sleep, forcing reinit..." << std::endl;
                    g_displayOff.store(false);
                    g_forceReinit.store(true);
                    g_forceMhcReapply.store(true);
                    if (g_overlayWakeEvent) SetEvent(g_overlayWakeEvent);
                } else if (ev == DisplayPowerEvent::Off) {
                    std::cout << "Display entering sleep mode" << std::endl;
                    g_displayOff.store(true);
                    // Reset watchdog to prevent timeout during display sleep
                    g_lastSuccessfulFrame = std::chrono::steady_clock::now();
                }
            }
        }
        return TRUE;
    }
    return DefWindowProc(hwnd, msg, wParam, lParam);
}

void CleanupMonitorContext(MonitorContext* ctx) {
    // Release D3D resources (keeps hwnd)
    ReleaseMonitorD3DResources(ctx);
    // Also destroy the window for full cleanup
    if (ctx->hwnd) { DestroyWindow(ctx->hwnd); ctx->hwnd = nullptr; }
}
