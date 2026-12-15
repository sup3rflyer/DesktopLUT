# DIP knowledge: a living per-display record of what the panel and the rig are (design note, 2026-11-14)

Local-only design note. Nothing here is built. Code references are to local `main` `6cd742b`.

The owner, 2026-11-14: "DIP is not just a first time profiling data gathering pass. It's a living repository of
display data [...] a 'wiki' for the LLM to see exactly 'hmm that test has a bump at code xx, why is that. ah yes in
the dip I see it's a panel property'."

## 0. The model in three sentences

Beside the DIP's measured sections, each physical display unit gets a **knowledge file** of entries: plain-language
statements about the panel, the rig and unexplained events, each with its conditions, a status, an append-only
evidence list and, where possible, a machine-checkable **signature** and **facets** that flows read. Every seam digest
gets the entries relevant to what it is judging, with a mechanical **match verdict**: an entry *explains* an
observation only when it is measured, seen at least twice, still confirmed, measured under conditions that apply, and
the observation falls inside its signature's bounds; otherwise the digest says "resembles X, differs in ..." or "no
known property". Flows write measured facts and re-observations themselves; any judgement (new entry, status change,
contradiction) is written only by the overseeing LLM, through a seam payload or a validated CLI, and the DLC tab shows
the entries read-only with copy-prompt actions.

---

## 1. What the DIP is today

### 1.1 Store, schema, keying
- `DLC/src/dlc/dip.py`, stdlib only. One JSON file, `dip_store.json`, beside `calibration_profile.yaml`
  (`calibrate.py:12426-12435`), gitignored (`DLC/.gitignore:22`).
- File = `{"schema": 1, "displays": {key: record}}`; `DipStore.save` writes exactly those two keys
  (`dip.py:547-552`). Any other top-level key is lost on the next save.
- Record = `DisplayInstrumentProfile` (`dip.py:289-355`): instrument axis (noise model, floor, read overhead), display
  axis (settle, native white / black / primaries, eotf_undershoot, white_vs_luminance), drift axis (warm-up, thermal
  regime, cold channel, creep, recommended drift threshold / neutral interval), metadata (`made` = staleness clock,
  default 180 days, `dip.py:471-483`). `from_dict` builds each field explicitly (`dip.py:398-435`): **an unknown record
  key is dropped on the next save**.
- Key = `"<display name>:<MODE>"` (`dip.py:357-361`; `calibrate.py:1998-2002`), the name being the profile YAML's
  human label. Lookup `dip_record_for` = mode key, then bare name (`calibrate.py:12438-12449`). Physical identity
  (EDID `hardware_id`, `device_path`, `edid_id` = id + serial) is only stamped **inside** the two optional sections
  (`dip.py:162-164`, `PeakByWindow.identity` `dip.py:243`).
- Optional sections, each with its own schema and date, dropped (noted) when unreadable without dropping the record
  (`dip.py:384-397`):
  - `refresh_response` (`dip.py:152-205`): per rate, per level `RefreshLevel{nits, ratio, u_ln, n, code}` — keyed by
    **`nits`**, `code` "informational" (`dip.py:90-94`).
  - `peak_by_window` (`dip.py:224-286`).
- Real records (read 2026-11-14): `Asus ProArt PA32UCXR:HDR` (made 06-19, refresh_response 10-23),
  `Asus ProArt PA32UCXR:SDR` (06-18), `BenQ PD2700U:SDR` (09-26), `LG OLED C6 42:HDR` (09-02). No record carries
  `peak_by_window` (the 11-14 peak-window run was "PASS (not recorded)", `HW_RUN_RESULT_2026-11-14.md:26`). Every
  `notes` list is empty.

### 1.2 Writers
| writer | what | judgement gate |
|---|---|---|
| characterize, `calibrate.py:4139-4162` | replaces the record; carries `refresh_response` + `peak_by_window` forward (`4153-4158`) | `characterize:review` seam after the write |
| characterize reject, `calibrate.py:10252` | `remove(key)` of the whole record | — |
| peak-window `_record`, `peak_window.py:734-743` | sets `peak_by_window` | `record` choice at its seam (`peak_window.py:700-701`) |
| `python -m dlc.refresh_trim record`, `refresh_trim.py:657-672` | sets `refresh_response`; refuses verify runs (`:630`) | the LLM runs the command |
| test fixture writer, `refresh_verify.py:582` | simulation only | — |

**Defect found while reading:** a *rejected re-characterization* deletes the record it just wrote
(`calibrate.py:10252`), and that record holds the probe sections carried from the prior record (`4156-4158`): one
rejected re-characterize loses `refresh_response` and `peak_by_window`. Fix = restore the prior record, not remove
(stage S0 below).

No write is locked: every writer does load → modify → `atomic_write_text` (`paths.py:10`); two concurrent writers lose
one update.

### 1.3 Readers
- Python: the measure loop's read policy (`measure_loop.py:984, 1790, 2049-2090, 2341`), loop config
  (`calibrate.py:2010`), HDR target (`hdr_target.py:297`), preflight tells, content score (`content_score.py:757-769`),
  FALD profile (`stages/fald_profile.py:982`), peak-window CLI (`peak_window.py:799`).
- C++ (read-only, "DesktopLUT never writes the DIP", `src/dlc/dlc_data.h:139-140`): `ReadDipStore` caps the file at
  4 MB (`src/dlc/dlc_scan.cpp:19, 155`) and hashes it; a changed hash makes the refresh trim resolve every display
  again (`src/dlc/dlc_scan.h:57-59`). `ParseDipStore` (`src/dlc/dlc_data.cpp:741-767`) mirrors DLC's drop rules;
  `refresh_trim.cpp` reads `refresh_response` (`src/refresh_trim.h:9-10`). `DipRecordFor` matches the DLC name, with
  the section's hardware id as tie-breaker (`src/dlc/dlc_join.h:79-91`).
- DLC tab, PANEL view: the record's numbers, the ABL chart, the refresh rows, and a START row whose only action is
  COPY PROMPT for Claude Code (`src/ui/ui_dlc.cpp:904-907, 1229-1245`).

### 1.4 Tests that pin the schema
`DLC/tests/test_dip.py` (15 tests: round trip, mode keys, dropped-visibly, "written exactly as before" `:195`,
unreadable section dropped `:206`); `test_peak_window.py`, `test_refresh_trim.py`, `test_refresh_probe.py`,
`test_refresh_verify.py`, `test_vrr.py`, `test_calibrate.py`. C++: `tests/test_dlc.cpp`, `tests/test_refresh_trim.cpp`,
`tests/test_refresh_trim_owner.cpp`, on `tests/fixtures/dip_store_probes.json` **generated from DLC's own code** by
`tests/fixtures/gen_dip_probes.py` (`:1-12`, `--check` after a format change).

### 1.5 Where display knowledge lives outside the DIP
| place | example | fate |
|---|---|---|
| profile YAML `quirks` (`calibration_profile.py:172, 205-243`) | `temperamental_channel: blue  # mini-LED blue drifts` (yaml :41); C6 "ABL operator note (not consumed by code)" (yaml :106-107) | setup + preferences stay; behavioural notes become entries; code keeps reading quirks unchanged |
| YAML comments | HDR peak "DIP 2026-06-19: native 1835 sustained full-field" (yaml :134) | target choice stays; the panel fact is an entry |
| constants in flows | `viewing_thermal.LoadLaw` defaults = the PA32UCXR fit, τ 25 min, exponent 0.7, applied to every panel (`viewing_thermal.py:146-154`); read-time model of the PA32 + i1D3 (`:134-143`); touch-up time basis "measured on one display" (`patch_sets.py:596-618`) | defaults stay as labelled fallbacks; a measured per-unit facet overrides them (stage S4) |
| code comments | the code-153 feature (`grayscale_wb.py:256-260`) | stays (it explains the code); the panel fact goes into an entry |
| docs | refresh effect per channel (`docs/refresh-trim-design.md:28-31`); thermal model (`docs/viewing-thermal-state.md:7-10`) | design history stays; facts are copied into entries with the doc as evidence |
| results / scratch | `dense153/README.md`; `results/pq_modes_2026-10-16/RESULT.md` | evidence: entries point at them (path + sha256) |
| coordinator memory | the 1469-nit evening (`project_hw_batch_2026-10.md:19`); "+1 % / dx -0.003 after HDR" (`reference_unattended_hw_run.md:44`) | invisible to a user's LLM: becomes entries |

---

## 2. Data model (A)

### 2.1 Where it lives — chosen: one file per physical unit, beside the DIP, not inside it
`<profile dir>/dip_knowledge/<unit_id>.json` + a generated `<unit_id>.md`; gitignored like `dip_store.json`.

Why not inside `dip_store.json`:
1. Records are keyed per **mode**; most findings are per **unit** with the mode as a condition (the sawtooth is an SDR
   observation, its HDR presence is unknown).
2. Records are **replaced** by characterize and **deleted** on rejection (`calibrate.py:4162, 10252`); an append-only
   history cannot live in an object with that life cycle.
3. Python drops unknown record keys and top-level keys on save (§1.1): every existing writer would need changing first.
4. The C++ reader caps the file at 4 MB and every change re-resolves the refresh trim (§1.3); evidence lists growing
   in that file would churn the trim and eventually cross the cap.
5. A per-unit file is what a user's LLM can open and read whole.

`unit_id` = `edid_id` when its serial is non-zero (`"AUS322A-335544320"`), else `hardware_id + "~" +` the first 8 hex
of sha1(device_path). The file lists `aliases`: DLC display names, device paths and EDID ids it has been seen under.
Resolution at run time: `probe_kit.monitor_entry(cal)` (`probe_kit.py:199`) gives the live identity → unit file;
offline (CLI): `--display "<DLC name>"` through `aliases`. A panel swap is a new EDID serial, hence a new file.

Model-level priors: `dip_knowledge/models/<hardware_id>.json` holds only **pointers** to unit entries marked
`transferable: "candidate"` (§5.7). It never holds facts of its own.

### 2.2 File shape
```json
{
  "schema": 1,
  "rev": 17,
  "unit_id": "AUS322A-335544320",
  "identity": {"hardware_id": "AUS322A", "edid_id": "AUS322A-335544320",
               "device_paths": ["\\\\?\\DISPLAY#AUS322A#5&14ca04b&2&UID4353#{e6f07b5f-...}"]},
  "aliases": ["Asus ProArt PA32UCXR"],
  "model": "ASUS ProArt PA32UCXR",
  "panel": {"tech": "QD mini-LED IPS", "zones": null},
  "unit_events": [],
  "entries": [ ... ]
}
```
`unit_events` = things that happened to the unit (firmware update, repair, OSD factory reset, panel service): each
`{date, what, by}`. They mark every older entry `unconfirmed` (§5.2).

### 2.3 Entry
```json
{
  "id": "F-0001",
  "kind": "panel",
  "title": "Full-field SDR grey light is a sawtooth in the 10-bit code; chromaticity flat",
  "statement": "One paragraph an LLM with no project memory can act on: what, where, how big, under what conditions.",
  "scope": {
    "mode": ["SDR"],
    "domain": "sdr_drive_code10",
    "code_range": [118, 190],
    "stimulus": {"pattern": "full field", "area_pct": 100},
    "panel_settings": {"local_dimming": "on (owner's setting)"},
    "refresh_hz": [60],
    "stack": "native",
    "thermal": "warm (>= 1.5 h in the mode)",
    "instrument": "i1D3 (X-Rite i1 DisplayPro)",
    "unknown": ["window instead of full field", "local dimming off", "HDR"]
  },
  "status": "measured",
  "status_history": [{"status": "measured", "date": "2026-11-14", "by": "llm:coordinator", "why": "dense read"}],
  "observations": [
    {"id": "O1", "date": "2026-11-14", "by": "llm:coordinator (ad hoc)", "verdict": "establishes",
     "source": {"kind": "adhoc", "path": "H:/scratch/DesktopLUT/fixes-2026-11-14/dense153/dense153.json",
                "sha256": "..."},
     "conditions": {"stack": "matrix only (base 1D LUT + 3D LUT bypassed)", "refresh_hz": 60},
     "numbers": {"teeth_pct": [2, 4], "period_codes": [4, 12], "max_dev_pct": 4.43, "min_dev_pct": -2.41,
                 "x_span": [0.3139, 0.3149], "y_span": [0.3261, 0.3268], "read_repeat_pct": 0.058},
     "independent": true}
  ],
  "rollup": null,
  "signature": {"type": "code_structure", "...": "..."},
  "facets": {"grey_light_structure": {"...": "..."}},
  "implications": [{"flows": ["build-mhc", "mhc refine", "grayscale-wb"], "text": "..."}],
  "open_questions": [{"q": "...", "test": "...", "owner_action": false}],
  "links": [{"rel": "explained_by?", "id": "F-0002"}],
  "transferable": "no",
  "last_confirmed": "2026-11-14",
  "rev": 3,
  "revisions": [{"rev": 2, "date": "...", "by": "...", "op": "add_observation", "why": "..."}]
}
```
Field rules (enforced by the validator, `dlc/knowledge.py`):
- `id` = kind prefix (`F` panel, `R` rig, `E` event, `H` hypothesis-only mechanism) + 4 digits, never reused, never
  renumbered; cross-file links use `<unit_id>/<id>`.
- `kind` ∈ {panel, rig, event}; `status` ∈ {measured, inferred, hypothesis, refuted, superseded}. *measured* = seen
  directly in readings; *inferred* = follows from measured data by a stated argument (the argument is the statement);
  *hypothesis* = a proposed mechanism or extension, untested; *refuted* = a test contradicted it (kept, so nobody
  re-proposes it); *superseded* = replaced, `links` names the successor. Events are `measured` (it happened) with
  `explained: false` until an entry explains them.
- `title` ≤ 90 characters; `statement` ≤ 1,200 characters, prose, no project jargon without a gloss, numbers with units
  and conditions.
- `scope.unknown` is mandatory where a condition was not tested: it is what stops a full-field fact from excusing a
  window read.
- `observations` append-only; `independent: true` only for a different run **and** session (day or re-placed meter).
  Up to 40 kept in full; older *matching* ones fold into `rollup` `{count, first, last, min/max of each number}`.
  Observations whose verdict is `contradicts` or `refines` are never folded.
- `revisions` append-only; a statement edit keeps the old text in its revision.
- No field may hold a per-code table (validator: no numeric array longer than 16 outside `observations[].numbers`,
  and there only summary statistics; raw tables are evidence files by path + sha256).

### 2.4 Signatures and facets — two things on purpose
- **signature** = how an *observation* is matched (where, quantity, sign, size, shape). Closed set of types, each with
  a matcher in code. An entry without one has `{"type": "none"}`: shown, never able to explain.
- **facet** = what a *flow* reads before or while it runs. Closed set of names, each with a JSON schema and a named
  consumer. A facet is a bound on a property ("light has sub-sampling structure up to a over codes lo..hi"), never a
  correction value.

They overlap for the sawtooth but not in general (the thermal entry's signature needs load history; its facet is a
time constant), and keeping them separate means a flow never "matches" by reading a facet and a matcher never plans.

Initial signature types (each panel-agnostic, parameters from the entry):
| type | parameters | matcher input (observation) |
|---|---|---|
| `code_structure` | domain, code_range, quantity (light / balance), max_abs_dev_pct, period_codes, chroma_dxy_max | local residual of light against a smooth neighbourhood fit (not error vs target), its code(s), its dxy |
| `level_ratio` | condition pair (e.g. rate vs 60 Hz), key (drive_code / light), ratio curve bounds | measured ratio at a code, channel |
| `thermal_offset` | sign per axis, max dx/dy/dY, tau range, load precondition | offset vs a reference, the load history (minutes, band) |
| `session_offset` | max uniform dxy, max spread across levels | per-level dxy of a ladder vs an earlier ladder |
| `quantization` | domain, link bpc, step size per level | residual size, whether a dithering pass was in the path |
| `zero_read` | — | a read at or below the meter floor where light is expected |
| `luminance_cap` | level, stimulus | a flat top / a peak under the expected one |

Initial facet names: `grey_light_structure`, `refresh_response_key`, `thermal_load_law`, `session_offset_bound`,
`link_step`, `sleep_timeouts`.

### 2.5 What must NOT go in (owner's position, kept, with two additions)
1. No code-by-code correction map a later flow could chase. Kept. Refined: raw per-code reads *are* allowed as
   **evidence files** (path + hash), because an LLM must be able to inspect a tooth; they are never a facet.
2. No calibration results (dE scores, solved curves, installed cubes): they belong to `report.json` / the stack registry.
3. Nothing that belongs to a specific installed calibration (the code-153 base-LUT bump is a calibration artefact; the
   sawtooth that caused it is the panel entry).
4. Added: **no defects of DesktopLUT or DLC** — e.g. "FALD on + PANEL CLOCK makes 47.952/50 Hz 0.2-0.75 % brighter"
   (`audit/2026-11-12/FIXES_2026-11-14.md:29-31`) is a software bug, not a panel property; it goes to the audit
   tracker. An entry may name it only in `scope` ("measured with FALD layer off or LED lag off").
5. Added: **no generic truths** ("a sleeping display reads 0") unless this rig adds something specific (its timeouts).
   Generic rules belong in code (the spot probes' floor-read stop) and the operator guide.
6. Owner preferences (targets, observer choice) stay in the profile YAML.

### 2.6 Size and readability
- Soft limit 256 KB per unit file, hard 1 MB (the validator refuses a write above it). At most 60 entries with status
  measured / inferred / hypothesis; beyond that a new entry must supersede or merge one.
- JSON with indent 2, entries sorted by id, prose fields as single strings. The `.md` view is regenerated after every
  write (header: "generated from <file> rev N, do not edit") and is what a person or LLM reads first.

---

## 3. Write paths (B)

All writes go through `dlc/knowledge.py` `KnowledgeStore`: load → validate the op → apply → validate the file → write
under a lock (`<file>.lock`, created with O_EXCL, holding pid + time; a lock older than 60 s whose pid is gone is
broken) and a compare-and-swap on `rev` (a write whose base `rev` is not the file's reloads and re-applies once, then
refuses). Ops (closed set): `create_entry`, `add_observation`, `set_status`, `edit_statement`, `add_link`,
`add_open_question`, `close_open_question`, `set_facet`, `set_signature`, `add_unit_event`, `mark_transferable`.
Every op carries `by` (`flow:<name>`, `llm:<who>`, `owner`) and `why`.

What may be written without a judge (the design law's "mechanical facts"):
- `add_observation` with verdict `matches` **when the matcher returned `explained`** for that entry. It never changes
  status, statement, signature or facets. It is listed in the run's `run_done` digest ("re-observed F-0001: teeth
  3.1 %, within its bounds").
- Nothing else. A new entry, a contradiction, a status change, a facet change is a judgement.

### 3.1 Probe flows that write structured sections
Unchanged: `peak_by_window` (record seam) and `refresh_response` (`refresh_trim record`). Added: at their record seams
the matcher compares the new section with the previous one and with entries; the digest proposes `add_observation`
ops (e.g. "refresh response 11-14 within 0.13 pp of 10-23 → F-0003 matches"), applied when the LLM's decision payload
includes them. The grey-structure probe (§6.4) writes facets + observations, not a DIP section.

### 3.2 Any flow seeing something outside expectation
The anomaly rides on the seam that already surfaces it (no new pausing seam): the digest's `panel_knowledge` block
(§4.1) carries the verdicts and, for a `resembles` or `none` verdict, a **proposed op** (`add_observation` with
verdict `contradicts` to the resembled entry, or a `create_entry` skeleton with status `hypothesis`, its numbers and
evidence paths filled). The LLM answers the seam with `Decision.payload = {"knowledge": [ops]}` (payload exists,
`adjudication.py:118-120`); `knowledge.validate_ops` checks them against the schema and bounds before applying — the
`patch_evidence` pattern the request contract already names (`adjudication.py:147-150`). An empty list is a valid
answer. Check-ins (non-blocking) carry the same block without proposals; the LLM may write through the CLI at any time.

### 3.3 Ad-hoc investigations (an LLM outside a flow)
`python -m dlc.knowledge` (dependency-free, like `dip.py`):
- `show --display NAME [--mode SDR] [--id F-0001]` — the rendered view.
- `add --display NAME --file entry.json` / `amend --display NAME --file ops.json` — validated; the LLM writes the JSON
  with its file tool (no inline scripts). Evidence paths must exist; the CLI stores their sha256.
- `match --display NAME --file observation.json` — dry run: which entries explain / resemble it.
- `validate`, `render`.
Refuses: unknown keys, missing `scope.unknown` on a measured entry, a measured entry without numbers, two measured
entries with the same signature type and overlapping scope unless one `refines` or `supersedes` the other.

### 3.4 Re-observation
Matches append (automatic, §3); contradictions append (judged). Drift of a property's numbers shows in `rollup` and is
rendered as a trend line ("teeth 2-4 % (11-14) → 1.5-3 % (2027-02)"). A contradiction never edits the entry; the
LLM decides whether to `set_status` (refuted / superseded) or narrow `scope`.

### 3.5 Characterize
Findings are in another file: characterize's replace and remove (`calibrate.py:4162, 10252`) cannot touch them. Its
review seam gets the `panel_knowledge` block; changes larger than the rig's session offset (e.g. native white moved
0.004 in x) are proposed as observations to the thermal / session entries or as a new entry.

### 3.6 End user (GUI or automatic)
- DesktopLUT stays read-only on DLC data (`dlc_data.h:139-140`).
- DLC tab, PANEL view: a KNOWN PROPERTIES group (terse: title, status, "seen 4×, last 11-14"; statement in the tooltip),
  amber when `unconfirmed`. Same layout reserve rule as the card's other rows (no layout shift).
- Actions are copy-prompts, like the existing START row (`ui_dlc.cpp:1237-1243`): "Re-check this property"
  (runs the probe that confirms it), "I changed something on this display" (firmware, service, OSD reset → a
  `unit_event`), "This looks wrong" (asks the LLM to review the entry against its evidence).
- Automatic: flows re-observe and append matches; nothing needs the user.

---

## 4. Read paths (C)

### 4.1 At every seam
One place: `Calibration.adjudicate` (`calibrate.py:1156-1212`) replaces `request.digest` with
`{**digest, "panel_knowledge": attach(context)}` before the adjudicator is asked (the request is frozen: built with
`dataclasses.replace`; the key is unchanged, so resume replay is unaffected). The same block goes into check-ins
(`checkin.checkin_digest`, `checkin.py:159`). The envelope test
(`test_every_seam_request_on_clean_runs_is_envelope_coherent`, `tests/test_calibrate.py`) must keep passing.

Flows declare what they are judging in `digest["observation_context"]`:
```json
{"mode": "SDR", "domain": "sdr_drive_code10", "codes": [130, 179], "levels_nits": [1.2, 2.6],
 "stimulus": {"area_pct": 100}, "stack": "as_viewed", "refresh_hz": 60, "instrument": "i1D3",
 "thermal": {"minutes_in_mode": 95, "recent_load_band": 0.03},
 "observations": [{"code": 148, "quantity": "light", "dev_pct": -7.6, "dxy": [0.0021, -0.0053],
                   "sigma_pct": 0.3, "reference": "local fit of before-reads"}]}
```
A seam without one gets the unit's entries as titles only.

**Relevant** (mechanical): not refuted/superseded (a refuted entry is shown only when it would have matched: "you
might think F-0007; it was refuted 2027-01-02"); mode overlaps; the entry's code / level range overlaps the context's,
widened by one signature period; rig entries whose instrument / link matches. Order: verdict, then status, then
`last_confirmed`. At most 8 entries in full, the rest as one-line titles, plus the path of the `.md` view.

**Verdict per observation × entry** (`knowledge.match`):
- `explained` — entry eligible (status measured; ≥ 2 independent observations; not unconfirmed; every `scope`
  condition stated equals or contains the context's, none of the context's conditions is in `scope.unknown`) **and**
  every signature bound holds with slack `2 σ_obs`, σ_obs from the observing flow's own repeatability, no other slack.
- `consistent_with_hypothesis` — the same test passes against a hypothesis / inferred / single-observation entry.
  Never treated as an explanation.
- `resembles` — the quantity and range match but at least one bound or condition fails; the digest lists each
  difference ("size 7.6 % > max tooth 4.43 % + 0.6"; "dy -0.0053 while F-0001 says chromaticity flat ≤ 0.001";
  "stimulus window, entry measured full field only").
- `ambiguous` — two entries explain with different implications: never an explanation.
- `none` — "no known property".

Through a stack: `code_structure` lives in the **drive** domain. The flow converts wire codes to drive codes through
the installed base 1D LUT when it knows it (the stack registry); when it does not, the verdict is capped at
`resembles` with "stack remaps drive codes".

Excuse power is never a gate: `explained` changes no recommendation by itself. It is evidence for the LLM, which still
decides.

### 4.2 Flows reading facets before they start
A flow reads only facets, through `knowledge.facet(unit, name, mode)` returning the value **and** the entry id,
status and eligibility. Planning choices that a facet changes are stated at the flow's plan seam with the entry cited;
a facet from an ineligible entry (hypothesis, unconfirmed) may only *add* reads or caution, never relax a tolerance.

### 4.3 Verify scoring
The gate stays on raw numbers. The verify digest adds per patch `known_structure: "F-0001"` when the patch's light
residual is `explained`, and a second summary "light error beyond known panel structure". Whether the gate may ever
use the second summary is an owner question (§9 Q1).

### 4.4 Browsing
`<unit_id>.md`: identity and aliases; open questions first (what is owed); then panel, rig, events; each entry =
title, status line, statement, scope with unknowns, evidence table, implications, links; refuted entries at the end.
Generated by `knowledge.render`, written on every write, and printed by `show`. `SKILL.md` and `docs/operator-guide.md`
tell the LLM to read it before judging any anomaly on that display.

---

## 5. Failure modes and guards (D)

1. **A wrong entry excusing a real regression.** `explained` needs measured + ≥ 2 independent observations + all
   conditions + signature bounds including chromaticity; it never alters a gate or a recommendation (§4.1, §4.3).
   Today's case as the test: grayscale-wb's code 148 at -7.6 % light, dy -0.0053 (`HW_RUN_RESULT_2026-11-14.md:44-47`)
   is `resembles F-0001` (too large, chromaticity moved) → a real defect, which it was. The base-LUT bump at 152-154
   (+4.2 %, y 0.3295-0.3308) also only `resembles` (chromaticity) — correct in hindsight.
2. **Stale entries** (firmware, panel swap, ageing). Swap = new EDID serial = new file. Firmware / service / OSD reset
   = a `unit_event`; every entry whose `last_confirmed` precedes it becomes `unconfirmed` (loses excuse power, still
   shown) until re-observed. Ageing: an entry not re-observed for the DIP's own clock (`max_age_days`, default 180,
   `dip.py:471-483`) is `unconfirmed` too. Re-observations carry the numbers, so slow change shows as a trend.
3. **Conflicting entries.** Write-time: same signature type + overlapping scope needs an explicit link. Read-time:
   `ambiguous`.
4. **Conditions that do not apply.** `scope` + `scope.unknown`; a context condition missing from the entry or listed
   unknown caps the verdict at `resembles`.
5. **Noise pile-up.** 60-entry cap; hypotheses with no observation and no open test for 90 days render as "dormant"
   (still kept); observation rollups; the digest shows ≤ 8 entries.
6. **A user's LLM writing a confident wrong entry.** Evidence paths must exist and are hashed; numbers required; a
   single observation cannot explain; provenance `by` is shown; the "This looks wrong" prompt; an entry's excuse
   power can be removed by one `set_status` with a reason. Whether the owner wants a GUI confirmation before an
   entry gains excuse power: §9 Q3.
7. **Two units of one model.** Knowledge is unit-level. `mark_transferable` puts a pointer in
   `models/<hardware_id>.json`; on another unit of that model the digest shows "on unit X of this model F-0001 was
   measured; NOT measured here" — verdict at most `consistent_with_hypothesis`, and the probe planner may prioritise
   checking it. No transfer across models. Signature types are panel-agnostic (parameters, not PA32 numbers), so the
   simulated panel zoo (`feedback_adaptive_not_overfit`) is the test bed for matchers: each type is tested on panels
   with and without the property.
8. **Lost update / corrupt file.** Lock + `rev` CAS; a file that fails validation is never overwritten (as
   `refresh_trim.record_response` does for a corrupt DIP, `refresh_trim.py:664-665`); the loader tolerates a missing
   file (no knowledge = no attachment, never a gate).

---

## 6. Interaction with work in flight (E)

### 6.1 Base 1D LUT build (sampling adequacy from held-out raw greys; in another agent's hands)
- Reads `grey_light_structure` for the mode. Eligible facet: its held-out light tolerance uses
  `max(in-run structure estimate, facet bound)` and its plan seam says "panel structure F-0001: light corrected as a
  trend, balance per grey". No facet or ineligible facet: exactly the in-run behaviour it is being designed with
  (defaults unchanged where the response is resolved). Its own in-run estimate is never replaced by the facet, only
  joined, so a wrong facet cannot loosen it below what the run measured.
- Writes: at `build-install-mhc:holdout` its held-out residual summary (light rms, worst, balance rms, codes) as an
  observation proposal against F-0001 (`matches` automatically when `explained`).
- Does not duplicate the probe: the in-run check asks "is this ramp resolved enough for this build" (≤ 96 reads); the
  probe asks "what is the panel's structure, under which conditions", once per unit and when unconfirmed.

### 6.2 grayscale-wb (merged, `grayscale_wb.py`, its part of `calibrate.py`)
- `judge_held_out` already separates `uncommanded_light` (`grayscale_wb.py:821-825, 949`; read at
  `calibrate.py:8513`). Each item becomes an observation in `observation_context`; the digest shows its verdict.
- `grayscale-wb:node-outlier` (`calibrate.py:7521`): the outlier node's code and departures against F-0001 (shape of
  the digest line: "node 12 at code 153 is inside F-0001's range; its light departure is / is not within the tooth
  bound; its balance departure is / is not within the flat-chromaticity bound").
- `grayscale-wb:light-trend` (`calibrate.py:7371`): the facet tells the LLM that per-node light is unresolvable on this
  panel, which agrees with the module's own "light only where both sides share it" rule.
- Writes: proposals only.

### 6.3 Refresh-trim verify (`refresh_verify.py`) and refresh-response
- Verify computes the link step itself (`refresh_verify.py:19-22`); R-0002 is for the LLM (a 0.5 % miss in `mhc_only`
  is a link step, not the trim). It reads `refresh_response_key`: an entry saying the response follows the drive code
  makes a saturated-patch check meaningful at the grey's code. Verify never records a response
  (`refresh_verify.py:29-30`); it may propose observations about the panel only — a trim failure is a software matter
  (§2.5 item 4).
- Refresh-response record: re-observation of F-0003 (§3.1).

### 6.4 The grey-structure probe (`--flow grey-structure`, new; measures, never builds or applies)
- **State**: native panel (clear-native like characterize, `calibrate.py:10242`): identity MHC, no 3D LUT, no viewing
  layers; the DIP's warm-up / preheat first; drift references every `recommended_neutral_interval` reads.
- **Pass 1, coarse** (SDR 10-bit): every 4 codes over the range where the meter is above its floor up to 400, every 16
  above. On the PA32 ≈ 85 + 39 reads; with the PA32 + i1D3 read-time model (`viewing_thermal.py:134-143`) ≈ 15 min.
- **Pass 2, adaptive dense**: every code across each span whose local residual exceeds `z × read σ` (z by the family
  rule grayscale-wb uses, `grayscale_wb.py:269-271`), read twice in opposite order (repeat = the tooth must reproduce
  within `z σ √2`; order reversal separates drift). Stop per span when the period and the amplitude bound no longer
  move by more than the perceptibility floor (`docs/practical-thresholds.md`). ≈ 30-60 reads per span.
- **Pass 3, conditions** (only where pass 2 found structure, one span): (a) the same dense codes in a 10 % window,
  meter registered at the window centre — decides code vs full-field backlight state; (b) local dimming off — an
  owner action at the monitor, asked at a seam with consent and the OSD state recorded; (c) HDR over the PQ codes
  covering the same light, when the unit's HDR record exists.
- **Output**: raw reads in the run folder (evidence); per span a summary (rms, max |dev|, period range, chroma span,
  repeat agreement); facet `grey_light_structure` per mode and stimulus; observations on F-0001 / F-0002. A panel with
  no structure gets an entry too: "grey light smooth within ±0.3 % over 40-400 at 4-code density" — a measured
  absence is knowledge (a BenQ-like panel then never pays densify reads).
- Record seam (`grey-structure:record`) with the proposed ops; nothing written without it.

---

## 7. The first entries (F) — PA32UCXR, unit `AUS322A-335544320`

Abbreviated only where marked `...` (hashes, repeated fields).

```json
{"id": "F-0001", "kind": "panel",
 "title": "Full-field SDR grey light is a sawtooth in the 10-bit code; chromaticity flat",
 "statement": "With the panel's own local dimming on (the owner's setting) and a full-field grey in SDR, the light does not rise smoothly with the 10-bit drive code: over codes 118-190 it rises about 3 % per 2 codes as a 2.3 gamma predicts, then stalls or falls at some boundaries (148->150 +0.2 %, 160->162 -0.5 %, 164->166 +0.2 %). Teeth are 2-4 % high and 4-12 codes apart; against a smooth power law the light sits between -2.4 % and +4.4 %. Chromaticity does not follow the teeth (x 0.3139-0.3149, y 0.3261-0.3268 across them). A single grey read samples one phase of the sawtooth: a per-code LIGHT correction from it is wrong a few codes away by up to a tooth; a per-code CHROMATICITY correction is sound. Coarse raw ramps since June show the same structure as ~0.9 % level-to-level light wiggle over the whole ramp.",
 "scope": {"mode": ["SDR"], "domain": "sdr_drive_code10", "code_range": [118, 190],
           "stimulus": {"pattern": "full field", "area_pct": 100}, "panel_settings": {"local_dimming": "on"},
           "refresh_hz": [60], "stack": "native", "thermal": "about 1.5 h in SDR", "instrument": "i1D3",
           "unknown": ["window instead of full field", "local dimming off", "HDR", "codes outside 118-190 at 1-2 code density"]},
 "status": "measured",
 "observations": [
  {"id": "O1", "date": "2026-06-18", "verdict": "consistent", "independent": true,
   "source": {"kind": "raw ramp", "path": "runs/... 2026-06-18 raw"}, "numbers": {"ratio_to_g2.2": {"132": 0.880, "165": 0.874, "198": 0.940}}},
  {"id": "O2", "date": "2026-06-24", "verdict": "consistent", "independent": true,
   "source": {"kind": "raw ramp, 56 greys"}, "numbers": {"ratio_to_g2.2": {"152": 0.912, "157": 0.928, "174": 0.915}}},
  {"id": "O3", "date": "2026-09-25", "verdict": "consistent", "independent": true,
   "source": {"kind": "raw ramp", "path": "runs/20260925_133655_568357_sdr_asus_proart_pa32ucxr/measurements/raw.ti3"},
   "numbers": {"157_vs_trend_pct": 1.0, "165_vs_trend_pct": -4.5, "loo_light_structure_pct": 0.92, "read_repeat_pct": 0.058}},
  {"id": "O4", "date": "2026-11-14", "verdict": "establishes", "independent": true,
   "source": {"kind": "adhoc dense read, every 2 codes + 152-154", "path": "H:/scratch/DesktopLUT/fixes-2026-11-14/dense153/dense153.json", "sha256": "..."},
   "conditions": {"stack": "matrix only (base 1D LUT and 3D LUT bypassed); base-out with 3D LUT agrees within 0.2 %"},
   "numbers": {"teeth_pct": [2, 4], "period_codes": [4, 12], "dev_pct": [-2.41, 4.43], "x_span": [0.3139, 0.3149], "y_span": [0.3261, 0.3268]}}],
 "signature": {"type": "code_structure", "domain": "sdr_drive_code10", "code_range": [118, 190],
               "quantity": "light", "max_abs_dev_pct": 4.43, "period_codes": [4, 12], "chroma_dxy_max": 0.001},
 "facets": {"grey_light_structure": {"mode": "SDR", "stimulus_area_pct": 100, "code_range": [118, 190],
            "max_abs_dev_pct": 4.43, "rms_coarse_pct": 0.92, "period_codes": [4, 12], "balance": "flat"}},
 "implications": [
  {"flows": ["build-mhc (SDR base)", "mhc refine", "grayscale-wb"], "text": "Correct light as a trend, never per node; correct balance per grey. Two raw greys a few codes apart on opposite tooth phases make a steep segment in a piecewise-linear inverse (the 2026-09-25 base built a +3-4 % bump at entries 150-157 this way)."},
  {"flows": ["verify", "grayscale-wb held-out"], "text": "A light residual inside the tooth bound with flat chromaticity is panel structure; one with chromaticity movement is not."}],
 "open_questions": [
  {"q": "Do the teeth belong to the code or to the full-field backlight state?", "test": "grey-structure probe pass 3a: the same codes in a 10 % window", "owner_action": false},
  {"q": "Do they survive local dimming off?", "test": "pass 3b", "owner_action": true},
  {"q": "Are they in HDR?", "test": "pass 3c; the 2026-09-24 HDR raw ramp (18-code spacing) shows only 0.44 % structure", "owner_action": false}],
 "links": [{"rel": "mechanism_hypothesis", "id": "F-0002"}],
 "transferable": "no", "last_confirmed": "2026-11-14"}
```

```json
{"id": "F-0002", "kind": "panel",
 "title": "Hypothesis: the sawtooth is the local-dimming backlight stepping for a full-field grey",
 "statement": "Proposed mechanism for F-0001: for a full-field grey the panel's local dimming sets the backlight in discrete steps and the LCD's compensation for each step is not exact, so light rises with the code, drops at a backlight step and rises again. A quantiser alone cannot make light fall with a rising code, so link or LUT rounding is not the cause. If true, the teeth depend on the picture, not the code: a correction fitted on full-field greys would be wrong for every other picture.",
 "scope": {"mode": ["SDR"], "unknown": ["everything except full field, dimming on"]},
 "status": "hypothesis",
 "observations": [],
 "signature": {"type": "none"},
 "open_questions": [{"q": "Teeth absent or moved in a 10 % window, or with dimming off?", "test": "grey-structure probe pass 3a/3b"}],
 "links": [{"rel": "explains?", "id": "F-0001"}]}
```

```json
{"id": "F-0003", "kind": "panel",
 "title": "HDR refresh-rate response follows the drive code per channel, not the emitted light",
 "statement": "In HDR, full field, the panel is brighter at 47.952/48/50 Hz than at 60 Hz by an amount that depends on the signal level: at 47.952 Hz +3.4 % near 0.5 nit falling to +1.0 % near 1000 nit; 59.94 Hz equals 60 Hz within 0.08 %. Chromaticity does not change (max dxy 0.0003). At code 520 every primary and secondary rises like grey 520 (R/G/B +3.0/+2.7/+2.8 %, C/M/Y +2.7/+3.0/+2.8 %, grey +3.0 %) although red 520 emits 27 nit and grey 520 99 nit: the response follows the drive code, not the light. The DIP's refresh_response keys its levels by the grey's light (nits) with the code as information; for greys the two are the same, for saturated colours only the code (or the grey's light at that code) is the right key. Measured at one code (520) for colours; that it holds at every code is inferred.",
 "scope": {"mode": ["HDR"], "domain": "hdr_drive_code10", "stimulus": {"pattern": "full field"},
           "refresh_hz": [47.952, 48, 50, 59.94], "stack": "installed MHC, 3D LUT bypassed, FALD layer off",
           "unknown": ["SDR", "colours at codes other than 520", "VRR cadences outside the cross-checked points"]},
 "status": "measured",
 "observations": [
  {"id": "O1", "date": "2026-10-16", "independent": true, "source": {"kind": "probe runs", "path": "runs/probes/20261016_191122_..._48hz"},
   "numbers": {"grey520_pct": 3.0, "rgb520_pct": [3.0, 2.7, 2.8], "cmy520_pct": [2.7, 3.0, 2.8], "max_dxy": 0.0005}},
  {"id": "O2", "date": "2026-10-23", "independent": true, "source": {"kind": "DIP section", "path": "dip_store.json#Asus ProArt PA32UCXR:HDR.refresh_response"},
   "numbers": {"47.952_pct": [3.37, 0.996], "50_pct": [2.98, 0.91], "59.94_pct_max": 0.08}},
  {"id": "O3", "date": "2026-11-14", "verdict": "matches", "independent": true, "source": {"kind": "refresh-response flow", "path": "runs/... 20261114 refresh-response"},
   "numbers": {"worst_vs_O2_pp": 0.13}}],
 "signature": {"type": "level_ratio", "key": "drive_code", "pair": ["rate", "60 Hz"], "ratio_source": "dip_store.json refresh_response", "u_bound": "2 u_ln per level"},
 "facets": {"refresh_response_key": {"mode": "HDR", "key": "drive_code", "colour_check_codes": [520]}},
 "implications": [{"flows": ["refresh trim (DesktopLUT)", "refresh-trim verify"], "text": "Look up the gain at the grey's light for the drive code, never at a channel's own light; a colour patch at a measured code is a valid check of the trim."},
                  {"flows": ["any A/B across refresh rates"], "text": "Bracket in time: the panel drifts 0.1-0.2 %/min, the same order as the effect."}],
 "links": [{"rel": "see_field", "field": "Asus ProArt PA32UCXR:HDR.refresh_response"}, {"rel": "mechanism_hypothesis", "id": "F-0004"}],
 "last_confirmed": "2026-11-14"}
```

```json
{"id": "F-0004", "kind": "panel", "status": "hypothesis",
 "title": "Hypothesis: LC settling or drive timing scales with the frame time",
 "statement": "A longer frame lets the liquid crystal settle further, so more light passes at lower refresh rates. Not measured; it bears on whether unmeasured rates can be predicted (the 2026-10-23 verdict was 'nonlinear', not interpolable).",
 "signature": {"type": "none"}, "links": [{"rel": "explains?", "id": "F-0003"}]}
```

```json
{"id": "F-0005", "kind": "panel",
 "title": "After sustained HDR load the white is bluer and brighter; relaxes with tau about 25 min",
 "statement": "Right after about 2.5 h of HDR work, SDR greys read +0.35 to +1.5 % in light and x lower by 0.0026-0.0038 (y -0.0001 to -0.0011) against the same greys at the start of the session, with byte-identical profiles. After 30 min in SDR the x shift had more than halved (-0.0010 to -0.0014) while light was still +0.4 to +1.4 %. Hot is bluer. A first-order load model fitted in October gives tau 27 +- 1 min. Any comparison of reads taken at different thermal states carries this offset; never judge a restore or a touch-up from a read taken hot.",
 "scope": {"mode": ["SDR"], "stimulus": {"pattern": "full field greys"}, "thermal": "after HDR load",
           "unknown": ["HDR-to-HDR load changes measured on the meter (the A-B-A of viewing-thermal-state §7 is owed)", "light relaxation time"]},
 "status": "measured",
 "observations": [
  {"id": "O1", "date": "2026-11-14", "independent": true, "source": {"kind": "HW run ladders", "path": "H:/scratch/DesktopLUT/hw-run-2026-11-13/RUNLOG.md#05:54,06:25"},
   "numbers": {"dx_hot": [-0.0038, -0.0026], "dx_30min": [-0.0014, -0.0010], "dY_hot_pct": [0.35, 1.5], "dY_30min_pct": [0.4, 1.4]}},
  {"id": "O2", "date": "2026-10-09", "independent": true, "source": {"kind": "model fit", "path": "results/practical_sequence_2026-10-09 §1.3"},
   "numbers": {"tau_min": [26, 28], "exponent": 0.7}}],
 "signature": {"type": "thermal_offset", "sign": {"dx": "-", "dY": "+"}, "max_abs": {"dx": 0.004, "dY_pct": 1.6}, "tau_min": [20, 30], "precondition": "HDR load >= 30 min within the last 60 min"},
 "facets": {"thermal_load_law": {"tau_s": 1620, "exponent": 0.7, "basis": "fit + one A-B"}},
 "links": [{"rel": "see_field", "field": "Asus ProArt PA32UCXR:HDR.cold_channel"}, {"rel": "see_field", "field": "Asus ProArt PA32UCXR:HDR.thermal_regime"}],
 "last_confirmed": "2026-11-14"}
```

```json
{"id": "R-0001", "kind": "rig",
 "title": "Between sessions every neutral reads offset by up to ~0.002 in xy (meter placement and/or a month of drift)",
 "statement": "Ladders of the same greys through the same stack, taken weeks apart, differ by one uniform chromaticity offset at every level: SDR 2026-11-14 vs 10-14 dx +0.0002..+0.0007, dy -0.0009..-0.0016; HDR native 11-14 vs 10-16 (-0.0021, -0.0014) with the meter registered at (2029, 1084) against about (1955, 1060) in October. Placement and panel drift cannot be separated with these data. Within one session the placement is fixed. A uniform offset of this size between sessions is not a calibration defect, and a correction fitted to it fits the placement.",
 "scope": {"instrument": "i1D3 on the PA32UCXR, hand-placed", "unknown": ["same-placement month-apart reference"]},
 "status": "measured",
 "signature": {"type": "session_offset", "max_abs_dxy": 0.0025, "max_spread_dxy": 0.0008},
 "facets": {"session_offset_bound": {"dxy": 0.0025}},
 "open_questions": [{"q": "Placement or panel?", "test": "two ladders in one session with the meter lifted and re-placed between them"}]}
```

```json
{"id": "R-0002", "kind": "rig",
 "title": "HDR 10-bit link without a dithering pass: one link code is 0.9-2.3 % of light",
 "statement": "When no DesktopLUT pass processes the frame (3D LUT bypassed, no viewing layer), the MHC output lands on whole 10-bit link codes per channel; one code is 0.9-2.3 % of light over 0.5-1000 nit, and a correction smaller than that is not realised. Measured 2026-11-14: the refresh-trim residuals were 0.3-0.7 % that way and within +-0.2 % with the 3D LUT (dither) in the path. Small chromaticity shifts (0.0001-0.003) appear the same way.",
 "scope": {"mode": ["HDR"], "link_bpc": 10, "stack": "MHC only"},
 "status": "measured",
 "signature": {"type": "quantization", "domain": "hdr_link_code10", "step_pct": [0.9, 2.3], "dither": false},
 "facets": {"link_step": {"bpc": 10, "pct": [0.9, 2.3]}}}
```

```json
{"id": "R-0003", "kind": "rig",
 "title": "The display sleeps during long runs unless held awake; asleep it reads 0 nit with status ok",
 "statement": "Windows' display timeout here is 15 min and DesktopLUT's keep-awake lets go after 5 idle minutes, so an unattended run needs its own keep-awake. While asleep the meter returns exactly 0 nit with status ok (2026-11-14: codes 118-144 of one pass). DLC's spot probes now stop on such reads; any other zero-light read where light is expected is this.",
 "status": "measured", "signature": {"type": "zero_read"}, "facets": {"sleep_timeouts": {"display_min": 15, "app_keepawake_idle_min": 5}}}
```

```json
{"id": "E-0001", "kind": "event",
 "title": "2026-10-14 evening: HDR peak capped flat at ~1469 nit full field, not reproduced",
 "statement": "On the evening of 2026-10-14 the full stack read a flat 1469 nit full field (ladder 22:13) and 1476 at verify code 830, and 900-px windows a flat 1360 on 10-15, while 1000-nit patches read 1014. On 10-16 native full field was 1830 and the stack 1690-1710, each layer as designed. No stack layer reproduces the cap. Treat a flat top well under the unit's usual peak as this kind of state first, not as a calibration change: re-read later before acting.",
 "scope": {"mode": ["HDR"], "panel_settings": {"pq_mode": "probably Clip"}},
 "status": "measured", "explained": false,
 "signature": {"type": "luminance_cap", "level_nits": [1360, 1476], "stimulus": "full field and 900-px window"},
 "links": [{"rel": "same_family?", "id": "E-0002"}, {"rel": "see_field", "field": "Asus ProArt PA32UCXR:HDR.native_white_nits"}]}
```

```json
{"id": "E-0002", "kind": "event",
 "title": "2026-10-16: one soft HDR shoulder in PQ Clip, gone 30 min later",
 "statement": "The first PQ Clip run of 2026-10-16 showed a soft shoulder (signal 1800 -> 1768, 2000 -> 1795, 1841 only at 10000, full field) instead of the usual hard clip at 1842 full field / 1797 in a 10 % window; 30 min later in the same mode it was the hard clip again. A 1800-nit target can be ~2 % short in that state.",
 "status": "measured", "explained": false, "signature": {"type": "luminance_cap"},
 "open_questions": [{"q": "Firmware state after heat?", "test": "a heat load, then the shoulder ladder"}],
 "links": [{"rel": "same_family?", "id": "E-0001"}]}
```

What writing them showed about the format:
- F-0001's coarse observations carry ratios at 3 codes: summary numbers, under the 16-value limit; the dense table
  stays an evidence file. Fine.
- F-0003 needed `see_field` links into DIP sections: the structured sections stay the data, the entry the meaning. Kept.
- F-0005's evidence is half a model fit; `observations[].source.kind = "model fit"` keeps it honest without a new status.
- The two events needed `explained` and a `same_family?` link; `?` in a rel marks a hypothesised link (rendered as
  such, never used by a matcher). Kept.
- Nothing needed per-code data in a facet. The rejected example — "FALD + PANEL CLOCK brightens 48/50 Hz" — had nowhere
  to go, which is right (§2.5 item 4).

---

## 8. Staged implementation (G)

Each stage is one reviewable merge with its own tests; the full DLC suite single-process before each.

| stage | content | tests | leaves untouched |
|---|---|---|---|
| S0 | characterize reject restores the prior record instead of `remove` (`calibrate.py:10252`); lock + rev for `DipStore` writes | reject keeps `refresh_response` / `peak_by_window`; concurrent writers lose nothing | schema, C++ |
| S1 | `dlc/knowledge.py`: dataclasses, closed vocabularies, validator, unit-id resolution, load/save with lock + CAS, `render` → `.md`; `dip_knowledge/` gitignored | round trip; every refusal in §3.3; append-only revisions; no-table rule; rollup keeps contradictions; golden `.md`; corrupt file never overwritten | `dip.py`, `dip_store.json` (schema stays 1), C++, flows |
| S2 | CLI `python -m dlc.knowledge show/add/amend/match/validate/render`; the §7 entries written for the PA32 via the CLI; `SKILL.md` + operator guide: read the view before judging | CLI end to end on a temp dir; evidence hashing; display-name → unit resolution | flows |
| S3 | matchers for the seven signature types; `Calibration.adjudicate` attaches `panel_knowledge`; check-ins too; `Decision.payload["knowledge"]` validated and applied; `run_done` lists automatic matches | the 11-14 cases as fixtures (148 -7.6 % → resembles; raw 157/165 → explained; base-LUT bump → resembles on chromaticity); envelope-coherence test; panel-zoo sims with and without each property | gates and recommendations |
| S4a | grayscale-wb: observation_context from `judge_held_out` + node-outlier seam | sim panel with sawtooth: node on a tooth flagged with F-0001 context; clean panel: no attachment change | its decisions |
| S4b | verify: `known_structure` tags + second summary | gate unchanged byte for byte on recorded runs | gate |
| S4c | base build (after the other agent's redesign lands): facet read + holdout observation | facet never lowers the in-run tolerance | its defaults |
| S4d | refresh-response / peak-window record seams: re-observation proposals | 10-23 vs 11-14 data → matches | DIP sections |
| S4e | `viewing_thermal` reads `thermal_load_law` when eligible, else the labelled PA32 default | default path bit-identical | — |
| S5 | `--flow grey-structure` probe (§6.4) | full flow in simulation (`probe_sim`) on sawtooth / smooth / backlight-state-dependent panels; record seam | nothing applied |
| S6 | DesktopLUT: `ParseKnowledge` in `src/dlc/dlc_data.cpp`, scan of `dip_knowledge/*.json` in `dlc_scan.cpp` with its own 1 MB cap and **without** the DIP listener (no refresh-trim re-resolve), KNOWN PROPERTIES group + copy-prompts in `ui_dlc.cpp` | fixture generated from DLC's code (`gen_dip_probes.py` pattern, `--check`); `test_dlc.cpp`; UI shot variant, all themes | `ParseDipStore`, refresh trim |
| S7 | model pointers (`models/<hardware_id>.json`), `mark_transferable` | two simulated units of one model; no excuse power across units | — |

Migration: `dip_store.json` needs none (no key added, schema 1 kept, C++ reader unchanged). Existing knowledge
migrates as entries (S2), with the YAML quirks and code defaults left where they are until a stage reads the facet.

---

## 9. Questions only the owner can answer

1. May a verify's pass/fail gate ever use the "error beyond known panel structure" summary, or does the gate stay on
   raw numbers with the structure shown beside it (my default)?
2. Should knowledge files ever leave this PC — e.g. a shared per-model file other users' DLC could read as priors — or
   stay strictly local like the rest of the DIP?
3. Should an entry need your confirmation in the DLC tab before it can *explain* anything (it would be the tab's first
   write), or is the LLM's judgement with the mechanical guards in §5 enough?
4. May DLC ask you at a seam to change monitor menu settings during a probe (local dimming off, PQ mode), and which of
   your everyday menu settings should count as fixed conditions of every entry?
5. Order of work: the grey-structure probe's window / dimming-off reads first (they decide whether F-0001 should ever
   be corrected), or S1-S3 first (they stop the next misreading regardless)?
