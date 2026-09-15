#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <mem.h>

#include "cmn.h"
#include "gif.h"

// internal GIF file format structures
// packed to ensure exact byte layout matches file format specification
#pragma pack(push, 1)

// GIF header - 6 bytes total
typedef struct {
    char sig[3];    // "GIF" signature
    char ver[3];    // version: "87a" or "89a"
} _gif_hdr_t;

// logical screen descriptor - 7 bytes total
typedef struct {
    unsigned short w;       // screen width in pixels
    unsigned short h;       // screen height in pixels
    unsigned char flags;    // packed flags byte
    unsigned char bg;       // background color index
    unsigned char aspect;   // pixel aspect ratio
} _gif_lsd_t;

// image descriptor - 10 bytes total (including separator)
typedef struct {
    unsigned short left;    // x position of image on logical screen
    unsigned short top;     // y position of image on logical screen
    unsigned short w;       // image width in pixels
    unsigned short h;       // image height in pixels
    unsigned char flags;    // packed flags (local color table, interlace, etc.)
} _gif_imgd_t;

#pragma pack(pop)

// block type markers used to recognize parts of the GIF file stream
#define _GIF_SEP   0x2C    // image separator - marks start of image data
#define _GIF_EXT   0x21    // extension introducer - marks start of extension block
#define _GIF_EOF   0x3B    // trailer - marks end of GIF file
#define _GIF_GCE   0xF9    // graphic control extension label (not used in this implementation)

// reads 16-bit little-endian value from two byte array
// GIF stores multi-byte values in little-endian order
static unsigned short _rd16le(const unsigned char b[2]) {
    return (unsigned short)(b[0] | ((unsigned short)b[1] << 8));
}

// calculates color table size from flags byte
// bit 7: color table present flag
// bits 0-2: size bits (actual size is 2^(size+1))
static unsigned int _ct_count(unsigned char flags) {
    if (flags & 0x80) {
        return 1U << ((flags & 0x07) + 1);
    }
    return 0U;
}

// reads color palette from file
// each color is 3 bytes (R, G, B) with values 0-255
// no conversion is done here - that's handled by the graphics layer
static int _read_palette(FILE *f, unsigned char *dst, unsigned int n) {
    unsigned int i;
    unsigned char rgb[3];

    for (i = 0; i < n; i++) {
        if (fread(rgb, 1, 3, f) != 3) {
            return 0;
        }
        dst[i * 3]     = rgb[0];    // red
        dst[i * 3 + 1] = rgb[1];    // green
        dst[i * 3 + 2] = rgb[2];    // blue
    }
    return 1;
}

// skips over data sub-blocks in GIF stream
// sub-blocks have format: [size byte][data bytes]...[size byte][data bytes][0]
// used to skip extension data we don't need
static int _skip_subblocks(FILE *f) {
    unsigned char n;

    do {
        if (fread(&n, 1, 1, f) != 1) {
            return 0;
        }
        if (n > 0) {
            if (fseek(f, n, SEEK_CUR) != 0) {
                return 0;
            }
        }
    } while (n > 0);

    return 1;
}

// streaming sub-block bit reader for LZW decompression
// GIF stores compressed data in sub-blocks with packed bits (as it appears in the file)
typedef struct {
    FILE *f;                // file handle positioned at sub-block data
    unsigned char blk[255]; // buffered sub-block data
    unsigned char blk_rem;  // bytes remaining in current buffered sub-block
    unsigned char blk_pos;  // current read position within the sub-block
    unsigned long bitbuf;   // bit accumulator (LSB-first packing)
    unsigned char bitcnt;   // valid bits in accumulator
    int at_eod;             // reached end-of-data marker (zero-length sub-block)
} _sbstream_t;

// initializes sub-block stream reader
static void _sb_init(_sbstream_t *s, FILE *f) {
    s->f = f;
    s->blk_rem = 0;
    s->blk_pos = 0;
    s->bitbuf = 0UL;
    s->bitcnt = 0;
    s->at_eod = 0;
}

// Reads next byte from sub-block stream.
// Buffers entire sub-blocks to reduce per-byte DOS INT 21h overhead.
static int _sb_next_byte(_sbstream_t *s, unsigned char *out) {
    if (s->at_eod) {
        return 0;
    }

    if (s->blk_rem == 0) {
        unsigned char n;
        if (fread(&n, 1, 1, s->f) != 1) {
            return 0;
        }
        if (n == 0) {
            s->at_eod = 1;
            return 0;
        }
        if (fread(s->blk, 1, n, s->f) != n) {
            return 0;
        }
        s->blk_rem = n;
        s->blk_pos = 0;
    }

    *out = s->blk[s->blk_pos++];
    s->blk_rem--;
    return 1;
}

// extracts variable-width LZW code from bit stream
// GIF packs codes LSB-first with no padding between codes
static int _sb_read_code(_sbstream_t *s, unsigned char code_size, unsigned int *code_out) {
    // accumulate bits until we have enough
    while (s->bitcnt < code_size) {
        unsigned char b;
        if (!_sb_next_byte(s, &b)) {
            return 0;
        }
        s->bitbuf |= ((unsigned long)b) << s->bitcnt;
        s->bitcnt += 8;
    }

    // extract code from low bits
    *code_out = (unsigned int)(s->bitbuf & ((1UL << code_size) - 1UL));

    // remove used bits
    s->bitbuf >>= code_size;
    s->bitcnt -= code_size;

    return 1;
}

// LZW decode, emitting only pixels within a window (crop) one row at a time
// through an img_row_sink_t callback (row buffer is wnd_w pixels wide)
// avoids allocating a full image buffer by outputting only the requested rectangle
typedef struct {
    unsigned short prefix;  // previous string's code (0xFFFF = none)
    unsigned char suffix;   // byte to append to previous string
} _lzw_ent_t;

// non-interlaced LZW decoder with integrated cropping
// decodes compressed image data and delivers each completed crop-window row
// through the sink - this avoids allocating memory for the full image
static int _lzw_decode_non_interlaced(_sbstream_t *sb,
                                      unsigned char min_code_bits,
                                      unsigned int img_w,
                                      unsigned int img_h,
                                      unsigned int wnd_x,
                                      unsigned int wnd_y,
                                      unsigned int wnd_w,
                                      unsigned int wnd_h,
                                      unsigned char *row_buf,
                                      img_row_sink_t sink,
                                      void *user_data)
{
    // static tables minimize stack usage on 16-bit systems
    static _lzw_ent_t table[4096];      // LZW dictionary
    static unsigned char stack[4096];   // decoding stack

    unsigned int clear_code, end_code;
    unsigned int code_size, next_code, max_code_for_size;
    unsigned int old_code = 0xFFFFU;   // sentinel for "no previous code"
    unsigned char first_char = 0;

    // current position in source image
    unsigned int x = 0, y = 0;

    // precompute crop window bounds
    unsigned int wx0 = wnd_x;
    unsigned int wy0 = wnd_y;
    unsigned int wx1 = wnd_x + wnd_w;
    unsigned int wy1 = wnd_y + wnd_h;

    // clamp window to image bounds
    if (wx1 > img_w) wx1 = img_w;
    if (wy1 > img_h) wy1 = img_h;

    // validate and clamp minimum code size
    if (min_code_bits < 2) min_code_bits = 2;
    if (min_code_bits > 8) min_code_bits = 8;

    // initialize LZW parameters per GIF spec
    clear_code = 1U << min_code_bits;
    end_code = clear_code + 1U;
    next_code = end_code + 1U;
    code_size = (unsigned int)min_code_bits + 1U;
    max_code_for_size = (1U << code_size);

    // initialize dictionary with single-byte strings
    {
        unsigned int i;
        for (i = 0; i < clear_code; i++) {
            table[i].prefix = 0xFFFF;
            table[i].suffix = (unsigned char)i;
        }
    }

    // main decompression loop
    for (;;) {
        unsigned int code;

        // read next code from stream
        if (!_sb_read_code(sb, (unsigned char)code_size, &code)) {
            LAST_ERROR = "Unexpected end of LZW stream";
            return 0;
        }

        // handle clear code - reset dictionary
        if (code == clear_code) {
            unsigned int i;

            code_size = (unsigned int)min_code_bits + 1U;
            next_code = end_code + 1U;
            max_code_for_size = (1U << code_size);
            old_code = 0xFFFFU;

            for (i = 0; i < clear_code; i++) {
                table[i].prefix = 0xFFFF;
                table[i].suffix = (unsigned char)i;
            }
            continue;
        }

        // handle end code - stop decoding
        if (code == end_code) {
            if (y < img_h || x != 0) {
                LAST_ERROR = "LZW end code before image was complete";
                return 0;
            }
            break;
        }

        // handle first code after clear
        if (old_code == 0xFFFFU) {
            unsigned char ch;

            if (code >= clear_code) {
                LAST_ERROR = "Invalid first LZW code";
                return 0;
            }

            ch = (unsigned char)code;
            first_char = ch;
            old_code = code;

            // output pixel if within crop window
            if (y >= wy0 && y < wy1 && x >= wx0 && x < wx1) {
                row_buf[x - wx0] = ch;
            }

            // advance to next pixel
            x++;
            if (x >= img_w) {
                // full source row finished - deliver it if inside the window
                if (y >= wy0 && y < wy1 &&
                    !sink(user_data, y - wy0, row_buf, wnd_w)) {
                    return 0;
                }
                x = 0;
                y++;
                if (y >= img_h) {
                    break;
                }
            }
            continue;
        }

        // decode string for current code
        {
            unsigned char *sp = stack;
            unsigned int in_code = code;

            // handle special case: code not yet in dictionary
            // this is the "KwKwK" problem described in GIF spec
            if (code > next_code || code >= 4096) {
                LAST_ERROR = "LZW code exceeds the next dictionary entry";
                return 0;
            }
            if (code == next_code) {
                *sp++ = first_char;
                code = old_code;
            }

            // trace back through dictionary to build string
            {
                int walk_limit = 4096;
                while (code >= clear_code) {
                    if (code >= 4096 || --walk_limit == 0) {
                        LAST_ERROR = "LZW code out of range";
                        return 0;
                    }
                    *sp++ = table[code].suffix;
                    code = table[code].prefix;
                }
            }

            // code now contains the first character
            {
                unsigned char ch = (unsigned char)code;
                *sp++ = ch;
                first_char = ch;

                // output string in reverse order (stack is LIFO)
                while (sp != stack) {
                    unsigned char outc = *--sp;

                    // output pixel if within crop window
                    if (y >= wy0 && y < wy1 && x >= wx0 && x < wx1) {
                        row_buf[x - wx0] = outc;
                    }

                    // advance to next pixel
                    x++;
                    if (x >= img_w) {
                        // full source row finished - deliver it if inside the window
                        if (y >= wy0 && y < wy1 &&
                            !sink(user_data, y - wy0, row_buf, wnd_w)) {
                            return 0;
                        }
                        x = 0;
                        y++;
                        if (y >= img_h) {
                            break;
                        }
                    }
                }

                if (y >= img_h) {
                    if (sp != stack) {
                        LAST_ERROR = "LZW stream contains excess image pixels";
                        return 0;
                    }
                    break;
                }

                // add new string to dictionary
                if (next_code < 4096) {
                    table[next_code].prefix = (unsigned short)old_code;
                    table[next_code].suffix = ch;
                    next_code++;

                    // increase code size when dictionary fills current size
                    if (next_code == max_code_for_size && code_size < 12) {
                        code_size++;
                        max_code_for_size <<= 1;
                    }
                }

                old_code = in_code;
            }
        }

        if (y >= img_h) {
            break;
        }
    }

    if (y < img_h || x != 0) {
        LAST_ERROR = "Incomplete GIF image data";
        return 0;
    }
    return 1;
}

// maps virtual row index to physical row for interlaced images
// interlaced GIFs are stored in 4 passes:
// pass 0: rows 0, 8, 16, 24, ...
// pass 1: rows 4, 12, 20, 28, ...
// pass 2: rows 2, 6, 10, 14, ...
// pass 3: rows 1, 3, 5, 7, ...
static unsigned int _map_interlace_row(unsigned int virt_y, unsigned int img_h) {
    static unsigned char start[4] = {0, 4, 2, 1};
    static unsigned char step[4]  = {8, 8, 4, 2};

    unsigned int p;
    unsigned int left = virt_y;

    // find which pass and row within that pass
    for (p = 0; p < 4; p++) {
        unsigned int s = start[p];
        unsigned int st = step[p];
        unsigned int cnt;

        if (s >= img_h) {
            continue;
        }

        // how many rows in this pass?
        cnt = (img_h - s + st - 1) / st;

        if (left < cnt) {
            // found the pass - calculate physical row
            return (unsigned int)(s + left * st);
        }

        left -= cnt;
    }

    return img_h; // shouldn't happen - indicates bug
}

// interlaced LZW decoder with integrated cropping
// similar to non-interlaced but maps virtual rows to physical rows,
// so delivered rows follow the four interlace passes rather than ascending y
static int _lzw_decode_interlaced(_sbstream_t *sb,
                                  unsigned char min_code_bits,
                                  unsigned int img_w,
                                  unsigned int img_h,
                                  unsigned int wnd_x,
                                  unsigned int wnd_y,
                                  unsigned int wnd_w,
                                  unsigned int wnd_h,
                                  unsigned char *row_buf,
                                  img_row_sink_t sink,
                                  void *user_data)
{
    // static tables minimize stack usage
    static _lzw_ent_t table[4096];
    static unsigned char stack[4096];

    unsigned int clear_code, end_code;
    unsigned int code_size, next_code, max_code_for_size;
    unsigned int old_code = 0xFFFFU;
    unsigned char first_char = 0;

    // current position in source image
    unsigned int x = 0;         // column
    unsigned int virt_y = 0;    // virtual row (sequential)
    unsigned int real_y = 0;    // physical row (after interlace mapping)
    unsigned int mapped_virt_y = 0xFFFFU;

    // precompute crop window bounds
    unsigned int wx0 = wnd_x;
    unsigned int wy0 = wnd_y;
    unsigned int wx1 = wnd_x + wnd_w;
    unsigned int wy1 = wnd_y + wnd_h;

    if (wx1 > img_w) wx1 = img_w;
    if (wy1 > img_h) wy1 = img_h;

    // validate minimum code size
    if (min_code_bits < 2) min_code_bits = 2;
    if (min_code_bits > 8) min_code_bits = 8;

    // initialize LZW parameters
    clear_code = 1U << min_code_bits;
    end_code = clear_code + 1U;
    next_code = end_code + 1U;
    code_size = (unsigned int)min_code_bits + 1U;
    max_code_for_size = (1U << code_size);

    // initialize dictionary
    {
        unsigned int i;
        for (i = 0; i < clear_code; i++) {
            table[i].prefix = 0xFFFF;
            table[i].suffix = (unsigned char)i;
        }
    }

    // main decompression loop
    for (;;) {
        unsigned int code;

        if (!_sb_read_code(sb, (unsigned char)code_size, &code)) {
            LAST_ERROR = "Unexpected end of LZW stream";
            return 0;
        }

        // handle clear code
        if (code == clear_code) {
            unsigned int i;

            code_size = (unsigned int)min_code_bits + 1U;
            next_code = end_code + 1U;
            max_code_for_size = (1U << code_size);
            old_code = 0xFFFFU;

            for (i = 0; i < clear_code; i++) {
                table[i].prefix = 0xFFFF;
                table[i].suffix = (unsigned char)i;
            }
            continue;
        }

        if (code == end_code) {
            if (virt_y < img_h || x != 0) {
                LAST_ERROR = "LZW end code before interlaced image was complete";
                return 0;
            }
            break;
        }

        // handle first code after clear
        if (old_code == 0xFFFFU) {
            unsigned char ch;

            if (code >= clear_code) {
                LAST_ERROR = "Invalid first LZW code";
                return 0;
            }

            ch = (unsigned char)code;
            first_char = ch;
            old_code = code;

            // map virtual row to physical row only when the row changes
            if (virt_y != mapped_virt_y) {
                real_y = _map_interlace_row(virt_y, img_h);
                if (real_y >= img_h) {
                    LAST_ERROR = "Invalid GIF interlace row";
                    return 0;
                }
                mapped_virt_y = virt_y;
            }

            // output if within window
            if (real_y < img_h && real_y >= wy0 && real_y < wy1 &&
                x >= wx0 && x < wx1) {
                row_buf[x - wx0] = ch;
            }

            // advance position
            x++;
            if (x >= img_w) {
                // full source row finished - deliver it if inside the window
                if (real_y >= wy0 && real_y < wy1 &&
                    !sink(user_data, real_y - wy0, row_buf, wnd_w)) {
                    return 0;
                }
                x = 0;
                virt_y++;
                if (virt_y >= img_h) {
                    break;
                }
            }
            continue;
        }

        // decode string
        {
            unsigned char *sp = stack;
            unsigned int in_code = code;

            // handle KwKwK case
            if (code > next_code || code >= 4096) {
                LAST_ERROR = "LZW code exceeds the next dictionary entry";
                return 0;
            }
            if (code == next_code) {
                *sp++ = first_char;
                code = old_code;
            }

            // build string on stack
            {
                int walk_limit = 4096;
                while (code >= clear_code) {
                    if (code >= 4096 || --walk_limit == 0) {
                        LAST_ERROR = "LZW code out of range";
                        return 0;
                    }
                    *sp++ = table[code].suffix;
                    code = table[code].prefix;
                }
            }

            {
                unsigned char ch = (unsigned char)code;
                *sp++ = ch;
                first_char = ch;

                // output string
                while (sp != stack) {
                    unsigned char outc = *--sp;

                    // map virtual row to physical row only when the row changes
                    if (virt_y != mapped_virt_y) {
                        real_y = _map_interlace_row(virt_y, img_h);
                        if (real_y >= img_h) {
                            LAST_ERROR = "Invalid GIF interlace row";
                            return 0;
                        }
                        mapped_virt_y = virt_y;
                    }

                    // output if within window
                    if (real_y < img_h && real_y >= wy0 && real_y < wy1 &&
                        x >= wx0 && x < wx1) {
                        row_buf[x - wx0] = outc;
                    }

                    // advance position
                    x++;
                    if (x >= img_w) {
                        // full source row finished - deliver it if inside the window
                        if (real_y >= wy0 && real_y < wy1 &&
                            !sink(user_data, real_y - wy0, row_buf, wnd_w)) {
                            return 0;
                        }
                        x = 0;
                        virt_y++;
                        if (virt_y >= img_h) {
                            break;
                        }
                    }
                }

                if (virt_y >= img_h) {
                    if (sp != stack) {
                        LAST_ERROR = "Interlaced LZW stream contains excess image pixels";
                        return 0;
                    }
                    break;
                }

                // add to dictionary
                if (next_code < 4096) {
                    table[next_code].prefix = (unsigned short)old_code;
                    table[next_code].suffix = ch;
                    next_code++;

                    if (next_code == max_code_for_size && code_size < 12) {
                        code_size++;
                        max_code_for_size <<= 1;
                    }
                }

                old_code = in_code;
            }
        }

        if (virt_y >= img_h) {
            break;
        }
    }

    if (virt_y < img_h || x != 0) {
        LAST_ERROR = "Incomplete interlaced GIF image data";
        return 0;
    }
    return 1;
}

// copies one decoded crop-window row into an img_t container
// bridges gif_load_from_file() onto the row-streaming decoders
static int _copy_row_to_image(void *user_data, unsigned int y,
                              const unsigned char *row, unsigned int width) {
    img_t *img = (img_t *)user_data;
    unsigned char huge *dst = img->pixels + (unsigned long)y * (unsigned long)width;

    _fmemcpy(dst, (const void far *)row, width);

    return 1;
}

// main entry point - loads first image from GIF file
img_t *gif_load_from_file(const char *filename,
                          int start_x, int start_y,
                          int width, int height)
{
    FILE *f;
    _gif_hdr_t hdr;
    unsigned char b[7];
    _gif_lsd_t lsd;
    unsigned char gpal[256 * 3];
    int have_gct = 0;
    unsigned int gct_sz = 0;

    // validate input
    if (!filename) {
        LAST_ERROR = "Invalid filename";
        return NULL;
    }

    // open file in binary mode
    f = fopen(filename, "rb");
    if (!f) {
        LAST_ERROR = "Cannot open GIF file";
        return NULL;
    }

    // read and validate GIF header
    if (fread(hdr.sig, 1, 3, f) != 3 || fread(hdr.ver, 1, 3, f) != 3) {
        LAST_ERROR = "Failed to read header";
        fclose(f);
        return NULL;
    }

    if (memcmp(hdr.sig, "GIF", 3) != 0) {
        LAST_ERROR = "Invalid signature";
        fclose(f);
        return NULL;
    }

    if (memcmp(hdr.ver, "87a", 3) != 0 && memcmp(hdr.ver, "89a", 3) != 0) {
        LAST_ERROR = "Unsupported GIF version";
        fclose(f);
        return NULL;
    }

    // read logical screen descriptor
    if (fread(b, 1, 7, f) != 7) {
        LAST_ERROR = "Failed to read screen descriptor";
        fclose(f);
        return NULL;
    }

    lsd.w = _rd16le(&b[0]);
    lsd.h = _rd16le(&b[2]);
    lsd.flags = b[4];
    lsd.bg = b[5];
    lsd.aspect = b[6];

    if (lsd.w == 0 || lsd.h == 0) {
        LAST_ERROR = "Invalid logical screen size";
        fclose(f);
        return NULL;
    }

    // read global color table if present
    gct_sz = _ct_count(lsd.flags);
    if (lsd.flags & 0x80) {
        if (!_read_palette(f, gpal, gct_sz)) {
            LAST_ERROR = "Failed to read global palette";
            fclose(f);
            return NULL;
        }
        have_gct = 1;
    }

    // scan stream for first image
    // skip over any extensions until we find an image separator
    for (;;) {
        int c = fgetc(f);

        if (c == EOF) {
            LAST_ERROR = "No image found";
            fclose(f);
            return NULL;
        }

        if ((unsigned char)c == _GIF_SEP) {
            // found image separator
            break;
        }
        else if ((unsigned char)c == _GIF_EOF) {
            // end of file marker
            LAST_ERROR = "No image found";
            fclose(f);
            return NULL;
        }
        else if ((unsigned char)c == _GIF_EXT) {
            // extension block - skip it
            if (fread(&b[0], 1, 1, f) != 1) {
                LAST_ERROR = "Bad extension";
                fclose(f);
                return NULL;
            }

            if (!_skip_subblocks(f)) {
                LAST_ERROR = "Bad extension data";
                fclose(f);
                return NULL;
            }
        }
        else {
            // unexpected byte in stream
            LAST_ERROR = "Invalid block";
            fclose(f);
            return NULL;
        }
    }

    // process image descriptor and data
    {
        unsigned char ibuf[9];
        _gif_imgd_t id;
        unsigned char iflags;
        img_t *img;

        // read image descriptor
        if (fread(ibuf, 1, 9, f) != 9) {
            LAST_ERROR = "Failed to read image descriptor";
            fclose(f);
            return NULL;
        }

        // parse descriptor fields
        id.left = _rd16le(&ibuf[0]);
        id.top = _rd16le(&ibuf[2]);
        id.w = _rd16le(&ibuf[4]);
        id.h = _rd16le(&ibuf[6]);
        iflags = ibuf[8];
        id.flags = iflags;

        if (id.w == 0 || id.h == 0) {
            LAST_ERROR = "Invalid image size";
            fclose(f);
            return NULL;
        }

        // normalize crop parameters
        if (start_x < 0) start_x = 0;
        if (start_y < 0) start_y = 0;

        if ((unsigned)start_x >= id.w || (unsigned)start_y >= id.h) {
            LAST_ERROR = "Start out of bounds";
            fclose(f);
            return NULL;
        }

        // normalize crop size defaults - width/height of negative or 0 means full screen
        if (width <= 0) {
            if (GFX_SCREEN_WIDTH == 0) {
                LAST_ERROR = "Screen width is not initialized";
                fclose(f);
                return NULL;
            }
            width = (int)GFX_SCREEN_WIDTH;
        }
        if (height <= 0) {
            if (GFX_SCREEN_HEIGHT == 0) {
                LAST_ERROR = "Screen height is not initialized";
                fclose(f);
                return NULL;
            }
            height = (int)GFX_SCREEN_HEIGHT;
        }

        // clamp to image bounds
        if ((long)start_x + width > (long)id.w) width = id.w - start_x;
        if ((long)start_y + height > (long)id.h) height = id.h - start_y;

        // validate final dimensions
        if (width <= 0 || height <= 0) {
            LAST_ERROR = "Invalid dimensions after crop";
            fclose(f);
            return NULL;
        }

        // allocate output image with cropped dimensions
        img = img_create((unsigned int)width, (unsigned int)height, NULL, 256);
        if (!img) {
            LAST_ERROR = "Out of memory (img)";
            fclose(f);
            return NULL;
        }

        // remember original dimensions for caller
        img->original_width = id.w;
        img->original_height = id.h;

        // set up color palette
        // local palette takes precedence over global
        if (iflags & 0x80) {
            // image has local color table
            unsigned int lct_sz = _ct_count(iflags);

            if (!_read_palette(f, img->palette, lct_sz)) {
                img_free(img);
                fclose(f);
                LAST_ERROR = "Failed to read local palette";
                return NULL;
            }

            img->palette_size = lct_sz * 3;
        }
        else if (have_gct) {
            // use global color table
            unsigned int copy = gct_sz;
            if (copy > 256) copy = 256;

            memcpy(img->palette, gpal, copy * 3);
            img->palette_size = copy * 3;
        }

        // decode compressed image data
        {
            _sbstream_t sb;
            unsigned char min_code_bits;
            unsigned char *row_buf;

            // read LZW minimum code size
            if (fread(&min_code_bits, 1, 1, f) != 1) {
                img_free(img);
                fclose(f);
                LAST_ERROR = "Failed to read LZW size";
                return NULL;
            }

            // single-row staging buffer shared with the streaming decoders
            row_buf = (unsigned char *)malloc((unsigned int)width);
            if (!row_buf) {
                img_free(img);
                fclose(f);
                LAST_ERROR = "Out of memory (row)";
                return NULL;
            }

            // initialize sub-block stream reader
            _sb_init(&sb, f);

            // decode image data
            // route to interlaced or non-interlaced decoder based on interlace flag
            {
                int ok;

                if (iflags & 0x40) {
                    // interlaced image
                    ok = _lzw_decode_interlaced(&sb, min_code_bits, id.w, id.h,
                                                 (unsigned int)start_x, (unsigned int)start_y,
                                                 (unsigned int)width, (unsigned int)height,
                                                 row_buf, _copy_row_to_image, img);
                }
                else {
                    // non-interlaced image
                    ok = _lzw_decode_non_interlaced(&sb, min_code_bits, id.w, id.h,
                                                     (unsigned int)start_x, (unsigned int)start_y,
                                                     (unsigned int)width, (unsigned int)height,
                                                     row_buf, _copy_row_to_image, img);
                }

                free(row_buf);

                if (!ok) {
                    img_free(img);
                    fclose(f);
                    return NULL;
                }
            }
        }

        // success - clean up and return
        fclose(f);
        return img;
    }
}

// shared front-end for probing and streaming: opens the file, validates the
// headers, resolves the effective palette (local table takes precedence over
// global) and positions the stream at the first image's LZW code size byte
// palette may be NULL when the caller only needs the color tables skipped
// returns the open file handle, or NULL on failure
static FILE *_gif_open_first_image(const char *filename, _gif_imgd_t *id,
                                   unsigned char *palette,
                                   unsigned int *palette_colors) {
    FILE *f;
    _gif_hdr_t hdr;
    unsigned char b[9];
    _gif_lsd_t lsd;
    int have_gct = 0;
    unsigned int gct_sz = 0;

    // open file in binary mode
    f = fopen(filename, "rb");
    if (!f) {
        LAST_ERROR = "Cannot open GIF file";
        return NULL;
    }

    // read and validate GIF header
    if (fread(hdr.sig, 1, 3, f) != 3 || fread(hdr.ver, 1, 3, f) != 3) {
        LAST_ERROR = "Failed to read header";
        fclose(f);
        return NULL;
    }

    if (memcmp(hdr.sig, "GIF", 3) != 0) {
        LAST_ERROR = "Invalid signature";
        fclose(f);
        return NULL;
    }

    if (memcmp(hdr.ver, "87a", 3) != 0 && memcmp(hdr.ver, "89a", 3) != 0) {
        LAST_ERROR = "Unsupported GIF version";
        fclose(f);
        return NULL;
    }

    // read logical screen descriptor
    if (fread(b, 1, 7, f) != 7) {
        LAST_ERROR = "Failed to read screen descriptor";
        fclose(f);
        return NULL;
    }

    lsd.w = _rd16le(&b[0]);
    lsd.h = _rd16le(&b[2]);
    lsd.flags = b[4];
    lsd.bg = b[5];
    lsd.aspect = b[6];

    if (lsd.w == 0 || lsd.h == 0) {
        LAST_ERROR = "Invalid logical screen size";
        fclose(f);
        return NULL;
    }

    // read (or skip) global color table if present
    gct_sz = _ct_count(lsd.flags);
    if (lsd.flags & 0x80) {
        if (palette) {
            if (!_read_palette(f, palette, gct_sz)) {
                LAST_ERROR = "Failed to read global palette";
                fclose(f);
                return NULL;
            }
        } else if (fseek(f, (long)gct_sz * 3L, SEEK_CUR) != 0) {
            LAST_ERROR = "Failed to skip global palette";
            fclose(f);
            return NULL;
        }
        have_gct = 1;
    }

    // scan stream for first image
    // skip over any extensions until we find an image separator
    for (;;) {
        int c = fgetc(f);

        if (c == EOF) {
            LAST_ERROR = "No image found";
            fclose(f);
            return NULL;
        }

        if ((unsigned char)c == _GIF_SEP) {
            // found image separator
            break;
        }
        else if ((unsigned char)c == _GIF_EOF) {
            // end of file marker
            LAST_ERROR = "No image found";
            fclose(f);
            return NULL;
        }
        else if ((unsigned char)c == _GIF_EXT) {
            // extension block - skip it
            if (fread(&b[0], 1, 1, f) != 1) {
                LAST_ERROR = "Bad extension";
                fclose(f);
                return NULL;
            }

            if (!_skip_subblocks(f)) {
                LAST_ERROR = "Bad extension data";
                fclose(f);
                return NULL;
            }
        }
        else {
            // unexpected byte in stream
            LAST_ERROR = "Invalid block";
            fclose(f);
            return NULL;
        }
    }

    // read image descriptor
    if (fread(b, 1, 9, f) != 9) {
        LAST_ERROR = "Failed to read image descriptor";
        fclose(f);
        return NULL;
    }

    // parse descriptor fields
    id->left = _rd16le(&b[0]);
    id->top = _rd16le(&b[2]);
    id->w = _rd16le(&b[4]);
    id->h = _rd16le(&b[6]);
    id->flags = b[8];

    if (id->w == 0 || id->h == 0) {
        LAST_ERROR = "Invalid image size";
        fclose(f);
        return NULL;
    }

    // read (or skip) local color table - takes precedence over global
    if (id->flags & 0x80) {
        unsigned int lct_sz = _ct_count(id->flags);

        if (palette) {
            // discard any global entries so unused slots stay zeroed
            memset(palette, 0, 768);
            if (!_read_palette(f, palette, lct_sz)) {
                LAST_ERROR = "Failed to read local palette";
                fclose(f);
                return NULL;
            }
        } else if (fseek(f, (long)lct_sz * 3L, SEEK_CUR) != 0) {
            LAST_ERROR = "Failed to skip local palette";
            fclose(f);
            return NULL;
        }

        if (palette_colors) *palette_colors = lct_sz;
    } else if (have_gct) {
        if (palette_colors) *palette_colors = (gct_sz > 256) ? 256 : gct_sz;
    } else {
        if (palette_colors) *palette_colors = 0;
    }

    return f;
}

int gif_probe_file(const char *filename, img_info_t *info) {
    FILE *f;
    _gif_imgd_t id;

    if (!filename || !info) {
        LAST_ERROR = "Invalid parameters";
        return 0;
    }

    memset(info->palette, 0, sizeof(info->palette));

    f = _gif_open_first_image(filename, &id, info->palette, &info->palette_colors);
    if (!f) {
        return 0;
    }
    fclose(f);

    info->width = id.w;
    info->height = id.h;
    info->bits = 8; // GIF pixels always decode to 8-bit palette indices

    return 1;
}

int gif_stream_from_file(const char *filename,
                         int start_x, int start_y,
                         int width, int height,
                         img_row_sink_t sink, void *user_data) {
    FILE *f;
    _gif_imgd_t id;
    unsigned char *row_buf;

    if (!filename || !sink) {
        LAST_ERROR = "Invalid parameters";
        return 0;
    }

    f = _gif_open_first_image(filename, &id, NULL, NULL);
    if (!f) {
        return 0;
    }

    // normalize crop parameters
    if (start_x < 0) start_x = 0;
    if (start_y < 0) start_y = 0;

    if ((unsigned)start_x >= id.w || (unsigned)start_y >= id.h) {
        LAST_ERROR = "Start out of bounds";
        fclose(f);
        return 0;
    }

    // normalize crop size defaults - width/height of negative or 0 means
    // the full image (streaming has no in-memory container to protect)
    if (width <= 0) width = (int)id.w;
    if (height <= 0) height = (int)id.h;

    // clamp to image bounds
    if (start_x + width > id.w) width = id.w - start_x;
    if (start_y + height > id.h) height = id.h - start_y;

    // validate final dimensions
    if (width <= 0 || height <= 0) {
        LAST_ERROR = "Invalid dimensions after crop";
        fclose(f);
        return 0;
    }

    // single-row staging buffer for the streaming decoders
    row_buf = (unsigned char *)malloc((unsigned int)width);
    if (!row_buf) {
        LAST_ERROR = "Out of memory (row)";
        fclose(f);
        return 0;
    }

    // decode compressed image data
    {
        _sbstream_t sb;
        unsigned char min_code_bits;
        int ok;

        // read LZW minimum code size
        if (fread(&min_code_bits, 1, 1, f) != 1) {
            LAST_ERROR = "Failed to read LZW size";
            free(row_buf);
            fclose(f);
            return 0;
        }

        // initialize sub-block stream reader
        _sb_init(&sb, f);

        // route to interlaced or non-interlaced decoder based on interlace flag
        if (id.flags & 0x40) {
            // interlaced image
            ok = _lzw_decode_interlaced(&sb, min_code_bits, id.w, id.h,
                                         (unsigned int)start_x, (unsigned int)start_y,
                                         (unsigned int)width, (unsigned int)height,
                                         row_buf, sink, user_data);
        }
        else {
            // non-interlaced image
            ok = _lzw_decode_non_interlaced(&sb, min_code_bits, id.w, id.h,
                                             (unsigned int)start_x, (unsigned int)start_y,
                                             (unsigned int)width, (unsigned int)height,
                                             row_buf, sink, user_data);
        }

        free(row_buf);

        if (!ok) {
            fclose(f);
            return 0;
        }
    }

    fclose(f);

    return 1;
}
