// Sound Blaster core library for 16-bit DOS mode.
// Provides fundamental Sound Blaster detection, initialization, and DSP control.
// Supports Sound Blaster 1.5, 2.0, Pro, 16, and AWE32 hardware variants.
//
// Contracts:
// - SBR manages one selected active Sound Blaster compatible device at a time.
// - Configuration (through BLASTER environment variable) selects one device and
//   its resources only.
// - DMA buffers, IRQ handlers, and playback state are tied to the selected device.
// - Higher-level SFX/FM layers consume the selected device implicitly.

#ifndef SBR_H
#define SBR_H

#include <dos.h>        // DOS-specific functions and interrupt handling

#include "cmn.h"

// DSP (Digital Signal Processor) port offsets from base address
// these ports provide the primary interface for Sound Blaster communication
#define SBR_DSP_RESET       0x06     // DSP reset control port (base + 0x06)
#define SBR_DSP_READ_DATA   0x0A     // DSP data input port (base + 0x0A)
#define SBR_DSP_WRITE_CMD   0x0C     // DSP command/data output port (base + 0x0C)
#define SBR_DSP_WRITE_STAT  0x0C     // DSP write buffer status port (base + 0x0C)
#define SBR_DSP_READ_STAT   0x0E     // DSP read buffer status port (base + 0x0E)

// mixer control ports (Sound Blaster Pro and later hardware)
// provide access to volume controls and input/output routing
#define SBR_MIXER_ADDR      0x04     // mixer register address port (base + 0x04)
#define SBR_MIXER_DATA      0x05     // mixer register data port (base + 0x05)

// note: internal DSP commands are moved to SBR.C for encapsulation

// mixer register addresses for audio control (SB Pro and later)
// these registers control volume levels and signal routing
#define SBR_MIX_RESET           0x00     // mixer reset register
#define SBR_MIX_MASTER_VOL      0x22     // master output volume control
#define SBR_MIX_DAC_VOL         0x04     // digital-to-analog converter volume
#define SBR_MIX_FM_VOL          0x26     // FM synthesis volume level
#define SBR_MIX_OUTPUT_SWITCH   0x0E     // output signal routing switches

// Sound Blaster hardware version identifiers for capability detection
// each version represents different feature sets and register layouts
typedef enum {
    SBR_VERSION_UNKNOWN = 0,        // undetected or unsupported hardware, fallback to PC speaker
    SBR_VERSION_1       = 0x0101,   // Sound Blaster 1.x (8-bit, 22KHz, mono)
    SBR_VERSION_2       = 0x0102,   // Sound Blaster 2.0 (8-bit, 44.1KHz, mono)
    SBR_VERSION_PRO     = 0x0103,   // Sound Blaster Pro (8-bit, 22KHz, stereo)
    SBR_VERSION_PRO_2   = 0x0104,   // Sound Blaster Pro 2.0 (8-bit, 44.1KHz, stereo)
    SBR_VERSION_16      = 0x0106,   // Sound Blaster 16 and AWE32 (16-bit, 44.1KHz, stereo)
} sbr_version_t;

// Sound Blaster hardware configuration container
// contains all necessary I/O addresses and resource assignments
// typically populated from BLASTER environment variable parsing
typedef struct {
    unsigned int base_port;         // base I/O port address (220h, 240h, 260h, 280h)
    unsigned char irq;              // interrupt request line (5, 7, 9, 10, 11)
    unsigned char dma_8bit;         // 8-bit DMA channel assignment (0, 1, 3)
    unsigned char dma_16bit;        // 16-bit DMA channel assignment (5, 6, 7) - SB16+ only
    sbr_version_t version;          // resolved hardware version
    unsigned char is_initialized;   // initialization completion flag
} sbr_config_t;

// audio playback state enumeration for operation tracking
// represents the current operational mode of the Sound Blaster
typedef enum {
    SBR_STATE_IDLE = 0,             // no active audio operations
    SBR_STATE_PLAYING,              // actively playing audio data
    SBR_STATE_PAUSED,               // playback temporarily suspended
    SBR_STATE_RECORDING             // actively recording audio input
} sbr_state_t;

// DMA buffer management container for audio data transfer
// manages the direct memory access buffer used for audio streaming
// handles physical memory addressing required for DMA operations
typedef struct {
    unsigned char far *buffer;      // far pointer to DMA-accessible buffer memory
    unsigned long physical_addr;    // calculated physical memory address for DMA controller
    unsigned int size;              // buffer size in bytes (typically 64KB max)
    unsigned char page;             // DMA page register value (upper address bits)
    unsigned int offset;            // offset within DMA page (lower address bits)
} sbr_dma_buffer_t;

// WAV file streaming state container for continuous audio playback
// manages chunked loading and playback of large audio files
// enables streaming beyond conventional memory limitations
typedef struct {
    void *wav;                      // pointer to source WAV file container (wav_t*)
    unsigned long buffer_size;      // size of streaming buffer in bytes
    unsigned long current_sample;   // current playback position in source file
    unsigned long chunk_size;       // size of individual streaming chunks in bytes
    unsigned long last_chunk_size;  // size of currently playing chunk for DMA completion detection
    unsigned char is_active;        // streaming operation active flag
    unsigned char auto_init_mode;   // DMA auto-initialize mode enabled flag
} sbr_stream_state_t;

// audio format specification container for playback configuration
// defines the technical parameters for audio data interpretation
typedef struct {
    unsigned int sample_rate;       // samples per second (Hz) - e.g., 44100, 22050, 11025
    unsigned char channels;         // channel count (1=mono, 2=stereo)
    unsigned char bits_per_sample;  // bit depth per sample (8, 16)
    unsigned int block_align;       // bytes per sample frame (channels * bits_per_sample / 8)
} sbr_format_t;

// Complete Sound Blaster device container for hardware management.
// Encapsulates all state, configuration, and operational data.
// Represents the single active Sound Blaster compatible device/session.
typedef struct {
    sbr_config_t config;             // hardware configuration and I/O assignments
    sbr_state_t state;               // current operational state
    sbr_stream_state_t stream_state; // streaming playback state and configuration
    sbr_format_t format;             // current audio format specifications
    
    // current playback tracking information
    unsigned long current_sample;    // current sample position in active playback
    unsigned long remaining_samples; // remaining samples in current operation
    unsigned char bits_per_sample;   // active bit depth (8, 16)
    unsigned char channels;          // active channel count (1=mono, 2=stereo)
    unsigned int sample_rate;        // active sample rate in Hz
    
    // interrupt handling for completion detection - one per library
    void (interrupt *sgl_old_irq_handler)(); // single-buffer streaming mode  
    void (interrupt *dbl_old_irq_handler)(); // double-buffer streaming mode
    unsigned char irq_occurred;     // interrupt occurrence flag for completion tracking
    
    // audio mixing and volume control state
    unsigned char master_volume;    // master output level (0-15 or 0-255 depending on hardware)
    unsigned char dac_volume;       // digital audio level (0-15 or 0-255)
    unsigned char fm_volume;        // FM synthesis level (0-15 or 0-255)
    
    // voice pool for multi-sound management (forward declaration to avoid circular dependency)
    void *voice_pool;               // pointer to sfx_voice_pool_t container
    
    // audio mixing pool for real-time multi-voice management (forward declaration)
    void *mxr_pool;                 // pointer to sfx_mxr_pool_t container
    
    // single-buffer streaming state (forward declaration to avoid circular dependency)
    void *sgl;                      // pointer to sfx_sgl_t container
    
    // double-buffer streaming state (forward declaration to avoid circular dependency)  
    void *dbl;                      // pointer to sfx_dbl_t container
} sbr_device_t;

// Sound Blaster device container shared by the audio stack
extern sbr_device_t sbr_device;

// core initialization and hardware detection functions

// auto-detect Sound Blaster device and configuration from BLASTER environment variable
// parameters:
//   config: pointer to configuration container to populate with detected settings
// returns: 1 on successful detection and parsing, 0 on failure
// note: requires BLASTER environment variable in format "A220 I5 D1 H5 P330 T6"
//       device version is resolved from the detected DSP version
int sbr_detect_device(sbr_config_t *config);

// initialize Sound Blaster device with specified configuration
// parameters:
//   config: pointer to valid configuration container with I/O addresses and settings
// returns: 1 on successful initialization, 0 on failure
// note: performs DSP reset and initial setup using a resolved device version
int sbr_initialize(const sbr_config_t *config);

// deinitialize Sound Blaster device
// note: higher-level SFX owners must be deinitialized first
void sbr_deinitialize(void);

// reset the DSP to known initial state
// returns: 1 on successful reset with proper DSP response, 0 on timeout/failure
// note: sends reset pulse and waits for 0xAA acknowledgment from DSP
int sbr_reset_dsp(void);

// query DSP version information for capability detection
// returns: version number with high byte=major, low byte=minor (0x0405 = v4.05)
// note: returns 0 on communication failure or timeout
unsigned int sbr_get_dsp_version(void);

// core hardware communication utilities

// send command or data byte to DSP with timeout protection
// parameters:
//   data: 8-bit command code or data value to transmit
// returns: 1 on successful transmission, 0 on timeout (DSP not ready)
int sbr_dsp_write(unsigned char data);

// receive data byte from DSP with timeout protection
// returns: received 8-bit data value, or -1 on timeout (no data available)
int sbr_dsp_read(void);

// write value to mixer register (Sound Blaster Pro and later)
// parameters:
//   reg: mixer register address (see SBR_MIX_* constants)
//   value: 8-bit value to write to specified register
void sbr_mixer_write(unsigned char reg, unsigned char value);

// read value from mixer register (Sound Blaster Pro and later)
// parameters:
//   reg: mixer register address to read from
// returns: current 8-bit value of specified mixer register
unsigned char sbr_mixer_read(unsigned char reg);

#endif
