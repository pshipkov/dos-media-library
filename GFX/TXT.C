#include <dos.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "txt.h"
#include "vga.h"
#include "ega.h"
#include "cga.h"

// clipping rectangle (NULL = no clipping)
static gfx_rectangle_t *_clip_rectangle = NULL;
// This variable is always allocated.
// _clip_rectangle is either NULL or points to _clip_rectangle_2.
// No memory allocation when enabling/disabling clipping, just flips the pointer.
static gfx_rectangle_t _clip_rectangle_2;

// 95 printable ASCII characters (0x20-0x7E).
// Each glyph is 8 bytes (1 byte per row, 8 pixels per row).
// Glyphs are left-aligned with 2 blank pixels on right for spacing.
#define FONT_FIRST_CHAR 0x20
#define FONT_LAST_CHAR  0x7E

static const unsigned char _font[95 * TXT_CHAR_HEIGHT] = {
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // 0x20 ' ' (space)
    0x20, 0x20, 0x20, 0x20, 0x00, 0x20, 0x00, 0x00, // 0x21 '!'
    0x50, 0x50, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // 0x22 '"'
    0x50, 0xF8, 0x50, 0x50, 0xF8, 0x50, 0x00, 0x00, // 0x23 '#'
    0x20, 0x78, 0xA0, 0x70, 0x28, 0xF0, 0x20, 0x00, // 0x24 '$'
    0xC8, 0xC8, 0x10, 0x20, 0x40, 0x98, 0x98, 0x00, // 0x25 '%'
    0x40, 0xA0, 0xA0, 0x40, 0xA8, 0x90, 0x68, 0x00, // 0x26 '&'
    0x20, 0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // 0x27 '''
    0x10, 0x20, 0x40, 0x40, 0x40, 0x20, 0x10, 0x00, // 0x28 '('
    0x40, 0x20, 0x10, 0x10, 0x10, 0x20, 0x40, 0x00, // 0x29 ')'
    0x00, 0x50, 0x20, 0xF8, 0x20, 0x50, 0x00, 0x00, // 0x2A '*'
    0x00, 0x20, 0x20, 0xF8, 0x20, 0x20, 0x00, 0x00, // 0x2B '+'
    0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0x20, 0x40, // 0x2C ','
    0x00, 0x00, 0x00, 0xF8, 0x00, 0x00, 0x00, 0x00, // 0x2D '-'
    0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0x00, 0x00, // 0x2E '.'
    0x08, 0x08, 0x10, 0x20, 0x40, 0x80, 0x80, 0x00, // 0x2F '/'
    0x70, 0x88, 0x98, 0xA8, 0xC8, 0x88, 0x70, 0x00, // 0x30 '0'
    0x20, 0x60, 0x20, 0x20, 0x20, 0x20, 0x70, 0x00, // 0x31 '1'
    0x70, 0x88, 0x08, 0x10, 0x20, 0x40, 0xF8, 0x00, // 0x32 '2'
    0x70, 0x88, 0x08, 0x30, 0x08, 0x88, 0x70, 0x00, // 0x33 '3'
    0x10, 0x30, 0x50, 0x90, 0xF8, 0x10, 0x10, 0x00, // 0x34 '4'
    0xF8, 0x80, 0xF0, 0x08, 0x08, 0x88, 0x70, 0x00, // 0x35 '5'
    0x30, 0x40, 0x80, 0xF0, 0x88, 0x88, 0x70, 0x00, // 0x36 '6'
    0xF8, 0x08, 0x10, 0x20, 0x40, 0x40, 0x40, 0x00, // 0x37 '7'
    0x70, 0x88, 0x88, 0x70, 0x88, 0x88, 0x70, 0x00, // 0x38 '8'
    0x70, 0x88, 0x88, 0x78, 0x08, 0x10, 0x60, 0x00, // 0x39 '9'
    0x00, 0x00, 0x20, 0x00, 0x00, 0x20, 0x00, 0x00, // 0x3A ':'
    0x00, 0x00, 0x20, 0x00, 0x00, 0x20, 0x20, 0x40, // 0x3B ';'
    0x08, 0x10, 0x20, 0x40, 0x20, 0x10, 0x08, 0x00, // 0x3C '<'
    0x00, 0x00, 0xF8, 0x00, 0xF8, 0x00, 0x00, 0x00, // 0x3D '='
    0x40, 0x20, 0x10, 0x08, 0x10, 0x20, 0x40, 0x00, // 0x3E '>'
    0x70, 0x88, 0x08, 0x10, 0x20, 0x00, 0x20, 0x00, // 0x3F '?'
    0x70, 0x88, 0xB8, 0xA8, 0xB8, 0x80, 0x70, 0x00, // 0x40 '@'
    0x20, 0x50, 0x88, 0x88, 0xF8, 0x88, 0x88, 0x00, // 0x41 'A'
    0xF0, 0x88, 0x88, 0xF0, 0x88, 0x88, 0xF0, 0x00, // 0x42 'B'
    0x70, 0x88, 0x80, 0x80, 0x80, 0x88, 0x70, 0x00, // 0x43 'C'
    0xE0, 0x90, 0x88, 0x88, 0x88, 0x90, 0xE0, 0x00, // 0x44 'D'
    0xF8, 0x80, 0x80, 0xF0, 0x80, 0x80, 0xF8, 0x00, // 0x45 'E'
    0xF8, 0x80, 0x80, 0xF0, 0x80, 0x80, 0x80, 0x00, // 0x46 'F'
    0x70, 0x88, 0x80, 0xB8, 0x88, 0x88, 0x70, 0x00, // 0x47 'G'
    0x88, 0x88, 0x88, 0xF8, 0x88, 0x88, 0x88, 0x00, // 0x48 'H'
    0x70, 0x20, 0x20, 0x20, 0x20, 0x20, 0x70, 0x00, // 0x49 'I'
    0x38, 0x10, 0x10, 0x10, 0x10, 0x90, 0x60, 0x00, // 0x4A 'J'
    0x88, 0x90, 0xA0, 0xC0, 0xA0, 0x90, 0x88, 0x00, // 0x4B 'K'
    0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0xF8, 0x00, // 0x4C 'L'
    0x88, 0xD8, 0xA8, 0xA8, 0x88, 0x88, 0x88, 0x00, // 0x4D 'M'
    0x88, 0xC8, 0xA8, 0x98, 0x88, 0x88, 0x88, 0x00, // 0x4E 'N'
    0x70, 0x88, 0x88, 0x88, 0x88, 0x88, 0x70, 0x00, // 0x4F 'O'
    0xF0, 0x88, 0x88, 0xF0, 0x80, 0x80, 0x80, 0x00, // 0x50 'P'
    0x70, 0x88, 0x88, 0x88, 0xA8, 0x90, 0x68, 0x00, // 0x51 'Q'
    0xF0, 0x88, 0x88, 0xF0, 0xA0, 0x90, 0x88, 0x00, // 0x52 'R'
    0x70, 0x88, 0x80, 0x70, 0x08, 0x88, 0x70, 0x00, // 0x53 'S'
    0xF8, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x00, // 0x54 'T'
    0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x70, 0x00, // 0x55 'U'
    0x88, 0x88, 0x88, 0x88, 0x50, 0x50, 0x20, 0x00, // 0x56 'V'
    0x88, 0x88, 0x88, 0xA8, 0xA8, 0xD8, 0x88, 0x00, // 0x57 'W'
    0x88, 0x88, 0x50, 0x20, 0x50, 0x88, 0x88, 0x00, // 0x58 'X'
    0x88, 0x88, 0x50, 0x20, 0x20, 0x20, 0x20, 0x00, // 0x59 'Y'
    0xF8, 0x08, 0x10, 0x20, 0x40, 0x80, 0xF8, 0x00, // 0x5A 'Z'
    0x70, 0x40, 0x40, 0x40, 0x40, 0x40, 0x70, 0x00, // 0x5B '['
    0x80, 0x80, 0x40, 0x20, 0x10, 0x08, 0x08, 0x00, // 0x5C '\'
    0x70, 0x10, 0x10, 0x10, 0x10, 0x10, 0x70, 0x00, // 0x5D ']'
    0x20, 0x50, 0x88, 0x00, 0x00, 0x00, 0x00, 0x00, // 0x5E '^'
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xF8, 0x00, // 0x5F '_'
    0x40, 0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // 0x60 '`'
    0x00, 0x00, 0x70, 0x08, 0x78, 0x88, 0x78, 0x00, // 0x61 'a'
    0x80, 0x80, 0xB0, 0xC8, 0x88, 0x88, 0xF0, 0x00, // 0x62 'b'
    0x00, 0x00, 0x70, 0x88, 0x80, 0x88, 0x70, 0x00, // 0x63 'c'
    0x08, 0x08, 0x68, 0x98, 0x88, 0x88, 0x78, 0x00, // 0x64 'd'
    0x00, 0x00, 0x70, 0x88, 0xF8, 0x80, 0x70, 0x00, // 0x65 'e'
    0x30, 0x48, 0x40, 0xE0, 0x40, 0x40, 0x40, 0x00, // 0x66 'f'
    0x00, 0x00, 0x78, 0x88, 0x88, 0x78, 0x08, 0x70, // 0x67 'g'
    0x80, 0x80, 0xB0, 0xC8, 0x88, 0x88, 0x88, 0x00, // 0x68 'h'
    0x20, 0x00, 0x60, 0x20, 0x20, 0x20, 0x70, 0x00, // 0x69 'i'
    0x10, 0x00, 0x10, 0x10, 0x10, 0x90, 0x60, 0x00, // 0x6A 'j'
    0x80, 0x80, 0x90, 0xA0, 0xC0, 0xA0, 0x90, 0x00, // 0x6B 'k'
    0x60, 0x20, 0x20, 0x20, 0x20, 0x20, 0x70, 0x00, // 0x6C 'l'
    0x00, 0x00, 0xD0, 0xA8, 0xA8, 0xA8, 0xA8, 0x00, // 0x6D 'm'
    0x00, 0x00, 0xB0, 0xC8, 0x88, 0x88, 0x88, 0x00, // 0x6E 'n'
    0x00, 0x00, 0x70, 0x88, 0x88, 0x88, 0x70, 0x00, // 0x6F 'o'
    0x00, 0x00, 0xF0, 0x88, 0x88, 0xF0, 0x80, 0x80, // 0x70 'p'
    0x00, 0x00, 0x78, 0x88, 0x88, 0x78, 0x08, 0x08, // 0x71 'q'
    0x00, 0x00, 0xB0, 0xC8, 0x80, 0x80, 0x80, 0x00, // 0x72 'r'
    0x00, 0x00, 0x78, 0x80, 0x70, 0x08, 0xF0, 0x00, // 0x73 's'
    0x40, 0x40, 0xE0, 0x40, 0x40, 0x48, 0x30, 0x00, // 0x74 't'
    0x00, 0x00, 0x88, 0x88, 0x88, 0x98, 0x68, 0x00, // 0x75 'u'
    0x00, 0x00, 0x88, 0x88, 0x88, 0x50, 0x20, 0x00, // 0x76 'v'
    0x00, 0x00, 0x88, 0x88, 0xA8, 0xA8, 0x50, 0x00, // 0x77 'w'
    0x00, 0x00, 0x88, 0x50, 0x20, 0x50, 0x88, 0x00, // 0x78 'x'
    0x00, 0x00, 0x88, 0x88, 0x78, 0x08, 0x70, 0x00, // 0x79 'y'
    0x00, 0x00, 0xF8, 0x10, 0x20, 0x40, 0xF8, 0x00, // 0x7A 'z'
    0x10, 0x20, 0x20, 0xC0, 0x20, 0x20, 0x10, 0x00, // 0x7B '{'
    0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x00, // 0x7C '|'
    0x40, 0x20, 0x20, 0x18, 0x20, 0x20, 0x40, 0x00, // 0x7D '}'
    0x00, 0x48, 0xA8, 0x90, 0x00, 0x00, 0x00, 0x00, // 0x7E '~'
};

static void _draw_glyph_cga(const unsigned char *glyph, int x, int y,
                            unsigned char fg, unsigned char bg, int use_bg,
                            int col_start, int col_end, int row_start, int row_end) {
    int row, col;
    unsigned char bits, mask;

    for (row = row_start; row < row_end; row++) {
        bits = glyph[row];
        mask = 0x80 >> col_start;
        for (col = col_start; col < col_end; col++) {
            if (bits & mask) {
                cga_set_pixel(x + col, y + row, fg);
            } else if (use_bg) {
                cga_set_pixel(x + col, y + row, bg);
            }
            mask >>= 1;
        }
    }
}

static void _draw_glyph_cga_noclip_trans(const unsigned char *glyph, int x, int y,
                                        unsigned char fg) {
    int row, py;
    unsigned char bits;

    for (row = 0; row < TXT_CHAR_HEIGHT; row++) {
        bits = glyph[row];
        if (bits == 0) continue;
        py = y + row;
        if (bits & 0x80) cga_set_pixel(x,     py, fg);
        if (bits & 0x40) cga_set_pixel(x + 1, py, fg);
        if (bits & 0x20) cga_set_pixel(x + 2, py, fg);
        if (bits & 0x10) cga_set_pixel(x + 3, py, fg);
        if (bits & 0x08) cga_set_pixel(x + 4, py, fg);
        if (bits & 0x04) cga_set_pixel(x + 5, py, fg);
    }
}

static void _draw_glyph_cga_noclip_solid(const unsigned char *glyph, int x, int y,
                                        unsigned char fg, unsigned char bg) {
    int row, py;
    unsigned char bits;

    for (row = 0; row < TXT_CHAR_HEIGHT; row++) {
        bits = glyph[row];
        py = y + row;
        cga_set_pixel(x,     py, (bits & 0x80) ? fg : bg);
        cga_set_pixel(x + 1, py, (bits & 0x40) ? fg : bg);
        cga_set_pixel(x + 2, py, (bits & 0x20) ? fg : bg);
        cga_set_pixel(x + 3, py, (bits & 0x10) ? fg : bg);
        cga_set_pixel(x + 4, py, (bits & 0x08) ? fg : bg);
        cga_set_pixel(x + 5, py, (bits & 0x04) ? fg : bg);
    }
}

static void _draw_glyph_ega(const unsigned char *glyph, int x, int y,
                             unsigned char fg, unsigned char bg, int use_bg,
                             int col_start, int col_end, int row_start, int row_end) {
    int row, col;
    unsigned char bits, mask;

    for (row = row_start; row < row_end; row++) {
        bits = glyph[row];
        mask = 0x80 >> col_start;
        for (col = col_start; col < col_end; col++) {
            if (bits & mask) {
                ega_set_pixel(x + col, y + row, fg);
            } else if (use_bg) {
                ega_set_pixel(x + col, y + row, bg);
            }
            mask >>= 1;
        }
    }
}

static void _draw_glyph_ega_noclip_trans(const unsigned char *glyph, int x, int y,
                                        unsigned char fg) {
    int row, py;
    unsigned char bits;

    for (row = 0; row < TXT_CHAR_HEIGHT; row++) {
        bits = glyph[row];
        if (bits == 0) continue;
        py = y + row;
        if (bits & 0x80) ega_set_pixel(x,     py, fg);
        if (bits & 0x40) ega_set_pixel(x + 1, py, fg);
        if (bits & 0x20) ega_set_pixel(x + 2, py, fg);
        if (bits & 0x10) ega_set_pixel(x + 3, py, fg);
        if (bits & 0x08) ega_set_pixel(x + 4, py, fg);
        if (bits & 0x04) ega_set_pixel(x + 5, py, fg);
    }
}

static void _draw_glyph_ega_noclip_solid(const unsigned char *glyph, int x, int y,
                                        unsigned char fg, unsigned char bg) {
    int row, py;
    unsigned char bits;

    for (row = 0; row < TXT_CHAR_HEIGHT; row++) {
        bits = glyph[row];
        py = y + row;
        ega_set_pixel(x,     py, (bits & 0x80) ? fg : bg);
        ega_set_pixel(x + 1, py, (bits & 0x40) ? fg : bg);
        ega_set_pixel(x + 2, py, (bits & 0x20) ? fg : bg);
        ega_set_pixel(x + 3, py, (bits & 0x10) ? fg : bg);
        ega_set_pixel(x + 4, py, (bits & 0x08) ? fg : bg);
        ega_set_pixel(x + 5, py, (bits & 0x04) ? fg : bg);
    }
}

static void _draw_glyph_vga13h(const unsigned char *glyph, int x, int y,
                                unsigned char fg, unsigned char bg, int use_bg,
                                int col_start, int col_end, int row_start, int row_end) {
    unsigned char *buf = vga_get_back_buffer();
    int row, col;
    unsigned char bits, mask;
    unsigned char *dst;

    for (row = row_start; row < row_end; row++) {
        bits = glyph[row];
        dst = buf + (y + row) * GFX_SCREEN_WIDTH + x;
        mask = 0x80 >> col_start;
        for (col = col_start; col < col_end; col++) {
            if (bits & mask) {
                dst[col] = fg;
            } else if (use_bg) {
                dst[col] = bg;
            }
            mask >>= 1;
        }
    }
}

static void _draw_glyph_vga13h_noclip_trans(const unsigned char *glyph, int x, int y,
                                           unsigned char fg) {
    unsigned char *buf = vga_get_back_buffer();
    int row;
    unsigned char bits;
    unsigned char *dst;

    for (row = 0; row < TXT_CHAR_HEIGHT; row++) {
        bits = glyph[row];
        if (bits == 0) continue;
        dst = buf + (y + row) * GFX_SCREEN_WIDTH + x;
        if (bits & 0x80) dst[0] = fg;
        if (bits & 0x40) dst[1] = fg;
        if (bits & 0x20) dst[2] = fg;
        if (bits & 0x10) dst[3] = fg;
        if (bits & 0x08) dst[4] = fg;
        if (bits & 0x04) dst[5] = fg;
    }
}

static void _draw_glyph_vga13h_noclip_solid(const unsigned char *glyph, int x, int y,
                                           unsigned char fg, unsigned char bg) {
    unsigned char *buf = vga_get_back_buffer();
    int row;
    unsigned char bits;
    unsigned char *dst;

    for (row = 0; row < TXT_CHAR_HEIGHT; row++) {
        bits = glyph[row];
        dst = buf + (y + row) * GFX_SCREEN_WIDTH + x;
        dst[0] = (bits & 0x80) ? fg : bg;
        dst[1] = (bits & 0x40) ? fg : bg;
        dst[2] = (bits & 0x20) ? fg : bg;
        dst[3] = (bits & 0x10) ? fg : bg;
        dst[4] = (bits & 0x08) ? fg : bg;
        dst[5] = (bits & 0x04) ? fg : bg;
    }
}

static void _draw_glyph_vga_xy(const unsigned char *glyph, int x, int y,
                              unsigned char fg, unsigned char bg, int use_bg,
                              int col_start, int col_end, int row_start, int row_end) {
    int row, col;
    unsigned char bits, mask;

    for (row = row_start; row < row_end; row++) {
        bits = glyph[row];
        mask = 0x80 >> col_start;
        for (col = col_start; col < col_end; col++) {
            if (bits & mask) {
                vga_set_pixel(x + col, y + row, fg);
            } else if (use_bg) {
                vga_set_pixel(x + col, y + row, bg);
            }
            mask >>= 1;
        }
    }
}

static void _draw_glyph_vga_xy_noclip_trans(const unsigned char *glyph, int x, int y,
                                           unsigned char fg) {
    int row;

    for (row = 0; row < TXT_CHAR_HEIGHT; row++) {
        unsigned char bits = glyph[row];
        int py = y + row;
        if (bits == 0) continue;
        if (bits & 0x80) vga_set_pixel(x,     py, fg);
        if (bits & 0x40) vga_set_pixel(x + 1, py, fg);
        if (bits & 0x20) vga_set_pixel(x + 2, py, fg);
        if (bits & 0x10) vga_set_pixel(x + 3, py, fg);
        if (bits & 0x08) vga_set_pixel(x + 4, py, fg);
        if (bits & 0x04) vga_set_pixel(x + 5, py, fg);
    }
}

static void _draw_glyph_vga_xy_noclip_solid(const unsigned char *glyph, int x, int y,
                                           unsigned char fg, unsigned char bg) {
    int row;

    for (row = 0; row < TXT_CHAR_HEIGHT; row++) {
        unsigned char bits = glyph[row];
        int py = y + row;
        vga_set_pixel(x,     py, (bits & 0x80) ? fg : bg);
        vga_set_pixel(x + 1, py, (bits & 0x40) ? fg : bg);
        vga_set_pixel(x + 2, py, (bits & 0x20) ? fg : bg);
        vga_set_pixel(x + 3, py, (bits & 0x10) ? fg : bg);
        vga_set_pixel(x + 4, py, (bits & 0x08) ? fg : bg);
        vga_set_pixel(x + 5, py, (bits & 0x04) ? fg : bg);
    }
}


static void (*_draw_glyph)(const unsigned char *glyph, int x, int y,
                           unsigned char fg, unsigned char bg, int use_bg,
                           int col_start, int col_end, int row_start, int row_end) = NULL;

static void (*_draw_glyph_noclip_trans)(const unsigned char *glyph, int x, int y,
                                       unsigned char fg) = NULL;
static void (*_draw_glyph_noclip_solid)(const unsigned char *glyph, int x, int y,
                                       unsigned char fg, unsigned char bg) = NULL;

int txt_initialize(gfx_mode_t mode) {
    _clip_rectangle = NULL;

    switch (mode) {
        case VGA_13H:
            _draw_glyph = _draw_glyph_vga13h;
            _draw_glyph_noclip_trans = _draw_glyph_vga13h_noclip_trans;
            _draw_glyph_noclip_solid = _draw_glyph_vga13h_noclip_solid;
            break;
        case VGA_X:
        case VGA_Y:
            _draw_glyph = _draw_glyph_vga_xy;
            _draw_glyph_noclip_trans = _draw_glyph_vga_xy_noclip_trans;
            _draw_glyph_noclip_solid = _draw_glyph_vga_xy_noclip_solid;
            break;
        case EGA:
            _draw_glyph = _draw_glyph_ega;
            _draw_glyph_noclip_trans = _draw_glyph_ega_noclip_trans;
            _draw_glyph_noclip_solid = _draw_glyph_ega_noclip_solid;
            break;
        case CGA:
            _draw_glyph = _draw_glyph_cga;
            _draw_glyph_noclip_trans = _draw_glyph_cga_noclip_trans;
            _draw_glyph_noclip_solid = _draw_glyph_cga_noclip_solid;
            break;
        default:      return 0;
    }
    return 1;
}

void txt_deinitialize(void) {
    _draw_glyph = NULL;
    _draw_glyph_noclip_trans = NULL;
    _draw_glyph_noclip_solid = NULL;
    _clip_rectangle = NULL;
}

void txt_draw_char(unsigned char ch, int x, int y,
                   unsigned char fg, unsigned char bg, unsigned char flags) {
    const unsigned char *glyph;
    int col_start, col_end, row_start, row_end;
    int clip_min_x, clip_min_y, clip_max_x, clip_max_y;
    int char_right, char_bottom;

    if (!_draw_glyph) return;
    if (GFX_SCREEN_WIDTH == 0 || GFX_SCREEN_HEIGHT == 0) return;

    // clamp to valid range
    if (ch < FONT_FIRST_CHAR || ch > FONT_LAST_CHAR) {
        ch = '?';
    }

    // handle centering
    if (flags & TXT_FLAG_CENTER_H) x -= TXT_CHAR_WIDTH / 2;
    if (flags & TXT_FLAG_CENTER_V) y -= TXT_CHAR_HEIGHT / 2;

    char_right = x + TXT_CHAR_WIDTH - 1;
    char_bottom = y + TXT_CHAR_HEIGHT - 1;

    // common fast path: no user clip and fully on-screen = no clip math
    if (!_clip_rectangle &&
        _draw_glyph_noclip_trans && _draw_glyph_noclip_solid &&
        x >= 0 && y >= 0 &&
        char_right < (int)GFX_SCREEN_WIDTH &&
        char_bottom < (int)GFX_SCREEN_HEIGHT) {
        glyph = _font + (ch - FONT_FIRST_CHAR) * TXT_CHAR_HEIGHT;
        if (flags & TXT_FLAG_SOLID_BG) {
            _draw_glyph_noclip_solid(glyph, x, y, fg, bg);
        } else {
            _draw_glyph_noclip_trans(glyph, x, y, fg);
        }
        return;
    }

    // draw full glyph by default
    col_start = 0;
    col_end = TXT_CHAR_WIDTH;
    row_start = 0;
    row_end = TXT_CHAR_HEIGHT;

    // clip to the visible screen first
    clip_min_x = 0;
    clip_min_y = 0;
    clip_max_x = (int)GFX_SCREEN_WIDTH - 1;
    clip_max_y = (int)GFX_SCREEN_HEIGHT - 1;

    // intersect with user clip rectangle if set
    if (_clip_rectangle) {
        if (_clip_rectangle->min_x > clip_min_x) clip_min_x = _clip_rectangle->min_x;
        if (_clip_rectangle->min_y > clip_min_y) clip_min_y = _clip_rectangle->min_y;
        if (_clip_rectangle->max_x < clip_max_x) clip_max_x = _clip_rectangle->max_x;
        if (_clip_rectangle->max_y < clip_max_y) clip_max_y = _clip_rectangle->max_y;

        if (clip_min_x > clip_max_x || clip_min_y > clip_max_y) {
            return;
        }
    }

    {
        // full rejection - character entirely outside effective clip rect
        if (x > clip_max_x || char_right < clip_min_x ||
            y > clip_max_y || char_bottom < clip_min_y) {
            return;
        }

        // partial clipping - compute visible bounds
        if (x < clip_min_x) { // left edge
            col_start = clip_min_x - x;
        }
        if (char_right > clip_max_x) { // right edge
            col_end = TXT_CHAR_WIDTH - (char_right - clip_max_x);
        }
        if (y < clip_min_y) { // top edge
            row_start = clip_min_y - y;
        }
        if (char_bottom > clip_max_y) { // bottom edge
            row_end = TXT_CHAR_HEIGHT - (char_bottom - clip_max_y);
        }
    }

    glyph = _font + (ch - FONT_FIRST_CHAR) * TXT_CHAR_HEIGHT;
    _draw_glyph(glyph, x, y, fg, bg, flags & TXT_FLAG_SOLID_BG,
                col_start, col_end, row_start, row_end);
}

void txt_draw_string(const char *str, int x, int y,
                     unsigned char fg, unsigned char bg, unsigned char flags) {
    int start_x = x;
    unsigned char char_flags;
    int clip_min_x, clip_min_y, clip_max_x, clip_max_y;

    if (!str || !_draw_glyph) return;
    if (GFX_SCREEN_WIDTH == 0 || GFX_SCREEN_HEIGHT == 0) return;

    // handle centering for entire string
    if (flags & TXT_FLAG_CENTER_H) {
        x -= txt_get_string_width(str) / 2;
        start_x = x;
    }
    if (flags & TXT_FLAG_CENTER_V) {
        y -= txt_get_string_height(str) / 2;
    }

    // per-character flags (centering already applied)
    char_flags = flags & ~(TXT_FLAG_CENTER_H | TXT_FLAG_CENTER_V);

    // compute effective clip rectangle ONCE for the entire string draw
    clip_min_x = 0;
    clip_min_y = 0;
    clip_max_x = (int)GFX_SCREEN_WIDTH - 1;
    clip_max_y = (int)GFX_SCREEN_HEIGHT - 1;
    if (_clip_rectangle) {
        if (_clip_rectangle->min_x > clip_min_x) clip_min_x = _clip_rectangle->min_x;
        if (_clip_rectangle->min_y > clip_min_y) clip_min_y = _clip_rectangle->min_y;
        if (_clip_rectangle->max_x < clip_max_x) clip_max_x = _clip_rectangle->max_x;
        if (_clip_rectangle->max_y < clip_max_y) clip_max_y = _clip_rectangle->max_y;

        if (clip_min_x > clip_max_x || clip_min_y > clip_max_y) {
            return;
        }
    }

    while (*str) {
        const char *line_start = str;
        int line_len = 0;
        int row_start = 0, row_end = TXT_CHAR_HEIGHT;
        int line_bottom = y + TXT_CHAR_HEIGHT - 1;

        // compute length of current line (up to '\n' or '\0')
        while (str[line_len] && str[line_len] != '\n') {
            line_len++;
        }

        // early out if scrolled past clip vertically (y only increases)
        if (y > clip_max_y) {
            break;
        }

        // skip entire line if it doesn't overlap vertically
        if (line_bottom < clip_min_y) {
            str += line_len;
            if (*str == '\n') {
                str++;
                x = start_x;
                y += TXT_CHAR_HEIGHT;
            }
            continue;
        }

        // compute vertical clip for this line once
        if (y < clip_min_y) {
            row_start = clip_min_y - y;
        }
        if (line_bottom > clip_max_y) {
            row_end = TXT_CHAR_HEIGHT - (line_bottom - clip_max_y);
        }
        if (row_start >= row_end) {
            str += line_len;
            if (*str == '\n') {
                str++;
                x = start_x;
                y += TXT_CHAR_HEIGHT;
            }
            continue;
        }

        // fast path: whole line run is trivially inside the effective clip rect
        if (line_len > 0 && _draw_glyph_noclip_trans && _draw_glyph_noclip_solid) {
            int line_right = x + (line_len * TXT_CHAR_WIDTH) - 1;
            if (x >= clip_min_x && y >= clip_min_y &&
                line_right <= clip_max_x && line_bottom <= clip_max_y) {
                int i;
                int use_bg = (char_flags & TXT_FLAG_SOLID_BG) ? 1 : 0;
                for (i = 0; i < line_len; i++) {
                    unsigned char ch = (unsigned char)line_start[i];
                    const unsigned char *glyph;

                    if (ch < FONT_FIRST_CHAR || ch > FONT_LAST_CHAR) {
                        ch = '?';
                    }
                    glyph = _font + (ch - FONT_FIRST_CHAR) * TXT_CHAR_HEIGHT;

                    if (use_bg) {
                        _draw_glyph_noclip_solid(glyph, x, y, fg, bg);
                    } else {
                        _draw_glyph_noclip_trans(glyph, x, y, fg);
                    }

                    x += TXT_CHAR_WIDTH;
                }

                str += line_len;
                if (*str == '\n') {
                    str++;
                    x = start_x;
                    y += TXT_CHAR_HEIGHT;
                }
                continue;
            }
        }

        // slow path: per-character horizontal clipping (vertical already clipped)
        {
            int i;
            int use_bg = (char_flags & TXT_FLAG_SOLID_BG) ? 1 : 0;

            for (i = 0; i < line_len; i++) {
                unsigned char ch = (unsigned char)line_start[i];
                const unsigned char *glyph;
                int char_x = x + i * TXT_CHAR_WIDTH;
                int char_right = char_x + TXT_CHAR_WIDTH - 1;
                int col_start = 0, col_end = TXT_CHAR_WIDTH;

                if (char_x > clip_max_x || char_right < clip_min_x) {
                    continue;
                }

                if (ch < FONT_FIRST_CHAR || ch > FONT_LAST_CHAR) {
                    ch = '?';
                }
                glyph = _font + (ch - FONT_FIRST_CHAR) * TXT_CHAR_HEIGHT;

                if (char_x < clip_min_x) {
                    col_start = clip_min_x - char_x;
                }
                if (char_right > clip_max_x) {
                    col_end = TXT_CHAR_WIDTH - (char_right - clip_max_x);
                }

                _draw_glyph(glyph, char_x, y, fg, bg, use_bg,
                            col_start, col_end, row_start, row_end);
            }

            x += line_len * TXT_CHAR_WIDTH;
        }

        str += line_len;
        if (*str == '\n') {
            str++;
            x = start_x;
            y += TXT_CHAR_HEIGHT;
        }
    }
}

unsigned int txt_get_string_width(const char *str) {
    unsigned int max_w = 0, cur_w = 0;

    if (!str) return 0;

    while (*str) {
        if (*str == '\n') {
            if (cur_w > max_w) max_w = cur_w;
            cur_w = 0;
        } else {
            cur_w += TXT_CHAR_WIDTH;
        }
        str++;
    }

    return (cur_w > max_w) ? cur_w : max_w;
}

unsigned int txt_get_string_height(const char *str) {
    unsigned int lines = 1;

    if (!str) return 0;

    while (*str) {
        if (*str == '\n') lines++;
        str++;
    }

    return lines * TXT_CHAR_HEIGHT;
}

void txt_set_clip_rectangle(int x, int y, int w, int h) {
    _clip_rectangle_2.min_x = x;
    _clip_rectangle_2.min_y = y;
    _clip_rectangle_2.max_x = x + w - 1;
    _clip_rectangle_2.max_y = y + h - 1;
    _clip_rectangle = &_clip_rectangle_2;
}

void txt_clear_clip_rectangle(void) {
    _clip_rectangle = NULL;
}
