# Where the practical view's numbers come from

The DLC tab's charts (DesktopLUT `src/ui/ui_charts.cpp`, DLC `dlc/dashboard/practical.py`) use a handful of
thresholds and a content weighting. This page records each one's source and how solid it is: a **standard**,
**research**, a **convention** or a **judgement call**. Researched 2026-10-15 (three web-research passes, primary
sources read where they were open).

## Visibility thresholds

| Number | Used for | Status | Source |
|---|---|---|---|
| ΔE ITP 1 = just visible | every HDR scale; the shaded / dashed "just visible" bands | **Standard** (conservative) | ITU-R BT.2124-0 (2019), normative Annex 1: a value of 1 is a JND "in the most critical adaptation state". It may over-predict visibility, never under-predict. No patch size or surround is specified. The 720 scale comes from Dolby's JND data (Pytlarz & Atkins, *Measuring Perceptual Color Volume* v7.2, 2023; Pieri & Pytlarz, SMPTE MIJ 127(3), 2018); independent replication is thin (Costa et al., ICIP 2020; Basova et al., J. Imaging 10:317, 2024). |
| ΔE2000 1 = just visible | every SDR scale | **Convention** | Research puts the 50:50 perceptibility threshold at 0.8 and acceptability at 1.8 (Paravina et al., J Esthet Restor Dent 27(S1), 2015; reflective samples, adopted by ISO/TR 28642). Dolby's display data imply about 0.33 at critical viewing. CIEDE2000's own scope (CIE S 014-6) is object colours, not self-luminous displays, and it loses accuracy below about 3 nit. So 1 is a slightly lenient, common-practice reading. |
| Luminance "visible from x %" (6.9 % at 0.05 nit, 1.39 % at 100 nit) | TONE ERROR's shade, every tooltip's "visible from" | **Standard-derived, shape researched** | One ΔE ITP unit on the I axis (I = PQ(Y) for a grey). The arithmetic is exact. PQ is built on Barten's contrast-sensitivity model (ITU-R BT.2390, de Vries–Rose in the dark, Weber in the bright), so the shape is research. The level sits about 2.5× the Barten grating threshold, inside the classic 1–2 % range for large uniform patches (ITU-R BT.2246): right for flat patches, too lenient for banding in gradients. |
| 2 × JND = amber on TONE ERROR | marking a grey as likely visible | **Judgement call** | About 90 % detection in a forced choice (Thurstone Case V on the JND scale); no source defines "plainly visible" as a JND count for displays. |
| ΔE 3 = amber on a single patch | WORST MISSES, CIE | **Standard tolerance (ITP); convention (2000)** | BT.2124 Annex 4 (informative): below 3 "may be acceptable" for a reference display. For ΔE2000, 3 is about 3.75× the 0.8 perceptibility threshold and above the 1.8 acceptability threshold. |
| band mean 2 on ≥ 2 % of content = amber | ERROR BY LEVEL, HUE ERROR | **Judgement call** | Between perceptible (1) and the reference tolerance (3), on a band that holds content. |
| 0.05 nit meter floor (hollow points) | TONE ERROR, GREY TINT | **Judgement call** | An i1Display-class colorimeter's useful floor; BenQ's own reports call greys below 40 % unreliable. Per-meter noise (the DIP) should replace it. |
| 3 × black = limit | greys at the panel's black | **Judgement call** | A target within a few times the measured black is a panel limit, not a calibration miss. |

**Wording in the UI.** Tooltips say "1 is just visible". That is the standard's definition for ΔE ITP and a
convention for ΔE2000. Amber means "likely visible where content lives", never "fail".

## Content weighting

**What it is.** ERROR BY LEVEL, the score and WORST MISSES weight errors by where film content lives. A run that
measured a content-sampled set (`results/practical_sequence_2026-10-09`) uses its per-patch weights. Otherwise the
band shares come from the 2026-10-16 survey (`results/practical_score_2026-10-16`, page
https://claude.ai/artifact/XQwvmWR6MsJXnLK15KhX9e):

* **HDR live action** = the owner's library (27 titles) + the `HT Demos` films (178 films from 293 scene clips, one
  title per film), every film counted once, end credits and letterbox bars excluded: < 1 / 1–10 / 10–100 / 100–203 /
  > 203 nit = **41.9 / 29.3 / 22.8 / 3.8 / 2.2 %**.
* **SDR live action** (47 titles, γ 2.4 at 116 nit as mpv shows SDR in HDR): < 1 / 1–10 / 10–100 / > 100 nit =
  **33.0 / 28.1 / 35.8 / 3.1 %**. The 2026-10-15 constant had 38 / 1 for the top two bands, a rounding.

**The mixes compared** (`reference.py`; 95 % interval of the < 1 nit share from resampling titles):

| mix | titles | < 1 | 1–10 | 10–100 | 100–203 | > 203 | 95 % < 1 |
|---|---|---|---|---|---|---|---|
| shipped 2026-10-15: library, 2026-10-09 survey | 27 | 51.9 | 25.7 | 17.9 | 2.7 | 1.8 | 45.5–58.4 |
| library, credits checked (Mortal Kombat II out, Obsession in) | 27 | 52.4 | 25.6 | 17.6 | 2.7 | 1.8 | 45.7–59.1 |
| HT Demos films only | 178 | 40.3 | 29.9 | 23.6 | 3.9 | 2.3 | 37.5–43.2 |
| **library + demo films, every film once (shipped 2026-10-16)** | 205 | **41.9** | **29.3** | **22.8** | **3.8** | **2.2** | 39.3–44.5 |
| library half, demo films half | 205 | 46.4 | 27.7 | 20.6 | 3.3 | 2.0 | 42.7–49.9 |
| re-weighted to the madVR catalogue's frame-average quartiles | 205 | 42.2 | 29.8 | 22.5 | 3.5 | 2.0 | 40.6–43.8 |

The weighting matters when a calibration's error sits at one level: with an even error any weighting gives about the
same score (the 2026-10-14 HDR verify moved 1.185 → 1.183 for +3 bright titles), while a shadow-heavy error
(band means 2.0 / 1.0 / 0.6 / 0.6 / 1.0) moved 1.436 → 1.406 for the same three titles.

**End credits.** None of the 2026-10-09 survey's live-action frames sat in end credits (0 / 624 HDR, 0 / 1,128 SDR):
credits start at ≥ 89 % of a file and that survey's last frame was at 83–88 %. Animation caught a few (one Star Wars:
Visions credits card; 3 of 2,856 anime frames). Every sampling window now ends 20 s before the detected credits.

**How general it is.**

* A community madVR measurement sheet (2,119 HDR titles, not peer reviewed) lists each title's average frame light:
  the per-frame mean in PQ (of maxRGB, by the overlap check), averaged over the title; median 9.6 nit. On 8 titles
  both measured the survey reads 0.76× that.
* In catalogue units the library's median title sits at about 7.5 nit, the catalogue's ~40th percentile; the demo
  films at ~10.9 (~55th), the shipped mix at ~10.3 (~53rd). This replaces the 2026-10-15 reading (about 2 nit,
  5th–25th percentile), which used a different statistic.
* Demo clips are about as bright as their films: on 139 films in the catalogue, clips read 0.80× the whole film
  against the 0.76× scale, so the chosen scenes are ~5 % brighter on average (wide spread: IQR 0.48–1.49×).
* Re-weighting the 205 titles to the catalogue's quartiles lands within 0.5 point of counting every film once, so
  the shipped mix already spreads its brightness like the catalogue.
* Animation is brighter: 111 animated titles median about 34 nit (Pixar / Disney / DreamWorks median 28,
  Illumination about 99). Animation stays out of the reference and is reported beside it.
* ITU-R BT.2408-8 Annex 2 (Technicolor, 107 graded stills, brighter than films) has 6.6–13 % of pixels above 203 nit
  (shipped mix: 2.2 %). The 2026-10-15 model of a general catalogue (< 1 nit about 20–34 %) overstated the shift: the
  measured general mix is 42 %.

**Owner decisions.** 2026-10-15: one content reference, meant to be general; no second profile and no dual score;
widen it toward a general mix checked against published catalogue data. 2026-10-16: widened with the HT Demos films,
every film counted once (the pooled mix above).

## Sources

* ITU-R BT.2124-0 (2019): https://www.itu.int/rec/R-REC-BT.2124-0-201901-I/en
* Dolby, *Measuring Perceptual Color Volume* v7.2: https://professional.dolby.com/siteassets/pdfs/measuringperceptualcolorvolume_v07.253.pdf
* Pieri & Pytlarz, "Hitting the Mark", SMPTE MIJ 127(3), 2018, doi:10.5594/JMI.2018.2792758
* Costa et al., ICIP 2020: https://www.math.uwaterloo.ca/~ervrscay/papers/cogavrwaICIP20.pdf
* Basova et al., J. Imaging 10:317, 2024: https://doi.org/10.3390/jimaging10120317
* Paravina et al., J Esthet Restor Dent 27(S1), 2015 (PMID 25886208)
* CIE S 014-6 / ISO/CIE 11664-6 (CIEDE2000 scope)
* ITU-R BT.2390 (PQ, Barten): https://www.itu.int/pub/R-REP-BT.2390 ; ITU-R BT.2246 (uniform-patch thresholds)
* ITU-R BT.2408-8 (2024): https://www.itu.int/dms_pub/itu-r/opb/rep/R-REP-BT.2408-8-2024-PDF-E.pdf
* Reinhard, Stauder, Kerdranvat, SMPTE MIJ 128(3), 2019 (BT.2408 Annex 2)
* "HDR Measurements (with madVR)" community sheet: https://docs.google.com/spreadsheets/d/15i0a84uiBtWiHZ5CXZZ7wygLFXwYOd84
* Report designs surveyed (Calman, ColourSpace, DisplayCAL/Argyll, ChromaPure, PRAD, EIZO, i1Profiler, RTINGS,
  DisplayMate): links in the 2026-10-15 session notes; the borrowed ideas are in WORST MISSES (split swatch,
  signed L/C/H, content share, share of error carried).
