// BMP file format library for 16-bit DOS mode.
// Provides comprehensive BMP image loading and parsing functionality.
// Supports 4-bit and 8-bit paletted BMP formats with automatic clipping.
// Optimized for conventional memory constraints and graphics hardware compatibility.
// Huge pointers are used for compatibility with higher-resolution graphics modes.
//
// Contracts:
// - Returned images are stored in RAM, in img_t containers, with 1 byte per pixel palette indices.
// - start_x/start_y crop inside source-image coordinates, not screen coordinates.
// - width/height of 0 request a load region clamped by the current screen dimensions.
// - Caller owns the returned img_t and must release it with img_free().

#ifndef BMP_H
#define BMP_H

#include "img_cmn.h"

// load complete BMP image into generic image container
// parameters:
//   filename: path to BMP file to load
//   start_x: starting x coordinate for cropping (relative to image, not screen)
//   start_y: starting y coordinate for cropping (relative to image, not screen)
//   width: width of region to load (0 = clamp to current screen width)
//   height: height of region to load (0 = clamp to current screen height)
// returns: pointer to loaded image container, or NULL on failure
// note: clips oversized images to screen dimensions to prevent memory exhaustion
img_t *bmp_load_from_file(const char *filename,
                        int start_x, int start_y,
                        int width, int height);

// read BMP dimensions, bit depth and palette without loading pixel data
// parameters:
//   filename: path to BMP file to probe
//   info: container to receive file information
// returns: 1 on success, 0 on failure
int bmp_probe_file(const char *filename, img_info_t *info);

// stream a crop window row-by-row to a callback without allocating an img_t
// rows are delivered in file storage order (bottom-up BMPs descend in y) so
// full-width crops read sequentially without per-row seeks
// parameters:
//   filename: path to BMP file to stream
//   start_x: starting x coordinate for cropping (relative to image, not screen)
//   start_y: starting y coordinate for cropping (relative to image, not screen)
//   width: width of region to stream (<= 0 uses the full image width)
//   height: height of region to stream (<= 0 uses the full image height)
//   sink: row delivery callback invoked once per crop-window row
//   user_data: caller context passed to the sink unchanged
// returns: 1 on success, 0 on failure (or when the sink aborts)
int bmp_stream_from_file(const char *filename,
                         int start_x, int start_y,
                         int width, int height,
                         img_row_sink_t sink, void *user_data);

#endif