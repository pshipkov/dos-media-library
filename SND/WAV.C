#include <stdlib.h>
#include <string.h>
#include <limits.h>

#include "wav.h"

// RIFF chunk identifiers for file format parsing (internal implementation details)
// these constants represent the four-character codes used in RIFF/WAV file headers
#define WAV_RIFF_ID    ((unsigned long)('R') | ((unsigned long)('I') << 8) | ((unsigned long)('F') << 16) | ((unsigned long)('F') << 24))
#define WAV_WAVE_ID    ((unsigned long)('W') | ((unsigned long)('A') << 8) | ((unsigned long)('V') << 16) | ((unsigned long)('E') << 24))
#define WAV_FMT_ID     ((unsigned long)('f') | ((unsigned long)('m') << 8) | ((unsigned long)('t') << 16) | ((unsigned long)(' ') << 24))
#define WAV_DATA_ID    ((unsigned long)('d') | ((unsigned long)('a') << 8) | ((unsigned long)('t') << 16) | ((unsigned long)('a') << 24))

// maximum supported values for DOS environment constraints (internal validation limits)
// these limits prevent memory exhaustion and ensure compatibility with 16-bit DOS systems
#define WAV_MAX_CHANNELS        2       // stereo maximum for hardware compatibility
#define WAV_MAX_SAMPLE_RATE     48000   // reasonable upper limit for retro hardware
#define WAV_MAX_BITS_PER_SAMPLE 16      // 16-bit maximum sample depth for DOS
#define WAV_IO_CHUNK_SIZE       32768U  // valid fread count with 16-bit size_t

// File-backed WAV objects need both encoded and decoded geometry. Keep that
// state private so the public wav_t layout, size, and all legacy SFX offsets
// remain exactly unchanged. wav must stay the first member: wav_free() receives
// &container->wav and can therefore release the original allocation directly.
typedef struct {
    wav_t wav;
    wav_format_chunk_t source_format;
} wav_file_t;

static short _alaw_decode_table[256];
static short _mulaw_decode_table[256];
static unsigned char _g711_tables_initialized = 0;

// little-endian 16-bit unsigned integer parser for binary file data
// data: pointer to 2-byte little-endian binary data
// returns: converted 16-bit unsigned integer in host byte order
static unsigned short _read_uint16_le(const unsigned char *data) {
    return (unsigned short)(data[0] | (data[1] << 8));
}

// little-endian 32-bit unsigned integer parser for binary file data
// data: pointer to 4-byte little-endian binary data  
// returns: converted 32-bit unsigned integer in host byte order
// note: ensures proper arithmetic for 16-bit DOS memory model
static unsigned long _read_uint32_le(const unsigned char *data) {
    // ensure proper unsigned long arithmetic for 16-bit DOS
    return ((unsigned long)data[0]) | 
           (((unsigned long)data[1]) << 8) | 
           (((unsigned long)data[2]) << 16) | 
           (((unsigned long)data[3]) << 24);
}

short wav_decode_alaw_sample(unsigned char encoded_sample) {
    unsigned char value = encoded_sample ^ 0x55;
    unsigned int segment = (value & 0x70) >> 4;
    long magnitude = (long)(value & 0x0F) << 4;

    if (segment == 0) {
        magnitude += 8;
    } else {
        magnitude += 0x108;
        magnitude <<= segment - 1;
    }

    return (short)((value & 0x80) ? magnitude : -magnitude);
}

short wav_decode_mulaw_sample(unsigned char encoded_sample) {
    unsigned char value = (unsigned char)~encoded_sample;
    unsigned int segment = (value & 0x70) >> 4;
    long magnitude = ((long)(value & 0x0F) << 3) + 0x84;

    magnitude <<= segment;
    magnitude -= 0x84;

    return (short)((value & 0x80) ? -magnitude : magnitude);
}

static void _initialize_g711_tables(void) {
    unsigned int i;

    if (_g711_tables_initialized) {
        return;
    }

    for (i = 0; i < 256; i++) {
        _alaw_decode_table[i] = wav_decode_alaw_sample((unsigned char)i);
        _mulaw_decode_table[i] = wav_decode_mulaw_sample((unsigned char)i);
    }

    _g711_tables_initialized = 1;
}

static int _is_g711_format(unsigned short format_tag) {
    return format_tag == WAV_FORMAT_ALAW ||
           format_tag == WAV_FORMAT_MULAW;
}

static int _read_exact(FILE *file, unsigned char huge *destination,
                       unsigned long num_bytes) {
    while (num_bytes > 0) {
        unsigned int chunk_size = (num_bytes > WAV_IO_CHUNK_SIZE) ?
                                  WAV_IO_CHUNK_SIZE : (unsigned int)num_bytes;

        if (fread(destination, 1, chunk_size, file) != chunk_size) {
            return 0;
        }

        destination += chunk_size;
        num_bytes -= chunk_size;
    }

    return 1;
}

static void _decode_g711_in_place(unsigned char huge *buffer,
                                  unsigned int encoded_bytes,
                                  unsigned short format_tag) {
    short *decode_table = (format_tag == WAV_FORMAT_ALAW) ?
                          _alaw_decode_table : _mulaw_decode_table;
    unsigned char huge *source = buffer + encoded_bytes;
    unsigned char huge *destination =
        buffer + (unsigned long)encoded_bytes * 2UL;

    // Normally initialized by wav_load_from_file(), outside interrupt-driven
    // refills. Keep this guard for defensive direct calls.
    if (!_g711_tables_initialized) {
        _initialize_g711_tables();
    }

    // Expand from the end so each encoded byte is consumed before its two-byte
    // PCM result can overwrite it. Descending pointers avoid a 32-bit index
    // multiply for every codeword on 16-bit x86. Channel order is preserved.
    while (encoded_bytes > 0) {
        unsigned short sample_bits;

        encoded_bytes--;
        source--;
        destination -= 2;
        sample_bits = (unsigned short)decode_table[*source];
        destination[0] = (unsigned char)(sample_bits & 0xFF);
        destination[1] = (unsigned char)(sample_bits >> 8);
    }
}

static unsigned long _calculate_duration_ms(unsigned long num_samples,
                                            unsigned long sample_rate) {
    unsigned long whole_seconds, fractional_ms, duration_ms;

    if (sample_rate == 0) {
        return 0;
    }

    whole_seconds = num_samples / sample_rate;
    if (whole_seconds > ULONG_MAX / 1000UL) {
        return ULONG_MAX;
    }

    duration_ms = whole_seconds * 1000UL;
    fractional_ms = ((num_samples % sample_rate) * 1000UL) / sample_rate;
    if (fractional_ms > ULONG_MAX - duration_ms) {
        return ULONG_MAX;
    }

    return duration_ms + fractional_ms;
}

// comprehensive WAV file header parser and validator
// file: open file handle positioned at start of file
// riff_header: pointer to container for RIFF header storage
// format: pointer to container for format chunk storage
// data_header: pointer to container for data header storage
// returns: 1 on successful parsing and validation, 0 on failure
static int _read_headers(FILE *file, wav_riff_header_t *riff_header, 
                     wav_format_chunk_t *format, wav_data_header_t *data_header) {
    unsigned char buffer[44];       // buffer for binary data reading
    unsigned long chunk_id, chunk_size;

    if (!file || !riff_header || !format || !data_header) {
        LAST_ERROR = "Invalid parameters to _read_headers";
        return 0;
    }

    // ensure we're at the beginning of the file for consistent parsing
    rewind(file);

    // read RIFF header (12 bytes total: signature + size + type)
    if (fread(buffer, 1, 12, file) != 12) {
        LAST_ERROR = "Failed to read RIFF header";
        return 0;
    }

    // parse RIFF header fields from binary data
    riff_header->riff_id = _read_uint32_le(buffer);
    riff_header->file_size = _read_uint32_le(buffer + 4);
    riff_header->wave_id = _read_uint32_le(buffer + 8);

    // validate RIFF header signatures for proper file format
    if (riff_header->riff_id != WAV_RIFF_ID) {
        LAST_ERROR = "Invalid RIFF signature";
        return 0;
    }

    if (riff_header->wave_id != WAV_WAVE_ID) {
        LAST_ERROR = "Invalid WAVE signature";
        return 0;
    }

    // read format chunk header (8 bytes: signature + size)
    if (fread(buffer, 1, 8, file) != 8) {
        LAST_ERROR = "Failed to read format chunk header";
        return 0;
    }

    format->fmt_id = _read_uint32_le(buffer);
    format->fmt_size = _read_uint32_le(buffer + 4);

    // validate format chunk signature
    if (format->fmt_id != WAV_FMT_ID) {
        LAST_ERROR = "Invalid format chunk signature";
        return 0;
    }

    // all supported WAVE formats require the 16-byte base format payload
    if (format->fmt_size < 16) {
        LAST_ERROR = "Invalid format chunk size";
        return 0;
    }

    // read format chunk data (minimum 16 bytes)
    if (fread(buffer, 1, 16, file) != 16) {
        LAST_ERROR = "Failed to read format chunk data";
        return 0;
    }

    // parse audio format parameters from binary data
    format->format_tag = _read_uint16_le(buffer);
    format->channels = _read_uint16_le(buffer + 2);
    format->sample_rate = _read_uint32_le(buffer + 4);
    format->byte_rate = _read_uint32_le(buffer + 8);
    format->block_align = _read_uint16_le(buffer + 12);
    format->bits_per_sample = _read_uint16_le(buffer + 14);

    // skip any extra format bytes if present (extended format chunks)
    if (format->fmt_size > 16) {
        if (fseek(file, format->fmt_size - 16, SEEK_CUR) != 0) {
            LAST_ERROR = "Failed to skip extra format data";
            return 0;
        }
    }

    // locate data chunk (may not immediately follow format chunk due to optional chunks)
    {
        int chunk_count = 0;        // prevent infinite loops in malformed files
        long file_size, current_pos, remaining_file_size;

        // get file size for validation of chunk sizes
        current_pos = ftell(file);
        fseek(file, 0, SEEK_END);
        file_size = ftell(file);
        fseek(file, current_pos, SEEK_SET);

        while (chunk_count < 20) {  // reasonable limit to prevent infinite loops
            if (fread(buffer, 1, 8, file) != 8) {
                LAST_ERROR = "Failed to find data chunk";
                return 0;
            }

            chunk_id = _read_uint32_le(buffer);
            chunk_size = _read_uint32_le(buffer + 4);

            if (chunk_id == WAV_DATA_ID) {
                data_header->data_id = chunk_id;
                data_header->data_size = chunk_size;

                // validate data chunk size against remaining file size for corruption detection
                current_pos = ftell(file);
                remaining_file_size = file_size - current_pos;
                if (chunk_size > (unsigned long)remaining_file_size) {
                    data_header->data_size = (unsigned long)remaining_file_size;
                }
                break;
            }

            // validate chunk size before attempting to skip (corruption protection)
            if (chunk_size > 10000000L) {  // 10MB sanity limit for chunk sizes
                LAST_ERROR = "Corrupted chunk size detected";
                return 0;
            }

            current_pos = ftell(file);
            if (current_pos + (long)chunk_size > file_size) {
                LAST_ERROR = "Chunk extends beyond file";
                return 0;
            }

            // skip unknown chunk and continue searching for data chunk
            if (fseek(file, chunk_size, SEEK_CUR) != 0) {
                LAST_ERROR = "Failed to skip unknown chunk";
                return 0;
            }

            // handle RIFF padding (chunks must be word-aligned)
            if (chunk_size & 1) {
                if (fseek(file, 1, SEEK_CUR) != 0) {
                    LAST_ERROR = "Failed to skip padding byte";
                    return 0;
                }
            }

            chunk_count++;
        }

        if (chunk_count >= 20) {
            LAST_ERROR = "Too many chunks encountered, possible infinite loop";
            return 0;
        }
    }

    return 1;
}

// comprehensive WAV format validator for DOS compatibility checking
// format: pointer to parsed format chunk container
// returns: 1 if format is supported and compatible, 0 if unsupported
static int _validate_format(const wav_format_chunk_t *format) {
    unsigned short expected_block_align;
    unsigned long expected_byte_rate;

    if (!format) {
        LAST_ERROR = "Invalid format container";
        return 0;
    }

    // check audio format type support
    if (format->format_tag != WAV_FORMAT_PCM && 
        format->format_tag != WAV_FORMAT_ALAW && 
        format->format_tag != WAV_FORMAT_MULAW) {
            LAST_ERROR = "Unsupported format type";
        return 0;
    }

    // check channel count compatibility
    if (format->channels == 0 || format->channels > WAV_MAX_CHANNELS) {
        LAST_ERROR = "Unsupported number of channels";
        return 0;
    }

    // check sample rate with corruption detection
    if (format->sample_rate == 0 || format->sample_rate > WAV_MAX_SAMPLE_RATE) {
        LAST_ERROR = "Unsupported sample rate";
        return 0;
    }

    // check bits per sample based on format type
    if (format->format_tag == WAV_FORMAT_PCM) {
        if (format->bits_per_sample != 8 && format->bits_per_sample != 16) {
            LAST_ERROR = "Unsupported bits per sample for PCM";
            return 0;
        }
    } else {
        // A-law and Mu-law compression are always 8-bit
        if (format->bits_per_sample != 8) {
            LAST_ERROR = "A-law and Mu-law must be 8-bit";
            return 0;
        }
    }

    // validate calculated block alignment matches header value
    expected_block_align = (format->channels * format->bits_per_sample) / 8;
    if (format->block_align != expected_block_align) {
        LAST_ERROR = "Invalid block alignment";
        return 0;
    }

    // validate calculated byte rate matches header value
    expected_byte_rate = format->sample_rate * format->block_align;
    if (format->byte_rate != expected_byte_rate) {
        LAST_ERROR = "Invalid byte rate";
        return 0;
    }

    return 1;
}

wav_t *wav_load_from_file(const char *filename) {
    wav_file_t *file_wav;
    wav_t *wav;
    FILE *file;
    long current_pos;

    if (!filename) {
        LAST_ERROR = "Invalid filename";
        return NULL;
    }

    // Allocate the private file-backed container. Its first member is the
    // unchanged public wav_t consumed by the SFX modules.
    file_wav = (wav_file_t *)malloc(sizeof(wav_file_t));
    if (!file_wav) {
        LAST_ERROR = "Failed to allocate memory for WAV file container";
        return NULL;
    }
    wav = &file_wav->wav;

    // initialize container to known state
    memset(file_wav, 0, sizeof(wav_file_t));
    strncpy(wav->filename, filename, sizeof(wav->filename) - 1);
    wav->filename[sizeof(wav->filename) - 1] = '\0';

    // open file for binary reading
    file = fopen(filename, "rb");
    if (!file) {
        LAST_ERROR = "Failed to open WAV file";
        free(wav);
        return NULL;
    }

    wav->file_handle = file;

    // Parse the exact on-disk format into private state. The public format is
    // assigned only after validation and always describes loaded_samples.
    if (!_read_headers(file, &wav->riff_header, &file_wav->source_format,
                       &wav->data_header)) {
        wav_free(wav);
        return NULL;
    }

    // calculate file position where sample data begins
    current_pos = ftell(file);
    if (current_pos < 0) {
        LAST_ERROR = "Failed to determine WAV data offset";
        wav_free(wav);
        return NULL;
    }
    wav->data_offset = (unsigned long)current_pos;

    // validate data size against actual file size (protection against corrupted headers)
    if (fseek(file, 0, SEEK_END) == 0) {
        long file_size = ftell(file);

        // Preserve a valid declared data boundary, including for chunks larger
        // than 1 MB. Only truncated files are clamped to physical bytes.
        if (file_size >= current_pos) {
            unsigned long actual_data_size =
                (unsigned long)(file_size - current_pos);
            if (wav->data_header.data_size > actual_data_size) {
                wav->data_header.data_size = actual_data_size;
            }
        }

        // restore file position to beginning of sample data
        if (fseek(file, current_pos, SEEK_SET) != 0) {
            LAST_ERROR = "Failed to restore WAV data position";
            wav_free(wav);
            return NULL;
        }
    }

    // validate format for DOS compatibility
    if (!_validate_format(&file_wav->source_format)) {
        wav_free(wav);
        return NULL;
    }

    // PCM retains its exact parsed metadata. G.711 is exposed as the signed
    // PCM16 representation produced by wav_get_samples(). Encoded geometry
    // remains private and is used only by the G.711 range reader.
    wav->format = file_wav->source_format;
    wav->num_samples =
        wav->data_header.data_size / file_wav->source_format.block_align;
    if (_is_g711_format(file_wav->source_format.format_tag)) {
        _initialize_g711_tables();
        wav->format.fmt_size = 16;
        wav->format.format_tag = WAV_FORMAT_PCM;
        wav->format.bits_per_sample = 16;
        wav->format.block_align = wav->format.channels * 2;
        wav->format.byte_rate =
            wav->format.sample_rate * wav->format.block_align;
    }
    wav->duration_ms =
        _calculate_duration_ms(wav->num_samples, wav->format.sample_rate);

    return wav;
}

static int _get_g711_samples(wav_file_t *file_wav,
                             unsigned long start_sample,
                             unsigned long num_samples) {
    wav_t *wav = &file_wav->wav;
    unsigned long available_samples;
    unsigned long start_byte, source_bytes, output_bytes;
    unsigned short source_block_align =
        file_wav->source_format.block_align;
    unsigned short output_block_align = wav->format.block_align;
    unsigned short source_format_tag =
        file_wav->source_format.format_tag;

    if (num_samples == 0) {
        LAST_ERROR = "Sample count must be greater than zero";
        return 0;
    }
    if (start_sample >= wav->num_samples) {
        LAST_ERROR = "Start sample out of range";
        return 0;
    }

    available_samples = wav->num_samples - start_sample;
    if (num_samples > available_samples) {
        num_samples = available_samples;
    }

    if (source_block_align == 0 || output_block_align == 0) {
        LAST_ERROR = "Invalid WAV block alignment";
        return 0;
    }
    if (start_sample > ULONG_MAX / source_block_align ||
        num_samples > ULONG_MAX / source_block_align ||
        num_samples > ULONG_MAX / output_block_align) {
        LAST_ERROR = "Sample range is too large";
        return 0;
    }

    // Source-file offsets and decoded-buffer sizes deliberately use separate
    // frame geometry.
    start_byte = start_sample * source_block_align;
    source_bytes = num_samples * source_block_align;
    output_bytes = num_samples * output_block_align;

    // A single far allocation cannot safely span more than one 64K segment in
    // the consumers. Their normal DMA requests are well below this limit.
    if (source_bytes > (unsigned long)UINT_MAX ||
        output_bytes > (unsigned long)UINT_MAX) {
        LAST_ERROR = "Sample range exceeds the 64K buffer limit";
        return 0;
    }
    if (wav->data_offset > (unsigned long)LONG_MAX ||
        start_byte > (unsigned long)LONG_MAX - wav->data_offset) {
        LAST_ERROR = "Sample range file offset is too large";
        return 0;
    }

    if (wav->is_external_buffer) {
        wav->loaded_samples = NULL;
        wav->num_loaded_samples = 0;
        wav->is_external_buffer = 0;
    }

    if (!wav->loaded_samples ||
        wav->num_loaded_samples * output_block_align < output_bytes) {
        if (wav->loaded_samples) {
            farfree(wav->loaded_samples);
            wav->loaded_samples = NULL;
            wav->num_loaded_samples = 0;
        }

        wav->loaded_samples =
            (unsigned char far *)farmalloc(output_bytes);
        if (!wav->loaded_samples) {
            LAST_ERROR = "Failed to allocate decoded sample range";
            return 0;
        }
    }

    if (fseek(wav->file_handle,
              (long)(wav->data_offset + start_byte), SEEK_SET) != 0) {
        LAST_ERROR = "Failed to seek to encoded sample range";
        farfree(wav->loaded_samples);
        wav->loaded_samples = NULL;
        wav->num_loaded_samples = 0;
        return 0;
    }

    // Read the compact codes into the output allocation, then expand them
    // backward in place. No second DOS allocation or decoder state is needed.
    if (!_read_exact(wav->file_handle,
                     (unsigned char huge *)wav->loaded_samples,
                     source_bytes)) {
        LAST_ERROR = "Failed to read encoded sample range";
        farfree(wav->loaded_samples);
        wav->loaded_samples = NULL;
        wav->num_loaded_samples = 0;
        return 0;
    }

    _decode_g711_in_place((unsigned char huge *)wav->loaded_samples,
                          (unsigned int)source_bytes, source_format_tag);
    wav->num_loaded_samples = num_samples;
    return 1;
}

int wav_get_samples(wav_t *wav, unsigned long start_sample, unsigned long num_samples) {
    unsigned long start_byte, num_bytes;

    if (!wav) {
        LAST_ERROR = "Invalid WAV file container";
        return 0;
    }

    // If a virtual WAV callback is registered, delegate sample generation to it
    // instead of reading from disk. This enables real-time audio generation
    // (e.g., multi-voice mixing) while maintaining WAV interface compatibility.
    // The SFX_MXR system uses this to create a "virtual WAV file" that generates
    // mixed audio from multiple voice sources in real-time.
    // Look at annotations in SFX_MXR.C _create_virtual_wav() for more details.
    if (wav->get_samples_range) {
        return wav->get_samples_range(wav, start_sample, num_samples);
    }

    if (!wav->file_handle) {
        LAST_ERROR = "Invalid WAV file handle";
        return 0;
    }

    // File-backed objects are allocated as wav_file_t by wav_load_from_file().
    // Virtual WAVs returned through the callback above remain ordinary wav_t.
    if (_is_g711_format(((wav_file_t *)wav)->source_format.format_tag)) {
        return _get_g711_samples((wav_file_t *)wav,
                                 start_sample, num_samples);
    }

    // validate sample range parameters
    if (start_sample >= wav->num_samples) {
        LAST_ERROR = "Start sample out of range";
        return 0;
    }

    // clamp range to available samples
    if (start_sample + num_samples > wav->num_samples) {
        num_samples = wav->num_samples - start_sample;
    }

    // calculate byte positions for file seeking
    start_byte = start_sample * wav->format.block_align;
    num_bytes = num_samples * wav->format.block_align;

    // if loaded_samples points to external memory, detach without freeing
    if (wav->is_external_buffer) {
        wav->loaded_samples = NULL;
        wav->num_loaded_samples = 0;
        wav->is_external_buffer = 0;
    }

    // reuse existing buffer when it is already large enough
    if (!wav->loaded_samples ||
        wav->num_loaded_samples * wav->format.block_align < num_bytes) {
        if (wav->loaded_samples) {
            farfree(wav->loaded_samples);
            wav->loaded_samples = NULL;
            wav->num_loaded_samples = 0;
        }
        wav->loaded_samples = (unsigned char far *)farmalloc(num_bytes);
        if (!wav->loaded_samples) {
            LAST_ERROR = "Failed to allocate memory for sample range";
            return 0;
        }
    }

    // seek to calculated start position in file
    if (fseek(wav->file_handle, wav->data_offset + start_byte, SEEK_SET) != 0) {
        LAST_ERROR = "Failed to seek to sample range";
        farfree(wav->loaded_samples);
        wav->loaded_samples = NULL;
        return 0;
    }

    // read sample data from file into allocated buffer
    if (fread(wav->loaded_samples, 1, num_bytes, wav->file_handle) != num_bytes) {
        LAST_ERROR = "Failed to read sample range";
        farfree(wav->loaded_samples);
        wav->loaded_samples = NULL;
        return 0;
    }

    wav->num_loaded_samples = num_samples;

    return 1;
}

void wav_free(wav_t *wav) {
    if (!wav) {
        return;
    }

    // close file handle if open
    if (wav->file_handle) {
        fclose(wav->file_handle);
        wav->file_handle = NULL;
    }

    // free sample data if not external buffer
    if (wav->loaded_samples && !wav->is_external_buffer) {
        farfree(wav->loaded_samples);
    }
    // reset WAV structure
    wav->loaded_samples = NULL;
    wav->is_external_buffer = 0;

    // free main container
    free(wav);
}

int wav_is_valid_file(const char *filename) {
    FILE *file;
    unsigned char buffer[12];
    unsigned long riff_id, wave_id;

    if (!filename) {
        LAST_ERROR = "Invalid filename";
        return 0;
    }

    file = fopen(filename, "rb");
    if (!file) {
        LAST_ERROR = "Failed to open WAV file";
        return 0;
    }

    // read first 12 bytes (RIFF header) for quick validation
    if (fread(buffer, 1, 12, file) != 12) {
        LAST_ERROR = "Failed to read RIFF header";
        fclose(file);
        return 0;
    }

    riff_id = _read_uint32_le(buffer);
    wave_id = _read_uint32_le(buffer + 8);

    fclose(file);

    if (riff_id != WAV_RIFF_ID || wave_id != WAV_WAVE_ID) {
        LAST_ERROR = "Invalid RIFF/WAVE signature";
        return 0;
    }

    return 1;
}
