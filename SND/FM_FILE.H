// FM instrument and music file loading library for 16-bit DOS mode.
// Provides file loading support for:
// - SBI (Sound Blaster Instrument) - single instrument files
// - IBK (Instrument Bank) - 128-instrument banks
// - CMF (Creative Music Format) - music files with embedded instruments

#ifndef FM_FILE_H
#define FM_FILE_H

#include "fm.h"

// CMF file header container
typedef struct {
    char signature[4];              // file signature "CTMF" for format identification
    unsigned char version_major;    // format major version number
    unsigned char version_minor;    // format minor version number
    unsigned int instrument_offset; // file offset to instrument data section
    unsigned int music_offset;      // file offset to music sequence data
    unsigned int ticks_per_second;  // timing resolution for music playback
    unsigned int ticks_per_beat;    // beat subdivision for tempo calculations
    unsigned int title_offset;      // file offset to title string (0 if none)
    unsigned int composer_offset;   // file offset to composer string (0 if none)
    unsigned int remarks_offset;    // file offset to remarks string (0 if none)
    unsigned char channel_usage[16]; // MIDI channel usage bitmap for each channel
    unsigned int instrument_count;  // number of instruments embedded in file
    unsigned int tempo;             // default tempo in beats per minute
} cmf_header_t;


// load single instrument from SBI format file
// parameters:
//   filename: filesystem path to SBI instrument file
//   instrument: pointer to instrument container to populate with loaded data
//   name: buffer to receive instrument name (must be at least 33 bytes)
// returns: 1 on successful loading, 0 on file error or invalid format
int fm_sbi_load_from_file(const char *filename, fm_instrument_t *instrument, char *name);

// load complete instrument bank from IBK format file
// parameters:
//   filename: filesystem path to IBK bank file
//   instruments: array of 128 instrument containers to populate
//   names: array of 128 name strings to populate (each 9 bytes)
// returns: 1 on successful loading, 0 on file error or invalid format
int fm_ibk_load_from_file(const char *filename, fm_instrument_t instruments[128], char names[128][9]);

// load complete CMF music file with all embedded data
// parameters:
//   filename: filesystem path to CMF music file
//   header: pointer to header container to populate with file metadata
//   instruments: optional pointer to receive allocated instrument array (pass NULL to skip)
//   music_data: optional pointer to receive allocated music sequence data (pass NULL to skip)
//   music_size: optional pointer to receive music data size in bytes (pass NULL to skip)
//   title: optional pointer to receive allocated title string (pass NULL to skip)
//   composer: optional pointer to receive allocated composer string (pass NULL to skip)
//   remarks: optional pointer to receive allocated remarks string (pass NULL to skip)
// returns: 1 on successful loading, 0 on file error or invalid format
int fm_cmf_load_from_file(const char *filename, cmf_header_t *header, fm_instrument_t **instruments,
                         unsigned char **music_data, unsigned long *music_size, 
                         char **title, char **composer, char **remarks);

#endif
