// BloodyKit CoreAudio (AUHAL) Real-Time Audio Shim (macOS)
//
// Hard real-time safety contract:
// - bk_ca_input_cb and bk_ca_output_cb run on CoreAudio real-time I/O threads.
// - They perform ZERO heap allocations, ZERO locks/mutexes, ZERO blocking syscalls,
//   ZERO Obj-C/CoreFoundation calls, and ZERO Blood/UI callbacks.
// - All cross-thread audio exchange goes strictly through pre-allocated C11
//   atomic lock-free SPSC ring buffers with acquire/release memory ordering.
// - Output is strictly drums-only: captured audio is never mixed into output.

#ifdef __APPLE__

#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>
#include <CoreFoundation/CoreFoundation.h>

#include <math.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define BK_TARGET_SAMPLE_RATE 48000u
#define BK_MIN_BUFFER_FRAMES 128u
#define BK_MAX_BUFFER_FRAMES 256u
#define BK_INPUT_SCRATCH_FRAMES 4096u
#define BK_MAX_INPUT_CHANNELS 32u

// Power-of-2 ring capacities (frames)
#define BK_CAPTURE_RING_CAP 32768u
#define BK_CAPTURE_RING_MASK (BK_CAPTURE_RING_CAP - 1u)

#define BK_PLAYBACK_RING_CAP 16384u
#define BK_PLAYBACK_RING_MASK (BK_PLAYBACK_RING_CAP - 1u)

#define BK_DEVICE_NAME_CAP 128u

// ABI structs shared with src/audio_io/coreaudio.blood (@repr(C))

typedef struct {
    uint32_t device_id;
    uint32_t input_channels;
    uint32_t output_channels;
    uint32_t name_len;
    double nominal_sample_rate;
    uint8_t is_default_input;
    uint8_t is_default_output;
    uint8_t _pad[6];
    uint8_t name[BK_DEVICE_NAME_CAP];
} BkDeviceInfo;

typedef struct {
    uint64_t capture_overruns;
    uint64_t playback_underruns;
    uint64_t output_frames_played;
    uint32_t sample_rate;
    uint32_t hw_input_sample_rate;
    uint32_t hw_output_sample_rate;
    uint32_t buffer_frames;
    uint32_t input_device_id;
    uint32_t input_channel;
    uint32_t input_channel_count;
    uint32_t output_device_id;
    uint32_t output_channel_count;
    uint32_t input_peak_bits;
    uint32_t input_rms_bits;
    uint32_t playback_buffered_frames;
    uint32_t input_latency_frames;
    uint32_t output_latency_frames;
    uint8_t running;
    uint8_t input_active;
    uint8_t output_active;
    uint8_t _pad[5];
} BkStreamStatus;

// Lock-free SPSC ring buffer for mono f32 frames (capture: RT input -> consumer)
typedef struct {
    _Alignas(64) _Atomic uint64_t write_pos;
    _Alignas(64) _Atomic uint64_t read_pos;
    _Alignas(64) float data[BK_CAPTURE_RING_CAP];
} BkCaptureRing;

// Lock-free SPSC ring buffer for interleaved stereo f32 frames (playback: producer -> RT output)
typedef struct {
    _Alignas(64) _Atomic uint64_t write_pos;
    _Alignas(64) _Atomic uint64_t read_pos;
    _Alignas(64) float data[BK_PLAYBACK_RING_CAP * 2u];
} BkPlaybackRing;

typedef struct {
    AudioUnit input_unit;
    AudioUnit output_unit;

    // Pre-allocated before AudioOutputUnitStart; freed only after AudioOutputUnitStop.
    float *input_scratch;
    uint32_t input_scratch_frames;
    uint32_t input_scratch_channels;

    // Immutable while units are running.
    uint32_t running;
    uint32_t input_active;
    uint32_t output_active;
    uint32_t buffer_frames;
    uint32_t input_device_id;
    uint32_t input_channel;
    uint32_t input_channel_count;
    uint32_t output_device_id;
    uint32_t output_channel_count;
    uint32_t input_latency_frames;
    uint32_t output_latency_frames;
    double hw_input_sr;
    double hw_output_sr;

    // RT-thread-private resampler states (never touched by other threads while running).
    double in_resample_phase;
    float in_prev_sample;
    uint32_t in_has_prev;

    double out_resample_phase;
    float out_cur_l;
    float out_cur_r;
    float out_next_l;
    float out_next_r;
    uint32_t out_has_pair;

    // Lock-free atomic telemetry (updated by RT threads, read by UI/control thread).
    _Alignas(64) _Atomic uint32_t input_peak_bits;
    _Atomic uint32_t input_rms_bits;
    _Atomic uint64_t capture_overruns;
    _Atomic uint64_t playback_underruns;
    _Atomic uint64_t output_frames_played;

    // Lock-free SPSC rings.
    BkCaptureRing capture_ring;
    BkPlaybackRing playback_ring;
} BkCoreAudioEngine;

static inline uint32_t bk_f32_to_bits(float v) {
    uint32_t bits = 0u;
    memcpy(&bits, &v, sizeof(bits));
    return bits;
}

static inline float bk_bits_to_f32(uint32_t bits) {
    float v = 0.0f;
    memcpy(&v, &bits, sizeof(v));
    return v;
}

// Lock-free monotonic peak-hold for non-negative finite floats (cleared on UI status read).
static inline void bk_atomic_max_f32(_Atomic uint32_t *slot, float candidate) {
    if (!(candidate > 0.0f) || !isfinite(candidate)) {
        return;
    }
    uint32_t cur_bits = atomic_load_explicit(slot, memory_order_relaxed);
    for (;;) {
        float cur = bk_bits_to_f32(cur_bits);
        if (candidate <= cur) {
            return;
        }
        uint32_t next_bits = bk_f32_to_bits(candidate);
        if (atomic_compare_exchange_weak_explicit(
                slot,
                &cur_bits,
                next_bits,
                memory_order_relaxed,
                memory_order_relaxed
            )) {
            return;
        }
    }
}

// Observer-safe buffered frame count: loads read_pos before write_pos and clamps to [0, cap].
static inline uint64_t bk_playback_ring_buffered_safe(const BkPlaybackRing *r) {
    uint64_t rd = atomic_load_explicit(&r->read_pos, memory_order_acquire);
    uint64_t w = atomic_load_explicit(&r->write_pos, memory_order_acquire);
    if (w <= rd) {
        return 0u;
    }
    uint64_t diff = w - rd;
    return diff > BK_PLAYBACK_RING_CAP ? BK_PLAYBACK_RING_CAP : diff;
}

static inline void bk_capture_ring_reset(BkCaptureRing *r) {
    atomic_store_explicit(&r->write_pos, 0u, memory_order_relaxed);
    atomic_store_explicit(&r->read_pos, 0u, memory_order_relaxed);
}

static inline void bk_playback_ring_reset(BkPlaybackRing *r) {
    atomic_store_explicit(&r->write_pos, 0u, memory_order_relaxed);
    atomic_store_explicit(&r->read_pos, 0u, memory_order_relaxed);
}

// Called ONLY on RT input thread (single producer).
static inline bool bk_capture_ring_push_one(BkCaptureRing *r, float sample) {
    uint64_t w = atomic_load_explicit(&r->write_pos, memory_order_relaxed);
    uint64_t rd = atomic_load_explicit(&r->read_pos, memory_order_acquire);
    if ((w - rd) >= BK_CAPTURE_RING_CAP) {
        return false;
    }
    r->data[w & BK_CAPTURE_RING_MASK] = sample;
    atomic_store_explicit(&r->write_pos, w + 1u, memory_order_release);
    return true;
}

// Called ONLY on RT output thread (single consumer).
static inline bool bk_playback_ring_pop_one(BkPlaybackRing *r, float *out_l, float *out_r) {
    uint64_t rd = atomic_load_explicit(&r->read_pos, memory_order_relaxed);
    uint64_t w = atomic_load_explicit(&r->write_pos, memory_order_acquire);
    if (rd == w) {
        return false;
    }
    uint64_t idx = (rd & BK_PLAYBACK_RING_MASK) * 2u;
    *out_l = r->data[idx];
    *out_r = r->data[idx + 1u];
    atomic_store_explicit(&r->read_pos, rd + 1u, memory_order_release);
    return true;
}

// ============================================================================
// REAL-TIME AUDIO CALLBACKS (ZERO ALLOCS, ZERO LOCKS, ZERO BLOCKING CALLS)
// ============================================================================

static OSStatus bk_ca_input_cb(
    void *inRefCon,
    AudioUnitRenderActionFlags *ioActionFlags,
    const AudioTimeStamp *inTimeStamp,
    UInt32 inBusNumber,
    UInt32 inNumberFrames,
    AudioBufferList *ioData
) {
    (void)ioData;
    BkCoreAudioEngine *eng = (BkCoreAudioEngine *)inRefCon;
    if (!eng || !eng->input_scratch || inNumberFrames == 0u) {
        return noErr;
    }
    if (inNumberFrames > eng->input_scratch_frames) {
        double hw_sr = eng->hw_input_sr > 0.0 ? eng->hw_input_sr : (double)BK_TARGET_SAMPLE_RATE;
        double scaled = ((double)inNumberFrames * (double)BK_TARGET_SAMPLE_RATE) / hw_sr;
        uint64_t dropped = (scaled > 0.0 && isfinite(scaled)) ? (uint64_t)(scaled + 0.5) : (uint64_t)inNumberFrames;
        if (dropped == 0u) {
            dropped = (uint64_t)inNumberFrames;
        }
        atomic_fetch_add_explicit(&eng->capture_overruns, dropped, memory_order_relaxed);
        return noErr;
    }

    uint32_t hw_ch = eng->input_scratch_channels;
    if (hw_ch == 0u) {
        return noErr;
    }

    AudioBufferList abl;
    abl.mNumberBuffers = 1u;
    abl.mBuffers[0].mNumberChannels = hw_ch;
    abl.mBuffers[0].mDataByteSize = inNumberFrames * hw_ch * (UInt32)sizeof(float);
    abl.mBuffers[0].mData = eng->input_scratch;

    OSStatus status = AudioUnitRender(
        eng->input_unit,
        ioActionFlags,
        inTimeStamp,
        inBusNumber,
        inNumberFrames,
        &abl
    );
    if (status != noErr) {
        return status;
    }

    const float *buf = (const float *)abl.mBuffers[0].mData;
    uint32_t actual_ch = abl.mBuffers[0].mNumberChannels > 0u ? abl.mBuffers[0].mNumberChannels : hw_ch;
    if (!buf || actual_ch == 0u) {
        return noErr;
    }
    uint32_t bytes_per_frame = actual_ch * (uint32_t)sizeof(float);
    uint32_t avail_frames = bytes_per_frame > 0u ? (abl.mBuffers[0].mDataByteSize / bytes_per_frame) : 0u;
    UInt32 frames_to_process = inNumberFrames < avail_frames ? inNumberFrames : avail_frames;
    if (frames_to_process == 0u) {
        return noErr;
    }

    uint32_t sel_ch = eng->input_channel < actual_ch ? eng->input_channel : 0u;

    float peak = 0.0f;
    double sum_sq = 0.0;
    const double hw_sr = eng->hw_input_sr > 0.0 ? eng->hw_input_sr : (double)BK_TARGET_SAMPLE_RATE;
    const bool direct_48k = fabs(hw_sr - (double)BK_TARGET_SAMPLE_RATE) < 0.5;

    if (direct_48k) {
        // Fast path: 1:1 push at 48 kHz
        uint64_t w = atomic_load_explicit(&eng->capture_ring.write_pos, memory_order_relaxed);
        uint64_t rd = atomic_load_explicit(&eng->capture_ring.read_pos, memory_order_acquire);
        uint64_t free_slots = BK_CAPTURE_RING_CAP - (w - rd);
        uint64_t pushed = 0u;

        for (UInt32 i = 0u; i < frames_to_process; ++i) {
            float s = buf[(uint64_t)i * actual_ch + sel_ch];
            float a = fabsf(s);
            if (a > peak) {
                peak = a;
            }
            sum_sq += (double)s * (double)s;

            if (pushed < free_slots) {
                eng->capture_ring.data[(w + pushed) & BK_CAPTURE_RING_MASK] = s;
                pushed += 1u;
            } else {
                atomic_fetch_add_explicit(&eng->capture_overruns, 1u, memory_order_relaxed);
            }
        }
        if (pushed > 0u) {
            atomic_store_explicit(&eng->capture_ring.write_pos, w + pushed, memory_order_release);
        }
    } else {
        // Zero-allocation linear resampling from hw_sr -> 48000 Hz
        const double step = hw_sr / (double)BK_TARGET_SAMPLE_RATE;
        double phase = eng->in_resample_phase;
        float prev = eng->in_prev_sample;

        for (UInt32 i = 0u; i < frames_to_process; ++i) {
            float cur = buf[(uint64_t)i * actual_ch + sel_ch];
            float a = fabsf(cur);
            if (a > peak) {
                peak = a;
            }
            sum_sq += (double)cur * (double)cur;

            if (!eng->in_has_prev) {
                prev = cur;
                eng->in_has_prev = 1u;
                phase = 0.0;
                continue;
            }

            while (phase < 1.0) {
                float out_s = prev + (cur - prev) * (float)phase;
                if (!bk_capture_ring_push_one(&eng->capture_ring, out_s)) {
                    atomic_fetch_add_explicit(&eng->capture_overruns, 1u, memory_order_relaxed);
                }
                phase += step;
            }
            phase -= 1.0;
            prev = cur;
        }
        eng->in_resample_phase = phase;
        eng->in_prev_sample = prev;
    }

    float rms = sqrtf((float)(sum_sq / (double)frames_to_process));
    bk_atomic_max_f32(&eng->input_peak_bits, peak);
    bk_atomic_max_f32(&eng->input_rms_bits, rms);
    return noErr;
}

static OSStatus bk_ca_output_cb(
    void *inRefCon,
    AudioUnitRenderActionFlags *ioActionFlags,
    const AudioTimeStamp *inTimeStamp,
    UInt32 inBusNumber,
    UInt32 inNumberFrames,
    AudioBufferList *ioData
) {
    (void)ioActionFlags;
    (void)inTimeStamp;
    (void)inBusNumber;

    BkCoreAudioEngine *eng = (BkCoreAudioEngine *)inRefCon;
    if (!ioData || ioData->mNumberBuffers == 0u || inNumberFrames == 0u) {
        return noErr;
    }

    // Zero all output buffers first (guarantees silence on underrun or extra channels).
    for (UInt32 b = 0u; b < ioData->mNumberBuffers; ++b) {
        if (ioData->mBuffers[b].mData && ioData->mBuffers[b].mDataByteSize > 0u) {
            memset(ioData->mBuffers[b].mData, 0, ioData->mBuffers[b].mDataByteSize);
        }
    }

    if (!eng) {
        return noErr;
    }

    const bool interleaved = (ioData->mNumberBuffers == 1u);
    float *interleaved_out = interleaved ? (float *)ioData->mBuffers[0].mData : NULL;
    uint32_t out_ch = interleaved ? ioData->mBuffers[0].mNumberChannels : ioData->mNumberBuffers;
    float *out_l_buf = (!interleaved && ioData->mNumberBuffers >= 1u) ? (float *)ioData->mBuffers[0].mData : NULL;
    float *out_r_buf = (!interleaved && ioData->mNumberBuffers >= 2u) ? (float *)ioData->mBuffers[1].mData : NULL;

    // Bounds-guard against undersized AudioBufferList byte capacities.
    UInt32 frames_to_write = inNumberFrames;
    if (interleaved) {
        if (!interleaved_out || out_ch == 0u) {
            return noErr;
        }
        uint32_t cap_frames = ioData->mBuffers[0].mDataByteSize / (out_ch * (uint32_t)sizeof(float));
        if (cap_frames < frames_to_write) {
            frames_to_write = cap_frames;
        }
    } else {
        uint32_t cap_frames = inNumberFrames;
        if (out_l_buf) {
            uint32_t lf = ioData->mBuffers[0].mDataByteSize / (uint32_t)sizeof(float);
            if (lf < cap_frames) {
                cap_frames = lf;
            }
        }
        if (out_r_buf) {
            uint32_t rf = ioData->mBuffers[1].mDataByteSize / (uint32_t)sizeof(float);
            if (rf < cap_frames) {
                cap_frames = rf;
            }
        }
        frames_to_write = cap_frames;
    }
    if (frames_to_write == 0u) {
        return noErr;
    }

    const double hw_sr = eng->hw_output_sr > 0.0 ? eng->hw_output_sr : (double)BK_TARGET_SAMPLE_RATE;
    const bool direct_48k = fabs(hw_sr - (double)BK_TARGET_SAMPLE_RATE) < 0.5;
    uint64_t underrun_hit = 0u;

    if (direct_48k) {
        uint64_t rd = atomic_load_explicit(&eng->playback_ring.read_pos, memory_order_relaxed);
        uint64_t w = atomic_load_explicit(&eng->playback_ring.write_pos, memory_order_acquire);
        uint64_t avail = w - rd;
        uint64_t to_read = (uint64_t)frames_to_write < avail ? (uint64_t)frames_to_write : avail;

        for (uint64_t i = 0u; i < to_read; ++i) {
            uint64_t idx = ((rd + i) & BK_PLAYBACK_RING_MASK) * 2u;
            float l = eng->playback_ring.data[idx];
            float r = eng->playback_ring.data[idx + 1u];

            if (interleaved && interleaved_out) {
                if (out_ch >= 2u) {
                    interleaved_out[i * out_ch] = l;
                    interleaved_out[i * out_ch + 1u] = r;
                } else if (out_ch == 1u) {
                    interleaved_out[i] = 0.5f * (l + r);
                }
            } else {
                if (out_l_buf) {
                    out_l_buf[i] = l;
                }
                if (out_r_buf) {
                    out_r_buf[i] = r;
                }
            }
        }
        if (to_read > 0u) {
            atomic_store_explicit(&eng->playback_ring.read_pos, rd + to_read, memory_order_release);
        }
        if (to_read < (uint64_t)frames_to_write) {
            underrun_hit = 1u;
        }
    } else {
        // Zero-allocation linear resampling from 48000 Hz -> hw_output_sr
        const double step = (double)BK_TARGET_SAMPLE_RATE / hw_sr;
        double phase = eng->out_resample_phase;

        for (UInt32 i = 0u; i < frames_to_write; ++i) {
            if (!eng->out_has_pair) {
                float l0 = 0.0f, r0 = 0.0f, l1 = 0.0f, r1 = 0.0f;
                if (bk_playback_ring_pop_one(&eng->playback_ring, &l0, &r0)) {
                    eng->out_cur_l = l0;
                    eng->out_cur_r = r0;
                    if (bk_playback_ring_pop_one(&eng->playback_ring, &l1, &r1)) {
                        eng->out_next_l = l1;
                        eng->out_next_r = r1;
                    } else {
                        eng->out_next_l = l0;
                        eng->out_next_r = r0;
                        underrun_hit = 1u;
                    }
                    eng->out_has_pair = 1u;
                    phase = 0.0;
                } else {
                    underrun_hit = 1u;
                    continue;
                }
            }

            while (phase >= 1.0) {
                phase -= 1.0;
                eng->out_cur_l = eng->out_next_l;
                eng->out_cur_r = eng->out_next_r;
                float nl = 0.0f, nr = 0.0f;
                if (bk_playback_ring_pop_one(&eng->playback_ring, &nl, &nr)) {
                    eng->out_next_l = nl;
                    eng->out_next_r = nr;
                } else {
                    eng->out_next_l = 0.0f;
                    eng->out_next_r = 0.0f;
                    underrun_hit = 1u;
                }
            }

            float t = (float)phase;
            float l = eng->out_cur_l + (eng->out_next_l - eng->out_cur_l) * t;
            float r = eng->out_cur_r + (eng->out_next_r - eng->out_cur_r) * t;
            phase += step;

            if (interleaved && interleaved_out) {
                if (out_ch >= 2u) {
                    interleaved_out[(uint64_t)i * out_ch] = l;
                    interleaved_out[(uint64_t)i * out_ch + 1u] = r;
                } else if (out_ch == 1u) {
                    interleaved_out[i] = 0.5f * (l + r);
                }
            } else {
                if (out_l_buf) {
                    out_l_buf[i] = l;
                }
                if (out_r_buf) {
                    out_r_buf[i] = r;
                }
            }
        }
        eng->out_resample_phase = phase;
    }

    if (underrun_hit) {
        atomic_fetch_add_explicit(&eng->playback_underruns, 1u, memory_order_relaxed);
    }
    atomic_fetch_add_explicit(&eng->output_frames_played, (uint64_t)frames_to_write, memory_order_relaxed);
    return noErr;
}

// ============================================================================
// NON-REAL-TIME HELPERS (CONTROL / DEVICE ENUMERATION / LIFECYCLE)
// ============================================================================

static AudioDeviceID bk_get_default_device(AudioObjectPropertySelector selector) {
    AudioObjectPropertyAddress addr = {
        selector,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    AudioDeviceID dev_id = kAudioObjectUnknown;
    UInt32 size = (UInt32)sizeof(dev_id);
    OSStatus err = AudioObjectGetPropertyData(
        kAudioObjectSystemObject,
        &addr,
        0u,
        NULL,
        &size,
        &dev_id
    );
    if (err != noErr) {
        return kAudioObjectUnknown;
    }
    return dev_id;
}

static uint32_t bk_get_device_channels(AudioDeviceID dev_id, AudioObjectPropertyScope scope) {
    AudioObjectPropertyAddress addr = {
        kAudioDevicePropertyStreamConfiguration,
        scope,
        kAudioObjectPropertyElementMain
    };
    UInt32 size = 0u;
    if (AudioObjectGetPropertyDataSize(dev_id, &addr, 0u, NULL, &size) != noErr || size == 0u) {
        return 0u;
    }
    AudioBufferList *list = (AudioBufferList *)malloc(size);
    if (!list) {
        return 0u;
    }
    uint32_t total = 0u;
    if (AudioObjectGetPropertyData(dev_id, &addr, 0u, NULL, &size, list) == noErr) {
        for (UInt32 i = 0u; i < list->mNumberBuffers; ++i) {
            total += list->mBuffers[i].mNumberChannels;
        }
    }
    free(list);
    return total;
}

static double bk_get_device_sample_rate(AudioDeviceID dev_id) {
    AudioObjectPropertyAddress addr = {
        kAudioDevicePropertyNominalSampleRate,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    Float64 sr = (Float64)BK_TARGET_SAMPLE_RATE;
    UInt32 size = (UInt32)sizeof(sr);
    if (AudioObjectGetPropertyData(dev_id, &addr, 0u, NULL, &size, &sr) != noErr || sr <= 0.0) {
        return (double)BK_TARGET_SAMPLE_RATE;
    }
    return (double)sr;
}

static void bk_try_set_device_sample_rate(AudioDeviceID dev_id, double target_sr) {
    AudioObjectPropertyAddress addr = {
        kAudioDevicePropertyNominalSampleRate,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    Boolean settable = false;
    if (AudioObjectIsPropertySettable(dev_id, &addr, &settable) != noErr || !settable) {
        return;
    }
    Float64 sr = (Float64)target_sr;
    (void)AudioObjectSetPropertyData(dev_id, &addr, 0u, NULL, (UInt32)sizeof(sr), &sr);
}

static uint32_t bk_try_set_buffer_frames(AudioDeviceID dev_id, uint32_t preferred) {
    uint32_t clamped = preferred;
    if (clamped < BK_MIN_BUFFER_FRAMES) {
        clamped = BK_MIN_BUFFER_FRAMES;
    }
    if (clamped > BK_MAX_BUFFER_FRAMES) {
        clamped = BK_MAX_BUFFER_FRAMES;
    }
    AudioObjectPropertyAddress addr = {
        kAudioDevicePropertyBufferFrameSize,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    Boolean settable = false;
    if (AudioObjectIsPropertySettable(dev_id, &addr, &settable) == noErr && settable) {
        UInt32 val = clamped;
        (void)AudioObjectSetPropertyData(dev_id, &addr, 0u, NULL, (UInt32)sizeof(val), &val);
    }
    UInt32 actual = clamped;
    UInt32 size = (UInt32)sizeof(actual);
    if (AudioObjectGetPropertyData(dev_id, &addr, 0u, NULL, &size, &actual) == noErr && actual > 0u) {
        return actual;
    }
    return clamped;
}

static uint32_t bk_get_device_name(AudioDeviceID dev_id, uint8_t *dst, uint32_t dst_cap) {
    memset(dst, 0, dst_cap);
    AudioObjectPropertyAddress addr = {
        kAudioObjectPropertyName,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    CFStringRef name_ref = NULL;
    UInt32 size = (UInt32)sizeof(name_ref);
    if (AudioObjectGetPropertyData(dev_id, &addr, 0u, NULL, &size, &name_ref) != noErr || !name_ref) {
        const char *fallback = "Audio Device";
        size_t n = strlen(fallback);
        if (n >= dst_cap) {
            n = dst_cap - 1u;
        }
        memcpy(dst, fallback, n);
        return (uint32_t)n;
    }
    Boolean ok = CFStringGetCString(name_ref, (char *)dst, (CFIndex)dst_cap, kCFStringEncodingUTF8);
    CFRelease(name_ref);
    if (!ok) {
        dst[0] = '\0';
        return 0u;
    }
    return (uint32_t)strlen((const char *)dst);
}

static uint32_t bk_get_device_latency_engine_frames(
    AudioDeviceID dev_id,
    AudioObjectPropertyScope scope,
    double hw_sr,
    uint32_t io_buf_frames
) {
    uint64_t hw_frames = (uint64_t)io_buf_frames;

    UInt32 dev_latency = 0u;
    UInt32 size = (UInt32)sizeof(dev_latency);
    AudioObjectPropertyAddress lat_addr = {
        kAudioDevicePropertyLatency,
        scope,
        kAudioObjectPropertyElementMain
    };
    if (AudioObjectGetPropertyData(dev_id, &lat_addr, 0u, NULL, &size, &dev_latency) == noErr) {
        hw_frames += (uint64_t)dev_latency;
    }

    UInt32 safety = 0u;
    size = (UInt32)sizeof(safety);
    AudioObjectPropertyAddress safety_addr = {
        kAudioDevicePropertySafetyOffset,
        scope,
        kAudioObjectPropertyElementMain
    };
    if (AudioObjectGetPropertyData(dev_id, &safety_addr, 0u, NULL, &size, &safety) == noErr) {
        hw_frames += (uint64_t)safety;
    }

    AudioObjectPropertyAddress streams_addr = {
        kAudioDevicePropertyStreams,
        scope,
        kAudioObjectPropertyElementMain
    };
    UInt32 streams_size = 0u;
    if (AudioObjectGetPropertyDataSize(dev_id, &streams_addr, 0u, NULL, &streams_size) == noErr
        && streams_size >= (UInt32)sizeof(AudioStreamID)) {
        AudioStreamID *streams = (AudioStreamID *)malloc(streams_size);
        if (streams) {
            if (AudioObjectGetPropertyData(dev_id, &streams_addr, 0u, NULL, &streams_size, streams) == noErr
                && streams_size >= (UInt32)sizeof(AudioStreamID)) {
                UInt32 stream_lat = 0u;
                UInt32 slat_size = (UInt32)sizeof(stream_lat);
                AudioObjectPropertyAddress slat_addr = {
                    kAudioStreamPropertyLatency,
                    kAudioObjectPropertyScopeGlobal,
                    kAudioObjectPropertyElementMain
                };
                if (AudioObjectGetPropertyData(streams[0], &slat_addr, 0u, NULL, &slat_size, &stream_lat) == noErr) {
                    hw_frames += (uint64_t)stream_lat;
                }
            }
            free(streams);
        }
    }

    double sr = hw_sr > 0.0 ? hw_sr : (double)BK_TARGET_SAMPLE_RATE;
    double scaled = ((double)hw_frames * (double)BK_TARGET_SAMPLE_RATE) / sr;
    if (!(scaled > 0.0) || !isfinite(scaled)) {
        return 0u;
    }
    if (scaled >= (double)UINT32_MAX) {
        return UINT32_MAX;
    }
    return (uint32_t)(scaled + 0.5);
}

static AudioDeviceID *bk_list_all_device_ids(uint32_t *out_count) {
    *out_count = 0u;
    AudioObjectPropertyAddress addr = {
        kAudioHardwarePropertyDevices,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    UInt32 size = 0u;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &addr, 0u, NULL, &size) != noErr || size == 0u) {
        return NULL;
    }
    AudioDeviceID *ids = (AudioDeviceID *)malloc(size);
    if (!ids) {
        return NULL;
    }
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0u, NULL, &size, ids) != noErr) {
        free(ids);
        return NULL;
    }
    *out_count = size / (UInt32)sizeof(AudioDeviceID);
    return ids;
}

static int32_t bk_setup_output_unit(BkCoreAudioEngine *eng, AudioDeviceID dev_id, uint32_t preferred_buf) {
    AudioComponentDescription desc;
    memset(&desc, 0, sizeof(desc));
    desc.componentType = kAudioUnitType_Output;
    desc.componentSubType = kAudioUnitSubType_HALOutput;
    desc.componentManufacturer = kAudioUnitManufacturer_Apple;

    AudioComponent comp = AudioComponentFindNext(NULL, &desc);
    if (!comp) {
        return -1;
    }
    AudioUnit unit = NULL;
    if (AudioComponentInstanceNew(comp, &unit) != noErr || !unit) {
        return -2;
    }

    UInt32 enable_io = 1u;
    UInt32 disable_io = 0u;
    OSStatus err = AudioUnitSetProperty(
        unit,
        kAudioOutputUnitProperty_EnableIO,
        kAudioUnitScope_Output,
        0u,
        &enable_io,
        (UInt32)sizeof(enable_io)
    );
    if (err != noErr) {
        AudioComponentInstanceDispose(unit);
        return -3;
    }
    err = AudioUnitSetProperty(
        unit,
        kAudioOutputUnitProperty_EnableIO,
        kAudioUnitScope_Input,
        1u,
        &disable_io,
        (UInt32)sizeof(disable_io)
    );
    if (err != noErr) {
        AudioComponentInstanceDispose(unit);
        return -4;
    }

    err = AudioUnitSetProperty(
        unit,
        kAudioOutputUnitProperty_CurrentDevice,
        kAudioUnitScope_Global,
        0u,
        &dev_id,
        (UInt32)sizeof(dev_id)
    );
    if (err != noErr) {
        AudioComponentInstanceDispose(unit);
        return -5;
    }

    bk_try_set_device_sample_rate(dev_id, (double)BK_TARGET_SAMPLE_RATE);
    eng->buffer_frames = bk_try_set_buffer_frames(dev_id, preferred_buf);

    AudioStreamBasicDescription hw_fmt;
    memset(&hw_fmt, 0, sizeof(hw_fmt));
    UInt32 fmt_size = (UInt32)sizeof(hw_fmt);
    if (AudioUnitGetProperty(unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Output, 0u, &hw_fmt, &fmt_size) != noErr) {
        hw_fmt.mSampleRate = bk_get_device_sample_rate(dev_id);
        hw_fmt.mChannelsPerFrame = 2u;
    }
    double hw_out_sr = hw_fmt.mSampleRate > 0.0 ? hw_fmt.mSampleRate : (double)BK_TARGET_SAMPLE_RATE;
    uint32_t out_ch_count = hw_fmt.mChannelsPerFrame > 0u ? hw_fmt.mChannelsPerFrame : 2u;

    AudioStreamBasicDescription client_fmt;
    memset(&client_fmt, 0, sizeof(client_fmt));
    client_fmt.mSampleRate = hw_out_sr;
    client_fmt.mFormatID = kAudioFormatLinearPCM;
    client_fmt.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
    client_fmt.mBitsPerChannel = 32u;
    client_fmt.mChannelsPerFrame = 2u;
    client_fmt.mFramesPerPacket = 1u;
    client_fmt.mBytesPerFrame = 2u * (UInt32)sizeof(float);
    client_fmt.mBytesPerPacket = client_fmt.mBytesPerFrame;

    err = AudioUnitSetProperty(
        unit,
        kAudioUnitProperty_StreamFormat,
        kAudioUnitScope_Input,
        0u,
        &client_fmt,
        (UInt32)sizeof(client_fmt)
    );
    if (err != noErr) {
        AudioComponentInstanceDispose(unit);
        return -6;
    }

    UInt32 max_frames = BK_INPUT_SCRATCH_FRAMES;
    (void)AudioUnitSetProperty(
        unit,
        kAudioUnitProperty_MaximumFramesPerSlice,
        kAudioUnitScope_Global,
        0u,
        &max_frames,
        (UInt32)sizeof(max_frames)
    );

    AURenderCallbackStruct cb;
    cb.inputProc = bk_ca_output_cb;
    cb.inputProcRefCon = eng;
    err = AudioUnitSetProperty(
        unit,
        kAudioUnitProperty_SetRenderCallback,
        kAudioUnitScope_Input,
        0u,
        &cb,
        (UInt32)sizeof(cb)
    );
    if (err != noErr) {
        AudioComponentInstanceDispose(unit);
        return -7;
    }

    err = AudioUnitInitialize(unit);
    if (err != noErr) {
        AudioComponentInstanceDispose(unit);
        return -8;
    }

    eng->output_unit = unit;
    eng->output_device_id = dev_id;
    eng->hw_output_sr = hw_out_sr;
    eng->output_channel_count = out_ch_count;
    eng->output_latency_frames = bk_get_device_latency_engine_frames(
        dev_id,
        kAudioDevicePropertyScopeOutput,
        hw_out_sr,
        eng->buffer_frames
    );
    return 0;
}

static int32_t bk_setup_input_unit(BkCoreAudioEngine *eng, AudioDeviceID dev_id, uint32_t input_channel, uint32_t preferred_buf) {
    uint32_t in_ch_count = bk_get_device_channels(dev_id, kAudioDevicePropertyScopeInput);
    if (in_ch_count == 0u) {
        return -10;
    }

    AudioComponentDescription desc;
    memset(&desc, 0, sizeof(desc));
    desc.componentType = kAudioUnitType_Output;
    desc.componentSubType = kAudioUnitSubType_HALOutput;
    desc.componentManufacturer = kAudioUnitManufacturer_Apple;

    AudioComponent comp = AudioComponentFindNext(NULL, &desc);
    if (!comp) {
        return -11;
    }
    AudioUnit unit = NULL;
    if (AudioComponentInstanceNew(comp, &unit) != noErr || !unit) {
        return -12;
    }

    UInt32 enable_io = 1u;
    UInt32 disable_io = 0u;
    OSStatus err = AudioUnitSetProperty(
        unit,
        kAudioOutputUnitProperty_EnableIO,
        kAudioUnitScope_Input,
        1u,
        &enable_io,
        (UInt32)sizeof(enable_io)
    );
    if (err != noErr) {
        AudioComponentInstanceDispose(unit);
        return -13;
    }
    err = AudioUnitSetProperty(
        unit,
        kAudioOutputUnitProperty_EnableIO,
        kAudioUnitScope_Output,
        0u,
        &disable_io,
        (UInt32)sizeof(disable_io)
    );
    if (err != noErr) {
        AudioComponentInstanceDispose(unit);
        return -14;
    }

    err = AudioUnitSetProperty(
        unit,
        kAudioOutputUnitProperty_CurrentDevice,
        kAudioUnitScope_Global,
        0u,
        &dev_id,
        (UInt32)sizeof(dev_id)
    );
    if (err != noErr) {
        AudioComponentInstanceDispose(unit);
        return -15;
    }

    bk_try_set_device_sample_rate(dev_id, (double)BK_TARGET_SAMPLE_RATE);
    uint32_t in_buf_frames = bk_try_set_buffer_frames(dev_id, preferred_buf);

    AudioStreamBasicDescription hw_fmt;
    memset(&hw_fmt, 0, sizeof(hw_fmt));
    UInt32 fmt_size = (UInt32)sizeof(hw_fmt);
    if (AudioUnitGetProperty(unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 1u, &hw_fmt, &fmt_size) != noErr) {
        hw_fmt.mSampleRate = bk_get_device_sample_rate(dev_id);
        hw_fmt.mChannelsPerFrame = in_ch_count;
    }
    uint32_t channels = hw_fmt.mChannelsPerFrame > 0u ? hw_fmt.mChannelsPerFrame : in_ch_count;
    if (channels > BK_MAX_INPUT_CHANNELS) {
        channels = BK_MAX_INPUT_CHANNELS;
    }
    double hw_in_sr = hw_fmt.mSampleRate > 0.0 ? hw_fmt.mSampleRate : (double)BK_TARGET_SAMPLE_RATE;
    uint32_t sel_in_ch = input_channel < channels ? input_channel : 0u;

    AudioStreamBasicDescription client_fmt;
    memset(&client_fmt, 0, sizeof(client_fmt));
    client_fmt.mSampleRate = hw_in_sr;
    client_fmt.mFormatID = kAudioFormatLinearPCM;
    client_fmt.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
    client_fmt.mBitsPerChannel = 32u;
    client_fmt.mChannelsPerFrame = channels;
    client_fmt.mFramesPerPacket = 1u;
    client_fmt.mBytesPerFrame = channels * (UInt32)sizeof(float);
    client_fmt.mBytesPerPacket = client_fmt.mBytesPerFrame;

    err = AudioUnitSetProperty(
        unit,
        kAudioUnitProperty_StreamFormat,
        kAudioUnitScope_Output,
        1u,
        &client_fmt,
        (UInt32)sizeof(client_fmt)
    );
    if (err != noErr) {
        AudioComponentInstanceDispose(unit);
        return -16;
    }

    UInt32 max_frames = BK_INPUT_SCRATCH_FRAMES;
    (void)AudioUnitSetProperty(
        unit,
        kAudioUnitProperty_MaximumFramesPerSlice,
        kAudioUnitScope_Global,
        0u,
        &max_frames,
        (UInt32)sizeof(max_frames)
    );

    // Pre-allocate scratch buffer BEFORE starting the input unit (never allocated in callback).
    size_t scratch_elems = (size_t)BK_INPUT_SCRATCH_FRAMES * (size_t)channels;
    float *scratch = (float *)calloc(scratch_elems, sizeof(float));
    if (!scratch) {
        AudioComponentInstanceDispose(unit);
        return -17;
    }
    eng->input_scratch = scratch;
    eng->input_scratch_frames = BK_INPUT_SCRATCH_FRAMES;
    eng->input_scratch_channels = channels;

    AURenderCallbackStruct cb;
    cb.inputProc = bk_ca_input_cb;
    cb.inputProcRefCon = eng;
    err = AudioUnitSetProperty(
        unit,
        kAudioOutputUnitProperty_SetInputCallback,
        kAudioUnitScope_Global,
        0u,
        &cb,
        (UInt32)sizeof(cb)
    );
    if (err != noErr) {
        free(eng->input_scratch);
        eng->input_scratch = NULL;
        eng->input_scratch_frames = 0u;
        eng->input_scratch_channels = 0u;
        AudioComponentInstanceDispose(unit);
        return -18;
    }

    err = AudioUnitInitialize(unit);
    if (err != noErr) {
        free(eng->input_scratch);
        eng->input_scratch = NULL;
        eng->input_scratch_frames = 0u;
        eng->input_scratch_channels = 0u;
        AudioComponentInstanceDispose(unit);
        return -19;
    }

    eng->input_unit = unit;
    eng->input_device_id = dev_id;
    eng->hw_input_sr = hw_in_sr;
    eng->input_channel_count = channels;
    eng->input_channel = sel_in_ch;
    eng->input_latency_frames = bk_get_device_latency_engine_frames(
        dev_id,
        kAudioDevicePropertyScopeInput,
        hw_in_sr,
        in_buf_frames
    );
    return 0;
}

// ============================================================================
// PUBLIC C ABI (PREFIXED bk_ca_*)
// ============================================================================

uint64_t bk_ca_create(void) {
    BkCoreAudioEngine *eng = (BkCoreAudioEngine *)calloc(1u, sizeof(BkCoreAudioEngine));
    if (!eng) {
        return 0u;
    }
    eng->buffer_frames = BK_MIN_BUFFER_FRAMES;
    eng->hw_input_sr = (double)BK_TARGET_SAMPLE_RATE;
    eng->hw_output_sr = (double)BK_TARGET_SAMPLE_RATE;
    bk_capture_ring_reset(&eng->capture_ring);
    bk_playback_ring_reset(&eng->playback_ring);
    return (uint64_t)(uintptr_t)eng;
}

void bk_ca_stop(uint64_t handle) {
    BkCoreAudioEngine *eng = (BkCoreAudioEngine *)(uintptr_t)handle;
    if (!eng) {
        return;
    }
    if (eng->input_unit) {
        AudioOutputUnitStop(eng->input_unit);
        AudioUnitUninitialize(eng->input_unit);
        AudioComponentInstanceDispose(eng->input_unit);
        eng->input_unit = NULL;
    }
    if (eng->output_unit) {
        AudioOutputUnitStop(eng->output_unit);
        AudioUnitUninitialize(eng->output_unit);
        AudioComponentInstanceDispose(eng->output_unit);
        eng->output_unit = NULL;
    }
    if (eng->input_scratch) {
        free(eng->input_scratch);
        eng->input_scratch = NULL;
    }
    eng->input_scratch_frames = 0u;
    eng->input_scratch_channels = 0u;
    eng->running = 0u;
    eng->input_active = 0u;
    eng->output_active = 0u;
    eng->input_device_id = 0u;
    eng->input_channel = 0u;
    eng->input_channel_count = 0u;
    eng->output_device_id = 0u;
    eng->output_channel_count = 0u;
    eng->input_latency_frames = 0u;
    eng->output_latency_frames = 0u;
    eng->hw_input_sr = (double)BK_TARGET_SAMPLE_RATE;
    eng->hw_output_sr = (double)BK_TARGET_SAMPLE_RATE;
    atomic_store_explicit(&eng->input_peak_bits, 0u, memory_order_relaxed);
    atomic_store_explicit(&eng->input_rms_bits, 0u, memory_order_relaxed);
}

void bk_ca_destroy(uint64_t handle) {
    BkCoreAudioEngine *eng = (BkCoreAudioEngine *)(uintptr_t)handle;
    if (!eng) {
        return;
    }
    bk_ca_stop(handle);
    free(eng);
}

uint32_t bk_ca_device_count(void) {
    uint32_t count = 0u;
    AudioDeviceID *ids = bk_list_all_device_ids(&count);
    free(ids);
    return count;
}

int32_t bk_ca_device_info(uint32_t index, BkDeviceInfo *out_info) {
    if (!out_info) {
        return -1;
    }
    memset(out_info, 0, sizeof(*out_info));
    uint32_t count = 0u;
    AudioDeviceID *ids = bk_list_all_device_ids(&count);
    if (!ids || index >= count) {
        free(ids);
        return -2;
    }
    AudioDeviceID dev_id = ids[index];
    free(ids);

    AudioDeviceID def_in = bk_get_default_device(kAudioHardwarePropertyDefaultInputDevice);
    AudioDeviceID def_out = bk_get_default_device(kAudioHardwarePropertyDefaultOutputDevice);

    out_info->device_id = (uint32_t)dev_id;
    out_info->input_channels = bk_get_device_channels(dev_id, kAudioDevicePropertyScopeInput);
    out_info->output_channels = bk_get_device_channels(dev_id, kAudioDevicePropertyScopeOutput);
    out_info->nominal_sample_rate = bk_get_device_sample_rate(dev_id);
    out_info->is_default_input = (dev_id == def_in && dev_id != kAudioObjectUnknown) ? 1u : 0u;
    out_info->is_default_output = (dev_id == def_out && dev_id != kAudioObjectUnknown) ? 1u : 0u;
    out_info->name_len = bk_get_device_name(dev_id, out_info->name, BK_DEVICE_NAME_CAP);
    return 0;
}

int32_t bk_ca_start(
    uint64_t handle,
    uint32_t input_device_id,
    uint32_t input_channel,
    uint32_t output_device_id,
    uint32_t preferred_buffer_frames
) {
    BkCoreAudioEngine *eng = (BkCoreAudioEngine *)(uintptr_t)handle;
    if (!eng) {
        return -1;
    }

    bk_ca_stop(handle);

    // Drain stale playback frames safely while RT output unit is stopped without touching
    // playback_ring.write_pos (owned exclusively by the audio render worker thread) or
    // capture_ring.read_pos (owned exclusively by the audio render worker thread).
    uint64_t pb_w = atomic_load_explicit(&eng->playback_ring.write_pos, memory_order_acquire);
    atomic_store_explicit(&eng->playback_ring.read_pos, pb_w, memory_order_release);
    eng->in_resample_phase = 0.0;
    eng->in_prev_sample = 0.0f;
    eng->in_has_prev = 0u;
    eng->out_resample_phase = 0.0;
    eng->out_cur_l = 0.0f;
    eng->out_cur_r = 0.0f;
    eng->out_next_l = 0.0f;
    eng->out_next_r = 0.0f;
    eng->out_has_pair = 0u;
    atomic_store_explicit(&eng->input_peak_bits, 0u, memory_order_relaxed);
    atomic_store_explicit(&eng->input_rms_bits, 0u, memory_order_relaxed);
    atomic_store_explicit(&eng->capture_overruns, 0u, memory_order_relaxed);
    atomic_store_explicit(&eng->playback_underruns, 0u, memory_order_relaxed);

    AudioDeviceID resolved_out = output_device_id != 0u
        ? (AudioDeviceID)output_device_id
        : bk_get_default_device(kAudioHardwarePropertyDefaultOutputDevice);
    AudioDeviceID resolved_in = input_device_id != 0u
        ? (AudioDeviceID)input_device_id
        : bk_get_default_device(kAudioHardwarePropertyDefaultInputDevice);

    if (resolved_out == kAudioObjectUnknown) {
        return -2;
    }

    int32_t out_rc = bk_setup_output_unit(eng, resolved_out, preferred_buffer_frames);
    if (out_rc != 0) {
        return out_rc;
    }

    // Attempt input setup; if no input device is available or mic is unavailable,
    // allow drums-only output playback to proceed cleanly with input_active = 0.
    bool has_input = false;
    if (resolved_in != kAudioObjectUnknown) {
        if (bk_setup_input_unit(eng, resolved_in, input_channel, preferred_buffer_frames) == 0) {
            has_input = true;
        }
    }

    if (AudioOutputUnitStart(eng->output_unit) != noErr) {
        bk_ca_stop(handle);
        return -20;
    }
    eng->output_active = 1u;

    if (has_input && eng->input_unit) {
        if (AudioOutputUnitStart(eng->input_unit) == noErr) {
            eng->input_active = 1u;
        } else {
            AudioUnitUninitialize(eng->input_unit);
            AudioComponentInstanceDispose(eng->input_unit);
            eng->input_unit = NULL;
            free(eng->input_scratch);
            eng->input_scratch = NULL;
            eng->input_scratch_frames = 0u;
            eng->input_scratch_channels = 0u;
            eng->input_active = 0u;
            eng->input_device_id = 0u;
            eng->input_channel = 0u;
            eng->input_channel_count = 0u;
            eng->input_latency_frames = 0u;
            eng->hw_input_sr = (double)BK_TARGET_SAMPLE_RATE;
            atomic_store_explicit(&eng->input_peak_bits, 0u, memory_order_relaxed);
            atomic_store_explicit(&eng->input_rms_bits, 0u, memory_order_relaxed);
        }
    }

    eng->running = 1u;
    return 0;
}

int32_t bk_ca_get_status(uint64_t handle, BkStreamStatus *out_status) {
    if (!out_status) {
        return -1;
    }
    memset(out_status, 0, sizeof(*out_status));
    BkCoreAudioEngine *eng = (BkCoreAudioEngine *)(uintptr_t)handle;
    if (!eng) {
        return -2;
    }

    uint64_t pb_buffered = bk_playback_ring_buffered_safe(&eng->playback_ring);

    out_status->running = (uint8_t)(eng->running ? 1u : 0u);
    out_status->input_active = (uint8_t)(eng->input_active ? 1u : 0u);
    out_status->output_active = (uint8_t)(eng->output_active ? 1u : 0u);
    out_status->sample_rate = BK_TARGET_SAMPLE_RATE;
    out_status->hw_input_sample_rate = (uint32_t)(eng->hw_input_sr + 0.5);
    out_status->hw_output_sample_rate = (uint32_t)(eng->hw_output_sr + 0.5);
    out_status->buffer_frames = eng->buffer_frames;
    out_status->input_device_id = eng->input_device_id;
    out_status->input_channel = eng->input_channel;
    out_status->input_channel_count = eng->input_channel_count;
    out_status->output_device_id = eng->output_device_id;
    out_status->output_channel_count = eng->output_channel_count;
    // Peak-hold / RMS-hold cleared atomically on UI read so short transients are never missed.
    out_status->input_peak_bits = atomic_exchange_explicit(&eng->input_peak_bits, 0u, memory_order_relaxed);
    out_status->input_rms_bits = atomic_exchange_explicit(&eng->input_rms_bits, 0u, memory_order_relaxed);
    out_status->capture_overruns = atomic_load_explicit(&eng->capture_overruns, memory_order_relaxed);
    out_status->playback_underruns = atomic_load_explicit(&eng->playback_underruns, memory_order_relaxed);
    out_status->output_frames_played = atomic_load_explicit(&eng->output_frames_played, memory_order_relaxed);
    out_status->playback_buffered_frames = (uint32_t)pb_buffered;
    out_status->input_latency_frames = eng->input_latency_frames;
    out_status->output_latency_frames = eng->output_latency_frames;
    return 0;
}

// Non-blocking lock-free capture read (single consumer).
uint64_t bk_ca_read_capture(uint64_t handle, float *dst, size_t max_frames) {
    BkCoreAudioEngine *eng = (BkCoreAudioEngine *)(uintptr_t)handle;
    if (!eng || !dst || max_frames == 0u) {
        return 0u;
    }
    uint64_t rd = atomic_load_explicit(&eng->capture_ring.read_pos, memory_order_relaxed);
    uint64_t w = atomic_load_explicit(&eng->capture_ring.write_pos, memory_order_acquire);
    uint64_t avail = w - rd;
    uint64_t to_read = (uint64_t)max_frames < avail ? (uint64_t)max_frames : avail;

    for (uint64_t i = 0u; i < to_read; ++i) {
        dst[i] = eng->capture_ring.data[(rd + i) & BK_CAPTURE_RING_MASK];
    }
    if (to_read > 0u) {
        atomic_store_explicit(&eng->capture_ring.read_pos, rd + to_read, memory_order_release);
    }
    return to_read;
}

// Non-blocking lock-free playback write (single producer; src holds interleaved stereo [L, R, ...]).
uint64_t bk_ca_write_playback(uint64_t handle, const float *src, size_t sample_count) {
    BkCoreAudioEngine *eng = (BkCoreAudioEngine *)(uintptr_t)handle;
    if (!eng || !src || sample_count < 2u) {
        return 0u;
    }
    uint64_t req_frames = (uint64_t)(sample_count / 2u);
    uint64_t w = atomic_load_explicit(&eng->playback_ring.write_pos, memory_order_relaxed);
    uint64_t rd = atomic_load_explicit(&eng->playback_ring.read_pos, memory_order_acquire);
    uint64_t free_frames = BK_PLAYBACK_RING_CAP - (w - rd);
    uint64_t to_write = req_frames < free_frames ? req_frames : free_frames;

    for (uint64_t i = 0u; i < to_write; ++i) {
        uint64_t idx = ((w + i) & BK_PLAYBACK_RING_MASK) * 2u;
        eng->playback_ring.data[idx] = src[i * 2u];
        eng->playback_ring.data[idx + 1u] = src[i * 2u + 1u];
    }
    if (to_write > 0u) {
        atomic_store_explicit(&eng->playback_ring.write_pos, w + to_write, memory_order_release);
    }
    return to_write;
}

uint64_t bk_ca_playback_buffered_frames(uint64_t handle) {
    BkCoreAudioEngine *eng = (BkCoreAudioEngine *)(uintptr_t)handle;
    if (!eng) {
        return 0u;
    }
    return bk_playback_ring_buffered_safe(&eng->playback_ring);
}

// Lock-free, read-only atomic getter safe from the audio render worker thread.
// Does NOT touch input_peak_bits, input_rms_bits, or any non-atomic stream fields.
uint64_t bk_ca_capture_overruns(uint64_t handle) {
    BkCoreAudioEngine *eng = (BkCoreAudioEngine *)(uintptr_t)handle;
    if (!eng) {
        return 0u;
    }
    return atomic_load_explicit(&eng->capture_overruns, memory_order_acquire);
}

#endif // __APPLE__
