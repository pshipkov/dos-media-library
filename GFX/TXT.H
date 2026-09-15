// text rendering library for 16-bit DOS mode
//
// Features:
// - built-in 6x8 bitmap font (95 printable ASCII characters)
// - transparent or solid background rendering
//
// Font format:
// - 6x8 pixels per glyph (1 byte per row, 8 bytes per glyph)
// - row-major, MSB = leftmost pixel (bits 7-2 used, bits 1-0 unused)
// - characters 0x20-0x7E (space through tilde)
//
// Usage:
//    txt_initialize(VGA_13H);
//    txt_draw_string("Hello", 10, 10, 15, 0, TXT_FLAG_NONE);     // transparent
//    txt_draw_string("Score", 10, 20, 15, 1, TXT_FLAG_SOLID_BG); // solid bg
//    txt_deinitialize();
//
// Contracts:
// - Requires an initialized graphics mode and a matching txt_initialize(mode) call.
// - Text draws into the active back buffer/page of the current graphics backend.
// - x/y are top-left glyph coordinates unless centering flags are supplied.
// - The clip rectangle is global TXT library state and remains active until
//   cleared or reinitialized.

#ifndef TXT_H
#define TXT_H

#include "gfx.h"

// font metrics (fixed 6x8)
#define TXT_CHAR_WIDTH  6
#define TXT_CHAR_HEIGHT 8

// rendering flags
#define TXT_FLAG_NONE       0x00  // transparent background (bg_color ignored)
#define TXT_FLAG_SOLID_BG   0x01  // draw background color behind text
#define TXT_FLAG_CENTER_H   0x04  // center horizontally at x
#define TXT_FLAG_CENTER_V   0x08  // center vertically at y

// initialize text system for specified graphics mode
// parameters:
//   mode: graphics mode (CGA, EGA, VGA_13H, VGA_X, VGA_Y)
// returns: 1 on success, 0 on failure
int txt_initialize(gfx_mode_t mode);

// deinitialize text system
void txt_deinitialize(void);

// draw single character at screen position
// parameters:
//   ch: character to draw (0x20-0x7E)
//   x, y: screen position (top-left of glyph)
//   fg: foreground color index
//   bg: background color index (used only with TXT_FLAG_SOLID_BG)
//   flags: rendering flags (TXT_FLAG_*)
void txt_draw_char(unsigned char ch, int x, int y,
                   unsigned char fg, unsigned char bg, unsigned char flags);

// draw null-terminated string at screen position
// parameters:
//   str: null-terminated string to draw
//   x, y: screen position (top-left of first glyph)
//   fg: foreground color index
//   bg: background color index (used only with TXT_FLAG_SOLID_BG)
//   flags: rendering flags
void txt_draw_string(const char *str, int x, int y,
                     unsigned char fg, unsigned char bg, unsigned char flags);

// calculate pixel width of string without drawing
unsigned int txt_get_string_width(const char *str);

// calculate pixel height of string (accounts for newlines)
unsigned int txt_get_string_height(const char *str);

// Characters entirely outside the clipping rectangle are not drawn.
// Characters that intersect the boundary are only drawn for the portion
// inside the rectangle.
// parameters:
//   x, y: top-left corner of clip rectangle
//   w, h: width and height of clip rectangle
void txt_set_clip_rectangle(int x, int y, int w, int h);

// clear clipping rectangle (disable clipping)
void txt_clear_clip_rectangle(void);

#endif
