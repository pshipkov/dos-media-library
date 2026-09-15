#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cmn.h"
#include "sbr.h"
#include "cmf_plr.h"

// read variable-length quantity from CMF data stream
// used in CMF files for timing and data length encoding
static int _read_variable_length(unsigned char **data,
            unsigned char *end, unsigned long *value_out) {
    unsigned long value = 0;
    unsigned char byte;
    int count = 0;

    if (!data || !*data || !end || !value_out) {
        LAST_ERROR = "Invalid CMF variable-length input";
        return 0;
    }

    while (*data < end) {
        byte = **data;
        (*data)++;
        value = (value << 7) | (byte & 0x7F);
        count++;

        if (!(byte & 0x80)) {
            *value_out = value;
            return 1;
        }

        // CMF VLQ uses at most 4 bytes (28 bits)
        if (count >= 4) {
            LAST_ERROR = "CMF variable-length quantity exceeds 4 bytes";
            return 0;
        }
    }

    LAST_ERROR = "Unexpected end of CMF variable-length quantity";
    return 0;
}

// recalculate microseconds per tick based on header timing mode and current tempo
static void _recalculate_tick_timing(cmf_plr_t *plr) {
    unsigned long usecs_per_tick = 0;

    if (!plr) {
        return;
    }

    if (plr->header.ticks_per_second > 0) {
        plr->timing_mode = CMF_PLR_TIMING_TICKS_PER_SECOND;
        usecs_per_tick = 1000000UL / (unsigned long)plr->header.ticks_per_second;
    } else if (plr->header.ticks_per_beat > 0 && plr->current_tempo > 0) {
        unsigned long usecs_per_beat = 60000000UL / (unsigned long)plr->current_tempo;
        plr->timing_mode = CMF_PLR_TIMING_TEMPO_TICKS_PER_BEAT;
        usecs_per_tick = usecs_per_beat / (unsigned long)plr->header.ticks_per_beat;
    } else {
        // fallback for malformed files
        plr->timing_mode = CMF_PLR_TIMING_TICKS_PER_SECOND;
        usecs_per_tick = 1000UL; // 1ms per tick
    }

    if (usecs_per_tick == 0) {
        usecs_per_tick = 1;
    }

    plr->usecs_per_tick = usecs_per_tick;
}

// schedule the next event by reading its delta-time and advancing plr->position to the event
// returns 1 on success, 0 on end-of-data or corruption
static int _schedule_next_event(cmf_plr_t *plr) {
    unsigned char *data_ptr;
    unsigned char *end;
    unsigned long delta_time = 0;

    if (!plr || !plr->music_data || plr->music_size == 0) {
        LAST_ERROR = "CMF music stream not initialized";
        return 0;
    }

    if (plr->position >= plr->music_size) {
        return 0;
    }

    data_ptr = &plr->music_data[plr->position];
    end = plr->music_data + plr->music_size;

    if (!_read_variable_length(&data_ptr, end, &delta_time)) {
        return 0;
    }

    plr->position = (unsigned long)(data_ptr - plr->music_data);
    plr->next_event_tick += delta_time;
    return 1;
}

// calculate total song length in ticks by summing delta-times (stops at End-of-Track if present)
static unsigned long _calculate_total_ticks(cmf_plr_t *plr) {
    unsigned char *data_ptr;
    unsigned char *end;
    unsigned char local_running_status = 0;
    unsigned long total = 0;

    if (!plr || !plr->music_data || plr->music_size == 0) {
        return 0;
    }

    data_ptr = plr->music_data;
    end = plr->music_data + plr->music_size;

    while (data_ptr < end) {
        unsigned long delta = 0;
        unsigned char status;
        unsigned char type;

        if (!_read_variable_length(&data_ptr, end, &delta)) {
            break;
        }
        total += delta;

        if (data_ptr >= end) {
            break;
        }

        status = *data_ptr;
        if (status >= 0x80) {
            local_running_status = status;
            data_ptr++;
        } else {
            status = local_running_status;
            if (status == 0) {
                break;
            }
        }

        if (status >= 0x80 && status <= 0xEF) {
            type = status & 0xF0;
            if (type == 0xC0 || type == 0xD0) {
                if (data_ptr + 1 > end) break;
                data_ptr += 1;
            } else {
                if (data_ptr + 2 > end) break;
                data_ptr += 2;
            }
        } else if (status == 0xFF) {
            unsigned char meta_type;
            unsigned long length = 0;

            local_running_status = 0;
            if (data_ptr >= end) break;
            meta_type = *data_ptr++;
            if (!_read_variable_length(&data_ptr, end, &length)) break;
            if (data_ptr + length > end) break;

            if (meta_type == 0x2F) {
                break; // End of Track
            }

            data_ptr += length;
        } else if (status == 0xF0 || status == 0xF7) {
            unsigned long length = 0;

            local_running_status = 0;
            if (!_read_variable_length(&data_ptr, end, &length)) break;
            if (data_ptr + length > end) break;
            data_ptr += length;
        } else {
            // unsupported system message - stop scanning
            break;
        }
    }

    return total;
}

// Reset per-MIDI-channel state (instrument selection, channel volume, pan)
// to defaults. cmf_plr_play() uses this for a true fresh start; paused playback
// is resumed only through cmf_plr_resume().
static void _reset_channel_state(cmf_plr_t *plr) {
    int i;

    for (i = 0; i < 16; i++) {
        plr->channel_instruments[i] = 0;
        plr->channel_volumes[i] = 127;
        plr->channel_pan[i] = 64;
    }
}

// Combined external channel gain = global_volume * channel_volume / 127.
// The note's velocity is no longer multiplied in here. It lives in its own
// FM attenuation slot (set by fm_note_on) and composes additively in TL.
static unsigned char _combined_channel_volume(cmf_plr_t *plr, unsigned char channel) {
    unsigned long v;

    v = (unsigned long)plr->global_volume * (unsigned long)plr->channel_volumes[channel];
    v /= 127UL;
    if (v > 127UL) v = 127UL;
    return (unsigned char)v;
}

static void _reset_voice_table(cmf_plr_t *plr) {
    int i;

    for (i = 0; i < CMF_PLR_MAX_VOICES; i++) {
        plr->voices[i].active = 0;
        plr->voices[i].keyed_on = 0;
        plr->voices[i].fm_channel = (unsigned char)i;
        plr->voices[i].midi_channel = 255;
        plr->voices[i].note = 0;
        plr->voices[i].velocity = 0;
        plr->voices[i].loaded_instrument = CMF_PLR_NO_INSTRUMENT;
        plr->voices[i].age = 0;
    }

    plr->voice_clock = 0;
}

// Find the voice currently keyed on for (midi_channel, note). Released but -
// still tracked voices are intentionally ignored. A note-off event should
// only release the matching key-down voice, not snap a release tail short.
static unsigned char _find_voice_for_note(cmf_plr_t *plr, unsigned char midi_channel, unsigned char note) {
    int i;

    for (i = 0; i < plr->fm_channel_count; i++) {
        if (plr->voices[i].active &&
            plr->voices[i].keyed_on &&
            plr->voices[i].midi_channel == midi_channel &&
            plr->voices[i].note == note) {
            return (unsigned char)i;
        }
    }

    return 255;
}

// Soft note-off: clear key bit but keep slot tracked so the allocator
// recognizes it as released and can prefer it over stealing keyed-on voices.
static void _key_off_voice(cmf_plr_t *plr, unsigned char voice_index) {
    if (voice_index < plr->fm_channel_count && plr->voices[voice_index].keyed_on) {
        fm_note_off(plr->voices[voice_index].fm_channel);
        plr->voices[voice_index].keyed_on = 0;
        // active stays 1, loaded_instrument cache stays valid for fast reuse
    }
}

// Full release: silence and forget all per-voice state including instrument cache.
static void _release_voice(cmf_plr_t *plr, unsigned char voice_index) {
    if (voice_index < plr->fm_channel_count) {
        if (plr->voices[voice_index].keyed_on) {
            fm_note_off(plr->voices[voice_index].fm_channel);
        }
        plr->voices[voice_index].active = 0;
        plr->voices[voice_index].keyed_on = 0;
        plr->voices[voice_index].midi_channel = 255;
        plr->voices[voice_index].note = 0;
        plr->voices[voice_index].velocity = 0;
        plr->voices[voice_index].loaded_instrument = CMF_PLR_NO_INSTRUMENT;
        plr->voices[voice_index].age = 0;
    }
}

// Allocate an FM voice in the following preference order:
//   1. truly free slot (active=0)
//   2. released slot (active=1, keyed_on=0) - reuse, preserve instrument cache
//   3. steal lowest-velocity oldest active slot
static unsigned char _allocate_voice(cmf_plr_t *plr) {
    int i;
    int free_idx = -1;
    int released_idx = -1;
    unsigned char best;

    for (i = 0; i < plr->fm_channel_count; i++) {
        if (!plr->voices[i].active) {
            free_idx = i;
            break;
        }
        if (released_idx < 0 && !plr->voices[i].keyed_on) {
            released_idx = i;
        }
    }

    if (free_idx >= 0) {
        return (unsigned char)free_idx;
    }

    if (released_idx >= 0) {
        // Reuse a released voice. Key is already off so no fm_note_off is
        // needed. Keep loaded_instrument so the caller can skip a reload
        // when the instrument matches.
        return (unsigned char)released_idx;
    }

    // every voice is sustained - steal the quietest, then oldest
    best = 0;
    for (i = 1; i < plr->fm_channel_count; i++) {
        if (plr->voices[i].velocity < plr->voices[best].velocity ||
            (plr->voices[i].velocity == plr->voices[best].velocity &&
             plr->voices[i].age < plr->voices[best].age)) {
            best = (unsigned char)i;
        }
    }

    plr->stolen_voice_count++;
    fm_note_off(plr->voices[best].fm_channel);
    return best;
}

// process single CMF event from music data stream
static int _process_cmf_event(cmf_plr_t *plr) {
    unsigned char status, channel, data1, data2;
    unsigned char fm_channel;
    unsigned char *end;

    if (plr->position >= plr->music_size) {
        return 0; // end of music data
    }

    end = plr->music_data + plr->music_size;

    status = plr->music_data[plr->position];

    // check for running status (data byte < 0x80 means use previous status)
    if (status >= 0x80) {
        // new status byte
        plr->running_status = status;
        plr->position++;
    } else {
        // running status - use previous status byte, don't advance position
        status = plr->running_status;
        if (status == 0) {
            LAST_ERROR = "Invalid CMF running status";
            return 0; // running status without a prior status byte
        }
    }

    // handle CMF channel messages (0x80-0xEF)
    if (status >= 0x80 && status <= 0xEF) {
        channel = status & 0x0F;

        switch (status & 0xF0) {
            case 0x80: // note off
                if (plr->position + 1 >= plr->music_size) {
                    LAST_ERROR = "Truncated CMF event data";
                    return 0;
                }
                data1 = plr->music_data[plr->position++]; // note number
                data2 = plr->music_data[plr->position++]; // velocity (unused)

                fm_channel = _find_voice_for_note(plr, channel, data1);
                if (fm_channel < plr->fm_channel_count) {
                    _key_off_voice(plr, fm_channel);
                }
                break;

            case 0x90: // note on
                if (plr->position + 1 >= plr->music_size) {
                    LAST_ERROR = "Truncated CMF event data";
                    return 0;
                }
                data1 = plr->music_data[plr->position++]; // note number
                data2 = plr->music_data[plr->position++]; // velocity

                if (data2 == 0) {
                    // velocity 0 = note off
                    fm_channel = _find_voice_for_note(plr, channel, data1);
                    if (fm_channel < plr->fm_channel_count) {
                        _key_off_voice(plr, fm_channel);
                    }
                } else {
                    unsigned char inst_num;
                    fm_channel = _allocate_voice(plr);
                    if (fm_channel < plr->fm_channel_count) {
                        inst_num = plr->channel_instruments[channel];
                        if (inst_num < plr->header.instrument_count &&
                            plr->voices[fm_channel].loaded_instrument != inst_num) {
                            fm_load_instrument(fm_channel, &plr->instruments[inst_num]);
                            plr->voices[fm_channel].loaded_instrument = inst_num;
                        }
                        fm_set_channel_pan(fm_channel, plr->channel_pan[channel]);
                        fm_set_channel_volume(fm_channel, _combined_channel_volume(plr, channel));
                        plr->voice_clock++;
                        plr->voices[fm_channel].active = 1;
                        plr->voices[fm_channel].keyed_on = 1;
                        plr->voices[fm_channel].midi_channel = channel;
                        plr->voices[fm_channel].note = data1;
                        plr->voices[fm_channel].velocity = data2;
                        plr->voices[fm_channel].age = plr->voice_clock;
                        fm_note_on(fm_channel, data1, data2);
                    }
                }
                break;

            case 0xB0: // control change
                if (plr->position + 1 >= plr->music_size) {
                    LAST_ERROR = "Truncated CMF event data";
                    return 0;
                }
                data1 = plr->music_data[plr->position++]; // controller number
                data2 = plr->music_data[plr->position++]; // value

                if (data1 == 7) {
                    // channel volume control - external gain only,
                    // velocity is preserved in the FM layer's own slot
                    unsigned char combined;
                    plr->channel_volumes[channel] = data2;
                    combined = _combined_channel_volume(plr, channel);
                    for (fm_channel = 0; fm_channel < plr->fm_channel_count; fm_channel++) {
                        if (plr->voices[fm_channel].active &&
                            plr->voices[fm_channel].midi_channel == channel) {
                            fm_set_channel_volume(plr->voices[fm_channel].fm_channel, combined);
                        }
                    }
                } else if (data1 == 10) {
                    // channel pan control - OPL3 only, ignored for OPL2
                    plr->channel_pan[channel] = data2;
                    for (fm_channel = 0; fm_channel < plr->fm_channel_count; fm_channel++) {
                        if (plr->voices[fm_channel].active &&
                            plr->voices[fm_channel].midi_channel == channel) {
                            fm_set_channel_pan(plr->voices[fm_channel].fm_channel, data2);
                        }
                    }
                }
                break;

            case 0xC0: // program change (instrument change)
                if (plr->position >= plr->music_size) {
                    LAST_ERROR = "Truncated CMF event data";
                    return 0;
                }
                data1 = plr->music_data[plr->position++]; // program number

                if (data1 < plr->header.instrument_count) {
                    plr->channel_instruments[channel] = data1;
                } else {
                    // this case should not happen if instrument_count is correct
                    // but as a safeguard, skip if it's out of bounds
                }
                break;

            default:
                // skip other CMF events with standard data lengths
                if ((status & 0xF0) == 0xA0 || (status & 0xF0) == 0xE0) {
                    if (plr->position + 1 >= plr->music_size) {
                        LAST_ERROR = "Truncated CMF event data";
                        return 0;
                    }
                    plr->position += 2; // skip 2 data bytes
                } else if ((status & 0xF0) == 0xD0) {
                    if (plr->position >= plr->music_size) {
                        LAST_ERROR = "Truncated CMF event data";
                        return 0;
                    }
                    plr->position += 1; // skip 1 data byte
                }
                break;
        }
    } else if (status == 0xFF) {
        unsigned char meta_type;
        unsigned long length;
        // meta events clear running status
        plr->running_status = 0;

        // handle meta events
        if (plr->position >= plr->music_size) {
            LAST_ERROR = "Truncated CMF meta event";
            return 0;
        }
        meta_type = plr->music_data[plr->position++];
        {
            unsigned char *data_ptr = &plr->music_data[plr->position];
            if (!_read_variable_length(&data_ptr, end, &length)) {
                return 0;
            }
            plr->position = data_ptr - plr->music_data;
        }

        if (plr->position + length > plr->music_size) {
            LAST_ERROR = "CMF meta event extends beyond track data";
            return 0;
        }

        if (meta_type == 0x2F) {
            // end of track
            return 0;
        } else if (meta_type == 0x51 && length == 3) {
            // tempo change (microseconds per quarter note)
            unsigned long microsec_per_beat = 
                ((unsigned long)plr->music_data[plr->position] << 16) |
                ((unsigned long)plr->music_data[plr->position + 1] << 8) |
                (unsigned long)plr->music_data[plr->position + 2];
            if (microsec_per_beat != 0UL) {
                plr->current_tempo = 60000000UL / microsec_per_beat;
                // apply tempo changes to timing only in tempo-based mode
                _recalculate_tick_timing(plr);
            }
        }

        // skip meta event data
        plr->position += length;
    } else if (status == 0xF0 || status == 0xF7) {
        // system exclusive (variable-length payload)
        unsigned long length;
        unsigned char *data_ptr = &plr->music_data[plr->position];
        plr->running_status = 0;
        if (!_read_variable_length(&data_ptr, end, &length)) {
            return 0;
        }
        plr->position = data_ptr - plr->music_data;
        if (plr->position + length > plr->music_size) {
            LAST_ERROR = "CMF system-exclusive event extends beyond track data";
            return 0;
        }
        plr->position += length;
    } else {
        // Invalid status byte - this indicates parser corruption
        LAST_ERROR = "Invalid CMF status byte";
        return 0; // stop processing due to corruption
    }

    return 1; // continue processing
}

// music player functions

int cmf_plr_initialize(cmf_plr_t *plr, const char *filename) {
    int i;
    unsigned char *music_data_temp = NULL;
    unsigned long music_size_temp = 0;
    fm_info_t fm_info;

    if (!plr || !filename) {
        LAST_ERROR = "Invalid CMF parameters";
        return 0;
    }

    // initialize player structure
    memset(plr, 0, sizeof(cmf_plr_t));

    // load CMF file (music_size_temp receives the size directly)
    if (!fm_cmf_load_from_file(filename, &plr->header, &plr->instruments, 
                         &music_data_temp, &music_size_temp, NULL, NULL, NULL)) {
        return 0;
    }

    // copy music data to player (fm_cmf_load_from_file allocates it)
    plr->music_data = music_data_temp;
    plr->music_size = music_size_temp;

    // validate music size
    if (plr->music_size == 0) {
        LAST_ERROR = "CMF file contains no music data";
        cmf_plr_deinitialize(plr);
        return 0;
    }

    _reset_channel_state(plr);

    fm_get_info(&fm_info);
    plr->fm_channel_count = fm_info.is_initialized ? fm_info.channel_count : 0;
    if (plr->fm_channel_count > CMF_PLR_MAX_VOICES) {
        plr->fm_channel_count = CMF_PLR_MAX_VOICES;
    }
    _reset_voice_table(plr);

    // initialize timing (CMF can be ticks-per-second or tempo-based depending on header)
    plr->current_tempo = plr->header.tempo ? plr->header.tempo : 120;
    plr->usec_remainder = 0;
    _recalculate_tick_timing(plr);

    plr->position = 0;
    plr->tick_counter = 0;
    plr->next_event_tick = 0;
    plr->global_volume = 100;
    plr->stolen_voice_count = 0;

    // precompute total song length in ticks (best-effort; stops at End-of-Track)
    plr->total_ticks = _calculate_total_ticks(plr);

    return 1;
}

int cmf_plr_play(cmf_plr_t *plr) {
    int i;
    fm_info_t fm_info;

    if (!sbr_device.config.is_initialized ||
        sbr_device.config.version == SBR_VERSION_UNKNOWN) {
        LAST_ERROR = "Sound Blaster device not initialized";
        return 0;
    }

    if (!plr) {
        LAST_ERROR = "Invalid CMF handle";
        return 0;
    }

    if (!plr->music_data) {
        LAST_ERROR = "CMF music data not initialized";
        return 0;
    }

    fm_get_info(&fm_info);
    if (!fm_info.is_initialized || fm_info.channel_count == 0) {
        LAST_ERROR = "FM synthesis not initialized";
        return 0;
    }
    plr->fm_channel_count = fm_info.channel_count;
    if (plr->fm_channel_count > CMF_PLR_MAX_VOICES) {
        plr->fm_channel_count = CMF_PLR_MAX_VOICES;
    }

    plr->is_playing = 1;
    plr->is_paused = 0;
    plr->running_status = 0;

    plr->position = 0;
    plr->tick_counter = 0;
    plr->usec_remainder = 0;
    plr->next_event_tick = 0;

    _reset_channel_state(plr);
    _reset_voice_table(plr);
    plr->stolen_voice_count = 0;

    // silence any FM channels still ringing from a previous play and clear
    // their cached external attenuation/pan so the new song starts clean
    for (i = 0; i < plr->fm_channel_count; i++) {
        fm_note_off((unsigned char)i);
        fm_set_channel_volume((unsigned char)i, 127);
        fm_set_channel_pan((unsigned char)i, 64);
    }

    plr->current_tempo = plr->header.tempo ? plr->header.tempo : 120;
    _recalculate_tick_timing(plr);
    plr->global_volume = 100;

    // schedule the first event (delta-time precedes event)
    if (!_schedule_next_event(plr)) {
        LAST_ERROR = "Failed to schedule first CMF event";
        cmf_plr_stop(plr);
        return 0;
    }

    return 1;
}

void cmf_plr_pause(cmf_plr_t *plr) {
    if (plr) {
        plr->is_paused = 1;
    }
}

void cmf_plr_resume(cmf_plr_t *plr) {
    if (plr) {
        plr->is_paused = 0;
    }
}

void cmf_plr_stop(cmf_plr_t *plr) {
    int i;

    if (!plr) return;

    // CMF playback stopped - cleanup complete
    plr->is_playing = 0;
    plr->is_paused = 0;
    plr->position = 0;
    plr->tick_counter = 0;
    plr->next_event_tick = 0;

    // reset running status
    plr->running_status = 0;

    if (sbr_device.config.is_initialized &&
        sbr_device.config.version != SBR_VERSION_UNKNOWN) {
        for (i = 0; i < plr->fm_channel_count; i++) {
            fm_note_off(i);
        }
    }

    _reset_voice_table(plr);

}

int cmf_plr_update(cmf_plr_t *plr, unsigned int milliseconds_elapsed) {
    unsigned long ticks_elapsed;
    unsigned long usecs_total;

    if (!sbr_device.config.is_initialized ||
        sbr_device.config.version == SBR_VERSION_UNKNOWN) {
        LAST_ERROR = "Sound Blaster device not initialized";
        return 0;
    }

    if (!plr) {
        LAST_ERROR = "Invalid CMF handle";
        return 0;
    }

    if (!plr->is_playing) {
        return 0; // not playing
    }

    if (plr->is_paused) {
        return 1; // paused but still playing
    }

    // convert elapsed time to ticks with remainder preservation to avoid drift
    // usecs_per_tick holds microseconds per CMF tick:
    // ticks = (usecs_total / usecs_per_tick)
    usecs_total = (unsigned long)milliseconds_elapsed * 1000UL;
    usecs_total += plr->usec_remainder;
    ticks_elapsed = usecs_total / plr->usecs_per_tick;
    plr->usec_remainder = usecs_total % plr->usecs_per_tick;
    plr->tick_counter += ticks_elapsed;

    // process all events that should occur by now
    while (plr->is_playing && plr->tick_counter >= plr->next_event_tick) {
        // process the event at the current position
        if (!_process_cmf_event(plr)) {
            // end of music or error
            cmf_plr_stop(plr);
            return 0;
        }

        // schedule the next event (reads its delta-time)
        if (!_schedule_next_event(plr)) {
            cmf_plr_stop(plr);
            return 0;
        }
    }

    return 1;
}

void cmf_plr_deinitialize(cmf_plr_t *plr) {
    if (!plr) return;

    if (plr->instruments) {
        free(plr->instruments);
        plr->instruments = NULL;
    }

    if (plr->music_data) {
        free(plr->music_data);
        plr->music_data = NULL;
    }

    memset(plr, 0, sizeof(cmf_plr_t));
}

void cmf_plr_get_status(cmf_plr_t *plr, unsigned long *position_ticks, unsigned long *total_ticks) {
    if (!plr) return;

    if (position_ticks) {
        *position_ticks = plr->tick_counter;
    }

    if (total_ticks) {
        *total_ticks = plr->total_ticks;
    }
}

int cmf_plr_is_playing(cmf_plr_t *plr) {
    if (!plr) return 0;
    return plr->is_playing;
}

int cmf_plr_is_paused(cmf_plr_t *plr) {
    if (!plr) return 0;
    return plr->is_paused;
}

// volume control functions

unsigned char cmf_plr_get_volume(cmf_plr_t *plr) {
    if (!plr) {
        return 0;
    }

    return plr->global_volume;
}

void cmf_plr_set_volume(cmf_plr_t *plr, unsigned char volume) {
    int i;

    if (!sbr_device.config.is_initialized ||
        sbr_device.config.version == SBR_VERSION_UNKNOWN ||
        !plr ||
        volume > 127) {
        return;
    }

    plr->global_volume = volume;

    // Push the new combined channel gain into every active FM voice.
    // Velocity is unaffected because it lives in its own FM attenuation slot.
    for (i = 0; i < plr->fm_channel_count; i++) {
        if (plr->voices[i].active) {
            fm_set_channel_volume(
                plr->voices[i].fm_channel,
                _combined_channel_volume(plr, plr->voices[i].midi_channel));
        }
    }
}
