#include <stdlib.h>
#include <string.h>
#include <mem.h>

#include "cmn.h"
#include "sbr.h"
#include "sfx_mxr.h"
#include "sfx_sgl.h"
#include "sfx_dbl.h"
#include "sfx_spk.h"

// FOREGROUND VOICE AND CACHE MODEL
//
// voices[] owns fixed session slots. active_voice_indices[] stores only slot
// numbers, so cleaning a voice does not leave cached pointers. Rendering is
// proportional to cached voices rather than the configured slot limit.
//
//     add voice
//        |
//        v
//     FREE -> PLAYING --------------------------+
//                 |                             |
//                 | source reaches EOF          | explicit remove/stop-all
//                 v                             |
//              FINISHED                         |
//                 |                             |
//                 | later foreground render     |
//                 v                             v
//               release owned resources, remove cache entry, return slot FREE
//
// Cache removal uses swap-with-last. Cache order is therefore not stable and
// callers use voice IDs rather than cache positions. A voice that becomes FINISHED
// inside _mix_voice() remains cached until a later render observes that state.
// All cache and voice mutation is foreground-only. Backend IRQ handlers do not
// read this state.

// add voice index to active voice cache for faster mixing loops
static void _add_voice_to_cache(sfx_mxr_pool_t *pool, int voice_index) {
    int i;

    if (!pool || voice_index < 0 || voice_index >= pool->max_voices) {
        return;
    }

    // check if voice is already in cache (prevent duplicates)
    for (i = 0; i < pool->active_voice_cache_size; i++) {
        if (pool->active_voice_indices[i] == voice_index) {
            return; // already cached
        }
    }

    // add to cache if space available
    if (pool->active_voice_cache_size < pool->max_voices) {
        pool->active_voice_indices[pool->active_voice_cache_size] = voice_index;
        pool->active_voice_cache_size++;
    }
}

// remove voice index from active voice cache
static void _remove_voice_from_cache(sfx_mxr_pool_t *pool, int voice_index) {
    int i;

    if (!pool || voice_index < 0 || voice_index >= pool->max_voices) {
        return;
    }

    // find and remove voice from cache
    for (i = 0; i < pool->active_voice_cache_size; i++) {
        if (pool->active_voice_indices[i] == voice_index) {
            pool->active_voice_cache_size--;
            pool->active_voice_indices[i] = pool->active_voice_indices[pool->active_voice_cache_size];
            pool->active_voice_indices[pool->active_voice_cache_size] = -1;
            break;
        }
    }
}

// voice allocation - find free slot in voice array
static int _allocate_voice_slot(sfx_mxr_pool_t *pool) {
    int i;

    if (!pool) {
        return -1;
    }

    // look for free voice slot in voice array
    for (i = 0; i < pool->max_voices; i++) {
        if (pool->voices[i].state == SFX_MXR_VOICE_FREE) {
            return i;
        }
    }

    // no free slots available - all voices in use
    return -1;
}

// Voice lookup by current-session handle for control operations.
static sfx_mxr_voice_t *_find_voice_by_id(sfx_mxr_pool_t *pool, sfx_mxr_voice_id_t voice_id) {
    int i;

    if (!pool || voice_id == SFX_MXR_INVALID_VOICE) {
        return NULL;
    }

    // Search non-FREE slots for the matching session handle.
    for (i = 0; i < pool->max_voices; i++) {
        if (pool->voices[i].state != SFX_MXR_VOICE_FREE && 
            pool->voices[i].voice_id == voice_id) {
            return &pool->voices[i];
        }
    }

    return NULL;
}

// format conversion functions

// convert 16-bit signed sample to 8-bit unsigned sample
static unsigned char _convert_16to8(short sample_16) {
    // 16-bit signed: -32768 to 32767 (0 = silence)
    // 8-bit unsigned: 0 to 255 (128 = silence)
    // proper scaling: divide by 256 and add 128
    int scaled = (sample_16 / 256) + 128;

    // clamp to valid 8-bit range
    if (scaled > 255) scaled = 255;
    if (scaled < 0) scaled = 0;

    return (unsigned char)scaled;
}

// convert 8-bit unsigned sample to 16-bit signed sample
static short _convert_8to16(unsigned char sample_8) {
    // 8-bit unsigned: 0 to 255 (128 = silence)
    // 16-bit signed: -32768 to 32767 (0 = silence)
    // proper scaling: subtract 128 and multiply by 256
    return (short)((sample_8 - 128) * 256);
}

// additional helper functions for reduced code duplication

// 16-bit mixing helper functions
static void _mix_sample_16bit(short *dest_buffer, int index, short sample, int volume) {
    long mixed;

    // apply volume scaling for 16-bit range (0-255 volume maps to 16-bit multiplier)
    if (volume != 255) {
        // use proper rounding for 16-bit volume scaling
        // integer division causes precision loss with large 16-bit sample values,
        // so add half the divisor (127) for proper rounding instead of truncation
        long scaled = ((long)sample * volume + 127) / 255;
        sample = (short)scaled;
    }

    // additive mixing with saturation
    mixed = (long)dest_buffer[index] + (long)sample;

    // clamp to 16-bit signed range
    if (mixed > 32767L) mixed = 32767L;
    if (mixed < -32768L) mixed = -32768L;

    dest_buffer[index] = (short)mixed;
}

// 8-bit mixing helper function
static void _mix_sample_8bit(unsigned char *dest_buffer, int index, unsigned char sample, int volume) {
    int mixed;

    // apply volume scaling for 8-bit range (0-255 volume maps to 8-bit multiplier)
    if (volume != 255) {
        // use proper rounding for 8-bit volume scaling - convert
        // to signed, scale with rounding, convert back to unsigned
        sample = ((sample - 128) * volume + 127) / 255 + 128;
    }

    // additive mixing with saturation (convert to signed, mix, convert back)
    mixed = (dest_buffer[index] - 128) + (sample - 128);

    // clamp to 8-bit signed range
    if (mixed > 127) mixed = 127;
    if (mixed < -128) mixed = -128;

    dest_buffer[index] = mixed + 128;
}

// 8-bit stereo/mono output mixing helper function
static void _mix_8bit_output(unsigned char *buffer, int voice_sample_idx, 
                           unsigned char vol_left, unsigned char vol_right,
                           int target_is_stereo, sfx_mxr_voice_t *voice) {
    int buffer_left, buffer_right, mixed_left, mixed_right;

    if (voice->volume.left != 255) {
        vol_left = ((vol_left - 128) * voice->volume.left + 127) / 255 + 128;
    }
    if (voice->volume.right != 255) {
        vol_right = ((vol_right - 128) * voice->volume.right + 127) / 255 + 128;
    }

    if (target_is_stereo) {
        // stereo output mixing
        buffer_left = buffer[voice_sample_idx];
        buffer_right = buffer[voice_sample_idx + 1];

        mixed_left = (buffer_left - 128) + (vol_left - 128);
        mixed_right = (buffer_right - 128) + (vol_right - 128);

        // clamp to prevent audio distortion
        if (mixed_left > 127) mixed_left = 127;
        if (mixed_left < -128) mixed_left = -128;
        if (mixed_right > 127) mixed_right = 127;
        if (mixed_right < -128) mixed_right = -128;

        buffer[voice_sample_idx] = mixed_left + 128;
        buffer[voice_sample_idx + 1] = mixed_right + 128;
    } else {
        // mono output mixing
        unsigned char mono_vol = voice->volume.left > voice->volume.right ? 
                               vol_left : vol_right;
        buffer_left = buffer[voice_sample_idx];

        mixed_left = (buffer_left - 128) + (mono_vol - 128);

        if (mixed_left > 127) mixed_left = 127;
        if (mixed_left < -128) mixed_left = -128;

        buffer[voice_sample_idx] = mixed_left + 128;
    }
}

// extract 16-bit samples with format conversion
static void _extract_samples_16bit(unsigned char far *voice_data, unsigned long source_sample_pos,
                                 int source_channels, int native_16bit_processing,
                                 short *left_sample_16, short *right_sample_16,
                                 unsigned char *left_sample, unsigned char *right_sample) {
    short far *samples_16 = (short far *)voice_data;

    if (source_channels == 1) {
        // mono 16-bit: duplicate single sample to both channels
        unsigned long word_pos = source_sample_pos;
        if (native_16bit_processing) {
            // keep as 16-bit for optimal processing
            *left_sample_16 = samples_16[word_pos];
            *right_sample_16 = *left_sample_16;
        } else {
            // convert to 8-bit only when target is 8-bit
            *left_sample = _convert_16to8(samples_16[word_pos]);
            *right_sample = *left_sample;
        }
    } else {
        // stereo 16-bit: read left and right channels separately
        unsigned long word_pos = source_sample_pos * 2;
        if (native_16bit_processing) {
            // keep as 16-bit for optimal processing
            *left_sample_16 = samples_16[word_pos];
            *right_sample_16 = samples_16[word_pos + 1];
        } else {
            // convert to 8-bit only when target is 8-bit
            *left_sample = _convert_16to8(samples_16[word_pos]);
            *right_sample = _convert_16to8(samples_16[word_pos + 1]);
        }
    }
}

// extract 8-bit samples with format conversion
static void _extract_samples_8bit(unsigned char far *voice_data, unsigned long source_sample_pos,
                                int source_channels, int target_is_16bit,
                                unsigned char *left_sample, unsigned char *right_sample,
                                short *left_sample_16, short *right_sample_16) {
    if (source_channels == 1) {
        // mono 8-bit: duplicate single sample to both channels
        *left_sample = voice_data[source_sample_pos];
        *right_sample = *left_sample;
        if (target_is_16bit) {
            // convert to 16-bit for 16-bit mixing
            *left_sample_16 = _convert_8to16(*left_sample);
            *right_sample_16 = _convert_8to16(*right_sample);
        }
    } else {
        // stereo 8-bit: read left and right channels separately
        unsigned long byte_pos = source_sample_pos * 2;
        *left_sample = voice_data[byte_pos];
        *right_sample = voice_data[byte_pos + 1];
        if (target_is_16bit) {
            // convert to 16-bit for 16-bit mixing
            *left_sample_16 = _convert_8to16(*left_sample);
            *right_sample_16 = _convert_8to16(*right_sample);
        }
    }
}

// cleanup voice resources and reset state
static void _cleanup_voice_resources(sfx_mxr_voice_t *voice) {
    if (!voice) {
        return;
    }

    // cleanup WAV chunk buffer for streaming file voices
    if (voice->data_source == SFX_MXR_VOICE_FROM_FILE &&
        voice->wav_stream_enabled && voice->wav_stream_chunk_buffer) {
        free(voice->wav_stream_chunk_buffer);
        voice->wav_stream_chunk_buffer = NULL;
    }

    // reset voice state
    voice->state = SFX_MXR_VOICE_FREE;
    voice->wav_handle = NULL;
    voice->mem_buffer = NULL;
    voice->voice_id = SFX_MXR_INVALID_VOICE;
    voice->wav_stream_enabled = 0;
}

// detection and fast path functions

// perfect format match optimization - direct additive mixing with optional volume
static void _mix_voice__perfect_match(sfx_mxr_voice_t *voice, unsigned char *buffer, int samples, sfx_mxr_pool_t *pool) {
    int i, samples_to_copy, bytes_per_sample;
    unsigned char far *voice_data;
    unsigned long max_samples, source_sample_pos;
    int needs_volume_scaling;

    // determine data source and limits based on voice type
    if (voice->mem_buffer != NULL) {
        // memory stream voice - use memory buffer directly
        voice_data = voice->mem_buffer;
        max_samples = voice->mem_num_samples;
        source_sample_pos = voice->mem_sample_position;

        // handle boundary checking for memory voices
        if (source_sample_pos >= max_samples) {
            if (voice->loop_enabled) {
                voice->mem_sample_position = 0;
                voice->mem_fractional_position = 0;
                voice->mem_position = 0;
                source_sample_pos = 0;
            } else {
                voice->state = SFX_MXR_VOICE_FINISHED;
                return;
            }
        }
    } else if (voice->wav_stream_enabled) {
        // WAV file streaming voice - use chunk buffer
        voice_data = voice->wav_stream_chunk_buffer;
        max_samples = voice->wav_stream_chunk_samples;
        source_sample_pos = voice->wav_stream_chunk_position;

        // handle chunk loading for streaming voices
        if (source_sample_pos >= voice->wav_stream_chunk_samples) {
            if (!_load_next_chunk(voice)) {
                if (voice->loop_enabled) {
                    if (!_seek_to_start_and_load(voice)) {
                        voice->state = SFX_MXR_VOICE_FINISHED;
                        return;
                    }
                    source_sample_pos = voice->wav_stream_chunk_position;
                } else {
                    voice->state = SFX_MXR_VOICE_FINISHED;
                    return;
                }
            } else {
                source_sample_pos = voice->wav_stream_chunk_position;
            }
        }
    } else {
        // WAV file loaded voice - use loaded samples
        voice_data = voice->wav_handle->loaded_samples;
        max_samples = voice->wav_handle->num_loaded_samples;
        source_sample_pos = voice->wav_sample_position;
    }

    if (!voice_data || max_samples == 0) {
        return;
    }

    bytes_per_sample = pool->target_channels * (pool->target_bit_depth / 8);
    needs_volume_scaling = (voice->volume.left != 255 || voice->volume.right != 255);

    // determine maximum samples we can process
    samples_to_copy = samples;
    if (source_sample_pos + samples_to_copy > max_samples) {
        samples_to_copy = max_samples - source_sample_pos;
    }

    if (samples_to_copy <= 0) {
        // handle looping or end of voice
        if (voice->loop_enabled) {
            if (voice->wav_stream_enabled) {
                if (!_seek_to_start_and_load(voice)) {
                    voice->state = SFX_MXR_VOICE_FINISHED;
                    return;
                }
                source_sample_pos = 0;
                samples_to_copy = samples;
                if (samples_to_copy > voice->wav_stream_chunk_samples) {
                    samples_to_copy = voice->wav_stream_chunk_samples;
                }
            } else {
                voice->wav_sample_position = 0;
                voice->wav_fractional_position = 0;
                source_sample_pos = 0;
                samples_to_copy = samples;
                if (samples_to_copy > max_samples) {
                    samples_to_copy = max_samples;
                }
            }
        } else {
            voice->state = SFX_MXR_VOICE_FINISHED;
            return;
        }
    }

    // direct mixing with format-specific optimizations
    if (pool->target_bit_depth == 16) {
        // 16-bit perfect match processing
        short far *src_16 = (short far *)(voice_data + source_sample_pos * bytes_per_sample);
        short *dst_16 = (short *)buffer;

        if (!needs_volume_scaling) {
            // direct 16-bit additive mixing, no volume scaling
            for (i = 0; i < samples_to_copy * pool->target_channels; i++) {
                long mixed = (long)dst_16[i] + (long)src_16[i];
                // clamp to 16-bit signed range
                if (mixed > 32767L) mixed = 32767L;
                if (mixed < -32768L) mixed = -32768L;
                dst_16[i] = (short)mixed;
            }
        } else {
            // 16-bit additive mixing with volume scaling
            if (pool->target_channels == 2) {
                // stereo 16-bit with individual channel volumes
                for (i = 0; i < samples_to_copy; i++) {
                    _mix_sample_16bit(dst_16, i * 2, src_16[i * 2], voice->volume.left);
                    _mix_sample_16bit(dst_16, i * 2 + 1, src_16[i * 2 + 1], voice->volume.right);
                }
            } else {
                // mono 16-bit (use max volume for stereo balance support)
                unsigned char mono_volume = voice->volume.left > voice->volume.right ? 
                                          voice->volume.left : voice->volume.right;
                for (i = 0; i < samples_to_copy; i++) {
                    _mix_sample_16bit(dst_16, i, src_16[i], mono_volume);
                }
            }
        }
    } else {
        // 8-bit perfect match processing
        unsigned char far *src_8 = voice_data + source_sample_pos * bytes_per_sample;

        if (!needs_volume_scaling) {
            // direct 8-bit additive mixing, no volume scaling
            for (i = 0; i < samples_to_copy * pool->target_channels; i++) {
                int mixed = (buffer[i] - 128) + (src_8[i] - 128);
                // clamp to valid audio range
                if (mixed > 127) mixed = 127;
                if (mixed < -128) mixed = -128;
                buffer[i] = mixed + 128;
            }
        } else {
            // 8-bit additive mixing with volume scaling
            if (pool->target_channels == 2) {
                // stereo 8-bit with individual channel volumes
                for (i = 0; i < samples_to_copy; i++) {
                    _mix_sample_8bit(buffer, i * 2, src_8[i * 2], voice->volume.left);
                    _mix_sample_8bit(buffer, i * 2 + 1, src_8[i * 2 + 1], voice->volume.right);
                }
            } else {
                // mono 8-bit (use max volume for stereo balance support)
                unsigned char mono_volume = voice->volume.left > voice->volume.right ? 
                                          voice->volume.left : voice->volume.right;
                for (i = 0; i < samples_to_copy; i++) {
                    _mix_sample_8bit(buffer, i, src_8[i], mono_volume);
                }
            }
        }
    }

    // advance position tracking - no fractional position needed for perfect match
    if (voice->mem_buffer != NULL) {
        // memory stream voice - advance memory position
        voice->mem_sample_position += samples_to_copy;
        voice->mem_position = voice->mem_sample_position * voice->mem_block_align;
        voice->mem_fractional_position = 0;  // no fractional part for 1:1 match
    } else if (voice->wav_stream_enabled) {
        // WAV streaming voice - advance chunk position
        voice->wav_stream_chunk_position += samples_to_copy;
        voice->wav_fractional_position = 0;  // no fractional part for 1:1 match
    } else {
        // WAV loaded voice - advance sample position
        voice->wav_sample_position += samples_to_copy;
        voice->wav_fractional_position = 0;  // no fractional part for 1:1 match
    }
}

// sample-rate match path skips 16.16 fixed-point source stepping
static void _mix_voice__sample_rate_match(sfx_mxr_voice_t *voice, unsigned char *buffer, int samples, sfx_mxr_pool_t *pool) {
    int i, voice_sample_idx;
    unsigned char far *voice_data;
    wav_t *wav;
    unsigned char left_sample, right_sample;
    unsigned char target_left, target_right;
    short left_sample_16, right_sample_16;
    short target_left_16, target_right_16;
    int mixed_left, mixed_right;
    int buffer_left, buffer_right;
    unsigned long max_samples, source_sample_pos;
    int target_is_stereo, source_is_stereo;
    int source_is_16bit, target_is_16bit;
    int native_16bit_processing;

    wav = voice->wav_handle;

    // setup format conversion parameters (sample rate matches, others may differ)
    if (voice->mem_buffer != NULL) {
        // memory stream voice - use voice format fields
        source_is_stereo = (voice->mem_channels == 2);
        source_is_16bit = (voice->mem_bit_depth == 16);
    } else {
        // WAV file voice - use WAV format fields
        source_is_stereo = (wav->format.channels == 2);
        source_is_16bit = (wav->format.bits_per_sample == 16);
    }
    target_is_stereo = (pool->target_channels == 2);
    target_is_16bit = (pool->target_bit_depth == 16);
    native_16bit_processing = (source_is_16bit && target_is_16bit);

    // determine data source and limits based on voice type
    if (voice->mem_buffer != NULL) {
        // memory stream voice - use memory buffer directly
        voice_data = voice->mem_buffer;
        max_samples = voice->mem_num_samples;

        if (!voice_data || max_samples == 0) {
            return;
        }
    } else if (voice->wav_stream_enabled) {
        // WAV file streaming voice - use chunk buffer
        voice_data = voice->wav_stream_chunk_buffer;
        max_samples = voice->wav_stream_chunk_samples;

        if (!voice_data || max_samples == 0) {
            return;
        }
    } else {
        // WAV file loaded voice - use loaded samples
        voice_data = wav->loaded_samples;
        max_samples = wav->num_loaded_samples;

        if (!voice_data) {
            return;
        }
    }

    // matching rates advance the source cursor by whole frames
    for (i = 0; i < samples; i++) {
        voice_sample_idx = i * pool->target_channels;

        // use direct integer positioning - much faster than fractional resampling
        if (voice->mem_buffer != NULL) {
            // memory stream voice - use memory position
            source_sample_pos = voice->mem_sample_position;
        } else if (voice->wav_stream_enabled) {
            // WAV streaming voice - use chunk position
            source_sample_pos = voice->wav_stream_chunk_position;
        } else {
            // WAV loaded voice - use sample position
            source_sample_pos = voice->wav_sample_position;
        }

        // handle position tracking and boundary checking for all voice types
        if (voice->mem_buffer != NULL) {
            // memory stream voice: simple bounds checking
            if (source_sample_pos >= max_samples) {
                if (voice->loop_enabled) {
                    voice->mem_sample_position = 0;
                    voice->mem_fractional_position = 0;
                    voice->mem_position = 0;
                    source_sample_pos = 0;
                } else {
                    voice->state = SFX_MXR_VOICE_FINISHED;
                    break;
                }
            }
        } else if (voice->wav_stream_enabled) {
            // WAV streaming voice: check chunk boundary and load next chunk if needed
            if (source_sample_pos >= voice->wav_stream_chunk_samples) {
                if (!_load_next_chunk(voice)) {
                    if (voice->loop_enabled) {
                        if (!_seek_to_start_and_load(voice)) {
                            voice->state = SFX_MXR_VOICE_FINISHED;
                            break;
                        }
                    } else {
                        voice->state = SFX_MXR_VOICE_FINISHED;
                        break;
                    }
                }

                // in sample rate match mode a direct integer positioning
                // is used as source position after chunk loading
                source_sample_pos = voice->wav_stream_chunk_position;
            }
        } else {
            // WAV loaded voice: check bounds
            if (source_sample_pos >= max_samples) {
                if (voice->loop_enabled) {
                    voice->wav_sample_position = 0;
                    voice->wav_fractional_position = 0;
                    source_sample_pos = 0;
                } else {
                    voice->state = SFX_MXR_VOICE_FINISHED;
                    break;
                }
            }
        }

        // extract source sample data with optimal bit-depth handling
        if (source_is_16bit) {
            short *samples_16 = (short *)voice_data;
            if (!source_is_stereo) {
                // mono 16-bit: duplicate single sample to both channels
                unsigned long word_pos = source_sample_pos;
                if (native_16bit_processing) {
                    // keep as 16-bit for optimal processing
                    left_sample_16 = samples_16[word_pos];
                    right_sample_16 = left_sample_16;
                } else {
                    // convert to 8-bit only when target is 8-bit
                    left_sample = _convert_16to8(samples_16[word_pos]);
                    right_sample = left_sample;
                }
            } else {
                // stereo 16-bit: read left and right channels separately
                unsigned long word_pos = source_sample_pos * 2;
                if (native_16bit_processing) {
                    // keep as 16-bit for optimal processing
                    left_sample_16 = samples_16[word_pos];
                    right_sample_16 = samples_16[word_pos + 1];
                } else {
                    // convert to 8-bit only when target is 8-bit
                    left_sample = _convert_16to8(samples_16[word_pos]);
                    right_sample = _convert_16to8(samples_16[word_pos + 1]);
                }
            }
        } else {
            // 8-bit source
            if (!source_is_stereo) {
                // mono 8-bit: duplicate single sample to both channels
                left_sample = voice_data[source_sample_pos];
                right_sample = left_sample;
                if (target_is_16bit) {
                    // convert to 16-bit for 16-bit mixing
                    left_sample_16 = _convert_8to16(left_sample);
                    right_sample_16 = _convert_8to16(right_sample);
                }
            } else {
                // stereo 8-bit: read left and right channels separately  
                unsigned long byte_pos = source_sample_pos * 2;
                left_sample = voice_data[byte_pos];
                right_sample = voice_data[byte_pos + 1];
                if (target_is_16bit) {
                    // convert to 16-bit for 16-bit mixing
                    left_sample_16 = _convert_8to16(left_sample);
                    right_sample_16 = _convert_8to16(right_sample);
                }
            }
        }

        // apply channel conversion (still needed if channels don't match)
        if (source_is_stereo && !target_is_stereo) {
            // stereo -> mono: mix left and right channels
            target_left = (unsigned char)(((int)left_sample + (int)right_sample) / 2);
            target_right = target_left;
        } else if (!source_is_stereo && target_is_stereo) {
            // mono -> stereo: duplicate the mono sample
            target_left = left_sample;
            target_right = left_sample;
        } else {
            // No channel conversion needed
            target_left = left_sample;
            target_right = right_sample;
        }

        // perform mixing with bit-depth handling
        if (pool->target_bit_depth == 16) {
            // 16-bit mixing with optimal sample handling
            short *buffer_16 = (short *)buffer;
            short left_16, right_16;

            if (native_16bit_processing) {
                // use native 16-bit samples directly with channel conversion
                if (source_is_stereo && !target_is_stereo) {
                    left_16 = (short)(((long)left_sample_16 + (long)right_sample_16) / 2L);
                    right_16 = left_16;
                } else if (!source_is_stereo && target_is_stereo) {
                    left_16 = left_sample_16;
                    right_16 = left_sample_16;
                } else {
                    left_16 = left_sample_16;
                    right_16 = right_sample_16;
                }
            } else {
                // convert an 8-bit source to the 16-bit target mix format
                left_16 = _convert_8to16(target_left);
                right_16 = _convert_8to16(target_right);
            }

            if (target_is_stereo) {
                _mix_sample_16bit(buffer_16, voice_sample_idx, left_16, voice->volume.left);
                _mix_sample_16bit(buffer_16, voice_sample_idx + 1, right_16, voice->volume.right);
            } else {
                unsigned char mono_volume = voice->volume.left > voice->volume.right ? 
                                          voice->volume.left : voice->volume.right;
                _mix_sample_16bit(buffer_16, voice_sample_idx, left_16, mono_volume);
            }
        } else {
            // 8-bit mixing with volume applied
            _mix_8bit_output(buffer, voice_sample_idx, target_left, target_right, target_is_stereo, voice);
        }

        // matching rates advance the source cursor by whole frames
        if (voice->mem_buffer != NULL) {
            // memory stream voice - advance memory position
            voice->mem_sample_position++;
            voice->mem_position = voice->mem_sample_position * voice->mem_block_align;
        } else if (voice->wav_stream_enabled) {
            // WAV streaming voice - advance chunk position
            voice->wav_stream_chunk_position++;
        } else {
            // WAV loaded voice - advance sample position
            voice->wav_sample_position++;
        }
    }
}

// format conversion functions consolidated into voice mixing logic

// render one file or memory voice with rate, depth, channel and volume
// conversion into the additive destination buffer
static void _mix_voice(sfx_mxr_voice_t *voice, unsigned char *buffer, int samples, sfx_mxr_pool_t *pool) {
    wav_t *wav;
    unsigned char far *voice_data;
    unsigned char left_sample, right_sample, target_left, target_right;
    short left_sample_16, right_sample_16, target_left_16, target_right_16;
    int i, voice_sample_idx, mixed_left, mixed_right, buffer_left, buffer_right,
        target_is_stereo, source_is_stereo, needs_sample_rate_conversion,
        source_is_16bit, target_is_16bit, native_16bit_processing, perfect_match,
        sample_rate_match, bit_depth_match, channels_match, is_memory_stream,
        allow_fast_path;
    unsigned long max_samples, source_sample_pos, effective_sample_rate;
    unsigned long frac_step;           // 16.16 fixed-point sample rate step
    unsigned long frac_accum;          // accumulated fractional position

    // format abstraction variables for unified handling
    unsigned long source_sample_rate;
    int source_channels, source_bit_depth;
    unsigned int *frac_pos_ptr;        // pointer to voice's fractional position

    if (!voice || !buffer || voice->state != SFX_MXR_VOICE_PLAYING) {
        return;
    }

    // detect data source type and setup format abstraction
    is_memory_stream = (voice->mem_buffer != NULL);

    // Consume one transition step per _mix_voice() call, hence per rendered
    // buffer. Integer division can make the Hz delta zero until the final snap.
    // frequency_step_per_sample is a retained legacy field name.
    if (voice->transition_active && voice->transition_steps_remaining > 0) {
        // Apply the signed Hz delta for this rendered buffer.
        voice->current_playback_rate = (unsigned int)((long)voice->current_playback_rate + voice->frequency_step_per_sample);
        voice->transition_steps_remaining--;

        // snap to the exact target after the final integer step
        if (voice->transition_steps_remaining == 0) {
            voice->current_playback_rate = voice->target_playback_rate;
            voice->transition_active = 0;
        }
    }

    if (is_memory_stream) {
        // memory stream voice - use stream_* fields with original sample rate
        source_sample_rate = voice->mem_sample_rate;  // use original rate from sample creation
        source_channels = voice->mem_channels;
        source_bit_depth = voice->mem_bit_depth;
        frac_pos_ptr = &voice->mem_fractional_position;
        wav = NULL; // no WAV file associated
    } else {
        // WAV file voice - use wav->format.* fields with dynamic frequency
        wav = voice->wav_handle;
        if (!wav) {
            return; // invalid WAV voice
        }
        source_sample_rate = voice->current_playback_rate;  // use current rate for dynamic frequency
        source_channels = wav->format.channels;
        source_bit_depth = wav->format.bits_per_sample;
        frac_pos_ptr = &voice->wav_fractional_position;
    }

    // skip processing entirely if volume is 0% (silent)
    if (voice->volume.left == 0 && voice->volume.right == 0) {
        // voice is completely silent - advance position for streaming consistency but skip mixing
        if (source_sample_rate > 0 && pool->target_sample_rate > 0) {
            // calculate 16.16 fixed-point step for position advancement: frac_step = (source_rate << 16) / target_rate
            effective_sample_rate = voice->frequency_modified ? voice->current_playback_rate : source_sample_rate;
            frac_step = (effective_sample_rate << 16) / pool->target_sample_rate;

            // advance fractional position: frac_accum = frac + (step * samples)
            // then extract integer samples and keep fractional remainder
            frac_accum = (unsigned long)*frac_pos_ptr + (frac_step * samples);

            // update integer position for bounds checking
            if (is_memory_stream) {
                voice->mem_sample_position += (frac_accum >> 16);
                voice->mem_fractional_position = (unsigned int)(frac_accum & 0xFFFF);
                voice->mem_position = voice->mem_sample_position * voice->mem_block_align;

                // handle looping for silent memory stream voices
                if (voice->mem_sample_position >= voice->mem_num_samples) {
                    if (voice->loop_enabled) {
                        voice->mem_sample_position = 0;
                        voice->mem_fractional_position = 0;
                        voice->mem_position = 0;
                    } else {
                        voice->state = SFX_MXR_VOICE_FINISHED;
                    }
                }
            } else {
                // WAV file voice position updating
                if (voice->wav_stream_enabled) {
                    // update chunk position from accumulated fractional value
                    voice->wav_stream_chunk_position += (frac_accum >> 16);
                    voice->wav_fractional_position = (unsigned int)(frac_accum & 0xFFFF);

                    // handle chunk boundary and looping for silent WAV streaming voices
                    // this prevents buffer overrun and crash when volume is restored
                    if (voice->wav_stream_chunk_position >= voice->wav_stream_chunk_samples) {
                        // chunk exhausted - need to load next chunk or loop
                        if (!_load_next_chunk(voice)) {
                            // end of file reached
                            if (voice->loop_enabled) {
                                // loop back to start
                                if (!_seek_to_start_and_load(voice)) {
                                    voice->state = SFX_MXR_VOICE_FINISHED;
                                }
                            } else {
                                voice->state = SFX_MXR_VOICE_FINISHED;
                            }
                        }
                    }
                } else {
                    // non-streaming WAV voice position updating
                    voice->wav_sample_position += (frac_accum >> 16);
                    voice->wav_fractional_position = (unsigned int)(frac_accum & 0xFFFF);

                    // handle looping for silent non-streaming WAV voices
                    if (voice->wav_handle && voice->wav_sample_position >= voice->wav_handle->num_loaded_samples) {
                        if (voice->loop_enabled) {
                            voice->wav_sample_position = 0;
                            voice->wav_fractional_position = 0;
                        } else {
                            voice->state = SFX_MXR_VOICE_FINISHED;
                        }
                    }
                }
            }
        }
        return; // skip all mixing calculations
    }

    // Detect format compatibility. Memory sources retain their original
    // source_sample_rate here, so when that rate matches output the non-muted
    // render path does not consult current_playback_rate after a frequency
    // request.
    sample_rate_match = (source_sample_rate == pool->target_sample_rate);
    bit_depth_match = (source_bit_depth == pool->target_bit_depth);
    channels_match = (source_channels == pool->target_channels);
    perfect_match = (sample_rate_match && bit_depth_match && channels_match);

    // apply optimizations based on format compatibility
    allow_fast_path = 1;
    if (voice->loop_enabled && (perfect_match || sample_rate_match)) {
        // Fast paths do not wrap within the same output buffer. A looping voice
        // that would wrap here uses the per-sample path, which wraps within the
        // same output block.
        if (is_memory_stream) {
            max_samples = voice->mem_num_samples;
            source_sample_pos = voice->mem_sample_position;
        } else if (voice->wav_stream_enabled) {
            max_samples = voice->wav_stream_chunk_samples;
            source_sample_pos = voice->wav_stream_chunk_position;
        } else {
            max_samples = wav->num_loaded_samples;
            source_sample_pos = voice->wav_sample_position;
        }

        if (max_samples > 0 && source_sample_pos + (unsigned long)samples > max_samples) {
            allow_fast_path = 0;
        }
    }

    if (allow_fast_path) {
        if (perfect_match) {
            // perfect format match - direct mixing with minimal overhead
            _mix_voice__perfect_match(voice, buffer, samples, pool);
            return;
        } else if (sample_rate_match) {
            // matching rates skip 16.16 fixed-point source stepping
            _mix_voice__sample_rate_match(voice, buffer, samples, pool);
            return;
        }
    }

    // full format conversion required

    // setup format conversion parameters using abstracted format info
    source_is_stereo = (source_channels == 2);
    target_is_stereo = (pool->target_channels == 2);
    source_is_16bit = (source_bit_depth == 16);
    target_is_16bit = (pool->target_bit_depth == 16);

    // use native 16-bit processing when both source and target are 16-bit
    native_16bit_processing = (source_is_16bit && target_is_16bit);

    // conditional sample rate conversion - only use fractional resampling when sample rates differ
    needs_sample_rate_conversion = (source_sample_rate != pool->target_sample_rate);

    if (needs_sample_rate_conversion) {
        // Calculate 16.16 fixed-point sample rate conversion step for resampling.
        // Step > 65536 means source is faster than target (downsample).
        // Step < 65536 means source is slower than target (upsample).
        if (pool->target_sample_rate == 0) {
            return; // prevent divide by zero
        }

        if (voice->frequency_modified) {
            // a target different from the original uses the transitioning current rate
            frac_step = ((unsigned long)voice->current_playback_rate << 16) / pool->target_sample_rate;
        } else {
            // a target equal to the original uses the source rate
            frac_step = (source_sample_rate << 16) / pool->target_sample_rate;
        }
    }

    // determine data source and limits based on voice type (memory stream vs WAV file)
    if (is_memory_stream) {
        // memory stream voice - use stream buffer directly
        voice_data = voice->mem_buffer;
        max_samples = voice->mem_num_samples;

        if (!voice_data || max_samples == 0) {
            return;
        }
    } else if (voice->wav_stream_enabled) {
        // WAV file streaming voice - use chunk buffer
        voice_data = voice->wav_stream_chunk_buffer;
        max_samples = voice->wav_stream_chunk_samples;

        if (!voice_data || max_samples == 0) {
            return;
        }
    } else {
        // WAV file loaded voice - use loaded samples
        voice_data = wav->loaded_samples;
        max_samples = wav->num_loaded_samples;

        if (!voice_data) {
            return;
        }
    }

    // mix samples into output buffer with sample rate and channel conversion
    for (i = 0; i < samples; i++) {
        voice_sample_idx = i * pool->target_channels; // output channel-element index

        // position tracking with unified handling for both voice types
        if (needs_sample_rate_conversion) {
            // use integer sample position (fractional part only affects advancement)
            if (is_memory_stream) {
                source_sample_pos = voice->mem_sample_position;
            } else if (voice->wav_stream_enabled) {
                source_sample_pos = voice->wav_stream_chunk_position;
            } else {
                source_sample_pos = voice->wav_sample_position;
            }
        } else {
            // use direct integer positioning when sample rates match (much faster)
            if (is_memory_stream) {
                source_sample_pos = voice->mem_sample_position;
            } else if (voice->wav_stream_enabled) {
                source_sample_pos = voice->wav_stream_chunk_position;
            } else {
                source_sample_pos = voice->wav_sample_position;
            }
        }

        // handle position tracking and boundary checking for all voice types
        if (is_memory_stream) {
            // memory stream voice: simple bounds checking
            if (source_sample_pos >= max_samples) {
                if (voice->loop_enabled) {
                    voice->mem_sample_position = 0;
                    voice->mem_fractional_position = 0;
                    voice->mem_position = 0;
                    source_sample_pos = 0;
                } else {
                    voice->state = SFX_MXR_VOICE_FINISHED;
                    break;
                }
            }

            // extract source sample data from memory stream buffer
            if (source_is_16bit) {
                _extract_samples_16bit(voice_data, source_sample_pos, source_channels, native_16bit_processing,
                                     &left_sample_16, &right_sample_16, &left_sample, &right_sample);
            } else {
                _extract_samples_8bit(voice_data, source_sample_pos, source_channels, target_is_16bit,
                                    &left_sample, &right_sample, &left_sample_16, &right_sample_16);
            }
        } else if (voice->wav_stream_enabled) {
            // WAV file streaming voice: check chunk boundary and load next chunk if needed
            if (source_sample_pos >= voice->wav_stream_chunk_samples) {
                if (!_load_next_chunk(voice)) {
                    if (voice->loop_enabled) {
                        if (!_seek_to_start_and_load(voice)) {
                            voice->state = SFX_MXR_VOICE_FINISHED;
                            break;
                        }
                    } else {
                        voice->state = SFX_MXR_VOICE_FINISHED;
                        break;
                    }
                }

                // Recalculate source position after chunk loading.
                // use chunk_position which was updated during _load_next_chunk
                source_sample_pos = voice->wav_stream_chunk_position;
            }

            // extract source sample data from chunk buffer (streaming voice)
            // check for buffer boundary violations that cause popping
            if (source_sample_pos >= voice->wav_stream_chunk_samples) {
                // set silence values for both 8-bit and 16-bit formats
                left_sample = right_sample = 128; // 8-bit silence
                left_sample_16 = right_sample_16 = 0; // 16-bit silence
            } else {
                // extract samples with optimal bit-depth handling
                if (source_is_16bit) {
                    short *samples_16 = (short *)voice_data;
                    if (source_channels == 1) {
                        // mono 16-bit: duplicate single sample to both channels
                        unsigned long word_pos = source_sample_pos;
                        if (native_16bit_processing) {
                            // keep as 16-bit for optimal processing
                            left_sample_16 = samples_16[word_pos];
                            right_sample_16 = left_sample_16;
                        } else {
                            // convert to 8-bit only when target is 8-bit
                            left_sample = _convert_16to8(samples_16[word_pos]);
                            right_sample = left_sample;
                        }
                    } else {
                        // stereo 16-bit: read left and right channels separately
                        unsigned long word_pos = source_sample_pos * 2;
                        if (native_16bit_processing) {
                            // keep as 16-bit for optimal processing
                            left_sample_16 = samples_16[word_pos];
                            right_sample_16 = samples_16[word_pos + 1];
                        } else {
                            // convert to 8-bit only when target is 8-bit
                            left_sample = _convert_16to8(samples_16[word_pos]);
                            right_sample = _convert_16to8(samples_16[word_pos + 1]);
                        }
                    }
                } else {
                    // 8-bit source
                    if (source_channels == 1) {
                        // mono 8-bit: duplicate single sample to both channels
                        left_sample = voice_data[source_sample_pos];
                        right_sample = left_sample;
                        if (target_is_16bit) {
                            // convert to 16-bit for 16-bit mixing
                            left_sample_16 = _convert_8to16(left_sample);
                            right_sample_16 = _convert_8to16(right_sample);
                        }
                    } else {
                        // stereo 8-bit: read left and right channels separately  
                        unsigned long byte_pos = source_sample_pos * 2;
                        left_sample = voice_data[byte_pos];
                        right_sample = voice_data[byte_pos + 1];
                        if (target_is_16bit) {
                            // convert to 16-bit for 16-bit mixing
                            left_sample_16 = _convert_8to16(left_sample);
                            right_sample_16 = _convert_8to16(right_sample);
                        }
                    }
                }
            }
        } else {
            // WAV file loaded voice: check bounds using fractional position
            if (source_sample_pos >= max_samples) {
                if (voice->loop_enabled) {
                    voice->wav_sample_position = 0; // restart from beginning for looping
                    voice->wav_fractional_position = 0; // reset fractional position for looping
                    source_sample_pos = 0;
                } else {
                    voice->state = SFX_MXR_VOICE_FINISHED; // mark as completed
                    break;
                }
            }

            // extract source sample data from loaded samples (non-streaming voice)  
            // optimal bit-depth handling - avoid unnecessary conversions
            if (source_is_16bit) {
                _extract_samples_16bit(voice_data, source_sample_pos, source_channels, native_16bit_processing,
                                     &left_sample_16, &right_sample_16, &left_sample, &right_sample);
            } else {
                _extract_samples_8bit(voice_data, source_sample_pos, source_channels, target_is_16bit,
                                    &left_sample, &right_sample, &left_sample_16, &right_sample_16);
            }
        }

        // apply channel conversion - always work in 8-bit format first, convert to 16-bit later if needed
        if (source_is_stereo && !target_is_stereo) {
            // stereo -> mono: mix left and right channels
            target_left = (unsigned char)(((int)left_sample + (int)right_sample) / 2);
            target_right = target_left; // unused for mono output
        } else if (!source_is_stereo && target_is_stereo) {
            // mono -> stereo: duplicate mono sample to both channels
            target_left = left_sample;
            target_right = left_sample;
        } else {
            // no channel conversion needed
            target_left = left_sample;
            target_right = right_sample;
        }

        // get current buffer values for additive mixing and perform mixing
        if (pool->target_bit_depth == 16) {
            // 16-bit mixing with optimal sample handling
            short *buffer_16 = (short *)buffer;
            short left_16, right_16;

            if (native_16bit_processing) {
                // use native 16-bit samples directly with channel conversion
                if (source_is_stereo && !target_is_stereo) {
                    // stereo -> mono: mix left and right channels (16-bit)
                    left_16 = (short)(((long)left_sample_16 + (long)right_sample_16) / 2L);
                    right_16 = left_16; // unused for mono output
                } else if (!source_is_stereo && target_is_stereo) {
                    // mono -> stereo: duplicate mono sample to both channels (16-bit)
                    left_16 = left_sample_16;
                    right_16 = left_sample_16;
                } else {
                    // no channel conversion needed (16-bit)
                    left_16 = left_sample_16;
                    right_16 = right_sample_16;
                }
            } else {
                // convert an 8-bit source to the 16-bit target mix format
                left_16 = _convert_8to16(target_left);
                right_16 = _convert_8to16(target_right);
            }

            if (target_is_stereo) {
                _mix_sample_16bit(buffer_16, voice_sample_idx, left_16, voice->volume.left);
                _mix_sample_16bit(buffer_16, voice_sample_idx + 1, right_16, voice->volume.right);
            } else {
                unsigned char mono_volume = voice->volume.left > voice->volume.right ? 
                                          voice->volume.left : voice->volume.right;
                _mix_sample_16bit(buffer_16, voice_sample_idx, left_16, mono_volume);
            }
        } else {
            // 8-bit mixing with volume applied
            _mix_8bit_output(buffer, voice_sample_idx, target_left, target_right, target_is_stereo, voice);
        }

        // unified position advancement for all voice types
        if (needs_sample_rate_conversion) {
            // use 16.16 fixed-point fractional position advancement for resampling
            // frac_accum = (sample_pos << 16) + frac_pos + frac_step
            if (is_memory_stream) {
                frac_accum = ((unsigned long)voice->mem_fractional_position) + frac_step;
                voice->mem_sample_position += (frac_accum >> 16);
                voice->mem_fractional_position = (unsigned int)(frac_accum & 0xFFFF);
                voice->mem_position = voice->mem_sample_position * voice->mem_block_align;
            } else {
                frac_accum = ((unsigned long)voice->wav_fractional_position) + frac_step;

                // sync integer positions with fractional accumulator
                if (voice->wav_stream_enabled) {
                    // advance chunk position by integer part of accumulated fraction
                    voice->wav_stream_chunk_position += (frac_accum >> 16);
                    voice->wav_fractional_position = (unsigned int)(frac_accum & 0xFFFF);

                    // ensure chunk_position doesn't exceed current chunk sample count
                    if (voice->wav_stream_chunk_position >= voice->wav_stream_chunk_samples) {
                        voice->wav_stream_chunk_position = voice->wav_stream_chunk_samples;
                    }
                } else {
                    voice->wav_sample_position += (frac_accum >> 16);
                    voice->wav_fractional_position = (unsigned int)(frac_accum & 0xFFFF);
                }
            }
        } else {
            // use direct integer position advancement
            if (is_memory_stream) {
                voice->mem_sample_position++;
                voice->mem_position = voice->mem_sample_position * voice->mem_block_align;
            } else if (voice->wav_stream_enabled) {
                voice->wav_stream_chunk_position++;
            } else {
                voice->wav_sample_position++;
            }
        }
    }
}

// Render one output block in the pool's effective mono/stereo, 8/16-bit format.
// The destination is first set to format-correct silence. Cached PLAYING voices
// are then converted and added with saturation. A voice can become FINISHED
// during this pass and is released when a later pass observes that state.
// samples is a count of output sample frames, not bytes.
static int _mix_voices(unsigned char *buffer, int samples) {
    sfx_mxr_pool_t *pool;
    int i, active_voices = 0;
    int cache_idx, voice_idx;
    sfx_mxr_voice_t *voice;

    pool = (sfx_mxr_pool_t *)sbr_device.mxr_pool;
    if (!pool || !pool->streaming_active) {
        return 0;
    }

    if (!buffer || samples <= 0) {
        return 0;
    }

    if (pool->active_voice_cache_size == 0) {
        // explicitly replace any prior mixed contents with format-correct
        // silence when there are no cached voices
        if (pool->target_bit_depth == 16) {
            memset(buffer, 0, samples * pool->target_channels * 2);
        } else {
            memset(buffer, 128, samples * pool->target_channels);
        }
        return 0;
    }

    // clear buffer to silence before additive voice mixing
    if (pool->target_bit_depth == 16) {
        memset(buffer, 0, samples * pool->target_channels * 2);
    } else {
        memset(buffer, 128, samples * pool->target_channels);
    }

    // visit cached PLAYING/FINISHED slots
    cache_idx = 0;
    while (cache_idx < pool->active_voice_cache_size) {
        voice_idx = pool->active_voice_indices[cache_idx];

        if (voice_idx < 0 || voice_idx >= pool->max_voices) {
            _remove_voice_from_cache(pool, voice_idx);
            continue; // slot replaced by swap, recheck same index
        }

        voice = &pool->voices[voice_idx];

        if (voice->state == SFX_MXR_VOICE_PLAYING) {
            _mix_voice(voice, buffer, samples, pool);
            active_voices++;
            cache_idx++;
        } else if (voice->state == SFX_MXR_VOICE_FINISHED) {
            // cleanup finished voices and update cache
            _cleanup_voice_resources(voice);
            if (pool->num_active_voices > 0) {
                pool->num_active_voices--;
            }
            _remove_voice_from_cache(pool, voice_idx);
        } else {
            _remove_voice_from_cache(pool, voice_idx);
        }
    }

    return active_voices > 0 ? 1 : 0;
}

// VIRTUAL WAV BRIDGE, ENTIRELY IN FOREGROUND
//
//     sfx_mxr_stream_service()
//               |
//     selected backend pump
//               |
//               v
//     wav_get_samples(pool->virtual_wav, requested_frames)
//               |
//               v
//        _get_samples_range()
//               |
//               +--> clear and render pool->mix_buffer
//               +--> virtual_wav->loaded_samples = pool->mix_buffer
//               +--> virtual_wav->num_loaded_samples = rendered frames
//               |
//               v
//        backend copies/converts frames into its queued output buffer
// SGL/DBL stream_is_active() can also enter their pump. start_position is
// ignored because voice objects own their individual source positions. The
// virtual WAV is intentionally long-lived, an empty cache returns silence
// rather than EOF. The mix buffer remains pool-owned and must not be freed by
// the backend.

static int _get_samples_range(wav_t *wav, unsigned long start_position, unsigned long num_samples) {
    sfx_mxr_pool_t *pool;

    if (!wav) {
        LAST_ERROR = "Invalid virtual WAV handle";
        return 0;
    }

    if (!sbr_device.config.is_initialized) {
        LAST_ERROR = "Sound device not initialized for audio mixing";
        return 0;
    }

    if (!sbr_device.mxr_pool) {
        LAST_ERROR = "Mixing pool not initialized";
        return 0;
    }

    pool = (sfx_mxr_pool_t *)sbr_device.mxr_pool;

    // clamp requested samples to our mixing buffer size
    if (num_samples > pool->mix_buffer_size) {
        num_samples = pool->mix_buffer_size;
    }

    // Generate mixed audio for the requested samples by calling the mixer.
    // This is where all active voices get combined into a single audio stream
    // that appears to come from a "WAV file" but is actually generated at runtime.
    _mix_voices(pool->mix_buffer, num_samples);

    // update WAV structure to reflect current buffer
    wav->num_loaded_samples = num_samples;
    wav->loaded_samples = (unsigned char far *)pool->mix_buffer;
    wav->is_external_buffer = 1;

    return 1;
}

// Allocate the WAV-shaped adapter shown above. The wrapper borrows mix_buffer
// through is_external_buffer. wav_free() releases the wrapper, not that buffer.
static wav_t *_create_virtual_wav(sfx_mxr_pool_t *pool) {
    wav_t *_virtual_wav;

    if (!pool) {
        return NULL;
    }

    // allocate WAV wrapper
    _virtual_wav = (wav_t *)malloc(sizeof(wav_t));
    if (!_virtual_wav) {
        return NULL;
    }
    // initialize all wrapper fields to deterministic values
    memset(_virtual_wav, 0, sizeof(wav_t));

    // configure the real WAV wrapper directly to match the mixing pool
    _virtual_wav->format.format_tag = WAV_FORMAT_PCM;
    _virtual_wav->format.channels = pool->target_channels;
    _virtual_wav->format.sample_rate = pool->target_sample_rate;
    _virtual_wav->format.bits_per_sample = pool->target_bit_depth; // configurable bit depth
    _virtual_wav->format.block_align = pool->target_channels * (pool->target_bit_depth / 8); // bytes per sample frame
    _virtual_wav->format.byte_rate = pool->target_sample_rate * _virtual_wav->format.block_align;

    // set up as a virtually infinite stream backed by the mix buffer
    _virtual_wav->num_samples = 0xFFFFFFFF; // very large number
    _virtual_wav->num_loaded_samples = pool->mix_buffer_size;
    _virtual_wav->loaded_samples = (unsigned char far *)pool->mix_buffer;
    _virtual_wav->is_external_buffer = 1; // mix_buffer is owned by the mixer pool
    _virtual_wav->file_handle = NULL; // no file
    _virtual_wav->samples_offset = 0;
    // establish the "virtual WAV data source"
    _virtual_wav->get_samples_range = _get_samples_range; // register callback for sample retrieval
    _virtual_wav->is_loaded = 1;      // always considered loaded

    return _virtual_wav;
}


// streaming voice chunk loading helper functions

// load next chunk from WAV file for streaming voice
static int _load_next_chunk(sfx_mxr_voice_t *voice) {
    unsigned long samples_to_load;
    unsigned long bytes_to_copy;
    unsigned long samples_overshoot;

    if (!voice || !voice->wav_handle || !voice->wav_handle->file_handle) {
        return 0;
    }

    // calculate samples that overshoot current chunk boundary to preserve position across chunk boundaries
    samples_overshoot = (voice->wav_stream_chunk_position > voice->wav_stream_chunk_samples) 
                      ? (voice->wav_stream_chunk_position - voice->wav_stream_chunk_samples) : 0;

    // calculate samples to load for this chunk
    samples_to_load = voice->wav_stream_chunk_size;

    // clamp to remaining file samples
    if (voice->wav_stream_file_position + samples_to_load > voice->wav_handle->num_samples) {
        samples_to_load = voice->wav_handle->num_samples - voice->wav_stream_file_position;
    }

    if (samples_to_load == 0) {
        return 0; // end of file reached
    }

    // load chunk using WAV streaming function
    if (!wav_get_samples(voice->wav_handle, voice->wav_stream_file_position, samples_to_load)) {
        return 0; // load failed
    }

    // copy loaded samples to voice chunk buffer
    bytes_to_copy = samples_to_load * voice->wav_handle->format.block_align;
    _fmemcpy((void far *)voice->wav_stream_chunk_buffer,
             voice->wav_handle->loaded_samples,
             (unsigned int)bytes_to_copy);

    // update chunk state
    voice->wav_stream_chunk_samples = samples_to_load;
    voice->wav_stream_file_position += samples_to_load;

    // carry overshoot into the replacement chunk so the source cursor does not
    // discard complete frames at a chunk boundary
    if (samples_overshoot > 0) {
        voice->wav_stream_chunk_position = samples_overshoot;
    } else {
        voice->wav_stream_chunk_position = 0;
    }

    return 1;
}

// seek to start of WAV file and load first chunk (for looping)
static int _seek_to_start_and_load(sfx_mxr_voice_t *voice) {
    int result;

    if (!voice || !voice->wav_handle) {
        return 0;
    }

    // reset file position to beginning for loop restart
    voice->wav_stream_file_position = 0;
    voice->wav_stream_chunk_position = 0;
    voice->wav_stream_chunk_samples = 0;

    // reset fractional position for clean loop restart to provide predictable
    // loop behavior rather than maintaining phase across loop boundaries
    voice->wav_fractional_position = 0;

    // load first chunk
    result = _load_next_chunk(voice);

    return result;
}

// MIXER LIFECYCLE
//
//     initialize: allocate pool -> create virtual WAV -> initialize backend
//     add voices: attach borrowed sources and prepare file chunks
//     start:      begin backend output
//     service:    refill backend, render only when it requests frames
//     stop:       stop backend but preserve voices and source positions
//     deinit:     stop, deinitialize backend, release voices and pool
//
// SGL and DBL render their first queued buffers while backend start primes the
// stream. SPK begins with silence prepared during backend initialization and
// renders voices during later foreground service. Voices added during playback
// are heard after the selected backend's queued-buffer latency.

int sfx_mxr_initialize(sfx_mxr_backend_t backend, sfx_buffer_size_t buffer_size,
                       mxr_bit_depth_t bit_depth, mxr_sampling_rate_t sample_rate,
                       mxr_audio_channels_t channels, int num_voices) {
    sfx_mxr_pool_t *pool;
    wav_t *virtual_wav;
    unsigned int pool_buffer_size;
    int i;

    // convert enum values to integers for internal use
    int _bit_depth = (int)bit_depth;
    unsigned int _sample_rate = sample_rate;  // safe for all sample rate values in 16-bit DOS
    int _channels = (int)channels;

    if (!sbr_device.config.is_initialized) {
        LAST_ERROR = "Sound device not initialized for mixing";
        return 0;
    }

    // validate number of voices parameter
    if (num_voices < 1 || num_voices > SFX_MXR_MAX_VOICES) {
        LAST_ERROR = "Invalid number of voices (must be 1-8)";
        return 0;
    }

    if (backend != SFX_MXR_BACKEND_SPK &&
        backend != SFX_MXR_BACKEND_SGL &&
        backend != SFX_MXR_BACKEND_DBL) {
        LAST_ERROR = "Invalid audio mixing backend";
        return 0;
    }

    if (backend != SFX_MXR_BACKEND_SPK &&
        sbr_device.config.version == SBR_VERSION_UNKNOWN) {
        LAST_ERROR = "Selected mixer backend requires Sound Blaster device";
        return 0;
    }

    if (backend == SFX_MXR_BACKEND_SPK) {
        // normalize the requested mix format to what the PC speaker backend
        // can actually sustain before building the virtual WAV bridge
        _bit_depth = 8;
        _channels = 1;
        if (_sample_rate > SFX_MXR_16KHZ) {
            _sample_rate = SFX_MXR_16KHZ;
        }
    }

    // preserve the early Sound Blaster device constraint: SB 1.x can only
    // drive the mixer through the single-buffer streaming path.
    // Keep speaker selection explicit; only coerce unsupported DBL requests.
    if (backend == SFX_MXR_BACKEND_DBL &&
        sbr_device.config.version == SBR_VERSION_1) {
        backend = SFX_MXR_BACKEND_SGL;
    }

    // enforce mono audio for early Sound Blaster device (SB1 and SB2)
    if (backend != SFX_MXR_BACKEND_SPK &&
        sbr_device.config.version != SBR_VERSION_UNKNOWN &&
        (sbr_device.config.version == SBR_VERSION_1 ||
        sbr_device.config.version == SBR_VERSION_2) &&
        _channels > 1) {
        LAST_ERROR = "Sound Blaster 1.x and 2.0 device supports mono audio only";
        return 0;
    }

    // enforce 8-bit audio for early Sound Blaster device (SB1, SB2, and SBPro)
    if (backend != SFX_MXR_BACKEND_SPK &&
        sbr_device.config.version != SBR_VERSION_UNKNOWN &&
        sbr_device.config.version < SBR_VERSION_16 &&
        _bit_depth > 8) {
        LAST_ERROR = "Sound Blaster device before SB16 supports 8-bit audio only";
        return 0;
    }

    // the mix buffer uses the target PCM representation: unsigned 8-bit with
    // 128 silence or signed little-endian 16-bit with zero silence

    // cleanup any existing mixing pool
    if (sbr_device.mxr_pool) {
        sfx_mxr_deinitialize();
    }

    // Derive a maximum mixer frame capacity from the backend byte-size enum.
    // SPK/SGL use the enum value and DBL uses one half. Because this value is
    // later interpreted as frames, multi-byte formats over-allocate the mix
    // buffer. The virtual callback renders only the frames actually requested.
    if (backend == SFX_MXR_BACKEND_DBL) {
        pool_buffer_size = (unsigned int)buffer_size / 2;
    } else {
        pool_buffer_size = (unsigned int)buffer_size;
    }

    // apply the implementation's fixed mixer frame-capacity limits
    if (pool_buffer_size < SFX_MXR_MIN_BUFFER_SIZE) {
        pool_buffer_size = SFX_MXR_MIN_BUFFER_SIZE;
    }
    if (pool_buffer_size > SFX_MXR_MAX_BUFFER_SIZE) {
        pool_buffer_size = SFX_MXR_MAX_BUFFER_SIZE;
    }

    // allocate audio mixing pool structure
    pool = (sfx_mxr_pool_t *)malloc(sizeof(sfx_mxr_pool_t));
    if (!pool) {
        LAST_ERROR = "Failed to allocate audio mixing pool";
        return 0;
    }

    // initialize mixing pool state
    pool->max_voices = num_voices;
    pool->voice_counter = 1; // start from 1 to avoid invalid voice ID
    pool->num_active_voices = 0;
    pool->mix_buffer_size = pool_buffer_size;
    pool->mix_buffer_bytes = pool_buffer_size * _channels * (_bit_depth / 8); // bytes per sample depends on channel count and bit depth
    pool->backend = backend;
    pool->streaming_active = 0;
    pool->target_sample_rate = _sample_rate;
    pool->target_channels = _channels;
    pool->target_bit_depth = _bit_depth;
    pool->virtual_wav = NULL;
    // allocate dynamic voice arrays
    pool->voices = (sfx_mxr_voice_t *)malloc(num_voices * sizeof(sfx_mxr_voice_t));
    if (!pool->voices) {
        LAST_ERROR = "Failed to allocate voice array";
        free(pool);
        return 0;
    }

    pool->active_voice_indices = (int *)malloc(num_voices * sizeof(int));
    if (!pool->active_voice_indices) {
        LAST_ERROR = "Failed to allocate active voice indices array";
        free(pool->voices);
        free(pool);
        return 0;
    }

    // initialize active voice cache for faster mixing loops
    pool->active_voice_cache_size = 0;
    for (i = 0; i < num_voices; i++) {
        pool->active_voice_indices[i] = -1; // initialize to invalid indices
    }

    // allocate dynamic mixing buffer for configurable buffer sizes
    pool->mix_buffer = (unsigned char *)malloc(pool->mix_buffer_bytes);
    if (!pool->mix_buffer) {
        LAST_ERROR = "Failed to allocate audio mixing buffer";
        free(pool->active_voice_indices);
        free(pool->voices);
        free(pool);
        return 0;
    }

    // initialize every byte to format-correct PCM silence
    if (_bit_depth == 16) {
        // 16-bit signed PCM: 0 = silence
        memset(pool->mix_buffer, 0, pool->mix_buffer_bytes);
    } else {
        // 8-bit unsigned PCM: 128 = silence
        memset(pool->mix_buffer, 128, pool->mix_buffer_bytes);
    }

    // initialize all voice slots to free state
    for (i = 0; i < num_voices; i++) {
        pool->voices[i].state = SFX_MXR_VOICE_FREE;
        pool->voices[i].data_source = SFX_MXR_VOICE_FROM_FILE;
        pool->voices[i].wav_handle = NULL;
        pool->voices[i].wav_sample_position = 0;
        pool->voices[i].mem_buffer = NULL;
        pool->voices[i].mem_size = 0;
        pool->voices[i].mem_position = 0;
        pool->voices[i].volume.left = 255;
        pool->voices[i].volume.right = 255;
        pool->voices[i].loop_enabled = 0;
        pool->voices[i].voice_id = SFX_MXR_INVALID_VOICE;
        pool->voices[i].wav_fractional_position = 0;
        pool->voices[i].wav_stream_enabled = 0;
        pool->voices[i].wav_stream_file_position = 0;
        pool->voices[i].wav_stream_chunk_size = 0;
        pool->voices[i].wav_stream_chunk_buffer = NULL;
        pool->voices[i].wav_stream_chunk_samples = 0;
        pool->voices[i].wav_stream_chunk_position = 0;

        // initialize memory-voice format defaults for each unused slot
        pool->voices[i].mem_sample_rate = 22050;  // default
        pool->voices[i].mem_bit_depth = 8;        // default
        pool->voices[i].mem_channels = 1;         // default
        pool->voices[i].mem_block_align = 1;      // default
        pool->voices[i].mem_num_samples = 0;
        pool->voices[i].mem_sample_position = 0;
        pool->voices[i].mem_fractional_position = 0;
    }

    // attach mixing pool to the active sound device state
    sbr_device.mxr_pool = pool;

    // create virtual WAV for streaming integration
    virtual_wav = _create_virtual_wav(pool);
    if (!virtual_wav) {
        LAST_ERROR = "Failed to create virtual WAV for audio mixing";
        goto fail;
    }

    // initialize the selected streaming backend
    switch (backend) {
        case SFX_MXR_BACKEND_SPK:
            if (!sfx_spk_initialize(virtual_wav, buffer_size)) {
                wav_free(virtual_wav);
                LAST_ERROR = "Failed to initialize PC speaker streaming playback with mixing virtual WAV";
                goto fail;
            }
            break;
        case SFX_MXR_BACKEND_SGL:
            if (!sfx_sgl_initialize(virtual_wav, buffer_size)) {
                wav_free(virtual_wav);
                LAST_ERROR = "Failed to initialize single-buffer streaming playback with mixing virtual WAV";
                goto fail;
            }
            break;
        case SFX_MXR_BACKEND_DBL:
            if (!sfx_dbl_initialize(virtual_wav, buffer_size)) {
                wav_free(virtual_wav);
                LAST_ERROR = "Failed to initialize double-buffer streaming playback with mixing virtual WAV";
                goto fail;
            }
            break;
    }

    pool->virtual_wav = virtual_wav;

    // ensure the active sound device state reflects the effective mixer format
    sbr_device.sample_rate = pool->target_sample_rate;
    sbr_device.channels = (unsigned char)pool->target_channels;
    sbr_device.bits_per_sample = (unsigned char)pool->target_bit_depth;

    return 1;

fail:
    free(pool->active_voice_indices);
    free(pool->voices);
    free(pool->mix_buffer);
    free(pool);
    sbr_device.mxr_pool = NULL;
    return 0;
}

void sfx_mxr_deinitialize(void) {
    sfx_mxr_pool_t *pool;
    int i;

    if (!sbr_device.config.is_initialized) {
        return;
    }

    pool = (sfx_mxr_pool_t *)sbr_device.mxr_pool;
    if (!pool) {
        return; // no mixing pool to cleanup
    }

    // stop streaming if active
    if (pool->streaming_active) {
        sfx_mxr_stream_stop();
    }

    // cleanup streaming method resources
    switch (pool->backend) {
        case SFX_MXR_BACKEND_SPK:
            sfx_spk_deinitialize();
            sbr_device.irq_occurred = 0;
            sbr_device.state = SBR_STATE_IDLE;
            break;
        case SFX_MXR_BACKEND_SGL:
            sfx_sgl_deinitialize();
            break;
        case SFX_MXR_BACKEND_DBL:
            sfx_dbl_deinitialize();
            break;
    }

    // release every non-FREE voice slot
    for (i = 0; i < pool->max_voices; i++) {
        if (pool->voices[i].state != SFX_MXR_VOICE_FREE) {
            _cleanup_voice_resources(&pool->voices[i]);

            // clear additional WAV streaming fields for complete cleanup
            pool->voices[i].wav_stream_file_position = 0;
            pool->voices[i].wav_stream_chunk_size = 0;
            pool->voices[i].wav_stream_chunk_samples = 0;
            pool->voices[i].wav_stream_chunk_position = 0;
            pool->voices[i].wav_fractional_position = 0;
        }
    }

    // free virtual WAV bridge
    if (pool->virtual_wav) {
        wav_free(pool->virtual_wav);
        pool->virtual_wav = NULL;
    }

    // free dynamic mixing buffer
    if (pool->mix_buffer) {
        free(pool->mix_buffer);
        pool->mix_buffer = NULL;
    }

    // free dynamic voice arrays
    if (pool->voices) {
        free(pool->voices);
        pool->voices = NULL;
    }
    if (pool->active_voice_indices) {
        free(pool->active_voice_indices);
        pool->active_voice_indices = NULL;
    }

    // free mixing pool structure
    free(pool);
    sbr_device.mxr_pool = NULL;
}

int sfx_mxr_stream_start(void) {
    sfx_mxr_pool_t *pool;

    if (!sbr_device.config.is_initialized) {
        LAST_ERROR = "Sound device not initialized for audio mixing";
        return 0;
    }

    pool = (sfx_mxr_pool_t *)sbr_device.mxr_pool;
    if (!pool) { 
        LAST_ERROR = "Mixing pool not initialized";
        return 0;
    }

    // Starting an active stream again would reprogram the backend and reinstall
    // its IRQ handler. Treat repeated starts as success without touching hardware.
    if (pool->streaming_active) {
        return 1;
    }

    // set the mixer start latch before backend priming invokes the callback
    pool->streaming_active = 1;

    switch (pool->backend) {
        case SFX_MXR_BACKEND_SPK:
            if (!sfx_spk_stream_start()) {
                pool->streaming_active = 0;
                LAST_ERROR = "Failed to start PC speaker streaming for audio mixing";
                return 0;
            }
            sbr_device.state = SBR_STATE_PLAYING;
            sbr_device.irq_occurred = 0;
            break;
        case SFX_MXR_BACKEND_SGL:
            if (!sfx_sgl_stream_start()) {
                pool->streaming_active = 0;
                LAST_ERROR = "Failed to start SGL streaming for audio mixing";
                return 0;
            }
            break;
        case SFX_MXR_BACKEND_DBL:
            if (!sfx_dbl_stream_start()) {
                pool->streaming_active = 0;
                LAST_ERROR = "Failed to start DBL streaming for audio mixing";
                return 0;
            }
            break;
        default:
            pool->streaming_active = 0;
            LAST_ERROR = "No streaming method available";
            return 0;
    }

    return 1;
}

void sfx_mxr_stream_stop(void) {
    sfx_mxr_pool_t *pool;

    if (!sbr_device.config.is_initialized) {
        return;
    }

    pool = (sfx_mxr_pool_t *)sbr_device.mxr_pool;
    if (!pool) {
        return;
    }

    // keep repeated stops harmless and avoid issuing backend commands after the
    // stream has already been stopped or failed to start
    if (!pool->streaming_active) {
        return;
    }

    // clear the mixer start latch before stopping the backend
    pool->streaming_active = 0;

    // stop the actual device streaming
    switch (pool->backend) {
        case SFX_MXR_BACKEND_SPK:
            sfx_spk_stream_stop();
            sbr_device.state = SBR_STATE_IDLE;
            sbr_device.irq_occurred = 0;
            break;
        case SFX_MXR_BACKEND_SGL:
            sfx_sgl_stream_stop();
            break;
        case SFX_MXR_BACKEND_DBL:
            sfx_dbl_stream_stop();
            break;
    }
}

// Backend dispatch is intentionally asymmetric. SPK is_active is a passive
// query and SPK service performs refill. SGL/DBL is_active is their cooperative
// foreground pump, so both this query and sfx_mxr_stream_service() may service
// those backends. Application code uses stream_service as the uniform pump and
// treats stream_is_active as backend activity, not voice activity.
int sfx_mxr_stream_is_active(void) {
    sfx_mxr_pool_t *pool;

    if (!sbr_device.config.is_initialized) {
        return 0;
    }

    pool = (sfx_mxr_pool_t *)sbr_device.mxr_pool;
    if (!pool) {
        return 0;
    }

    if (!pool->streaming_active) {
        return 0;
    }

    switch (pool->backend) {
        case SFX_MXR_BACKEND_SPK:
            return sfx_spk_stream_is_active();
        case SFX_MXR_BACKEND_SGL:
            return sfx_sgl_stream_is_active();
        case SFX_MXR_BACKEND_DBL:
            return sfx_dbl_stream_is_active();
    }

    return 0;
}

void sfx_mxr_stream_service(void) {
    sfx_mxr_pool_t *pool;

    if (!sbr_device.config.is_initialized) {
        return;
    }

    pool = (sfx_mxr_pool_t *)sbr_device.mxr_pool;
    if (!pool) {
        return;
    }

    if (!pool->streaming_active) {
        return;
    }

    switch (pool->backend) {
        case SFX_MXR_BACKEND_SPK:
            sfx_spk_stream_service();
            break;
        case SFX_MXR_BACKEND_SGL:
            sfx_sgl_stream_is_active();
            break;
        case SFX_MXR_BACKEND_DBL:
            sfx_dbl_stream_is_active();
            break;
    }
}

// VOICE SOURCE OWNERSHIP
//
//     file voice:   borrowed wav_t/open file -> mixer-owned chunk -> renderer
//                   later chunk reads happen during foreground rendering
//
//     memory voice: borrowed raw PCM buffer ----------------------> renderer
//                   no source copy is owned by the mixer
//
// removing or naturally cleaning a voice releases only mixer-owned state. The
// caller keeps each borrowed source valid until that cleanup occurs.

sfx_mxr_voice_id_t sfx_mxr_add_voice_from_file(wav_t *wav,
                                               unsigned int left_volume,
                                               unsigned int right_volume) {
    sfx_mxr_pool_t *pool;
    int slot_idx;
    sfx_mxr_voice_t *voice;
    unsigned long chunk_bytes, chunk_size;
    unsigned int block_align;

    if (!sbr_device.config.is_initialized) {
        LAST_ERROR = "Sound device not initialized for voice creation";
        return SFX_MXR_INVALID_VOICE;
    }

    if (!wav) {
        LAST_ERROR = "Invalid WAV handle";
        return SFX_MXR_INVALID_VOICE;
    }

    pool = (sfx_mxr_pool_t *)sbr_device.mxr_pool;
    if (!pool) {
        LAST_ERROR = "Mixing pool not initialized";
        return SFX_MXR_INVALID_VOICE;
    }

    // derive a file-source chunk capacity from the selected backend
    if (pool->backend == SFX_MXR_BACKEND_SPK) {
        // PC speaker streaming uses the full mixed output buffer as one chunk
        chunk_bytes = pool->mix_buffer_bytes;
    }
    else if (pool->backend == SFX_MXR_BACKEND_DBL) {
        sfx_dbl_t *dbl = (sfx_dbl_t *)sbr_device.dbl;
        if (!dbl) {
            LAST_ERROR = "Double-buffer streaming state not initialized";
            return SFX_MXR_INVALID_VOICE;
        }
        // DBL uses the configured half-buffer byte capacity
        chunk_bytes = dbl->half_buffer_size;
    }
    else if (pool->backend == SFX_MXR_BACKEND_SGL) {
        sfx_sgl_t *sgl = (sfx_sgl_t *)sbr_device.sgl;
        if (!sgl) {
            LAST_ERROR = "Single-buffer streaming state not initialized";
            return SFX_MXR_INVALID_VOICE;
        }
        // SGL uses the configured per-slot byte capacity
        chunk_bytes = (unsigned long)sgl->buffer_size;
    }
    else {
        LAST_ERROR = "No streaming backend available for audio mixing";
        return SFX_MXR_INVALID_VOICE; // no streaming initialized
    }

    // chunk size should be based on the source WAV format
    // the conversion to target format happens during mixing
    block_align = wav->format.channels * (wav->format.bits_per_sample / 8); // source format block align

    // safety check to prevent divide by zero
    if (block_align == 0) {
        LAST_ERROR = "Invalid WAV block alignment";
        return SFX_MXR_INVALID_VOICE;
    }

    chunk_size = chunk_bytes / block_align;

    if (chunk_size == 0) {
        LAST_ERROR = "Mixing chunk size too small for WAV format";
        return SFX_MXR_INVALID_VOICE;
    }

    // validate WAV format (PCM only, will convert bit depth if needed)
    if (wav->format.format_tag != WAV_FORMAT_PCM) {
        LAST_ERROR = "Audio mixing supports PCM WAV only";
        return SFX_MXR_INVALID_VOICE;
    }

    // validate supported bit depths and channels
    if (wav->format.bits_per_sample != 8 && wav->format.bits_per_sample != 16) {
        LAST_ERROR = "Unsupported WAV bit depth for audio mixing";
        return SFX_MXR_INVALID_VOICE;
    }

    if (wav->format.channels < 1 || wav->format.channels > 2) {
        LAST_ERROR = "Unsupported WAV channel count for audio mixing";
        return SFX_MXR_INVALID_VOICE;
    }

    // validate that WAV has file handle for streaming (not fully loaded)
    if (!wav->file_handle) {
        LAST_ERROR = "WAV file handle required for streaming voice";
        return SFX_MXR_INVALID_VOICE;
    }

    // find available voice slot
    slot_idx = _allocate_voice_slot(pool);
    if (slot_idx < 0) {
        LAST_ERROR = "No free voice slots available";
        return SFX_MXR_INVALID_VOICE; // no free slots available
    }

    // allocate chunk buffer for streaming
    chunk_bytes = chunk_size * wav->format.block_align;

    // initialize streaming WAV voice in allocated slot
    voice = &pool->voices[slot_idx];
    voice->state = SFX_MXR_VOICE_PLAYING;
    voice->data_source = SFX_MXR_VOICE_FROM_FILE;
    voice->wav_handle = wav;
    voice->wav_sample_position = 0;

    // streaming voice specific initialization
    voice->wav_stream_enabled = 1;
    voice->wav_fractional_position = 0; // initialize sample rate conversion position
    voice->wav_stream_file_position = 0;
    voice->wav_stream_chunk_size = chunk_size;
    voice->wav_stream_chunk_buffer = (unsigned char *)malloc(chunk_bytes);
    if (!voice->wav_stream_chunk_buffer) {
        voice->state = SFX_MXR_VOICE_FREE;
        LAST_ERROR = "Failed to allocate streaming chunk buffer";
        return SFX_MXR_INVALID_VOICE;
    }

    // initialize the complete owned chunk to format-correct silence
    if (wav->format.bits_per_sample == 16) {
        // 16-bit signed PCM: 0 = silence
        memset(voice->wav_stream_chunk_buffer, 0, chunk_bytes);
    } else {
        // 8-bit unsigned PCM: 128 = silence  
        memset(voice->wav_stream_chunk_buffer, 128, chunk_bytes);
    }

    voice->wav_stream_chunk_samples = 0;
    voice->wav_stream_chunk_position = 0;

    // stream voice data (unused for WAV streaming)
    voice->mem_buffer = NULL;
    voice->mem_size = 0;
    voice->mem_position = 0;

    // voice control parameters
    voice->volume.left = left_volume;
    voice->volume.right = right_volume;
    voice->loop_enabled = 0;
    voice->voice_id = pool->voice_counter;

    // dynamic frequency control initialization
    voice->original_source_rate = wav->format.sample_rate;
    voice->current_playback_rate = wav->format.sample_rate;
    voice->target_playback_rate = wav->format.sample_rate;
    voice->frequency_modified = 0;
    voice->transition_active = 0;
    voice->transition_steps_remaining = 0;
    voice->frequency_step_per_sample = 0;

    // load first chunk and start voice
    if (!_seek_to_start_and_load(voice)) {
        free(voice->wav_stream_chunk_buffer);
        voice->wav_stream_chunk_buffer = NULL;
        voice->state = SFX_MXR_VOICE_FREE;
        LAST_ERROR = "Failed to load first streaming chunk";
        return SFX_MXR_INVALID_VOICE;
    }

    // increment voice counter and active voice count
    pool->voice_counter++;
    if (pool->voice_counter == 0) {
        pool->voice_counter = 1; // avoid zero (invalid ID)
    }

    pool->num_active_voices++;

    // add WAV voice to active cache for optimized mixing
    _add_voice_to_cache(pool, slot_idx);

    return voice->voice_id;
}

sfx_mxr_voice_id_t sfx_mxr_add_voice_from_memory(unsigned char *buffer, unsigned long size,
                                               unsigned int sample_rate, unsigned int bit_depth,
                                               unsigned int channels,
                                               unsigned int left_volume, unsigned int right_volume) {
    sfx_mxr_pool_t *pool;
    int slot_idx;
    sfx_mxr_voice_t *voice;

    if (!sbr_device.config.is_initialized) {
        LAST_ERROR = "Sound device not initialized for voice creation";
        return SFX_MXR_INVALID_VOICE;
    }

    if (!buffer || size == 0) {
        LAST_ERROR = "Invalid in-memory voice buffer";
        return SFX_MXR_INVALID_VOICE;
    }

    // validate format parameters
    if (bit_depth != 8 && bit_depth != 16) {
        LAST_ERROR = "Unsupported memory voice bit depth";
        return SFX_MXR_INVALID_VOICE;
    }
    if (channels < 1 || channels > 2) {
        LAST_ERROR = "Unsupported memory voice channel count";
        return SFX_MXR_INVALID_VOICE;
    }
    if (sample_rate < SFX_MXR_MIN_FREQUENCY || sample_rate > SFX_MXR_MAX_FREQUENCY) {
        LAST_ERROR = "Memory voice sample rate out of range";
        return SFX_MXR_INVALID_VOICE;
    }

    pool = (sfx_mxr_pool_t *)sbr_device.mxr_pool;
    if (!pool) {
        LAST_ERROR = "Mixing pool not initialized";
        return SFX_MXR_INVALID_VOICE;
    }

    // find available voice slot
    slot_idx = _allocate_voice_slot(pool);
    if (slot_idx < 0) {
        LAST_ERROR = "No free voice slots available";
        return SFX_MXR_INVALID_VOICE; // no free slots available
    }

    // initialize a memory-source voice in the allocated slot
    voice = &pool->voices[slot_idx];
    voice->state = SFX_MXR_VOICE_PLAYING;
    voice->data_source = SFX_MXR_VOICE_FROM_MEMORY;
    voice->wav_handle = NULL;
    voice->wav_sample_position = 0;
    voice->wav_fractional_position = 0;

    // streaming voice fields (not used for memory voices but initialize for safety)
    voice->wav_stream_enabled = 0;
    voice->wav_stream_file_position = 0;
    voice->wav_stream_chunk_size = 0;
    voice->wav_stream_chunk_buffer = NULL;
    voice->wav_stream_chunk_samples = 0;
    voice->wav_stream_chunk_position = 0;

    // attach the borrowed memory source
    voice->mem_buffer = buffer;
    voice->mem_size = size;
    voice->mem_position = 0;

    // initialize format-aware fields
    {
        voice->mem_sample_rate = sample_rate;
        voice->mem_bit_depth = bit_depth;
        voice->mem_channels = channels;
        voice->mem_block_align = channels * (bit_depth / 8);

        // calculate number of samples from byte size
        if (voice->mem_block_align > 0) {
            voice->mem_num_samples = size / voice->mem_block_align;
        } else {
            voice->mem_num_samples = 0;
        }

        voice->mem_sample_position = 0;
        voice->mem_fractional_position = 0;
    }

    voice->volume.left = left_volume;
    voice->volume.right = right_volume;
    voice->loop_enabled = 0;
    voice->voice_id = pool->voice_counter;

    // dynamic frequency control initialization
    voice->original_source_rate = sample_rate;
    voice->current_playback_rate = sample_rate;
    voice->target_playback_rate = sample_rate;
    voice->frequency_modified = 0;
    voice->transition_active = 0;
    voice->transition_steps_remaining = 0;
    voice->frequency_step_per_sample = 0;

    // assign the next nonzero session handle, wrap does not detect collision
    pool->voice_counter++;
    if (pool->voice_counter == 0) {
        pool->voice_counter = 1; // avoid zero (invalid ID)
    }

    pool->num_active_voices++;

    // add voice to active cache for faster mixing
    _add_voice_to_cache(pool, slot_idx);

    return voice->voice_id;
}

int sfx_mxr_remove_voice(sfx_mxr_voice_id_t voice_id) {
    sfx_mxr_pool_t *pool;
    sfx_mxr_voice_t *voice;
    int voice_index; 

    if (!sbr_device.config.is_initialized) {
        LAST_ERROR = "Sound device not initialized for voice removal";
        return 0;
    }

    if (voice_id == SFX_MXR_INVALID_VOICE) {
        LAST_ERROR = "Invalid voice identifier";
        return 0;
    }

    pool = (sfx_mxr_pool_t *)sbr_device.mxr_pool;
    if (!pool) {
        LAST_ERROR = "Mixing pool not initialized";
        return 0;
    }

    // find the voice by its current-session handle
    voice = _find_voice_by_id(pool, voice_id);
    if (!voice) {
        LAST_ERROR = "Voice not found";
        return 0; // voice not found
    }

    // calculate voice index for cache removal
    voice_index = voice - pool->voices; // pointer arithmetic to get index

    // cleanup voice resources
    _cleanup_voice_resources(voice);

    // mark voice slot as free
    voice->state = SFX_MXR_VOICE_FREE;
    voice->wav_handle = NULL;
    voice->mem_buffer = NULL;
    voice->voice_id = SFX_MXR_INVALID_VOICE;

    if (pool->num_active_voices > 0) {
        pool->num_active_voices--;
    }

    // remove voice from active cache
    _remove_voice_from_cache(pool, voice_index);

    return 1;
}

// voice parameter control functions

int sfx_mxr_set_voice_volume(sfx_mxr_voice_id_t voice_id,
                             unsigned int left_volume, unsigned int right_volume) {
    sfx_mxr_pool_t *pool;
    sfx_mxr_voice_t *voice;

    if (!sbr_device.config.is_initialized) {
        LAST_ERROR = "Sound device not initialized for voice volume update";
        return 0;
    }

    if (voice_id == SFX_MXR_INVALID_VOICE) {
        LAST_ERROR = "Invalid voice identifier";
        return 0;
    }

    pool = (sfx_mxr_pool_t *)sbr_device.mxr_pool;
    if (!pool) {
        LAST_ERROR = "Mixing pool not initialized";
        return 0;
    }

    // find the voice by its current-session handle
    voice = _find_voice_by_id(pool, voice_id);
    if (!voice) {
        LAST_ERROR = "Voice not found";
        return 0; // voice not found
    }

    // update the volume used by future renders, queued audio is unchanged
    voice->volume.left = left_volume;
    voice->volume.right = right_volume;

    return 1;
}

int sfx_mxr_set_voice_looping(sfx_mxr_voice_id_t voice_id, int enable) {
    sfx_mxr_pool_t *pool;
    sfx_mxr_voice_t *voice;

    if (!sbr_device.config.is_initialized) {
        LAST_ERROR = "Sound device not initialized for voice looping update";
        return 0;
    }

    if (voice_id == SFX_MXR_INVALID_VOICE) {
        LAST_ERROR = "Invalid voice identifier";
        return 0;
    }

    pool = (sfx_mxr_pool_t *)sbr_device.mxr_pool;
    if (!pool) {
        LAST_ERROR = "Mixing pool not initialized";
        return 0;
    }

    // find the voice by its current-session handle
    voice = _find_voice_by_id(pool, voice_id);
    if (!voice) {
        LAST_ERROR = "Voice not found";
        return 0; // voice not found
    }

    // update looping setting
    voice->loop_enabled = enable;

    return 1;
}

int sfx_mxr_set_voice_frequency(sfx_mxr_voice_id_t voice_id, 
                               unsigned int frequency) {
    sfx_mxr_pool_t *pool;
    sfx_mxr_voice_t *voice;
    unsigned int clamped_frequency;
    unsigned long new_sample_pos;

    if (!sbr_device.config.is_initialized) {
        LAST_ERROR = "Sound device not initialized for voice frequency update";
        return 0;
    }

    if (voice_id == SFX_MXR_INVALID_VOICE) {
        LAST_ERROR = "Invalid voice identifier";
        return 0;
    }

    if (frequency == 0) {
        LAST_ERROR = "Voice frequency must be greater than zero";
        return 0;
    }

    pool = (sfx_mxr_pool_t *)sbr_device.mxr_pool;
    if (!pool) {
        LAST_ERROR = "Mixing pool not initialized";
        return 0;
    }

    // find the voice by its current-session handle
    voice = _find_voice_by_id(pool, voice_id);
    if (!voice) {
        LAST_ERROR = "Voice not found";
        return 0;
    }
    if (voice->state != SFX_MXR_VOICE_PLAYING) {
        LAST_ERROR = "Voice is not currently playing";
        return 0;
    }

    // clamp frequency to valid range for audio quality and stability
    clamped_frequency = frequency;
    if (clamped_frequency < SFX_MXR_MIN_FREQUENCY) {
        clamped_frequency = SFX_MXR_MIN_FREQUENCY;
    } else if (clamped_frequency > SFX_MXR_MAX_FREQUENCY) {
        clamped_frequency = SFX_MXR_MAX_FREQUENCY;
    }

    // skip if frequency is already the target (avoid unnecessary transitions)
    if (voice->target_playback_rate == clamped_frequency) {
        return 1;
    }

    // Immediately rescale the source cursor before beginning the stepped rate
    // change. This can jump content and does not preserve waveform continuity.
    // new_pos = old_pos * (new_freq / old_freq).
    if (voice->current_playback_rate > 0 && clamped_frequency != voice->current_playback_rate) {
        // apply the cursor rescale with integer arithmetic
        if (voice->mem_buffer) {
            // memory stream voice
            new_sample_pos = (voice->mem_sample_position * (unsigned long)clamped_frequency) / 
                             voice->current_playback_rate;
            if (new_sample_pos >= voice->mem_num_samples) {
                // handle overflow by wrapping or stopping
                if (voice->loop_enabled) {
                    voice->mem_fractional_position = 0;
                    voice->mem_sample_position = 0;
                    voice->mem_position = 0;
                } else {
                    voice->state = SFX_MXR_VOICE_FINISHED;
                    return 1;
                }
            } else {
                voice->mem_sample_position = new_sample_pos;
                voice->mem_position = voice->mem_sample_position * voice->mem_block_align;
                // fractional part is negligible for frequency changes, reset it
                voice->mem_fractional_position = 0;
            }
        } else {
            // WAV file voice
            if (voice->wav_stream_enabled) {
                new_sample_pos = (voice->wav_stream_chunk_position * (unsigned long)clamped_frequency) / 
                                 voice->current_playback_rate;
                if (new_sample_pos >= voice->wav_stream_chunk_samples) {
                    // handle chunk boundary overflow
                    new_sample_pos = voice->wav_stream_chunk_samples - 1;
                }
                voice->wav_stream_chunk_position = new_sample_pos;
                voice->wav_fractional_position = 0;
            } else {
                new_sample_pos = (voice->wav_sample_position * (unsigned long)clamped_frequency) / 
                                 voice->current_playback_rate;
                if (voice->wav_handle && new_sample_pos >= voice->wav_handle->num_loaded_samples) {
                    // handle sample buffer overflow
                    if (voice->loop_enabled) {
                        voice->wav_fractional_position = 0;
                        voice->wav_sample_position = 0;
                    } else {
                        voice->state = SFX_MXR_VOICE_FINISHED;
                        return 1;
                    }
                } else {
                    voice->wav_sample_position = new_sample_pos;
                    voice->wav_fractional_position = 0;
                }
            }
        }
    }

    // set up a stepped transition from the current to target frequency
    voice->target_playback_rate = clamped_frequency;
    voice->transition_steps_remaining = SFX_MXR_TRANSITION_SAMPLES;
    voice->transition_active = 1;
    voice->frequency_modified = (clamped_frequency != voice->original_source_rate);

    // calculate the signed Hz delta applied once per rendered mix buffer
    if (voice->transition_steps_remaining > 0) {
        voice->frequency_step_per_sample = 
            ((long)voice->target_playback_rate - (long)voice->current_playback_rate) / 
            (long)voice->transition_steps_remaining;
    } else {
        // apply immediately if transition length is configured as zero
        voice->current_playback_rate = voice->target_playback_rate;
        voice->transition_active = 0;
    }

    return 1;
}

int sfx_mxr_is_voice_playing(sfx_mxr_voice_id_t voice_id) {
    sfx_mxr_pool_t *pool;
    sfx_mxr_voice_t *voice;

    if (!sbr_device.config.is_initialized || voice_id == SFX_MXR_INVALID_VOICE) {
        return 0;
    }

    pool = (sfx_mxr_pool_t *)sbr_device.mxr_pool;
    if (!pool) {
        return 0;
    }

    // find the voice by its current-session handle
    voice = _find_voice_by_id(pool, voice_id);
    if (!voice) {
        return 0; // voice not found
    }

    return voice->state == SFX_MXR_VOICE_PLAYING ? 1 : 0;
}

// global mixing control functions

void sfx_mxr_stop_all_voices(void) {
    sfx_mxr_pool_t *pool;
    int i;

    if (!sbr_device.config.is_initialized) {
        return;
    }

    pool = (sfx_mxr_pool_t *)sbr_device.mxr_pool;
    if (!pool) {
        return;
    }

    // remove foreground voice state now, queued backend audio is unchanged
    for (i = 0; i < pool->max_voices; i++) {
        if (pool->voices[i].state != SFX_MXR_VOICE_FREE) {
            _cleanup_voice_resources(&pool->voices[i]);

            // clear additional WAV streaming fields for complete cleanup
            pool->voices[i].wav_stream_file_position = 0;
            pool->voices[i].wav_stream_chunk_size = 0;
            pool->voices[i].wav_stream_chunk_samples = 0;
            pool->voices[i].wav_stream_chunk_position = 0;
            pool->voices[i].wav_fractional_position = 0;
        }
    }

    pool->num_active_voices = 0;

    // clear active voice cache
    pool->active_voice_cache_size = 0;
}

int sfx_mxr_get_active_voice_count(void) {
    sfx_mxr_pool_t *pool;

    if (!sbr_device.config.is_initialized) {
        return 0;
    }

    pool = (sfx_mxr_pool_t *)sbr_device.mxr_pool;
    if (!pool) {
        return 0;
    }

    return pool->num_active_voices;
}
