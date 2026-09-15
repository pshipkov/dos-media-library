// Common image library for 16-bit DOS mode.
// Provides image allocation, editing, and BMP/GIF loading.
// Abstraction layer over lower-level libraries for loading images from multiple file formats.
// Image data always resides in RAM.//
// Contracts:
// - img_t pixels are row-major palette indices: 1 byte per pixel, width bytes per row.
//   The separate palette contains 8-bit RGB triplets (3 bytes per color).
// - start_x/start_y for file loading are source-image crop coordinates, not screen coordinates.
//   Negative origins become zero. Origins outside the source fail. Crop sizes are
//   reduced at the source's right and bottom edges, not at screen edges.
// - GIF operations use the first image only (no animations or screen composition).
// - original_width/original_height retain source dimensions before cropping.
// - Caller owns every returned img_t and must free it with img_free().

#ifndef IMG_CMN_H
#define IMG_CMN_H

#include "gfx.h"   // img_t definition, GFX_SCREEN_WIDTH/HEIGHT, gfx_mode_t

// create an empty image container - zero-filled pixels and a copied or zero-filled palette
// parameters:
//   width: image width in pixels (0..GFX_MAX_DIMENSION)
//   height: image height in pixels (0..GFX_MAX_DIMENSION)
//   palette: borrowed RGB data, or NULL to zero-fill the palette
//   num_palette_colors: number of palette entries (0..256), 3 bytes each
// note: width * height must not exceed GFX_MAX_PIXEL_COUNT. A zero dimension
//       creates an empty image with pixels == NULL.
// returns: allocated image structure or NULL on failure
img_t *img_create(unsigned int width, unsigned int height, const unsigned char * palette, unsigned int num_palette_colors);

// free image container and all associated memory
// parameters:
//   image: image to free (safe to pass NULL)
void img_free(img_t *image);

// duplicate existing image (performs deep copy of all data)
// parameters:
//   source: source image to copy from
//   destination: destination image container (existing data is replaced only
//                after the deep copy succeeds)
// returns: 1 on success, 0 on failure with destination unchanged
int img_copy(const img_t *source, img_t *destination);

// resize the image canvas, reusing the pixel allocation where possible
// parameters:
//   image: image to resize
//   new_width: new canvas width in pixels
//   new_height: new canvas height in pixels
//   anchor_x: x position of original image in new canvas (can be negative for cropping)
//   anchor_y: y position of original image in new canvas (can be negative for cropping)
//   fill_color: color index to fill extended areas
// note: Anchors may place the original entirely outside the new canvas. The
//       result then contains only fill_color. Same-width moves handle overlap
//       in either direction. The img_create() dimension and pixel-count limits
//       also apply here. A successful resize may invalidate saved pixel pointers.
// returns: 1 on success, 0 on failure (image unchanged on failure)
int img_resize(img_t *image, unsigned int new_width, unsigned int new_height,
    int anchor_x, int anchor_y, unsigned char fill_color);

// clear image with specified color index
// parameters:
//   image: image to clear
//   color_index: palette color index to clear with
void img_clear(img_t *image, unsigned char color_index);

// load image from file (automatically detects format based on extension)
// parameters:
//   filename: path to image file to load (.BMP and .GIF supported)
//   start_x: starting x coordinate for cropping (relative to image, not screen)
//   start_y: starting y coordinate for cropping (relative to image, not screen)
//   width: width of region to load (<= 0 uses current screen width)
//   height: height of region to load (<= 0 uses current screen height)
// returns: pointer to loaded image container, or NULL on failure
// note: maximum total pixel count is 76800 (320x240), larger requests are rejected
// note: image resolution automatically clipped to screen resolution due to:
//       - 16-bit DOS mode memory limitations (640KB conventional memory)
//       - no streaming/partial loading from file, intentional - for simplicity
img_t *img_load_from_file(const char *filename,
                          int start_x, int start_y,
                          int width, int height);

// image file information returned by img_probe_file()
// describes the source file without loading any pixel data
typedef struct {
    unsigned int width;             // full source image width in pixels
    unsigned int height;            // full source image height in pixels
    unsigned int bits;              // BMP bit depth (4 or 8), GIF is always 8
    unsigned int palette_colors;    // number of palette entries present
    unsigned char palette[768];     // RGB palette, unused entries zeroed
} img_info_t;

// row delivery callback for img_stream_from_file()
// parameters:
//   user_data: borrowed caller context passed through unchanged
//   y: row index within the requested crop window
//   row: borrowed palette-index bytes, valid only during this callback
//   width: number of pixels in the row
// returns: 1 to continue streaming, 0 to abort the load
// note: Rows are delivered in source-file storage order, which may not be
//       ascending y (bottom-up BMPs descend, interlaced GIFs follow passes).
//       Every crop-window row is delivered exactly once on success. Copy row
//       data before returning if it must be retained. Earlier callbacks are not
//       undone if a later read fails or the sink aborts.
typedef int (*img_row_sink_t)(void *user_data, unsigned int y,
                              const unsigned char *row, unsigned int width);

// read image dimensions, bit depth and palette without loading pixel data
// parameters:
//   filename: path to image file to probe (.BMP and .GIF supported)
//   info: caller-owned container to receive file information
// note: No graphics mode needs to be initialized.
// returns: 1 on success, 0 on failure
int img_probe_file(const char *filename, img_info_t *info);

// Stream a crop window row-by-row to a callback without allocating an img_t
// The sink decides where to store or process each row, for example in XMS.
// parameters:
//   filename: path to image file to stream (.BMP and .GIF supported)
//   start_x: starting x coordinate for cropping (relative to image, not screen)
//   start_y: starting y coordinate for cropping (relative to image, not screen)
//   width: width of region to stream (<= 0 uses the full image width)
//   height: height of region to stream (<= 0 uses the full image height)
//   sink: row delivery callback invoked once per crop-window row
//   user_data: borrowed caller context passed to the sink unchanged
// returns: 1 on success, 0 on failure (or when the sink aborts)
// note: No graphics initialization or img_t dimension/pixel-count cap applies.
//       Rows are buffered, not the full image. 4-bit BMP also needs a packed-row
//       buffer and GIF uses static LZW tables. Allocation can still fail.
//       Crop arguments use signed 16-bit int. BMP source dimensions must fit
//       1..32767;. GIF full-source defaults also require dimensions <=32767.
//       For GIF, start_x + width and start_y + height must also fit that signed
//       range after defaults. Use explicit crop sizes when necessary.
//       Do not start another GIF load from a sink as its decode tables are shared.
int img_stream_from_file(const char *filename,
                         int start_x, int start_y,
                         int width, int height,
                         img_row_sink_t sink, void *user_data);

// pixel values represent color indices from color palette such as:
// - active color palette in the current graphics mode
// - color palette of an image (img_t)
//
// get pixel value at specified coordinates
// parameters:
//   image: source image
//   x: horizontal coordinate
//   y: vertical coordinate
// returns: color index, or 0 if coordinates are out of bounds
unsigned char img_get_pixel(const img_t *image, int x, int y);

// set pixel value at specified coordinates
// parameters:
//   image: target image
//   x: horizontal coordinate
//   y: vertical coordinate
//   color_index: palette color index to set
void img_set_pixel(img_t *image, int x, int y, unsigned char color_index);

// flip image in-place along specified axes
// uses in-place swapping with zero additional memory allocation
// parameters:
//   image: image to flip
//   flip_x: if non-zero, flip horizontally (mirror left-right)
//   flip_y: if non-zero, flip vertically (mirror top-bottom)
void img_flip(img_t *image, int flip_x, int flip_y);

#endif
