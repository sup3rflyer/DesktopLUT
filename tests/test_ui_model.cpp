#include "doctest.h"
#include "ui/ui_model.h"
#include "ui/ui_widgets.h"
#include "ui/ui_snapshot.h"
#include "actions/actions.h"   // STAR TUNING
#include <algorithm>
#include <string>

// ============================================================================
// Interface view model (src/ui/ui_model.*): the pixel path a display's pipeline is drawn as.
// Pins the code facts the design had to bend to (docs/gui-rework-plan.md §0):
//  C3 FALD runs only on FP16 back buffers (HDR / ACM SDR) and only exists with a panel file;
//  C4 the overlay shader tweak is shown whenever it is active; C5 both MHC stages share one light.
// ============================================================================

using namespace ui;

namespace {

bool Has(const std::vector<Stage>& p, StageId id) {
    return std::any_of(p.begin(), p.end(), [&](const Stage& s) { return s.id == id; });
}

const Stage& Get(const std::vector<Stage>& p, StageId id) {
    return *std::find_if(p.begin(), p.end(), [&](const Stage& s) { return s.id == id; });
}

size_t IndexOf(const std::vector<Stage>& p, StageId id) {
    return (size_t)(std::find_if(p.begin(), p.end(), [&](const Stage& s) { return s.id == id; }) - p.begin());
}

// The live layers running on the overlay (no faults from the engine).
PathRuntime Running() {
    PathRuntime rt;
    rt.running = true;
    return rt;
}

}  // namespace

TEST_CASE("ui_model: SDR pipeline order, no tone map, markers not selectable") {
    MonitorSettings ms;
    ms.sdrPath = L"C:\\x\\sdr.cube";
    auto p = BuildPixelPath(ms, Mode::SDR, Mode::SDR, Running());
    CHECK_FALSE(Has(p, StageId::ToneMap));
    CHECK_FALSE(Has(p, StageId::Fald));
    CHECK_FALSE(Has(p, StageId::ShaderTweak));
    REQUIRE(p.size() == 6);
    CHECK(p.front().id == StageId::Desktop);
    CHECK(p.back().id == StageId::Panel);
    CHECK(IndexOf(p, StageId::Lut3D) < IndexOf(p, StageId::Scanout));
    CHECK(IndexOf(p, StageId::Scanout) < IndexOf(p, StageId::Primaries));
    CHECK(IndexOf(p, StageId::Primaries) < IndexOf(p, StageId::Grayscale));
    CHECK_FALSE(Get(p, StageId::Desktop).selectable);
    CHECK_FALSE(Get(p, StageId::Scanout).selectable);
    CHECK(Get(p, StageId::Lut3D).light == Light::Configured);
}

TEST_CASE("ui_model: HDR pipeline has the tone map before the 3D LUT and reads the HDR side") {
    MonitorSettings ms;
    ms.sdrPath = L"sdr.cube";   // must not leak into the HDR pipeline
    ms.hdrColorCorrection.tonemap.enabled = true;
    auto p = BuildPixelPath(ms, Mode::HDR, Mode::HDR, Running());
    REQUIRE(Has(p, StageId::ToneMap));
    CHECK(IndexOf(p, StageId::ToneMap) < IndexOf(p, StageId::Lut3D));
    CHECK(Get(p, StageId::ToneMap).light == Light::Configured);
    CHECK(Get(p, StageId::Lut3D).light == Light::None);    // no HDR cube: nothing set, no light
    CHECK(Get(p, StageId::Lut3D).dimmed);
    ms.hdrColorCorrection.tonemap.enabled = false;           // tone map's switch is all it has
    CHECK(Get(BuildPixelPath(ms, Mode::HDR, Mode::HDR, Running()), StageId::ToneMap).light == Light::None);
}

TEST_CASE("ui_model: FALD exists only with a panel file and only runs on FP16 back buffers") {
    MonitorSettings ms;
    CHECK_FALSE(Has(BuildPixelPath(ms, Mode::AcmSdr, Mode::AcmSdr), StageId::Fald));

    ms.sdrColorCorrection.fald.paramsPath = L"panel.bin";
    ms.sdrColorCorrection.fald.enabled = true;
    // ACM SDR: FP16 composition, the layer runs.
    auto acm = BuildPixelPath(ms, Mode::AcmSdr, Mode::AcmSdr, Running());
    REQUIRE(Has(acm, StageId::Fald));
    CHECK(Get(acm, StageId::Fald).light == Light::Configured);
    CHECK_FALSE(Get(acm, StageId::Fald).dimmed);
    // Legacy SDR: 8-bit composition: switched on, it cannot reach the screen.
    auto legacy = BuildPixelPath(ms, Mode::SDR, Mode::SDR, Running());
    REQUIRE(Has(legacy, StageId::Fald));
    CHECK(Get(legacy, StageId::Fald).light == Light::Fault);
    CHECK_FALSE(Get(legacy, StageId::Fald).dimmed);
    // File loaded but the layer switched off: a ring, dimmed.
    ms.sdrColorCorrection.fald.enabled = false;
    auto off = BuildPixelPath(ms, Mode::AcmSdr, Mode::AcmSdr, Running());
    CHECK(Get(off, StageId::Fald).light == Light::Off);
    CHECK(Get(off, StageId::Fald).dimmed);

    // Enabled with a refusal (missing file, bad lattice, untrusted twin routing): Fault light.
    ms.sdrColorCorrection.fald.enabled = true;
    PathRuntime refused = Running();
    refused.faldRefusal[0] = 1;
    CHECK(Get(BuildPixelPath(ms, Mode::AcmSdr, Mode::AcmSdr, refused), StageId::Fald).light == Light::Fault);
    // Switched off ignores any stale refusal.
    ms.sdrColorCorrection.fald.enabled = false;
    CHECK(Get(BuildPixelPath(ms, Mode::AcmSdr, Mode::AcmSdr, refused), StageId::Fald).light == Light::Off);
}

TEST_CASE("ui_model: the Pipeline page offers FALD in its place until a mode has a panel file") {
    MonitorSettings ms;
    PathRuntime rt = Running();
    rt.offerFald = true;
    // Where the layer could run: HDR, ACM SDR, and SDR settings seen while the display is in HDR or not connected.
    const struct { Mode shown, live; } offered[] = {
        { Mode::HDR, Mode::HDR }, { Mode::HDR, Mode::SDR }, { Mode::HDR, Mode::Unknown }, { Mode::AcmSdr, Mode::AcmSdr },
        { Mode::SDR, Mode::HDR }, { Mode::SDR, Mode::Unknown },
    };
    for (const auto& c : offered) {
        const auto p = BuildPixelPath(ms, c.shown, c.live, rt);
        REQUIRE(Has(p, StageId::Fald));
        const Stage& s = Get(p, StageId::Fald);
        CHECK(s.add);
        CHECK(s.selectable);
        CHECK(s.dimmed);
        CHECK(s.light == Light::None);           // nothing set: never a fault, never on
        CHECK(IndexOf(p, StageId::Fald) == IndexOf(p, StageId::Lut3D) + 1);
    }
    // Legacy SDR (an 8-bit desktop never runs the layer): nothing offered.
    CHECK_FALSE(Has(BuildPixelPath(ms, Mode::SDR, Mode::SDR, rt), StageId::Fald));
    // Other views of the path (the sidebar, the DLC stack) are not offered it.
    CHECK_FALSE(Has(BuildPixelPath(ms, Mode::HDR, Mode::HDR, Running()), StageId::Fald));
    // With a panel file the stage itself takes the same place; a file for one mode leaves the other offered.
    const auto offer = BuildPixelPath(ms, Mode::HDR, Mode::HDR, rt);
    ms.hdrColorCorrection.fald.paramsPath = L"panel_hdr.bin";
    const auto p = BuildPixelPath(ms, Mode::HDR, Mode::HDR, rt);
    REQUIRE(p.size() == offer.size());
    CHECK_FALSE(Get(p, StageId::Fald).add);
    CHECK(Get(p, StageId::Fald).light == Light::Off);
    CHECK(IndexOf(p, StageId::Fald) == IndexOf(offer, StageId::Fald));
    CHECK(Get(BuildPixelPath(ms, Mode::AcmSdr, Mode::AcmSdr, rt), StageId::Fald).add);
}

TEST_CASE("ui_model: a live edit's hold shows tone mapping and FALD switched off (a ring)") {
    MonitorSettings ms;
    ms.hdrColorCorrection.tonemap.enabled = true;
    ms.hdrColorCorrection.fald.paramsPath = L"panel_hdr.bin";
    ms.hdrColorCorrection.fald.enabled = true;
    PathRuntime rt = Running();
    rt.editHeld = true;
    auto p = BuildPixelPath(ms, Mode::HDR, Mode::HDR, rt);
    CHECK(Get(p, StageId::ToneMap).light == Light::Off);
    CHECK(Get(p, StageId::ToneMap).dimmed);
    CHECK(Get(p, StageId::Fald).light == Light::Off);
    CHECK(Get(p, StageId::Fald).dimmed);
    rt.editHeld = false;
    p = BuildPixelPath(ms, Mode::HDR, Mode::HDR, rt);
    CHECK(Get(p, StageId::ToneMap).light == Light::Configured);
    CHECK(Get(p, StageId::Fald).light == Light::Configured);
    // Nothing set stays nothing (no light), held or not.
    MonitorSettings none;
    rt.editHeld = true;
    CHECK(Get(BuildPixelPath(none, Mode::HDR, Mode::HDR, rt), StageId::ToneMap).light == Light::None);
}

TEST_CASE("ui_model: the overlay shader tweak is a stage whenever it is active") {
    MonitorSettings ms;
    CHECK_FALSE(Has(BuildPixelPath(ms, Mode::SDR, Mode::SDR), StageId::ShaderTweak));
    ms.sdrColorCorrection.grayscale.enabled = true;
    auto p = BuildPixelPath(ms, Mode::SDR, Mode::SDR);
    REQUIRE(Has(p, StageId::ShaderTweak));
    CHECK(IndexOf(p, StageId::ShaderTweak) < IndexOf(p, StageId::Scanout));
    CHECK(ShaderTweakActive(ms.sdrColorCorrection));
    ColorCorrectionSettings cc;
    cc.grayscale.use24Gamma = true;
    CHECK(ShaderTweakActive(cc));
}

TEST_CASE("ui_model: each MHC stage lights for what it does in the installed profile") {
    MonitorSettings ms;
    auto none = BuildPixelPath(ms, Mode::HDR, Mode::HDR);
    CHECK(Get(none, StageId::Primaries).light == Light::None);
    CHECK(Get(none, StageId::Grayscale).light == Light::None);
    ms.hdrMHC.enabled = true;
    ms.hdrMHC.profileName = L"DesktopLUT_Mon0_HDR_1.icm";
    // An installed profile with nothing in a stage: still no light for it.
    auto empty = BuildPixelPath(ms, Mode::HDR, Mode::HDR);
    CHECK(Get(empty, StageId::Primaries).light == Light::None);
    ms.hdrMHC.primariesEnabled = true;
    ms.hdrMHC.desktopGammaEnabled = true;   // desktop gamma is grayscale-stage work (HDR)
    auto on = BuildPixelPath(ms, Mode::HDR, Mode::HDR);
    CHECK(Get(on, StageId::Primaries).light == Light::Configured);
    CHECK(Get(on, StageId::Grayscale).light == Light::Configured);
    // Switched off: a ring, dimmed; the other stage is untouched.
    ms.hdrMHC.bypassPrimaries = true;
    auto bypassed = BuildPixelPath(ms, Mode::HDR, Mode::HDR);
    CHECK(Get(bypassed, StageId::Primaries).light == Light::Off);
    CHECK(Get(bypassed, StageId::Primaries).dimmed);
    CHECK(Get(bypassed, StageId::Grayscale).light == Light::Configured);
    // Enabled with work to do but nothing installed: it should be on screen and is not.
    ms.hdrMHC.bypassPrimaries = false;
    ms.hdrMHC.profileName.clear();
    CHECK(Get(BuildPixelPath(ms, Mode::HDR, Mode::HDR), StageId::Primaries).light == Light::Fault);
    // MHC off (removed): nothing runs, no light.
    ms.hdrMHC.enabled = false;
    CHECK(Get(BuildPixelPath(ms, Mode::HDR, Mode::HDR), StageId::Primaries).light == Light::None);
}

TEST_CASE("ui_model: live layers follow Suspend and the engine; faults only for the mode the display is in") {
    MonitorSettings ms;
    ms.hdrPath = L"hdr.cube";
    ms.hdrColorCorrection.tonemap.enabled = true;
    ms.hdrMHC.enabled = true;
    ms.hdrMHC.profileName = L"p.icm";
    ms.hdrMHC.primariesEnabled = true;
    PathRuntime rt = Running();
    CHECK(Get(BuildPixelPath(ms, Mode::HDR, Mode::HDR, rt), StageId::Lut3D).light == Light::Configured);
    // Suspended: the live layers are rings; MHC does not depend on Suspend.
    rt.suspended = true;
    auto susp = BuildPixelPath(ms, Mode::HDR, Mode::HDR, rt);
    CHECK(Get(susp, StageId::Lut3D).light == Light::Off);
    CHECK(Get(susp, StageId::ToneMap).light == Light::Off);
    CHECK(Get(susp, StageId::Primaries).light == Light::Configured);
    // Hook mode with the hook not injected: should be applied, is not.
    rt = Running();
    rt.hookMode = true;
    rt.hookActive = false;
    CHECK(Get(BuildPixelPath(ms, Mode::HDR, Mode::HDR, rt), StageId::Lut3D).light == Light::Fault);
    // The same, viewed from the other mode (the display is in SDR): what would run, no fault.
    CHECK(Get(BuildPixelPath(ms, Mode::HDR, Mode::SDR, rt), StageId::Lut3D).light == Light::Configured);
    // The overlay thread died in hook mode and waits for its auto-restart (isRunning false): the resident hook still
    // draws tone mapping, the cube and FALD (FALD runs inside the hook), so none of them is a fault.
    rt = PathRuntime{};
    rt.hookMode = true;
    rt.hookActive = true;
    ms.hdrColorCorrection.fald.paramsPath = L"panel.fld";
    ms.hdrColorCorrection.fald.enabled = true;
    auto restarting = BuildPixelPath(ms, Mode::HDR, Mode::HDR, rt);
    CHECK(Get(restarting, StageId::Lut3D).light == Light::Configured);
    CHECK(Get(restarting, StageId::ToneMap).light == Light::Configured);
    CHECK(Get(restarting, StageId::Fald).light == Light::Configured);
    // Hook mode with the hook gone: FALD is down with the cube, even while the overlay thread runs.
    rt = Running();
    rt.hookMode = true;
    rt.hookActive = false;
    auto hookGone = BuildPixelPath(ms, Mode::HDR, Mode::HDR, rt);
    CHECK(Get(hookGone, StageId::Fald).light == Light::Fault);
    CHECK(Get(hookGone, StageId::Lut3D).light == Light::Fault);
    // Overlay mode: FALD follows the overlay thread.
    rt = PathRuntime{};
    CHECK(Get(BuildPixelPath(ms, Mode::HDR, Mode::HDR, rt), StageId::Fald).light == Light::Fault);
    CHECK(Get(BuildPixelPath(ms, Mode::HDR, Mode::HDR, Running()), StageId::Fald).light == Light::Configured);
    ms.hdrColorCorrection.fald = FaldSettings();
    // Not running at all (and not suspended): a fault too.
    CHECK(Get(BuildPixelPath(ms, Mode::HDR, Mode::HDR, PathRuntime{}), StageId::ToneMap).light == Light::Fault);
    // The 3D LUT stage switched off: a ring, dimmed, whatever the engine does.
    ms.hdrLutBypass = true;
    auto bypassed = BuildPixelPath(ms, Mode::HDR, Mode::HDR, Running());
    CHECK(Get(bypassed, StageId::Lut3D).light == Light::Off);
    CHECK(Get(bypassed, StageId::Lut3D).dimmed);
}

TEST_CASE("ui_model: what counts as MHC stage work, and combining lights") {
    MHCSettings m;
    CHECK_FALSE(MhcPrimariesContent(m));
    m.whiteBalanceEnabled = true;                 // D65 target: the matrix is unchanged
    CHECK_FALSE(MhcPrimariesContent(m));
    m.whiteBalanceWx = 0.30f;
    CHECK(MhcPrimariesContent(m));
    MHCSettings g;
    CHECK_FALSE(MhcGrayscaleContent(g, true));
    g.sourceFilePath = L"panel.icc";              // an HDR ICC import gives primaries only
    CHECK_FALSE(MhcGrayscaleContent(g, true));
    g.hasPerChannelTRC = true;                    // an SDR ICC import carries its TRC
    CHECK(MhcGrayscaleContent(g, false));
    g.sourceIs1DCube = true;                      // a 1D cube is a curve in either mode
    CHECK(MhcGrayscaleContent(g, true));
    MHCSettings dg;
    dg.desktopGammaEnabled = true;
    CHECK(MhcGrayscaleContent(dg, true));
    CHECK_FALSE(MhcGrayscaleContent(dg, false));  // desktop gamma is HDR only
    CHECK(CombineLights(Light::None, Light::Off) == Light::Off);
    CHECK(CombineLights(Light::Off, Light::Configured) == Light::Configured);
    CHECK(CombineLights(Light::Configured, Light::Fault) == Light::Fault);
    CHECK(CombineLights(Light::None, Light::None) == Light::None);
}

TEST_CASE("ui_model: display labels fall back to the EDID maker and product code") {
    DisplayIdentity id;
    id.devicePath = L"\\\\?\\DISPLAY#AUS322A#5&14ca04b&2&UID4353#{e6f07b5f-ee97-4a90-b076-33f57bf4eaa7}";
    id.edidId = L"AUS322A-335544320";
    CHECK(DisplayLabel(id, L"PA32UCXR") == L"PA32UCXR");        // the OS name wins when present
    CHECK(DisplayLabel(id, L"") == L"ASUS 322A");               // EDIDs (and CRU overrides) often carry none
    id.edidId.clear();
    CHECK(DisplayLabel(id, L"") == L"ASUS 322A");               // device path when there is no EDID id
    DisplayIdentity lg;
    lg.edidId = L"GSM84CD-16843009";
    CHECK(DisplayLabel(lg, L"") == L"LG 84CD");
    DisplayIdentity unknownVendor;
    unknownVendor.edidId = L"ZZZ1234";
    CHECK(DisplayLabel(unknownVendor, L"") == L"ZZZ 1234");
    CHECK(DisplayLabel(DisplayIdentity{}, L"") == L"Display");
    DisplayIdentity named;
    named.friendlyName = L"Kitchen TV";
    named.edidId = L"SAM0F00";
    CHECK(DisplayLabel(named, L"") == L"Kitchen TV");
}

TEST_CASE("ui_model: mode badges") {
    CHECK(std::string(ModeBadge(Mode::HDR)) == "HDR");
    CHECK(std::string(ModeBadge(Mode::SDR)) == "SDR");
    CHECK(std::string(ModeBadge(Mode::AcmSdr)).find("ACM") != std::string::npos);
    CHECK(PipelineIsHdr(Mode::HDR));
    CHECK_FALSE(PipelineIsHdr(Mode::AcmSdr));
}

TEST_CASE("ui: number fields know the decimals they show (rounding-only commits are ignored)") {
    CHECK(ui::FormatDecimals("%.0f") == 0);
    CHECK(ui::FormatDecimals("%.4f") == 4);
    CHECK(ui::FormatDecimals("%f") == 6);
    CHECK(ui::FormatDecimals("x = %.2f nits") == 2);
    CHECK(ui::FormatDecimals("plain") == 6);
}

TEST_CASE("ui_snapshot: when a connected display's cube is off the screen (MEASURED, the DLC record)") {
    Snapshot s;
    s.running = true;
    DisplayRow r;
    r.liveIndex = 0;
    r.mode = Mode::HDR;
    CHECK_FALSE(CubeOffScreen(s, r, true));
    CHECK_FALSE(CubeOffScreen(s, r, false));
    // Suspended: both modes (nothing live runs at all).
    s.suspended = true;
    CHECK(CubeOffScreen(s, r, true));
    CHECK(CubeOffScreen(s, r, false));
    s.suspended = false;
    // The engine down: only the mode the display is in; the other shows what would run there.
    s.running = false;
    CHECK(CubeOffScreen(s, r, true));
    CHECK_FALSE(CubeOffScreen(s, r, false));
    r.mode = Mode::AcmSdr;
    CHECK(CubeOffScreen(s, r, false));
    CHECK_FALSE(CubeOffScreen(s, r, true));
    // An unknown mode faults nothing, as the lights do; a remembered display is never on screen to begin with.
    r.mode = Mode::Unknown;
    CHECK_FALSE(CubeOffScreen(s, r, false));
    CHECK_FALSE(CubeOffScreen(s, r, true));
    r.mode = Mode::HDR;
    r.liveIndex = -1;
    CHECK_FALSE(CubeOffScreen(s, r, true));
    r.liveIndex = 0;
    // Hook mode: the injected hook draws the cube, also while a dead overlay thread waits for its restart.
    s.hookMode = true;
    s.hookActive = true;
    s.running = false;
    CHECK_FALSE(CubeOffScreen(s, r, true));
    s.running = true;
    s.hookActive = false;
    CHECK(CubeOffScreen(s, r, true));
}

TEST_CASE("front door: SDR CONTENT: GAMMA 2.2 is offered to an HDR display with nothing else in its HDR profile") {
    MonitorSettings ms;   // a fresh install
    CHECK(HdrMhcOnlyDesktopGamma(ms.hdrMHC));
    CHECK(SdrGammaOffer(ms, true, Mode::HDR, true) == GammaOffer::Off);
    // Not offered: SDR (legacy or ACM), the other side shown, not connected, mode unknown.
    CHECK(SdrGammaOffer(ms, true, Mode::SDR, false) == GammaOffer::None);
    CHECK(SdrGammaOffer(ms, true, Mode::AcmSdr, false) == GammaOffer::None);
    CHECK(SdrGammaOffer(ms, true, Mode::AcmSdr, true) == GammaOffer::None);   // SDR display, its HDR side shown
    CHECK(SdrGammaOffer(ms, true, Mode::HDR, false) == GammaOffer::None);     // HDR display, its SDR side shown
    CHECK(SdrGammaOffer(ms, false, Mode::HDR, true) == GammaOffer::None);
    CHECK(SdrGammaOffer(ms, true, Mode::Unknown, true) == GammaOffer::None);

    // On, with the neutral profile it installed: still offered (switching it off is as easy).
    ms.hdrMHC.enabled = true;
    ms.hdrMHC.profileName = L"DesktopLUT_Mon0_HDR_1.icm";
    ms.hdrMHC.desktopGammaEnabled = true;
    CHECK(SdrGammaOffer(ms, true, Mode::HDR, true) == GammaOffer::On);
    // The existing GRAYSCALE switch turned it off and kept the neutral profile: offered, off.
    ms.hdrMHC.desktopGammaEnabled = false;
    CHECK(SdrGammaOffer(ms, true, Mode::HDR, true) == GammaOffer::Off);
    // The SDR side's settings do not matter to it.
    ms.sdrMHC.primariesEnabled = true;
    ms.sdrPath = L"x.cube";
    CHECK(SdrGammaOffer(ms, true, Mode::HDR, true) == GammaOffer::Off);

    // Anything else in the HDR profile: not offered (GRAYSCALE's DESKTOP GAMMA switch is the one).
    auto with = [](void (*set)(MHCSettings&)) {
        MonitorSettings m;
        set(m.hdrMHC);
        return SdrGammaOffer(m, true, Mode::HDR, true);
    };
    CHECK(with([](MHCSettings& m) { m.sourceFilePath = L"cal.cube"; m.sourceIs1DCube = true; }) == GammaOffer::None);
    CHECK(with([](MHCSettings& m) { m.hasPerChannelTRC = true; }) == GammaOffer::None);
    CHECK(with([](MHCSettings& m) { m.primariesEnabled = true; }) == GammaOffer::None);
    CHECK(with([](MHCSettings& m) { m.whiteBalanceEnabled = true; m.whiteBalanceWx = 0.31f; }) == GammaOffer::None);
    CHECK(with([](MHCSettings& m) { m.baseGrayscale.enabled = true; m.baseGrayscale.initLinearPQ(); }) == GammaOffer::None);
    CHECK(with([](MHCSettings& m) { m.correctionGrayscale.enabled = true; m.correctionGrayscale.initLinearPQ(); }) ==
          GammaOffer::None);
    CHECK(with([](MHCSettings& m) { m.bypassGrayscale = true; }) == GammaOffer::None);
    CHECK(with([](MHCSettings& m) { m.bypassPrimaries = true; }) == GammaOffer::None);
    CHECK(with([](MHCSettings& m) { m.refreshTrimEnabled = true; }) == GammaOffer::None);
    // ...but a switched-on white balance left at D65, or a switched-on curve with no points, is nothing.
    CHECK(with([](MHCSettings& m) { m.whiteBalanceEnabled = true; }) == GammaOffer::Off);
    CHECK(with([](MHCSettings& m) { m.correctionGrayscale.enabled = true; m.correctionGrayscale.points.clear(); }) ==
          GammaOffer::Off);
}

TEST_CASE("front door: the offer says which peak HDR apps are told") {
    auto has = [](const std::string& s, const char* part) { return s.find(part) != std::string::npos; };
    MHCSettings m;
    CHECK(has(SdrGammaPeakNote(m, false, 600.0f, 600.0f), "keep being told 600 nits"));
    CHECK(has(SdrGammaPeakNote(m, false, 0.0f, 1600.0f), "told 1600 nits, the EDID's peak"));
    CHECK(has(SdrGammaPeakNote(m, false, 0.0f, 0.0f), "No HDR peak known"));
    CHECK(has(SdrGammaPeakNote(m, false, 10000.0f, 1600.0f), "10000 nits (WINDOWS TONE MAP)"));
    m.enabled = true;
    m.profileName = L"DesktopLUT_Mon0_HDR_1.icm";
    m.desktopGammaEnabled = true;
    m.panelPeakNits = 600.0f;
    CHECK(has(SdrGammaPeakNote(m, true, 600.0f, 1600.0f), "told 600 nits, as before"));
    m.panelPeakNits = 0.0f;
    CHECK(has(SdrGammaPeakNote(m, true, 1000.0f, 0.0f), "the 1000-nit default: no peak was known"));
    m.reportPeakMax = true;
    CHECK(has(SdrGammaPeakNote(m, true, 10000.0f, 0.0f), "10000 nits (WINDOWS TONE MAP)"));
}

TEST_CASE("tone map: DISPLAY PEAK says where its value came from") {
    auto has = [](const std::string& s, const char* part) { return s.find(part) != std::string::npos; };
    // Seeded from a 1600-nit EDID (rounded to 10 nits).
    CHECK(has(DisplayPeakTip(1600.0f, 1600.0f), "From the panel's EDID: 1600 nits"));
    CHECK(has(DisplayPeakTip(1730.0f, 1729.3f), "From the panel's EDID: 1729 nits"));
    // Under 400 nits the EDID's value is not taken: the default stays, and the tooltip says why.
    CHECK(has(DisplayPeakTip(1000.0f, 350.0f), "The 1000-nit default: the EDID's 350 nits is under 400."));
    // No EDID peak at all.
    CHECK(has(DisplayPeakTip(1000.0f, 0.0f), "The 1000-nit default: the panel declares no HDR peak."));
    // Set by the user (or by DLC): the EDID's value is given for comparison.
    CHECK(has(DisplayPeakTip(1450.0f, 1600.0f), "The panel's EDID declares 1600 nits."));
    CHECK(has(DisplayPeakTip(1450.0f, 0.0f), "The panel declares no HDR peak."));
    // Every form first says what the value does.
    CHECK(has(DisplayPeakTip(1600.0f, 1600.0f), "The brightest the tone map lets highlights go"));
}

// The FALD inspector's DETAILS row (fald_core_status.h FaldPanelFileSummary): the grid, the transfer, the zone
// statistic, then only the optional terms the file carries.
TEST_CASE("ui: a FALD panel file's summary names its grid, mode, statistic and optional terms") {
    FaldPanelParams p;
    p.cols = 48; p.rows = 48;
    p.transfer = FALD_TRANSFER_PQ;
    CHECK(FaldPanelFileSummary(p) == L"48x48 zones \u00B7 HDR (PQ) \u00B7 area");   // an FLD1-FLD3 HDR file
    p.statKind = FALD_STAT_CTXPOW;   // FLD5
    p.hasBoost = true; p.boostN = 3;
    CHECK(FaldPanelFileSummary(p) == L"48x48 zones \u00B7 HDR (PQ) \u00B7 context \u00B7 boost");
    p.boostN = 0;                    // a boost flag without steps is no boost
    p.hasPedColour = true;
    CHECK(FaldPanelFileSummary(p) == L"48x48 zones \u00B7 HDR (PQ) \u00B7 context \u00B7 colour pedestal");
    FaldPanelParams s;
    s.cols = 32; s.rows = 18;
    s.transfer = FALD_TRANSFER_GAMMA;
    s.sdrGamma = 2.2f;
    CHECK(FaldPanelFileSummary(s) == L"32x18 zones \u00B7 SDR (gamma 2.20) \u00B7 area");
    s.sdrGamma = 0.0f;               // not measured
    CHECK(FaldPanelFileSummary(s) == L"32x18 zones \u00B7 SDR (gamma) \u00B7 area");
    // A file that does not exist gives no summary (and the refusal says why).
    std::wstring why, summary = L"stale";
    wchar_t tmp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tmp);
    const std::wstring missing = std::wstring(tmp) + L"desktoplut_no_such_panel_" + std::to_wstring(GetCurrentProcessId()) + L".bin";
    CHECK(FaldPanelFileRefusal(missing, true, 0, 0, &why, &summary) == DWM_HOOK_FALD_REFUSAL_NO_FILE);
    CHECK(summary.empty());
}

// ---- STAR TUNING [AUTO | CUSTOM] (act::SetFaldStarAuto, act::FaldStarEffectiveOf) ---------------------------------

namespace {
// A 16 x 9 zone TV: AUTO resolves to 160 / 640 px^2, reach 2, REACH 2, KEEP 110 nits, span 25 px.
FaldStarPanelFacts TvFacts() {
    FaldStarPanelFacts f;
    f.valid = true;
    f.cols = 16; f.rows = 9; f.latW = 3840; f.latH = 2160;
    f.halfRing = 2;
    f.area0 = 18000.0f; f.tmin = 0.002f; f.white = 300.0f;
    return f;
}
bool StoredAre(const FaldStarfieldSettings& s, float lo, float hi, unsigned reach, unsigned even, float keep) {
    return s.areaLo == lo && s.areaHi == hi && s.reach == reach && s.evenReach == even && s.keepNits == keep;
}
}  // namespace

TEST_CASE("STAR TUNING: the first switch to CUSTOM starts from the AUTO numbers, the user's own are never overwritten") {
    const FaldStarPanelFacts tv = TvFacts();
    FaldSettings f;
    REQUIRE(f.star.autoTune);                                    // the default
    f.star.even = 0.6f; f.star.targetSigma = 1.5f; f.star.enabled = true;

    CHECK_FALSE(act::SetFaldStarAuto(f, true, tv));              // the same value: no edit, nothing stored
    CHECK(StoredAre(f.star, 40, 160, 2, 8, 100));

    CHECK(act::SetFaldStarAuto(f, false, tv));
    CHECK_FALSE(f.star.autoTune);
    CHECK(StoredAre(f.star, 160, 640, 2, 2, 110));               // what AUTO had on screen
    CHECK(f.star.even == 0.6f); CHECK(f.star.targetSigma == 1.5f); CHECK(f.star.enabled);   // the rest is not AUTO's
    CHECK_FALSE(act::SetFaldStarAuto(f, false, tv));

    // back to AUTO and to CUSTOM again: the numbers are the user's now (even another panel file's AUTO leaves them)
    f.star.keepNits = 300.0f;
    CHECK(act::SetFaldStarAuto(f, true, tv));
    CHECK(StoredAre(f.star, 160, 640, 2, 2, 300));
    FaldStarPanelFacts other = tv;
    other.cols = 96; other.rows = 54; other.area0 = 300.0f;
    CHECK(act::SetFaldStarAuto(f, false, other));
    CHECK(StoredAre(f.star, 160, 640, 2, 2, 300));

    // one number moved from the old defaults is enough to be the user's
    FaldSettings moved;
    moved.star.evenReach = 5;
    CHECK(act::SetFaldStarAuto(moved, false, tv));
    CHECK(StoredAre(moved.star, 40, 160, 2, 5, 100));

    // no usable panel file: AUTO ran on the old defaults, CUSTOM starts there
    FaldSettings none;
    CHECK(act::SetFaldStarAuto(none, false, FaldStarPanelFacts{}));
    CHECK_FALSE(none.star.autoTune);
    CHECK(StoredAre(none.star, 40, 160, 2, 8, 100));
}

TEST_CASE("STAR TUNING: switching to CUSTOM never moves the numbers in effect") {
    for (const FaldStarPanelFacts& facts : { TvFacts(), FaldStarPanelFacts{} }) {
        FaldSettings f;
        const act::FaldStarEffective before = act::FaldStarEffectiveOf(f.star, facts);
        CHECK(std::string(before.source) == (facts.valid ? "auto" : "fallback"));
        REQUIRE(act::SetFaldStarAuto(f, false, facts));
        const act::FaldStarEffective after = act::FaldStarEffectiveOf(f.star, facts);
        CHECK(std::string(after.source) == "custom");
        CHECK(after.v.areaLo == before.v.areaLo); CHECK(after.v.areaHi == before.v.areaHi);
        CHECK(after.v.reach == before.v.reach); CHECK(after.v.evenReach == before.v.evenReach);
        CHECK(after.v.keepNits == before.v.keepNits); CHECK(after.v.span == before.v.span);
    }
}

TEST_CASE("STAR TUNING: the numbers in effect — AUTO ignores the stored ones, CUSTOM shows them as the layer clamps them") {
    FaldStarfieldSettings s;
    s.areaLo = 30.0f; s.areaHi = 107.0f; s.reach = 3; s.evenReach = 5; s.keepNits = 250.0f;
    act::FaldStarEffective e = act::FaldStarEffectiveOf(s, TvFacts());
    CHECK(std::string(e.source) == "auto");
    CHECK(e.v.areaLo == 160.0f); CHECK(e.v.areaHi == 640.0f); CHECK(e.v.reach == 2u); CHECK(e.v.evenReach == 2u);
    CHECK(e.v.keepNits == 110.0f); CHECK(e.v.span == 25u);
    e = act::FaldStarEffectiveOf(s, FaldStarPanelFacts{});
    CHECK(std::string(e.source) == "fallback");
    CHECK(FaldStarIsV1Defaults(e.v.keepNits, e.v.evenReach, e.v.areaLo, e.v.areaHi, e.v.reach)); CHECK(e.v.span == 12u);
    s.autoTune = false;
    e = act::FaldStarEffectiveOf(s, TvFacts());                  // CUSTOM: the panel file has no say
    CHECK(std::string(e.source) == "custom");
    CHECK(e.v.areaLo == 30.0f); CHECK(e.v.areaHi == 107.0f); CHECK(e.v.reach == 3u); CHECK(e.v.evenReach == 5u);
    CHECK(e.v.keepNits == 250.0f); CHECK(e.v.span == 10u);
    s.areaHi = 10.0f; s.evenReach = 99; s.keepNits = -1.0f;      // out of range: clamped, and the span follows
    e = act::FaldStarEffectiveOf(s, TvFacts());
    CHECK(e.v.areaHi == 30.0f); CHECK(e.v.evenReach == FALD_STAR_EVEN_REACH_MAX); CHECK(e.v.keepNits == 0.0f);
    CHECK(e.v.span == 5u);
}
