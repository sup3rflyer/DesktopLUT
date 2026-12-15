// The core layer's rate-cap governor (shared/fald_core_governor.h): the budget, the p90 / cap / spacing / release rules
// with injected timings (pure logic, no device), and on WARP: a held run (the cap's run between full runs) keeps every
// field texture of the previous run, reproduces the full run's output on the same frame, and leaves no residue (the full
// run after it equals a fresh full run).
#include "doctest.h"
#include "../shared/fald_core_governor.h"
#include "../shared/fald_shader.h"
#include "../shared/fald_change.h"
#include "../src/fald.h"
#include "../src/types.h"
#include "../src/globals.h"
#include <d3dcompiler.h>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

namespace {

// n full runs `intervalMs` apart from t, each a content frame with a measured core time `us` (us < 0: no sample)
double Feed(FaldCoreGovernor& g, double t, int n, double intervalMs, double us) {
    for (int i = 0; i < n; i++) {
        g.OnContentFrame(t);
        if (g.FullAllowed(t)) { g.OnFullRun(t); if (us >= 0.0) g.OnSample(us); }
        t += intervalMs;
    }
    return t;
}

FaldCoreGovernor Running(double refreshMs) {
    FaldCoreGovernor g;
    g.Configure(false);
    g.SetRefreshMs(refreshMs);
    g.SetMode(1);
    g.SetEnabled(true);
    return g;
}

}  // namespace

TEST_CASE("FALD core governor: the budget is 15 % of the refresh interval") {
    FaldCoreGovernor g = Running(20.854);                            // 47.952 Hz
    CHECK(g.State() == FaldCoreGovState::Running);
    CHECK(g.BudgetUs() == doctest::Approx(0.15 * 20.854 * 1000.0));  // 3.13 ms
    FaldCoreGovernor h = Running(6.944);                             // 144 Hz
    CHECK(h.BudgetUs() == doctest::Approx(0.15 * 6.944 * 1000.0));   // 1.04 ms
    FaldCoreGovernor u = Running(0.0);                               // unknown refresh: 60 Hz assumed
    CHECK(u.BudgetUs() == doctest::Approx(0.15 * 1000.0 / 60.0 * 1000.0));
    CHECK(u.Status().refreshMs == doctest::Approx(1000.0 / 60.0));
    Feed(u, 0.0, 40, 41.708, -1.0);                                  // the content interval is information only
    CHECK(u.MedianIntervalMs() == doctest::Approx(41.708));
    CHECK(u.BudgetUs() == doctest::Approx(0.15 * 1000.0 / 60.0 * 1000.0));
}

TEST_CASE("FALD core governor: the p90 over the window decides, after at least 30 samples; capped = full runs every p90 / 15 %") {
    {   // the RTX 5090 at 4K: 0.5 ms per full run, budget 3.1 ms at 47.952 Hz: never capped
        FaldCoreGovernor g = Running(20.854);
        Feed(g, 0.0, 300, 20.854, 500.0);
        CHECK(g.State() == FaldCoreGovState::Running);
        CHECK(g.Status().p90Us == doctest::Approx(500.0));
        CHECK(g.Status().samples == 120u);
        CHECK(g.Status().spacingMs == 0.0);
    }
    {   // a GTX 1060 at 4K: 13 ms per full run, budget 2.5 ms at 60 Hz: capped at the 30th sample, not before
        FaldCoreGovernor g = Running(16.667);
        double t = Feed(g, 0.0, 29, 16.667, 13000.0);
        CHECK(g.State() == FaldCoreGovState::Running);
        Feed(g, t, 1, 16.667, 13000.0);
        CHECK(g.State() == FaldCoreGovState::Capped);
        const FaldCoreGovernorStatus st = g.Status();
        CHECK(st.p90Us == doctest::Approx(13000.0));
        CHECK(st.budgetUs == doctest::Approx(0.15 * 16.667 * 1000.0));
        CHECK(st.spacingMs == doctest::Approx(13.0 / 0.15));        // 86.7 ms: the average share stays at 15 %
        // the cap: a full run every 5 presents (86.7 / 16.667 = 5.2 -> the 6th present is >= spacing - half a refresh)
        t += 16.667;
        int fulls = 0, presents = 0;
        for (; presents < 120; presents++, t += 16.667) {
            g.OnContentFrame(t);
            if (g.FullAllowed(t)) { g.OnFullRun(t); g.OnSample(13000.0); fulls++; }
        }
        CHECK(fulls >= 20); CHECK(fulls <= 24);                       // 120 / 5.2 = 23
        CHECK(g.State() == FaldCoreGovState::Capped);
    }
    {   // the p90, not a spike: 12 of 120 at 50 ms keep it at the rest's 2 ms; a 13th tips it
        FaldCoreGovernor g = Running(20.854);
        double t = 0.0;
        for (int i = 0; i < 120; i++) { g.OnContentFrame(t); g.OnFullRun(t); g.OnSample(i % 10 == 9 ? 50000.0 : 2000.0); t += 41.708; }
        CHECK(g.State() == FaldCoreGovState::Running);
        CHECK(g.Status().p90Us == doctest::Approx(2000.0));
        g.OnContentFrame(t); g.OnFullRun(t); g.OnSample(2000.0); t += 41.708;    // pushes out a 2 ms sample (the oldest)
        g.OnContentFrame(t); g.OnFullRun(t); g.OnSample(50000.0);
        CHECK(g.State() == FaldCoreGovState::Capped);
    }
}

TEST_CASE("FALD core governor: three full runs in a row over a whole refresh interval cap at once") {
    FaldCoreGovernor g = Running(16.667);
    double t = Feed(g, 0.0, 2, 16.667, 400000.0);        // an iGPU at 4K: 0.4 s per full run
    CHECK(g.State() == FaldCoreGovState::Running);        // two: not yet (one could be another app's GPU work)
    Feed(g, t, 1, 16.667, 3000.0);                        // broken run
    t = Feed(g, t + 16.667, 2, 16.667, 400000.0);
    CHECK(g.State() == FaldCoreGovState::Running);
    Feed(g, t, 1, 16.667, 400000.0);
    CHECK(g.State() == FaldCoreGovState::Capped);
    CHECK(g.Status().p90Us >= 400000.0 * 0.5);
    CHECK(g.Status().spacingMs == doctest::Approx(1000.0));   // never held longer than a second (0.4 s / 0.15 = 2.7 s)
}

TEST_CASE("FALD core governor: capped runs keep being measured; released with 25 % headroom, re-tuned otherwise") {
    FaldCoreGovernor g = Running(16.667);                 // budget 2.5 ms
    double t = Feed(g, 0.0, 60, 16.667, 5000.0);          // capped at 5 ms: a full run every 33 ms
    REQUIRE(g.State() == FaldCoreGovState::Capped);
    CHECK(g.Status().spacingMs == doctest::Approx(5.0 / 0.15));
    const uint32_t gen0 = g.Status().generation;
    // the content got dearer: the spacing follows the p90 of the capped full runs (no state change)
    t = Feed(g, t, 2000, 16.667, 10000.0);
    CHECK(g.State() == FaldCoreGovState::Capped);
    CHECK(g.Status().spacingMs == doctest::Approx(10.0 / 0.15));
    CHECK(g.Status().generation == gen0);
    // cheaper, but not with headroom (2.2 ms x 1.25 > 2.5): stays capped
    t = Feed(g, t, 2000, 16.667, 2200.0);
    CHECK(g.State() == FaldCoreGovState::Capped);
    // with headroom (1.9 ms x 1.25 <= 2.5): released once 30 capped full runs say so
    t = Feed(g, t, 2000, 16.667, 1900.0);
    CHECK(g.State() == FaldCoreGovState::Running);
    CHECK(g.Status().generation == gen0 + 1);
    CHECK(g.Status().spacingMs == 0.0);
    // ... and every present runs the full path again
    int fulls = 0;
    for (int i = 0; i < 50; i++, t += 16.667) { g.OnContentFrame(t); if (g.FullAllowed(t)) { g.OnFullRun(t); g.OnSample(1900.0); fulls++; } }
    CHECK(fulls == 50);
}

TEST_CASE("FALD core governor: a mode change or a re-enable measures afresh; forced never caps; off ignores samples") {
    FaldCoreGovernor g = Running(16.667);
    double t = Feed(g, 0.0, 60, 16.667, 5000.0);
    REQUIRE(g.State() == FaldCoreGovState::Capped);
    g.SetMode(1);                                          // the same mode: nothing
    CHECK(g.State() == FaldCoreGovState::Capped);
    g.SetMode(2);
    CHECK(g.State() == FaldCoreGovState::Running);
    CHECK(g.Status().samples == 0u);
    t = Feed(g, t, 60, 16.667, 5000.0);
    REQUIRE(g.State() == FaldCoreGovState::Capped);
    g.SetEnabled(true);                                    // no change: nothing
    CHECK(g.State() == FaldCoreGovState::Capped);
    g.SetEnabled(false);
    CHECK(g.State() == FaldCoreGovState::Off);
    CHECK(g.FullAllowed(t));                               // off: the caller does not run the layer anyway
    g.OnSample(5000.0);
    CHECK(g.Status().samples == 0u);
    g.SetEnabled(true);
    CHECK(g.State() == FaldCoreGovState::Running);
    // forced: measured, never capped
    FaldCoreGovernor f;
    f.Configure(true);
    f.SetRefreshMs(6.944);
    f.SetMode(1);
    f.SetEnabled(true);
    CHECK(f.State() == FaldCoreGovState::Forced);
    Feed(f, 0.0, 300, 6.944, 900000.0);
    CHECK(f.State() == FaldCoreGovState::Forced);
    CHECK(f.Status().p90Us == doctest::Approx(900000.0));
    CHECK(f.FullAllowed(1e9));
    f.Configure(false);                                    // the key withdrawn: measured afresh
    CHECK(f.State() == FaldCoreGovState::Running);
    CHECK(f.Status().samples == 0u);
}

TEST_CASE("FALD core governor: every state change bumps the generation once; the names") {
    FaldCoreGovernor g;
    const uint32_t g0 = g.Status().generation;
    g.Configure(false);
    g.SetEnabled(true);
    CHECK(g.Status().generation == g0 + 1);                // Off -> Running
    g.SetMode(5);
    CHECK(g.Status().generation == g0 + 1);                // Running -> Running: no news
    Feed(g, 0.0, 40, 6.944, 3000.0);
    CHECK(g.Status().generation == g0 + 2);                // -> capped
    g.SetEnabled(false);
    CHECK(g.Status().generation == g0 + 3);                // -> Off
    CHECK(std::string(FaldCoreGovStateName(FaldCoreGovState::Off)) == "off");
    CHECK(std::string(FaldCoreGovStateName(FaldCoreGovState::Running)) == "running");
    CHECK(std::string(FaldCoreGovStateName(FaldCoreGovState::Capped)) == "capped");
    CHECK(std::string(FaldCoreGovStateName(FaldCoreGovState::Forced)) == "forced");
}

// ---------------------------------------------------------------------------------------------------------------------
// The duty-adjusted rule, the minimum dwell, the stutter guard's cadence (2026-12-15: an idle-clocked GPU's blinking caret
// capped and flapped, tools/bench/runs/20261114-032140_ebf3bb0-hdr-rest/hook_stamped.log)
// ---------------------------------------------------------------------------------------------------------------------
namespace {

// A host as both hosts drive it: per present the finished samples (the timing ring hands them back `lag` full runs late),
// the content frame, the cap's decision, the full run. Counts the full runs and the GPU time they took.
struct GovSim {
    FaldCoreGovernor& g;
    int lag;
    double pend[8] = {};
    int np = 0;
    int fulls = 0;
    double gpuMs = 0.0;
    GovSim(FaldCoreGovernor& gov, int lagRuns) : g(gov), lag(lagRuns) {}
    bool Present(double t, double us, bool content = true) {
        while (np > lag) { g.OnSample(pend[0]); for (int i = 1; i < np; i++) pend[i - 1] = pend[i]; np--; }
        if (content) g.OnContentFrame(t);
        if (!g.FullAllowed(t)) return false;
        g.OnFullRun(t);
        if (np < 8) pend[np++] = us;
        fulls++;
        gpuMs += us / 1000.0;
        return true;
    }
};

// the times (ms) of every state change while presenting at `stepMs` from t0 to t1 with the cost cost(t)
template <class F>
double RunRecording(GovSim& s, double t0, double t1, double stepMs, F cost, std::vector<double>& changes) {
    uint32_t gen = s.g.Status().generation;
    double t = t0;
    for (; t < t1; t += stepMs) {
        s.Present(t, cost(t));
        const uint32_t now = s.g.Status().generation;
        if (now != gen) { changes.push_back(t); gen = now; }
    }
    return t;
}

}  // namespace

TEST_CASE("FALD core governor: an idle-clocked blinking caret (3.7 ms full runs a few times a second) is never capped") {
    {   // the log's case: 3.7 ms every 250 ms at 60 Hz = 1.5 % of the GPU; the per-run rule capped it (3.7 > 2.5 ms)
        FaldCoreGovernor g = Running(16.667);
        GovSim s(g, 2);
        bool everCapped = false;
        for (double t = 0.0; t < 120000.0; t += 250.0) { s.Present(t, 3700.0); if (g.State() != FaldCoreGovState::Running) everCapped = true; }
        CHECK_FALSE(everCapped);
        CHECK(g.Status().generation == 1u);
        CHECK(g.DemandIntervalMs() == doctest::Approx(250.0));
        CHECK(g.DutyP90() == doctest::Approx(3700.0 * 16.667 / 250.0));   // 0.25 ms per refresh
        CHECK(g.Status().demandMs == doctest::Approx(250.0));
        CHECK(g.Status().p90Us == doctest::Approx(3700.0));               // the raw p90 is still reported
        CHECK(s.fulls == 480);                                             // nothing held
    }
    {   // an irregular caret + clock: gaps 50 / 100 / 250 / 500 ms (2 - 20 runs a second), costs 3.0 - 3.7 ms
        FaldCoreGovernor g = Running(16.667);
        GovSim s(g, 3);
        const double gaps[] = { 50.0, 100.0, 250.0, 500.0, 100.0, 50.0 };
        double t = 0.0;
        bool everCapped = false;
        for (int i = 0; i < 2000; i++) {
            s.Present(t, i % 3 == 0 ? 3700.0 : 3000.0);
            if (g.State() != FaldCoreGovState::Running) everCapped = true;
            t += gaps[i % 6];
        }
        CHECK_FALSE(everCapped);
        CHECK(g.DemandIntervalMs() > 100.0);
    }
    {   // the same cost fed without a clock (OnSample alone: the legacy contract) is the per-run rule as before
        FaldCoreGovernor g = Running(16.667);
        for (int i = 0; i < 30; i++) g.OnSample(3700.0);
        CHECK(g.State() == FaldCoreGovState::Capped);
        CHECK(g.DemandIntervalMs() == doctest::Approx(16.667));
    }
    {   // the same 3.7 ms on EVERY refresh (a video at idle clocks) is 22 % of the GPU: capped
        FaldCoreGovernor g = Running(16.667);
        GovSim s(g, 2);
        double t = 0.0;
        for (int i = 0; i < 60; i++, t += 16.667) s.Present(t, 3700.0);
        CHECK(g.State() == FaldCoreGovState::Capped);
    }
}

TEST_CASE("FALD core governor: a continuous overload at 60 / 144 / 240 Hz caps, keeps its spacing and never releases itself") {
    const double rates[] = { 1000.0 / 60.0, 1000.0 / 144.0, 1000.0 / 240.0 };
    for (double r : rates) {
        CAPTURE(r);
        FaldCoreGovernor g = Running(r);
        GovSim s(g, 2);
        // 1.55 x the budget: the cap lets every 2nd present through (spacing 1.55 r, threshold 1.05 r). The throttled
        // full runs alone would read 0.775 x the budget — x 1.25 = 0.97, a release; the cap must not take its own
        // throttling for sparse demand.
        const double cost = 1.55 * g.BudgetUs();
        double t = 0.0;
        while (g.State() == FaldCoreGovState::Running && t < 2000.0) { s.Present(t, cost); t += r; }
        REQUIRE(g.State() == FaldCoreGovState::Capped);
        CHECK(t < 40.0 * r);                                           // the 30th sample (+ the ring's lag)
        const uint32_t gen = g.Status().generation;
        s.fulls = 0; s.gpuMs = 0.0;
        const double t0 = t;
        for (; t < t0 + 60000.0; t += r) s.Present(t, cost);
        CHECK(g.State() == FaldCoreGovState::Capped);
        CHECK(g.Status().generation == gen);                           // no release, no flapping for a minute
        CHECK(g.Status().spacingMs == doctest::Approx(cost / 1000.0 / 0.15));
        const double presents = 60000.0 / r;
        CHECK((double)s.fulls == doctest::Approx(presents / 2.0).epsilon(0.02));   // every 2nd present
        CHECK(s.gpuMs / 60000.0 <= FaldCoreGovernor::kBudgetShare + 1e-6);       // the GPU share stays at the budget
        // and cheaper with headroom (0.5 x the budget): released (the dwell long passed)
        for (int i = 0; i < 400; i++, t += r) s.Present(t, 0.5 * g.BudgetUs());
        CHECK(g.State() == FaldCoreGovState::Running);
    }
}

TEST_CASE("FALD core governor: a Running <-> Capped change holds at least kMinDwellMs (clock jitter never flaps it)") {
    {   // 240 Hz: capped, then cheap at once — released only 5 s after the cap; dear again at once — capped 5 s later
        const double r = 1000.0 / 240.0;
        FaldCoreGovernor g = Running(r);
        GovSim s(g, 2);
        std::vector<double> ch;
        double t = RunRecording(s, 0.0, 1000.0, r, [](double) { return 1500.0; }, ch);   // budget 625 us
        REQUIRE(ch.size() == 1u);
        const double tCap = ch[0];
        CHECK(tCap < 200.0);                                           // no dwell before the first change
        t = RunRecording(s, t, tCap + 8000.0, r, [](double) { return 200.0; }, ch);
        REQUIRE(ch.size() == 2u);
        CHECK(g.State() == FaldCoreGovState::Running);
        CHECK(ch[1] - tCap >= FaldCoreGovernor::kMinDwellMs);         // 30 cheap capped runs took ~0.13 s: the dwell held it
        CHECK(ch[1] - tCap <= FaldCoreGovernor::kMinDwellMs + 2.0 * r);
        const double tRel = ch[1];
        RunRecording(s, t, tRel + 8000.0, r, [](double) { return 1500.0; }, ch);
        REQUIRE(ch.size() == 3u);
        CHECK(g.State() == FaldCoreGovState::Capped);
        CHECK(ch[2] - tRel >= FaldCoreGovernor::kMinDwellMs);
        CHECK(ch[2] - tRel <= FaldCoreGovernor::kMinDwellMs + 2.0 * r);
    }
    {   // 144 Hz: the cost swings across the budget every second (clock ramps) for a minute: no two changes < 5 s apart
        const double r = 1000.0 / 144.0;
        FaldCoreGovernor g = Running(r);
        GovSim s(g, 2);
        const double budget = g.BudgetUs();
        std::vector<double> ch;
        RunRecording(s, 0.0, 60000.0, r, [budget](double t) { return ((int)(t / 1000.0) % 2 == 0) ? 1.4 * budget : 0.5 * budget; }, ch);
        CHECK(ch.size() >= 2u);                                        // it does follow the load
        CHECK(ch.size() <= 13u);                                       // 60 s / 5 s + the first change
        for (size_t i = 1; i < ch.size(); i++) CHECK(ch[i] - ch[i - 1] >= FaldCoreGovernor::kMinDwellMs);
    }
    {   // a mode change / a re-enable / the force key measure afresh: no dwell after them
        FaldCoreGovernor g = Running(16.667);
        GovSim s(g, 0);
        double t = 0.0;
        for (int i = 0; i < 40; i++, t += 16.667) s.Present(t, 5000.0);
        REQUIRE(g.State() == FaldCoreGovState::Capped);
        g.SetMode(2);
        REQUIRE(g.State() == FaldCoreGovState::Running);
        int n = 0;
        for (; n < 200 && g.State() == FaldCoreGovState::Running; n++, t += 16.667) s.Present(t, 5000.0);
        CHECK(g.State() == FaldCoreGovState::Capped);
        CHECK(n <= 31);                                                // the 30th sample, not 5 s
    }
}

TEST_CASE("FALD core governor: the stutter guard caps back-to-back overruns at once, not a lone spike on an idle desktop") {
    {   // 60 Hz, 20 ms runs back to back: the third caps (no window, and no dwell after a release)
        FaldCoreGovernor g = Running(16.667);
        double t = Feed(g, 0.0, 2, 20.0, 20000.0);
        CHECK(g.State() == FaldCoreGovState::Running);
        t = Feed(g, t, 1, 20.0, 20000.0);
        CHECK(g.State() == FaldCoreGovState::Capped);
        // released (cheap, after the dwell) ...
        t = Feed(g, t, 600, 16.667, 500.0);
        REQUIRE(g.State() == FaldCoreGovState::Running);
        // ... and three overruns right after the release cap at once, dwell or not
        Feed(g, t, 3, 20.0, 20000.0);
        CHECK(g.State() == FaldCoreGovState::Capped);
    }
    {   // an iGPU at 4K: 0.4 s runs, the presents GPU-bound 0.4 s apart (> 4 refreshes, but the run itself fills the gap)
        FaldCoreGovernor g = Running(16.667);
        Feed(g, 0.0, 3, 400.0, 400000.0);
        CHECK(g.State() == FaldCoreGovState::Capped);
    }
    {   // idle: 68 ms spikes (another app's GPU work, a clock change) a second apart — 40 in a row, 6.8 % of the GPU
        FaldCoreGovernor g = Running(16.667);
        bool everCapped = false;
        double t = 0.0;
        for (int i = 0; i < 40; i++) { t = Feed(g, t, 1, 1000.0, 68000.0); if (g.State() != FaldCoreGovState::Running) everCapped = true; }
        CHECK_FALSE(everCapped);
        CHECK(g.DutyP90() == doctest::Approx(68000.0 * 16.667 / 1000.0));
    }
    {   // spikes 300 ms apart (> 4 refreshes and > 4 x 68 ms): not back to back
        FaldCoreGovernor g = Running(16.667);
        double t = Feed(g, 0.0, 1, 300.0, 1000.0);
        Feed(g, t, 5, 300.0, 68000.0);
        CHECK(g.State() == FaldCoreGovState::Running);
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// WARP: a held run keeps the fields, reproduces the output on the same frame, leaves no residue (the overlay; the hook:
// test_fald_hook.cpp)
// ---------------------------------------------------------------------------------------------------------------------
namespace {

std::string CgEnv(const char* name) {
    char* v = nullptr; size_t n = 0;
    if (_dupenv_s(&v, &n, name) != 0 || !v) return std::string();
    std::string s(v); free(v);
    return s;
}

struct CgWarp {
    ID3D11Device* dev = nullptr; ID3D11DeviceContext* ic = nullptr; ID3D11VertexShader* vs = nullptr; bool ok = false;
    CgWarp() {
        D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &dev, nullptr, &ic))) return;
        g_device = dev; g_context = ic;
        ID3DBlob* b = nullptr;
        if (FAILED(D3DCompile(g_faldFullscreenVsSource, std::strlen(g_faldFullscreenVsSource), "vs", nullptr, nullptr, "main", "vs_5_0", 0, 0, &b, nullptr))) return;
        dev->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &vs);
        b->Release();
        ok = vs != nullptr && InitFaldShaders();
    }
    ~CgWarp() {
        ReleaseFaldShaders();
        if (vs) vs->Release();
        g_context = nullptr; g_device = nullptr;
        if (ic) { ic->ClearState(); ic->Flush(); ic->Release(); }
        if (dev) dev->Release();
    }
};

std::vector<uint8_t> CgReadBack(ID3D11Texture2D* tex) {
    std::vector<uint8_t> out;
    if (!tex) return out;
    D3D11_TEXTURE2D_DESC d; tex->GetDesc(&d);
    UINT bpp = 0;
    switch (d.Format) {
    case DXGI_FORMAT_R32_FLOAT: bpp = 4; break;
    case DXGI_FORMAT_R32G32_FLOAT: case DXGI_FORMAT_R16G16B16A16_FLOAT: bpp = 8; break;
    case DXGI_FORMAT_R32G32B32A32_FLOAT: bpp = 16; break;
    default: return out;
    }
    d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; d.MiscFlags = 0;
    ID3D11Texture2D* st = nullptr;
    if (FAILED(g_device->CreateTexture2D(&d, nullptr, &st))) return out;
    g_context->CopyResource(st, tex);
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(g_context->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
        out.resize((size_t)d.Width * d.Height * bpp);
        for (UINT y = 0; y < d.Height; y++)
            std::memcpy(out.data() + (size_t)y * d.Width * bpp, (const uint8_t*)m.pData + (size_t)y * m.RowPitch, (size_t)d.Width * bpp);
        g_context->Unmap(st, 0);
    }
    st->Release();
    return out;
}
uint64_t CgFnv(const std::vector<uint8_t>& b) { uint64_t h = 1469598103934665603ull; for (uint8_t c : b) { h ^= c; h *= 1099511628211ull; } return h; }

struct CgLayer {
    MonitorContext ctx;
    ID3D11Texture2D* target = nullptr; ID3D11RenderTargetView* rtv = nullptr;
    bool ok = false;
    CgLayer(CgWarp& w, const std::wstring& panel, int fw, int fh) {
        ctx.width = fw; ctx.height = fh; ctx.isHDREnabled = true; ctx.isFP16SDR = false;
        ctx.swapchainFormat = DXGI_FORMAT_R16G16B16A16_FLOAT; ctx.frameTimeExactMs = 16.667f;
        FaldSettings& fs = ctx.hdrColorCorrection.fald;
        fs.enabled = true; fs.paramsPath = panel;
        fs.coreMode = FALD_CORE_MODE_C;   // the always-on core off: this case holds the layer to its C reference
        if (!FaldEnsureResources(&ctx, fs)) return;
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = (UINT)fw; td.Height = (UINT)fh; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET;
        ok = SUCCEEDED(w.dev->CreateTexture2D(&td, nullptr, &target)) && SUCCEEDED(w.dev->CreateRenderTargetView(target, nullptr, &rtv));
    }
    ~CgLayer() { if (rtv) rtv->Release(); if (target) target->Release(); FaldReleaseResources(&ctx); }
    // upload the whole frame, run (new content, an unknown frame: no partial path), the hashes of every field + the output
    std::vector<std::pair<std::string, uint64_t>> Run(CgWarp& w, const std::vector<uint16_t>& frame, unsigned long long key) {
        D3D11_VIEWPORT vp = { 0, 0, (float)ctx.width, (float)ctx.height, 0, 1 };
        w.ic->RSSetViewports(1, &vp);
        w.ic->VSSetShader(w.vs, nullptr, 0);
        w.ic->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        w.ic->UpdateSubresource(ctx.fald->inter, 0, nullptr, frame.data(), (UINT)ctx.width * 8u, 0);
        FaldRunPasses(&ctx, rtv, true, key);
        w.ic->Flush();
        const FaldResources* r = ctx.fald;
        const std::pair<const char*, ID3D11Texture2D*> tex[] = {
            { "drive0", r->drive0Tex }, { "drive", r->driveTex }, { "drive_filt", r->driveFiltTex },
            { "active_r0", r->activeTex[0] }, { "active_r1", r->activeTex[1] },
            { "boost_r0", r->boostTex[0] }, { "boost_r1", r->boostTex[1] }, { "btrue0", r->bTrue0Tex }, { "best0", r->bEst0Tex },
            { "gain0", r->gain0Tex }, { "btrue", r->bTrueTex }, { "best", r->bEstTex }, { "gainB", r->gainBTex },
            { "fields0", r->fields0Tex }, { "fields", r->fieldsTex }, { "OUTPUT", target } };
        std::vector<std::pair<std::string, uint64_t>> out;
        for (const auto& t : tex) if (t.second) out.emplace_back(t.first, CgFnv(CgReadBack(t.second)));
        return out;
    }
};
void CgPatch(std::vector<uint16_t>& f, int W, int l, int t, int r, int b, uint16_t value) {
    for (int y = t; y < b; y++)
        for (int x = l; x < r; x++)
            for (int c = 0; c < 3; c++) f[((size_t)y * W + x) * 4 + c] = value;
}
bool CgSameFields(const std::vector<std::pair<std::string, uint64_t>>& a, const std::vector<std::pair<std::string, uint64_t>>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); i++) if (a[i].first != "OUTPUT" && a[i] != b[i]) return false;
    return true;
}
uint64_t CgOutput(const std::vector<std::pair<std::string, uint64_t>>& a) { for (const auto& p : a) if (p.first == "OUTPUT") return p.second; return 0; }

}  // namespace

TEST_CASE("FALD core governor: a held run keeps the fields, reproduces the output on the same frame, leaves no residue (WARP; FALD_TEST_FADE_DIR)") {
    const std::string cellDir = CgEnv("FALD_TEST_FADE_DIR");
    if (cellDir.empty()) return;
    const std::wstring C = L"H:\\Projects\\DesktopLUT\\DLC\\results\\fald_candidate_2026-10-09\\candidate_C_fade3_only.bin";
    if (GetFileAttributesW(C.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    const int W = 3840, H = 2160;
    std::vector<uint16_t> A((size_t)W * H * 4);
    {
        std::ifstream f(cellDir + "/n7_lamp.rgba16f", std::ios::binary);
        REQUIRE(f.good());
        f.read((char*)A.data(), (std::streamsize)(A.size() * 2));
        REQUIRE((size_t)f.gcount() == A.size() * 2);
    }
    std::vector<uint16_t> B = A;
    CgPatch(B, W, 300, 300, 500, 500, 0x3C00);                         // a 200 x 200 white patch: the drives move
    CgWarp w;
    REQUIRE(w.ok);
    const int saved = g_faldCoreHoldOverride;
    {
        g_faldCoreHoldOverride = 0;
        CgLayer lay(w, C, W, H);
        REQUIRE(lay.ok);
        auto fullA = lay.Run(w, A, 1);                                 // a full run (no state to hold yet)
        CHECK(lay.ctx.fald->heldRuns == 0ull);
        CHECK(lay.ctx.fald->fieldsStand);
        g_faldCoreHoldOverride = 1;
        auto heldA = lay.Run(w, A, 2);                                 // held on the same frame: the same output, the same fields
        CHECK(lay.ctx.fald->heldRuns == 1ull);
        CHECK(CgSameFields(fullA, heldA));
        CHECK(CgOutput(heldA) == CgOutput(fullA));
        CHECK_FALSE(lay.ctx.fald->stateComplete);                      // the standing textures are not this frame's
        CHECK(lay.ctx.fald->fieldsStand);
        auto heldB = lay.Run(w, B, 3);                                 // held on a new frame: A's fields, B's picture
        CHECK(lay.ctx.fald->heldRuns == 2ull);
        CHECK(CgSameFields(fullA, heldB));
        CHECK(CgOutput(heldB) != CgOutput(fullA));
        g_faldCoreHoldOverride = 0;
        auto fullB = lay.Run(w, B, 4);                                 // the full run after: B's fields
        CHECK(lay.ctx.fald->heldRuns == 2ull);
        CHECK_FALSE(CgSameFields(fullA, fullB));
        CHECK(CgOutput(fullB) != CgOutput(heldB));
        // no residue: a fresh context's full run on B is the same, field for field and in the output
        CgLayer fresh(w, C, W, H);
        REQUIRE(fresh.ok);
        auto freshB = fresh.Run(w, B, 1);
        CHECK(freshB == fullB);
    }
    {   // the governor itself: the first run (nothing stands) is always full, whatever it says; off the seam it runs
        g_faldCoreHoldOverride = -1;
        CgLayer lay(w, C, W, H);
        REQUIRE(lay.ok);
        lay.Run(w, A, 1);
        CHECK(lay.ctx.fald->heldRuns == 0ull);
        CHECK(lay.ctx.fald->coreGov.State() == FaldCoreGovState::Running);
    }
    g_faldCoreHoldOverride = saved;
}

// ---------------------------------------------------------------------------------------------------------------------
// The timing ring on WARP: three stamps per slot; core = total = end - start, star = stamp 1 - start; the old layout's
// stamps 2 .. 6 are no-ops; a slot begun and never ended never yields a sample and does not jam the ring
// ---------------------------------------------------------------------------------------------------------------------
namespace {

struct TimingWarp {
    ID3D11Device* dev = nullptr; ID3D11DeviceContext* ic = nullptr;
    ID3D11Texture2D* tex = nullptr; ID3D11RenderTargetView* rtv = nullptr;
    bool ok = false;
    TimingWarp() {
        D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &dev, nullptr, &ic))) return;
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = 1024; td.Height = 1024; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET;
        ok = SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &tex)) && SUCCEEDED(dev->CreateRenderTargetView(tex, nullptr, &rtv));
    }
    ~TimingWarp() {
        if (rtv) rtv->Release();
        if (tex) tex->Release();
        if (ic) { ic->ClearState(); ic->Flush(); ic->Release(); }
        if (dev) dev->Release();
    }
    void Work(int clears) {
        for (int i = 0; i < clears; i++) { const float c[4] = { 0.1f * (float)i, 0.5f, 0.25f, 1.0f }; ic->ClearRenderTargetView(rtv, c); }
    }
    // a full run as both hosts stamp it: star work, stamps 1 + 2, round 0, 3 + 4, round 1, 5 + 6, the pixel pass, End
    int Run(FaldCoreTiming* t, void* owner, int starClears, int restClears) {
        const int slot = FaldCoreTimingBegin(t, ic, owner);
        if (slot < 0) return slot;
        Work(starClears);
        FaldCoreTimingStamp(t, ic, slot, 1); FaldCoreTimingStamp(t, ic, slot, 2);
        Work(restClears);
        FaldCoreTimingStamp(t, ic, slot, 3); FaldCoreTimingStamp(t, ic, slot, 4);
        Work(restClears);
        FaldCoreTimingStamp(t, ic, slot, 5); FaldCoreTimingStamp(t, ic, slot, 6);
        Work(restClears);
        FaldCoreTimingEnd(t, ic, slot);
        return slot;
    }
    // everything finished so far (the GPU is WARP: a flush and a few polls); stops once `want` samples came back
    unsigned int Drain(FaldCoreTiming* t, FaldCoreTimingSample* out, unsigned int maxOut, unsigned int want) {
        unsigned int n = 0;
        for (int i = 0; i < 20000 && n < want; i++) {
            ic->Flush();
            n += FaldCoreTimingCollect(t, ic, out + n, maxOut - n);
            if (n < want) std::this_thread::yield();
        }
        return n;
    }
};

}  // namespace

TEST_CASE("FALD core timing: three stamps per slot; core = total = end - start, star = stamp 1 - start (WARP)") {
    static_assert(FaldCoreTiming::kStamps == 3, "start, after the starfield, end");
    CHECK(FaldCoreTiming::kStamps == 3);
    TimingWarp w;
    REQUIRE(w.ok);
    FaldCoreTiming t;
    REQUIRE(FaldCoreTimingCreate(&t, w.dev));
    for (int s = 0; s < FaldCoreTiming::kSlots; s++) {
        CHECK(t.dj[s] != nullptr);
        for (int k = 0; k < FaldCoreTiming::kStamps; k++) CHECK(t.ts[s][k] != nullptr);
    }
    int ownerA = 0, ownerB = 0, ownerX = 0;
    FaldCoreTimingSample smp[FaldCoreTiming::kSlots] = {};
    {   // one run: one sample, credited to its owner; core == total exactly, 0 <= star <= total
        REQUIRE(w.Run(&t, &ownerA, 4, 40) >= 0);
        const unsigned int n = w.Drain(&t, smp, FaldCoreTiming::kSlots, 1);
        REQUIRE(n == 1u);
        CHECK(smp[0].owner == &ownerA);
        CHECK(smp[0].coreUs == smp[0].totalUs);
        CHECK(smp[0].totalUs >= 0.0);
        CHECK(smp[0].totalUs < 10e6);
        CHECK(smp[0].starUs >= 0.0);
        CHECK(smp[0].starUs <= smp[0].totalUs);
        CHECK(FaldCoreTimingCollect(&t, w.ic, smp, FaldCoreTiming::kSlots) == 0u);   // read once
    }
    {   // stamps outside the layout and slots outside the ring do nothing (no crash, no stray query)
        const int slot = FaldCoreTimingBegin(&t, w.ic, &ownerB);
        REQUIRE(slot >= 0);
        FaldCoreTimingStamp(&t, w.ic, slot, 0);
        FaldCoreTimingStamp(&t, w.ic, slot, 7);
        FaldCoreTimingStamp(&t, w.ic, slot, -1);
        FaldCoreTimingStamp(&t, w.ic, -1, 1);
        FaldCoreTimingStamp(&t, w.ic, FaldCoreTiming::kSlots, 1);
        FaldCoreTimingEnd(&t, w.ic, -1);
        FaldCoreTimingEnd(&t, w.ic, FaldCoreTiming::kSlots);
        FaldCoreTimingStamp(&t, w.ic, slot, 1);
        FaldCoreTimingEnd(&t, w.ic, slot);
        FaldCoreTimingEnd(&t, w.ic, slot);                             // a second End: nothing (the slot is closed)
        REQUIRE(w.Drain(&t, smp, FaldCoreTiming::kSlots, 1) == 1u);
        CHECK(smp[0].owner == &ownerB);
        CHECK(smp[0].coreUs == smp[0].totalUs);
    }
    {   // a run abandoned after Begin (Cancel) and one abandoned without a word (healed by the next Begin on its slot):
        // neither yields a sample; the ring keeps timing
        const int c = FaldCoreTimingBegin(&t, w.ic, &ownerX);
        REQUIRE(c >= 0);
        w.Work(2);
        FaldCoreTimingCancel(&t, w.ic, c);
        CHECK_FALSE(t.open[c]);
        CHECK_FALSE(t.inFlight[c]);
        const int a = FaldCoreTimingBegin(&t, w.ic, &ownerX);         // never ended
        REQUIRE(a >= 0);
        CHECK(t.open[a]);
        CHECK(w.Drain(&t, smp, FaldCoreTiming::kSlots, 1) == 0u);
        unsigned int good = 0, stray = 0;
        for (int i = 0; i < 3 * FaldCoreTiming::kSlots; i++) {         // wraps over both abandoned slots
            REQUIRE(w.Run(&t, &ownerA, 1, 4) >= 0);
            const unsigned int n = w.Drain(&t, smp, FaldCoreTiming::kSlots, 1);
            for (unsigned int k = 0; k < n; k++) { if (smp[k].owner == &ownerA) good++; else stray++; }
        }
        CHECK(good == 3u * (unsigned int)FaldCoreTiming::kSlots);
        CHECK(stray == 0u);
        for (int s = 0; s < FaldCoreTiming::kSlots; s++) CHECK_FALSE(t.open[s]);
    }
    FaldCoreTimingRelease(&t);
    CHECK_FALSE(t.ok);
    CHECK(FaldCoreTimingBegin(&t, w.ic, &ownerA) == -1);
}
