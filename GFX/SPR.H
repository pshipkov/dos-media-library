// sprite graphics library for 16-bit DOS mode
//
// Provides data management and rendering for sprites in the supported DOS
// graphics modes: CGA (320x200x4), EGA (320x200x16), VGA-13H (320x200x256),
// VGA-X (320x240x256), VGA-Y (320x200x256).
//
// Sprite types:
// - opaque sprites: uncompressed pixel data for fast copying
// - transparent sprites: compressed span format, skips transparent pixels
//
// Features:
// - automatic span compression for transparent sprites
// - opaque sprites remain uncompressed for fastest blitting
// - software clipping with customizable clip rectangles
// - background save/restore for non-destructive sprite rendering
// - image (img_t) to sprite (spr_t) conversion with automatic
//   palette matching
//
// Memory management:
// - Sprites and their data live in RAM, uncompressed pixels use huge pointers
//   and may exceed 65535 bytes, up to GFX_MAX_PIXEL_COUNT pixels.
// - Dimensions must be 1 to GFX_MAX_DIMENSION. Width must be a multiple of
//   SPR_WIDTH_ALIGN (8) except in VGA-13H, which accepts any positive width
// - Uncompressed storage is GFX_REGION_SPRITE, even for screen-sized sprites:
//     - CGA: 4 pixels per byte, high bits first, width/4 bytes per row;
//       even rows first, then odd rows at ceil(height/2) * (width/4), no bank gaps
//     - EGA: packed row-major nibbles, width/2 bytes per row, high nibble left;
//       this is not the four-bitplane hardware layout
//     - VGA-13H: row-major, width bytes per row
//     - VGA-X/Y: column-major, height bytes per column, one byte per pixel;
//       this is not the four-plane hardware layout
// - Compressed spans store one byte per retained palette index in every mode,
//   lines represent columns in VGA-X/Y and rows in the other modes.
//
// Coordinate system:
// - sprites are positioned by their center point (x,y)
// - SPR_FLAG_CLIP enables clipping against the current clip rectangle
// - SPR_NONE skips clipping for a faster draw path and requires the sprite
//   to be fully visible on screen
// - global clip rectangle can be customized via spr_set_clip_rectangle()
// - current VGA-X/Y opaque region copies require the full sprite height,
//   vertical clipping of opaque draws and background copies is not supported
//
// Contracts:
// - Call spr_initialize(mode) after the target graphics mode is initialized.
// - Sprites use the mode selected by spr_initialize(). Do not reuse them in a
//   different mode as the sprites do not store information about mode or palette.
// - Image conversion uses the active palette for opaque and transparent sprites.
//   Set the target palette before conversion, later changes do not remap sprites.
// - Caller owns each spr_t and must release it with spr_free().
//
// Notes:
// - Sprite sheet support for animated sprites is intentionally omitted,
//   as it is too use-case specific and goes against the library’s generality.
// - Pre-shifted bitmap copies for planar modes (EGA, VGA-X/Y) are avoided
//   to prevent excessive memory use. Instead, runtime bit shifting is used -
//   slightly slower but more flexible. Code can easily be adapted to apply
//   bit shifting at creation time - trading memory for faster rendering.
//
// Usage:
//    spr_t *sprite;
//    spr_initialize(VGA_X);
//    sprite = spr_create_from_image(image, 0);
//    spr_draw(sprite, 160, 120, SPR_FLAG_CLIP);
//    spr_free(sprite);
//    spr_deinitialize();

#ifndef SPR_H
#define SPR_H

#include "gfx.h"    // gfx_mode_t span_*_t 

// sprite container
typedef struct {
    unsigned int width;              // width in pixels
    unsigned int height;             // height in pixels
    unsigned char huge *pixels;      // owned uncompressed pixel array, NULL after compression
    unsigned long data_size;         // uncompressed pixel data count, unchanged by compression
    struct gfx_span_collection_t *spans; // owned compressed data, NULL if uncompressed
} spr_t;

#define SPR_NONE 0x00       // draw without clipping; sprite must be fully visible
#define SPR_FLAG_CLIP 0x01  // clip against the current clip rectangle
#define SPR_OPAQUE 256      // indicates opaque (uncompressed) sprite
#define SPR_WIDTH_ALIGN 8   // sprite width alignment (must be power of 2)

// initialize sprite system for specified graphics mode
// sets up function pointers and clipping accordingly
// parameters:
//   mode: graphics mode (VGA_13H, VGA_X, VGA_Y, CGA, or EGA)
// returns: 1 on success, 0 on failure
int spr_initialize(gfx_mode_t mode);

// deinitialize sprite system, sprites must be freed before deinitialization
void spr_deinitialize(void);


// create an opaque sprite with zero-filled, mode-specific pixel storage
// applies the dimension, pixel-count and width-alignment limits listed above
// parameters:
//   width: sprite width in pixels
//   height: sprite height in pixels
// returns: allocated sprite structure or NULL on failure
spr_t *spr_create(unsigned int width, unsigned int height);

// Create sprite from image data.
// Copy image pixels into sprite storage, mapping to the active mode's palette,
// mapping to the active mode's palette, applies the same size and alignment
// limits as spr_create().
// parameters:
//   image: borrowed source image data, may be freed after this function returns
//   mask_color_index: index in the converted sprite data to treat as transparent,
//                     or SPR_OPAQUE for no transparency (not a source-image index)
// returns: allocated sprite structure or NULL on failure
spr_t *spr_create_from_image(const img_t *image, unsigned int mask_color_index);

// Compress sprite data into span format for faster transparent drawing.
// Successful compression frees pixels and sets it to NULL. Saved pixel pointers
// become invalid. Compression failure leaves the original sprite intact.
// parameters:
//   sprite: sprite to compress
//   mask_color_index: color to treat as transparent (0-255)
// returns: 1 on success, 0 on failure
int spr_compress(spr_t *sprite, unsigned char mask_color_index);

// free sprite container and all associated memory
// parameters:
//   sprite: sprite to free (safe to pass NULL)
void spr_free(spr_t *sprite);


// draw sprite in back buffer with specified rendering flags
// parameters:
//   sprite: sprite to draw
//   x: horizontal center position in screen pixels
//   y: vertical center position in screen pixels
//   flags: rendering flags (SPR_NONE or SPR_FLAG_CLIP)
void spr_draw(const spr_t *sprite, int x, int y, unsigned char flags);

// Overwrite an uncompressed sprite's pixels with the background under its center.
// Uses the current clip rectangle. Pixels outside the copied area stay unchanged.
// parameters:
//   sprite: opaque sprite created without span compression
//   x: horizontal center position in screen pixels
//   y: vertical center position in screen pixels
void spr_store_background(spr_t *sprite, int x, int y);

// restore an uncompressed sprite's pixels, clipped to the current clip rectangle
// parameters:
//   sprite: opaque sprite containing background to restore
//   x: horizontal center position in screen pixels
//   y: vertical center position in screen pixels
void spr_restore_background(const spr_t *sprite, int x, int y);


// set inclusive screen-pixel bounds used by clipped draws and background copies
// caller must keep the rectangle within the screen
// parameters:
//   min_x: left edge of clipping rectangle
//   min_y: top edge of clipping rectangle
//   max_x: right edge of clipping rectangle
//   max_y: bottom edge of clipping rectangle
void spr_set_clip_rectangle(int min_x, int min_y, int max_x, int max_y);

// reset the clip rectangle to the full screen, off-screen pixels are still clipped
void spr_clear_clip_rectangle(void);

// intersect target rectangle with clip rectangle and modify target in place
// parameters:
//   clip_rect: clipping rectangle to intersect with
//   result_src: source rectangle (modified in place)
//   result_dst: destination rectangle (modified in place)
void spr_intersect_rectangles(const gfx_rectangle_t *clip_rect, gfx_rectangle_t *result_src, gfx_rectangle_t *result_dst);

#endif
