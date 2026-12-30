---
status: accepted
date: 2026-12-29
---

# `kit.json` v1 Drum Kit Directory Schema

BloodyKit loads external acoustic and electronic drum kits from a directory containing a `kit.json` manifest and relative WAV/FLAC audio files, aligned with the canonical 18-articulation `superdrummer` vocabulary defined in [0001-bloodykit-architecture.md](0001-bloodykit-architecture.md).

## Decision

Adopt a clean, strict v1 JSON manifest (`kit.json`) at the root of each kit directory:

```json
{
  "schema_version": 1,
  "name": "Acoustic Rock Kit",
  "author": "BloodyKit",
  "description": "18-piece studio acoustic drum kit",
  "pieces": {
    "kick": {
      "gain_db": 0.0,
      "pan": 0.0,
      "layers": [
        {
          "min_velocity": 0.0,
          "max_velocity": 0.5,
          "samples": ["samples/kick_soft_1.wav", "samples/kick_soft_2.wav"]
        },
        {
          "min_velocity": 0.5,
          "max_velocity": 1.0,
          "samples": ["samples/kick_hard_1.flac", "samples/kick_hard_2.flac"]
        }
      ]
    },
    "hh_open": {
      "gain_db": -1.5,
      "pan": -0.45,
      "choke_group": "hihat",
      "chokes": [],
      "layers": [
        {
          "min_velocity": 0.0,
          "max_velocity": 1.0,
          "samples": ["samples/hh_open_1.flac", "samples/hh_open_2.flac"]
        }
      ]
    },
    "hh_closed": {
      "gain_db": -2.0,
      "pan": -0.45,
      "choke_group": "hihat",
      "chokes": ["hihat"],
      "layers": [
        {
          "min_velocity": 0.0,
          "max_velocity": 1.0,
          "samples": ["samples/hh_closed_1.wav", "samples/hh_closed_2.wav"]
        }
      ]
    }
  }
}
```

## Schema Specification

### Top-Level Fields

| Field | Type | Required | Default | Description |
| :--- | :--- | :--- | :--- | :--- |
| `schema_version` | integer | Yes | — | Must be `1`. Unknown versions fail with `UnsupportedSchemaVersion`. |
| `name` | string | No | `"Custom Kit"` | Human-readable kit name. |
| `author` | string | No | `""` | Kit creator or sample library attribution. |
| `description` | string | No | `""` | Short description of the kit. |
| `pieces` | object | Yes | — | Map from canonical `DrumPiece` name to piece definition object. |

### Canonical 18 `DrumPiece` Keys

Keys under `pieces` must be one of the 18 canonical `superdrummer` articulation names; unknown names fail validation with `UnknownPiece`:

- **Kick & Snare:** `kick`, `snare_center`, `snare_rimshot`, `snare_ghost`, `snare_sidestick`
- **Hi-Hat:** `hh_closed`, `hh_half_open`, `hh_open`, `hh_pedal`
- **Toms:** `tom_high`, `tom_mid`, `tom_floor`
- **Cymbals:** `ride_bow`, `ride_bell`, `crash_1`, `crash_2`, `china`, `splash`

Any canonical piece omitted from `pieces` automatically falls back to BloodyKit's built-in 48 kHz synthesized sample so partial kits remain immediately playable across all 18 articulations.

### Piece Object Fields

| Field | Type | Required | Default | Description |
| :--- | :--- | :--- | :--- | :--- |
| `gain_db` | number | No | `0.0` | Linear gain derived via `10^(gain_db / 20)`. Must be finite and in `[-120.0, +24.0]`. |
| `pan` | number | No | Piece default | Stereo pan in `[-1.0, +1.0]` (`-1.0` hard left, `0.0` center, `+1.0` hard right), applied with equal-power panning. |
| `choke_group` | string \| null | No | Piece default | Choke group membership name (e.g., `"hihat"`, `"crash_1"`, `"crash_2"`, `"china"`, `"splash"`, or custom name). |
| `chokes` | string[] | No | Piece default | List of choke group names smoothly faded out (5 ms / 240 frames at 48 kHz) whenever this piece is struck. |
| `layers` | Layer[] | Yes | — | Non-empty array of velocity layers. |

When neither `choke_group` nor `chokes` is specified on a piece, canonical defaults apply:
- `hh_closed`, `hh_half_open`, `hh_open`, and `hh_pedal` belong to `"hihat"`.
- `hh_closed`, `hh_pedal`, and `hh_half_open` choke `"hihat"`.
- `crash_1`, `crash_2`, `china`, and `splash` belong to their respective cymbal groups (`"crash_1"`, `"crash_2"`, `"china"`, `"splash"`).

### Velocity Layer Object Fields

| Field | Type | Required | Default | Description |
| :--- | :--- | :--- | :--- | :--- |
| `min_velocity` | number | No | `0.0` | Lower normalized velocity bound (`0.0 <= min_velocity <= max_velocity <= 1.0`). |
| `max_velocity` | number | No | `1.0` | Upper normalized velocity bound. |
| `samples` | string[] | Yes | — | Non-empty list of kit-relative paths to WAV or FLAC files cycled via per-layer round-robin. |

### Sample Path Safety, Decoding, and Resampling

- **Path safety:** Sample paths must be relative to the kit directory and must not contain absolute roots, backslashes, NUL bytes, or `.` / `..` segments.
- **Supported formats:**
  - **WAV** (`.wav` or `RIFF` header): mono or stereo 8/16/24/32-bit PCM and 32-bit float via Blood's `audio` package.
  - **FLAC** (`.flac` or `fLaC` header): 1–8 channels, 4–32 bits/sample signed integer PCM via Blood's `flac` package (mono duplicated to stereo; multi-channel uses channels 0 and 1).
- **48 kHz normalization on load:** Any sample whose source sample rate differs from `48000` Hz (e.g. 44.1 kHz, 88.2 kHz, 96 kHz) is resampled to interleaved stereo 48 kHz `f32` at load time using 4-point cubic Hermite interpolation, ensuring zero resampling work on the real-time sampler thread.

### Velocity Selection & Round-Robin Semantics

- Layers are sorted ascending by `(min_velocity, max_velocity)` at parse time.
- Given trigger velocity `v` clamped to `[0.0, 1.0]`, the sampler selects the highest-index layer where `min_velocity <= v <= max_velocity`; if `v` falls inside a gap between layers, the nearest interval boundary is selected.
- Each `(piece, layer)` maintains an independent round-robin cursor advancing `(cursor + 1) % samples.len()` on each trigger so repeated hits cycle evenly without consecutive duplicates when `samples.len() > 1`.

## Consequences

- Sample libraries built for `superdrummer` map cleanly onto the 18 canonical piece names with zero runtime string lookups in the audio thread.
- Decoding and 48 kHz resampling happen strictly on load, keeping the polyphonic sampler 100% allocation-free and lock-free during real-time playback.
- Partial kits remain usable out of the box via built-in synth fallback for omitted pieces.
