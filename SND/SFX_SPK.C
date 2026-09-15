#include <dos.h>
#include <mem.h>
#include <stdlib.h>
#include <string.h>
#include <alloc.h>

#include "cmn.h"
#include "sfx_spk.h"

// programmable interval timer (PIT) constants
#define PIT_FREQ_BASE            1193180UL  // PIT base frequency in Hz (1.19318 MHz)
#define TIMER0_DEFAULT_DIVISOR   65536UL    // default timer 0 divisor (~18.2 Hz)
#define PIT_COMMAND_PORT         0x43       // PIT command/mode register
#define PIT_CHANNEL0_DATA        0x40       // timer 0 data port
#define SPK_CTRL_PORT            0x61       // PC speaker control port (port 61h)

// streaming configuration defaults
#define DEFAULT_TARGET_RATE      8000U      // default playback rate (8 kHz)
#define DEFAULT_CHUNK_SAMPLES    2048U      // default chunk size in samples
#define REFILL_THRESHOLD_MS      30U        // buffer refill threshold (30ms lookahead)

// global state structure for PC speaker streaming to
// manage double-buffered 1-bit audio streaming with
// interrupt-driven playback
typedef struct {
    // source audio configuration
    wav_t *wav;                             // source WAV file or virtual WAV from mixer
    int initialized;                        // system initialization flag
    int active;                             // playback active flag
    int looping;                            // enable automatic restart on completion
    volatile int needs_refill;              // buffer refill request flag (set by ISR)

    // playback rate configuration
    unsigned int target_rate;               // target playback sample rate (Hz)
    unsigned int timer0_reload;             // timer 0 reload value for target rate
    unsigned int chunk_samples;             // samples per chunk (before conversion)

    // source position tracking
    unsigned long wav_position;             // current position in source WAV (samples)
    unsigned long total_samples;            // total samples in source WAV

    // double-buffered 1-bit streaming buffers
    unsigned char *bit_buffers[2];          // two buffers for ping-pong streaming
    unsigned long bit_buffer_capacity;      // maximum bytes per buffer
    unsigned long buffer_bits[2];           // actual bits stored in each buffer
    volatile unsigned char buffer_ready[2]; // buffer ready flags (set by main, cleared by ISR)
    volatile unsigned char active_buffer;   // currently playing buffer (0 or 1)
    volatile unsigned long bit_play_index;  // current bit position in active buffer
    unsigned long refill_threshold_bits;    // trigger refill when this many bits remain

    // legacy timer maintenance
    unsigned long tick_accumulator;         // accumulator to maintain 18.2Hz system timer

    // interrupt handling
    void (interrupt *old_irq0)();           // original timer 0 handler
} sfx_spk_state_t;
static sfx_spk_state_t _spk_state;

// calculate number of output samples after sample rate conversion
// using integer math to avoid floating point in interrupt context
// parameters:
//   src_samples: number of input samples
//   src_rate: source sample rate (Hz)
//   dst_rate: destination sample rate (Hz)
// returns: number of output samples after resampling
static unsigned long _sfx_spk_calculate_dst_samples(unsigned long src_samples,
                                                    unsigned int src_rate,
                                                    unsigned int dst_rate) {
    // 32-bit-safe scaling (Turbo C has no 64-bit integer type): split the
    // division so the intermediate products stay within unsigned long range
    unsigned long sr = src_rate ? src_rate : 1U;
    unsigned long dr = dst_rate ? dst_rate : 1U;
    unsigned long result = (src_samples / sr) * dr + ((src_samples % sr) * dr) / sr;
    // ensure at least 1 sample if input is non-zero
    if (result == 0 && src_samples > 0) result = 1;
    return result;
}

// release all streaming buffers and reset buffer state
static void _sfx_spk_release_stream_buffers(void) {
    int i;
    // free both double buffers
    for (i = 0; i < 2; ++i) {
        if (_spk_state.bit_buffers[i]) {
            free(_spk_state.bit_buffers[i]);
            _spk_state.bit_buffers[i] = NULL;
        }
        _spk_state.buffer_ready[i] = 0;
        _spk_state.buffer_bits[i] = 0;
    }
    // reset all buffer tracking state
    _spk_state.bit_buffer_capacity = 0;
    _spk_state.active_buffer = 0;
    _spk_state.bit_play_index = 0;
}

// allocate double buffers for 1-bit audio streaming
// parameters:
//   bytes_per_buffer: size of each buffer in bytes
// returns: 1 on success, 0 on failure
static int _sfx_spk_allocate_bit_buffers(unsigned long bytes_per_buffer) {
    int i;
    // ensure minimum buffer size
    if (bytes_per_buffer == 0) bytes_per_buffer = 1;

    // clean up any existing buffers first
    _sfx_spk_release_stream_buffers();

    // allocate both buffers
    for (i = 0; i < 2; ++i) {
        _spk_state.bit_buffers[i] = (unsigned char *)malloc(bytes_per_buffer);
        if (!_spk_state.bit_buffers[i]) {
            LAST_ERROR = "Failed to allocate PC speaker bit buffer";
            // clean up partial allocation
            _sfx_spk_release_stream_buffers();
            return 0;
        }
    }
    _spk_state.bit_buffer_capacity = bytes_per_buffer;
    return 1;
}

// calculate required buffer capacity in bytes for 1-bit audio chunk
// parameters:
//   wav: source WAV file
// returns: required buffer size in bytes
static unsigned long _sfx_spk_compute_chunk_bit_capacity(const wav_t *wav) {
    unsigned long sample_rate = wav->format.sample_rate ? wav->format.sample_rate : 1U;
    // output samples after rate conversion
    unsigned long dst_samples = _sfx_spk_calculate_dst_samples(_spk_state.chunk_samples,
                                                               sample_rate,
                                                               _spk_state.target_rate);
    if (dst_samples == 0) dst_samples = _spk_state.chunk_samples;
    // convert bits to bytes (round up) and add 4-byte safety margin
    return ((dst_samples + 7UL) >> 3) + 4UL;
}

// macro to store a single bit in the output buffer
// parameters:
//   bit_value: 0 or 1 to store
//   dst_index: current bit position (updated)
//   bit_dst: destination buffer pointer
// note:
//   uses MSB-first bit ordering within each byte
#define STORE_BIT(bit_value)                                                   \
    do {                                                                       \
        unsigned long byte_index = dst_index >> 3;                             \
        unsigned int bit_index = 7 - (dst_index & 7UL);                        \
        unsigned char *byte_ptr = bit_dst + byte_index;                        \
        if ((dst_index & 7UL) == 0) {                                          \
            *byte_ptr = 0;                                                     \
        }                                                                      \
        if (bit_value) *byte_ptr |= (1U << bit_index);                         \
        else *byte_ptr &= (unsigned char)~(1U << bit_index);                   \
        dst_index++;                                                           \
    } while (0)

// convert PCM audio chunk to 1-bit stream for PC speaker
// performs:
//   - sample rate conversion (nearest-neighbor resampling)
//   - stereo to mono mixing (if needed)
//   - PCM to 1-bit conversion (sign of sample)
// parameters:
//   pcm_far: far pointer to source PCM data
//   samples: number of PCM samples to convert
//   bit_dst: destination buffer for 1-bit stream
//   bit_capacity: maximum bytes available in destination
//   block_align: bytes per sample frame in source
// returns: number of bits written, or 0 on error
static unsigned long _sfx_spk_convert_far_chunk(const unsigned char far *pcm_far,
                                       unsigned long samples,
                                                unsigned char *bit_dst,
                                                unsigned long bit_capacity,
                                                unsigned int block_align) {
    // get conversion parameters
    unsigned long target_rate = _spk_state.target_rate ? _spk_state.target_rate : 1U;
    unsigned long sample_rate = _spk_state.wav->format.sample_rate ? _spk_state.wav->format.sample_rate : 1U;
    unsigned long dst_samples = _sfx_spk_calculate_dst_samples(samples, sample_rate, target_rate);
    unsigned long required_bytes = (dst_samples + 7UL) >> 3;
    unsigned int channels = _spk_state.wav->format.channels;
    unsigned int bits_per_sample = _spk_state.wav->format.bits_per_sample;

    // validate buffer capacity
    if (required_bytes == 0) required_bytes = 1;
    if (required_bytes > bit_capacity) {
        LAST_ERROR = "PC speaker bit buffer too small for chunk";
        return 0;
    }

    if (channels == 0) channels = 1;
    // perform format conversion and resampling
    {
        unsigned long dst_index = 0;        // output bit position
        unsigned long src_index = 0;        // input sample position
        unsigned long step = sample_rate;   // step size for rate conversion
        unsigned long step_acc = 0;         // accumulator for fractional steps
        unsigned long remaining = dst_samples;

        // 8-bit PCM conversion
        if (bits_per_sample == 8) {
            if (channels == 1) { // 8-bit mono
                for (; remaining > 0; --remaining) {
                    const unsigned char far *ptr = pcm_far + src_index * block_align;
                    // convert unsigned 8-bit to signed 16-bit equivalent
                    int sample = ((int)ptr[0] - 128) << 8;
                    // store sign bit (1 for positive/zero, 0 for negative)
                    STORE_BIT(sample >= 0);
                    // advance source position using fixed-point arithmetic
                    step_acc += step;
                    while (step_acc >= target_rate && src_index + 1 < samples) {
                        step_acc -= target_rate;
                        src_index++;
                    }
                }
            } else { // 8-bit stereo
                for (; remaining > 0; --remaining) {
                    const unsigned char far *ptr = pcm_far + src_index * block_align;
                    // convert both channels to signed
                    int left = ((int)ptr[0] - 128) << 8;
                    int right = ((int)ptr[1] - 128) << 8;
                    // mix to mono (average of channels)
                    long sample = ((long)left + (long)right) >> 1;
                    STORE_BIT(sample >= 0);
                    // advance source position using fixed-point arithmetic
                    step_acc += step;
                    while (step_acc >= target_rate && src_index + 1 < samples) {
                        step_acc -= target_rate;
                        src_index++;
                    }
                }
            }
        } else { // 16-bit PCM conversion
            if (channels == 1) { // 16-bit mono
                for (; remaining > 0; --remaining) {
                    const unsigned char far *ptr = pcm_far + src_index * block_align;
                    // read little-endian 16-bit signed sample
                    int sample = (int)(short)((ptr[1] << 8) | ptr[0]);
                    STORE_BIT(sample >= 0);
                    // advance source position using fixed-point arithmetic
                    step_acc += step;
                    while (step_acc >= target_rate && src_index + 1 < samples) {
                        step_acc -= target_rate;
                        src_index++;
                    }
                }
            } else { // 16-bit stereo
                for (; remaining > 0; --remaining) {
                    const unsigned char far *ptr = pcm_far + src_index * block_align;
                    // read both channels (little-endian)
                    int left = (int)(short)((ptr[1] << 8) | ptr[0]);
                    int right = (int)(short)((ptr[3] << 8) | ptr[2]);
                    // mix to mono
                    long sample = ((long)left + (long)right) >> 1;
                    STORE_BIT(sample >= 0);
                    // advance source position using fixed-point arithmetic
                    step_acc += step;
                    while (step_acc >= target_rate && src_index + 1 < samples) {
                        step_acc -= target_rate;
                        src_index++;
                    }
                }
            }
        }
        return dst_index; // return total bits written
    }
}

#undef STORE_BIT

static sfx_stream_result_t _sfx_spk_fill_buffer(int buffer_index) {
    unsigned long samples_remaining;
    unsigned long samples_to_fetch;
    unsigned long samples_loaded;
    unsigned long produced_bits;
    int is_virtual_wav = _spk_state.wav->get_samples_range != NULL;

    if (is_virtual_wav) {
        // virtual WAV: always request from position 0 because the mixer generates fresh audio each time
        samples_to_fetch = _spk_state.chunk_samples;
        if (!wav_get_samples(_spk_state.wav, 0, samples_to_fetch)) {
            return SFX_STREAM_STEP_ERROR;
        }
    } else {
        // real file WAV: track position and handle end-of-file
        samples_remaining = (_spk_state.wav_position < _spk_state.total_samples)
                          ? (_spk_state.total_samples - _spk_state.wav_position)
                          : 0;

        if (samples_remaining == 0) {
            if (_spk_state.looping && _spk_state.total_samples > 0) {
                _spk_state.wav_position = 0;
                samples_remaining = _spk_state.total_samples;
            } else {
                _spk_state.buffer_ready[buffer_index] = 0;
                _spk_state.buffer_bits[buffer_index] = 0;
                return SFX_STREAM_STEP_EOF;
            }
        }

        samples_to_fetch = (_spk_state.chunk_samples < samples_remaining)
                         ? _spk_state.chunk_samples
                         : samples_remaining;

        if (!wav_get_samples(_spk_state.wav,
                                   _spk_state.wav_position,
                                   samples_to_fetch)) {
            if (strcmp(get_last_error(), "No error") == 0) {
                LAST_ERROR = "Failed to load WAV samples for PC speaker streaming";
            }
            return SFX_STREAM_STEP_ERROR;
        }
    }

    // a virtual source may return a shorter range than requested
    samples_loaded = _spk_state.wav->num_loaded_samples;
    if (samples_loaded > samples_to_fetch) {
        samples_loaded = samples_to_fetch;
    }
    if (samples_loaded == 0) {
        LAST_ERROR = "WAV refill returned no samples for PC speaker streaming";
        return SFX_STREAM_STEP_ERROR;
    }
    if (!_spk_state.wav->loaded_samples) {
        LAST_ERROR = "Missing WAV sample buffer after range load";
        return SFX_STREAM_STEP_ERROR;
    }

    produced_bits = _sfx_spk_convert_far_chunk(_spk_state.wav->loaded_samples,
                                               samples_loaded,
                                               _spk_state.bit_buffers[buffer_index],
                                               _spk_state.bit_buffer_capacity,
                                               _spk_state.wav->format.block_align);

    // do not free external buffer
    if (!_spk_state.wav->is_external_buffer) {
        farfree(_spk_state.wav->loaded_samples);
    }
    // reset WAV structure
    _spk_state.wav->loaded_samples = NULL;
    _spk_state.wav->is_external_buffer = 0;
    _spk_state.wav->num_loaded_samples = 0;

    if (produced_bits == 0) {
        LAST_ERROR = "PC speaker conversion produced no output bits";
        return SFX_STREAM_STEP_ERROR;
    }

    _spk_state.buffer_bits[buffer_index] = produced_bits;
    _spk_state.buffer_ready[buffer_index] = (produced_bits > 0) ? 1 : 0;

    // only increment position for real file WAVs - virtual WAVs generate fresh audio each time
    if (!is_virtual_wav) {
        _spk_state.wav_position += samples_loaded;
    }

    return SFX_STREAM_STEP_OK;
}

static void interrupt _sfx_spk_irq_handler(void) {
    unsigned char speaker_control;
    unsigned char bit_value = 0;
    int call_old = 0;

    if (_spk_state.active && _spk_state.bit_buffers[_spk_state.active_buffer]) {
        unsigned char active = _spk_state.active_buffer;
        int attempts = 2;
        while (attempts--) {
            unsigned long bits = _spk_state.buffer_bits[active];
            unsigned long index = _spk_state.bit_play_index;

            if (index < bits) {
                unsigned char *buffer = _spk_state.bit_buffers[active];
                unsigned long byte_index = index >> 3;
                unsigned int bit_index = 7 - (index & 7);
                unsigned char sample_byte = buffer[byte_index];
                bit_value = (sample_byte >> bit_index) & 1;
                _spk_state.bit_play_index = index + 1;

                if (!_spk_state.buffer_ready[active ^ 1]) {
                    unsigned long remaining = bits - (index + 1);
                    if (remaining <= _spk_state.refill_threshold_bits) {
                        _spk_state.needs_refill = 1;
                    }
                }
                break;
            }

            _spk_state.buffer_ready[active] = 0;
            _spk_state.needs_refill = 1;
            {
                unsigned char other = active ^ 1;
                if (_spk_state.buffer_ready[other]) {
                    _spk_state.active_buffer = other;
                    _spk_state.bit_play_index = 0;
                    active = other;
                    continue;
                } else {
                    _spk_state.active = 0;
                    break;
                }
            }
        }
    }

    speaker_control = inp(SPK_CTRL_PORT);
    speaker_control |= 0x01; // keep gate enabled

    if (bit_value) speaker_control |= 0x02;
    else speaker_control &= ~0x02;

    outp(SPK_CTRL_PORT, speaker_control);

    _spk_state.tick_accumulator += _spk_state.timer0_reload;
    if (_spk_state.tick_accumulator >= TIMER0_DEFAULT_DIVISOR) {
        _spk_state.tick_accumulator -= TIMER0_DEFAULT_DIVISOR;
        call_old = 1;
    }

    if (call_old && _spk_state.old_irq0) {
        _spk_state.old_irq0();
    } else {
        outp(0x20, 0x20); // end of interrupt
    }
}


int sfx_spk_initialize(wav_t *wav, sfx_buffer_size_t buffer_size) {
    unsigned int target_rate;
    unsigned int chunk_samples;
    unsigned long bit_capacity;
    unsigned long threshold_bits;
    unsigned long buffer_bytes;

    if (!wav) {
        LAST_ERROR = "Invalid WAV handle";
        return 0;
    }

    target_rate = wav->format.sample_rate ? wav->format.sample_rate : DEFAULT_TARGET_RATE;
    if (target_rate < 1000U) target_rate = 1000U;
    if (target_rate > 16000U) target_rate = 16000U;

    buffer_bytes = (buffer_size == SFX_BUFFER_ADAPTIVE)
                 ? (unsigned long)DEFAULT_CHUNK_SAMPLES * (wav->format.block_align ? wav->format.block_align : 1U)
                 : (unsigned long)buffer_size;

    if (buffer_bytes == 0) {
        buffer_bytes = (unsigned long)DEFAULT_CHUNK_SAMPLES * (wav->format.block_align ? wav->format.block_align : 1U);
    }
    if (wav->format.block_align == 0) {
        LAST_ERROR = "Invalid WAV block alignment";
        return 0;
    }
    chunk_samples = (unsigned int)(buffer_bytes / wav->format.block_align);
    if (chunk_samples < 256U) chunk_samples = 256U;

    if (wav->format.format_tag != WAV_FORMAT_PCM) {
        LAST_ERROR = "PC speaker supports PCM WAV only";
        return 0;
    }

    if (wav->format.channels == 0 || wav->format.channels > 2) {
        LAST_ERROR = "Unsupported channel count for PC speaker";
        return 0;
    }

    if (wav->format.bits_per_sample != 8 && wav->format.bits_per_sample != 16) {
        LAST_ERROR = "Unsupported bit depth for PC speaker playback";
        return 0;
    }

    // clean up any existing state
    sfx_spk_stream_stop();
    _sfx_spk_release_stream_buffers();
    memset(&_spk_state, 0, sizeof(_spk_state));

    // configure streaming parameters

    _spk_state.target_rate = target_rate;
    // don't upsample beyond source rate
    if (wav->format.sample_rate && _spk_state.target_rate > wav->format.sample_rate) {
        _spk_state.target_rate = wav->format.sample_rate;
    }
    _spk_state.chunk_samples = chunk_samples;

    // calculate Timer 0 divisor for target rate
    _spk_state.timer0_reload = (unsigned int)(PIT_FREQ_BASE / (_spk_state.target_rate ? _spk_state.target_rate : 1U));
    if (_spk_state.timer0_reload == 0) {
        _spk_state.timer0_reload = 1; // prevent divide by zero
    }

    // set up source tracking
    _spk_state.wav = wav;
    _spk_state.total_samples = wav->num_samples;
    _spk_state.wav_position = 0;

    // allocate streaming buffers
    bit_capacity = _sfx_spk_compute_chunk_bit_capacity(wav);
    if (!_sfx_spk_allocate_bit_buffers(bit_capacity)) {
        return 0;
    }

    // calculate refill threshold (in bits)
    threshold_bits = (_spk_state.target_rate * REFILL_THRESHOLD_MS) / 1000U;
    if (threshold_bits < 64U) threshold_bits = 64U; // minimum threshold
    _spk_state.refill_threshold_bits = threshold_bits;

    // pre-fill both buffers with initial audio data
    if (_sfx_spk_fill_buffer(0) == SFX_STREAM_STEP_ERROR) {
        _sfx_spk_release_stream_buffers();
        return 0;
    }
    if (_sfx_spk_fill_buffer(1) == SFX_STREAM_STEP_ERROR) {
        _sfx_spk_release_stream_buffers();
        return 0;
    }

    // select initial active buffer
    if (_spk_state.buffer_ready[0]) {
        _spk_state.active_buffer = 0;
    } else if (_spk_state.buffer_ready[1]) {
        _spk_state.active_buffer = 1;
    }

    _spk_state.bit_play_index = 0;
    // set refill flag if either buffer isn't ready
    _spk_state.needs_refill = (!_spk_state.buffer_ready[0] || !_spk_state.buffer_ready[1]) ? 1 : 0;

    // initialize low-level speaker hardware
    spk_initialize();
    _spk_state.initialized = 1;

    return 1;
}

void sfx_spk_deinitialize(void) {
    if (!_spk_state.initialized) return;

    // stop playback and restore hardware
    sfx_spk_stream_stop();
    // free allocated buffers
    _sfx_spk_release_stream_buffers();

    // clear all state
    memset(&_spk_state, 0, sizeof(_spk_state));
}

int sfx_spk_stream_start(void) {
    unsigned char speaker_control;

    // validate system is initialized
    if (!_spk_state.initialized) {
        LAST_ERROR = "PC speaker not initialized";
        return 0;
    }

    // ensure audio data ready
    if (!_spk_state.buffer_ready[0] && !_spk_state.buffer_ready[1]) {
        LAST_ERROR = "No streaming buffers ready for PC speaker playback";
        return 0;
    }

    // select active buffer if needed
    if (!_spk_state.buffer_ready[_spk_state.active_buffer]) {
        _spk_state.active_buffer = _spk_state.buffer_ready[0] ? 0 : 1;
    }
    _spk_state.bit_play_index = 0;

    // install timer 0 interrupt handler
    _disable(); // critical section
    if (!_spk_state.old_irq0) {
        // use shared IRQ helper for consistency with other audio backends
        sfx_install_irq_handler(0, _sfx_spk_irq_handler, (void **)&_spk_state.old_irq0);
    }

    // reprogram timer 0 for audio sample rate
    outp(PIT_COMMAND_PORT, 0x34); // channel 0, 16-bit, mode 2 (rate generator)
    outp(PIT_CHANNEL0_DATA, (unsigned char)(_spk_state.timer0_reload & 0xFF));        // low byte
    outp(PIT_CHANNEL0_DATA, (unsigned char)((_spk_state.timer0_reload >> 8) & 0xFF)); // high byte

    // enable PC speaker hardware
    spk_enable(); // enable speaker subsystem
    speaker_control = inp(SPK_CTRL_PORT);
    speaker_control |= 0x01; // enable timer 2 gate (required for speaker)
    outp(SPK_CTRL_PORT, speaker_control);

    // start streaming
    _spk_state.active = 1;
    _spk_state.tick_accumulator = 0; // reset timer accumulator
    _enable(); // end critical section

    return 1;
}

void sfx_spk_stream_stop(void) {
    unsigned char speaker_control;

    if (!_spk_state.initialized) return;

    // stop playback and restore system timer
    _disable(); // critical section
    _spk_state.active = 0; // stop audio processing

    // restore original timer 0 handler
    if (_spk_state.old_irq0) {
        sfx_remove_irq_handler(0, (void **)&_spk_state.old_irq0);
        _spk_state.old_irq0 = NULL;
    }

    // restore Timer 0 to default 18.2Hz rate
    outp(PIT_COMMAND_PORT, 0x34);   // channel 0, 16-bit, mode 2
    outp(PIT_CHANNEL0_DATA, 0);     // 0 = 65536 divisor
    outp(PIT_CHANNEL0_DATA, 0);     // results in ~18.2Hz

    // silence the PC speaker
    speaker_control = inp(SPK_CTRL_PORT);
    speaker_control &= ~0x02; // clear speaker data bit
    outp(SPK_CTRL_PORT, speaker_control);

    spk_disable(); // disable speaker subsystem
    _enable();     // end critical section

    // reset stream position to beginning for clean restart
    _spk_state.wav_position = 0;
    _spk_state.bit_play_index = 0;
    _spk_state.active_buffer = 0;
    _spk_state.buffer_ready[0] = 0;
    _spk_state.buffer_ready[1] = 0;
    _spk_state.buffer_bits[0] = 0;
    _spk_state.buffer_bits[1] = 0;
    _spk_state.needs_refill = 1;

    // pre-fill both buffers with initial audio data
    if (_spk_state.wav && _spk_state.total_samples > 0) {
        _sfx_spk_fill_buffer(0);
        _sfx_spk_fill_buffer(1);
        if (_spk_state.buffer_ready[0]) {
            _spk_state.active_buffer = 0;
        } else if (_spk_state.buffer_ready[1]) {
            _spk_state.active_buffer = 1;
        }
        _spk_state.bit_play_index = 0;
        _spk_state.needs_refill = (!_spk_state.buffer_ready[0] || !_spk_state.buffer_ready[1]) ? 1 : 0;
    }

}

int sfx_spk_stream_is_active(void) {
    if (!_spk_state.initialized) {
        return 0;
    }

    // check various activity conditions
    if (_spk_state.active) return 1;                                        // currently playing
    if (_spk_state.needs_refill) return 1;                                  // needs service
    if (_spk_state.looping && _spk_state.total_samples > 0) return 1;       // will loop
    if (_spk_state.wav_position < _spk_state.total_samples) return 1;       // more data to play
    if (_spk_state.buffer_ready[0] || _spk_state.buffer_ready[1]) return 1; // buffers pending
    return 0; // streaming complete
}

void sfx_spk_stream_set_looping(int enable) {
    _spk_state.looping = enable ? 1 : 0;
}

void sfx_spk_stream_service(void) {
    int refill_needed = 0;
    int target_buffer = -1;

    if (!_spk_state.initialized) return;

    // check if refill was requested by interrupt handler
    _disable(); // critical section
    if (_spk_state.needs_refill) {
        refill_needed = 1;
        _spk_state.needs_refill = 0; // clear flag
    }
    _enable();

    // check if inactive buffer needs filling
    if (!refill_needed) {
        unsigned char other = _spk_state.active_buffer ^ 1U; // get other buffer
        if (!_spk_state.buffer_ready[other]) {
            refill_needed = 1;
            target_buffer = other;
        }
    }

    // exit if no refill needed
    if (!refill_needed) {
        return;
    }

    // determine which buffer to fill
    if (target_buffer < 0) {
        unsigned char other = _spk_state.active_buffer ^ 1U;
        if (!_spk_state.buffer_ready[other]) {
            target_buffer = other; // fill inactive buffer
        } else if (!_spk_state.active && !_spk_state.buffer_ready[_spk_state.active_buffer]) {
            target_buffer = _spk_state.active_buffer; // fill current buffer if stopped
        }
    }

    // fill the target buffer if identified
    if (target_buffer >= 0) {
        // check if more audio data is available
        int has_more_data_to_play = (_spk_state.wav_position < _spk_state.total_samples) ||
                       (_spk_state.looping && _spk_state.total_samples > 0);
        if (!has_more_data_to_play) {
            return;
        }

        // fill buffer with next chunk
        if (_sfx_spk_fill_buffer(target_buffer) == SFX_STREAM_STEP_ERROR) {
            _spk_state.active = 0; // stop on error
            return;
        }

        // restart playback after an ISR underrun: the handler is still
        // installed (old_irq0 set) but the ISR deactivated itself when both
        // buffers drained; resume from the freshly filled buffer
        if (!_spk_state.active && _spk_state.old_irq0 &&
            _spk_state.buffer_ready[target_buffer]) {
            _disable();
            _spk_state.active_buffer = (unsigned char)target_buffer;
            _spk_state.bit_play_index = 0;
            _spk_state.active = 1;
            _enable();
        }
    }
}
