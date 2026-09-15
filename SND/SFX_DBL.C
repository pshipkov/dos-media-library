#include <dos.h>
#include <stdlib.h>
#include <alloc.h>
#include <mem.h>

#include "cmn.h"
#include "sbr.h"
#include "sfx_dbl.h"

#define DBL_SLOT_EMPTY       0
#define DBL_SLOT_FILLING     1
#define DBL_SLOT_READY       2
#define DBL_SLOT_PLAYING     3

#define DBL_EVENT_DRAINED    0x01
#define DBL_EVENT_UNDERRUN   0x02

// SLOT OWNERSHIP
//
// Each slot has exactly one owner. Foreground code is the only producer of
// audio bytes. DMA is the consumer, and the IRQ publishes state transitions.
//
//     EMPTY --foreground claim--> FILLING --foreground publish--> READY
//     READY --IRQ publishes-----> PLAYING --completion IRQ------> EMPTY
//
// Foreground writes a slot only while it is FILLING. It publishes slot_last
// first and READY second, after every byte is valid. Foreground never changes
// a READY or PLAYING slot. At a boundary, DMA may begin reading the READY slot
// before the IRQ records it as PLAYING.
//
// Typical cycle:
//     after start     slot 0 = PLAYING   slot 1 = READY
//     IRQ 1           slot 0 = EMPTY     slot 1 = PLAYING
//     foreground      slot 0 = FILLING -> READY
//     IRQ 2           slot 0 = PLAYING   slot 1 = EMPTY
//
// Auto-init DMA enters the other physical half as soon as a half completes.
// The next slot must therefore be READY before the current half completes. A
// non-READY next slot is an underrun. The IRQ masks DMA immediately to stop
// further reads from bytes that foreground may still be changing.
//
// All synchronization decisions use the volatile byte fields above.
// dbl->current_playing_half is only a best-effort diagnostic mirror. WAV
// cursors, source calls, buffer writes, allocation, and error reporting remain
// owned by foreground code.

typedef struct {
    volatile unsigned char slot_state[2];
    volatile unsigned char slot_last[2];
    volatile unsigned char playing_slot;
    volatile unsigned char irq_sequence;
    volatile unsigned char events;
    volatile unsigned char running;
    volatile unsigned char startup_draining;
    volatile unsigned char startup_drain_seen;
    unsigned char service_sequence;
    unsigned char producer_eof;
} sfx_dbl_ring_t;
static sfx_dbl_ring_t _dbl_ring;

static int _dbl_stream_failed = 0;
static unsigned char _dbl_handler_installed = 0;

static unsigned int _dbl_save_flags(void) {
    unsigned int flags;

    asm {
        pushf
        pop ax
        mov flags, ax
    }
    return flags;
}

static void _dbl_restore_flags(unsigned int flags) {
    if (flags & 0x0200U) {
        enable();
    }
}

static unsigned char far *_dbl_slot_buffer(sfx_dbl_t *dbl,
                                            unsigned char slot) {
    return slot == 0 ? dbl->buffer_half_1 : dbl->buffer_half_2;
}

static void _dbl_reset_ring(void) {
    _dbl_ring.slot_state[0] = DBL_SLOT_EMPTY;
    _dbl_ring.slot_state[1] = DBL_SLOT_EMPTY;
    _dbl_ring.slot_last[0] = 0;
    _dbl_ring.slot_last[1] = 0;
    _dbl_ring.playing_slot = 0;
    _dbl_ring.irq_sequence = 0;
    _dbl_ring.events = 0;
    _dbl_ring.running = 0;
    _dbl_ring.startup_draining = 0;
    _dbl_ring.startup_drain_seen = 0;
    _dbl_ring.service_sequence = 0;
    _dbl_ring.producer_eof = 0;
}

// Fixed and bounded emergency quiesce used by the IRQ when foreground misses a
// deadline or the LAST slot completes. All normal DMA setup stays foreground.
static void _dbl_mask_dma(void) {
    unsigned char channel;

    if (sbr_device.bits_per_sample == 16 &&
        sbr_device.config.version >= SBR_VERSION_16) {
        channel = sbr_device.config.dma_16bit;
        outp(SFX_DMA_MASK_REG_16BIT, 0x04 | ((channel - 4) & 3));
    } else {
        channel = sbr_device.config.dma_8bit;
        outp(SFX_DMA_MASK_REG_8BIT, 0x04 | (channel & 3));
    }
}

static void _dbl_mask_irq_line(void) {
    unsigned char irq;
    unsigned char mask;

    irq = sbr_device.config.irq;
    if (irq < 8) {
        mask = inp(0x21);
        outp(0x21, mask | (1U << irq));
    } else {
        mask = inp(0xA1);
        outp(0xA1, mask | (1U << (irq - 8)));
    }
}

static void _dbl_unmask_irq_line(void) {
    unsigned char irq;
    unsigned char mask;

    irq = sbr_device.config.irq;
    if (irq < 8) {
        mask = inp(0x21);
        outp(0x21, mask & ~(1U << irq));
    } else {
        mask = inp(0x21);
        outp(0x21, mask & ~0x04U);
        mask = inp(0xA1);
        outp(0xA1, mask & ~(1U << (irq - 8)));
    }
}

static unsigned char _dbl_expected_irq_source(void) {
    return (sbr_device.bits_per_sample == 16) ? 0x02 : 0x01;
}

static unsigned char _dbl_irq_status(void) {
    unsigned int base;

    if (sbr_device.config.version < SBR_VERSION_16) {
        return _dbl_expected_irq_source();
    }
    base = sbr_device.config.base_port;
    outp(base + SBR_MIXER_ADDR, 0x82);
    return inp(base + SBR_MIXER_DATA);
}

static int _dbl_irq_pending(void) {
    unsigned char irq;

    irq = sbr_device.config.irq;
    if (irq < 8) {
        outp(0x20, 0x0A); // select primary PIC IRR
        return (inp(0x20) & (1U << irq)) != 0;
    }
    outp(0xA0, 0x0A); // select secondary PIC IRR
    return (inp(0xA0) & (1U << (irq - 8))) != 0;
}

static int _dbl_irq_in_service(void) {
    unsigned char irq;

    irq = sbr_device.config.irq;
    if (irq < 8) {
        outp(0x20, 0x0B); // select primary PIC ISR
        return (inp(0x20) & (1U << irq)) != 0;
    }
    outp(0xA0, 0x0B); // select secondary PIC ISR
    return (inp(0xA0) & (1U << (irq - 8))) != 0;
}

static int _dbl_drain_pending_irq(void) {
    unsigned char seen;
    int attempts;

    attempts = 0;
    while (_dbl_irq_pending() && attempts < 4) {
        seen = _dbl_ring.startup_drain_seen;
        _dbl_ring.startup_draining = 1;
        _dbl_unmask_irq_line();
        asm {
            sti
            nop
            cli
        }
        _dbl_mask_irq_line();
        _dbl_ring.startup_draining = 0;
        if (_dbl_irq_in_service()) {
            if (sbr_device.config.irq >= 8) {
                outp(0xA0, 0x20);
            }
            outp(0x20, 0x20);
        }
        if (_dbl_ring.startup_drain_seen == seen) {
            break;
        }
        attempts++;
    }
    _dbl_ring.startup_draining = 0;
    if (_dbl_irq_pending() || _dbl_irq_in_service()) {
        LAST_ERROR = "Unable to drain pending Sound Blaster IRQ before start";
        return 0;
    }
    return 1;
}

static int _dbl_claim_empty_slot(unsigned char slot) {
    unsigned int flags;
    int claimed = 0;

    flags = _dbl_save_flags();
    disable();
    if (_dbl_ring.slot_state[slot] == DBL_SLOT_EMPTY) {
        _dbl_ring.slot_state[slot] = DBL_SLOT_FILLING;
        claimed = 1;
    }
    _dbl_restore_flags(flags);
    return claimed;
}

static void _dbl_release_filling_slot(unsigned char slot) {
    unsigned int flags;

    flags = _dbl_save_flags();
    disable();
    if (_dbl_ring.slot_state[slot] == DBL_SLOT_FILLING) {
        _dbl_ring.slot_state[slot] = DBL_SLOT_EMPTY;
    }
    _dbl_restore_flags(flags);
}

static void _dbl_publish_slot(unsigned char slot, unsigned char is_last) {
    unsigned int flags;

    flags = _dbl_save_flags();
    disable();
    _dbl_ring.slot_last[slot] = is_last;
    _dbl_ring.slot_state[slot] = DBL_SLOT_READY;
    _dbl_restore_flags(flags);
}


static void _dbl_publish_silence(sfx_dbl_t *dbl, unsigned char slot) {
    wav_t *wav;
    unsigned char silence_value;

    wav = (wav_t *)dbl->source_wav;
    silence_value = (wav && wav->format.bits_per_sample == 8) ? 0x80 : 0x00;
    _fmemset(_dbl_slot_buffer(dbl, slot), silence_value, dbl->half_buffer_size);
    _dbl_publish_slot(slot, 0);
}

// Foreground-only producer. Looping wraps within the same half. A final
// non-looping half is padded with PCM silence and published with LAST set.
static sfx_stream_result_t _dbl_fill_slot(sfx_dbl_t *dbl,
                                          unsigned char slot,
                                          unsigned char *is_last) {
    wav_t *wav;
    unsigned char far *target;
    unsigned char silence_value;
    unsigned long capacity_samples;
    unsigned long produced_samples;
    unsigned long actual_samples;

    if (!dbl || !dbl->source_wav || !is_last) {
        LAST_ERROR = "Invalid double-buffer state during foreground refill";
        return SFX_STREAM_STEP_ERROR;
    }

    wav = (wav_t *)dbl->source_wav;
    target = _dbl_slot_buffer(dbl, slot);
    if (!target || wav->format.block_align == 0) {
        LAST_ERROR = "Invalid double-buffer target or WAV alignment";
        return SFX_STREAM_STEP_ERROR;
    }

    capacity_samples = dbl->half_buffer_size / wav->format.block_align;
    if (capacity_samples == 0) {
        LAST_ERROR = "Double-buffer half is smaller than one sample frame";
        return SFX_STREAM_STEP_ERROR;
    }
    if (wav->num_samples == 0) {
        LAST_ERROR = "Cannot stream an empty WAV source";
        return SFX_STREAM_STEP_EOF;
    }

    *is_last = 0;
    produced_samples = 0;
    silence_value = (wav->format.bits_per_sample == 8) ? 0x80 : 0x00;
    _fmemset(target, silence_value, dbl->half_buffer_size);

    while (produced_samples < capacity_samples) {
        unsigned long available_samples;
        unsigned long samples_to_load;
        unsigned long bytes_to_copy;

        if (dbl->wav_position >= wav->num_samples) {
            if (!dbl->looping_enabled) {
                break;
            }
            dbl->wav_position = 0;
        }

        available_samples = wav->num_samples - dbl->wav_position;
        samples_to_load = capacity_samples - produced_samples;
        if (samples_to_load > available_samples) {
            samples_to_load = available_samples;
        }
        if (samples_to_load == 0) {
            break;
        }

        if (!wav_get_samples(wav, dbl->wav_position, samples_to_load) ||
            !wav->loaded_samples) {
            if (!wav->loaded_samples) {
                LAST_ERROR = "WAV refill returned no sample buffer";
            }
            return SFX_STREAM_STEP_ERROR;
        }

        actual_samples = wav->num_loaded_samples;
        if (actual_samples > samples_to_load) {
            actual_samples = samples_to_load;
        }
        if (actual_samples == 0) {
            LAST_ERROR = "WAV refill returned no samples";
            return SFX_STREAM_STEP_ERROR;
        }

        bytes_to_copy = actual_samples * wav->format.block_align;
        _fmemcpy(target + (unsigned int)(produced_samples *
                                        wav->format.block_align),
                 wav->loaded_samples, bytes_to_copy);
        dbl->wav_position += actual_samples;
        produced_samples += actual_samples;

    }

    if (produced_samples == 0) {
        return SFX_STREAM_STEP_EOF;
    }
    if (!dbl->looping_enabled && dbl->wav_position >= wav->num_samples) {
        *is_last = 1;
    }

    dbl->remaining_samples = (dbl->wav_position < wav->num_samples)
                           ? wav->num_samples - dbl->wav_position : 0;
    return SFX_STREAM_STEP_OK;
}

static sfx_stream_result_t _dbl_produce_slot(sfx_dbl_t *dbl,
                                              unsigned char slot) {
    sfx_stream_result_t result;
    unsigned char is_last;

    is_last = 0;
    result = _dbl_fill_slot(dbl, slot, &is_last);
    if (result != SFX_STREAM_STEP_OK) {
        _dbl_release_filling_slot(slot);
        return result;
    }

    if (is_last) {
        _dbl_ring.producer_eof = 1;
    }
    _dbl_publish_slot(slot, is_last);
    return SFX_STREAM_STEP_OK;
}

static int _dbl_prime_ring(sfx_dbl_t *dbl) {
    sfx_stream_result_t result;

    _dbl_reset_ring();
    dbl->wav_position = 0;
    dbl->remaining_samples = ((wav_t *)dbl->source_wav)->num_samples;

    if (!_dbl_claim_empty_slot(0)) {
        LAST_ERROR = "Failed to claim first double-buffer slot";
        return 0;
    }
    result = _dbl_produce_slot(dbl, 0);
    if (result != SFX_STREAM_STEP_OK) {
        if (result == SFX_STREAM_STEP_EOF) {
            LAST_ERROR = "No samples available to start double-buffer streaming";
        }
        return 0;
    }

    if (!_dbl_claim_empty_slot(1)) {
        LAST_ERROR = "Failed to claim second double-buffer slot";
        return 0;
    }
    if (_dbl_ring.producer_eof) {
        _dbl_publish_silence(dbl, 1);
    } else {
        result = _dbl_produce_slot(dbl, 1);
        if (result == SFX_STREAM_STEP_EOF) {
            // Slot zero ended exactly at EOF. Keep the following
            // hardware half silent until the LAST completion masks DMA.
            _dbl_publish_silence(dbl, 1);
        } else if (result == SFX_STREAM_STEP_ERROR) {
            return 0;
        }
    }

    return 1;
}

int sfx_dbl_initialize(wav_t *wav, sfx_buffer_size_t buffer_size) {
    sfx_dbl_t *dbl;
    unsigned char far *full_buffer;
    unsigned long addr, end_addr;
    int attempts;
    const int max_attempts = 10;
    unsigned int entire_buffer_size, half_buffer_size;
    unsigned long file_size_bytes;
    sfx_buffer_size_t adapted_buffer_size;

    // validate function parameters
    if (!sbr_device.config.is_initialized ||
        sbr_device.config.version == SBR_VERSION_UNKNOWN ||
        !wav) {
        LAST_ERROR = "Invalid parameters";
        return 0;
    }

    // validate audio format
    if (wav->format.bits_per_sample != 8 && wav->format.bits_per_sample != 16) {
        LAST_ERROR = "Only 8-bit and 16-bit WAV files are supported";
        return 0;
    }

    if (wav->format.format_tag != WAV_FORMAT_PCM) {
        LAST_ERROR = "Only PCM format WAV files are supported";
        return 0;
    }

    // Sound Blaster 1.x does not support auto-init DMA mode
    if (sbr_device.config.version == SBR_VERSION_1) {
        LAST_ERROR = "Double-buffer streaming requires Sound Blaster Pro or later";
        return 0;
    }

    // validate if the wav file is playable on the detected sound card
    if (!sfx_validate_capabilities(wav->format.sample_rate,
                                            wav->format.channels,
                                            wav->format.bits_per_sample)) {
        return 0;
    }

    // fully retire any previous instance before replacing the global pointer
    if (sbr_device.dbl) {
        sfx_dbl_deinitialize();
    }

    // reset DSP to ensure clean state, removing any contamination from previous methods
    sbr_reset_dsp();

    // perform additional DSP reset to clear any residual 16-bit state
    // send exit command to ensure DSP is not in auto-init mode from previous operations
    sbr_dsp_write(SFX_CMD_EXIT_AUTO_INIT);

    // perform second DSP reset after exit command for complete state clearing
    sbr_reset_dsp();

     // configure audio format early, before any operations that depend on these values
     sbr_device.bits_per_sample = wav->format.bits_per_sample;
     sbr_device.channels = wav->format.channels;
     sbr_device.sample_rate = wav->format.sample_rate;

    // CONTIGUOUS AUTO-INIT DMA RING
    //
    // buffer_size is the total size of one page-safe DMA allocation. The two
    // buffer_half pointers divide that allocation into equal logical slots.
    //
    //                  increasing physical address
    //                              --->
    //     +--------------------------+--------------------------+
    //     | slot 0 / buffer_half_1   | slot 1 / buffer_half_2   |
    //     +--------------------------+--------------------------+
    //     |<-- half_buffer_size ---->|<-- half_buffer_size ---->|
    //
    // Auto-init DMA repeats slot 0 -> slot 1 -> slot 0. Both slots are filled
    // in foreground at stream_start(), not here in initialize(). During
    // playback, foreground refills the slot most recently marked EMPTY.
    //
    // When adaptation is required, sfx_calculate_buffer_size() aims for a
    // total ring near half the source size, clamps it to supported enum values,
    // and uses a 2 KB minimum. A larger half gives foreground more time to
    // refill it. A smaller half uses less memory and requires more frequent
    // service.
    //
    // Correctness does not depend on a source spanning several IRQ cycles. A
    // non-looping source that fits entirely in slot 0 is represented as follows:
    //
    //     +--------------------------+--------------------------+
    //     | audio | silence          | safety silence           |
    //     +--------------------------+--------------------------+
    //       metadata: slot_last[0] = 1, slot_last[1] = 0
    //
    // The IRQ masks DMA when the LAST slot completes. The following slot is
    // pre-silenced because auto-init DMA may enter it before the IRQ masks the
    // channel. A looping source instead wraps to its beginning inside the same
    // slot, fills the whole slot, and is never marked LAST.

    file_size_bytes = (unsigned long)wav->num_samples * wav->format.block_align;
    adapted_buffer_size = sfx_calculate_buffer_size(buffer_size, file_size_bytes);

    // allocate double-buffer structure
    dbl = (sfx_dbl_t *)malloc(sizeof(sfx_dbl_t));
    if (!dbl) {
        LAST_ERROR = "Failed to allocate double-buffer streaming structure";
        return 0;
    }

    // calculate buffer sizes from adapted enum (not original request)
    entire_buffer_size = (unsigned int)adapted_buffer_size;
    half_buffer_size = (unsigned int)adapted_buffer_size / 2;
    if (half_buffer_size < wav->format.block_align) {
        LAST_ERROR = "Double-buffer half is smaller than one sample frame";
        free(dbl);
        return 0;
    }

    // allocate customizable buffer size for optimal timing stability
    // allocate one contiguous buffer for auto-init DMA (required for hardware cycling)
    // auto-init DMA needs to cycle through a single contiguous buffer automatically
    full_buffer = (unsigned char far *)farmalloc(entire_buffer_size);
    if (!full_buffer) {
        LAST_ERROR = "Failed to allocate contiguous full buffer for auto-init";
        free(dbl);
        return 0;
    }

    // validate DMA buffer does not cross a 64KB physical page boundary
    attempts = 0;
    while (attempts < max_attempts) {
        addr = ((unsigned long)FP_SEG(full_buffer) << 4) + FP_OFF(full_buffer);
        end_addr = addr + entire_buffer_size - 1;

        if ((addr >> 16) == (end_addr >> 16) &&
            (sbr_device.bits_per_sample < 16 || (addr >> 17) == (end_addr >> 17))) {
            break;
        }

        // crosses page boundary - try reallocating
        farfree(full_buffer);
        full_buffer = (unsigned char far *)farmalloc(entire_buffer_size);
        if (!full_buffer) {
            LAST_ERROR = "Failed to reallocate full buffer after page boundary check";
            free(dbl);
            return 0;
        }

        attempts++;
    }

    if (attempts >= max_attempts) {
        farfree(full_buffer);
        LAST_ERROR = "Failed to allocate a page-safe contiguous DMA ring";
        free(dbl);
        return 0;
    }

    // set up logical pointers to the two halves of the contiguous buffer
    dbl->buffer_half_1 = full_buffer;
    dbl->buffer_half_2 = full_buffer + half_buffer_size;

    // initialize double-buffer state
    dbl->source_wav = wav;
    dbl->wav_position = 0;
    dbl->remaining_samples = wav->num_samples;
    dbl->current_playing_half = 1;
    dbl->streaming_active = 0;
    dbl->auto_init_enabled = 0;
    dbl->buffer_size = adapted_buffer_size;
    dbl->half_buffer_size = half_buffer_size;
    dbl->looping_enabled = 0;  // looping disabled by default
    sbr_device.dbl = dbl; // assign to the global device
    _dbl_reset_ring();

    return 1;
}

static void _dbl_silence_and_detach(sfx_dbl_t *dbl) {
    unsigned int flags;
    int device_ready;

    device_ready = sbr_device.config.is_initialized &&
                   sbr_device.config.version != SBR_VERSION_UNKNOWN;
    flags = _dbl_save_flags();
    disable();
    _dbl_ring.running = 0;
    dbl->streaming_active = 0;
    if (device_ready) {
        _dbl_mask_dma();
        if (_dbl_handler_installed) {
            _dbl_mask_irq_line();
        }
    }
    _dbl_restore_flags(flags);

    // hardware is silenced in foreground while our vector still
    // owns any completion that was already latched at the PIC
    if (device_ready) {
        if (dbl->auto_init_enabled &&
            sbr_device.config.version >= SBR_VERSION_16) {
            // exit auto-init mode
            int is_16bit = sbr_device.bits_per_sample == 16 &&
                           sbr_device.config.version >= SBR_VERSION_16;
            sbr_dsp_write(is_16bit ? SFX_CMD_EXIT_AUTO_INIT_16BIT : SFX_CMD_EXIT_AUTO_INIT);
        }
        sfx_reset();
        sbr_reset_dsp();
        if (sbr_device.config.version < SBR_VERSION_16) {
            sbr_dsp_write(SFX_CMD_DISABLE_SPEAKER);
        }
    }

    flags = _dbl_save_flags();
    disable();
    if (_dbl_handler_installed) {
        if (device_ready) {
            _dbl_drain_pending_irq();
            sfx_acknowledge_dsp_interrupt();
        }
        sfx_remove_irq_handler(sbr_device.config.irq,
                               (void**)&sbr_device.dbl_old_irq_handler);
        _dbl_handler_installed = 0;
        sbr_device.dbl_old_irq_handler = NULL;
    }
    _dbl_restore_flags(flags);
}

int sfx_dbl_stream_start(void) {
    sfx_dbl_t *dbl;
    wav_t *wav;
    unsigned char rate_high, rate_low;
    unsigned long physical_addr;
    unsigned int flags;

    if (!sbr_device.config.is_initialized ||
        sbr_device.config.version == SBR_VERSION_UNKNOWN) {
        LAST_ERROR = "Sound Blaster device not initialized for double-buffer start";
        return 0;
    }

    dbl = (sfx_dbl_t *)sbr_device.dbl;
    if (!dbl) {
        LAST_ERROR = "Double-buffer not initialized";
        return 0;
    }

    wav = (wav_t *)dbl->source_wav;
    if (!wav) {
        LAST_ERROR = "No source WAV file";
        return 0;
    }

    if (_dbl_ring.running) {
        return 1;
    }
    if (dbl->streaming_active || _dbl_handler_installed) {
        // complete deferred LAST/underrun cleanup before reinstalling a vector
        sfx_dbl_stream_stop();
    }

    flags = _dbl_save_flags();
    if (!(flags & 0x0200U)) {
        LAST_ERROR = "Double-buffer streaming start requires interrupts enabled";
        return 0;
    }

    _dbl_stream_failed = 0;
    if (!_dbl_prime_ring(dbl)) {
        _dbl_stream_failed = 1;
        return 0;
    }

    physical_addr = ((unsigned long)FP_SEG(dbl->buffer_half_1) << 4)
                  + FP_OFF(dbl->buffer_half_1);
    if (!sfx_setup_dma(physical_addr, (unsigned long)dbl->buffer_size, 1)) {
        LAST_ERROR = "Failed to setup contiguous auto-init DMA ring";
        goto fail;
    }

    dbl->auto_init_enabled = 1; // using auto-init mode
    // set sample rate
    if (sbr_device.config.version >= SBR_VERSION_16) {
        rate_high = (unsigned char)((wav->format.sample_rate >> 8) & 0xFF);
        rate_low = (unsigned char)(wav->format.sample_rate & 0xFF);

        // 0x41 sets the DAC output rate for both 8- and 16-bit playback
        if (!sbr_dsp_write(SFX_CMD_SET_OUTPUT_RATE) ||
            !sbr_dsp_write(rate_high) ||
            !sbr_dsp_write(rate_low)) {
            LAST_ERROR = "Failed to set output sample rate";
            goto fail;
        }
    } else {
        unsigned int block_size;
        unsigned char time_constant;
        unsigned long divisor;

        // apply time constant compensation for accurate playback speed
        divisor = sfx_sbpro_time_compensation(sbr_device.config.version,
                                                wav->format.sample_rate,
                                                wav->format.channels);
        time_constant = (unsigned char)(256 - (1000000L / divisor));
        if (!sbr_dsp_write(SFX_CMD_SET_TIME_CONSTANT) ||
            !sbr_dsp_write(time_constant)) {
            LAST_ERROR = "Failed to set time constant";
            goto fail;
        }

        // set DMA block size
        block_size = dbl->half_buffer_size - 1;
        if (!sbr_dsp_write(SFX_CMD_SET_BLOCK_SIZE) ||
            !sbr_dsp_write((unsigned char)(block_size & 0xFF)) ||
            !sbr_dsp_write((unsigned char)((block_size >> 8) & 0xFF))) {
            LAST_ERROR = "Failed to set DMA block size";
            goto fail;
        }

        // enable speaker - required for audio output on older Sound Blaster cards
        if (!sbr_dsp_write(SFX_CMD_ENABLE_SPEAKER)) {
            LAST_ERROR = "Failed to enable speaker";
            goto fail;
        }
    }

    // No source work occurs after the handler is installed. Publish slot zero
    // as PLAYING before the DSP can generate its first completion interrupt.
    flags = _dbl_save_flags();
    disable();
    sfx_install_irq_handler(sbr_device.config.irq, sfx_dbl_irq_handler,
                            (void**)&sbr_device.dbl_old_irq_handler);
    _dbl_handler_installed = 1;
    _dbl_mask_irq_line();
    if (!_dbl_drain_pending_irq()) {
        _dbl_restore_flags(flags);
        goto fail;
    }
    sfx_acknowledge_dsp_interrupt();
    _dbl_ring.playing_slot = 0;
    _dbl_ring.slot_state[0] = DBL_SLOT_PLAYING;
    _dbl_ring.running = 1;
    dbl->current_playing_half = 1;
    dbl->streaming_active = 1;
    _dbl_restore_flags(flags);

    // start DSP playback in auto-initialize mode
    if (sbr_device.bits_per_sample == 16 && sbr_device.config.version >= SBR_VERSION_16) {
        unsigned char mode_byte = (sbr_device.channels == 2) ?
                                    SFX_MODE_16BIT_STEREO : SFX_MODE_16BIT_MONO;
        // for 16-bit DSP commands, length is in 16-bit words (2 bytes each)
        unsigned int word_count = (dbl->half_buffer_size / 2) - 1; // half buffer words - 1

        if (!sbr_dsp_write(SFX_CMD_16BIT_AUTO_INIT) ||
            !sbr_dsp_write(mode_byte) ||
            !sbr_dsp_write((unsigned char)(word_count & 0xFF)) ||
            !sbr_dsp_write((unsigned char)((word_count >> 8) & 0xFF))) {
            LAST_ERROR = "Failed to start 16-bit auto-init playback";
            goto fail;
        }
    } else if (sbr_device.config.version >= SBR_VERSION_16) {
        // SB16 8-bit auto-init mode
        unsigned char mode_byte = (sbr_device.channels == 2) ?
                                    SFX_MODE_8BIT_STEREO : SFX_MODE_8BIT_MONO;
        unsigned int byte_count = dbl->half_buffer_size - 1;
        if (!sbr_dsp_write(SFX_CMD_8BIT_AUTO_INIT_SB16) ||
            !sbr_dsp_write(mode_byte) ||
            !sbr_dsp_write((unsigned char)(byte_count & 0xFF)) ||
            !sbr_dsp_write((unsigned char)((byte_count >> 8) & 0xFF))) {
            LAST_ERROR = "Failed to start 8-bit auto-init playback";
            goto fail;
        }
    } else {
        // high-speed mode requires block size set to maximum (0xFFFF)
        unsigned int byte_count = dbl->half_buffer_size - 1;
        if (!sbr_dsp_write(SFX_CMD_SET_BLOCK_SIZE) ||
            !sbr_dsp_write((unsigned char)(byte_count & 0xFF)) ||
            !sbr_dsp_write((unsigned char)((byte_count >> 8) & 0xFF))) {
            LAST_ERROR = "Failed to set high-speed block size";
            goto fail;
        }

        // send high-speed auto-init command (no length parameters)
        if (!sbr_dsp_write(SFX_CMD_8BIT_AUTO_INIT_HIGH_SPEED)) {
            LAST_ERROR = "Failed to start high-speed auto-init playback";
            goto fail;
        }

        // configure Sound Blaster Pro mixer for stereo/mono mode
        if ((sbr_device.config.version == SBR_VERSION_PRO ||
            sbr_device.config.version == SBR_VERSION_PRO_2)) {
            if (sbr_device.channels == 2) {
                // stereo mode
                unsigned char mixer_value = sbr_mixer_read(0x0E);
                mixer_value = (mixer_value & ~0x02) | 0x22;
                sbr_mixer_write(0x0E, mixer_value);
            } else {
                // mono mode
                unsigned char mixer_value = sbr_mixer_read(0x0E);
                mixer_value = (mixer_value & ~0x02) | 0x20;
                sbr_mixer_write(0x0E, mixer_value);
            }
        }
    }

    // activate public device state after all foreground setup succeeded
    sbr_device.state = SBR_STATE_PLAYING;
    flags = _dbl_save_flags();
    disable();
    _dbl_unmask_irq_line();
    _dbl_restore_flags(flags);

    return 1;

fail:
    _dbl_silence_and_detach(dbl);
    dbl->auto_init_enabled = 0;
    sbr_device.state = SBR_STATE_IDLE;
    _dbl_stream_failed = 1;
    _dbl_reset_ring();

    return 0;
}

// stop double-buffer streaming operation
// streaming cleanup with proper interrupt handler restoration
void sfx_dbl_stream_stop(void) {
    sfx_dbl_t *dbl;
    wav_t *wav;

    if (!sbr_device.config.is_initialized ||
        sbr_device.config.version == SBR_VERSION_UNKNOWN) {
        return;
    }

    dbl = (sfx_dbl_t *)sbr_device.dbl;
    if (!dbl) {
        return;
    }

    _dbl_silence_and_detach(dbl);

    dbl->auto_init_enabled = 0;
    sbr_device.state = SBR_STATE_IDLE;
    sbr_device.irq_occurred = 0;

    wav = (wav_t *)dbl->source_wav;
    dbl->wav_position = 0;
    dbl->remaining_samples = wav ? wav->num_samples : 0;
    dbl->current_playing_half = 1;
    _dbl_reset_ring();
    if (wav) {
        unsigned char silence_value;

        silence_value = (wav->format.bits_per_sample == 8) ? 0x80 : 0x00;
        _fmemset(dbl->buffer_half_1, silence_value, dbl->half_buffer_size);
        _fmemset(dbl->buffer_half_2, silence_value, dbl->half_buffer_size);
    }
}

int sfx_dbl_stream_pause(void) {
    if (!sbr_device.config.is_initialized ||
        sbr_device.config.version == SBR_VERSION_UNKNOWN ||
        sbr_device.state != SBR_STATE_PLAYING) {
        return 0;
    }

   if (sbr_device.config.version < SBR_VERSION_16) {
        // 8-bit Sound Blaster cards don't reliably support pause
        // it is only reliable with SB16+ cards
        return 0;
    }

    if (!sfx_dbl_stream_is_active()) {
        return 0;
    }

    // send the width-correct pause command, preserves streaming state/position
    sfx_pause();
    sbr_device.state = SBR_STATE_PAUSED;
    return 1;
}

int sfx_dbl_stream_resume(void) {
    if (!sbr_device.config.is_initialized ||
        sbr_device.config.version == SBR_VERSION_UNKNOWN ||
        sbr_device.state != SBR_STATE_PAUSED) {
        return 0;
    }

    if (sbr_device.config.version < SBR_VERSION_16) {
        // 8-bit Sound Blaster cards don't reliably support resume
        // it is only reliable with SB16+ cards
        return 0;
    }

    if (!sfx_dbl_stream_is_active()) {
        return 0;
    }

    // send the width-correct continue command; resumes from exact pause point
    sfx_resume();
    sbr_device.state = SBR_STATE_PLAYING;
    return 1;
}

static unsigned char _dbl_take_events(void) {
    unsigned char events;
    unsigned char completions;
    unsigned int flags;

    flags = _dbl_save_flags();
    disable();
    events = _dbl_ring.events;
    completions = (unsigned char)(_dbl_ring.irq_sequence -
                                  _dbl_ring.service_sequence);
    if (completions > 1 && !(events & DBL_EVENT_DRAINED)) {
        events |= DBL_EVENT_UNDERRUN;
    }
    _dbl_ring.events = 0;
    _dbl_ring.service_sequence = _dbl_ring.irq_sequence;
    _dbl_restore_flags(flags);
    return events;
}

// Foreground pump: consume IRQ events first, then refill only slots that were
// atomically claimed EMPTY -> FILLING. The state is rechecked immediately
// before source access so an underrun IRQ can quiesce DMA without racing copy.
static void _dbl_service_foreground(sfx_dbl_t *dbl) {
    unsigned char events;
    unsigned char slot;

    events = _dbl_take_events();
    if (events & DBL_EVENT_UNDERRUN) {
        _dbl_stream_failed = 1;
        LAST_ERROR = "Double-buffer underrun: foreground service was too slow";
        sfx_dbl_stream_stop();
        return;
    }
    if (events & DBL_EVENT_DRAINED) {
        sfx_dbl_stream_stop();
        return;
    }
    if (!_dbl_ring.running) {
        return;
    }

    for (slot = 0; slot < 2; slot++) {
        unsigned int flags;
        int may_fill;
        sfx_stream_result_t result;

        if (!_dbl_claim_empty_slot(slot)) {
            continue;
        }

        flags = _dbl_save_flags();
        disable();
        may_fill = (_dbl_ring.running &&
                    _dbl_ring.slot_state[slot] == DBL_SLOT_FILLING);
        _dbl_restore_flags(flags);
        if (!may_fill) {
            _dbl_release_filling_slot(slot);
            break;
        }

        if (_dbl_ring.producer_eof) {
            _dbl_publish_silence(dbl, slot);
        } else {
            result = _dbl_produce_slot(dbl, slot);
            if (result != SFX_STREAM_STEP_OK) {
                _dbl_stream_failed = 1;
                if (result == SFX_STREAM_STEP_EOF) {
                    LAST_ERROR = "Unexpected EOF while refilling DMA ring";
                }
                sfx_dbl_stream_stop();
                return;
            }
        }

        // If this fill missed its deadline, the IRQ has already masked DMA.
        // Process that event before considering another slot.
        if (_dbl_ring.events) {
            _dbl_service_foreground(dbl);
            return;
        }
    }
}

int sfx_dbl_stream_is_active(void) {
    sfx_dbl_t *dbl;
    unsigned int flags;
    unsigned char active;
    unsigned char events;

    if (!sbr_device.config.is_initialized ||
        sbr_device.config.version == SBR_VERSION_UNKNOWN) {
        return 0;
    }

    dbl = (sfx_dbl_t *)sbr_device.dbl;
    if (!dbl) {
        return 0;
    }

    _dbl_service_foreground(dbl);

    // Pair the running snapshot with the event snapshot. If an IRQ arrives
    // after this critical section, active is still true and the caller pumps
    // again. If it arrived before, service consumes it before returning false.
    flags = _dbl_save_flags();
    disable();
    active = _dbl_ring.running;
    events = _dbl_ring.events;
    _dbl_restore_flags(flags);
    if (events) {
        _dbl_service_foreground(dbl);
        active = _dbl_ring.running;
    }

    dbl->streaming_active = active ? 1 : 0;
    return active ? 1 : 0;
}

void sfx_dbl_set_looping(int mode) {
    sfx_dbl_t *dbl;

    if (!sbr_device.config.is_initialized ||
        sbr_device.config.version == SBR_VERSION_UNKNOWN) {
        return;
    }

    dbl = (sfx_dbl_t *)sbr_device.dbl;
    if (!dbl) {
        return;
    }

    dbl->looping_enabled = mode;
}

void sfx_dbl_deinitialize(void) {
    sfx_dbl_t *dbl;

    if (!sbr_device.config.is_initialized ||
        sbr_device.config.version == SBR_VERSION_UNKNOWN) {
        return;
    }

    dbl = (sfx_dbl_t *)sbr_device.dbl;
    if (!dbl) {
        return;
    }

    // always quiesce and detach the handler before freeing, even after natural
    // completion has already cleared streaming_active
    sfx_dbl_stream_stop();

    // the two logical halves always share one contiguous allocation
    if (dbl->buffer_half_1) {
        farfree(dbl->buffer_half_1);
        dbl->buffer_half_1 = NULL;
        dbl->buffer_half_2 = NULL;
    }

    // free double-buffer structure
    free(dbl);
    sbr_device.dbl = NULL;
    _dbl_reset_ring();

    // ensure the device is completely reset to clean state to prevent contamination
    sbr_device.irq_occurred = 0;
    sbr_device.state = SBR_STATE_IDLE;
    sbr_device.dbl_old_irq_handler = NULL;

    // clear any remaining audio parameters to prevent interference with next method
    sbr_device.bits_per_sample = 0;
    sbr_device.channels = 0;
    sbr_device.sample_rate = 0;
    sbr_device.remaining_samples = 0;
    sbr_device.current_sample = 0;

    // clear any streaming state that might have been set
    sbr_device.stream_state.is_active = 0;
    sbr_device.stream_state.wav = NULL;
    sbr_device.stream_state.buffer_size = 0;
    sbr_device.stream_state.current_sample = 0;
    sbr_device.stream_state.last_chunk_size = 0;
    sbr_device.stream_state.chunk_size = 0;
    sbr_device.stream_state.auto_init_mode = 0;
}

int sfx_dbl_stream_all(wav_t *wav, sfx_buffer_size_t buffer_size) {
    int failed;

    if (!sbr_device.config.is_initialized ||
        sbr_device.config.version == SBR_VERSION_UNKNOWN ||
        !wav) {
        LAST_ERROR = "Invalid parameters to double buffer stream all";
        return 0;
    }

    // initialize double-buffer streaming with customizable buffer size
    if (!sfx_dbl_initialize(wav, buffer_size)) {
        return 0;
    }

    // start streaming
    if (!sfx_dbl_stream_start()) {
        sfx_dbl_deinitialize();
        return 0;
    }   

    // Pump foreground production often enough to refill the free half before
    // auto-init DMA reaches it. DOS/heap/mixer work never runs in the IRQ.
    while (sfx_dbl_stream_is_active()) {
        delay(1);

        if (kbhit() && getch() == 27) {
            break;
        }
    }

    failed = _dbl_stream_failed;
    sfx_dbl_deinitialize();

    return failed ? 0 : 1;
}

// HALF-BOUNDARY IRQ DECISION
//
// Auto-init DMA has already crossed from the completed physical half into the
// next half by the time this handler runs.
//
//     completed PLAYING -> EMPTY; irq_sequence++
//                    |
//                    +-- LAST set --------> mask DMA
//                    |                       set DRAINED
//                    |                       clear running
//                    |
//                    +-- next READY ------> next becomes PLAYING
//                    |
//                    +-- next not READY --> mask DMA
//                                            set UNDERRUN
//                                            clear running
//
// DRAINED is normal end-of-stream. UNDERRUN means foreground missed its
// one-half-buffer refill deadline. The DBL handler's own stop-path work is
// limited to byte-sized state changes and port I/O. Foreground service later
// resets the DSP, restores the previous interrupt vector, and reports any
// error. deinitialize() owns the final memory release.
void interrupt sfx_dbl_irq_handler(void) {
    sbr_device_t *device;
    sfx_dbl_t *dbl;
    unsigned char completed_slot;
    unsigned char next_slot;
    unsigned char completed_last;
    unsigned char status;
    unsigned char expected;
    unsigned char foreign;
    int ours;

    device = &sbr_device;
    status = 0;
    expected = 0;
    foreign = 0;
    ours = 0;
    if (_dbl_ring.startup_draining) {
        _dbl_ring.startup_drain_seen++;
        if (device->config.is_initialized &&
            device->config.version != SBR_VERSION_UNKNOWN) {
            expected = _dbl_expected_irq_source();
            status = _dbl_irq_status();
            if (device->config.version < SBR_VERSION_16) {
                sfx_acknowledge_dsp_interrupt();
            } else {
                ours = (status & expected) != 0;
                foreign = status & (unsigned char)(0x07U & ~expected);
                if (ours) {
                    sfx_acknowledge_dsp_interrupt();
                }
                if ((!ours || foreign) && device->dbl_old_irq_handler) {
                    device->dbl_old_irq_handler();
                }
                if (status == 0) {
                    sfx_acknowledge_dsp_interrupt();
                }
            }
        }
        if (_dbl_irq_in_service()) {
            if (device->config.is_initialized && device->config.irq >= 8) {
                outp(0xA0, 0x20);
            }
            outp(0x20, 0x20);
        }
        return;
    }
    if (!device->config.is_initialized || !device->dbl) {
        if (device->config.is_initialized && device->config.irq >= 8) {
            outp(0xA0, 0x20);
        }
        outp(0x20, 0x20);
        return;
    }

    dbl = (sfx_dbl_t *)device->dbl;
    expected = _dbl_expected_irq_source();
    status = _dbl_irq_status();
    if (device->config.version < SBR_VERSION_16) {
        ours = 1;
    } else {
        ours = (status & expected) != 0;
        foreign = status & (unsigned char)(0x07U & ~expected);
    }
    if (!ours) {
        if (device->dbl_old_irq_handler) {
            device->dbl_old_irq_handler();
            return;
        }
        if (device->config.irq >= 8) {
            outp(0xA0, 0x20);
        }
        outp(0x20, 0x20);
        return;
    }

    // acknowledge only this stream's DMA width
    sfx_acknowledge_dsp_interrupt();
    if (_dbl_ring.running) {
        completed_slot = _dbl_ring.playing_slot;
        next_slot = completed_slot ^ 1U;
        completed_last = _dbl_ring.slot_last[completed_slot];

        // DMA completed this half. Publish it EMPTY before advancing the
        // consumer, and sequence the event for the foreground pump.
        _dbl_ring.slot_last[completed_slot] = 0;
        _dbl_ring.slot_state[completed_slot] = DBL_SLOT_EMPTY;
        _dbl_ring.irq_sequence++;

        if (completed_last) {
            // Auto-init has entered the following, pre-silenced half. Mask it.
            // Foreground performs all DSP exit/reset work later.
            _dbl_mask_dma();
            _dbl_ring.events |= DBL_EVENT_DRAINED;
            _dbl_ring.running = 0;
        } else if (_dbl_ring.slot_state[next_slot] == DBL_SLOT_READY) {
            _dbl_ring.playing_slot = next_slot;
            _dbl_ring.slot_state[next_slot] = DBL_SLOT_PLAYING;
            dbl->current_playing_half = next_slot + 1;
        } else {
            // foreground missed its one-half deadline
            _dbl_mask_dma();
            _dbl_ring.events |= DBL_EVENT_UNDERRUN;
            _dbl_ring.running = 0;
        }
    }

    if (foreign && device->dbl_old_irq_handler) {
        device->dbl_old_irq_handler();
        return;
    }
    if (device->config.irq >= 8) {
        outp(0xA0, 0x20);
    }
    outp(0x20, 0x20);
}
