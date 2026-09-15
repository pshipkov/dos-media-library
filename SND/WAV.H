// WAV file format loading library for 16-bit DOS mode.
// Provides RIFF/WAVE parsing, validation, and on-demand sample range loading.
//
// Storage and output model:
// - PCM source bytes and metadata are returned unchanged.
// - G.711 A-law and Mu-law source bytes are decoded on demand to interleaved
//   signed little-endian 16-bit PCM.
// - wav_t.format always describes loaded_samples, so a loaded G.711 file is
//   exposed to consumers as PCM/16-bit with an expanded block alignment.
// - data_header.data_size and data_offset continue to describe the encoded
//   on-disk data chunk. The encoded format is retained privately by WAV.C.
// - Direct playback of normalized G.711 output requires a consumer capable of
//   signed 16-bit PCM; consumers may down-convert separately when needed.
// Optimized for DOS conventional memory constraints:
// - range loading from files on disk
// - streaming from files on disk or virtual memory-backed WAV containers
//
// Contracts:
// - Disk-backed wav_t objects must be created by wav_load_from_file(); their
//   private file/decoder state is owned by this module.
// - wav_load_from_file() loads metadata/open-file state first, sample data
//   may remain on disk until an explicit sample-loading call or streaming
//   backend consumes it.
// - The returned wav_t is caller-owned and must be released with wav_free().
// - Streaming backends borrow the wav_t and require it to remain alive while
//   playback is active.
// - loaded_samples is library-owned unless the container is explicitly
//   configured for an external buffer.
// - The wav_t field order and size are part of the legacy SFX ABI. Encoded
//   format state must remain private; do not insert source-only fields here.

#ifndef WAV_H
#define WAV_H

#include <stdio.h>      // file operations and FILE*
#include <alloc.h>      // DOS-specific farmalloc/farfree functions

#include "cmn.h"

// WAV format constants for audio compression types
#define WAV_FORMAT_PCM          1    // uncompressed linear PCM samples
#define WAV_FORMAT_ALAW         6    // 8-bit G.711 A-law samples, decoded to PCM16
#define WAV_FORMAT_MULAW        7    // 8-bit G.711 Mu-law samples, decoded to PCM16

// RIFF header container (12 bytes total) - contains file signature and size information
// this container represents the beginning of every valid WAV file
#pragma pack(push, 1)   // ensure exact byte alignment for file format compatibility
typedef struct {
    unsigned long riff_id;          // "RIFF" signature (0x46464952) in little-endian
    unsigned long file_size;        // total file size minus 8 bytes (excludes this field and riff_id)
    unsigned long wave_id;          // "WAVE" signature (0x45564157) identifying format type
} wav_riff_header_t;

// format chunk container (minimum 24 bytes) - defines audio encoding parameters
// contains all technical specifications needed for proper audio decoding
typedef struct {
    unsigned long fmt_id;           // "fmt " signature (0x20746D66) marking format chunk
    unsigned long fmt_size;         // format chunk data size (typically 16 for PCM)
    unsigned short format_tag;      // compression format (1=PCM, 6=A-law, 7=Mu-law)
    unsigned short channels;        // channel count (1=mono, 2=stereo, etc.)
    unsigned long sample_rate;      // samples per second in Hz (e.g., 44100, 22050, 11025)
    unsigned long byte_rate;        // bytes per second (sample_rate * channels * bits_per_sample / 8)
    unsigned short block_align;     // bytes per sample frame (channels * bits_per_sample / 8)
    unsigned short bits_per_sample; // bits per individual sample (8, 16, 24, 32)
} wav_format_chunk_t;

// data chunk header container (8 bytes) - marks beginning of actual audio sample data
// immediately followed by the raw audio samples in the file
typedef struct {
    unsigned long data_id;          // "data" signature (0x61746164) marking audio data section
    unsigned long data_size;        // size of audio sample data in bytes (excluding this header)
} wav_data_header_t;
#pragma pack(pop)       // restore default container alignment

// WAV file container for complete audio file representation manages file handles,
// headers, sample data, and calculated properties designed for both streaming and
// on-demand range-loading scenarios within DOS memory constraints
typedef struct wav_t {
    // file system and loading state information
    char filename[256];             // source filename for debugging and reference
    FILE *file_handle;              // open file handle for streaming operations
    unsigned char is_loaded;        // flag indicating if sample data is loaded in memory

    // RIFF container metadata plus the normalized sample-output format
    wav_riff_header_t riff_header; // parsed on-disk RIFF signature and size
    wav_format_chunk_t format;      // exact PCM source format, or normalized
                                    // PCM16 output format for G.711 sources
    wav_data_header_t data_header; // parsed data header; data_size is encoded bytes
    unsigned long data_offset;      // file offset of the encoded data payload

    // calculated audio properties for convenient access
    unsigned long num_samples;      // total frames; decoding does not change this count
    unsigned long duration_ms;      // calculated playback duration in milliseconds

    // sample data memory management (loaded on demand for memory efficiency)
    unsigned char far *loaded_samples;     // bytes described by format above
    unsigned long num_loaded_samples;      // decoded/output frames currently in memory
    unsigned char is_external_buffer;      // 1 = loaded_samples points to externally-owned memory

    // This function pointer enables "virtual WAV files" - WAV structure that contains audio
    // data generated at runtime instead of data read from disk.
    // When set, wav_get_samples() calls this function instead of reading file data.
    // Primary use: SFX_MXR creates virtual WAV that contains real-time mixed audio from
    // multiple voice sources and feeds it to SFX_SGL/SFX_DBL for streaming.
    // Look at annotations in SFX_MXR.C _get_samples_range() for additional details.
    int (*get_samples_range)(struct wav_t *wav, unsigned long start_sample, unsigned long num_samples); // virtual WAV callback
    unsigned long samples_offset;          // current sample offset for virtual WAV positioning
} wav_t;

// WAV file operations and utilities

// decode one 8-bit G.711 A-law code to a signed 16-bit linear PCM sample
short wav_decode_alaw_sample(unsigned char encoded_sample);

// decode one 8-bit G.711 Mu-law code to a signed 16-bit linear PCM sample
short wav_decode_mulaw_sample(unsigned char encoded_sample);

// validate file format without full loading
// parameters:
//   filename: filesystem path to potential WAV file for validation
// returns: 1 if file has valid WAV/RIFF signatures, 0 if invalid or inaccessible
int wav_is_valid_file(const char *filename);

// load and parse WAV file headers with full validation
// parameters:
//   filename: filesystem path to WAV file for loading
// note: sample bytes remain on disk until wav_get_samples() is called;
//       for G.711 sources, format is normalized to the PCM16 output format
// returns: allocated wav_t container on success, NULL on failure
wav_t *wav_load_from_file(const char *filename);

// load partial sample data (a range) into memory for streaming or chunked playback
// parameters:
//   wav: wav_t container with valid file handle and headers
//   start_sample: starting sample frame number (0-based indexing)
//   num_samples: count of sample frames to load into memory
// notes:
// - PCM bytes pass through unchanged.
// - A-law and Mu-law frames are decoded independently to signed PCM16.
// - On success, loaded_samples contains
//   num_loaded_samples * format.block_align output bytes.
// returns: 1 on successful range loading, 0 on failure or invalid range
int wav_get_samples(wav_t *wav, unsigned long start_sample, unsigned long num_samples);

// free wav container and all associated memory
// parameters:
//   wav: wav_t container (safe to pass NULL)
// note: closes file handles and frees all allocated memory including sample data
void wav_free(wav_t *wav);

#endif
