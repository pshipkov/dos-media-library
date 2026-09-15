#include <dos.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <alloc.h>
#include <mem.h>    // for _fmemset

#include "cmn.h"
#include "spr.h"
#include "clr.h"
#include "cga.h"
#include "ega.h"
#include "vga.h"

// global variables
static gfx_mode_t _mode;
static gfx_rectangle_t _global_clip_rect;
static gfx_rectangle_t _src_rect;
static gfx_rectangle_t _dst_rect;

// function pointers for graphics_mode-specific region operations
static void (*_get_region)(gfx_region_t *region, const gfx_rectangle_t *src_rect, const gfx_rectangle_t *dst_rect) = NULL;
static void (*_set_region)(const gfx_region_t *region, const gfx_rectangle_t *src_rect, const gfx_rectangle_t *dst_rect) = NULL;

// free span collection and all associated memory
static void _free_span_collection(gfx_span_collection_t *spans) {
    unsigned int i;

    if (!spans) return;

    if (spans->lines) {
        for (i = 0; i < spans->line_count; i++) {
            if (spans->lines[i].headers) {
                free(spans->lines[i].headers);
            }
            if (spans->lines[i].pixel_data) {
                free(spans->lines[i].pixel_data);
            }
        }
        free(spans->lines);
    }

    free(spans);
}

// conform the color indices of the image that will be used for sprite
// creation to the current hardware palette of the active graphics mode
// returns: 1 on success, 0 on failure (palette exceeds mode capacity)
static int _color_translation_table(unsigned char *color_indices, const img_t *image, unsigned int num_colors) {
    const unsigned char *ega_palette_colors, *vga_palette_colors;
    unsigned int i;

    // pre-compute color translation table for all colors in the image palette
    // to the color palette of the specified graphics mode
    switch (_mode) {
        case CGA:
            if (num_colors == 4) {
                for (i = 0; i < num_colors; i++) {
                    color_indices[i] = i;
                }
            } else {
                for (i = 0; i < num_colors; i++) {
                    color_indices[i] = clr_match_rgb_to_cga(image->palette[i * 3],
                                                            image->palette[i * 3 + 1],
                                                            image->palette[i * 3 + 2]);
                }
            }
            break;

        case EGA:
            // IMPORTANT: see related notes in IMG.C img_set_palette()

            if (num_colors > 16) {
                LAST_ERROR = "EGA mode does not support more than 16 colors. Source image must be quantized to 16 colors.";
                return 0;
            }

            // get the active EGA color palette indices and colors
            ega_palette_colors = ega_get_palette_colors();

            for (i = 0; i < num_colors; i++) {
                // Find nearest color in the active EGA palette and return its index (0-15).
                // This differs from IMG.C img_set_palette() which matches against the standard
                // 16/64-color palette to program the hardware palette. Here, sprites must
                // conform to the already-active palette rather than changing it.
                // Using the active palette colors ensures correct mapping as palette
                // indices may be ordered differently from the standard layout depending
                // on how it was programmed.
                color_indices[i] = clr_find_nearest_index(
                                                image->palette[i * 3],
                                                image->palette[i * 3 + 1],
                                                image->palette[i * 3 + 2],
                                                ega_palette_colors, 16);
            }
            break;

        case VGA_13H:
        case VGA_X:
        case VGA_Y:
            // get the active VGA color palette (256 8-bit RGB colors)
            vga_palette_colors = vga_get_palette();

            for (i = 0; i < num_colors; i++) {
                color_indices[i] = clr_find_nearest_index(
                                                image->palette[i * 3],
                                                image->palette[i * 3 + 1],
                                                image->palette[i * 3 + 2],
                                                vga_palette_colors, 256);
            }
            break;

        default:
            LAST_ERROR = "Unsupported graphics mode";
            return 0;
    }

    return 1;
}

// Set pixel value within a sprite at the specified coordinates.
// Handles the bit-packing required for different graphics modes.
// This function is only called by spr_create_from_image(), but is
// separated in case it is needed by other callers in the future.
static void _set_pixel(spr_t *sprite, unsigned int x, unsigned int y, unsigned char color_index) {
    // compressed sprites use span format and cannot be modified pixel-by-pixel
    if (sprite->spans) {
        return;
    }

    // sprite existence and bounds check
    if (x >= sprite->width || y >= sprite->height) {
        return;
    }

    // set pixel in sprite data
    // handle memory layout of the different graphics modes
    switch (_mode) {
        case CGA:
            // interleaved, row-major layout
            // - even scanlines (0,2,4...) in first half of buffer
            // - odd scanlines (1,3,5...) in second half of buffer
            // - 2 bits per pixel, 4 pixels per byte
            {
                unsigned char shift;
                unsigned long offset;
                unsigned long odd_start;
                unsigned int line_in_bank = y >> 1;
                unsigned int byte_in_line = x >> 2;

                // compact interleaved layout (no CGA padding gaps):
                // even lines first (ceil(height/2)), odd lines second (floor(height/2))
                odd_start = (unsigned long)(sprite->width >> 2) *
                            (unsigned long)((sprite->height + 1) >> 1);

                offset = (line_in_bank * (sprite->width >> 2)) + byte_in_line;
                if (y & 1) offset += odd_start; // odd lines in second half
                shift = 6 - ((x & 3) * 2);
                sprite->pixels[offset] = (sprite->pixels[offset] & ~(3 << shift)) | 
                                    ((color_index & 3) << shift);
            }
            break;

        case EGA:
            // linear, row-major layout
            // - 4 bits per pixel, 2 pixels per byte
            // - direct mapping to sprite memory
            {
                unsigned char shift;
                unsigned long offset;
                offset = (y * sprite->width + x) / 2;
                if (x & 1) {
                    // odd pixel: low nibble
                    sprite->pixels[offset] = (sprite->pixels[offset] & 0xF0) | (color_index & 0x0F);
                } else {
                    // even pixel: high nibble
                    sprite->pixels[offset] = (sprite->pixels[offset] & 0x0F) | ((color_index & 0x0F) << 4);
                }
            }
            break;

        case VGA_13H:
            // linear, row-major layout
            // - 8 bits per pixel, 1 pixel per byte
            // - direct mapping to video memory
            {
                unsigned long offset;
                offset = (unsigned long)y * (unsigned long)sprite->width + (unsigned long)x;
                sprite->pixels[offset] = color_index;
            }
            break;

        case VGA_X:
        case VGA_Y:
            // planar, column-major layout
            // - 8 bits per pixel
            // - vga_set_region handles plane separation during drawing
            {
                unsigned long offset;
                offset = (unsigned long)x * (unsigned long)sprite->height + (unsigned long)y;
                sprite->pixels[offset] = color_index;
            }
            break;
    }
}


int spr_initialize(gfx_mode_t mode) {
    _mode = mode;

    // set up graphics mode specific parameters and function pointers
    switch (_mode) {
        case CGA:
            _get_region = cga_get_region;
            _set_region = cga_set_region;
            break;

        case EGA:
            _get_region = ega_get_region;
            _set_region = ega_set_region;
            break;

        case VGA_13H:
        case VGA_X:
        case VGA_Y:
            _get_region = vga_get_region;
            _set_region = vga_set_region;
            break;

        default:
            LAST_ERROR = "Unsupported graphics mode";
            return 0;
    }

    // set clipping rectangle to the entire screen
    // this can be overridden by the user to limit the
    // area where sprites can be drawn
    spr_set_clip_rectangle(0, 0, GFX_SCREEN_WIDTH-1, GFX_SCREEN_HEIGHT-1);

    return 1;
}

void spr_deinitialize(void) {
    // for API completeness and future-proofing as the
    // sprite system is not stateful in its current form
}


spr_t *spr_create(unsigned int width, unsigned int height) {
    spr_t *sprite;
    unsigned long data_size;

    if (width == 0 || height == 0) {
        LAST_ERROR = "Invalid sprite dimensions";
        return NULL;
    }

    if (width > GFX_MAX_DIMENSION || height > GFX_MAX_DIMENSION) {
        LAST_ERROR = "Sprite dimension exceeds GFX_MAX_DIMENSION";
        return NULL;
    }

    if ((unsigned long)width * (unsigned long)height > GFX_MAX_PIXEL_COUNT) {
        LAST_ERROR = "Sprite pixel count exceeds GFX_MAX_PIXEL_COUNT";
        return NULL;
    }

    // Width must be multiple of SPR_WIDTH_ALIGN for optimal performance.
    // This ensures byte-aligned access in CGA (4 pixels/byte) and EGA (2 pixels/byte)
    // as well as balanced plane distribution in VGA-X/Y planar modes.
    // For VGA-13H mode, width can be any value.
    if (_mode != VGA_13H && (width & (SPR_WIDTH_ALIGN - 1))) {
        LAST_ERROR = "Sprite width must be multiple of 8";
        return NULL;
    }

    // allocate sprite container
    sprite = (spr_t *)malloc(sizeof(spr_t));
    if (!sprite) {
        LAST_ERROR = "Failed to allocate sprite container";
        return NULL;
    }

    // calculate data size based on mode
    switch (_mode) {
        case CGA:
            // 4 pixels per byte
            data_size = (unsigned long)(width >> 2) * height;
            break;

        case EGA:
            data_size = ((unsigned long)width * height + 1) / 2;
            break;

        case VGA_13H:
        case VGA_X:
        case VGA_Y:
            // 1 byte per pixel
            data_size = (unsigned long)width * height;
            break;

        default: 
            LAST_ERROR = "Unsupported graphics mode";
            free(sprite); 
            return NULL;
    }

    // initialize sprite properties
    sprite->width = width;
    sprite->height = height;
    sprite->data_size = data_size;
    sprite->spans = NULL; // not compressed

    // allocate sprite data - single buffer for all modes
    if (data_size > 65535UL) {
        sprite->pixels = (unsigned char huge *)farmalloc(data_size);
    } else {
        sprite->pixels = (unsigned char huge *)malloc((unsigned int)data_size);
    }
    if (!sprite->pixels) {
        LAST_ERROR = "Failed to allocate sprite data";
        free(sprite);
        return NULL;
    }

    // clear sprite data
    if (data_size > 65535UL) {
        unsigned long i;
        for (i = 0; i < data_size; i++) {
            sprite->pixels[i] = 0;
        }
    } else {
        _fmemset(sprite->pixels, 0, (unsigned int)data_size);
    }

    return sprite;
}

spr_t *spr_create_from_image(const img_t *image, unsigned int mask_color_index) {
    spr_t *sprite;
    unsigned char *color_indices;
    unsigned int x, y, num_colors;
    unsigned char huge *src_row;

    if (!image) {
        LAST_ERROR = "Invalid image data";
        return NULL;
    }

    // Width must be multiple of SPR_WIDTH_ALIGN for optimal performance.
    // This ensures byte-aligned access in CGA (4 pixels/byte) and EGA (2 pixels/byte)
    // as well as balanced plane distribution in VGA-X/Y planar modes.
    // For VGA-13H mode, width can be any value.
    if (_mode != VGA_13H && (image->width & (SPR_WIDTH_ALIGN - 1))) {
        LAST_ERROR = "Image width must be multiple of 8";
        return NULL;
    }

    sprite = spr_create(image->width, image->height);
    if (!sprite) {
        LAST_ERROR = "Failed to create sprite";
        return NULL;
    }

    // copy image data to sprite with color palette translation
    num_colors = image->palette_size / 3;
    if (num_colors > 256) num_colors = 256;

    // allocate color translation table
    color_indices = (unsigned char *)malloc(num_colors);
    if (!color_indices) {
        LAST_ERROR = "Failed to allocate color translation table";
        spr_free(sprite);
        return NULL;
    }

    // fill color translation table
    if (!_color_translation_table(color_indices, image, num_colors)) {
        free(color_indices);
        spr_free(sprite);
        return NULL;
    }

    // copy pixels from image to sprite with mode-specific bulk copy
    // eliminates per-pixel function call, switch, bounds check, and offset multiply
    switch (_mode) {
        case VGA_13H:
            // linear, row-major, 8 bits per pixel
            for (y = 0; y < image->height; y++) {
                unsigned char huge *dst = sprite->pixels + (unsigned long)y * (unsigned long)sprite->width;
                src_row = image->pixels + (unsigned long)y * (unsigned long)image->width;
                for (x = 0; x < image->width; x++) {
                    unsigned char px = src_row[x];
                    if (px >= num_colors) px = num_colors - 1;
                    dst[x] = color_indices[px];
                }
            }
            break;

        case VGA_X:
        case VGA_Y:
            // planar, column-major, 8 bits per pixel
            for (y = 0; y < image->height; y++) {
                src_row = image->pixels + (unsigned long)y * (unsigned long)image->width;
                for (x = 0; x < image->width; x++) {
                    unsigned char px = src_row[x];
                    if (px >= num_colors) px = num_colors - 1;
                    sprite->pixels[(unsigned long)x * (unsigned long)sprite->height + (unsigned long)y] = color_indices[px];
                }
            }
            break;

        case EGA:
            // linear, row-major, 4 bits per pixel (2 pixels per byte)
            for (y = 0; y < image->height; y++) {
                unsigned long row_base = ((unsigned long)y * (unsigned long)sprite->width) / 2;
                src_row = image->pixels + (unsigned long)y * (unsigned long)image->width;
                for (x = 0; x < image->width; x++) {
                    unsigned char px = src_row[x];
                    unsigned long offset = row_base + (x >> 1);
                    if (px >= num_colors) px = num_colors - 1;
                    px = color_indices[px];
                    if (x & 1) {
                        sprite->pixels[offset] = (sprite->pixels[offset] & 0xF0) | (px & 0x0F);
                    } else {
                        sprite->pixels[offset] = (sprite->pixels[offset] & 0x0F) | ((px & 0x0F) << 4);
                    }
                }
            }
            break;

        case CGA:
            // interleaved, row-major, 2 bits per pixel (4 pixels per byte)
            {
                unsigned int bytes_per_row = sprite->width >> 2;
                unsigned long odd_start = (unsigned long)bytes_per_row *
                                          (unsigned long)((sprite->height + 1) >> 1);
                for (y = 0; y < image->height; y++) {
                    unsigned long row_base = (unsigned long)(y >> 1) * bytes_per_row;
                    if (y & 1) row_base += odd_start;
                    src_row = image->pixels + (unsigned long)y * (unsigned long)image->width;
                    for (x = 0; x < image->width; x++) {
                        unsigned char px = src_row[x];
                        unsigned char shift;
                        unsigned long offset;
                        if (px >= num_colors) px = num_colors - 1;
                        px = color_indices[px];
                        offset = row_base + (x >> 2);
                        shift = 6 - ((x & 3) << 1);
                        sprite->pixels[offset] = (sprite->pixels[offset] & ~(3 << shift)) |
                                                  ((px & 3) << shift);
                    }
                }
            }
            break;
    }

    // compress the sprite if transparency color index is provided
    if (mask_color_index != SPR_OPAQUE) {
        if (!spr_compress(sprite, mask_color_index)) {
            free(color_indices);
            spr_free(sprite);
            return NULL;
        }
    }

    free(color_indices);

    return sprite;
}

int spr_compress(spr_t *sprite, unsigned char mask_color_index) {
    gfx_span_line_t *line_data;
    gfx_span_collection_t *collection;
    gfx_span_header_t *temp_headers;
    unsigned char *temp_pixels;
    unsigned char huge *line_ptr;
    unsigned long cga_base, ega_base;
    unsigned int line, line_count, line_length, pos, span_count, pixel_idx;
    unsigned int max_spans, span_start_px;
    unsigned char is_column_major, pixel_value;

    if (sprite->spans) return 1; // already compressed

    // determine layout based on graphics mode
    is_column_major = (_mode == VGA_X || _mode == VGA_Y) ? 1 : 0;

    // allocate collection structure
    collection = (gfx_span_collection_t *)malloc(sizeof(gfx_span_collection_t));
    if (!collection) {
        LAST_ERROR = "Failed to allocate span collection";
        return 0;
    }

    collection->is_column_major = is_column_major;

    if (is_column_major) {
        line_count = sprite->width;
        line_length = sprite->height;
    } else {
        line_count = sprite->height;
        line_length = sprite->width;
    }

    collection->line_count = line_count;
    collection->lines = (gfx_span_line_t *)calloc(line_count, sizeof(gfx_span_line_t));
    if (!collection->lines) {
        LAST_ERROR = "Failed to allocate span lines";
        free(collection);
        return 0;
    }

    // allocate temp buffers for single-pass compression (reused per line)
    max_spans = (line_length / 2) + 1;
    temp_headers = (gfx_span_header_t *)malloc(max_spans * sizeof(gfx_span_header_t));
    if (!temp_headers) {
        LAST_ERROR = "Failed to allocate temp span headers";
        _free_span_collection(collection);
        return 0;
    }
    temp_pixels = (unsigned char *)malloc(line_length);
    if (!temp_pixels) {
        LAST_ERROR = "Failed to allocate temp pixel buffer";
        free(temp_headers);
        _free_span_collection(collection);
        return 0;
    }

    // single pass: scan each line, extract spans, allocate and store results
    for (line = 0; line < line_count; line++) {

        // precompute per-line base offset or pointer once to avoid
        // per-pixel offset recalculation (32-bit multiply)
        line_ptr = NULL;
        cga_base = 0;
        ega_base = 0;

        switch (_mode) {
            case CGA: {
                unsigned int bpr = sprite->width >> 2;
                unsigned long odd_start = (unsigned long)bpr *
                                          (unsigned long)((sprite->height + 1) >> 1);
                cga_base = (unsigned long)(line >> 1) * bpr;
                if (line & 1) cga_base += odd_start;
                break;
            }
            case EGA:
                ega_base = ((unsigned long)line * (unsigned long)sprite->width) / 2;
                break;
            case VGA_13H:
                line_ptr = sprite->pixels + (unsigned long)line * (unsigned long)sprite->width;
                break;
            case VGA_X:
            case VGA_Y:
                line_ptr = sprite->pixels + (unsigned long)line * (unsigned long)sprite->height;
                break;
        }

        pos = 0;
        span_count = 0;
        pixel_idx = 0;

        if (line_ptr) {
            // fast 8bpp path (VGA modes) - no per-pixel switch or bit extraction
            while (pos < line_length) {
                // skip transparent pixels
                while (pos < line_length && line_ptr[pos] == mask_color_index)
                    pos++;
                if (pos >= line_length) break;

                // found opaque span - record header and copy pixels
                temp_headers[span_count].start_offset = pos;
                span_start_px = pixel_idx;
                while (pos < line_length && line_ptr[pos] != mask_color_index) {
                    temp_pixels[pixel_idx++] = line_ptr[pos++];
                }
                temp_headers[span_count].pixel_count = pixel_idx - span_start_px;
                span_count++;
            }

        } else if (_mode == CGA) {
            // CGA path: 2bpp interleaved with precomputed line base
            while (pos < line_length) {
                // skip transparent pixels
                while (pos < line_length) {
                    pixel_value = (sprite->pixels[cga_base + (pos >> 2)]
                                  >> (6 - ((pos & 3) << 1))) & 3;
                    if (pixel_value != mask_color_index) break;
                    pos++;
                }
                if (pos >= line_length) break;

                // found opaque span
                temp_headers[span_count].start_offset = pos;
                span_start_px = pixel_idx;
                while (pos < line_length) {
                    pixel_value = (sprite->pixels[cga_base + (pos >> 2)]
                                  >> (6 - ((pos & 3) << 1))) & 3;
                    if (pixel_value == mask_color_index) break;
                    temp_pixels[pixel_idx++] = pixel_value;
                    pos++;
                }
                temp_headers[span_count].pixel_count = pixel_idx - span_start_px;
                span_count++;
            }

        } else {
            // EGA path: 4bpp packed with precomputed line base
            while (pos < line_length) {
                // skip transparent pixels
                while (pos < line_length) {
                    if (pos & 1)
                        pixel_value = sprite->pixels[ega_base + (pos >> 1)] & 0x0F;
                    else
                        pixel_value = (sprite->pixels[ega_base + (pos >> 1)] >> 4) & 0x0F;
                    if (pixel_value != mask_color_index) break;
                    pos++;
                }
                if (pos >= line_length) break;

                // found opaque span
                temp_headers[span_count].start_offset = pos;
                span_start_px = pixel_idx;
                while (pos < line_length) {
                    if (pos & 1)
                        pixel_value = sprite->pixels[ega_base + (pos >> 1)] & 0x0F;
                    else
                        pixel_value = (sprite->pixels[ega_base + (pos >> 1)] >> 4) & 0x0F;
                    if (pixel_value == mask_color_index) break;
                    temp_pixels[pixel_idx++] = pixel_value;
                    pos++;
                }
                temp_headers[span_count].pixel_count = pixel_idx - span_start_px;
                span_count++;
            }
        }

        // allocate exact-size final storage and copy from temp buffers
        line_data = &collection->lines[line];
        line_data->num_spans = span_count;
        line_data->total_pixels = pixel_idx;

        if (span_count > 0) {
            // allocate and copy span headers (near-to-near, memcpy safe)
            line_data->headers = (gfx_span_header_t *)malloc(span_count * sizeof(gfx_span_header_t));
            if (!line_data->headers) {
                LAST_ERROR = "Failed to allocate span headers";
                free(temp_pixels);
                free(temp_headers);
                _free_span_collection(collection);
                return 0;
            }
            memcpy(line_data->headers, temp_headers, span_count * sizeof(gfx_span_header_t));

            line_data->pixel_data = (unsigned char *)malloc(pixel_idx);
            if (!line_data->pixel_data) {
                LAST_ERROR = "Failed to allocate span pixel data";
                free(temp_pixels);
                free(temp_headers);
                _free_span_collection(collection);
                return 0;
            }
            memcpy(line_data->pixel_data, temp_pixels, pixel_idx);
        }
    }

    free(temp_pixels);
    free(temp_headers);

    // free pixel data and update sprite
    if (sprite->data_size > 65535UL) {
        farfree(sprite->pixels);
    } else {
        free(sprite->pixels);
    }
    sprite->pixels = NULL;
    sprite->spans = collection;

    return 1;
}

void spr_free(spr_t *sprite) {
    if (!sprite) return;

    // free pixel data (uncompressed sprite)
    if (sprite->pixels) {
        if (sprite->data_size > 65535UL) {
            farfree(sprite->pixels);
        } else {
            free(sprite->pixels);
        }
    }

    // free span collection (compressed sprite)
    if (sprite->spans) {
        _free_span_collection(sprite->spans);
    }

    free(sprite);
}


void spr_draw(const spr_t *sprite, int x, int y, unsigned char flags) {
    int upper_left_x, upper_left_y;
    gfx_region_t region;

    region.layout = GFX_REGION_SPRITE;
    upper_left_x = x - (int)sprite->width / 2;
    upper_left_y = y - (int)sprite->height / 2;

    // set up source rectangle (sprite buffer)
    _src_rect.min_x = 0;
    _src_rect.min_y = 0;
    _src_rect.max_x = (int)sprite->width - 1;
    _src_rect.max_y = (int)sprite->height - 1;

    // set up destination rectangle (screen)
    _dst_rect.min_x = upper_left_x;
    _dst_rect.min_y = upper_left_y;
    _dst_rect.max_x = upper_left_x + (int)sprite->width - 1;
    _dst_rect.max_y = upper_left_y + (int)sprite->height - 1;

    if (flags & SPR_FLAG_CLIP) {
        spr_intersect_rectangles(&_global_clip_rect, &_src_rect, &_dst_rect);

        // check if valid (max_x >= min_x means valid)
        if (_dst_rect.max_x < _dst_rect.min_x) return;
    } else {
        // caller guarantees sprite is fully visible, so avoid clipping math
        if (_dst_rect.min_x < 0 || _dst_rect.min_y < 0 ||
            _dst_rect.max_x >= (int)GFX_SCREEN_WIDTH || _dst_rect.max_y >= (int)GFX_SCREEN_HEIGHT) {
            return;
        }
    }

    // determine if using compressed spans
    if (sprite->spans) {
        // use compressed/transparent path
        region.spans = sprite->spans;
        region.pixels = NULL;
        region.width = sprite->width;
        region.height = sprite->height;
    } else {
        // use uncompressed/opaque path
        region.spans = NULL;
        region.pixels = sprite->pixels;
        region.width = sprite->width;
        region.height = sprite->height;
    }

    // use the region copy function
    _set_region(&region, &_src_rect, &_dst_rect);
}

void spr_store_background(spr_t *sprite, int x, int y) {
    int upper_left_x, upper_left_y;

    if (!sprite || !sprite->pixels) {
        LAST_ERROR = "Background storage requires an uncompressed sprite";
        return;
    }

    // construct rectangle from sprite dimensions and screen position - x,y represent center position
    upper_left_x = x - (int)sprite->width / 2;
    upper_left_y = y - (int)sprite->height / 2;

    // set up source rectangle (screen)
    _src_rect.min_x = upper_left_x;
    _src_rect.min_y = upper_left_y;
    _src_rect.max_x = upper_left_x + (int)sprite->width - 1;
    _src_rect.max_y = upper_left_y + (int)sprite->height - 1;

    // set up destination rectangle (sprite buffer)
    _dst_rect.min_x = 0;
    _dst_rect.min_y = 0;
    _dst_rect.max_x = (int)sprite->width - 1;
    _dst_rect.max_y = (int)sprite->height - 1;

    // clip to screen bounds (modifies rectangles in place)
    // Note: for get_region, src=screen and dst=buffer, so we swap the parameter order
    spr_intersect_rectangles(&_global_clip_rect, &_dst_rect, &_src_rect);

    // check if valid (intersect marks invalid by making max < min)
    if (_src_rect.max_x < _src_rect.min_x) return;

    // copy from screen to sprite's RAM storage
    {
        gfx_region_t region;
        region.pixels = sprite->pixels; // store to sprite buffer
        region.spans = NULL; // background storage never uses compression
        region.layout = GFX_REGION_SPRITE;
        region.width = sprite->width;
        region.height = sprite->height;
        _get_region(&region, &_src_rect, &_dst_rect);
    } 
}

void spr_restore_background(const spr_t *sprite, int x, int y) {
    int upper_left_x, upper_left_y;

    if (!sprite || !sprite->pixels) {
        LAST_ERROR = "Background restore requires an uncompressed sprite";
        return;
    }

    // construct rectangle from sprite dimensions and screen position - x,y represent center position
    upper_left_x = x - (int)sprite->width / 2;
    upper_left_y = y - (int)sprite->height / 2;

    // set up source rectangle (sprite buffer)
    _src_rect.min_x = 0;
    _src_rect.min_y = 0;
    _src_rect.max_x = (int)sprite->width - 1;
    _src_rect.max_y = (int)sprite->height - 1;

    // set up destination rectangle (screen)
    _dst_rect.min_x = upper_left_x;
    _dst_rect.min_y = upper_left_y;
    _dst_rect.max_x = upper_left_x + (int)sprite->width - 1;
    _dst_rect.max_y = upper_left_y + (int)sprite->height - 1;

    spr_intersect_rectangles(&_global_clip_rect, &_src_rect, &_dst_rect);

    // check if valid
    if (_dst_rect.max_x < _dst_rect.min_x) return;

    // copy from sprite's RAM storage to screen
    {
        gfx_region_t region;
        region.pixels = sprite->pixels; // restore from sprite buffer
        region.spans = NULL; // background restore never uses compression
        region.layout = GFX_REGION_SPRITE;
        region.width = sprite->width;
        region.height = sprite->height;
        _set_region(&region, &_src_rect, &_dst_rect);
    }
}


void spr_set_clip_rectangle(int min_x, int min_y, int max_x, int max_y) {
    _global_clip_rect.min_x = min_x;
    _global_clip_rect.min_y = min_y;
    _global_clip_rect.max_x = max_x;
    _global_clip_rect.max_y = max_y;
}

void spr_clear_clip_rectangle(void) {
    spr_set_clip_rectangle(0, 0, GFX_SCREEN_WIDTH-1, GFX_SCREEN_HEIGHT-1);
}

void spr_intersect_rectangles(const gfx_rectangle_t *clip_rect, gfx_rectangle_t *result_src, gfx_rectangle_t *result_dst) {
    int intersect_left, intersect_top,
        intersect_right, intersect_bottom,
        src_offset_x, src_offset_y;

    int original_min_x = result_dst->min_x;
    int original_min_y = result_dst->min_y;

    // early exit if target rectangle is entirely outside clip bounds
    if (result_dst->max_x < clip_rect->min_x || result_dst->min_x > clip_rect->max_x ||
        result_dst->max_y < clip_rect->min_y || result_dst->min_y > clip_rect->max_y) {
        // mark as invalid by making max < min
        result_dst->max_x = result_dst->min_x - 1;
        result_src->max_x = result_src->min_x - 1;
        return;
    }

    // calculate intersection bounds for destination
    intersect_left = (result_dst->min_x < clip_rect->min_x) ? clip_rect->min_x : result_dst->min_x;
    intersect_top = (result_dst->min_y < clip_rect->min_y) ? clip_rect->min_y : result_dst->min_y;
    intersect_right = (result_dst->max_x > clip_rect->max_x) ? clip_rect->max_x : result_dst->max_x;
    intersect_bottom = (result_dst->max_y > clip_rect->max_y) ? clip_rect->max_y : result_dst->max_y;

    // check if resulting rectangle is valid (non-empty)
    if (intersect_right < intersect_left || intersect_bottom < intersect_top) {
        // mark as invalid
        result_dst->max_x = result_dst->min_x - 1;
        result_src->max_x = result_src->min_x - 1;
        return;
    }

    // calculate source rectangle offset based on clipping
    src_offset_x = intersect_left - original_min_x;
    src_offset_y = intersect_top - original_min_y;

    // update source rectangle based on clipping
    result_src->min_x = result_src->min_x + src_offset_x;
    result_src->min_y = result_src->min_y + src_offset_y;
    result_src->max_x = result_src->min_x + (intersect_right - intersect_left);
    result_src->max_y = result_src->min_y + (intersect_bottom - intersect_top);

    // update destination rectangle to clipped bounds
    result_dst->min_x = intersect_left;
    result_dst->min_y = intersect_top;
    result_dst->max_x = intersect_right;
    result_dst->max_y = intersect_bottom;
}
