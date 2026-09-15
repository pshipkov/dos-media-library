// Common graphics definitions and data structures for 16-bit DOS mode.
// Provides shared types, enumerations, and containers used by all GFX libraries.
//
// Contracts:
// - GFX_SCREEN_WIDTH and GFX_SCREEN_HEIGHT describe the currently initialized graphics mode.
// - img_t pixel data always lives in RAM and stores palette indices, not RGB triplets.
// - gfx_region_t is a data description only, callers must supply buffers in the mode-specific
//   layout documented by the consuming API.
// - This header defines shared types and globals only (does not initialize hardware).

#ifndef GFX_CMN_H
#define GFX_CMN_H

#define ACCURATE_8TO6BIT(val) (((val) * 63) / 255)
// currently not used in favor of the accurate method
// check notes in VGA.C vga_set_palette for more details
#define FAST_8TO6BIT(val) ((val) >> 2)

// maximum allowed width/height in pixels for any single RAM-resident graphics
// buffer (img_t, spr_t, and callers that build gfx_region_t rectangles from those)
#define GFX_MAX_DIMENSION       2048U

// maximum allowed total pixel count (width * height) for any single RAM-resident
// graphics buffer. 76800 = 320x240 (largest screen resolution supported)
#define GFX_MAX_PIXEL_COUNT     76800UL

// global screen dimensions - set by graphics
// library initialize/deinitialize functions
extern unsigned int GFX_SCREEN_WIDTH;
extern unsigned int GFX_SCREEN_HEIGHT;

// graphics mode enumeration
typedef enum {
    CGA,     // 4-color mode (2 bits per pixel)
    EGA,     // 16-color mode (4 bits per pixel) 
    VGA_13H, // 256-color mode (8 bits per pixel)
    VGA_X,   // 256-color planar mode X (320x240)
    VGA_Y    // 256-color planar mode Y (320x200)
} gfx_mode_t;

// draw target enumeration for EGA and VGA-X/Y modes to select between two
// staging areas for planar graphics modes
// 
// 1. GFX_RAM_BACK_BUFFER: 
//    - drawing operations occur in system RAM
//    - multiple draws are generally faster on systems where ISA/VLB/PCI bus
//      speeds are slower than Front Side Bus (FSB) speeds
//    - CPU-to-RAM access is faster than CPU-to-VRAM access
//    - requires additional system memory:
//          16Kb for EGA-0x0D, 64KB for VGA-Y, 76KB for VGA-X
//    - must copy entire buffer to VRAM during ega/vga_flip_buffers()
//
// 2. GFX_VRAM_BACK_PAGE:
//    - drawing operations occur directly in video memory back page
//    - saves system memory
//    - no back page to screen page copy needed during *ga_flip_buffers()
//      as EGA and VGA (X/Y modes only) hardware supports page flipping
//    - can be slower for multiple draw operations due to CPU-to-VRAM access
//      being slower than CPU-to-RAM access in the general case for
//      ISA/VLB/PCI based systems
//    - better for memory-constrained systems or simple scenes
typedef enum {
    GFX_RAM_BACK_BUFFER,   // draw to RAM-based planar back buffer
    GFX_VRAM_BACK_PAGE     // draw directly to VRAM back page
} gfx_draw_target_t;

// span compression structures, owned by a spr_t when created by the SPR library
typedef struct {
    unsigned short start_offset;     // pixel position from the start of a column/row
    unsigned short pixel_count;      // number of pixels in span
} gfx_span_header_t;

typedef struct {
    unsigned short num_spans;        // number of spans
    unsigned short total_pixels;     // total non-transparent pixels
    gfx_span_header_t *headers;      // array of span headers
    unsigned char *pixel_data;       // concatenated spans, one byte per palette index
} gfx_span_line_t;

typedef struct gfx_span_collection_t {
    unsigned char is_column_major;   // layout type - nonzero for VGA-X/Y, zero for other modes
    unsigned short line_count;       // height (row-major) or width (column-major)
    gfx_span_line_t *lines;          // array of compressed lines
} gfx_span_collection_t;

typedef struct {
    int min_x; // left boundary (inclusive)
    int min_y; // top boundary (inclusive)
    int max_x; // right boundary (inclusive)
    int max_y; // bottom boundary (inclusive)
} gfx_rectangle_t;

// layout of the caller's RAM data
typedef enum {
    GFX_REGION_SPRITE = 0, // compact sprite pixels or compressed spans
    GFX_REGION_SCREEN      // native pixel layout for whole-screen copies
} gfx_region_layout_t;

// Fast-path predicate - GFX_REGION_IS_SCREEN(region).
// True when the region is sized for a full screen buffer (native layout).
// Screen storage must be requested explicitly and be sized for the screen.
#define GFX_REGION_IS_SCREEN(region) \
    ((region)->layout == GFX_REGION_SCREEN && \
     (region)->width == GFX_SCREEN_WIDTH && (region)->height == GFX_SCREEN_HEIGHT)

// Fast-path predicate - GFX_RECT_SPANS_SCREEN(rect).
// True when a rectangle covers the full screen starting at the origin.
#define GFX_RECT_SPANS_SCREEN(rect) \
    ((rect)->min_x == 0 && \
     (rect)->min_y == 0 && \
     (rect)->max_x == (int)GFX_SCREEN_WIDTH - 1 && \
     (rect)->max_y == (int)GFX_SCREEN_HEIGHT - 1)

// Source/destination descriptor for backend get_region()/set_region().
// The caller must allocate, populate, retain, and free these pointers.
// get_region() requires writable pixels and spans == NULL.
// set_region() reads pixels when spans == NULL, otherwise it reads the
// compressed span data.
typedef struct {
    // uncompressed pixels data in the selected mode/layout
    unsigned char huge *pixels;
    // compressed pixels data for transparent sprites
    struct gfx_span_collection_t *spans;
    // Dimensions of the region (in pixels).
    // These describe the full buffer, independently of the copy rectangles.
    // Width is the stride of the buffer, height is the total rows.
    // When width == GFX_SCREEN_WIDTH and height == GFX_SCREEN_HEIGHT, the region is
    // treated as fullscreen and pixels are expected to be in native memory layout:
    //   - CGA: interleaved even/odd lines (native CGA format)
    //   - EGA: 4 plane buffers, each (width/8 * height) bytes, 1 bit per pixel
    //   - VGA-13H: linear row-major
    //   - VGA-X/Y: 4 plane buffers, each (width/4 * height) bytes, 8 bits per pixel
    // This enables fast memcpy-based blitting in *ga_set_region().
    int width, height;
    // Always initialize layout, including when pixels will be filled by get_region().
    // Migration: this appended field defaults to sprite storage in zero/aggregate
    // initializers. Callers assigning fields individually must set it explicitly.
    // Existing native fullscreen callers must select GFX_REGION_SCREEN.
    // GFX_REGION_SPRITE (also used for spans):
    //   - CGA: compact interleaved rows, ceil(width/4) bytes per row, odd rows
    //          follow ceil(height/2) even rows, with no 8192-byte bank padding,
    //          each byte stores four 2-bit indices, left pixel in bits 7-6
    //   - EGA: packed row-major, ceil(width/2) bytes per row, high nibble first
    //   - VGA-13H: linear row-major, width bytes per row
    //   - VGA-X/Y: column-major, height bytes per column
    // GFX_REGION_SCREEN requires screen-sized dimensions, both copy rectangles
    // spanning the whole screen, spans == NULL, and no active VFB:
    //   - CGA: 16384 bytes, with odd rows beginning at byte 8192
    //   - EGA: planes 0..3 consecutively, 8000 bytes each, 40 bytes per row;
    //          each plane stores one bit per pixel, left pixel in bit 7
    //   - VGA-13H: linear row-major, 64000 bytes, 320 bytes per row
    //   - VGA-X/Y: planes 0..3 consecutively, 19200/16000 bytes each,
    //          each plane is row-major, 80 bytes per row, one byte per pixel
    //          with plane = x & 3 and byte offset = y * 80 + (x >> 2)
    // Screen dimensions alone never change sprite storage into native storage.
    // VGA-13H uses the same linear representation for both layouts.
    gfx_region_layout_t layout;
} gfx_region_t;

// rgb color container
typedef struct {
    unsigned char r;
    unsigned char g;
    unsigned char b;
} gfx_rgb_t;

// RAM image with one byte per palette index, including images loaded from 4-bit
// files. Row-major, width bytes per row, no file padding or hardware planes.
// IMG_CMN owns this type's lifecycle. It is defined here for shared API use.
// Free the container through img_free(), not its buffers separately. Successful
// img_copy()/img_resize() calls may replace pixels; img_copy() may replace palette.
typedef struct {
    unsigned int width;           // image width in pixels (loaded section)
    unsigned int height;          // image height in pixels (loaded section)
    unsigned int original_width;  // original image width from file
    unsigned int original_height; // original image height from file
    unsigned char huge *pixels;   // owned width * height bytes; huge for >65535 bytes
    unsigned char *palette;       // color palette - RGB triplets (0-255 per cgannel)
    unsigned int palette_size;    // palette size in bytes (num_colors * 3)
} img_t;

#endif
