// GIF file format library for 16-bit DOS mode.
// Provides comprehensive GIF image loading and parsing functionality.
// Supports GIF87a and GIF89a formats with LZW decompression.
// Optimized for conventional memory constraints and graphics hardware compatibility.
// Streaming GIF decoder (interlaced and non-interlaced) reads sub-blocks directly
// from file, decodes LZW in place, and writes only the requested crop window to save memory.
// Handles interlacing by mapping a linear row index through the four interlace passes.
// Huge pointers are used for compatibility with higher-resolution graphics modes.
//
// Contracts:
// - Returned images are stored in RAM, in img_t containers, with 1 byte per pixel palette indices.
// - start_x/start_y crop inside source-image coordinates, not screen coordinates.
// - width/height of 0 request a load region clamped by the current screen dimensions.
// - Caller owns the returned img_t and must release it with img_free().

#ifndef GIF_H
#define GIF_H

#include "img_cmn.h"

// load complete GIF image into generic image container
// parameters:
//   filename: path to GIF file to load
//   start_x: starting x coordinate for cropping (relative to image, not screen)
//   start_y: starting y coordinate for cropping (relative to image, not screen)
//   width: width of region to load (0 = clamp to current screen width)
//   height: height of region to load (0 = clamp to current screen height)
// returns: pointer to loaded image container, or NULL on failure
// note: clips oversized images to screen dimensions to prevent memory exhaustion
// note: only loads first image from multi-image GIF files
// note: cropping happens during decode to avoid allocating full image buffer
img_t *gif_load_from_file(const char *filename,
                          int start_x, int start_y,
                          int width, int height);

// read GIF dimensions and palette without decoding pixel data
// parameters:
//   filename: path to GIF file to probe
//   info: container to receive file information (bits is always 8)
// returns: 1 on success, 0 on failure
// note: reports the first image of multi-image GIF files, its local
//       color table takes precedence over the global one
int gif_probe_file(const char *filename, img_info_t *info);

// stream a crop window row-by-row to a callback without allocating an img_t
// rows are delivered in file storage order (interlaced GIFs follow the four
// interlace passes), tagged with their crop-window y
// parameters:
//   filename: path to GIF file to stream
//   start_x: starting x coordinate for cropping (relative to image, not screen)
//   start_y: starting y coordinate for cropping (relative to image, not screen)
//   width: width of region to stream (<= 0 uses the full image width)
//   height: height of region to stream (<= 0 uses the full image height)
//   sink: row delivery callback invoked once per crop-window row
//   user_data: caller context passed to the sink unchanged
// returns: 1 on success, 0 on failure (or when the sink aborts)
int gif_stream_from_file(const char *filename,
                         int start_x, int start_y,
                         int width, int height,
                         img_row_sink_t sink, void *user_data);

#endif