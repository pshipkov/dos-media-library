// Shared low-level playback support: Sound Blaster DMA/DSP operations and
// reusable IRQ-vector/PIC plumbing.
//
//                  application / MXR
//                         |
//                         v
//                 +-------+-------+
//                 |               |
//                SPK           SGL / DBL
//                 |               |
//                 | IRQ/PIC only  | DSP/DMA/IRQ
//                 +-------> SFX <-+
//                            |
//                            | SGL/DBL DSP port access
//                            v
//                           SBR
//
// Most functions require an initialized SBR device. The IRQ vector helpers and
// pure sizing/compensation helpers do not. Source I/O, allocation, mixing, DSP
// startup sequencing, interrupt-source selection, chaining and PIC EOI remain
// backend responsibilities.
//
// This is a process-global hardware layer. Applications normally use SFX_SGL,
// SFX_DBL, SFX_SPK or SFX_MXR rather than calling these functions directly.
// A READY/PLAYING DMA region remains unchanged until the backend retires it.
// The containing allocation remains valid and ISA-addressable until DMA is
// quiesced. SPK uses only the shared IRQ-vector/PIC portion of this layer.
// IRQ installation is paired, non-nested and owned by one backend at a time
// per IRQ line.

#ifndef SFX_H
#define SFX_H

// DSP command constants for 8-bit digital audio control
#define SFX_CMD_8BIT_SINGLE_CYCLE_SB8  0x14    // 8-bit single-cycle DMA (SB 1.x/2.x/Pro)
#define SFX_CMD_8BIT_SINGLE_CYCLE_SB16 0xC0    // 8-bit single-cycle DMA (SB16 enhanced)
#define SFX_CMD_8BIT_AUTO_INIT_SB16    0xC6    // 8-bit auto-init DMA (SB16 enhanced)
#define SFX_CMD_8BIT_AUTO_INIT_SB8     0x1C    // 8-bit auto-init DMA (SB 1.x/2.x/Pro)
#define SFX_CMD_8BIT_AUTO_INIT_HIGH_SPEED 0x90 // 8-bit auto-init DMA high-speed (SB 2.0/Pro)

// DSP command constants for 16-bit digital audio control
#define SFX_CMD_16BIT_SINGLE_CYCLE   0xB0    // 16-bit single-cycle DMA (SB16)
#define SFX_CMD_16BIT_AUTO_INIT      0xB6    // 16-bit auto-init DMA (SB16)

// DSP sample rate configuration commands
#define SFX_CMD_SET_TIME_CONSTANT    0x40    // set time constant for sample rate (SB 1.x/2.x/Pro)
// 0x41 sets the DAC (output) sample rate for BOTH 8- and 16-bit playback on
// SB16+. 0x42 is the ADC (input/record) rate and must NOT be used for playback:
// it leaves the DAC rate at its default and plays back at the wrong speed.
#define SFX_CMD_SET_OUTPUT_RATE      0x41    // set direct DAC output sample rate (SB16+)

// DSP mode configuration bytes for 16-bit commands
#define SFX_MODE_16BIT_STEREO        0x30    // 16-bit stereo mode byte
#define SFX_MODE_16BIT_MONO          0x10    // 16-bit mono mode byte

// DSP mode configuration bytes for 8-bit commands
#define SFX_MODE_8BIT_STEREO         0x20    // 8-bit stereo mode byte
#define SFX_MODE_8BIT_MONO           0x00    // 8-bit mono mode byte

// DSP control commands
#define SFX_CMD_SET_BLOCK_SIZE       0x48    // set DMA block size (SB 1.x/2.x/Pro)
#define SFX_CMD_ENABLE_SPEAKER       0xD1    // enable speaker output
#define SFX_CMD_DISABLE_SPEAKER      0xD3    // disable speaker output
// 8-bit DMA control commands. The SB16 16-bit DMA engine uses a distinct set
// (D5/D6/D9), an 8-bit command has no effect on a 16-bit transfer. Use the
// sfx_dma_* helpers to send the command matching the active stream width.
#define SFX_CMD_EXIT_AUTO_INIT       0xDA    // exit 8-bit auto-initialize DMA
#define SFX_CMD_PAUSE_DMA            0xD0    // pause 8-bit DMA transfer
#define SFX_CMD_CONTINUE_DMA         0xD4    // continue paused 8-bit DMA transfer
#define SFX_CMD_EXIT_AUTO_INIT_16BIT 0xD9    // exit 16-bit auto-initialize DMA
#define SFX_CMD_PAUSE_DMA_16BIT      0xD5    // pause 16-bit DMA transfer
#define SFX_CMD_CONTINUE_DMA_16BIT   0xD6    // continue paused 16-bit DMA transfer

// DMA controller system constants for 8-bit and 16-bit audio
#define SFX_DMA_MASK_REG_8BIT      0x0A     // 8-bit DMA mask register port
#define SFX_DMA_MODE_REG_8BIT      0x0B     // 8-bit DMA mode register port  
#define SFX_DMA_CLEAR_FF_8BIT      0x0C     // 8-bit DMA clear flip-flop port
#define SFX_DMA_MASK_REG_16BIT     0xD4     // 16-bit DMA mask register port
#define SFX_DMA_MODE_REG_16BIT     0xD6     // 16-bit DMA mode register port
#define SFX_DMA_CLEAR_FF_16BIT     0xD8     // 16-bit DMA clear flip-flop port

// ISA DMA channel-to-register lookup tables. These select controller ports;
// they do not allocate memory or enforce physical boundary restrictions.
extern const unsigned char SFX_DMA_PAGE_PORTS[8];
extern const unsigned char SFX_DMA_ADDR_PORTS[8];
extern const unsigned char SFX_DMA_COUNT_PORTS[8];

// Standard streaming capacities in bytes. SGL treats a value as each separate
// slot's capacity. DBL treats it as the total allocation split into two halves.
// SFX_MXR forwards it to the selected backend. ADAPTIVE requests the sizing
// heuristic documented by sfx_calculate_buffer_size().
typedef enum {
    SFX_BUFFER_ADAPTIVE = 0,
    SFX_BUFFER_512B  = 512,
    SFX_BUFFER_1KB   = 1024,
    SFX_BUFFER_2KB   = 2048,
    SFX_BUFFER_4KB   = 4096,
    SFX_BUFFER_8KB   = 8192,
    SFX_BUFFER_16KB  = 16384
} sfx_buffer_size_t;

// Tri-state result for streaming step/chunk/refill operations.
typedef enum {
    SFX_STREAM_STEP_ERROR = -1,  // operation failed (LAST_ERROR should describe cause)
    SFX_STREAM_STEP_EOF   = 0,   // clean end-of-stream (no progress available)
    SFX_STREAM_STEP_OK    = 1    // service succeeded, exact meaning is API-specific
} sfx_stream_result_t;

// Reinitialize the configured ISA DMA channels to zeroed verify-mode state.
// This transiently masks the configured 8-bit channel and, on SB16, the
// configured 16-bit channel. It replaces their address/page/count/mode
// programming, then leaves them unmasked. It does not reset the Sound Blaster
// DSP, alter IRQ vectors or send PIC EOI. The caller's interrupt-enable state
// is preserved. An unavailable SBR device makes this a no-op.
void sfx_reset(void);

// Send one DSP DMA-control command selected from sbr_device.bits_per_sample and
// the detected DSP generation. SB16-class 16-bit playback uses D5/D6/D9,
// 8-bit playback and pre-SB16 hardware use D0/D4/DA. These low-level helpers
// return no status and do not update stream or SBR state.
void sfx_pause(void);
void sfx_resume(void);

// Sound Blaster interrupt ownership remains a backend responsibility:
//
//   backend snapshots SB16 mixer status 0x82
//       foreign source -> chain prior handler
//       active DMA     -> update backend state
//                      -> acknowledge the active DSP DMA engine
//                      -> send slave/master PIC EOI
//
// Pre-SB16 handlers have no mixer ownership bits and treat the configured DMA
// source as active.
//
// This helper performs only the DSP acknowledgement selected by the active
// stream width. An IRQ handler first snapshots ownership status, foreground
// startup/teardown may call it deliberately to clear the selected device latch.
// It does not inspect ownership, chain another handler or send PIC EOI. The
// caller must have a valid initialized Sound Blaster device.
void sfx_acknowledge_dsp_interrupt(void);

// IRQ vector lifecycle:
//
//   install:
//     save IF -> CLI -> save target PIC mask bits -> save vector
//     -> install vector -> unmask line/cascade -> restore IF
//
//   remove:
//     save IF -> CLI -> mask line -> restore vector
//     -> restore saved line/cascade mask bits -> restore IF
//
// Installation does not acknowledge a device interrupt or send PIC EOI. The
// backend quiesces or masks its source around installation. The caller supplies
// a non-null valid handler and storage for the prior vector, then removes with
// the same IRQ and storage. Installs are not nested on one IRQ. No other owner
// changes that IRQ mask bit, or the slave-cascade bit for IRQ 8-15, between the
// paired calls. IRQ values above 15 return silently. IRQ 0 removal restores the
// vector without temporarily masking the timer line, then restores its saved
// mask bit.
void sfx_install_irq_handler(unsigned char irq,
                             void *new_handler,
                             void **old_handler);

void sfx_remove_irq_handler(unsigned char irq,
                            void **old_handler);

// Apply the playback upper-bound policy for a previously validated PCM format:
//
//   SB 1.x   8-bit mono, at most 22050 Hz
//   SB 2.x   8-bit mono, at most 44100 Hz
//   SB Pro   8-bit mono at most 44100 Hz, stereo at most 22050 Hz
//   SB16     8- or 16-bit mono/stereo, at most 44100 Hz
//
// This function does not fully validate PCM geometry: callers first require a
// nonzero rate, 1 or 2 channels, 8 or 16 bits and valid block alignment. Returns
// 1 within the device policy or 0 with LAST_ERROR set.
int sfx_validate_capabilities(unsigned int sample_rate, unsigned char channels, unsigned char bits_per_sample);

// Program the active ISA DMA channel in foreground code:
//
//   8-bit channels 0..3
//     byte addressed, length 1..65536 bytes, one 64 KiB physical page
//
//   16-bit channels 4..7
//     word addressed, even address and byte length, length 2..131072 bytes,
//     one 128 KiB physical window
//
// The caller supplies a complete ISA-DMA-addressable buffer, observes the length
// and boundary limits above, and keeps the allocation valid until DMA is
// quiesced. This helper validates only device/channel selection and 16-bit
// alignment, it does not reject zero/excessive lengths or boundary crossings.
// The selected channel is unmasked on success, on SB16 the
// opposite-width configured channel is masked. auto_init zero selects a
// single-cycle transfer and nonzero selects auto-init. This programs DMA only,
// does not start the DSP, and preserves the caller's interrupt-enable state.
// Returns 1 on success or 0 with LAST_ERROR set.
int sfx_setup_dma(unsigned long physical_addr, unsigned long length, int auto_init);

// Return the effective rate used to derive a pre-SB16 DSP time constant. Stereo
// on SB Pro/Pro 2 doubles sample_rate for its alternating-channel DA, mono and
// other hardware return sample_rate unchanged. No device state is required.
unsigned long sfx_sbpro_time_compensation(unsigned int version, unsigned int sample_rate, unsigned char channels);

// Select a streaming-capacity heuristic:
//
//   explicit request and data_size >= request -> return request unchanged
//   otherwise target = max(data_size / 2, 2048)
//   quantize target downward to 2, 4, 8 or 16 KiB
//
// The result is a latency/allocation heuristic, not a DMA hardware limit. The
// current 2 KiB floor makes adaptive 512-byte and 1 KiB results unreachable,
// and zero-length data returns 2 KiB. requested_size is a valid enum value. SGL
// and DBL interpret the returned capacity differently as documented above.
sfx_buffer_size_t sfx_calculate_buffer_size(sfx_buffer_size_t requested_size,
                                            unsigned long data_size_bytes);

#endif
