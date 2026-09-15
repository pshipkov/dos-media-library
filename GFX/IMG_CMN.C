#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <mem.h>
#include <alloc.h>

#include "cmn.h"
#include "img_cmn.h"
#include "bmp.h"
#include "gif.h"

#define CHUNK_MAX 32768U

static void _huge_copy(unsigned char huge *dst, const unsigned char huge *src, unsigned long count) {
    while (count > CHUNK_MAX) {
        _fmemcpy(dst, src, CHUNK_MAX);
        dst += CHUNK_MAX;
        src += CHUNK_MAX;
        count -= CHUNK_MAX;
    }
    if (count > 0) _fmemcpy(dst, src, (unsigned int)count);
}

static void _huge_set(unsigned char huge *dst, unsigned char val, unsigned long count) {
    while (count > CHUNK_MAX) {
        _fmemset(dst, val, CHUNK_MAX);
        dst += CHUNK_MAX;
        count -= CHUNK_MAX;
    }
    if (count > 0) _fmemset(dst, val, (unsigned int)count);
}

img_t *img_create(unsigned int width, unsigned int height, const unsigned char * palette, unsigned int num_palette_colors) {
    img_t *image;
    unsigned long pixel_count;
    unsigned int palette_size;

    if (width > GFX_MAX_DIMENSION || height > GFX_MAX_DIMENSION) {
        LAST_ERROR = "Image dimension exceeds GFX_MAX_DIMENSION";
        return NULL;
    }
    if ((unsigned long)width * (unsigned long)height > GFX_MAX_PIXEL_COUNT) {
        LAST_ERROR = "Image pixel count exceeds GFX_MAX_PIXEL_COUNT";
        return NULL;
    }

    image = (img_t *)malloc(sizeof(img_t));
    if (!image) {
        LAST_ERROR = "Failed to allocate image container";
        return NULL;
    }

    image->width = width;
    image->height = height;
    image->original_width = width;
    image->original_height = height;

    pixel_count = (unsigned long)width * height;
    if (pixel_count > 0) {
        if (pixel_count > 65535UL) {
            image->pixels = (unsigned char huge *)farmalloc(pixel_count);
        } else {
            image->pixels = (unsigned char huge *)malloc((unsigned int)pixel_count);
        }
        if (!image->pixels) {
            free(image);
            LAST_ERROR = "Failed to allocate image pixels";
            return NULL;
        }
        _huge_set(image->pixels, 0, pixel_count);
    } else {
        image->pixels = NULL;
    }

    if (num_palette_colors > 0) {
        palette_size = num_palette_colors * 3;
        image->palette = (unsigned char *)malloc(palette_size);
        if (!image->palette) {
            if (image->pixels) {
                if (pixel_count > 65535UL) {
                    farfree(image->pixels);
                } else {
                    free(image->pixels);
                }
            }
            free(image);
            LAST_ERROR = "Failed to allocate image palette";
            return NULL;
        }
        image->palette_size = palette_size;
        if (palette) {
            memcpy(image->palette, palette, palette_size);
        } else {
            memset(image->palette, 0, palette_size);
        }
    } else {
        image->palette = NULL;
        image->palette_size = 0;
    }

    return image;
}

void img_free(img_t *image) {
    if (image) {
        if (image->pixels) {
            unsigned long pixel_count = (unsigned long)image->width * image->height;
            if (pixel_count > 65535UL) {
                farfree(image->pixels);
            } else {
                free(image->pixels);
            }
            image->pixels = NULL;
        }
        if (image->palette) {
            free(image->palette);
            image->palette = NULL;
        }
        free(image);
    }
}

int img_copy(const img_t *source, img_t *destination) {
    unsigned long source_pixel_count;
    unsigned long destination_pixel_count;
    unsigned char *new_palette = NULL;
    unsigned char huge *new_pixels = NULL;

    if (!source || !destination) {
        LAST_ERROR = "Invalid source or destination image";
        return 0;
    }

    if (source == destination) {
        return 1;
    }
    if ((source->palette_size > 0 && !source->palette) ||
        (source->width > 0 && source->height > 0 && !source->pixels)) {
        LAST_ERROR = "Source image is incomplete";
        return 0;
    }

    if (source->palette_size > 0) {
        new_palette = (unsigned char *)malloc(source->palette_size);
        if (!new_palette) {
            LAST_ERROR = "Failed to allocate destination palette";
            return 0;
        }
        memcpy(new_palette, source->palette, source->palette_size);
    }

    if (source->width > 0 && source->height > 0) {
        source_pixel_count = (unsigned long)source->width * source->height;
        if (source_pixel_count > 65535UL) {
            new_pixels = (unsigned char huge *)farmalloc(source_pixel_count);
        } else {
            new_pixels = (unsigned char huge *)malloc((unsigned int)source_pixel_count);
        }
        if (!new_pixels) {
            free(new_palette);
            LAST_ERROR = "Failed to allocate destination pixels";
            return 0;
        }
        _huge_copy(new_pixels, source->pixels, source_pixel_count);
    }

    // Commit only after every required allocation and copy has succeeded.
    destination_pixel_count = (unsigned long)destination->width * destination->height;
    if (destination->pixels) {
        if (destination_pixel_count > 65535UL) {
            farfree(destination->pixels);
        } else {
            free(destination->pixels);
        }
    }
    free(destination->palette);

    destination->width = source->width;
    destination->height = source->height;
    destination->original_width = source->original_width;
    destination->original_height = source->original_height;
    destination->palette_size = new_palette ? source->palette_size : 0;
    destination->palette = new_palette;
    destination->pixels = new_pixels;

    return 1;
}

int img_resize(img_t *image, unsigned int new_width, unsigned int new_height,
               int anchor_x, int anchor_y, unsigned char fill_color) {
    unsigned long old_size, new_size;
    unsigned int old_width, old_height;
    unsigned char huge *new_pixels;
    int src_x, src_y, dst_x, dst_y;
    int copy_width, copy_height;
    int row;

    if (!image) {
        LAST_ERROR = "Invalid image";
        return 0;
    }

    if (new_width == 0 || new_height == 0) {
        LAST_ERROR = "Invalid dimensions";
        return 0;
    }

    if (new_width > GFX_MAX_DIMENSION || new_height > GFX_MAX_DIMENSION) {
        LAST_ERROR = "Image dimension exceeds GFX_MAX_DIMENSION";
        return 0;
    }
    if ((unsigned long)new_width * (unsigned long)new_height > GFX_MAX_PIXEL_COUNT) {
        LAST_ERROR = "Image pixel count exceeds GFX_MAX_PIXEL_COUNT";
        return 0;
    }

    old_width = image->width;
    old_height = image->height;
    old_size = (unsigned long)old_width * old_height;
    new_size = (unsigned long)new_width * new_height;

    // no change needed
    if (new_width == old_width && new_height == old_height && 
        anchor_x == 0 && anchor_y == 0) {
        return 1;
    }

    // Clamp both origins before computing overlap or padding.
    // An off-canvas image is valid and produces only fill_color.
    src_x = (anchor_x < 0) ?
        ((anchor_x <= -(int)old_width) ? (int)old_width : -anchor_x) : 0;
    src_y = (anchor_y < 0) ?
        ((anchor_y <= -(int)old_height) ? (int)old_height : -anchor_y) : 0;
    dst_x = (anchor_x > 0) ?
        ((anchor_x >= (int)new_width) ? (int)new_width : anchor_x) : 0;
    dst_y = (anchor_y > 0) ?
        ((anchor_y >= (int)new_height) ? (int)new_height : anchor_y) : 0;

    // width and height of region to copy
    copy_width = (int)old_width - src_x;
    if (copy_width > (int)new_width - dst_x) {
        copy_width = (int)new_width - dst_x;
    }

    copy_height = (int)old_height - src_y;
    if (copy_height > (int)new_height - dst_y) {
        copy_height = (int)new_height - dst_y;
    }

    // clamp to valid ranges
    if (copy_width < 0) copy_width = 0;
    if (copy_height < 0) copy_height = 0;

    // Keep the same-width fast path within one allocator class. Crossing the
    // 64KB threshold must allocate/copy/commit below, before changing the image.
    // img_free() selects the allocator from the committed dimensions.
    if (new_width == old_width && anchor_x == 0 && image->pixels &&
        ((new_size > 65535UL) == (old_size > 65535UL))) {
        unsigned char huge *resized;

        resized = image->pixels;
        if (new_height > old_height) {
            // growth must succeed before any source pixels are modified
            if (new_size > 65535UL) {
                resized = (unsigned char huge *)farrealloc(image->pixels, new_size);
            } else {
                resized = (unsigned char huge *)realloc(image->pixels, (unsigned int)new_size);
            }
        }

        if (resized) {
            image->pixels = resized;

            // Copy direction depends on row overlap. Move before
            // shrinking so cropped source rows remain accessible.
            if (dst_y > src_y && copy_height > 0) {
                for (row = copy_height - 1; row >= 0; row--) {
                    unsigned long src_off = (unsigned long)(src_y + row) * old_width;
                    unsigned long dst_off = (unsigned long)(dst_y + row) * old_width;
                    _fmemmove(image->pixels + dst_off, image->pixels + src_off, old_width);
                }
            } else if (src_y > dst_y && copy_height > 0) {
                for (row = 0; row < copy_height; row++) {
                    unsigned long src_off = (unsigned long)(src_y + row) * old_width;
                    unsigned long dst_off = (unsigned long)(dst_y + row) * old_width;
                    _fmemmove(image->pixels + dst_off, image->pixels + src_off, old_width);
                }
            }

            // the clamped origins keep both fills within the new canvas
            // including the zero-overlap case
            if (dst_y > 0) {
                _huge_set(image->pixels, fill_color, (unsigned long)dst_y * old_width);
            }
            if (dst_y + copy_height < (int)new_height) {
                unsigned long fill_start = (unsigned long)(dst_y + copy_height) * old_width;
                unsigned long fill_len = (unsigned long)(new_height - dst_y - copy_height) * old_width;
                _huge_set(image->pixels + fill_start, fill_color, fill_len);
            }

            if (new_height < old_height) {
                // if compaction fails, the larger allocation remains
                // valid and still belongs to the same allocator
                if (new_size > 65535UL) {
                    resized = (unsigned char huge *)farrealloc(image->pixels, new_size);
                } else {
                    resized = (unsigned char huge *)realloc(image->pixels, (unsigned int)new_size);
                }
                if (resized) image->pixels = resized;
            }

            image->height = new_height;
            return 1;
        }
    }

    // width changed or in-place optimization not possible

    // allocate new buffer
    if (new_size > 65535UL) {
        new_pixels = (unsigned char huge *)farmalloc(new_size);
    } else {
        new_pixels = (unsigned char huge *)malloc((unsigned int)new_size);
    }

    if (!new_pixels) {
        LAST_ERROR = "Failed to allocate resized pixel buffer";
        return 0;
    }

    _huge_set(new_pixels, fill_color, new_size);

    // copy overlapping region from old to new
    if (copy_width > 0 && copy_height > 0 && image->pixels) {
        for (row = 0; row < copy_height; row++) {
            unsigned long src_offset = (unsigned long)(src_y + row) * old_width + src_x;
            unsigned long dst_offset = (unsigned long)(dst_y + row) * new_width + dst_x;

            _fmemcpy(new_pixels + dst_offset,
                     image->pixels + src_offset,
                     (unsigned int)copy_width);
        }
    }

    // free old buffer
    if (image->pixels) {
        if (old_size > 65535UL) {
            farfree(image->pixels);
        } else {
            free(image->pixels);
        }
    }

    // update image
    image->pixels = new_pixels;
    image->width = new_width;
    image->height = new_height;

    return 1;
}

void img_clear(img_t *image, unsigned char color_index) {
    unsigned long i;

    if (!image || !image->pixels) {
        LAST_ERROR = "Invalid image or pixels";
        return;
    }

    _huge_set(image->pixels, color_index, (unsigned long)image->width * image->height);
}

img_t *img_load_from_file(const char *filename,
                          int start_x, int start_y,
                          int width, int height) {
    const char *ext;

    if (!filename) {
        LAST_ERROR = "Invalid filename parameter";
        return NULL;
    }

    // find extension
    ext = strrchr(filename, '.');
    if (!ext) {
        LAST_ERROR = "No file extension found";
        return NULL;
    }

    // normalize crop size defaults - width/height of negative or 0 means full screen
    if (width <= 0) {
        if (GFX_SCREEN_WIDTH == 0) {
            LAST_ERROR = "Screen width is not initialized";
            return NULL;
        }
        width = (int)GFX_SCREEN_WIDTH;
    }
    if (height <= 0) {
        if (GFX_SCREEN_HEIGHT == 0) {
            LAST_ERROR = "Screen height is not initialized";
            return NULL;
        }
        height = (int)GFX_SCREEN_HEIGHT;
    }

    // reject anything above the shared graphics buffer cap
    {
        unsigned long pixel_count = (unsigned long)width * (unsigned long)height;
        if (pixel_count > GFX_MAX_PIXEL_COUNT) {
            LAST_ERROR = "Image dimensions exceed maximum supported size";
            return NULL;
        }
    }

    if (stricmp(ext, ".BMP") == 0) {
        img_t *image = bmp_load_from_file(filename, start_x, start_y, width, height);
        if (!image) {
            LAST_ERROR = get_last_error(); // promote last error from BMP library
        }
        return image;
    }

    if (stricmp(ext, ".GIF") == 0) {
        img_t *image = gif_load_from_file(filename, start_x, start_y, width, height);
        if (!image) {
            LAST_ERROR = get_last_error(); // promote last error from GIF library
        }
        return image;
    }

    LAST_ERROR = "Unsupported file format";

    return NULL;
}

int img_probe_file(const char *filename, img_info_t *info) {
    const char *ext;

    if (!filename || !info) {
        LAST_ERROR = "Invalid parameters";
        return 0;
    }

    // find extension
    ext = strrchr(filename, '.');
    if (!ext) {
        LAST_ERROR = "No file extension found";
        return 0;
    }

    if (stricmp(ext, ".BMP") == 0) {
        return bmp_probe_file(filename, info);
    }

    if (stricmp(ext, ".GIF") == 0) {
        return gif_probe_file(filename, info);
    }

    LAST_ERROR = "Unsupported file format";

    return 0;
}

int img_stream_from_file(const char *filename,
                         int start_x, int start_y,
                         int width, int height,
                         img_row_sink_t sink, void *user_data) {
    const char *ext;

    if (!filename || !sink) {
        LAST_ERROR = "Invalid parameters";
        return 0;
    }

    // find extension
    ext = strrchr(filename, '.');
    if (!ext) {
        LAST_ERROR = "No file extension found";
        return 0;
    }

    // no pixel count cap here - streaming exists precisely for images that
    // exceed the in-memory img_t limits, only one row is buffered at a time

    if (stricmp(ext, ".BMP") == 0) {
        return bmp_stream_from_file(filename, start_x, start_y, width, height,
                                    sink, user_data);
    }

    if (stricmp(ext, ".GIF") == 0) {
        return gif_stream_from_file(filename, start_x, start_y, width, height,
                                    sink, user_data);
    }

    LAST_ERROR = "Unsupported file format";

    return 0;
}

unsigned char img_get_pixel(const img_t *image, int x, int y) {
    unsigned long offset;

    if (!image || !image->pixels) {
        LAST_ERROR = "Invalid image or pixels";
        return 0;
    }

    // bounds checking
    if (x < 0 || x >= image->width || y < 0 || y >= image->height) {
        LAST_ERROR = "Invalid coordinates";
        return 0;
    }

    // calculate offset - row-major alignment
    offset = (unsigned long)y * (unsigned long)image->width + (unsigned long)x;

    return *(image->pixels + offset);
}

void img_set_pixel(img_t *image, int x, int y, unsigned char color_index) {
    unsigned long offset;

    if (!image || !image->pixels) {
        LAST_ERROR = "Invalid image or pixels";
        return;
    }

    // bounds checking
    if (x < 0 || x >= image->width || y < 0 || y >= image->height) {
        LAST_ERROR = "Invalid coordinates";
        return;
    }

    // calculate offset - row-major alignment
    offset = (unsigned long)y * (unsigned long)image->width + (unsigned long)x;

    *(image->pixels + offset) = color_index;
}

void img_flip(img_t *image, int flip_x, int flip_y) {
    unsigned int x, y, half_w, half_h;
    unsigned char temp;
    unsigned long left_offset, right_offset, top_offset, bottom_offset, row_offset;

    if (!image || !image->pixels) {
        LAST_ERROR = "Invalid image or pixels";
        return;
    }

    if (!flip_x && !flip_y) {
        return;
    }

    // horizontal flip: swap columns from left edge to right edge
    if (flip_x) {
        half_w = image->width / 2;

        for (y = 0; y < image->height; y++) {
            row_offset = (unsigned long)y * (unsigned long)image->width;
            for (x = 0; x < half_w; x++) {
                left_offset = row_offset + x;
                right_offset = row_offset + (image->width - 1 - x);
                // swap left and right pixels
                temp = image->pixels[left_offset];
                image->pixels[left_offset] = image->pixels[right_offset];
                image->pixels[right_offset] = temp;
            }
        }
    }

    // vertical flip: swap rows from top edge to bottom edge
    if (flip_y) {
        half_h = image->height / 2;

        for (y = 0; y < half_h; y++) {
            for (x = 0; x < image->width; x++) {
                top_offset = (unsigned long)y * (unsigned long)image->width + x;
                bottom_offset = (unsigned long)(image->height - 1 - y) * (unsigned long)image->width + x;
                // swap top and bottom pixels
                temp = image->pixels[top_offset];
                image->pixels[top_offset] = image->pixels[bottom_offset];
                image->pixels[bottom_offset] = temp;
            }
        }
    }
}
