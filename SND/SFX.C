#include <dos.h>
#include <stdlib.h>

#include "cmn.h"
#include "sbr.h"
#include "sfx.h"

// SHARED HARDWARE BOUNDARY
//
//     SPK ---------------- IRQ vector/PIC masks ----------+
//                                                         |
//     SGL / DBL --------- IRQ vector/PIC masks -----------+--> SFX
//          +------------- ISA DMA programming ------------+
//          +------------- DSP controls through SFX/SBR ---+
//
// Source data, buffers, slot state and interrupt ownership policy remain in
// each backend. SPK does not use the Sound Blaster DMA/DSP portions.
//
// No helper below loads source data, allocates a playback buffer, performs a
// backend playback-start sequence or decides whether a shared IRQ belongs to
// the active backend.

// channel-number lookup tables for DMA controller register ports
const unsigned char SFX_DMA_PAGE_PORTS[8] = {
    0x87, 0x83, 0x81, 0x82,         // channels 0-3 (8-bit DMA page registers)
    0x8F, 0x8B, 0x89, 0x8A          // channels 4-7 (16-bit DMA page registers)
};

const unsigned char SFX_DMA_ADDR_PORTS[8] = {
    0x00, 0x02, 0x04, 0x06,         // channels 0-3 (8-bit DMA address registers)
    0xC0, 0xC4, 0xC8, 0xCC          // channels 4-7 (16-bit DMA address registers)
};

const unsigned char SFX_DMA_COUNT_PORTS[8] = {
    0x01, 0x03, 0x05, 0x07,         // channels 0-3 (8-bit DMA count registers)
    0xC2, 0xC6, 0xCA, 0xCE          // channels 4-7 (16-bit DMA count registers)
};

static sbr_device_t *_get_real_device(void) {
    if (!sbr_device.config.is_initialized || sbr_device.config.version == SBR_VERSION_UNKNOWN) {
        return NULL;
    }

    return &sbr_device;
}

// true when the active playback stream uses 16-bit DMA on SB16-class hardware,
// which requires the 16-bit DSP control commands (D5/D6/D9) rather than the
// 8-bit ones (D0/D4/DA)
static int _sfx_active_16bit(void) {
    return (sbr_device.bits_per_sample == 16 &&
            sbr_device.config.version >= SBR_VERSION_16);
}

void sfx_pause(void) {
    sbr_device_t *device = _get_real_device();
    if (!device || device->state != SBR_STATE_PLAYING) {
        return;
    }

    sbr_dsp_write(_sfx_active_16bit() ? SFX_CMD_PAUSE_DMA_16BIT : SFX_CMD_PAUSE_DMA);

    device->state = SBR_STATE_PAUSED;
}

void sfx_resume(void) {
    sbr_device_t *device = _get_real_device();
    if (!device || device->state != SBR_STATE_PAUSED) {
        return;
    }

    sbr_dsp_write(_sfx_active_16bit() ? SFX_CMD_CONTINUE_DMA_16BIT : SFX_CMD_CONTINUE_DMA);

    device->state = SBR_STATE_PLAYING;
}

// DSP ACKNOWLEDGEMENT IS NOT IRQ OWNERSHIP
//     IRQ backend reads SB16 mixer status 0x82
//         foreign source -> chain prior handler
//         active DMA     -> update backend state
//                        -> call this width-selected acknowledgement
//                        -> send slave/master PIC EOI
// Reading the selected DSP status port clears that DMA engine's device latch.
// IRQ callers first determine ownership. Foreground startup/teardown may call
// directly to clear a stale selected latch. This helper does not inspect
// ownership, clear another simultaneous source, chain or signal the 8259 PIC.
void sfx_acknowledge_dsp_interrupt(void) {
    unsigned int base = sbr_device.config.base_port;

    // IRQ handlers snapshot ownership first; foreground callers deliberately
    // clear the configured width. In either case, acknowledge only this
    // stream's DMA engine.
    if (sbr_device.config.version >= SBR_VERSION_16 &&
        sbr_device.bits_per_sample == 16) {
        inp(base + 0x0F); // acknowledge 16-bit DMA interrupt
    } else {
        inp(base + SBR_DSP_READ_STAT); // acknowledge 8-bit/pre-SB16 interrupt
    }
}

static unsigned int _sfx_save_flags(void);
static void _sfx_restore_flags(unsigned int flags);

// DMA RESET SEQUENCE
//     save IF -> CLI -> mask configured channels
//             -> select verify mode
//             -> zero address, page and count
//             -> unmask configured channels -> restore IF
//
// This replaces current DMA programming. It does not reset the DSP, touch an
// IRQ vector or acknowledge either the DSP or PIC.
void sfx_reset(void) {
    sbr_device_t *device = _get_real_device();
    unsigned char dma_channel;
    unsigned char mask_reg_8bit = SFX_DMA_MASK_REG_8BIT;
    unsigned char mask_reg_16bit = SFX_DMA_MASK_REG_16BIT;
    unsigned char mode_reg_8bit = SFX_DMA_MODE_REG_8BIT;
    unsigned char mode_reg_16bit = SFX_DMA_MODE_REG_16BIT;
    unsigned char clear_ff_8bit = SFX_DMA_CLEAR_FF_8BIT;
    unsigned char clear_ff_16bit = SFX_DMA_CLEAR_FF_16BIT;
    unsigned int flags;

    if (!device) {
        return;
    }

    flags = _sfx_save_flags();
    disable();

    // mask both configured engines before replacing their programming
    dma_channel = device->config.dma_8bit;
    outp(mask_reg_8bit, 0x04 | (dma_channel & 3));

    if (device->config.version >= SBR_VERSION_16) {
        dma_channel = device->config.dma_16bit;
        outp(mask_reg_16bit, 0x04 | ((dma_channel - 4) & 3));
    }

    // put the 8-bit channel in a deterministic, zeroed verify-mode state
    dma_channel = device->config.dma_8bit;
    outp(clear_ff_8bit, 0);                         // clear flip-flop
    outp(mode_reg_8bit, 0x40 | (dma_channel & 3)); // default mode: verify transfer

    // clear address and count registers to prevent contamination
    outp(SFX_DMA_ADDR_PORTS[dma_channel], 0);       // clear address low
    outp(SFX_DMA_ADDR_PORTS[dma_channel], 0);       // clear address high  
    outp(SFX_DMA_PAGE_PORTS[dma_channel], 0);       // clear page register
    outp(SFX_DMA_COUNT_PORTS[dma_channel], 0);      // clear count low
    outp(SFX_DMA_COUNT_PORTS[dma_channel], 0);      // clear count high

    outp(mask_reg_8bit, dma_channel & 3);           // unmask channel

    // do the same for the configured 16-bit channel on SB16-class hardware
    if (device->config.version >= SBR_VERSION_16) {
        dma_channel = device->config.dma_16bit;
        outp(clear_ff_16bit, 0);                               // clear flip-flop  
        outp(mode_reg_16bit, 0x40 | ((dma_channel - 4) & 3)); // default mode: verify transfer

        // clear 16-bit address and count registers to prevent contamination
        outp(SFX_DMA_ADDR_PORTS[dma_channel], 0);     // clear address low
        outp(SFX_DMA_ADDR_PORTS[dma_channel], 0);     // clear address high
        outp(SFX_DMA_PAGE_PORTS[dma_channel], 0);     // clear page register  
        outp(SFX_DMA_COUNT_PORTS[dma_channel], 0);    // clear count low
        outp(SFX_DMA_COUNT_PORTS[dma_channel], 0);    // clear count high

        outp(mask_reg_16bit, (dma_channel - 4) & 3); // unmask channel
    }

    _sfx_restore_flags(flags);
}

static unsigned char _sfx_irq_mask_valid[16];
static unsigned char _sfx_irq_was_masked[16];
static unsigned char _sfx_irq_cascade_was_masked[16];

static unsigned int _sfx_save_flags(void) {
    unsigned int flags;

    asm {
        pushf
        pop ax
        mov flags, ax
    }
    return flags;
}

static void _sfx_restore_flags(unsigned int flags) {
    if (flags & 0x0200U) {
        enable();
    }
}

// IRQ VECTOR AND PIC MASK LIFECYCLE
//
// install:
//   save IF -> CLI -> save line/cascade mask bits -> save old vector
//   -> install new vector -> unmask line/cascade -> restore IF
//
// remove:
//   save IF -> CLI -> mask line -> restore old vector
//   -> restore only the saved line/cascade mask bits -> restore IF
//
// Only the target bits are written, but removal restores their install-time
// values. Another owner must not change the same line or the IRQ2 slave-cascade
// bit between the paired calls. The arrays are one process-global save slot per
// IRQ, so installation is deliberately non-nested. Device-latch acknowledgement
// and PIC EOI remain handler work.
void sfx_install_irq_handler(unsigned char irq, void *new_handler, void **old_handler) {
    unsigned char pic_mask;
    unsigned int flags;
    void (interrupt *_new_handler)() = (void (interrupt *)())new_handler;
    void (interrupt **old_handler_ptr)() = (void (interrupt **)())old_handler;

    if (irq > 15) {
        return;
    }

    flags = _sfx_save_flags();
    disable();

    if (irq < 8) {
        _sfx_irq_was_masked[irq] =
            (inp(0x21) & (1U << irq)) ? 1 : 0;
        _sfx_irq_cascade_was_masked[irq] = 0;
    } else {
        _sfx_irq_was_masked[irq] =
            (inp(0xA1) & (1U << (irq - 8))) ? 1 : 0;
        _sfx_irq_cascade_was_masked[irq] =
            (inp(0x21) & 0x04U) ? 1 : 0;
    }
    _sfx_irq_mask_valid[irq] = 1;

    // save original interrupt handler for restoration
    if (irq < 8) {
        *old_handler_ptr = getvect(0x08 + irq);
        setvect(0x08 + irq, _new_handler);
    } else {
        *old_handler_ptr = getvect(0x70 + irq - 8);
        setvect(0x70 + irq - 8, _new_handler);
    }

    // unmask IRQ at programmable interrupt controller
    if (irq < 8) {
        // handle primary PIC (IRQ 0-7)
        pic_mask = inp(0x21);
        outp(0x21, pic_mask & ~(1 << irq));
    } else {
        // handle secondary PIC (IRQ 8-15)
        // enable secondary PIC cascade for IRQs 8-15
        pic_mask = inp(0x21);
        outp(0x21, pic_mask & ~0x04);

        // unmask specific IRQ on secondary PIC
        pic_mask = inp(0xA1);
        outp(0xA1, pic_mask & ~(1 << (irq - 8)));
    }

    _sfx_restore_flags(flags);
}

void sfx_remove_irq_handler(unsigned char irq, void **old_handler) {
    unsigned char pic_mask;
    unsigned int flags;
    void (interrupt **old_handler_ptr)() = (void (interrupt **)())old_handler;

    if (irq > 15) {
        return;
    }

    flags = _sfx_save_flags();
    disable();

    // mask IRQ at programmable interrupt controller
    // never mask IRQ 0 (timer 0) - it's essential for DOS system timing
    if (irq == 0) {
        // for timer 0, only restore the handler without masking the IRQ
        if (*old_handler_ptr) {
            setvect(0x08, *old_handler_ptr);
        }
    } else if (irq < 8) {
        // mask IRQ on primary PIC
        pic_mask = inp(0x21);
        outp(0x21, pic_mask | (1 << irq));
        // restore original interrupt handler
        setvect(0x08 + irq, *old_handler_ptr);
    } else {
        // mask IRQ on secondary PIC
        pic_mask = inp(0xA1);
        outp(0xA1, pic_mask | (1 << (irq - 8)));
        // restore original interrupt handler
        setvect(0x70 + irq - 8, *old_handler_ptr);
    }

    // Restore only the mask bits changed by installation. This preserves a
    // previously chained handler instead of leaving its IRQ disabled.
    if (_sfx_irq_mask_valid[irq]) {
        if (irq < 8) {
            pic_mask = inp(0x21);
            if (_sfx_irq_was_masked[irq]) {
                pic_mask |= (1U << irq);
            } else {
                pic_mask &= ~(1U << irq);
            }
            outp(0x21, pic_mask);
        } else {
            pic_mask = inp(0xA1);
            if (_sfx_irq_was_masked[irq]) {
                pic_mask |= (1U << (irq - 8));
            } else {
                pic_mask &= ~(1U << (irq - 8));
            }
            outp(0xA1, pic_mask);

            pic_mask = inp(0x21);
            if (_sfx_irq_cascade_was_masked[irq]) {
                pic_mask |= 0x04U;
            } else {
                pic_mask &= ~0x04U;
            }
            outp(0x21, pic_mask);
        }
        _sfx_irq_mask_valid[irq] = 0;
    }

    _sfx_restore_flags(flags);
}

// Upper-bound device policy for PCM geometry already validated by the backend.
// This switch intentionally does not replace checks for zero rates, channel
// counts other than one/two, bit depths other than 8/16 or block alignment.
int sfx_validate_capabilities(unsigned int sample_rate, unsigned char channels, unsigned char bits_per_sample) {
    sbr_device_t *device = _get_real_device();

    if (!device) {
        LAST_ERROR = "Sound Blaster device not initialized";
        return 0;
    }

    // check bit depth compatibility
    if (bits_per_sample == 16 && device->config.version < SBR_VERSION_16) {
        LAST_ERROR = "16-bit audio requires Sound Blaster 16 or later";
        return 0;
    }

    // check sample rate compatibility with hardware-specific limits
    switch (device->config.version) {
        case SBR_VERSION_1:
            if (channels == 2) {
                LAST_ERROR = "Sound Blaster 1.0 does not support stereo audio";
                return 0;
            }
            if (sample_rate > 22050) {
                LAST_ERROR = "Sound Blaster 1.0 supports playback of up to 8-bit, 22KHz mono audio";
                return 0;
            }
            return 1;
        case SBR_VERSION_2:
            if (channels == 2) {
                LAST_ERROR = "Sound Blaster 2.0 does not support stereo audio";
                return 0;
            }
            if (sample_rate > 44100) {
                LAST_ERROR = "Sound Blaster 2.0 supports playback of up to 8-bit 44.1KHz mono audio";
                return 0;
            }
            return 1;
        case SBR_VERSION_PRO:
        case SBR_VERSION_PRO_2:
            if (channels == 2) {
                if (sample_rate > 22050) {
                    LAST_ERROR = "Sound Blaster Pro supports playback of up to 8-bit 22KHz stereo audio";
                    return 0;
                }
            }
            if (sample_rate > 44100) {
                LAST_ERROR = "Sound Blaster Pro supports playback of up to 8-bit 44.1KHz mono audio";
                return 0;
            }
            return 1;
        case SBR_VERSION_16:
            if (sample_rate > 44100) {
                LAST_ERROR = "Sound Blaster 16 supports playback of up to 16-bit 44.1KHz stereo audio";
                return 0;
            }
            return 1;
        default:
            LAST_ERROR = "Unsupported or unrecognized Sound Blaster version";
            return 0;
    }
}

// ISA DMA GEOMETRY
//
//   8-bit channels 0..3:
//     byte addressed, length 1..65536 bytes, transfer remains within one
//     64 KiB physical page.
//
//   16-bit channels 4..7:
//     word addressed, physical address and byte length are even, length
//     2..131072 bytes, transfer remains within one 128 KiB physical window.
//
// The caller supplies an ISA-DMA-addressable buffer and enforces boundary,
// nonzero-length, maximum-count and lifetime requirements. This helper validates
// only channel selection and 16-bit alignment.
//
//     validate -> mask opposite-width engine -> mask selected channel
//              -> mode -> address -> page -> count -> unmask selected channel
//
// auto_init selects repeated versus single-cycle DMA controller mode. This
// function does not issue the DSP playback command. Current backends call it
// only from foreground service.
int sfx_setup_dma(unsigned long physical_addr, unsigned long length, int auto_init) {
    sbr_device_t *device = _get_real_device();
    unsigned char dma_channel;
    unsigned char mask_reg, mode_reg, clear_ff_reg;
    unsigned char addr_port, count_port, page_port;
    unsigned char mode_value;
    unsigned int page, offset;
    unsigned int flags;
    int use_16bit_dma;
    int interrupts_were_enabled;

    if (!device) {
        LAST_ERROR = "Sound Blaster device not initialized for DMA setup";
        return 0;
    }

    // determine DMA mode based on current bits per sample setting
    use_16bit_dma = (device->bits_per_sample == 16 && device->config.version >= SBR_VERSION_16);

    // validate DMA channel assignment for selected mode
    if (use_16bit_dma) {
        dma_channel = device->config.dma_16bit;
        if (dma_channel < 4 || dma_channel > 7) {
            LAST_ERROR = "Invalid 16-bit DMA channel";
            return 0;
        }
    } else {
        dma_channel = device->config.dma_8bit;
        if (dma_channel > 3) {
            LAST_ERROR = "Invalid 8-bit DMA channel";
            return 0;
        }
    }

    // 16-bit channels transfer words: address and byte length must be even
    if (use_16bit_dma && (((physical_addr & 1UL) != 0) || ((length & 1UL) != 0))) {
        LAST_ERROR = "16-bit DMA requires even physical address and length";
        return 0;
    }

    // calculate DMA page and offset based on DMA mode
    if (use_16bit_dma) {
        // 16-bit channels: the controller shifts the address register left by
        // one (word addressing) and ignores page register bit 0, so program
        // the word offset physical >> 1 with the standard page byte
        page = (unsigned char)((physical_addr >> 16) & 0xFF);
        offset = (unsigned int)((physical_addr >> 1) & 0xFFFF);
    } else {
        // 8-bit DMA addressing (byte-aligned with 64K page boundaries)
        page = (unsigned char)((physical_addr >> 16) & 0xFF);
        offset = (unsigned int)(physical_addr & 0xFFFF);
    }

    // start DMA controller programming
    if (use_16bit_dma) {
        // disable 8-bit DMA to prevent conflicts during 16-bit operation
        outp(SFX_DMA_MASK_REG_8BIT, 0x04 | (device->config.dma_8bit & 3));

        dma_channel = device->config.dma_16bit;
        mask_reg = SFX_DMA_MASK_REG_16BIT;
        mode_reg = SFX_DMA_MODE_REG_16BIT;
        clear_ff_reg = SFX_DMA_CLEAR_FF_16BIT;

        // configure 16-bit DMA mode: auto-init or single transfer, memory to I/O
        mode_value = (auto_init ? 0x58 : 0x48) | ((dma_channel - 4) & 3);
    } else {
        // disable 16-bit DMA to prevent conflicts during 8-bit operation (if SB16)
        if (device->config.version >= SBR_VERSION_16) {
            outp(SFX_DMA_MASK_REG_16BIT, 0x04 | ((device->config.dma_16bit - 4) & 3));
        }

        dma_channel = device->config.dma_8bit;
        mask_reg = SFX_DMA_MASK_REG_8BIT;
        mode_reg = SFX_DMA_MODE_REG_8BIT;
        clear_ff_reg = SFX_DMA_CLEAR_FF_8BIT;

        // configure 8-bit DMA mode: auto-init or single transfer, memory to I/O
        mode_value = (auto_init ? 0x58 : 0x48) | (dma_channel & 3);
    }

    // resolve DMA channel to controller port addresses using lookup tables
    addr_port = SFX_DMA_ADDR_PORTS[dma_channel];
    count_port = SFX_DMA_COUNT_PORTS[dma_channel];
    page_port = SFX_DMA_PAGE_PORTS[dma_channel];

    // preserve incoming interrupt state around the controller programming
    // critical section
    asm {
        pushf
        pop ax
        mov flags, ax
    }
    interrupts_were_enabled = (flags & 0x0200U) ? 1 : 0;

    // disable interrupts during critical DMA setup sequence to prevent corruption
    disable();

    // Mask DMA channel to prevent transfers during configuration.
    // Both controllers require masking before reprogramming.
    if (use_16bit_dma) {
        outp(mask_reg, 0x04 | ((dma_channel - 4) & 3));
    } else {
        outp(mask_reg, 0x04 | (dma_channel & 3));
    }
    outp(clear_ff_reg, 0);

    // set DMA transfer mode (auto-init or single transfer, memory to I/O)
    outp(mode_reg, mode_value);

    // set DMA address - must be written as two consecutive bytes (low, high)
    outp(addr_port, (unsigned char)(offset & 0xFF));
    outp(addr_port, (unsigned char)((offset >> 8) & 0xFF));

    // set DMA page register for extended addressing beyond 64KB
    outp(page_port, page);

    // set DMA count with different calculation for 8-bit vs 16-bit
    if (use_16bit_dma) {
        // 16-bit DMA uses word count - 1 (hardware requirement)
        length = (length >> 1) - 1; // convert to word count
    } else {
        // 8-bit DMA uses byte count - 1 (hardware requirement)
        length--;
    }

    // write count as two consecutive bytes (low, high)
    outp(count_port, (unsigned char)(length & 0xFF));
    outp(count_port, (unsigned char)((length >> 8) & 0xFF));

    // unmask DMA channel to enable transfers
    if (use_16bit_dma) {
        outp(mask_reg, (dma_channel - 4) & 3);
    } else {
        outp(mask_reg, dma_channel & 3);
    }

    // restore the caller's interrupt state
    if (interrupts_were_enabled) {
        enable();
    }

    return 1;
}

// BUFFER-SIZE HEURISTIC
//
//     explicit request with data_size >= request -> return request
//     otherwise target = max(data_size / 2, 2048)
//     target >= 16 KiB -> 16 KiB
//     otherwise select the largest 2/4/8 KiB value not above target
//
// The 2 KiB floor means the 512-byte and 1 KiB branches below are currently
// unreachable for adapted requests. They remain as harmless compatibility
// fallbacks if the floor changes.
sfx_buffer_size_t sfx_calculate_buffer_size(sfx_buffer_size_t requested_size,
                                            unsigned long data_size_bytes) {
    unsigned long target_buffer_size;

    // return requested size if not adaptive and file is large enough
    if (requested_size != SFX_BUFFER_ADAPTIVE && data_size_bytes >= (unsigned long)requested_size) {
        return requested_size;
    }

    // Use half the source as a latency/allocation heuristic.
    target_buffer_size = data_size_bytes / 2;

    // Apply the heuristic's 2 KiB allocation/service-granularity floor.
    if (target_buffer_size < 2048) {
        target_buffer_size = 2048;
    }

    // map target size to available enum values (largest that fits)
    if (target_buffer_size >= SFX_BUFFER_16KB) {
        return SFX_BUFFER_16KB;
    } else if (target_buffer_size >= SFX_BUFFER_8KB) {
        return SFX_BUFFER_8KB;
    } else if (target_buffer_size >= SFX_BUFFER_4KB) {
        return SFX_BUFFER_4KB;
    } else if (target_buffer_size >= SFX_BUFFER_2KB) {
        return SFX_BUFFER_2KB;
    } else if (target_buffer_size >= SFX_BUFFER_1KB) {
        return SFX_BUFFER_1KB;
    } else {
        return SFX_BUFFER_512B; // fallback if the heuristic floor is lowered
    }
}

unsigned long sfx_sbpro_time_compensation(unsigned int version, unsigned int sample_rate, unsigned char channels) {
    /*
     * SB Pro stereo alternates left/right samples through one DAC. Doubling the
     * rate supplied to the time-constant formula accounts for both channel
     * samples. Mono and non-Pro hardware use the requested rate unchanged.
     */

    if ((version == SBR_VERSION_PRO || version == SBR_VERSION_PRO_2)) {
        if (channels == 2) {
            // Account for both alternating channel samples.
            return 2 * sample_rate;
        } else {
            // Mono uses one DAC sample per frame.
            return sample_rate;
        }
    } else {
        // Other hardware uses the requested rate directly.
        return sample_rate;
    }
}
