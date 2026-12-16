"""Machine-readable DesktopLUT API contract for parent-app implementation."""

from __future__ import annotations

import json
from dataclasses import asdict, dataclass
from pathlib import Path
from typing import Any

from .desktoplut_client import CONTRACT_VERSION, DEFAULT_PIPE_NAME


@dataclass(frozen=True)
class ApiParamSpec:
    type: str
    required: bool = True
    description: str = ""
    values: list[str] | None = None

    def as_dict(self) -> dict[str, Any]:
        payload = asdict(self)
        if self.values is None:
            payload.pop("values")
        return payload


@dataclass(frozen=True)
class ApiMethodSpec:
    method: str
    purpose: str
    params: dict[str, ApiParamSpec]
    result: dict[str, str]
    mutates_state: bool
    gui_thread_required: bool
    # Contract disposition (fable Phase 9): "active" = driven by the current DLC;
    # "legacy" = retained pipe surface with no current DLC caller (kept for
    # completeness / a documented future direction — do not remove server-side
    # without checking this spec's description).
    status: str = "active"

    def as_dict(self) -> dict[str, Any]:
        payload = asdict(self)
        payload["params"] = {name: spec.as_dict() for name, spec in self.params.items()}
        return payload


def _mode_param() -> ApiParamSpec:
    return ApiParamSpec("string", description="Target DesktopLUT mode.", values=["SDR", "HDR"])


def _monitor_param() -> ApiParamSpec:
    return ApiParamSpec("integer", description="Zero-based DesktopLUT monitor index.")


def build_desktoplut_api_spec() -> dict[str, Any]:
    """Return the API contract DLC expects the DesktopLUT pipe server to expose."""

    methods = [
        ApiMethodSpec(
            "state.get",
            "Return current DesktopLUT automation state.",
            {},
            {
                "running": "boolean",
                "suspended": "boolean (user Suspend switch; a DLC apply clears it — see DesktopLUT event log)",
                "corrections_enabled": "boolean (the OVERLAY-draw flag, NOT 'a correction is live' — "
                                       "false in DWM-hook mode even with a cube loaded; see ../docs/NAMING.md S4)",
                "calibration_mode": "object or null",
                "mhc": "object keyed by '<monitor>:<MODE>'; each entry {applied:bool, profile_name:string, "
                       "correction_grayscale:{enabled:bool, point_count:int, points:[float], "
                       "deviations:{r:[float],g:[float],b:[float]}}}. correction_grayscale is the Design-B "
                       "grayscale-wb revert snapshot source, in the decomposition DesktopLUT STORES "
                       "(ApplyGrayscalePayload): points already carry the luminance / main-slider scale, "
                       "deviations the per-channel balance — so hand it back VERBATIM to "
                       "mhc.set_correction_grayscale (point_count/points/deviations only, never through the "
                       "SDR signal bridge, never with luminance/rgb) to reproduce the curve exactly. A display "
                       "with no correction reports the loader's identity curve (initLinear), so points are "
                       "empty only for settings never loaded or edited; the field ABSENT = a build predating it "
                       "(a revert then degrades to clear-to-identity; fable Phase 9 T3). enabled is the same "
                       "C++ bool as layers[key].grayscale: ApplyGrayscalePayload forces it true, restore it "
                       "with layers.set",
                "runtime": "object keyed by '<monitor>:<MODE>'; each entry {cube_path:string}",
                "layers": "object keyed by '<monitor>:<MODE>' for EVERY pair: the viewing layers a run "
                          "must measure WITHOUT — {white_balance, grayscale, desktop_gamma, tonemap, fald: bool"
                          "; HDR adds tonemap_dynamic, tonemap_target_peak and desktop_gamma_sdr_white_nits (the "
                          "SDR white level, nits, the HDR MHC's Desktop Gamma was last baked against — the RECORDED "
                          "level, set even while Desktop Gamma is off, 2 decimals; absent on builds before 2026-10-03, "
                          "which assumed 80) and desktop_gamma_baked_sdr_white_nits (the INSTALLED profile's Desktop "
                          "Gamma stamp; null when the active HDR profile carries no DG; builds after the 2026-10-04 "
                          "review); every pair (HDR and SDR, the FALD "
                          "layer is per mode since 2026-09-14) carries fald_params_path, fald_debug_mode, "
                          "fald_ped_mode, fald_ped_colour_in_file, fald_boost_in_file (the panel file is FLD4 with a "
                          "black-frame LED boost LUT; absent on builds before 2026-09-18), fald_temporal_mode (0 off / 3 panel "
                          "clock), fald_temporal_closure, fald_temporal_parity (runtime.fald_temporal; the last two absent on "
                          "builds before 2026-09-20; fald_tau_rise_ms / fald_tau_fall_ms / fald_delay_frames of the removed "
                          "modes 1 / 2 are absent from 2026-11-12), fald_starfield (bool) + fald_star_even, "
                          "fald_star_target_gain, fald_star_target_sigma, fald_star_keep_nits, fald_star_even_reach, fald_star_cap_nits, fald_star_strength, "
                          "fald_star_area_lo, fald_star_area_hi, fald_star_peak_hi, fald_star_reach, fald_star_nb_lo, "
                          "fald_star_nb_hi (runtime.fald_starfield, the STORED numbers; absent on builds before 2026-09-19), "
                          "fald_star_auto (bool, default true: the interface's STAR TUNING, AUTO / CUSTOM) + fald_star_effective "
                          "(object {source, keep_nits, even_reach, area_lo, area_hi, reach, span} = the numbers IN EFFECT: source "
                          "'auto' = from the panel file, 'fallback' = AUTO without a usable panel file, the defaults 100 / 8 / 40 "
                          "/ 160 / 2, 'custom' = the stored ones; span = the rule's length scale in px, from area_hi; both "
                          "absent on builds before 2026-12-16: the stored numbers are in effect there), "
                          "fald_core_mode (4 = KC5, the always-on core's rule — the 2026-10-23 fill re-run + live blind test; the "
                          "A/B test modes and runtime.fald_core_mode were removed 2026-11-12) + "
                          "fald_core_mode_name ('KC5') + fald_core_governor (object {active, state, ...}; "
                          "absent on builds before 2026-10-23; the flank fade's fald_flank_fade, "
                          "fald_low_ext and fald_flank_fade_governor are absent from 2026-11-12), "
                          "fald_refusal (why the layer refuses to run: 'none' | 'no_file' | 'bad_file' | "
                          "'lattice_mismatch' | 'twin_routing_unconfirmed' | 'build_failed' | 'legacy_sdr'; 'none' "
                          "unless the layer is ON — the host checks the file (missing / not the mode's panel file), "
                          "the render path in either engine reports the rest; absent on builds before 2026-12-15) + "
                          "fald_twin_drops (integer 0..7, saturated: the render path's twin-context borrow drops "
                          "since its last build; absent before 2026-12-15), and "
                          "fald_file_transfer 'pq'|'gamma' when the "
                          "panel file is readable; bypass_3dlut, bypass_primaries, bypass_grayscale (bool, every "
                          "pair: the interface's stage switches — the stage keeps its settings but is NOT applied; "
                          "runtime.set_3dlut clears bypass_3dlut and mhc.apply both MHC bypasses of its pair, "
                          "calibration.enter clears all three for the calibrated pair and restore puts them back; "
                          "absent on builds before 2026-10-13); HDR adds refresh_trim (bool: the per-refresh-rate "
                          "grey trim's switch, default true — a refresh-response measurement must set it false, or it "
                          "measures the trim's residual; absent on builds before 2026-10-23)}. mhc entries also carry "
                          "source_file (the DLC base 1D .cube the profile was generated from — the "
                          "identity that survives WB/DG/GS permutation re-bakes) and active_perm. "
                          "Absent on pre-2026-09-03 builds (then the ini is the only layer evidence).",
                "refresh_trim": "object keyed by '<monitor>:HDR' (live displays): the per-refresh-rate grey trim "
                                "DesktopLUT derives from the display's DIP refresh_response — {enabled:bool, "
                                "refresh_hz:number|null, refresh_rational:[num,den]|null, state:'off'|'no_dlc'|'no_dip'|"
                                "'no_section'|'invalid'|'reference'|'unmeasured'|'trim'|'no_rate', detail:string, "
                                "rate:string|null (the DIP rate whose response it bakes), stamp:string|null (the "
                                "trim's identity), active_stamp:string|null (what the HDR profile on screen carries; "
                                "'?' unknown), applied:bool, installed:bool, waiting:string|null, gain:{'0.5','100',"
                                "'1000'}|absent, dip:{record, measured, run_id, age_days, stale, rates:[string]}|null}. "
                                "Absent on builds before 2026-10-23.",
                "contract_version": "integer: the wire-contract version the server speaks (1). "
                                    "Absent = a build predating the field = 1. DLC checks this at preflight "
                                    "so a mismatch surfaces as 'update DLC/DesktopLUT', not 'unknown method' "
                                    "mid-run. Mirrors kCalibrationContractVersion in the C++ and "
                                    "CONTRACT_VERSION in desktoplut_client (fable Phase 9 T1).",
                "hook": "object {active:bool (DWM hook DLL injected), needs_check:bool (an entry is "
                        "order/pinned/replaced-matched and unconfirmed, or provisional, or the routing "
                        "session is stale), "
                        "routing?: {session:'<pid>-<createtime>' (the dwm.exe identity; changes on a "
                        "DWM restart), stale:bool, confirmed:bool (a client confirmed via "
                        "hook.set_routing confirm; the DLL resets it whenever it order-matches a NEW "
                        "context), entries:[{ctx:str, left:int, top:int, method:'unique'|'bpc'|'scan'|"
                        "'pinned'|'order'|'legacy'|'provisional'|'replaced'|'beacon', monitor:int|null}]}}. "
                        "beacon = identified positively by the host's identity beacon (a colour the DLL read "
                        "from the context's back-buffer corner) - unambiguous, runs after every injection; "
                        "hook.set_routing {action:'identify'} runs one on demand. "
                        "provisional = a twin context that arrived while both positions were held (DWM "
                        "recreated one): the DLL's replacement guess, settled by liveness into "
                        "replaced (pinned; confirmed cleared). routing is ABSENT until the "
                        "hook has assigned a twin (unknown). The DLL cannot read a monitor position from "
                        "the DWM overlay context on 25H2, so identical panels are matched by first-present "
                        "ORDER — a coin toss the 2026-09-03 3dlut-only run lost (cube on the twin); the "
                        "assignment is now sticky per DWM session and dlc.hook_routing proves it through "
                        "the meter. Absent on older builds (treat as unknown: cube flows self-check). "
                        "Builds from 2026-10-16 also carry fald_panels:[{left, top, mode, held_path, held_gen, "
                        "sent_path, sent_gen, want_path, status: staged|delivered|ingested|applied|refused|"
                        "build_failed|no_ack}]: the FALD panel file the DWM hook HOLDS per display and mode apart "
                        "from the one sent to it live (a client that switched files waits for status applied "
                        "on the sent_gen runtime.set_fald_params returned as hook_gen). "
                        "Builds from 2026-11-12 also carry dwmcore:{version:str|null (the running "
                        "Windows' dwmcore.dll, e.g. '10.0.26100.9168'), verified_up_to:str|null (the newest "
                        "dwmcore this DesktopLUT's hook was verified against for that Windows branch; null = "
                        "none recorded), tested:bool|null, verdict:'verified'|'newer'|'no_baseline'|"
                        "'unknown'}: tested false (verdict newer) = the hook still runs on a compositor newer "
                        "than any it was checked on (a Windows update can tint the output instead of "
                        "failing), so a run measuring through the hook should say so; tested null = no "
                        "verified version is recorded for that Windows branch, or the version is unreadable. "
                        "dwmcore.preflight:{ran:bool, ok:bool, missing:[str]}: the host's scan of the on-disk "
                        "dwmcore for the hook's anchor patterns; ok false = DesktopLUT refuses to inject and "
                        "falls back to the overlay (missing names the patterns); ran false = the file could "
                        "not be read.",
                "overlay": "object {awake:bool (the overlay render path is running and not auto-asleep), "
                           "dwm_hook_mode:bool}: which path renders what a meter sees. The awake FP16 "
                           "overlay reads 0.5-2.4 % below the sleeping one at low levels (DLC fald-lessons "
                           "item 5). In DWM hook mode the hook draws tone mapping, the 3D LUT and FALD (the "
                           "overlay then wakes only for analysis or an editor preview); otherwise the overlay "
                           "draws them. Recorded in the readiness neutral audit. Absent on pre-2026-09-13 "
                           "builds (None in the audit).",
            },
            mutates_state=False,
            gui_thread_required=False,
        ),
        ApiMethodSpec(
            "hook.set_routing",
            "Manage the DWM hook's sticky context->monitor LUT routing (state.get 'hook'). "
            "'swap': the calibrated monitor trades positions with its single same-size/same-bpc "
            "twin (error unless exactly one twin) — rewrites the routing file and re-injects, the "
            "DLL then honours the PINNED assignment; 'confirm': mark the assignment meter-verified "
            "(confirmed=true, no re-inject); 'clear': delete the file and re-inject (fresh roll); "
            "'assign': pin explicit entries and re-inject; 'identify': run an identity-beacon session "
            "(blocking, <= 2 s, no re-inject) and report the positive assignment it produced. "
            "DLC's hardware-readiness self-check "
            "installs a magenta probe cube, proves through the meter that it changes the calibrated "
            "panel, swaps ONCE if it does not, and refuses the run if it still does not.",
            {
                "action": ApiParamSpec("string", description="Routing operation.",
                                       values=["swap", "confirm", "clear", "assign", "identify"]),
                "monitor": ApiParamSpec("integer", required=False,
                                        description="swap only: the calibrated DesktopLUT monitor index."),
                "entries": ApiParamSpec("array", required=False,
                                        description="assign only: [{ctx:str, left:int, top:int}] — the "
                                                    "DWM overlay context handle and the desktop origin it "
                                                    "must paint."),
            },
            {"hook": "object (the same object state.get reports under 'hook', after the change)",
             "reinjected": "boolean (swap/assign/clear re-inject the DLL; confirm does not)"},
            mutates_state=True,
            gui_thread_required=True,
        ),
        ApiMethodSpec(
            "corrections.disable_all",
            "Disable all runtime correction layers for a clean measurement baseline.",
            {},
            {"corrections_enabled": "boolean false"},
            mutates_state=True,
            gui_thread_required=True,
        ),
        ApiMethodSpec(
            "layers.set",
            "Toggle the viewing layers of one monitor:mode exactly as the GUI checkboxes do: the "
            "MHC's white balance / correction grayscale / Desktop Gamma permutation bits (an MHC "
            "re-bake under a new profile name) and the HDR tonemap shader flag. Omitted layers are "
            "kept. DLC captures the user's layers before a run, measures with them OFF, and "
            "restores them at the run's terminal end — the user never manages corrections around "
            "a pipeline run (plan item 0b, 2026-09-03).",
            {
                "monitor": _monitor_param(),
                "mode": _mode_param(),
                "white_balance": ApiParamSpec("boolean", required=False, description="MHC white balance bit (optional)"),
                "grayscale": ApiParamSpec("boolean", required=False, description="MHC correction-grayscale bit (optional)"),
                "desktop_gamma": ApiParamSpec("boolean", required=False, description="Desktop Gamma bit, HDR only (optional)"),
                "tonemap": ApiParamSpec("boolean", required=False, description="HDR tonemap shader flag, HDR only (optional)"),
                "fald": ApiParamSpec("boolean", required=False, description="FALD compensation layer (Experimental; runs in the DWM hook in hook mode, else in the overlay), per mode: HDR, or SDR under Windows ACM. Switching it ON needs the mode's panel file (runtime.set_fald_params) to be there, be a FALD panel file of the mode's transfer, parse and fit the display — refused otherwise ('fald needs a panel file for this mode (runtime.set_fald_params first)', 'the mode's panel file is not a valid FALD panel file', 'panel file transfer ... does not match mode ...', '... is not a usable FALD panel file: ...', '... lattice does not fit the display: ...'), nothing of the call applied; a layer already on is left alone (builds from 2026-12-15) (optional)"),
                "bypass_3dlut": ApiParamSpec("boolean", required=False, description="3D LUT stage bypass: the cube stays loaded, nothing applies it (optional; builds after 2026-10-13)"),
                "bypass_primaries": ApiParamSpec("boolean", required=False, description="MHC primaries + white balance stage bypass: the profile is re-baked without the matrix (optional; builds after 2026-10-13)"),
                "bypass_grayscale": ApiParamSpec("boolean", required=False, description="MHC grayscale + gamma stage bypass: the profile is re-baked with an identity 1D LUT (optional; builds after 2026-10-13)"),
                "refresh_trim": ApiParamSpec("boolean", required=False, description="The per-refresh-rate grey trim's switch, HDR only (persisted; either value re-reads the DIP; the variant swap waits out a calibration session). A refresh-response measurement sets it false (optional; builds after 2026-10-23)"),
            },
            {"monitor_mode": "string", "before": "object {white_balance,grayscale,desktop_gamma,tonemap,fald,fald_params_path,bypass_3dlut,bypass_primaries,bypass_grayscale,refresh_trim?}",
             "after": "object (same shape)", "regenerated": "boolean (MHC profile re-baked)",
             "profile_name": "string (the profile now associated)"},
            mutates_state=True,
            gui_thread_required=True,
        ),
        ApiMethodSpec(
            "calibration.enter",
            "Enter calibration mode: snapshot the monitor's settings and reset the CALIBRATED "
            "mode's correction layers (an active MHC is swapped for DesktopLUT's identity MHC2 "
            "profile — associated FIRST, then the real one disassociated, since Windows keeps "
            "applying the last associated MHC2 transform — and disabled; runtime 3D LUT and shader layers "
            "cleared). Other mode:monitor pairs are PRESERVED — builds before 2026-08-14 cleared "
            "both modes of the monitor, permanently dropping the non-calibrated mode's runtime "
            "cube on the apply path (exit without restore); the orchestrator's commit re-applies "
            "dropped pairs as a guard for those builds. The dummy ICC path is RECORDED but not "
            "associated (deferred; neutrality comes from the cleared layers plus DLC's own "
            "dispwin -c). Retry/crash-safe on a server that reports snapshot_retained: the "
            "snapshot is a per-DISPLAY store (identity-keyed, with the set of modes entered) whose "
            "FIRST capture of a display wins for the whole session — a re-enter (a crashed run, or "
            "an enter that threw) keeps the ORIGINAL instead of capturing the already-cleared state, "
            "and re-entering the display in the other mode adds that mode to the restore. Only "
            "calibration.exit drops the captures. A build that omits snapshot_retained predates the "
            "store and overwrites a single slot on every enter (see transport.timeout_and_retries).",
            {
                "monitor": _monitor_param(),
                "mode": _mode_param(),
                "dummy_icc_path": ApiParamSpec("string", description="Absolute path to the neutral/dummy ICC DLC wants associated."),
                "reason": ApiParamSpec("string", required=False, description="Human-readable reason recorded by DesktopLUT."),
            },
            {
                "active": "boolean true",
                "snapshot_id": "string",
                "monitor": "integer",
                "mode": "string",
                "dummy_icc_path": "string",
                "corrections_reset": "boolean true",
                "identity_profile": "string (associated identity MHC2 profile name, or empty if none needed)",
                "snapshot_retained": (
                    "boolean: true when this call KEPT the session's earlier capture of this display "
                    "(a re-enter after a crashed run or a thrown enter) instead of snapshotting the "
                    "already-cleared state. Absent = a server predating the snapshot store, which "
                    "overwrites — treat the preflight settings backup as the authoritative restore."
                ),
            },
            mutates_state=True,
            gui_thread_required=True,
        ),
        ApiMethodSpec(
            "calibration.status",
            "Return current calibration-mode bookkeeping, plus what a restore would put back.",
            {},
            {"active": "boolean", "state": "object or null",
             "captures": (
                 "array (additive; absent on builds predating the snapshot store): one entry per "
                 "display the session captured — {monitor: its CURRENT index or null when it cannot "
                 "be resolved (disconnected / ambiguous EDID twins), resolved_by: the matching rule "
                 "or the reason it is unresolved, display: friendly name, edid_id, captured_monitor: "
                 "its index at capture, modes: ['SDR'|'HDR'] entered, age_s: seconds since capture}. "
                 "Can be non-empty while active=false (an enter that threw keeps its capture)."),
             "desktop_gamma_sdr_white_pending": (
                 "array of monitors whose HDR Desktop Gamma re-bake for a new SDR white level is "
                 "deferred until calibration exits.")},
            mutates_state=False,
            gui_thread_required=False,
        ),
        ApiMethodSpec(
            "calibration.exit",
            "Exit calibration mode, optionally restoring the calibration snapshot. The captures are "
            "dropped on EVERY exit (restore or not), so an exit(restore_snapshot=true) with no "
            "session behind it restores nothing and says restored:false — builds before the "
            "snapshot store kept a stale slot and could restore a PREVIOUS run's pre-run setup. "
            "Strict parameters (2026-12-15): any key but restore_snapshot, or a non-boolean "
            "restore_snapshot, is an error and changes nothing (a misspelt `restore` used to exit "
            "without restoring and drop the captures). Older builds ignore unknown keys.",
            {"restore_snapshot": ApiParamSpec("boolean", required=False, description="Restore the snapshot captured by calibration.enter. The only parameter: any other key is refused.")},
            {"active": "boolean false",
             "restored": "boolean: true when at least one captured display was put back",
             "restored_monitors": (
                 "array (additive): the displays put back — {monitor (current index), resolved_by, "
                 "display, edid_id, captured_monitor, modes, mhc:[{mode, action: reinstall | "
                 "identity_swap | none, ok:bool}]}: per entered mode, the captured MHC reinstalled, or "
                 "a live one swapped for the identity profile when the capture had none. ok:false = "
                 "the settings came back but that profile step failed (the old transform may still "
                 "be in scanout) — not a complete restore. resumed:true = an earlier exit copied the "
                 "settings back and failed part-way; this one ran the MHC steps it had left."),
             "unrestored": (
                 "array (additive): displays the session captured but could NOT put back — "
                 "{reason, display, edid_id, captured_monitor, modes}. Non-empty = restore those "
                 "from the preflight settings backup.")},
            mutates_state=True,
            gui_thread_required=True,
        ),
        ApiMethodSpec(
            "mhc.set_primaries",
            "Set measured/native MHC primaries for the target monitor/mode.",
            {
                "monitor": _monitor_param(),
                "mode": _mode_param(),
                "primaries": ApiParamSpec("object", description="Chromaticity object with rx, ry, gx, gy, bx, by."),
            },
            {"monitor_mode": "string", "mhc": "object"},
            mutates_state=True,
            gui_thread_required=True,
        ),
        ApiMethodSpec(
            "mhc.set_white",
            "Set MHC white point target or measured white for the target monitor/mode.",
            {
                "monitor": _monitor_param(),
                "mode": _mode_param(),
                "x": ApiParamSpec("number", description="CIE x chromaticity."),
                "y": ApiParamSpec("number", description="CIE y chromaticity."),
            },
            {"monitor_mode": "string", "mhc": "object"},
            mutates_state=True,
            gui_thread_required=True,
        ),
        ApiMethodSpec(
            "mhc.set_base_grayscale",
            "Set the MHC base grayscale (per-channel 1D tone correction) for the target monitor/mode.",
            {
                "monitor": _monitor_param(),
                "mode": _mode_param(),
                "point_count": ApiParamSpec("integer", description="Number of grayscale control points (10, 20, or 32)."),
                "points": ApiParamSpec("array", description="Control point levels in [0, 2] (length == point_count)."),
                "luminance": ApiParamSpec("array", required=False, description="Optional common/main slider multipliers in [0, 8]."),
                "rgb": ApiParamSpec("object", required=False, description="Optional per-channel balance {r:[],g:[],b:[]} in [0, 8]."),
                "deviations": ApiParamSpec(
                    "object", description="Per-channel multiplicative deviations centered at 1.0: {r:[],g:[],b:[]}."
                ),
            },
            {"monitor_mode": "string", "point_count": "integer", "mhc": "object"},
            mutates_state=True,
            gui_thread_required=True,
        ),
        ApiMethodSpec(
            "mhc.set_base_lut",
            "Import a full-resolution per-channel 1D .cube as the MHC base EOTF correction "
            "(the ColourSpace/DisplayCal path). DesktopLUT bakes it into the 4096-entry HDR "
            "(1024 SDR) MHC2 LUT; the matrix (set_primaries/set_white) still owns primaries + "
            "white. Used for the HDR base where the 32-point table is too sparse for a PQ EOTF.",
            {
                "monitor": _monitor_param(),
                "mode": _mode_param(),
                "cube_path": ApiParamSpec("string", description="Absolute path to a 1D Iridas .cube (LUT_1D_SIZE)."),
                "peak_nits": ApiParamSpec(
                    "number", required=False, description="HDR peak luminance metadata (MaxCLL), nits."
                ),
            },
            {"monitor_mode": "string", "mhc": "object"},
            mutates_state=True,
            gui_thread_required=True,
        ),
        ApiMethodSpec(
            "mhc.set_correction_grayscale",
            "Set the MHC correction grayscale (the refinement layer composed on top of the base) "
            "for the target monitor/mode.",
            {
                "monitor": _monitor_param(),
                "mode": _mode_param(),
                "point_count": ApiParamSpec("integer", description="Number of grayscale control points (10, 20, or 32)."),
                "points": ApiParamSpec("array", description="Control point levels in [0, 2] (length == point_count)."),
                "luminance": ApiParamSpec("array", required=False, description="Optional common/main slider multipliers in [0, 8]."),
                "rgb": ApiParamSpec("object", required=False, description="Optional per-channel balance {r:[],g:[],b:[]} in [0, 8]."),
                "deviations": ApiParamSpec(
                    "object", description="Per-channel multiplicative deviations centered at 1.0: {r:[],g:[],b:[]}."
                ),
            },
            {"monitor_mode": "string", "point_count": "integer", "mhc": "object"},
            mutates_state=True,
            gui_thread_required=True,
        ),
        ApiMethodSpec(
            "mhc.apply",
            "Apply the staged MHC settings to DesktopLUT.",
            {"monitor": _monitor_param(), "mode": _mode_param()},
            {"monitor_mode": "string", "mhc": "object with applied=true"},
            mutates_state=True,
            gui_thread_required=True,
        ),
        ApiMethodSpec(
            "mhc.remove",
            "Remove active MHC settings for the target monitor/mode: associates DesktopLUT's identity "
            "MHC2 profile (DesktopLUT_Display<slot>|Mon<N>_<MODE>_Identity.icm) FIRST, then disassociates "
            "the real profile (Windows keeps applying the last associated MHC2 transform), and disables "
            "the MHC. identity_profile = the associated identity name ('' if that association failed or "
            "no profile was installed).",
            {"monitor": _monitor_param(), "mode": _mode_param()},
            {"monitor_mode": "string", "removed": "boolean true", "identity_profile": "string"},
            mutates_state=True,
            gui_thread_required=True,
        ),
        ApiMethodSpec(
            "maintenance.verify_mhc",
            "Report whether WINDOWS applies DesktopLUT's MHC profile on the target: enabled, a baked "
            "profile_name (staged-but-unapplied params do not verify), Windows' default profile for the "
            "display/mode equal to it, the display not yielding a colour-profile store it shares with "
            "another display, and the store being the display's own (2026-12-06: a standby TV listed "
            "first under the source means associations there reach no hardware on this display). "
            "store: where Windows files the display's profiles (null when unknown). "
            "fallback: SDR software-fallback report when active (null otherwise).",
            {"monitor": _monitor_param(), "mode": _mode_param()},
            {"verified": "boolean", "expected_profile": "string|null", "windows_default": "string|null",
             "store": "object|null {key, device, own, shared, yields (the asked mode's list), yields_sdr, "
                      "yields_hdr, mode: SDR|HDR|UNKNOWN, shared_with: [monitor]}",
             "fallback": "object|null {state, why, shown, hardware_profile}"},
            mutates_state=False,
            # Served on the pipe thread (Dispatch handles it before the GUI marshal;
            # the settings mutex makes the read safe off-thread; the Windows queries are
            # read-only) — fable Phase 9 fixed this flag, which wrongly claimed a GUI-thread
            # dependency.
            gui_thread_required=False,
        ),
        ApiMethodSpec(
            "runtime.set_3dlut",
            "Load the runtime 3D LUT cube for the target monitor/mode.",
            {
                "monitor": _monitor_param(),
                "mode": _mode_param(),
                "cube_path": ApiParamSpec("string", description="Absolute or run-relative path to a 3D cube file."),
            },
            {"monitor_mode": "string", "runtime": "object"},
            mutates_state=True,
            gui_thread_required=True,
        ),
        ApiMethodSpec(
            "runtime.clear_3dlut",
            "Clear the runtime 3D LUT for the target monitor/mode.",
            {"monitor": _monitor_param(), "mode": _mode_param()},
            {"monitor_mode": "string", "runtime": "object"},
            mutates_state=True,
            gui_thread_required=True,
        ),
        ApiMethodSpec(
            "runtime.set_fald_params",
            "FALD compensation layer (Experimental; runs in the DWM hook in hook mode, else in the overlay; per mode "
            "since 2026-09-14: HDR, or SDR under Windows ACM): set the per-panel parameter file produced by "
            "`python -m dlc.fald.export` for the target monitor:mode, checked as the interface's BROWSE checks it — "
            "nothing is stored on a refusal: a local existing file; a FALD panel file (`params_path is not a valid "
            "FALD panel file`) whose transfer matches the mode (FLD1/FLD2 = PQ = HDR fit; FLD3/FLD4 with transfer "
            "gamma = SDR fit; `panel file transfer ... does not match mode ...`); from 2026-12-15 also one that "
            "parses in full (`params_path is not a usable FALD panel file: ...`) and whose zone lattice fits the "
            "display's live resolution (`params_path lattice does not fit the display: ...`). The mock checks the "
            "header only. params_path \"\" (builds from 2026-12-15) clears the mode's file and switches its layer "
            "off (result params_path '', transfer 'none', cleared true). Toggle the layer with layers.set {fald}. "
            "Builds before 2026-09-14 refuse mode SDR (`fald is an HDR-only layer`). "
            "Builds from 2026-10-16 in DWM-hook mode hand the file to the resident hook without re-injecting "
            "and also return hook_delivery ('live' | 'reinject' | 'none') and hook_gen (the live delivery's "
            "generation): wait for state.get hook.fald_panels[display, mode].sent_gen == hook_gen with status "
            "applied (a refused / unbuildable / unanswered file is re-injected by the host once).",
            {
                "monitor": _monitor_param(),
                "mode": _mode_param(),
                "params_path": ApiParamSpec("string", description="Absolute path to the panel parameter file (*.bin); \"\" = clear the mode's file and switch its layer off."),
            },
            {"monitor_mode": "string", "params_path": "string",
             "transfer": "'pq' | 'gamma' ('none' for a clear; absent on pre-2026-09-14 builds, 'unknown' on builds "
                         "before 2026-12-15 that accepted an unclassified file)",
             "hook_delivery": "'live' | 'reinject' | 'none'",
             "hook_gen": "integer (live delivery generation, 0 when not delivered live)"},
            mutates_state=True,
            gui_thread_required=True,
        ),
        ApiMethodSpec(
            "runtime.fald_debug",
            "FALD compensation layer: debug view on the panel (0 corrected image, 1 gain map white/red +/blue -, 2 real "
            "backlight, 3 panel estimate, 4 identity passthrough, 5 pedestal term x100, 6 per-channel-vs-white "
            "influence x100, 7 temporal settling map red rising/blue falling, 8 the black-frame boost's non-black zone "
            "map, 9 the starfield balancing zone map — grey = zone weight, blue = peak pulled down; not "
            "persisted) and/or the pedestal mode "
            "(ped_mode 0 = white pedestal, 1 = the panel file's per-channel leak colour — FLD2 and later; a no-op on "
            "an FLD1 file, result ped_colour_in_file false; persisted, = the interface's FALD PEDESTAL row COLOUR / "
            "WHITE, which sets both modes). At least one of the two.",
            {
                "monitor": _monitor_param(),
                "mode": _mode_param(),
                "debug_mode": ApiParamSpec("number", required=False, description="0..9 (8 = the black-frame boost's non-black zone map, 9 = starfield balancing zones)"),
                "ped_mode": ApiParamSpec("number", required=False, description="0 | 1"),
            },
            {"monitor_mode": "string", "debug_mode": "number", "ped_mode": "number", "ped_colour_in_file": "boolean"},
            mutates_state=True,
            gui_thread_required=True,
        ),
        ApiMethodSpec(
            "runtime.fald_temporal",
            "FALD compensation layer: LED lag. temporal_mode 0 = off (the stateless layer, byte for byte), 3 = the "
            "MEASURED law, 'panel clock' (EXPERIMENT, work guide C13, 2026-09-20; reference dlc/fald/paneltime.py): the "
            "dimming engine samples and holds at half the refresh rate — at a tick every zone closes `closure` (0.05..1, "
            "default 0.72) of the gap to the drive of the frame one refresh earlier, the panel's compensation follows one "
            "refresh later; `parity` = which refresh it ticks on: -1 unknown (default: both clocks, their mean flash / dip "
            "correction clamped to 10 % of the LED estimate — 2026-10-23), 0 / 1 known (experimental — the wrong one is "
            "as bad as no time law). The layer keeps re-running its passes on a static desktop until the clocks settle; "
            "settle_frames_60hz = that hold in elapsed refreshes (closure 0.72 -> 14, capped at 120; 0 when off). "
            "Persisted per mode (= the GUI 'LED lag' row, which sets both modes). At least one of the three. The "
            "first-order modes 1 / 2 (with tau_rise_ms / tau_fall_ms / delay_frames) and the plain-mean parity -2 were "
            "removed 2026-11-12: a request that sends one is refused.",
            {
                "monitor": _monitor_param(),
                "mode": _mode_param(),
                "temporal_mode": ApiParamSpec("number", required=False, description="0 | 3"),
                "closure": ApiParamSpec("number", required=False, description="0.05..1 (temporal_mode 3)"),
                "parity": ApiParamSpec("number", required=False, description="-1 | 0 | 1 (temporal_mode 3)"),
            },
            {"monitor_mode": "string", "temporal_mode": "number", "closure": "number", "parity": "number",
             "settle_frames_60hz": "number"},
            mutates_state=True,
            gui_thread_required=True,
        ),
        ApiMethodSpec(
            "runtime.fald_starfield",
            "FALD compensation layer: starfield balancing (EXPERIMENT, default off; work guide ticket S1; the complete "
            "rules = the module docstring of dlc/fald/starfield.py, GPU-order twin dlc/fald/gpuemu.py, HLSL "
            "shared/fald_shader.h). On a mini-LED panel a sparse sub-zone highlight sets its zone's LED drive by its REQUESTED "
            "level, so a field of scattered specks drives its zones unevenly (zone-shaped haze patches). A zone with "
            "star-like content (effective lit area ABOVE THE ZONE'S BACKGROUND, so a lit or grainy sky does not count, measured "
            "across zone borders, between area_lo and area_hi px^2, and no line: a UI stroke is left alone; optionally peak "
            "below peak_hi) has its peak pulled toward "
            "a spread-aware target — exp(mean + target_sigma x std) of ln peak over the star-like peaks within `even_reach` "
            "zones (tapered window; the spill of a bright star into a neighbour zone does not count), x target_gain, never "
            "below keep_nits (specks up to ~100 nits make no visible haze: a field below it is left bit-identical), "
            "optionally under cap_nits — by `even` in the log domain (defaults: target_sigma 0 = the geometric mean, even "
            "0.8, keep_nits 100; keep_nits is what spares a dim heavy-tailed star field, target_sigma > 0 is a tunable that "
            "compresses the outliers only, even < 1 keeps their order), nothing is ever brightened (`lift` was retired 2026-10-26 and is refused), all under `strength`. Solid content (drive nb_lo..nb_hi) "
            "protects its neighbourhood through a tapered field — `reach` zones fully, one more at half — interpolated "
            "per pixel. STAR TUNING: AUTO (`auto`, the default) takes keep_nits, even_reach, area_lo, area_hi and reach from "
            "the panel file (dlc.fald.starfield.resolve_auto; what it gives: state.get fald_star_effective) and leaves the stored "
            "numbers as they are; sending one of the five without `auto` switches to CUSTOM, with auto true it is refused; auto "
            "false alone starts CUSTOM from AUTO's numbers while the stored five are still the defaults. "
            "Per pixel one hue-preserving scale, only inside zones that hold a speck, never below the zone's "
            "background; zone fields bilinear between zone centres; untouched content bit-identical. It CHANGES the "
            "content on purpose; the rest of the layer (statistic, boost count, correction) works on the balanced frame. "
            "Partial updates (any subset; at least one), persisted per mode (= the GUI 'Starfield' row, which sets both "
            "modes). The reply's numbers are the STORED ones. Measuring phases must run with it OFF (fald_profile forces it off and restores it).",
            {
                "monitor": _monitor_param(),
                "mode": _mode_param(),
                "enabled": ApiParamSpec("boolean", required=False, description="the switch (default false)"),
                "auto": ApiParamSpec("boolean", required=False, description="STAR TUNING: true = AUTO, false = CUSTOM (default true); true cannot be combined with keep_nits, even_reach, area_lo, area_hi or reach"),
                "even": ApiParamSpec("number", required=False, description="0..1 log-domain pull toward the target (default 0.8)"),
                "target_sigma": ApiParamSpec("number", required=False, description="0..4 standard deviations of ln peak above the local mean (default 0 = geometric mean)"),
                "keep_nits": ApiParamSpec("number", required=False, description="0..10000 as-if-white nits: the target never falls below it (default 100; 0 = no floor); without auto: CUSTOM"),
                "target_gain": ApiParamSpec("number", required=False, description="0.05..2 (default 1)"),
                "even_reach": ApiParamSpec("number", required=False, description="integer 0..12 zones (default 8); without auto: CUSTOM"),
                "cap_nits": ApiParamSpec("number", required=False, description="0..10000 as-if-white nits, 0 = none (default 0)"),
                "strength": ApiParamSpec("number", required=False, description="0..1 (default 1)"),
                "area_lo": ApiParamSpec("number", required=False, description="px^2, fully star-like at / below (default 40); without auto: CUSTOM"),
                "area_hi": ApiParamSpec("number", required=False, description="px^2, not star-like at / above; >= area_lo (default 160); without auto: CUSTOM"),
                "peak_hi": ApiParamSpec("number", required=False, description="0..10000 nits, 0 = no limit (default 0)"),
                "reach": ApiParamSpec("number", required=False, description="integer 0..4 zones of full protection around solid content; the taper adds one at half (default 2); without auto: CUSTOM"),
                "nb_lo": ApiParamSpec("number", required=False, description="0..1 solid neighbour drive, full effect at / below (default 0.15)"),
                "nb_hi": ApiParamSpec("number", required=False, description="0..1, no effect at / above; >= nb_lo (default 0.30)"),
            },
            {"monitor_mode": "string", "enabled": "boolean", "auto": "boolean", "even": "number", "target_gain": "number", "target_sigma": "number", "keep_nits": "number",
             "even_reach": "number", "cap_nits": "number", "strength": "number", "area_lo": "number", "area_hi": "number",
             "peak_hi": "number", "reach": "number", "nb_lo": "number", "nb_hi": "number"},
            mutates_state=True,
            gui_thread_required=True,
        ),
        ApiMethodSpec(
            "runtime.fald_dump",
            "FALD compensation layer: on the next frame the layer runs, dump its drive map, both "
            "backlight fields and the frame it saw into `dir` (reference comparison against the Python "
            "model, see results/.../sim/fald_compare_dump.py). With starfield balancing on it adds five zone textures, "
            "cols x rows x 4 float32 each: fald_star_stat.f32 (peak, zone gate 0..1 [a speck zone > 0; a 0 / 1 flag before "
            "2026-12-16], sparse, solid), fald_star_bg.f32 "
            "(ln of the zone's background, the brightest pixel's index ly * zw + lx inside the zone [zw = its own width], lit sum, "
            "the feature's lit area in px^2 above the background), fald_star_w.f32 (wt = the zone's weight in the target average [0 on a flank zone], "
            "wt ln peak, flank flag, gate), fald_star_plan.f32 (w0_field, ln target, 0 [unused], ln peak) and "
            "fald_star_plan2.f32 (ln background, near = the tapered protection field, gate, w) — and `starfield ...` lines "
            "in fald_dump.txt; fald_frame.* stays the SOURCE frame.",
            {
                "monitor": _monitor_param(),
                "mode": _mode_param(),
                "dir": ApiParamSpec("string", description="Existing directory to write fald_*.f32 / fald_gain_fine.rg32f / fald_frame.rgba16f / fald_dump.txt into."),
            },
            {"monitor_mode": "string", "dir": "string", "note": "string"},
            mutates_state=True,
            gui_thread_required=True,
        ),
        ApiMethodSpec(
            "runtime.set_grayscale_tweak",
            "Set the runtime OVERLAY grayscale tweak — the Corrections-tab / DWM-hook shader "
            "layer (ColorCorrectionData::grayscale; see ../docs/NAMING.md S2), DISTINCT from the "
            "MHC correctionGrayscale that DLC's D65 refine owns. Applied live without an ICC "
            "re-bake. Not driven by the current orchestrator (its only caller was the removed "
            "GS+WB flow); kept as pipe-API surface for the shader-fast-refine direction.",
            {
                "monitor": _monitor_param(),
                "mode": _mode_param(),
                "grayscale_tweak": ApiParamSpec(
                    "object",
                    description=(
                        "Grayscale payload {point_count:int, points:[ascending [0,1]], "
                        "luminance:[] optional common slider, rgb:{r:[],g:[],b:[]} optional "
                        "balance sliders, deviations:{r:[],g:[],b:[]} composed multiplicative "
                        "values centered at 1.0}. The composed deviations carry both grayscale "
                        "tracking (their shape) and white balance (their DC component)."
                    ),
                ),
            },
            {"monitor_mode": "string", "runtime": "object with grayscale_tweak=true"},
            mutates_state=True,
            gui_thread_required=True,
            status="legacy",
        ),
        ApiMethodSpec(
            "runtime.disable_grayscale_tweak",
            "Disable the runtime OVERLAY grayscale tweak layer (the Corrections-tab shader "
            "layer; see ../docs/NAMING.md S2). Used by lut3d to clear it before a 3D-LUT build.",
            {"monitor": _monitor_param(), "mode": _mode_param()},
            {"monitor_mode": "string", "runtime": "object"},
            mutates_state=True,
            gui_thread_required=True,
        ),
        ApiMethodSpec(
            "mhc.grayscale_live_begin",
            "Engage the correction-grayscale LIVE-EDIT preview (the GUI editor's 'Edit Points' "
            "over the pipe): scanout runs an identity profile while the overlay applies the very "
            "profile the commit installs (same matrix and LUT entries, the live curve composed in), "
            "so the meter sees the bake, after the 3D LUT. Snapshots the pre-begin "
            "correctionGrayscale for cancel/abort restore. Errors if a session (or a GUI editor) "
            "is already active, or the mode has no installed MHC profile.",
            {"monitor": _monitor_param(), "mode": _mode_param()},
            {"monitor_mode": "string", "preview": "boolean true"},
            mutates_state=True,
            gui_thread_required=True,
        ),
        ApiMethodSpec(
            "mhc.grayscale_set_live",
            "Nudge the live-edit correction grayscale (per-patch, no ICC re-bake). Returns once the "
            "change is on screen (in DWM-hook mode: the hook applied it and the screen was re-composed, "
            "a static patch included). Errors without an active grayscale_live_begin session, or when "
            "the change did not reach the screen.",
            {
                "monitor": _monitor_param(),
                "mode": _mode_param(),
                "grayscale": ApiParamSpec(
                    "object",
                    description="Grayscale payload {point_count:int (10|20|32), points:[levels in [0,2]], "
                                "luminance:[] optional common/main-slider values, rgb:{r:[],g:[],b:[]} "
                                "optional per-channel balance values, deviations:{r:[],g:[],b:[]} "
                                "composed multiplicative centered at 1.0 (back-compat; == "
                                "luminance*rgb when the decomposition is sent)}. When luminance/rgb "
                                "are present they are authoritative: luminance scales the points "
                                "curve (the editor's main slider) and rgb lands on the RGB balance "
                                "values, so the editor shows the solver's split.",
                ),
            },
            {"monitor_mode": "string"},
            mutates_state=True,
            gui_thread_required=True,
        ),
        ApiMethodSpec(
            "mhc.grayscale_commit",
            "The live editor's 'OK': bake the previewed correctionGrayscale into the ICM and tear "
            "down the preview. baked:false when no live session existed (e.g. DesktopLUT restarted "
            "mid-run) so the caller can detect a lost bake. A later cancel is a tolerated no-op.",
            {"monitor": _monitor_param(), "mode": _mode_param()},
            {"monitor_mode": "string", "baked": "boolean"},
            mutates_state=True,
            gui_thread_required=True,
        ),
        ApiMethodSpec(
            "mhc.grayscale_cancel",
            "Abort the live-edit preview without baking: restore the PRE-BEGIN correctionGrayscale "
            "(the user's prior correction, not bare identity) and regenerate the vanilla core ICM. "
            "canceled:false (no-op) when no live session exists, including after a commit.",
            {"monitor": _monitor_param(), "mode": _mode_param()},
            {"monitor_mode": "string", "canceled": "boolean"},
            mutates_state=True,
            gui_thread_required=True,
        ),
        ApiMethodSpec(
            "windows.set_hdr",
            "Switch a monitor's OS advanced-color (HDR) state — the HDR-toggle hotkey's flip, "
            "targeted at an explicit monitor + desired state so DLC can drive SDR/HDR "
            "characterize/calibrate modes. Idempotent (no-op when already in the requested "
            "state); omit 'enable' to toggle. Errors when enabling on a non-HDR-capable monitor.",
            {
                "monitor": _monitor_param(),
                "enable": ApiParamSpec("boolean", required=False,
                                       description="Desired HDR state; absent means toggle. Accepts bool or 0/1."),
            },
            {
                "monitor": "integer",
                "hdr_capable": "boolean",
                "was_active": "boolean",
                "now_active": "boolean (re-read after the flip — authoritative, not intent)",
                "changed": "boolean",
            },
            mutates_state=True,
            # Thread-agnostic DisplayConfig calls; runs off the GUI thread in the C++.
            gui_thread_required=False,
        ),
        ApiMethodSpec(
            "windows.query_profiles",
            "Return active Windows ICC/profile association data for the target monitor.",
            {"monitor": ApiParamSpec("integer", required=False, description="Zero-based DesktopLUT monitor index.")},
            {"available": "boolean", "profiles": "array", "active_profile": "string or null",
             "sdr_profile": "string or null", "hdr_profile": "string or null", "hdr_active": "boolean"},
            mutates_state=False,
            gui_thread_required=False,
        ),
        ApiMethodSpec(
            "windows.query_gamma_ramp",
            "Return Windows gamma ramp/VCGT state for the target monitor.",
            {"monitor": ApiParamSpec("integer", required=False, description="Zero-based DesktopLUT monitor index.")},
            {"available": "boolean", "gamma_ramp_loaded": "boolean or null", "vcgt_present": "boolean or null"},
            mutates_state=False,
            gui_thread_required=False,
        ),
        ApiMethodSpec(
            "windows.query_monitors",
            "Enumerate DesktopLUT monitors with enough identity for DLC to deterministically "
            "map a monitor index to an Argyll DISPLAY and the physical panel.",
            {},
            {
                "available": "boolean",
                "count": "integer",
                "monitors": (
                    "array of {index:int, device_name:'\\\\.\\DISPLAYn' (Argyll order), friendly_name:string, "
                    "rect:{x,y,width,height}, primary:boolean, device_path:string, hardware_id:string (EDID), "
                    "source_id:int, target_id:int, adapter_id:{low,high}, hdr_capable:boolean, hdr_active:boolean, "
                    "color_space:'SDR'|'ACM_SDR'|'HDR' (ACM_SDR = Windows 'Automatically manage color for apps' on: "
                    "FP16 scRGB composition at SDR luminance — the mode the SDR FALD layer needs; read through "
                    "DisplayConfig since 2026-09-14 (work guide C8) because the DXGI colour space cannot see ACM), "
                    "color_mode_source:'dxgi'|'displayconfig2'|'displayconfig' (which query decided; ABSENT on "
                    "builds before 2026-09-14, whose color_space never says ACM_SDR), "
                    "link_bpc:int (the LIVE link's bits per colour channel — DisplayConfig "
                    "bitsPerColorChannel, NOT the panel's native depth), link_color_encoding:'RGB'|'YCBCR444'|"
                    "'YCBCR422'|'YCBCR420'|'INTENSITY', link_connector:string (DISPLAYCONFIG output "
                    "technology, e.g. 'HDMI', 'DISPLAYPORT_EXTERNAL'), link_format_source:'displayconfig2'|"
                    "'displayconfig' — the four link_* ABSENT on builds before 2026-09-26 (DLC then probes "
                    "DisplayConfig itself, dlc.link_format) and when the query fails, "
                    "settings_slot:int (the DesktopLUT.ini [Display<slot>] section the monitor's settings are "
                    "keyed by — a storage id, NOT the monitor index; -1 = unidentified, attached by index and not "
                    "persisted), edid_id:string + identity_name:string (the stored identity; absent when it is "
                    "empty) — settings_slot/edid_id/identity_name ABSENT on builds before 2026-09-14 (ini "
                    "[Monitor<N>]), "
                    "refresh_hz:number + refresh_rational:{numerator,denominator} (the target mode's vSyncFreq "
                    "the display is driven at now; ABSENT when the query fails), "
                    "edid_luminance:{max_nits, max_frame_average_nits|null, min_nits|null} (the EDID CTA-861.3 "
                    "HDR static metadata the PANEL declares — never masked by an installed profile; ABSENT when "
                    "the EDID has no such block, e.g. SDR-only panels; a max / frame-average ratio well above 1 "
                    "is the cheapest tell of a panel that dims large bright areas, OLED ABL), "
                    "dxgi_luminance:{max_nits, max_full_frame_nits, min_nits} (what Windows tells apps NOW: an "
                    "associated HDR MHC profile replaces the EDID values — MHC2 max = peak, lumi = full frame — "
                    "and the Windows tone map's bypass reports 10000 for both; read edid_luminance for the panel) "
                    "— refresh_*/edid_luminance/dxgi_luminance ABSENT on builds before 2026-12-15}"
                ),
            },
            mutates_state=False,
            gui_thread_required=False,
        ),
    ]

    # The per-phase acceptance sequence DLC runs against the live pipe (and the
    # mock). It exercises the 32-point base-grayscale FALLBACK staging path; the
    # current orchestrator prefers mhc.set_base_lut (a dense DLC-owned 1D .cube)
    # and falls back to set_base_grayscale only when no cube was built. Executing
    # the sequence verbatim requires real cube files for the path-validated
    # methods (set_base_lut / set_3dlut check existence server-side AND in the mock).
    _m, _mode = 0, "SDR"
    # 10 points: the C++ accepts 10/20/32 only (src/grayscale_validate.h); SDR identity on
    # DesktopLUT's (i/9)^2 grid (this goes to the wire unbridged).
    _grayscale = {"point_count": 10, "points": [(i / 9) ** 2 for i in range(10)],
                  "deviations": {ch: [1.0] * 10 for ch in ("r", "g", "b")}}
    sequence_steps = [
        ("initial_state", "state.get", {}),
        (
            "enter",
            "calibration.enter",
            {"monitor": _m, "mode": _mode, "dummy_icc_path": r"<DLC>\third_party\argyll\3.3.0\ref\sRGB.icm", "reason": "DLC contract check"},
        ),
        ("primaries", "mhc.set_primaries", {"monitor": _m, "mode": _mode, "primaries": {"rx": 0.64, "ry": 0.33, "gx": 0.30, "gy": 0.60, "bx": 0.15, "by": 0.06}}),
        ("white", "mhc.set_white", {"monitor": _m, "mode": _mode, "x": 0.3127, "y": 0.3290}),
        ("base_grayscale", "mhc.set_base_grayscale", {"monitor": _m, "mode": _mode, **_grayscale}),
        ("apply_mhc", "mhc.apply", {"monitor": _m, "mode": _mode}),
        ("verify_mhc", "maintenance.verify_mhc", {"monitor": _m, "mode": _mode}),
        ("runtime_3dlut", "runtime.set_3dlut", {"monitor": _m, "mode": _mode, "cube_path": r"RUN\generated\final.cube"}),
        ("final_state", "state.get", {}),
    ]
    sequence = [{"step": step, "request": {"method": method, "params": params}} for step, method, params in sequence_steps]

    return {
        "name": "DesktopLUT Calibrator API",
        "version": CONTRACT_VERSION,
        "transport": {
            "default_pipe": DEFAULT_PIPE_NAME,
            "framing": "one UTF-8 JSON object per line; one request per named-pipe connection",
            "request_envelope": {"method": "string", "params": "object"},
            "response_envelope": {"ok": "boolean", "result": "object when ok", "error": "string when not ok"},
            "versioning": (
                "state.get result carries contract_version (integer; absent = 1, i.e. a build "
                "predating the field). The client checks it at preflight (desktoplut_client."
                "contract_version_mismatch) so a mismatch reads 'update DLC/DesktopLUT' instead "
                "of 'unknown method' mid-run. Additive fields never bump the version."
            ),
            "timeout_and_retries": (
                "The pipe is SINGLE-INSTANCE and the client timeout (default 75s) exceeds the "
                "server's GUI marshal timeout (60s), so a client-side timeout usually means the "
                "GUI thread is wedged mid-mutation. The timed-out request may still be APPLIED "
                "server-side, and a retry fails pipe-busy until the orphaned connection drains. "
                "The server bounds every wait on a connection (request line 15s, reply write 15s, "
                "then at most 5s for the client to close after its reply), so a stalled or "
                "non-reading client frees the pipe on its own; disarming Calibration control "
                "abandons a request still queued for the GUI thread (it does not run). "
                "Retry-safety: every mhc.set_*/mhc.apply/runtime.* call is idempotent (same "
                "params => same state); calibration.enter is retry-safe on a server that reports "
                "snapshot_retained — a re-enter keeps the ORIGINAL pre-session capture per display "
                "instead of overwriting it with the already-cleared state (fable Phase 9 T2). On a "
                "server that omits the field the old single-slot overwrite still applies. Either "
                "way DLC surfaces a stale active calibration mode before entering and keeps the "
                "preflight settings backup as the durable fallback (the captures are in-memory: a "
                "DesktopLUT restart mid-run loses them); mhc.grayscale_commit retried after a real commit "
                "returns baked:false (detectable, surfaced as a seam)."
            ),
        },
        "threading": {
            "pipe_thread": "decode request and marshal GUI mutations",
            "gui_thread": "perform DesktopLUT state/settings mutations for gui_thread_required methods",
        },
        "methods": [method.as_dict() for method in methods],
        "contract_check_sequence": sequence,
        "final_state_checks": [
            "all commands return ok=true",
            "state.get reports running=true",
            "calibration_mode is active after calibration.enter",
            "corrections_enabled=false after calibration.enter",
            "mhc entry for 0:SDR has applied=true",
            "maintenance.verify_mhc reports verified=true",
            "runtime entry for 0:SDR has a cube_path",
        ],
    }


def write_desktoplut_api_spec(output: Path) -> dict[str, Any]:
    spec = build_desktoplut_api_spec()
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text(json.dumps(spec, indent=2), encoding="utf-8")
    return spec
