# DLC Changelog

DLC (DesktopLUT Calibrator) — an LLM-steered display-calibration harness for
DesktopLUT (MHC ICC + 3D LUT). Notable changes, newest first.

## v3.2.0 — shipped with DesktopLUT v3.2.0

### Added
- **Built-in 3-page visual PDF calibration report generator**: summarizes calibration targets, grayscale/color
  verification, and panel measurements into a self-contained report.
- **Emissive / OLED panel-class pipeline & multi-panel profiling**: panel-class schema, native emissive
  measurement policy (dark-floor neutral axis, measured jump dwell, run timing report), sustained HDR peak
  recording during `characterize`, and `windows.query_monitors` refresh-rate / EDID / DXGI luminance reporting.
- **Per-display CCSS probe-match from native patches**: builds native spectrometer + colorimeter `.ti3`
  corrections via `ccxxmake -f` and stages them in the run directory until the build decision completes.
- **`build_preview` live evidence & rescoring**: dashboard rescoring on header updates and live `build_preview`
  charts/readouts rendered directly in DesktopLUT's DLC tab.
- **FALD starfield & FLD5 `ctxpow` profiling**: GPU emulator & starfield verification aligned with DesktopLUT's
  fused star graph and `ctxpow` zone-statistic pipeline.

### Fixed
- **Thermal preheat & settle**: warm panels are no longer soaked into a saw-tooth, cold panels soak properly
  when the cold channel is the peak, and mid-stage re-warm stays able to heat.
- **Native measurement & rollback hardening**: `build-correction` cleanly returns the display, `calibration.exit`
  rejects unknown parameters before mutating state, `ccxxmake` settle survives pauses, and IPC contract /
  subprocess timeout / rollback guards were hardened across the pipeline.

## v3.1.0 — shipped with DesktopLUT v3.1.0

### Added
- **`--flow repair-base`** (2026-11-14): removes a tint the installed SDR base 1D LUT puts on a few greys,
  without changing their light and without touching the rest of the curve. It checks that the installed base is
  the one from `--source-run`, measures every grey of `--repair-span LO:HI` (required; the curve itself proposes
  where it is tinted, and a range whose edge cuts the tint is refused), corrects the tint the curve itself shows
  once the measurement confirms it, installs the corrected curve, measures greys it did not use, and asks
  whether to keep it. Every ending that does not keep it puts the previous curve back (also `--abort`); a kept
  repair is recorded so later runs know the installed base.
  - Sized and judged by its own prediction (2026-11-14, after the first hardware run): the measurement now
    sizes the correction and predicts the result at every measured grey, and the run stops before installing
    when that prediction is not flat. After installing, each grey is judged against what was predicted for it.
  - The run judges a repair by what a viewer can see: it shows the worst tint before and after as a visibility
    figure (1 = just visible at that grey's light) and recommends keeping it when it is flat, or better with
    what remains below visibility. Light is checked where the curve did not change and limited where it did
    to the display's own steps; a change far below visibility is reported, not a reason to revert.

### Fixed
- **The base 1D LUT no longer under-drives greys between the measured ones** (2026-11-14). Between two raw
  greys the build interpolated in linear light, which on any gamma-like panel lands a little dark mid-gap (up to
  ~1 % on the default ramp, several % on sparse ones). Above 1 % of white it now interpolates in the transfer
  domain (SDR gamma, HDR PQ), which the raw ramps of all 29 past runs fit better; the shadows are built as before.
- **REFRESH TRIM verify judges light by what a viewer can see** (2026-11-14): outside the 0.3 % light gate (unchanged)
  a grey's change between refresh rates, light and colour together, fails only at one just noticeable difference
  (BT.2124 dE_ITP 1) or more; below it the verify passes it as `pass_below_visibility` and names it with its number.
  The verify now reports the panel's thermal state against the recorded response (`as the record`, `cooler`,
  `hotter`, `unknown`; a cooler panel leaves a small positive leftover on some displays), a one-line summary per
  rate, and the drift inside the run. Recorded responses store their reference greys' chromaticity for this (older
  records still load). New optional `preheat: closed_loop` takes the panel to its operating load before a record or
  a verify, so both can be taken in the same thermal state.
- **`grayscale-wb` verify after review** (2026-11-14): colour is judged again in the fit's own metric against the
  run's `--target`, with the level's noise taken from the full colour difference of nearby re-read pairs; dE_ITP at
  the grey's light is reported beside it and sets the class (`regressed` >= 1 JND, revert; `regressed_below_visibility`
  under it, apply with the greys named). A smoothed node's light may differ from its prediction by at most one of the
  display's measured light steps in the drive's direction. One bracket alone widens the drift threshold; no bracket
  means "drift unknown" and never an apply recommendation. Refresh verify: a below-floor shift is
  `pass_below_visibility` (named in the digest, with the floor in the rule text), and unsettled reads make it
  undecided first.
- **`grayscale-wb` judgement after the first hardware acceptance** (2026-11-14 11:46 run):
  - the size seam measures the curve that will be COMMITTED (after the light-trend and node-outlier decisions),
    not the solver's per-node values;
  - drift rests on two brackets by design (8 held-out greys re-read at the end of the session and again at the end
    of the verify; +8 presentations); with too few pairs the verify says "drift unknown";
  - colour between the nodes is judged in BT.2124 dE_ITP at the grey's own light (1 = one JND at every level) with
    the noise of re-presenting greys at that level, so a 0.3-nit grey is no longer weighed like a 100-nit one;
  - a smoothed node's colour is checked against its prediction; its light only where the run's own greys show the
    light is smooth in the code there (else reported as an observation);
  - the per-node "read noise" (the scatter of one presentation's reads, ~0.001 %) is reported under that name and
    decides nothing; a light move pauses when it exceeds the between-presentation scatter.
- **refresh-response verify: a practical chromaticity floor** (2026-11-14): a shift the very repeatable reference
  legs prove real but below one JND (BT.2124 dE_ITP 1) is a practical pass, named in the rate's notes with both
  numbers.
- **`grayscale-wb` is judged between its nodes, not only on them** (2026-11-14). The touch-up is fitted at the
  curve's 32 nodes and its verify re-read the same 32 codes, but DesktopLUT bakes a CURVE: a node's correction
  reaches every grey out to its neighbours. On the PA32UCXR a feature ~9 codes wide at node 12 (code 153) got a
  correction opposite to its neighbours, the curve spread it over codes ~130-179 (148: +0.5 % -> -7.6 % light),
  and three runs still verified "within quality, apply". Now:
  - 24 held-out greys (SDR 10-bit) sit at the curve's slot mid-positions THROUGH THE INSTALLED BASE 1D LUT (the
    curve runs on the base's output, mhc_icc.cpp `ComposeMhcScanout`); the plan warns when the base is unknown and
    that the SDR GAMMA 2.4 switch is not reported. Each is read in the BEFORE state inside the touch-up session
    (two reads at least, interleaved with the nodes), 8 of them again at the end of the session (the drift
    bracket), and once by the verify on the bake; the fit never sees them.
  - The verify judges LIGHT and COLOUR separately at each held-out grey against its own before-read and this
    run's repeatability (repeat reads, the bracket, unmoved node pairs - never predicted ones), beyond the
    touch-up's own tolerance (1 % light, 0.6 dE colour); light counts only where the committed curve commanded
    it. `revert` is recommended when any grey reads worse.
  - LIGHT is committed only as light the nodes on both sides share (the panel's full-field light is a sawtooth
    in the code, teeth of 2-4 % every 4-12 codes, its chromaticity flat): the smallest ask of the five nodes
    around a node when all five ask the same sign, else none - never extrapolated, zero at the edges, never more
    than a supporting node asks, independent of the assumed noise. Seam `grayscale-wb:light-trend` when a move
    exceeds what the reads resolve.
  - Seam `grayscale-wb:node-outlier` (smooth / hold / accept / abort, recommendation smooth) raises one node or
    an adjacent pair whose balance departs from the lines both sides draw (a knee is not a feature). `smooth`
    makes the committed white balance a smooth trend through them; their codes are then judged against their
    PREDICTED outcome and the digest says the display's own defect there is left for the base LUT.
  - Cost: about 56 more grey presentations, ~+11 min on a ~16 min run on the one display measured so far;
    `--preview-patches` and the plan seam say so.
- **A `grayscale-wb` run that does not finish puts the previous grayscale curve back** (2026-11-12). The
  touch-up is baked into the installed profile before its verify measurement, so a run that ended during the
  verify — a cancel, a pause that timed out, a dead meter, a stall, a stage error, a crash, or `--abort` at the
  `verify:accept` pause — left the unverified touch-up on the display: the rollback only cancelled a live
  preview that no longer existed. Every ending that does not apply the touch-up now restores the curve the
  display had before it (the user's own fine-tune, or the identity curve) and re-bakes the profile, through one
  function shared with `revert`.
  - `rolled_back` / `reverted` only when reading the curve back shows it. Otherwise the status says so
    (`rollback_failed`, `rollback_unconfirmed`, `revert_unavailable`, `revert_unconfirmed`, `restore_unknown`),
    the payload carries `display_may_carry_touchup: true`, and the hint names the `--abort` that finishes it once
    DesktopLUT is back. Restoring twice is harmless.
  - A rollback before the commit cancels the preview as before, and now also switches the curve back on when
    the cancel left it off (DesktopLUT's own pre-touch-up copy was taken after the run had switched the
    grayscale layer off).
  - `--abort` restores the run's own monitor and mode from the run record (an HDR run aborted without
    `--mode HDR`), and never takes back a touch-up that was applied.
  - The bake record is marked rolled back, and a rolled-back run refuses to resume instead of verifying the old
    curve as if it were the touch-up.

### Added
- **`--driver {cli,claude,desktoplut}`** (2026-11-12): who launched an invocation (default `cli`). Recorded in
  the manifest's launch record and written to `runs/active.json` as `driver`, which DesktopLUT's DLC tab reads.

## v3.0.0 — shipped with DesktopLUT v3.0.0 (v2 scripted-core redesign)

Pivoted from an LLM-orchestrated autopilot to a **scripted core + thin LLM at the
seams**: a deterministic state machine owns the mechanics (display mapping, patch
sets, measurement loops, integrity gates, LUT generation); the LLM only routes the
request, adjudicates ambiguous results on digests, and writes the report.

### Added
- **The practical view in the live charts** (2026-10-15). `charts.json` now says what a person acts on:
  - Per patch: the luminance error in % with its one-JND width, the tint direction (warm/cool, magenta/green),
    the content weight (from the content-sampled verify set the run names in its header) and a zone (core,
    limits, clamped, peak, anchor).
  - `practical`: error by luminance band, weighted by where content lives (content weights, else the film
    survey's shares), split into lightness / saturation / hue; error per hue sector; the misses that matter
    (content × ΔE, described in words) with panel limits and anchors apart; the peak reached, the brightest
    neutral grey, the black floor and the white.
  - `stages_practical`: each measured stage's band means (a build's before / after).
- **Live state for DesktopLUT's DLC tab; supervisor notes** (2026-10-15).
  - A live run (`dlc.calibrate` CLI) folds its own spine with the dashboard's state code on a separate thread and
    writes `runs/<run>/live/state.json` + `charts.json` (atomic, NaN-free, `live_schema` 1). The final write at exit
    or at a seam pause is the run's record. A viewer can never touch the run: every publisher error is swallowed,
    and `--no-live-state` turns it off. `python -m dlc.dashboard.publish --run <dir>` folds a finished run once.
  - `python -m dlc.note "<one line>"` appends the supervising LLM's judgment to `runs/<run>/notes.jsonl`; the
    feed shows it next to the run's own events.
- **The run spine carries what any viewer needs** (2026-10-15).
  - A paused seam's event carries the whole decision packet (question, options, recommendation,
    digest, structured fallback, operator checklist), not only the question. `hardware-readiness:confirm`
    lists its three checks.
  - Every meter read carries its ΔE once the target is known (`dE` + `dE_metric`: dE_ITP for HDR,
    CIEDE2000 for SDR). Check-ins now report a real max ΔE and the read it came from (`max_dE_read`);
    3D-LUT build probes are summarised apart.
  - `manifest.json` records the launch command (argv + working directory) and appends each resume.
  - `runs/active.json` adds the process id, display, monitor, mode, hardware id and a `state`
    (running / paused_seam / done / failed / cancelled).
  - The dashboard's Pause / Resume / Cancel write `control.json` atomically.
- **Public operating manual for the LLM, an agent skill, and an example profile** (2026-10-10). DLC is
  operated by an LLM agent with the user in the loop, and until now its manual was local to one rig.
  - `docs/operator-guide.md` is the generic manual: the operating law, panel safety per class (OLED /
    LCD / mini-LED / edge-lit), one-time setup, onboarding a display, flows, every common seam and how
    to judge it, the check-in loop, stopping and restore statuses, teardown, judging results, and FALD
    panel profiling.
  - `.claude/skills/calibrate-display/SKILL.md` is a committed entry point that Claude Code discovers
    when launched in `DLC/`; it loads the guide.
  - `calibration_profile.example.yaml` has one template each for a FALD mini-LED, an edge-lit LCD and
    an OLED.
  - README "Getting started"; `third_party/README.md` says where to get ArgyllCMS and dogegen.
  - `--supervised` help no longer calls it the mode for unattended hardware runs (it isn't; use the
    default `--attended`).
- **FALD profile flow: panel-class and cell-pitch gates; a cross-display correction seam** (2026-10-10).
  - Before anything is shown, `fald_profile --phase preflight` raises the seam `fald_profile:panel_class`
    (abort / proceed; `--decide KEY=CHOICE`) for an OLED, or a panel with no local dimming, so no
    static-pattern measuring starts on a panel the layer can't model.
  - A zone grid whose exported lattice the DesktopLUT loader would refuse is now refused up front, not
    after a ~40-min run. A lattice that fits but is rounded (cells not whole pixels) raises
    `fald_profile:cell_pitch` with the uncovered pixels and the zone drift in cells.
    `fald.export.lattice_fit` uses the exporter's own arithmetic.
  - On a multi-display rig, metering a display through the meter-level profile correction file when the
    store shows that file belongs to another display (or other displays have their own) raises
    `preflight:correction` (reason `profile_cross_display`). A single-display rig is unchanged.
- **OLED safety: idle park + the patch window is recorded and guarded** (2026-10-10).
  - **Idle park.** While a run idles (a seam pause, a `control.json` pause, a daemon kept with
    `--keep-dogegen-server`), the patch window is parked per the display's policy instead of leaving
    the last (possibly peak-white) patch up: black on an emissive panel (`panel.tech` contains
    "OLED"), the usual 50 % mid-grey otherwise. `quirks.idle_park: black | mid | hold` overrides. The
    seam's exit JSON carries an `idle_park` record. The hook-routing probe's park (which called a
    non-existent presenter method) now works.
  - **Patch window.** The dogegen daemon answers a new `window` command (`window <patch_size>
    <area_pct>`; `mode` is unchanged, an older daemon reads as "unknown"), and `--idle-level black`
    boots it on black. The run records the window (`calib.patch_window_size`), `characterize` stamps
    it on the DIP, and a profile may declare `patch_window_area_pct` per display (a number, or
    `{SDR: n, HDR: n}`). The `preflight:patch-window` seam asks the LLM when the window differs from
    the profile's or the DIP's, when an OLED with no declared window would be measured full field
    (ABL), or when an OLED's window can't be read. Non-emissive panels with no declared window only
    record it. Every resumed invocation re-checks the daemon's window against the recorded one: a change
    (e.g. a daemon restarted at another `--patch-size`) is the seam
    `preflight:patch-window-changed:<old>:<new>`.
  - Review fixes: a spawned (non-daemon) window is not re-opened just to park it at a seam; a kept daemon
    is parked after the meter teardown and the rollback guard; a failed pause park is a WARN note on the
    spine again.
- **Held-out verify, per-signal verify stats, and the scoring white stated** (2026-10-02). A review of
  the PA32UCXR SDR run found the verify headline partly in-sample: 309 reads but 141 unique signals, 77
  of them on a build training signal, and the 28 repeated sweep signals carried 63 % of the
  read-weighted mean.
  - **Per-signal view.** The verify adds `per_signal` stats: each signal's ΔE is the mean of its reads,
    so repeats count once. The quality gate now scores core/tube on it. The stage-CLI advisory verdict
    (`policy_advice`) reads the same buckets as the gate.
  - **Held-out classification.** Every verify signal is classified against the run's training set, in
    signal and drive space. The training set is the run's non-verify TI3s plus the live build's probe
    drives. Those drives are now logged per build attempt to `measurements/build_probes.ndjson`; older
    runs fall back to every recorded probe read, a conservative superset. The verify reports held-out
    (> 4 codes), off-lattice held-out and coincident (≤ 1 code) buckets. The per-signal rows go to
    `reports/verification_iter00_held_out.json`. A held-out bucket of 8 or more signals is also gated on
    the average target; a smaller one is reported only, with the reason.
  - **Fresh draws (SDR).** SDR verifies now carry 24 fresh held-out colours per run
    (`--verify-held-out-draws`, 0 = off). The draws are seeded by the run id and hue-stratified. They sit
    ≥ 8 codes from every training signal and probe drive (in drive space too), off the cube lattice. They
    are memoised against the training they were drawn from and re-drawn when that changes (re-plan,
    forced or resumed re-build, re-measured post-MHC). They are counted in the patch plan without moving
    an approved plan's fingerprint.
  - **Headline population changed.** On new SDR runs `avg_de2000` and the read-weighted buckets keep
    their definition but now include the draws. Use the digest's `preset_set` block (the preset verify
    set without the draws, read-weighted and per signal) to compare against other runs. The
    `verify:accept` question quotes it.
  - **HDR.** HDR verifies are gated on per-signal core/tube too, plus the held-out avg when ≥ 8 core
    signals are held out (full / 3dlut-only). HDR builds write the probe ledger. HDR fresh draws are a
    follow-up.
  - **Scoring white stated.** The digest states the white the SDR ΔE is relative to: the measured white,
    how many white reads, and its offset from the calibrated white.
  - **verify-only.** `--verify-patches-from` compares per-signal and held-out buckets on one basis, by
    re-scoring the source's verify.ti3 with the current scorer.
  - **Seam and score CLI.** The `verify:accept` question leads with the per-signal numbers and quotes
    the held-out average next to them. The score CLI reports the same held-out view.
- **`--flow verify-only`: measure a stack without rebuilding it** (2026-09-27). Several hardware
  acceptances only need a measurement: the projection-cube (D1) acceptance on the PA32UCXR, re-checking a
  stack after a change, owner A/Bs. Until now the only route was a multi-hour `3dlut-only` rebuild. The
  new flow scores the installed stack against the verify preset and changes nothing: no enter-neutral,
  no MHC, cube or registry write. The viewing layers are off for the run and restored at its end.
  `--verify-patches-from RUN_DIR` re-measures exactly that run's verify patches, read from its
  measurement log and cross-checked against its TI3 and recorded count. The run is then scored the way
  that run was (HDR peak, out-of-gamut policy, measured gamut). The verify digest and the report carry
  before/after/delta per headline number, per core / limits / clamped / tube bucket and per luminance
  band, plus the patches that moved most. A source whose mode or bit depth differs is refused at a seam;
  another display, target, meter correction or installed cap is a judged seam. `--verify-cube CUBE`
  installs a candidate 3D LUT for the run. At the end the `verify:candidate` seam restores the prior cube
  (recommended) or keeps the candidate and records it in the stack registry. Abort, cancel, an error and
  `--abort` of a paused run all put the prior cube back. `--preheat auto|always|never` (all flows) sets
  the thermal soak before each measure stage. It is kept across resumes and recorded in each measure
  digest; `auto` is the old behaviour. The stepper, `--preview-patches` and the mock rehearsal
  (`python -m dlc.stages.simulate --flow verify-only`) know the flow.
- **FALD compensation on SDR desktops** (2026-09-14): the mini-LED compensation layer now also works in SDR
  when Windows "Automatically manage color for apps" is on, with its own panel file; the profiling flow can
  verify an SDR profile, and DesktopLUT now reports whether that Windows setting is on.
- **FALD profile flow** (`dlc.stages.fald_profile`, 2026-09-14): the user-facing, meter-only mini-LED
  profiling pass — one sensor spot, ≈ 40 min, no camera. Spec-sheet zone count + diagonal in; phases
  preflight (native state + ACM/HDR check) → register (sensor self-registration, transport check) → grid
  (origin-phase evidence) → drive (white, primaries, SDR gamma, drive curve, area, hole, peaks) → leak →
  rings → fit (two-stage + gated knots) → heldout (predictions frozen before reading) → export (`.bin`) →
  verify (OFF / identity / ON scorecard) → restore. One StageResult per phase (the seam), `check_in`
  evidence packets on the run's event spine, `control.json` cancel, `--simulate` synthetic panel.
  `FaldParams` gained `transfer` (`pq` | `gamma`), `code_bits`, `sdr_gamma` so an SDR desktop can be
  profiled (the C++ layer applies it since the same day's P7 port, above). `dlc/fald/shapes.py` carries the
  multi-rectangle frame presenter for the dogegen daemon (`--stdin`).
- **Grayscale touch-up hardening** (four defects from the 2026-08-14 HDR grayscale-wb
  run, fixed offline against mock/contract tests):
  - The editor sliders now arrive DECOMPOSED over the pipe: the luminance correction
    lands on the editor's main slider and the R/G/B values carry only the colour
    balance, instead of a zero main slider with the common mode pushed into all three
    channels. (Wire: `mhc.grayscale_set_live` carries `luminance[]` + `rgb{r,g,b}[]`
    alongside the composed `deviations` for older builds; C++ maps them onto the
    points curve / balance values; contract + mock pinned.)
  - The top grey point no longer chases a target brighter than the panel can produce
    at full drive: the first-round measurement caps the target, the point is held at
    its achievable luminance (chroma still tuned), and the shortfall is surfaced as a
    warning in the digest instead of burning the round budget ramping the slider.
  - The drift reference now reads through the IDENTITY editor table (suspend →
    read → restore), so the touch-up's own live edits can no longer masquerade as a
    panel-drift excursion and falsely compromise the measurement session.
  - Bright points get per-round read averaging (3-read floor at high luminance) and a
    noise-floor stop: when a nudge moves the reading by no more than the measured
    repeatability, the point stops instead of chasing local-dimming zone noise for
    the full round budget.
- **Grayscale touch-up point ordering** (owner directive D4, 2026-08-14): the tune and
  grey-ramp verify visit the 32 grey points outside-in alternating (darkest, brightest,
  next-darkest, …) instead of dark-to-bright, so the panel's average load stays steady
  across the sweep instead of cooling through the dark half and re-heating at the end.
  Full drive is measured right after black, so the panel's real achievable peak bounds
  every brighter point's target from the start (previously only the last point could
  discover it). New dark↔bright transitions get a short extra settle before reading a
  dark patch right after a bright one, so local-dimming afterglow never contaminates
  the read.
- **Dashboard truth wave** (owner directives after the first full HDR run, 2026-08-14):
  previous-stage chart series now draw as their own semi-transparent underlay beneath the
  current stage's line (no more mixed-stack sawtooth); the thermal-drift chart takes only
  genuine drift-ref checkpoints and re-baselines per stage/stack transition (a post-MHC
  sanity read no longer charts as a false +1900% "drift" spike); worst-patch rows whose
  target is out of the panel gamut are labelled OOG and muted (live ΔE is vs the unclamped
  plan target; the scored report is gamut-aware); the optimizer floor seam's budget-cap
  copy is flow-neutral (no more "run MHC first" inside a full flow that just ran it).
- **Verify quality gate scores the practical buckets, not the OOG-inflated overall**
  (owner directive, 2026-08-14: out-of-gamut patches are a framework, not the meat).
  `within_quality` now judges core avg/p95/max + neutral-tube avg + white against the
  acceptance targets; gamut-limit/clamped patches remain reported context. The seam
  question leads with the gated numbers, the digest carries a `gate` basis with
  per-check verdicts, and the severe-failure heuristic judges the same basis (a huge
  OOG residual over a clean core no longer reads as a catastrophic install). Legacy
  overall gate is the fallback for a degenerate set with no core patches.
  **Hardened same day after adversarial review:** the severe-failure check spans ALL
  reachable buckets (core + limits — a wreck confined to reachable wide-gamut territory
  reads severe again; only expected clip markers stay out), the stage-CLI advisory
  verdict judges the same practical basis as the live gate, prior-run evidence carries
  the gate basis for cross-era comparability, and the (deliberate) new SDR tube check
  is documented + pinned by test: a grey-ramp cast can no longer hide behind a
  colour-diluted overall average.
- **Scripted calibration orchestrator** (`dlc/calibrate.py`, `dlc-calibrate`) — the
  state machine that runs a whole calibration as a **named flow** (`full` /
  `3dlut-only` / `gray-wb`; HDR is the later goal), wiring the controller, the
  adaptive measurement loop, the MHC derivation, and the correction machine into the
  canonical pipeline **MHC ICC → 3D LUT → GS+WB** (the GS+WB grayscale/white tweak is
  the small *final* step after the 3D LUT). The LLM appears only at the seams: it
  judges a **digest** at each boundary (state the plan, accept a measurement that
  won't settle, accept a correction floor, judge the GS+WB **tweak-drift watchdog**,
  accept the final score) — it never tails the measurement stream.
- **HDR pipeline (mhc-only → 3D LUT), HW-validated on an Asus ProArt PA32UCXR (FALD mini-LED):**
  - **Full-resolution HDR MHC EOTF via a per-channel 1D `.cube`** baked into DesktopLUT's
    4096-entry MHC2 LUT over a new `mhc.set_base_lut` IPC command (the 32-point
    `set_base_grayscale` table is far too sparse for a PQ EOTF; it's now reserved for GS+WB
    post-fixes). The cube is derived from the **gray ramp** via the primaries matrix — *not*
    pure-channel ramps — because FALD local dimming makes the panel strongly non-additive
    (a gray patch reads only ~70–84% of the summed pure R/G/B in the shadows). Targets
    native-white-proportional PQ per level (the matrix does native→D65); a deep-shadow guard
    (default 0.3 nit) holds the curve to identity below the colorimeter's chromaticity floor
    so it stops chasing sub-nit meter noise. (`dlc/mhc_cube.py`, `tests/test_mhc_cube.py`.)
  - **MHC matrix white fix** — `install-mhc` now sends the **measured native white** to
    `mhc.set_white` (not the target D65). DesktopLUT's matrix is
    `srcToXYZ(BT.2020 @ D65)·inv(displayToXYZ(measured primaries, white))`, so white adaptation
    is the normalization difference between the fixed src white and the display white; sending
    D65 there made the difference zero ⇒ the panel's native white passed through uncorrected
    (HW: peak white stuck at native ~0.325 across runs). Sending native white lands peak white
    on D65 (offline-proven, HW-confirmed: white ΔE_ITP 8.5 → 3.3).
  - **Uniform PQ gray-ramp spacing for HDR** — even 10-bit PQ code steps are already
    perceptually uniform (PQ derives from the Barten JND model), so the old gamma-2.2
    "perceptual" weighting just over-concentrated samples in the highlights; HDR now uses
    uniform spacing. SDR (true power-law) keeps the perceptual option.
  - HW result: full pipeline applied — grayscale **3.26 ΔE_ITP**, peak white at D65; the
    residual avg/max is the panel's physical gamut limit (unreachable BT.2020 corners), not a
    calibration error (gamut-aware scoring is the next work item).
- **§12 check-ins reworked to non-blocking evidence packets.** A check-in is no longer a seam
  and no longer carries a recommendation: it never pauses the spine and is never auto-accepted.
  Each one collects the evidence since the last (warnings, the max ΔE read, re-reads/anomalies)
  and emits it for the overseeing LLM to judge from the running spine, intervening only on a real
  problem. Removed `SEAM_CHECKIN`; `_maybe_timed_checkin` and the measure-loop quartile check-in
  are now emit-only. (Design law: a check-in is data for LLM intelligence, not a deterministic gate.)
- The LLM appears only at the seams. Two adjudication
  modes: fully autonomous (rubber-stamp the core's recommendation) or a live
  pause/resume model where each un-decided seam pauses the run, the assistant
  decides, and resuming fast-forwards without re-measuring (every stage is memoised
  in the run-record, which also gives crash-recovery). Each run produces a clean
  deliverable folder (`results/<display>_<date>_<MODE>/`: the installed 3D LUT,
  verification `.ti3`, and `report.json`/`report.html` with a slot for the
  assistant's short panel analysis). The **tweak-drift watchdog** tracks GS+WB tweak
  magnitude across runs and recommends a full recalibration once drift grows large
  enough to fight the 3D LUT.
- **Calibration profile** (`dlc/calibration_profile.py`) — the skill ⊥ user-data
  boundary: loads the local-only `calibration_profile.yaml` (meter + correction,
  the DesktopLUT-monitor ⇄ Argyll-display mapping, per-panel quirks, named targets,
  quality targets, tool paths) so the core never guesses hardware. Computes the
  colorimeter-correction **staleness** verdict (tell, don't ask) and builds the
  engine target/transfer for a named target. Pure stdlib except a lazy YAML import.
- **Colour engine** (`dlc/engine/`, behind the optional `engine` extra —
  numpy / scipy / colour; the spine and pipe contract stay dependency-free):
  - `patches` — thermal golden-ratio patch ordering (holds panel temperature within
    ~5% of the session average to prevent drift) plus ramp / cube / tube / gamut
    sets, with a unified PQ↔power transfer so SDR and HDR share one generator.
  - `model` — a smoothed RBF model of the display's error field in ICtCp
    (cross-validated smoothing rejects mini-LED local-dimming noise); the software
    simulator for the correction loop.
  - `lut_rbf` — iterative 3D-LUT correction with convex-hull fade to identity,
    soft-clamped per-channel correction, black/near-black preservation, and numeric
    monotonicity/smoothness/predicted-accuracy diagnostics.
  - `lut_sdr` — conservative SDR matrix + per-channel-curve LUT (measured native
    primaries + transfer inversion), with the target white baked in.
  - `whitepoint` — SPD-derived "CRT-like" D65 via observer-metamerism correction
    (CIE 1931 vs modern physiologically-relevant observers), with a comparison CLI.
- **The correction machine** (`dlc/optimize.py`) — the outer hardware loop that
  drives a display to its physical floor. It builds a corrected 3D LUT from the
  measured error model, **applies it and re-measures reality, then folds those real
  measurements back into the model and rebuilds** — repeating until every patch is
  at the target or at the panel's floor. The correction budget is **derived from
  the measured residual** (not a hand-tuned constant) and auto-raised when needed,
  and the machine **distinguishes a real physical floor from a too-small budget** —
  so a tuning limit is never reported as "the panel can't do better." Points that
  genuinely can't reach the target are surfaced for adjudication (with the worst
  offenders) instead of being silently accepted. The display/meter is a single
  seam, so the same loop runs against a software model (preview), the live shader,
  or an installed profile.
- **Adaptive measurement loop** (`dlc/measure_loop.py`) — turns a patch set into a
  clean `.ti3` plus a streaming `measurements.ndjson`, self-healing against panel
  drift: warm-up-settle (biased toward the temperamental channel), a per-patch
  repeatability gate that re-reads transient glitches on the spot, and an
  interleaved neutral reference that catches slow warm-up creep and redoes the
  affected patches once the panel is stable — a few bad patches never abort the
  run. Points that won't settle are surfaced for adjudication rather than silently
  accepted. The display/meter is a single swappable seam (dogegen + Argyll spotread
  live; a deterministic synthetic panel for tests). Numpy-free.
- **Live measurement readout** (`dlc/readout.py`, `dlc-readout`) — a standalone,
  dependency-free consumer that tails the `measurements.ndjson` stream and shows
  brightness, patch progress, and drift live in a terminal (or a refreshing HTML
  page), so a human can follow a run while the loop drives it. Drift is reported
  generically — the temperamental channel is read from the data, never assumed.
- **Spine**: `controller` (named-pipe calibration contract), `refine` (grayscale /
  white-point refinement control law), `stage` (LLM-readable stage results),
  `colormath`.
- **Stage tools** (`dlc/stages/`) and an end-to-end mock simulator.
- **C++ calibration IPC controller** in DesktopLUT (opt-in, locked-down local named
  pipe) that installs results — MHC ICC profiles and the 3D LUT — on the live
  display.
- **Display + Instrument Profile** (`dlc/dip.py`) and `stage_characterize` — a
  measured, persisted record of panel/meter behaviour (native white/primaries, the
  noise/SNR model, the cold/temperamental channel, the thermal regime) that replaces
  hand-tuned measurement magic numbers with data-driven read and stop policy.
- **Thermal controller** (`dlc/thermal.py`) — a closed-loop, regime-adaptive preheat
  (scaled-golden-ratio luminance clamp with proactive glide + reactive reinject, gated
  on a net/gross window from the DIP noise) so a panel is measured warm; convergent
  panels skip the soak unless warm-in earns it.
- **Run-liveness supervisor** — the event spine (`dlc/events.py`, the single
  `events.jsonl` both the dashboard and the LLM digest read), a self-acting stall guard
  + force-kill watchdog (`dlc/liveness.py`), bounded reads, and a no-poison build probe
  (a bad black read can never be folded into the cube). Closes the silent-stall gap.
- **Mission-control dashboard** (`dlc/dashboard/`, stdlib-only) — a live run view over
  the spine ("smart server, dumb browser"): status/timers/ETA, the liveness verdict,
  ΔE big-numbers, and six HCFR-style zero-dependency SVG charts (CIE 1931, EOTF/gamma,
  grayscale CCT/Duv, optimizer convergence, white-CCT-vs-time). Exports a self-contained
  HTML **report** with the same charts.
- **Probe-match generation** (`dlc/probe_match.py`, `stage_probe_match`, the
  `build-correction` flow) — prepares the exact two-instrument `ccxxmake` recipe and
  ingests the resulting `.ccmx` + `white.sp`. The persistent per-display
  `correction_store.json` is the active-correction source of truth (the meter and
  white-point resolution prefer it over the YAML).
- **Resolve TPG transport for dogegen** (`dlc/dogegen_resolve.py`, now the default;
  `--stdin` opts out) — resolves a deterministic long-run present-stall.
- **Descriptive, durable deliverable cube** — a self-describing, sortable cube name
  (`<date>_DLC_<model>_<mode>_<gamut>_<eotf>_<lum>n.cube`) installed from the stable
  `results/` folder, not the gitignored run-dir build artifact.
- **Fable audit Phase 1 — colour-math foundations** (`docs/audits/fable/phase-1.md`):
  every hand-rolled colour-math copy cross-verified against published references
  (Sharma 2005 CIEDE2000 vectors, ST 2084 rationals, BT.2124 ITP, Robertson 1968)
  and colour-science — zero numeric defects. The four verbatim PQ ports consolidated
  into one shared stdlib `dlc/_pq.py`; the sRGB→XYZ(D65) literal reduced to one
  canonical copy (metrics.py); the experimental builders' duplicated Lab/ΔE helpers
  deduplicated. A golden-vector cross-pin suite (`tests/test_color_goldens.py`)
  locks every copy against the references and each other, so drift is a test
  failure instead of a silent chart-vs-score disagreement. Per-patch metric JSON
  artifacts are now strict-JSON-safe when a meter read is NaN/inf.

### Changed
- **Luminance-dependent confirmed gamut edge ("level edge")** (2026-09-25, profile `level_edge: off|auto`,
  default off; active only with `--oog-solve projection`). The HDR out-of-gamut mapping clamped targets
  to the full-drive native primaries. On a FALD mini-LED panel, dim primaries are less saturated: LED
  light leaks through closed cells, with a pedestal that follows the drive code roughly as its square root.
  Dim saturated targets were therefore unreachable, and the shipped cube traded luminance for the chroma it
  couldn't reach (dim blue +39 % bright). New `engine/level_gamut.py` fits that pedestal on the raw
  pure-channel ramps and builds a 48-point confirmed edge per luminance. Every HDR MHC build now persists it
  as `mhc_params["level_edge"]`, with deterministic gates. The vertex mapping and verify scoring then clamp
  to the edge at each colour's own luminance. The build checks the edge against the run's own reads: a read
  more than 1 JND outside it is an LLM seam. Runs from before D4, or with the edge off, score bit-identically.
  Rescoring the 2026-09-24 verify: core, limits and tube are unchanged; clamped 3.91 → 1.93; the <1 nit band
  7.66 → 4.22; the 1–10 nit band 3.33 → 1.20. A rebuilt cube is predicted to reach dim luminance within
  ±3.5 % (the shipped cube was up to +39 %). Verify digests carry both targets side by side, the
  reclassified patches, and whether the verdict depends on the edge. New
  `python -m dlc.stages.level_edge --run DIR` back-fills the edge for older runs.
- **3D LUT: out-of-gamut nodes can be solved at their gamut projection** (2026-09-24, `--oog-solve
  projection`; default stays `direct` until a hardware verify accepts it). The owner's HDR test clips
  showed banding in Rec.2020 blue and a static speckle on a bright 100 % blue ramp. Offline emulation
  traced both to a rough lattice near the Rec.2020 blue corner. The per-node inversion toward a clamped
  target diverges there: the node one cell off the blue axis output 0.27 PQ of red. The hook's
  pre-LUT dither then became a static red pattern up to ~27 dE_ITP p95. Projection mode re-solves every
  node whose target the reachable clamp moved AT its gamut projection, with the ordinary in-gamut fixed
  point. Every other node stays bit-identical. Offline on run 132412: core, limits and tube drives are
  unchanged; the clamped bucket is predicted 3.83 → 3.50; input-noise gain on out-of-gamut nodes falls
  from 28 to 1.1 JND (p99); no ramp step exceeds 1 JND; held-out CV primaries improve 5.1 → 4.0.
  Before using projection, the build checks on the run's own post-MHC reads that the monitor decodes
  Rec.2020 colorimetrically inside its gamut (132412: 126 of 153 reads, p = 9e-17). If that check fails
  or can't decide, the choice goes to the LLM as a seam. New `engine/cube_quality.py` adds lattice
  evidence to every HDR build digest: noise gain, ramp excess, excess reversals and the share of drives
  outside the native gamut. These are evidence for the build seam, never an auto-reject.
- **The MHC grayscale refine stops on physics, not a fixed target** (2026-09-24,
  `dlc/refine_convergence.py`). The HDR and SDR refine loops used a fixed stop (2.0 dE_ITP /
  0.5 CIEDE2000); the 2026-09-24 PA32UCXR run accepted round 1 at 1.26 and left a uniform
  ~0.001 x cool cast. Each round now works out this panel's physical floor per grey level:
  meter repeatability, thermal wander between rounds, and output quantization at the panel's bit
  depth through its measured primaries. It then finds the error above that floor and predicts
  what another round would gain, discounted by how much of its prediction the last step actually
  delivered. The loop stops when the predicted gain is under a quarter of a JND. If real,
  visible error remains that the refine can't remove, it raises a new `…:floored` seam for the
  LLM to judge. Rounds are scored on the correctable band (dark floor → peak cap). Each round
  emits its evidence and decision as a check-in when it finishes, not on the timer. Replaying six
  past HDR runs: 09-23 and 09-24 would have continued, and the LG C6 run reaches its floor at
  round 4.
- **Check-ins no longer arrive in close pairs** (2026-09-24). The orchestrator and the measure
  loop now share one check-in clock and evidence window, so a packet from either one resets the
  cadence for both. A 25/50/75 % milestone is skipped when a packet went out within half a step
  of progress, or within a quarter of the check-in interval. Loop packets also carry the
  max-ΔE / warnings evidence and say whether a milestone or the timer triggered them. On the
  09-24 timeline: 8 pairs under 60 s → 0, and the longest gap drops from 537 s to 306 s.
- **Dashboard "previous stage" underlay is one coherent stage** (2026-09-24). Seeding was
  transitive, so raw native greys (and above-peak raw greys no later ramp re-measures) rode into
  post-MHC and verify, interleaved with newer greys. That drew sawtooth "spikes" in the faded
  underlay. Each chart family (greys / colours) is now seeded only from the fresh reads of the
  most recent stage that measured it. Colour-luminance errors are referenced to the white of the
  stage that measured each colour. The measured-primaries triangle never mixes stages, and carried
  points are labelled with the stage they came from.
- **Fable audit Phase 9 — IPC contract and mock fidelity**
  (`docs/audits/fable/phase-9.md`): the wire contract is now pinned three ways
  (`tests/test_ipc_contract.py`): mock ⇄ spec response shapes, spec ⇄ C++ reverse
  existence + static result-shape + threading conformance, controller ⇄ spec. The
  published API spec gained the five methods the C++ and controller already speak
  (`windows.set_hdr` + the `mhc.grayscale_live_*` quartet), a `status` field
  (`runtime.set_grayscale_tweak` formally legacy), the corrected `verify_mhc`
  threading flag, an honest `calibration.enter` purpose (the dummy ICC is recorded,
  not associated), and documented timeout/retry + versioning semantics. **Fixed:**
  `install-mhc`'s `install_ok` was structurally always True (dead envelope-key
  clause; `profile_name` also read from the wrong nesting for the C++ response) —
  an unconfirmed apply now raises `apply_unconfirmed`. **Mock fidelity raised**
  where a `--simulate` run could pass what hardware would fail: `verify_mhc` now
  requires an APPLIED profile (was: any staged dict), cube paths are validated
  (existence; 1D parse for `set_base_lut` — the Phase-5 phantom-path bug class now
  fails under sim too), monitor/mode vocabulary is enforced (C++ `ParseMonitorMode`
  parity), `query_gamma_ramp` returns hardware-shaped identity-ramp evidence (the
  enter-neutral ramp branch is now exercisable under sim), and `mhc.apply` carries a
  simulated `profile_name`. **Version handshake:** optional `contract_version` in
  `state.get` (absent = v1), `desktoplut_client.CONTRACT_VERSION` +
  `contract_version_mismatch()` checked at both preflights. **Hazards surfaced:**
  re-entering calibration mode overwrites the C++'s single restore snapshot with the
  already-cleared state — now a `stale_calibration_mode` tell at enter-neutral
  ("the preflight settings backup is the authoritative restore") and a DesktopLUT
  ticket; `state.get` doesn't expose `correction_grayscale`, so the grayscale-wb
  Design-B revert degrades to clear-to-identity on hardware — honesty tell landed +
  ticket (phase-9.md §5, T1–T4). P10 re-verified against the shipped C++ evals;
  Phase-4's F4-12 closed (the C++ live grayscale editor honours HDR, gated on the
  monitor's live mode matching).
- **Fable audit Phase 8 — LLM seams and intelligence**
  (`docs/audits/fable/phase-8.md`): **Task #1 resolved** (owner-approved) — the
  `SupervisedAdjudicator`'s benign auto-accepts are no longer silent: every benign
  default it takes is marked (`Decision.auto_accepted`) and emitted as a **vetoable
  judgment packet** on the digest tier (a `seam` event with `status="auto_accepted"`
  carrying the full request — question/options/recommendation/digest — plus the veto
  lever: `--cancel` mid-run, `--decide KEY=CHOICE` on resume), so the observing LLM
  sees exactly what a paused run would have printed; a clean run still never pauses.
  The real-run adjudicator gets an explicit flag: `--attended` (== the default
  MappingAdjudicator), mutually exclusive with `--auto`/`--supervised`; the README
  documents the three autonomy modes. Seam decisions are now **validated against the
  seam's option vocabulary** from every source (`--decide` override / recorded record /
  adjudicator) — an off-vocabulary choice (`--decide verify:accept=abort` previously
  silently APPLIED the calibration) surfaces as an `invalid_decision` seam event and
  pauses instead of misrouting; `--decide` accepts an optional audit-trail reason
  (`KEY=CHOICE=REASON`); the phantom `loosen_target` option (offered, honoured nowhere)
  is removed from the optimizer-floor seam. Digest sufficiency: the optimizer-floor
  seam carries structured `floor_offenders` (worst-first with kind/boundary/near-black/
  neutral zone context — reachability corner vs §0 core damage is decidable at the
  seam); the measure escalation carries `unresolved_detail` (observed SE vs loop
  tolerance vs the DIP's expected σ at that luminance); the verify seam carries
  `before_scores` (raw → after-ICC trajectory); a failed reachable-saturation cap
  computation WARNs (`caps_unavailable`) instead of silently uncapping the HDR ramp;
  preflight surfaces `store_health` (DipStore/CorrectionStore `.corrupt`/`.dropped`).
  The §12 check-in assembly moved to `dlc/checkin.py` (7b RFC R2) and its evidence
  packet truncates worst-first with pre-truncation per-type counts. The digest
  envelope contract is pinned on `AdjudicationRequest` + an envelope-coherence test.
  **NO-DARK-WINDOW rule** (owner): an LLM-adjudicated run never goes more than 20
  minutes without a check-in while the spine executes — the check-in interval is
  ctor-clamped to ≤1200 s on `--attended`/`--supervised` (0-disables is now
  `--auto`-only), and wall-clock backstops tick inside every long phase: the measure
  loop's read funnel (warm-up/re-measures included) + preheat/rewarm soak blocks, the
  optimizer's per-probe-read hook (a single probe pass could previously run an hour
  digest-dark between iteration check-ins), and characterize's instrumented reads
  (previously emitted no check-ins at all). 915 → 933 passed, 3 skipped.
- **Fable audit Phase 7b — the orchestrator spine, structure**
  (`docs/audits/fable/phase-7b.md`): zero-behaviour-change decomposition of
  `calibrate.py` (6,095 → 5,474 lines). The LLM seam layer — seam ids, the
  `Decision`/`AdjudicationRequest` forms, the three adjudicators, and the adjudication
  DESIGN LAW — extracted verbatim to `dlc/adjudication.py`; `PatchSizes` + the
  patch-set builders (`build_ramp_set` … `build_verify_set`, `flow_patch_counts`) to
  `dlc/patch_sets.py`; the dashboard stepper's per-flow stage sequences are now a
  declarative module table (`_FLOW_STAGE_SEQUENCES`) next to `FLOWS`. `dlc.calibrate`
  re-exports every moved name, so all existing imports keep working;
  `patch_evidence`'s lazy import cycle through the orchestrator is gone. The remaining
  decomposition is specified as a ranked RFC (phase-7b.md §3: `main()` → `cli.py`
  blocked on test pinning; check-in assembly + preflight tells move with Phase 8; the
  three closed-loop refine stages deliberately stay; a single `FlowDef` registry pairs
  with Phase 12). Suite identical before/after: 915 passed, 3 skipped.

### Fixed
- **3D-LUT build probe reads are attributed to the code the panel was shown** (2026-10-13). The closed-loop
  probe shows each cube drive rounded to an integer code at the run's bit depth, but the read was folded back
  into the model at the unrounded drive, up to ½ code away. On a γ2.2 grey ramp that is ≈0.1–0.2 ΔE2000 at
  8-bit (≈0.02–0.05 at 10-bit). Reads now fold at `code / max_cv`, and the probe cache's outlier screen
  compares each read to the model at that code. Re-reads of a sentinel code now merge with the original read
  instead of adding a near-duplicate model knot. The outlier screen also gets a one-JND floor
  (`probe_reuse_stale_de`): with correctly attributed reads on a quiet meter, the purely relative cut
  (median + 3 MAD on ~0.01 ΔE_ITP gaps) flagged sub-JND interpolation error as glitches and re-read those
  codes on every pass. Tests only; no hardware run yet.
- **The 3D-LUT build models the cube the way DesktopLUT applies it** (2026-10-02). The DWM hook samples the
  cube with tetrahedral interpolation; DLC sampled it trilinearly to pick its probe drives, fold them back and
  predict the result. Between lattice nodes the two differ, most visibly on the grey axis: tetrahedral keeps
  identity grey nodes exactly identity, trilinear mixed the neighbouring colour corrections in. On the PA32UCXR
  (SDR run 20261002) the build probed grey 852 at (855.7, 854.1, 854.2) and read ΔE 0.25, while the hook showed
  (852, 852, 852) and verify read 0.68. `optimize.sample_cube` and `lut_rbf.predicted_accuracy` now use an exact
  numpy port of the hook's sampler (`engine.cube_sampler.sample_tetrahedral`). Offline: held-out 5-fold CV over
  the eight SDR datasets through the production outer loop is unchanged on every region (all differences
  ≤ 0.002 ΔE2000); the BenQ and June closed-loop replays and the HDR 132412 verify zones are unchanged
  (≤ 0.004 / 0.001). The predicted verify now tracks the measured one better: grey prediction error falls on
  seven of the eight SDR runs that shipped a cube (0.10–0.60 → 0.06–0.20 ΔE2000), and June 214429 is
  unchanged. Older CV tables scored greys through trilinear and so overstated the cube's neutral accuracy:
  pooled held-out neutral is 1.215, not 1.124, under the sampler the panel actually uses. HDR 132412 note: the
  out-of-gamut green-edge lattice reshuffles, from 51 to 60 large reversals, all at out-of-gamut target nodes.
- **A crashed or repeated calibration run can still be undone** (2026-09-27; fable Phase 9 T2,
  needs the matching DesktopLUT build). DesktopLUT kept one pre-run snapshot and overwrote it on
  every `calibration.enter`: a run that died without exiting left the display cleared, and the
  next run's enter snapshotted THAT, so undoing it handed back the neutral slate instead of the
  user's MHC profile, white balance, grayscale, 3D LUT and FALD settings. The snapshot is now kept
  per display (by display identity, so a Windows re-enumeration mid-run does not send it to the
  wrong screen), the first capture wins for the whole session, re-entering the other mode adds
  that mode to what is put back, and a display that cannot be found at restore is reported instead
  of guessed. `calibration.enter` reports `snapshot_retained`, and enter-neutral (stage tool and
  orchestrator digest) and the FALD profiling preflight now say what an earlier, never-exited
  session means for this run — including when it was on another monitor or mode, or when the
  enter itself failed.
- **`--abort` no longer restores a previous run's setup, and nothing claims a restore that did
  not happen** (2026-09-27, same DesktopLUT build). DesktopLUT never forgot its last snapshot, so
  aborting a `3dlut-only` run (which never enters calibration mode) after an accepted full run in
  the same session put back the full run's pre-run state over the calibration the user had just
  accepted. Every exit now drops the snapshot. And DLC — on the new AND the old DesktopLUT — only
  asks for a snapshot restore for a run that entered calibration mode while DesktopLUT still holds
  an open session: `--abort` of a `3dlut-only` / `grayscale-wb` / `verify-only` run (which never
  enter), an `--abort` with no run record, or one after DesktopLUT restarted no longer restores an
  old build's stale snapshot over the accepted calibration (verify-only's `--abort` still puts its
  candidate cube back). `--abort`, the rollback after a failed run, a revert and the FALD `restore`
  phase read DesktopLUT's own `restored` answer and say `nothing_restored` / partially restored
  (with the settings backup, and for an in-place run the pre-run 3D LUT, to restore from) instead
  of "reverted"; a revert DesktopLUT could not honour ends `revert_unavailable`, a half-honoured one
  (an MHC reinstall failed, a display it could not find, or an old build whose single slot held the
  already-cleared state) `reverted_partially`. The FALD `restore` phase no longer raises a false
  "stack not restored" alarm after a `--no-native` pass, which never entered.
- **Reverting a grayscale touch-up restores the user's own curve exactly** (2026-09-27; fable
  Phase 9 T3, needs the matching DesktopLUT build). DesktopLUT now reports the correction
  grayscale in `state.get`; the revert sends it back unchanged instead of re-converting it (which
  bent any curve with a main-slider/luminance component), and puts back whether it was switched
  on — a curve the user had switched off stays off.
- **The DLC ↔ DesktopLUT version check can fire** (2026-09-27; fable Phase 9 T1). DLC checked
  `state.get`'s `contract_version` at preflight, but no DesktopLUT build sent it, so a mismatch
  would still have surfaced as `unknown method` mid-run. DesktopLUT now reports version 1.
- **SDR 3D LUT no longer mirrors dim primaries from over- to under-saturated** (2026-09-28). The cube's
  per-node inversion step assumed the panel answers a drive change like the ideal (gain 1). Behind Windows'
  SDR MHC2 (channels mixed in sRGB-piecewise linear light) a small added off-channel answers at about twice
  that, so the step overshot by the whole error and cycled with period 2; the odd iteration count shipped the
  overshoot (PA32UCXR run 133655: red 0.25 went 2.37 → 2.98 ΔE2000, 1250 lattice reversals). The step now
  measures the model's own gain along it and goes about 1/g of the way (damping only; `OptimizeConfig.inner_step`,
  SDR default `gain_aware` with 4 iterations, HDR keeps the legacy `fixed_point` until it has its own CV).
  Offline, run 133655 replayed closed-loop: dim saturated 0.61 → 0.14 ΔE2000, reversals 1190 → 1; held-out
  CV over the six SDR datasets: all 0.547 → 0.489, dim saturated 0.545 → 0.295, neutral unchanged; BenQ
  (near-diagonal MHC) unchanged. The digest reports `inner_step` / `inner_iterations`.
- **The test suite no longer writes into the real `runs/`** (2026-09-24). Every suite run left a
  `runs/<ts>_sdr_x/` folder behind and repointed `runs/active.json` at a pytest tmp run, which
  pulled a live dashboard off an in-progress hardware run. The runs root is now resolved at call
  time by `dlc.paths.runs_dir()`, which honours a new `DLC_RUNS_DIR` override (the
  `dlc.hook_routing` probe's default `--workdir` uses it too, so that default is no longer
  relative to the cwd). The suite sandboxes it per test, blocks and fails any in-process write to
  the real root (an audit-hook tripwire), fails the session if the real `active.json` ends up
  pointing into a temp dir, and reports any other change to the real root without failing, since
  that is most likely another session's real run.
- **A calibration run no longer drops the OTHER mode's 3D LUT.** Entering calibration
  mode cleared both SDR and HDR runtime layers on the monitor, and accepting the new
  calibration exits without the snapshot restore — so a clean HDR run permanently
  removed the installed SDR cube (and vice versa). DesktopLUT now clears only the
  mode being calibrated, and DLC additionally re-applies any other-mode cube an older
  DesktopLUT build dropped when the run commits.
- **Fable audit Phase 7a — the orchestrator spine, correctness**
  (`docs/audits/fable/phase-7a.md`): a mis-configured profile (SDR slot → PQ target or
  vice versa) is now rejected loudly at resolve-target instead of running an incoherent
  hybrid (P12 closed); the `hdr` flow stub explains the real surface — HDR is
  `--mode HDR` on the normal flows (P13 closed). A `remeasure` seam decision now buys
  exactly one re-measure (the adjudicator's seed map previously re-answered itself
  forever on an unsettling panel); a resume no longer duplicates the intermediate
  `metrics_scored` convergence points; the dashboard stepper map gained the missing
  `characterize` flow and stops listing stages a run never enters, pinned equal to the
  announced phases per flow. Crash-resume is now a test matrix: dying inside ANY stage
  of `full` and resuming reproduces the uncrashed run's verify digest byte-for-byte.
  `dlc_state.json` carries a schema version; a half-created run dir is adoptable
  instead of bricked; the watchdog no longer force-kills the meter during a legitimate
  operator pause; a failed pre-run settings backup raises a seam (proceed/abort)
  instead of a log line; a failed terminal rollback prints `rollback_failed` with the
  manual-restore pointer instead of exiting mute; the live CLI no longer orphans the
  persistent spotread/dogegen stack if the orchestrator constructor fails on a corrupt
  run record. check-cube's zero monotonicity allowance was verified empirically
  (realistic optimizer cubes carry zero violations; new `tests/test_lut_integrity.py`
  pins it). 46 broad-except sites classified (5 fixed, 26 already surfaced, 15
  accepted with rationale). Owner-review addendum (same session): the grayscale-wb
  touch-up now bakes AFTER the verify gate — the C++ contract (verified at the
  source) erases its saved pre-begin correction on commit, so the old
  commit-before-verify made a `revert` at the gate a silent no-op; verify now
  measures the live preview and revert restores the user's PRE-EXISTING grayscale
  correction (mock fidelity raised to the verified contract). And a dead DesktopLUT
  pipe now fails EARLY at preflight (an adjudicated seam recommending abort, before
  anything is measured or mutated; `build-correction` stays pipe-optional) instead
  of dying one stage later after recording a garbage "backup". Adversarial-pass
  hardening (four refuting agents): the grayscale-wb touch-up was REDESIGNED — it
  bakes at the end of its own stage so `measure:verify` scores the real result for
  ALL modes (the earlier "verify the live preview" approach shipped an unverified HDR
  deliverable, since the HDR preview provably differs from the bake), and revert is
  now DLC-owned (the pre-begin correction is snapshotted and re-applied on revert,
  robust across a DesktopLUT restart, no longer depending on the C++ cancel). A
  dead-pipe preflight no longer stays memoised (a fixed pipe re-heals on resume and
  recaptures the durable backup instead of a permanent loss), the `DesktopLUT.ini`
  backup is kept even when the pipe is down, and the check-cube monotonicity gate
  gained a principled grid-pitch-derived depth tolerance so a raised-black panel's
  shallow near-black fit wiggles no longer false-fail a legitimate cube into a
  pointless rebuild.
- **Fable audit Phase 5 — the correction machine & 3D-LUT engine**
  (`docs/audits/fable/phase-5.md`): the **gamut-aware (#C3) correction was internally
  inconsistent** — the error model trained its delta against the reachable-CLAMPED ideal
  while the LUT builder's steering inverted the raw UNCLAMPED map, so wherever a target
  clipped, the fixed point was wrong by the clamp gap: on a synthetic sub-gamut panel the
  machine drove a reachable boundary colour from 7 to 29 dE_ITP and then misreported the
  survivors as panel floors. The delta now trains against the raw ideal and the clamp
  stays on the target side only, making the fixed point `panel(s*) = clamped_target` —
  post-fix the same panel goes 119 → 16 above-threshold and the honesty contract holds
  (a pure gamut floor reports `physical_floor`, never `budget_limited`); in-gamut and
  `reachable_primaries=None` behaviour is bit-identical, so the live effect is HDR
  frontier corners (HW-6 queued). The outer loop now **reuses the deterministic
  model/cube when neither the training set nor the budget changed** (the
  force-full-validation path re-paid the full k-fold CV — measured 9–43 s CPU at real
  fold-back sizes — for a bit-identical rebuild); `auto_smooth`'s 1e-4 search floor was
  re-derived as correct and its CV cost measured-and-documented (search narrowing
  rejected: path-dependence for ~1 % wall clock). `apply_3dlut_candidate` no longer
  resolves a missing cube to the *current directory* and sends it to DesktopLUT (clear
  `FileNotFoundError` instead). The orphaned `engine/lut_sdr.py` (zero production
  callers, name-collided with the live `mhc_cube.build_sdr_cube`) is quarantined as
  `engine/lut_sdr_reference.py`; `lut_constrained`/`physical` stay as documented opt-in
  probe engines. §0 evaluations quantified: the returned-cube ranking cannot trade the
  practical core for a corner win (snapshot core spread ≤ 0.3 dE_ITP; neutral fade pins
  the diagonal) and adaptive sampling matches full sampling on the core within 0.04
  dE_ITP. The `.cube` R-fastest ordering convention (4 independent hard-codings), the
  singular-later-build keep-best path, and `build_cube`'s black/near-black invariants
  are now test-pinned. 7 new tests.
- **Fable audit Phase 4 — the MHC layer** (`docs/audits/fable/phase-4.md`): the adaptive
  dark floor is now **σ-aware** — a strayed dark gray read whose chroma drift clearly
  exceeds its measured repeatability (noise sidecar) is treated as the REAL, correctable
  drift the gray-ramp cube exists to fix, instead of raising the floor and smoothing its
  own correction to identity (previously the σ-driven trust said "correct" while the
  drift-driven floor said "identity", and the floor won); threaded through both build-mhc
  mode branches and the SDR control law — single-read runs are unchanged (HW-4 queued).
  The post-matrix abscissa convention was independently verified END-TO-END (full
  wire→matrix→ReGamma→LUT→panel simulation with a non-identity matrix + a per-level
  channel defect; both modes converge every measured neutral above the floor to D65,
  pinned). The Peak-Chroma cap's nominal-additive overshoot was quantified (+1.76 % on
  the recorded FALD pair) and the honest numbers now ride `peak_chroma`
  (`measured_peak_nonadditivity`, `cap_nits_nonadditive_est`) — the cap itself stays the
  documented seed the closed-loop refine lands (HW-5 compares). The superseded SDR
  deviation-domain refine is quarantined as `refine_sdr_grayscale_legacy`; the refine
  loops' `safety_max_rounds` backstop is now contract-pinned in both modes (reverts to
  the best measured cube AND raises the seam — never a silent cap); `mhc.py`'s live
  parser tier is banner-separated from its zero-caller legacy candidate builder and its
  private 3×3-inverse/matvec copies now delegate to `colormath`; dark-floor/damping
  constants carry per-value provenance (parity P5/P6 → intentional); `grayscale_wb` is
  documented as mode-shared-but-SDR-shaped (closed-loop safe; C++ HDR editor contract →
  Phase 9). 10 new tests.
- **Fable audit Phase 3 — the measurement stack** (`docs/audits/fable/phase-3.md`):
  a failed appended re-measure round (meter dies mid-queue) no longer destroys the
  previously accepted read with a sentinel hole — the prior value is retained and the
  patch is loudly flagged `unresolved` for adjudication; `main()`'s presenter-settle
  lookup now finds mode-keyed DIPs (the measured `settle_seconds` was silently ignored
  and the dwell stuck at the guessed 0.5 s — shared `dip_record_for` helper, HW-2 queued);
  probe-match's sibling-spotread derivation inherits the plan's own separator + suffix
  conventions (same portability class as F-0.1/F2-3; POSIX plans no longer derive a
  nonexistent `spotread.exe`); `characterize.warm_up`'s runs-first ordering invariant is
  now structural (loud `RuntimeError`) instead of comment-only; `DipStore`/
  `CorrectionStore` surface individually-unparseable records in a visible `.dropped`
  list and stamp `"schema": 1` (a hand-edited DIP no longer vanishes silently);
  `parse_spotread_instruments` recognises non-X-Rite meters (Klein/Spyder/JETI/
  Konica-Minolta…) instead of silently reporting "no instruments attached". Also:
  RGBW probe codes documented (242 = 94.9 % signal; 712 = PQ ≈ 598 nit — parity P14
  closed as intentional), `STAGE_PRESETS` documented as the Argyll-flow alternate, the
  one-USB ccxxmake/persistent-meter exclusion pinned by test, and the thermal
  controller's ref-nits side-channel initialised in the constructor. 12 new tests.
- **Fable audit Phase 2 — patch generation, transfers, targets**
  (`docs/audits/fable/phase-2.md`): input-side invariants verified and pinned.
  A corrupt negative DIP ceiling can no longer produce a negative HDR roll-off knee
  (`resolve_hdr_target` now normalizes the ceiling like `choose_peak_nits`); a
  clamped implausible undershoot gain is now FLAGGED in the target provenance
  (`clamped: true` + a re-characterize note) instead of quoted as a plausible 1.5×;
  `gamut_coverage` reports a degenerate (corrupt) native-primary triangle honestly
  (`degenerate: true`, nothing covered) instead of scoring a point-gamut as 100 %
  coverage; the dispread port-resolution gate derives its sibling spotread with the
  plan's own suffix convention (POSIX plans no longer fail enumeration on a
  hardcoded `.exe`); `white_from_spd_file`'s default strength is now 0 (numeric
  D65), matching `target_white` — the perceptual correction stays opt-in. Pinned by
  10 new tests, including the owner's pure-power-law-never-piecewise-sRGB rule at
  the `Transfer` level and the verify colour-floor's absolute-PQ domain + no-overlap
  invariant. The §0 patch-geography density artifact (where the patches go, per
  luminance × saturation band, both modes) lands as `docs/audits/fable/phase-2.md`
  §2 + its generator script.
- **Fable audit Phase 0 (2026-07-05, `docs/audits/fable/phase-0.md`):** the suite is
  now deterministic on any box — green-or-skipped, never red-for-environment.
  `resolve_dispread_instrument_port` no longer silently no-ops on POSIX (its
  executable gate mis-parsed the plans' Windows-style tool paths off-Windows);
  `lut3d.default_source_icc` is PROJECT_DIR-anchored instead of cwd-relative; the
  Lut3d/ProfilePath tests are hermetic (no dependence on gitignored vendored ICCs
  or Windows-only absolute paths); a `[test]` extra declares the suite tooling the
  baked-in `-n auto` addopts require, with `requirements.txt` synced (adds the
  missing PyYAML/pytest); README test-count and vendoring notes de-staled.

### Validated
- **First clean full SDR calibration on hardware (2026-06-19, ASUS ProArt PA32UCXR):**
  a whole `full` flow ran end-to-end over the Resolve daemon — DLC verify avg ΔE2000
  **0.41** (white 0.098, grayscale 0.24), **independently cross-checked in ColourSpace
  at 0.48 / grayscale 0.19** on the same probe-matched i1.

### Removed
- **FALD glow fill** (work guide S2, with its C16 count-threshold band, feather and neighbour guard; 2026-10-07).
  The fill drew LED dots, grids and rows on screen, and its measured benefit was ~1 % on full frames. Gone with
  it: `dlc/fald/glowfill.py`, the `glow` options of `correct_image` and the GPU-order twin (`gpuemu.Emu.run`), the
  pipe method `runtime.fald_glowfill`, the `fald_glowfill` / `fald_glow_*` keys of `state.get`, the dump's glow
  files and lines, and debug view 10 (`runtime.fald_debug` `debug_mode` is 0..9). `fald_profile` no longer forces
  the fill off and restores it.
- The Codex-scaffolded "mission control" autopilot (agent / supervise / dashboard /
  demo / handoff / final-audit and related modules) in favour of the scripted core.

### Notes
- The harness spine and the pipe contract have no third-party dependencies; the
  scientific stack is isolated to `dlc/engine/*` and imported lazily, so
  `import dlc` and the controller path never pull numpy.
- Per-user setup and measurements are local-only and never committed
  (`calibration_profile.yaml`, `results/`, `*.ti3` / `*.sp` / `*.ccmx` / `*.ccss`).
