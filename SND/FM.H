// Common FM synthesis library for 16-bit DOS mode.
// Provides OPL2/OPL3 hardware control for Sound Blaster FM synthesis.
// Supports instrument loading, tone generation, and volume control.
//
// Contracts:
// - Requires an initialized active Sound Blaster/OPL-capable device
//   selected through SBR.
// - FM channel indices are global hardware channels (0-8 on OPL2, 0-17
//   on OPL3), concurrent
//   FM users must coordinate externally.
// - Instrument pointers are borrowed for the duration of the call only.
// - This API programs live hardware state directly and does not virtualize
//   multiple FM sessions.

#ifndef FM_H
#define FM_H

// FM instrument container (standardized 16-byte format)
// compatible with SBI (Sound Blaster Instrument) and IBK (Instrument Bank) files
// represents a complete 2-operator FM patch with all synthesis parameters
typedef struct {
    unsigned char mod_char;         // modulator characteristic register (AM/VIB/EG/KSR/MULT)
    unsigned char car_char;         // carrier characteristic register (AM/VIB/EG/KSR/MULT)
    unsigned char mod_scale;        // modulator scaling/output level (KSL/TL)
    unsigned char car_scale;        // carrier scaling/output level (KSL/TL)
    unsigned char mod_attack;       // modulator attack/decay rates (AR/DR)
    unsigned char car_attack;       // carrier attack/decay rates (AR/DR)
    unsigned char mod_sustain;      // modulator sustain/release rates (SL/RR)
    unsigned char car_sustain;      // carrier sustain/release rates (SL/RR)
    unsigned char mod_wavesel;      // modulator waveform selection (0-3)
    unsigned char car_wavesel;      // carrier waveform selection (0-3)
    unsigned char feedback;         // feedback level and connection algorithm (FB/C)
    unsigned char reserved[5];      // padding bytes to maintain 16-byte alignment
} fm_instrument_t;

// Creative Labs file format containers for instrument and music data

// SBI file header container (Sound Blaster Instrument format)
// single instrument file format used by AdLib/Sound Blaster software
// contains instrument name and parameter data in standardized layout
typedef struct {
    char signature[4];              // file signature "SBI\x1A" for format identification
    char name[32];                  // null-terminated instrument name string
    fm_instrument_t instrument;     // embedded instrument parameter data
} sbi_header_t;

// IBK file header container (Instrument Bank format)
// bank file containing 128 instruments for General MIDI compatibility
// used by music software for complete instrument collections
typedef struct {
    char signature[4];              // file signature "IBK\x1A" for format identification
    fm_instrument_t instruments[128]; // array of 128 standard GM instrument slots
    char names[128][9];             // instrument names (8 characters + null terminator each)
} ibk_header_t;

// FM hardware/capability snapshot for the currently initialized device
typedef struct {
    unsigned char is_initialized;    // non-zero when FM hardware is initialized
    unsigned char is_opl3;           // non-zero when OPL3 extensions are active
    unsigned char channel_count;     // usable 2-operator channels (9 or 18)
    unsigned char status;            // raw OPL status register for diagnostics
} fm_info_t;

// FM synthesis hardware control functions

// detect and initialize the OPL FM synthesis chip
// returns: 1 on successful initialization, 0 on error
int fm_initialize(void);

// silence and release FM synthesis
void fm_deinitialize(void);

// get a single hardware/capability snapshot for the active FM device
// parameters:
//   info: pointer to receive FM state; ignored if NULL
void fm_get_info(fm_info_t *info);

// reset OPL FM synthesis chip to silent initial state
// note: clears all operators, channels, and sets safe default values
void fm_reset(void);

// load instrument parameters onto specified FM channel
// parameters:
//   channel: target FM channel number (0-8 on OPL2, 0-17 on OPL3)
//   instrument: pointer to instrument parameter container to load
// note: configures both modulator and carrier operators for the channel
void fm_load_instrument(unsigned char channel, const fm_instrument_t *instrument);

// trigger note-on event for FM channel with velocity control
// parameters:
//   channel: target FM channel number (0-8 on OPL2, 0-17 on OPL3)
//   note: MIDI note number (0-127, where 60=middle C)
//   velocity: note velocity (0-127, perceptual, combined with channel volume
//             via separate attenuation slots so they do not overwrite each other)
// note: converts MIDI note to OPL frequency and sets key-on bit
void fm_note_on(unsigned char channel, unsigned char note, unsigned char velocity);

// trigger note-off event for FM channel
// parameters:
//   channel: target FM channel number (0-8 on OPL2, 0-17 on OPL3)
// note: clears key-on bit while preserving frequency settings
void fm_note_off(unsigned char channel);

// set channel external volume (MIDI CC7 style) independently from note velocity
// parameters:
//   channel: target FM channel number (0-8 on OPL2, 0-17 on OPL3)
//   volume: volume level (0=silent, 127=full volume)
// note: composes with last note velocity in the carrier TL register
void fm_set_channel_volume(unsigned char channel, unsigned char volume);

// set OPL3 channel pan (0=left, 64=center, 127=right), ignored on OPL2
void fm_set_channel_pan(unsigned char channel, unsigned char pan);

// set global volume for all active FM channels
// parameters:
//   volume: volume level (0=silent, 127=full volume)
void fm_set_global_volume(unsigned char volume);

#endif
