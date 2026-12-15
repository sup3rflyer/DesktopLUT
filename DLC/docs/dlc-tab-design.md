# DLC tab in DesktopLUT: design plan

2026-10-15 · proposal, nothing built · owner decisions in §1

**Owner decision (2026-10-15): "start with LLM required".**
- D2 is **no for now**: no attended / no-LLM runs, and the design law stands.
- The tab is a viewer. It shows the live run, PAUSE / CANCEL, Claude's seams read-only, and the record.
- Phases D and E are deferred. The idle CALIBRATE panel shows readiness only, with no start buttons.
- D1 goes ahead as recommended.

**Built 2026-10-15** (branch `dlc/tab`, worktree `DesktopLUT-wt\dlc-tab`, not merged):
- **Python:**
  - `dlc/dashboard/publish.py`: the live publisher, wired into `Calibration.run`, with `--no-live-state` to turn it off;
  - `dlc/note.py`: supervisor notes in `notes.jsonl`;
  - `tests/test_live_publish.py`: 10 tests.
- **C++ data:**
  - `src/dlc/dlc_live.*`: parsers for `active.json` / `state.json` / `charts.json`, the run phase, a watcher thread that polls only while the window is visible, `control.json` writes, lazy record charts, and charts from patch metrics;
  - `tests/test_dlc_live.cpp`: 6 tests.
- **C++ UI:**
  - `src/ui/ui_dlc.*`: the page;
  - `src/ui/ui_charts.*`: six charts, plus the CIE helpers shared with the MHC editor;
  - `src/ui/ui_kit.*`: row and readout helpers moved out of `ui_views.cpp`;
  - the DLC tab with a run light, the sidebar MEASURING badge, and MEASURED › RECORD;
  - `ui shots`: `dlclive` / `dlcseam` / `dlcrecord` / `dlcnarrow` / `dlcnone` / `pipelinerun`.
- **Not yet:** the Events page's `DLC` source and tray balloons at seams.
- **Still owed:** a live check on a real run.

**Mockups:** design canvas https://claude.ai/artifact/1KPG8s73Z2mF8ybtkgdXYc, row 4
"DLC tab". It has three artboards: live run (Claude driving), seam (attended, no LLM), and idle
(record + calibrate).

A **DLC** tab in the new ImGui interface, between PIPELINE and EVENTS:
`PIPELINE · DLC · EVENTS · SETTINGS`. It is the human's window onto calibration:
a run in progress, decisions waiting, and the record of past runs. It works the same
whether Claude drives the run or the user does.

---

## 1. Decisions for the owner

| # | Question | Recommendation |
|---|---|---|
| D1 | Where does the live run view live? Keep the browser dashboard, move it into DesktopLUT, make a pop-out window, or drop the dashboard? | **Move it into DesktopLUT as the DLC tab.** Keep the browser dashboard only until the tab's charts match it (phase C), then retire its live page. Keep the HTML report export. **No pop-out window** for now. §4 has the reasons. |
| D2 | Should DLC allow user control with no LLM? | **Yes, as "attended" mode: the user replaces the LLM as the judge; code never does.** This **changes DLC's design law** (`DLC/CLAUDE.md`: every hardware run is LLM-overseen throughout). It matches the parked v3 plan (`fable-audit-roadmap.md` §8, tier 1: *"The differentiator, never the requirement"*). Conditions: every seam waits for the user (**no benign auto-accept tier**); check-in packets go to the user with the same lever the LLM has (PAUSE / CANCEL); the user is present, so no unattended run without an LLM. Build it **after** the read-only tab (§5). |
| D3 | Show the tab when DLC isn't installed (the release zip is exe + dll only)? | **Always show it**, with an empty state that links to Settings › DLC FOLDER. Tabs then never move. The alternative is to hide it until a DLC folder resolves. |
| D4 | Tab name | Keep **DLC** as asked. Calibration flows and the record also live there. **CALIBRATE** would read better to a 3.0 user who has never heard of DLC. |
| D5 | Old runs that have no final snapshot | Show **report-level** data only: numbers, patch ΔE, and the CIE scatter from `patch_metrics.json`, which C++ already parses. Don't spawn Python to fold old runs again. |

---

## 2. What exists today

**DesktopLUT (C++, `src/ui`, `src/dlc`)**
- **Pages:** `enum class Page { Pipeline, Events, Settings }` (`ui_views.h`). The header's tab loop is hard-coded to 3 (`ui_views.cpp` `DrawHeader`, `float tabX[3]`).
  - The display sidebar is drawn only on the Pipeline page.
  - Tabs lock while an editor is open.
- **DLC data layer:** `src/dlc/` (profile, stack registry, correction store, `report.json`, `patch_metrics`, evidence-only join).
  - An off-thread scanner publishes an immutable `dlc::Data`. It rescans on show and every 60 s.
  - It never reads `runs/active.json`, live run state, `dip_store.json` or history. **[2026-11-12: it now reads `dip_store.json`** — `dlc::ReadDipStore` on the scan worker, through the scanner's shared read (`ReadShared`: FILE_SHARE_READ | WRITE | DELETE, never blocks DLC's writer); a changed store also cues the refresh trim (`SetDipListener`). Live run state is `src/dlc/dlc_live.*`'s watcher.]
- **DLC data shown today:**
  - the MEASURED panel on the Pipeline page (avg / p95 / max / white / gray, a patch histogram, AS APPLIED / CHANGED);
  - the RECAL sidebar badge;
  - Settings › CALIBRATION (DLC CONTROL, DLC FOLDER, reminder days).
- **Calibration state:** `Snapshot::calibrating` is true for **any** calibration or live edit, so the UI cannot tell a DLC run from a local editor. The DLC session state (`g_calib`) is file-local to `desktoplut_ipc_server.cpp` and only reachable over the pipe.
- **Elevation:** `DesktopLUT.exe` runs elevated (`requireAdministrator`). DLC's Python runs as the normal user.
- **ImGui 1.92.9b** is not the docking branch, so it has no multi-viewport and can't tear windows off.

**Browser dashboard (`DLC/src/dlc/dashboard/`, about 4.9 k lines)**
- **Server:** stdlib HTTP plus SSE on `127.0.0.1:8765`, started by hand with `python -m dlc.dashboard --open`. Nothing launches it automatically.
- **Python does the folding:** `state.py` is 1.5 k lines and `colorimetry.py` 0.4 k (ΔE, CCT/Duv, ICtCp). The browser only draws SVG.
- **Panels:**
  - status bar, liveness light, phase and ETA, stage stepper;
  - readout cards (progress, timing, live ΔE, live patch, attention flags);
  - **11 charts:** CIE with error vectors, tone response, shadow tracking, grayscale CCT / Duv / RGB balance, colour luminance, ΔE ECDF, worst patches, convergence, channel drift;
  - an event log;
  - PAUSE / CANCEL / EXPORT buttons (via `control.json`).
- **It cannot answer seams.** A paused seam reaches the spine as key + status + question + options only. Its recommendation, digest and checklist exist only in the exit-10 stdout that the LLM reads (`calibrate.py` `_decide`, compare with the `auto_accepted` branch, which already emits the full packet).
- **Export has never been used on a real run.**

**Spine and run folder**
- `runs/<id>/events.jsonl` holds the `Ev` vocabulary in digest and stream tiers. `measurements/<role>.ndjson` holds the dense reads. `dlc_state.json` holds the memoised stages and decisions.
- `control.json` carries cancel / pause / resume and is polled by the watchdog.
- `runs/active.json` = `{run, events, flow, updated}`. It is left in place after the run ends.
- **Seams pause by exiting with code 10.** The display is parked first. The run resumes when the **same argv** is relaunched with `--run <dir> --decide KEY=CHOICE`. The argv is **not recorded** anywhere.
- **Known bug:** `patch_read` never carries ΔE, so `check_in.evidence.max_dE` is always null.
- **Design law** (`DLC/CLAUDE.md`): every hardware run is overseen by the LLM; seams go to the LLM or to the user; code never auto-accepts; `--auto` is sim / CI only.

---

## 3. What the user needs, by moment

| Moment | Needs | Today |
|---|---|---|
| Before a run | DLC found? Meter present? Is the meter correction this display's own, and how old is it? Target? Last result and when? Start a run | Terminal / LLM; MEASURED panel for the last result |
| During a run | Alive or stuck, where we are (stage k/N, ETA), what's being read (patch, ΔE), trend charts, pause / cancel | Browser dashboard (if someone started it) |
| At a seam | The question, the core's recommendation, the evidence, the options; for physical steps a checklist (turn the OSD, aim the meter, run `ccxxmake`) | Only through the LLM in chat |
| After a run | Verdict vs targets, before → after, applied or reverted, report, folder | `report.html` in `results/`; MEASURED panel |
| Between runs | Record per display + mode, run history, recalibration due, meter-correction age | MEASURED panel + RECAL badge (latest run only) |

A single-display user can't see any of this while patches are fullscreen. They need a
**notification** at a seam (the display is parked then) and the record afterwards.

---

## 4. D1: where the live view lives

| | Keep browser | **Native DLC tab** | Pop-out window | C++ re-implements the fold |
|---|---|---|---|---|
| One product, one look (3 themes) | no | **yes** | yes | yes |
| Needs a server process the user starts | yes | **no** | no | no |
| Colour maths stays in one place (Python) | yes | **yes** (renders Python's fold) | yes | **no**: second ΔE / ICtCp / CCT authority |
| Record view gets the same charts | no (record view still needs native charts) | **yes**: one chart module for live + record | yes | yes |
| Can answer seams / start runs (D2) | needs a new form + launcher in Python | **yes**, beside the rest of the app | yes | yes |
| Cost | none now; two renderers forever | medium (phases B–C) | tab cost **+** a second ImGui context, swapchain, input routing | high, plus drift |

**Why the tab wins**
- The GUI rework already plans a native "Calibration record" with run picker, per-patch, grayscale, gamut and history charts. Those charts are the dashboard's charts.
- Once they exist natively, the live view is the same charts fed by a live snapshot, and the browser has nothing left that the app lacks.
- The owner rule "GUI, not scripts, for end-user actions" also rules out a dashboard the user must start from a terminal.

**Why no pop-out (yet)**
- While a run is live, the rest of the app is already locked: `calibrating` disables the stage switches and LIVE LAYERS. So moving the whole window to the second display, with the DLC tab selected, gives the same view.
- A tear-off would need a second ImGui context, swap chain and input path, since 1.92.9b has no viewports.
- Revisit if the owner wants the pipeline and the run side by side. The tab's body should then be drawable into any window (one `DrawDlcBody(snap, vs, rect)`), so a pop-out would cost only the window.

**Why Python keeps the fold**
- `state.py` and `colorimetry.py` are about 1.9 k lines of judged logic: liveness thresholds, ETA, per-mode ΔE metric (ITP for HDR, 2000 for SDR), stage continuity, out-of-gamut marks.
- C++ has no ΔE2000 or ICtCp. Two folds would drift.
- C++ is a **dumb renderer** of a snapshot file, the same contract the browser has today ("dumb browser, precomputed Python-side").

**What happens to the browser dashboard**
- **Phases A–B:** it keeps working. The tab has a CHARTS ↗ link that opens it.
- **After phase C:** the owner checks the tab against the browser on a real run. If they match, the live page is retired.
- `state.py` / `colorimetry.py` / `report.py` stay; they become the publisher (§6) and the HTML report.

---

## 5. D2: DLC with no LLM

**The law today** (`DLC/CLAUDE.md`, "DESIGN LAW"):
- DLC is scripts tied together by a spine that **the LLM adjudicates**, with no headless or unattended hardware run.
- Anything that isn't a 100 % deterministic yes/no goes to the LLM **or is raised to the user**.
- Code never auto-accepts.
- Check-ins are non-blocking evidence packets that **someone must consume**.

**The parked v3 plan** (`fable-audit-roadmap.md` §8) builds on the fact that
`AdjudicationRequest` is a form (key / question / options / recommendation / digest),
not a prompt. Anything can fill it in. It names three tiers:

1. **Attended:** the user decides in the UI.
2. **Policy:** benign seams are auto-accepted under user-visible rules.
3. **Unattended (LLM):** the night-shift operator.

**Recommendation: tiers 1 and 3; not 2.**
- **Attended** keeps the law's intent: a judge decides every non-trivial question; the judge is the user instead of Claude.
- **Policy** would have code accept judgements with nobody watching. The law forbids that.
  - Today's `--supervised` is allowed only because the LLM sees every auto-accepted packet and can veto it (fable Phase 8, Task #1).
  - Without an LLM, nobody would see them.

**Why yes at all**
- 3.0 ships to people who won't have Claude Code. Requiring an LLM subscription on top of Python + Argyll + a meter shrinks the audience to almost no one.
- The v2 pivot already moved every mechanic into the scripted core. The LLM judges seams and check-ins and writes the closing analysis.
- The first two of those can be put in front of a person.

**What the LLM does today, and what replaces it in attended mode**

| The LLM does | Attended replacement |
|---|---|
| Front door: intent → flow, flags, bit depth | Flow buttons: CALIBRATE (`full`) · VERIFY (`verify-only`) · METER CORRECTION (`build-correction`) · CHARACTERIZE. `mhc-only` / `3dlut-only` / `refine-mhc` / `grayscale-wb` go behind MORE. Values come from the profile and preflight; advanced flags stay CLI-only |
| Bring-up: daemon on the right monitor, meter port, profile YAML | DesktopLUT launches the daemon + run **de-elevated**. A setup wizard writes the profile (phase E). Until then, attended needs an existing profile |
| Adjudicates seams on the digest | Decision card: question, the core's recommendation as the primary button, evidence readouts, digest behind ⓘ, checklist for physical steps. **Every seam waits** |
| Judges check-ins, cancels on a real problem | The user gets the same packets in FEED. A packet with flagged evidence (warnings, re-reads, worst ΔE above the stage's bound) also raises a tray alert. The run never pauses for a check-in (law). The user's lever is PAUSE / CANCEL, the same as the LLM's. Audit operator-guide §8 for check-in judgements that need context the packet doesn't show, and add that context to the packet |
| Recovery (relaunch at link depth, restart the daemon…) | The seam's options carry the fix ("RESTART AT 10-BIT"), run by DesktopLUT |
| Closing display analysis (prose in `report.json`) | Numbers only; the slot stays empty |

**The cost is more interruptions.**
- Claude judges "ΔE high, but that's the panel limit" without asking. A user has to read the card.
- The early preflight seams come in a burst, so the card stack is cleared in one sitting.
- `brightness:*` and `verify:accept` need the user there anyway.

**Rules, in both modes**
- **One driver per run**, recorded in `active.json` (`driver: claude | desktoplut | cli`).
- The tab **decides only runs DesktopLUT launched**. For a Claude run it shows the same card read-only, marked CLAUDE.
- TAKE OVER, deciding a Claude run from the GUI, is possible once argv is recorded (§6), but not in the first version: two judges racing one seam is worse than one waiting.
- PAUSE and CANCEL work on **any** run (they go through `control.json`).
- Claude can post one-line notes to the spine (`Ev.note`, via a small `python -m dlc.note` CLI). They show in the tab's feed, so a user watching a Claude run sees what it is thinking without the terminal.

**Risk.** In attended mode the user is the judge, so the card must show enough to
judge. That is the tab's main design job (§7, "Seam").

**If D2 is yes, the law text changes too:**
- `DLC/CLAUDE.md` "DESIGN LAW";
- `AGENTS.md` and `operator-guide.md` §1.

New wording: *"every run has a judge throughout: Claude or the attended user; code never accepts a judgement."*

---

## 6. Data contract: DLC → DesktopLUT (files only, no HTTP)

| File / change | Content | Writer |
|---|---|---|
| `runs/active.json` **+ fields** | `driver`, `pid`, `display` (profile name), `hardware_id`, `mode`, `monitor`, `started`, `state` (`running` / `paused_seam` / `done` / `failed` / `cancelled`) | `calibrate.py` (at start, at a seam, at exit) |
| `runs/<id>/live/state.json` **new** | What `/api/snapshot` returns minus the backlog: header, phase / stage / stepper, progress, timing / ETA, liveness, live patch, ΔE summary, flags, **pending seam packet**, `schema`, `seq`. Atomic, ≤ 4 Hz, only on change | Publisher thread in the run (below) |
| `runs/<id>/live/charts.json` **new** | What `/api/charts` returns. Every ~3 s while measuring, and at stage boundaries | Same |
| Final snapshot | At exit, both files written once more. That **is** the run's record data for the record view | Same |
| Seam packet on the spine | A paused seam carries `recommendation`, `digest`, `checklist` and option labels, as `auto_accepted` already does | `_decide` |
| `manifest.json` **+ `launch.argv`** | The exact argv, so any resumer (GUI, LLM, human) can relaunch with `--run --decide` | `calibrate.main` |
| `patch_read` **+ `dE`** | Fixes `check_in.evidence.max_dE` = null | measure loop / probe reads |
| `control.json` | Unchanged; the GUI writes it atomically (temp + `MoveFileEx`). Fix the dashboard's plain `write_text` too | GUI / CLI / dashboard |

**Publisher rules**
- It reuses `dashboard/state.py` fed straight from `RunLog`, so it doesn't tail its own file.
- It runs on a daemon thread. Every exception is swallowed and logged once, and `--no-live-state` turns it off.
- **A viewer can never touch a run.**
- The dashboard server can keep running on the same fold until it retires.

**C++ side**
- A watcher on `runs/active.json` (directory change notification, 2 s stat fallback). It runs **even when the window is hidden**, so seams can notify through the tray.
- While a run is live, `state.json` is re-read on change and `charts.json` lazily.
- The scanner's 60 s rescan stays for the record.
- **Liveness of the chain itself:**
  - `pid` dead without `state: done` → FAILED (no `run_done`);
  - `state.json` stale while the pid is alive → NO DATA (the publisher died), not STALLED.
- **Display matching:** use `hardware_id` and the existing `MatchDisplay`. Fall back to the monitor index, which a TV powering on mid-run can retarget (generalization audit F1).
- All reads are tolerant: unknown `schema` → show header and progress only.

---

## 7. The tab

**Frame**
- The tab reuses the **display sidebar**. Each row shows DLC facts: ΔE + age, RECAL, and a **MEASURING** light on the run's display.
- Body = the selected display + mode (HDR / SDR segment, as on Pipeline). A run starting selects its display.
- **Run strip:** a fixed row at the top of the body, always reserved. When idle: `NO RUN · LAST 2026-10-03 · full`. When live:
  - light: live / slow / stalled / paused / failed
  - FLOW · STAGE k/N · progress bar · `182/309` · ETA · driver CLAUDE / YOU
  - PAUSE · CANCEL
- **Stepper:** the run's `stage_plan` drawn with the pixel-path **node grammar**:
  - done = filled light;
  - current = selected (inverted);
  - failed = fault;
  - skipped / replayed = ring.
- **Right column** (300 px, like MEASURED), always reserved:
  - **SEAM** card when one is pending; otherwise **FEED** (check-ins, anomalies, notes, decisions; digest tier only);
  - **CALIBRATE** when idle (readiness + flow buttons, phase D).
- **Main column:**
  - readouts row (AVG / P95 / MAX / WHITE / GRAY / PATCHES, plus the live patch when live);
  - **2 × 2 chart tiles**. Each tile has a picker for any of the 11 charts; the defaults follow the stage:
    - measure: CIE · tone · RGB balance · ΔE ECDF
    - 3D-LUT build: convergence replaces ECDF
    - preheat: channel drift replaces tone

**As built (2026-11-12):** the run picker always offers **PANEL**: what DLC has measured about the display (its DIP record from `dip_store.json`), read-only — the headline numbers and two charts on the left, a card on the right (record, KNOWN / NOT MEASURED rows per measurement, REFRESH TRIM for HDR, START). A running probe flow (`peak-window`, `refresh-response`) draws its own chart over the chart area. `ui_dlc.cpp`; shots `dlcpanel*` / `dlcprobe*`.

**States** (none moves another element)
- **Not set up:** `DLC NOT FOUND` + SETTINGS (D3). **[As built 2026-11-12: the SET UP DLC panel** (`ui_dlc.cpp` `SetupPanel`; every path, command and URL in `src/dlc/dlc_setup.h`, checked against the repo by `tests/test_dlc.cpp`): DLC is not in the release zip, so SET UP WITH YOUR ASSISTANT copies a request for the user's coding agent, GUIDE opens the public README (as the user, `OpenUrlAsUser`, never elevated), and a user who has DLC points DesktopLUT at its folder. A configured folder that is not there shows as FOLDER NOT FOUND (fault light).]
- **Idle / record:**
  - run picker (newest first, ON SCREEN mark);
  - record readouts and charts;
  - REPORT (opens `report.html`), FOLDER.
- **Live:** strip + stepper + live patch + charts + FEED.
- **Seam:**
  - Card title = seam name + amber light, then the question line.
  - Evidence readouts, e.g. `WHITE 152.3 · TARGET 120 ±5`.
  - Checklist for physical steps; Continue enables when ticked.
  - Options: the recommendation as the primary button; ABORT always last.
  - ⓘ opens the digest.
  - For a Claude run: read-only, marked CLAUDE.
- **Done:**
  - verdict vs targets (green / amber);
  - before → after (`raw 3.42 → 0.31`);
  - APPLIED / REVERTED;
  - then the record view with this run selected.
- **Failed / no data:** the last state stays frozen, with a FAILED / NO DATA light and the last error line.

**Copy and look**
- Labels and numbers only; explanations in tooltips.
- Dark is the reference theme. Gray and Light get the parity pass.
- A new `ui shots` entry for each state, plus a narrow one.

**Measured-display guard**
- If the DesktopLUT window sits on the run's display (and there is another display), the strip shows amber `ON MEASURED DISPLAY` and a MOVE button that moves the window to the other display.
- Light theme (bright) on the measured display: same warning.
- Chart redraws are capped at the snapshot rate, so the window is quiet anyway.

**Single display**
- At a seam (display parked): tray balloon + taskbar flash. The card waits.
- On resume, the run's own hardware-readiness check covers re-foregrounding the patch window.

**Elsewhere in the app**
- **EVENTS:** digest-tier spine events join as source `DLC` (filterable), so the tab's FEED doesn't have to be a second log.
- **PIPELINE › MEASURED:** gains `RECORD ›`, which opens the DLC tab on that display.
- **Tray:** MEASURING state while a run is live, and the balloon at seams.

---

## 8. Phases

| Phase | Scope | Done when |
|---|---|---|
| **A · contract** (Python) | §6 rows: `active.json` fields, publisher + final snapshot, seam packet, `launch.argv`, `patch_read.dE`, atomic `control.json`, `dlc.note` | Unit tests; a sim run (`--auto`) produces `live/*.json` matching `/api/snapshot`; publisher fault injection leaves the run untouched |
| **B · read-only tab** (C++) | `Page::Dlc`, tab loop generalised, sidebar reuse, run strip, stepper, live patch, FEED, seam card (read-only), PAUSE / CANCEL, idle record from `report.json`, CHARTS ↗ link, active-run watcher, measured-display guard, EVENTS `DLC` source, `ui shots` | Shots in 3 themes; live check on a sim run, then a real verify-only run |
| **C · native charts** | `ui_charts` (move `DrawDiagram` / curve helpers into shared code): CIE + vectors, tone, RGB balance, ΔE ECDF, worst patches, convergence, drift; used by live **and** record | Owner compares tab vs browser on one real run → retire the browser live page |
| **D · attended runs** | Law change (§5), de-elevated launch of daemon + run, flow buttons, live decision cards + `--decide` resume, check-in alerts, tray notifications, checklists, a live white readout at `brightness:*` (needs a DLC "read until told" loop) | A full SDR run by hand with no Claude, every seam answered in the tab |
| **E · setup** | First-run wizard: meter, correction (probe-match), display mapping, target → writes `calibration_profile.yaml` | A fresh machine reaches its first run without editing YAML |

A and B can start now. A is small and needed by both the tab and the dashboard.
D and E are the "no LLM" product and need the owner's go-ahead on D2.

---

## 9. Open points

- **Run without DesktopLUT's window:** the pipe needs DesktopLUT running, but the window may be in the tray. Should a run starting open the window on a non-measured display? (Suggest: no; tray state + balloon only.)
- **HDR runs:** the strip and charts show ITP for HDR and 2000 for SDR, one metric per mode (owner directive).
- **`dip_store.json` / thermal views:** ~~not in the first tab~~ **[2026-11-12: the DIP record is the PANEL view (§7), read through the scan worker's shared read.]** Thermal views are still not in the tab; channel drift covers the live case.
- **Remote viewing** (phone on the LAN) is lost when the browser page retires. It is not a stated need.
- **Report export:** keep `report.html` (Python). The tab's REPORT opens it; no C++ export.
