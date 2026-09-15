#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <dos.h>

#include "../cmn/cmn.h"
#include "sbr.h"
#include "wav.h"
#include "sfx_dbl.h"
#include "mod_file.h"
#include "mod_plr.h"

#define MOD_CLOCK_PAL       3546895UL // PAL Amiga sample clock in Hz
#define MOD_TABLE_PERIOD_MIN    108U  // shortest period the note tables cover
#define MOD_TABLE_PERIOD_MAX    907U  // longest period the note tables cover
#define MOD_SLIDE_PERIOD_MIN    113U  // slide ceiling
#define MOD_SLIDE_PERIOD_MAX    856U  // slide floor
#define MOD_MIN_OUTPUT_RATE     103U  // lowest mixing rate the engine accepts
#define MOD_INVALID_TICK       0xFF   // no tick scheduled for this action
#define MOD_RENDER_BLOCK_FRAMES 256U  // frames mixed per accumulator block
#define MOD_VOLUME_ROWS          64U  // one volume table row per tracker volume
#define MOD_SAMPLE_BYTE_COUNT   256U  // entries per row, one per sample byte

#define MOD_ENGINE_NO_SAMPLE  0xFF    // channel has no sample selected
#define MOD_ENGINE_NO_NOTE    0xFF    // channel has no note assigned

#define MOD_ENGINE_STEP_PERIOD_MIN             108U  // first period in the step table
#define MOD_ENGINE_STEP_PERIOD_MAX             907U  // last period in the step table
#define MOD_ENGINE_STEP_TABLE_SIZE             800U  // one entry per period in that span
#define MOD_ENGINE_MASTER_TABLE_SIZE           2041U // distinct mix sums for 8 channels

// tracker model
//
// A module is a score. Patterns hold rows, rows hold one cell per channel, and
// a cell can start a note, change an instrument, or run an effect. Playing the
// module means walking that score while continuously mixing whichever samples
// the channels currently hold.
//
//   order table -> pattern -> row -> tick -> tick -> ...
//                                     |
//                                     | effects run here
//                                     v
//                              channel state -> mixer -> PCM
//
// Two clocks drive everything. Rows advance every "speed" ticks, and ticks
// advance at 2 * BPM / 5 per second. Both are derived from the count of audio
// frames produced, never from a timer, so output stays identical no matter how
// the caller chops up its service calls.
//
// Pitch comes from an Amiga period rather than a frequency - a period is a
// divisor, so a larger period means a lower note. Playback frequency is the
// Amiga clock divided by the period, and the mixer converts that into how far
// to walk through the sample per output frame.
//
// Channel state is deliberately split in two. The base_ fields hold what the
// score last established and persist across ticks. The rendered_ fields hold
// what this specific tick should sound like after modulation such as vibrato or
// tremolo is applied. Effects that should accumulate write base_, effects that
// wobble around a value write rendered_, and only rendered_ reaches the mixer.

// Everything one voice needs - which sample it is walking, how fast, how loudly,
// and whatever effect state has to survive from tick to tick. Effects are
// stateful in a tracker, which is why so much of this is memory rather than
// derived on demand.
typedef struct {
    unsigned char active;           // nonzero while this voice produces sound
    unsigned char loop_started;     // nonzero once playback wrapped into the loop
    unsigned char selected_sample;  // sample chosen by the score, awaiting a note
    unsigned char playing_sample;   // sample actually sounding right now
    unsigned char base_note;        // note index the score established
    unsigned char target_note;      // note a tone portamento is sliding toward
    signed char finetune;           // pitch trim carried by the current sample

    unsigned int base_period;       // period the score set, slides accumulate here
    unsigned int rendered_period;   // period for this tick, after modulation
    unsigned int target_period;     // period a tone portamento is sliding toward
    unsigned long step_fp;          // bytes advanced per frame, 16.16 fixed point
    unsigned int step_whole;        // whole part of step_fp, for the mixer
    unsigned int step_fraction;     // fractional part of step_fp, for the mixer
    unsigned long sample_position;  // whole byte position within the sample
    unsigned long sample_fraction;  // fractional position, 0..65535
    unsigned long sample_data_offset; // where the sample begins in the module image
    unsigned long sample_length;    // total sample length in bytes
    unsigned long sample_loop_start;  // first byte of the loop
    unsigned long sample_loop_length; // loop length, 2 or less means no loop
    unsigned long sample_first_end;   // where the first pass through the sample ends
    unsigned long sample_loop_end;    // one past the last byte of the loop
    const unsigned char huge *sample_view; // borrowed streaming window
    unsigned long sample_view_start;  // first position the window covers
    unsigned long sample_view_end;    // one past the last position it covers

    unsigned char base_volume;      // volume the score set, slides accumulate here
    unsigned char rendered_volume;  // volume for this tick, after modulation
    unsigned char pan;              // 0 hard left through 255 hard right
    unsigned char effect;           // effect running on this channel
    unsigned char parameter;        // its argument

    unsigned char tone_porta_memory;    // last portamento speed, reused when omitted
    unsigned char sample_offset_memory; // last 9xx offset, reused when omitted

    unsigned char vibrato_speed;    // how fast the pitch wobble advances
    unsigned char vibrato_depth;    // how far the pitch wobble reaches
    unsigned char vibrato_position; // phase within the wobble waveform
    unsigned char vibrato_waveform; // which waveform shapes the wobble
    unsigned char vibrato_no_retrigger; // keep phase across notes instead of resetting

    unsigned char tremolo_speed;    // how fast the volume wobble advances
    unsigned char tremolo_depth;    // how far the volume wobble reaches
    unsigned char tremolo_position; // phase within the wobble waveform
    unsigned char tremolo_waveform; // which waveform shapes the wobble
    unsigned char tremolo_no_retrigger; // keep phase across notes instead of resetting

    unsigned char glissando;        // slide in whole semitones rather than smoothly
    unsigned char loop_row;         // row a pattern loop returns to
    unsigned char loop_count;       // pattern loop repeats still owed
    unsigned char note_cut_tick;    // tick that silences the note, or MOD_INVALID_TICK
    unsigned char retrigger_tick;   // retrigger interval in ticks, zero when off
    unsigned char delayed_event_valid; // nonzero while an event waits to fire
    unsigned char note_delay_tick;  // tick the delayed event fires on
    mod_event_t delayed_event;      // the event being held back
} mod_engine_channel_t;

// Sequencer and mixer - the score position, every voice, the
// output format, and the lookup tables that depend on that format.
// Hardware-independent - renders PCM into a buffer without further
// knowledge of how that buffer reaches a speaker.
typedef struct {
    const mod_file_t *module;   // borrowed module, outlives the engine
    mod_engine_channel_t channels[MOD_FILE_MAX_CHANNELS];

    unsigned int output_rate;       // frames per second being mixed
    unsigned char output_channels;  // 1 mono or 2 stereo
    unsigned char output_bits;      // 8 or 16 bits per output sample
    unsigned char loop_song;        // nonzero restarts instead of finishing
    unsigned char master_volume;    // 0..255, folded into the output table

    unsigned char order;            // index into the module order table
    unsigned char row;              // row within the current pattern
    unsigned char tick;             // tick within the current row
    unsigned char speed;            // ticks per row
    unsigned char bpm;              // tempo, which sets the tick rate
    unsigned char playing;          // nonzero while the score has more to play
    unsigned char finished;         // nonzero once the song ended cleanly
    unsigned char failed;           // nonzero once rendering hit an error
    unsigned char pattern_delay;    // extra repeats of the current row still owed
    unsigned char delay_cycle;      // nonzero while replaying a row for that delay

    // Flow changes requested by effects during a row. They are recorded rather
    // than acted on immediately, because the whole row must finish first and
    // several channels may ask for conflicting things.
    int pending_order;       // jump to this order, or -1
    int pending_break_row;   // continue at this row, or -1
    int pending_loop_row;    // return to this row, or -1

    unsigned long tick_phase;     // fractional progress toward the next tick
    unsigned long rendered_frames; // frames produced since the last reset
    unsigned int warning_flags;   // accumulated MOD_PLR_WARNING_* bits

    // Lookup tables built for the active output format, so the per-sample and
    // per-frame paths never divide. The master table is indexed by
    // mix - master_mix_min and only covers the module's real channel range.
    unsigned long step_table[MOD_ENGINE_STEP_TABLE_SIZE];
    int master_output_table[MOD_ENGINE_MASTER_TABLE_SIZE];
    int master_mix_min;   // most negative mix sum the table covers
    int master_mix_max;   // most positive mix sum the table covers
} mod_engine_t;

// the engine's view of playback, copied out so callers never hold a pointer
// into live engine state
typedef struct {
    unsigned char order;            // index into the module order table
    unsigned char pattern;          // pattern that order entry selects
    unsigned char row;              // row within that pattern
    unsigned char tick;             // tick within that row
    unsigned char speed;            // ticks per row
    unsigned char bpm;              // tempo, which sets the tick rate
    unsigned char playing;          // nonzero while the score has more to play
    unsigned char finished;         // nonzero once the song ended cleanly
    unsigned char failed;           // nonzero once rendering hit an error
    unsigned long rendered_frames;  // frames produced since the last reset
    unsigned int warning_flags;     // accumulated MOD_PLR_WARNING_* bits
} mod_engine_status_t;


// Period sections indexed by the raw signed-nibble finetune representation:
// 0..+7, -8..-1.
// Each row is one finetune setting and holds 36 periods, three octaves of
// twelve semitones.
static const unsigned int _mod_periods[16][36] = {
    {856,808,762,720,678,640,604,570,538,508,480,453,
     428,404,381,360,339,320,302,285,269,254,240,226,
     214,202,190,180,170,160,151,143,135,127,120,113},
    {850,802,757,715,674,637,601,567,535,505,477,450,
     425,401,379,357,337,318,300,284,268,253,239,225,
     213,201,189,179,169,159,150,142,134,126,119,113},
    {844,796,752,709,670,632,597,563,532,502,474,447,
     422,398,376,355,335,316,298,282,266,251,237,224,
     211,199,188,177,167,158,149,141,133,125,118,112},
    {838,791,746,704,665,628,592,559,528,498,470,444,
     419,395,373,352,332,314,296,280,264,249,235,222,
     209,198,187,176,166,157,148,140,132,125,118,111},
    {832,785,741,699,660,623,588,555,524,495,467,441,
     416,392,370,350,330,312,294,278,262,247,233,220,
     208,196,185,175,165,156,147,139,131,124,117,110},
    {826,779,736,694,655,619,584,551,520,491,463,437,
     413,390,368,347,328,309,292,276,260,245,232,219,
     206,195,184,174,164,155,146,138,130,123,116,109},
    {820,774,730,689,651,614,580,547,516,487,460,434,
     410,387,365,345,325,307,290,274,258,244,230,217,
     205,193,183,172,163,154,145,137,129,122,115,109},
    {814,768,725,684,646,610,575,543,513,484,457,431,
     407,384,363,342,323,305,288,272,256,242,228,216,
     204,192,181,171,161,152,144,136,128,121,114,108},
    {907,856,808,762,720,678,640,604,570,538,508,480,
     453,428,404,381,360,339,320,302,285,269,254,240,
     226,214,202,190,180,170,160,151,143,135,127,120},
    {900,850,802,757,715,675,636,601,567,535,505,477,
     450,425,401,379,357,337,318,300,284,268,253,238,
     225,212,200,189,179,169,159,150,142,134,126,119},
    {894,844,796,752,709,670,632,597,563,532,502,474,
     447,422,398,376,355,335,316,298,282,266,251,237,
     223,211,199,188,177,167,158,149,141,133,125,118},
    {887,838,791,746,704,665,628,592,559,528,498,470,
     444,419,395,373,352,332,314,296,280,264,249,235,
     222,209,198,187,176,166,157,148,140,132,125,118},
    {881,832,785,741,699,660,623,588,555,524,494,467,
     441,416,392,370,350,330,312,294,278,262,247,233,
     220,208,196,185,175,165,156,147,139,131,123,117},
    {875,826,779,736,694,655,619,584,551,520,491,463,
     437,413,390,368,347,328,309,292,276,260,245,232,
     219,206,195,184,174,164,155,146,138,130,123,116},
    {868,820,774,730,689,651,614,580,547,516,487,460,
     434,410,387,365,345,325,307,290,274,258,244,230,
     217,205,193,183,172,163,154,145,137,129,122,115},
    {862,814,768,725,684,646,610,575,543,513,484,457,
     431,407,384,363,342,323,305,288,272,256,242,228,
     216,203,192,181,171,161,152,144,136,128,121,114}
};

// Positive half of a sine cycle in 32 steps, scaled to 0..255. Vibrato and
// tremolo negate these values to produce the negative half, so only half the
// waveform has to be stored.
static const unsigned char _mod_sine[32] = {
      0, 24, 49, 74, 97,120,141,161,
    180,197,212,224,235,244,250,253,
    255,253,250,244,235,224,212,197,
    180,161,141,120, 97, 74, 49, 24
};

// One row per tracker volume 1..64, indexed directly by the raw sample byte,
// so a voice costs neither a multiply, a sign test, nor a shift per sample.
// Both this and the accumulators are near data, which leaves the inner loop a
// single far pointer (the sample window) and therefore a stable ES.
// Row selection relies on rendered_volume never exceeding 64 - the loader
// rejects a sample volume above 64 and every effect routes through
// _mod_clamp_volume, so the row index cannot leave the table.
static signed char
    _mod_volume_table[MOD_VOLUME_ROWS * MOD_SAMPLE_BYTE_COUNT];
static unsigned char _mod_volume_table_ready;

// One accumulator entry per frame of a block. The right side starts a whole
// block in so a voice pass walks either side with one running index.
static int _mod_mix_accumulator[2 * MOD_RENDER_BLOCK_FRAMES];

// map a signed finetune value onto its row in the period tables, where the
// negative settings are stored after the positive ones
static unsigned char _mod_finetune_index(signed char finetune) {
    return finetune < 0
         ? (unsigned char)(16 + finetune)
         : (unsigned char)finetune;
}

// Find the note whose period is closest to the one given, reporting whether it
// matched exactly.
//
// Periods descend as notes rise, so the binary search below looks inverted. A
// module may name a period that is not in the table at all, either because a
// slide landed between notes or because the file is unusual, and effects such
// as arpeggio and glissando still need a note number to work from.
static unsigned char _mod_nearest_note_in_table(
                                    const unsigned int *periods,
                                    unsigned int period,
                                    int *exact) {
    unsigned char low;
    unsigned char high;
    unsigned char middle;
    unsigned int upper_delta;
    unsigned int lower_delta;

    low = 0;
    high = 36;
    while (low < high) {
        middle = (unsigned char)(low + (high - low) / 2);
        if (periods[middle] > period) {
            low = (unsigned char)(middle + 1);
        } else {
            high = middle;
        }
    }
    if (low < 36 && periods[low] == period) {
        if (exact) {
            *exact = 1;
        }
        return low;
    }
    if (exact) {
        *exact = 0;
    }
    if (low == 0) {
        return 0;
    }
    if (low >= 36) {
        return 35;
    }

    upper_delta = periods[low - 1] - period;
    lower_delta = period - periods[low];
    // prefer the lower note index on ties, as the former linear scan did
    return upper_delta <= lower_delta
         ? (unsigned char)(low - 1) : low;
}

// resolve a period from the score into a note, flagging anything inexact as a
// warning rather than an error so an odd module still plays
static unsigned char _mod_find_note(mod_engine_t *player,
                                    unsigned int period) {
    unsigned char nearest;
    int exact;

    nearest = _mod_nearest_note_in_table(_mod_periods[0], period, &exact);
    if (!exact) {
        player->warning_flags |= MOD_PLR_WARNING_BAD_PERIOD;
    }
    return nearest;
}

// look up the period for a note at a given finetune, which is how a sample's
// own tuning offset reaches the pitch it plays at
static unsigned int _mod_note_period(signed char finetune,
                                     unsigned char note) {
    unsigned char index;

    if (note >= 36) {
        note = 35;
    }
    index = _mod_finetune_index(finetune);
    return _mod_periods[index][note];
}

// snap a period to the nearest note at this sample's finetune, used by
// glissando to make a slide step in semitones instead of gliding
static unsigned char _mod_nearest_tuned_note(signed char finetune,
                                              unsigned int period) {
    unsigned char index;

    index = _mod_finetune_index(finetune);
    return _mod_nearest_note_in_table(_mod_periods[index], period, NULL);
}

// Hold a volume inside the tracker range of 0..64.
//
// Every effect that changes volume goes through here, which is what lets the
// mixer index its volume table by rendered_volume without a bounds check.
static unsigned char _mod_clamp_volume(int volume) {
    if (volume < 0) {
        return 0;
    }
    if (volume > 64) {
        return 64;
    }
    return (unsigned char)volume;
}

// hold a period inside the range the note tables cover, used for modulation
// that only affects the current tick
static unsigned int _mod_clamp_effective_period(int period) {
    if (period < MOD_TABLE_PERIOD_MIN) {
        return MOD_TABLE_PERIOD_MIN;
    }
    if (period > MOD_TABLE_PERIOD_MAX) {
        return MOD_TABLE_PERIOD_MAX;
    }
    return (unsigned int)period;
}

// hold a period inside narrower slide range, used for changes that persist,
// because the original player limited slides more tightly than notes
static unsigned int _mod_clamp_slide_period(int period) {
    if (period < MOD_SLIDE_PERIOD_MIN) {
        return MOD_SLIDE_PERIOD_MIN;
    }
    if (period > MOD_SLIDE_PERIOD_MAX) {
        return MOD_SLIDE_PERIOD_MAX;
    }
    return (unsigned int)period;
}

// Translate the channel's current period into how far the mixer advances
// through the sample per output frame.
//
// The relationship is (Amiga clock / period) / output rate, expressed as 16.16
// fixed point so fractional advances survive. Almost every period falls inside
// the precomputed table, which turns two divisions into one lookup, the divided
// form remains for anything outside that range.
static void _mod_update_step(mod_engine_t *player,
                             mod_engine_channel_t *channel) {
    unsigned long frequency_x256;
    unsigned int period;

    if (!channel->active || channel->rendered_period == 0 ||
        player->output_rate == 0) {
        channel->step_fp = 0;
        channel->step_whole = 0;
        channel->step_fraction = 0;
        return;
    }

    period = channel->rendered_period;
    if (period >= MOD_ENGINE_STEP_PERIOD_MIN &&
        period <= MOD_ENGINE_STEP_PERIOD_MAX) {
        channel->step_fp =
            player->step_table[period - MOD_ENGINE_STEP_PERIOD_MIN];
    } else {
        // fall back to the staged division for a period outside the table
        frequency_x256 = (MOD_CLOCK_PAL * 256UL) / period;
        channel->step_fp =
            (frequency_x256 * 256UL) / player->output_rate;
    }
    // a zero step would leave the voice stuck on one byte forever
    if (channel->step_fp == 0) {
        channel->step_fp = 1;
    }
    // split once here so the mixer can advance phase with 16-bit arithmetic
    // instead of paying for 32-bit operations on every sample
    channel->step_whole = (unsigned int)(channel->step_fp >> 16);
    channel->step_fraction = (unsigned int)(channel->step_fp & 0xFFFFUL);
}

// return one voice to silence and give it its default stereo position
static void _mod_reset_channel(mod_engine_channel_t *channel,
                               unsigned char index) {
    memset(channel, 0, sizeof(*channel));
    channel->selected_sample = MOD_ENGINE_NO_SAMPLE;
    channel->playing_sample = MOD_ENGINE_NO_SAMPLE;
    channel->base_note = MOD_ENGINE_NO_NOTE;
    channel->target_note = MOD_ENGINE_NO_NOTE;
    channel->note_cut_tick = MOD_INVALID_TICK;
    channel->note_delay_tick = MOD_INVALID_TICK;
    // the Amiga wired channels hard left and right in a repeating
    // left-right-right-left pattern, and modules were mixed expecting it, so
    // the same layout is reproduced here
    channel->pan = ((index & 3) == 0 || (index & 3) == 3) ? 0 : 255;
}

// Adopt a sample's tuning and default volume without disturbing the note
// already sounding.
//
// Naming a sample and playing a note are separate acts in a tracker. A cell may
// do either, both, or neither, and a sample named on its own only takes effect
// when the next note arrives.
static void _mod_select_sample(mod_engine_t *player,
                               mod_engine_channel_t *channel,
                               unsigned char sample) {
    const mod_sample_t *sample_info;

    if (sample >= MOD_FILE_SAMPLE_COUNT) {
        return;
    }
    sample_info = &player->module->samples[sample];
    channel->selected_sample = sample;
    channel->finetune = sample_info->finetune;
    channel->base_volume = sample_info->volume;
    channel->rendered_volume = sample_info->volume;
}

// start the current sample from a byte offset, loading its extents and dropping
// any streaming window the previous note was using
static void _mod_retrigger(mod_engine_t *player,
                           mod_engine_channel_t *channel,
                           unsigned long offset) {
    const mod_sample_t *sample_info;

    if (channel->playing_sample >= MOD_FILE_SAMPLE_COUNT) {
        channel->active = 0;
        return;
    }
    sample_info = &player->module->samples[channel->playing_sample];
    channel->sample_data_offset = sample_info->data_offset;
    channel->sample_length = sample_info->length;
    channel->sample_loop_start = sample_info->loop_start;
    channel->sample_loop_length = sample_info->loop_length;
    channel->sample_loop_end =
        sample_info->loop_start + sample_info->loop_length;
    channel->sample_first_end = sample_info->length;
    channel->sample_view = NULL;
    channel->sample_view_start = 0;
    channel->sample_view_end = 0;
    channel->sample_position = offset;
    channel->sample_fraction = 0;
    channel->loop_started = 0;

    // an offset past the end of the sample leaves nothing to play
    channel->active = offset < sample_info->length ? 1 : 0;
}

// begin a new note - resolve its pitch, promote the selected sample to the
// playing one, restart the sample, and reset the modulation phases
static void _mod_trigger_note(mod_engine_t *player,
                              mod_engine_channel_t *channel,
                              const mod_event_t *event,
                              unsigned long offset) {
    unsigned char note;

    if (event->period == 0) {
        return;
    }
    note = _mod_find_note(player, event->period);
    channel->base_note = note;
    channel->target_note = MOD_ENGINE_NO_NOTE;
    channel->target_period = 0;
    channel->base_period = _mod_note_period(channel->finetune, note);
    channel->rendered_period = channel->base_period;

    if (channel->selected_sample < MOD_FILE_SAMPLE_COUNT) {
        channel->playing_sample = channel->selected_sample;
    }
    _mod_retrigger(player, channel, offset);

    if (!channel->vibrato_no_retrigger) {
        channel->vibrato_position = 0;
    }
    if (!channel->tremolo_no_retrigger) {
        channel->tremolo_position = 0;
    }
    _mod_update_step(player, channel);
}

// hold an event back so the ED note-delay effect can fire it a few ticks into
// the row rather than at its start
static void _mod_latch_delayed_note(mod_engine_t *player,
                                    mod_engine_channel_t *channel,
                                    const mod_event_t *event) {
    (void)player;
    channel->delayed_event = *event;
    channel->delayed_event_valid = 1;
}

// play a held-back event now, applying its sample choice first so the note
// starts on the instrument the cell asked for
static void _mod_fire_delayed_note(mod_engine_t *player,
                                   mod_engine_channel_t *channel) {
    mod_event_t event;

    if (!channel->delayed_event_valid) {
        return;
    }
    event = channel->delayed_event;
    channel->delayed_event_valid = 0;
    if (event.sample != MOD_FILE_NO_SAMPLE) {
        _mod_select_sample(player, channel, event.sample);
    }
    _mod_trigger_note(player, channel, &event, 0);
}

// Aim a tone portamento at a note without restarting the sample, which is what
// makes 3xx slide from the current pitch instead of retriggering.
//
// A cell carrying a period and a portamento names the destination rather than a
// new note. When the channel has no pitch yet there is nothing to slide from,
// so the target is adopted directly.
static void _mod_set_tone_target(mod_engine_t *player,
                                 mod_engine_channel_t *channel,
                                 unsigned int raw_period) {
    unsigned char note;

    if (raw_period == 0) {
        return;
    }
    note = _mod_find_note(player, raw_period);
    channel->target_note = note;
    channel->target_period = _mod_note_period(channel->finetune, note);
    if (channel->base_period == 0) {
        channel->base_note = note;
        channel->base_period = channel->target_period;
        channel->rendered_period = channel->base_period;
    }
}

// Step the volume up or down by one tick's worth.
//
// The parameter packs both directions into one byte, and the upper nibble wins
// when both are set. The change lands on base_volume because a slide accumulates
// across ticks.
static void _mod_volume_slide(mod_engine_channel_t *channel,
                              unsigned char parameter) {
    int volume;
    unsigned char up;
    unsigned char down;

    up = parameter >> 4;
    down = parameter & 0x0F;
    volume = channel->base_volume;
    if (up != 0) {
        volume += up;
    } else {
        volume -= down;
    }
    channel->base_volume = _mod_clamp_volume(volume);
    channel->rendered_volume = channel->base_volume;
}

// Move the pitch one step toward the portamento target, stopping exactly on it.
//
// The direction is decided by comparing periods, and each step is clamped to the
// target so the slide never overshoots. With glissando enabled the audible pitch
// snaps to the nearest whole semitone while the underlying slide stays smooth.
static void _mod_tone_portamento(mod_engine_channel_t *channel) {
    unsigned int amount;

    amount = channel->tone_porta_memory;
    if (amount == 0 || channel->target_period == 0) {
        return;
    }
    if (channel->base_period < channel->target_period) {
        unsigned int next;

        next = channel->base_period + amount;
        channel->base_period =
            next > channel->target_period ? channel->target_period : next;
    } else if (channel->base_period > channel->target_period) {
        int next;

        next = (int)channel->base_period - amount;
        channel->base_period =
            next < (int)channel->target_period
            ? channel->target_period : (unsigned int)next;
    }
    channel->rendered_period = channel->base_period;
    if (channel->base_period == channel->target_period &&
        channel->target_note != MOD_ENGINE_NO_NOTE) {
        channel->base_note = channel->target_note;
    }
    if (channel->glissando) {
        unsigned char note;

        note = _mod_nearest_tuned_note(channel->finetune,
                                       channel->base_period);
        channel->rendered_period =
            _mod_note_period(channel->finetune, note);
    }
}

// Evaluate one of the three modulation waveforms at a phase, returning -255 to
// +255.
//
// Phase runs over 64 steps. The low five bits index the first half of the
// waveform and the sixth bit negates it, which is how each shape completes its
// cycle from half a table.
static int _mod_waveform(mod_engine_t *player,
                         unsigned char waveform,
                         unsigned char position) {
    unsigned char phase;
    int value;

    phase = position & 63;
    switch (waveform & 3) {
        case 0:
            // sine, the smoothest and by far the most commonly used shape
            value = _mod_sine[phase & 31];
            break;
        case 1:
            // ramp down, a straight line from full to zero across the half cycle
            value = 255 - ((phase & 31) << 3);
            break;
        case 2:
        default:
            // square, constant magnitude for the whole half cycle, and the
            // original player treated the unused fourth waveform as square too
            value = 255;
            break;
    }
    if (phase & 32) {
        value = -value;
    }
    (void)player;
    return value;
}

// Wobble the pitch around the note for this tick, then advance the phase.
//
// The result is written to rendered_period so the wobble never accumulates - the
// note it centres on is whatever base_period holds.
static void _mod_vibrato(mod_engine_t *player,
                         mod_engine_channel_t *channel) {
    int wave;
    int delta;

    wave = _mod_waveform(player, channel->vibrato_waveform,
                         channel->vibrato_position);
    delta = (wave * channel->vibrato_depth) / 128;
    channel->rendered_period =
        _mod_clamp_effective_period((int)channel->base_period + delta);
    channel->vibrato_position =
        (unsigned char)((channel->vibrato_position +
                         channel->vibrato_speed) & 63);
}

// wobble the volume around the note's level for this tick, then advance the
// phase, leaving base_volume untouched for the same reason vibrato does
static void _mod_tremolo(mod_engine_t *player,
                         mod_engine_channel_t *channel) {
    int wave;
    int delta;

    wave = _mod_waveform(player, channel->tremolo_waveform,
                         channel->tremolo_position);
    delta = (wave * channel->tremolo_depth) / 64;
    channel->rendered_volume =
        _mod_clamp_volume((int)channel->base_volume + delta);
    channel->tremolo_position =
        (unsigned char)((channel->tremolo_position +
                         channel->tremolo_speed) & 63);
}

// Run one of the sixteen extended E commands at the start of a row.
//
// Effect 14 is really sixteen separate effects sharing one number - the upper
// nibble of the parameter names the command and the lower nibble is its only
// argument. That leaves each one just four bits of range, which is why they all
// do small, one-shot things rather than anything sustained.
static void _mod_apply_tick_zero_extended(mod_engine_t *player,
                                          mod_engine_channel_t *channel,
                                          unsigned char parameter,
                                          unsigned char channel_index) {
    unsigned char command;
    unsigned char value;

    command = parameter >> 4;
    value = parameter & 0x0F;
    switch (command) {
        case 0x0:
            // E0 set filter, an Amiga-only analog low-pass with no equivalent
            // here, so it is recorded and ignored rather than approximated
            player->warning_flags |= MOD_PLR_WARNING_UNSUPPORTED_EFFECT;
            break;
        case 0x1:
            // E1 fine portamento up, a single small pitch step per row rather
            // than the continuous slide of effect 1
            if (value != 0) {
                channel->base_period =
                    _mod_clamp_slide_period(
                        (int)channel->base_period - value);
            }
            channel->rendered_period = channel->base_period;
            break;
        case 0x2:
            // E2 fine portamento down
            if (value != 0) {
                channel->base_period =
                    _mod_clamp_slide_period(
                        (int)channel->base_period + value);
            }
            channel->rendered_period = channel->base_period;
            break;
        case 0x3:
            // E3 glissando control, switching tone portamento between gliding
            // and stepping in semitones
            channel->glissando = value ? 1 : 0;
            break;
        case 0x4:
            // E4 vibrato waveform, where bit 2 also asks to keep the phase
            // across notes instead of restarting it
            channel->vibrato_waveform = value & 3;
            channel->vibrato_no_retrigger = (value & 4) ? 1 : 0;
            break;
        case 0x5:
            // E5 set finetune, overriding the tuning the sample carries
            channel->finetune =
                (signed char)(value < 8 ? value : (int)value - 16);
            break;
        case 0x6:
            // E6 pattern loop. A zero argument marks the row to come back to,
            // and a nonzero one asks for that many repeats. The counter is set
            // on the first pass and counted down after, so the marked span
            // plays value + 1 times in total.
            if (value == 0) {
                channel->loop_row = player->row;
            } else {
                if (channel->loop_count == 0) {
                    channel->loop_count = value;
                } else {
                    channel->loop_count--;
                }
                if (channel->loop_count > 0) {
                    player->pending_loop_row = channel->loop_row;
                }
            }
            break;
        case 0x7:
            // E7 tremolo waveform, mirroring E4 for the volume wobble
            channel->tremolo_waveform = value & 3;
            channel->tremolo_no_retrigger = (value & 4) ? 1 : 0;
            break;
        case 0x8:
            // E8 set panning, spreading the four available bits across the full
            // range so 15 reaches hard right
            channel->pan = (unsigned char)(value * 17);
            break;
        case 0x9:
            // E9 retrigger note every value ticks while the row lasts
            channel->retrigger_tick = value;
            break;
        case 0xA:
            // EA fine volume up, one step for the row rather than per tick
            channel->base_volume =
                _mod_clamp_volume((int)channel->base_volume + value);
            channel->rendered_volume = channel->base_volume;
            break;
        case 0xB:
            // EB fine volume down
            channel->base_volume =
                _mod_clamp_volume((int)channel->base_volume - value);
            channel->rendered_volume = channel->base_volume;
            break;
        case 0xC:
            // EC note cut, silencing the channel partway through the row. A
            // zero argument means cut immediately.
            channel->note_cut_tick = value;
            if (value == 0) {
                channel->base_volume = 0;
                channel->rendered_volume = 0;
            }
            break;
        case 0xD:
            // ED note delay, starting the note later in the row
            channel->note_delay_tick = value;
            break;
        case 0xE:
            // EE pattern delay, repeating the whole row value more times
            player->pattern_delay = value;
            break;
        case 0xF:
            // EF invert loop, a rarely used effect that rewrites sample data in
            // place, so it is deliberately not implemented
            player->warning_flags |= MOD_PLR_WARNING_UNSUPPORTED_EFFECT;
            break;
        default:
            break;
    }
    (void)channel_index;
}

// Handle the arrival of a new row - read every channel's cell, start notes, and
// apply the effects that act once rather than per tick.
//
// Order matters here. A sample is adopted before a note starts so the note uses
// it, a period is interpreted as either a new note or a slide target depending
// on the effect, and effects that change where the song goes next only record
// their request because the row has to finish first.
static void _mod_process_row(mod_engine_t *player) {
    unsigned char pattern;
    unsigned char channel_index;
    int pending_f_parameter;

    if (!player->playing || player->order >= player->module->song_length) {
        return;
    }

    pattern = player->module->order[player->order];
    player->pending_order = -1;
    player->pending_break_row = -1;
    player->pending_loop_row = -1;
    player->pattern_delay = 0;
    player->delay_cycle = 0;
    pending_f_parameter = -1;

    for (channel_index = 0;
         channel_index < player->module->channels;
         channel_index++) {
        mod_engine_channel_t *channel;
        mod_event_t event;
        unsigned char effect;
        unsigned char parameter;
        unsigned long offset;
        int tone_portamento;
        int delayed_note;

        channel = &player->channels[channel_index];
        channel->note_cut_tick = MOD_INVALID_TICK;
        channel->note_delay_tick = MOD_INVALID_TICK;
        channel->retrigger_tick = 0;
        channel->delayed_event_valid = 0;

        if (!mod_file_get_event(player->module, pattern, player->row,
                                channel_index, &event)) {
            player->playing = 0;
            player->finished = 0;
            player->failed = 1;
            return;
        }
        effect = event.effect;
        parameter = event.parameter;
        delayed_note = (effect == 0xE &&
                        (parameter >> 4) == 0xD);
        channel->effect = effect;
        channel->parameter = parameter;

        // a delayed note carries its sample with it, so adopting the sample now
        // would change the currently sounding note before the delay expires
        if (event.sample != MOD_FILE_NO_SAMPLE &&
            !(delayed_note && event.period != 0)) {
            _mod_select_sample(player, channel, event.sample);
        }

        // 9xx remembers its offset, so a later 900 repeats the previous jump
        if (effect == 0x9 && parameter != 0) {
            channel->sample_offset_memory = parameter;
        }

        if (effect == 0xE && (parameter >> 4) == 0x5) {
            unsigned char tune;

            tune = parameter & 0x0F;
            channel->finetune =
                (signed char)(tune < 8 ? tune : (int)tune - 16);
        }

        // 9xx starts the sample partway in, counted in 256-byte units
        offset = effect == 0x9
               ? (unsigned long)channel->sample_offset_memory * 256UL : 0UL;
        tone_portamento = (effect == 0x3 || effect == 0x5);

        // the same period byte means three different things depending on the
        // effect beside it - a destination to slide to, a note to start later, or
        // a note to start right now
        if (event.period != 0) {
            if (tone_portamento) {
                _mod_set_tone_target(player, channel, event.period);
            } else if (delayed_note) {
                _mod_latch_delayed_note(player, channel, &event);
            } else {
                _mod_trigger_note(player, channel, &event, offset);
            }
        }

        switch (effect) {
            case 0x8:
                channel->pan = parameter;
                break;
            case 0xB:
                // Bxx position jump, which also restarts at row zero
                player->pending_order = parameter;
                player->pending_break_row = 0;
                break;
            case 0xC:
                channel->base_volume =
                    _mod_clamp_volume(parameter);
                channel->rendered_volume = channel->base_volume;
                break;
            case 0xD:
                // Dxx pattern break. The row number is stored as two decimal
                // digits rather than hexadecimal, an original quirk that
                // modules were written around.
                player->pending_break_row =
                    ((parameter >> 4) * 10) + (parameter & 0x0F);
                if (player->pending_break_row > 63) {
                    player->pending_break_row = 0;
                }
                break;
            case 0xE:
                _mod_apply_tick_zero_extended(player, channel, parameter,
                                              channel_index);
                break;
            case 0xF:
                // Fxx sets speed or tempo, and is applied after the row so a
                // change cannot alter how the rest of this row is read.
                // Processing left-to-right means the highest channel wins.
                pending_f_parameter = parameter;
                break;
            default:
                break;
        }
        // a delay of zero ticks is no delay at all, so fire it immediately
        if (delayed_note && channel->note_delay_tick == 0 &&
            channel->delayed_event_valid) {
            _mod_fire_delayed_note(player, channel);
        }

        // start the row unmodulated, so a tick that applies no wobble sounds
        // exactly at the pitch and volume the score asked for
        channel->rendered_period = channel->base_period;
        channel->rendered_volume = channel->base_volume;
        _mod_update_step(player, channel);
    }

    if (pending_f_parameter >= 0) {
        if (pending_f_parameter == 0) {
            player->playing = 0;
            player->finished = 1;
        } else if (pending_f_parameter < 0x20) {
            player->speed = (unsigned char)pending_f_parameter;
        } else {
            player->bpm = (unsigned char)pending_f_parameter;
        }
    }
}

// forward declaration, because advancing a row can replay it for a pattern
// delay, which has to run a tick immediately
static void _mod_process_tick(mod_engine_t *player);

// Replay a row for a pattern delay, reapplying its one-shot extended effects.
//
// A delayed row repeats without being re-read, so the extended effects it holds
// have to be reapplied by hand. The pattern delay command itself is skipped,
// because reapplying it would extend the delay indefinitely.
static void _mod_prepare_delayed_cycle(mod_engine_t *player) {
    unsigned char i;

    for (i = 0; i < player->module->channels; i++) {
        mod_engine_channel_t *channel;

        channel = &player->channels[i];
        if (channel->effect == 0xE &&
            (channel->parameter >> 4) != 0xE) {
            _mod_apply_tick_zero_extended(player, channel,
                                          channel->parameter, i);
        }
    }
    _mod_process_tick(player);
}

// React to running off the end of the order table, either restarting the song
// or declaring it finished.
//
// Looping honours the module's own restart position rather than starting over
// from the top, since many songs have an intro they do not want repeated.
static void _mod_finish_or_loop_song(mod_engine_t *player) {
    if (player->loop_song) {
        unsigned char i;

        // pattern loop counters are per-pass state and must not survive
        for (i = 0; i < player->module->channels; i++) {
            player->channels[i].loop_row = 0;
            player->channels[i].loop_count = 0;
        }
        player->order = player->module->restart_position;
        if (player->order >= player->module->song_length) {
            player->order = 0;
        }
        player->row = 0;
        _mod_process_row(player);
    } else {
        player->playing = 0;
        player->finished = 1;
    }
}

// Decide which row plays next, resolving whatever the finished row requested.
//
// Requests are ranked rather than combined, because a row can ask for several
// contradictory things at once - a position jump wins outright, then a pattern
// break, then a pattern loop, and only if nothing was requested does the song
// simply move to the next row.
static void _mod_advance_row(mod_engine_t *player) {
    unsigned char old_order;

    // a pending pattern delay repeats this row before anything else happens
    if (player->delay_cycle < player->pattern_delay) {
        player->delay_cycle++;
        _mod_prepare_delayed_cycle(player);
        return;
    }

    // a loop asking to stay put while a jump asks to leave cannot both be
    // honoured, so record that the module is ambiguous and let the jump win
    if (player->pending_loop_row >= 0 &&
        (player->pending_order >= 0 || player->pending_break_row >= 0)) {
        player->warning_flags |= MOD_PLR_WARNING_PATTERN_CONFLICT;
    }

    old_order = player->order;
    if (player->pending_order >= 0) {
        player->order = (unsigned char)player->pending_order;
        player->row = player->pending_break_row >= 0
                    ? (unsigned char)player->pending_break_row : 0;
    } else if (player->pending_break_row >= 0) {
        player->order++;
        player->row = (unsigned char)player->pending_break_row;
    } else if (player->pending_loop_row >= 0) {
        player->row = (unsigned char)player->pending_loop_row;
    } else {
        player->row++;
        if (player->row >= MOD_FILE_ROWS_PER_PATTERN) {
            player->row = 0;
            player->order++;
        }
    }

    // leaving a pattern abandons any loop that was still counting inside it
    if (player->order != old_order &&
        player->order < player->module->song_length) {
        unsigned char i;

        for (i = 0; i < player->module->channels; i++) {
            player->channels[i].loop_row = 0;
            player->channels[i].loop_count = 0;
        }
    }
    if (player->order >= player->module->song_length) {
        _mod_finish_or_loop_song(player);
    } else {
        _mod_process_row(player);
    }
}

// Run every channel's continuous effects for one tick.
//
// This is where sustained effects actually do their work. Each tick starts from
// the unmodulated values so wobbles do not compound, then the running effect
// either nudges base_ to accumulate a change or writes rendered_ to shape just
// this tick.
static void _mod_process_tick(mod_engine_t *player) {
    unsigned char i;

    for (i = 0; i < player->module->channels; i++) {
        mod_engine_channel_t *channel;
        unsigned char effect;

        channel = &player->channels[i];
        effect = channel->effect;
        channel->rendered_period = channel->base_period;
        channel->rendered_volume = channel->base_volume;

        // scheduled one-shot actions land before the running effect
        if (channel->delayed_event_valid &&
            player->tick == channel->note_delay_tick) {
            _mod_fire_delayed_note(player, channel);
        }
        if (channel->note_cut_tick != MOD_INVALID_TICK &&
            player->tick == channel->note_cut_tick) {
            channel->base_volume = 0;
            channel->rendered_volume = 0;
        }
        if (channel->retrigger_tick != 0 &&
            player->tick != 0 &&
            (player->tick % channel->retrigger_tick) == 0) {
            _mod_retrigger(player, channel, 0);
        }

        switch (effect) {
            case 0x0:
                // 0xy arpeggio, cycling the base note and two semitone offsets
                // on successive ticks so a single channel suggests a chord
                if (channel->parameter != 0 &&
                    channel->base_period != 0) {
                    unsigned char cycle;
                    unsigned char offset;
                    unsigned char note;

                    cycle = player->tick % 3;
                    offset = cycle == 1
                           ? (channel->parameter >> 4)
                           : (cycle == 2
                              ? (channel->parameter & 0x0F) : 0);
                    note = _mod_nearest_tuned_note(channel->finetune,
                                                   channel->base_period) +
                           offset;
                    if (note > 35) {
                        note = 35;
                    }
                    channel->rendered_period =
                        _mod_note_period(channel->finetune, note);
                }
                break;
            case 0x1:
                // 1xx portamento up, shortening the period every tick
                if (channel->parameter != 0) {
                    channel->base_period =
                        _mod_clamp_slide_period(
                            (int)channel->base_period -
                            channel->parameter);
                }
                channel->rendered_period = channel->base_period;
                break;
            case 0x2:
                // 2xx portamento down
                if (channel->parameter != 0) {
                    channel->base_period =
                        _mod_clamp_slide_period(
                            (int)channel->base_period +
                            channel->parameter);
                }
                channel->rendered_period = channel->base_period;
                break;
            case 0x3:
                // 3xx tone portamento, sliding toward the target note. A zero
                // argument reuses the last speed given.
                if (channel->parameter != 0) {
                    channel->tone_porta_memory = channel->parameter;
                }
                _mod_tone_portamento(channel);
                break;
            case 0x4:
                // 4xy vibrato, where a zero nibble keeps the previous setting
                if (channel->parameter >> 4) {
                    channel->vibrato_speed = channel->parameter >> 4;
                }
                if (channel->parameter & 0x0F) {
                    channel->vibrato_depth =
                        channel->parameter & 0x0F;
                }
                _mod_vibrato(player, channel);
                break;
            case 0x5:
                // 5xy tone portamento plus volume slide, where the argument
                // belongs to the volume slide and the slide reuses its memory
                _mod_tone_portamento(channel);
                _mod_volume_slide(channel, channel->parameter);
                break;
            case 0x6:
                // 6xy vibrato plus volume slide, on the same terms
                _mod_vibrato(player, channel);
                _mod_volume_slide(channel, channel->parameter);
                break;
            case 0x7:
                // 7xy tremolo, the volume counterpart of vibrato
                if (channel->parameter >> 4) {
                    channel->tremolo_speed = channel->parameter >> 4;
                }
                if (channel->parameter & 0x0F) {
                    channel->tremolo_depth =
                        channel->parameter & 0x0F;
                }
                _mod_tremolo(player, channel);
                break;
            case 0xA:
                // Axy volume slide on its own
                _mod_volume_slide(channel, channel->parameter);
                break;
            default:
                break;
        }
        // whatever the effect did to the pitch, translate it into a mixer step
        _mod_update_step(player, channel);
    }
}

// move to the next tick, rolling over into the next row once the row has had
// its full complement of ticks
static void _mod_advance_tick(mod_engine_t *player) {
    if (!player->playing) {
        return;
    }
    player->tick++;
    if (player->tick >= player->speed) {
        player->tick = 0;
        _mod_advance_row(player);
    } else {
        _mod_process_tick(player);
    }
}

// wrap a voice that has run past the end of its sample or its loop
//
// A looping sample plays through to its end once and only then repeats the loop
// portion, which is why the first pass and later passes wrap against different
// boundaries. The modulo matters because a fast note can overshoot a short loop
// by more than one loop length in a single block. A sample with no loop simply
// stops sounding.
static void _mod_normalize_channel(mod_engine_channel_t *channel) {
    if (!channel->active) {
        return;
    }
    if (channel->sample_loop_length > 2UL) {
        if (!channel->loop_started &&
            channel->sample_position >= channel->sample_first_end) {
            channel->sample_position =
                channel->sample_loop_start +
                ((channel->sample_position - channel->sample_first_end) %
                 channel->sample_loop_length);
            channel->loop_started = 1;
        } else if (channel->loop_started &&
                   channel->sample_position >= channel->sample_loop_end) {
            channel->sample_position =
                channel->sample_loop_start +
                ((channel->sample_position - channel->sample_loop_end) %
                 channel->sample_loop_length);
        }
    } else if (channel->sample_position >= channel->sample_length) {
        channel->active = 0;
    }
}

// borrow the streaming window that covers this voice's current position
static int _mod_prepare_sample_view(mod_engine_t *player,
                                    mod_engine_channel_t *channel) {
    mod_file_t *mutable_module;
    mod_file_sample_view_t view;

    if (!channel->active) {
        return 1;
    }
    if (channel->playing_sample >= MOD_FILE_SAMPLE_COUNT) {
        LAST_ERROR = "MOD active channel has no playing sample";
        return 0;
    }

    mutable_module = (mod_file_t *)player->module;
    if (!mod_file_get_sample_view(mutable_module,
                                  channel->playing_sample,
                                  channel->sample_position,
                                  &view)) {
        return 0;
    }
    channel->sample_view = view.data;
    channel->sample_view_start = view.start;
    channel->sample_view_end = view.end;
    return 1;
}

// MIXER
//
// Mixing runs a block at a time, and within a block one voice at a time. That
// order is deliberate. Walking channel-by-channel lets a voice's position,
// step and volume stay in registers for hundreds of samples, where the obvious
// frame-by-frame arrangement would reload all of it for every output frame.
//
//   clear accumulators
//   for each voice - add its contribution across the whole block
//   convert accumulators to PCM in one pass
//
// The per-sample cost is held to two table reads and an add. Volume becomes a
// table row chosen once per block, master volume and clipping become the output
// table, and pitch advances in two 16-bit halves rather than one 32-bit value.
// Nothing in the inner loop multiplies or divides.
//
// Voices are summed into an int accumulator rather than clipped individually, so
// loud passages clip once at the end rather than distorting each voice.

// count how many frames a voice can play before it reaches a limit
//
// The mixer needs to know in advance where to stop, so it can run a stretch of
// samples with no bounds checking at all. Limits come from loop boundaries and
// from the end of the streaming window.
static unsigned long _mod_frames_before_limit(
                                    const mod_engine_channel_t *channel,
                                    unsigned long limit) {
    unsigned long delta;
    unsigned long needed;
    unsigned long step;

    delta = limit - channel->sample_position;
    if (delta > 32767UL) {
        delta = 32767UL;
    }
    needed = (delta << 16) - channel->sample_fraction;
    step = channel->step_fp ? channel->step_fp : 1UL;
    // One rounded-up division instead of a divide and a modulo. Callers only
    // pass a limit above the current position, so needed is at least one and
    // the result is never zero.
    return (needed + step - 1UL) / step;
}

// Advance a voice by whole frames without reading sample data. Identical to
// stepping the phase one frame at a time, which is what lets a silent voice
// skip the mixer completely.
static void _mod_advance_channel(mod_engine_channel_t *channel,
                                 unsigned int frames) {
    unsigned long total;

    total = (unsigned long)frames * channel->step_fp +
            channel->sample_fraction;
    channel->sample_position += total >> 16;
    channel->sample_fraction = total & 0xFFFFUL;
}

// Mix one voice into a single accumulator side. Phase advances as two 16-bit
// halves so the loop never touches 32-bit arithmetic, and the window is a
// normalized far pointer so fetching a sample is a plain indexed byte read.
static void _mod_mix_single(unsigned int accumulator_index,
                            unsigned int volume_base,
                            const unsigned char far *source,
                            unsigned int frames,
                            unsigned int step_whole,
                            unsigned int step_fraction,
                            unsigned int fraction) {
    unsigned int offset;

    offset = 0;
    while (frames--) {
        _mod_mix_accumulator[accumulator_index++] +=
            _mod_volume_table[volume_base + source[offset]];
        fraction += step_fraction;
        offset += step_whole;
        // an unsigned sum that wrapped is the carry out of the fractional half
        if (fraction < step_fraction) {
            offset++;
        }
    }
}

// mix a soft-panned stereo voice, where one sample fetch feeds two volume rows
static void _mod_mix_dual(unsigned int accumulator_index,
                          unsigned int left_base,
                          unsigned int right_base,
                          const unsigned char far *source,
                          unsigned int frames,
                          unsigned int step_whole,
                          unsigned int step_fraction,
                          unsigned int fraction) {
    unsigned int offset;
    unsigned int right_index;

    offset = 0;
    right_index = accumulator_index + MOD_RENDER_BLOCK_FRAMES;
    while (frames--) {
        unsigned int byte;

        byte = source[offset];
        _mod_mix_accumulator[accumulator_index++] +=
            _mod_volume_table[left_base + byte];
        _mod_mix_accumulator[right_index++] +=
            _mod_volume_table[right_base + byte];
        fraction += step_fraction;
        offset += step_whole;
        if (fraction < step_fraction) {
            offset++;
        }
    }
}

// Mix one voice across an entire block. Loop and window boundaries are split
// per voice, so a short looped sample no longer shortens the block for every
// other channel the way a shared frame limit did.
static int _mod_mix_channel(mod_engine_t *player,
                            mod_engine_channel_t *channel,
                            unsigned int frames) {
    mod_file_t *mutable_module;
    unsigned int left_volume;
    unsigned int right_volume;
    unsigned int left_base;
    unsigned int right_base;
    unsigned int done;

    if (!channel->active) {
        return 1;
    }

    // Tracker volume and pan hold still for a whole block, so pan folds into
    // the choice of volume rows once here rather than costing a multiply and a
    // divide per sample. Hard pan falls out as one row and a zero.
    if (player->master_volume == 0) {
        left_volume = 0;
        right_volume = 0;
    } else if (player->output_channels == 1) {
        left_volume = channel->rendered_volume;
        right_volume = 0;
    } else {
        left_volume = ((unsigned int)channel->rendered_volume *
                       (255U - channel->pan)) / 255U;
        right_volume = ((unsigned int)channel->rendered_volume *
                        channel->pan) / 255U;
    }
    left_base = left_volume
              ? (left_volume - 1) * MOD_SAMPLE_BYTE_COUNT : 0;
    right_base = right_volume
               ? (right_volume - 1) * MOD_SAMPLE_BYTE_COUNT : 0;

    mutable_module = (mod_file_t *)player->module;
    done = 0;
    while (done < frames) {
        const unsigned char huge *source_huge;
        const unsigned char far *source;
        unsigned long boundary;
        unsigned long limit;
        unsigned long source_linear;
        unsigned long safe_frames;
        unsigned int remaining;
        unsigned int run;

        _mod_normalize_channel(channel);
        if (!channel->active) {
            // the voice ended mid-block, the cleared accumulator already
            // holds silence for whatever frames are left
            break;
        }

        if (channel->sample_loop_length > 2UL) {
            boundary = channel->loop_started
                     ? channel->sample_loop_end
                     : channel->sample_first_end;
        } else {
            boundary = channel->sample_length;
        }
        if (boundary <= channel->sample_position) {
            LAST_ERROR = "MOD sample segment has no logical frame";
            return 0;
        }
        remaining = frames - done;

        if (left_volume == 0 && right_volume == 0) {
            safe_frames = _mod_frames_before_limit(channel, boundary);
            run = safe_frames < (unsigned long)remaining
                ? (unsigned int)safe_frames : remaining;
            _mod_advance_channel(channel, run);
            done += run;
            continue;
        }

        // Protect only the window this voice is about to read. Voices are
        // mixed one at a time, so the cache always has an eviction candidate.
        mod_file_begin_sample_view_block(mutable_module);
        if (!_mod_prepare_sample_view(player, channel)) {
            return 0;
        }

        limit = boundary < channel->sample_view_end
              ? boundary : channel->sample_view_end;
        source_huge = channel->sample_view +
                      (channel->sample_position -
                       channel->sample_view_start);
        source_linear = ((unsigned long)FP_SEG(source_huge) << 4) +
                        (unsigned long)FP_OFF(source_huge);
        source = (const unsigned char far *)
            MK_FP((unsigned int)(source_linear >> 4),
                  (unsigned int)(source_linear & 0x0FUL));
        {
            unsigned long address_limit;

            // hold every read inside one segment so the kernels can index the
            // window with a 16-bit offset
            address_limit = channel->sample_position +
                            (65536UL - (unsigned long)FP_OFF(source));
            if (limit > address_limit) {
                limit = address_limit;
            }
        }
        if (limit <= channel->sample_position) {
            LAST_ERROR = "MOD sample segment has no readable source byte";
            return 0;
        }

        safe_frames = _mod_frames_before_limit(channel, limit);
        run = safe_frames < (unsigned long)remaining
            ? (unsigned int)safe_frames : remaining;

        if (left_volume && right_volume) {
            _mod_mix_dual(done, left_base, right_base, source, run,
                          channel->step_whole, channel->step_fraction,
                          (unsigned int)channel->sample_fraction);
        } else if (left_volume) {
            _mod_mix_single(done, left_base, source, run,
                            channel->step_whole, channel->step_fraction,
                            (unsigned int)channel->sample_fraction);
        } else {
            _mod_mix_single(done + MOD_RENDER_BLOCK_FRAMES, right_base,
                            source, run, channel->step_whole,
                            channel->step_fraction,
                            (unsigned int)channel->sample_fraction);
        }
        _mod_advance_channel(channel, run);
        done += run;
    }
    return 1;
}

// Convert a finished block to PCM. The master table folds master volume,
// clamping, and the unsigned bias into one lookup, which is what keeps every
// division out of the audio path.
static void _mod_write_block(const mod_engine_t *player,
                             unsigned char *destination,
                             unsigned int frames) {
    const int *table;
    int bias;
    unsigned char *target;
    unsigned int frame;

    table = player->master_output_table;
    bias = player->master_mix_min;
    target = destination;
    if (player->output_channels == 1) {
        if (player->output_bits == 8) {
            for (frame = 0; frame < frames; frame++) {
                *target++ = (unsigned char)
                    table[_mod_mix_accumulator[frame] - bias];
            }
            return;
        }
        for (frame = 0; frame < frames; frame++) {
            int value;

            value = table[_mod_mix_accumulator[frame] - bias];
            *target++ = (unsigned char)(value & 0xFF);
            *target++ = (unsigned char)
                (((unsigned int)value >> 8) & 0xFF);
        }
        return;
    }
    if (player->output_bits == 8) {
        for (frame = 0; frame < frames; frame++) {
            *target++ = (unsigned char)
                table[_mod_mix_accumulator[frame] - bias];
            *target++ = (unsigned char)
                table[_mod_mix_accumulator[
                          MOD_RENDER_BLOCK_FRAMES + frame] - bias];
        }
        return;
    }
    for (frame = 0; frame < frames; frame++) {
        int left;
        int right;

        left = table[_mod_mix_accumulator[frame] - bias];
        right = table[_mod_mix_accumulator[
                          MOD_RENDER_BLOCK_FRAMES + frame] - bias];
        *target++ = (unsigned char)(left & 0xFF);
        *target++ = (unsigned char)(((unsigned int)left >> 8) & 0xFF);
        *target++ = (unsigned char)(right & 0xFF);
        *target++ = (unsigned char)(((unsigned int)right >> 8) & 0xFF);
    }
}

// mix one block of frames from every voice and write it out as PCM
static int _mod_render_block(mod_engine_t *player,
                             unsigned char *destination,
                             unsigned int frames) {
    unsigned char channel_index;
    unsigned int bytes;

    // clearing first means a voice that falls silent partway through the block,
    // or never plays at all, needs no special handling later
    bytes = frames * (unsigned int)sizeof(int);
    memset(_mod_mix_accumulator, 0, bytes);
    if (player->output_channels != 1) {
        memset(&_mod_mix_accumulator[MOD_RENDER_BLOCK_FRAMES], 0, bytes);
    }
    for (channel_index = 0;
         channel_index < player->module->channels;
         channel_index++) {
        if (!_mod_mix_channel(player,
                              &player->channels[channel_index],
                              frames)) {
            return 0;
        }
    }
    _mod_write_block(player, destination, frames);
    return 1;
}

// Build the sample scaling table, one row per tracker volume.
//
// Each entry is a sample byte already scaled to its volume, so the mixer reads
// the answer instead of computing it. Building it costs 16 KiB of memory and a
// moment at startup, and removes a multiply, a sign test and a shift from every
// sample of every voice. The table is shared, so it is built only once.
static void _mod_build_volume_table(void) {
    unsigned int volume;
    unsigned int byte;

    if (_mod_volume_table_ready) {
        return;
    }
    for (volume = 1; volume <= MOD_VOLUME_ROWS; volume++) {
        unsigned int base;

        base = (volume - 1) * MOD_SAMPLE_BYTE_COUNT;
        for (byte = 0; byte < MOD_SAMPLE_BYTE_COUNT; byte++) {
            int raw;
            int scaled;

            raw = byte < 128 ? (int)byte : (int)byte - 256;
            scaled = raw * (int)volume;
            // Truncate toward zero, matching the arithmetic the per-sample
            // path used before the table replaced it. Volume 64 on the
            // extreme sample values still lands inside a signed char.
            _mod_volume_table[base + byte] = (signed char)
                (scaled < 0 ? -((-scaled) >> 6) : (scaled >> 6));
        }
    }
    _mod_volume_table_ready = 1;
}

// Precompute the sample advance for every period the note tables can produce.
//
// Two divisions per pitch change would otherwise be paid every tick on every
// channel. Doing them once at initialization turns the common case into a single
// array lookup, at the cost of a table that depends on the output rate.
static void _mod_build_step_table(mod_engine_t *player) {
    unsigned int period;

    for (period = MOD_ENGINE_STEP_PERIOD_MIN;
         period <= MOD_ENGINE_STEP_PERIOD_MAX;
         period++) {
        unsigned long frequency_x256;
        unsigned long step;

        frequency_x256 = (MOD_CLOCK_PAL * 256UL) / period;
        step = (frequency_x256 * 256UL) / player->output_rate;
        if (step == 0) {
            step = 1;
        }
        player->step_table[period - MOD_ENGINE_STEP_PERIOD_MIN] = step;
    }
}

// Precompute the output byte or word for every mix value a block can produce.
//
// This folds three separate steps into one lookup: scaling by master volume,
// clipping to the output range, and converting to the unsigned or 16-bit form
// the hardware expects. Because the accumulator range is bounded by the channel
// count, the whole domain fits in a small table, so the output pass never has to
// scale or test anything. It must be rebuilt whenever master volume changes.
static void _mod_build_master_table(mod_engine_t *player) {
    int mix;
    int channels;

    channels = player->module->channels;
    player->master_mix_min = -128 * channels;
    player->master_mix_max = 127 * channels;
    for (mix = player->master_mix_min;
         mix <= player->master_mix_max;
         mix++) {
        int scaled;

        if (player->master_volume == 255) {
            scaled = mix;
        } else if (player->master_volume == 0) {
            scaled = 0;
        } else {
            scaled = (int)(((long)mix *
                            player->master_volume) / 255L);
        }
        if (player->output_bits == 8) {
            if (scaled < -128) scaled = -128;
            if (scaled > 127) scaled = 127;
            player->master_output_table[
                mix - player->master_mix_min] = scaled + 128;
        } else {
            long output;

            output = scaled * 256L;
            if (output < -32768L) output = -32768L;
            if (output > 32767L) output = 32767L;
            player->master_output_table[
                mix - player->master_mix_min] = (int)output;
        }
    }
}

// bind the engine to a module and an output format, building the lookup tables
// that both of those decide
static int _mod_initialize(mod_engine_t *player,
                           const mod_file_t *module,
                           unsigned int output_rate,
                           unsigned char output_bits,
                           unsigned char output_channels,
                           int loop_song) {
    if (!player || !module ||
        !module->pattern_data ||
        module->xms_handle == 0 || !module->sample_cache ||
        module->sample_cache_stride < MOD_FILE_CACHE_WINDOW_MINIMUM ||
        module->sample_cache_slot_count < module->channels ||
        output_rate < MOD_MIN_OUTPUT_RATE ||
        (output_bits != 8 && output_bits != 16) ||
        (output_channels != 1 && output_channels != 2)) {
        LAST_ERROR = "Invalid MOD player configuration";
        return 0;
    }

    memset(player, 0, sizeof(*player));
    player->module = module;
    player->output_rate = output_rate;
    player->output_bits = output_bits;
    player->output_channels = output_channels;
    player->loop_song = loop_song ? 1 : 0;
    player->master_volume = 255;
    _mod_build_volume_table();
    _mod_build_step_table(player);
    _mod_build_master_table(player);
    return 1;
}

// rewind to the top of the song and read its first row, leaving the engine ready
// to render from frame zero
static void _mod_reset(mod_engine_t *player) {
    unsigned char i;

    if (!player || !player->module) {
        return;
    }
    for (i = 0; i < MOD_FILE_MAX_CHANNELS; i++) {
        _mod_reset_channel(&player->channels[i], i);
    }
    player->order = 0;
    player->row = 0;
    player->tick = 0;
    player->speed = 6;
    player->bpm = 125;
    player->playing = 1;
    player->finished = 0;
    player->failed = 0;
    player->pattern_delay = 0;
    player->delay_cycle = 0;
    player->pending_order = -1;
    player->pending_break_row = -1;
    player->pending_loop_row = -1;
    player->tick_phase = 0;
    player->rendered_frames = 0;
    player->warning_flags = 0;
    _mod_process_row(player);
}

// stop the sequencer without disturbing anything else, so the position and
// channel state remain readable afterwards
static void _mod_stop(mod_engine_t *player) {
    if (!player) {
        return;
    }
    player->playing = 0;
}

// Render frames of PCM, advancing the sequencer as the audio clock reaches each
// tick.
//
// This is where the score and the audio meet. A request is chopped into blocks
// that never straddle a tick boundary, so effects always take effect at exactly
// the right frame. Because the tick clock is driven by frames produced rather
// than elapsed time, the output is identical no matter how the caller sizes its
// requests.
static int _mod_render(mod_engine_t *player,
                       unsigned char *destination,
                       unsigned long requested_frames,
                       unsigned long *produced_frames) {
    unsigned long produced;
    unsigned int frame_bytes;

    if (produced_frames) {
        *produced_frames = 0;
    }
    if (!player || !destination || !produced_frames ||
        !player->module || player->output_rate == 0) {
        LAST_ERROR = "Invalid MOD render request";
        return 0;
    }
    if (player->failed) {
        LAST_ERROR = "MOD player is in a failed state";
        return 0;
    }

    frame_bytes = player->output_channels *
                  (player->output_bits / 8);
    if (requested_frames > 65535UL / frame_bytes) {
        LAST_ERROR = "MOD render request exceeds a near PCM buffer";
        return 0;
    }

    produced = 0;
    while (produced < requested_frames && player->playing) {
        unsigned long threshold;
        unsigned long increment;
        unsigned long needed;
        unsigned long frames_to_tick;
        unsigned long segment;
        unsigned int byte_offset;

        // Ticks arrive at 2 * BPM / 5 per second. Rather than dividing to find
        // the frames per tick and accumulating rounding error, each frame adds
        // 2 * BPM to a running total that fires at 5 * rate. The arithmetic is
        // exact, so tempo never drifts however long the song plays.
        threshold = 5UL * player->output_rate;
        increment = 2UL * player->bpm;
        if (increment == 0) {
            LAST_ERROR = "MOD player has an invalid zero tick rate";
            return 0;
        }
        needed = threshold - player->tick_phase;
        frames_to_tick = (needed + increment - 1UL) / increment;
        if (frames_to_tick == 0) {
            frames_to_tick = 1;
        }
        segment = requested_frames - produced;
        if (segment > frames_to_tick) {
            segment = frames_to_tick;
        }
        if (segment > MOD_RENDER_BLOCK_FRAMES) {
            segment = MOD_RENDER_BLOCK_FRAMES;
        }

        byte_offset = (unsigned int)(produced * frame_bytes);
        if (!_mod_render_block(player, destination + byte_offset,
                               (unsigned int)segment)) {
            player->playing = 0;
            player->finished = 0;
            player->failed = 1;
            return 0;
        }
        produced += segment;
        player->rendered_frames += segment;
        player->tick_phase += segment * increment;

        if (player->tick_phase >= threshold) {
            player->tick_phase -= threshold;
            _mod_advance_tick(player);
            if (player->failed) {
                *produced_frames = produced;
                return 0;
            }
        }
    }

    *produced_frames = produced;
    return 1;
}

// copy the engine's playback position and health into a caller-owned snapshot
static void _mod_get_status(const mod_engine_t *player,
                            mod_engine_status_t *status) {
    if (!status) {
        return;
    }
    memset(status, 0, sizeof(*status));
    if (!player || !player->module) {
        return;
    }

    status->order = player->order;
    status->pattern = player->order < player->module->song_length
                    ? player->module->order[player->order] : 0;
    status->row = player->row;
    status->tick = player->tick;
    status->speed = player->speed;
    status->bpm = player->bpm;
    status->playing = player->playing;
    status->finished = player->finished;
    status->failed = player->failed;
    status->rendered_frames = player->rendered_frames;
    status->warning_flags = player->warning_flags;
}


// virtual WAV bridge
//
// The streaming backend was written to play WAV files, and knows how to keep a
// DMA ring fed from one. Rather than teach it about modules, the player presents
// itself as a WAV whose samples happen to be generated on request - a wav_t with
// a callback in place of a file. The backend asks for a range of samples, the
// callback renders exactly that range, and neither side needs to know about the
// other.
//
// Two details make it work. The length is advertised as effectively infinite
// until the song actually ends, because a module's length in frames is not known
// until it has been played. And the state is laid out so the wav_t sits first,
// letting the callback recover the player by casting the pointer it was handed.

typedef struct {
    // must remain first - the virtual callback recovers the owner by casting
    // its wav_t pointer back to this private container
    wav_t virtual_wav;

    mod_file_t module;              // the loaded module, owned here
    mod_engine_t engine;            // sequencer and mixer, owned here
    mod_plr_config_t config;        // what the application asked for
    unsigned int effective_rate;    // what the hardware will really produce
    unsigned char *pcm_buffer;      // staging buffer the backend copies from
    unsigned long pcm_capacity_frames; // frames that buffer can hold
    unsigned char initialized;      // nonzero once setup completed
    unsigned char playing;          // nonzero while the stream is running
    unsigned char paused;           // nonzero while hardware playback is held
    unsigned char producer_finished; // nonzero once the song rendered its last frame
    unsigned char producer_failed;  // nonzero when rendering failed
    unsigned char backend_failed;   // nonzero when the hardware stream failed
} mod_plr_state_t;

// assigned to LAST_ERROR after a successful operation, so a stale message from
// an earlier failure is not mistaken for a new one
static const char _mod_plr_no_error[] = "No error";

// accept only the ring sizes the streaming backend defines, so an arbitrary
// number cannot reach the DMA allocator
static int _mod_plr_buffer_size_valid(sfx_buffer_size_t size) {
    return size == SFX_BUFFER_ADAPTIVE ||
           size == SFX_BUFFER_512B ||
           size == SFX_BUFFER_1KB ||
           size == SFX_BUFFER_2KB ||
           size == SFX_BUFFER_4KB ||
           size == SFX_BUFFER_8KB ||
           size == SFX_BUFFER_16KB;
}

// Work out the rate the hardware will really run at, which is not always the
// rate that was asked for.
//
// SB16-class hardware takes a rate directly. Everything earlier is programmed
// with a single-byte time constant, so only certain rates are reachable and a
// request lands on the nearest one. Stereo halves it again, because those DSPs
// alternate between the two channels from one stream.
//
// The engine must mix at the real rate or every note plays at the wrong pitch,
// which is why this is derived by running the same conversion the hardware
// setup will perform and then reversing it.
static unsigned int _mod_plr_effective_rate(unsigned int requested_rate,
                                             unsigned char channels) {
    unsigned long divisor;
    unsigned long transfer_rate;
    unsigned long quotient;
    unsigned char time_constant;
    unsigned int denominator;

    if (sbr_device.config.version >= SBR_VERSION_16) {
        return requested_rate;
    }

    divisor = sfx_sbpro_time_compensation(sbr_device.config.version,
                                           requested_rate, channels);
    if (divisor == 0) {
        return 0;
    }
    quotient = 1000000UL / divisor;
    if (quotient == 0 || quotient > 256UL) {
        return 0;
    }
    time_constant =
        (unsigned char)(256U - (unsigned int)quotient);
    denominator = 256U - (unsigned int)time_constant;
    if (denominator == 0) {
        return 0;
    }
    transfer_rate = 1000000UL / denominator;
    if (channels == 2) {
        transfer_rate /= 2UL;
    }
    if (transfer_rate == 0 || transfer_rate > 65535UL) {
        return 0;
    }
    return (unsigned int)transfer_rate;
}

// Produce the frames the streaming backend just asked for.
//
// This is the callback the virtual WAV exposes, and the only place audio is ever
// rendered. It runs from foreground service, never from an interrupt, because
// rendering reaches into XMS.
//
// The two consistency checks matter more than they look. A request larger than
// the staging buffer would overrun it, and a request that does not begin exactly
// where the last one ended would mean the backend and the sequencer disagree
// about how much audio exists, which would be heard as a skip.
static int _mod_plr_virtual_render(wav_t *wav,
                                   unsigned long start_sample,
                                   unsigned long num_samples) {
    mod_plr_state_t *state;
    unsigned long produced;

    if (!wav) {
        LAST_ERROR = "Invalid MOD virtual WAV callback";
        return 0;
    }
    state = (mod_plr_state_t *)wav;
    if (!state->initialized || !state->playing || state->paused ||
        !state->pcm_buffer) {
        LAST_ERROR = "MOD producer is not ready for a stream refill";
        return 0;
    }
    if (num_samples > state->pcm_capacity_frames) {
        LAST_ERROR = "MOD backend requested more frames than the PCM buffer";
        state->backend_failed = 1;
        return 0;
    }
    if (start_sample != state->engine.rendered_frames) {
        LAST_ERROR = "MOD backend and player sample clocks diverged";
        state->producer_failed = 1;
        return 0;
    }

    produced = 0;
    if (!_mod_render(&state->engine, state->pcm_buffer,
                     num_samples, &produced)) {
        state->producer_failed = 1;
        return 0;
    }
    if (produced == 0) {
        LAST_ERROR = "MOD producer reached EOF without a final PCM frame";
        state->producer_failed = 1;
        return 0;
    }

    wav->loaded_samples = (unsigned char far *)state->pcm_buffer;
    wav->num_loaded_samples = produced;
    wav->is_external_buffer = 1;

    if (state->engine.finished) {
        // Publish the discovered finite length during the callback that
        // produced the final frames. DBL can then mark this slot LAST.
        wav->num_samples = start_sample + produced;
        state->producer_finished = 1;
    }
    return 1;
}

// Describe the generated audio as a WAV so the streaming backend can play it.
//
// The length is advertised as effectively infinite because a module's real length
// is only discovered by playing it. The render callback replaces it with the true
// value on the pass that produces the final frames, which is what lets the
// backend recognize the last block and stop cleanly.
static void _mod_plr_prepare_virtual_wav(mod_plr_state_t *state) {
    wav_t *wav;

    wav = &state->virtual_wav;
    memset(wav, 0, sizeof(*wav));
    strcpy(wav->filename, "<MOD generated PCM>");
    wav->format.fmt_size = 16;
    wav->format.format_tag = WAV_FORMAT_PCM;
    wav->format.channels = state->config.channels;
    // Advertise the REQUESTED rate, not effective_rate. DBL re-applies
    // sfx_sbpro_time_compensation() when programming the DSP, reproducing the
    // same effective DAC rate the engine uses. Using effective_rate here
    // would double-compensate SB Pro timing.
    wav->format.sample_rate = state->config.sample_rate;
    wav->format.bits_per_sample = state->config.bits_per_sample;
    wav->format.block_align =
        state->config.channels * (state->config.bits_per_sample / 8);
    wav->format.byte_rate =
        (unsigned long)state->config.sample_rate * wav->format.block_align;
    wav->num_samples = ULONG_MAX;
    wav->is_loaded = 1;
    wav->is_external_buffer = 1;
    wav->get_samples_range = _mod_plr_virtual_render;
}

int mod_plr_initialize(mod_plr_t *player,
                       const char *filename,
                       const mod_plr_config_t *config) {
    mod_plr_state_t *state;
    mod_plr_config_t selected;
    unsigned long pcm_bytes;
    unsigned int block_align;
    unsigned int backend_bytes;

    if (!player || !filename || !filename[0] ||
        !sbr_device.config.is_initialized ||
        sbr_device.config.version == SBR_VERSION_UNKNOWN) {
        LAST_ERROR = "Invalid MOD player initialization state";
        return 0;
    }
    if (player->state) {
        LAST_ERROR = "MOD player is already initialized";
        return 0;
    }
    if (sbr_device.dbl || sbr_device.sgl || sbr_device.mxr_pool ||
        sbr_device.voice_pool) {
        LAST_ERROR = "Another PCM owner is already attached to Sound Blaster";
        return 0;
    }

    if (config) {
        selected = *config;
    } else {
        // conservative fallback for a caller that has no preference, chosen to
        // leave a modest machine enough foreground time to keep the ring fed
        selected.sample_rate = 11025;
        selected.bits_per_sample = 8;
        selected.channels = 2;
        selected.buffer_size = SFX_BUFFER_16KB;
        selected.loop_song = 0;
        selected.initial_volume = 255;
    }
    if (selected.sample_rate == 0 ||
        (sbr_device.config.version >= SBR_VERSION_16 &&
         selected.sample_rate < 5000U) ||
        (selected.bits_per_sample != 8 &&
         selected.bits_per_sample != 16) ||
        (selected.channels != 1 && selected.channels != 2) ||
        !_mod_plr_buffer_size_valid(selected.buffer_size)) {
        LAST_ERROR = "Invalid MOD output configuration";
        return 0;
    }

    state = (mod_plr_state_t *)malloc(sizeof(*state));
    if (!state) {
        LAST_ERROR = "Failed to allocate MOD player state";
        return 0;
    }
    memset(state, 0, sizeof(*state));
    state->config = selected;

    if (sbr_device.config.version == SBR_VERSION_1) {
        free(state);
        LAST_ERROR = "MOD playback requires DBL auto-init hardware";
        return 0;
    }

    if (!mod_file_load(&state->module, filename)) {
        free(state);
        return 0;
    }
    state->effective_rate =
        _mod_plr_effective_rate(selected.sample_rate, selected.channels);
    if (state->effective_rate == 0) {
        mod_file_unload(&state->module);
        free(state);
        LAST_ERROR = "Failed to derive the MOD hardware output rate";
        return 0;
    }
    if (!_mod_initialize(&state->engine, &state->module,
                         state->effective_rate,
                         selected.bits_per_sample,
                         selected.channels,
                         selected.loop_song)) {
        mod_file_unload(&state->module);
        free(state);
        return 0;
    }
    if (state->engine.master_volume != selected.initial_volume) {
        state->engine.master_volume = selected.initial_volume;
        _mod_build_master_table(&state->engine);
    }
    _mod_plr_prepare_virtual_wav(state);

    if (!sfx_dbl_initialize(&state->virtual_wav,
                            selected.buffer_size)) {
        mod_file_unload(&state->module);
        free(state);
        return 0;
    }
    backend_bytes =
        ((sfx_dbl_t *)sbr_device.dbl)->half_buffer_size;

    block_align = state->virtual_wav.format.block_align;
    if (block_align == 0 || backend_bytes < block_align) {
        sfx_dbl_deinitialize();
        mod_file_unload(&state->module);
        free(state);
        LAST_ERROR = "MOD backend buffer is smaller than one output frame";
        return 0;
    }

    state->pcm_capacity_frames = backend_bytes / block_align;
    pcm_bytes = state->pcm_capacity_frames * block_align;
    state->pcm_buffer = (unsigned char *)malloc((unsigned int)pcm_bytes);
    if (!state->pcm_buffer) {
        sfx_dbl_deinitialize();
        mod_file_unload(&state->module);
        free(state);
        LAST_ERROR = "Failed to allocate MOD PCM staging buffer";
        return 0;
    }

    state->virtual_wav.loaded_samples =
        (unsigned char far *)state->pcm_buffer;
    state->initialized = 1;
    player->state = state;
    LAST_ERROR = _mod_plr_no_error;
    return 1;
}

void mod_plr_play(mod_plr_t *player) {
    mod_plr_state_t *state;
    int started;

    if (!player || !player->state) {
        LAST_ERROR = "MOD player is not initialized";
        return;
    }
    state = (mod_plr_state_t *)player->state;
    if (state->playing) {
        mod_plr_stop(player);
    }

    _mod_reset(&state->engine);
    if (state->engine.master_volume != state->config.initial_volume) {
        state->engine.master_volume = state->config.initial_volume;
        _mod_build_master_table(&state->engine);
    }
    state->virtual_wav.num_samples = ULONG_MAX;
    state->virtual_wav.num_loaded_samples = 0;
    state->virtual_wav.samples_offset = 0;
    state->producer_finished = 0;
    state->producer_failed = 0;
    state->backend_failed = 0;
    state->paused = 0;
    if (state->engine.failed) {
        state->producer_failed = 1;
        state->playing = 0;
        return;
    }
    if (state->engine.finished) {
        state->virtual_wav.num_samples = 0;
        state->producer_finished = 1;
        state->playing = 0;
        LAST_ERROR = _mod_plr_no_error;
        return;
    }

    state->playing = 1;
    LAST_ERROR = _mod_plr_no_error;

    started = sfx_dbl_stream_start();
    if (!started) {
        // priming the ring calls the producer, so a failure here may already
        // belong to rendering rather than to the hardware
        if (!state->producer_failed) {
            state->backend_failed = 1;
        }
        state->playing = 0;
        _mod_reset(&state->engine);
        _mod_stop(&state->engine);
        return;
    }
}

sfx_stream_result_t mod_plr_service(mod_plr_t *player) {
    mod_plr_state_t *state;

    if (!player || !player->state) {
        LAST_ERROR = "MOD player is not initialized";
        return SFX_STREAM_STEP_ERROR;
    }
    state = (mod_plr_state_t *)player->state;
    if (state->producer_failed || state->backend_failed) {
        sfx_dbl_stream_stop();
        state->playing = 0;
        return SFX_STREAM_STEP_ERROR;
    }
    if (!state->playing) {
        return state->producer_finished || state->engine.finished
             ? SFX_STREAM_STEP_EOF : SFX_STREAM_STEP_ERROR;
    }
    if (state->paused) {
        return SFX_STREAM_STEP_OK;
    }

    {
        int active;

        // The pump refills the ring, which calls back into the producer, so a
        // rendering failure raised during the call is checked before anything
        // else. After that the result is simply whether the ring still runs.
        active = sfx_dbl_stream_is_active();
        if (state->producer_failed) {
            sfx_dbl_stream_stop();
            state->playing = 0;
            return SFX_STREAM_STEP_ERROR;
        }
        if (active) {
            return SFX_STREAM_STEP_OK;
        }
        state->playing = 0;
        if (state->producer_finished || state->engine.finished) {
            LAST_ERROR = _mod_plr_no_error;
            return SFX_STREAM_STEP_EOF;
        }
        // The ring stopped with song still to play, which means the refill
        // deadline was missed. The backend already set a describing LAST_ERROR.
        state->backend_failed = 1;
        sfx_dbl_stream_stop();
        return SFX_STREAM_STEP_ERROR;
    }
}

void mod_plr_pause(mod_plr_t *player) {
    mod_plr_state_t *state;
    int paused;

    if (!player || !player->state) {
        return;
    }
    state = (mod_plr_state_t *)player->state;
    if (!state->playing || state->paused) {
        return;
    }
    paused = sfx_dbl_stream_pause();
    if (!paused) {
        LAST_ERROR = "Hardware pause is available only on an active SB16 stream";
        return;
    }
    state->paused = 1;
}

void mod_plr_resume(mod_plr_t *player) {
    mod_plr_state_t *state;
    int resumed;

    if (!player || !player->state) {
        return;
    }
    state = (mod_plr_state_t *)player->state;
    if (!state->playing || !state->paused) {
        return;
    }
    // Resume may synchronously pump a READY/EMPTY transition. Permit the
    // virtual producer before entering the backend, and restore pause state
    // if the hardware operation is rejected.
    state->paused = 0;
    resumed = sfx_dbl_stream_resume();
    if (!resumed) {
        state->paused = 1;
        LAST_ERROR = "Failed to resume the MOD hardware stream";
        return;
    }
}

void mod_plr_stop(mod_plr_t *player) {
    mod_plr_state_t *state;

    if (!player || !player->state) {
        return;
    }
    state = (mod_plr_state_t *)player->state;
    sfx_dbl_stream_stop();
    _mod_reset(&state->engine);
    _mod_stop(&state->engine);
    state->virtual_wav.num_samples = ULONG_MAX;
    state->virtual_wav.num_loaded_samples = 0;
    state->playing = 0;
    state->paused = 0;
    state->producer_finished = 0;
    state->producer_failed = 0;
    state->backend_failed = 0;
    LAST_ERROR = _mod_plr_no_error;
}

void mod_plr_get_info(const mod_plr_t *player, mod_plr_info_t *info) {
    const mod_plr_state_t *state;

    if (!info) {
        return;
    }
    memset(info, 0, sizeof(*info));
    if (!player || !player->state) {
        return;
    }
    state = (const mod_plr_state_t *)player->state;
    strcpy(info->title, state->module.title);
    strcpy(info->signature, state->module.signature);
    info->module_channels = state->module.channels;
    info->song_length = state->module.song_length;
    info->pattern_count = state->module.pattern_count;
    info->requested_rate = state->config.sample_rate;
    info->effective_rate = state->effective_rate;
    info->output_bits = state->config.bits_per_sample;
    info->output_channels = state->config.channels;
    info->xms_image_bytes = state->module.resident_size;
    info->pattern_buffer_bytes = state->module.pattern_data_size;
    info->cache_window_size = state->module.sample_cache_stride;
    info->cache_slot_count = state->module.sample_cache_slot_count;
}

void mod_plr_get_status(const mod_plr_t *player,
                        mod_plr_status_t *status) {
    const mod_plr_state_t *state;
    mod_engine_status_t engine_status;

    if (!status) {
        return;
    }
    memset(status, 0, sizeof(*status));
    if (!player || !player->state) {
        return;
    }
    state = (const mod_plr_state_t *)player->state;
    _mod_get_status(&state->engine, &engine_status);
    status->order = engine_status.order;
    status->pattern = engine_status.pattern;
    status->row = engine_status.row;
    status->tick = engine_status.tick;
    status->speed = engine_status.speed;
    status->bpm = engine_status.bpm;
    status->playing = engine_status.playing;
    status->finished = engine_status.finished;
    status->failed = engine_status.failed;
    status->rendered_frames = engine_status.rendered_frames;
    status->warning_flags = engine_status.warning_flags;
    status->paused = state->paused;
    status->backend_active = state->playing;
}

int mod_plr_is_playing(mod_plr_t *player) {
    mod_plr_state_t *state;

    if (!player || !player->state) {
        return 0;
    }
    state = (mod_plr_state_t *)player->state;
    return state->playing ? 1 : 0;
}

int mod_plr_is_paused(mod_plr_t *player) {
    mod_plr_state_t *state;

    if (!player || !player->state) {
        return 0;
    }
    state = (mod_plr_state_t *)player->state;
    return state->paused ? 1 : 0;
}

unsigned char mod_plr_get_volume(mod_plr_t *player) {
    mod_plr_state_t *state;

    if (!player || !player->state) {
        return 0;
    }
    state = (mod_plr_state_t *)player->state;
    return state->config.initial_volume;
}

void mod_plr_set_volume(mod_plr_t *player, unsigned char volume) {
    mod_plr_state_t *state;

    if (!player || !player->state) {
        return;
    }
    state = (mod_plr_state_t *)player->state;
    state->config.initial_volume = volume;
    if (state->engine.master_volume != volume) {
        state->engine.master_volume = volume;
        _mod_build_master_table(&state->engine);
    }
}

void mod_plr_deinitialize(mod_plr_t *player) {
    mod_plr_state_t *state;

    if (!player || !player->state) {
        return;
    }
    state = (mod_plr_state_t *)player->state;
    if (state->playing || state->paused) {
        mod_plr_stop(player);
    }
    sfx_dbl_deinitialize();
    state->virtual_wav.loaded_samples = NULL;
    state->virtual_wav.is_external_buffer = 0;
    if (state->pcm_buffer) {
        free(state->pcm_buffer);
    }
    mod_file_unload(&state->module);
    memset(state, 0, sizeof(*state));
    free(state);
    player->state = NULL;
}
