#include <alloc.h>  // farmalloc, farfree
#include <stdio.h>  // printf
#include <string.h>
#include <mem.h>    // memset, _fmemset, _fmemcpy
#include <limits.h>

#include "cmn.h"
#include "bmp.h"

// BMP file format containers for Windows Bitmap parsing
// packed to ensure correct binary file layout compatibility
#pragma pack(push, 1)
// BMP file header container (14 bytes total)
// contains file identification and offset information
typedef struct {
    unsigned short type;        // "BM" signature (0x4D42)
    unsigned long size;         // total file size in bytes
    unsigned short reserved1;   // reserved field (must be 0)
    unsigned short reserved2;   // reserved field (must be 0)
    unsigned long offset;       // offset to pixel data from file start
} bmp_header_t;

// BMP information header container (40 bytes for BITMAPINFOHEADER)
// contains image dimensions, format, and compression information
typedef struct {
    unsigned long size;             // size of this header (40 bytes)
    long width;                     // image width in pixels
    long height;                    // image height in pixels (positive = bottom-up)
    unsigned short planes;          // number of color planes (must be 1)
    unsigned short bits;            // bits per pixel (4, 8, 16, 24, 32)
    unsigned long compression;      // compression type (0 = BI_RGB uncompressed)
    unsigned long image_size;       // size of image data (can be 0 for uncompressed)
    long x_resolution;              // horizontal resolution (pixels per meter)
    long y_resolution;              // vertical resolution (pixels per meter)
    unsigned long colors_used;      // number of colors in palette (0 = maximum)
    unsigned long colors_important; // number of important colors (0 = all)
} bmp_info_t;
#pragma pack(pop)

// read and validate BMP file headers
// file: open file handle positioned at start of BMP file
// header: pointer to container to receive file header data
// info: pointer to container to receive image information header
// returns: 1 on successful header reading and validation, 0 on failure
static int _read_headers(FILE *file, bmp_header_t *header, bmp_info_t *info) {
    if (!file || !header || !info) {
        LAST_ERROR = "Invalid parameters for header reading";
        return 0;
    }

    if (fread(header, sizeof(bmp_header_t), 1, file) != 1) {
        LAST_ERROR = "Failed to read BMP file header";
        return 0;
    }

    if (fread(info, sizeof(bmp_info_t), 1, file) != 1) {
        LAST_ERROR = "Failed to read BMP info header";
        return 0;
    }

    // validate BMP signature
    if (header->type != 0x4D42) {  // "BM"
        LAST_ERROR = "Invalid BMP file signature";
        return 0;
    }

    return 1;
}

// read BMP color palette from file
// file: open file handle positioned at start of palette data
// palette: buffer to receive palette data (3 bytes per color: RGB)
// num_colors: number of palette entries to read
// returns: 1 on successful palette reading, 0 on failure
// note: converts BGRA format to RGB and handles endianness correctly
static int _read_palette(FILE *file, unsigned char *palette, unsigned int num_colors) {
    unsigned int i;
    unsigned char rgba[4];

    if (!file || !palette) {
        LAST_ERROR = "Invalid parameters for palette reading";
        return 0;
    }

    for (i = 0; i < num_colors; i++) {
        if (fread(rgba, 4, 1, file) != 1) {
            LAST_ERROR = "Failed to read palette data";
            return 0;
        }

        palette[i * 3]     = rgba[2]; // R (BMP stores as BGR)
        palette[i * 3 + 1] = rgba[1]; // G
        palette[i * 3 + 2] = rgba[0]; // B
        // rgba[3] is reserved (alpha channel, etc.)
    }

    return 1;
}

// BMP format validation and utility functions

// validate BMP file signature and basic format compatibility
// header: pointer to loaded BMP file header
// info: pointer to loaded BMP information header
// returns: 1 if format is supported, 0 if unsupported or invalid
static int _validate_format(FILE *file, const bmp_header_t *header,
                            const bmp_info_t *info) {
    unsigned long abs_height;
    unsigned long row_stride;
    unsigned long pixel_bytes;
    unsigned long minimum_offset;
    long saved_position;
    long actual_file_size;

    if (!file || !header || !info) {
        LAST_ERROR = "Invalid parameters for format validation";
        return 0;
    }

    if (info->size < sizeof(bmp_info_t)) {
        LAST_ERROR = "Unsupported BMP information header";
        return 0;
    }

    if (info->bits != 8 && info->bits != 4) {
        LAST_ERROR = "Only 4-bit and 8-bit BMP files supported";
        return 0;
    }

    if (info->compression != 0) {
        LAST_ERROR = "Compressed BMP files not supported";
        return 0;
    }

    if (info->planes != 1) {
        LAST_ERROR = "Multi-plane BMP files not supported";
        return 0;
    }

    if (info->width <= 0 || info->width > INT_MAX ||
        info->height == 0 || info->height == LONG_MIN) {
        LAST_ERROR = "BMP dimensions are invalid or not representable";
        return 0;
    }
    abs_height = (info->height < 0)
               ? (unsigned long)(-info->height)
               : (unsigned long)info->height;
    if (abs_height > (unsigned long)INT_MAX) {
        LAST_ERROR = "BMP height exceeds the supported coordinate range";
        return 0;
    }

    if ((info->bits == 4 && info->colors_used > 16UL) ||
        (info->bits == 8 && info->colors_used > 256UL)) {
        LAST_ERROR = "BMP palette entry count exceeds its bit depth";
        return 0;
    }

    if (info->bits == 4) {
        row_stride = ((((unsigned long)info->width + 1UL) / 2UL) + 3UL) & ~3UL;
    } else {
        row_stride = ((unsigned long)info->width + 3UL) & ~3UL;
    }
    if (row_stride == 0 || abs_height > ULONG_MAX / row_stride) {
        LAST_ERROR = "BMP pixel geometry overflows file offsets";
        return 0;
    }
    pixel_bytes = row_stride * abs_height;

    if (info->size > ULONG_MAX - (unsigned long)sizeof(bmp_header_t)) {
        LAST_ERROR = "BMP header size overflows file offsets";
        return 0;
    }
    minimum_offset = (unsigned long)sizeof(bmp_header_t) + info->size;
    if (header->offset < minimum_offset) {
        LAST_ERROR = "BMP pixel offset overlaps header data";
        return 0;
    }

    saved_position = ftell(file);
    if (saved_position < 0 ||
        fseek(file, 0L, SEEK_END) != 0 ||
        (actual_file_size = ftell(file)) < 0 ||
        fseek(file, saved_position, SEEK_SET) != 0) {
        LAST_ERROR = "Failed to determine BMP file size";
        return 0;
    }
    if (header->offset > (unsigned long)actual_file_size ||
        pixel_bytes > (unsigned long)actual_file_size - header->offset) {
        LAST_ERROR = "BMP pixel data extends beyond end of file";
        return 0;
    }

    return 1;
}

// calculate number of colors in BMP palette based on bit depth
// info: pointer to BMP information header
// returns: number of palette entries (16 for 4-bit, 256 for 8-bit)
static unsigned int _get_palette_size(const bmp_info_t *info) {
    if (!info) {
        return 0;
    }

    if (info->bits == 4) {
        return info->colors_used ? info->colors_used : 16;
    } else if (info->bits == 8) {
        return info->colors_used ? info->colors_used : 256;
    }

    return 0;
}

img_t *bmp_load_from_file(const char *filename,
                        int start_x, int start_y,
                        int width, int height) {
    FILE *file;
    img_t *image;
    bmp_header_t bmp_header;
    bmp_info_t bmp_info;
    int abs_height, top_down;

    if (!filename) {
        LAST_ERROR = "Invalid filename parameter";
        return NULL;
    }

    file = fopen(filename, "rb");
    if (!file) {
        LAST_ERROR = "Cannot open BMP file";
        return NULL;
    }

    if (!_read_headers(file, &bmp_header, &bmp_info)) {
        fclose(file);
        return NULL;
    }

    if (!_validate_format(file, &bmp_header, &bmp_info)) {
        fclose(file);
        return NULL;
    }

    // normalize height and orientation (top-down vs bottom-up BMP)
    top_down = (bmp_info.height < 0);
    abs_height = (int)(bmp_info.height < 0 ? -bmp_info.height : bmp_info.height);

    // bounds checking (use normalized dimensions)
    if (start_x < 0) {
        start_x = 0;
    }
    else if (start_x >= bmp_info.width) {
        LAST_ERROR = "Start X is out of bounds";
        fclose(file);
        return NULL;
    }

    if (start_y < 0) {
        start_y = 0;
    }
    else if (start_y >= abs_height) {
        LAST_ERROR = "Start Y is out of bounds";
        fclose(file);
        return NULL;
    }

    // normalize crop size defaults - width/height of negative or 0 means full screen
    if (width <= 0) {
        if (GFX_SCREEN_WIDTH == 0) {
            LAST_ERROR = "Screen width is not initialized";
            fclose(file);
            return NULL;
        }
        width = (int)GFX_SCREEN_WIDTH;
    }
    if (height <= 0) {
        if (GFX_SCREEN_HEIGHT == 0) {
            LAST_ERROR = "Screen height is not initialized";
            fclose(file);
            return NULL;
        }
        height = (int)GFX_SCREEN_HEIGHT;
    }

    // clamp width and height to stay within image bounds
    if ((long)width > bmp_info.width - (long)start_x) {
        width = (int)(bmp_info.width - (long)start_x);
    }
    if (height > abs_height - start_y) {
        height = abs_height - start_y;
    }

    // validate final dimensions
    if (width <= 0 || height <= 0) {
        LAST_ERROR = "Invalid dimensions after crop";
        fclose(file);
        return NULL;
    }

    // allocate image container with palette sized to the BMP bit depth
    if (bmp_info.bits == 4) {
        // always allocate space for full 16-color palette for 4-bit BMPs
        image = img_create(width, height, NULL, 16);
    } else {
        // always allocate space for full 256-color palette for 8-bit BMPs
        image = img_create(width, height, NULL, 256);
    }

    if (!image) {
        LAST_ERROR = "Failed to create image container";
        fclose(file);
        return NULL;
    }

    // set original dimensions
    image->original_width = bmp_info.width;
    image->original_height = abs_height;

    // position to the beginning of the palette for both 4-bit and 8-bit BMPs
    // BMP stores the color table immediately after the info header, whose size can vary (40, 108, 124...)
    {
        long palette_start = (long)sizeof(bmp_header_t) + (long)bmp_info.size;
        long palette_bytes = (long)bmp_header.offset - palette_start;
        unsigned int expected = (bmp_info.bits == 4) ? 16u : 256u;
        unsigned int present = 0;
        unsigned int to_read;

        if (palette_bytes > 0) {
            present = (unsigned int)(palette_bytes / 4); // BGRA entries
        }

        // prefer the actual present size if available; otherwise use colors_used or default
        if (present > 0) {
            to_read = present > expected ? expected : present;
        } else if (bmp_info.colors_used > 0 && bmp_info.colors_used <= expected) {
            to_read = (unsigned int)bmp_info.colors_used;
        } else {
            to_read = expected;
        }

        fseek(file, palette_start, SEEK_SET);

        if (!_read_palette(file, image->palette, to_read)) {
            img_free(image);
            fclose(file);
            return NULL;
        }
        // if fewer than expected entries present, leave remaining entries as zeros
    }

    // crop was already validated against abs_height above

    // Read requested rows in file storage order. Standard bottom-up BMPs are
    // delivered into descending destination rows so contiguous row spans
    // preserve stdio read-ahead instead of seeking per row.
    if (bmp_info.bits == 4) {
        unsigned long row_stride;
        unsigned long row_offset;
        unsigned long file_pos;
        unsigned long dst_index;
        unsigned int first_byte, last_byte, span_width;
        unsigned int byte_index;
        unsigned char *line_buffer;
        unsigned char pix;
        int i, src_x, src_y, dst_x, dst_y, file_row;

        // two pixels share a byte, include both boundary bytes so odd crop
        // origins and widths retain the correct high/low nibble selection
        row_stride = ((((unsigned long)bmp_info.width + 1UL) / 2UL) + 3UL) & ~3UL;
        first_byte = (unsigned int)start_x / 2U;
        last_byte = ((unsigned int)start_x + (unsigned int)width - 1U) / 2U;
        span_width = last_byte - first_byte + 1U;

        line_buffer = (unsigned char *)malloc(span_width);
        if (!line_buffer) {
            LAST_ERROR = "Failed to allocate 4-bit line buffer";
            img_free(image);
            fclose(file);
            return NULL;
        }

        file_pos = 0xFFFFFFFFUL; // force a seek before the first row
        for (i = 0; i < height; i++) {
            dst_y = top_down ? i : (height - 1 - i);
            src_y = start_y + dst_y;
            file_row = top_down ? src_y : (abs_height - 1 - src_y);
            row_offset = bmp_header.offset +
                         (unsigned long)file_row * row_stride +
                         (unsigned long)first_byte;

            if ((i == 0 || row_offset != file_pos) &&
                fseek(file, (long)row_offset, SEEK_SET) != 0) {
                LAST_ERROR = "Failed to seek to 4-bit pixel data";
                free(line_buffer);
                img_free(image);
                fclose(file);
                return NULL;
            }

            if (fread(line_buffer, 1, span_width, file) != span_width) {
                LAST_ERROR = "Failed to read 4-bit pixel data";
                free(line_buffer);
                img_free(image);
                fclose(file);
                return NULL;
            }
            file_pos = row_offset + span_width;

            dst_index = (unsigned long)dst_y * image->width;
            for (dst_x = 0; dst_x < width; dst_x++) {
                src_x = start_x + dst_x;
                byte_index = (unsigned int)(src_x / 2) - first_byte;
                pix = line_buffer[byte_index];
                image->pixels[dst_index + (unsigned int)dst_x] =
                    (src_x & 1) ? (pix & 0x0F) : ((pix >> 4) & 0x0F);
            }
        }

        free(line_buffer);
    } else {
        // 8-bit: one pixel per byte
        unsigned long row_stride;
        unsigned long row_offset;
        unsigned long file_pos;
        unsigned long dst_index;
        unsigned char *line_buffer;
        int i, src_y, dst_x, dst_y, file_row;

        row_stride = ((unsigned long)bmp_info.width + 3UL) & ~3UL;
        line_buffer = (unsigned char *)malloc((unsigned int)width);
        if (!line_buffer) {
            LAST_ERROR = "Failed to allocate line buffer";
            img_free(image);
            fclose(file);
            return NULL;
        }

        file_pos = 0xFFFFFFFFUL; // force a seek before the first row
        for (i = 0; i < height; i++) {
            dst_y = top_down ? i : (height - 1 - i);
            src_y = start_y + dst_y;
            file_row = top_down ? src_y : (abs_height - 1 - src_y);
            row_offset = bmp_header.offset +
                         (unsigned long)file_row * row_stride +
                         (unsigned long)start_x;

            if ((i == 0 || row_offset != file_pos) &&
                fseek(file, (long)row_offset, SEEK_SET) != 0) {
                LAST_ERROR = "Failed to seek to pixel data";
                free(line_buffer);
                img_free(image);
                fclose(file);
                return NULL;
            }

            if (fread(line_buffer, 1, (unsigned int)width, file) != (unsigned int)width) {
                LAST_ERROR = "Failed to read pixel data";
                free(line_buffer);
                img_free(image);
                fclose(file);
                return NULL;
            }
            file_pos = row_offset + (unsigned long)width;

            dst_index = (unsigned long)dst_y * image->width;
            for (dst_x = 0; dst_x < width; dst_x++) {
                image->pixels[dst_index + (unsigned int)dst_x] = line_buffer[dst_x];
            }
        }

        free(line_buffer);
    }

    fclose(file);

    return image;
}

int bmp_probe_file(const char *filename, img_info_t *info) {
    FILE *file;
    bmp_header_t bmp_header;
    bmp_info_t bmp_info;

    if (!filename || !info) {
        LAST_ERROR = "Invalid parameters";
        return 0;
    }

    file = fopen(filename, "rb");
    if (!file) {
        LAST_ERROR = "Cannot open BMP file";
        return 0;
    }

    if (!_read_headers(file, &bmp_header, &bmp_info)) {
        fclose(file);
        return 0;
    }

    if (!_validate_format(file, &bmp_header, &bmp_info)) {
        fclose(file);
        return 0;
    }

    // fill file information (height normalized for top-down BMPs)
    info->width = (unsigned int)bmp_info.width;
    info->height = (unsigned int)(bmp_info.height < 0 ? -bmp_info.height : bmp_info.height);
    info->bits = bmp_info.bits;
    memset(info->palette, 0, sizeof(info->palette));

    // read the color table located immediately after the info header, whose
    // size can vary (40, 108, 124...) - same policy as bmp_load_from_file()
    {
        long palette_start = (long)sizeof(bmp_header_t) + (long)bmp_info.size;
        long palette_bytes = (long)bmp_header.offset - palette_start;
        unsigned int expected = (bmp_info.bits == 4) ? 16u : 256u;
        unsigned int present = 0;
        unsigned int to_read;

        if (palette_bytes > 0) {
            present = (unsigned int)(palette_bytes / 4); // BGRA entries
        }

        // prefer the actual present size if available, otherwise use colors_used or default
        if (present > 0) {
            to_read = present > expected ? expected : present;
        } else if (bmp_info.colors_used > 0 && bmp_info.colors_used <= expected) {
            to_read = (unsigned int)bmp_info.colors_used;
        } else {
            to_read = expected;
        }

        fseek(file, palette_start, SEEK_SET);

        if (!_read_palette(file, info->palette, to_read)) {
            fclose(file);
            return 0;
        }
        info->palette_colors = to_read;
    }

    fclose(file);

    return 1;
}

int bmp_stream_from_file(const char *filename,
                         int start_x, int start_y,
                         int width, int height,
                         img_row_sink_t sink, void *user_data) {
    FILE *file;
    bmp_header_t bmp_header;
    bmp_info_t bmp_info;
    int abs_height, top_down;
    unsigned long file_pos;

    if (!filename || !sink) {
        LAST_ERROR = "Invalid parameters";
        return 0;
    }

    file = fopen(filename, "rb");
    if (!file) {
        LAST_ERROR = "Cannot open BMP file";
        return 0;
    }

    if (!_read_headers(file, &bmp_header, &bmp_info)) {
        fclose(file);
        return 0;
    }

    if (!_validate_format(file, &bmp_header, &bmp_info)) {
        fclose(file);
        return 0;
    }

    // normalize height and orientation (top-down vs bottom-up BMP)
    top_down = (bmp_info.height < 0);
    abs_height = (int)(bmp_info.height < 0 ? -bmp_info.height : bmp_info.height);

    // bounds checking (use normalized dimensions)
    if (start_x < 0) {
        start_x = 0;
    }
    else if (start_x >= bmp_info.width) {
        LAST_ERROR = "Start X is out of bounds";
        fclose(file);
        return 0;
    }

    if (start_y < 0) {
        start_y = 0;
    }
    else if (start_y >= abs_height) {
        LAST_ERROR = "Start Y is out of bounds";
        fclose(file);
        return 0;
    }

    // normalize crop size defaults - width/height of negative or 0 means
    // the full image (streaming has no in-memory container to protect)
    if (width <= 0) width = (int)bmp_info.width;
    if (height <= 0) height = abs_height;

    // clamp width and height to stay within image bounds
    if ((long)width > bmp_info.width - (long)start_x) {
        width = (int)(bmp_info.width - (long)start_x);
    }
    if (height > abs_height - start_y) {
        height = abs_height - start_y;
    }

    // validate final dimensions
    if (width <= 0 || height <= 0) {
        LAST_ERROR = "Invalid dimensions after crop";
        fclose(file);
        return 0;
    }

    file_pos = 0xFFFFFFFFUL; // force a seek before the first row

    // rows are visited in file storage order (bottom-up BMPs stream with
    // descending y) so full-width crops read strictly sequentially, skipping
    // the per-row fseek which would discard the stdio read-ahead buffer
    if (bmp_info.bits == 4) {
        unsigned long row_stride;
        unsigned long row_offset;
        unsigned int first_byte, last_byte, span_width;
        unsigned int byte_index;
        unsigned char *line_buffer;
        unsigned char *row_buffer;
        unsigned char pix;
        int i, src_x, src_y, dst_x, dst_y, file_row;

        // two pixels share a byte, include both boundary bytes so odd crop
        // origins and widths retain the correct high/low nibble selection
        row_stride = ((((unsigned long)bmp_info.width + 1UL) / 2UL) + 3UL) & ~3UL;
        first_byte = (unsigned int)start_x / 2U;
        last_byte = ((unsigned int)start_x + (unsigned int)width - 1U) / 2U;
        span_width = last_byte - first_byte + 1U;

        line_buffer = (unsigned char *)malloc(span_width);
        row_buffer = (unsigned char *)malloc((unsigned int)width);
        if (!line_buffer || !row_buffer) {
            LAST_ERROR = "Failed to allocate 4-bit line buffer";
            if (line_buffer) free(line_buffer);
            if (row_buffer) free(row_buffer);
            fclose(file);
            return 0;
        }

        for (i = 0; i < height; i++) {
            dst_y = top_down ? i : (height - 1 - i);
            src_y = start_y + dst_y;
            file_row = top_down ? src_y : (abs_height - 1 - src_y);
            row_offset = bmp_header.offset +
                         (unsigned long)file_row * row_stride +
                         (unsigned long)first_byte;

            if (row_offset != file_pos &&
                fseek(file, (long)row_offset, SEEK_SET) != 0) {
                LAST_ERROR = "Failed to seek to 4-bit pixel data";
                free(row_buffer);
                free(line_buffer);
                fclose(file);
                return 0;
            }

            if (fread(line_buffer, 1, span_width, file) != span_width) {
                LAST_ERROR = "Failed to read 4-bit pixel data";
                free(row_buffer);
                free(line_buffer);
                fclose(file);
                return 0;
            }
            file_pos = row_offset + span_width;

            // unpack nibbles into a 1-byte-per-pixel row for the sink
            for (dst_x = 0; dst_x < width; dst_x++) {
                src_x = start_x + dst_x;
                byte_index = (unsigned int)(src_x / 2) - first_byte;
                pix = line_buffer[byte_index];
                row_buffer[dst_x] = (src_x & 1) ? (pix & 0x0F) : ((pix >> 4) & 0x0F);
            }

            // the sink reports its own failure reason through LAST_ERROR
            if (!sink(user_data, (unsigned int)dst_y, row_buffer, (unsigned int)width)) {
                free(row_buffer);
                free(line_buffer);
                fclose(file);
                return 0;
            }
        }

        free(row_buffer);
        free(line_buffer);
    } else {
        // 8-bit: one pixel per byte
        unsigned long row_stride;
        unsigned long row_offset;
        unsigned char *line_buffer;
        int i, src_y, dst_y, file_row;

        row_stride = ((unsigned long)bmp_info.width + 3UL) & ~3UL;
        line_buffer = (unsigned char *)malloc((unsigned int)width);
        if (!line_buffer) {
            LAST_ERROR = "Failed to allocate line buffer";
            fclose(file);
            return 0;
        }

        for (i = 0; i < height; i++) {
            dst_y = top_down ? i : (height - 1 - i);
            src_y = start_y + dst_y;
            file_row = top_down ? src_y : (abs_height - 1 - src_y);
            row_offset = bmp_header.offset +
                         (unsigned long)file_row * row_stride +
                         (unsigned long)start_x;

            if (row_offset != file_pos &&
                fseek(file, (long)row_offset, SEEK_SET) != 0) {
                LAST_ERROR = "Failed to seek to pixel data";
                free(line_buffer);
                fclose(file);
                return 0;
            }

            if (fread(line_buffer, 1, (unsigned int)width, file) != (unsigned int)width) {
                LAST_ERROR = "Failed to read pixel data";
                free(line_buffer);
                fclose(file);
                return 0;
            }
            file_pos = row_offset + (unsigned long)width;

            // the sink reports its own failure reason through LAST_ERROR
            if (!sink(user_data, (unsigned int)dst_y, line_buffer, (unsigned int)width)) {
                free(line_buffer);
                fclose(file);
                return 0;
            }
        }

        free(line_buffer);
    }

    fclose(file);

    return 1;
}
