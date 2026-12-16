// DesktopLUT - framepacer.cpp
// High-precision frame pacer: coarse OS sync + predictive VBlank timing + spin-wait
//
// Three tiers with automatic selection:
//   A: CompositorClock+Predict (Win11+) — VBlank-aligned + measured offset + spin-wait
//   B: DwmFlush+Predict (Win10) — post-composition + DwmTimingInfo + spin-wait
//   C: DwmFlush Only — fallback, current behavior

#include "framepacer.h"
#include "globals.h"
#include "settings.h"
#include "render.h"
#include <dwmapi.h>
#include <avrt.h>
#include <timeapi.h>
#include <intrin.h>
#include <iostream>
#include <iomanip>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <mutex>

#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "avrt.lib")

#ifndef STATUS_GRAPHICS_PRESENT_OCCLUDED
#define STATUS_GRAPHICS_PRESENT_OCCLUDED ((DWORD)0xC01E05A1)
#endif

// ============================================================================
// Helpers
// ============================================================================

static inline double QpcToMs(int64_t ticks, int64_t freq) {
    return (double)ticks * 1000.0 / (double)freq;
}

static inline int64_t MsToQpc(double ms, int64_t freq) {
    return (int64_t)(ms * (double)freq / 1000.0);
}

// Check if two QPC refresh periods represent the same rate (within 0.1% tolerance).
// DWM and DComp can report slightly different periods for the same rate due to
// rounding/measurement differences. Without tolerance, this causes a ping-pong
// reset loop: DWM sets period A, DComp overwrites with B, next frame DWM sees
// "rate change" back to A, etc. — resetting the pacer every 2 frames.
static inline bool IsSameRefreshPeriod(int64_t a, int64_t b) {
    if (a <= 0 || b <= 0) return false;
    int64_t diff = (a > b) ? (a - b) : (b - a);
    int64_t tolerance = (std::max)(a, b) / 1000;  // 0.1%
    if (tolerance < 1) tolerance = 1;
    return diff <= tolerance;
}

// Snap lastVBlankQpc forward to the most recent VBlank at or before 'now'
int64_t SnapVBlankForward(int64_t lastVBlank, int64_t refreshPeriod, int64_t now) {
    if (refreshPeriod <= 0 || lastVBlank > now) return lastVBlank;
    int64_t elapsed = now - lastVBlank;
    int64_t periods = elapsed / refreshPeriod;
    return lastVBlank + periods * refreshPeriod;
}

// ============================================================================
// RecalcRefreshThresholds — precompute refresh-rate-derived values
// ============================================================================

void RecalcRefreshThresholds(FramePacer* fp) {
    fp->refreshPeriodMs = (float)QpcToMs(fp->qpcRefreshPeriod, fp->qpcFrequency);
    fp->minSpinBudgetMs = (std::max)(fp->refreshPeriodMs * 0.06f, 0.3f);
    fp->safetyValveMs = (std::max)(fp->refreshPeriodMs - 2.0f, 3.0f);
    fp->outlierFloorMs = (std::max)(fp->refreshPeriodMs * 0.5f, 4.0f);
    fp->offsetClampMaxMs = (std::min)(fp->refreshPeriodMs * 0.7f, 12.0f);
    // Cadence lock thresholds (scale with refresh period)
    // lockJitterMs: 16-sample rolling buffer spread must be below this to enter lock
    //   At 48Hz: max(0.7, 20.9*0.07) = 1.46ms; at 60Hz: 1.17ms; at 240Hz: 0.7ms
    fp->lockJitterMs = (std::max)(0.7f, fp->refreshPeriodMs * 0.07f);
    // lockDivergence: shadow EMA drift from locked offset to trigger unlock.
    // Two thresholds: relaxed for buffer mode (offset only affects DD acquisition),
    // tight for direct mode (offset affects present timing relative to DWM).
    // Shadow uses half-alpha when locked, further reducing noise sensitivity.
    //   Buffer  @ 48Hz: max(1.0, 20.9*0.06) = 1.25ms  (relaxed — DD timing only)
    //   Direct  @ 48Hz: max(0.5, 20.9*0.035) = 0.73ms  (tight — DWM pickup critical)
    fp->lockDivergenceBufferMs = (std::max)(1.0f, fp->refreshPeriodMs * 0.06f);
    fp->lockDivergenceDirectMs = (std::max)(0.5f, fp->refreshPeriodMs * 0.035f);
    // Bias correction: EMA above rolling min by this threshold triggers nudge
    // At 48Hz: max(0.5, 20.9*0.06) = 1.25ms; at 60Hz: 1.0ms; at 120Hz: 0.5ms; at 240Hz: 0.5ms
    fp->biasThresholdMs = (std::max)(0.5f, fp->refreshPeriodMs * 0.06f);
}

// ============================================================================
// InitFramePacer
// ============================================================================

void InitFramePacer(FramePacer* fp) {
    // Cache QPC frequency
    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    fp->qpcFrequency = freq.QuadPart;

    // Query DWM composition timing info
    DWM_TIMING_INFO ti = {};
    ti.cbSize = sizeof(ti);
    bool hasDwmTiming = SUCCEEDED(DwmGetCompositionTimingInfo(NULL, &ti)) && ti.qpcRefreshPeriod > 0;

    if (hasDwmTiming) {
        fp->qpcRefreshPeriod = ti.qpcRefreshPeriod;
        fp->lastVBlankQpc = ti.qpcVBlank;
        double refreshMs = QpcToMs(ti.qpcRefreshPeriod, fp->qpcFrequency);
        double refreshHz = 1000.0 / refreshMs;
        std::cout << "Frame pacer: DWM refresh period = " << std::fixed << std::setprecision(3)
                  << refreshMs << " ms (" << std::setprecision(1) << refreshHz << " Hz)" << std::endl;
    }

    // Strategy selection
    if (!g_framePacerEnabled.load()) {
        fp->strategy = FramePacerStrategy::DwmFlushOnly;
    } else if (g_pfnWaitForCompositorClock && hasDwmTiming) {
        fp->strategy = FramePacerStrategy::CompositorClockPredictive;
    } else if (hasDwmTiming) {
        fp->strategy = FramePacerStrategy::DwmFlushPredictive;
    } else {
        fp->strategy = FramePacerStrategy::DwmFlushOnly;
    }

    const char* strategyNames[] = { "CompositorClock+Predict", "DwmFlush+Predict", "DwmFlush Only" };
    std::cout << "Frame pacer: strategy = " << strategyNames[(int)fp->strategy] << std::endl;

    // MMCSS: boost thread priority for audio-class scheduling
    if (fp->strategy != FramePacerStrategy::DwmFlushOnly) {
        fp->mmcssTaskIndex = 0;
        fp->mmcssHandle = AvSetMmThreadCharacteristicsW(L"Pro Audio", &fp->mmcssTaskIndex);
        if (fp->mmcssHandle) {
            AvSetMmThreadPriority(fp->mmcssHandle, AVRT_PRIORITY_CRITICAL);
            std::cout << "Frame pacer: MMCSS 'Pro Audio' priority active" << std::endl;
        } else {
            std::cout << "Frame pacer: MMCSS unavailable (error " << GetLastError() << ")" << std::endl;
        }
    }

    // Request 1ms timer resolution for coarse sleep phase
    if (fp->strategy != FramePacerStrategy::DwmFlushOnly) {
        timeBeginPeriod(1);
    }

    // Create high-resolution waitable timer (Win10 1803+)
    if (fp->strategy != FramePacerStrategy::DwmFlushOnly) {
        fp->highResTimer = CreateWaitableTimerExW(
            nullptr, nullptr,
            CREATE_WAITABLE_TIMER_HIGH_RESOLUTION | CREATE_WAITABLE_TIMER_MANUAL_RESET,
            TIMER_ALL_ACCESS);
        if (fp->highResTimer) {
            std::cout << "Frame pacer: high-resolution waitable timer available" << std::endl;
        } else {
            std::cout << "Frame pacer: high-res timer unavailable, using Sleep() fallback" << std::endl;
        }
    }

    // Initialize timing state
    fp->compositionOffsetMs = 4.0f;  // Initial estimate
    fp->offsetSampleCount = 0;
    fp->sleepOvershootEma = 0.5f;
    fp->consecutiveOutliers = 0;
    fp->droppedFrameCount = 0;

    // Cadence lock state
    fp->cadenceLockState = CadenceLockState::Unlocked;
    fp->lockedOffset = 0.0f;
    fp->shadowEmaOffset = 4.0f;
    fp->stableFrameCount = 0;
    fp->rollingMinIndex = 0;
    fp->rollingMinCount = 0;
    fp->biasAboveMinCount = 0;
    fp->consecutiveAcquireTimeouts = 0;

    // Variance-adaptive EMA
    fp->varianceEma = 0.5f;
    fp->currentAlpha = 0.125f;

    // DComp stats
    fp->hasDCompStats = (g_pfnDCompGetFrameId != nullptr && g_pfnDCompGetStatistics != nullptr);
    fp->dcompDroppedFrames = 0;
    fp->dcompFrameDropThisCycle = false;
    fp->lastCompletedFrameId = 0;
    fp->dcompFramePeriod = 0;
    if (fp->hasDCompStats) {
        std::cout << "Frame pacer: DComp frame statistics enabled" << std::endl;
    }

    // Precompute refresh-rate-derived thresholds
    if (fp->qpcRefreshPeriod > 0) {
        RecalcRefreshThresholds(fp);
    }

    // Open CSV log file if enabled (wide path for non-ASCII exe directories)
    if (g_framePacerLogEnabled.load()) {
        std::wstring csvPath = GetIniPath();
        auto slash = csvPath.find_last_of(L"\\/");
        if (slash != std::wstring::npos) csvPath = csvPath.substr(0, slash + 1);
        csvPath += L"framepacer.csv";
        _wfopen_s(&fp->logFile, csvPath.c_str(), L"w");
        if (fp->logFile) {
            fprintf(fp->logFile,
                "frame,measured,ema,shadow,locked,state,divergence,threshold,spread,stable,alpha,var,buffer,drops,dwm_drops,idle_ms,outlier\n");
            std::cout << "Frame pacer: CSV log enabled (framepacer.csv)" << std::endl;
        }
    }

    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    fp->lastFrameQpc = now.QuadPart;
    fp->lastFrameTargetQpc = now.QuadPart;
}

// Forward declaration for cleanup/reset paths
static void ClearDCompTargetStats();

// ============================================================================
// CleanupFramePacer
// ============================================================================

void CleanupFramePacer(FramePacer* fp) {
    if (fp->highResTimer) {
        CloseHandle(fp->highResTimer);
        fp->highResTimer = nullptr;
    }

    if (fp->mmcssHandle) {
        AvRevertMmThreadCharacteristics(fp->mmcssHandle);
        fp->mmcssHandle = nullptr;
    }

    if (fp->strategy != FramePacerStrategy::DwmFlushOnly) {
        timeEndPeriod(1);
    }

    if (fp->logFile) {
        fclose(fp->logFile);
        fp->logFile = nullptr;
        std::cout << "Frame pacer: CSV log closed" << std::endl;
    }
    ClearDCompTargetStats();
}

// ============================================================================
// HybridWaitUntil — sleep then spin to target QPC
// ============================================================================

static void HybridWaitUntil(FramePacer* fp, int64_t targetQpc) {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);

    double remainingMs = QpcToMs(targetQpc - now.QuadPart, fp->qpcFrequency);
    if (remainingMs <= 0.0) return;

    fp->lastSleepMs = 0.0f;
    fp->lastSpinWaitMs = 0.0f;

    // Phase 1: Coarse sleep — adaptive margin based on measured timer precision
    // Use 2.5x overshoot EMA (covers tail of distribution) + base margin,
    // but never less than the refresh-rate-proportional floor
    double spinBudget = (std::max)((double)fp->sleepOvershootEma * 2.5 + 0.2,
                                   (double)fp->minSpinBudgetMs);
    if (remainingMs > (spinBudget + 0.5) && g_framePacerSpinWait.load()) {
        double sleepMs = remainingMs - spinBudget;

        LARGE_INTEGER sleepStart;
        QueryPerformanceCounter(&sleepStart);

        if (fp->highResTimer) {
            // High-res timer: 100ns units, negative = relative
            LARGE_INTEGER dueTime;
            dueTime.QuadPart = -(int64_t)(sleepMs * 10000.0);
            if (SetWaitableTimer(fp->highResTimer, &dueTime, 0, nullptr, nullptr, FALSE)) {
                WaitForSingleObject(fp->highResTimer, (DWORD)(sleepMs + 5.0));
            }
        } else {
            Sleep((DWORD)sleepMs);
        }

        LARGE_INTEGER sleepEnd;
        QueryPerformanceCounter(&sleepEnd);
        double actualSleepMs = QpcToMs(sleepEnd.QuadPart - sleepStart.QuadPart, fp->qpcFrequency);
        fp->lastSleepMs = (float)actualSleepMs;

        // Track sleep overshoot with EMA
        double overshoot = actualSleepMs - sleepMs;
        fp->sleepOvershootEma = fp->sleepOvershootEma * 0.8f + (float)overshoot * 0.2f;
        if (fp->sleepOvershootEma < 0.0f) fp->sleepOvershootEma = 0.0f;
    } else if (!g_framePacerSpinWait.load()) {
        // Spin-wait disabled: use high-res timer for better precision than Sleep()
        if (remainingMs > 0.5) {
            if (fp->highResTimer) {
                LARGE_INTEGER dueTime;
                dueTime.QuadPart = -(int64_t)((remainingMs - 0.3) * 10000.0);
                if (SetWaitableTimer(fp->highResTimer, &dueTime, 0, nullptr, nullptr, FALSE)) {
                    WaitForSingleObject(fp->highResTimer, (DWORD)(remainingMs + 5.0));
                }
            } else if (remainingMs > 1.0) {
                Sleep((DWORD)(remainingMs - 0.5));
            }
        }
        return;
    }

    // Phase 2: QPC spin-wait with _mm_pause() (reduces power, avoids memory bus contention)
    LARGE_INTEGER spinStart;
    QueryPerformanceCounter(&spinStart);

    while (true) {
        QueryPerformanceCounter(&now);
        if (now.QuadPart >= targetQpc) break;
        _mm_pause();
    }

    fp->lastSpinWaitMs = (float)QpcToMs(now.QuadPart - spinStart.QuadPart, fp->qpcFrequency);
}

// ============================================================================
// RefreshDwmTimingInfo — update refresh period and VBlank QPC
// ============================================================================

static bool RefreshDwmTimingInfo(FramePacer* fp) {
    DWM_TIMING_INFO ti = {};
    ti.cbSize = sizeof(ti);
    if (SUCCEEDED(DwmGetCompositionTimingInfo(NULL, &ti)) && ti.qpcRefreshPeriod > 0) {
        bool rateChanged = !IsSameRefreshPeriod(fp->qpcRefreshPeriod, ti.qpcRefreshPeriod);
        fp->qpcRefreshPeriod = ti.qpcRefreshPeriod;
        fp->lastVBlankQpc = ti.qpcVBlank;
        if (rateChanged) {
            RecalcRefreshThresholds(fp);
            char buf[64];
            snprintf(buf, sizeof(buf), "rate change to %.1f Hz",
                     1000.0 / QpcToMs(ti.qpcRefreshPeriod, fp->qpcFrequency));
            ResetFramePacerState(fp, buf);
        }
        return true;
    }
    return false;
}

// ============================================================================
// RecordJitter — update rolling jitter metric
// ============================================================================

static void RecordJitter(FramePacer* fp, float jitterMs) {
    fp->jitterHistory[fp->jitterIndex] = jitterMs;
    fp->jitterIndex = (fp->jitterIndex + 1) % 64;
    if (fp->jitterCount < 64) fp->jitterCount++;

    // Compute rolling std dev
    float sum = 0.0f;
    for (int i = 0; i < fp->jitterCount; i++) sum += fp->jitterHistory[i];
    float mean = sum / fp->jitterCount;
    float varSum = 0.0f;
    for (int i = 0; i < fp->jitterCount; i++) {
        float d = fp->jitterHistory[i] - mean;
        varSum += d * d;
    }
    fp->syncJitterMs = sqrtf(varSum / fp->jitterCount);
}

// ============================================================================
// QueryDCompFrameStats — ground-truth frame period, frame ID, and per-target refreshCount
// ============================================================================

namespace {
struct DCompTargetRefreshEntry {
    LUID adapterLuid = {};
    UINT vidPnSourceId = 0;
    UINT vidPnTargetId = 0;
    uint32_t lastRawRefresh32 = 0;
    uint64_t refreshCount64 = 0;
    uint64_t vblankDuration = 0;
    int64_t sampleQpc = 0;
};
std::atomic<int> g_dcompTargetStatsConsumers{ 0 };
std::mutex g_dcompTargetStatsMutex;
constexpr int kMaxDCompTargetStats = 16;
DCompTargetRefreshEntry g_dcompTargetStats[kMaxDCompTargetStats] = {};
int g_dcompTargetStatsCount = 0;
}  // namespace

static void ClearDCompTargetStats() {
    std::lock_guard<std::mutex> lk(g_dcompTargetStatsMutex);
    g_dcompTargetStatsCount = 0;
}

void RegisterDCompTargetStatsConsumer() {
    g_dcompTargetStatsConsumers.fetch_add(1, std::memory_order_acq_rel);
}

void UnregisterDCompTargetStatsConsumer() {
    const int prev = g_dcompTargetStatsConsumers.fetch_sub(1, std::memory_order_acq_rel);
    if (prev <= 1) {
        if (prev < 1) g_dcompTargetStatsConsumers.store(0, std::memory_order_release);
        ClearDCompTargetStats();
    }
}

bool GetDCompTargetRefreshCount(LUID displayAdapterLuid, UINT vidPnSourceId, UINT vidPnTargetId,
                                uint64_t& outRefreshCount, uint64_t& outVblankDuration,
                                bool matchAnyTarget) {
    LARGE_INTEGER nowQpc = {}, freq = {};
    QueryPerformanceCounter(&nowQpc);
    QueryPerformanceFrequency(&freq);
    const int64_t maxAgeQpc = (freq.QuadPart > 0) ? (freq.QuadPart * 2) : 0; // stale after 2 s (e.g. unplugged target)
    std::lock_guard<std::mutex> lk(g_dcompTargetStatsMutex);
    for (int i = 0; i < g_dcompTargetStatsCount; i++) {
        const auto& e = g_dcompTargetStats[i];
        if (e.adapterLuid.LowPart == displayAdapterLuid.LowPart &&
            e.adapterLuid.HighPart == displayAdapterLuid.HighPart &&
            e.vidPnSourceId == vidPnSourceId &&
            (matchAnyTarget || e.vidPnTargetId == vidPnTargetId)) {
            if (maxAgeQpc > 0 && (e.sampleQpc <= 0 || (nowQpc.QuadPart - e.sampleQpc) > maxAgeQpc))
                return false;
            outRefreshCount = e.refreshCount64;
            outVblankDuration = e.vblankDuration;
            return true;
        }
    }
    return false;
}

int GetDCompTargetStatsCount() {
    std::lock_guard<std::mutex> lk(g_dcompTargetStatsMutex);
    return g_dcompTargetStatsCount;
}

static void QueryDCompFrameStats(FramePacer* fp) {
    if (!fp->hasDCompStats) return;

    COMPOSITION_FRAME_ID completedId = 0;
    HRESULT hr = g_pfnDCompGetFrameId(COMPOSITION_FRAME_ID_COMPLETED, &completedId);
    if (FAILED(hr) || completedId == 0) return;

    // Default hot path passes 0 targets so frame-drop detection never incurs per-target DComp overhead
    // and can never be skipped by a target-list query failure.
    COMPOSITION_FRAME_STATS frameStats = {};
    hr = g_pfnDCompGetStatistics(completedId, &frameStats, 0, nullptr, nullptr);
    if (FAILED(hr)) return;

    // Opt-in per-display hardware scanout refreshCount & vblankDuration (active only when a consumer registered).
    if (g_pfnDCompGetTargetStatistics != nullptr &&
        g_dcompTargetStatsConsumers.load(std::memory_order_acquire) > 0) {
        COMPOSITION_TARGET_ID targets[kMaxDCompTargetStats] = {};
        UINT targetCount = 0;
        COMPOSITION_FRAME_STATS unusedStats = {};
        if (SUCCEEDED(g_pfnDCompGetStatistics(completedId, &unusedStats, (UINT)kMaxDCompTargetStats,
                                              targets, &targetCount)) && targetCount > 0) {
            const UINT count = (targetCount > (UINT)kMaxDCompTargetStats) ? (UINT)kMaxDCompTargetStats : targetCount;
            LARGE_INTEGER nowQpc = {};
            QueryPerformanceCounter(&nowQpc);
            std::lock_guard<std::mutex> lk(g_dcompTargetStatsMutex);
            for (UINT i = 0; i < count; i++) {
                COMPOSITION_TARGET_STATS tStats = {};
                if (FAILED(g_pfnDCompGetTargetStatistics(completedId, &targets[i], &tStats))) continue;
                // An unpresented target can report presentedStats.refreshCount == 0; fall back to completedStats.
                const uint32_t raw32 = tStats.presentedStats.refreshCount != 0
                                     ? tStats.presentedStats.refreshCount
                                     : tStats.completedStats.refreshCount;
                if (raw32 == 0) continue;

                // Update existing entry (unwrapping 32-bit UINT refreshCount monotonically to 64-bit) or append.
                int idx = -1;
                for (int j = 0; j < g_dcompTargetStatsCount; j++) {
                    const auto& e = g_dcompTargetStats[j];
                    if (e.adapterLuid.LowPart == targets[i].displayAdapterLuid.LowPart &&
                        e.adapterLuid.HighPart == targets[i].displayAdapterLuid.HighPart &&
                        e.vidPnSourceId == targets[i].vidPnSourceId &&
                        e.vidPnTargetId == targets[i].vidPnTargetId) {
                        idx = j;
                        break;
                    }
                }
                if (idx < 0 && g_dcompTargetStatsCount < kMaxDCompTargetStats) {
                    idx = g_dcompTargetStatsCount++;
                    auto& e = g_dcompTargetStats[idx];
                    e.adapterLuid = targets[i].displayAdapterLuid;
                    e.vidPnSourceId = targets[i].vidPnSourceId;
                    e.vidPnTargetId = targets[i].vidPnTargetId;
                    e.lastRawRefresh32 = raw32;
                    e.refreshCount64 = raw32;
                    e.vblankDuration = tStats.vblankDuration;
                    e.sampleQpc = nowQpc.QuadPart;
                } else if (idx >= 0) {
                    auto& e = g_dcompTargetStats[idx];
                    const uint32_t delta32 = raw32 - e.lastRawRefresh32;
                    // Guard against counter resets or presentedStats->completedStats fallback stepping backwards
                    // (which would otherwise look like a ~4.29B wrap or over-count if rebased). Real 32-bit wrap
                    // has small positive delta32.
                    if (delta32 <= 0x7FFFFFFFu) {
                        e.lastRawRefresh32 = raw32;
                        e.refreshCount64 += (uint64_t)delta32;
                    }
                    e.vblankDuration = tStats.vblankDuration;
                    e.sampleQpc = nowQpc.QuadPart;
                }
            }
        }
    }

    // Detect DWM frame drops via frame ID gaps
    fp->dcompFrameDropThisCycle = (fp->lastCompletedFrameId > 0 && completedId > fp->lastCompletedFrameId + 1);
    if (fp->dcompFrameDropThisCycle) {
        int dropped = (int)(completedId - fp->lastCompletedFrameId - 1);
        fp->dcompDroppedFrames += dropped;
    }

    // Store DComp frame period for diagnostics (not used as authoritative rate —
    // DComp's framePeriod is per-frame actual timing with scheduling jitter, not
    // the nominal rate. DWM's qpcRefreshPeriod tracks rate changes reliably.)
    if (frameStats.framePeriod > 0) {
        fp->dcompFramePeriod = (int64_t)frameStats.framePeriod;
    }

    fp->lastCompletedFrameId = completedId;
}

// ============================================================================
// FramePacerSyncToVBlank — Phase 1: block until VBlank/compositor sync
// ============================================================================

// The compositor clock answered without OCCLUDED, or this strategy cannot observe occlusion at all: the
// secure desktop is gone (recovery re-creates the duplication it cost). A wake event can end a wait
// that is still occluded; the next wait then sets the flag again.
static void ClearCompClockOccluded() {
    if (g_compClockOccluded.exchange(false, std::memory_order_relaxed))
        std::cout << "CompClock no longer occluded: resuming" << std::endl;
}

bool FramePacerSyncToVBlank(FramePacer* fp, HANDLE wakeEvent) {
    LARGE_INTEGER now;

    // Clear DComp frame drop flag at the start of each cycle so all monitors
    // in the current frame see the same drop signal from QueryDCompFrameStats
    fp->dcompFrameDropThisCycle = false;

    switch (fp->strategy) {
    // ── Strategy A: CompositorClock sync ──
    case FramePacerStrategy::CompositorClockPredictive: {
        HANDLE handles[] = { wakeEvent };
        DWORD handleCount = wakeEvent ? 1 : 0;
        DWORD result = g_pfnWaitForCompositorClock(handleCount,
                                                     handleCount ? handles : nullptr,
                                                     INFINITE);
        if (result == STATUS_GRAPHICS_PRESENT_OCCLUDED) {
            if (!g_compClockOccluded.exchange(true, std::memory_order_relaxed))
                std::cout << "CompClock OCCLUDED: pausing until the clock is no longer occluded" << std::endl;
            Sleep(100);
            g_lastSuccessfulFrame = std::chrono::steady_clock::now();
            return false;
        }
        ClearCompClockOccluded();
        // Wake event fired (auto-sleep/reinit) or VBlank — proceed with current QPC.
        // Note: if wake event fired, vblankWakeQpc will be slightly off-VBlank, but
        // re-waiting for the next VBlank halves frame rate (was causing 30fps at 60Hz).

        if (g_displayOff.load(std::memory_order_relaxed) || g_sessionLocked.load(std::memory_order_relaxed)) {
            Sleep(100);
            g_lastSuccessfulFrame = std::chrono::steady_clock::now();
            return false;
        }

        QueryPerformanceCounter(&now);
        RefreshDwmTimingInfo(fp);
        QueryDCompFrameStats(fp);
        fp->vblankWakeQpc = now.QuadPart;
        return true;
    }

    // ── Strategy B: DwmFlush sync ──
    case FramePacerStrategy::DwmFlushPredictive: {
        if (FAILED(DwmFlush())) { Sleep(1); }
        ClearCompClockOccluded();   // no clock here: a fallback from A must not leave it set

        if (g_displayOff.load(std::memory_order_relaxed) || g_sessionLocked.load(std::memory_order_relaxed)) {
            Sleep(100);
            g_lastSuccessfulFrame = std::chrono::steady_clock::now();
            return false;
        }

        QueryPerformanceCounter(&now);
        RefreshDwmTimingInfo(fp);
        QueryDCompFrameStats(fp);
        fp->vblankWakeQpc = now.QuadPart;
        return true;
    }

    // ── Strategy C: DwmFlush Only (legacy fallback) ──
    case FramePacerStrategy::DwmFlushOnly:
    default: {
        if (g_pfnWaitForCompositorClock) {
            HANDLE handles[] = { wakeEvent };
            DWORD handleCount = wakeEvent ? 1 : 0;
            DWORD result = g_pfnWaitForCompositorClock(handleCount,
                                                         handleCount ? handles : nullptr,
                                                         INFINITE);
            if (result == STATUS_GRAPHICS_PRESENT_OCCLUDED) {
                if (!g_compClockOccluded.exchange(true, std::memory_order_relaxed))
                    std::cout << "CompClock OCCLUDED: pausing until the clock is no longer occluded" << std::endl;
                Sleep(100);
                g_lastSuccessfulFrame = std::chrono::steady_clock::now();
                return false;
            }
            ClearCompClockOccluded();
        } else {
            if (FAILED(DwmFlush())) { Sleep(1); }
            ClearCompClockOccluded();
        }

        if (g_displayOff.load(std::memory_order_relaxed) || g_sessionLocked.load(std::memory_order_relaxed)) {
            Sleep(100);
            g_lastSuccessfulFrame = std::chrono::steady_clock::now();
            return false;
        }

        QueryPerformanceCounter(&now);
        fp->vblankWakeQpc = now.QuadPart;
        return true;
    }
    }
}

// ============================================================================
// FramePacerWaitForDDReady — Phase 2: prediction wait for DD readiness
// ============================================================================

void FramePacerWaitForDDReady(FramePacer* fp) {
    switch (fp->strategy) {
    // ── Strategy A: CompositorClock prediction ──
    case FramePacerStrategy::CompositorClockPredictive: {
        // CompClock wakes at VBlank so vblankWakeQpc IS the VBlank reference
        float activeOffset = (fp->cadenceLockState == CadenceLockState::Locked)
            ? fp->lockedOffset : fp->compositionOffsetMs;
        int64_t offsetTicks = MsToQpc(activeOffset, fp->qpcFrequency);
        int64_t targetQpc = fp->vblankWakeQpc + offsetTicks;

        int64_t maxWait = MsToQpc(fp->safetyValveMs, fp->qpcFrequency);
        if (offsetTicks > maxWait) {
            targetQpc = fp->vblankWakeQpc + maxWait;
        }

        // HybridWaitUntil handles both SpinWait=On (coarse sleep + spin) and SpinWait=Off
        // (high-res waitable timer without spinning).
        HybridWaitUntil(fp, targetQpc);

        LARGE_INTEGER afterWait;
        QueryPerformanceCounter(&afterWait);
        if (fp->lastFrameTargetQpc > 0) {
            int64_t actualInterval = afterWait.QuadPart - fp->lastFrameQpc;
            double actualMs = QpcToMs(actualInterval, fp->qpcFrequency);
            double expectedMs = QpcToMs(fp->qpcRefreshPeriod, fp->qpcFrequency);
            float jitterMs = (float)fabs(actualMs - expectedMs);
            if (actualMs < expectedMs * 1.8)
                RecordJitter(fp, jitterMs);
        }
        fp->lastFrameTargetQpc = targetQpc;
        fp->lastFrameQpc = afterWait.QuadPart;
        return;
    }

    // ── Strategy B: DwmFlush prediction ──
    case FramePacerStrategy::DwmFlushPredictive: {
        // Snap lastVBlankQpc forward to most recent, then add active offset
        float activeOffset = (fp->cadenceLockState == CadenceLockState::Locked)
            ? fp->lockedOffset : fp->compositionOffsetMs;
        int64_t recentVBlank = SnapVBlankForward(fp->lastVBlankQpc, fp->qpcRefreshPeriod, fp->vblankWakeQpc);
        int64_t offsetTicks = MsToQpc(activeOffset, fp->qpcFrequency);
        int64_t targetQpc = recentVBlank + offsetTicks;

        int64_t maxWait = MsToQpc(fp->safetyValveMs, fp->qpcFrequency);
        if (targetQpc - fp->vblankWakeQpc > maxWait) {
            targetQpc = fp->vblankWakeQpc + maxWait;
        }

        if (fp->vblankWakeQpc >= targetQpc) {
            // Already past predicted DD-ready — good, less wait needed
        } else {
            HybridWaitUntil(fp, targetQpc);
        }

        LARGE_INTEGER afterWait;
        QueryPerformanceCounter(&afterWait);
        if (fp->lastFrameTargetQpc > 0) {
            int64_t actualInterval = afterWait.QuadPart - fp->lastFrameQpc;
            double actualMs = QpcToMs(actualInterval, fp->qpcFrequency);
            double expectedMs = QpcToMs(fp->qpcRefreshPeriod, fp->qpcFrequency);
            float jitterMs = (float)fabs(actualMs - expectedMs);
            if (actualMs < expectedMs * 1.8)
                RecordJitter(fp, jitterMs);
        }
        fp->lastFrameTargetQpc = targetQpc;
        fp->lastFrameQpc = afterWait.QuadPart;
        return;
    }

    // ── Strategy C: No prediction (legacy) ──
    case FramePacerStrategy::DwmFlushOnly:
    default: {
        if (fp->lastFrameQpc > 0) {
            int64_t interval = fp->vblankWakeQpc - fp->lastFrameQpc;
            double intervalMs = QpcToMs(interval, fp->qpcFrequency);
            double expectedMs = fp->qpcRefreshPeriod > 0
                ? QpcToMs(fp->qpcRefreshPeriod, fp->qpcFrequency) : 16.667;
            float jitterMs = (float)fabs(intervalMs - expectedMs);
            RecordJitter(fp, jitterMs);
        }
        fp->lastFrameQpc = fp->vblankWakeQpc;
        return;
    }
    }
}

// ============================================================================
// FramePacerWaitForNextFrame — combined Phase 1 + Phase 2 (non-buffer mode)
// ============================================================================

bool FramePacerWaitForNextFrame(FramePacer* fp, HANDLE wakeEvent) {
    if (!FramePacerSyncToVBlank(fp, wakeEvent)) return false;
    FramePacerWaitForDDReady(fp);
    return true;
}

// ============================================================================
// FramePacerRecordAcquisition — called after successful AcquireNextFrame
// ============================================================================

void FramePacerRecordAcquisition(FramePacer* fp, int64_t preAcquireQpc, bool wasBlockingFallback, int64_t lastPresentTime) {
    if (fp->strategy == FramePacerStrategy::DwmFlushOnly) return;
    if (fp->qpcRefreshPeriod <= 0) return;

    // Measurement point selection (best → fallback):
    //   1. lastPresentTime  — exact QPC from DXGI_OUTDUPL_FRAME_INFO.LastPresentTime; set by DWM
    //                         when it finishes compositing.  Removes thread-scheduling latency
    //                         between DD-ready and our AcquireNextFrame call entirely.
    //                         Zero on cursor-only frames — must fall back.
    //   2. preAcquireQpc    — QPC taken just before AcquireNextFrame(0); still better than
    //                         measuring after because it excludes DD driver overhead.
    //   3. current QPC      — last resort when neither is provided.
    int64_t measureQpc;
    if (lastPresentTime > 0) {
        measureQpc = lastPresentTime;
    } else if (preAcquireQpc > 0) {
        measureQpc = preAcquireQpc;
    } else {
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        measureQpc = now.QuadPart;
    }

    // Determine which VBlank produced this frame
    int64_t predictedVBlank = SnapVBlankForward(fp->lastVBlankQpc, fp->qpcRefreshPeriod, measureQpc);
    double measuredOffsetMs = QpcToMs(measureQpc - predictedVBlank, fp->qpcFrequency);

    // Reject negative offsets
    if (measuredOffsetMs < 0.0) measuredOffsetMs = 0.0;

    // Active EMA reference: use locked offset when locked, live EMA when unlocked
    float activeOffset = (fp->cadenceLockState == CadenceLockState::Locked)
        ? fp->lockedOffset : fp->compositionOffsetMs;

    // Outlier detection: three checks, any triggers rejection.
    // All gated on offsetSampleCount >= 7 to allow initial convergence.
    // 1. DComp frame ID gap — DWM skipped a compositor cycle. The drop happened in a
    //    PREVIOUS cycle; the current frame's lastPresentTime is from a composition that
    //    completed normally, so the offset measurement is often valid. Still reject after
    //    convergence because the gap can shift SnapVBlankForward's baseline.
    // 2. High outlier: measured > 2× active offset (DWM frame drop)
    // 3. Low outlier: measured < 0.5ms (repeat frames where lastPresentTime=0 —
    //    e.g. 24fps 2:2 cadence at 48Hz — fallback to preAcquireQpc is unreliable)
    float outlierThreshold = (std::max)(activeOffset * 2.0f, fp->outlierFloorMs);
    bool isOutlier = false;
    if (fp->offsetSampleCount >= 7 && fp->dcompFrameDropThisCycle) {
        isOutlier = true;
    }
    if (!isOutlier && fp->offsetSampleCount >= 7 && (float)measuredOffsetMs > outlierThreshold) {
        isOutlier = true;
    }
    if (!isOutlier && fp->offsetSampleCount >= 7 && (float)measuredOffsetMs < 0.5f) {
        isOutlier = true;
    }

    if (isOutlier) {
        fp->consecutiveOutliers++;

        // If we get many consecutive outliers, the baseline has genuinely shifted
        if (fp->consecutiveOutliers > 20) {
            const float clampedOffset = (std::min)((std::max)((float)measuredOffsetMs, 1.0f), fp->offsetClampMaxMs);
            fp->offsetSampleCount = 0;
            fp->compositionOffsetMs = clampedOffset;
            fp->shadowEmaOffset = clampedOffset;
            fp->consecutiveOutliers = 0;
            fp->varianceEma = 0.5f;
            fp->rollingMinCount = 0;
            fp->rollingMinIndex = 0;
            fp->biasAboveMinCount = 0;
            fp->consecutiveBlockingFallbacks = 0;
            // Force unlock on baseline shift
            if (fp->cadenceLockState == CadenceLockState::Locked) {
                fp->cadenceLockState = CadenceLockState::Unlocked;
                fp->compositionOffsetMs = fp->shadowEmaOffset;
                fp->stableFrameCount = 0;
                std::cout << "Frame pacer: cadence UNLOCK (baseline shift)" << std::endl;
            }
        }

        // Log outlier frames to CSV (normally skipped — invisible outliers made debugging impossible)
        if (fp->logFile) {
            // Determine outlier reason: D=DComp frame drop, H=high outlier, L=low outlier
            char reason = 'D';
            if (!fp->dcompFrameDropThisCycle) {
                reason = ((float)measuredOffsetMs < 0.5f) ? 'L' : 'H';
            }
            float divergence = fabsf(fp->shadowEmaOffset - fp->lockedOffset);
            float spread = -1.0f;
            if (fp->rollingMinCount >= 16) {
                float bufMin = fp->rollingMinBuffer[0], bufMax = fp->rollingMinBuffer[0];
                for (int i = 1; i < 16; i++) {
                    if (fp->rollingMinBuffer[i] < bufMin) bufMin = fp->rollingMinBuffer[i];
                    if (fp->rollingMinBuffer[i] > bufMax) bufMax = fp->rollingMinBuffer[i];
                }
                spread = bufMax - bufMin;
            }
            float outDivergence = fp->bufferActive
                ? fp->lockDivergenceBufferMs : fp->lockDivergenceDirectMs;
            fprintf(fp->logFile, "%d,%.3f,%.3f,%.3f,%.3f,%c,%.3f,%.3f,%.3f,%d,%.4f,%.4f,%d,%d,%d,%lu,%c\n",
                    fp->offsetSampleCount,
                    (float)measuredOffsetMs,
                    fp->compositionOffsetMs,
                    fp->shadowEmaOffset,
                    fp->lockedOffset,
                    (fp->cadenceLockState == CadenceLockState::Locked) ? 'L' : 'U',
                    divergence,
                    outDivergence,
                    spread,
                    fp->stableFrameCount,
                    fp->currentAlpha,
                    fp->varianceEma,
                    fp->bufferActive ? 1 : 0,
                    fp->droppedFrameCount,
                    fp->dcompDroppedFrames,
                    fp->lastIdleMs,
                    reason);
        }
        return;
    }

    // Good sample — reset outlier and acquire timeout counters
    fp->consecutiveOutliers = 0;
    fp->consecutiveAcquireTimeouts = 0;

    // Near-miss tracking: when AcquireNextFrame(0) fails but blocking fallback catches
    // the frame, the pacer was slightly early. Track consecutive near-misses and nudge
    // the EMA up gently. This replaces the old QPC re-take approach which created a
    // positive feedback loop: inflated measurements → higher EMA → more near-misses →
    // more inflation → eventually missing ~1 frame per 33 cycles at non-standard rates.
    if (wasBlockingFallback) {
        fp->consecutiveBlockingFallbacks++;
        if (fp->consecutiveBlockingFallbacks >= 4 && fp->cadenceLockState != CadenceLockState::Locked) {
            fp->compositionOffsetMs = (std::min)(fp->compositionOffsetMs + 0.15f, fp->offsetClampMaxMs);
            fp->shadowEmaOffset = (std::min)(fp->shadowEmaOffset + 0.15f, fp->offsetClampMaxMs);
            fp->consecutiveBlockingFallbacks = 0;
        }
    } else {
        fp->consecutiveBlockingFallbacks = 0;
    }

    // Variance-adaptive EMA: alpha adapts to prediction error
    if (fp->offsetSampleCount < 1000) fp->offsetSampleCount++;
    float alpha;
    if (fp->offsetSampleCount <= 7) {
        alpha = 1.0f / fp->offsetSampleCount;  // Fast convergence for initial samples
    } else {
        // Track squared prediction error with EMA
        float error = (float)measuredOffsetMs - fp->compositionOffsetMs;
        fp->varianceEma = fp->varianceEma * 0.9f + error * error * 0.1f;

        // Map variance to alpha:
        //   variance ~0   -> alpha ~0.08 (38-sample window, very stable)
        //   variance ~0.5 -> alpha ~0.14 (13-sample window, moderate)
        //   variance ~2.0 -> alpha ~0.18 (10-sample window, responsive)
        float varianceFactor = fp->varianceEma / (fp->varianceEma + 0.5f);
        alpha = 0.08f + 0.12f * varianceFactor;
    }
    fp->currentAlpha = alpha;  // Store for diagnostics

    // Always update the live EMA
    fp->compositionOffsetMs = fp->compositionOffsetMs * (1.0f - alpha) + (float)measuredOffsetMs * alpha;

    // Clamp to sane range
    if (fp->compositionOffsetMs < 1.0f) fp->compositionOffsetMs = 1.0f;
    if (fp->compositionOffsetMs > fp->offsetClampMaxMs) fp->compositionOffsetMs = fp->offsetClampMaxMs;

    // Also update shadow EMA (tracks independently while locked).
    // Use half alpha when locked: shadow should be sluggish so transient offset
    // wander doesn't trigger false unlocks. Only sustained baseline shifts accumulate.
    float shadowAlpha = (fp->cadenceLockState == CadenceLockState::Locked) ? alpha * 0.5f : alpha;
    fp->shadowEmaOffset = fp->shadowEmaOffset * (1.0f - shadowAlpha) + (float)measuredOffsetMs * shadowAlpha;
    if (fp->shadowEmaOffset < 1.0f) fp->shadowEmaOffset = 1.0f;
    if (fp->shadowEmaOffset > fp->offsetClampMaxMs) fp->shadowEmaOffset = fp->offsetClampMaxMs;

    // Update rolling minimum buffer (for bias correction, unlocked only)
    fp->rollingMinBuffer[fp->rollingMinIndex] = (float)measuredOffsetMs;
    fp->rollingMinIndex = (fp->rollingMinIndex + 1) % 16;
    if (fp->rollingMinCount < 16) fp->rollingMinCount++;

    // ── Cadence lock state machine ──

    // Compute rolling buffer spread for both lock qualification and logging
    float spread = -1.0f;
    if (fp->rollingMinCount >= 16) {
        float bufMin = fp->rollingMinBuffer[0], bufMax = fp->rollingMinBuffer[0];
        for (int i = 1; i < 16; i++) {
            if (fp->rollingMinBuffer[i] < bufMin) bufMin = fp->rollingMinBuffer[i];
            if (fp->rollingMinBuffer[i] > bufMax) bufMax = fp->rollingMinBuffer[i];
        }
        spread = bufMax - bufMin;
    }

    // Select divergence threshold based on buffer mode:
    // Buffer active: offset only affects DD acquisition timing (relaxed)
    // Buffer inactive: offset affects present timing relative to DWM (tight)
    float activeDivergence = fp->bufferActive
        ? fp->lockDivergenceBufferMs : fp->lockDivergenceDirectMs;

    if (fp->cadenceLockState == CadenceLockState::Unlocked) {
        // Bias correction: track rolling minimum of last 16 samples. If EMA exceeds
        // min by >threshold for 8+ consecutive frames, nudge down by 0.1ms.
        if (fp->rollingMinCount >= 4) {
            float rollingMin = fp->rollingMinBuffer[0];
            for (int i = 1; i < fp->rollingMinCount; i++) {
                if (fp->rollingMinBuffer[i] < rollingMin)
                    rollingMin = fp->rollingMinBuffer[i];
            }
            if (fp->compositionOffsetMs > rollingMin + fp->biasThresholdMs) {
                fp->biasAboveMinCount++;
                if (fp->biasAboveMinCount >= 8) {
                    fp->compositionOffsetMs = (std::max)(fp->compositionOffsetMs - 0.1f, 1.0f);
                    fp->biasAboveMinCount = 0;
                }
            } else {
                fp->biasAboveMinCount = 0;
            }
        }

        // Check for lock qualification using rolling buffer spread
        if (spread >= 0.0f) {
            if (spread < fp->lockJitterMs) {
                fp->stableFrameCount++;
            } else {
                // Decay instead of hard reset — one bad window doesn't wipe all progress
                fp->stableFrameCount = (std::max)(fp->stableFrameCount - 4, 0);
            }
        }

        if (fp->stableFrameCount >= 20 && fp->offsetSampleCount >= 64) {
            fp->cadenceLockState = CadenceLockState::Locked;
            fp->lockedOffset = fp->compositionOffsetMs;
            fp->shadowEmaOffset = fp->compositionOffsetMs;
            std::cout << "Frame pacer: cadence LOCK at " << std::fixed << std::setprecision(2)
                      << fp->lockedOffset << " ms (threshold: " << activeDivergence << " ms)" << std::endl;
        }
    } else {
        // Locked: check for unlock via shadow EMA divergence.
        // Shadow uses half-alpha when locked, reducing noise sensitivity.
        // Threshold adapts to buffer mode (relaxed when buffer active, tight when direct).
        float divergence = fabsf(fp->shadowEmaOffset - fp->lockedOffset);
        if (divergence > activeDivergence) {
            fp->cadenceLockState = CadenceLockState::Unlocked;
            fp->compositionOffsetMs = fp->shadowEmaOffset;
            fp->stableFrameCount = 0;
            fp->biasAboveMinCount = 0;
            std::cout << "Frame pacer: cadence UNLOCK (shadow divergence "
                      << std::fixed << std::setprecision(2) << divergence
                      << " > " << activeDivergence << " ms), EMA = "
                      << fp->compositionOffsetMs << " ms" << std::endl;
        }
    }

    // ── CSV log ──
    if (fp->logFile) {
        float divergence = fabsf(fp->shadowEmaOffset - fp->lockedOffset);
        fprintf(fp->logFile, "%d,%.3f,%.3f,%.3f,%.3f,%c,%.3f,%.3f,%.3f,%d,%.4f,%.4f,%d,%d,%d,%lu,\n",
                fp->offsetSampleCount,
                (float)measuredOffsetMs,
                fp->compositionOffsetMs,
                fp->shadowEmaOffset,
                fp->lockedOffset,
                (fp->cadenceLockState == CadenceLockState::Locked) ? 'L' : 'U',
                divergence,
                activeDivergence,
                spread,
                fp->stableFrameCount,
                fp->currentAlpha,
                fp->varianceEma,
                fp->bufferActive ? 1 : 0,
                fp->droppedFrameCount,
                fp->dcompDroppedFrames,
                fp->lastIdleMs);
    }
}

// ============================================================================
// FramePacerNotifyTimeout — called when AcquireNextFrame(0) returns WAIT_TIMEOUT
// ============================================================================

// ============================================================================
// ResetFramePacerState — reset tracking state after disruptive events
// ============================================================================

void ResetFramePacerState(FramePacer* fp, const char* reason) {
    fp->varianceEma = 0.5f;
    fp->offsetSampleCount = 0;
    fp->stableFrameCount = 0;
    fp->rollingMinCount = 0;
    fp->rollingMinIndex = 0;
    fp->biasAboveMinCount = 0;
    fp->consecutiveAcquireTimeouts = 0;
    fp->consecutiveOutliers = 0;
    fp->consecutiveBlockingFallbacks = 0;
    fp->lastCompletedFrameId = 0;
    fp->dcompFrameDropThisCycle = false;
    ClearDCompTargetStats();
    if (fp->cadenceLockState == CadenceLockState::Locked) {
        fp->cadenceLockState = CadenceLockState::Unlocked;
        fp->compositionOffsetMs = fp->shadowEmaOffset;
        std::cout << "Frame pacer: cadence UNLOCK (" << reason << ")" << std::endl;
    }
}

void FramePacerNotifyTimeout(FramePacer* fp) {
    if (fp->strategy == FramePacerStrategy::DwmFlushOnly) return;
    fp->droppedFrameCount++;

    // Timeouts while locked are ignored — they just mean "no new content" (desktop static,
    // browser between paints, etc.), not "offset is wrong." Shadow EMA divergence in
    // RecordAcquisition handles genuine offset shifts when frames resume.
    if (fp->cadenceLockState == CadenceLockState::Locked) {
        return;
    }

    // Unlocked: timeout-aware upward adjustment.
    // If AcquireNextFrame(0) keeps timing out, the pacer wait target may be too tight.
    fp->consecutiveAcquireTimeouts++;
    if (fp->consecutiveAcquireTimeouts >= 3) {
        fp->compositionOffsetMs = (std::min)(fp->compositionOffsetMs + 0.2f, fp->offsetClampMaxMs);
        fp->consecutiveAcquireTimeouts = 0;
    }
}
