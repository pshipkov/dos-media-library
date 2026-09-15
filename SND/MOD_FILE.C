#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <alloc.h>
#include <mem.h>

#include "../mem/xms.h"
#include "../cmn/cmn.h"
#include "mod_file.h"

#define MOD_READ_CHUNK 4096U        // bytes per file read and per XMS upload
#define MOD_CACHE_STRIDE_COUNT 6    // window sizes tried when allocating

// SIZE VALIDATION
//
// A MOD file declares no region sizes. Pattern and sample extents are derived
// by multiplying and adding header values, so a corrupt or hostile file can
// easily produce arithmetic that wraps around and then appears to fit inside
// the file. Every derived offset therefore goes through the checked helpers
// below, and the load is rejected outright rather than clamped, because a
// clamped extent would silently play the wrong bytes as audio.

// window sizes in descending preference order, largest first
static const unsigned int
    _mod_cache_strides[MOD_CACHE_STRIDE_COUNT] = {
        MOD_FILE_CACHE_WINDOW_PREFERRED,
        MOD_FILE_CACHE_WINDOW_SECONDARY,
        4096U,
        2048U,
        1024U,
        MOD_FILE_CACHE_WINDOW_MINIMUM
    };

// read a 16-bit value stored most significant byte first, as the Amiga did
static unsigned int _mod_be16(const unsigned char huge *p) {
    return ((unsigned int)p[0] << 8) | (unsigned int)p[1];
}

// add two sizes and report whether the sum wrapped past 32 bits
// a wrapped sum is smaller than either input, which is the test used here
static int _mod_add_overflow(unsigned long a,
                             unsigned long b,
                             unsigned long *result) {
    *result = a + b;
    return *result < a;
}

// multiply two sizes and report whether the product would wrap past 32 bits
// the range is checked by division first, so the multiply itself never wraps
static int _mod_mul_overflow(unsigned long a,
                             unsigned long b,
                             unsigned long *result) {
    if (a != 0UL && b > 0xFFFFFFFFUL / a) {
        return 1;
    }
    *result = a * b;
    return 0;
}

// identify the 4-character tag at offset 1080 and derive the channel count
//
// The tag is the only reliable indicator of how many channels a pattern holds,
// and therefore of how large a pattern is. Untagged 15-sample modules have no
// tag at all and are rejected, because guessing their layout would risk
// misreading pattern data as sample data.
static int _mod_signature(const unsigned char huge *tag,
                          unsigned char *channels,
                          unsigned char *flt8) {
    char s[5];

    s[0] = (char)tag[0];
    s[1] = (char)tag[1];
    s[2] = (char)tag[2];
    s[3] = (char)tag[3];
    s[4] = '\0';
    *flt8 = 0;

    if (!memcmp(s, "M.K.", 4) ||
        !memcmp(s, "M!K!", 4) ||
        !memcmp(s, "M&K!", 4) ||
        !memcmp(s, "N.T.", 4) ||
        !memcmp(s, "FLT4", 4) ||
        !memcmp(s, "4CHN", 4)) {
        *channels = 4;
        return 1;
    }
    if (!memcmp(s, "6CHN", 4)) {
        *channels = 6;
        return 1;
    }
    if (!memcmp(s, "8CHN", 4) ||
        !memcmp(s, "OCTA", 4) ||
        !memcmp(s, "OKTA", 4) ||
        !memcmp(s, "CD81", 4)) {
        *channels = 8;
        return 1;
    }
    if (!memcmp(s, "FLT8", 4)) {
        *channels = 8;
        *flt8 = 1;
        return 1;
    }

    LAST_ERROR = "Unsupported MOD signature (expected tagged 4/6/8-channel MOD)";
    return 0;
}

// stream bytes from the open file into XMS through one small scratch buffer
//
// Nothing can read a file straight into extended memory, so each chunk lands in
// conventional memory first and is then handed to the XMS driver. The chunk
// size is kept even because XMS copies reject odd lengths.
static int _mod_read_file_xms(FILE *file,
                              unsigned int handle,
                              unsigned long destination_offset,
                              unsigned long size) {
    unsigned char *scratch;
    unsigned long position;

    scratch = (unsigned char *)malloc(MOD_READ_CHUNK);
    if (!scratch) {
        LAST_ERROR = "Failed to allocate MOD XMS upload buffer";
        return 0;
    }
    position = 0;
    while (position < size) {
        unsigned long remaining;
        unsigned int count;

        remaining = size - position;
        count = remaining > MOD_READ_CHUNK
              ? MOD_READ_CHUNK : (unsigned int)remaining;
        if ((count & 1U) != 0 ||
            fread(scratch, 1, count, file) != count) {
            free(scratch);
            LAST_ERROR = "Failed to read even-sized MOD XMS upload chunk";
            return 0;
        }
        if (!xms_copy_to_xms(handle, destination_offset + position,
                             (void far *)scratch, count)) {
            free(scratch);
            return 0;
        }
        position += count;
    }
    free(scratch);
    return 1;
}

// reject pattern data that names a sample outside the 31 the format allows
//
// The sample number of a cell is split across two of its four bytes, so a
// mangled pattern easily yields values above 31. Checking every cell once at
// load time means the sequencer can trust the numbers it decodes later.
static int _mod_validate_pattern_data(
                              const unsigned char huge *pattern_data,
                              unsigned long pattern_bytes) {
    unsigned long position;

    if (!pattern_data || (pattern_bytes & 3UL) != 0) {
        LAST_ERROR = "Invalid resident MOD pattern data";
        return 0;
    }
    position = 0;
    while (position < pattern_bytes) {
        unsigned char sample_number;

        // the sample number arrives as two nibbles from separate bytes
        sample_number =
            (pattern_data[position] & 0xF0) |
            ((pattern_data[position + 2UL] & 0xF0) >> 4);
        if (sample_number > MOD_FILE_SAMPLE_COUNT) {
            LAST_ERROR = "MOD pattern references a sample above 31";
            return 0;
        }
        position += 4UL;
    }
    return 1;
}

// copy a fixed-width MOD text field and turn it into a trimmed C string
//
// Names are padded with spaces or NUL bytes and are not guaranteed to be
// terminated, so the copy always terminates and then strips the padding from
// the end. The destination must hold length + 1 characters.
static void _mod_copy_string(char *destination,
                             const unsigned char huge *source,
                             unsigned int length) {
    unsigned int i;

    for (i = 0; i < length; i++) {
        destination[i] = (char)source[i];
    }
    destination[length] = '\0';

    while (length > 0 &&
           (destination[length - 1] == '\0' ||
            destination[length - 1] == ' ')) {
        destination[length - 1] = '\0';
        length--;
    }
}

// mark every cache window as holding nothing, so the first requests fill
// empty windows instead of evicting anything
static void _mod_initialize_cache_slots(mod_file_t *mod) {
    unsigned int i;

    for (i = 0; i < MOD_FILE_MAX_CHANNELS; i++) {
        mod->sample_cache_slots[i].sample =
            MOD_FILE_CACHE_SLOT_INVALID;
        mod->sample_cache_slots[i].block_offset = 0;
        mod->sample_cache_slots[i].touch = 0;
        mod->sample_cache_slots[i].protected_epoch = 0;
    }
}

// reserve one cache window per channel, taking the largest size that fits
//
// Bigger windows mean the mixer crosses a window boundary less often, and each
// crossing costs an XMS copy. The search therefore starts at the preferred size
// and steps down only when conventional memory cannot supply it, so a cramped
// machine still plays rather than failing to load.
static int _mod_allocate_sample_cache(mod_file_t *mod) {
    unsigned int candidate;

    for (candidate = 0; candidate < MOD_CACHE_STRIDE_COUNT;
         candidate++) {
        unsigned int stride;
        unsigned long bytes;
        unsigned char far *cache;

        stride = _mod_cache_strides[candidate];
        bytes = (unsigned long)mod->channels * stride;
        cache = (unsigned char far *)farmalloc(bytes);
        if (cache) {
            mod->sample_cache = cache;
            mod->sample_cache_stride = stride;
            mod->sample_cache_slot_count = mod->channels;
            mod->sample_cache_touch = 0;
            mod->sample_cache_epoch = 0;
            _mod_initialize_cache_slots(mod);
            return 1;
        }
    }
    LAST_ERROR =
        "Not enough conventional memory for MOD patterns and XMS cache";
    return 0;
}

int mod_file_load(mod_file_t *mod, const char *filename) {
    FILE *file;
    unsigned char *header_data;
    long signed_size;
    unsigned long source_file_size;
    const unsigned char huge *data;
    unsigned long pattern_bytes;
    unsigned long pattern_end;
    unsigned long sample_end;
    unsigned long sample_cursor;
    unsigned long xms_kb;
    unsigned char channels;
    unsigned char flt8;
    unsigned char pattern_count;
    unsigned char maximum_order;
    unsigned int stored_pattern_count;
    unsigned int i;

    if (!mod || !filename || !filename[0]) {
        LAST_ERROR = "Invalid MOD file parameters";
        return 0;
    }
    // loading over a container that still owns storage would leak the XMS
    // block and both far allocations, so refuse instead
    if (mod->xms_handle || mod->pattern_data || mod->sample_cache) {
        LAST_ERROR = "MOD file container already owns storage";
        return 0;
    }
    if (!xms_is_driver_present()) {
        LAST_ERROR = "XMS must be initialized before loading a MOD file";
        return 0;
    }

    memset(mod, 0, sizeof(*mod));
    file = NULL;
    header_data = NULL;

    file = fopen(filename, "rb");
    if (!file) {
        LAST_ERROR = "Failed to open MOD file";
        return 0;
    }

    if (fseek(file, 0L, SEEK_END) != 0) {
        fclose(file);
        LAST_ERROR = "Failed to seek to end of MOD file";
        return 0;
    }
    signed_size = ftell(file);
    if (signed_size < (long)MOD_FILE_HEADER_SIZE) {
        fclose(file);
        LAST_ERROR = "MOD file is truncated before the tagged header";
        return 0;
    }
    source_file_size = (unsigned long)signed_size;
    if (fseek(file, 0L, SEEK_SET) != 0) {
        fclose(file);
        LAST_ERROR = "Failed to rewind MOD file";
        return 0;
    }

    header_data = (unsigned char *)malloc((unsigned int)MOD_FILE_HEADER_SIZE);
    if (!header_data) {
        LAST_ERROR = "Failed to allocate MOD header buffer";
        goto fail;
    }
    if (fread(header_data, 1, (unsigned int)MOD_FILE_HEADER_SIZE, file) !=
        (unsigned int)MOD_FILE_HEADER_SIZE) {
        LAST_ERROR = "Failed to read MOD header";
        goto fail;
    }
    data = (const unsigned char huge *)header_data;

    if (!_mod_signature(data + 1080UL, &channels, &flt8)) {
        goto fail;
    }

    mod->song_length = data[950];
    if (mod->song_length == 0 ||
        mod->song_length > MOD_FILE_ORDER_COUNT) {
        LAST_ERROR = "Invalid MOD song length";
        goto fail;
    }

    // The order table always holds 128 entries even when fewer are played, and
    // the highest one named decides how many patterns the file must contain.
    // Every entry is validated, including unplayed ones, because a later jump
    // effect can reach them.
    maximum_order = 0;
    for (i = 0; i < MOD_FILE_ORDER_COUNT; i++) {
        unsigned char raw_order;

        raw_order = data[952UL + i];
        if (raw_order >= MOD_FILE_ORDER_COUNT) {
            LAST_ERROR = "MOD order references an invalid pattern";
            goto fail;
        }
        if (flt8 && (raw_order & 1)) {
            LAST_ERROR = "FLT8 order must reference an even physical pattern";
            goto fail;
        }
        if (raw_order > maximum_order) {
            maximum_order = raw_order;
        }
        mod->order[i] = flt8
                      ? (unsigned char)(raw_order >> 1) : raw_order;
    }

    if (flt8) {
        // an FLT8 order names the first of two physical 4-channel patterns
        pattern_count = (unsigned char)((maximum_order >> 1) + 1);
        stored_pattern_count = (unsigned int)maximum_order + 2U;
    } else {
        pattern_count = maximum_order + 1;
        stored_pattern_count = pattern_count;
    }

    // An FLT8 physical pattern is always 64 rows of 4 channels, so it occupies
    // a fixed 1024 bytes and two of them make one logical 8-channel pattern.
    // Every other layout sizes a pattern from its own channel count.
    if (_mod_mul_overflow((unsigned long)stored_pattern_count,
                          flt8 ? 1024UL :
                          (unsigned long)MOD_FILE_ROWS_PER_PATTERN *
                          (unsigned long)channels * 4UL,
                          &pattern_bytes) ||
        _mod_add_overflow(MOD_FILE_HEADER_SIZE, pattern_bytes,
                          &pattern_end) ||
        pattern_end > source_file_size) {
        LAST_ERROR = "MOD pattern data is truncated or too large";
        goto fail;
    }

    _mod_copy_string(mod->title, data, 20);
    for (i = 0; i < 4; i++) {
        mod->signature[i] = (char)data[1080UL + i];
    }
    mod->signature[4] = '\0';
    mod->channels = channels;
    mod->flt8_layout = flt8;
    mod->pattern_count = pattern_count;
    mod->restart_position = data[951];
    if (mod->restart_position >= mod->song_length) {
        mod->restart_position = 0;
    }
    mod->pattern_data_offset = MOD_FILE_HEADER_SIZE;
    mod->pattern_data_size = pattern_bytes;
    mod->sample_data_offset = pattern_end;

    sample_cursor = pattern_end;
    for (i = 0; i < MOD_FILE_SAMPLE_COUNT; i++) {
        const unsigned char huge *header;
        unsigned long length;
        unsigned long loop_start;
        unsigned long loop_length;
        unsigned char tune;

        // sample descriptors are 30 bytes each and follow the 20-byte title
        header = data + 20UL + (unsigned long)i * 30UL;
        _mod_copy_string(mod->samples[i].name, header, 22);
        // lengths and loop points count words, so double them into bytes
        length = (unsigned long)_mod_be16(header + 22) * 2UL;
        // finetune is a 4-bit signed value, so values from 8 up are negative
        tune = header[24] & 0x0F;
        mod->samples[i].finetune =
            (signed char)(tune < 8 ? tune : (int)tune - 16);
        mod->samples[i].volume = header[25];
        if (mod->samples[i].volume > 64) {
            LAST_ERROR = "MOD sample volume exceeds 64";
            goto fail;
        }

        // A loop of two bytes or fewer is the format's idiom for "no loop", and
        // trackers also emit loops that run past the end of the sample. Such a
        // loop is trimmed to fit, and discarded entirely if trimming leaves it
        // too short to be meaningful.
        loop_start = (unsigned long)_mod_be16(header + 26) * 2UL;
        loop_length = (unsigned long)_mod_be16(header + 28) * 2UL;
        if (loop_length <= 2UL || loop_start >= length) {
            loop_start = 0;
            loop_length = 0;
        } else if (loop_length > length - loop_start) {
            loop_length = length - loop_start;
            if (loop_length <= 2UL) {
                loop_start = 0;
                loop_length = 0;
            }
        }

        mod->samples[i].length = length;
        mod->samples[i].loop_start = loop_start;
        mod->samples[i].loop_length = loop_length;
        mod->samples[i].data_offset = sample_cursor;

        if (_mod_add_overflow(sample_cursor, length, &sample_end) ||
            sample_end > source_file_size) {
            LAST_ERROR = "MOD sample data is truncated or too large";
            goto fail;
        }
        sample_cursor = sample_end;
    }

    // the cursor now sits past the last declared sample, which is the end of
    // the data worth keeping, anything after it in the file is ignored
    mod->file_size = sample_cursor;
    mod->resident_size = sample_cursor;
    // XMS transfers even byte counts only, so an odd image could never be
    // uploaded or read back in full
    if ((mod->resident_size & 1UL) != 0) {
        LAST_ERROR = "Declared MOD resident data has an odd size";
        goto fail;
    }
    // XMS allocates whole kilobytes, so round the request up
    xms_kb = (mod->resident_size + 1023UL) / 1024UL;
    mod->xms_handle = xms_allocate_block(xms_kb);
    if (mod->xms_handle == XMS_HANDLE_INVALID) {
        goto fail;
    }
    // The header has already been read and the file cursor is immediately
    // after it. Copy that same header buffer into XMS, then upload the unread
    // remainder sequentially so every declared file byte is buffered once.
    if (!xms_copy_to_xms(mod->xms_handle, 0,
                         (void far *)header_data,
                         MOD_FILE_HEADER_SIZE)) {
        goto fail;
    }
    if (!_mod_read_file_xms(
            file, mod->xms_handle, MOD_FILE_HEADER_SIZE,
            mod->resident_size - MOD_FILE_HEADER_SIZE)) {
        goto fail;
    }

    mod->pattern_data = (unsigned char far *)
        farmalloc(mod->pattern_data_size);
    if (!mod->pattern_data) {
        LAST_ERROR =
            "Not enough conventional memory for packed MOD patterns";
        goto fail;
    }
    // Bring the packed patterns back down out of the image. Paying for these
    // copies once here is what allows every later row lookup to be a plain
    // memory read rather than a driver call.
    {
        unsigned long position;

        position = 0;
        while (position < mod->pattern_data_size) {
            unsigned long remaining;
            unsigned int count;
            unsigned char huge *target;

            remaining = mod->pattern_data_size - position;
            count = remaining > MOD_READ_CHUNK
                  ? MOD_READ_CHUNK : (unsigned int)remaining;
            target = ((unsigned char huge *)mod->pattern_data) + position;
            if (!mod_file_read_bytes(
                    mod, mod->pattern_data_offset + position,
                    (void far *)target, count)) {
                goto fail;
            }
            position += count;
        }
    }
    if (!_mod_validate_pattern_data(
            (const unsigned char huge *)mod->pattern_data,
            mod->pattern_data_size) ||
        !_mod_allocate_sample_cache(mod)) {
        goto fail;
    }

    free(header_data);
    fclose(file);
    return 1;

fail:
    // every failure path lands here so a rejected file never leaves the caller
    // holding a half-built container
    if (header_data) {
        free(header_data);
    }
    if (file) {
        fclose(file);
    }
    mod_file_unload(mod);
    return 0;
}

void mod_file_unload(mod_file_t *mod) {
    if (!mod) {
        return;
    }
    if (mod->pattern_data) {
        farfree(mod->pattern_data);
    }
    if (mod->sample_cache) {
        farfree(mod->sample_cache);
    }
    if (mod->xms_handle != XMS_HANDLE_INVALID) {
        xms_free_block(mod->xms_handle);
    }
    memset(mod, 0, sizeof(*mod));
}

int mod_file_read_bytes(const mod_file_t *mod,
                        unsigned long offset,
                        void far *destination,
                        unsigned int length) {
    unsigned long end;

    if (!mod || !destination || length == 0) {
        LAST_ERROR = "Invalid MOD storage read request";
        return 0;
    }
    end = offset + (unsigned long)length;
    if (end < offset || end > mod->resident_size) {
        LAST_ERROR = "MOD storage read exceeds resident data";
        return 0;
    }
    if (mod->xms_handle == 0 ||
        (length & 1U) != 0) {
        LAST_ERROR = "Invalid XMS MOD storage read";
        return 0;
    }
    // The driver is handed one plain segment:offset per copy, so a transfer is
    // split wherever it would otherwise run off the end of a segment. Rebuilding
    // the pointer with the smallest possible offset before each copy puts almost
    // a full 64 KiB within reach, which keeps the number of copies down.
    {
        unsigned char huge *target;
        unsigned long position;
        unsigned long remaining;

        target = (unsigned char huge *)destination;
        position = offset;
        remaining = length;
        while (remaining > 0) {
            unsigned char far *target_part;
            unsigned long target_linear;
            unsigned long room;
            unsigned long chunk;

            target_linear =
                ((unsigned long)FP_SEG(target) << 4) + FP_OFF(target);
            target_part = (unsigned char far *)
                MK_FP((unsigned int)(target_linear >> 4),
                      (unsigned int)(target_linear & 0x0FUL));
            target = (unsigned char huge *)target_part;
            room = 65536UL - FP_OFF(target_part);
            chunk = remaining < room ? remaining : room;
            // XMS refuses odd lengths, so never offer it one
            chunk &= ~1UL;
            if (chunk == 0 ||
                !xms_copy_from_xms(mod->xms_handle, position,
                                   target_part, chunk)) {
                return 0;
            }
            target += chunk;
            position += chunk;
            remaining -= chunk;
        }
    }
    return 1;
}

int mod_file_get_event(const mod_file_t *mod,
                       unsigned char pattern,
                       unsigned char row,
                       unsigned char channel,
                       mod_event_t *event_out) {
    unsigned long offset;
    unsigned long relative;
    unsigned int logical_pattern_bytes;
    const unsigned char huge *event;
    unsigned char sample_number;

    if (!mod || !event_out ||
        pattern >= mod->pattern_count ||
        row >= MOD_FILE_ROWS_PER_PATTERN ||
        channel >= mod->channels ||
        !mod->pattern_data) {
        return 0;
    }

    logical_pattern_bytes =
        MOD_FILE_ROWS_PER_PATTERN * mod->channels * 4U;
    if (mod->flt8_layout) {
        // FLT8 stores a logical 8-channel pattern as two separate 4-channel
        // patterns laid end to end, so the upper four channels live a whole
        // 4-channel pattern further in. Translating it here is what lets
        // callers treat FLT8 as an ordinary 8-channel module.
        relative = 0;
        if (channel < 4) {
            relative = (unsigned long)row * 16UL +
                       (unsigned long)channel * 4UL;
        } else {
            relative = (MOD_FILE_ROWS_PER_PATTERN * 4UL * 4UL) +
                       (unsigned long)row * 16UL +
                       (unsigned long)(channel - 4) * 4UL;
        }
    } else {
        // rows are stored one after another, each holding every channel
        relative = ((unsigned long)row * mod->channels +
                    channel) * 4UL;
    }
    offset = (unsigned long)pattern * logical_pattern_bytes +
             relative;

    if (offset + 4UL > mod->pattern_data_size) {
        return 0;
    }
    event = ((const unsigned char huge *)mod->pattern_data) + offset;
    sample_number = (event[0] & 0xF0) | ((event[2] & 0xF0) >> 4);

    // samples are numbered from one in the file, and zero means the cell names
    // no sample and the channel should keep the one it already has
    event_out->sample = sample_number == 0
                      ? MOD_FILE_NO_SAMPLE
                      : (unsigned char)(sample_number - 1);
    if (event_out->sample != MOD_FILE_NO_SAMPLE &&
        event_out->sample >= MOD_FILE_SAMPLE_COUNT) {
        return 0;
    }
    // the remaining fields share bytes too: the period spans the low nibble of
    // byte 0 plus all of byte 1, and the effect is the low nibble of byte 2
    event_out->period =
        ((unsigned int)(event[0] & 0x0F) << 8) | event[1];
    event_out->effect = event[2] & 0x0F;
    event_out->parameter = event[3];
    return 1;
}

int mod_file_get_sample(const mod_file_t *mod,
                        unsigned char sample,
                        unsigned long position,
                        int *value_out) {
    unsigned char value;
    unsigned long offset;

    if (!mod || !value_out ||
        sample >= MOD_FILE_SAMPLE_COUNT ||
        position >= mod->samples[sample].length) {
        return 0;
    }
    offset = mod->samples[sample].data_offset + position;
    if (offset >= mod->file_size) {
        return 0;
    }

    // XMS works in even offsets and even lengths, so a single byte cannot be
    // fetched on its own. Read the aligned pair that contains it and pick the
    // half that was asked for.
    {
        unsigned char pair[2];
        unsigned long aligned_offset;

        aligned_offset = offset & ~1UL;
        if (!mod_file_read_bytes(mod, aligned_offset,
                                 (void far *)pair, 2U)) {
            return 0;
        }
        value = pair[(unsigned int)(offset - aligned_offset)];
    }
    // sample bytes are two's complement, so reinterpret the upper half as negative
    *value_out = value < 128 ? (int)value : (int)value - 256;
    return 1;
}

void mod_file_begin_sample_view_block(mod_file_t *mod) {
    unsigned int i;

    if (!mod) {
        return;
    }
    // advancing the epoch is all it takes to release the previous claims,
    // because a claim is only recognized while it names the current epoch
    mod->sample_cache_epoch++;
    // a wrapped counter could match a stale claim and protect a window nobody
    // is using, so clear every claim before reusing the low numbers
    if (mod->sample_cache_epoch == 0) {
        for (i = 0; i < mod->sample_cache_slot_count; i++) {
            mod->sample_cache_slots[i].protected_epoch = 0;
        }
        mod->sample_cache_epoch = 1;
    }
}

// stamp a window as the most recently used one, which is what makes the
// eviction search below behave as least-recently-used
static void _mod_touch_cache_slot(
                        mod_file_t *mod,
                        mod_file_sample_cache_slot_t *slot) {
    unsigned int i;

    mod->sample_cache_touch++;
    // the clock wrapping would make old windows look newer than fresh ones,
    // so reset every stamp and start counting again
    if (mod->sample_cache_touch == 0) {
        for (i = 0; i < mod->sample_cache_slot_count; i++) {
            mod->sample_cache_slots[i].touch = 0;
        }
        mod->sample_cache_touch = 1;
    }
    slot->touch = mod->sample_cache_touch;
}

int mod_file_get_sample_view(mod_file_t *mod,
                             unsigned char sample,
                             unsigned long position,
                             mod_file_sample_view_t *view_out) {
    unsigned long block_offset;
    unsigned long remaining;
    unsigned int count;
    unsigned int i;
    int victim;
    unsigned long oldest_touch;
    mod_file_sample_cache_slot_t *slot;
    unsigned char huge *cache;

    if (!view_out) {
        LAST_ERROR = "Invalid MOD sample view destination";
        return 0;
    }
    memset(view_out, 0, sizeof(*view_out));
    if (!mod || sample >= MOD_FILE_SAMPLE_COUNT ||
        position >= mod->samples[sample].length) {
        LAST_ERROR = "Invalid MOD sample view request";
        return 0;
    }

    if (mod->xms_handle == 0 ||
        !mod->sample_cache ||
        mod->sample_cache_stride < MOD_FILE_CACHE_WINDOW_MINIMUM ||
        (mod->sample_cache_stride & 1U) != 0 ||
        mod->sample_cache_slot_count == 0 ||
        mod->sample_cache_slot_count > MOD_FILE_MAX_CHANNELS) {
        LAST_ERROR = "MOD shared sample cache is unavailable";
        return 0;
    }
    // tolerate a caller that never opened an epoch
    if (mod->sample_cache_epoch == 0) {
        mod_file_begin_sample_view_block(mod);
    }

    // Windows always start on a stride boundary within the sample, so any
    // position maps to exactly one window and two voices reading nearby
    // positions share it. The final window of a sample is short.
    block_offset =
        (position / mod->sample_cache_stride) *
        mod->sample_cache_stride;
    remaining = mod->samples[sample].length - block_offset;
    count = remaining > mod->sample_cache_stride
          ? mod->sample_cache_stride : (unsigned int)remaining;
    if (count == 0 || (count & 1U) != 0) {
        LAST_ERROR = "MOD sample cache window has an invalid size";
        return 0;
    }

    // the cheap case: some window already holds these bytes, so claim it for
    // this epoch and hand it back without touching the driver
    for (i = 0; i < mod->sample_cache_slot_count; i++) {
        slot = &mod->sample_cache_slots[i];
        if (slot->sample == sample &&
            slot->block_offset == block_offset) {
            slot->protected_epoch = mod->sample_cache_epoch;
            _mod_touch_cache_slot(mod, slot);
            view_out->data =
                ((const unsigned char huge *)mod->sample_cache) +
                (unsigned long)i * mod->sample_cache_stride;
            view_out->start = block_offset;
            view_out->end = block_offset + count;
            return 1;
        }
    }

    // Nothing resident matches, so a window has to be given up. An unused one
    // is free, otherwise take the least recently used window that no voice has
    // claimed this epoch. Claimed windows are skipped because a voice may still
    // be mixing out of them.
    victim = -1;
    oldest_touch = 0;
    for (i = 0; i < mod->sample_cache_slot_count; i++) {
        slot = &mod->sample_cache_slots[i];
        if (slot->sample == MOD_FILE_CACHE_SLOT_INVALID) {
            victim = (int)i;
            break;
        }
        if (slot->protected_epoch == mod->sample_cache_epoch) {
            continue;
        }
        if (victim < 0 || slot->touch < oldest_touch) {
            victim = (int)i;
            oldest_touch = slot->touch;
        }
    }
    if (victim < 0) {
        LAST_ERROR =
            "MOD sample cache has no safe render-block eviction slot";
        return 0;
    }

    slot = &mod->sample_cache_slots[victim];
    cache = ((unsigned char huge *)mod->sample_cache) +
            (unsigned long)victim * mod->sample_cache_stride;
    // Disown the window before overwriting it. A failed copy then leaves an
    // empty window rather than one that claims to hold bytes it does not.
    slot->sample = MOD_FILE_CACHE_SLOT_INVALID;
    slot->protected_epoch = 0;
    if (!mod_file_read_bytes(
            mod, mod->samples[sample].data_offset + block_offset,
            (void far *)cache, count)) {
        return 0;
    }

    slot->sample = sample;
    slot->block_offset = block_offset;
    slot->protected_epoch = mod->sample_cache_epoch;
    _mod_touch_cache_slot(mod, slot);

    view_out->data = (const unsigned char huge *)cache;
    view_out->start = block_offset;
    view_out->end = block_offset + count;
    return 1;
}
