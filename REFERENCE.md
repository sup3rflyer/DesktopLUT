# DesktopLUT Reference

Detailed technical reference. For working on the code, see [AGENTS.md](AGENTS.md).

## Usage

Run `DesktopLUT.exe` to launch the GUI. Configure LUTs and color corrections per-monitor in the interface.

### Hotkeys
- **Win+Shift+G**: Toggle HDR gamma mode (HDR only, silent in SDR; "Desktop gamma: not set up" when no display has it)
- **Win+Shift+Z**: Toggle HDR on/off for the focused monitor
- **Win+Shift+X**: Toggle analysis overlay (the header's **ANALYSIS** switch). From idle it starts the live layers it needs (hook mode: the analysis-only thread; overlay mode: the overlay on display 0) and stops them again when it ends; refused while the live layers are suspended, and a Suspend turns it off.

The hotkeys belong to the GUI thread's hub window from startup to exit, so they work with nothing configured (through 3.0.0 a running pipeline registered them and handed them between the hub and the overlay window). A combination another program holds stays unregistered, with a warning in Events. Hotkeys can be enabled/disabled in **SETTINGS** → **HOTKEYS**. Key letters are configurable via INI file only.

## Settings File (INI)

Settings saved to `DesktopLUT.ini` next to executable.

**Comments must be on their own line.** The Windows INI API keeps everything after `=` as the value, so `EdidId=ABC1234-SN0001 ; comment` stores the comment too — that identity then never matches and the display is treated as new. The example below keeps every comment on its own line for that reason.

**Note**: Primaries, grayscale, white balance, and desktop gamma are per-monitor in the MHC sections. Besides them, a display's section persists its 3D LUT paths, tonemapping and FALD settings. `DesktopGamma` is derived at startup from per-monitor `HDR_MHCDesktopGamma` (only active when the HDR MHC profile is also enabled).

```ini
[General]
; written by the app: 2 = identity-keyed [Display<slot>] sections, 3 = floats written exactly
; (4 decimals when that reads back as the same number, else up to 9 significant digits)
IniVersion=3
; overlay 3D LUT interpolation: 1 = tetrahedral (default), 0 = trilinear. The DWM hook is always
; tetrahedral, and in hook mode the overlay (preview / analysis) follows it whatever this says.
TetrahedralInterp=1
; 1 = show console window in GUI mode (requires restart)
ConsoleLog=0
; 1 = show frame timing stats in analysis overlay (developer debug)
ShowFrameTiming=0
; 1 = the FALD layer's GPU rate cap never holds a run: the full correction on every present whatever it costs (on a
; weak GPU that stalls the desktop). Read at start, never written; absent = 0.
FaldCoreForce=0
; 1 = dither the HDR output after the 3D LUT (default); 0 = off, for an A/B
HdrDither=1
; 1 = inject DLL into dwm.exe for 3D LUT + tonemapping (overlay-free, including analysis). Absent = 1 on
; Windows 11, 0 on Windows 10 (DefaultDwmHookMode).
DwmHookMode=1
; Calibration pipe arming is per-session (Settings > Calibration > DLC CONTROL) and never persisted as 1.
CalibrationControl=0
; Auto-disable desktop gamma when these apps run
GammaWhitelist=mpv.exe,mpvnet.exe

; Passthrough Mode (hide overlay when specific apps are running)
; 1 = enable passthrough mode
VRRWhitelistEnabled=0
; Comma-separated exe names
VRRWhitelist=game1.exe

; Hotkey settings
HotkeyGammaEnabled=1
HotkeyGammaKey=G
HotkeyHdrEnabled=1
HotkeyHdrKey=Z
HotkeyAnalysisEnabled=1
HotkeyAnalysisKey=X

; Frame pacer settings
; 1 = predictive frame pacer (default)
FramePacerEnabled=1
; 1 = QPC spin-wait for sub-ms precision
FramePacerSpinWait=1
; 1 = auto frame buffer (decouples capture from present)
FrameBuffer=1
; Idle timeout before buffer engages (ms), 0 = always active
FrameBufferIdleMs=3000
; 1 = write per-frame CSV (framepacer.csv) for diagnostics
FramePacerLog=0

; 1 = start minimized to system tray
StartMinimized=0

[UI]
; dark (default), gray or light
Theme=dark
; where DLC keeps its profile, runs and results. Absent = found automatically: a DLC folder
; next to DesktopLUT.exe (<exe>\DLC, or the exe's own folder), one folder up (<exe>\..\DLC),
; two up (<exe>\..\..\DLC, a source checkout's bin\Release), else DlcFolderLast. When set, it
; is used as it is, even if it does not exist.
DlcFolder=D:\Calibration\DLC
; written by the app, absent = none: the folder automatic detection last found DLC in (so a
; DesktopLUT moved away from it still finds it); CLEAR in Settings > Calibration forgets it
DlcFolderLast=E:\Tools\DLC
; days after the last verification before a display is marked for recalibration (0 = off)
RecalReminderDays=90

; One section per physical display ever seen, keyed by identity — NOT by the order
; Windows enumerates displays. Settings follow the panel if it is enumerated at
; another index, a panel that is disconnected keeps its section, and a different
; panel on the same connector starts from defaults. The slot number is just storage.
; Older [Monitor0], [Monitor1] ... sections (index-keyed, before identity keying) are
; migrated on first load: adopted by index the first time a display appears at that
; index, copied into a [Display<slot>] section on the next save, and marked
; "Migrated=Display<slot>" — kept as the original copy, never adopted again.
; The identity keys (DevicePath / EdidId / DisplayName / FirstSeen / LastSeen) are
; written last; a section without them is kept but never matched.
[Display0]
DevicePath=\\?\DISPLAY#ABC1234#5&1a2b3c4&0&UID4353#{e6f07b5f-ee97-4a90-b076-33f57bf4eaa7}
; EDID manufacturer+product code, "-" serial (matches the same panel on another connector)
EdidId=ABC1234-SN0001
; informational only
DisplayName=Example Monitor
; dates the display was first / last connected (informational)
FirstSeen=2026-09-14
LastSeen=2026-10-07
; 3D LUT for SDR (applied by DWM hook in DwmHookMode)
LUT_SDR=C:\path\to\sdr.cube
; 3D LUT for HDR
LUT_HDR=C:\path\to\hdr.cube
; the 3D LUT stage's switch: true = off, the path is kept (also LUT_SDR_Bypass)
LUT_HDR_Bypass=false

; HDR tonemapping (applied by DWM hook when DwmHookMode=1, overlay shader as fallback)
HDR_TonemapEnabled=0
; BT2390 (default), SoftClip, Reinhard, BT2446A, HardClip
HDR_TonemapCurve=BT2390
; content peak (MaxCLL) for static mode; default 1000 (CONTENT PEAK in the GUI)
HDR_TonemapSourcePeak=1000.0
; display peak (DISPLAY PEAK); default 1000. A display seen for the first time starts at the peak it reports
; (DXGI, else the EDID), rounded to 10 nits, when that is 400 nits or more.
HDR_TonemapTargetPeak=1000.0
; 1 = detect peak per-frame
HDR_TonemapDynamic=0

; what Windows tells games and apps this display peaks at (HDR): auto = 10000 nits while DesktopLUT's tone map
; runs over the full range (dynamic, or a static content peak of 10000), else the panel's; bypass = always 10000 (Windows and apps never tone map); panel = always the panel's.
; Replaces MaxTmlEnabled / MaxTmlPeak (removed on save).
WindowsToneMap=auto

; --- MHC ICC Profile (SDR) ---
SDR_MHCEnabled=true
SDR_MHCProfilePath=C:\Windows\system32\spool\drivers\color\DesktopLUT_Mon0_SDR_xxx.icm
SDR_MHCPrimariesEnabled=true
; 0=sRGB, 1=P3-D65, 2=AdobeRGB, 3=Rec.2020, 4=Custom
SDR_MHCPrimariesPreset=4
SDR_MHCPrimariesRed=0.68, 0.32
SDR_MHCPrimariesGreen=0.30, 0.60
SDR_MHCPrimariesBlue=0.15, 0.06
SDR_MHCPrimariesWhite=0.3127, 0.3290
; 1D cube or ICC — locks grayscale section
SDR_MHCSourceFile=C:\path\to\1D.cube
SDR_MHCSourceIs1DCube=true
SDR_MHCGrayscaleEnabled=true
; 10, 20, or 32
SDR_MHCGrayscalePoints=20
SDR_MHCGrayscaleData=0.000; 0.003; ...
; older base-curve flag: GAMMA 2.4 as MHCCorrGS24 below, and the profile's TRC tag becomes 2.4
SDR_MHCGrayscale24=false
SDR_MHCWhiteBalanceEnabled=false
SDR_MHCWhiteBalanceWx=0.3127
SDR_MHCWhiteBalanceWy=0.3290
; Fine-tuning grayscale on top of base
SDR_MHCCorrGSEnabled=false
SDR_MHCCorrGSPoints=20
SDR_MHCCorrGSData=...
; the GAMMA 2.4 switch (independent of CorrGSEnabled): the 1D LUT reads base + fine-tune at t^(2.4/2.2), so the
; 2.2 calibration shows pure 2.4 (BT.1886 at zero black) on the grey axis; held off during live curve/profile edits
SDR_MHCCorrGS24=false
; Active permutation bitmask (WB=1, DG=2, GS=4, NOPRIM=8, NOGRAY=16, PEAK_MAX=32 — HDR: reports 10000 nits)
SDR_MHCActivePerm=0
; Cached profile paths indexed by permutation bitmask
SDR_MHCPermPath0=
; ...through MHCPermPath63; entries from 8 up (the stage-bypass and 10000-nit variants) are written only while cached
SDR_MHCPermPath1=

; --- MHC ICC Profile (HDR) ---
HDR_MHCEnabled=true
HDR_MHCProfilePath=C:\Windows\system32\spool\drivers\color\DesktopLUT_Mon0_HDR_xxx.icm
HDR_MHCPrimariesEnabled=true
HDR_MHCPrimariesPreset=4
HDR_MHCSourceFile=C:\path\to\hdr.cube
HDR_MHCSourceIs1DCube=true
HDR_MHCGrayscaleEnabled=true
HDR_MHCGrayscalePeak=10000.0
; true = sRGB→2.2 baked into 1D LUT for SDR range; hotswaps via permutation cache
HDR_MHCDesktopGamma=false
; Windows SDR white level (nits) desktop gamma is referenced to; follows the live level in HDR, outside calibration sessions (absent = 80)
HDR_MHCDgSdrWhiteNits=116.0000
HDR_MHCWhiteBalanceEnabled=false
; Fine-tuning grayscale on top of base
HDR_MHCCorrGSEnabled=false
HDR_MHCCorrGSPeak=10000.0
; Active permutation bitmask (WB=1, DG=2, GS=4, NOPRIM=8, NOGRAY=16, PEAK_MAX=32 — HDR: reports 10000 nits)
HDR_MHCActivePerm=2
; Cached profiles indexed by bitmask (0-63)
HDR_MHCPermPath0=
; DG-only variant
HDR_MHCPermPath2=C:\...\DesktopLUT_Mon0_HDR_P2_xxx.icm
; SDR white each cached variant's DG was baked with (0 = no DG in it; absent = MHCDgSdrWhiteNits); a mismatch regenerates / re-bakes it
HDR_MHCPermDgWhite2=116.0000
; Refresh-rate trim (src/refresh_trim.h): the trim each cached variant was baked with, written only for a trimmed one
; (absent = none). A variant whose stamp is not what the display's live rate wants is swapped from the trim stash or
; re-baked. The trim's data is the display's DLC DIP (DLC\dip_store.json, refresh_response), never the INI.
HDR_MHCPermTrim2=3f6c0a1d9e2b4c57
; The trim's switch, written only when on (absent = off, the default)
HDR_MHCRefreshTrim=1
; SDR CONTENT: GAMMA 2.2 (the Pipeline page's one step), written only when known. The peak Windows reported for the
; display just before the step put a profile of ours on it: a profile with no measured peak (no imported file, no base
; curve) and the identity profile carry it in their luminance tags instead of the 1000-nit default (absent = 1000).
HDR_MHCPanelPeak=600.0000
; The display's HDR default profile before the step, when it was not ours (the Windows HDR Calibration app's): the
; step's switch-off makes it the default again
HDR_MHCPriorDefault=HDR Calibration_1.icc
```

## Refresh-Rate Trim (HDR MHC)

Some panels are brighter at lower refresh rates (one mini-LED monitor measured in HDR: +3.4 % at 0.5-10 nits ... +1.0 % at 1000 at
47.952 Hz; luminance only, channel-independent, not linear in frame period). DLC measures the response and records it in
the display's DIP: `<DLC folder>\dip_store.json`, record `"<display>:HDR"`, section `refresh_response` (per measured rate
its exact rational and, per grey level, the light at that rate over the light at 60 Hz; `same_as` where DLC's tests found
two rates equal, e.g. 48 = 47.952, 59.94 = 60). DesktopLUT finds the DLC folder through Settings → CALIBRATION → DLC FOLDER
(`[UI] DlcFolder`, else found automatically, see the INI above), matches the section to a live display by the EDID hardware id it recorded
(twin panels also by device path), and derives the trim at bake time: `g = 1 / ratio`, held below the lowest level,
faded out to 1 above the highest (nothing is measured there: a monotone curve in log level from the top level's gain and
slope to 1, flat, at the panel's peak — the section's `peak_nits`, else the HDR profile's), applied as the HDR MHC 1D
LUT's LAST stage (after the fine-tune and desktop gamma) on the drive, keyed by the drive's 60-Hz light (the profile's
own calibration is the panel model). The matrix is untouched. Only measured rates get a trim; 60 Hz, a rate equal to it, and any unmeasured rate get none.

The variants are the permutation cache's, STAMPED with the trim (`HDR_MHCPermTrim<k>`), like desktop gamma's SDR white:
on a refresh change (WM_DISPLAYCHANGE, burst stages, the 15 s tick) each display's live vSyncFreq is matched within
0.01 Hz to a measured rate and the stamped variant is swapped in (`SwapMhcPermBits`, files only, associated once; a
switch back takes the variant from the trim stash, no bake), and the MHC transition burst restarts after the swap.
Nothing changes during a calibration session (`calibration.enter` clears the trim for the pair), a live edit, an open
MHC dialog. At exit every display goes back to its untrimmed variant. No DLC folder / DIP / section, or the switch off =
no trim, and the profiles are byte-identical to a build without the feature (`tests/test_mhc_golden.cpp`).

The DIP is read again on every display change, the REFRESH TRIM row's switch / RELOAD (new interface: **PIPELINE** →
**GRAYSCALE** on the HDR side), and `layers.set
refresh_trim`; `state.get` reports `refresh_trim` per `<monitor>:HDR` (the live rate, the trim, whether it is on
screen, the DIP section). A refresh-response measurement must run with `layers.set refresh_trim=false`.

## DWM Hook Mode

When `DwmHookMode=1` (Settings → **DWM HOOK**; without the key: on for Windows 11, off for Windows 10), 3D LUTs and HDR tonemapping are applied by injecting `DwmHook.dll` into `dwm.exe` instead of using the Desktop Duplication overlay. This is overlay-free — no extra window, no capture latency.

**How it works**:
1. When a display needs the live layers, `dwm_inject.cpp` stages the DLL and the LUT files in the hook folder `%ProgramData%\DesktopLUT\` (`DwmHook.dll`, `luts\` for one injection's cubes / FALD panel files / `monitors.dat` / `host.pid`, `hook\` for what the DLL writes; layout in `shared/dwm_hook_paths.h`), then elevates its thread to SYSTEM (it impersonates a system process's token: needed to open `dwm.exe`) and injects the DLL via `CreateRemoteThread(LoadLibraryW)`. The folder (`src/dwm_hook_staging.*`, descriptors in `shared/dwm_hook_security.h`) is created by the elevated host with its DACL in the same call: owner Administrators, protected (nothing inherited from `%ProgramData%`), SYSTEM and Administrators full, the Window Manager group `S-1-5-90-0` (every session's `dwm.exe`) read + execute, and modify in `hook\` only; nobody else anything. Before every use it is opened by handle without following a reparse point and must be a real directory owned by Administrators or SYSTEM with exactly that DACL; otherwise the injection is refused with the reason, nothing is repaired (anyone can create folders in `%ProgramData%`, and a folder someone made first may be held open by them with rights a new DACL does not take back), and the engine falls back to the overlay at once. The folders are held open without delete sharing while in use; every file inside is created, written and deleted relative to the folder's handle (NtCreateFile, no reparse points followed). The DLL takes the folder from its own module path, never from its environment. The named objects (config and FALD sections, the live-preview block, the host-liveness mutex, the FALD events, the DLL's heartbeat) carry explicit DACLs granting the Window Manager group only the access the DLL uses, and an object of ours that another account created first is refused (owner check). Up to 3.0.0 all of this lived in `%SYSTEMROOT%\Temp\` with NULL DACLs; the first injection or ejection deletes what an older version left there (`DesktopLUT_*` names, a `DwmHook.dll` that carries our names), by handle.
2. `DwmHook.dll` hooks `IDXGISwapChain::Present` in DWM using MinHook. It identifies monitor swapchains by matching desktop coordinates from `IDXGIOutput::GetDesc`.
3. Before each Present call, the hook applies 3D LUT + ICtCp tonemapping via pixel/compute shaders. All 5 tonemap curves are supported (BT.2390, SoftClip, Reinhard, BT.2446A, HardClip) including dynamic peak detection (every 4th pixel, temporal EMA smoothing — the same shaders as the overlay, `shared/peak_detect.h`).
4. Live parameter updates (tonemapping changes, monitor hotplug) are communicated via shared memory IPC (`Global\DesktopLUT_DwmHook_Config`) — no re-injection needed.
5. **Live edit preview** (MHC fine-tune editors, `mhc.grayscale_live_*`): the edited display's scanout runs an identity profile and the hook applies the display's MHC profile as the last step of its pass — the very matrix and LUT entries the bake writes (`src/mhc_preview.h`, `shared/mhc_scanout_hlsl.h`). The data travels in its own mapping (`Global\DesktopLUT_DwmHook_MhcPreview`, `DwmHookMhcPreview`); the config carries its generation (`mhcPreviewGen`) and the DLL acknowledges each one (`ackGen`), so an older resident DLL is detected and the edit does not start. Without a live hook (overlay mode, or no hook work) the overlay applies the preview instead, after its own 3D LUT.

**Analysis-only mode**: When analysis is the only active correction, a lightweight thread runs instead of the full overlay pipeline — just DD capture + analysis compute shader, no overlay windows, no swapchain, no pixel shader. This eliminates the fullscreen TOPMOST overlay that would break NVIDIA G-Sync. The full DD overlay only activates for non-DWM-hook shader corrections, or for an editor's live preview while the hook is not live (in hook mode the hook applies the preview itself: `mhc_preview.h`). State tracked by `g_analysisOnlyMode` atomic. Desktop Duplication delivers the frame BEFORE the hook, so in hook mode the analysis readout is the content signal ahead of the 3D LUT and tone map — it measures what apps draw, never what the hook outputs (measured 2026-10-15: a PQ 860 window read Peak 2257.5 nits with the tone map on; a post-hook capture would read ≤ the 1700-nit target).

**Health monitoring**: GUI-side watchdog timer checks injection health every 5s (heartbeat event) and re-injects a hook that is gone while a display has work for it. Orphan detection: DesktopLUT holds a named mutex for as long as its process lives (`Global\DesktopLUT_DwmHook_HostAlive_<pid>`, announced on the second line of the staged `host.pid`), and a thread of the DLL blocks on it: when DesktopLUT ends in any way (exit, kill, crash) Windows hands the abandoned mutex to that thread at once, and it restores DWM's patched globals and code, disables its hooks and stays loaded but inert. Nothing is polled inside `dwm.exe` (the DLL used to read the whole process list there every 5 s); only with an older DesktopLUT.exe that offers no mutex does the DLL fall back to that poll. The same thread serves the other direction: a hook that cannot create its rendering resources (final for that injection) reports it once from the present path, reverts itself the same way and closes the heartbeat, so the watchdog sees it as gone instead of a hook that looks alive and corrects nothing. The hook is given up — hook mode switched off and saved, the overlay takes the live layers over, a notice and an Events entry say so (not during a calibration run or live edit: then it only stops trying) — when (`src/dwm_hook_stability.h`):
- the first injection of a start fails twice (one retry after 5 s);
- a re-injection fails 3 times in a row;
- it flaps: 5 re-injections without 30 s attached between them (a start re-arms this count);
- it keeps detaching slowly: 6 detaches within 2 hours, or 10 within 24 hours. These counts survive restarts of the live layers; an isolated DWM restart (a Windows update, a driver install) stays far below them.

Switching **DWM HOOK** on again clears every count.

**Pre-flight**: before injecting, the host reads the on-disk `dwmcore.dll` as data (never loaded) and runs the DLL's own scan for the path it will take (`src/dwmcore_scan.*`, the patterns in `shared/dwm_hook_patterns.h`; about 25 ms, once per process). When an anchor is missing — `Present` (without it the DLL refuses to load), `OverlaysEnabled` (without it fullscreen windows bypass the LUT; on 25H2 its OverlayTestMode operand too), and before 25H2 `IsCandidateDirectFlipCompatible` — DesktopLUT does not touch `dwm.exe` and falls back to the overlay at once, saying the Windows update moved what the hook needs. `state.get` reports it as `hook.dwmcore.preflight {ran, ok, missing}`.

**Untested Windows builds**: the DLL picks its pattern set by Windows build (26200+ 25H2, 26100 24H2, 22000+ Windows 11, else Windows 10) with no upper bound; on 26100.x it takes the 25H2 set when the 25H2 anchors resolve in that dwmcore (24H2 and 25H2 share cumulative updates: a patched 24H2 runs the 25H2-era dwmcore, where the 24H2 `Present` pattern matches nowhere). The host compares the running `dwmcore.dll` file version with the newest one this release was verified against for that set (`src/dwm_hook_build.h`, `kVerifiedDwmcore`: 25H2 = 10.0.26100.9168; no version recorded for the other sets). A newer one still injects: the **DWM HOOK** row shows **UNTESTED WINDOWS UPDATE**, the first injection adds one Events entry. A set with no version recorded, or an unreadable version, shows nothing. `state.get` reports `hook.dwmcore {version, verified_up_to, tested: true|false|null, verdict: verified|newer|no_baseline|unknown}`. A pattern the DLL does not find fails safe: without the `Present` pattern it refuses to load (the injection fails, then the fall-back above); a missing secondary pattern only leaves that hook or patch out (logged in `DesktopLUT_dwmhook.log`). A pattern that still matches while dwmcore's internals moved is what the notice is for: the Aug 2026 update tinted the desktop instead of failing.

**Repair**: Windows updates can break DWM internals (AOB patterns, struct offsets). The hook then has to be repaired against the new `dwmcore.dll`; [AGENTS.md](AGENTS.md) §7 lists the rules for that. Until then, switch DWM HOOK off and use overlay mode.

**Twin-panel routing on 25H2**: the 25H2 overlay context exposes no monitor position (HW-probed 2026-09-04: the context object holds only device-space rects, never the second panel's desktop rect), so `ApplyLUTDirect` matches a context to `monitors.dat` by back-buffer size, then bit depth, then first-present ORDER. Two identical panels (same resolution + bpc, e.g. two 4K 10-bit HDR displays) are therefore a coin toss, re-rolled on every injection — and every LUT set/clear re-injects. Fix: the DLL persists its context→position assignment in `%ProgramData%\DesktopLUT\hook\DesktopLUT_hook_routing_<dwmPid>.dat` (keyed by the dwm.exe pid + creation time and the monitors.dat topology) and honours it on the next injection of the same dwm.exe (`pinned` in the hook log, vs `order-match` for a fresh roll). A twin context that arrives while BOTH positions are held by contexts that presented this injection is a replacement for one DWM destroyed (a mode change / HDR toggle recreates the overlay context); it is placed `provisional` on the position whose holder presented least recently and settled by liveness — the survivor keeps presenting, the dead one never does — into `replaced` (a pin; `confirmed` cleared), or moved the first time the guessed position's holder presents. Provisional entries are never loaded as pins, and pins sharing one position are all dropped at load (the 2026-09-06 failure: the old blind fallback stacked the replacement onto monitor 0, persisted it, and both panels rendered monitor 0's LUT on every re-injection). **Identity beacon (positive identification, survives reboots)**: pins are keyed to one dwm.exe lifetime, so every reboot used to be a fresh coin toss. After every injection (and after the resend pump of a display change) the host runs a beacon session: one 8x8 solid-colour topmost window per monitor at its top-left corner (palette `DwmHookBeaconRGB` in `shared/dwm_hook_config.h`: monitor i gets colour (i mod 6)+1), repainted every 40 ms so DWM composes a frame on each monitor; the DLL (`ProbeBeacon`) copies that corner of each twin context's back buffer into a staging texture and reads it on the next present with DO_NOT_WAIT (no GPU sync in the present path), classifies by channel dominance (works for 8-bit, 10-bit and scRGB FP16), and assigns the context to the monitor showing that colour — method `beacon`, authoritative over pins/order, never sets `needs_check`. The session ends when the routing file shows every twin identified (typically < 300 ms) or after 2 s; rigs without indistinguishable twins skip it. **SETTINGS** → ENGINE → **TWIN ROUTING** (drawn only while two connected displays are twins — same size and bit depth by the hook's own DXGI enumeration, `DwmHookTwinGroups` — whatever the engine, disabled unless the hook is resident, so switching DWM HOOK moves nothing): **IDENTIFY** runs a session (`act::IdentifyHookTwins`), and one **TWINS** row per pair shows how each display was matched (`beacon` reads *identified*, `unique`/`bpc`/`legacy` *unambiguous*, `order` *guessed*, `replaced` *inferred*) with **SWAP** (`act::SwapHookRoutingWithTwin`: the pair exchanges its recorded contexts and the hook re-injects; only holds where identification is impossible, since the beacon runs after the re-injection). Three or more alike: assigned over the pipe only. The rows read a copy the hub rebuilds on display changes, injections, beacon sessions, swaps and when the window opens (`RefreshHookRouting`), never per frame. Pipe: `hook.set_routing {action:"identify"}` runs a blocking session. The host reports it as `state.get → hook {active, needs_check, routing{session, stale, confirmed, entries[{ctx,left,top,method,monitor}]}}` on the calibration pipe and exposes `hook.set_routing {action: swap|confirm|clear|assign}`: `swap` exchanges a monitor's assignment with its single indistinguishable twin and re-injects; `confirm` records that a client verified the assignment through a meter (the DLL clears the flag whenever it has to order-match a new context); `clear` deletes the file (fresh roll). A DWM restart invalidates the file (`stale`) — the next injection rolls once, then sticks again. DLC's hardware-readiness self-check installs a probe cube, reads a patch with it on/off, swaps once if the meter sees no change, and refuses if it still sees none.

**Transient monitor-state hardening**: DWM can temporarily hide a monitor's DXGI output when a fullscreen video takes over, or briefly report HDR=false during color re-brokering. Without protection, this corrupts context→monitor routing mid-frame and can crash DWM. Mitigations:
- Hook side (`UpdateLocalTonemapFromShared` in `dwm_hook/dllmain.cpp`): require 3 consecutive observations of a monitor-count shrink or same-position HDR-flag flip before accepting. Benign growth and tonemap-param tweaks apply immediately. Context position cache invalidated on topology changes.
- Host side (`EnumerateDxgiMonitors` in `src/dwm_inject.cpp`): retry DXGI enumeration up to 2× with 50 ms spacing if the fresh result shrank vs the last known-good count.
- `RenderLUT` (in `dwm_hook/hook_render.cpp`): for FP16 backbuffers, `colorMode` follows the monitor's actual mode (the debounced `IsMonitorHdr`: HDR → 1, ACM SDR → 2), not which LUT is configured — an HDR LUT can stay loaded while the display is in SDR. Which LUT is staged for the position decides only when the position is missing from the detected state.
- Host side (`StartDwmHookConfigResends` in `src/gui.cpp`): because of the debounce one config push never flips hook state, so every display change and HDR/SDR switch pushes a fresh snapshot and then resends it a few times.

## MHC Profile Self-Healing

Windows can silently drop MHC calibration without unassociating the profile. Two failure modes, both covered:

**Mode A — Association dropped** (Windows no longer reports our profile as default). Causes: Color Management control panel opened, calibration tool ran, driver reset, `WcsSetCalibrationManagementState` toggled. Detection: `QueryDisplayDefaultProfile` returns something other than our expected name.

**Mode B — Association intact, hardware LUT reverted** (the MHC2 tag stops being honored by the compositor/driver while Windows still reports our profile as default; visible symptom is white balance / grayscale snapping back to uncalibrated). Causes: GPU vendor control panels writing their own gamma state, driver-internal resets, `ImmersiveColorSet` refresh, fullscreen game exit, sleep/wake edge cases. No API detects this state.

**Mode C — Stale association re-brokered** (Windows picks an outdated `DesktopLUT_*` entry as default during a mode switch). Cause: regeneration and prior sessions can leave dead entries in a display's association lists — orphan cleanup deletes the `.icm` files but cannot disassociate entries from prior sessions (no adapter LUID available). During HDR↔SDR transitions Windows re-brokers the default from the association list and can land on a stale entry.

**Defensive infrastructure** (all active whenever the host is running, independent of whether the processing thread is alive):

| Mechanism | Interval / Trigger | Handles |
|---|---|---|
| `VerifyAndRestoreMhcProfiles` | Every 15 s (GUI-thread timer) | Mode A — re-associates any profile that lost its default status, after verifying the `.icm` file still exists |
| `TriggerCalibrationLoader` | Every 5 min blind kick, plus event handlers | Mode B — runs Windows' own `\Microsoft\Windows\WindowsColorSystem\Calibration Loader` scheduled task via `schtasks /Run`, which rewrites MHC2 into hardware without disassociating (no fallback-profile flicker) |
| ICM registry watcher thread | `RegNotifyChangeKeyValue` on HKCU+HKLM `ICM\ProfileAssociations\Display` and HKCU `ICM\Display`, 500 ms debounce | Mode B — catches third-party writes from calibration tools, colorcpl, GPU vendor panels |
| `ReapplyAllMhcProfiles` fallback | On demand, if `TriggerCalibrationLoader` fails | Mode B — remove+re-add kick when DisplayCAL's installer (or similar) has disabled the Calibration Loader task |
| Event-driven reapply | WM_DISPLAYCHANGE, WM_WTSSESSION_CHANGE unlock, WM_SETTINGCHANGE ImmersiveColorSet, WM_POWERBROADCAST wake | Mode A + Mode B proactively on known triggers |
| `SweepStaleMhcAssociations` | Whenever the live layers start and in every transition-burst stage | Mode C — enumerates each display's association list via `ColorProfileGetDisplayList` and removes any `DesktopLUT_*` entry not referenced by current settings, from both the SDR and Advanced Color lists |
| Transition burst | Staged at +2 s / +7 s / +22 s after ImmersiveColorSet, any WM_DISPLAYCHANGE (including refresh-rate-only modesets), resume, session unlock, display wake | Modes A+B+C — each stage runs verify + sweep + an unconditional Calibration Loader kick. Outlasts Windows' own transition processing, which can re-broker associations or reload hardware LUTs *after* a single immediate reapply |

The Calibration Loader is preferred over remove+re-add because it never disassociates — the display never briefly falls back to sRGB IEC or another profile, so there's no visible flicker. The transition burst exists because a mode switch is a race: one immediate reapply can be overwritten by Windows' own late transition work, and Mode B staleness right after a switch is invisible to association queries — so the burst re-asserts unconditionally until the transition has long settled.

## HDR Color Pipeline (ICtCp-based)

HDR processing uses the Dolby ICtCp color space for perceptually accurate tonemapping and grayscale correction. LUTs expect PQ-encoded Rec.2020 input.

**Pipeline (per-channel Rec.2020 grayscale + ICtCp tonemap):**
1. **Desktop Gamma**: sRGB→2.2 correction via precomputed 1D LUT (t4), over the range up to the monitor's Windows SDR white level (SDR content brightness) and relative to it. The LUT is octave-indexed (the float bit pattern as index: 64 texels per octave from 2^-20 to white), so it is accurate to ~1e-4 relative from sRGB code 1 up
2. **BT.709 → Rec.2020**: Standards-derived RGB primary conversion per ITU-R BT.2087
3. **Primaries Matrix**: Display calibration in linear Rec.2020 (includes Bradford chromatic adaptation)
4. **Per-channel Grayscale**: PQ-domain R/G/B interpolation with linear gains (via t5/t6 LUT)
5. **Rec.2020 → ICtCp**: LMS (Hunt-Pointer-Estevez) → PQ encode (t5) → ICtCp matrix
6. **ICtCp Tonemapping** (on I channel only, CT/CP unchanged = hue preserved):
   - Tonemapping (content preference - static or dynamic)
7. **ICtCp → PQ Rec.2020**: Inverse transforms → PQ decode (t6) for LUT input
8. **Apply LUT**: Tetrahedral or trilinear interpolation, then the **HDR output dither** on the PQ value (`shared/hdr_dither.h`: blue-noise TPDF of ±1 LSB of 10-bit PQ, static pattern; on by default, **HDR DITHER** / INI `HdrDither`)
9. **PQ → scRGB**: ST.2084 EOTF (t6) → White Balance (von Kries gains) → Rec.2020 → BT.709

**Why ICtCp?** (from Dolby whitepaper)
- I channel correlates r=0.998 with true luminance (vs r=0.819 for Y'CbCr)
- Max 8° hue deviation vs 23° for Y'CbCr during saturation changes
- More uniform MacAdam ellipses = better perceptual accuracy
- 10-bit ICtCp ≈ 11.5-bit Y'CbCr quality

**Processing Order**: Grayscale is per-channel in Rec.2020 BEFORE ICtCp conversion. Tonemapping operates on I channel inside ICtCp. This separation allows independent R/G/B grayscale correction (display calibration) while preserving ICtCp's hue-preserving tonemapping. Combined into a single ICtCp pass (grayscale feeds directly into the Rec.2020→LMS→PQ→ICtCp chain, avoiding separate PQ encode/decode round-trips).

**Tonemapping**: PQ-native curves for both static and dynamic modes (BT.2390 per ITU-R spec). All transfer functions use precomputed 1D LUT textures — zero analytical pow() in the pixel shader hot path. BT.2446A remains linear-space (4 pow() due to complex gamma operations that resist tabulation). Guards: BT.2390 KS≥1 singularity passthrough, BT.2446A 1-nit division floor. SoftClip and Reinhard (one HLSL copy for the overlay and the hook: `shared/tonemap_curves.h`, derivation in its header; `tests/test_tonemap_curves.cpp`) are peak-preserving shoulders above BT.2390's knee KS = 1.5·PQ(target) − 0.5·PQ(peak) (floored at 0; 0 for SDR targets ≤ 203 nits) — the shoulder always spans 3× its output, so the knee rises toward the target when little compression is needed (1800-nit target: 1708 / 1210 / 774 nits for a 2000 / 4000 / 10000-nit peak; until 2026-10-07 it was 0.8 × PQ(target), 401 nits, which dimmed content the panel can show): slope exactly 1 at the knee, the static source peak / detected frame peak lands exactly on the target, concave, content above that peak clips. With x = I − knee, H = target − knee, S = peak − knee (PQ): Reinhard = extended Reinhard x / (1 + x·(S−H)/(S·H)); SoftClip = normalised exponential H·(1 − e^(−a·x)) / (1 − e^(−a·S)) with `a` solved per pixel (closed-form start + 2 Newton steps) so the knee slope is 1. As the peak falls to the target both tend to identity + clip, so the 3 % crossfade below is not applied to them (it would put a partial hard clip back at the target). The dynamic detector measures luminance while the curves map I, which sits above PQ(Y) for saturated colours (~+0.03 PQ for BT.709 blue): when a saturated highlight sets the frame peak, its top clips at the target (BT.2390 behaves the same). (2026-03 to 2026-09 they were the original knee + H·(1 − e^(−x/H)) and knee + H·x/(x + H) with `S` in place of the inner `H`: a knee kink of H/S and the peak always at 63 % / 50 % of the headroom — 985 / 809 nits (SoftClip / Reinhard) at a 1700-nit target.) Dynamic mode: the detected peak is floored at the target, and at target × 1.1 for BT.2390/BT.2446A (`DlutDynamicPeakFloorNits`, `shared/tonemap_curves.h`), which need a source above the target (BT.2390's knee reaches the Hermite singularity at source = target). BT.2446A ("BT.2446A" in the GUI) is not BT.2446-1 Method A: it borrows Method A's log + piecewise shape for a shoulder above a knee at 0.8 × target (linear, source-normalised), with a fixed ρ_SDR = 33 and ρ_HDR from the overshoot compression ratio; content above the source peak clips at the target (one HLSL copy in `shared/tonemap_curves.h`). 3% PQ hysteresis crossfade prevents flicker when detected peak oscillates near target (BT.2390/BT.2446A/HardClip; SoftClip/Reinhard are continuous there by construction). Dynamic peak detection (overlay 2026-09-13, DWM hook 2026-09-21; one copy in `shared/peak_detect.h`): every 4th pixel in both axes (960×540 samples at 4K) in one 16×16-thread group per 64×64-px tile, atomic max, then a one-thread pass for the temporal smoothing (exponential rise/fall + slew limit, unchanged). Until then it sampled an 80×45 lattice (pixels 48k, 48m): a highlight between the samples was shown uncompressed and a highlight's compression depended on where it sat against a 48-px grid. Highlights smaller than 4 px can still fall between samples — deliberate: 1/16 the bandwidth of an every-pixel read, and a lone sparkle cannot drive the whole frame's curve. The shared peak constant buffer is rewritten on every dispatch, so monitors of different sizes each reduce their own frame.

Negative scRGB values (wide-gamut) are clipped during LMS→PQ encoding (no valid PQ for negative light).

### ICtCp Matrix Constants

```
Rec.2020 RGB → LMS (Hunt-Pointer-Estevez-derived, Dolby ICtCp variant with 4% crosstalk):
    1688/4096, 2146/4096,  262/4096    // 0.4121, 0.5239, 0.0640
     683/4096, 2951/4096,  462/4096    // 0.1667, 0.7205, 0.1128
      99/4096,  309/4096, 3688/4096    // 0.0242, 0.0754, 0.9004

L'M'S' → ICtCp:
    2048/4096,  2048/4096,     0/4096  // I = 0.5*L' + 0.5*M'
    6610/4096,-13613/4096,  7003/4096  // CT (tritan, yellow-blue)
   17933/4096,-17390/4096,  -543/4096  // CP (protan, red-green)

ICtCp → L'M'S':
    1.0,  0.00860904,  0.11102963
    1.0, -0.00860904, -0.11102963
    1.0,  0.56003134, -0.32062717
```

**PQ (ST.2084) constants**: m1=0.1593, m2=78.84, c1=0.8359, c2=18.85, c3=18.69

### Performance Cost

ICtCp pipeline adds ~4 matrix multiplies and LUT-based PQ encode/decode (~100 extra ALU ops/pixel). At 4K@144Hz: <1% overhead on modern GPUs. All transfer functions (sRGB, PQ, desktop gamma, white balance gamma) use precomputed 1D texture lookups — zero analytical pow() on the main pixel shader path.

| Tonemap Curve | pow() ops |
|---------------|-----------|
| BT.2390/SoftClip/Reinhard/HardClip | 0 (PQ via LUT; SoftClip: 4 exp for pixels above the knee) |
| BT.2446A | 4 (complex gamma operations) |

## SDR Color Pipeline

```
Primaries (matrix, linear) → sRGB encode (t7 LUT) → 2.4γ (per-channel pow) → Per-channel Grayscale
    (sqrt-domain R/G/B) → 3D LUT → White Balance (t10 LUT) → Output (ACM: sRGB decode via t8)
```

Transfer functions via precomputed 1D texture lookups; the optional 2.4γ is the one analytical pow().

**Grayscale**: Per-channel (R/G/B independent corrections) in sqrt-domain sRGB signal space. Uses sqrt distribution matching 2.2 gamma signal levels, so slider N affects patch N in calibration software.

**2.4 Gamma**: Optional BT.1886 transform: each channel's signal enters the calibrated 2.2 chain at `pow(t, 2.4/2.2)`, ahead of the grayscale correction, so a display calibrated to pure 2.2 shows `t^2.4` (the same warp the MHC bake applies ahead of its base + fine-tune curve, `MhcGamma24Warp`). Independent of grayscale correction - can be used alone or combined.

**Primaries Matrix**: Uses gamma 2.2 decode AND encode (not sRGB). This ensures:
- Identity matrix = zero change (perfect round-trip)
- Only chromaticity is corrected, gamma curve unchanged
- Matches display reality (displays decode with ~2.2, not sRGB EOTF)
- Includes Bradford chromatic adaptation when white points differ

## Primaries Correction

Maps sRGB content to display correctly on wide-gamut monitors. Without correction, wide-gamut displays show oversaturated colors because they interpret sRGB values as their own wider primaries.

**How it works**:
- Decodes signal with gamma 2.2 (matching actual display behavior)
- Applies 3x3 matrix to transform sRGB primaries → display primaries
- Encodes with gamma 2.2 (same as decode = no gamma change)
- Only chromaticity changes, luminance/gamma curve unchanged

**Bradford Adaptation**: When source and target white points differ by >0.01 in xy, Bradford chromatic adaptation is applied. This is the industry-standard method for white point conversion, transforming the entire color space correctly (not just neutrals). Skipped when white points are similar for pure colorimetric mapping.

**Detect Button**: Uses `GetMonitorPrimariesFromEDID()` which parses actual EDID data from Windows registry (bytes 25-34 contain CIE 1931 xy chromaticity as 10-bit values). Falls back to DXGI if EDID parsing fails. **White point defaults to D65** because most displays have presets that already calibrate to D65 internally - using EDID native white would double-correct. For non-D65 displays, manually measure and enter the white point.

**Presets**: sRGB/Rec.709, P3-D65, Adobe RGB, Rec.2020, Custom. Custom values are preserved when switching between presets.

## HDR Gamma Toggle

**HDR content**: Uses PQ EOTF (ST.2084) - an absolute standard defining exact nit values. No gamma ambiguity.

**SDR content in HDR mode**: Windows encodes SDR with sRGB, but SDR content was mastered for 2.2 gamma (the de facto standard for 20+ years). Windows doesn't allow SDR content to use 2.2 EOTF in HDR mode.
```
sRGB:      L = ((V + 0.055) / 1.055)^2.4  (with linear toe)
2.2:       L = V^2.2                       (mastering standard)
```

The toggle converts SDR content from sRGB OETF to 2.2 gamma before HDR processing. Affects both SDR and HDR content, which is why there's a whitelist (auto-disable for specific apps) and a toggle hotkey (Win+Shift+G).

## Windows Tonemapping Control

| Setting | Scope | Purpose |
|---------|-------|---------|
| **MaxCLL** (swapchain metadata) | Per-app | "My content peaks at X nits" |
| **Reported peak** (DXGI `MaxLuminance`) | Per display | "My display can handle Y nits" |

DesktopLUT always declares MaxCLL = 10000 nits. The display's **Windows tone map** setting decides the reported peak:
Bypass (and Auto while DesktopLUT's tone map runs over the full range: dynamic peak, or a static content peak of
10000 — a lower static content peak clips everything above it flat at the target) reports 10000 nits, so Windows and apps leave the highlights to
DesktopLUT instead of tone mapping a second time; Panel (and Auto otherwise: tone map off, suspended, the hook given
up, the overlay hidden for a VRR-whitelisted game, DesktopLUT quit) reports the panel's own peak. A sign-out or
restart keeps 10000 until DesktopLUT starts again (it runs from sign-in); so does a crash, and a display that is
disconnected when DesktopLUT quits keeps its 10000 variant until DesktopLUT sees it again. The carrier is the HDR MHC profile when one is installed: its `lumi` tag and MHC2
max luminance say 10000 in a variant whose curves are unchanged (`PERM_PEAK_MAX`) — every profile association replaces
any other reported peak, so a DisplayConfig override (the old MaxTML) lost to it within seconds. Without one, DesktopLUT
sends the DisplayConfig override with the display's EDID primaries, again after every transition that drops it, and
sends the EDID's own peak back when it no longer applies (`windows_tonemap.h`).

## LUT Interpolation

| Method | Samples | Description |
|--------|---------|-------------|
| **Tetrahedral** (default) | 4 | Divides cube into 6 tetrahedra, higher quality. The DWM hook always uses it |
| **Trilinear** | 8 | One hardware-filtered fetch of 8 texels. An overlay-mode option (`TetrahedralInterp=0`). Not the faster one where it was measured: on an RTX 5090 the trilinear pass takes about twice as long as the tetrahedral one (4K: 90 vs 46 µs SDR, 131 vs 82 µs HDR), because the cube is a 32-bit float texture and filtering it costs more than four unfiltered fetches; on WARP the two are equal |

**Supported sizes**: 2-128 (typical: 17, 33, 65). Larger sizes rejected to prevent excessive memory use.

**Minimum LUT sizes for JND < 1** (from Vandenberg paper):

| Mode | Trilinear | Tetrahedral |
|------|-----------|-------------|
| 10-bit SDR | 41³ | 31³ |
| 12-bit HDR | 72³ | 55³ |

Typical 65³ LUTs exceed these minimums. Tetrahedral achieves same quality as trilinear with ~25% smaller LUT.

## Calibration Workflow

**Recommended approach:** Primaries and grayscale do the heavy lifting, LUT handles residual errors.

**Pipeline order:**
```
Input → Grayscale → Primaries → 3D LUT → Output
```

**Steps:**
1. Enter your display's native primaries (from spec sheet or measurement)
2. Adjust grayscale sliders to get gamma tracking close
3. Profile the display WITH these corrections active
4. Generate LUT from profile - it only needs to fix remaining errors
5. Fine-tune primaries/grayscale if needed

**Why this works:**
- Primaries matrix handles gamut mapping (sRGB → display primaries)
- Grayscale handles gamma curve
- LUT only corrects what matrix/curves can't (3D color interactions, per-channel nonlinearities)
- Because the LUT corrections are small, minor tweaks to primaries/grayscale after the LUT is active won't drastically throw off calibration - the LUT is based on those corrections

**Why not LUT-first:**
- If you profile raw and create a LUT, then add primaries/grayscale, you're feeding corrected values into a LUT designed for uncorrected input
- This double-corrects or mis-corrects
- LUT changes become extreme, making post-LUT tweaks dangerous

## Grayscale Correction

- **SDR**: sqrt distribution matching 2.2 gamma signal levels
  - Slider N affects patch N in calibration software (ColourSpace, etc.)
  - Applied in signal space before primaries correction
  - Curve values interpolated in sqrt domain for perceptual smoothness
- **HDR**: Per-channel Rec.2020 corrections in PQ domain
  - Per-channel R/G/B interpolation with linear gains (applied before ICtCp)
  - Peak setting must match ColourSpace target peak for slider alignment
  - Content above peak keeps the top point's correction as a constant linear gain (no clip; same rule in the MHC bake and the overlay shader, 2026-10-07)
- **Linear interpolation** (both SDR and HDR):
  - Piecewise linear between control points
  - Avoids undulations that smoothstep can cause in gradients
  - Each slider affects only immediate neighbors (predictable)

## FALD Compensation (Experimental)

Per-pixel correction of a mini-LED (full-array local dimming) panel's *context-dependent* errors: the grey
next to a highlight that reads 6–20 % off because the panel's own backlight compensation mis-estimates the
light spread. The layer predicts the panel's real backlight and the panel's own estimate from the frame and
pre-distorts each pixel so it lands where it would in a flat field of its own level.

- **HDR, and SDR when Windows "Automatically manage color for apps" (ACM) is on** — the ACM
  desktop is composed in FP16 scRGB like HDR, a plain 8-bit SDR desktop never runs the layer. Runs on the
  overlay path and on the DWM hook path, the whole layer on both (see below). It is set up per display and
  mode (HDR / SDR (ACM)); a panel file belongs to the mode it was profiled in (an HDR fit is a PQ file,
  an SDR fit a gamma file) and is refused for the other mode. The correction is exact for the colour state the
  panel was profiled in; with a different MHC calibration active it is approximate.
- **Where to set it.** New interface: **PIPELINE** → the display → **HDR | SDR** → the **FALD** stage. A mode
  without a panel file shows the stage as **+ FALD** in the same place (every display alike, wherever the layer
  could run: not on the SDR side of a display in legacy SDR); selecting it opens **ADD FALD**, whose
  **PANEL FILE › BROWSE…** loads the first file. With a file the stage carries the header switch (on / off) and
  the rows PANEL FILE (BROWSE… / RELOAD / CLEAR — clear takes the file away and switches the layer off),
  PEDESTAL, GPU (a readout, see the rate cap below), LED LAG, STARFIELD, STAR TUNING, STAR TARGET and VIEW; all but
  PANEL FILE, GPU and the switch apply to HDR and SDR at once.
- **Needs a per-panel parameter file** (INI `HDR_FaldParamsPath` / `SDR_FaldParamsPath`), produced by
  the DLC calibrator's profiling pass (`python -m dlc.stages.fald_profile`, one colorimeter spot, ≈ 40 min,
  no camera: it needs the panel's zone count and diagonal from the spec sheet, and ends with a verify pass
  of the file on your unit — [DLC/docs/operator-guide.md](DLC/docs/operator-guide.md) §15). None is shipped: a file describes the unit it
  was profiled on; the code is panel-agnostic, the numbers are not. The layer refuses, logging once, when the
  file's zone lattice does not fit the monitor's resolution.
- **Any zone pitch, not only whole pixels** (2026-10-19, `docs/fald-fractional-pitch.md`). A 27" 2560×1440 panel
  with 48×24 zones has 53.33-px zones; the panel file then carries the lattice's pixel extent instead of a cell size.
  Builds older than this refuse such a file. Files with whole-pixel zones (80×45-px zones on a 3840×2160 panel, for
  example) are unchanged and render bit for bit as before. The black-frame boost table also accepts steps from 0.25 to 4 (was 0.5 to 2), so a
  panel that dims small highlights can be described.
- **Not a bloom remover.** Light leaking through a closed LCD (the blue pedestal under black beside a
  highlight), the peak loss of small highlights (on the panel it was developed on, a 160 px window reaches 47 % of
  full-field white) and content below the LED floor (~0.5 nit there) are panel physics a pixel shader cannot change.
- **Calibrate with the layer OFF.** Calibration mode (`calibration.enter`) clears it; a meter reading through
  it depends on the surround, not just the patch.
- **View** (the VIEW row; both modes, not saved): 0 CORRECTED, 1 GAIN MAP (white = no
  change, red = brighter, blue = darker, ±25 % full scale), 2 / 3 REAL BACKLIGHT / PANEL ESTIMATE (the predicted
  backlight: true / the panel's own estimate), 4 PASSTHROUGH (identity: the A/B baseline — the awake overlay itself
  differs from the sleeping overlay by 0.5–2 % at low levels, so compare against 4, not against OFF), 5 PEDESTAL ×100
  (the pedestal term applied), 6 PER-CHANNEL ×100 (what the per-channel pedestal changes against the white one),
  7 SETTLING (LED lag's panel clock: red = still rising, blue = still falling), 8 BOOST ZONES (white = a zone the black-frame boost
  counts as lit), 9 STARFIELD ZONES (blue = a peak pulled down). The new interface names the view on the
  FALD panel's title line, in amber, while one other than CORRECTED is on.
  **DesktopLUT's own windows keep the corrected picture** while a view is on (`shared/fald_exempt.h`): both paths draw
  the pixel pass a second time with the view off, scissored to DesktopLUT's visible top-level windows (the new
  interface, its file dialogs, the tray menu, the console log; not minimised, not cloaked), so the
  VIEW row stays readable. The host lists them in desktop pixels and follows their moves, sizes, minimising and
  cloaking with a window-event hook on its own process (installed only while a view is on); the overlay reads the list
  per frame, the hook gets up to three merged rects per monitor in monitor pixels in `DwmHookFaldTuning::exempt` (a
  monitor turned upside down also gets them mirrored; a back buffer whose width and height are the monitor's swapped
  gets both quarter turns). With the view off no rect is sent and no draw is added: the output is the same bytes. Ways
  back: **Esc** in DesktopLUT's window (unless an editor, a drop-down, a modal or a field being typed in takes it), the
  tray's **End FALD view** (shown only while a view is on), or VIEW › CORRECTED. A view is never saved: every start is
  on the corrected picture. The wheel over the VIEW field steps through the views in this order (the ends stop).
- **Starfield balancing** (experimental, default off): a field of scattered specks drives its zones unevenly (zone-
  shaped haze patches); the option pulls the star-like peaks toward the local mean of their neighbours' peaks. The
  STARFIELD / STAR TARGET rows set EVEN (how far a peak is pulled, 0–1), STRENGTH
  (the overall blend, 0–1), SPREAD (the target's standard deviations of ln peak above the local mean, 0–4), REACH
  (zones each side the mean looks at, 0–12) and KEEP (nits the target never falls below), both modes at once; INI per
  monitor and mode `…FaldStarfield`, `…FaldStarEven`, `…FaldStarStrength`, `…FaldStarTargetSigma`,
  `…FaldStarEvenReach`, `…FaldStarKeepNits`, the other `…FaldStar*` parameters INI / pipe only
  (`runtime.fald_starfield`).
  - *What counts as a star* (rules: `shared/fald_shader.h`, above `g_faldStarStatSource`). A zone's lit area is measured
    above its own background, the larger of its darkest pixel and 0.75 × (geometric mean − 4 × `ctxEps`, where `ctxEps` is
    the panel file's floor, 0.05 nits by default), so one dead pixel does
    not turn a lit sky into the star's area. From the zone's brightest pixel a probe follows the half-peak run along both
    axes, up to 2 × span px each way and across zone borders: a run of span to 2 × span px is a line (a window border, an
    underline) and fades out of the rule, and a highlight cut by a zone border gets its true size. The zone gate is
    continuous (`saturate(10 × sparse)`), so a highlight growing past the limits fades out instead of switching off.
    Because the probe leaves the zone, a partial run re-reads the zones within 2 × span px of every changed rect.
  - *STAR TUNING (AUTO | CUSTOM)* — INI `<HDR_|SDR_>FaldStarAuto` (1 = AUTO, 0 = CUSTOM). AUTO derives the five
    panel-dependent numbers (`AreaLo`, `AreaHi`, `Reach`, `EvenReach`, `KeepNits`) from the mode's panel file
    (`shared/fald_starfield.h` `FaldStarfieldResolve`: zone size, zone count, spread kernel, leakage, white); the
    PA32UCXR's files give the fixed numbers of earlier builds (40 / 160 px², 2, 8, 100 nits), as does AUTO without a
    usable file. The host resolves; the hook receives the numbers in effect. The stored numbers are never overwritten by
    AUTO. An INI without the key is AUTO when all five are the old defaults, else CUSTOM. The first switch to CUSTOM
    starts from the AUTO numbers when the stored five are still the old defaults; setting REACH or KEEP means CUSTOM.
    `span` = `floor(sqrt(AreaHi))`, 4–31 px, follows AreaHi in both (constant-buffer word 87, `starSpan`).
  - *Pipe.* `runtime.fald_starfield` takes `auto` (boolean) and returns it. `auto: true` together with `keep_nits`,
    `even_reach`, `area_lo`, `area_hi` or `reach` is an error; one of those without `auto` switches to CUSTOM;
    `auto: false` alone is the interface's switch to CUSTOM. `state.get → layers[…]`: `fald_star_*` are the stored
    numbers, `fald_star_auto` the switch, and `fald_star_effective` the numbers in effect (`keep_nits`, `even_reach`,
    `area_lo`, `area_hi`, `reach`, `span`) with `source` = `auto`, `custom` or `fallback` (AUTO without a usable panel file).
- INI per monitor and mode: `HDR_FaldEnabled`, `HDR_FaldParamsPath`, `SDR_FaldEnabled`, `SDR_FaldParamsPath`
  (+ `…FaldPerChannelPedestal`). Pipe, per `monitor:mode`: `layers.set {fald}`, `runtime.set_fald_params`,
  `runtime.fald_debug`, `runtime.fald_dump` (writes the model fields, the input and the output frame for a
  reference comparison). `windows.query_monitors` reports `color_space` `ACM_SDR` when ACM is on (read through
  DisplayConfig — the DXGI colour space cannot see ACM). Settings changes re-process the last frame, so they
  show on a static desktop.
- Cost: four small compute passes on the zone grid (48×48 zones × 2 sub-cells, for example) plus one full-screen
  pixel pass through an FP16 intermediate — not yet measured on low-end hardware.
- **Flank fade**: removed after 3.0 (2026-11-12). It faded the correction toward "layer off" on smooth steep flanks; it was too
  heavy for an always-on layer (several ms per 4K frame on a top GPU) and had no control since 3.0. An INI that still
  has `…FaldFlankFade` / `…FaldLowExt` / `[General] FaldFlankFadeForce` loads without them and the next save deletes
  them; `runtime.fald_flank_fade` and the `fald_flank_fade*` / `fald_low_ext` state fields are gone.
- **The change-driven path** (`shared/fald_change.h`, overlay and hook alike): a present whose dirty rects touch few
  zones (at most half of them) recomputes only those zones' statistics; the GPU itself decides, with a decide pass
  after each sweep and indirect dispatches, whether the convolution, the gain, a full round-1 sweep and the full pixel
  pass have to run (a moved drive, zone flag, starfield statistic or LED-lag map), and in hook mode the pixel pass draws
  only the rects DWM re-composed. Exact by construction (every field equals the full run's, bit for bit). It needs the
  pass that makes the frame to be the same function as at the previous present: a LUT or a static tone map is keyed by
  its settings; a DYNAMIC tone map's peak detector says on the GPU, every present, whether the smoothed peak moved — when
  it stands only the rects go through the tone map and the layer, when it moves the whole frame is redrawn and every zone
  recomputed (the presents while the peak settles after a content change: about 0.5 s after a brightening, up to ~3 s
  after a large darkening at 60 Hz). A live edit preview keys 0: the full path. The hook's log line carries `partial runs`.
- **The layer's GPU rate cap** (`shared/fald_core_governor.h`, overlay and hook alike): the GPU time of the layer's full
  run (the zone statistics, both convolutions, the gains, the pixel pass) is measured on every full
  run with timestamp queries read a few runs later. Budget = 15 % of the refresh interval. When the p90 over the last
  120 full runs (30 at least) is over the budget, or three full runs in a row each take longer than a whole refresh
  interval, the full run is **rate-capped**: it happens at most every p90 / 15 % of wall time (never less than a refresh
  interval, never more than a second), and the presents between keep the last run's fields and run only the pixel pass
  — the picture stays corrected, the dimming follows with that delay. Small changes still take the change-driven path
  on every present. Released when the capped full runs fit with 25 % headroom, on a mode change, or when the layer is
  switched off and on. `FaldCoreForce=1` in `[General]` (above) disables the cap. The FALD panel's `GPU` row shows
  the p90 / budget and `CAPPED` with the spacing (tooltip: why), an Events line records each change, and `state.get`
  reports `fald_core_governor` per monitor and mode (`state`: off / running / capped / forced / unknown; `p90_ms`,
  `budget_ms`, `refresh_ms`, `spacing_ms`, `content_ms`; `forced`). In hook mode the DLL reports it through the section
  `Global\DesktopLUT_DwmHook_FaldStatus` (`DwmHookFaldStatus::core`; the force key travels as faldFlags bit 11). The same report carries
  the convolution variant, `conv_so` / `conv_tune` (below), and `core_mode_applied` / `core_on` (which core rule the
  layer applies; diagnostic).
- **The convolution's auto-tune** (`shared/fald_conv_tune.h`, overlay and hook alike): the convolution pass exists in four
  byte-identical variants (1 / 2 / 4 / 8 sub-offsets per thread); which is fastest depends on the GPU and the lattice. The
  layer keeps every variant's tables resident and, while tuning, times ONE extra dispatch of the variant under test per
  full run (into scratch outputs; timestamp queries read a few runs later, no wait): after a warm-up and five timed
  dispatches per variant the fastest median wins — the switch is exact — and the result is cached per device + driver +
  lattice in `DesktopLUT_fald_conv_tune.txt` next to the INI (the hook: `%ProgramData%\DesktopLUT\hook\DesktopLUT_fald_conv_tune.txt`),
  so later starts begin on it. Without timestamp queries the measured policy stands (2 sub-offsets from 2048 zones, else
  1). The decision is logged (`conv auto-tune: S=1 .. us, S=2 .. us, S=4 .. us, S=8 .. us -> S=k`); `state.get
  fald_core_governor` reports `conv_so` (in use) and `conv_tune` (`policy` / `cached` / `tuning` / `tuned`).
- **The always-on core's rule** (`shared/fald_core2.h`; the default is set in `shared/fald_core_mode.h`): next to a
  bright object the layer brightens the near field to fill the dip the panel leaves there. Where that brightening would
  hit the LCD ceiling it cannot be delivered, and an unlimited fill then leaves a dark band beside the object. The
  default rule keeps the fill and puts a brightening CAP on the fine grid away from pixels whose brightening would hit
  the ceiling (an exact whole-lattice min-plus of the knee headroom, slope 0.10 ln per 100 px, per round), and shrinks
  the near-field brightening at dark zone levels (below 2 nit; the whole shrink law applies below 0.5 nit). It has no temporal
  state, so the change-driven path reuses its fields. Measured on one mini-LED monitor (2026-10-23): the fill stays
  within 1.77 % RMS of its target at neutral levels on a colorimeter, and a blind viewing test of 12 clips showed no
  dark band beside bright objects. A lattice of more than 2048 fine nodes per axis (none known) runs without the cap.
  No GUI control and no setting: it is the only rule that ships (the earlier rules, kept as A/B test modes through
  `…FaldCoreModeTest` and `runtime.fald_core_mode`, were removed after 3.0 (2026-11-12); an INI that still names one runs this rule).

### In the DWM hook

The hook runs the **whole layer** the overlay path runs: the core (statistic → black-frame boost → convolution →
gain, twice, then the pixel pass), starfield balancing, LED lag (the panel clock and the settle
hold — DWM presents nothing on a static desktop, so the host keeps it composing while the LED state settles). Both
paths run the same HLSL (`shared/fald_shader.h`), the same panel-file reader (`shared/fald_panel.h`)
and the same LED-lag bookkeeping (`shared/fald_temporal.cpp`) — there is no second implementation of the correction,
and for the same input frame the hook's output must equal the overlay's (the field dump below checks it).

- **The panel file is staged at injection, then delivered live.** The host copies it beside the `.cube` files
  (`%ProgramData%\DesktopLUT\luts\fald\<left>_<top>[_hdr].bin`) and the DLL reads it during `DllMain`; the
  staging directory is deleted right afterwards. A CHANGE of the panel file while the hook is resident (another
  path, the same path re-set — a reload — or re-exported in place) does not re-inject (that blinked the layer off
  for ~1 s per switch, which made an A/B of two panel files unjudgeable): the host reads and validates the file
  with the DLL's parser (transfer vs mode; lattice and zone sweep vs the display), writes it unchanged into a new
  named section `Global\DesktopLUT_DwmHook_FaldPanel_<hostPid>_<gen>` behind a `DwmHookFaldPanelBlob` header, and
  publishes the generation in the tuning tail (`DwmHookFaldTuning::panelGen[SDR, HDR]`). On the next present of
  that display the DLL takes it (header checks, the same parser straight from the view, SEH-guarded, under the
  panel table's lock — tried only, never waited for in a present; ~20 µs warm / ~150 µs cold for a 576 KB file)
  and the layer swaps its panel part before any pass of a present (a present that is still using the entry - a 25H2 twin context on another thread - defers the swap, a build or a release of it; nothing waits, and a deferred swap asks for a later present a few times): new tables, flat response and LED-lag state;
  the clean source stays primed, so there is no gap. A file whose panel part cannot be built goes back to the
  last one built (the layer stays on it). The DLL's verdict (ingested / applied / refused / build failed) is
  written back into the section; the host follows it — `state.get → hook.fald_panels` separates what the hook
  HOLDS (`held_path`, `held_gen`) from what was SENT (`sent_path`, `sent_gen`, `status`), and
  `runtime.set_fald_params` returns `hook_delivery` (`live` / `reinject` / `none`) and `hook_gen`, so a client
  can wait for `status: applied` on its own generation. A delivery refused, not buildable, or unanswered within
  three hook-watchdog ticks while the display is on (each such tick asks DWM for one composition; an answered, held-but-idle file never does) falls back to the old path — a re-injection with the current
  file staged — once per failed file stamp (a file that fails again after that re-injection is reported, not
  re-injected again). A resident DLL without the feature (no `Global\DesktopLUT_DwmHook_FaldPanelLive` event), or
  a file the host refuses, re-injects as before, and every re-injection starts the generations over. In-place
  re-exports are found on the hook watchdog's 5 s tick by a worker thread (stat + read off the GUI thread and
  outside the hook lock, so a panel file on an unreachable share stalls nothing): a touched file with the same
  bytes is not re-delivered, a file being written is retried, a refused one is re-read only when it changes and
  reported once if it stays. Two dwm.exe processes (a second session) read the same sections and share one
  verdict word per section (status reporting only). The live switches (enable, view, per-channel pedestal,
  starfield) travel in `DwmHookSharedConfig::faldFlags`, and the starfield (AUTO already resolved by the host) and LED-lag parameters in its
  tuning tail (`DwmHookFaldTuning`), over the seqlock, so changing them does not re-inject either — a re-injection
  re-rolls twin-panel routing.
- **Dirty rects say what changed, never how far the correction reaches.** One zone's content changes the correction
  of pixels far outside any changed rectangle, so a rect never limits the correction by itself. The hook copies only
  the rects DWM re-composed into the layer's clean copy of the frame (`FaldUpdateClean`; until every pixel has been
  refreshed once the layer does not run and asks the host for one full recompose). A full run then recomputes every
  zone and draws the whole frame. The change-driven path (above) re-sweeps only the zones the rects touch; when the
  GPU finds that something moved it redraws the whole frame, otherwise it draws only the rects (the back buffer holds
  the previous output everywhere else). A run held by the rate cap (below) draws only this present's rects with the
  standing fields, and the next run that is not held re-sweeps the zones those rects touched (more than 64 held rects
  make that run a full one). The overlay feeds Desktop Duplication's dirty and move rects into the same zone decision
  (`CollectFaldChangeRects`, `src/render.cpp`; no metadata = a full run), but always draws the whole frame.
- **It refuses a coin-toss routing.** A context whose monitor position came from first-present order among
  indistinguishable twins (`CTXPOS_ORDER`), or from a provisional replacement guess, does not get the layer:
  a fit applied to the wrong panel pre-distorts for the other panel's LEDs. The `.cube` path still tolerates
  that risk; the correction does not.
- **Cost is logged, not assumed.** Each monitor logs the CPU time its passes spend in the present path every
  ~600 frames (`%ProgramData%\DesktopLUT\hook\DesktopLUT_dwmhook.log`). Overrunning DWM's budget stutters the whole desktop, so
  this is the number to watch first.
- **Field dump for the bit-for-bit check.** Write a directory path into
  `%ProgramData%\DesktopLUT\hook\DesktopLUT_hook_fald_dump.txt` (administrators only); the next frame writes the same files as the overlay's
  `runtime.fald_dump` (drive, B_true, B_est, the flat response, the gain, the input and output frames) and the
  trigger is consumed. One frame only, probed every ~300 presents: per-frame readback in the present path is
  the stall recorded in `HANDOFF_HAGS_FLIPQUEUE_2026-09-06.md`.

## Analysis Overlay (Win+Shift+X)

- Luminance: Peak Y (what the tonemapper compares), Min, Min>0, Average nits, APL, %HDR
- Peak RGB: the max(R,G,B) peak of the BT.2020 signal — the CTA-861.3 / HDR10 metadata basis; a saturated highlight reads higher than Peak Y (a 1000-nit BT.709 red: Y 213, Peak RGB 627)
- Gamut: Rec.709, P3-D65 only, Rec.2020 only, out-of-gamut
- HDR histogram: 5 buckets (0-203, 203-1k, 1k-2k, 2k-4k, 4000+ nits)
- Session MaxCLL/MaxFALL as CTA-861.3 defines them: the max over frames of the max(R,G,B) peak / of the frame-average max(R,G,B)
- Frame timing (optional, `ShowFrameTiming=1` in INI): FPS, frame times, jitter, sync method, pacer metrics (composition offset EMA, spin-wait duration, pacer jitter)

**Frame timing note**: These metrics measure Desktop Duplication frame delivery timing, not actual display presentation. Values fluctuate based on desktop activity and are useful for debugging the render loop, not for assessing VRR behavior or presentation quality.

Implementation: the analysis statistics sample 3600 pixels (80x45 grid) of every acquired desktop frame; the readout is read back every 500 ms (time-driven, non-blocking), so a static screen such as a test patch is measured too. (The tonemapper's dynamic peak detector is dense — see HDR Color Pipeline; the overlay's *Peak* statistic here is still the sparse grid and can read lower than the detector on small highlights.)

## Performance

### Design Philosophy
Runs 24/7, must be invisible. All operations follow:
- Offload non-GPU work from render thread via PostMessage
- Throttle periodic work (device health check every 60 frames)
- Async GPU readback with double-buffered staging
- Atomic flags for fast-path mutex skip

### Latency Profile
| Stage | Latency |
|-------|---------|
| Frame sync (CompClock/DwmFlush + predictive wait) | 0-16ms |
| AcquireNextFrame | <1ms |
| GPU shader | 0.02-0.17 ms (measured, RTX 5090, by resolution and configuration: see below) |
| Present (tearing enabled) | Immediate |
| **Processing overhead** | **~1-2ms** |

**DWM Hook Mode**: Zero capture latency for 3D LUT and tonemapping (applied inside DWM). Analysis runs in lightweight mode (DD capture + compute shader only, no overlay).

**Frame pacer jitter**: ~0.01-0.05ms with predictive strategies (vs ~0.5-2ms with legacy DwmFlush). MMCSS "Pro Audio" thread priority ensures consistent scheduling. Spin-wait adds <2ms CPU per frame (<12% of 60Hz budget).

Full pipeline adds ~1 frame visual latency (inherent to capture-and-reprocess). This is display latency only - input is unaffected since games/apps render directly to the display; the overlay just shows a color-corrected copy.

### Memory Bandwidth
At 4K 60Hz HDR: ~8 GB/s (capture read + swapchain write dominate)

### Measured pass cost (RTX 5090, 2026-11-12)

GPU time of the passes themselves, from GPU timestamps around them, offscreen in the test suite's opt-in harness (`tests/test_perf.cpp`, `DLUT_PERF_GPU`; the DWM hook's real `RenderLUT` over a stand-in back buffer, 65³ cube, median of 40). Not included: DWM's own composition, Desktop Duplication capture, the overlay's presentation. Run to run these move by about ±8 %.

DWM hook, µs per present. The hook processes only what DWM re-composed, so the cost follows the dirty area:

| 4K (3840x2160) | whole frame | video in a window (44 %) | a caret and the clock |
|---|---|---|---|
| SDR 8-bit, 3D LUT | 74 | 36 | 9 |
| SDR under ACM, 3D LUT | 91 | 42 | 8 |
| HDR, 3D LUT | 118 | 51 | 8 |
| HDR, 3D LUT + static tone map (any curve) | 147-157 | 61-67 | 9-10 |
| HDR, 3D LUT + dynamic tone map | 165 | 189 | 34 |
| HDR, FALD alone | 501 | 489 | 431 |
| HDR, 3D LUT + dynamic tone map + FALD | 584 | 652 | 470 |

| whole frame | 1080p | 1440p | 4K |
|---|---|---|---|
| SDR 8-bit, 3D LUT | 26 | 36 | 74 |
| HDR, 3D LUT | 31 | 50 | 118 |
| HDR, 3D LUT + static tone map | 37-40 | 62-67 | 147-157 |
| HDR, 3D LUT + dynamic tone map | 48 | 74 | 165 |

- A whole 4K frame with 3D LUT and dynamic tone map is 4 % of a 240 Hz frame, 2.4 % at 144 Hz, 1 % at 60 Hz; with FALD 14 %, 8 %, 3.5 %.
- With a dynamic tone map, a present whose smoothed peak moved redraws the whole frame (the tone map of every pixel changed), which is why a windowed video costs as much as a full frame there; presents whose peak stands cost the dirty area only.
- FALD needs the whole frame on every present, so its cost barely depends on the dirty area.

Overlay pass (one fullscreen draw per changed desktop frame), µs:

| | 1080p | 1440p | 4K |
|---|---|---|---|
| SDR, 3D LUT (tetrahedral) | 18 | 25 | 47 |
| SDR, 3D LUT (trilinear) | 27 | 44 | 94 |
| HDR, 3D LUT (tetrahedral) | 23 | 37 | 89 |
| HDR, 3D LUT + dynamic tone map | 42 | 66 | 146 |
| HDR, desktop gamma + primaries + grayscale + dynamic tone map + 3D LUT | 48 | 79 | 174 |

One RTX 5090 says nothing certain about a weak GPU. On this card the passes are bound by memory traffic (the full-frame copy the hook needs is a third of its HDR pass) and insensitive to shader arithmetic; on the software rasteriser (WARP) it is the reverse. Where an integrated GPU falls between the two has not been measured.

### Idle cost, CPU side (2026-11-12)

What `DesktopLUT.exe` and the hook DLL do on timers while nothing on screen changes: thread wake-ups and CPU time per minute. Ryzen 7950X3D, two displays, about 370 running processes; medians from the test suite's opt-in measurement (`tests/test_host_idle.cpp`, `DLUT_IDLE_BENCH=1`). The per-frame work of the overlay's render loop and of the hook's pass is not in here (see above).

| State (window closed, whitelists empty) | wake-ups / min | CPU ms / min |
|---|---|---|
| Nothing configured | 34 | 4 |
| MHC profiles only | 34 | 10, plus 14 per installed profile that is checked |
| DWM hook, 3D LUT / tone map | 106, none inside `dwm.exe` | 8 |
| Overlay, 3D LUT (plus its render loop) | 214 | 7 |
| DWM hook with FALD on | 148 | 20 |

- Every state: the 15 s MHC verify tick (display queries, about 1 ms; with profiles, Windows' "which profile is the default" query costs 3.6 ms per profile and mode), a 2 s hang check of the overlay thread, and with an MHC profile the 5-minute Calibration Loader kick (a hidden `schtasks.exe`, about 50 ms).
- Running modes add the whitelist thread (awake once a second to see whether a whitelist became live; an adapter check every 5 s) and, in hook mode, the 5 s watchdog (one named-event lookup).
- The DLL keeps no timer inside `dwm.exe`: its one thread sleeps until DesktopLUT ends or the hook reports that it cannot render.
- A whitelist with entries whose feature is on adds, per minute, 120 reads of the process-id list (16 ms together) and a full process read (7.6 ms) whenever a process started or ended anywhere, or after 5 s without one: about 110 ms on a quiet desktop. While a whitelisted program runs nothing is read. Up to 3.0.0 every running mode read the full list twice a second, whitelists or not (915 ms and 1200 wake-ups per minute), and the DLL read it inside `dwm.exe` every 5 s.

### GPU Benchmark (RTX 5090, 4K 60Hz)

Whole-system figures from `nvidia-smi` with the overlay running (measured in overlay mode, before the pass timings above existed).

**Test configuration**: 3D LUT + Tetrahedral interpolation + Display Primaries + 20pt Grayscale + Tonemapping (HDR only)

| Mode | GPU % | VRAM Delta | Power | GPU Clock | Memory Clock |
|------|-------|------------|-------|-----------|--------------|
| **HDR** | 7-8% | +280 MiB | 56-58W | 700-900 MHz | 7001 MHz |
| **SDR** | 19-22% | +120 MiB | 59-62W | 1470-1700 MHz | 810 MHz |

**Key insight**: Power consumption is nearly identical (~58W) despite different utilization numbers.

**Workload characteristics**:
- **HDR**: Memory-bandwidth bound. Large FP16 textures (64 bits/pixel) saturate memory. GPU cores wait on memory → low utilization reported, memory clocks maxed.
- **SDR**: Compute-bound. Smaller B8G8R8A8 textures (32 bits/pixel). Memory bandwidth not needed → stays at idle clocks. GPU cores always busy → high utilization reported.

The nvidia-smi "utilization" metric measures how often the GPU is *active*, not total work. Both modes do similar work (same power draw), just distributed differently between compute and memory subsystems.

**Estimated usage by GPU tier** (4K 60Hz, full pipeline). Only the flagship row was measured; the other rows are estimates scaled from it, and no DesktopLUT measurement exists on those GPUs or on any integrated GPU:

| GPU Tier | Example | HDR | SDR |
|----------|---------|-----|-----|
| Flagship | RTX 5090/4090 | 7-8% | 19-22% |
| High-end | RTX 4070 | 15-20% | 30-40% |
| Mid-range | RTX 4060/3060 | 25-35% | 45-55% |
| Entry | GTX 1660 Super | 35-50% | 55-70% |
| Low-end | GTX 1650/1050 Ti | 50-70% | 70-90% |

Lower resolutions scale down significantly (1080p = ~4x less work). SDR scales better on lower-tier GPUs due to reduced memory bandwidth requirements.

### Gaming Impact (Borderless Windowed)

The utilization numbers above can look alarming on mid/low-tier GPUs, but actual gaming impact is expected to be much smaller. The table is an estimate; none of its rows was measured:

| GPU | Idle Utilization | Gaming FPS Loss | Why |
|-----|------------------|-----------------|-----|
| RTX 4070 | 15-20% | 2-4 fps (3-7%) | Workloads overlap, shader is trivial vs game |
| RTX 3060 | 25-35% | 4-6 fps (7-10%) | Desktop Duplication has own timing |
| GTX 1660 | 35-50% | 5-8 fps (8-13%) | DesktopLUT doesn't run locked to game |
| GTX 1650 | 50-70% | 6-10 fps (10-15%) | Memory bandwidth is the real bottleneck |

**Why impact is lower than utilization suggests**:
- Desktop Duplication runs independently of game framerate
- GPU overlaps DesktopLUT work between game frames
- DesktopLUT shader (~0.1ms) is trivial vs game rendering (~16ms)
- Utilization % measures "time active", not "work stealing from game"

**Fullscreen Exclusive**: Zero impact (but no color correction). Desktop Duplication can't capture games that bypass DWM.

**DWM Hook Mode**: When using DWM hook for 3D LUT + tonemapping (no overlay), impact is lower — no Desktop Duplication capture overhead. Analysis also runs overlay-free (lightweight DD capture + compute shader only).

**If concerned**: Run game benchmarks with/without DesktopLUT enabled to measure actual impact on your specific hardware.

## Limitations

1. **Protected content**: DRM shows black (Windows security)
2. **Animated system UI**: Start menu, notifications not captured
3. **Secure desktop**: UAC/lock screen temporarily disables overlay (auto-recovers)
4. **Memory bandwidth**: ~8 GB/s at 4K 60Hz HDR
5. **DWM Hook**: Experimental — may break on Windows updates that change DWM internals

## VRR (Variable Refresh Rate) Compatibility

| GPU Vendor | VRR Status | Notes |
|------------|-----------|-------|
| NVIDIA G-Sync | **Incompatible** (overlay mode) | Driver disables VRR with any overlay window |
| AMD FreeSync | Compatible | Works normally |
| Intel VRR | Compatible | Works normally |

This is a fundamental NVIDIA driver limitation affecting all external overlay applications (ShaderGlass, Lossless Scaling, Discord overlay, Xbox Game Bar, etc.). No workaround exists.

**DWM Hook Mode**: The hook has no overlay window, so the overlay's G-Sync problem does not arise. But while the hook is injected (a display has a 3D LUT, tone mapping or FALD), it keeps every window composed so its shader sees all content: on 25H2 it sets DWM's `DisableIndependentFlip` and `OverlayTestMode=5` (no multiplane overlays) and patches `OverlaysEnabled`, which applies to every window on every display; on older builds it also hooks DWM's DirectFlip / independent-flip candidate checks. Fullscreen and borderless games are therefore composed by DWM (PresentMon: "Composed: Flip") instead of independent flip, and VRR may be lost for them. Analysis-only mode (no LUT, tone mapping or FALD) injects nothing and blocks nothing. Passthrough Mode does not apply to the hook. The way out today is to switch **DWM HOOK** off and use overlay mode with Passthrough Mode for those games.

**For NVIDIA users**:
1. Enable Windows "Variable refresh rate" setting (Settings > Display > Graphics > Variable refresh rate: On)
2. Overlay mode: use Passthrough Mode (Settings → **PASSTHROUGH**) to hide the overlay while specific games run — this restores full VRR for them
3. DWM Hook Mode: Passthrough Mode has no effect; switch **DWM HOOK** off to give a game independent flip back

See [GitHub Issue #1](https://github.com/sup3rflyer/DesktopLUT/issues/1) for technical details.

### Passthrough Mode

Overlay mode: automatically hides all overlays when specified applications are running. It does not unload or bypass the DWM hook. Useful for:
- Games that need G-Sync/VRR (NVIDIA)
- Applications where color correction should be disabled
- Any app where you want the output without the overlay's layers (the MHC profiles stay at scanout)

**Setup**: **SETTINGS** → **PASSTHROUGH** on → **WHITELIST** → Enter comma-separated exe names (e.g., `game.exe, launcher.exe`). Matching is case-insensitive, `.exe` extension optional.

**Behavior**: While the switch is on and the list has entries, running processes are checked every 500 ms: the list of process ids (about 0.1 ms), and the full list with names (4-11 ms with ~370 processes) only when a process started or ended somewhere, or 5 s after the last full read. When a whitelisted app is detected, all monitor overlays are hidden; DesktopLUT then holds a handle on that process and reads no process list at all until it exits (seen at once), at which point overlays are restored. With the switch off or the list empty nothing is read. The desktop gamma whitelist (`GammaWhitelist`) works the same way, armed while it has entries, desktop gamma is on and a display is in HDR.

## Why This Exists

Started as an alternative to DWM_LUT, which stopped working with NVIDIA RTX 50-series drivers and Windows 11 25H2. DesktopLUT now carries its own DWM hook (descended from dwm_lut via [dwm_lut_fixed](https://github.com/zkippp/dwm_lut_fixed), which made DWM hooking work again on 25H2; that repository is archived) and keeps the overlay as the fall-back. Its hook runs on an RTX 5090 with Windows 11 25H2.

| Method | Pros | Cons |
|--------|------|------|
| Monitor hardware LUT | Zero latency, HDR | Limited RGB support, vendor lock-in |
| ICC profiles | OS-integrated | 1D gamma + 3x3 only |
| DWM_LUT (original) | Full 3D LUT | No 25H2 support (forks added it) |
| **DesktopLUT** | Full 3D LUT, DWM hook + overlay, no input lag | ~1 frame visual latency (overlay mode); the hook needs repair after some Windows updates |

## Developer Tools

Tools in `tools/` for diagnostics and development:

| Tool | Usage |
|------|-------|
| `analyze_framepacer.py` | `python tools/analyze_framepacer.py framepacer.csv` — plots offset EMA, cadence lock state, outliers, and jitter. Enable logging with `FramePacerLog=1` in INI. |
| `parse_icc.py` | `python tools/parse_icc.py <file.icm> [file2.icm ...]` — prints ICC tag table, primaries (CIE xy), TRC curves, and transfer functions. Useful for debugging ICC import issues. |
| `generate_blue_noise.py` | Regenerates the blue noise texture used for HDR ICtCp dithering (CC0 license). |

## References

- [DXGI Desktop Duplication](https://docs.microsoft.com/en-us/windows/win32/direct3ddxgi/desktop-dup-api)
- [DirectComposition](https://docs.microsoft.com/en-us/windows/win32/directcomp/directcomposition-portal)
- [ShaderGlass](https://github.com/mausimus/ShaderGlass) - Similar overlay approach
- [set_maxtml](https://github.com/ledoge/set_maxtml) - MaxTML implementation reference
- [dwm_lut_fixed](https://github.com/zkippp/dwm_lut_fixed) - DWM hook injection approach, made DWM hooking possible again
- [Free Blue Noise Textures](https://github.com/Calinou/free-blue-noise-textures) - Christoph Peters (CC0)
- [.cube LUT format](https://resolve.cafe/developers/luts/)
- [Lilium HDR shaders](https://github.com/EndlesslyFlowering/ReShade_HDR_shaders)
- Dolby ICtCp Whitepaper v7.1
- Vandenberg 3D-LUT Paper (SMPTE 2020)
