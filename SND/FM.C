#include <conio.h>
#include <dos.h>

#include "cmn.h"
#include "sbr.h"
#include "fm.h"

// OPL chip hardware interface ports (Sound Blaster compatible addressing).
// OPL2-compatible FM is aliased at base+8, while OPL3 exposes the full
// primary/secondary register bank window at base+0 to base+3.
#define FM_ADDR         0x08     // OPL address port (base + 0x08) - write-only
#define FM_BANK_SELECT  0x100    // logical register flag for OPL3 secondary bank

#define FM_OPL2_CHANNELS 9
#define FM_OPL3_CHANNELS 18
#define FM_MAX_CHANNELS 18

// AdLib programming guide delays, implemented as status-port reads so their
// duration follows the I/O bus rather than CPU instruction speed.
#define FM_ADDRESS_DELAY_READS   6u
#define FM_DATA_DELAY_READS     36u
#define FM_TIMER_DELAY_READS    (FM_DATA_DELAY_READS * 4u)

// MIDI note to OPL frequency conversion lookup table.
// F-number values for the chromatic scale starting from C, pre-calculated
// for octave 4 and scaled by the block (octave) register at runtime.
static const unsigned int _FM_FREQ_TABLE[12] = {
    0x156, 0x16B, 0x181, 0x198, 0x1B0, 0x1CA,  // C, C#, D, D#, E, F
    0x1E5, 0x202, 0x220, 0x241, 0x263, 0x287   // F#, G, G#, A, A#, B
};

// OPL operator register mapping for 9 FM channels (per bank on OPL3).
// Each channel uses 2 operators: [0]=modulator, [1]=carrier.
static const int _FM_OPL_CHANNEL_MAP[9][2] = {
    {0, 3}, {1, 4}, {2, 5},           // channels 0-2 (operators 0-5)
    {8, 11}, {9, 12}, {10, 13},       // channels 3-5 (operators 8-13)
    {16, 19}, {17, 20}, {18, 21}      // channels 6-8 (operators 16-21)
};

// detected OPL chip type
typedef enum {
    FM_CHIP_NONE = 0,
    FM_CHIP_OPL2 = 1,
    FM_CHIP_OPL3 = 2
} fm_chip_t;

// OPL operator offsets used by the 9 two-operator channels (18 operators total).
// OPL register addressing has "holes" (6-7, 14-15), so a simple 0..17 loop is incorrect.
static const unsigned char _OPERATOR_OFFSETS[18] = {
    0, 1, 2, 3, 4, 5,
    8, 9, 10, 11, 12, 13,
    16, 17, 18, 19, 20, 21
};

// MIDI velocity (0-127) to OPL TL attenuation (0-63), perceptually logarithmic.
// Computed as TL ~= 8 * log2(127 / v), with v=0 forced to full attenuation.
// OPL TL is ~0.75 dB per step; MIDI velocity is roughly perceptual loudness.
static const unsigned char _VELOCITY_TO_ATTENUATION[128] = {
    63, 56, 48, 43, 40, 37, 35, 33, 32, 31,
    29, 28, 27, 26, 25, 25, 24, 23, 23, 22,
    21, 21, 20, 20, 19, 19, 18, 18, 17, 17,
    17, 16, 16, 16, 15, 15, 15, 14, 14, 14,
    13, 13, 13, 12, 12, 12, 12, 11, 11, 11,
    11, 11, 10, 10, 10, 10,  9,  9,  9,  9,
     9,  8,  8,  8,  8,  8,  8,  7,  7,  7,
     7,  7,  7,  6,  6,  6,  6,  6,  6,  5,
     5,  5,  5,  5,  5,  5,  5,  4,  4,  4,
     4,  4,  4,  4,  3,  3,  3,  3,  3,  3,
     3,  3,  3,  2,  2,  2,  2,  2,  2,  2,
     2,  2,  1,  1,  1,  1,  1,  1,  1,  1,
     1,  1,  0,  0,  0,  0,  0,  0
};

typedef struct {
    unsigned char initialized;
    fm_chip_t chip;
    unsigned char channel_count;
    unsigned int base_port;
} fm_state_t;

static fm_state_t _fm_state = {0, FM_CHIP_NONE, 0, 0};

// Per-channel cached state. The carrier TL register at runtime is composed as:
//   TL = base_TL + velocity_atten + channel_atten   (clamped to 63)
// where base_TL comes from the loaded instrument and the two attenuations are
// updated independently by fm_note_on() (velocity) and fm_set_channel_volume()
// (channel/external gain). This separation keeps note velocity and channel
// fader from clobbering each other, which the previous single-write design did.
static unsigned char _base_mod_scale[FM_MAX_CHANNELS] = {0};
static unsigned char _base_car_scale[FM_MAX_CHANNELS] = {0};
static unsigned char _last_b0[FM_MAX_CHANNELS] = {0};
static unsigned char _feedback[FM_MAX_CHANNELS] = {0};
static unsigned char _pan[FM_MAX_CHANNELS] = {0};
static unsigned char _channel_velocity_atten[FM_MAX_CHANNELS] = {0};
static unsigned char _channel_atten[FM_MAX_CHANNELS] = {0};

static void _opl_delay_reads(unsigned int status_port, unsigned int count) {
    unsigned int i;

    for (i = 0; i < count; i++) {
        (void)inp(status_port);
    }
}

static void _opl_delay_address(unsigned int status_port) {
    _opl_delay_reads(status_port, FM_ADDRESS_DELAY_READS);
}

static void _opl_delay_data(unsigned int status_port) {
    _opl_delay_reads(status_port, FM_DATA_DELAY_READS);
}

static void _opl_delay_detection(unsigned int status_port) {
    // four documented 23 us data-write waits exceed the timer probe's
    // required 80 us interval without depending on processor speed
    _opl_delay_reads(status_port, FM_TIMER_DELAY_READS);
}

// OPL register write with a 16-bit logical register number. Bit 8 selects
// OPL3 bank 1, so 0x105 writes register 0x05 through base+2/base+3.
static void _opl_write_raw(unsigned int base_port, unsigned int reg, unsigned char value) {
    unsigned int fm_addr;
    unsigned int fm_data;

    if (reg & FM_BANK_SELECT) {
        fm_addr = base_port + 2;
        fm_data = base_port + 3;
    } else {
        fm_addr = base_port;
        fm_data = base_port + 1;
    }

    outp(fm_addr, (unsigned char)(reg & 0xFF));
    _opl_delay_address(base_port);
    outp(fm_data, value);
    _opl_delay_data(base_port);
}

static void _opl_write(unsigned int reg, unsigned char value) {
    _opl_write_raw(_fm_state.base_port, reg, value);
}

static unsigned char _opl_read_status_raw(unsigned int base_port) {
    return (unsigned char)inp(base_port);
}

static unsigned int _channel_bank(unsigned char channel) {
    return (channel >= FM_OPL2_CHANNELS) ? FM_BANK_SELECT : 0;
}

static unsigned char _channel_local(unsigned char channel) {
    return (unsigned char)(channel % FM_OPL2_CHANNELS);
}

static unsigned char _pan_bits(unsigned char channel) {
    unsigned char pan = _pan[channel];

    if (_fm_state.chip != FM_CHIP_OPL3) {
        return 0;
    }

    if (pan < 43) return 0x10;  // left speaker
    if (pan > 84) return 0x20;  // right speaker
    return 0x30;                // center
}

static int _fm_is_ready(void) {
    return sbr_device.config.is_initialized &&
           sbr_device.config.version != SBR_VERSION_UNKNOWN &&
           _fm_state.initialized &&
           _fm_state.chip != FM_CHIP_NONE;
}

// Compose carrier TL from instrument base + velocity attenuation + channel
// attenuation, then write it. Called from fm_load_instrument, fm_note_on, and
// fm_set_channel_volume so each contributes independently to total loudness.
static void _apply_carrier_tl(unsigned char channel) {
    unsigned int reg_base;
    unsigned char local;
    int car_offset;
    unsigned char base_scale, base_ksl, base_tl;
    unsigned int total;

    reg_base = _channel_bank(channel);
    local = _channel_local(channel);
    car_offset = _FM_OPL_CHANNEL_MAP[local][1];

    base_scale = _base_car_scale[channel];
    base_ksl = base_scale & 0xC0;
    base_tl = base_scale & 0x3F;

    total = (unsigned int)base_tl
          + (unsigned int)_channel_velocity_atten[channel]
          + (unsigned int)_channel_atten[channel];
    if (total > 63) total = 63;

    _opl_write(reg_base + 0x40 + car_offset,
               (unsigned char)(base_ksl | ((unsigned char)total & 0x3F)));
}

// Ensure the SB Pro / SB Pro 2 mixer routes both speakers. Only the stereo
// bit is OR'd in, never cleared, to minimize interference with PCM streaming
// modules that also write this register based on their own channel count.
// PCM modules can still clear the bit when configured for mono, so if FM panning
// is needed afterwards, fm_initialize() must be called again.
static void _fm_configure_stereo_output(void) {
    if (sbr_device.config.version == SBR_VERSION_PRO ||
        sbr_device.config.version == SBR_VERSION_PRO_2) {
        unsigned char mixer_value = sbr_mixer_read(SBR_MIX_OUTPUT_SWITCH);
        sbr_mixer_write(SBR_MIX_OUTPUT_SWITCH, (unsigned char)(mixer_value | 0x02));
    }
}

// OPL2 timer-based detection.
// Verifies presence of an OPL-compatible FM block at the given port
static int _detect_opl2(unsigned int base_port) {
    unsigned char status1;
    unsigned char status2;

    _opl_write_raw(base_port, 0x04, 0x60); // mask both timers
    _opl_write_raw(base_port, 0x04, 0x80); // reset timer flags
    status1 = (unsigned char)(_opl_read_status_raw(base_port) & 0xE0);

    _opl_write_raw(base_port, 0x02, 0xFF); // load Timer 1 with 0xFF
    _opl_write_raw(base_port, 0x04, 0x21); // unmask & start Timer 1
    _opl_delay_detection(base_port);
    status2 = (unsigned char)(_opl_read_status_raw(base_port) & 0xE0);

    _opl_write_raw(base_port, 0x04, 0x60);
    _opl_write_raw(base_port, 0x04, 0x80);

    return status1 == 0x00 && status2 == 0xC0;
}

// OPL3 chip detection. After resetting the timers, the YMF262/289 reports
// status bits 1 and 2 (mask 0x06) as zero. On OPL2 those bits are undefined
// and typically read non-zero.
static int _detect_opl3(unsigned int base_port) {
    unsigned char status;

    _opl_write_raw(base_port, 0x04, 0x60);
    _opl_write_raw(base_port, 0x04, 0x80);
    status = _opl_read_status_raw(base_port);
    return (status & 0x06) == 0;
}

static void _fm_reset_hardware(void) {
    int i, bank;

    if (_fm_state.chip == FM_CHIP_OPL3) {
        _opl_write(0x105, 0x01); // enable OPL3 extensions
        _opl_write(0x104, 0x00); // disable all 4-operator pairs
    }

    // immediately silence all channels by turning off key bits
    for (i = 0; i < _fm_state.channel_count; i++) {
        unsigned int reg_base = _channel_bank((unsigned char)i);
        unsigned char local = _channel_local((unsigned char)i);

        _opl_write(reg_base + 0xB0 + local, 0x00);
        _last_b0[i] = 0;
    }

    // reset operator settings in every active register bank
    for (bank = 0; bank < (_fm_state.chip == FM_CHIP_OPL3 ? 2 : 1); bank++) {
        unsigned int reg_base = bank ? FM_BANK_SELECT : 0;

        for (i = 0; i < 18; i++) {
            int offset = _OPERATOR_OFFSETS[i];

            _opl_write(reg_base + 0x20 + offset, 0x00);
            _opl_write(reg_base + 0x40 + offset, 0x3F);
            _opl_write(reg_base + 0x60 + offset, 0xFF);
            _opl_write(reg_base + 0x80 + offset, 0xFF);
            _opl_write(reg_base + 0xE0 + offset, 0x00);
        }

        for (i = 0; i < FM_OPL2_CHANNELS; i++) {
            _opl_write(reg_base + 0xA0 + i, 0x00);
            _opl_write(reg_base + 0xB0 + i, 0x00);
            _opl_write(reg_base + 0xC0 + i,
                       _fm_state.chip == FM_CHIP_OPL3 ? 0x30 : 0x00);
        }
    }

    // enable OPL2 waveform selection capability and disable rhythm mode
    _opl_write(0x01, 0x20);
    _opl_write(0xBD, 0x00);

    // clear any pending timer conditions
    _opl_write(0x04, 0x60);
    _opl_write(0x04, 0x80);

    for (i = 0; i < FM_MAX_CHANNELS; i++) {
        _base_mod_scale[i] = 0x3F;
        _base_car_scale[i] = 0x3F;
        _feedback[i] = 0;
        _pan[i] = 64;
        _channel_velocity_atten[i] = 0;
        _channel_atten[i] = 0;
    }
}

int fm_initialize(void) {
    unsigned int legacy_base_port;
    unsigned int opl3_base_port;
    int opl2_at_legacy;

    if (!sbr_device.config.is_initialized ||
        sbr_device.config.version == SBR_VERSION_UNKNOWN) {
        LAST_ERROR = "Sound Blaster device not initialized";
        return 0;
    }

    legacy_base_port = sbr_device.config.base_port + FM_ADDR;
    opl3_base_port = sbr_device.config.base_port;
    opl2_at_legacy = _detect_opl2(legacy_base_port);

    if (!opl2_at_legacy) {
        LAST_ERROR = "OPL-compatible FM chip not detected";
        _fm_state.initialized = 0;
        _fm_state.chip = FM_CHIP_NONE;
        _fm_state.channel_count = 0;
        _fm_state.base_port = 0;
        return 0;
    }

    // Probe the OPL3 register window. SB Pro v1 also has FM at base+0..3
    // (twin OPL2), so OPL2 timer detection alone is not sufficient. The
    // OPL3 status-bit check distinguishes a true YMF262/289 from twin OPL2.
    if (_detect_opl2(opl3_base_port) && _detect_opl3(opl3_base_port)) {
        _fm_state.base_port = opl3_base_port;
        _fm_state.chip = FM_CHIP_OPL3;
    } else {
        _fm_state.base_port = legacy_base_port;
        _fm_state.chip = FM_CHIP_OPL2;
    }

    _fm_state.channel_count = (_fm_state.chip == FM_CHIP_OPL3) ?
                              FM_OPL3_CHANNELS : FM_OPL2_CHANNELS;
    _fm_state.initialized = 1;

    _fm_configure_stereo_output();
    _fm_reset_hardware();
    return 1;
}

void fm_deinitialize(void) {
    int i;

    if (!_fm_is_ready()) {
        _fm_state.initialized = 0;
        _fm_state.chip = FM_CHIP_NONE;
        _fm_state.channel_count = 0;
        _fm_state.base_port = 0;
        return;
    }

    for (i = 0; i < _fm_state.channel_count; i++) {
        fm_note_off((unsigned char)i);
    }

    _fm_reset_hardware();

    if (_fm_state.chip == FM_CHIP_OPL3) {
        _opl_write(0x104, 0x00);
        _opl_write(0x105, 0x00); // return to OPL2-compatible mode
    }

    _fm_state.initialized = 0;
    _fm_state.chip = FM_CHIP_NONE;
    _fm_state.channel_count = 0;
    _fm_state.base_port = 0;
}

void fm_get_info(fm_info_t *info) {
    int ready;

    if (!info) {
        return;
    }

    ready = _fm_is_ready();
    info->is_initialized = ready ? 1 : 0;
    info->is_opl3 = (_fm_state.chip == FM_CHIP_OPL3) ? 1 : 0;
    info->channel_count = _fm_state.channel_count;
    info->status = ready ? _opl_read_status_raw(_fm_state.base_port) : 0;
}

void fm_reset(void) {
    if (!_fm_is_ready()) {
        return;
    }
    _fm_reset_hardware();
}

void fm_load_instrument(unsigned char channel, const fm_instrument_t *instrument) {
    int mod_offset, car_offset;
    unsigned int reg_base;
    unsigned char local;
    unsigned char mod_volume, car_volume;

    if (!_fm_is_ready() ||
        !instrument ||
        channel >= _fm_state.channel_count) {
        LAST_ERROR = "Invalid parameters for instrument loading";
        return;
    }

    reg_base = _channel_bank(channel);
    local = _channel_local(channel);

    mod_offset = _FM_OPL_CHANNEL_MAP[local][0];
    car_offset = _FM_OPL_CHANNEL_MAP[local][1];

    _opl_write(reg_base + 0x20 + mod_offset, instrument->mod_char);

    // Normalize modulator attenuation. TL is inverted volume, values above
    // 0x30 are clamped to keep loaded SBI/IBK/CMF patches audible.
    mod_volume = instrument->mod_scale;
    if ((mod_volume & 0x3F) > 0x30) {
        mod_volume = (mod_volume & 0xC0) | 0x20;
    }
    _opl_write(reg_base + 0x40 + mod_offset, mod_volume);
    _base_mod_scale[channel] = mod_volume;

    _opl_write(reg_base + 0x60 + mod_offset, instrument->mod_attack);
    _opl_write(reg_base + 0x80 + mod_offset, instrument->mod_sustain);
    _opl_write(reg_base + 0xE0 + mod_offset,
               (unsigned char)(instrument->mod_wavesel & (_fm_state.chip == FM_CHIP_OPL3 ? 0x07 : 0x03)));

    _opl_write(reg_base + 0x20 + car_offset, instrument->car_char);

    car_volume = instrument->car_scale;
    if ((car_volume & 0x3F) > 0x30) {
        car_volume = (car_volume & 0xC0) | 0x15;
    }
    _base_car_scale[channel] = car_volume;
    _apply_carrier_tl(channel);

    _opl_write(reg_base + 0x60 + car_offset, instrument->car_attack);
    _opl_write(reg_base + 0x80 + car_offset, instrument->car_sustain);
    _opl_write(reg_base + 0xE0 + car_offset,
               (unsigned char)(instrument->car_wavesel & (_fm_state.chip == FM_CHIP_OPL3 ? 0x07 : 0x03)));

    _feedback[channel] = (unsigned char)(instrument->feedback & 0x0F);
    _opl_write(reg_base + 0xC0 + local,
               (unsigned char)(_feedback[channel] | _pan_bits(channel)));
}

void fm_note_on(unsigned char channel, unsigned char note, unsigned char velocity) {
    unsigned int frequency;
    unsigned int reg_base;
    unsigned char octave, f_num_low, f_num_high;
    unsigned char local;
    int octave_i;
    unsigned char b0_value;

    if (!_fm_is_ready() ||
        channel >= _fm_state.channel_count ||
        note > 127) {
        return;
    }

    if (velocity > 127) velocity = 127;

    reg_base = _channel_bank(channel);
    local = _channel_local(channel);

    _channel_velocity_atten[channel] = _VELOCITY_TO_ATTENUATION[velocity];
    _apply_carrier_tl(channel);

    frequency = _FM_FREQ_TABLE[note % 12];
    octave_i = ((int)(note / 12)) - 1;
    if (octave_i < 0) octave_i = 0;
    if (octave_i > 7) octave_i = 7;
    octave = (unsigned char)octave_i;

    f_num_low = (unsigned char)(frequency & 0xFF);
    f_num_high = (unsigned char)((frequency >> 8) & 0x03);

    _opl_write(reg_base + 0xA0 + local, f_num_low);
    b0_value = (unsigned char)((1 << 5) | (octave << 2) | f_num_high);
    _last_b0[channel] = b0_value;
    _opl_write(reg_base + 0xB0 + local, b0_value);
}

void fm_note_off(unsigned char channel) {
    unsigned int reg_base;
    unsigned char local;
    unsigned char b0_value;

    if (!_fm_is_ready() ||
        channel >= _fm_state.channel_count) {
        return;
    }

    reg_base = _channel_bank(channel);
    local = _channel_local(channel);

    b0_value = (unsigned char)(_last_b0[channel] & ~(1 << 5));
    _last_b0[channel] = b0_value;
    _opl_write(reg_base + 0xB0 + local, b0_value);
}

void fm_set_channel_volume(unsigned char channel, unsigned char volume) {
    if (!_fm_is_ready() ||
        channel >= _fm_state.channel_count) {
        return;
    }

    if (volume > 127) volume = 127;

    _channel_atten[channel] = _VELOCITY_TO_ATTENUATION[volume];
    _apply_carrier_tl(channel);
}

void fm_set_channel_pan(unsigned char channel, unsigned char pan) {
    unsigned int reg_base;
    unsigned char local;

    if (!_fm_is_ready() ||
        channel >= _fm_state.channel_count) {
        return;
    }

    _pan[channel] = pan;

    if (_fm_state.chip != FM_CHIP_OPL3) {
        return;
    }

    reg_base = _channel_bank(channel);
    local = _channel_local(channel);
    _opl_write(reg_base + 0xC0 + local,
               (unsigned char)(_feedback[channel] | _pan_bits(channel)));
}

void fm_set_global_volume(unsigned char volume) {
    int i;

    if (!_fm_is_ready()) {
        return;
    }

    if (volume > 127) volume = 127;

    for (i = 0; i < _fm_state.channel_count; i++) {
        fm_set_channel_volume((unsigned char)i, volume);
    }
}
