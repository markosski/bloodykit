---
status: accepted
date: 2026-12-29
---

# BloodyKit Real-Time Virtual Drummer Architecture

BloodyKit is a native macOS virtual drummer written in **Blood** (`v0.0.26`) that listens to live guitar input, locks onto tempo and feel in real time, arranges and plays an accompanying drum track on the fly, and renders an interactive EZDrummer-style animated drumkit in Blood's `pkg/ui`.

## Decision

1. **Language & Native UI (`pkg/ui` + `ui.canvas` + `motion`):** Build the entire application in Blood using `ui.app.run` and render the interactive drumkit as a stylized 2.5D vector scene on `ui.canvas` (shaded triangles, arcs, rings, Bézier strokes, and 60fps spring animations for drum recoil, head ripples, cymbal wobble/shimmer, and hi-hat state).
2. **Real-Time Duplex Audio I/O via Thin CoreAudio FFI Shim:** Because Blood's first-party `pkg/audio` is pure DSP/WAV codecs with no OS audio hardware I/O, isolate hardware capture and playback in a minimal C CoreAudio `AudioUnit` shim (`c/coreaudio_shim.c`, linking `AudioToolbox` and `CoreAudio` via Blood's `Ffi` manifest). Default to macOS system devices with an in-app input/output device and channel picker (guitar interface or mic). Communicate between the real-time audio callback and Blood worker/UI threads exclusively through lock-free SPSC ring buffers.
3. **Drum Kit & Sampler (`superdrummer`-Compatible):** Adopt the 18-articulation canonical `DrumPiece` vocabulary and `kit.json` directory format (velocity layers + round-robin WAV/FLAC samples decoded via Blood's `audio` and `flac` packages), paired with a built-in synthesized drumkit fallback so playback works out of the box with zero external assets. Enforce hi-hat and cymbal choke groups in the polyphonic mixer.
4. **Two-Tier Musical Intelligence (DSP-First + Optional Async LLM):**
   - **Real-time path (zero latency, offline):** Pure-Blood DSP performs spectral-flux onset detection, live BPM + downbeat phase lock (PLL with gentle tempo-drift tracking), and style/energy feature extraction (`Rock`, `Metal`, `Blues`, `Funk`, `Jazz`, `Pop`) to drive a 1-bar lookahead onset-locked groove and fill arranger. v1 scopes time signatures to **`4/4`, `3/4`, and `6/8`** (straight and shuffle), with manual style override pills.
   - **Optional background refinement:** An asynchronous worker using Blood's `http` / `http.tls` packages talks to any **OpenAI-compatible HTTP endpoint** (Ollama, LM Studio, or cloud API via base URL + optional key), sending recent musical context (BPM, meter, onset grid, energy contour) and hot-swapping refined pattern/fill suggestions into the arranger without ever blocking playback.

## System Flow & Module Layout

```text
Guitar / Mic Input
       │
       ▼
┌─────────────────────┐   lock-free ring buf   ┌───────────────────────────────────┐
│ CoreAudio FFI Shim  │ ─────────────────────► │ Live DSP Analyzer                 │
│ (c/coreaudio_shim.c)│                        │ • Spectral-flux onsets            │
│ 48kHz duplex I/O    │                        │ • BPM + downbeat PLL (4/4,3/4,6/8)│
│ 128–256 frame buf   │                        │ • Style, swing & energy features  │
└─────────▲───────────┘                        └────────────────┬──────────────────┘
          │ stereo drum mix                                     ▼
┌─────────┴───────────┐                        ┌───────────────────────────────────┐
│ Polyphonic Sampler  │ ◄─── 1-bar events ──── │ Live Arranger                     │
│ • kit.json WAV/FLAC │                        │ • DSP groove & fill generator     │
│ • Synth fallback    │                        │ • Optional async LLM refinement   │
│ • Choke groups      │                        │   (OpenAI-compatible HTTP)        │
└─────────┬───────────┘                        └───────────────────────────────────┘
          │ hit telemetry (piece, vel, time)
          ▼
┌──────────────────────────────────────────────────────────────────────────────────┐
│ Native UI (pkg/ui + ui.canvas + motion)                                          │
│ • "Play Along" state: Idle → Listening/Locking → Playing Along → Auto-Stop       │
│ • Stylized 2.5D animated drumkit (click-to-audition + live hit animations)       │
│ • Input/output device & channel picker, BPM/style HUD, kit loader, input meter   │
└──────────────────────────────────────────────────────────────────────────────────┘
```

| Module | Responsibility | Blood Packages |
| :--- | :--- | :--- |
| `src/audio_io/` + `c/coreaudio_shim.c` | Duplex CoreAudio capture/playback, device/channel enumeration, lock-free ring buffers | `extern service` FFI (`AudioToolbox`, `CoreAudio`) |
| `src/kit/` | 18-piece `DrumPiece` model, `kit.json` loader, synth fallback, polyphonic mixer + chokes | `audio`, `flac`, `std.json` |
| `src/dsp/` | Spectral-flux onset detector, BPM/phase tracker, swing/energy/brightness features | Pure Blood (`math`, `simd<f32, 4>`) |
| `src/arranger/` | Style classifier, Play Along state machine, 1-bar groove/fill generator, humanizer | Pure Blood |
| `src/llm/` | Optional async OpenAI-compatible HTTP client for background groove/fill refinement | `http`, `http.tls`, `std.json` |
| `src/ui/` | Desktop window, 2.5D `ui.canvas` animated drumkit, transport, device/kit controls | `ui`, `ui.app`, `ui.canvas`, `motion` |

## Considered Options

- **Audio I/O:** Waiting for or building pure-Blood audio I/O vs. wrapping a third-party C library (miniaudio/PortAudio) vs. a thin native CoreAudio shim. Chose a **thin CoreAudio shim** to avoid external C dependency management while keeping full control over duplex latency and macOS device/channel selection behind a swappable `audio_io` boundary.
- **Style Inference & Arrangement:** Pure DSP heuristics vs. LLM-only vs. hybrid. Chose **DSP-first with optional async OpenAI-compatible LLM refinement** because live play-along requires sub-beat responsiveness and offline reliability, while an optional background LLM can enrich fills and variations without adding latency to the audio path.
- **Drumkit Visualization:** Pre-rendered raster sprites (PNG/SVG per piece) vs. procedural 2.5D vector rendering on `ui.canvas`. Chose **procedural 2.5D vector rendering** for resolution independence, zero external art-asset dependencies, and fine-grained spring/shimmer animation per piece.
- **Time Signature Scope (v1):** Odd meters (`5/4`, `7/8`, `9/8`) from day one vs. common meters first. Chose **`4/4`, `3/4`, and `6/8` (straight & shuffle)** first to keep real-time BPM and downbeat lock fast and reliable during live guitar entry; odd meters remain a clean extension in `src/dsp/` and `src/arranger/`.
- **Drum Samples:** Synth-only vs. custom-folder-only vs. both. Chose **both** (built-in synth fallback + `superdrummer` `kit.json` WAV/FLAC loader) so the app plays immediately on first launch while supporting acoustic sample libraries.

## Consequences

- **macOS-first hardware boundary:** `c/coreaudio_shim.c` ties Phase 1 hardware I/O to macOS (`AudioToolbox`/`CoreAudio`); supporting Linux/Windows later only requires implementing the same `audio_io` FFI interface against PipeWire/ALSA or WASAPI.
- **Real-time thread discipline:** The CoreAudio render callback must never allocate, lock, or call into Blood UI/HTTP code. All cross-thread traffic (captured audio, scheduled drum hits, UI hit telemetry) passes through pre-allocated lock-free ring buffers.
- **Meter changes at render boundaries:** If a replacement downbeat would fall inside a reserved render block, keep the existing downbeat and meter for that entire bar. Apply the requested meter at the following bar boundary, starting with a complete bar.
- **Accepted meter boundaries:** Once accepted, the meter boundary and its downbeat stay at the accepted timestamp through subsequent tempo changes. Apply those changes around the fixed anchor and give the first bar in the new meter its full beat count. If consecutive meter changes have fixed both ends of that bar, keep its tempo until the next fixed boundary.
- **Tempo changes and hit ownership:** A hit keeps the timestamp the renderer atomically claimed for it. A tempo pivot updates unclaimed hits, including hits already handed to the render queue, without submitting a second copy.
- **Unclaimed hits at the render frontier:** If a tempo pivot would move an ordinary unclaimed hit into a reserved block, keep its original timestamp. Let the hit expire under the normal overdue policy if that timestamp is no longer playable.
- **Graceful LLM degradation:** If no LLM endpoint is configured, unreachable, or slow, the DSP arranger runs uninterrupted with zero audio glitches.
- **Pre-alpha Blood toolchain:** Blood (`0.0.26`) has no backward-compatibility guarantee before 1.0; keep third-party FFI surface minimal and rely on Blood's first-party `pkg/*` libraries and `blood rewrite` on toolchain upgrades.

## Phased Rollout

1. **Phase 1 — Foundation & Audio:** Blood package scaffold, CoreAudio duplex FFI shim + device/channel picker, 18-piece `DrumKit` (synth fallback + `kit.json` WAV/FLAC loader), polyphonic sampler, and minimal `pkg/ui` pad audition window.
2. **Phase 2 — Animated 2.5D Drumkit UI:** EZDrummer-style `ui.canvas` kit driven by real-time hit telemetry, input level meter, kit folder loader, and "Play Along" transport bar.
3. **Phase 3 — Real-Time DSP:** Spectral-flux onset detector, live BPM + downbeat lock (`4/4`, `3/4`, `6/8`, straight/shuffle), drift tracking, and visual lock feedback.
4. **Phase 4 — Live Groove Arranger:** Multi-genre style classifier, 1-bar lookahead onset-locked groove/fill generator, dynamic section lifts, and auto-stop/resume.
5. **Phase 5 — Optional LLM Refinement:** Async OpenAI-compatible HTTP client feeding pattern/fill refinements into the live arranger.
