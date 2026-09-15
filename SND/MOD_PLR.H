// ProTracker MOD music player for 16-bit DOS mode
//
// Plays tracker modules on Sound Blaster hardware by sequencing the module in
// software and mixing its samples into PCM as playback consumes it. A MOD file
// stores instruments and a score rather than finished audio, so unlike a WAV
// there is nothing to play until this code renders it.
//
// Features:
// - complete ProTracker effect set, including extended E0 through EE commands
// - 4, 6, and 8 channel modules, mixed to 8 or 16 bit mono or stereo output
// - module data resident in extended memory, streamed as playback needs it
// - continuous playback through the auto-init DMA ring
// - master volume, pause and resume, one-shot or looping playback
//
// Execution model:
// Audio is pulled, never pushed. The DMA ring asks for PCM when a half drains,
// and that request is only ever answered from inside mod_plr_service(). Nothing
// is rendered in the interrupt handler.
//
//        module in XMS
//              |
//              | sample windows
//              v
//        tracker engine --- renders PCM ---> staging buffer
//              ^                                   |
//              | refill request                    | copy
//              |                                   v
//        mod_plr_service() ------------> DMA ring ---> Sound Blaster
//
// The consequence is that mod_plr_service() is mandatory rather than
// informational. It must be called more often than one DMA half takes to play,
// and the interval has to include everything else the program does between
// calls. Missing that deadline ends playback with an error, so a caller that
// wants headroom should raise the buffer size or lower the output rate rather
// than rely on catching up afterwards.
//
// Output rate:
// Only SB16-class hardware accepts an arbitrary sample rate. Earlier DSPs are
// programmed with a time constant, which quantizes the request to a nearby
// achievable rate, and stereo output halves it again because the DAC alternates
// between the two channels. The engine therefore renders at the rate the
// hardware will really produce, reported as info.effective_rate, while
// info.requested_rate keeps what was asked for. Voice pitch comes from the
// module's own periods, so the output rate is purely a quality and cost choice -
// doubling it doubles the mixing work per second.
//
// Usage:
//    mod_plr_t player;
//
//    memset(&player, 0, sizeof(player));
//    if (!mod_plr_initialize(&player, "song.mod", NULL)) {
//        return;
//    }
//    mod_plr_play(&player);
//    while (mod_plr_service(&player) == SFX_STREAM_STEP_OK) {
//        // keep worst-case work below one DMA half duration
//    }
//    mod_plr_deinitialize(&player);
//
// Contracts:
// - The caller owns zeroed mod_plr_t storage. Initialize and deinitialize
//   manage only the state hanging off it.
// - SBR and XMS must both be initialized first, and must stay initialized until
//   after mod_plr_deinitialize().
// - Sound Blaster 1.x is unsupported, because continuous playback needs
//   auto-init DMA.
// - No other PCM owner may be attached to the Sound Blaster.
// - Reinitializing requires mod_plr_deinitialize() first.
// - The implementation owns the parsed module, tracker engine, staging buffer
//   and streaming backend until deinitialization.

#ifndef MOD_PLR_H
#define MOD_PLR_H

#include "sfx.h"

// Non-fatal anomalies, accumulated into status.warning_flags as they are met.
// Each records that something in the module was unusual, not that playback is
// in trouble, so they are worth surfacing but never worth stopping for.
#define MOD_PLR_WARNING_BAD_PERIOD          0x0001U // period matched no exact note
#define MOD_PLR_WARNING_UNSUPPORTED_EFFECT  0x0002U // E0 filter or EF invert-loop met
#define MOD_PLR_WARNING_PATTERN_CONFLICT    0x0004U // pattern loop clashed with a jump

// Opaque player handle. The caller supplies the storage zeroed; everything the
// player needs is allocated behind this pointer and released on deinitialize.
typedef struct {
    void *state;
} mod_plr_t;

// Requested output format and playback options. Every field is meaningful, so a
// caller that supplies this must fill all of it; passing NULL to
// mod_plr_initialize() asks for the defaults listed there instead.
typedef struct {
    unsigned int sample_rate;       // requested mixing rate in Hz
    unsigned char bits_per_sample;  // 8 or 16
    unsigned char channels;         // 1 for mono, 2 for stereo
    sfx_buffer_size_t buffer_size;  // total DMA ring size, or adaptive
    unsigned char loop_song;        // nonzero restarts the song instead of ending
    unsigned char initial_volume;   // master volume, 0 silent to 255 full
} mod_plr_config_t;

// What was loaded and how it is actually being played back. Useful for a status
// display, and for confirming what the hardware settled on.
typedef struct {
    char title[21];                    // song title from the module header
    char signature[5];                 // format tag, such as M.K. or 8CHN
    unsigned char module_channels;     // channels the module itself uses
    unsigned char song_length;         // order entries in the song
    unsigned char pattern_count;       // patterns the module contains
    unsigned int requested_rate;       // rate asked for in the configuration
    unsigned int effective_rate;       // rate the hardware will really produce
    unsigned char output_bits;         // bits per output sample
    unsigned char output_channels;     // output channel count
    unsigned long xms_image_bytes;     // module bytes held in extended memory
    unsigned long pattern_buffer_bytes; // pattern bytes held in conventional memory
    unsigned int cache_window_size;    // bytes per sample streaming window
    unsigned char cache_slot_count;    // streaming windows available
} mod_plr_info_t;

// A snapshot of where playback has reached. Note that playing and backend_active
// answer different questions - the sequencer can still have song left after the
// audio stream has already stopped. Why playback stopped is reported by
// mod_plr_service() and LAST_ERROR rather than recorded here.
typedef struct {
    unsigned char order;            // position in the order table
    unsigned char pattern;          // pattern currently playing
    unsigned char row;              // row within that pattern
    unsigned char tick;             // tick within that row
    unsigned char speed;            // ticks per row
    unsigned char bpm;              // tempo, which sets the tick rate
    unsigned char playing;          // nonzero while the sequencer has song left
    unsigned char finished;         // nonzero once the song ended cleanly
    unsigned char failed;           // nonzero once the engine gave up
    unsigned long rendered_frames;  // output frames produced since play started
    unsigned int warning_flags;     // accumulated MOD_PLR_WARNING_* bits
    unsigned char paused;           // nonzero while paused
    unsigned char backend_active;   // nonzero while the audio stream is running
} mod_plr_status_t;

// setup and teardown

// load the module, size the mixer to the rate the hardware can produce, and
// attach the streaming backend without starting DMA yet
// parameters:
//   player: zeroed handle to initialize
//   filename: filesystem path to the MOD file to load
//   config: requested output format, all fields significant, or NULL for
//           11025 Hz unsigned 8-bit stereo, a 16 KiB ring, one-shot playback
//           and full volume, which plays acceptably on modest hardware
// returns: 1 on success, 0 with LAST_ERROR set on failure
// note: SBR and XMS must already be initialized and no other PCM owner attached
int mod_plr_initialize(mod_plr_t *player,
                       const char *filename,
                       const mod_plr_config_t *config);

// stop, detach the backend, and release everything held behind the handle
// parameters:
//   player: handle to tear down
// note: SBR and XMS stay initialized and remain the application's to release
void mod_plr_deinitialize(mod_plr_t *player);

// playback control

// rewind to the start of the song, prime the ring, and begin playing
// parameters:
//   player: initialized handle
// note: restarts playback if it was already running, and reports the outcome
//       through mod_plr_is_playing() and mod_plr_get_status() rather than a
//       return value
void mod_plr_play(mod_plr_t *player);

// render and hand the backend whatever audio it needs, and report where
// playback stands afterwards
// parameters:
//   player: initialized handle
// returns: SFX_STREAM_STEP_OK while playback continues, SFX_STREAM_STEP_EOF on
//          clean completion, SFX_STREAM_STEP_ERROR on rendering or hardware
//          failure with LAST_ERROR set
// note: mandatory, not a passive query. Arriving after the refill deadline
//       stops the stream and is reported as an error like any other failure
sfx_stream_result_t mod_plr_service(mod_plr_t *player);

// suspend playback at the current position, leaving the song ready to continue
// parameters:
//   player: playing handle
// note: uses hardware pause, so it only works on SB16-class devices
void mod_plr_pause(mod_plr_t *player);

// continue playback from where pause left it
// parameters:
//   player: paused handle
void mod_plr_resume(mod_plr_t *player);

// halt playback and rewind the song, keeping the module loaded for replay
// parameters:
//   player: initialized handle
void mod_plr_stop(mod_plr_t *player);

// state queries

// describe the loaded module and the format it is being played in
// parameters:
//   player: initialized handle
//   info: receives the description, zeroed if the player is not initialized
void mod_plr_get_info(const mod_plr_t *player, mod_plr_info_t *info);

// sample the current playback position, warnings, and pipeline health
// parameters:
//   player: initialized handle
//   status: receives the snapshot, zeroed if the player is not initialized
void mod_plr_get_status(const mod_plr_t *player,
                        mod_plr_status_t *status);

// get whether the song is currently playing
// parameters:
//   player: initialized handle
// returns: 1 while playing, including while paused, 0 otherwise
int mod_plr_is_playing(mod_plr_t *player);

// get whether playback is currently suspended
// parameters:
//   player: initialized handle
// returns: 1 while paused, 0 otherwise
int mod_plr_is_paused(mod_plr_t *player);

// volume control

// get the configured master volume
// parameters:
//   player: initialized handle
// returns: current volume 0..255, or 0 for an uninitialized player
unsigned char mod_plr_get_volume(mod_plr_t *player);

// set the master volume, applied from the next rendered block onward
// parameters:
//   player: initialized handle
//   volume: 0 for silence through 255 for full output
// note: scaling every voice is free, because volume is folded into the mixer's
//       output lookup table instead of being applied per sample
void mod_plr_set_volume(mod_plr_t *player, unsigned char volume);

#endif
