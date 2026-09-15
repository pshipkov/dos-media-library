// Foreground software mixer for multiple PCM voices. SFX_MXR converts each
// active voice to one negotiated output format, adds the voices into a shared
// mix buffer and presents that buffer to SFX_SPK, SFX_SGL or SFX_DBL through a
// virtual wav_t callback.
//
// Data and control flow:
//
//   disk-backed WAV -> borrowed wav_t -> mixer-owned chunk --+
//                                                            |
//   borrowed memory PCM -------------------------------------+
//                                                            v
//                                                   voices[] records
//                                                            ^
//                 active_voice_indices[] --slot indices------+
//                                                            |
//                          foreground: rate/channel/depth/volume
//                                                            v
//                                                       mix_buffer
//                                                            |
//                   backend -> wav_get_samples(virtual_wav)
//                                                            v
//                                           SPK/SGL/DBL output buffer
//
// The backend asks the virtual WAV for a number of output sample frames. Its
// callback clears mix_buffer to PCM silence, renders the cached PLAYING voices
// additively and exposes the rendered frames as virtual_wav->loaded_samples.
// The backend copies or converts those frames into its queued output buffer.
//
// Execution contexts:
// - Voice creation, removal, control, file reads, allocation, mixing, conversion
//   and cleanup run only in foreground code.
// - Backend IRQ handlers advance backend buffer state and acknowledge hardware.
//   They never call the mixer or access voice source data.
// - Application code calls mixer APIs from one foreground execution path and
//   does not re-enter service from callbacks.
//
// Continuous output:
// - The virtual WAV represents an intentionally endless output stream.
// - An empty voice pool renders silence; it does not stop the backend.
// - Natural completion marks a voice FINISHED. A later render removes it from
//   the active cache and releases its mixer-owned resources.
// - sfx_mxr_is_voice_playing() reports PLAYING state. The active count is
//   allocation/lifecycle bookkeeping and may still include FINISHED voices.
// - Use sfx_mxr_stream_stop() to stop hardware output explicitly.
//
// Rendering and latency:
// - sfx_mxr_stream_service() is the uniform foreground pump for every backend.
// - SGL and DBL stream_is_active calls also pump their backend as a side effect,
//   the SPK activity query is passive.
// - A loop that calls service and then queries activity performs a second SGL or
//   DBL service check, it normally finds no additional pending work.
// - Voice add/remove/control operations affect a future rendered buffer. Audio
//   already queued by a backend may still play before the change is audible.
// - The service deadline and queued latency come from the selected backend and
//   its effective output format, not only from the mixer capacity.
// - Sample-rate conversion uses 16.16 fixed-point nearest-neighbor selection.
//   It favors low CPU cost over interpolation or filtering quality.
//
// Format negotiation:
// - The requested Sound Blaster format is validated against the detected card.
// - Mixer output rates are selected from 4 kHz through 44.1 kHz.
// - SPK output is normalized to 8-bit mono at no more than 16 kHz.
// - A DBL request on Sound Blaster 1.x is replaced with SGL.
// - The pool stores the effective format after these decisions.
//
// Minimal checked lifecycle inside a void function:
//
//    sbr_config_t config;
//    wav_t *music;
//    sfx_mxr_voice_id_t music_id;
//
//    if (!sbr_detect_device(&config)) {
//        return;
//    }
//    if (!sbr_initialize(&config)) {
//        return;
//    }
//
//    music = wav_load_from_file("music.wav");
//    if (!music) {
//        sbr_deinitialize();
//        return;
//    }
//
//    if (!sfx_mxr_initialize(SFX_MXR_BACKEND_DBL, SFX_BUFFER_4KB,
//                            SFX_MXR_16BIT, SFX_MXR_22KHZ,
//                            SFX_MXR_STEREO, 8)) {
//        goto cleanup_wav;
//    }
//
//    music_id = sfx_mxr_add_voice_from_file(music, 200, 200);
//    if (music_id == SFX_MXR_INVALID_VOICE) {
//        goto cleanup_mixer;
//    }
//    if (!sfx_mxr_set_voice_looping(music_id, 0)) {
//        goto cleanup_mixer;
//    }
//    if (!sfx_mxr_stream_start()) {
//        goto cleanup_mixer;
//    }
//
//    for (;;) {
//        sfx_mxr_stream_service();
//        if (!sfx_mxr_stream_is_active() ||
//            !sfx_mxr_is_voice_playing(music_id)) {
//            break;
//        }
//        /* Keep worst-case work below the selected backend deadline. */
//    }
//    sfx_mxr_stream_stop();
//
// cleanup_mixer:
//    sfx_mxr_deinitialize();
// cleanup_wav:
//    wav_free(music);
//    sbr_deinitialize();
//    return;
//
// Ownership and lifetime:
// - Mixer state is singleton/global; one pool and one backend exist at a time.
// - A file voice borrows its wav_t and open file. A memory voice borrows its raw
//   PCM buffer. A zero return from sfx_mxr_is_voice_playing() can precede
//   deferred cleanup. Remove the voice or deinitialize the mixer before freeing
//   a borrowed source.
// - The mixer owns its voice array, active-index cache, mix buffer, virtual WAV
//   and per-file-voice chunk buffers.
// - Voice handles belong to the current mixer session. Removal, natural
//   cleanup and deinitialization invalidate them.
// - Public mixer structures expose implementation state for diagnostics and are
//   otherwise read-only. Applications do not modify fields or free pointers.
// - sfx_mxr_deinitialize() runs before source objects are freed and before
//   sbr_deinitialize(). SBR refuses core-first teardown while MXR is attached.

#ifndef SFX_MXR_H
#define SFX_MXR_H

#include "sfx.h"
#include "wav.h"

// Compile-time limits. Mixer buffer capacities are sample frames, not bytes.
#define SFX_MXR_MAX_VOICES 8
#define SFX_MXR_INVALID_VOICE 0
#define SFX_MXR_MIN_BUFFER_SIZE 256
#define SFX_MXR_MAX_BUFFER_SIZE 8192

#define SFX_MXR_MIN_FREQUENCY 4000
#define SFX_MXR_MAX_FREQUENCY 48000

// Legacy public name. The current implementation consumes one transition step
// per rendered mix buffer, not per output sample.
#define SFX_MXR_TRANSITION_SAMPLES 64

// audio format configuration structures
typedef enum {
    SFX_MXR_8BIT = 8,
    SFX_MXR_16BIT = 16 // effective 16-bit Sound Blaster output requires SB16+
} mxr_bit_depth_t;

typedef enum {
    SFX_MXR_4KHZ = 4000U,
    SFX_MXR_8KHZ = 8000U,
    SFX_MXR_11KHZ = 11025U,
    SFX_MXR_16KHZ = 16000U,
    SFX_MXR_22KHZ = 22050U,
    SFX_MXR_44KHZ = 44100U
} mxr_sampling_rate_t;

typedef enum {
    SFX_MXR_MONO = 1,
    SFX_MXR_STEREO = 2
} mxr_audio_channels_t;

typedef enum {
    SFX_MXR_BACKEND_SPK,
    SFX_MXR_BACKEND_SGL,
    SFX_MXR_BACKEND_DBL
} sfx_mxr_backend_t;

// voice states for lifecycle management
#define SFX_MXR_VOICE_FREE 0           // voice slot available
#define SFX_MXR_VOICE_PLAYING 1        // source is eligible for rendering
#define SFX_MXR_VOICE_FINISHED 2       // voice completed, ready for cleanup

// voice data sources supported by mixing engine
typedef enum {
    SFX_MXR_VOICE_FROM_FILE,
    SFX_MXR_VOICE_FROM_MEMORY
} sfx_mxr_data_source_t;

// Session-local voice handle for control operations.
typedef unsigned long sfx_mxr_voice_id_t;

// Stereo volume pair in the range 0 through 255. Mono output uses the larger of
// left and right rather than averaging them.
typedef struct {
    unsigned int left;                 // left channel volume (0-255)
    unsigned int right;                // right channel volume (0-255)
} sfx_mxr_stereo_volume_t;

// Standalone format descriptor retained as a public helper type. Current add
// functions accept format fields directly and do not consume this structure.
// The accepted memory-source range is 4000-48000 Hz, 8 or 16 bits and 1 or 2
// channels.
typedef struct {
    unsigned int sample_rate;          // source sample rate in Hz
    unsigned int bit_depth;            // source bit depth (8 or 16)
    unsigned int channels;             // source channels (1=mono, 2=stereo)
    unsigned int block_align;          // bytes per complete sample frame
} sfx_mxr_stream_format_t;

// Implementation-owned voice record exposed for diagnostics. Application code
// controls voices by ID and must not modify fields or free pointers. wav_handle
// and mem_buffer are borrowed. wav_stream_chunk_buffer is mixer-owned and is
// released when the voice is cleaned up.
typedef struct {
    int state;                         // voice state (free/playing/finished)
    sfx_mxr_data_source_t data_source; // voice data source (WAV file or RAM buffer)

    // WAV voice data
    wav_t *wav_handle;                 // borrowed disk-backed WAV
    unsigned long wav_sample_position; // legacy loaded-buffer frame cursor
    unsigned int wav_fractional_position; // fractional low word of 16.16 position

    // support for streaming voice from WAV file
    int wav_stream_enabled;                  // nonzero uses file chunks
    unsigned long wav_stream_file_position;  // next source frame to load
    unsigned long wav_stream_chunk_size;     // chunk capacity in source frames
    unsigned char *wav_stream_chunk_buffer;  // mixer-owned file-source chunk
    unsigned long wav_stream_chunk_samples;  // valid complete frames in chunk
    unsigned long wav_stream_chunk_position; // next frame, overshoot is carried

    // in-memory voice data
    unsigned char *mem_buffer;         // borrowed raw PCM bytes
    unsigned long mem_size;            // total buffer size in bytes
    unsigned long mem_position;        // byte mirror of mem_sample_position

    // format-aware memory voice state
    unsigned int mem_sample_rate;      // source rate: 4000-48000 Hz
    unsigned int mem_bit_depth;        // source bit depth (8 or 16)
    unsigned int mem_channels;         // source channels (1=mono, 2=stereo)
    unsigned int mem_block_align;      // bytes per complete sample frame
    unsigned long mem_num_samples;     // complete frames, partial tail ignored
    unsigned long mem_sample_position; // current complete-frame position
    unsigned int mem_fractional_position; // fractional low word of 16.16 position

    // voice control parameters
    sfx_mxr_stereo_volume_t volume;    // future-render volume, 0 through 255
    int loop_enabled;                  // nonzero wraps the source
    sfx_mxr_voice_id_t voice_id;       // current-session handle

    // effective source rate for pitch/speed adjustment
    unsigned int original_source_rate;  // source rate at voice creation
    unsigned int current_playback_rate; // current effective source rate
    unsigned int target_playback_rate;  // requested effective source rate
    int frequency_modified;             // target rate differs from original

    // stepped frequency transition state
    int transition_active;                   // nonzero while steps remain
    unsigned int transition_steps_remaining; // rendered buffers remaining
    long frequency_step_per_sample;          // legacy name: Hz per rendered buffer
} sfx_mxr_voice_t;

// Implementation-owned mixer pool exposed for diagnostics. Application code
// must not mutate this structure or free any pointer stored in it.
typedef struct {
    sfx_mxr_voice_t *voices;           // dynamic voice array
    int max_voices;                    // maximum number of voices (configurable)
    unsigned long voice_counter;       // next session-handle counter
    int num_active_voices;             // allocated PLAYING/FINISHED voice count

    // DOS game optimization: active voice caching for faster mixing loops
    int *active_voice_indices;         // cached non-FREE voice slot indices
    int active_voice_cache_size;       // cached playing/finished slot count

    // configurable mixing buffer management
    unsigned char *mix_buffer;         // dynamic mixing buffer
    unsigned int mix_buffer_size;      // maximum frames generated per callback
    unsigned int mix_buffer_bytes;     // allocated bytes at effective format

    // streaming integration state
    sfx_mxr_backend_t backend;         // selected streaming backend
    int streaming_active;              // mixer start/stop latch, backend may be inactive
    unsigned int target_sample_rate;   // effective output sample rate after backend negotiation
    int target_channels;               // effective output channels (1=mono, 2=stereo)
    int target_bit_depth;              // effective output bit depth (8 or 16)

    wav_t *virtual_wav;                // owned wav_t bridge to streaming backend (freed on deinit)

} sfx_mxr_pool_t;

// Initialize the singleton mixer pool and selected backend without starting
// playback. After basic argument and early device checks, any previous mixer is
// deinitialized. The function then allocates the voice table, active-index
// cache, mix buffer and virtual WAV and asks SPK, SGL or DBL to validate and
// initialize the effective format. A later allocation/backend failure leaves no
// active mixer.
//
// backend selects the hardware streaming path.
// buffer_size is the backend buffer-size enum measured in bytes, it is not a
// mixer frame count.
// bit_depth, sample_rate and channels request the output format. SPK normalizes
// the request to 8-bit mono at no more than 16 kHz. Hardware validation may
// reject other unsupported combinations.
// num_voices is required and must be from 1 through SFX_MXR_MAX_VOICES.
// Returns 1 on success or 0 with LAST_ERROR set on failure.
int sfx_mxr_initialize(sfx_mxr_backend_t backend, sfx_buffer_size_t buffer_size,
                       mxr_bit_depth_t bit_depth, mxr_sampling_rate_t sample_rate, 
                       mxr_audio_channels_t channels, int num_voices);

// Stop the backend if necessary, deinitialize it, release all voices and their
// mixer-owned chunks, free the virtual WAV and pool allocations, and invalidate
// every voice ID. Borrowed WAV objects and memory PCM buffers are not freed.
// Call this before freeing borrowed sources and before sbr_deinitialize().
void sfx_mxr_deinitialize(void);

// Start the initialized backend. The backend may immediately request mixed
// frames while priming output buffers, so voices added before this call can be
// present in the first queued audio. Starting an already active mixer succeeds
// without reprogramming hardware. A mixer with no voices starts with silence.
// Returns 1 on success or 0 with LAST_ERROR set on failure.
int sfx_mxr_stream_start(void);

// Stop hardware output while preserving the pool, voices, source positions and
// allocations for a later restart. This does not remove voices.
void sfx_mxr_stream_stop(void);

// Report whether the selected backend remains active. For SGL and DBL this call
// also performs their cooperative foreground pump, for SPK it is a passive
// query. Mixer output can remain active indefinitely while no voices are
// playing because an empty pool renders silence.
// Returns 1 while the backend is active and 0 otherwise.
int sfx_mxr_stream_is_active(void);

// Run the selected backend's required foreground service. The backend may ask
// the virtual WAV to mix a new output buffer, which can perform file reads,
// format conversion, voice cleanup and copying. Call this frequently and before
// slow foreground work. This function is the uniform pump for SPK, SGL and DBL.
void sfx_mxr_stream_service(void);

// Add a disk-backed PCM WAV voice. wav must be a handle returned by
// wav_load_from_file() with its file still open. The mixer borrows the wav_t,
// allocates a private chunk buffer and synchronously reads the first chunk
// before returning. The wav_t remains valid until the voice is removed,
// naturally cleaned up or the mixer is deinitialized.
// left_volume and right_volume must be from 0 through 255, values are not
// clamped. Returns a session-local voice handle or SFX_MXR_INVALID_VOICE.
sfx_mxr_voice_id_t sfx_mxr_add_voice_from_file(wav_t *wav,
                                         unsigned int left_volume, unsigned int right_volume);

// Add a borrowed raw PCM memory voice. buffer remains allocated and unchanged
// until the voice is removed, naturally cleaned up or the mixer is
// deinitialized. size is in bytes and contains at least one complete frame, a
// trailing partial sample frame is ignored.
// sample_rate is 4000-48000 Hz, bit_depth is 8 or 16, and channels is 1 or 2.
// left_volume and right_volume must be from 0 through 255 and are not clamped.
// Returns a session-local voice handle or SFX_MXR_INVALID_VOICE on failure.
sfx_mxr_voice_id_t sfx_mxr_add_voice_from_memory(unsigned char *buffer, unsigned long size,
                                               unsigned int sample_rate, unsigned int bit_depth,
                                               unsigned int channels,
                                               unsigned int left_volume, unsigned int right_volume);

// Remove one voice, release its mixer-owned file chunk, remove it from the
// active cache and invalidate its ID. Audio already mixed into backend buffers
// may still play. Returns 1 on success or 0 if the ID is invalid or not found.
int sfx_mxr_remove_voice(sfx_mxr_voice_id_t voice_id);

// Set the volume used by future renders of one voice. Values must be from 0
// through 255 and are not clamped. Mono output uses the larger channel value.
// Already queued output is unchanged.
// Returns 1 on success or 0 if the voice is not found.
int sfx_mxr_set_voice_volume(sfx_mxr_voice_id_t voice_id,
                             unsigned int left_volume, unsigned int right_volume);

// Select one-shot or looping source behavior for future renders. A nonzero
// value enables looping. Already queued output is unchanged.
// Returns 1 on success or 0 if the voice is not found.
int sfx_mxr_set_voice_looping(sfx_mxr_voice_id_t voice_id, int enable);

// Request a new effective source playback rate for pitch/speed control.
// frequency zero is rejected, other values are clamped to 4000-48000 Hz. The
// call first rescales the current source cursor with integer arithmetic,
// which can jump source content. When the rescaled position remains valid, one
// of 64 transition steps is then consumed per render of that voice. A looping
// memory voice whose rescale reaches EOF wraps to zero, a non-looping one becomes
// FINISHED and returns before transition state is created. Integer division can
// make a step's Hz delta zero before the final snap to target. Transition time
// depends on output-buffer duration and service cadence. Nearest-neighbor
// selection is not click-free or filtered. Already queued output is unchanged.
//
// Current memory-voice limitations: render-path selection uses the original
// mem_sample_rate. If that rate equals mixer output, non-muted rendering ignores
// modified playback rates. A transition back to the original rate is rendered
// at that original rate immediately. Cursor rescaling and the internal
// transition countdown still occur unless the EOF case above returns early.
// Returns 1 on success or 0 for an invalid ID, state or zero frequency.
int sfx_mxr_set_voice_frequency(sfx_mxr_voice_id_t voice_id, 
                               unsigned int frequency);

// Report whether an ID currently names a PLAYING voice. This does not service
// the backend. FINISHED voices return 0 even if deferred cleanup has not run,
// and queued output may still contain their audio. Remove the voice or
// deinitialize the mixer before freeing its borrowed source.
int sfx_mxr_is_voice_playing(sfx_mxr_voice_id_t voice_id);

// Remove every voice and release all mixer-owned file chunks. The backend keeps
// running and future output buffers contain silence until voices are added or
// the mixer stream is stopped. Already queued output may still play.
void sfx_mxr_stop_all_voices(void);

// Return the pool's active-voice bookkeeping count. Natural completion can leave
// this count one render behind until the FINISHED voice is cleaned up.
int sfx_mxr_get_active_voice_count(void);

#endif
