// 31-sample MOD file parser and resident storage for 16-bit DOS mode
//
// Features:
// - strict tag validation for 4, 6, and 8 channel ProTracker variants
// - startrekker FLT8 paired-pattern layout presented as ordinary 8 channels
// - whole-file residency in extended memory, leaving conventional memory free
// - packed patterns copied down once so sequencing never touches XMS
// - shared sliding-window cache that streams sample bytes back out of XMS
// - overflow-checked size arithmetic that rejects truncated or oversized files
//
// File layout:
// A MOD file is three regions with no directory or table of contents between
// them. Every offset past the header is derived by walking the sample
// descriptors and adding up their lengths, which is why one bad length makes
// the remainder of the file unreadable.
//
//   +------------------+ 0
//   | header, 1084 B   |  title, 31 sample descriptors, order table, tag
//   +------------------+ 1084
//   | packed patterns  |  64 rows x channels x 4 bytes, per pattern
//   +------------------+ sample_data_offset
//   | sample bytes     |  raw signed 8-bit mono, concatenated in sample order
//   +------------------+ resident_size
//
// Sample lengths and loop points are stored big-endian and counted in words
// rather than bytes, so the parser byte-swaps them and doubles them on load.
// Trailing bytes past the last declared sample are ignored.
//
// Storage model:
// Sample data routinely exceeds what conventional memory can spare alongside a
// game, so the whole declared image is uploaded to extended memory (XMS) once
// at load time and stays there. Nothing addresses XMS directly: reading it
// means asking the XMS driver to copy bytes down into conventional memory, and
// each such copy is expensive. Two very different access patterns follow from
// that, and they are handled differently on purpose.
//
// - Packed patterns are small and are read constantly while sequencing, so they
//   are copied down once at load time and then addressed like ordinary memory.
// - Sample bytes are bulky and are read sequentially by the mixer, so they are
//   streamed through a small set of cache windows instead of being resident.
//
// Sample windows:
// The cache holds one window per module channel. A window is a stride-aligned
// span of a single sample, and asking for a position returns whichever window
// already covers it, refilling the least recently used window when none does.
// Because a refill costs an XMS copy, the mixer asks for a window once per
// render block and then reads freely inside the span it was handed.
//
// A voice being mixed must not have the window pulled out from under it, so
// callers open an epoch with mod_file_begin_sample_view_block(). Windows handed
// out during an epoch cannot be evicted until the next epoch begins.
//
// Usage:
//    mod_file_t mod;
//    mod_event_t event;
//
//    xms_initialize();
//    if (!mod_file_load(&mod, "song.mod")) {
//        return;
//    }
//    mod_file_get_event(&mod, 0, 0, 0, &event);
//    mod_file_unload(&mod);
//    xms_deinitialize();
//
// Contracts:
// - The caller owns the mod_file_t storage. Load and unload manage only its
//   nested resources.
// - XMS must be initialized before mod_file_load() and must remain initialized
//   until after mod_file_unload().
// - The container must be zeroed or previously unloaded. Load refuses to
//   overwrite storage it would otherwise leak.
// - Every XMS-backed read is a foreground operation and must never run inside
//   an interrupt handler.
// - Sample views borrow cache memory owned by the container and stay valid only
//   until the next epoch begins.

#ifndef MOD_FILE_H
#define MOD_FILE_H

// format constants fixed by the MOD layout itself, not tuning choices
#define MOD_FILE_SAMPLE_COUNT        31   // sample descriptors in a tagged MOD
#define MOD_FILE_ORDER_COUNT        128   // entries in the pattern order table
#define MOD_FILE_ROWS_PER_PATTERN    64   // rows every pattern always contains
#define MOD_FILE_MAX_CHANNELS         8   // highest channel count accepted here
#define MOD_FILE_HEADER_SIZE      1084UL  // bytes before the first packed pattern
#define MOD_FILE_NO_SAMPLE          0xFF  // event names no sample of its own

// Candidate cache window sizes, tried largest first when the module loads. A
// larger window means fewer XMS copies while playing, the smaller values exist
// only so a memory-starved machine can still play something.
#define MOD_FILE_CACHE_WINDOW_PREFERRED  16384U
#define MOD_FILE_CACHE_WINDOW_SECONDARY   8192U
#define MOD_FILE_CACHE_WINDOW_MINIMUM      512U
#define MOD_FILE_CACHE_SLOT_INVALID        0xFF // window holds no sample yet

// one sample descriptor, normalized on load: word counts are doubled into byte
// counts, the packed finetune nibble is sign-extended, and unusable loops are
// discarded rather than clamped
typedef struct {
    char name[23];              // trimmed 22-character name, NUL terminated
    unsigned long length;       // sample length in bytes, zero when unused
    signed char finetune;       // -8..+7 pitch trim in 1/8 semitone steps
    unsigned char volume;       // default volume 0..64, higher is rejected
    unsigned long loop_start;   // loop start in bytes, zero when not looping
    unsigned long loop_length;  // loop length in bytes, zero when not looping
    unsigned long data_offset;  // where the bytes begin in the resident image
} mod_sample_t;

// One decoded pattern cell: which sample to pick up, at what pitch, and which
// effect to run. Any field may be absent, and an absent field means the channel
// keeps whatever it was already doing.
typedef struct {
    unsigned char sample;       // 0..30, or MOD_FILE_NO_SAMPLE
    unsigned int period;        // raw 12-bit Amiga period, zero means no note
    unsigned char effect;       // 0..15
    unsigned char parameter;    // effect argument, meaning varies by effect
} mod_event_t;

// Bookkeeping for one cache window. Eviction takes the least recently touched
// window that no voice has claimed during the current epoch.
typedef struct {
    unsigned char sample;          // sample held, or MOD_FILE_CACHE_SLOT_INVALID
    unsigned long block_offset;    // stride-aligned window start within that sample
    unsigned long touch;           // last-use counter, lowest is evicted first
    unsigned int protected_epoch;  // epoch that claimed it, blocks eviction
} mod_file_sample_cache_slot_t;

// A borrowed span of sample bytes now resident in conventional memory. Reads
// are valid for positions in [start, end) and only until the next epoch begins.
typedef struct {
    const unsigned char huge *data; // window base, aligned with position start
    unsigned long start;            // first sample position the window covers
    unsigned long end;              // one past the last position it covers
} mod_file_sample_view_t;

// A loaded module: parsed header fields, the conventional-memory pattern copy,
// and the cache that fronts XMS-resident sample data. Applications read these
// fields for information but leave the storage fields to load and unload.
typedef struct {
    char title[21];                 // trimmed 20-character song title
    char signature[5];              // raw 4-character tag, NUL terminated
    unsigned char channels;         // 4, 6, or 8, decided by the tag
    unsigned char song_length;      // order entries actually played, 1..128
    unsigned char restart_position; // order index to jump to at song end
    unsigned char pattern_count;    // logical pattern count
    unsigned char flt8_layout;      // nonzero when patterns are stored FLT8-paired
    unsigned char order[MOD_FILE_ORDER_COUNT];      // playback sequence of patterns
    mod_sample_t samples[MOD_FILE_SAMPLE_COUNT];    // descriptors, in file order

    unsigned long pattern_data_offset; // where packed patterns start in the image
    unsigned long pattern_data_size;   // total packed pattern bytes
    unsigned long sample_data_offset;  // where sample bytes start in the image
    unsigned long file_size;           // declared size, trailing bytes excluded
    unsigned long resident_size;       // bytes actually uploaded to XMS
    unsigned int xms_handle;           // XMS block holding the whole image

    // packed patterns are copied out of the XMS image once at load time and
    // then remain directly addressable, so sequencing never calls the driver
    unsigned char far *pattern_data;

    // Shared sample window cache. One window per channel, keyed by sample and
    // stride-aligned offset, protected from eviction for the current epoch.
    unsigned char far *sample_cache;
    unsigned int sample_cache_stride;       // bytes per window
    unsigned char sample_cache_slot_count;  // windows available, equals channels
    unsigned long sample_cache_touch;       // monotonic last-use clock
    unsigned int sample_cache_epoch;        // current eviction-protection epoch
    mod_file_sample_cache_slot_t
        sample_cache_slots[MOD_FILE_MAX_CHANNELS];
} mod_file_t;

// module lifecycle

// load and validate one supported tagged MOD file, uploading its declared image
// to XMS and copying the packed patterns down into conventional memory
// parameters:
//   mod: zeroed or previously unloaded container to populate
//   filename: filesystem path to the MOD file to load
// returns: 1 on success, 0 with LAST_ERROR set on failure
// note: a rejected file leaves the container unloaded, never half-loaded
int mod_file_load(mod_file_t *mod, const char *filename);

// release the XMS image, the pattern copy, and the sample cache, then clear the
// container back to its unloaded state
// parameters:
//   mod: container to release, may already be zeroed
void mod_file_unload(mod_file_t *mod);

// pattern and sample access

// decode one packed pattern cell into an event, hiding the FLT8 paired layout
// so callers always address channels 0..channels-1 of one logical pattern
// parameters:
//   mod: loaded module
//   pattern: logical pattern index, below pattern_count
//   row: row index, below MOD_FILE_ROWS_PER_PATTERN
//   channel: channel index, below the module channel count
//   event_out: receives the decoded event
// returns: 1 on success, 0 for out-of-range coordinates or a corrupt cell
int mod_file_get_event(const mod_file_t *mod,
                       unsigned char pattern,
                       unsigned char row,
                       unsigned char channel,
                       mod_event_t *event_out);

// read one sample byte as a signed value, for inspection rather than replay
// parameters:
//   mod: loaded module
//   sample: sample index, below MOD_FILE_SAMPLE_COUNT
//   position: byte position within that sample
//   value_out: receives the sample value, -128..127
// returns: 1 on success, 0 for an out-of-range request or a failed XMS read
// note: this may cost one XMS copy per call, so the mixer uses sample views
int mod_file_get_sample(const mod_file_t *mod,
                        unsigned char sample,
                        unsigned long position,
                        int *value_out);

// sample view cache

// open a new eviction-protection epoch, releasing the claims made in the last
// one so the windows those voices used become reusable again
// parameters:
//   mod: loaded module
void mod_file_begin_sample_view_block(mod_file_t *mod);

// return the cache window covering a sample position, refilling the least
// recently used window from XMS when no resident window already covers it
// parameters:
//   mod: loaded module, with an epoch already begun
//   sample: sample index, below MOD_FILE_SAMPLE_COUNT
//   position: byte position within that sample, below its length
//   view_out: receives the borrowed window and the span it covers
// returns: 1 on success, 0 when the request is invalid or a refill fails
// note: foreground only, and the window is claimed for the current epoch
int mod_file_get_sample_view(mod_file_t *mod,
                             unsigned char sample,
                             unsigned long position,
                             mod_file_sample_view_t *view_out);

// copy a range out of the XMS image, splitting the transfer as needed so no
// single driver copy crosses a 64 KiB far-pointer boundary
// parameters:
//   mod: loaded module
//   offset: byte offset into the resident image
//   destination: far buffer receiving the bytes
//   length: byte count, which XMS requires to be even
// returns: 1 on success, 0 for an invalid range or a driver failure
// note: foreground only, because the driver switches to protected mode
int mod_file_read_bytes(const mod_file_t *mod,
                        unsigned long offset,
                        void far *destination,
                        unsigned int length);

#endif
