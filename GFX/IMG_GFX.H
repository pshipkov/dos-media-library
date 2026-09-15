// Graphics helpers for the common image library for 16-bit DOS mode.
// Provides palette management, drawing, quantization, and color matching utilities.
//
// Contracts:
// - Helpers that bridge img_t data to live graphics hardware. The target graphics
//   mode must already be initialized.
// - img_draw() is a convenience path for simple blits. Performance-critical draws
//   should go through the sprite system.
// - img_set_palette() may modify the source image in place in EGA workflows when
//   quantization is needed to fit the active hardware limits.
// - Palette programming changes global adapter state that later image/sprite
//   conversions observe.

#ifndef IMG_GFX_H
#define IMG_GFX_H

#include "gfx.h"

// Set hardware palette from the image's palette.
// For CGA mode, the notion of palette is meaningless so the function is a no-op.
// For EGA mode, the function may quantize the image down to 16 colors in place when needed,
// then programs the EGA hardware palette from the resulting image palette.
// For VGA mode, the function programs the image's palette directly into VGA hardware.
// parameters:
//   image: source image with palette
//   mode: graphics mode (VGA_13H, VGA_X, VGA_Y, CGA, or EGA)
// returns: 1 on success, 0 on failure
int img_set_palette(img_t *image, gfx_mode_t mode);

// Convenience function for drawing an image object on screen.
// It is designed for simple image display operations, such as
// loading and showing static images, backgrounds, or test patterns.
// For game objects, animated sprites, or any performance-critical drawing,
// always use the sprite system (spr_create_from_image + spr_draw) instead.
// parameters:
//   image: image to draw
//   mode: graphics mode (VGA_13H, VGA_X, VGA_Y, CGA, or EGA)
void img_draw(img_t *image, gfx_mode_t mode);

// color quantization - reduces image colors using frequency-weighted k-means clustering
// modifies image->pixels, image->palette, and image->palette_size in place
// WARNING: computationally intensive, to be used sparingly
// parameters:
//   image: image to quantize (modified in place)
//   num_quantized_colors: target number of colors (e.g., 16 for EGA)
// returns: 1 on success, 0 on failure
int img_quantize(img_t *image, unsigned char num_quantized_colors);

// color dithering - reduce image colors using Floyd-Steinberg serpentine diffusion
// parameters:
//   image: image to dither (modified in place)
//   target_palette: target palette in RGB triplets [R,G,B,...]
//   target_palette_size: size of target palette in bytes (must be multiple of 3)
void img_dither(img_t *image, const unsigned char *target_palette, unsigned int target_palette_size);

#endif
