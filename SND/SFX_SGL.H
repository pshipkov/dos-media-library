// Foreground-serviced Sound Blaster playback through two DMA-safe slots and
// single-cycle DMA. The public SGL name is retained for compatibility, the
// current implementation uses two independently allocated buffers so one slot
// can be prepared while the other plays.

// Execution model:
//
//   WAV file or mixer callback
//              |
//              | foreground: load, mix and copy samples
//              v
//       EMPTY -> FILLING -> READY
//         ^                    |
//         |                    | foreground: program DMA/DSP
//         |                    v
//         +------ IRQ ------ PLAYING
//
// Single-cycle hardware stops after each PLAYING chunk. The SGL-owned part of
// the IRQ acknowledges the source, changes PLAYING to EMPTY and publishes a
// completion sequence. It does not start the READY slot. Foreground service
// starts that slot first and then refills the newly EMPTY slot.
//
// Foreground service and timing:
// - sfx_sgl_stream_chunk() performs one checked foreground service step.
// - sfx_sgl_stream_is_active() performs the same service and returns activity.
// - Both may load from disk, invoke a mixer callback, copy samples, program DMA
//   and send DSP commands, neither is a passive status read.
// - Call one of them frequently. Once a chunk completes, output remains stopped
//   until the next service call. A late call is memory safe but adds an audible
//   gap of at least completion-to-service latency plus restart programming.
// - There is no DBL-style unsafe refill deadline because single-cycle DMA has
//   already stopped before foreground reuses the completed slot.
//
// End-of-stream and looping:
// - A non-looping final chunk uses its exact byte count. Unused slot capacity is
//   not transferred, so no silence padding or LAST marker is required.
// - Playback finishes in foreground after the final IRQ leaves no READY slot
//   and no source frames remain.
// - Looping wraps to the source beginning while filling the same slot. This
//   avoids extra silence at the source boundary, but normal single-cycle
//   boundary gaps remain possible when foreground service is late.
//
// Sound Blaster compatibility:
// - Single-cycle playback is available on Sound Blaster 1.x, 2.x, Pro and 16
//   class hardware, subject to format capability validation.
// - The backend accepts 8- or 16-bit PCM output. Pre-SB16 hardware is limited to
//   the formats supported by the detected device.
// - SB Pro stereo uses legacy sample-rate and transfer-size compensation.
// - Hardware pause/resume is exposed only on SB16-class devices.
//
// Minimal checked, resource-safe lifecycle inside a void function:
//
//    sbr_config_t config;
//    wav_t *wav;
//    sfx_stream_result_t step;
//
//    if (!sbr_detect_device(&config)) {
//        return;
//    }
//    if (!sbr_initialize(&config)) {
//        return;
//    }
//
//    wav = wav_load_from_file("music.wav");
//    if (!wav) {
//        sbr_deinitialize();
//        return;
//    }
//
//    if (!sfx_sgl_initialize(wav, SFX_BUFFER_4KB)) {
//        goto cleanup_wav;
//    }
//    sfx_sgl_set_looping(0);
//    if (!sfx_sgl_stream_start()) {
//        goto cleanup_sgl;
//    }
//
//    do {
//        /* Keep foreground work bounded so completion gaps stay short. */
//        step = sfx_sgl_stream_chunk();
//    } while (step == SFX_STREAM_STEP_OK);
//    /* SFX_STREAM_STEP_ERROR leaves diagnostic text in LAST_ERROR. */
//
// cleanup_sgl:
//    sfx_sgl_deinitialize();
// cleanup_wav:
//    wav_free(wav);
//    sbr_deinitialize();
//    return;
//
// Ownership and lifetime:
// - The wav_t passed to initialize is borrowed and remains valid until SGL is
//   deinitialized. stream_all borrows it until that blocking call returns.
// - SGL owns two independent DMA allocations and its installed IRQ handler.
// - Only one SGL instance can exist because it uses global Sound Blaster state.
// - Application code treats sfx_sgl_t fields as read-only diagnostics and uses
//   the public functions to control playback.
// - sfx_sgl_deinitialize() runs before wav_free() and sbr_deinitialize(). SBR
//   refuses core-first teardown while the SGL owner remains attached.

#ifndef SFX_SGL_H
#define SFX_SGL_H

#include "sfx.h"
#include "wav.h"

// Implementation-owned SGL state. Applications may inspect these fields for
// diagnostics but must not modify them or free their pointers. The second slot
// and synchronization state remain private to SFX_SGL.C.
typedef struct {
    unsigned char far *buffer;       // compatibility alias for private slot 0
    void *source_wav;                // borrowed wav_t pointer
    unsigned long wav_position;      // next source frame to prepare
    unsigned long remaining_samples; // producer frames until the next EOF
    unsigned long physical_addr;     // diagnostic physical address of slot 0
    sfx_buffer_size_t buffer_size;   // allocated byte capacity of each slot
    unsigned char page;              // compatibility DMA page for slot 0
    unsigned int offset;             // compatibility DMA offset for slot 0
    unsigned long chunk_size;        // nominal bytes targeted for each fill
    unsigned long last_chunk_size;   // last started transfer; completion may clear it
    int streaming_active;            // mirror; use a foreground service API
    int looping_enabled;             // nonzero wraps future fills at EOF
} sfx_sgl_t;

// Require a valid PCM wav_t source, including a mixer virtual WAV, validate the
// supported subset and selected Sound Blaster limits, deinitialize any previous
// SGL instance, adapt the per-slot capacity, select a nominal chunk size and
// allocate two independent buffers that satisfy DMA boundary restrictions.
// Source samples are not loaded and no IRQ or DMA transfer starts here. The
// source has a nonzero sample rate, 1 or 2 channels, 8 or 16 bits and a matching
// nonzero block alignment.
//
// wav is borrowed and remains valid through deinitialize.
// buffer_size requests the capacity of each slot and may be adapted.
// Returns 1 on success or 0 with LAST_ERROR set on failure.
int sfx_sgl_initialize(wav_t *wav, sfx_buffer_size_t buffer_size);

// Perform one checked foreground service step. Consume any published completion,
// start an already READY slot before doing source work, then refill EMPTY slots.
// This call may access a file or mixer callback, copy samples, program DMA, send
// DSP commands, finish playback or perform deferred cleanup.
//
// Call only after a successful stream_start(). Returns SFX_STREAM_STEP_OK while
// active, SFX_STREAM_STEP_EOF when this call observes clean natural completion,
// or SFX_STREAM_STEP_ERROR for an invalid state or playback failure. Failures
// set LAST_ERROR.
sfx_stream_result_t sfx_sgl_stream_chunk(void);

// Fill up to two slots in foreground, configure the DSP, install the IRQ handler,
// start the first READY single-cycle transfer and then unmask its IRQ. Hardware
// interrupts must be enabled on entry. Select looping before this call so both
// primed slots use the intended policy. Calling start while already active
// succeeds without restarting playback.
// Returns 1 on success or 0 with LAST_ERROR set on failure.
int sfx_sgl_stream_start(void);

// Stop and quiesce playback, reset DMA controller state and the DSP, restore the
// previous IRQ handler and PIC mask state, rewind the producer cursor and reset
// slot state. The two allocations and borrowed source remain attached for
// restart.
void sfx_sgl_stream_stop(void);

// Request an SB16-class hardware pause. The source producer may already be ahead
// because another slot is READY. A return of 1 means the request was accepted
// from global PLAYING state. DSP-write failure is not reported. Returns 0 when
// the device, DSP generation or global state is unsuitable.
int sfx_sgl_stream_pause(void);

// Request SB16-class resume. If completion raced with pause, foreground service
// starts the next READY transfer instead. A return of 1 means the request was
// accepted and does not report DSP-write failure. Returns 0 when the device, DSP
// generation, global PAUSED state or SGL instance is unsuitable.
int sfx_sgl_stream_resume(void);

// Perform the same foreground pump as stream_chunk() and return whether playback
// remains active. This is mandatory service, not a passive flag read. Call it as
// frequently as needed to keep single-cycle boundary gaps acceptably short.
// A return value of 0 is non-diagnostic and can mean completion, explicit stop,
// unavailable state or failure. A refill failure leaves LAST_ERROR set, while a
// current transfer drains, the call can temporarily return 1 after that failure.
int sfx_sgl_stream_is_active(void);

// Select the producer's EOF policy. Set this before stream_start() so both
// primed slots use the intended policy. A change during playback affects only
// future fills, READY and PLAYING bytes remain unchanged.
// enable is zero for one-shot playback and nonzero for looping playback.
void sfx_sgl_set_looping(int enable);

// Stop playback if necessary, restore the previous IRQ owner, free both separate
// DMA allocations and release SGL state. Call this before freeing the borrowed
// wav_t and before sbr_deinitialize().
void sfx_sgl_deinitialize(void);

// Blocking one-shot convenience wrapper. It initializes and starts SGL, pumps
// foreground service, waits one millisecond between active pump calls and
// deinitializes before returning. It does not enable looping or poll Escape.
// Returns 1 on natural completion and 0 on setup, source or hardware failure.
int sfx_sgl_stream_all(wav_t *wav, sfx_buffer_size_t buffer_size);

// Hardware IRQ entry point installed and removed by stream_start()/stop().
// Application code never calls it directly. The SGL-owned path performs bounded
// interrupt ownership, acknowledgement, slot retirement and completion
// publication. A foreign source may chain the previous IRQ owner outside that
// bound. All source access, DMA/DSP restart and cleanup work is deferred to
// foreground.
void interrupt sfx_sgl_irq_handler(void);

#endif
