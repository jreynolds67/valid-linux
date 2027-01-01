# Characterization Findings — M2

Independent re-derivation of `ANALYZER_SPEC.md` §3 from the production
reference, per the spec's own instruction that the toolkit must be able to
re-derive its numbers rather than hard-code them.

**Source:** `media/valid_ref_720p5994.mov` — ProRes 422 HQ, 1280×720p59.94
progressive, 16 × 24-bit PCM @ 48 kHz, 21.3213 s, 1278 frames. Container
metadata matches §3 exactly.

**Reproduce:** `python -m filemode.characterize audio media/valid_ref_720p5994.mov`

---

## 1. Confirmed

| Spec claim | §  | Measured | Verdict |
|---|---|---|---|
| Cycle period 4.00400 s | 3.1 | 4.004000 s, **0.0 µs spread across all 16 channels** | Confirmed |
| Gap duration 375 ms | 3.1 | 375.08 ms mean (374.48–375.83) | Confirmed |
| 8 left legs / 8 right legs | 2 | 8 / 8, correctly identified by gap-spacing structure | Confirmed |
| Frequency table (8 groups) | 3.2 | **All 16 channels match to 3 decimals** | Confirmed |
| Integer carrier cycles per sequence | 3.2 | All 8 groups land on the spec's integer, residual < 0.02 | Confirmed |
| Channel pairs share a frequency | 3.2 | Confirmed; leg distinguished by gap count, not frequency | Confirmed |
| Tone level ≈ −20 dBFS peak | 3.1 | −20.0 dBFS on all 16 | Confirmed |
| Inter-channel epoch coherence ~10 µs | 3.3 | **6.2 µs** across the 8 left legs | Confirmed, slightly better |

The integer-cycles-per-sequence property (§3.2) is the basis for the
carrier-phase refinement path (§6.5); it holds exactly, so that path
remains viable.

## 2. Disputed — gate shape (§3.3)

The spec describes an asymmetric gate: a ~0.6 ms decay at gap start and a
~29 ms ramp at gap end, and builds two decisions on that asymmetry. Neither
figure survives measurement.

**Both edges are instantaneous — a bit-exact single-sample digital mute.**

Evidence, from raw samples with no envelope estimator involved (CH1,
f₀ = 979.520 Hz, carrier period 49 samples). Comparing the signal against
its own least-squares-fitted carrier, extrapolated through the edge:

```
sample   actual      ideal continuation   ratio
  -3    -0.037524      -0.037403         1.0032
  -2    -0.025364      -0.025240         1.0049
  -1    +0.000000      -0.012662         0.0000   <-- gate
   0    +0.000000      +0.000124
```

The signal tracks the ideal carrier to within 0.5% at sample −2 and is
exactly zero at sample −1. No ramp, on either edge, on any of the 16
channels across all 5 cycles.

The gap *end* is equally sharp: the tone resumes as a step (consistent
with the phase-locked oscillator of §3.2).

**Correction (2026-12-05): the mute does not generally land on a zero
crossing.** The table above is CH1, a left leg, which happens to mute one
sample before the carrier's zero. Measuring the fitted carrier phase at
every mute on all 16 channels:

| Leg | Where the mute starts | Carrier phase at first muted sample |
|---|---|---|
| Left (all 8) | one sample before the epoch-locked zero | −1 sample, every cycle (e.g. 352.7° at 979.5 Hz, 356.8° at 432.6 Hz) |
| Right (all 8) | exactly on the nominal +36 000 / +72 000 sample | whatever the carrier reached there: CH2 230.5°/101.1°, CH4 153.2°/306.4°, CH6 47.8°/95.7°, … (matches N·36000/192192 to < 0.3°) |

Consequences: (a) an edge estimator whose error depends on carrier phase
— the earlier power-crossing one did, by tens of µs — reads left and right
legs differently; that was the ~116 µs inter-channel spread. Replaced by a
phase-independent model fit (spec §6.4); spread on this file is now 0.1 µs.
(b) Left-leg epochs sit exactly one sample (20.83 µs) before right-leg
epochs. Recorded in the profile as `left_gate_lead_samples: 1` and removed
by the decoder. (c) Snapping edges to zero crossings is invalid; it was
tried and slips right legs by half a carrier period. What looks like a ~12-sample rise in the raw data is just the sine
travelling from zero crossing to first peak.

**Where the spec's numbers came from.** Measuring this same file with a
Hilbert envelope reproduces them approximately — but yields ~0.6 ms on the
1 kHz tones and ~1.3 ms on the 440 Hz tones. That 1/f₀ scaling is the
signature of an estimator artifact: every envelope detector has a response
time of about half a carrier period, which here is the same order as the
transition being measured. The spec's 0.6 ms is the estimator, not the
signal. The 29 ms figure is consistent with a ±100 Hz narrowband envelope
(§6.2), whose FIR is ~40 ms long.

### Consequences

*Status: all four applied to `ANALYZER_SPEC.md` on 2026-07-19. §3.3 rewritten, §6.4 and §10 amended, §15.1 corrected, profile sketches updated.*

1. **§6.4 matched-filter template.** The template should be a step-gated
   sinusoid, not one gated by a 0.6 ms raised cosine. Worth noting the
   mute lands at an arbitrary carrier phase (near a zero crossing on left
   legs only — see the 2026-12-05 correction above), so the estimator must
   be phase-independent; the information is in the absence of subsequent
   samples, not in a transient. This tempers the §10 error-budget reasoning, which assumes a
   sharp transition's bandwidth drives the Cramér-Rao bound.

2. **§3.3's "key on gap-START edges only" rule.** The rule is still right,
   but its stated rationale ("gap-end is a slow ramp, useless as a timing
   marker") is false for this source. Gap-end is equally sharp. That is an
   *opportunity*: gap-end edges could serve as additional timing markers,
   doubling the measurement rate on left legs and quadrupling it on right
   legs. Recommend keeping gap-start as the defining epoch — it is the
   Hitomi convention and what K_cal will be pinned against — and treating
   gap-end as an optional refinement, validated before use.

3. **§15.1 generator synthesis.** As written, the generator would emit a
   0.6 ms raised-cosine decay and a 29 ms raised-cosine attack (≈1392
   samples). That signal would differ measurably from real VALID and could
   read differently on a commercial analyser. The generator should
   reproduce the hard gate. Deferred with the rest of M8, but the spec text
   needs correcting before that milestone starts.

4. Because the gate is a hard mute, `gate_decay_ms` in the source profile
   is not a meaningful field. Replaced with `gate_type`.

## 3. Video characterization (§3.4, §6.6)

**Reproduce:** `python -m filemode.characterize video media/valid_ref_720p5994.mov`

### 3.1 The decode rule holds

> Tone-gap start ≡ flash vertex ≡ hand at 12 o'clock.

| Measurement | Result |
|---|---|
| Flash events | 5, at frames 237 / 477 / 717 / 957 / 1197 |
| Flash spacing | exactly 240.000 frames, zero residual |
| Video cycle period | **4.004000 s — identical to the audio period** |
| Audio left-gap epoch | 3.95442 s (frame 237.028) |
| Video flash vertex | 3.95395 s (frame 237.000) |
| **Agreement** | **0.470 ms (0.028 frame)** |

The flash is a textbook symmetric V, 7 frames wide, mirrored about its
vertex to four decimal places (depths 0.0676 / 0.1112 / 0.1473 → **0.2036**
→ 0.1473 / 0.1112 / 0.0676). Spec §6.6's vertex interpolation is sound.

Note the vertex lands on an exact integer frame in this file, so parabolic
interpolation returns exactly 237.000 and is doing no work. That is a
property of a rendered loop whose cycle is an exact frame multiple; on a
live asynchronous capture the vertex falls between frames and the
interpolation earns its keep. **This file therefore cannot validate
sub-frame vertex interpolation** — only that the vertex is found.

Hand tracking: **1.5000°/frame** (spec 1.499), fit RMS **0.2217°** against
the spec's <1.0° target, implying 240.00 frames/revolution. At 11.12 ms per
degree, that RMS is ~2.5 ms of instantaneous video timing error, averaging
down over a multi-frame fit. The §10 budget of ≤0.5 ms via hand tracking
looks achievable but is not yet demonstrated.

### 3.2 Disputed — clock geometry (§3.4, §3.5)

**The clock is at the exact center of the coded raster.** Measured center
(639.52, 359.50) on a 1280×720 raster whose center is (639.5, 359.5); the
circle fit has 0.94 px RMS and the activity bounding box is exactly
276×276 centered on (640.0, 360.0).

The spec's (623.0, 354.5) — fraction (0.4867, 0.4924) — is **the center of
the clean-aperture frame, not the coded raster.** The reference file
carries a QuickTime `clap` atom; ffmpeg applies it at decode, yielding
1248×702 cropped 16 px horizontally and 9 px vertically per side. The
center of that cropped frame is (624, 351), which is what the spec quotes.
A DeckLink delivers the full coded raster with no such crop.

This propagated into the §3.5 predictions. Corrected values:

| Parameter | Spec (predicted) | Corrected |
|---|---|---|
| Center fraction | (0.4867, 0.4924) | **(0.5000, 0.5000)** |
| 1080 center px | (934.5, 531.8) | **(959.5, 539.5)** |
| Ring radius fraction | 0.1972 × H | **0.1896 × H** |
| 1080 ring radius px | 213 px | **≈ 205 px** |

The x error would have been ~25 px at 1080. Not fatal — §6.6 auto-acquires
the clock, which is exactly why the spec insists on it — but it would have
made a hard-coded fallback silently wrong.

**Any pixel coordinate measured from a QuickTime reference must state
whether clean aperture was applied.** The toolkit now restores the coded
raster before measuring (`mediaio`), so its numbers are directly
comparable to live capture.

### 3.3 Disputed — polar sampling band (§6.6 step 2)

The spec prescribes sampling radii **0.42–0.92 × ring radius**, excluding
the outer ring band. Measured, the hand signal lives at **0.91–1.00 ×
fitted radius**. The prescribed band would very nearly exclude the very
feature it exists to track.

The toolkit now derives the band from the picture (`measure_polar_band`)
using the *median* per-frame difference across radii — median rather than
sum specifically so that the once-per-revolution ring-band rewrites that
§3.4 warns about on live generators do not capture the band selection.

Related: below r ≈ 0.85 R there is almost no frame-to-frame activity at
all, so the "radial hand driving a pie fill" of §3.4 does not produce a
detectable full-radius luma sweep in this render. Whatever the moving
element is physically, it rotates at exactly 1.5°/frame and tracks with
high SNR. Worth re-examining on a live generator, where §3.4 notes the
fill is rendered in red/white and may carry more luma contrast.

### 3.4 Disputed — flash aperture (§3.4, §6.6 step 3)

The spec describes the flash as darkening "the pie region" and suggests a
p10-luma metric over it. Measured, the flash is confined to the **inner
disc**: over r < 0.40 R the mean luma swings 133.2 → 108.1 (std 2.28),
while over the full pie (r < 0.88 R) the same event only moves 140.0 →
132.6 (std 0.60). At the spec's aperture the p10 metric is essentially
flat and the flash is undetectable. The toolkit uses r < 0.50 R.

### 3.5 Robustness posture

Per the operator requirement that the analyzer tolerate plant video
processing, no video metric is computed against an absolute code value:

- **Flash** is the inner-disc mean divided by a surrounding-annulus mean.
  A gain, lift or gamma change scales both and cancels. The spec's
  "Y = 6 at the epoch frame" is a description of this reference, not a
  usable threshold.
- **Hand tracking** works on frame-to-frame polar differences, so any
  static level change cancels exactly.
- **Flash detection threshold** is set from the observed depth and a
  MAD-derived noise floor, not a fixed fraction of baseline — the first
  implementation used a baseline fraction and detected nothing, because
  the real dip (0.20) was smaller than the assumed one (0.27).

## 4. Decoder validation (M3, synthetic)

**Reproduce:** `./.venv/bin/python tests/test_offset_recovery.py`

The reference recording cannot validate the decoder: its true A/V offset is
unknown, so every measurement against it is self-consistent by
construction. Synthesis with a deliberately injected offset is the only
thing that can falsify the pipeline.

### 4.1 Result — M3 exit criterion met

Offsets from -100 ms to +100 ms, recovered from synthetic 16-channel audio
plus a synthetic clock:

| Method | Linearity residual (worst) | Verdict |
|---|---|---|
| Hand angle | **0.0021 ms** | PASS at 0.1 ms |
| Flash vertex | 0.0003 ms | PASS — but see §4.2 |

"Linearity residual" is the error *after* removing a constant bias. The
bias itself (+0.13 ms here) is exactly what K_cal absorbs on real hardware
(§8.1) and is not an accuracy limit. Reporting raw error instead would
overstate the problem; reporting only the residual without saying a bias
was removed would understate it.

### 4.2 The linearity test alone is not sufficient

Flash scores as well as hand above, and that is an artifact of the test's
structure: it holds the video fixed at one sub-frame phase and varies only
the audio, so any video-epoch error that depends on phase appears as a
constant and is absorbed into the bias.

Sweeping the epoch across one frame period tells a different story:

| Method | Video epoch error across sub-frame phase | Verdict |
|---|---|---|
| Hand angle | **0.0248 ms** (0.0015 frame) | PASS at 0.1 ms |
| Flash vertex | **1.6683 ms** (0.1000 frame) | FAIL — 67x worse |

This independently confirms the spec's insistence (§1.1, §6.6) that hand
tracking is mandatory rather than a refinement. Both tests are kept; either
alone is misleading.

The flash limit is **luma quantization**, not interpolation. Rendering the
same signal unquantized drops its error from 1.67 ms to 0.33 ms
peak-to-peak. The flash vertex is derived from a handful of frames around
each pulse, so quantization cannot average down; the hand is measured on
every frame and fitted across hundreds. (The synthetic clock's interior is
uniform, making quantization perfectly correlated across pixels — real
10-bit capture of a textured pattern will do better, so 1.67 ms is a
pessimistic bound, not a prediction.)

### 4.3 Bugs found by synthesis

Both produce plausible, self-consistent wrong answers and neither was
visible during characterization:

- **180 degree error in the hand angle.** Bin 0 of the polar grid is
  theta = -180 deg, but the bin-to-angle mapping added 180 instead of
  subtracting it. A constant angular offset leaves the fitted *rate*
  untouched — so characterization reported a perfect 1.4999 deg/frame — and
  corrupts only the epoch, by exactly half a revolution (2002 ms on a
  4.004 s cycle). Present in both the characterizer and the decoder.
- **Centroid window narrower than the hand.** Integrating over +/-2.5 deg
  when the hand spans 4 deg truncates its profile asymmetrically, and the
  resulting bias swings with sub-frame phase: 0.49 ms peak-to-peak, versus
  0.025 ms once the window covers the whole hand. The window is now derived
  from the measured hand width.
- **Right-leg epoch parity.** Right-leg gap spacings alternate short/long,
  and which parity holds the short one depends on where the recording
  starts. Assuming index 0 subtracted the across-cycle spacing on half of
  all inputs, scattering right legs by ~390 us.

### 4.4 Known limitation — inter-channel spread

All 16 channels agree to **0.139 ms** peak-to-peak at a fixed injected
offset. This is a static per-channel bias, not drift: left legs read ~53 us
earlier than right legs (right-leg epochs average the intra-cycle offset
across gaps and are correspondingly quieter), and the residual scatter does
not track carrier frequency.

That is within §10's +/-0.05 ms audio-edge budget about the mean and far
inside the +/-1 ms accuracy claim, but it exceeds the 0.1 ms display
resolution — so **adjacent channels may differ in the last displayed
digit** on an otherwise perfect signal. Not yet root-caused.

## 5. File input mode (spec §5.2a)

Round trip: render a VALID file with a known baked-in offset, measure it
back. Differential error between a −7.3 ms and a +12.5 ms file:
**0.0002 ms** against an expected 19.8 ms delta.

Measuring the production reference through file mode gives **+0.4620 ms**,
against the **+0.470 ms** obtained independently by the M2 characterization
cross-check — two different code paths agreeing to 8 µs.

### 5.1 Bug found — the event hand angle is not a constant

First run on the real reference read **−401 ms**. The tracked feature was
correct (rate +1.5005°/frame), but the decoder hard-coded the event angle
at −90°, and on the real clock the hand is ~36° from there at the epoch —
36° of a 4.004 s cycle is 401 ms.

Diagnosis: the reference's polar band contains *two* features 35.5° apart,
one brighter and one darker than background. The tracker follows the bright
one, which is not the element the flash is aligned to.

The spec was already right about this and the implementation was wrong:
§6.6 step 5 calls the event angle *calibrated*, and §14's profile carries
`event_hand_angle_deg`. It is now derived per source by evaluating the
fitted hand angle at the flash epochs — the flash fixes *where* the epoch
is (coarse, unbiased in the mean), and the hand supplies sub-frame
precision *between* flashes. That is §6.6's prescribed cross-check, used as
a calibration rather than only a validation.

This is a good argument for keeping flash detection even though hand
tracking is 67× more precise: the two are complementary, not redundant, and
the hand method cannot self-start without it.

### 5.2 Note on hand-fit quality, real vs synthetic

Hand-fit RMS is **0.21°** on synthetic signal but **~10°** on the
reference when tracked by absolute residual, because `argmax` occasionally
latches onto the wrong one of the two features. The 3σ outlier rejection in
the fit absorbs this — the final numbers agree with characterization to
8 µs — but the raw tracker is markedly less clean on real artwork than on
synthetic. Worth revisiting when live-generator recordings exist; a
two-feature-aware tracker would likely recover the missing precision.

## 6. Robustness verification (operator requirements)

Both operator robustness requirements are now tested rather than asserted.
Baseline is a synthetic file with +12.5 ms baked in; each row is the same
file after processing.

### 6.1 Audio level — passes unchanged

| Level change | Measured | Error |
|---|---|---|
| −26 dB (tone at ~−46 dBFS) | +12.8328 ms | **0.0000 ms** |
| +14 dB (tone at ~−6 dBFS) | +12.8328 ms | **0.0000 ms** |

Identical to four decimals across a 40 dB range. The level-normalized
envelope (§6.2) and the power-ratio edge estimator carry no absolute
threshold, so this behaves as designed.

### 6.2 Video processing — required two fixes

The original claim, that the flash ratio metric makes detection immune to
"gain, lift or gamma", was **wrong**. It holds for *linear* operations
only. Gamma is non-linear, and a ratio of spatial means is not preserved
under it. Measured with the first implementation:

| Processing | Error (initial) | After centroid vertex | After profile event angle |
|---|---|---|---|
| Lift +25% (linear) | −0.008 ms | −0.020 ms | **−0.022 ms** |
| Contrast 0.5× | +0.70 ms | −0.21 ms | **−0.025 ms** |
| Crushed contrast+lift | +0.23 ms | −0.12 ms | **−0.000 ms** |
| Gamma 2.2 | **+1.01 ms** | −0.29 ms | **−0.002 ms** |
| Gamma 0.45 | **−1.10 ms** | +0.14 ms | **+0.004 ms** |

Two independent fixes, in order of importance:

1. **The event hand angle belongs in the source profile, not in a per-file
   calibration.** It is a property of the generator's artwork, not of the
   transmission path. Deriving it per measurement makes the reading inherit
   the flash vertex's sensitivity to non-linear processing; supplying it
   from the profile leaves timing to the hand, which is robust. This is the
   dominant effect — worst-case error 0.29 ms → 0.025 ms.
2. **Flash vertex by centroid, not 3-point parabola.** For any pulse
   symmetric about its vertex the centroid returns the vertex regardless of
   the pulse's *shape*, while a parabola through the three deepest samples
   depends on local curvature, which non-linear processing changes. Worst
   case 1.10 ms → 0.29 ms, and flash phase sensitivity 1.67 ms → 1.11 ms.

**Update, Dec 2026 (audit 3, C++ reader):** the near-zero gamma column
above does not hold for the shipping C++ reader. With the profile's event
angle, the 720p reference through a luma LUT reads −0.57 ms at gamma 2.2
and +0.34 ms at gamma 0.45 (generator loopback −0.53 / +0.36 ms); contrast
0.5× ~0 and lift +25% −0.015 ms still cancel. The bias is the hand's
leading-edge centroid moving ~0.1 px under a non-linear transfer. The
error budget (spec §10) now carries it as its own term.

Operational consequence: **run the decoder with `--profile`.** Without it
the analyzer still works, but it re-derives the event angle from the file
in front of it and is ~10× more sensitive to plant video processing.

## 6.3 1080p59.94 re-renders of the reference (2026-12-06)

Two 1080p59.94 files supplied by the operator, both **re-renders of the
720p reference by an editor**, not native 1080p generator output: an
H.264 version and a ProRes 422 (Standard) version, each with the 16
channels as 16 mono tracks. Run through the C++ live loop with
`valid analyze` (then named `valid_replay`) and the scaled profile `valid8_1080p5994.json`.

| | 720p ProRes (original) | 1080p ProRes | 1080p H.264 |
|---|---|---|---|
| Offset, left / right legs | +0.472 / +0.474 ms | +0.482 / +0.484 ms | +0.468 / +0.490 ms |
| Per-cycle std | 0.010 ms | 0.009–0.012 ms | 0.021–0.027 ms |
| Video epoch vs 720p, per cycle | — | +8 to +13 µs | +1 to +59 µs |
| Clock centre / ring (fraction of picture) | 0.50003, 0.50002 / 0.1897 | 0.50008, 0.49994 / 0.1893 | 0.50010, 0.49985 / 0.1896 |
| Channels LOCKED | 16/16 | 16/16 | 16/16 |

- **Geometry scales.** The clock is the same fraction of the picture at
  1080 as at 720 (operator's statement, confirmed), so the scaled profile
  holds.
- **Audio** in both 1080p files is bit-identical to the reference's,
  delayed by exactly 1 sample (20.8 µs), so the expected reading is
  720p + 0.021 ms. Differences between the two 1080p files are video only.
- **H.264 roughly doubles per-cycle video jitter** (±0.03 ms) and splits
  the left/right medians by 0.022 ms over four cycles; ProRes behaves like
  the 720p original. Uncompressed 2110-20 should behave at least as well
  as ProRes.
- **Attribution caveat — do not read the small offsets as analyzer
  behaviour.** The 1-sample audio delay, the ~11 µs steady video shift of
  the ProRes file, and the residual ~0.01 ms between 1080p ProRes and
  720p (+0.482 vs an expected +0.493) may all have been introduced by the
  editor's re-render (timeline conform, scaling, audio export) rather than
  by the analyzer. These files cannot separate the two. A native 1080p
  generator capture is needed for that, and before the 1080p profile is
  marked verified.

## 6.4 Coherence and polarity (2026-12-11)

Carrier-phase coherence (spec §3.6, §6.5) is in `valid`: per channel, a
least-squares sine fit over ±1.5 s of clean tone about each edge-derived
epoch locates the carrier's zero; the gate edge picks the carrier cycle,
the phase the position within it. Coherence = that time minus the median
over all channels, in samples (median of the last 5 cycles). Polarity: a
carrier ~180° from where the edge puts it is inverted (the edge fit is
polarity-blind). Never used for lip sync.

**Redefined 2026-12-13: phase offset only.** Carrier-minus-median-carrier
included the gross delay, so a leg 12.5 ms late read +600 samples, the ms
column in another unit. Coherence is now each leg's carrier zero minus its
*own* gate edge, relative to the median leg. A plain delay moves carrier
and edge together and reads ~0 however large; only a phase shift with no
matching envelope shift (EQ, filters, a converter) shows. Range is ±half a
carrier period by construction (the edge picks the nearest carrier zero).
Loopback (`ctest -R coherence`): delays of 12.5, 34.7, −20 and 342.6 ms
and fractional ones read **within 0.006 samples of 0** (the edge fit's
small fractional-sample bias, below the 0.01 display step); carrier phase
shifts of 1.2, −0.5, 2.0, 0.1 and 0.02 samples, alone or on top of those
delays, read back within 0.006 samples, with and without dither; polarity
unchanged.

**Redefined again 2026-12-16: tone timing against a reference channel.**
The MatchBox manual measures coherence as the relative delay between
stems in samples, against a reference input that reads 0.00. The
phase-only reading hid the case coherence exists for: Ls one sample
(0.02 ms) late read 0.00 here and 0.0 ms in the ms column. Coherence is now
each channel's carrier zero minus the reference channel's carrier zero in
the same cycle (the gate edges pick the cycle, so nothing wraps and it
works on GLITS), median of the last 5 shared cycles. A delay shows in both
columns (10 ms = 480 samples). The reference is ch1 by default, checked
each pass against the median of ch1-6 (all measuring channels when fewer
than 3 of those measure); more than 0.1 samples off, it is flagged, and an
automatic reference moves after 2 cycles to the first good channel in 1-6
(back to ch1 once it is within 0.05 for 2 cycles). An operator-chosen
reference (web UI ○, or the `coherence_ref` control) is never moved, only
flagged. With none of ch1-6 measuring, the same rules run over ch7 and up
(marked fallback). Loopback (`ctest -R coherence`): delays from 0.01
samples to 342.6 ms (16445 samples), phase shifts and both together read
back within **0.0005 samples** of delay+shift minus the reference's, with
and without dither; ch1 one sample late moves the reference to ch2 (ch1
then reads +1.00), or stays and is flagged when chosen; ch1-6 silent falls
back to ch8 (ch7 is 34.7 ms off).

- **Blind loopback** (`ctest -R coherence`): keyed skews of 0.01, 0.03,
  0.1, 0.5, −0.25 and 47.3 samples and two inverted legs, with and without
  TPDF dither, read back to **0.0004 samples** worst case; every inversion
  flagged, no false ones.
- **Real recording** ("VALID 1080P 16 channels.mov"): all 16 legs coherent
  to **0.0003 samples**, all polarity normal. Carrier minus gate edge is
  **+0.500 samples on every leg, left and right alike** — the edge fit's
  `t0` is half a sample before the first muted sample by construction (a
  constant that K_cal absorbs), and with `left_gate_lead_samples` = 1 the
  two legs' audio epochs are identical (ch1/ch2 epochs equal to 1 µs).
- **§4.4's left/right spread is not audio.** On that recording left and
  right audio epochs agree exactly, yet the headline medians differed by
  0.0115 ms because the two legs' first cycle was paired against video
  epochs from different refits of the sliding video window (ch1 0.4982 ms,
  ch2 0.5212 ms for the same cycle). Fixed (Dec 2026): each cycle's video
  epoch is frozen the first time it is settled in the window and every
  channel pairs with that one value.
- **Generator bug found:** it muted left legs *on* the carrier's zero, not
  one sample before (spec §3.3, §15). Muting a sample that is already 0
  leaves the edge fit free within that sample, so loopback left legs read
  1–2 samples off right legs. Fixed; loopback legs now agree as on the
  real recording.

## 6.5 MatchBox Glass (2026-12-11)

Two recordings, in Jack's `media/` folder (not in git):

- **`glass_ref.mov`:** a ReplayKit screen recording of the iOS app, 16.1 s. It is HEVC 1206×2622 with variable frame rate (60 fps during fades) and 44.1 kHz audio, and it holds 4 cycles.
- **`Glass through camera.mov`:** the real app held by hand in front of the Mac's built-in camera, recorded in QuickTime. It is 1280×720 at 30 fps CFR with mono 48 kHz audio from the Mac mic, 16.6 s long. Its audio track starts 0.1568 s after the video.

**Signal** (spec §4, revised):
- **Fade:** a Hann blend to ~26 % grey, 134 ms wide, peaking at 0.80. Hann fit rms is 0.002; triangle 0.037; sine 0.019.
- **Fade centres (ReplayKit):** 2.8996, 6.9012, 10.9013, 14.9030 s.
- **First clicks (ReplayKit):** 2.90073, 6.90150, 10.90224, 14.90297 s. Click − fade = +1.1, +0.3, +0.9, 0.0 ms.
- **Burst:** starts +200.3 ms after the first click and lasts 800 ms.
- **QR code:** changes every 1.000 s, 0.5 s before each fade.

**Through the camera** (`valid`, `test_glass <file>`):

| Cycle | Fade centre | Peak α | First click | Raw (UNCAL) |
|---|---|---|---|---|
| 1 | 1.6868 | 0.54 | 1.76707 | +80.2 ms |
| 2 | 5.6944 | 0.62 | 5.77600 | +81.6 ms |
| 3 | 9.7059 | 0.51 | 9.78079 | +74.9 ms |
| 4 | 13.7401 | 0.62 | 13.79388 | +53.8 ms |

- **The phone was found automatically:** at (72, 240), 792×384, which matches its outline by eye.
- **Clicks:** all 7 found in every cycle, within 0.04 ms of each other after the 25 ms spacing is removed. The burst sits 46–50 dB over the room.
- **Cycles 1–3 agree within ±3.5 ms,** hand-held at 30 fps; the headline is +80.2 ms, LOCKED.
- **Cycle 4 is a recording artifact.** QuickTime repeated a frame at 11.632 s (two identical frames), which moves later video by about a frame. A hardware capture does not do this, and the step reset shows it as a step.
- **The +80 ms is not a plant reading.** It is the webcam path plus the phone's screen and speaker latency, plus about 1 ms of air.
- **Period and scatter:** both sides run at about 4.009 s with ±4 ms cycle-to-cycle scatter. Meanwhile, in the first 10 s, the QR changes stayed on an exact 1.000 s grid (to ±1 frame) and the fade drifted about +8 ms per cycle against them. So the scatter is the phone's own flash/click schedule, not the recording's timeline. Lip-sync is unaffected, because each fade is paired with its own clicks.

**Replay of `glass_ref.mov`:** −1.7 ms headline (ReplayKit truth +0.6 ms). The error is the variable-frame-rate file decoded to 120 fps CFR by `FileSource`. It is a file artifact and does not apply to a camera.

**Synthetic camera scenes** (`ctest -R glass`, read blind):
- **Scene:** a textured phone 160×90 drifting in a 640×360 picture, with the Hann fade integrated over the shutter. Audio has clicks, our own multitone burst, reverb taps to 80 ms, and room noise.
- **Rates and offsets:** 59.94, 50 and 30 fps, offsets −120 to +81 ms, shutter ¼–1 frame, and noise to −40 dBFS.
- **Result:** every cycle within 0.25 ms of the key, except 30 fps at 1.3 ms. The noise-only channel never produces a train.
- **Bias:** the reading is about 0.2 ms below the key. That is the 50 % onset crossing measured against the wavelet's true start, a constant for K_cal.

**Two FileSource fixes** were needed for these files:
- **Audio start time:** a recorder's audio start is now applied (padded or trimmed) when audio and video come from one file. Without it, the camera file read −77 ms.
- **Oversized frames:** HEVC from iOS decodes to the coded raster (1216×2624), larger than the display size, which broke the pad filter. Frames are now cropped to the display size before padding.

## 6.6 The clock ring's BLITS map (2026-12-11)

Both reference recordings (720p ProRes and the 1080p ProRes) carry coloured
blocks in the clock's ring band, revealed under the hand's dissolving tail.
Measured per frame and angle:

- The whole picture repeats bit-exactly every 720 frames (12.012 s); between
  turns **only** the ring band (1080p radius ~185-203 px) differs. The audio
  (VALID tones) repeats bit-exactly every 4.004 s and has no 12 s content.
- The blocks are a timeline of a 12 s BLITS sequence over three turns
  (nominal seconds, x1.001 at 59.94; t = 0 is a VALID epoch):
  - 0-4.8 s: six 0.6 s blocks with 0.2 s black after each, in Tech 3304
    order L R C LFE Ls Rs = red, green, yellow, purple, lavender, blue;
  - 4.8-9.9 s: red (L and R 1 kHz) 1 s, then 4 x (0.3 s green = L break,
    0.3 s red), then red steady;
  - 9.9-10.1 s black, 10.1-11.8 s grey (2 kHz), 11.8-12.0 s black.
- So Hitomi's "12 s" BLITS is most likely Tech 3304 with a 1.7 s 2 kHz
  section and 0.2 s silences. The earlier guess (section 2 cut short) was
  wrong. **Unconfirmed in audio**: no MatchBox BLITS recording exists yet.
- The hand still turns once per 4 s cycle; the BLITS phase is painted into
  the ring over three turns rather than slowing the hand (corrects the guess
  in spec §3.7).
- Both files start 2.33 frames into the ident turn; their timecodes differ
  (00:00:00;00 vs 01:00:00;00), so the map is not tied to timecode.

Implemented: block codes and the map in `cpp/include/valid/blits_ring.hpp`;
the generator paints it (`ClockConfig::circle`, default `Blits`) and its BLITS
tones default to this 12 s variant locked to three cycles
(`--blits-variant hitomi|ebu`); the reader reports the turn and BLITS phase
from the ring luma alone (`video::read_ring_turn`, status `ring_turn`,
`ring_phase_s`). On both references the read phase is within 15 ms of the
truth at every status line.

## 6.7 Accuracy and longevity audit (2026-12-12)

Every accuracy claim was re-measured on the C++ reader against generator
ground truth (known offsets, in-app loopback, no metadata) and against the
reference media on the Mac.

| Claim | Result |
|---|---|
| Offsets ±1601 ms recovered | Exact after the loopback bias below, all 16 channels |
| Sub-sample steps | Recovered to 0.0002 ms |
| Coherence / polarity | 0.0005 samples (tone timing against the reference channel since Dec 16, see §6.4); inversion flagged on every channel |
| Step change settles | 4–8 s |
| Stream time up to 1e9 s | Within 0.0004 ms |
| Audio −20 dB | 0.0000 ms change |
| Known delays, reference file (Mac) | Audio 5/20/100 ms exact; video +1/+2 frames within 0.0024 ms |
| References (Mac) | 720p +0.4773, 1080p ProRes +0.4793, 1080p H.264 +0.4765 ms |
| Gamma 2.2 / 0.45 | **Fails the old claim**: −0.57 / +0.34 ms (see §6.2 update) |
| Audio SNR | 7 dB still LOCKED (worst cycle 0.70 ms); below ~6 dB now reads LOW_SNR |
| Picture noise | Lock-on now works to σ = 4 code values (failed at σ = 1); at σ = 4 single readings scatter by about ±0.1 ms, up to 0.3 (720p, five noise seeds; corrected 2026-12-30, "within 0.05 ms" came from one). The noise moves the flash's centroid, in proportion to its level |

**Loopback bias.** The generator looped into the reader reads −0.096 ms
at 720p and −0.126 ms at 1080p on every channel, at any offset. −0.0104 ms
of it is audio: the edge model places the gate edge half a sample before
the carrier zero (`car-edge +0.500` in `valid analyze`), a convention the
Python oracle shares, so it applies to real signals too. The rest is the
hand's leading edge on the generator's artwork against the profile's event
angle (a few hundredths of a pixel). It is a constant, below the 0.1 ms
display step at 720p, and calibration (K_cal) absorbs it with the card's
skew; it is not changed in the reader so that the oracle comparison stays
exact.

**Longevity.** Service soak 34 min and analyzer stress 2 h: memory, file
descriptors and threads flat. Fixed from this audit: channels that are
muted or change tone now re-lock (they stayed at a garbage f0); lost audio,
lost video or a stalled input no longer leave a frozen LOCKED (NO_TONE,
NO_VIDEO_EVENT, NO_INPUT within 2 s); stream time that restarts lower no
longer halts the reader; the log rotates daily with 30-day retention and
reports write failures; a DeckLink input that is missing or fails is
re-opened every 5 s; analysis threads are kept rather than recreated every
pass; untagged files decode the same on every ffmpeg build
(since 2026-12-25 tagged ones too: ffmpeg 8 converted the luma of coloured
areas of a BT.709 file on its way to gray, magenta 121 instead of 100).

## 6.8 to 6.16, 6.19, 6.21 to 6.23: the DeckLink IP HD Optical

What was learned on this card is in [DECKLINK_FINDINGS.md](DECKLINK_FINDINGS.md),
under the same numbers. It describes that card and the VALID that ran with it,
not this version. 6.15 is about the PC and stays here.

## 6.15 Two inputs: the analysis must not fill the PC (2026-12-25)

Twelve logical processors (Xeon E5-1650 v3), two 1080p59.94 inputs and the
generator, both inputs made to search for their tones again every 25 s, two
runs of 5 minutes each:

| analysis + tone search threads, per input | pictures without sound | missed output pictures | output restarts |
|---|---|---|---|
| 8 + 3 | 9 | 17 | 4 |
| 8 + 3, below normal priority | 9 | 0 | 0 |
| 3 + 1 | 0 | 0 | 0 |

The once-a-second burst of the analysis filled every processor, and the card's
callback and the sender lost their moment. So with two inputs each has a
small fixed set of threads: half the machine's logical processors, shared
out. The price is that under this load the readings ran up to 5.4 s behind
live, against 3.9 s. Locking took 12 to 16 s, about as before.

Since then each input is also measured from start to end on a thread of its
own, and both inputs' preview pictures are encoded all the time. On the same
PC that takes 31 % of the processor without a page open and 35 % with two pages
listening, their browsers on that PC too, against 40 % and about 50 % (one
page) the day before. Nothing was lost. Only this PC has been measured.

Those figures are for the default preview, 720p at 30 pictures a second. The
1080p60 preview, same test:

| preview | VALID, no page | VALID, two pages | whole PC, no page | whole PC, two pages |
|---|---|---|---|---|
| 720p30 | 31.3 % | 35.3 % | 32.6 % | 47.2 % |
| 1080p60 | 37.8 % | 51.9 % | 39.1 % | 76.4 % |

1080p60 reached 57 to 60 pictures a second and nothing was lost either, but it
leaves little room, so 720p30 stays the default.

## 6.17 A clip that jumps (2026-12-25)

A server that loops a clip jumps in picture and sound at once, to any point of
the 4 s cycle. The picture side starts again there (the hand's phase breaks), but
two kinds of jump gave a wrong value, LOCKED on its first cycle:

- **A dip in brightness before the first flash after the jump**, of 2 to 13 % of
  the picture's middle in the test, was taken for the flash. All 16 channels were
  wrong by the same amount, up to 1.3 s, for one or two cycles. The clock's
  event angle is now kept over the jump: one flash is enough if it finds the
  hand where the flashes before did (within 2 degrees), and any other angle needs
  two flashes that agree. Before the very first two flashes there is nothing to
  compare with, and one dip can still mislead.
- **A jump inside the gap that marks the event in the sound.** The gap's start is
  worked out from its end and lies before the jump, so the mark was paired with
  the old picture: the left legs were up to 670 ms off for one cycle. Marks from
  0.8 s before to 0.1 s after a jump are left out.

In the 12 s after a jump a step of more than 100 ms is shown at once but LOCKED
only when a second cycle agrees.

## 6.18 The clock search: something else in the picture moves more (2026-12-25)

**What was seen.** Our output at 1080i59.94, read back on the card. In 3 of
36 searches the clock was found at (957, 547) with radius 197 px instead of
(959.5, 539.5) with 203. In one run of 20 minutes the hand then seemed to
change phase on every third turn, and the picture fit started over every
12 s, 100 times. The readings stayed right (one sample apart).

**Cause.** The search adds up what moves for one turn and takes the largest
moving area. When the title line above the clock changes once in that time,
half of it (653 x 85 px) is a larger area than the narrow ring the hand
moves on. It was turned down as a clock, and a square 1.4 times the circle
fitted to it was left out before looking again. That square reached down over
the top right of the ring, and the circle was fitted to what was left. Without
the card, one 1080i picture without its title line gives the same wrong
position: (956.7, 546.8), 196.6 px.

**Fix.** Only the moving area itself is left out, 12 px wider all round, up to
four such areas. The log names them when the clock is then found ("clock
search: left out what else moved"). `live_robust_damaged_picture` holds it.

**On the card,** with a saved title line, 1080i59.94, a new start each time:
without the fix the position was wrong in 4 of 4 starts ((957, 546), radius
197 px), with the fix it was right in 6 of 6 ((959.5, 539.5), 203 px), and the
log named both halves of the title line.

**Why the title line changed.** It is the start, not a fault in the output. The
output begins with the generator's own settings. The saved text
(`generator_text.json`) is applied after that as a change (`Panel::start` in
`genpanel.cpp`), and the new pictures go out when they are ready. Pictures
saved from the input show the clock without any text first, then the title and
the two labels appear once, during the clock search. In 106 pictures saved
later the title did not change at all. Without a saved text nothing changes, so
a test without one does not show the fault.

Since 2027-01-01 the output starts with the saved text already in its picture
(`genbridge::start_with_saved_text`), so nothing changes after the start. Text
that cannot be drawn is left out, and the page says why, as before.

**Other picture faults** were tried without the card (20 kinds: fields skipped,
repeated or swapped, pictures shifted, black or grey). One black or half black
picture still moves the circle by up to 6 px, which the hand band then takes up.

## 6.20 Old rows in the picture (2026-12-25)

**What was seen.** A plant source that read 1.1 ms dropped to 0.7 to 0.9 ms
for 16 s now and then, LOCKED on all channels. The sound was exact in every
turn. About 1 of 20 flashes was timed 0.2 to 1.5 ms late, and each stays in
the reading for the four turns the window holds.

**Cause.** On the DeckLink IP HD Optical, like the sound (6.12), the picture
sometimes holds packets from before: parts of rows, bit for bit from one or
two pictures earlier. A probe without VALID kept the clock's inner disc of
every picture round 133 flashes, with the same source on both of the card's
inputs. 51 flashes had odd half rows, 166 in all, the same on both inputs, and
147 were exact copies. They came at other places each time the source's clip
repeated, so they are not in the clip. The card's own loop has none. Whether
the card or something before it does this is not proven.

In a still picture an old row cannot be seen. In the flash it is too bright
while the disc darkens and too dark while it lights up again. Both make the
flash late, and the average over the whole disc took that in.

**Fix.** `video::flash_vertex`: every half row of the disc is timed on its
own. In a clean flash they agree to under 0.001 pictures. Those that do not
are left out, and the flash is timed as before from the rest. Picture noise
pulls all half rows by about as much, so one counts as damaged only when it
pulls eight times as far as is usual in that flash. A flash with nothing to
leave out keeps the value it had. `live_robust_old_rows` puts old
rows into the generator's picture: with 20 % of the middle rows old in every
seventh picture the readings stay within 0.014 ms.

**Not covered.** Old rows elsewhere in the picture only touch the hand's angle,
which is fitted over 16 s and does not show them. Over half of a flash's half
rows damaged is not repaired.
With noise in the picture old rows are only found when they stand out from it:
with a standard deviation of 2 of 255 levels the readings of the damaged
pictures lie within 0.11 ms (0.32 before), with 4 levels within 0.25 (0.39).
Noise alone changes nothing: the readings are the same as without this step.

## 6.24 The operating system's clock is not steady enough for Latency (2026-12-30)

**What was seen.** On the Windows PC our own output, looped back, read a
Latency about 0.5 ms below 0 for hours after a start.

**Cause.** An operating system that follows a time server corrects its clock by
running it fast or slow, by up to 500 ppm. Latency compares two times taken
seconds apart: when the picture was made and when it arrived. At 70 ppm the two
no longer fit.

**Fix.** Every time in VALID is taken from a counter that nothing corrects
(`utc::system_ns()`, on Linux `CLOCK_MONOTONIC_RAW`), and `utc::Clock` takes
that to UTC: from the network card's PTP clock where there is one, else from
the time servers. It also learns the counter's rate. The QR code's time is taken
anew from this clock instead of being left up to 0.2 ms off.

**Checked** with simulated clocks (`test_utc`, `test_ptp`), not on a card: a
counter 80 ppm off PTP gives UTC within 0.01 µs of the simulated truth. Lost
PTP, a stepping clock, a silent or changed grandmaster and a wrong domain are
each noticed.

## 6.25 The reference reading moved with the ffmpeg version (2027-01-01)

The frozen Python reference read the 720p clip at +0.5049 ms on the Ubuntu PC
against the +0.4546 ms in these documents. VALID read +0.4562 ms. Measured on
the same clip, decoded as `filemode` does:

| ffmpeg | luma against the file's own (Y' scaled to 0-255) | Python, profile angle -90.722 | Python, angle from this clip's flash |
|---|---|---|---|
| 6.1.1 | within 1 step | +0.5049 ms | +0.4563 ms, at -90.7176 |
| 7.1.1 | within 1 step, clean-aperture border black | +0.5091 ms | +0.4563 ms, at -90.7173 |
| 9.0.2, Intel | up to about 40 steps off | +0.4412 ms | +0.4563 ms, at -90.7234 |
| 8 or 9, ARM | up to about 40 steps off | +0.4546 ms | |

- **Cause.** From version 8 on, ffmpeg converts to gray through another colour
  matrix (the fault `FileSource` avoids with `setparams`, 6.7; the frozen
  Python does not). That changes the drawn hand's luma and so the angle read
  from it, by about 0.006 deg, which is 0.06 ms.
- **The documented value came from such pictures.** The first 3 pictures stored
  with the original vectors are equal, in every pixel, to what ffmpeg 8.0.1,
  8.1.2 and 9.0.2 give on ARM. The profile's line-model angle belonged to those
  pictures. Used on correct ones, it is off by 0.05 ms.
- **The same version differs between Intel and ARM** from version 8 on. 6.1.1
  gives the same 240 pictures on both.
- **Now.** `export_vectors.py` decodes the reference with ffmpeg 6.1.1 only, and
  checks the pictures by checksum. `event_hand_angle_deg` is calibrated on them:
  -90.7176. Python reads +0.4560 ms, and VALID's largest difference from it over
  all cycles falls from 0.0488 to 0.0005 ms (limit 0.05, unchanged). VALID does
  not use this angle, and its reading is +0.4562 ms before and after, with 6.1.1
  and with 9.0.2.

The +0.4546 ms elsewhere in these documents is the earlier value.

**VALID's fallback angle** (`event_hand_angle_deg_eccentric`), used only while
the flash teaches no angle, came from the same altered pictures. It is now
-90.7323 (was -90.7367), at 720p and at 1080p. Live loop from raw pixels decoded
with 6.1.1; "no flash" means the clock's interior was held still:

| Picture | With the flash | Angle learned from it | No flash, -90.7367 (old) | No flash, -90.7323 |
|---|---|---|---|---|
| 720p reference | +0.4563 ms | -90.7321 | +0.5068 ms | +0.4579 ms |
| upscaled to 1080p, bilinear | +0.4563 ms | -90.7310 | +0.5207 ms | +0.4717 ms |
| upscaled to 1080p, bicubic | +0.4563 ms | -90.7359 | +0.4652 ms | +0.4163 ms |
| upscaled to 1080p, Lanczos | +0.4563 ms | -90.7380 | +0.4414 ms | +0.3925 ms |

- **The raster does not matter.** VALID's own generator, drawn natively, gives
  -90.7466 at 720p and -90.7476 at 1080p: 0.001 deg, 0.01 ms.
- **Sharpening does.** Bicubic and Lanczos scaling overshoot at the hand's edge,
  which moves the edge that is tracked by up to 0.006 deg. Bilinear does not
  overshoot and stays within 0.001 deg of the 720p clip.
- With the flash the reading is the same in every case: the angle is learned
  from the same picture, so the shift cancels. Without it, a sharpened picture
  or another drawing of the clock (the generator: 0.015 deg, 0.16 ms) is read
  that much off.

## 6.26 The clock was 23 ms off after a quick restart (2027-01-01)

**What was seen.** VALID was restarted by its installer. The main time server did
not answer, the fallback did, and for about 12 s VALID's time was 23 ms off. That
touches Latency and the times shown and sent, not lip sync.

**Cause.** Two things together. The server limits how often one machine may ask,
and the two starts asked it twice within 0.3 s. It answers that with `RATE`, which
VALID took for "not synchronised" and tried again every 6 s. By ntpd's rule
(4.2.8p15, `ntp_monitor.c`) it goes on refusing at that pace: it wants 17 s of
silence first. That this server runs ntpd is an assumption; its answers fit. The
fallback's first reply then took 46 ms, so it could be wrong by 23 ms, and the
fallback was asked again only after the main server had missed three times. Why
that one reply was slow is not known.

**Fix.** `utc::Schedule` decides when each server is asked. One that says `RATE`
is left alone for 64 s, longer each time it says so again. One that stays silent
is asked less and less often, since it may be limiting too. The fallback is asked
every 5 s from its first reply on, whatever the main server does. Not sooner:
NIST refuses clients that ask more often than every 4 s. One refusal while the
time in use is good to 1 ms moves nothing, as with one lost reply.

**Checked** in `test_utc`: ntpd's rule replayed over two hours, and a refusal
followed by a 46 ms reply, which is put right after 5 s. Against a real ntpd
4.2.8p15 that had just been asked, the version before this got no time from it in
the 76 s watched; this one was back on it after 64 s. Not yet tried against the server it was
seen with.

## 6.27 Text round the clock read as the flash (2027-01-01)

**What was seen.** VALID reading its own output, with saved text lines: about
15 s after a start one cycle read -354.66 ms on all 16 channels, LOCKED, and
the next one -0.01 again. The hand fit was 15 to 21 degrees off in between.

**Cause.** The flash is found as a dip in the ratio of the clock's inner disc to
the picture from 1.2 to 1.8 ring radii round it, below ONE level for the whole
window of up to 16 s. Saved text goes on air some seconds after a start
(6.18), and where it reaches into that part of the picture the ratio changes for
good: a dip without an end, or one that swallows the real flash.

1. The false flash was 4.366 s after the real one before it. Anything within
   25 % of 4.004 s was taken for the length of a cycle, so the cycle was wrong.
2. With a wrong cycle the line through the hand's angles fits no more, and the
   epoch was then taken from the flash alone: the same false flash.
3. LOCKED counted cycles. How well the hand fitted was shown, not checked.

Any source can do this. Simulated captions that come and go near the clock gave
LOCKED readings of typically 3 to 470 ms, once 1.5 s. Text farther out than 1.8
radii did nothing.

**Fix.**

- Each picture's level is the median of the 61 round it. Text that comes or goes
  moves the level with it.
- The flash must darken the inner disc itself, and have its middle at the same
  time there as in the ratio (0.02 pictures). Text round the clock moves only
  the ratio, a change of brightness mostly the disc.
- Where the ratio is not the same before and after a flash, the flash is timed
  on the disc alone if that is steady, else left out.
- The length of a cycle comes from flashes that find the hand at the same angle.
- LOCKED needs both readings of the clock: a flash within a picture of where the
  hand puts it, in the last five cycles, and a hand that keeps the pace of the
  flashes (0.5 degrees over the window). Otherwise the value is shown, not LOCKED.
  A signal without a hand is read from its flash, LOCKED, as before.

**Ruled out:** the inner disc alone, without the ratio. A picture that gets 20 %
darker then reads 364 ms off.

**Checked** in `test_text_near_clock`, with a 720p generator picture: text that
comes, goes, blinks or counts, text on the disc, a fade and a step in
brightness all read within 0.02 ms. Before, five of the first nine cases were run, and
each failed. Very large text blinking once a second can hide the flash often
enough that LOCKED goes; the values stay right.

**An older card, caught before the merge.** The first version stopped reading
`media/Old Valid.mov`, which has no hand, a shallow flash (0.088) and a
brightness that differs by 0.0018 of the ratio on every other picture. That was
taken for a change beside each flash. Two pictures are now taken together when
a flash's surroundings are checked. The case `flicker` has such a signal and
fails on the first version.
Read again with the fix: 85 readings, 81 LOCKED, each within 0.0001 ms of the
version before this work; no reading of any recording changed its status.

One line of the first version moved a compressed 1080p recording by up to
0.0053 ms: a flash timed again without its damaged strips took its level from
the pictures just round it, not from the whole window. No test needed that, and
with the line as it was the recording reads exactly as before, so it was put back.

**Processing in the chain.** Gamma 0.5 to 2, sharpening, softening, half the
contrast with raised black, and crushed black with clipped white leave readings
and LOCKED as they were, with a hand (`processed`) and with the flash alone
(`processed_flash`). A picture in which nothing moves round the clock from the
start gave no readings at all, before this work too: see 6.28.

## 6.28 A running timecode, a moved picture, a flash without a circle (2027-01-01)

Found in a review of how the flash and the circle are read. Errors are against a
720p generator picture with its true offset of 0.

**A timecode that runs all the time beside the clock** read up to 11.1 ms wrong,
LOCKED, before 6.27 and up to 3.8 ms after it, where its digits began 1.05 to 1.7
ring radii from the centre. From 1.85 radii on it did nothing. *Cause:* the digits
change the level round the clock in every picture. That counts as the picture's
noise, and the limits of 6.27 widen with the noise: 15 times for "the same before
and after the flash", 8 times for "the same middle". *Fix:* the picture round the
clock is split into 36 sectors. What they have in common (a fade) is taken out,
and a sector that still changes by more than 1 %, and by more than three times
what the sectors usually do (noise), is left out of the level (`steady_surround`). With fewer than 12 left, all are used, as before. The same
timecodes now read within 0.04 ms.

**A picture that moved by 10 to 20 % of the ring radius while it was read was
never read again.** *Cause:* the hand is then where it is looked for during half
of each turn only. Each change was taken for a cut to another picture, and each
cut put off the search for the clock by a cycle. *Fix:* cut after cut with
nothing read between them puts it off no more. Reading goes on about 20 s after
the move.

**The centre area.** At a start the clock was looked for up to 25 % of the ring
radius off the centre, later anywhere. Now it is 20 % in both (Jack, Jan 1 2027),
with 2 % more for the search's own error. Farther out nothing is read, the flash
neither, and the log says that the picture is off centre.

**A flash without a circle** was not found at a start, because the clock is found
by what turns. *Fix:* once that search has failed, the flash is looked for where
the profile has the clock: three in a row, evenly apart (20 ms) and within 25 % of
the 4 s cycle. The generator's circle modes Off and Bounce are now read from
their flash.

**Known limits.** A noise reducer or converter that mixes pictures moves flash
and hand, and gamma after one that mixes moves the flash by about 0.3 ms. The
hand's angle is taught by the flash, so the hand confirms that the flash repeats
where it should, not that its first place was right.

Tests: `test_clock_place`, and `timecode` in `test_text_near_clock`.

## 6.29 Latency can be wrong at 5/5 (2027-01-01)

The score is the clocks' own word: PTP that is locked gives 5/5, also when the
grandmaster's time is wrong. On simulated clocks Latency then read 3 ms or 1 s
off at 5/5, and the time server's disagreement was only logged beyond 0.5 s.

**From reading the card driver** (DPDK 26.07, `ice_rxtx.c`), not seen on a card:
it makes 64 bits of a packet's 32 bit arrival time by adding 2^32 ns whenever one
is smaller than the last. MTL sets the card's clock back at each PTP measurement
if it runs fast. A step back longer than the gap between two packets then puts all
stamps of that queue 4.29 s ahead, until nothing came for 4 ms. VALID replaces such
a stamp by the moment the picture's last packet was handed over, so Latency reads
about 16 ms too long at 1080p59.94. The driver's lines on a simulated clock did so.
Jack decided to leave driver and fallback alone until the card shows it. The sign
of it there is `network.stamps_replaced` in the status.

**What is done:** the score is unchanged, and an alert says such faults beside it
(`valid/latency_alert.hpp`).

**A step back of the card's clock** made Latency read low by the step for more than
10 s, in 7 of 9 simulated runs with 5 ms. VALID forgets the arrivals when it
notices the step, but pictures stamped before that could still be waiting to be
read, by up to 0.2 s, and the earliest arrival counts for 10 s. Pictures that
arrived before VALID noticed are now left out. Simulated clocks only.

## 7. Not yet verified

- **Native 1080p59.94 render (§3.5).** The deployment format. The decoder
  is shown working at 1080 geometry on editor re-renders of the 720p
  reference (§6.3), but not on the generator's own 1080p output (stroke
  widths, anti-aliasing). Requires a native 1080p capture. The 1080p source
  read on the card so far is the 720p clip, converted. Audio findings above
  are raster-independent and do carry over.
- **Non-59.94 formats.** Per §1.1 the analyzer must tolerate 720p and
  50 Hz sources. All audio findings here are raster-independent, but the
  *cycle period is not frame-rate-independent*: this source measures
  4.00400 s (240 frames at 59.94), while a 50 Hz source would run a
  commensurate 4.000 s / 200 frames, and §3.7 shows tone length is an
  operator-settable knob besides. The measured-period tracking of §6.3 is
  therefore load-bearing and must never be short-circuited with a
  constant. No 50 Hz reference material is currently available to
  characterize against, so 25 and 50 Hz are not offered (2026-12-25).
- **The rest of the list for the DeckLink IP HD Optical** is in
  [DECKLINK_FINDINGS.md](DECKLINK_FINDINGS.md).
- **Glass through a broadcast camera and a DeckLink.** Only a Mac webcam recording exists (§6.5). Cycle scatter, rolling shutter and K_cal per phone model still need real hardware.
- **Progressive pictures sent as interlaced (PsF).** A 1080p29.97 render
  tagged as interlaced reads 8.35 ms low (sound early): half a field pair,
  because both fields show the same instant while the reader takes the second
  one as half a frame later. Seen with a file (2026-12-25), no such plant
  signal tried. A true 1080i59.94 source is right.
- **Gap depth / mono-sum diagnostic (§6.3).** The gap floor is not
  perfectly silent — low-level carrier leakage around −60 dBFS is present
  near the end of some gaps, far below the −20 dB full-break threshold, so
  the diagnostic is unaffected. Worth confirming on plant signals. The
  diagnostic is built (Dec 2026, `MONO_SUM_SUSPECT`): a loopback pair
  summed to mono dips by −6.7 dB and is flagged within 8 s; no real
  mono-summed capture has been checked yet.

## 8. Method notes

Two bugs found and fixed during this work, recorded because both produce
plausible-looking wrong answers:

- **Phase unwrapping across gaps** biased every frequency estimate ~4.5%
  low. The tone is gated off during gaps, so the phase there is noise;
  unwrapping through it drops cycles. Frequency is now estimated only on
  the longest contiguous tone segment. Channels 2 and 6 then failed
  downstream too — their f₀ was off by +200 Hz, so the ±100 Hz demod
  lowpass rejected the actual tone and leg detection collapsed.
- **`scipy.signal.hilbert` wraps circularly**, contaminating the edges of
  any short window it is called on. Compute the analytic signal once over
  the full channel and slice afterwards.
