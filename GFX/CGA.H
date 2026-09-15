// CGA graphics library for 16-bit DOS mode
//
// Features:
// - CGA mode 4
// - hardware palette selection (2 fixed 4-color palettes)
// - double buffered rendering with RAM back buffer
// - efficient rectangular region operations
// - interleaved memory organization support
//
// Supported graphics mode:
// - CGA mode 4 (color graphics)
//    - resolution: 320x200 pixels
//    - color depth: 2 bits per pixel (4 colors)
//    - memory model: interleaved, row-major
//        - even scanlines (0,2,4...) at byte offsets 0..7999
//        - odd scanlines (1,3,5...) at byte offsets 8192..16191
//        - 80 bytes per row, with a 192-byte gap after each bank's rows
//        - 4 pixels packed per byte (bits 7-6, 5-4, 3-2, 1-0)
//    - double buffered with back buffer in RAM
//
// Hardware palette options:
// - palette 0 (warm): black, green, red, brown/yellow
// - palette 1 (cool): black, cyan, magenta, white
// - intensity: normal or bright colors
//
// Usage:
//    cga_initialize()
//    cga_set_palette(temperature, intensity)
//    draw to back buffer using cga_set_pixel(), cga_set_region(), etc.
//    display on screen using cga_flip_buffers()
//    cga_deinitialize()
//
// Contracts:
// - Call cga_initialize() before any other CGA API and cga_deinitialize() when done.
// - Drawn elements become visible on screen after cga_flip_buffers() is called.
// - Returned back-buffer pointers are library-owned and valid only while CGA remains initialized.
// - Pixel coordinates are in screen space with origin at the top-left.

#ifndef CGA_H
#define CGA_H

#include "gfx.h"

// CGA mode 4 supports 2 distinct 4-color palettes
#define CGA_PALETTE_WARM 0    // black, green, red, yellow
#define CGA_PALETTE_COOL 1    // black, cyan, magenta, white
#define CGA_PALETTE_DIM 0     // dim colors
#define CGA_PALETTE_BRIGHT 1  // bright colors

// CGA back buffer size and layout
#define CGA_BUFFER_SIZE 16384   // bytes, including gaps, matches CGA video memory layout
#define CGA_SCANLINE_SIZE 80    // 80 bytes per scan line (320 pixels ÷ 4 pixels/byte)
#define CGA_ODD_START 8192      // odd lines (1,3,5,...) start at offset 8192 (0x2000)

#define CGA_PALETTE_BYTES 12

// CGA 4-color palettes
extern const unsigned char CGA_PALETTE_COOL_BRIGHT[CGA_PALETTE_BYTES];
extern const unsigned char CGA_PALETTE_COOL_DIM[CGA_PALETTE_BYTES];
extern const unsigned char CGA_PALETTE_WARM_BRIGHT[CGA_PALETTE_BYTES];
extern const unsigned char CGA_PALETTE_WARM_DIM[CGA_PALETTE_BYTES];


// set CGA mode, allocate buffers
// returns: 1 on success, 0 on failure
int cga_initialize(void);

// return to text mode, free buffers
void cga_deinitialize(void);


// set palette
// parameters:
//   temperature: 0 = warm, 1 = cool
//   intensity: 0 = dim, 1 = bright
void cga_set_palette(unsigned int temperature, unsigned int intensity);

// get current CGA palette as 8-bit colors (4 colors x RGB = 12 bytes)
// query again after cga_set_palette(), do not free the returned pointer
const unsigned char *cga_get_palette(void);

// clear video memory
void cga_clear_screen(void);

// clear back buffer to specified color index from the 4-color palette
// parameters:
//   color_index: palette index (0-3) for clear color
void cga_clear_back_buffer(unsigned char color_index);

// get mutable pointer to back buffer
// valid until deinitialization/reinitialization, do not free it
unsigned char *cga_get_back_buffer(void);

// copy pixel array (interleaved, row-major, 16384 bytes) to back buffer
// CGA memory layout:
//   - even rows start at byte 0, odd rows at byte 8192, each row is 80 bytes
//   - each 8192-byte bank includes 192 trailing bytes outside the visible image
//   - 4 pixels per byte (2 bits each)
// parameters:
//   pixels: borrowed native-layout source, 16384 bytes, copied, not retained
void cga_set_back_buffer(const unsigned char *pixels);

// display the current back buffer contents on screen - this is the
// primary method for updating the display after drawing operations
void cga_flip_buffers(void);


// Get/set pixel value from/to back buffer at x,y coordinates.
// Takes/returns color index from the CGA palette.
// parameters:
//   x: horizontal coordinate
//   y: vertical coordinate
// returns: color index at specified position
unsigned char cga_get_pixel(unsigned int x, unsigned int y);
// parameters:
//   x: horizontal coordinate
//   y: vertical coordinate
//   color_index: palette index (0-3)
void cga_set_pixel(unsigned int x, unsigned int y, unsigned char color_index);
// set pixel value to back buffer by using linear pixel index instead of x,y coordinates
// parameters:
//   pixel_index: screen pixel index y * 320 + x, not a packed-byte offset
//   color_index: palette index (0-3)
void cga_set_pixel_by_index(unsigned int pixel_index, unsigned char color_index);


// copy rectangular region from back buffer to destination buffer or vice versa with
// fast path for byte-aligned positions and width, pixel-by-pixel for unaligned cases
//
// memory layout is interleaved, row-major
//   - even scanlines in the first half
//   - odd scanlines in the second half
//   - 4 pixels per byte (2 bits each)
//
// common use cases:
//   - capture screen region to image (img_t) for analysis
//   - store/restore background regions before sprite (spr_t) drawing
//     (see spr_store_background/spr_restore_background in SPR.C)
//   - draw image/sprite to screen
//
// parameters:
//   region: writable pixel storage, spans == NULL
//   src_rect: source rectangle in screen coordinates
//   dst_rect: destination rectangle in region coordinates
void cga_get_region(gfx_region_t *region, const gfx_rectangle_t *src_rect, const gfx_rectangle_t *dst_rect);
// parameters:
//   region: borrowed source pixels or spans
//   src_rect: source rectangle in region coordinates
//   dst_rect: destination rectangle in screen coordinates
void cga_set_region(const gfx_region_t *region, const gfx_rectangle_t *src_rect, const gfx_rectangle_t *dst_rect);


// set vsync state (0 = OFF, non-zero = ON)
// parameters:
//   state: 0 to disable vsync, non-zero to enable
void cga_set_vsync_state(int state);

#endif
