// DesktopLUT - shared/fald_core_governor.cpp — see fald_core_governor.h. Compiled into DesktopLUT.exe, DwmHook.dll and
// the tests. No allocation, no exception: it runs in DWM's present.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "fald_core_governor.h"

#include <d3d11.h>

#include <algorithm>

int g_faldCoreHoldOverride = -1;

const char* FaldCoreGovStateName(FaldCoreGovState s) {
    switch (s) {
    case FaldCoreGovState::Off: return "off";
    case FaldCoreGovState::Running: return "running";
    case FaldCoreGovState::Capped: return "capped";
    case FaldCoreGovState::Forced: return "forced";
    }
    return "off";
}

void FaldCoreGovernor::Configure(bool forced) {
    if (configured_ && forced_ == forced) return;
    configured_ = true;
    forced_ = forced;
    if (enabled_) Restart();
}

void FaldCoreGovernor::SetEnabled(bool on) {
    if (on == enabled_) return;
    enabled_ = on;
    Restart();
}

void FaldCoreGovernor::SetMode(uint64_t modeKey) {
    if (haveMode_ && modeKey == modeKey_) return;
    haveMode_ = true;
    modeKey_ = modeKey;
    if (enabled_) Restart();
}

void FaldCoreGovernor::SetRefreshMs(double ms) {
    refreshMs_ = (ms > 0.0 && ms < 1000.0) ? ms : kDefaultRefreshMs;
}

void FaldCoreGovernor::Restart() {
    nSamples_ = headSamples_ = 0;
    nIntervals_ = headIntervals_ = 0;
    ClearGaps();
    haveLastFrame_ = false;
    haveLastFull_ = false;
    lastGapMs_ = -1.0;
    lastFullSpacingMs_ = 0.0;
    hardRun_ = 0;
    spacingMs_ = capP90Us_ = 0.0;
    haveStateChange_ = false;   // a fresh measure: no dwell
    const FaldCoreGovState s = !enabled_ ? FaldCoreGovState::Off
                             : forced_ ? FaldCoreGovState::Forced
                                       : FaldCoreGovState::Running;
    if (s != state_) { state_ = s; Bump(); }
}

double FaldCoreGovernor::MedianIntervalMs() const {
    if (nIntervals_ == 0) return 0.0;
    double v[kWindow];
    for (unsigned int i = 0; i < nIntervals_; i++) v[i] = intervals_[i];
    std::nth_element(v, v + nIntervals_ / 2, v + nIntervals_);
    return v[nIntervals_ / 2];
}

// rank ceil(0.9 n) (1-based) of the window
double FaldCoreGovernor::P90() const {
    if (nSamples_ == 0) return 0.0;
    double v[kWindow];
    for (unsigned int i = 0; i < nSamples_; i++) v[i] = samples_[i];
    const unsigned int k = (9u * nSamples_ + 9u) / 10u - 1u;
    std::nth_element(v, v + k, v + nSamples_);
    return v[k];
}

// the mean (not the median: the GPU share is a sum over time) of the full-run gaps, never less than a refresh interval
double FaldCoreGovernor::DemandIntervalMs() const {
    if (nGaps_ < kMinGaps) return refreshMs_;
    double sum = 0.0;
    for (unsigned int i = 0; i < nGaps_; i++) sum += gaps_[i];
    const double mean = sum / (double)nGaps_;
    return mean > refreshMs_ ? mean : refreshMs_;
}

double FaldCoreGovernor::DutyP90() const {
    return P90() * (refreshMs_ / DemandIntervalMs());
}

// the wall time between full runs that keeps the average GPU share at the budget: p90 every p90 / share
double FaldCoreGovernor::SpacingFor(double p90Us) const {
    double s = (p90Us / 1000.0) / kBudgetShare;
    if (s < refreshMs_) s = refreshMs_;
    if (s > kMaxSpacingMs) s = kMaxSpacingMs;
    return s;
}

void FaldCoreGovernor::NoteClock(double nowMs) {
    if (!(nowMs == nowMs)) return;   // NaN
    if (!haveClock_ || nowMs > clockMs_) clockMs_ = nowMs;
    haveClock_ = true;
}

void FaldCoreGovernor::MarkStateChange() {
    stateChangeMs_ = clockMs_;
    haveStateChange_ = haveClock_;
}

bool FaldCoreGovernor::DwellPassed() const {
    if (!haveStateChange_ || !haveClock_) return true;   // no clock passed (or a fresh measure): no dwell
    return clockMs_ - stateChangeMs_ >= kMinDwellMs;
}

void FaldCoreGovernor::Cap(double p90Us) {
    capP90Us_ = p90Us;
    spacingMs_ = SpacingFor(p90Us);
    nSamples_ = headSamples_ = 0;   // the release looks at the capped full runs ...
    ClearGaps();                    // ... and at the capped gaps
    hardRun_ = 0;
    if (state_ != FaldCoreGovState::Capped) { state_ = FaldCoreGovState::Capped; MarkStateChange(); Bump(); }
}

void FaldCoreGovernor::Release() {
    nSamples_ = headSamples_ = 0;   // the cap decision looks at the uncapped full runs and gaps
    ClearGaps();
    hardRun_ = 0;
    spacingMs_ = capP90Us_ = 0.0;
    state_ = FaldCoreGovState::Running;
    MarkStateChange();
    Bump();
}

bool FaldCoreGovernor::FullAllowed(double nowMs) const {
    if (state_ == FaldCoreGovState::Running || state_ == FaldCoreGovState::Forced) return true;
    if (state_ != FaldCoreGovState::Capped) return true;   // off: the caller does not run the layer anyway
    if (!haveLastFull_) return true;
    return nowMs - lastFullMs_ >= spacingMs_ - 0.5 * refreshMs_;
}

// The gap before this full run feeds the demand interval. Capped, a gap the spacing bound (the run came within a refresh
// interval of the first present the spacing let through: shorter than the larger spacing of the two runs plus one refresh)
// says nothing about how sparse the demand is: it counts as one refresh interval (full demand), so the cap's own
// throttling can never make the demand look sparse and release it. Only gaps clearly past the spacing are the demand's.
void FaldCoreGovernor::OnFullRun(double nowMs) {
    NoteClock(nowMs);
    const double curSpacing = state_ == FaldCoreGovState::Capped ? spacingMs_ : 0.0;
    if (haveLastFull_) {
        double gap = nowMs - lastFullMs_;
        if (!(gap >= 0.0)) gap = 0.0;
        if (gap > kMaxIntervalMs) gap = kMaxIntervalMs;
        lastGapMs_ = gap;
        double rec = gap;
        if (state_ == FaldCoreGovState::Capped) {
            const double bound = std::max(curSpacing, lastFullSpacingMs_) + refreshMs_;
            if (gap < bound) rec = refreshMs_;
        }
        if (state_ != FaldCoreGovState::Off) {
            gaps_[headGaps_] = rec;
            headGaps_ = (headGaps_ + 1u) % kWindow;
            if (nGaps_ < kWindow) nGaps_++;
        }
    }
    lastFullMs_ = nowMs;
    haveLastFull_ = true;
    lastFullSpacingMs_ = curSpacing;
}

void FaldCoreGovernor::OnContentFrame(double nowMs) {
    if (!enabled_) return;
    NoteClock(nowMs);
    if (haveLastFrame_) {
        double d = nowMs - lastFrameMs_;
        if (!(d >= 0.0)) d = 0.0;
        if (d > kMaxIntervalMs) d = kMaxIntervalMs;
        intervals_[headIntervals_] = d;
        headIntervals_ = (headIntervals_ + 1u) % kWindow;
        if (nIntervals_ < kWindow) nIntervals_++;
    }
    lastFrameMs_ = nowMs;
    haveLastFrame_ = true;
}

void FaldCoreGovernor::OnSample(double coreUs) {
    if (state_ == FaldCoreGovState::Off) return;
    if (!(coreUs >= 0.0)) return;
    samples_[headSamples_] = coreUs;
    headSamples_ = (headSamples_ + 1u) % kWindow;
    if (nSamples_ < kWindow) nSamples_++;
    if (state_ == FaldCoreGovState::Forced) return;
    const double budget = BudgetUs();
    if (state_ == FaldCoreGovState::Running) {
        // the stutter guard: a run longer than a refresh interval at an active cadence (the gap before the latest full run
        // no longer than kHardRunGapFactor refreshes or run lengths; unknown = active) — no dwell, no window needed.
        // The sample is a few runs older than that gap (the ring's readback); under a sustained overload they agree.
        const bool overrun = coreUs > refreshMs_ * 1000.0;
        const double activeGap = kHardRunGapFactor * std::max(refreshMs_, coreUs / 1000.0);
        const bool active = lastGapMs_ < 0.0 || lastGapMs_ <= activeGap;
        hardRun_ = (overrun && active) ? hardRun_ + 1u : 0u;
        if (hardRun_ >= kHardRun) { Cap(std::max(P90(), coreUs)); return; }
        if (nSamples_ < kMinSamples || !DwellPassed()) return;
        const double p = P90();
        if (p * (refreshMs_ / DemandIntervalMs()) > budget) Cap(p);
        return;
    }
    // capped: the spacing follows the measured full runs (the raw p90); released with headroom on the duty-adjusted p90
    if (nSamples_ < kMinSamples) return;
    const double p = P90();
    if (DwellPassed() && p * (refreshMs_ / DemandIntervalMs()) * kReleaseMargin <= budget) { Release(); return; }
    capP90Us_ = p;
    spacingMs_ = SpacingFor(p);
}

FaldCoreGovernorStatus FaldCoreGovernor::Status() const {
    FaldCoreGovernorStatus s;
    s.state = state_;
    s.refreshMs = refreshMs_;
    s.budgetUs = BudgetUs();
    s.samples = nSamples_;
    s.generation = generation_;
    s.contentMs = MedianIntervalMs();
    s.demandMs = DemandIntervalMs();
    if (state_ == FaldCoreGovState::Capped) {
        s.p90Us = nSamples_ >= kMinSamples ? P90() : capP90Us_;
        s.spacingMs = spacingMs_;
    } else {
        s.p90Us = P90();
    }
    return s;
}

// ---------------------------------------------------------------------------------------------------------------------
// The timing ring
// ---------------------------------------------------------------------------------------------------------------------
bool FaldCoreTimingCreate(FaldCoreTiming* t, ID3D11Device* dev) {
    if (!t || !dev) return false;
    FaldCoreTimingRelease(t);
    D3D11_QUERY_DESC qd = {};
    bool all = true;
    for (int i = 0; i < FaldCoreTiming::kSlots; i++) {
        qd.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
        if (FAILED(dev->CreateQuery(&qd, &t->dj[i]))) { t->dj[i] = nullptr; all = false; continue; }
        qd.Query = D3D11_QUERY_TIMESTAMP;
        for (int k = 0; k < FaldCoreTiming::kStamps; k++)
            if (FAILED(dev->CreateQuery(&qd, &t->ts[i][k]))) { t->ts[i][k] = nullptr; all = false; }
    }
    t->ok = all;
    if (!all) FaldCoreTimingRelease(t);
    return t->ok;
}

void FaldCoreTimingRelease(FaldCoreTiming* t) {
    if (!t) return;
    for (int i = 0; i < FaldCoreTiming::kSlots; i++) {
        if (t->dj[i]) { t->dj[i]->Release(); t->dj[i] = nullptr; }
        for (int k = 0; k < FaldCoreTiming::kStamps; k++)
            if (t->ts[i][k]) { t->ts[i][k]->Release(); t->ts[i][k] = nullptr; }
        t->inFlight[i] = false;
        t->open[i] = false;
        t->owner[i] = nullptr;
    }
    t->head = 0;
    t->ok = false;
}

unsigned int FaldCoreTimingCollect(FaldCoreTiming* t, ID3D11DeviceContext* ctx, FaldCoreTimingSample* out, unsigned int maxOut) {
    if (!t || !ctx || !t->ok) return 0;
    unsigned int n = 0;
    for (unsigned int s = 0; s < (unsigned int)FaldCoreTiming::kSlots; s++) {   // oldest first
        const int i = (int)((t->head + s) % (unsigned int)FaldCoreTiming::kSlots);
        if (!t->inFlight[i]) continue;
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj = {};
        if (ctx->GetData(t->dj[i], &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) continue;
        UINT64 v[FaldCoreTiming::kStamps] = {};
        bool ok = true;
        for (int k = 0; k < FaldCoreTiming::kStamps && ok; k++)
            ok = ctx->GetData(t->ts[i][k], &v[k], sizeof(UINT64), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK;
        if (!ok) continue;
        t->inFlight[i] = false;
        void* owner = t->owner[i];
        t->owner[i] = nullptr;
        if (dj.Disjoint || dj.Frequency == 0) continue;
        bool ordered = true;
        for (int k = 1; k < FaldCoreTiming::kStamps; k++) if (v[k] < v[k - 1]) ordered = false;
        if (!ordered) continue;
        const double toUs = 1e6 / (double)dj.Frequency;
        FaldCoreTimingSample smp;
        smp.totalUs = (double)(v[2] - v[0]) * toUs;
        smp.coreUs = smp.totalUs;   // the flank fade's pairs are gone: the core is the whole run
        smp.starUs = (double)(v[1] - v[0]) * toUs;
        smp.owner = owner;
        if (n < maxOut && out) out[n] = smp;
        if (n < maxOut) n++;
    }
    return n;
}

int FaldCoreTimingBegin(FaldCoreTiming* t, ID3D11DeviceContext* ctx, void* owner) {
    if (!t || !ctx || !t->ok) return -1;
    const int i = (int)(t->head % (unsigned int)FaldCoreTiming::kSlots);
    if (t->inFlight[i]) return -1;
    if (t->open[i]) ctx->End(t->dj[i]);   // a run that never reached End: close its disjoint query (never read)
    t->head++;
    t->owner[i] = owner;
    t->open[i] = true;
    ctx->Begin(t->dj[i]);
    ctx->End(t->ts[i][0]);
    return i;
}

static bool FaldCoreTimingSlotOk(const FaldCoreTiming* t, ID3D11DeviceContext* ctx, int slot) {
    return t && ctx && t->ok && slot >= 0 && slot < FaldCoreTiming::kSlots && t->open[slot];
}

void FaldCoreTimingStamp(FaldCoreTiming* t, ID3D11DeviceContext* ctx, int slot, int k) {
    if (k != 1 || !FaldCoreTimingSlotOk(t, ctx, slot)) return;   // k = 2 .. 6: the old layout's empty pairs
    ctx->End(t->ts[slot][1]);
}

void FaldCoreTimingEnd(FaldCoreTiming* t, ID3D11DeviceContext* ctx, int slot) {
    if (!FaldCoreTimingSlotOk(t, ctx, slot)) return;
    ctx->End(t->ts[slot][FaldCoreTiming::kStamps - 1]);
    ctx->End(t->dj[slot]);
    t->open[slot] = false;
    t->inFlight[slot] = true;
}

void FaldCoreTimingCancel(FaldCoreTiming* t, ID3D11DeviceContext* ctx, int slot) {
    if (!FaldCoreTimingSlotOk(t, ctx, slot)) return;
    ctx->End(t->dj[slot]);
    t->open[slot] = false;
    t->owner[slot] = nullptr;
}
