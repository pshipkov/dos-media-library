// Continuous Sound Blaster playback through a two-half auto-init DMA ring.
// One contiguous DMA allocation (buffer) is divided into two slots. Hardware
// reads both slots repeatedly while foreground code prepares the slot that
// DMA has finished using.
//
// Execution model:
//
//   WAV file or mixer callback
//              |
//              | foreground - load, mix and copy samples
//              v
//       EMPTY -> FILLING -> READY -> PLAYING
//         ^                              |
//         |                              | DMA half completed
//         +------------ IRQ -------------+
//
// - EMPTY permits foreground to claim the slot.
// - FILLING gives foreground exclusive ownership of the slot bytes.
// - READY reserves complete, immutable bytes for the next DMA half.
// - PLAYING records that the completion IRQ has advanced to that slot.
//
// The DBL-owned portion of the hardware IRQ performs bounded hardware and
// byte-sized state work. It identifies and acknowledges this device's
// interrupt, changes the completed PLAYING slot to EMPTY, changes the other
// READY slot to PLAYING, and signals completion or underrun. A foreign source
// on the shared IRQ may chain the previous owner, whose work is outside DBL.
// WAV access, DOS services, allocation, mixing, sample copying, DSP reset and
// error reporting remain in foreground code.
//
// Foreground service:
// sfx_dbl_stream_is_active() is both the activity query and the required
// foreground service pump. It must run more often than one half-buffer
// duration:
//
//   half duration in milliseconds =
//       1000UL * half_buffer_size / wav->format.byte_rate
//
// The worst-case interval between calls includes disk access, mixing, console
// output and other game-loop work. Missing the deadline causes the IRQ to mask
// DMA and report a deferred underrun, stopping further transfer through a slot
// that foreground may still be filling.
//
// End-of-stream and looping:
// - A non-looping final slot contains the remaining audio followed by
//   format-correct PCM silence and carries the LAST marker.
// - Foreground service keeps the following slot silent while LAST plays, so
//   the auto-init handoff is harmless when the service deadline is met.
// - Completion of LAST masks DMA and queues cleanup for foreground service.
// - Looping wraps to the source beginning while filling the same slot, so a
//   short source does not add a silent gap at each loop boundary.
//
// Sound Blaster compatibility:
// - Sound Blaster 1.x does not support auto-init DMA, so this code won't work on it.
// - Sound Blaster 2.0 and Pro-class devices use 8-bit high-speed auto-init DMA.
//   Stopping this mode requires a DSP reset.
// - Sound Blaster 16-class hardware supports 8/16-bit auto-init DMA and
//   hardware pause/resume.
//
// Minimal lifecycle:
//
//    sbr_config_t config;
//    wav_t *wav;
//
//    if (!sbr_detect_device(&config)) {
//        return;
//    }
//    if (!sbr_initialize(&config)) {
//        return;
//    }
//
//    wav = wav_load_from_file("audio.wav");
//    if (!wav) {
//        sbr_deinitialize();
//        return;
//    }
//
//    if (!sfx_dbl_initialize(wav, SFX_BUFFER_8KB)) {
//        goto cleanup_wav;
//    }
//    sfx_dbl_set_looping(0);
//    if (!sfx_dbl_stream_start()) {
//        goto cleanup_dbl;
//    }
//
//    while (sfx_dbl_stream_is_active()) {
//        /* Keep worst-case work below one half duration. */
//    }
//
// cleanup_dbl:
//    sfx_dbl_deinitialize();
// cleanup_wav:
//    wav_free(wav);
//    sbr_deinitialize();
//    return;
//
// Ownership and lifetime:
// - The wav_t passed to initialize or stream_all is borrowed and remains valid
//   until DBL is deinitialized.
// - DBL owns its contiguous DMA allocation and installed IRQ handler.
// - Only one DBL instance can exist because it uses global Sound Blaster state.
// - Application code treats sfx_dbl_t fields as read-only implementation state
//   and uses the public functions to control playback.
// - sfx_dbl_deinitialize() runs before sbr_deinitialize(). SBR refuses
//   core-first teardown while the DBL owner remains attached.

#ifndef SFX_DBL_H
#define SFX_DBL_H

#include "sfx.h"
#include "wav.h"

// Retained for source compatibility with older applications. The current DBL
// implementation does not read this value or append samples to the source.
// Final DMA slots are padded directly with format-correct PCM silence.
#define SFX_DBL_PADDING_SAMPLES 1500

// Implementation-owned double-buffer state. Applications may inspect these
// fields for diagnostics but must not modify them or free their pointers.
typedef struct {
    // One contiguous allocation split into two logical DMA slots.
    // buffer_half_1 is the allocation base. buffer_half_2 aliases
    // buffer_half_1 + half_buffer_size and must never be freed separately.
    unsigned char far *buffer_half_1;
    unsigned char far *buffer_half_2;

    void *source_wav;                   // borrowed wav_t pointer
    unsigned long wav_position;         // next source frame to fill
    unsigned long remaining_samples;    // source frames to the next EOF
    unsigned char current_playing_half; // 1 or 2 active; reset to 1 when idle
    int streaming_active;               // mirror; use stream_is_active()
    int auto_init_enabled;              // internal hardware cleanup state
    int looping_enabled;                // nonzero wraps future fills at EOF
    sfx_buffer_size_t buffer_size;      // total DMA allocation size in bytes
    unsigned int half_buffer_size;      // bytes per slot and refill deadline
} sfx_dbl_t;

// Validate the source and selected Sound Blaster, deinitialize any previous DBL
// instance, adapt the total DMA buffer size, and allocate one contiguous block
// that satisfies DMA boundary restrictions. Source samples are not loaded and
// DMA is not started until stream_start(), after options such as looping have
// been selected.
//
// wav is borrowed and remains valid through deinitialize.
// buffer_size is the requested total size and may be adapted for a short source.
// Returns 1 on success or 0 with LAST_ERROR set on failure.
int sfx_dbl_initialize(wav_t *wav, sfx_buffer_size_t buffer_size);

// Fill both DMA slots in foreground, configure auto-init DMA and the DSP,
// install the IRQ handler, and begin playback. Hardware interrupts must be
// enabled on entry. Calling start while the ring is already running succeeds
// without restarting it.
// Returns 1 on success or 0 with LAST_ERROR set on failure.
int sfx_dbl_stream_start(void);

// Stop and quiesce playback, mask DMA, reset the DSP, restore the previous IRQ
// handler and PIC mask state, rewind the source cursor, and clear both slots to
// PCM silence. The allocation and borrowed source remain attached for restart.
void sfx_dbl_stream_stop(void);

// Request a hardware pause at the current DMA position. Pause is supported only
// by SB16-class DSPs. The hardware-generation rule applies to both 8- and
// 16-bit sample playback. The pause point is asynchronous and does not
// necessarily equal the source position observed by foreground code.
// Returns 1 on success or 0 for unsupported hardware or an invalid state.
int sfx_dbl_stream_pause(void);

// Continue a previously paused SB16-class auto-init transfer from its DMA
// position. Returns 1 on success or 0 for unsupported hardware or an invalid
// state.
int sfx_dbl_stream_resume(void);

// Perform deferred foreground work, including slot refill, source access,
// mixing, copying, normal completion, underrun handling and teardown. This is a
// mandatory service call rather than a passive flag read. Call it more often
// than one half-buffer duration and avoid unbounded work between calls.
//
// Returns 1 while playback remains active. A return value of 0 means playback
// has stopped and does not alone distinguish completion, explicit stop or
// failure. Failures set LAST_ERROR.
int sfx_dbl_stream_is_active(void);

// Select the producer's EOF policy. Set this before stream_start() so both
// primed slots use the intended policy. A change during playback affects only
// future fills. Data already READY or PLAYING remains unchanged.
// mode is zero for one-shot playback and nonzero for looping playback.
void sfx_dbl_set_looping(int mode);

// Stop playback if necessary, restore the previous IRQ owner, free the single
// contiguous DMA allocation and release DBL state. Call this before freeing the
// borrowed wav_t and before sbr_deinitialize().
void sfx_dbl_deinitialize(void);

// Blocking one-shot convenience wrapper. It initializes DBL, starts playback,
// waits one millisecond after each foreground pump call, and deinitializes DBL
// before returning. The actual interval also includes source and mixing work.
// It does not enable looping. Escape terminates playback early and is treated
// as successful user cancellation.
// Returns 1 on completion or Escape cancellation and 0 on setup, source or
// underrun failure.
int sfx_dbl_stream_all(wav_t *wav, sfx_buffer_size_t buffer_size);

// Hardware IRQ entry point installed and removed by stream_start()/stop().
// Application code never calls this function directly. The DBL-owned portion
// performs bounded interrupt ownership, slot-state, DMA-mask and acknowledge
// work. A foreign source may chain the previous IRQ owner outside that bound.
// All source access and cleanup work is deferred to foreground service.
void interrupt sfx_dbl_irq_handler(void);

#endif
