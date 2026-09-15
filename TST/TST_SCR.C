// Screen scrolling test/demo for legacy PC graphics modes (CGA/EGA/VGA).
// Demonstrates both software and hardware scrolling techniques.
// Most scrolling behaviour is case-specific. The graphics libraries underneath
// provide only the low-level primitives. That separation makes this test more
// complex in code than the others.
//
// Smooth screen scrolling was problematic in early PC graphics. As the viewport
// moves, new content must be drawn in the exposed areas to maintain the illusion
// of a larger world beyond the screen.
//
// - CGA (1981): IBM's first color graphics adapter, 4 colors, no hardware scrolling
// - EGA (1984): enhanced graphics with 16 colors, introduced hardware scrolling
// - VGA (1987): video graphics array, 256 colors, refined hardware scrolling
//
// The test implements two scrolling approaches:
// 1. Software scrolling: copying pixel data in system RAM and blitting to screen
// 2. Hardware scrolling: using the video controller's built-in capabilities
//
// Performance varies between modes due to different memory architectures and
// hardware features. Understanding these differences is necessary for optimizing
// graphics on period-correct hardware.

#include <stdio.h>    // printf for console output
#include <stdlib.h>   // malloc/free for dynamic memory
#include <conio.h>    // getch for keyboard input
#include <dos.h>      // DOS-specific functions
#include <time.h>     // clock() for performance timing
#include <string.h>   // memcpy for buffer operations
#include <alloc.h>    // farfree for planar buffers

#include "gfx.h"      // utility functions
#include "vga.h"      // VGA modes 13h, X, Y support
#include "cga.h"      // CGA 320x200 4-color support
#include "ega.h"      // EGA 320x200 16-color support
#include "img_gfx.h"  // image loading and drawing
#include "img_cmn.h"  // common image structures
#include "spr.h"      // sprite rendering system

// Software scrolling requires keeping a copy of the original screen content
// in system RAM so pixels can be shifted around without losing data. Each
// graphics mode uses different memory layouts:

// CGA uses a linear buffer with 2 bits per pixel (4 colors).
// Size: 16,000 bytes (320x200 pixels / 4 pixels per byte)
static unsigned char *_cga_back_buffer = NULL;

// EGA uses 4 memory planes (bitplanes), one bit per pixel per plane.
// This allows 16 colors (2^4). Each plane is 8,000 bytes.
// Total: 32,000 bytes (4 planes × 8,000 bytes)
static unsigned char *_ega_planar_back_buffer[4] = {NULL, NULL, NULL, NULL};

// VGA mode 13h uses a simple linear buffer, 1 byte per pixel (256 colors).
// Size: 64,000 bytes (320x200 pixels × 1 byte)
static unsigned char *_vga_back_buffer = NULL;

// VGA modes X/Y use 4 planes like EGA but with byte-per-pixel in each plane.
// This unchained mode allows access to all 256KB of VGA memory.
// Mode X: 4 × 19,200 bytes (320×240/4), Mode Y: 4 × 16,000 bytes (320×200/4)
static unsigned char *_vga_planar_back_buffer[4] = {NULL, NULL, NULL, NULL};

// tracks current scroll position for software scrolling
static int _last_x = 0, _last_y = 0;

// Hardware scrolling is supported by EGA and VGA modes X/Y only.
// These modes can address more video memory than fits on screen, creating
// a "virtual framebuffer" (VFB) - a larger canvas the screen smoothly pans
// across.

// Initial viewport position within the virtual framebuffer.
int _initial_x = 150; // horizontal offset in pixels
int _initial_y = 250; // vertical offset in pixels

// Actual position after hardware limitations are applied.
// Hardware may clamp or align these values (e.g., EGA requires 8-pixel alignment).
static int _actual_initial_x = 0;
static int _actual_initial_y = 0;

// Virtual framebuffer dimensions - the total scrollable area.
// Limited by available video RAM: EGA has 256KB, enough for ~2.5 screens.
// Common sizes: 512×512, 640×400, or 1024×256 pixels.
int vfb_width = 512;  // must fit within video memory constraints
int vfb_height = 512; // total size: (width × height × bytes_per_pixel) / planes

// scroll speed configuration - pixels to move per frame
int _scroll_speeds[] = {1, 2, 4, 8}; // powers of 2 work best with hardware
int _scroll_speed_index = 1;         // default: 2 pixels per frame

// Number of frames to scroll in each direction during the test.
// This creates a scrolling pattern: right -> down -> left -> up -> diagonal.
//
// For hardware scrolling modes (EGA/VGA-X/Y):
// Total scroll distance = _num_frames × _scroll_speeds[_scroll_speed_index]
// This distance must be less than (VFB_SIZE - SCREEN_SIZE) to avoid hitting
// the virtual framebuffer boundaries.
//
// Example: 512×512 VFB with 320×200 screen allows max 192 pixels horizontal
// and 312 pixels vertical scrolling. At speed 2, only 96 frames can be scrolled
// safely in each direction.
int _num_frames = 100;

// Convert standard linear pixel buffer to EGA's packed format.
//
// EGA's 16-color mode uses an unusual packed pixel format to save memory:
// - each pixel needs 4 bits (16 colors = 2^4)
// - two pixels are packed into each byte
// - even pixel (left) occupies high nibble (bits 7-4)
// - odd pixel (right) occupies low nibble (bits 3-0)
//
// Example byte layout: [EEEE OOOO] where E=even pixel, O=odd pixel
// pixels 0,1 -> byte 0; pixels 2,3 -> byte 1; etc.
//
// This differs from EGA's native planar format used in video memory.
// The conversion is necessary when preparing image data for transfer.
static void _convert_linear_to_row_major(const unsigned char *linear_pixels,
                                          unsigned char *row_major_buffer,
                                          unsigned int width, unsigned int height) {
    unsigned int x, y;
    unsigned long src_idx, dst_idx;
    unsigned char even_pixel, odd_pixel;

    // process image row by row
    for (y = 0; y < height; y++) {
        // process pairs of pixels (even/odd) within each row
        for (x = 0; x < width; x += 2) {
            // calculate source position in linear buffer
            src_idx = (unsigned long)y * width + x;
            // calculate destination position in packed buffer (half the x-index)
            dst_idx = ((unsigned long)y * width + x) / 2;

            // extract pixel values and ensure they're 4-bit (0-15)
            even_pixel = linear_pixels[src_idx] & 0x0F;  // mask to 4 bits
            // handle odd-width images gracefully
            odd_pixel = (x + 1 < width) ? (linear_pixels[src_idx + 1] & 0x0F) : 0;

            // pack two 4-bit values into one byte:
            // shift even pixel to high nibble, OR with odd pixel in low nibble
            row_major_buffer[dst_idx] = (even_pixel << 4) | odd_pixel;
        }
    }
}

// Convert row-major to column-major pixel layout for VGA mode X/Y.
//
// VGA's unchained modes (X and Y) use column-major ordering to optimize
// hardware plane switching. This means pixels are stored column-by-column
// rather than row-by-row:
//
// row-major (normal):     column-major (VGA X/Y):
//   p[0] p[1] p[2] ...      p[0] p[320] p[640] ...
//   p[320] p[321] ...       p[1] p[321] p[641] ...
//
// In planar modes, consecutive horizontal pixels map to different planes.
// Column-major layout keeps pixels in the same plane together in memory,
// reducing plane switches and improving performance.
//
// The transformation: pixel[y][x] becomes pixel[x][y] in memory.
static void _convert_linear_to_column_major(const unsigned char *linear_pixels, 
                                          unsigned char *column_major_buffer,
                                          unsigned int width, unsigned int height) {
    unsigned int x, y;
    unsigned long src_idx, dst_idx;

    // iterate through all pixels and transpose their storage order
    for (y = 0; y < height; y++) {
        for (x = 0; x < width; x++) {
            // source: traditional row-major layout
            // pixel position = row_number × row_width + column_number
            src_idx = (unsigned long)y * width + x;

            // destination: column-major layout for VGA planar modes
            // pixel position = column_number × column_height + row_number
            dst_idx = (unsigned long)x * height + y;

            // simple copy - no format change, just reordering
            column_major_buffer[dst_idx] = linear_pixels[src_idx];
        }
    }
}

// Convert column-major (column-packed) linear pixels to EGA packed row-major format.
// Input buffer stores pixels column by column (each column contiguous), output packs
// two pixels per byte in row-major order (same layout expected by ega_set_region).
static void _convert_column_major_to_packed_row_major(const unsigned char *column_major_buffer,
                                                      unsigned char *packed_buffer,
                                                      unsigned int width, unsigned int height) {
    unsigned int y, x;
    unsigned long dst_idx;
    unsigned char even_pixel, odd_pixel;

    for (y = 0; y < height; y++) {
        unsigned long row_base = (unsigned long)y * width;
        for (x = 0; x < width; x += 2) {
            // column-major index: column * height + row
            even_pixel = column_major_buffer[(unsigned long)x * height + y] & 0x0F;
            if (x + 1 < width) {
                odd_pixel = column_major_buffer[(unsigned long)(x + 1) * height + y] & 0x0F;
            } else {
                odd_pixel = 0;
            }
            dst_idx = (row_base + x) >> 1;
            packed_buffer[dst_idx] = (even_pixel << 4) | odd_pixel;
        }
    }
}

// Prepare the initial screen content for hardware scrolling modes.
//
// Hardware scrolling works by moving a viewport within a larger virtual
// framebuffer (VFB) in video memory. This function sets up that initial
// content, handling the format conversions required by each graphics mode.
//
// Key concepts:
// - The VFB is larger than the visible screen (e.g., 512×512 vs 320×200)
// - The screen acts as a moveable window into this larger area
// - Initial content must be placed at the starting viewport position
// - Different modes require different pixel formats and memory layouts
//
// This function is only used in GFX_VRAM_BACK_PAGE mode where we draw
// directly to video memory. GFX_RAM_BACK_BUFFER mode handles this differently.
static void _init_screen_for_hw_scrolling(img_t *image, gfx_mode_t mode) {
    if (mode == EGA) {
        gfx_rectangle_t src_rect, dst_rect;
        gfx_region_t region;
        unsigned char *row_major_buffer;
        unsigned long buffer_size;
        int center_x, center_y;

        // EGA uses packed format: 2 pixels per byte
        buffer_size = ((unsigned long)image->width * (unsigned long)image->height + 1) / 2;
        row_major_buffer = (unsigned char *)malloc(buffer_size);
        if (!row_major_buffer) return;

        // convert linear pixels to EGA packed row-major format
        _convert_linear_to_row_major(image->pixels, row_major_buffer, image->width, image->height);

        // center the image in screen space
        center_x = (int)((GFX_SCREEN_WIDTH - image->width) / 2);
        center_y = (int)((GFX_SCREEN_HEIGHT - image->height) / 2);

        //source rectangle: from buffer (full image)
        src_rect.min_x = 0;
        src_rect.min_y = 0;
        src_rect.max_x = (int)image->width - 1;
        src_rect.max_y = (int)image->height - 1;
        // destination rectangle: to screen (centered)
        dst_rect.min_x = center_x;
        dst_rect.min_y = center_y;
        dst_rect.max_x = center_x + (int)image->width - 1;
        dst_rect.max_y = center_y + (int)image->height - 1;

        region.pixels = row_major_buffer;
        region.spans = NULL;
        region.layout = GFX_REGION_SPRITE;
        region.width = image->width;
        region.height = image->height;

        ega_set_region(&region, &src_rect, &dst_rect);

        free(row_major_buffer);
    } else {
        // convert to column-major format
        gfx_rectangle_t src_rect, dst_rect;
        gfx_region_t region;
        int center_x, center_y;
        unsigned char *column_major_buffer;
        unsigned long buffer_size = (unsigned long)image->width * (unsigned long)image->height;

        column_major_buffer = (unsigned char *)malloc(buffer_size);
        if (!column_major_buffer) return;

        _convert_linear_to_column_major(image->pixels, column_major_buffer, image->width, image->height);

        // position image centered in screen space
        center_x = (GFX_SCREEN_WIDTH - (int)image->width) / 2;
        center_y = (GFX_SCREEN_HEIGHT - (int)image->height) / 2;

        // source rectangle: from buffer (full image)
        src_rect.min_x = 0;
        src_rect.min_y = 0;
        src_rect.max_x = (int)image->width - 1;
        src_rect.max_y = (int)image->height - 1;
        // destination rectangle: to screen (centered)
        dst_rect.min_x = center_x;
        dst_rect.min_y = center_y;
        dst_rect.max_x = center_x + (int)image->width - 1;
        dst_rect.max_y = center_y + (int)image->height - 1;

        region.pixels = column_major_buffer;
        region.spans = NULL;
        region.layout = GFX_REGION_SPRITE;
        region.width = image->width; // set region dimensions for stride calculations
        region.height = image->height;

        vga_set_region(&region, &src_rect, &dst_rect);

        free(column_major_buffer);
    }
}

// Hardware scrolling helpers (VGA-X/Y/EGA):
// Draw newly exposed vertical/horizontal strips from existing buffer content
// world_x_start tells where the world position of the left edge of the strip content
static void _draw_vertical_strip_to_screen(gfx_mode_t mode, gfx_draw_target_t draw_target,
                                            int view_x, int view_y,
                                            int strip_x, int world_x_start,
                                            int strip_width, int height) {
    unsigned char *strip_buffer;
    gfx_region_t strip_region;
    gfx_rectangle_t strip_rect, src_rect, dst_rect;
    int x, y, plane, byte_x, src_x, src_y;
    unsigned long buf_idx;
    unsigned int offset;
    unsigned char far *planar_vram = NULL;
    unsigned int planar_byte_offset = 0;
    unsigned int planar_bit_pos = 0;
    unsigned int planar_stride = 0;
    unsigned char planar_pixel_value = 0;
    unsigned char **ram_buffer;
    unsigned int stride;
    int vfb_active;
    int tile_offset_x, tile_offset_y;
    int p;

    if (strip_width <= 0 || height <= 0) return;
    strip_region.layout = GFX_REGION_SPRITE;

    // allocate column-major buffer for the strip
    strip_buffer = (unsigned char *)malloc((unsigned long)strip_width * height);
    if (!strip_buffer) return;

    // fill buffer from existing RAM/VRAM buffer content
    buf_idx = 0;

    if (draw_target == GFX_RAM_BACK_BUFFER) {
        // read from RAM back buffer
        if (mode == EGA) { // read directly from planar buffer
            ram_buffer = ega_get_planar_back_buffer();
            if (ram_buffer) {
                for (x = 0; x < strip_width; x++) {
                    for (y = 0; y < height; y++) {
                        // Calculate source position for tiling.
                        // Treat the screen content as an infinitely repeating tile.
                        src_x = ((world_x_start - _actual_initial_x) + x) % GFX_SCREEN_WIDTH;
                        src_y = ((view_y - _actual_initial_y) + y) % GFX_SCREEN_HEIGHT;

                        // handle negative modulo (C doesn't wrap negatives correctly)
                        if (src_x < 0) src_x += GFX_SCREEN_WIDTH;
                        if (src_y < 0) src_y += GFX_SCREEN_HEIGHT;

                        // Extract pixel from EGA's bit-packed planar format.
                        // Each byte contains 8 pixels (1 bit each)
                        planar_byte_offset = (src_y * EGA_SCANLINE_SIZE) + (src_x >> 3);
                        planar_bit_pos = 7 - (src_x & 7);  // bit position within byte
                        planar_pixel_value = 0;

                        // Combine bits from all 4 planes to form 4-bit color value.
                        // Plane 0 = bit 0, Plane 1 = bit 1, etc.
                        for (plane = 0; plane < 4; plane++) {
                            if (ram_buffer[plane][planar_byte_offset] & (1 << planar_bit_pos)) {
                                planar_pixel_value |= (1 << plane);
                            }
                        }

                        strip_buffer[buf_idx] = planar_pixel_value;
                        buf_idx++;
                    }
                }
            }
        } else { // VGA-X/Y: read from planar buffer
            ram_buffer = vga_get_planar_back_buffer();
            stride = GFX_SCREEN_WIDTH >> 2;

            for (x = 0; x < strip_width; x++) {
                for (y = 0; y < height; y++) {
                    // calculate source position relative to initial image placement
                    src_x = ((world_x_start - _actual_initial_x) + x) % GFX_SCREEN_WIDTH;
                    src_y = ((view_y - _actual_initial_y) + y) % GFX_SCREEN_HEIGHT;

                    // handle negative wrapping
                    if (src_x < 0) src_x += GFX_SCREEN_WIDTH;
                    if (src_y < 0) src_y += GFX_SCREEN_HEIGHT;

                    // read from planar RAM buffer
                    plane = src_x & 3;
                    byte_x = src_x >> 2;
                    offset = src_y * stride + byte_x;

                    strip_buffer[buf_idx] = ram_buffer[plane][offset];
                    buf_idx++;
                }
            }
        }
    } else if (draw_target == GFX_VRAM_BACK_PAGE) {
        // reading directly from video RAM - slower due to ISA bus speed

        // check if virtual framebuffer is larger than screen
        vfb_active = (vfb_width > GFX_SCREEN_WIDTH) || (vfb_height > GFX_SCREEN_HEIGHT);

        if (mode == EGA) {
            planar_stride = ega_get_planar_stride_bytes();
            planar_vram = vfb_active ? ega_get_planar_screen_page()
                                     : ega_get_planar_back_page();

            if (!planar_vram || planar_stride == 0) {
                free(strip_buffer);
                return;
            }

            for (x = 0; x < strip_width; x++) {
                for (y = 0; y < height; y++) {
                    tile_offset_x = (world_x_start - _initial_x) + x;
                    while (tile_offset_x < 0) tile_offset_x += GFX_SCREEN_WIDTH;
                    tile_offset_x = tile_offset_x % GFX_SCREEN_WIDTH;
                    src_x = _initial_x + tile_offset_x;

                    tile_offset_y = (view_y - _initial_y) + y;
                    while (tile_offset_y < 0) tile_offset_y += GFX_SCREEN_HEIGHT;
                    tile_offset_y = tile_offset_y % GFX_SCREEN_HEIGHT;
                    src_y = _initial_y + tile_offset_y;

                    planar_byte_offset = (unsigned int)src_y * planar_stride + (unsigned int)(src_x >> 3);
                    planar_bit_pos = 7 - (src_x & 7);
                    planar_pixel_value = 0;

                    for (plane = 0; plane < 4; plane++) {
                        ega_set_read_plane(plane);
                        if (planar_vram[planar_byte_offset] & (1 << planar_bit_pos)) {
                            planar_pixel_value |= (1 << plane);
                        }
                    }

                    buf_idx = (unsigned long)x * height + y;
                    strip_buffer[buf_idx] = planar_pixel_value;
                }
            }
        } else { // VGA-X/Y
            planar_stride = vga_get_planar_stride_bytes();
            planar_vram = vfb_active ? vga_get_planar_screen_page()
                                     : vga_get_planar_back_page();

            if (!planar_vram || planar_stride == 0) {
                free(strip_buffer);
                return;
            }

            // Process all pixels from one plane before switching.
            // Plane switching requires I/O port access (slow), so minimize it.
            for (p = 0; p < 4; p++) {
                vga_set_read_plane(p); // set plane once for batch

                // process columns that belong to this plane
                for (x = 0; x < strip_width; x++) {
                    tile_offset_x = (world_x_start - _initial_x) + x;
                    while (tile_offset_x < 0) tile_offset_x += GFX_SCREEN_WIDTH;
                    tile_offset_x = tile_offset_x % GFX_SCREEN_WIDTH;
                    src_x = _initial_x + tile_offset_x;

                    // skip if this column doesn't belong to current plane
                    if ((src_x & 3) != p) continue;

                    byte_x = src_x >> 2;

                    for (y = 0; y < height; y++) {
                        tile_offset_y = (view_y - _initial_y) + y;
                        while (tile_offset_y < 0) tile_offset_y += GFX_SCREEN_HEIGHT;
                        tile_offset_y = tile_offset_y % GFX_SCREEN_HEIGHT;
                        src_y = _initial_y + tile_offset_y;

                        offset = (unsigned int)src_y * planar_stride + (unsigned int)byte_x;
                        // calculate destination index in column-major buffer
                        buf_idx = (unsigned long)x * height + y;
                        strip_buffer[buf_idx] = planar_vram[offset];
                    }
                }
            }
        }
    }

    // convert to packed format or use pixel-by-pixel drawing
    if (mode == EGA) {
        unsigned char *packed_buffer;
        unsigned long packed_size = (((unsigned long)strip_width * (unsigned long)height) + 1UL) >> 1;

        packed_buffer = (unsigned char *)malloc(packed_size);
        if (packed_buffer) {
            _convert_column_major_to_packed_row_major(strip_buffer, packed_buffer, strip_width, height);

            strip_region.pixels = packed_buffer;
            strip_region.spans = NULL;
            strip_region.width = strip_width;
            strip_region.height = height;

            src_rect.min_x = 0;
            src_rect.min_y = 0;
            src_rect.max_x = strip_width - 1;
            src_rect.max_y = height - 1;

            dst_rect.min_x = strip_x;
            dst_rect.min_y = 0;
            dst_rect.max_x = strip_x + strip_width - 1;
            dst_rect.max_y = height - 1;

            ega_set_region(&strip_region, &src_rect, &dst_rect);
            free(packed_buffer);
        } else {
            for (x = 0; x < strip_width; x++) {
                for (y = 0; y < height; y++) {
                    buf_idx = (unsigned long)x * height + y;
                    ega_set_pixel(strip_x + x, y, strip_buffer[buf_idx]);
                }
            }
        }
    } else {
        // VGA can use set_region with the column-major buffer
        strip_region.pixels = strip_buffer;
        strip_region.spans = NULL;
        strip_region.width = strip_width; // set region dimensions for stride calculations
        strip_region.height = height;

        // source rectangle: from buffer (full strip)
        src_rect.min_x = 0;
        src_rect.min_y = 0;
        src_rect.max_x = strip_width - 1;
        src_rect.max_y = height - 1;
        // destination rectangle: to screen at strip_x position
        dst_rect.min_x = strip_x;
        dst_rect.min_y = 0;
        dst_rect.max_x = strip_x + strip_width - 1;
        dst_rect.max_y = height - 1;

        vga_set_region(&strip_region, &src_rect, &dst_rect);
    }

    free(strip_buffer);
}

// world_y_start is the world position of the top edge of the strip content
static void _draw_horizontal_strip_to_screen(gfx_mode_t mode, gfx_draw_target_t draw_target,
                                            int view_x, int view_y,
                                            int world_y_start,
                                            int strip_height) {
    unsigned char *strip_buffer;
    gfx_region_t strip_region;
    gfx_rectangle_t strip_rect, src_rect, dst_rect;
    int x, y, plane, byte_x, src_x, src_y;
    int strip_y;
    unsigned long buf_idx;
    unsigned int offset;
    unsigned char far *planar_vram = NULL;
    unsigned int planar_byte_offset = 0;
    unsigned int planar_bit_pos = 0;
    unsigned int planar_stride = 0;
    unsigned char planar_pixel_value = 0;
    unsigned char **ram_buffer;
    unsigned int stride;
    int vfb_active;
    int tile_offset_x, tile_offset_y;
    int p;

    if (strip_height <= 0 || GFX_SCREEN_WIDTH <= 0) return;
    strip_region.layout = GFX_REGION_SPRITE;

    // calculate strip Y position on screen (0 for top strip, GFX_SCREEN_HEIGHT-strip_height for bottom)
    if (world_y_start <= view_y) {
        strip_y = 0; // drawing at top of screen (scrolling up)
    } else {
        strip_y = GFX_SCREEN_HEIGHT - strip_height; // drawing at bottom (scrolling down)
    }

    // allocate column-major buffer for the strip
    strip_buffer = (unsigned char *)malloc((unsigned long)GFX_SCREEN_WIDTH * strip_height);
    if (!strip_buffer) return;

    // fill buffer from existing RAM/VRAM buffer content
    buf_idx = 0;

    if (draw_target == GFX_RAM_BACK_BUFFER) {
        // read from RAM back buffer
        if (mode == EGA) { // read directly from planar buffer (like VGA does)
            ram_buffer = ega_get_planar_back_buffer();
            if (ram_buffer) {
                for (x = 0; x < GFX_SCREEN_WIDTH; x++) {
                    src_x = ((view_x - _actual_initial_x) + x) % GFX_SCREEN_WIDTH;
                    // handle negative wrapping
                    if (src_x < 0) src_x += GFX_SCREEN_WIDTH;

                    for (y = 0; y < strip_height; y++) {
                        // calculate source position relative to initial image placement
                        src_y = ((world_y_start - _actual_initial_y) + y) % GFX_SCREEN_HEIGHT;
                        // handle negative wrapping
                        if (src_y < 0) src_y += GFX_SCREEN_HEIGHT;

                        // Extract pixel from EGA's bit-packed planar format.
                        // Each byte contains 8 pixels (1 bit each).
                        planar_byte_offset = (src_y * EGA_SCANLINE_SIZE) + (src_x >> 3);
                        planar_bit_pos = 7 - (src_x & 7);  // bit position within byte
                        planar_pixel_value = 0;

                        // Combine bits from all 4 planes to form 4-bit color value.
                        // plane 0 = bit 0, plane 1 = bit 1, etc.
                        for (plane = 0; plane < 4; plane++) {
                            if (ram_buffer[plane][planar_byte_offset] & (1 << planar_bit_pos)) {
                                planar_pixel_value |= (1 << plane);
                            }
                        }

                        strip_buffer[buf_idx] = planar_pixel_value;
                        buf_idx++;
                    }
                }
            }
        } else { // VGA, read from planar buffer directly
            ram_buffer = vga_get_planar_back_buffer();
            stride = GFX_SCREEN_WIDTH >> 2;

            for (x = 0; x < GFX_SCREEN_WIDTH; x++) {
                src_x = ((view_x - _actual_initial_x) + x) % GFX_SCREEN_WIDTH;
                // handle negative wrapping
                if (src_x < 0) src_x += GFX_SCREEN_WIDTH;

                for (y = 0; y < strip_height; y++) {
                    // calculate source position relative to initial image placement
                    src_y = ((world_y_start - _actual_initial_y) + y) % GFX_SCREEN_HEIGHT;
                    // handle negative wrapping
                    if (src_y < 0) src_y += GFX_SCREEN_HEIGHT;

                // read from planar buffer
                // x coordinate determines plane (0-3) and byte offset
                plane = src_x & 3;   // plane = x modulo 4
                byte_x = src_x >> 2; // byte offset = x / 4
                offset = src_y * stride + byte_x;

                    strip_buffer[buf_idx] = ram_buffer[plane][offset];
                    buf_idx++;
                }
            }
        }
    } else if (draw_target == GFX_VRAM_BACK_PAGE) {
        // reading directly from video RAM - slower due to ISA bus speed

        // check if virtual framebuffer is larger than screen
        vfb_active = (vfb_width > GFX_SCREEN_WIDTH) || (vfb_height > GFX_SCREEN_HEIGHT);

        if (mode == EGA) {
            planar_stride = ega_get_planar_stride_bytes();
            planar_vram = vfb_active ? ega_get_planar_screen_page()
                                     : ega_get_planar_back_page();

            if (!planar_vram || planar_stride == 0) {
                free(strip_buffer);
                return;
            }

            for (x = 0; x < GFX_SCREEN_WIDTH; x++) {
                tile_offset_x = (view_x - _initial_x) + x;
                while (tile_offset_x < 0) tile_offset_x += GFX_SCREEN_WIDTH;
                tile_offset_x = tile_offset_x % GFX_SCREEN_WIDTH;
                src_x = _initial_x + tile_offset_x;

                for (y = 0; y < strip_height; y++) {
                    tile_offset_y = (world_y_start - _initial_y) + y;
                    while (tile_offset_y < 0) tile_offset_y += GFX_SCREEN_HEIGHT;
                    tile_offset_y = tile_offset_y % GFX_SCREEN_HEIGHT;
                    src_y = _initial_y + tile_offset_y;

                    planar_byte_offset = (unsigned int)src_y * planar_stride + (unsigned int)(src_x >> 3);
                    planar_bit_pos = 7 - (src_x & 7);
                    planar_pixel_value = 0;

                    for (plane = 0; plane < 4; plane++) {
                        ega_set_read_plane(plane);
                        if (planar_vram[planar_byte_offset] & (1 << planar_bit_pos)) {
                            planar_pixel_value |= (1 << plane);
                        }
                    }

                    buf_idx = (unsigned long)x * strip_height + y;
                    strip_buffer[buf_idx] = planar_pixel_value;
                }
            }
        } else { // VGA mode X/Y
            planar_stride = vga_get_planar_stride_bytes();
            planar_vram = vfb_active ? vga_get_planar_screen_page()
                                     : vga_get_planar_back_page();

            if (!planar_vram || planar_stride == 0) {
                free(strip_buffer);
                return;
            }

            // Process all pixels from one plane before switching.
            // Plane switching requires I/O port access (slow), so minimize it.
            for (p = 0; p < 4; p++) {
                vga_set_read_plane(p);  // Set plane once for batch

                // process columns that belong to this plane
                for (x = 0; x < GFX_SCREEN_WIDTH; x++) {
                    tile_offset_x = (view_x - _initial_x) + x;
                    while (tile_offset_x < 0) tile_offset_x += GFX_SCREEN_WIDTH;
                    tile_offset_x = tile_offset_x % GFX_SCREEN_WIDTH;
                    src_x = _initial_x + tile_offset_x;

                    // skip if this column doesn't belong to current plane
                    if ((src_x & 3) != p) continue;

                    byte_x = src_x >> 2;

                    for (y = 0; y < strip_height; y++) {
                        tile_offset_y = (world_y_start - _initial_y) + y;
                        while (tile_offset_y < 0) tile_offset_y += GFX_SCREEN_HEIGHT;
                        tile_offset_y = tile_offset_y % GFX_SCREEN_HEIGHT;
                        src_y = _initial_y + tile_offset_y;

                        offset = (unsigned int)src_y * planar_stride + (unsigned int)byte_x;
                        // calculate destination index in column-major buffer
                        buf_idx = (unsigned long)x * strip_height + y;
                        strip_buffer[buf_idx] = planar_vram[offset];
                    }
                }
            }
        }
    }

    if (mode == EGA) {
        unsigned char *packed_buffer;
        unsigned long packed_size = (((unsigned long)GFX_SCREEN_WIDTH * (unsigned long)strip_height) + 1UL) >> 1;

        packed_buffer = (unsigned char *)malloc(packed_size);
        if (packed_buffer) {
            _convert_column_major_to_packed_row_major(strip_buffer, packed_buffer, GFX_SCREEN_WIDTH, strip_height);

            strip_region.pixels = packed_buffer;
            strip_region.spans = NULL;
            strip_region.width = GFX_SCREEN_WIDTH;
            strip_region.height = strip_height;

            src_rect.min_x = 0;
            src_rect.min_y = 0;
            src_rect.max_x = GFX_SCREEN_WIDTH - 1;
            src_rect.max_y = strip_height - 1;

            dst_rect.min_x = 0;
            dst_rect.min_y = strip_y;
            dst_rect.max_x = GFX_SCREEN_WIDTH - 1;
            dst_rect.max_y = strip_y + strip_height - 1;

            ega_set_region(&strip_region, &src_rect, &dst_rect);
            free(packed_buffer);
        } else {
            for (x = 0; x < GFX_SCREEN_WIDTH; x++) {
                for (y = 0; y < strip_height; y++) {
                    buf_idx = (unsigned long)x * strip_height + y;
                    ega_set_pixel(x, strip_y + y, strip_buffer[buf_idx]);
                }
            }
        }
    } else { // VGA can use set_region with the column-major buffer
        strip_region.pixels = strip_buffer;
        strip_region.spans = NULL;
        strip_region.width = GFX_SCREEN_WIDTH; // set region dimensions for stride calculations
        strip_region.height = strip_height;

        // source rectangle: from buffer (full strip)
        src_rect.min_x = 0;
        src_rect.min_y = 0;
        src_rect.max_x = GFX_SCREEN_WIDTH - 1;
        src_rect.max_y = strip_height - 1;
        // destination rectangle: to screen at strip_y position
        dst_rect.min_x = 0;
        dst_rect.min_y = strip_y;
        dst_rect.max_x = GFX_SCREEN_WIDTH - 1;
        dst_rect.max_y = strip_y + strip_height - 1;

        vga_set_region(&strip_region, &src_rect, &dst_rect);
    } 

    free(strip_buffer);
}

// Capture the current screen content for software scrolling.
//
// Software scrolling works by manipulating a copy of the screen in RAM,
// then copying the result back to video memory. This function saves the
// initial screen state so pixels can be shifted around without losing data.
static void _store_back_buffer(gfx_mode_t mode) {
    int i;

    if (mode == CGA) {
        unsigned char *src_buffer = cga_get_back_buffer();
        if (src_buffer) {
            // CGA buffer is 16,000 bytes (80 bytes × 200 lines)
            _cga_back_buffer = (unsigned char *)malloc(CGA_BUFFER_SIZE);
            if (_cga_back_buffer) {
                memcpy(_cga_back_buffer, src_buffer, CGA_BUFFER_SIZE);
            }
        }
    } else if (mode == EGA) {
        unsigned char **src_buffers = ega_get_planar_back_buffer();
        if (src_buffers) {
            for (i = 0; i < 4; i++) {
                _ega_planar_back_buffer[i] = (unsigned char *)malloc(8000);
                if (_ega_planar_back_buffer[i]) {
                    memcpy(_ega_planar_back_buffer[i], src_buffers[i], 8000);
                }
            }
        }
    } else if (mode == VGA_13H) {
        unsigned char *src_buffer = vga_get_back_buffer();
        if (src_buffer) {
            _vga_back_buffer = (unsigned char *)malloc(VGA_13H_PAGE_SIZE);
            if (_vga_back_buffer) {
                memcpy(_vga_back_buffer, src_buffer, VGA_13H_PAGE_SIZE);
            }
        }
    } else { // VGA-X/Y
        unsigned char **src_buffers = vga_get_planar_back_buffer();
        if (src_buffers) {
            for (i = 0; i < 4; i++) {
                _vga_planar_back_buffer[i] = (unsigned char *)malloc(
                    mode == VGA_X ? VGA_X_PAGE_SIZE : VGA_Y_PAGE_SIZE);
                if (_vga_planar_back_buffer[i]) {
                    memcpy(_vga_planar_back_buffer[i], src_buffers[i], 
                        mode == VGA_X ? VGA_X_PAGE_SIZE : VGA_Y_PAGE_SIZE);
                }
            }
        }
    }

    _last_x = 0;
    _last_y = 0;
}

// Software scrolling implementation - shifts screen content by copying pixels.
//
// This function creates the scrolling effect by rearranging pixels in the
// back buffer. It treats the screen as a toroidal surface (wrapping both
// horizontally and vertically) to create infinite scrolling.
//
// Algorithm:
// 1. Calculate wrapped coordinates (handle negative scrolling)
// 2. For each destination row, find the corresponding source row
// 3. Copy pixels with horizontal wrapping
// 4. Handle sub-byte alignment for modes that pack multiple pixels per byte
//
// Performance notes:
// - CGA/EGA require bit-shifting for non-byte-aligned scrolling (slow)
// - VGA-13H uses simple byte copies (fast)
// - VGA-X/Y requires plane management but uses byte boundaries (medium)
void _set_screen_offset(gfx_mode_t mode, int x, int y) {
    int dst_y, src_y, wrap_x, wrap_y;
    unsigned char *dst_row, *src_row;
    int bytes_per_line;
    int wrap_x_bytes;
    int wrap_x_shift;
    int byte, src_byte1, src_byte2, dst_offset, src_offset;
    int i;
    unsigned int off;
    unsigned int stride;
    unsigned int byte_offset;
    unsigned int plane_offset;
    int dp;
    unsigned char *dst_plane_row, *src_plane_row;
    unsigned char **back_buffer;

    _last_x = x;
    _last_y = y;

    // Normalize scroll position to screen dimensions.
    // The double modulo handles negative values correctly:
    // e.g., -10 % 320 = -10, then (-10 + 320) % 320 = 310
    wrap_x = ((x % GFX_SCREEN_WIDTH) + GFX_SCREEN_WIDTH) % GFX_SCREEN_WIDTH;
    wrap_y = ((y % GFX_SCREEN_HEIGHT) + GFX_SCREEN_HEIGHT) % GFX_SCREEN_HEIGHT;

    if (mode == CGA) {
        // CGA packs 4 pixels per byte (2 bits each for 4 colors)

        bytes_per_line = 80;             // 320 pixels / 4 = 80 bytes
        wrap_x_bytes = wrap_x >> 2;      // divide by 4 to get byte offset
        wrap_x_shift = (wrap_x & 3) * 2; // remainder × 2 bits for pixel shift

        for (dst_y = 0; dst_y < GFX_SCREEN_HEIGHT; dst_y++) {
            src_y = (dst_y + wrap_y) % GFX_SCREEN_HEIGHT;

            // CGA uses interlaced memory layout for historical reasons.
            // Even lines (0,2,4...) start at offset 0.
            // Odd lines (1,3,5...) start at offset 0x2000 (8192).
            // This allowed CGA to fit in 16KB while supporting 320x200.
            dst_offset = (dst_y >> 1) * bytes_per_line; // divide Y by 2
            src_offset = (src_y >> 1) * bytes_per_line;
            if (dst_y & 1) dst_offset += CGA_ODD_START; // odd line in upper bank
            if (src_y & 1) src_offset += CGA_ODD_START;

            dst_row = cga_get_back_buffer() + dst_offset;
            src_row = _cga_back_buffer + src_offset;

            if (wrap_x == 0) {
                // no horizontal scrolling - simple row copy
                memcpy(dst_row, src_row, bytes_per_line);
            } else if (wrap_x_shift == 0) {
                // Byte-aligned scroll - can use fast memcpy.
                // Copy right portion to left, then wrap around.
                memcpy(dst_row, src_row + wrap_x_bytes, bytes_per_line - wrap_x_bytes);
                memcpy(dst_row + bytes_per_line - wrap_x_bytes, src_row, wrap_x_bytes);
            } else {
                // Sub-byte scroll - pixels don't align with byte boundaries.
                // Must extract bits from two adjacent bytes and combine.
                // This is slow but necessary for smooth single-pixel scrolling.
                for (byte = 0; byte < bytes_per_line; byte++) {
                    src_byte1 = (byte + wrap_x_bytes) % bytes_per_line;
                    src_byte2 = (byte + wrap_x_bytes + 1) % bytes_per_line;
                    // combine high bits from byte1 with low bits from byte2
                    dst_row[byte] = (src_row[src_byte1] << wrap_x_shift) | 
                                   (src_row[src_byte2] >> (8 - wrap_x_shift));
                }
            }
        }
    }
    else if (mode == EGA) {
        // EGA packs 8 pixels per byte (1 bit each) across 4 planes

        bytes_per_line = 40;        // 320 pixels / 8 = 40 bytes per plane
        wrap_x_bytes = wrap_x >> 3; // divide by 8 for byte offset
        wrap_x_shift = wrap_x & 7;  // remainder for bit position

        for (i = 0; i < 4; i++) {
            for (dst_y = 0; dst_y < GFX_SCREEN_HEIGHT; dst_y++) {
                src_y = (dst_y + wrap_y) % GFX_SCREEN_HEIGHT;

                dst_row = ega_get_planar_back_buffer()[i] + dst_y * bytes_per_line;
                src_row = _ega_planar_back_buffer[i] + src_y * bytes_per_line;

                if (wrap_x == 0) {
                    // no horizontal scrolling
                    memcpy(dst_row, src_row, bytes_per_line);
                } else if (wrap_x_shift == 0) {
                    // byte-aligned horizontal scroll
                    memcpy(dst_row, src_row + wrap_x_bytes, bytes_per_line - wrap_x_bytes);
                    memcpy(dst_row + bytes_per_line - wrap_x_bytes, src_row, wrap_x_bytes);
                } else {
                    // sub-byte horizontal scroll - requires bit shifting
                    for (byte = 0; byte < bytes_per_line; byte++) {
                        src_byte1 = (byte + wrap_x_bytes) % bytes_per_line;
                        src_byte2 = (byte + wrap_x_bytes + 1) % bytes_per_line;
                        dst_row[byte] = (src_row[src_byte1] << wrap_x_shift) | 
                                       (src_row[src_byte2] >> (8 - wrap_x_shift));
                    }
                }
            }
        }
    } else if (mode == VGA_13H) {
        // VGA mode 13h: simple linear buffer, 1 byte per pixel.
        // This is the fastest software scrolling mode.
        for (dst_y = 0; dst_y < GFX_SCREEN_HEIGHT; dst_y++) {
            src_y = (dst_y + wrap_y) % GFX_SCREEN_HEIGHT;
            dst_row = vga_get_back_buffer() + dst_y * GFX_SCREEN_WIDTH;
            src_row = _vga_back_buffer + src_y * GFX_SCREEN_WIDTH;

            // horizontal scrolling via wrapped memory copy
            if (wrap_x == 0) {
                // no horizontal scroll - straight copy
                memcpy(dst_row, src_row, GFX_SCREEN_WIDTH);
            } else {
                // split copy: right part goes left, left part wraps right
                memcpy(dst_row, src_row + wrap_x, GFX_SCREEN_WIDTH - wrap_x);
                memcpy(dst_row + GFX_SCREEN_WIDTH - wrap_x, src_row, wrap_x);
            }
        }
    } else {
        unsigned int sp, carry, total_off;

        stride = GFX_SCREEN_WIDTH >> 2;              // 80 bytes per row per plane
        byte_offset = (unsigned int)wrap_x >> 2; // groups of 4 pixels
        plane_offset = (unsigned int)wrap_x & 3; // intra-group pixel offset
        back_buffer = vga_get_planar_back_buffer();

        for (dp = 0; dp < 4; dp++) {
            sp = (dp + plane_offset) & 3;
            carry = (dp + plane_offset) >> 2; // 0 or 1
            total_off = byte_offset + carry;

            for (dst_y = 0; dst_y < GFX_SCREEN_HEIGHT; dst_y++) {
                src_y = (dst_y + wrap_y) % GFX_SCREEN_HEIGHT;

                dst_plane_row = back_buffer[dp] + dst_y * stride;
                src_plane_row = _vga_planar_back_buffer[sp] + src_y * stride;

                if (total_off == 0) {
                    memcpy(dst_plane_row, src_plane_row, stride);
                } else if (total_off < stride) {
                    // rotate row right by total_off bytes
                    memcpy(dst_plane_row, src_plane_row + total_off, stride - total_off);
                    memcpy(dst_plane_row + (stride - total_off), src_plane_row, total_off);
                } else {
                    // in case wrap_x >= WIDTH (shouldn't happen after modulo), normalize
                    off = total_off % stride;
                    if (off == 0) {
                        memcpy(dst_plane_row, src_plane_row, stride);
                    } else {
                        memcpy(dst_plane_row, src_plane_row + off, stride - off);
                        memcpy(dst_plane_row + (stride - off), src_plane_row, off);
                    }
                }
            }
        }
    }
}

// draw a test sprite on the screen to verify sprite rendering works with screen scrolling
void _draw_sprite(gfx_mode_t mode) {
    spr_t *sprite;
    img_t *image;

    // initialize sprite subsystem for the current graphics mode
    spr_initialize(mode);

    // load appropriate sprite image (EGA uses 16-color version)
    image = img_load_from_file(mode == EGA ? "RES/SPR_EGA.BMP" : "RES/SPR.BMP", 0, 0, 0, 0);
    if (!image) { spr_deinitialize(); return; }

    // convert image to sprite format (handles transparency)
    sprite = spr_create_from_image(image, 0); // 0 = transparent color index
    img_free(image);
    if (!sprite) { spr_deinitialize(); return; }

    // draw sprite at position (100, 100) with clipping enabled
    spr_draw(sprite, 100, 100, SPR_FLAG_CLIP);

    // cleanup
    spr_free(sprite);
    spr_deinitialize();
}

// Test rectangular region copy operations (get_region/set_region)
// to verify screen scrolling works with region operations.
// Copy a 50x50 pixel square from one location to another, to
// test both capture (get) and restore (set) operations.
void _draw_region(gfx_mode_t mode) {
    gfx_rectangle_t get_src_rect, get_dst_rect, set_src_rect, set_dst_rect;
    gfx_region_t region;

    // allocate buffer sized for the pixel format
    if (mode == EGA || mode == CGA) {
        // packed formats: CGA = 2 bits/pixel, EGA = 4 bits/pixel packed
        region.pixels = (unsigned char *)malloc((50 * 50 + 1) / 2);
    } else {
        // VGA uses full bytes: 1 byte per pixel
        region.pixels = (unsigned char *)malloc(50 * 50);
    }
    region.spans = NULL;  // NULL = opaque copy (all pixels)
    region.layout = GFX_REGION_SPRITE;
    region.width = 50;    // must set dimensions for proper stride calculation
    region.height = 50;

    if (region.pixels) {
        // set up rectangles for get_region: reading from screen (50,50) to buffer (0,0)
        get_src_rect.min_x = 50; // 50x50 from screen at (50,50)
        get_src_rect.min_y = 50;
        get_src_rect.max_x = 99;
        get_src_rect.max_y = 99;
        get_dst_rect.min_x = 0; // 50x50 to buffer at (0,0)
        get_dst_rect.min_y = 0;
        get_dst_rect.max_x = 49;
        get_dst_rect.max_y = 49;

        // get region from screen
        if (mode == CGA) {
            cga_get_region(&region, &get_src_rect, &get_dst_rect);
        } else if (mode == EGA) {
            ega_get_region(&region, &get_src_rect, &get_dst_rect);
        } else {
            vga_get_region(&region, &get_src_rect, &get_dst_rect);
        }

        // set up rectangles for set_region: writing from buffer (0,0) to screen (125,75)
        set_src_rect.min_x = 0;   // 50x50 from buffer at (0,0)
        set_src_rect.min_y = 0;
        set_src_rect.max_x = 49;
        set_src_rect.max_y = 49;
        set_dst_rect.min_x = 125; // 50x50 to screen at (125,75)
        set_dst_rect.min_y = 75;
        set_dst_rect.max_x = 174;
        set_dst_rect.max_y = 124;

        // set region to screen
        if (mode == CGA) {
            cga_set_region(&region, &set_src_rect, &set_dst_rect);
        } else if (mode == EGA) {
            ega_set_region(&region, &set_src_rect, &set_dst_rect);
        } else {
            vga_set_region(&region, &set_src_rect, &set_dst_rect);
        }

        free(region.pixels);
    }
}

// Test individual pixel read/write operations to verify screen scrolling
// works with pixel operations.
//
// While get/set_pixel are the slowest graphics operations (no hardware
// acceleration, individual memory accesses), they're essential for:
// - precise drawing algorithms (lines, circles)
// - pixel-perfect collision detection
// - special effects requiring per-pixel control
void _draw_pixels(gfx_mode_t mode) {
    int x, y;
    unsigned char pixel;

    // copy 50x50 region from (50,50) to (185,75) pixel by pixel
    for (y = 0; y < 50; y++) {
        for (x = 0; x < 50; x++) {
            // read pixel from source position
            if (mode == CGA) {
                pixel = cga_get_pixel(50 + x, 50 + y);
                cga_set_pixel(185 + x, 75 + y, pixel);
            } else if (mode == EGA) {
                pixel = ega_get_pixel(50 + x, 50 + y);
                ega_set_pixel(185 + x, 75 + y, pixel);
            } else {
                pixel = vga_get_pixel(50 + x, 50 + y);
                vga_set_pixel(185 + x, 75 + y, pixel);
            }
        }
    }
}

// Main scrolling test function - measures performance across different modes.
//
// Performs:
// 1. Initialization of the graphics mode
// 2. Loading and displaying a test image
// 3. Performing scrolling in multiple directions
// 4. Measuring frames per second (FPS)
//
// Reveals performance differences:
// - software scrolling (CGA, VGA-13H): CPU-intensive pixel copying
// - hardware scrolling (EGA, VGA-X/Y): fast CRTC register updates
//
// Returns: framerate achieved during the test
unsigned long test_scrolling(gfx_mode_t mode, int vsync, gfx_draw_target_t draw_target) {
    img_t *image;
    clock_t start_time;
    unsigned long elapsed_time;
    unsigned long fps_x10;
    int i, frame, total_frames, scroll_x, scroll_y;
    int actual_vfb_width, actual_vfb_height;

    // Display educational message about the scrolling test configuration
    printf("\n");
    if (mode == CGA) {
        printf("CGA lacks hardware scrolling registers, so every pixel must be repositioned\n"
               "manually each frame.\n"
               "Drawing technique:\n"
               "- initialization: An image is loaded from disk into the RAM back buffer.\n"
               "  A sprite and two rectangles are drawn to verify that the sprites, region\n"
               "  and pixel read/write operations work correctly. The RAM back buffer is\n"
               "  captured into a separate RAM buffer to pull pixels from during scrolling.\n"
               "- horizontal scrolling: Each row is split at the scroll offset, with the right\n"
               "  segment copied to the left side and the left segment to the right side. New\n"
               "  columns are filled with pixels taken from the RAM back buffer copy made\n"
               "  during initialization.\n"
               "- vertical scrolling: Each column is split at the scroll offset, with the\n"
               "  bottom segment copied to the top and the top segment copied to the bottom.\n"
               "  New rows are filled with pixels taken from the RAM back buffer copy made\n"
               "  during initialization.\n"
               "- The shifted image in RAM back buffer is blitted to screen.\n"
               "Horizontal scrolling is much slower than vertical as it requires 16000 pixel\n"
               "operations while vertical scrolling only requires 200 memcopies (one per row).\n"
               "Notice how horizontal scrolling is much slower than vertical scrolling.\n");
    } else if (mode == EGA) {
        if (draw_target == GFX_RAM_BACK_BUFFER) {
            printf("EGA features hardware scrolling via Start Address and Pel Panning registers.\n"
                   "Drawing technique using RAM back buffer:\n"
                   "- initialization: Virtual framebuffer (VFB) is established with the screen\n"
                   "  becoming a movable viewport into this larger canvas.\n"
                   "  An image is loaded from file into the RAM back buffer. A sprite and two\n"
                   "  rectangles are drawn to verify that the sprites, region and pixel\n"
                   "  read/write operations work correctly.\n"
                   "  Screen is positioned into the VFB, pixels from RAM back buffer are copied\n"
                   "  to the VFB where the screen is.\n"
                   "- horizontal scrolling: The Start Address register shifts the viewport by\n"
                   "  multiples of 8 pixels (coarse), while Pel Panning handles 0-7 pixel offsets\n"
                   "  (fine). Newly exposed vertical strips are drawn from the RAM back buffer to\n"
                   "  the VFB where the screen is.\n"
                   "- vertical scrolling: The Start Address register adjusts by full scanline\n"
                   "  offsets (40 bytes per line). Newly exposed horizontal strips are drawn from\n"
                   "  the RAM buffer to the VFB where the screen is.\n"
                   "With this technique, only the pixels along the screen edges are updated, which\n"
                   "greatly reduces overhead compared to software scrolling in EGA mode, where\n"
                   "every pixel must be updated each frame.\n");
        } else {
            printf("EGA features hardware scrolling via Start Address and Pel Panning registers.\n"
                   "Drawing technique with writing to VRAM directly (no back buffer/page flipping):\n"
                   "- initialization: Virtual framebuffer (VFB) is established with the screen\n"
                   "  becoming a movable viewport into this larger canvas.\n"
                   "  Screen is positioned into the VFB. An image is loaded from file and drawn\n"
                   "  on screen. A sprite and two rectangles are drawn to verify that sprites,\n"
                   "  region and pixel read/write operations work correctly.\n"
                   "- horizontal scrolling: The Start Address register shifts the viewport by\n"
                   "  multiples of 8 pixels (coarse), while Pel Panning handles 0-7 pixel offsets\n"
                   "  (fine). Newly exposed vertical strips are updated in place by reading pixels\n"
                   "  from the opposite edge of the VFB (wrapping) and writing them to the newly\n"
                   "  visible area.\n"
                   "- vertical scrolling: The Start Address register adjusts by full scanline\n"
                   "  offsets (40 bytes per line). Newly exposed horizontal strips are filled with\n"
                   "  pixels copied from the opposite edge of the VFB.\n"
                   "All operations occur directly in VRAM. This saves precious RAM in resource\n"
                   "constrained systems at the expense of lower performance compared to using a\n"
                   "RAM back buffer (VRAM access is slower, multiple operations build up overhead).\n"
                   "With this technique, only the pixels along the screen edges are updated, which\n"
                   "greatly reduces overhead compared to software scrolling in EGA mode, where\n"
                   "every pixel must be updated each frame.\n");
        }
    } else if (mode == VGA_13H) {
        printf("VGA mode 13h lacks hardware scrolling support, so every pixel must be manually\n"
               "repositioned each frame.\n"
               "Drawing technique:\n"
               "- initialization: An image is loaded from disk into the RAM back buffer.\n"
               "  A sprite and two rectangles are drawn to verify that the sprites, region\n"
               "  and pixel read/write operations work correctly. The RAM back buffer is\n"
               "  captured into a separate RAM buffer to pull pixels from during scrolling.\n"
               "- horizontal scrolling: Each row is split at the scroll offset, with the right\n"
               "  segment copied to the left side and the left segment to the right side. New\n"
               "  columns are filled with pixels taken from the RAM back buffer copy made\n"
               "  during initialization.\n"
               "- vertical scrolling: Each column is split at the scroll offset, with the\n"
               "  bottom segment copied to the top and the top segment copied to the bottom.\n"
               "  New rows are filled with pixels taken from the RAM back buffer copy made\n"
               "  during initialization.\n"
               "- The shifted image in RAM back buffer is blitted to screen.\n"
               "The linear memory model of VGA mode 13h enables the fastest scrolling when\n"
               "either partial or full screen updates are required, making it the best choice\n"
               "for real-world use cases.\n");
    } else if (mode == VGA_X || mode == VGA_Y) {
        if (draw_target == GFX_RAM_BACK_BUFFER) {
            printf("VGA mode X/Y features hardware scrolling via CRTC Start Address register.\n"
                   "Drawing technique using RAM back buffer:\n"
                   "- initialization: Virtual framebuffer (VFB) is established with the screen\n"
                   "  becoming a movable viewport into this larger canvas.\n"
                   "  An image is loaded into the RAM back buffer. A sprite and two rectangles\n"
                   "  are drawn to verify that sprites, region and pixel read/write operations\n"
                   "  work correctly.\n"
                   "  Screen is positioned into the VFB, and pixels from the RAM back buffer are\n"
                   "  copied to the VFB where the screen is.\n"
                   "- horizontal scrolling: The Start Address register shifts the viewport by\n"
                   "  4-pixel increments. Newly exposed vertical strips are drawn from the\n"
                   "  RAM back buffer to the VFB where the screen is.\n"
                   "- vertical scrolling: The Start Address register adjusts by full scanline\n"
                   "  offsets. Newly exposed horizontal strips are drawn from the RAM back buffer\n"
                   "  to the VFB where the screen is.\n"
                   "With this technique, only the pixels along the screen edges are updated, which\n"
                   "greatly reduces overhead compared to software scrolling in VGA-X/Y modes, where\n"
                   "every pixel must be updated each frame.\n");
        } else {
            printf("VGA mode X/Y features hardware scrolling via CRTC Start Address register.\n"
                   "Drawing technique with writing to VRAM directly (no back buffer/page flipping):\n"
                   "- initialization: Virtual framebuffer (VFB) is established with the screen\n"
                   "  becoming a movable viewport into this larger canvas.\n"
                   "  Screen is positioned into the VFB. An image is loaded from file and drawn\n"
                   "  on screen. A sprite and two rectangles are drawn to verify that sprites,\n"
                   "  region and pixel read/write operations work correctly.\n"
                   "- horizontal scrolling: The Start Address register shifts the viewport by\n"
                   "  4-pixel increments. Newly exposed vertical strips are updated in place by\n"
                   "  reading pixels from the opposite edge of the VFB (wrapping) and writing\n"
                   "  them to the newly visible area.\n"
                   "- vertical scrolling: The Start Address register adjusts by full scanline\n"
                   "  offsets. Newly exposed horizontal strips are filled with pixels copied from\n"
                   "  the opposite edge of the VFB.\n"
                   "All operations occur directly in VRAM. This saves precious RAM in resource\n"
                   "constrained systems at the expense of lower performance compared to using a\n"
                   "RAM back buffer (VRAM access is slower, multiple operations build up overhead).\n"
                   "With this technique, only the pixels along the screen edges are updated, which\n"
                   "greatly reduces overhead compared to software scrolling in EGA mode, where\n"
                   "every pixel must be updated each frame.\n");
        }
    }

    printf("(Press any key to continue...)\n");
    getch();

    // hardware scrolling modes start at an offset in the virtual framebuffer
    if(mode == EGA || mode == VGA_X || mode == VGA_Y) { 
        scroll_x = _initial_x;
        scroll_y = _initial_y;
        // override with test position
        scroll_x = 100;
        scroll_y = 10;
        _initial_x = scroll_x;
        _initial_y = scroll_y;
    } else {
        // software scrolling modes always start at (0,0)
        scroll_x = 0;
        scroll_y = 0;
    }

    // initialize the selected graphics mode
    if (mode == CGA) {
        if (!cga_initialize()) {
            printf("Failed to initialize graphics mode\n");
            return 0;
        }
    } else if (mode == EGA) {
        // EGA can use RAM or VRAM for back buffer
        if (!ega_initialize(draw_target)) {
            printf("Failed to initialize graphics mode\n");
            return 0;
        }
    } else if (mode == VGA_13H || mode == VGA_X || mode == VGA_Y) {
        // VGA can use RAM or VRAM for back buffer
        if (!vga_initialize(mode, draw_target)) {
            printf("Failed to initialize graphics mode\n");
            return 0;
        }
    }

    // load test background image, EGA requires a special 16-color version
    image = img_load_from_file(mode == EGA ? "RES/BG_EGA.BMP" : "RES/BG.BMP", 0, 0, 0, 0);
    if (!image) {
        printf("Failed to load image\n");
        if (mode == CGA) cga_deinitialize();
        else if (mode == EGA) ega_deinitialize();
        else if (mode == VGA_13H || mode == VGA_X || mode == VGA_Y) vga_deinitialize();
        return 0;
    }

    // apply the image's palette to the graphics adapter's hardware palette registers
    img_set_palette(image, mode);

    // draw the image to the screen and capture back buffer/page for software scrolling modes
    if (mode == CGA) {
        img_draw(image, mode);
        _draw_sprite(mode);
        _draw_region(mode);
        _draw_pixels(mode);
        cga_set_vsync_state(vsync);
        _store_back_buffer(mode);
        cga_flip_buffers();
    } else if (mode == EGA) {
        ega_set_vsync_state(vsync);
        if (draw_target == GFX_RAM_BACK_BUFFER) {
            int aligned_scroll_x;
            // draw background image
            img_draw(image, mode);
            // draw sprite
            _draw_sprite(mode);
            // read region from back buffer and draw it at different position
            _draw_region(mode);
            // read pixels from back buffer and draw them at different position
            _draw_pixels(mode);
            // set up VFB and center viewport for RAM back buffer mode
            ega_set_vfb_size(vfb_width, vfb_height);
            // Initialize scroll position to match centered viewport.
            // Ise byte-aligned position to avoid initial pel panning issues.
            aligned_scroll_x = (scroll_x & ~7); // align to 8-pixel boundary
            ega_set_screen_coordinates(aligned_scroll_x, scroll_y);
            // store position within the tile (0-319 for X, 0-199 for Y)
            // this represents where in the tile pattern the viewport starts
            _actual_initial_x = aligned_scroll_x % GFX_SCREEN_WIDTH;
            _actual_initial_y = scroll_y % GFX_SCREEN_HEIGHT;
             // Flip to copy to VRAM at the VFB viewport position
             ega_flip_buffers();
             ega_shift_screen();
        } else { // VRAM back page mode
            // move viewport in VFB
            ega_set_vfb_size(vfb_width, vfb_height);
            // initialize scroll position to match centered viewport
            ega_set_screen_coordinates(scroll_x, scroll_y);
            ega_shift_screen();
            // the image is placed at the actual scroll position in VFB but for
            // tiling calculations, the position must be within the tile pattern
            _actual_initial_x = scroll_x % GFX_SCREEN_WIDTH;
            _actual_initial_y = scroll_y % GFX_SCREEN_HEIGHT;
            // Draw image on screen
            _init_screen_for_hw_scrolling(image, mode);
            // draw sprite
            _draw_sprite(mode);
            // read region from back buffer and draw it at different position
            _draw_region(mode);
            // read pixels from back buffer and draw them at different position
            _draw_pixels(mode);
        }
    } else if (mode == VGA_13H) {
        img_draw(image, mode);
        _draw_sprite(mode);
        _draw_region(mode);
        _draw_pixels(mode);
        vga_set_vsync_state(vsync);
        _store_back_buffer(mode);
        vga_flip_buffers();
    } else { // VGA-X/Y
        vga_set_vsync_state(vsync);
        if (draw_target == GFX_RAM_BACK_BUFFER) {
            // draw background image
            img_draw(image, mode);
            // draw sprite
            _draw_sprite(mode);
            // read region from back buffer and draw it at different position
            _draw_region(mode);
            // read pixels from back buffer and draw them at different position
            _draw_pixels(mode);
            // set up VFB and center viewport for RAM back buffer mode
            vga_set_vfb_size(vfb_width, vfb_height);
            // initialize scroll position to match centered viewport
            vga_set_screen_coordinates(scroll_x, scroll_y);
            // store position within the tile (0-319 for X, 0-199 for Y)
            // this represents where in the tile pattern the viewport starts
            _actual_initial_x = scroll_x % GFX_SCREEN_WIDTH;
            _actual_initial_y = scroll_y % GFX_SCREEN_HEIGHT;
            // flip to copy to VRAM at the VFB viewport position
            vga_flip_buffers();
            vga_shift_screen();
		} else { // VRAM back page mode
            // move viewport in VFB
            vga_set_vfb_size(vfb_width, vfb_height);
            // initialize scroll position to match centered viewport
            vga_set_screen_coordinates(scroll_x, scroll_y);
            vga_shift_screen();
            // the image is placed at the actual scroll position in VFB but for
            // tiling calculations, the position must be within the tile pattern
            _actual_initial_x = scroll_x % GFX_SCREEN_WIDTH;
            _actual_initial_y = scroll_y % GFX_SCREEN_HEIGHT;
            // draw image on screen
			_init_screen_for_hw_scrolling(image, mode);
            // draw sprite
            _draw_sprite(mode);
            // read region from back buffer and draw it at different position
            _draw_region(mode);
            // read pixels from back buffer and draw them at different position
            _draw_pixels(mode);
        }
    }
    // free the image for VGA-X/Y modes - strips will read from buffer
    img_free(image);

    // Query the VFB size the hardware actually accepted. EGA clamps the request
    // to its 64KB plane budget (a 512x512 request becomes 512x256), so scroll
    // limits must come from the real dimensions, not the requested ones.
    // Software-scroll modes (CGA, VGA-13H) have no hardware VFB, so the
    // requested virtual size stands.
    actual_vfb_width = vfb_width;
    actual_vfb_height = vfb_height;
    if (mode == EGA) {
        actual_vfb_width = (int)ega_get_vfb_width();
        actual_vfb_height = (int)ega_get_vfb_height();
    } else if (mode == VGA_X || mode == VGA_Y) {
        actual_vfb_width = (int)vga_get_vfb_width();
        actual_vfb_height = (int)vga_get_vfb_height();
    }

    // begin performance measurement
    total_frames = 0; // accumulates frames actually rendered across all phases
    start_time = clock();

    // Execute scrolling test pattern: right, down, left, up, diagonal.

    // scrolling right - reveals left edge, fills with wrapped content
    for (frame = 0; frame < _num_frames; frame++) {
        int step = _scroll_speeds[_scroll_speed_index];
        int max_scroll_x = actual_vfb_width - GFX_SCREEN_WIDTH;
        int new_scroll_x;

        // boundary check for hardware scrolling modes - prevents
        // viewport from extending beyond virtual framebuffer
        if (scroll_x + step > max_scroll_x) {
            step = max_scroll_x - scroll_x;
            if (step <= 0) break;
        }

        // calculate target position (not yet applied)
        new_scroll_x = scroll_x + step;

        if (mode == CGA) {
            scroll_x = new_scroll_x;
            _set_screen_offset(mode, scroll_x, scroll_y);
            cga_flip_buffers();
        } else if (mode == EGA) {
            // both RAM and VRAM modes use the same strip-drawing approach

            // prepare transform for new scroll position WITHOUT moving viewport
            if (!ega_set_screen_coordinates(new_scroll_x, scroll_y)) {
                // coordinates were clamped - hit VFB boundary, stop scrolling
                break;
            }

            // draw strip at position that will be revealed after viewport moves
            _draw_vertical_strip_to_screen(mode, draw_target,
                new_scroll_x, scroll_y,
                GFX_SCREEN_WIDTH - step,
                new_scroll_x + GFX_SCREEN_WIDTH - step,
                step, GFX_SCREEN_HEIGHT);
            // move hardware viewport to reveal the drawn content
            ega_shift_screen();
            scroll_x = new_scroll_x;
        } else if (mode == VGA_13H) {
            scroll_x = new_scroll_x;
            _set_screen_offset(mode, scroll_x, scroll_y);
            vga_flip_buffers();
        } else { // VGA-X/Y
            // both RAM and VRAM modes use the same strip-drawing approach

            // prepare transform for new scroll position WITHOUT moving viewport
            if (!vga_set_screen_coordinates(new_scroll_x, scroll_y)) {
                // coordinates were clamped - hit VFB boundary, stop scrolling
                break;
            }

            // draw strip at position that will be revealed after viewport moves
            _draw_vertical_strip_to_screen(mode, draw_target,
                new_scroll_x, scroll_y,
                GFX_SCREEN_WIDTH - step,
                new_scroll_x + GFX_SCREEN_WIDTH - step,
                step, GFX_SCREEN_HEIGHT);
            // move hardware viewport to reveal the drawn content
            vga_shift_screen();
            scroll_x = new_scroll_x;
        }
    }

    total_frames += frame; // frames actually rendered by the right phase

    // scrolling down - reveals top edge, fills with wrapped content
    for (frame = 0; frame < _num_frames; frame++) {
        int step = _scroll_speeds[_scroll_speed_index];
        int max_scroll_y = actual_vfb_height - GFX_SCREEN_HEIGHT;
        int new_scroll_y;

        // check boundary before incrementing and clamp step to not exceed VFB
        if (scroll_y + step > max_scroll_y) {
            step = max_scroll_y - scroll_y;
            if (step <= 0) break;
        }

        // calculate new scroll position but don't update yet
        new_scroll_y = scroll_y + step;

        if (mode == CGA) {
            scroll_y = new_scroll_y;
            _set_screen_offset(mode, scroll_x, scroll_y);
            cga_flip_buffers();
        } else if (mode == EGA) {
            // both RAM and VRAM modes use the same strip-drawing approach

            // prepare transform for new scroll position WITHOUT moving viewport
            if (!ega_set_screen_coordinates(scroll_x, new_scroll_y)) {
                // coordinates were clamped - hit VFB boundary, stop scrolling
                break;
            }

            // draw strip at position that will be revealed after viewport moves
            _draw_horizontal_strip_to_screen(mode, draw_target,
                scroll_x, new_scroll_y,
                new_scroll_y + GFX_SCREEN_HEIGHT - step,
                step);
            // move hardware viewport to reveal the drawn content
            ega_shift_screen();
            scroll_y = new_scroll_y;
        } else if (mode == VGA_13H) {
            scroll_y = new_scroll_y;
            _set_screen_offset(mode, scroll_x, scroll_y);
            vga_flip_buffers();
        } else { // VGA-X/Y
            // both RAM and VRAM modes use the same strip-drawing approach

            // prepare transform for new scroll position WITHOUT moving viewport
            if (!vga_set_screen_coordinates(scroll_x, new_scroll_y)) {
                // coordinates were clamped - hit VFB boundary, stop scrolling
                break;
            }
            // draw exposed bottom strip at position that will be revealed
            _draw_horizontal_strip_to_screen(mode, draw_target,
                scroll_x, new_scroll_y,
                new_scroll_y + GFX_SCREEN_HEIGHT - step,
                step);
            // move hardware viewport to reveal the drawn content
            vga_shift_screen();
            scroll_y = new_scroll_y;
        }
    }
 
    total_frames += frame; // frames actually rendered by the down phase

    // scrolling left - reveals right edge, fills with wrapped content
    for (frame = 0; frame < _num_frames; frame++) {
        int step = _scroll_speeds[_scroll_speed_index];
        int new_scroll_x;

        // check boundary before decrementing and clamp step to not go negative
        if (scroll_x - step < 0) {
            step = scroll_x;
            if (step <= 0) break;
        }

        // calculate new scroll position but don't update yet
        new_scroll_x = scroll_x - step;

        if (mode == CGA) {
            scroll_x = new_scroll_x;
            _set_screen_offset(mode, scroll_x, scroll_y);
            cga_flip_buffers();
        } else if (mode == EGA) {
            // both RAM and VRAM modes use the same strip-drawing approach

            // prepare transform for new scroll position WITHOUT moving viewport
            if (!ega_set_screen_coordinates(new_scroll_x, scroll_y)) {
                // coordinates were clamped - hit VFB boundary, stop scrolling
                break;
            }

            // draw strip at position that will be revealed after viewport moves
            _draw_vertical_strip_to_screen(mode, draw_target,
                new_scroll_x, scroll_y,
                0,
                new_scroll_x,
                step, GFX_SCREEN_HEIGHT);
            // move hardware viewport to reveal the drawn content
            ega_shift_screen();
            scroll_x = new_scroll_x;
        } else if (mode == VGA_13H) {
            scroll_x = new_scroll_x;
            _set_screen_offset(mode, scroll_x, scroll_y);
            vga_flip_buffers();
        } else { // VGA-X/Y
            // both RAM and VRAM modes use the same strip-drawing approach

            // prepare transform for new scroll position WITHOUT moving viewport
            if (!vga_set_screen_coordinates(new_scroll_x, scroll_y)) {
                // coordinates were clamped - hit VFB boundary, stop scrolling
                break;
            }
            // draw exposed left strip at position that will be revealed
            _draw_vertical_strip_to_screen(mode, draw_target,
                new_scroll_x, scroll_y,
                0,
                new_scroll_x,
                step, GFX_SCREEN_HEIGHT);
            // move hardware viewport to reveal the drawn content
            vga_shift_screen();
            scroll_x = new_scroll_x;
        }
    }

    total_frames += frame; // frames actually rendered by the left phase

    // scrolling up - reveals bottom edge, fills with wrapped content
    for (frame = 0; frame < _num_frames; frame++) {
        int step = _scroll_speeds[_scroll_speed_index];
        int new_scroll_y;

        // check boundary before decrementing and clamp step to not go negative
        if (scroll_y - step < 0) {
            step = scroll_y;
            if (step <= 0) break;
        }

        // calculate new scroll position but don't update yet
        new_scroll_y = scroll_y - step;

        if (mode == CGA) {
            scroll_y = new_scroll_y;
            _set_screen_offset(mode, scroll_x, scroll_y);
            cga_flip_buffers();
        } else if (mode == EGA) {
            // Both RAM and VRAM modes use the same strip-drawing approach.
            // Prepare transform for new scroll position WITHOUT moving viewport.
            if (!ega_set_screen_coordinates(scroll_x, new_scroll_y)) {
                // coordinates were clamped - hit VFB boundary, stop scrolling
                break;
            }

            // draw strip at position that will be revealed after viewport moves
            _draw_horizontal_strip_to_screen(mode, draw_target,
                scroll_x, new_scroll_y,
                new_scroll_y,
                step);
            // move hardware viewport to reveal the drawn content
            ega_shift_screen();
            scroll_y = new_scroll_y;
        } else if (mode == VGA_13H) {
            scroll_y = new_scroll_y;
            _set_screen_offset(mode, scroll_x, scroll_y);
            vga_flip_buffers();
        } else { // VGA-X/Y
            // Both RAM and VRAM modes use the same strip-drawing approach.
            // Prepare transform for new scroll position WITHOUT moving viewport.
            if (!vga_set_screen_coordinates(scroll_x, new_scroll_y)) {
                // coordinates were clamped - hit VFB boundary, stop scrolling
                break;
            }
            // draw exposed top strip at position that will be revealed
            _draw_horizontal_strip_to_screen(mode, draw_target,
                scroll_x, new_scroll_y,
                new_scroll_y,
                step);
            // move screen to reveal the drawn content
            vga_shift_screen();
            scroll_y = new_scroll_y;
        }
    }

    total_frames += frame; // frames actually rendered by the up phase

    // Diagonal scrolling (right-down) - tests simultaneous axis movement.
    // Reveals both right and bottom edges, requiring two strip draws.
    for (frame = 0; frame < _num_frames; frame++) {
        int step_x = _scroll_speeds[_scroll_speed_index];
        int step_y = _scroll_speeds[_scroll_speed_index];
        int max_scroll_x = actual_vfb_width - GFX_SCREEN_WIDTH;
        int max_scroll_y = actual_vfb_height - GFX_SCREEN_HEIGHT;
        int new_scroll_x, new_scroll_y;

        // check boundaries before incrementing and clamp steps to not exceed VFB
        if (scroll_x + step_x > max_scroll_x) {
            step_x = max_scroll_x - scroll_x;
        }
        if (scroll_y + step_y > max_scroll_y) {
            step_y = max_scroll_y - scroll_y;
        }

        // break if we can't move in both directions (maintain diagonal movement)
        if (step_x <= 0 || step_y <= 0) break;

        // calculate new scroll positions but don't update yet
        new_scroll_x = scroll_x + step_x;
        new_scroll_y = scroll_y + step_y;

        if (mode == CGA) {
            scroll_x = new_scroll_x;
            scroll_y = new_scroll_y;
            _set_screen_offset(mode, scroll_x, scroll_y);
            cga_flip_buffers();
        } else if (mode == EGA) {
            // Both RAM and VRAM modes use the same strip-drawing approach.
            // Prepare transform for new scroll position WITHOUT moving viewport.
            if (!ega_set_screen_coordinates(new_scroll_x, new_scroll_y)) {
                // coordinates were clamped - hit VFB boundary, stop scrolling
                break;
            }

            // to draw two strips for diagonal movement start with the horizontal strip
            // at the bottom then draw the vertical strip on the right (including corner)
            _draw_horizontal_strip_to_screen(mode, draw_target,
                new_scroll_x, new_scroll_y,
                new_scroll_y + GFX_SCREEN_HEIGHT - step_y,
                step_y);
            _draw_vertical_strip_to_screen(mode, draw_target,
                new_scroll_x, new_scroll_y,
                GFX_SCREEN_WIDTH - step_x,
                new_scroll_x + GFX_SCREEN_WIDTH - step_x,
                step_x, GFX_SCREEN_HEIGHT);

            // move hardware viewport to reveal the drawn content
            ega_shift_screen();
            scroll_x = new_scroll_x;
            scroll_y = new_scroll_y;
        } else if (mode == VGA_13H) {
            scroll_x = new_scroll_x;
            scroll_y = new_scroll_y;
            _set_screen_offset(mode, scroll_x, scroll_y);
            vga_flip_buffers();
        } else { // VGA-X/Y
            // Both RAM and VRAM modes use the same strip-drawing approach.
            // Prepare transform for new scroll position WITHOUT moving viewport.
            if (!vga_set_screen_coordinates(new_scroll_x, new_scroll_y)) {
                // coordinates were clamped - hit VFB boundary, stop scrolling
                break;
            }
            // for diagonal scrolling, draw both right and bottom strips
            _draw_vertical_strip_to_screen(mode, draw_target,
                new_scroll_x, new_scroll_y,
                GFX_SCREEN_WIDTH - step_x,
                new_scroll_x + GFX_SCREEN_WIDTH - step_x,
                step_x, GFX_SCREEN_HEIGHT);
            _draw_horizontal_strip_to_screen(mode, draw_target,
                new_scroll_x, new_scroll_y,
                new_scroll_y + GFX_SCREEN_HEIGHT - step_y,
                step_y);
            // move hardware viewport to reveal the drawn content
            vga_shift_screen();
            scroll_x = new_scroll_x;
            scroll_y = new_scroll_y;
        }
    }

    total_frames += frame; // frames actually rendered by the diagonal phase

    elapsed_time = ((unsigned long)(clock() - start_time) * 1000UL) / CLOCKS_PER_SEC;

    // Compute frames per second from the frames actually rendered. Phases stop
    // early when the viewport reaches the VFB boundary (e.g. EGA's clamped
    // 512x256), so a fixed _num_frames * 5 would overcount and inflate the FPS.
    fps_x10 = (elapsed_time > 0) ? ((unsigned long)total_frames * 10UL * 1000UL / elapsed_time) : 0UL;

    // deinitialize graphics mode
    if (mode == CGA) {
        cga_deinitialize();
    } else if (mode == EGA) {
        ega_deinitialize();
    } else if (mode == VGA_13H || mode == VGA_X || mode == VGA_Y) {
        vga_deinitialize();
    }

    // release all allocated memory for captured screen buffers

    if (_cga_back_buffer) {
        free(_cga_back_buffer);
        _cga_back_buffer = NULL;
    }

    for (i = 0; i < 4; i++) {
        if (_ega_planar_back_buffer[i]) {
            free(_ega_planar_back_buffer[i]);
            _ega_planar_back_buffer[i] = NULL;
        }
    }
    if (_vga_back_buffer) {
        farfree(_vga_back_buffer);
        _vga_back_buffer = NULL;
    }
    for (i = 0; i < 4; i++) {
        if (_vga_planar_back_buffer[i]) {
            free(_vga_planar_back_buffer[i]);
            _vga_planar_back_buffer[i] = NULL;
        }
    }

    return fps_x10;
}

// Parse arguments and run scrolling tests.
//
// Command line usage: SCR_TEST [mode] [NO-VSYNC]
//   mode: CGA, EGA, VGA (13h), VGA-X, or VGA-Y
//   NO-VSYNC: optional flag to disable vertical sync
//
// The program tests scrolling performance in the specified graphics mode,
// measuring frames per second (FPS) to compare different techniques.
int main(int argc, char **argv) {
    gfx_mode_t mode;
    int vsync = 1;  // vsync ON by default (prevents screen tearing)
    int i;
    unsigned long fps_x10, fps2_x10;

    // Lookup table for command-line mode selection.
    // Maps user-friendly names to internal mode constants.
    static const struct {
        const char *name;      // primary mode name
        const char *alt_name;  // lowercase alternative
        gfx_mode_t mode;       // internal mode constant
    } mode_table[] = {
        { "CGA", "cga", CGA },           // 320x200, 4 colors
        { "EGA", "ega", EGA },           // 320x200, 16 colors
        { "VGA", "vga", VGA_13H },       // 320x200, 256 colors
        { "VGA-X", "vga-x", VGA_X },     // 320x240, 256 colors, planar
        { "VGA-Y", "vga-y", VGA_Y },     // 320x200, 256 colors, planar
        { NULL, NULL, 0 }                // terminator
    };

    // validate command line arguments
    if (argc < 2) goto exit;

    // parse graphics mode from first argument
    mode = (gfx_mode_t)-1;  // invalid marker
    for (i = 0; mode_table[i].name != NULL; i++) {
        if (strcmp(argv[1], mode_table[i].name) == 0 || 
            strcmp(argv[1], mode_table[i].alt_name) == 0) {
            mode = mode_table[i].mode;
            break;
        }
    }

    // exit if mode not recognized
    if (mode == (gfx_mode_t)-1) goto exit;

    // Check for optional NO-VSYNC flag.
    // Disabling vsync may increase FPS but causes screen tearing.
    for (i = 2; i < argc; i++) {
        if (strcmp(argv[i], "NO-VSYNC") == 0 || strcmp(argv[i], "no-vsync") == 0) {
            vsync = 0;  // disable vertical sync
            break;
        }
    }

    // Hardware scrolling modes (EGA, VGA-X/Y) support two buffer strategies:
    // - GFX_RAM_BACK_BUFFER: draw in system RAM, copy to VRAM
    // - GFX_VRAM_BACK_PAGE: draw directly in video RAM
    // Software scrolling modes (CGA, VGA-13h) only support RAM buffers.
    if (mode == EGA || mode == VGA_X || mode == VGA_Y) {
        // test both buffer strategies for comparison
        fps_x10 = test_scrolling(mode, vsync, GFX_RAM_BACK_BUFFER);
        fps2_x10 = test_scrolling(mode, vsync, GFX_VRAM_BACK_PAGE);
        printf("RAM back buffer: %lu.%lu FPS, VRAM back page: %lu.%lu FPS\n",
               fps_x10 / 10UL, fps_x10 % 10UL, fps2_x10 / 10UL, fps2_x10 % 10UL);
    } else {
        // only RAM buffer available
        fps_x10 = test_scrolling(mode, vsync, GFX_RAM_BACK_BUFFER);
        printf("RAM back buffer: %lu.%lu FPS\n", fps_x10 / 10UL, fps_x10 % 10UL);
    }

    return 0;

exit:
    printf("Usage: %s [CGA|EGA|VGA|VGA-X|VGA-Y] [NO-VSYNC]\n\n", argv[0]);
    printf("For performance benchmarking use the NO-VSYNC command-line argument to avoid\n"
       "vertical sync which caps the frame rate to the monitor's refresh rate.\n");
    return 1;
}
