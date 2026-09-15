#include <dos.h>
#include <stdlib.h>
#include <alloc.h>
#include <mem.h>

#define SFX_SGL_RING_SLOTS 2
#define SFX_SGL_INVALID_SLOT 0xFF

#define SFX_SGL_SLOT_EMPTY   0
#define SFX_SGL_SLOT_FILLING 1
#define SFX_SGL_SLOT_READY   2
#define SFX_SGL_SLOT_PLAYING 3

#include "cmn.h"
#include "sbr.h"
#include "sfx_sgl.h"

// SLOT OWNERSHIP AND NORMAL CYCLE
//
// The SGL "ring" is a software order over two separate DMA-safe allocations.
// Foreground code owns every buffer write and every hardware start:
//
//     EMPTY --claim----> FILLING --publish----> READY
//     READY --foreground claims/start sequence--> PLAYING
//     PLAYING --owned completion IRQ------------> EMPTY
//
// Buffer bytes, byte_count and end_sample are complete before READY is
// published. PLAYING is a logical ownership reservation made before DMA/DSP
// programming completes, it is not proof that samples have begun. After READY
// publication, foreground does not change payload bytes, byte_count or
// end_sample until the slot is retired. Ownership state can still change.
// The IRQ never fills a slot and never starts the next transfer.
//
// Typical cycle:
//
//     after start     slot 0 = PLAYING   slot 1 = READY
//     IRQ 1           slot 0 = EMPTY     slot 1 = READY     DMA stopped
//     foreground      slot 0 = FILLING   slot 1 = PLAYING
//     publish         slot 0 = READY     slot 1 = PLAYING
//
// Single-cycle DMA stops at every completion. A late foreground call is memory
// safe, but output remains stopped until the call starts a READY slot, creating
// an audible gap. volatile makes IRQ-published bytes observable, CLI/restore
// critical sections make related state claims and snapshots indivisible.
// Source cursors, sample bytes, allocation and errors stay foreground owned.

typedef struct {
    unsigned char far *buffers[SFX_SGL_RING_SLOTS]; // separate owned allocations
    unsigned long physical_addr[SFX_SGL_RING_SLOTS]; // ISA physical bases
    unsigned long byte_count[SFX_SGL_RING_SLOTS]; // exact valid transfer bytes
    unsigned long end_sample[SFX_SGL_RING_SLOTS]; // producer cursor after slot
    volatile unsigned char state[SFX_SGL_RING_SLOTS]; // ownership publication
    volatile unsigned char playing_slot; // PLAYING slot claimed for hardware
    volatile unsigned char hardware_active; // completion publication is armed
    volatile unsigned char irq_sequence; // incremented on owned completion
    unsigned char serviced_sequence; // last completion consumed by foreground
    volatile unsigned char completed_slot; // most recently retired slot
    volatile unsigned char accept_irq; // playback is armed to retire a slot
    volatile unsigned char startup_draining; // non-retiring startup IRQ window
    volatile unsigned char startup_drain_seen; // startup service progress counter
    volatile unsigned char paused; // suppress foreground restart/refill
    unsigned char handler_installed; // vector/PIC state requires restoration
    unsigned char next_fill_slot; // round-robin foreground claim preference
    unsigned char next_play_slot; // round-robin READY selection preference
    unsigned char hard_error; // sticky foreground failure until reset
} sfx_sgl_ring_t;

static sfx_sgl_ring_t _sfx_sgl_ring;

static unsigned int _sfx_sgl_disable_interrupts(void) {
    unsigned int flags;

    asm {
        pushf
        pop ax
        mov flags, ax
    }
    disable();
    return flags;
}

static void _sfx_sgl_restore_interrupts(unsigned int flags) {
    if (flags & 0x0200U) {
        enable();
    }
}

static void _sfx_sgl_reset_ring_state(void) {
    int i;

    for (i = 0; i < SFX_SGL_RING_SLOTS; i++) {
        _sfx_sgl_ring.byte_count[i] = 0;
        _sfx_sgl_ring.end_sample[i] = 0;
        _sfx_sgl_ring.state[i] = SFX_SGL_SLOT_EMPTY;
    }
    _sfx_sgl_ring.playing_slot = SFX_SGL_INVALID_SLOT;
    _sfx_sgl_ring.hardware_active = 0;
    _sfx_sgl_ring.irq_sequence = 0;
    _sfx_sgl_ring.serviced_sequence = 0;
    _sfx_sgl_ring.completed_slot = SFX_SGL_INVALID_SLOT;
    _sfx_sgl_ring.accept_irq = 0;
    _sfx_sgl_ring.startup_draining = 0;
    _sfx_sgl_ring.startup_drain_seen = 0;
    _sfx_sgl_ring.paused = 0;
    _sfx_sgl_ring.handler_installed = 0;
    _sfx_sgl_ring.next_fill_slot = 0;
    _sfx_sgl_ring.next_play_slot = 0;
    _sfx_sgl_ring.hard_error = 0;
}

static void _sfx_sgl_release_ring_buffers(void) {
    int i;

    for (i = 0; i < SFX_SGL_RING_SLOTS; i++) {
        if (_sfx_sgl_ring.buffers[i]) {
            farfree(_sfx_sgl_ring.buffers[i]);
            _sfx_sgl_ring.buffers[i] = NULL;
        }
        _sfx_sgl_ring.physical_addr[i] = 0;
    }
    _sfx_sgl_reset_ring_state();
}

static unsigned char far *_sfx_sgl_allocate_dma_buffer(
    unsigned int buffer_size, unsigned long *physical_addr) {
    unsigned char far *buffer;
    unsigned long addr, end_addr;
    int attempts = 0;
    const int max_attempts = 10;

    buffer = (unsigned char far *)farmalloc(buffer_size);
    while (buffer && attempts < max_attempts) {
        addr = ((unsigned long)FP_SEG(buffer) << 4) + FP_OFF(buffer);
        end_addr = addr + buffer_size - 1;
        if ((addr >> 16) == (end_addr >> 16) &&
            (sbr_device.bits_per_sample < 16 ||
             (((addr & 1UL) == 0) &&
              (addr >> 17) == (end_addr >> 17)))) {
            *physical_addr = addr;
            return buffer;
        }

        farfree(buffer);
        buffer = (unsigned char far *)farmalloc(buffer_size);
        attempts++;
    }

    if (buffer) {
        farfree(buffer);
    }
    return NULL;
}

static void _sfx_sgl_mask_active_dma(void) {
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

static void _sfx_sgl_mask_irq_line(void) {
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

static void _sfx_sgl_unmask_irq_line(void) {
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

static unsigned char _sfx_sgl_expected_irq_source(void) {
    return (sbr_device.bits_per_sample == 16) ? 0x02 : 0x01;
}

static unsigned char _sfx_sgl_irq_status(void) {
    unsigned int base;

    if (sbr_device.config.version < SBR_VERSION_16) {
        return _sfx_sgl_expected_irq_source();
    }
    base = sbr_device.config.base_port;
    outp(base + SBR_MIXER_ADDR, 0x82);
    return inp(base + SBR_MIXER_DATA);
}

static int _sfx_sgl_irq_pending(void) {
    unsigned char irq;

    irq = sbr_device.config.irq;
    if (irq < 8) {
        outp(0x20, 0x0A); // select primary PIC IRR
        return (inp(0x20) & (1U << irq)) != 0;
    }
    outp(0xA0, 0x0A); // select secondary PIC IRR
    return (inp(0xA0) & (1U << (irq - 8))) != 0;
}

static int _sfx_sgl_irq_in_service(void) {
    unsigned char irq;

    irq = sbr_device.config.irq;
    if (irq < 8) {
        outp(0x20, 0x0B); // select primary PIC ISR
        return (inp(0x20) & (1U << irq)) != 0;
    }
    outp(0xA0, 0x0B); // select secondary PIC ISR
    return (inp(0xA0) & (1U << (irq - 8))) != 0;
}

static int _sfx_sgl_drain_pending_irq(void) {
    unsigned char seen;
    int attempts;

    attempts = 0;
    while (_sfx_sgl_irq_pending() && attempts < 4) {
        seen = _sfx_sgl_ring.startup_drain_seen;
        _sfx_sgl_ring.startup_draining = 1;
        _sfx_sgl_unmask_irq_line();
        asm {
            sti
            nop
            cli
        }
        _sfx_sgl_mask_irq_line();
        _sfx_sgl_ring.startup_draining = 0;
        // A valid chained handler owns the EOI. Do not leave the PIC wedged if
        // a legacy handler returned without issuing it.
        if (_sfx_sgl_irq_in_service()) {
            if (sbr_device.config.irq >= 8) {
                outp(0xA0, 0x20);
            }
            outp(0x20, 0x20);
        }
        if (_sfx_sgl_ring.startup_drain_seen == seen) {
            break;
        }
        attempts++;
    }
    _sfx_sgl_ring.startup_draining = 0;
    if (_sfx_sgl_irq_pending() || _sfx_sgl_irq_in_service()) {
        LAST_ERROR = "Unable to drain pending Sound Blaster IRQ before start";
        return 0;
    }
    return 1;
}

static int _sfx_sgl_configure_output(wav_t *wav) {
    unsigned char rate_high;
    unsigned char rate_low;
    unsigned char time_constant;
    unsigned char mixer_value;
    unsigned long divisor;

    if (sbr_device.config.version >= SBR_VERSION_16) {
        rate_high = (unsigned char)((wav->format.sample_rate >> 8) & 0xFF);
        rate_low = (unsigned char)(wav->format.sample_rate & 0xFF);
        if (!sbr_dsp_write(SFX_CMD_SET_OUTPUT_RATE) ||
            !sbr_dsp_write(rate_high) || !sbr_dsp_write(rate_low)) {
            LAST_ERROR = "Failed to set output sample rate";
            return 0;
        }
    } else {
        divisor = sfx_sbpro_time_compensation(sbr_device.config.version,
                                               wav->format.sample_rate,
                                               wav->format.channels);
        if (divisor == 0) {
            LAST_ERROR = "Invalid sample-rate timing divisor";
            return 0;
        }
        time_constant = (unsigned char)(256 - (1000000L / divisor));
        if (!sbr_dsp_write(SFX_CMD_SET_TIME_CONSTANT) ||
            !sbr_dsp_write(time_constant)) {
            LAST_ERROR = "Failed to set time constant";
            return 0;
        }
        if (!sbr_dsp_write(SFX_CMD_ENABLE_SPEAKER)) {
            LAST_ERROR = "Failed to enable Sound Blaster speaker";
            return 0;
        }
    }

    if (sbr_device.config.version == SBR_VERSION_PRO ||
        sbr_device.config.version == SBR_VERSION_PRO_2) {
        mixer_value = sbr_mixer_read(SBR_MIX_OUTPUT_SWITCH);
        if (wav->format.channels == 2) {
            mixer_value = (mixer_value & ~0x02) | 0x22;
        } else {
            mixer_value = (mixer_value & ~0x02) | 0x20;
        }
        sbr_mixer_write(SBR_MIX_OUTPUT_SWITCH, mixer_value);
    }
    return 1;
}

int sfx_sgl_initialize(wav_t *wav, sfx_buffer_size_t buffer_size) {
    sfx_sgl_t *sgl;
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

    if (wav->format.block_align == 0) {
        LAST_ERROR = "Invalid WAV block alignment";
        return 0;
    }

    // validate if the wav file is playable on the detected sound card
    if (!sfx_validate_capabilities(wav->format.sample_rate, wav->format.channels, wav->format.bits_per_sample)) {
        return 0;
    }

    // release any previous SGL instance before replacing the singleton
    if (sbr_device.sgl) {
        sfx_sgl_deinitialize();
    }

    // reset DSP to ensure clean state, removing any contamination from previous methods
    sbr_reset_dsp();

    // a second reset is retained as a conservative clean-state sequence
    sbr_reset_dsp();

    // configure audio format early, before any operations that depend on these values  
    sbr_device.bits_per_sample = wav->format.bits_per_sample;
    sbr_device.channels = wav->format.channels;
    sbr_device.sample_rate = wav->format.sample_rate;
   
    // PER-SLOT CAPACITY AND TRANSFER LENGTH
    //
    // buffer_size is the capacity of EACH independent DMA allocation, not the
    // sum of both slots:
    //
    //     slot 0 allocation                 slot 1 allocation
    //     +----------------------------+    +----------------------------+
    //     | valid byte_count | unused  |    | valid byte_count | unused  |
    //     +----------------------------+    +----------------------------+
    //     |<------ buffer_size ------->|    |<------ buffer_size ------->|
    //
    // When adaptation is required, sfx_calculate_buffer_size() chooses a
    // per-slot capacity near half the source size, clamps it to supported enum
    // values and uses a 2 KB minimum. The selected capacity controls allocation
    // cost and the upper bound on chunk_size. Correctness does not depend on a
    // source spanning several chunks, a source that fits in one transfer is
    // valid.
    file_size_bytes = (unsigned long)wav->num_samples * wav->format.block_align;
    adapted_buffer_size = sfx_calculate_buffer_size(buffer_size, file_size_bytes);

    // allocate the public SGL state, the two-slot ring remains private
    sgl = (sfx_sgl_t *)malloc(sizeof(sfx_sgl_t));
    if (!sgl) {
        LAST_ERROR = "Failed to allocate single-buffer streaming structure";
        return 0;
    }

    // initialize the public SGL state before attaching private slot storage
    sgl->source_wav = wav;
    sgl->wav_position = 0;
    sgl->remaining_samples = wav->num_samples;
    sgl->streaming_active = 0;
    sgl->buffer = NULL;
    sgl->physical_addr = 0;
    sgl->buffer_size = adapted_buffer_size;
    sgl->page = 0;
    sgl->offset = 0;
    sgl->last_chunk_size = 0;
    sgl->looping_enabled = 0;

    // attach to the global device
    sbr_device.sgl = sgl;

    // Preserve the legacy per-device nominal chunk policy. SB Pro stereo uses
    // fixed 2/3/4 KiB targets by rate. Other formats target approximately 0.1
    // or 0.25 seconds before capacity and frame-alignment clamps.
    if ((sbr_device.config.version == SBR_VERSION_PRO ||
        sbr_device.config.version == SBR_VERSION_PRO_2) && 
        wav->format.channels == 2) {

        // SB Pro stereo nominal byte target
        if (wav->format.sample_rate >= 22050) {
            sgl->chunk_size = 2048; // 2 KB nominal chunk for 22 kHz stereo
        } else if (wav->format.sample_rate >= 16000) {
            sgl->chunk_size = 3072; // 3 KB nominal chunk
        } else {
            sgl->chunk_size = 4096; // 4 KB nominal chunk
        }

        // keep every transfer on complete interleaved sample-frame boundaries
        sgl->chunk_size = (sgl->chunk_size / wav->format.block_align) * wav->format.block_align;

        // preserve at least 256 complete frames before the capacity clamp
        if (sgl->chunk_size < wav->format.block_align * 256) {
            sgl->chunk_size = wav->format.block_align * 256;
        }
    } else {
        // general target: about 0.1 seconds above 100 KB/s, otherwise 0.25
        unsigned int target_chunks_per_second = (wav->format.byte_rate > 100000L) ? 10 : 4;
        sgl->chunk_size = (wav->format.sample_rate / target_chunks_per_second) * wav->format.block_align;

        // limit the nominal target to one slot
        if (sgl->chunk_size > adapted_buffer_size) {
            sgl->chunk_size = adapted_buffer_size;
        }

        // preserve the legacy 512-byte nominal floor before the final clamp
        if (sgl->chunk_size < 512) {
            sgl->chunk_size = 512;
        }
    }

    // final capacity and complete-frame clamps apply to every device policy
    if (sgl->chunk_size > (unsigned long)sgl->buffer_size) {
        sgl->chunk_size = (unsigned long)sgl->buffer_size;
    }
    sgl->chunk_size -= sgl->chunk_size % wav->format.block_align;
    if (sgl->chunk_size == 0) {
        LAST_ERROR = "Single-buffer DMA buffer is smaller than one sample frame";
        goto fail;
    }

    // allocate both DMA-safe ring slots before playback begins
    memset(&_sfx_sgl_ring, 0, sizeof(_sfx_sgl_ring));
    _sfx_sgl_reset_ring_state();
    _sfx_sgl_ring.buffers[0] = _sfx_sgl_allocate_dma_buffer(
        (unsigned int)adapted_buffer_size,
        &_sfx_sgl_ring.physical_addr[0]);
    _sfx_sgl_ring.buffers[1] = _sfx_sgl_allocate_dma_buffer(
        (unsigned int)adapted_buffer_size,
        &_sfx_sgl_ring.physical_addr[1]);
    if (!_sfx_sgl_ring.buffers[0] || !_sfx_sgl_ring.buffers[1]) {
        LAST_ERROR = "Failed to allocate two DMA-safe single-buffer ring slots";
        goto fail;
    }

    // retain the original public fields as aliases for ring slot zero
    sgl->buffer = _sfx_sgl_ring.buffers[0];
    sgl->physical_addr = _sfx_sgl_ring.physical_addr[0];

    // calculate DMA page and offset for controller configuration
    if (sbr_device.bits_per_sample == 16 && sbr_device.config.version >= SBR_VERSION_16) {
        // 16-bit DMA addressing: word offset (physical >> 1) with the
        // standard page byte (controller ignores page bit 0)
        sgl->page = (unsigned char)((sgl->physical_addr >> 16) & 0xFF);
        sgl->offset = (unsigned int)((sgl->physical_addr >> 1) & 0xFFFF);
    } else {
        // 8-bit DMA addressing  
        sgl->page = (unsigned char)((sgl->physical_addr >> 16) & 0xFF);
        sgl->offset = (unsigned int)(sgl->physical_addr & 0xFFFF);
    }

    return 1;

fail:
    sgl->buffer = NULL;
    _sfx_sgl_release_ring_buffers();
    free(sgl);
    sbr_device.sgl = NULL;
    return 0;
}

static int _sfx_sgl_claim_empty_slot(void) {
    unsigned int flags;
    unsigned char slot;
    int attempt;

    flags = _sfx_sgl_disable_interrupts();
    for (attempt = 0; attempt < SFX_SGL_RING_SLOTS; attempt++) {
        slot = (unsigned char)((_sfx_sgl_ring.next_fill_slot + attempt) &
                               (SFX_SGL_RING_SLOTS - 1));
        if (_sfx_sgl_ring.state[slot] == SFX_SGL_SLOT_EMPTY) {
            _sfx_sgl_ring.state[slot] = SFX_SGL_SLOT_FILLING;
            _sfx_sgl_ring.next_fill_slot =
                (unsigned char)((slot + 1) & (SFX_SGL_RING_SLOTS - 1));
            _sfx_sgl_restore_interrupts(flags);
            return slot;
        }
    }
    _sfx_sgl_restore_interrupts(flags);
    return -1;
}

static int _sfx_sgl_has_ready_slot(void) {
    return _sfx_sgl_ring.state[0] == SFX_SGL_SLOT_READY ||
           _sfx_sgl_ring.state[1] == SFX_SGL_SLOT_READY;
}

static sfx_stream_result_t _sfx_sgl_prepare_slot(sfx_sgl_t *sgl,
                                                 unsigned char slot) {
    wav_t *wav;
    unsigned char far *target;
    unsigned long transfer_size;
    unsigned long target_samples;
    unsigned long samples_filled;
    unsigned long available_samples;
    unsigned long samples_to_load;
    unsigned long actual_samples;
    unsigned long copy_bytes;
    unsigned int flags;

    if (!sgl || !sgl->source_wav || slot >= SFX_SGL_RING_SLOTS ||
        !_sfx_sgl_ring.buffers[slot]) {
        LAST_ERROR = "Invalid SGL ring slot";
        return SFX_STREAM_STEP_ERROR;
    }

    wav = (wav_t*)sgl->source_wav;
    target = _sfx_sgl_ring.buffers[slot];
    if (wav->format.block_align == 0 || wav->num_samples == 0) {
        flags = _sfx_sgl_disable_interrupts();
        _sfx_sgl_ring.state[slot] = SFX_SGL_SLOT_EMPTY;
        _sfx_sgl_restore_interrupts(flags);
        return SFX_STREAM_STEP_EOF;
    }

    transfer_size = sgl->chunk_size;

    // Apply the second stage of the legacy transfer-size policy. This further
    // reduces the nominal byte count for SB Pro stereo and very high-rate
    // pre-SB16 output. The policy changes transfer/restart granularity, sample
    // timing itself still comes from the DSP time constant.
    if ((sbr_device.config.version == SBR_VERSION_PRO ||
        sbr_device.config.version == SBR_VERSION_PRO_2) && 
        wav->format.channels == 2) {
        if (wav->format.sample_rate >= 20000) {
            // high-rate SB Pro stereo uses half the nominal byte count
            transfer_size = transfer_size / 2;
        } else if (wav->format.sample_rate >= 14000) {
            // mid-rate SB Pro stereo uses two thirds of the nominal byte count
            transfer_size = (transfer_size * 2) / 3;
        }
        // lower rates keep the nominal byte count
    }
    else if (sbr_device.config.version < SBR_VERSION_16 &&
                wav->format.sample_rate >= 40000) {
        // pre-SB16 high-rate transfer reduction
        transfer_size = transfer_size / 2;
    }

    // Device-specific reductions must remain within the DMA allocation
    // and still describe at least one complete sample frame. This also
    // prevents the DSP/DMA count-minus-one calculations below from
    // underflowing on very short final chunks.
    if (transfer_size > (unsigned long)sgl->buffer_size) {
        transfer_size = (unsigned long)sgl->buffer_size;
    }
    transfer_size -= transfer_size % wav->format.block_align;
    if (transfer_size == 0) {
        transfer_size = wav->format.block_align;
    }
    target_samples = transfer_size / wav->format.block_align;
    samples_filled = 0;

    while (samples_filled < target_samples) {
        if (sgl->wav_position >= wav->num_samples) {
            if (sgl->looping_enabled) {
                sgl->wav_position = 0;
                sgl->remaining_samples = wav->num_samples;
            } else {
                break;
            }
        }

        available_samples = wav->num_samples - sgl->wav_position;
        samples_to_load = target_samples - samples_filled;
        if (samples_to_load > available_samples) {
            samples_to_load = available_samples;
        }
        if (samples_to_load == 0) {
            break;
        }

        if (!wav_get_samples(wav, sgl->wav_position, samples_to_load) ||
            !wav->loaded_samples) {
            LAST_ERROR = "Failed to load WAV chunk";
            _sfx_sgl_ring.hard_error = 1;
            flags = _sfx_sgl_disable_interrupts();
            _sfx_sgl_ring.state[slot] = SFX_SGL_SLOT_EMPTY;
            _sfx_sgl_restore_interrupts(flags);
            return SFX_STREAM_STEP_ERROR;
        }

        actual_samples = wav->num_loaded_samples;
        if (actual_samples > samples_to_load) {
            actual_samples = samples_to_load;
        }
        if (actual_samples == 0) {
            LAST_ERROR = "WAV refill returned no samples";
            _sfx_sgl_ring.hard_error = 1;
            flags = _sfx_sgl_disable_interrupts();
            _sfx_sgl_ring.state[slot] = SFX_SGL_SLOT_EMPTY;
            _sfx_sgl_restore_interrupts(flags);
            return SFX_STREAM_STEP_ERROR;
        }

        copy_bytes = actual_samples * wav->format.block_align;
        _fmemcpy(target + (unsigned int)(samples_filled *
                                        wav->format.block_align),
                 wav->loaded_samples, copy_bytes);
        samples_filled += actual_samples;
        sgl->wav_position += actual_samples;
        sgl->remaining_samples = wav->num_samples - sgl->wav_position;
    }

    if (samples_filled == 0) {
        flags = _sfx_sgl_disable_interrupts();
        _sfx_sgl_ring.state[slot] = SFX_SGL_SLOT_EMPTY;
        _sfx_sgl_restore_interrupts(flags);
        return SFX_STREAM_STEP_EOF;
    }

    _sfx_sgl_ring.byte_count[slot] =
        samples_filled * wav->format.block_align;
    _sfx_sgl_ring.end_sample[slot] = sgl->wav_position;

    // publish READY last, after all buffer bytes and metadata are complete
    flags = _sfx_sgl_disable_interrupts();
    _sfx_sgl_ring.state[slot] = SFX_SGL_SLOT_READY;
    _sfx_sgl_restore_interrupts(flags);
    return SFX_STREAM_STEP_OK;
}

static int _sfx_sgl_start_ready_slot(sfx_sgl_t *sgl) {
    unsigned long transfer_size;
    unsigned char slot;
    unsigned char candidate;
    unsigned char mode_byte;
    unsigned int word_count, byte_count;
    unsigned int flags;
    int attempt;

    if (!sgl || _sfx_sgl_ring.hardware_active || _sfx_sgl_ring.paused) {
        return 0;
    }

    slot = SFX_SGL_INVALID_SLOT;
    flags = _sfx_sgl_disable_interrupts();
    for (attempt = 0; attempt < SFX_SGL_RING_SLOTS; attempt++) {
        candidate =
            (unsigned char)((_sfx_sgl_ring.next_play_slot + attempt) &
                            (SFX_SGL_RING_SLOTS - 1));
        if (_sfx_sgl_ring.state[candidate] == SFX_SGL_SLOT_READY) {
            slot = candidate;
            _sfx_sgl_ring.state[slot] = SFX_SGL_SLOT_PLAYING;
            _sfx_sgl_ring.playing_slot = slot;
            _sfx_sgl_ring.next_play_slot =
                (unsigned char)((slot + 1) & (SFX_SGL_RING_SLOTS - 1));
            break;
        }
    }
    _sfx_sgl_restore_interrupts(flags);

    if (slot == SFX_SGL_INVALID_SLOT) {
        return 0;
    }

    transfer_size = _sfx_sgl_ring.byte_count[slot];
    sgl->last_chunk_size = transfer_size;
    sbr_device.stream_state.current_sample =
        _sfx_sgl_ring.end_sample[slot];
    sbr_device.stream_state.is_active = 1;

    if (!sfx_setup_dma(_sfx_sgl_ring.physical_addr[slot],
                       transfer_size, 0)) {
        LAST_ERROR = "Failed to setup DMA for single-buffer streaming";
        goto fail;
    }

    // Arm completion only after DMA programming is complete. It is published
    // before the DSP start command so even a one-frame final transfer cannot
    // finish before the IRQ sees the active slot.
    flags = _sfx_sgl_disable_interrupts();
    _sfx_sgl_ring.hardware_active = 1;
    _sfx_sgl_restore_interrupts(flags);

    // All DSP programming remains in foreground context.
    if (sbr_device.bits_per_sample == 16 && sbr_device.config.version >= SBR_VERSION_16) {
        mode_byte = (sbr_device.channels == 2) ? SFX_MODE_16BIT_STEREO : SFX_MODE_16BIT_MONO;
        // for 16-bit DSP commands, length is in 16-bit words (2 bytes each)
        word_count = (transfer_size / 2) - 1;
        if (!sbr_dsp_write(SFX_CMD_16BIT_SINGLE_CYCLE) ||
            !sbr_dsp_write(mode_byte) ||
            !sbr_dsp_write((unsigned char)(word_count & 0xFF)) ||
            !sbr_dsp_write((unsigned char)((word_count >> 8) & 0xFF))) {
            LAST_ERROR = "Failed to start 16-bit DSP single-cycle playback";
            goto fail;
        }
    } else if (sbr_device.config.version >= SBR_VERSION_16) {
        // Sound Blaster 16 8-bit mode - use SB16 native single-cycle command (0xC0).
        // This pairs with the SB16 DAC output-rate command (0x41).
        // The 0xC0 command expects mode byte + count, like other SB16 commands.
        mode_byte = (sbr_device.channels == 2) ? SFX_MODE_8BIT_STEREO : SFX_MODE_8BIT_MONO;
        byte_count = transfer_size - 1;
        if (!sbr_dsp_write(SFX_CMD_8BIT_SINGLE_CYCLE_SB16) ||
            !sbr_dsp_write(mode_byte) ||
            !sbr_dsp_write((unsigned char)(byte_count & 0xFF)) ||
            !sbr_dsp_write((unsigned char)((byte_count >> 8) & 0xFF))) {
            LAST_ERROR = "Failed to start 8-bit DSP single-cycle playback";
            goto fail;
        }
    } else {
        // Sound Blaster 1.x/2.x/Pro (8-bit only)
        byte_count = transfer_size - 1;
        if (!sbr_dsp_write(SFX_CMD_8BIT_SINGLE_CYCLE_SB8) ||
            !sbr_dsp_write((unsigned char)(byte_count & 0xFF)) ||
            !sbr_dsp_write((unsigned char)((byte_count >> 8) & 0xFF))) {
            LAST_ERROR = "Failed to start 8-bit DSP single-cycle playback";
            goto fail;
        }
    }

    return 1;

fail:
    _sfx_sgl_ring.hard_error = 1;
    flags = _sfx_sgl_disable_interrupts();
    _sfx_sgl_ring.hardware_active = 0;
    _sfx_sgl_ring.playing_slot = SFX_SGL_INVALID_SLOT;
    _sfx_sgl_ring.state[slot] = SFX_SGL_SLOT_EMPTY;
    _sfx_sgl_restore_interrupts(flags);
    sfx_reset();
    sbr_reset_dsp();
    return 0;
}

static void _sfx_sgl_silence_and_detach(void) {
    unsigned int flags;
    int device_ready;

    device_ready = sbr_device.config.is_initialized &&
                   sbr_device.config.version != SBR_VERSION_UNKNOWN;
    flags = _sfx_sgl_disable_interrupts();
    _sfx_sgl_ring.accept_irq = 0;
    _sfx_sgl_ring.paused = 0;
    _sfx_sgl_ring.hardware_active = 0;
    _sfx_sgl_ring.playing_slot = SFX_SGL_INVALID_SLOT;
    if (device_ready) {
        _sfx_sgl_mask_active_dma();
        if (_sfx_sgl_ring.handler_installed) {
            _sfx_sgl_mask_irq_line();
        }
    }
    _sfx_sgl_restore_interrupts(flags);

    // keep our vector installed and the PIC line masked until all foreground
    // DSP/DMA shutdown work is complete
    if (device_ready) {
        sfx_reset();
        sbr_reset_dsp();
    }

    flags = _sfx_sgl_disable_interrupts();
    if (_sfx_sgl_ring.handler_installed) {
        if (device_ready) {
            _sfx_sgl_drain_pending_irq();
            sfx_acknowledge_dsp_interrupt();
        }
        sfx_remove_irq_handler(sbr_device.config.irq,
                               (void**)&sbr_device.sgl_old_irq_handler);
        sbr_device.sgl_old_irq_handler = NULL;
        _sfx_sgl_ring.handler_installed = 0;
    }
    _sfx_sgl_restore_interrupts(flags);
}

static void _sfx_sgl_finish_foreground(sfx_sgl_t *sgl) {
    _sfx_sgl_silence_and_detach();

    sgl->last_chunk_size = 0;
    sgl->streaming_active = 0;
    sbr_device.stream_state.is_active = 0;
    sbr_device.state = SBR_STATE_IDLE;
}

static void _sfx_sgl_pump_foreground(sfx_sgl_t *sgl) {
    sfx_stream_result_t result;
    unsigned int flags;
    unsigned char completed_slot;
    int slot;
    int fills;

    if (!sgl || !sgl->streaming_active) {
        return;
    }

    completed_slot = SFX_SGL_INVALID_SLOT;
    flags = _sfx_sgl_disable_interrupts();
    if (_sfx_sgl_ring.serviced_sequence != _sfx_sgl_ring.irq_sequence) {
        completed_slot = _sfx_sgl_ring.completed_slot;
        _sfx_sgl_ring.serviced_sequence = _sfx_sgl_ring.irq_sequence;
        sgl->last_chunk_size = 0;
    }
    _sfx_sgl_restore_interrupts(flags);
    if (completed_slot < SFX_SGL_RING_SLOTS) {
        _sfx_sgl_ring.byte_count[completed_slot] = 0;
        _sfx_sgl_ring.end_sample[completed_slot] = 0;
    }

    if (_sfx_sgl_ring.paused) {
        return;
    }

    // on completion, start the already prepared slot before doing any refill
    if (!_sfx_sgl_ring.hardware_active && !_sfx_sgl_ring.hard_error) {
        _sfx_sgl_start_ready_slot(sgl);
    }

    if (!_sfx_sgl_ring.hard_error) {
        for (fills = 0; fills < SFX_SGL_RING_SLOTS; fills++) {
            slot = _sfx_sgl_claim_empty_slot();
            if (slot < 0) {
                break;
            }
            result = _sfx_sgl_prepare_slot(sgl, (unsigned char)slot);
            if (result != SFX_STREAM_STEP_OK) {
                break;
            }
        }
    }

    // initial startup or an underrun has no ready transfer in hardware
    if (!_sfx_sgl_ring.hardware_active && !_sfx_sgl_ring.hard_error) {
        _sfx_sgl_start_ready_slot(sgl);
    }

    if (!_sfx_sgl_ring.hardware_active &&
        (_sfx_sgl_ring.hard_error ||
         (!_sfx_sgl_has_ready_slot() &&
          !sgl->looping_enabled && sgl->remaining_samples == 0))) {
        _sfx_sgl_finish_foreground(sgl);
    }
}

int sfx_sgl_stream_start(void) {
    sfx_sgl_t *sgl;
    wav_t *wav;
    sfx_stream_result_t result;
    int slot;
    int primed = 0;
    unsigned int flags;

    if (!sbr_device.config.is_initialized ||
        sbr_device.config.version == SBR_VERSION_UNKNOWN) {
        LAST_ERROR = "Sound Blaster device not initialized for single-buffer streaming start";
        return 0;
    }

    sgl = (sfx_sgl_t *)sbr_device.sgl;
    if (!sgl || !sgl->source_wav) {
        LAST_ERROR = "Single-buffer streaming not initialized";
        return 0;
    }
    if (sgl->streaming_active) {
        return 1;
    }
    if (_sfx_sgl_ring.handler_installed) {
        sfx_sgl_stream_stop();
    }

    flags = _sfx_sgl_disable_interrupts();
    _sfx_sgl_restore_interrupts(flags);
    if (!(flags & 0x0200U)) {
        LAST_ERROR = "Single-buffer streaming start requires interrupts enabled";
        return 0;
    }

    wav = (wav_t *)sgl->source_wav;
    sbr_device.bits_per_sample = wav->format.bits_per_sample;
    sbr_device.channels = wav->format.channels;
    sbr_device.sample_rate = wav->format.sample_rate;
    sgl->wav_position = 0;
    sgl->remaining_samples = wav->num_samples;
    sgl->streaming_active = 1;
    _sfx_sgl_reset_ring_state();

    // Prime both slots before the IRQ is installed. For a virtual mixer source,
    // MXR marks its pool active before entering this backend start, so these
    // callback requests render voices rather than initialization silence.
    while (primed < SFX_SGL_RING_SLOTS) {
        slot = _sfx_sgl_claim_empty_slot();
        if (slot < 0) {
            break;
        }
        result = _sfx_sgl_prepare_slot(sgl, (unsigned char)slot);
        if (result == SFX_STREAM_STEP_ERROR) {
            goto fail;
        }
        if (result == SFX_STREAM_STEP_EOF) {
            break;
        }
        primed++;
    }
    if (primed == 0) {
        LAST_ERROR = "No samples available to start single-buffer streaming";
        goto fail;
    }
    // DSP reset clears rate/time-constant and speaker state. Program all
    // hardware state at each start so EOF/stop followed by restart is valid.
    if (!_sfx_sgl_configure_output(wav)) {
        sbr_reset_dsp();
        goto fail;
    }

    // STARTUP IRQ ARMING
    //
    // - install vector (shared helper temporarily unmasks the PIC)
    // - re-mask line before restoring IF
    // - drain a pending request, chaining the prior owner when appropriate
    // - clear this stream-width DSP latch
    // - restore IF while the PIC line remains masked
    // - claim/start the first READY slot
    // - publish accept_irq
    // - unmask the PIC line
    //
    // The drain window services a request without retiring a ring slot and
    // chains only foreign/simultaneous status when appropriate. accept_irq is
    // published only after the first DSP start succeeds, so a startup interrupt
    // cannot consume unarmed slot state.
    flags = _sfx_sgl_disable_interrupts();
    sfx_install_irq_handler(sbr_device.config.irq, sfx_sgl_irq_handler,
                            (void**)&sbr_device.sgl_old_irq_handler);
    _sfx_sgl_ring.handler_installed = 1;
    // sfx_install_irq_handler() unmasks the PIC. Re-mask while IF is still
    // clear so no pending/shared IRQ can consume slot zero before DSP start.
    _sfx_sgl_mask_irq_line();
    if (!_sfx_sgl_drain_pending_irq()) {
        _sfx_sgl_restore_interrupts(flags);
        goto fail_irq;
    }
    // With the PIC request retired, clear any device latch that did not
    // propagate to the controller before arming playback.
    sfx_acknowledge_dsp_interrupt();
    _sfx_sgl_restore_interrupts(flags);

    if (!_sfx_sgl_start_ready_slot(sgl)) {
        LAST_ERROR = "Failed to start first prepared SGL ring slot";
        goto fail_irq;
    }

    sbr_device.state = SBR_STATE_PLAYING;
    flags = _sfx_sgl_disable_interrupts();
    _sfx_sgl_ring.accept_irq = 1;
    _sfx_sgl_unmask_irq_line();
    _sfx_sgl_restore_interrupts(flags);
    return 1;

fail_irq:
    _sfx_sgl_silence_and_detach();
fail:
    sgl->streaming_active = 0;
    _sfx_sgl_reset_ring_state();
    sbr_device.stream_state.is_active = 0;
    sbr_device.state = SBR_STATE_IDLE;
    return 0;
}

sfx_stream_result_t sfx_sgl_stream_chunk(void) {
    sfx_sgl_t *sgl;

    if (!sbr_device.config.is_initialized ||
        sbr_device.config.version == SBR_VERSION_UNKNOWN) {
        LAST_ERROR = "Sound Blaster device not initialized for streaming";
        return SFX_STREAM_STEP_ERROR;
    }

    sgl = (sfx_sgl_t *)sbr_device.sgl;
    if (!sgl || !sgl->streaming_active) {
        LAST_ERROR = "Streaming not active";
        return SFX_STREAM_STEP_ERROR;
    }

    _sfx_sgl_pump_foreground(sgl);
    if (_sfx_sgl_ring.hard_error) {
        return SFX_STREAM_STEP_ERROR;
    }
    return sgl->streaming_active ?
           SFX_STREAM_STEP_OK : SFX_STREAM_STEP_EOF;
}

int sfx_sgl_stream_pause(void) {
    unsigned int flags;

    if (!sbr_device.config.is_initialized ||
        sbr_device.config.version == SBR_VERSION_UNKNOWN ||
        sbr_device.state != SBR_STATE_PLAYING) {
        return 0;
    }

    if (sbr_device.config.version < SBR_VERSION_16) {
        // pause/resume is exposed only by SB16-class DSPs, including their
        // 8-bit playback mode
        return 0;
    }

    flags = _sfx_sgl_disable_interrupts();
    _sfx_sgl_ring.paused = 1;
    _sfx_sgl_restore_interrupts(flags);

    // send the width-correct pause command, preserves streaming state/position
    sfx_pause();
    sbr_device.state = SBR_STATE_PAUSED;
    return 1;
}

int sfx_sgl_stream_resume(void) {
    sfx_sgl_t *sgl;
    unsigned int flags;

    if (!sbr_device.config.is_initialized ||
        sbr_device.config.version == SBR_VERSION_UNKNOWN ||
        sbr_device.state != SBR_STATE_PAUSED) {
        return 0;
    }

    if (sbr_device.config.version < SBR_VERSION_16) {
        // pause/resume is exposed only by SB16-class DSPs, including their
        // 8-bit playback mode
        return 0;
    }

    sgl = (sfx_sgl_t *)sbr_device.sgl;
    if (!sgl) {
        return 0;
    }

    // Continue only when a transfer was actually paused. If the previous
    // transfer completed at the boundary, foreground pumping starts a new one.
    if (_sfx_sgl_ring.hardware_active) {
        sfx_resume();
    }
    flags = _sfx_sgl_disable_interrupts();
    _sfx_sgl_ring.paused = 0;
    _sfx_sgl_restore_interrupts(flags);
    sbr_device.state = SBR_STATE_PLAYING;
    _sfx_sgl_pump_foreground(sgl);
    return 1;
}

void sfx_sgl_stream_stop(void) {
    sfx_sgl_t *sgl;
    wav_t *wav;

    sgl = (sfx_sgl_t *)sbr_device.sgl;
    if (!sgl) {
        return; // no single-buffer streaming to stop
    }

    sgl->streaming_active = 0;
    _sfx_sgl_silence_and_detach();
    _sfx_sgl_reset_ring_state();

    // clear the shared stream cursor for a later backend or restart
    sbr_device.stream_state.is_active = 0;
    sbr_device.stream_state.current_sample = 0;

    // release the shared active-format description
    sbr_device.bits_per_sample = 0;
    sbr_device.channels = 0;
    sbr_device.sample_rate = 0;

    // publish the hardware state as idle after quiescence
    sbr_device.state = SBR_STATE_IDLE;

    // reset stream position to beginning for clean restart
    wav = (wav_t *)sgl->source_wav;
    if (wav) {
        sgl->wav_position = 0;
        sgl->remaining_samples = wav->num_samples;
    }
}

void sfx_sgl_deinitialize(void) {
    sfx_sgl_t *sgl;

    sgl = (sfx_sgl_t *)sbr_device.sgl;
    if (!sgl) {
        return; // no single-buffer streaming to clean up
    }

    // always detach the handler, including after foreground natural EOF
    sfx_sgl_stream_stop();
    sgl->buffer = NULL;
    sgl->physical_addr = 0;
    _sfx_sgl_release_ring_buffers();

    // free single-buffer streaming structure
    free(sgl);
    sbr_device.sgl = NULL;
}

int sfx_sgl_stream_is_active(void) {
    sfx_sgl_t *sgl;

    if (!sbr_device.config.is_initialized ||
        sbr_device.config.version == SBR_VERSION_UNKNOWN) {
        return 0;
    }

    sgl = (sfx_sgl_t *)sbr_device.sgl;
    if (!sgl) {
        return 0;
    }

    _sfx_sgl_pump_foreground(sgl);
    return sgl->streaming_active;
}

void sfx_sgl_set_looping(int enable) {
    sfx_sgl_t *sgl;

    if (!sbr_device.config.is_initialized ||
        sbr_device.config.version == SBR_VERSION_UNKNOWN) {
        return;
    }

    sgl = (sfx_sgl_t *)sbr_device.sgl;
    if (!sgl) {
        return;
    }

    sgl->looping_enabled = enable;
}

int sfx_sgl_stream_all(wav_t *wav, sfx_buffer_size_t buffer_size) {
    int succeeded;

    if (!sbr_device.config.is_initialized ||
        sbr_device.config.version == SBR_VERSION_UNKNOWN ||
        !wav) {
        LAST_ERROR = "Invalid parameters to single-buffer stream all";
        return 0;
    }

    // initialize single-buffer streaming
    if (!sfx_sgl_initialize(wav, buffer_size)) {
        return 0;
    }

    // start single-buffer streaming
    if (!sfx_sgl_stream_start()) {
        sfx_sgl_deinitialize();
        return 0;
    }

    // foreground polling performs every refill and hardware restart
    while (sfx_sgl_stream_is_active()) {
        delay(1);
    }
    succeeded = _sfx_sgl_ring.hard_error ? 0 : 1;

    // stop streaming and cleanup interrupts
    sfx_sgl_deinitialize();

    return succeeded;
}

// SINGLE-CYCLE COMPLETION AND FOREGROUND HANDOFF
//
// Hardware transfers exactly byte_count bytes and then stops before raising
// the completion IRQ:
//
//     DSP/DMA completes PLAYING slot
//                    |
//                    v
//     IRQ: acknowledge this source
//          PLAYING -> EMPTY
//          hardware_active = 0
//          publish completed_slot and irq_sequence
//                    |
//                    v
//     foreground pump: start an already READY slot first
//                      refill the EMPTY slot second
//
// No next-slot DMA setup, DSP command, WAV access, mixing, allocation, copying
// or error reporting occurs in the SGL-owned IRQ path. A simultaneous foreign
// IRQ source may chain the previous owner, whose work is outside this bound.
//
// After the exact final transfer, foreground sees no READY slot and zero
// remaining samples, then performs shutdown. There is no LAST marker: a short
// byte_count is sufficient because single-cycle DMA does not repeat the slot.

void interrupt sfx_sgl_irq_handler(void) {
    sbr_device_t *device = &sbr_device;
    unsigned char slot;
    unsigned char status;
    unsigned char expected;
    unsigned char foreign;
    int ours;

    status = 0;
    expected = 0;
    foreign = 0;
    ours = 0;
    if (_sfx_sgl_ring.startup_draining) {
        _sfx_sgl_ring.startup_drain_seen++;
        if (device->config.is_initialized &&
            device->config.version != SBR_VERSION_UNKNOWN) {
            expected = _sfx_sgl_expected_irq_source();
            status = _sfx_sgl_irq_status();
            if (device->config.version < SBR_VERSION_16) {
                sfx_acknowledge_dsp_interrupt();
            } else {
                ours = (status & expected) != 0;
                foreign = status & (unsigned char)(0x07U & ~expected);
                if (ours) {
                    sfx_acknowledge_dsp_interrupt();
                }
                if ((!ours || foreign) && device->sgl_old_irq_handler) {
                    device->sgl_old_irq_handler();
                }
                // Empty status is ambiguous on clones. Give the prior owner
                // first chance, then clear our width without publishing a
                // completion so either interpretation leaves ring state safe.
                if (status == 0) {
                    sfx_acknowledge_dsp_interrupt();
                }
            }
        }
        if (_sfx_sgl_irq_in_service()) {
            if (device->config.is_initialized && device->config.irq >= 8) {
                outp(0xA0, 0x20);
            }
            outp(0x20, 0x20);
        }
        return;
    }

    // Snapshot SB16 source status once, then acknowledge only our DMA width.
    // No DSP command, DMA setup, source read, mix, heap, or stdio is permitted.
    if (device->config.is_initialized &&
        device->config.version != SBR_VERSION_UNKNOWN) {
        expected = _sfx_sgl_expected_irq_source();
        status = _sfx_sgl_irq_status();
        if (device->config.version < SBR_VERSION_16) {
            ours = 1;
        } else {
            ours = (status & expected) != 0;
            foreign = status & (unsigned char)(0x07U & ~expected);
        }
        if (!ours) {
            if (device->sgl_old_irq_handler) {
                device->sgl_old_irq_handler();
                return;
            }
            if (device->config.irq >= 8) {
                outp(0xA0, 0x20);
            }
            outp(0x20, 0x20);
            return;
        }
        sfx_acknowledge_dsp_interrupt();
    }

    if (_sfx_sgl_ring.accept_irq && _sfx_sgl_ring.hardware_active) {
        slot = _sfx_sgl_ring.playing_slot;
        if (slot < SFX_SGL_RING_SLOTS &&
            _sfx_sgl_ring.state[slot] == SFX_SGL_SLOT_PLAYING) {
            _sfx_sgl_ring.state[slot] = SFX_SGL_SLOT_EMPTY;
            _sfx_sgl_ring.hardware_active = 0;
            _sfx_sgl_ring.playing_slot = SFX_SGL_INVALID_SLOT;
            _sfx_sgl_ring.completed_slot = slot;
            _sfx_sgl_ring.irq_sequence++;
        }
    }

    // Leave any simultaneously reported DMA/MPU source for the prior owner.
    // Its handler owns the PIC EOI when chained.
    if (foreign && device->sgl_old_irq_handler) {
        device->sgl_old_irq_handler();
        return;
    }
    if (device->config.is_initialized && device->config.irq >= 8) {
        outp(0xA0, 0x20);
    }
    outp(0x20, 0x20);
}
