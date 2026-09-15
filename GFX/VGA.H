// VGA graphics library for 16-bit DOS mode
//
// Features:
// - VGA modes 13H/X/Y
// - mode-specific double buffered rendering - choose between
//   RAM and VRAM back buffers for VGA-X/Y modes, see notes
//   on gfx_draw_target_t enum in GFX.H and vga_initialize() below
// - hardware palette support (256 colors from 262,144) with
//   automatic color conversion
// - vsync control for tear-free rendering
// - efficient rectangular region operations
// - Virtual framebuffer (VFB) for hardware scrolling (VGA-X/Y only).
//   Creates a larger canvas in VRAM (up to 256KB) than the visible screen.
//   The screen becomes a movable viewport into this larger area. When VFB
//   is active, pixel and region APIs target screen-page VRAM, remapping
//   screen coordinates by the pending scroll position. Raw buffer/page APIs
//   do not convert layouts or coordinates. With GFX_VRAM_BACK_PAGE,
//   vga_flip_buffers() does not flip pages while VFB is active.
//
// Supported graphics modes:
// - VGA mode 13h (standard VGA)
//    - resolution: 320x200 pixels
//    - linear memory model (each pixel = 1 byte)
//    - double buffered, back buffer in RAM
//    - only the screen page (64KB) is addressable
//
// - VGA mode X (unchained planar mode)
//    - resolution: 320x240 pixels (square ratio)
//    - planar memory model (4 planes)
//    - double buffered, hardware page flipping
//    - entire (256KB) VGA VRAM space is addressable
//    - virtual framebuffer for scrolling
//
// - VGA mode Y (unchained planar mode)
//    - resolution: 320x200 pixels
//    - planar memory model (4 planes)
//    - double buffered, hardware page flipping
//    - entire (256KB) VGA VRAM space is addressable
//    - virtual framebuffer for scrolling
//
// Usage:
//    vga_initialize(mode, draw_target)
//    vga_set_vfb_size(512, 512) // optional: enable VFB
//    vga_set_palette()
//    draw to back buffer using vga_set_pixel(), vga_set_region(), etc.
//    vga_set_screen_coordinates(x, y) // set viewport position
//    display on screen using vga_flip_buffers()
//    vga_deinitialize()
//
// Contracts:
// - Call vga_initialize() before any other VGA API and vga_deinitialize() when done.
// - VGA-13H always draws through a RAM back buffer, VGA-X/Y may use GFX_RAM_BACK_BUFFER
//   or GFX_VRAM_BACK_PAGE depending on initialization.
// - Returned buffer/page pointers are library-owned and valid only while the matching
//   mode remains initialized. Do not free them or replace plane pointers.
//   Query page pointers again after a page flip changes their front/back roles.
// - Pixel coordinates are in screen space with origin at the top-left; VFB mode remaps
//   them internally to the larger virtual canvas.

#ifndef VGA_H
#define VGA_H

#include "gfx.h" // vga default palette, rgb

// 320*200 = 64000 bytes per linear page
extern const unsigned long VGA_13H_PAGE_SIZE;
// 320*240/4 = 19200 bytes per plane per page
extern const unsigned long VGA_X_PAGE_SIZE;
// 320*200/4 = 16000 bytes per plane per page
extern const unsigned long VGA_Y_PAGE_SIZE;
// standard VGA palette (0-255), 8-bit RGB values (0-255)
extern const unsigned char VGA_PALETTE_256[768];

// enter VGA mode and allocate buffers
// 
// parameters:
//   mode: specific graphics mode to initialize (VGA_13H, VGA_X, or VGA_Y)
//   draw_target: selects drawing target for VGA-X/Y modes, ignored for VGA-13H,
//                for more details see notes on gfx_draw_target_t enum in GFX.H
// returns: 1 on success, 0 on failure
int vga_initialize(gfx_mode_t mode, gfx_draw_target_t draw_target);

// return to text mode, free buffers
void vga_deinitialize(void);


// reset palette to its default colors
void vga_reset_palette(void);

// Set palette with single array (768 elements, 8-bit RGB triplets).
// VGA modes 13h/X/Y supports 256 simultaneous colors from 262,144 possible colors
// each color defined by 18-bit RGB values (6 bits per channel = 64 levels each).
// The 8-bit to 6-bit color space conversion is performed within the function.
// parameters:
//   rgb: borrowed 768-byte array of 256 RGB triplets (copied, not retained)
void vga_set_palette(const unsigned char *rgb);

// get a borrowed read-only array of 256 RGB triplets (768 bytes, channels 0..255)
// these are cached 8-bit values, not the DAC's 6-bit values, do not free the pointer
const unsigned char *vga_get_palette(void);


// clear screen to specified color index in the current palette
// parameters:
//   color_index: palette index (0-255) for clear color
void vga_clear_screen(unsigned char color_index);


// VGA-13H only
// return a borrowed mutable RAM pointer, 64000 bytes, row-major, 320 bytes per row
// returns NULL in other modes
unsigned char* vga_get_back_buffer(void);

// VGA-13H only
// copy pixel array (linear, row-major, 64000 bytes) to back buffer
// parameters:
//   pixels: borrowed 64000-byte source (320x200) (copied, not retained)
void vga_set_back_buffer(const unsigned char *pixels);

// VGA-X/Y only with draw_target = GFX_RAM_BACK_BUFFER passed to vga_initialize().
// Returns pointer to array of 4 plane buffers allocated separately.
// 19200 bytes per plane for VGA-X (320x240/4)
// 16000 bytes per plane for VGA-Y (320x200/4)
// Each plane is row-major, 80 bytes per row. Pixel (x,y) is at
// plane[x & 3][y * 80 + (x >> 2)], one byte per palette index.
// These RAM planes remain screen-sized even when VFB is active.
unsigned char **vga_get_planar_back_buffer(void);

// VGA-X/Y only
// Copy planar pixel array to RAM back buffer or VRAM back page
// (depending on the draw target passed to vga_initialize()).
// Sources may be separate allocations or views into a larger allocation, but
// each ordinary pointer must cover one complete plane without segment wrap.
// Data is copied, not retained. No VFB stride or scroll conversion is performed.
// 19200 bytes per plane for VGA-X (320x240/4)
// 16000 bytes per plane for VGA-Y (320x200/4)
// parameters:
//   pixels: borrowed array of 4 source pointers in the native row-major layout
void vga_set_planar_back_buffer(const unsigned char * const pixels[4]);

// VGA-X/Y only with draw_target = GFX_VRAM_BACK_PAGE passed to vga_initialize().
// Returns mutable pointer to back page in VRAM.
// This is a selected-plane window, not four consecutive planes. A screen-sized
// page uses 19200 bytes per plane in VGA-X or 16000 in VGA-Y, 80 bytes per row.
// Select the read/write plane with vga_set_read_plane()/vga_set_write_plane().
unsigned char far* vga_get_planar_back_page(void);

// VGA-X/Y only
// Returns a borrowed mutable pointer to the currently displayed page in VRAM
// Same selected-plane window rules as vga_get_planar_back_page(). VFB addressing
// uses vga_get_planar_stride_bytes() rather than the fixed screen stride.
unsigned char far* vga_get_planar_screen_page(void);

// Display the current back buffer contents on screen - this is the
// primary method for updating the display after drawing operations.
// For VGA-13H:
//   - drawing is done to linear back buffer in RAM
//   - copy back buffer in RAM to screen page in VRAM
// For VGA-X/Y configured with back buffer in RAM:
//   - drawing is done to four row-major plane buffers in RAM
//   - copy back buffer in RAM to screen page in VRAM
//   - flip back page <-> screen page
// For VGA-X/Y configured with back page in VRAM:
//   - drawing is done directly to back page in VRAM
//   - flip back page <-> screen page
//
// VFB-aware behavior (VGA-X/Y only with active VFB):
// - with GFX_RAM_BACK_BUFFER: copies to the current scroll position in VFB
// - with GFX_VRAM_BACK_PAGE: no page flip occurs
void vga_flip_buffers(void);

// clear back buffer to specified color index in the current palette
// parameters:
//   color_index: palette index (0-255) for clear color
void vga_clear_back_buffer(unsigned char color_index);


// VGA-X/Y only
// return VRAM row stride in bytes per plane (vfb_width / 4), or 0 in VGA-13H
// screen-sized RAM planes always use 80 bytes per row, regardless of VFB size
unsigned int vga_get_planar_stride_bytes(void);


// VGA-X/Y only
// Set virtual framebuffer size for hardware scrolling.
// Width and height define the total scrollable area (e.g., 512x512).
// Automatically clamps to fit within 256KB VRAM limit.
// Once set, all drawing operations become VFB-aware.
//
// parameters:
//   width: VFB width in pixels (will be aligned to 4-pixel boundary)
//   height: VFB height in pixels
void vga_set_vfb_size(unsigned int width, unsigned int height);

// VGA-X/Y only
// get the active virtual framebuffer dimensions
unsigned int vga_get_vfb_width(void);
unsigned int vga_get_vfb_height(void);


// Get/set pixel value from/to back buffer at x,y screen coordinates.
// VGA-13H supports only back buffer in RAM.
// VGA-X/Y supports back buffer in RAM or back page in VRAM, depends on draw target.
// Takes/returns color index from the current VGA palette.
//
// VFB-aware behavior (VGA-X/Y only with active VFB):
// - automatically transforms to VFB coordinates
// - bounds checking against VFB dimensions
// - returns 0 (black) for reads outside VFB bounds
// - ignores writes outside VFB bounds
// parameters:
//   x: horizontal coordinate
//   y: vertical coordinate
// returns: color index at specified position
unsigned char vga_get_pixel(unsigned int x, unsigned int y);
// parameters:
//   x: horizontal coordinate
//   y: vertical coordinate
//   color_index: palette index (0-255)
void vga_set_pixel(unsigned int x, unsigned int y, unsigned char color_index);
// set pixel value to back buffer by using linear pixel index instead of x,y coordinates
// parameters:
//   pixel_index: screen pixel index y * 320 + x, not a planar-byte offset
//                unsigned 16-bit range cannot address all 76800 VGA-X pixels
//   color_index: palette index (0-255)
void vga_set_pixel_by_index(unsigned int pixel_index, unsigned char color_index);


// Copy between the back buffer/page and caller-owned RAM buffer.
// Rectangles use inclusive pixel coordinates and must be clipped by the caller.
// The smaller rectangle width/height is copied. VFB mode reads/writes screen-page
// VRAM at the scroll position.
//
// GFX_REGION_SPRITE:
//   - VGA-13H: row-major bytes, region->width bytes per row
//   - VGA-X/Y: column-major bytes, region->height bytes per column
//   - set_region() also accepts compressed rows (13H) or columns (X/Y)
// Current X/Y uncompressed copies derive column stride from the RAM-side copy
// rectangle's height. That rectangle must cover the full buffer height:
// min_y = 0, max_y = region->height - 1. Vertical clipping of opaque sprites or
// background copies does not preserve this stride. Horizontal clipping does.
//
// GFX_REGION_SCREEN: VGA-13H uses the same linear bytes; VGA-X/Y use four
// consecutive native planes in RAM, each row-major with 80 bytes per row and
// 19200/16000 bytes per plane. This layout requires whole-screen copies and no
// active VFB. Initialize region->layout explicitly, see GFX.H for the contract.
// VGA-X/Y region pixels are not directly interchangeable with img_t pixels.
//
// common use cases:
//   - capture screen region to image (img_t) for analysis
//   - store/restore background regions before sprite (spr_t) drawing
//     (see spr_store_background/spr_restore_background in SPR.C)
//   - draw image/sprite to screen
//   - copy regions within/from/to VFB for scrolling effects
//
// parameters:
//   region: writable pixel storage, spans == NULL
//   src_rect: source rectangle in screen coordinates
//   dst_rect: destination rectangle in region coordinates
void vga_get_region(gfx_region_t *region, const gfx_rectangle_t *src_rect, const gfx_rectangle_t *dst_rect);
// parameters:
//   region: borrowed source pixels or spans
//   src_rect: source rectangle in region coordinates
//   dst_rect: destination rectangle in screen coordinates
void vga_set_region(const gfx_region_t *region, const gfx_rectangle_t *src_rect, const gfx_rectangle_t *dst_rect);


// control vertical synchronization for tear-free rendering at
// the expense of potentially limiting the maximum frame rate
// parameters:
//   state: 1 to enable vsync, 0 to disable
void vga_set_vsync_state(int state);


// VGA-X/Y only
// select which plane (0-3) to read from or write to in video memory
// parameters:
//   plane: plane number (0-3)
void vga_set_write_plane(unsigned int plane);
// parameters:
//   plane: plane number (0-3)
void vga_set_read_plane(unsigned int plane);


// VGA-X/Y only with VFB active
// set target screen position within the virtual framebuffer canvas
//
// All drawing functions operate in screen-space coordinates. When VFB
// is active, screen-to-VFB coordinates transformation is performed inside
// each drawing function, eliminating the need for user to manually in two
// coordinate systems. Raw buffer/page pointers still use native memory
// coordinates.
//
// parameters:
//   x, y: top-left screen corner coordinates in virtual framebuffer space
//
// returns:
//   1: coordinates accepted (screen stays within VFB boundaries)
//   0: coordinates rejected (screen would cross VFB boundaries)
//
// workflow:
//   vga_set_screen_coordinates(x, y);
//   draw content - strips, sprites, etc.
//   vga_shift_screen();
int vga_set_screen_coordinates(int x, int y);

// VGA-X/Y only with VFB active
// move the screen within the virtual framebuffer using hardware scrolling
// via CRTC with pixel panning
void vga_shift_screen();

#endif
