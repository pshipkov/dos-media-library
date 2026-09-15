#include <conio.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#include "sbr.h"

// DSP command constants for Sound Blaster communication (internal implementation details)
// these commands control various aspects of DSP operation and audio processing
#define SBR_CMD_GET_VERSION      0xE1    // query DSP version information
#define SBR_CMD_SPEAKER_ON       0xD1    // enable DAC speaker output
#define SBR_CMD_SPEAKER_OFF      0xD3    // disable DAC speaker output

sbr_device_t sbr_device;

static int _sbr_dsp_write(unsigned int base_port, unsigned char data) {
    unsigned int timeout = 65535;
    unsigned int port = base_port + SBR_DSP_WRITE_CMD;

    // wait for DSP write buffer to become ready (bit 7 clear = ready)
    while (timeout > 0 && (inp(port) & 0x80)) timeout--;

    if (timeout == 0) {
        LAST_ERROR = "DSP write timeout";
        return 0;
    }

    // transmit data byte to DSP command/data port
    outp(port, data);
    return 1;
}

static int _sbr_dsp_read(unsigned int base_port) {
    unsigned int timeout = 65535;
    unsigned int read_port = base_port + SBR_DSP_READ_STAT;
    unsigned int data_port = base_port + SBR_DSP_READ_DATA;

    // wait for DSP read buffer to have data available (bit 7 set = data ready)
    while (timeout > 0 && !(inp(read_port) & 0x80)) timeout--;

    if (timeout == 0) {
        LAST_ERROR = "DSP read timeout";
        return -1;
    }

    // retrieve data byte from DSP data port
    return inp(data_port);
}

static int _sbr_reset_dsp(unsigned int base_port) {
    unsigned int reset_port = base_port + SBR_DSP_RESET;
    int response;

    // send reset pulse to DSP (high then low transition)
    outp(reset_port, 1);

    // wait minimum 3 microseconds for reset pulse width
    {
        volatile int delay;
        for (delay = 0; delay < 100; delay++);
    }

    // complete reset cycle by clearing reset line
    outp(reset_port, 0);

    // wait for DSP ready acknowledgment (should return 0xAA)
    response = _sbr_dsp_read(base_port);
    if (response != 0xAA) {
        LAST_ERROR = "DSP reset failed - no ready response";
        return 0;
    }

    return 1;
}

static unsigned int _sbr_get_dsp_version(unsigned int base_port) {
    int major, minor;

    // send version query command to DSP
    if (!_sbr_dsp_write(base_port, SBR_CMD_GET_VERSION)) {
        return 0;
    }

    // read major version byte
    major = _sbr_dsp_read(base_port);
    if (major < 0) {
        return 0;
    }

    // read minor version byte
    minor = _sbr_dsp_read(base_port);
    if (minor < 0) {
        return 0;
    }

    // combine into 16-bit version number (major.minor)
    return (unsigned int)((major << 8) | minor);
}

static unsigned int _sbr_disable_interrupts(void) {
    unsigned int flags;

    asm {
        pushf
        pop ax
        mov flags, ax
    }
    disable();
    return flags;
}

static void _sbr_restore_interrupts(unsigned int flags) {
    if (flags & 0x0200U) {
        enable();
    }
}

static void _sbr_mixer_write(unsigned char reg, unsigned char value) {
    unsigned int addr_port = sbr_device.config.base_port + SBR_MIXER_ADDR;
    unsigned int data_port = sbr_device.config.base_port + SBR_MIXER_DATA;
    unsigned int flags;

    // The mixer selector/data pair is shared with SB16 IRQ-source reads.
    // Keep the complete transaction atomic so an IRQ cannot redirect it.
    flags = _sbr_disable_interrupts();
    outp(addr_port, reg);
    outp(data_port, value);
    _sbr_restore_interrupts(flags);
}

static unsigned char _sbr_mixer_read(unsigned char reg) {
    unsigned int addr_port = sbr_device.config.base_port + SBR_MIXER_ADDR;
    unsigned int data_port = sbr_device.config.base_port + SBR_MIXER_DATA;
    unsigned int flags;
    unsigned char value;

    flags = _sbr_disable_interrupts();
    outp(addr_port, reg);
    value = inp(data_port);
    _sbr_restore_interrupts(flags);
    return value;
}


// Auto-detect Sound Blaster device settings from BLASTER environment variable
// where A=address, I=IRQ, D=8-bit DMA, H=16-bit DMA, P=MPU-401, T=type.
// Hardware version is derived here from the detected DSP version. The BLASTER
// T field is treated only as an informational hint and is ignored.
int sbr_detect_device(sbr_config_t *config) {
    char *blaster_env;
    char *str, *token;
    int found_address = 0, found_irq = 0, found_dma = 0;
    unsigned int dsp_version;
    int i;

    if (!config) {
        LAST_ERROR = "Invalid config pointer";
        return 0;
    }

    // retrieve BLASTER environment variable from DOS environment
    blaster_env = getenv("BLASTER");
    if (!blaster_env) {
        LAST_ERROR = "BLASTER environment variable not found";
        return 0;
    }

    // set reasonable defaults for optional parameters
    config->base_port = 0x220;      // most common Sound Blaster address
    config->irq = 5;                // most common IRQ assignment
    config->dma_8bit = 1;           // most common 8-bit DMA channel
    config->dma_16bit = 5;          // most common 16-bit DMA channel
    config->version = SBR_VERSION_UNKNOWN;

    // create working copy of string for tokenization
    str = malloc(strlen(blaster_env) + 1);
    if (!str) {
        LAST_ERROR = "Failed to allocate BLASTER parsing buffer";
        return 0;
    }
    strcpy(str, blaster_env);

    // parse the BLASTER string and populate configuration container
    token = strtok(str, " \t");
    while (token) {
        switch (toupper(token[0])) {
            case 'A':  // base I/O address in hexadecimal
                sscanf(token + 1, "%x", &config->base_port);
                found_address = 1;
                break;

            case 'I':  // interrupt request line number
                config->irq = atoi(token + 1);
                found_irq = 1;
                break;

            case 'D':  // 8-bit DMA channel assignment
                config->dma_8bit = atoi(token + 1);
                found_dma = 1;
                break;

            case 'H':  // 16-bit DMA channel assignment (SB16+ only)
                config->dma_16bit = atoi(token + 1);
                break;

            case 'T':  // Sound Blaster version is derived from the DSP probe below
                break;
        }
        token = strtok(NULL, " \t");
    }

    free(str);

    if (!(found_address && found_irq && found_dma)) {
        LAST_ERROR = "Failed to parse BLASTER environment variable";
        return 0;
    }

    // probe the DSP directly to derive the normalized device version
    
    for (i = 0; i < 3; i++) {
        if (!_sbr_reset_dsp(config->base_port)) {
            return 0;
        }
    }

    {
        volatile int delay;
        for (delay = 0; delay < 10000; delay++);
    }

    dsp_version = _sbr_get_dsp_version(config->base_port);
    if (dsp_version == 0) {
        LAST_ERROR = "Failed to get DSP version";
        return 0;
    }

    switch (dsp_version >> 8) {
        case 1:
            config->version = SBR_VERSION_1;
            break;
        case 2:
            // DSP 2.00 lacks the high-speed commands used by the SB2 path.
            config->version = ((dsp_version & 0xFF) == 0) ?
                              SBR_VERSION_1 : SBR_VERSION_2;
            break;
        case 3:
            config->version = ((dsp_version & 0xFF) == 0) ?
                              SBR_VERSION_PRO : SBR_VERSION_PRO_2;
            break;
        case 4:
            config->version = SBR_VERSION_16;
            break;
        default:
            config->version = SBR_VERSION_UNKNOWN;
            break;
    }

    if (config->version == SBR_VERSION_UNKNOWN) {
        LAST_ERROR = "Unsupported or unrecognized DSP version";
        return 0;
    }

    config->is_initialized = 0;
    return 1;
}

int sbr_initialize(const sbr_config_t *config) {
    int i;

    if (!config) {
        LAST_ERROR = "Invalid configuration";
        return 0;
    }

    if (sbr_device.config.is_initialized || sbr_device.sgl ||
        sbr_device.dbl || sbr_device.mxr_pool || sbr_device.voice_pool) {
        sbr_deinitialize();
        if (sbr_device.config.is_initialized || sbr_device.sgl ||
            sbr_device.dbl || sbr_device.mxr_pool || sbr_device.voice_pool) {
            LAST_ERROR = "Cannot reinitialize Sound Blaster while an audio owner is attached";
            return 0;
        }
    } else {
        memset(&sbr_device, 0, sizeof(sbr_device));
    }

    // initialize global device container to clean state
    sbr_device.config = *config;
    sbr_device.state = SBR_STATE_IDLE;

    if (sbr_device.config.version == SBR_VERSION_UNKNOWN) {
        LAST_ERROR = "Unsupported or unrecognized Sound Blaster device";
        memset(&sbr_device, 0, sizeof(sbr_device));
        return 0;
    }

    // comprehensive DSP reset sequence to eliminate all previous state
    // perform multiple reset cycles to ensure complete cleanup
    for (i = 0; i < 3; i++) {
        if (!_sbr_reset_dsp(sbr_device.config.base_port)) {
            memset(&sbr_device, 0, sizeof(sbr_device));
            return 0;
        }
    }

    // wait for DSP stability after reset
    {
        volatile int delay;
        for (delay = 0; delay < 10000; delay++);
    }

    // reset DMA controller to safe state
    // clear any previous DMA programming that might interfere
    disable();

    // reset 8-bit DMA controller
    outp(0x0A, 0x04 | (config->dma_8bit & 3));    // mask channel
    outp(0x0C, 0);                                // clear flip-flop
    outp(0x0B, 0x40 | (config->dma_8bit & 3));    // set to demand mode
    outp(0x0A, config->dma_8bit & 3);             // unmask channel

    // reset 16-bit DMA only for SB16 class hardware, as older cards may still
    // have an H field in BLASTER, but they cannot use the AT 16-bit DMA controller
    if (config->version >= SBR_VERSION_16 &&
        config->dma_16bit >= 4 && config->dma_16bit <= 7) {
        outp(0xD4, 0x04 | ((config->dma_16bit - 4) & 3));  // mask channel
        outp(0xD8, 0);                                     // clear flip-flop
        outp(0xD6, 0x40 | ((config->dma_16bit - 4) & 3));  // set to demand mode
        outp(0xD4, (config->dma_16bit - 4) & 3);           // unmask channel
    }

    enable();

    // ensure interrupt handlers are at default state
    // this prevents interference from previous playback modes
    // the actual handlers will be installed by individual playback modes

    // enable DSP speaker output for audio playback
    _sbr_dsp_write(sbr_device.config.base_port, SBR_CMD_SPEAKER_ON);

    // configure mixer if available (Sound Blaster Pro and later)
    if (sbr_device.config.version >= SBR_VERSION_PRO) {
        _sbr_mixer_write(SBR_MIX_RESET, 0);
        // set default mixer volumes to maximum for initial setup
        sbr_device.master_volume = 0xFF; // full volume
        sbr_device.dac_volume = 0xFF;
        sbr_device.fm_volume = 0xFF;
    } else {
        // for older cards without mixer, maintain volume state variables
        sbr_device.master_volume = 0xFF; // full volume
        sbr_device.dac_volume = 0xFF;
        sbr_device.fm_volume = 0xFF;
    }

    // ensure all device fields are in known clean state
    sbr_device.current_sample = 0;
    sbr_device.remaining_samples = 0;
    sbr_device.bits_per_sample = 0;
    sbr_device.channels = 0;
    sbr_device.sample_rate = 0;
    sbr_device.irq_occurred = 0;

    sbr_device.sgl_old_irq_handler = NULL;
    sbr_device.dbl_old_irq_handler = NULL;
    sbr_device.voice_pool = NULL;
    sbr_device.dbl = NULL;

    // initialize all stream_state fields to clean state
    sbr_device.stream_state.wav = NULL;
    sbr_device.stream_state.buffer_size = 0;
    sbr_device.stream_state.current_sample = 0;
    sbr_device.stream_state.chunk_size = 0;
    sbr_device.stream_state.last_chunk_size = 0;
    sbr_device.stream_state.is_active = 0;
    sbr_device.stream_state.auto_init_mode = 0;

    // initialize playback mode pointers
    sbr_device.sgl = NULL;
    sbr_device.dbl = NULL;

    // clear format state
    sbr_device.format.sample_rate = 0;
    sbr_device.format.channels = 0;
    sbr_device.format.bits_per_sample = 0;
    sbr_device.format.block_align = 0;

    sbr_device.config.is_initialized = 1;
    return 1;
}

void sbr_deinitialize(void) {
    // SBR cannot free higher-level objects without creating hard linker
    // dependencies on every playback backend. Refuse core-first teardown so
    // their DMA buffers and handlers remain reachable for their owner cleanup.
    if (sbr_device.sgl || sbr_device.dbl || sbr_device.mxr_pool ||
        sbr_device.voice_pool) {
        LAST_ERROR = "Deinitialize the active audio owner before Sound Blaster core";
        return;
    }

    if (!sbr_device.config.is_initialized) {
        memset(&sbr_device, 0, sizeof(sbr_device));
        return;
    }

    if (sbr_device.config.version == SBR_VERSION_UNKNOWN) {
        memset(&sbr_device, 0, sizeof(sbr_device));
        return;
    }

    // stop any active playback operations before shutdown
    if (sbr_device.state == SBR_STATE_PLAYING || sbr_device.state == SBR_STATE_PAUSED) {
        // exit auto-initialize mode if currently active, using the width-correct
        // command (0xD9 for a 16-bit SB16 stream, 0xDA otherwise) so a 16-bit
        // auto-init transfer is actually stopped
        _sbr_dsp_write(sbr_device.config.base_port,
                       (sbr_device.bits_per_sample == 16 &&
                        sbr_device.config.version >= SBR_VERSION_16) ? 0xD9 : 0xDA);
        sbr_device.state = SBR_STATE_IDLE;
        sbr_device.irq_occurred = 0;
    }

    // clean up streaming mode resources
    sbr_device.stream_state.is_active = 0;
    sbr_device.stream_state.wav = NULL;
    sbr_device.stream_state.buffer_size = 0;
    sbr_device.stream_state.current_sample = 0;
    sbr_device.stream_state.chunk_size = 0;
    sbr_device.stream_state.last_chunk_size = 0;
    sbr_device.stream_state.auto_init_mode = 0;

    // disable DSP speaker output for clean shutdown
    _sbr_dsp_write(sbr_device.config.base_port, SBR_CMD_SPEAKER_OFF);

    memset(&sbr_device, 0, sizeof(sbr_device));
}

int sbr_dsp_write(unsigned char data) {
    if (!sbr_device.config.is_initialized ||
        sbr_device.config.version == SBR_VERSION_UNKNOWN) {
        LAST_ERROR = "Sound Blaster device not initialized";
        return 0;
    }

    return _sbr_dsp_write(sbr_device.config.base_port, data);
}

int sbr_dsp_read(void) {
    if (!sbr_device.config.is_initialized ||
        sbr_device.config.version == SBR_VERSION_UNKNOWN) {
        LAST_ERROR = "Sound Blaster device not initialized";
        return -1;
    }

    return _sbr_dsp_read(sbr_device.config.base_port);
}

int sbr_reset_dsp(void) {
    if (!sbr_device.config.is_initialized ||
        sbr_device.config.version == SBR_VERSION_UNKNOWN) {
        LAST_ERROR = "Sound Blaster device not initialized";
        return 0;
    }

    return _sbr_reset_dsp(sbr_device.config.base_port);
}

unsigned int sbr_get_dsp_version(void) {
    if (!sbr_device.config.is_initialized ||
        sbr_device.config.version == SBR_VERSION_UNKNOWN) {
        LAST_ERROR = "Sound Blaster device not initialized";
        return 0;
    }

    return _sbr_get_dsp_version(sbr_device.config.base_port);
}

void sbr_mixer_write(unsigned char reg, unsigned char value) {
    if (!sbr_device.config.is_initialized ||
        sbr_device.config.version < SBR_VERSION_PRO) {
        LAST_ERROR = "Sound Blaster mixer not available";
        return;
    }

    _sbr_mixer_write(reg, value);
}

unsigned char sbr_mixer_read(unsigned char reg) {
    if (!sbr_device.config.is_initialized ||
        sbr_device.config.version < SBR_VERSION_PRO) {
        LAST_ERROR = "Sound Blaster mixer not available";
        return 0;
    }

    return _sbr_mixer_read(reg);
}
