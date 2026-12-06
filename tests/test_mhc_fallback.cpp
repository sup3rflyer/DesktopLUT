#include "doctest.h"
#include "mhc_fallback.h"
#include "../shared/dwm_hook_config.h"
#include <cstddef>
#include <cstring>
#include <string>
#include <vector>

// ============================================================================
// A display Windows cannot send a calibration to (src/mhc_fallback.h): the decision, pure. No Windows calls.
// The situation (2026-12-06): the owner's LG TV in standby is listed first under every GDI source; the BenQ then gets
// nothing from Windows, and the DWM hook may apply its MHC profile instead — only where it is known that the display's
// hardware holds nothing.
// ============================================================================

namespace {

const wchar_t* kWanted = L"DesktopLUT_Display2_SDR_1733480000.icm";
const wchar_t* kOlder = L"DesktopLUT_Display2_SDR_1733000000.icm";

// The case the hook stands in for: store another monitor's, SDR, a profile wanted, the hardware holds nothing, the
// hook is the engine and attached.
MhcFallbackInput Standing() {
    MhcFallbackInput in;
    in.storeKnown = true;
    in.storeForeign = true;
    in.sdrList = true;
    in.wanted = true;
    in.wantedName = kWanted;
    in.hardwareKnown = true;
    in.hardwareName.clear();
    in.hookMode = true;
    in.hookUp = true;
    return in;
}

std::vector<uint8_t> Icc(const std::vector<uint32_t>& tags, bool acsp = true) {
    std::vector<uint8_t> d(132 + tags.size() * 12, 0);
    auto put = [&](size_t at, uint32_t v) {
        d[at] = (uint8_t)(v >> 24); d[at + 1] = (uint8_t)(v >> 16); d[at + 2] = (uint8_t)(v >> 8); d[at + 3] = (uint8_t)v;
    };
    if (acsp) put(36, 0x61637370u);
    put(128, (uint32_t)tags.size());
    for (size_t i = 0; i < tags.size(); i++) put(132 + i * 12, tags[i]);
    return d;
}

}  // namespace

TEST_CASE("mhc fallback: the hook stands in only where the hardware is known to hold nothing") {
    const MhcFallbackVerdict v = PlanMhcFallback(Standing());
    CHECK(v.state == MhcFallbackState::Software);
    CHECK(v.why == MhcFallbackWhy::None);
    CHECK(v.wantsLiveLayers);
}

TEST_CASE("mhc fallback: never in a normal setup, never in HDR, never on an unknown store") {
    {
        MhcFallbackInput in = Standing();
        in.storeForeign = false;                 // the display's store is its own: Windows applies the profile
        const MhcFallbackVerdict v = PlanMhcFallback(in);
        CHECK(v.state == MhcFallbackState::Off);
        CHECK_FALSE(v.wantsLiveLayers);
    }
    {
        MhcFallbackInput in = Standing();
        in.storeKnown = false;                   // the store's monitor was not found
        CHECK(PlanMhcFallback(in).state == MhcFallbackState::Off);
    }
    {
        MhcFallbackInput in = Standing();
        in.sdrList = false;                      // HDR (or the mode could not be read): not built
        const MhcFallbackVerdict v = PlanMhcFallback(in);
        CHECK(v.state == MhcFallbackState::Off);
        CHECK_FALSE(v.wantsLiveLayers);
    }
    {
        MhcFallbackInput in;                     // nothing known at all
        CHECK(PlanMhcFallback(in).state == MhcFallbackState::Off);
    }
}

TEST_CASE("mhc fallback: a calibration in the hardware is never applied a second time") {
    {
        MhcFallbackInput in = Standing();
        in.hardwareName = kWanted;               // exactly the wanted profile: nothing to do
        const MhcFallbackVerdict v = PlanMhcFallback(in);
        CHECK(v.state == MhcFallbackState::Hardware);
        CHECK_FALSE(v.wantsLiveLayers);
    }
    {
        MhcFallbackInput in = Standing();
        in.hardwareName = L"desktoplut_display2_sdr_1733480000.ICM";   // names compare without case
        CHECK(PlanMhcFallback(in).state == MhcFallbackState::Hardware);
    }
    {
        MhcFallbackInput in = Standing();
        in.hardwareName = kOlder;                // an older calibration of ours: the hook cannot undo it
        const MhcFallbackVerdict v = PlanMhcFallback(in);
        CHECK(v.state == MhcFallbackState::Stale);
        CHECK_FALSE(v.wantsLiveLayers);
    }
    {
        MhcFallbackInput in = Standing();
        in.hardwareName = L"BenQ PD2700U.icm";   // another program's calibration: not ours to stack on either
        const MhcFallbackVerdict v = PlanMhcFallback(in);
        CHECK(v.state == MhcFallbackState::Stale);
        CHECK_FALSE(v.wantsLiveLayers);
    }
}

TEST_CASE("mhc fallback: what the hardware holds is unknown = not applied, said, never guessed") {
    MhcFallbackInput in = Standing();
    in.hardwareKnown = false;
    const MhcFallbackVerdict v = PlanMhcFallback(in);
    CHECK(v.state == MhcFallbackState::NotApplied);
    CHECK(v.why == MhcFallbackWhy::HardwareUnknown);
    CHECK_FALSE(v.wantsLiveLayers);

    in.wanted = false;                           // and nothing wanted: nothing to say
    CHECK(PlanMhcFallback(in).state == MhcFallbackState::Off);
}

TEST_CASE("mhc fallback: nothing wanted") {
    MhcFallbackInput in = Standing();
    in.wanted = false;
    in.wantedName.clear();
    CHECK(PlanMhcFallback(in).state == MhcFallbackState::Off);          // nothing in the hardware either

    in.hardwareName = kOlder;                    // a removed profile of ours stays in the hardware
    const MhcFallbackVerdict v = PlanMhcFallback(in);
    CHECK(v.state == MhcFallbackState::Stale);
    CHECK_FALSE(v.wantsLiveLayers);

    in.hardwareName = L"BenQ PD2700U.icm";       // somebody else's profile is none of our business
    CHECK(PlanMhcFallback(in).state == MhcFallbackState::Off);
}

TEST_CASE("mhc fallback: where the hook cannot stand in, it says why") {
    {
        MhcFallbackInput in = Standing();
        in.faldOn = true;                        // the stage is not combined with the FALD layer
        const MhcFallbackVerdict v = PlanMhcFallback(in);
        CHECK(v.state == MhcFallbackState::NotApplied);
        CHECK(v.why == MhcFallbackWhy::Fald);
        CHECK_FALSE(v.wantsLiveLayers);
    }
    {
        MhcFallbackInput in = Standing();
        in.hookMode = false;                     // the overlay is the engine (or the live layers are suspended)
        in.hookUp = false;
        const MhcFallbackVerdict v = PlanMhcFallback(in);
        CHECK(v.state == MhcFallbackState::NotApplied);
        CHECK(v.why == MhcFallbackWhy::HookOff);
        CHECK_FALSE(v.wantsLiveLayers);          // never starts the overlay for it
    }
    {
        MhcFallbackInput in = Standing();
        in.hookUp = false;                       // the hook is the engine but not attached: it is asked for
        const MhcFallbackVerdict v = PlanMhcFallback(in);
        CHECK(v.state == MhcFallbackState::NotApplied);
        CHECK(v.why == MhcFallbackWhy::HookDown);
        CHECK(v.wantsLiveLayers);
    }
    {
        MhcFallbackInput in = Standing();
        in.faldOn = true;                        // FALD wins over the hook's state: no live-layer need of ours
        in.hookUp = false;
        const MhcFallbackVerdict v = PlanMhcFallback(in);
        CHECK(v.why == MhcFallbackWhy::Fald);
        CHECK_FALSE(v.wantsLiveLayers);
    }
}

TEST_CASE("mhc fallback: every state and reason has a name") {
    CHECK(std::string(MhcFallbackStateName(MhcFallbackState::Off)) == "off");
    CHECK(std::string(MhcFallbackStateName(MhcFallbackState::Hardware)) == "hardware");
    CHECK(std::string(MhcFallbackStateName(MhcFallbackState::Software)) == "software");
    CHECK(std::string(MhcFallbackStateName(MhcFallbackState::NotApplied)) == "not_applied");
    CHECK(std::string(MhcFallbackStateName(MhcFallbackState::Stale)) == "stale");
    CHECK(std::string(MhcFallbackWhyName(MhcFallbackWhy::None)).empty());
    for (MhcFallbackWhy w : { MhcFallbackWhy::HardwareUnknown, MhcFallbackWhy::Fald, MhcFallbackWhy::HookOff,
                              MhcFallbackWhy::HookDown, MhcFallbackWhy::HookSilent, MhcFallbackWhy::NoProfileData })
        CHECK_FALSE(std::string(MhcFallbackWhyName(w)).empty());
}

TEST_CASE("mhc fallback: a profile carries a calibration when it has an MHC2 or a vcgt tag") {
    const uint32_t kMhc2 = 0x4D484332u, kVcgt = 0x76636774u, kDesc = 0x64657363u, kWtpt = 0x77747074u;
    {
        const auto d = Icc({ kDesc, kWtpt, kMhc2 });
        CHECK(IccHasCalibrationTags(d.data(), d.size()));
    }
    {
        const auto d = Icc({ kVcgt });
        CHECK(IccHasCalibrationTags(d.data(), d.size()));
    }
    {
        const auto d = Icc({ kDesc, kWtpt });    // a plain characterisation profile
        CHECK_FALSE(IccHasCalibrationTags(d.data(), d.size()));
    }
    {
        const auto d = Icc({});
        CHECK_FALSE(IccHasCalibrationTags(d.data(), d.size()));
    }
    {
        const auto d = Icc({ kMhc2 }, /*acsp=*/false);   // not a profile
        CHECK_FALSE(IccHasCalibrationTags(d.data(), d.size()));
    }
    {
        auto d = Icc({ kDesc, kMhc2 });
        CHECK_FALSE(IccHasCalibrationTags(d.data(), d.size() - 12));   // the tag table runs past the data
        d[128] = 0xFF;                                                // an absurd tag count
        CHECK_FALSE(IccHasCalibrationTags(d.data(), d.size()));
    }
    CHECK_FALSE(IccHasCalibrationTags(nullptr, 4096));
    const uint8_t tiny[16] = {};
    CHECK_FALSE(IccHasCalibrationTags(tiny, sizeof(tiny)));
}

TEST_CASE("mhc fallback: what the hardware holds, from the default of the display's own key") {
    const std::wstring none;
    // A real calibration profile whose file is there.
    CHECK(MhcHardwareHolds(kWanted, true, false, true, none) == kWanted);
    // No entry / a file that is gone / one of our identity stand-ins / a profile without a calibration: nothing.
    CHECK(MhcHardwareHolds(L"", false, false, false, none).empty());
    CHECK(MhcHardwareHolds(kWanted, false, false, false, none).empty());
    CHECK(MhcHardwareHolds(L"DesktopLUT_Display2_SDR_Identity.icm", true, true, true, none).empty());
    CHECK(MhcHardwareHolds(L"sRGB Color Space Profile.icm", true, false, false, none).empty());
    // Seen in the hardware earlier and the file has gone since: it is still in the hardware.
    CHECK(MhcHardwareHolds(kOlder, false, false, false, kOlder) == kOlder);
    CHECK(MhcHardwareHolds(L"", false, false, false, kOlder) == kOlder);
    // A readable default wins over what was seen earlier.
    CHECK(MhcHardwareHolds(kWanted, true, false, true, kOlder) == kWanted);
}

TEST_CASE("mhc fallback: the standing-stage block's layout (shared with the DLL)") {
    CHECK(offsetof(DwmHookMhcStandingEntry, matrix) == 32u);
    CHECK(offsetof(DwmHookMhcStandingEntry, lut) == 80u);
    CHECK(sizeof(DwmHookMhcStandingEntry) == 80u + 3u * 4u * DWM_HOOK_MHC_PREVIEW_LUT_MAX);
    CHECK(offsetof(DwmHookMhcStanding, entry) == 16u);
    CHECK(offsetof(DwmHookMhcStanding, ackGen) == 16u + sizeof(DwmHookMhcStandingEntry) * MAX_DWM_HOOK_MONITORS);
    CHECK(sizeof(DwmHookMhcStanding) == offsetof(DwmHookMhcStanding, ackGen) + 4u * MAX_DWM_HOOK_MONITORS);
    CHECK(sizeof(DwmHookSharedConfig) == 464u);   // the config grew by nothing: the generation took the reserved word
}
