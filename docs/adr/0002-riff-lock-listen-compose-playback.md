---
status: proposed
date: 2026-12-29
---

# BloodyKit Riff Lock

## Context

In the owner's distorted electric guitar test, compressed and smeared attacks kept BloodyKit from locking. `OnsetDetector` already computes log-compressed spectral flux, but `DspAnalyzer` feeds discrete peaks to an inter-onset-interval estimator and downbeat PLL. Missed or spurious peaks affect both acquisition and live timing. The owner does not need the drums to follow changes in the riff. Aggregating weak rhythmic cues across several repeats gives acquisition more evidence, and recording against a click gives composition a known grid.

## Decision

1. Stages: Listen → Compose → Playback. The user selects meter by hand (4/4, 3/4 or 6/8; straight/shuffle may still be detected) BEFORE pressing Listen.
2. Listen: the user presses Listen and starts repeating a riff. The app quickly acquires the BPM and locks it (BPM then stays fixed). On lock it starts an audible metronome at that BPM.
3. Bar 1 = the first metronome downbeat after the lock. The app then records the next 2 full bars of riff playing, aligned to the metronome grid, for analysis.
4. Compose: from the 2 analysed bars the app composes a drum track 4 or 8 bars long with variation (e.g. fills/lifts), which loops.
5. Playback: once composed, the drum track starts at a bar boundary and loops at the fixed BPM. Listen is off during playback; drums do NOT react to the guitar. If the user stops playing guitar, drums keep playing until the user presses Stop (no auto-stop).
6. Pressing Listen again during playback repeats the process in the background: the current track keeps playing while a new BPM lock / 2-bar analysis / compose runs, and the new track switches in at the end of a bar.

### Listen

- **Tempo acquisition:** Build a continuous novelty curve from normalized low-band and broadband log spectral flux, smoothing frame-to-frame noise and gating near-silence. Reuse the existing FFT and frame features where useful. Score beat periods with normalized autocorrelation over a rolling several-second buffer, using novelty even when no peak passes the onset threshold. Compare half- and double-time candidates by how well accents fit the selected meter. Use 70–160 main beats per minute as an initial soft preference to tune with fixtures. Group `6/8` as two dotted-quarter beats of three eighth-note pulses when scoring accents.
- **Confidence and feedback:** Require active signal, sufficient peak strength and separation from competing candidates, and a stable winner across overlapping windows. Target roughly 2–4 riff repeats or 4–8 seconds for a typical riff with clear periodicity. If acquisition times out or remains ambiguous, show “Couldn’t lock tempo” and enable Listen for another attempt. During a replacement, keep the current loop running if the attempt fails.
- **Capture:** Use the winning period and the best-supported beat phase to schedule the first accented click at a renderable downbeat. Freeze the grid there. Arm capture before the click and retain exactly the half-open interval from that downbeat through the start of bar 3. Map capture timestamps to the click's presentation time, accounting for queued audio and device latency. A gap inside the take fails the attempt and prompts a retry.

### Compose

- Aggregate novelty and energy into weighted accent grids for each bar. Compare straight 16th-note and triplet-based grids to estimate swing, using the meter's native compound grouping in `6/8`. Preserve the two bars' separate accent maps and summarize RMS energy, spectral brightness, and short low-band bursts with rapid decay as a proxy for palm-mute density.
- Reuse the genre scoring, style override, pattern generator and humanizer with those fixed summaries. Favor kick accents near strong riff accents and use palm-mute density to shape kick density. Use energy and brightness to shape dynamics and cymbal choice, and use the estimated feel for the timekeeping pattern. Build the complete 4- or 8-bar phrase before scheduling it. Repeat the base groove with a planned lift or fill near the end and fix the humanization for the phrase so it repeats consistently.

### Scheduling and UI

- **Audio path:** The CoreAudio callback continues to move samples through preallocated rings. The Blood render worker mixes clicks and drums at their sample offsets and publishes render position and timing information. Both paths keep bounded work and avoid allocation, locks, and analysis in the render path. Clicks and drum hits use absolute engine sample positions derived from their fixed grid origins, so rounding cannot accumulate over loop iterations.
- **Workers:** The DSP worker owns capture, acquisition and two-bar analysis. A background composition job returns a complete phrase. The arranger worker continues scheduling the active loop while the job runs and remains the sole producer of timed events for the renderer. A request ID ties capture, clicks and composition to the current attempt so Stop or a newer Listen can invalidate stale work.
- **Start and replacement:** Start the first loop at the first available downbeat on the click grid once the phrase is ready. For re-Listen, the pending take has its own metronome grid while the active drums keep their grid. Commit the replacement at the earliest end of an active bar that the renderer can still honor. If the renderer has reserved audio through that boundary, use the following bar end. Retire outgoing events at and after the cut and anchor incoming bar 1 at that same sample, including when BPM or meter differs. Use the render frontier and generation ownership to prevent gaps, double triggers, or late hits from the old track.
- **Controls:** Show a meter picker for the next Listen request, separate Listen and Stop buttons, locked BPM, and a stage indicator for Idle, Listen (acquiring or recording bar 1/2), Compose (including waiting for the boundary), and Playback. During replacement, show the playing loop and pending stage together. Provide an independent metronome volume control with mute. Stop cancels pending work and stops active transport. Style selection applies to the next composition.

## Relationship to ADR 0001

[ADR 0001](0001-bloodykit-architecture.md) continues to govern CoreAudio duplex I/O, device and channel selection, the kit and sampler, the animated kit UI and telemetry, the pattern library and generator, and lock-free scheduling. ADR 0002 supersedes live PLL phase and tempo-drift tracking, the Play Along Listening/Locking/Auto-Stop flow, and onset-locked live arrangement and refinement. It also supersedes live meter-change arbitration and pinned meter anchors across tempo changes, as well as tempo-pivot retiming of queued hits. The renderer still owns its reserved blocks. Optional LLM refinement is outside this rollout.

## Consequences

- Playback waits for acquisition, two complete click-aligned bars and composition. Re-Listen lets the drummer keep playing during that wait.
- Repeated rhythmic evidence tolerates indistinct attacks. Sustained or ambiguous playing may require a retry, and a take played away from the click may yield weak accents. When a mic picks up the speakers, the old drums or the click can bias the pending take. Include that setup in manual validation. Later tempo changes require another Listen.
- Verify timing with deterministic tests for tempo and octave selection, capture bounds and dropout, phrase generation, and sample-accurate rendering across many wraps and replacements. When the owner supplies 3–5 distorted-riff WAVs, store them under `tests/fixtures/riffs/` with expected meter, BPM and tolerance, maximum acquisition time, and expected feel or accent positions where identifiable. Feed them in realistic capture chunks through the worker inputs and assert those expectations plus the two-bar window and valid phrase. Manually check physical guitar-interface input, output routing, perceived click/capture alignment, and re-Listen with headphones and speakers.

## Open Questions

- Who chooses 4 versus 8 bars, and what is the default?
- Should `6/8` display BPM in eighth notes as the existing grid does, or in dotted quarters? Should its click mark all six pulses or only the two main beats?
- What is the desired click level during re-Listen while the old drums play, and should the click carry through playback?
- If real-riff trials show octave errors or slow locks, should the UI offer a BPM correction or tap-tempo fallback?

## Phased Rollout

1. **Riff BPM acquisition.** Add the rolling novelty estimator and confidence gate in `src/dsp/onset.blood`, `src/dsp/tempo.blood`, and `src/dsp/dsp_tests.blood`. Done when the estimator returns a stable lock or a clear failure for a selected meter. Test smeared and clipped pulses, half/double-time candidates, silence, noise and nonperiodic input.
2. **Fixed grid, click and capture.** Implement lock-to-click timing and capture in `src/dsp/{analyzer,worker,types,dsp_tests}.blood`, `src/audio_io/{engine,types,ring_buffer,ring_buffer_tests}.blood` and the CoreAudio boundary if timing data is needed there. Done when a session yields exactly two bars from the first click downbeat. Test all meters with synthetic latency, uneven chunks, render reservations, dropouts and cancellation.
3. **Phrase composer.** Turn a completed take into an immutable phrase in `src/dsp/{features,dsp_tests}.blood` and `src/arranger/{style,generator,pattern,arranger_tests}.blood`. Done when either supported phrase length can be generated from the same take with repeatable variation. Test known straight and swung accents, energy, fill placement, and in-range hits for each meter.
4. **Fixed playback and replacement.** Implement loop scheduling and the pending-attempt lifecycle in `src/arranger/{state,scheduler,worker,arranger_tests}.blood` and `src/audio_io/{engine,ring_buffer,ring_buffer_tests}.blood`. Done when the old loop plays until a complete replacement can take over at a safe bar boundary. Test long-run timing, silence during playback, replacement at different BPM and meter, missed boundaries, and stale events after Stop or retry.
5. **Transport cutover.** Wire Listen, Stop, stage and click controls in `src/main.blood`, `src/music.blood`, and `src/ui/{app,app_tests}.blood`. Remove the superseded live path and its obsolete tests in `src/dsp/`, `src/arranger/`, and `src/audio_io/`. Done when the app exposes the staged workflow, including retry while playing. Test UI transitions and late worker replies, then run the full suite.
6. **Distorted-riff validation.** Add the owner-supplied recordings and expectations under `tests/fixtures/riffs/` and exercise them in `src/dsp/dsp_tests.blood` and `src/arranger/arranger_tests.blood`. Tune acquisition with the recordings as needed in `src/dsp/{onset,tempo}.blood`. Done when the fixtures meet their lock and phrase expectations and the owner workflow passes the manual hardware check.
