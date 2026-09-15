// CMF music player library for 16-bit DOS mode.
// Provides real-time playback of Creative Music Format files using
// Sound Blaster FM synthesis.
//
// Usage:
//    cmf_plr_t cmf;
//    cmf_plr_initialize(&cmf, "music.cmf");
//    cmf_plr_play(&cmf);
//    while (cmf_plr_is_playing(&cmf)) {
//        cmf_plr_update(&cmf, elapsed_ms);
//    }
//    cmf_plr_deinitialize(&cmf);
//
// Contracts:
// - The caller owns the cmf_plr_t struct storage, initialize/deinitialize
//   manage only its nested resources.
// - Requires active FM hardware via SBR/FM before playback begins.
// - Playback is cooperative. Callers must invoke cmf_plr_update()
//   regularly to advance the song.
// - Loaded music/instrument buffers remain owned by the player until
//   cmf_plr_deinitialize().

#ifndef CMF_PLR_H
#define CMF_PLR_H

#include "fm_file.h"

// timing mode selectors
#define CMF_PLR_TIMING_TICKS_PER_SECOND      1 // use header.ticks_per_second (absolute tick rate)
#define CMF_PLR_TIMING_TEMPO_TICKS_PER_BEAT  2 // use tempo + header.ticks_per_beat (MIDI-style)
#define CMF_PLR_MAX_VOICES                  18 // OPL3 maximum 2-operator voice count
#define CMF_PLR_NO_INSTRUMENT           0xFFFF // no instrument cached on this FM voice

typedef struct {
    unsigned char active;             // nonzero while slot is in use (key-on or release tail)
    unsigned char keyed_on;           // 1 = key still held, 0 = key released (in envelope tail)
    unsigned char fm_channel;         // hardware FM channel number
    unsigned char midi_channel;       // source CMF/MIDI channel
    unsigned char note;               // source MIDI note
    unsigned char velocity;           // original note velocity
    unsigned int loaded_instrument;   // CMF instrument index currently programmed
    unsigned long age;                // allocation order for deterministic stealing
} cmf_voice_t;

// CMF player state container for music playback control
// manages real-time playback of CMF music files with timing and channel state
typedef struct {
    cmf_header_t header;            // CMF file metadata and configuration
    fm_instrument_t *instruments;   // loaded instrument bank from CMF file
    unsigned char *music_data;      // raw music sequence data for parsing
    unsigned long music_size;       // total size of music sequence data in bytes
    unsigned long position;         // current playback position in music data
    unsigned char running_status;   // per-stream MIDI running status
    unsigned long tick_counter;     // elapsed ticks since playback start
    unsigned long next_event_tick;  // tick timing for next CMF event
    unsigned char channel_instruments[16]; // current instrument per CMF channel
    unsigned char channel_volumes[16];     // current volume per CMF channel
    unsigned char channel_pan[16];         // current pan per CMF channel (0-127)
    cmf_voice_t voices[CMF_PLR_MAX_VOICES]; // active FM voice allocation table
    unsigned char fm_channel_count;        // detected usable FM channels
    unsigned char is_playing;       // playback state flag (0=stopped, 1=playing)
    unsigned char is_paused;        // pause state flag (0=running, 1=paused)
    unsigned int current_tempo;     // current tempo in beats per minute (tempo-based mode)
    unsigned long usecs_per_tick;   // microseconds per CMF tick (derived from timing mode)
    unsigned long usec_remainder;   // accumulated microseconds not yet converted to ticks
    unsigned long total_ticks;      // total song length in ticks (precomputed at load)
    unsigned char timing_mode;      // CMF_PLR_TIMING_* selector
    unsigned char global_volume;    // global volume control (0-127)
    unsigned long voice_clock;      // monotonically increasing voice age source
    unsigned int stolen_voice_count; // diagnostic count of voice steals
} cmf_plr_t;

// music player functions

// initialize cmf_plr_t structure with music file data
// parameters:
//   cmf: pointer to cmf_plr_t structure to initialize
//   filename: filesystem path to CMF music file to load
// returns: 1 on successful initialization, 0 on error
int cmf_plr_initialize(cmf_plr_t *plr, const char *filename);

// start CMF music playback from the beginning with freshly initialized state
// parameters:
//   cmf: pointer to initialized cmf_plr_t structure
// returns: 1 on successful start, 0 on error
int cmf_plr_play(cmf_plr_t *plr);

// pause CMF music playback (resume with cmf_plr_resume)
// parameters:
//   cmf: pointer to active cmf_plr_t structure
void cmf_plr_pause(cmf_plr_t *plr);

// resume CMF music playback (can be paused with cmf_plr_pause)
// parameters:
//   cmf: pointer to active cmf_plr_t structure
void cmf_plr_resume(cmf_plr_t *plr);

// stop CMF music playback and reset position to beginning
// parameters:
//   cmf: pointer to active cmf_plr_t structure
void cmf_plr_stop(cmf_plr_t *plr);

// update CMF music playback state (call regularly in main loop)
// parameters:
//   cmf: pointer to active cmf_plr_t structure
//   milliseconds_elapsed: time elapsed since last update call
// returns: 1 if still playing, 0 if finished or stopped
int cmf_plr_update(cmf_plr_t *plr, unsigned int milliseconds_elapsed);

// cleanup cmf_plr_t structure and free allocated resources
// parameters:
//   cmf: pointer to cmf_plr_t structure to cleanup
void cmf_plr_deinitialize(cmf_plr_t *plr);

// get current playback status and position information
// parameters:
//   cmf: pointer to active cmf_plr_t structure
//   position_ticks: optional pointer to receive current position in ticks
//   total_ticks: optional pointer to receive estimated total length in ticks
void cmf_plr_get_status(cmf_plr_t *plr, unsigned long *position_ticks, unsigned long *total_ticks);

// get current playing state of cmf_plr_t structure
// parameters:
//   cmf: pointer to cmf_plr_t structure
// returns: 1 if currently playing, 0 if stopped
int cmf_plr_is_playing(cmf_plr_t *plr);

// get current pause state of cmf_plr_t structure
// parameters:
//   cmf: pointer to cmf_plr_t structure
// returns: 1 if currently paused, 0 if not paused
int cmf_plr_is_paused(cmf_plr_t *plr);

// volume control functions

// get current global volume from cmf_plr_t structure
// parameters:
//   cmf: pointer to cmf_plr_t structure
// returns: current volume level (0-127), 0 if invalid cmf_plr_t structure
unsigned char cmf_plr_get_volume(cmf_plr_t *plr);

// set global volume for cmf_plr_t structure and apply immediately to all active notes
// parameters:
//   cmf: pointer to cmf_plr_t structure
//   volume: volume level (0=silent, 127=full volume)
// note: affects both future notes and currently playing notes instantly
void cmf_plr_set_volume(cmf_plr_t *plr, unsigned char volume);

#endif
