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
        in.hookMode = false;                     // the overlay is the engine
        in.hookUp = false;
        const MhcFallbackVerdict v = PlanMhcFallback(in);
        CHECK(v.state == MhcFallbackState::NotApplied);
        CHECK(v.why == MhcFallbackWhy::HookOff);
        CHECK_FALSE(v.wantsLiveLayers);          // never starts the overlay for it
    }
    {
        MhcFallbackInput in = Standing();
        in.suspended = true;                     // DWM HOOK is the engine, just suspended by the user
        in.hookUp = false;
        const MhcFallbackVerdict v = PlanMhcFallback(in);
        CHECK(v.state == MhcFallbackState::NotApplied);
        CHECK(v.why == MhcFallbackWhy::HookDown);
        CHECK_FALSE(v.wantsLiveLayers);          // respects Suspend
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
        CHECK(IccTagTableReadable(d.data(), d.size()));
        CHECK_FALSE(IccTagTableReadable(d.data(), d.size() - 12));     // truncated tag table fails closed in ProbeProfileFile
        CHECK_FALSE(IccHasCalibrationTags(d.data(), d.size() - 12));
        d[128] = 0xFF;                                                 // >1024 tags fails closed too
        CHECK_FALSE(IccTagTableReadable(d.data(), d.size()));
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

TEST_CASE("mhc fallback: hook active-work gate covers standing-MHC-only and preview-only setups") {
    CHECK_FALSE(DwmHookHasActiveWork(0, false, false, 0, 0));
    CHECK(DwmHookHasActiveWork(1, false, false, 0, 0));
    CHECK(DwmHookHasActiveWork(0, true, false, 0, 0));
    CHECK(DwmHookHasActiveWork(0, false, true, 0, 0));
    // Standing MHC only (no LUT, no tonemap, no FALD): must install hooks and block DirectFlip.
    CHECK(DwmHookHasActiveWork(0, false, false, 0, 1));
    // Live edit preview only: same.
    CHECK(DwmHookHasActiveWork(0, false, false, 1, 0));
}

TEST_CASE("mhc fallback: before-associate target lookup survives sourceId renumbering via ownDevice") {
    const LUID kA = { 73575, 0 };
    const LUID kB = { 99999, 0 };
    const std::wstring kBenq = L"\\\\?\\DISPLAY#BNQ802E#5&14ca04b&2&UID4355#{e6f07b5f-ee97-4a90-b076-33f57bf4eaa7}";
    const std::wstring kBenqLower = L"\\\\?\\display#bnq802e#5&14ca04b&2&uid4355#{e6f07b5f-ee97-4a90-b076-33f57bf4eaa7}";
    const std::wstring kPa32 = L"\\\\?\\DISPLAY#AUS322A#5&14ca04b&2&UID4353#{e6f07b5f-ee97-4a90-b076-33f57bf4eaa7}";

    std::vector<MhcStagedTarget> entries = {
        { false, true, kA, 0, kPa32 },
        { true,  true, kA, 1, kBenq },
    };
    // Topology change renumbered BenQ from sourceId 1 -> 2: ownDevice still finds staged monitor 1 (case-insensitive).
    CHECK(FindStagedMhcFallbackTarget(entries, kA, 2, kBenqLower) == 1);
    // Topology change gave PA32 BenQ's old sourceId 1: known-different ownDevice must NOT false-match BenQ!
    CHECK(FindStagedMhcFallbackTarget(entries, kA, 1, kPa32) == -1);
    // Unstaged monitor is never returned.
    CHECK(FindStagedMhcFallbackTarget(entries, kA, 0, kPa32) == -1);
    // Empty ownDevice falls back to (adapterId, sourceId).
    CHECK(FindStagedMhcFallbackTarget(entries, kA, 1, L"") == 1);
    CHECK(FindStagedMhcFallbackTarget(entries, kB, 1, L"") == -1);
    CHECK(FindStagedMhcFallbackTarget(entries, kA, 2, L"") == -1);
}

TEST_CASE("mhc fallback: acknowledgement timeout resets on HookDown/held -> Software without flapping HookSilent") {
    const ULONGLONG t0 = 1000, t5 = 6500, t10 = 12000;
    // First staged: starts now.
    CHECK(NextMhcFallbackStagedTick(false, MhcFallbackState::Off, MhcFallbackWhy::None, false,
                                    MhcFallbackState::NotApplied, t0, t5) == t5);
    // Still waiting for hook attach (HookDown -> HookDown): keeps original tick.
    CHECK(NextMhcFallbackStagedTick(true, MhcFallbackState::NotApplied, MhcFallbackWhy::HookDown, false,
                                    MhcFallbackState::NotApplied, t0, t5) == t0);
    // Hook came up after a 5 s retry (HookDown -> Software): fresh ack window from now.
    CHECK(NextMhcFallbackStagedTick(true, MhcFallbackState::NotApplied, MhcFallbackWhy::HookDown, false,
                                    MhcFallbackState::Software, t0, t5) == t5);
    // Preview hold ended (held -> Software): fresh ack window from now.
    CHECK(NextMhcFallbackStagedTick(true, MhcFallbackState::Software, MhcFallbackWhy::None, true,
                                    MhcFallbackState::Software, t0, t5) == t5);
    // Ongoing Software wait: keeps tick so kAckWaitMs eventually expires.
    CHECK(NextMhcFallbackStagedTick(true, MhcFallbackState::Software, MhcFallbackWhy::None, false,
                                    MhcFallbackState::Software, t5, t10) == t5);
    // Already latched HookSilent: keeps old tick so subsequent verifies do not flap out of HookSilent.
    CHECK(NextMhcFallbackStagedTick(true, MhcFallbackState::NotApplied, MhcFallbackWhy::HookSilent, false,
                                    MhcFallbackState::Software, t0, t10) == t0);
}

TEST_CASE("mhc fallback: a standing stage follows its display, never the index, across a re-enumeration") {
    const std::wstring benq = LR"(\\?\DISPLAY#BNQ802E#5&1&UID1#{e6f07b5f})";
    const std::wstring pa32 = LR"(\\?\DISPLAY#AUS322A#5&1&UID2#{e6f07b5f})";
    // Built for the BenQ at index 1; nothing moved.
    CHECK(ResolveMhcStandingDisplay(1, benq, { pa32, benq }) == 1);
    // Re-enumerated: index 1 is the PA32 now, the BenQ is at 0 -> follow it (case-insensitive like Windows).
    CHECK(ResolveMhcStandingDisplay(1, benq, { LR"(\\?\display#bnq802e#5&1&uid1#{E6F07B5F})", pa32 }) == 0);
    // The BenQ left: no position at all (never the PA32 that inherited its index).
    CHECK(ResolveMhcStandingDisplay(1, benq, { pa32, LR"(\\?\DISPLAY#GSM84CD#x)" }) == -1);
    CHECK(ResolveMhcStandingDisplay(0, benq, {}) == -1);
    // No identity recorded: the index, while in range.
    CHECK(ResolveMhcStandingDisplay(1, L"", { pa32, benq }) == 1);
    CHECK(ResolveMhcStandingDisplay(2, L"", { pa32, benq }) == -1);
    CHECK(ResolveMhcStandingDisplay(-1, L"", { pa32 }) == -1);
}

// maintenance.verify_mhc straight after mhc.apply (C++ DoVerifyMhc): the decision ran before dwm.exe presented the new
// stage and cached "not shown" until the acknowledgement poll. The verify asks the hook again, for Software only.
TEST_CASE("mhc fallback: verify reads the hook's acknowledgement live, for a display the hook stands in for only") {
    CHECK(MhcFallbackShownNow(MhcFallbackState::Software, false, true));     // drawn since the decision ran
    CHECK(MhcFallbackShownNow(MhcFallbackState::Software, true, false));     // the decision saw it drawn
    CHECK_FALSE(MhcFallbackShownNow(MhcFallbackState::Software, false, false));   // not drawn yet: still pending
    for (MhcFallbackState s : { MhcFallbackState::Off, MhcFallbackState::Hardware, MhcFallbackState::NotApplied,
                                MhcFallbackState::Stale }) {
        CHECK_FALSE(MhcFallbackShownNow(s, false, true));   // an acknowledgement never makes another state "drawn"
    }
}
