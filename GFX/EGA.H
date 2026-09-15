// EGA graphics library for 16-bit DOS mode
//
// Features:
// - EGA mode 0x0D (320x200x16)
// - mode-specific double buffered rendering - choose between
//   RAM and VRAM back buffers, see notes on gfx_draw_target_t enum
//   in GFX.H and ega_initialize() below
// - hardware palette support (16 colors from 64 possible)
// - vsync control for tear-free rendering
// - efficient rectangular region operations
// - Virtual framebuffer (VFB) for hardware scrolling
//   Creates a larger canvas in VRAM (up to 64KB) than the visible screen.
//   The screen becomes a movable viewport into this larger area. When VFB
//   is active, pixel and region APIs target the VFB in VRAM, remapping
//   screen coordinates by the pending scroll position. Raw buffer/page APIs
//   do not convert layouts or coordinates. With GFX_VRAM_BACK_PAGE,
//   ega_flip_buffers() does not flip pages while VFB is active.
// - Palette limitations:
//   EGA mode 0x0D (320x200) does not support the wider 64-color
//   palette and is limited to the default 16 CGA-compatible colors.
//   This limitation exists because EGA monitors automatically detect video timing:
//   - 200-line modes use CGA RGBI emulation (16 colors only)
//   - 350-line modes use full 6-bit RGB allowing all 64 colors
//   Code is prepared to handle the 64-color palette if EGA mode 0x10 is
//   established in future implementations.
//
// Usage:
//    ega_initialize(draw_target)
//    ega_set_vfb_size(512, 400) // optional: enable VFB
//    ega_set_palette()
//    draw to back buffer using ega_set_pixel(), ega_set_region(), etc.
//    ega_set_screen_coordinates(x, y) // set viewport position
//    display on screen using ega_flip_buffers()
//    ega_deinitialize()
//
// Contracts:
// - Call ega_initialize() before any other EGA API and ega_deinitialize() when done.
// - Drawn elements become visible on screen after ega_flip_buffers() is called, except
//   when VFB is active and drawing is redirected to the active page.
// - Returned planar-buffer and VRAM-page pointers are library-owned and valid only while the
//   matching EGA mode remains initialized. Do not free them or replace plane pointers.
//   Query page pointers again after a page flip changes their front/back roles.
// - Pixel coordinates are in screen space with origin at the top-left, VFB mode remaps
//   them internally to the larger virtual canvas.

#ifndef EGA_H
#define EGA_H

#include "gfx.h"

#define EGA_PLANE_SIZE 8000	 // 8000 bytes per plane for 200-line modes (1 bit per pixel per plane)
#define EGA_SCANLINE_SIZE 40 // 40 bytes per scan line (320 pixels ÷ 8 pixels/byte)

#define EGA_PALETTE_16_BYTES 48
#define EGA_PALETTE_64_BYTES 192

// default EGA 16-color palette palette indices
extern const unsigned char EGA_DEFAULT_PALETTE_INDICES[16];
// default EGA 16-color palette, 8-bit RGB values (0-255)
// colors 0-7: standard CGA-compatible colors
// colors 8-15: high-intensity variants
extern const unsigned char EGA_PALETTE_16[EGA_PALETTE_16_BYTES];
// standard EGA 64-color palette, 8-bit RGB values (0-255)
// not used in EGA mode 0x0D (320x200x16)
extern const unsigned char EGA_PALETTE_64[EGA_PALETTE_64_BYTES];


// Enter EGA mode, allocate buffers and select drawing target.
// For more details about drawing targets see notes on gfx_draw_target_t
// enum in GFX.H.
// parameters:
//   draw_target: selects drawing target (GFX_RAM_BACK_BUFFER or GFX_VRAM_BACK_PAGE)
// returns: 1 on success, 0 on failure
int ega_initialize(gfx_draw_target_t draw_target);

// return to text mode, free buffers
void ega_deinitialize(void);


// set default EGA palette
void ega_reset_palette(void);

// set palette with indices from the standard 64-color palette
// parameters:
//   color_indices: borrowed array of indices in 0..63, copied, not retained
//   size: number of entries to set (0..16), remaining entries become black
void ega_set_palette(const unsigned char *color_indices, unsigned int size);

// get current EGA palette data (both indices and colors)
// do not free, query again after palette changes
const unsigned char *ega_get_palette_indices(void);
const unsigned char *ega_get_palette_colors(void);


// clear video memory (all planes)
void ega_clear_screen(void);


// If draw_target = GFX_RAM_BACK_BUFFER is passed to ega_initialize(),
// returns pointer to array of 4 plane buffers allocated separately,
// otherwise returns NULL.
// 8000 bytes per plane for 320x200 (40 bytes per row x 200 rows, 1 bit per pixel).
unsigned char **ega_get_planar_back_buffer(void);

// Copy planar pixel array to back buffer.
// Each plane contains 1 bit per pixel, one byte covering 8 horizontal pixels.
// 8000 bytes per plane for 320x200 (40 bytes per row x 200 rows).
// parameters:
//   pixels: borrowed array of 4 source pointers to plane buffers,
//           each covering8000 bytes
// note: Data is copied, not retained. No VFB stride or scroll conversion
//       is performed.
void ega_set_planar_back_buffer(const unsigned char * const pixels[4]);

// If draw_target = GFX_VRAM_BACK_PAGE is passed to ega_initialize(),
// returns mutable pointer to back page in VRAM, otherwise returns NULL.
// Each plane occupies 8000 bytes for 320x200 (40 bytes per row x 200 rows).
// This is a selected-plane window, not four consecutive planes. Select the read
// or write plane with ega_set_read_plane()/ega_set_write_plane() before access.
unsigned char far* ega_get_planar_back_page(void);

// If draw_target = GFX_VRAM_BACK_PAGE is passed to ega_initialize(),
// returns mutable pointer to screen page in VRAM, otherwise returns NULL.
// Each plane occupies 8000 bytes for 320x200 (40 bytes per row x 200 rows).
// Same selected-plane window rules as ega_get_planar_back_page().
// VFB addressing uses ega_get_planar_stride_bytes() rather than the fixed
// screen stride.
unsigned char far* ega_get_planar_screen_page(void);

// display the current back buffer contents on screen - this is the
// primary method for updating the display after drawing operations
void ega_flip_buffers(void);

// clear back buffer to specified color index in the current palette
// parameters:
//   color_index: palette index (0-15) for clear color
void ega_clear_back_buffer(unsigned char color_index);


// Returns current planar stride in bytes per scanline per plane
// (vfb_width / 8). The screen-sized RAM planes always use 40 bytes
// per row, regardless of VFB size.
unsigned int ega_get_planar_stride_bytes(void);


// Set virtual framebuffer size for hardware scrolling.
// Width and height define the total scrollable area.
// Automatically clamps to fit within 64KB EGA VRAM limit.
// Once set, all drawing operations become VFB-aware.
//
// parameters:
//   width: VFB width in pixels (will be aligned to 8-pixel boundary)
//   height: VFB height in pixels
void ega_set_vfb_size(unsigned int width, unsigned int height);

// get the active virtual framebuffer dimensions
unsigned int ega_get_vfb_width(void);
unsigned int ega_get_vfb_height(void);


// Get/set pixel value from/to back buffer at x,y coordinates.
// Takes/returns color index from the current EGA palette.
// parameters:
//   x: horizontal coordinate
//   y: vertical coordinate
// returns: color index at specified position
unsigned char ega_get_pixel(unsigned int x, unsigned int y);
// parameters:
//   x: horizontal coordinate
//   y: vertical coordinate
//   color_index: palette index (0-15)
void ega_set_pixel(unsigned int x, unsigned int y, unsigned char color_index);
// set pixel value to back buffer by using linear pixel index instead of x,y coordinates
// parameters:
//   pixel_index: screen pixel index y * 320 + x, not a bitplane-byte offset
//   color_index: palette index (0-15)
void ega_set_pixel_by_index(unsigned int pixel_index, unsigned char color_index);


// copy rectangular region from back buffer to destination buffer or vice versa with
// fast path for byte-aligned positions and width, pixel-by-pixel for unaligned cases
// VFB mode reads/writes screen-page VRAM at the scroll position.
//
// memory layout:
//   - RAM buffers: linear (1 byte = 2 pixels in 4-bit packed mode)
//   - back buffer: planar packed format (4 planes, 2 pixels per byte)
//
// common use cases:
//   - store/restore background regions
//   - draw image/sprite to screen
//
// parameters:
//   region: writable pixel storage, spans == NULL
//   src_rect: source rectangle in screen coordinates
//   dst_rect: destination rectangle in region coordinates
void ega_get_region(gfx_region_t *region, const gfx_rectangle_t *src_rect, const gfx_rectangle_t *dst_rect);
// parameters:
//   region: borrowed source pixels or spans
//   src_rect: source rectangle in region coordinates
//   dst_rect: destination rectangle in screen coordinates
void ega_set_region(const gfx_region_t *region, const gfx_rectangle_t *src_rect, const gfx_rectangle_t *dst_rect);


// set vsync state (0 = OFF, non-zero = ON)
// parameters:
//   state: 0 to disable vsync, non-zero to enable
void ega_set_vsync_state(int state);


// select which plane (0-3) to read from or write to in video memory
// parameters:
//   plane: plane number (0-3)
void ega_set_read_plane(unsigned int plane);
// parameters:
//   plane: plane number (0-3)
void ega_set_write_plane(unsigned int plane);


// set target screen position within the virtual framebuffer canvas
//
// parameters:
//   x, y: top-left screen corner coordinates in virtual framebuffer space
//
// returns:
//   1: coordinates accepted (screen stays within VFB boundaries)
//   0: coordinates rejected (screen would cross VFB boundaries)
//
// workflow:
//   ega_set_screen_coordinates(x, y);
//   draw content - strips, sprites, etc.
//   ega_shift_screen();
int ega_set_screen_coordinates(int x, int y);

// move the screen within the virtual framebuffer using hardware scrolling
// via CRTC with pixel panning
void ega_shift_screen();

#endif
