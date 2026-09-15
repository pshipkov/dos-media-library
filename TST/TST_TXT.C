// test text rendering library across CGA/EGA/VGA graphics modes
//
// Displays text over a background image to demonstrate text
// overlay capabilities.
//
// Usage: TXT.EXE [mode] [no-vsync]
//   mode: CGA, EGA, VGA-13H, VGA-X, VGA-Y (default: VGA-13H)
//   no-vsync: disable vertical sync

#include <conio.h>  // getch - keyboard input for DOS
#include <time.h>   // clock functions for timing
#include <stdio.h>  // standard I/O functions
#include <stdlib.h> // general utilities
#include <alloc.h>  // memory allocation

#include "gfx.h"        // graphics common definitions
#include "img_cmn.h"    // image container definitions
#include "img_gfx.h"    // image graphics helpers
#include "cga.h"        // CGA graphics functions
#include "ega.h"        // EGA graphics functions
#include "vga.h"        // VGA graphics functions
#include "txt.h"        // text rendering library

#define ENTER_KEY 13
#define ESC_KEY 27

#define CGA_FG_COLOR    3    // white
#define CGA_BG_COLOR    0    // black
#define CGA_TITLE_COLOR 2    // magenta
#define CGA_INFO_COLOR  1    // cyan

#define EGA_FG_COLOR    12   // gray
#define EGA_BG_COLOR    0    // black
#define EGA_TITLE_COLOR 8    // red
#define EGA_INFO_COLOR  13   // yellow

#define VGA_FG_COLOR    255  // white
#define VGA_BG_COLOR    0    // black
#define VGA_TITLE_COLOR 93   // red
#define VGA_INFO_COLOR  124  // blue
#define VGA_GREEN_COLOR 231

// textbox dimensions
#define TEXTBOX_X 80
#define TEXTBOX_W 160
#define TEXTBOX_H 32

// background capture state (for CGA/VGA-13H partial textbox restore)
static unsigned char huge *_pixels = NULL;
static gfx_region_t _textbox_region;
static gfx_rectangle_t _textbox_src, _textbox_dst;

// fullscreen background (for EGA/VGA-X/Y full restore)
static gfx_region_t _fullscreen_region;
static gfx_rectangle_t _fullscreen_rect;

// get mode-specific colors
static void get_colors(gfx_mode_t mode, 
                       unsigned char *fg, unsigned char *bg,
                       unsigned char *title, unsigned char *info) {
    switch (mode) {
        case CGA:
            *fg = CGA_FG_COLOR;
            *bg = CGA_BG_COLOR;
            *title = CGA_TITLE_COLOR;
            *info = CGA_INFO_COLOR;
            break;
        case EGA:
            *fg = EGA_FG_COLOR;
            *bg = EGA_BG_COLOR;
            *title = EGA_TITLE_COLOR;
            *info = EGA_INFO_COLOR;
            break;
        default: // VGA modes
            *fg = VGA_FG_COLOR;
            *bg = VGA_BG_COLOR;
            *title = VGA_TITLE_COLOR;
            *info = VGA_INFO_COLOR;
            break;
    }
}

static const char *get_mode_name(gfx_mode_t mode) {
    switch (mode) {
        case CGA:     return "CGA (320x200x4)";
        case EGA:     return "EGA (320x200x16)";
        case VGA_13H: return "VGA-13H (320x200x256)";
        case VGA_X:   return "VGA-X (320x240x256)";
        case VGA_Y:   return "VGA-Y (320x200x256)";
        default:      return "Unknown";
    }
}

static const char *scroll_lines[5] = {
    "ABCDEFGHIJKLMNOPQRSTUVWXYZ",
    "abcdefghijklmnopqrstuvwxyz",
    "0123456789 !@#$%^&*()_+-=",
    "[]{}|\\;':\",./<>?`~",
    ""
};

static void draw_static_text(gfx_mode_t mode, int x_center, int y_offset,
                             unsigned char title_color, unsigned char info_color,
                             unsigned char fg_color, unsigned char bg_color) {
    txt_draw_string("TEXT RENDERING TEST", 
                    x_center, 60 + y_offset,
                    title_color, bg_color,
                    TXT_FLAG_CENTER_H | TXT_FLAG_SOLID_BG);

    txt_draw_string(get_mode_name(mode),
                    x_center, 70 + y_offset,
                    info_color, bg_color,
                    TXT_FLAG_CENTER_H | TXT_FLAG_SOLID_BG);

    txt_draw_string("Press ESC to exit",
                    160, GFX_SCREEN_HEIGHT - 10,
                    fg_color, 0, TXT_FLAG_NONE);
}

static int store_background(gfx_mode_t mode, int textbox_y, int screen_height) {
    unsigned long buffer_size;

    if (mode == CGA || mode == VGA_13H) {
        // linear modes: capture textbox region only

        buffer_size = (unsigned long)TEXTBOX_W * TEXTBOX_H;
        _pixels = (unsigned char huge *)farmalloc(buffer_size);
        if (!_pixels) {
            return 0;
        }

        _textbox_region.pixels = _pixels;
        _textbox_region.spans = NULL;
        _textbox_region.layout = GFX_REGION_SPRITE;
        _textbox_region.width = TEXTBOX_W;
        _textbox_region.height = TEXTBOX_H;

        _textbox_src.min_x = 0;
        _textbox_src.min_y = 0;
        _textbox_src.max_x = TEXTBOX_W - 1;
        _textbox_src.max_y = TEXTBOX_H - 1;

        _textbox_dst.min_x = TEXTBOX_X;
        _textbox_dst.min_y = textbox_y;
        _textbox_dst.max_x = TEXTBOX_X + TEXTBOX_W - 1;
        _textbox_dst.max_y = textbox_y + TEXTBOX_H - 1;

        if (mode == CGA) {
            cga_get_region(&_textbox_region, &_textbox_dst, &_textbox_src);
        } else {
            vga_get_region(&_textbox_region, &_textbox_dst, &_textbox_src);
        }
    } else {
        // planar modes (EGA, VGA-X, VGA-Y): capture fullscreen in native format

        if (mode == EGA) {
            buffer_size = 4UL * EGA_PLANE_SIZE;
        } else if (mode == VGA_X) {
            buffer_size = 4UL * VGA_X_PAGE_SIZE;
        } else { // VGA_Y
            buffer_size = 4UL * VGA_Y_PAGE_SIZE;
        }

        _pixels = (unsigned char huge *)farmalloc(buffer_size);
        if (!_pixels) {
            return 0;
        }

        _fullscreen_region.pixels = _pixels;
        _fullscreen_region.spans = NULL;
        _fullscreen_region.layout = GFX_REGION_SCREEN;
        _fullscreen_region.width = GFX_SCREEN_WIDTH;
        _fullscreen_region.height = screen_height;

        _fullscreen_rect.min_x = 0;
        _fullscreen_rect.min_y = 0;
        _fullscreen_rect.max_x = GFX_SCREEN_WIDTH - 1;
        _fullscreen_rect.max_y = screen_height - 1;

        if (mode == EGA) {
            ega_get_region(&_fullscreen_region, &_fullscreen_rect, &_fullscreen_rect);
        } else {
            vga_get_region(&_fullscreen_region, &_fullscreen_rect, &_fullscreen_rect);
        }
    }

    return 1;
}

static void restore_background(gfx_mode_t mode) {
    if (mode == EGA || mode == VGA_X || mode == VGA_Y) {
        // fullscreen restoration via set_region fast path (4 memcpy calls)
        // faster than partial updates which require frequent plane switching
        if (mode == EGA) {
            ega_set_region(&_fullscreen_region, &_fullscreen_rect, &_fullscreen_rect);
        } else {
            vga_set_region(&_fullscreen_region, &_fullscreen_rect, &_fullscreen_rect);
        }
    } else {
        // partial textbox restoration (CGA, VGA-13H)
        if (mode == CGA) {
            cga_set_region(&_textbox_region, &_textbox_src, &_textbox_dst);
        } else {
            vga_set_region(&_textbox_region, &_textbox_src, &_textbox_dst);
        }
    }
}

static void free_background(void) {
    if (_pixels) {
        farfree(_pixels);
        _pixels = NULL;
    }
}

static int test_draw_text(gfx_mode_t mode) {
    img_t *image;
    unsigned char fg_color, bg_color, title_color, info_color, color;
    int frame = 0;
    clock_t start_time, current_time, last_scroll_time;
    unsigned long fps_x10;
    char fps_str[32];
    int x_center = GFX_SCREEN_WIDTH / 2;
    int y_offset = mode == VGA_X ? 20 : 0;
    int screen_height = mode == VGA_X ? 240 : GFX_SCREEN_HEIGHT;
    int scroll_offset = 0;          // which line is at the top (0-4)
    int scroll_pixel = 0;           // pixel offset within current line
    int textbox_y = 120 + y_offset; // top of text box

    // load background image
    image = img_load_from_file(mode == EGA ? "RES/JEDI_EGA.BMP" : "RES/JEDI.BMP", 0, 0, 0, 0);
    if (!image) {
        printf("Failed to load %s\n", mode == EGA ? "RES/JEDI_EGA.BMP" : "RES/JEDI.BMP");
        return 0;
    }

    // VGA-X is 320x240, resize 320x200 image to fit (center vertically)
    if (mode == VGA_X) {
        if (!img_resize(image, 320, 240, 0, 20, 0)) {
            printf("Failed to resize image for VGA-X\n");
            img_free(image);
            return 0;
        }
    }

    // set palette from image (quantizes for CGA/EGA)
    img_set_palette(image, mode);   

    // initialize text system
    if (!txt_initialize(mode)) {
        printf("Failed to initialize text system\n");
        img_free(image);
        return 0;
    }

    // get mode-appropriate colors
    get_colors(mode, &fg_color, &bg_color, &title_color, &info_color);

    // draw background image to back buffer
    img_draw(image, mode);

    // draw static text overlay
    draw_static_text(mode, x_center, y_offset, title_color, info_color, fg_color, bg_color);

    // Capture background for restoration in the tight loop. Without this buffer,
    // restore_background() would dereference a NULL region every frame, so treat
    // a failed allocation as fatal for this test (matches the image-load path).
    if (!store_background(mode, textbox_y, screen_height)) {
        printf("Failed to allocate background restore buffer\n");
        img_free(image);
        txt_deinitialize();
        return 0;
    }

    img_free(image);

    // determine scroll text color
    if (mode == VGA_13H || mode == VGA_X || mode == VGA_Y) {
        color = VGA_GREEN_COLOR;
    } else {
        color = fg_color;
    }

    start_time = clock();
    last_scroll_time = start_time;

    // draw dynamic text
    while (1) {
        restore_background(mode);

        // calculate framerate
        current_time = clock();
        if (current_time > start_time) {
            fps_x10 = (unsigned long)frame * 10UL * CLOCKS_PER_SEC / (unsigned long)(current_time - start_time);
        } else {
            fps_x10 = 0UL;
        }
        sprintf(fps_str, "FPS: %3lu", fps_x10 / 10UL);

        // smooth pixel scrolling - advance 1 pixel every 50ms
        if (current_time - last_scroll_time >= CLOCKS_PER_SEC / 50) {
            last_scroll_time = current_time;
            scroll_pixel++;
            if (scroll_pixel >= TXT_CHAR_HEIGHT) {
                scroll_pixel = 0;
                scroll_offset = (scroll_offset + 1) % 5;
            }
        }

        // set clipping rectangle for text box
        txt_set_clip_rectangle(TEXTBOX_X, textbox_y, TEXTBOX_W, TEXTBOX_H);

        // draw 5 lines with smooth pixel offset (5th line fills in from bottom)
        txt_draw_string(scroll_lines[(scroll_offset + 0) % 5],
                        TEXTBOX_X, textbox_y - scroll_pixel,
                        color, 0, TXT_FLAG_NONE);
        txt_draw_string(scroll_lines[(scroll_offset + 1) % 5],
                        TEXTBOX_X, textbox_y + TXT_CHAR_HEIGHT - scroll_pixel,
                        color, 0, TXT_FLAG_NONE);
        txt_draw_string(scroll_lines[(scroll_offset + 2) % 5],
                        TEXTBOX_X, textbox_y + TXT_CHAR_HEIGHT * 2 - scroll_pixel,
                        color, 0, TXT_FLAG_NONE);
        txt_draw_string(scroll_lines[(scroll_offset + 3) % 5],
                        TEXTBOX_X, textbox_y + TXT_CHAR_HEIGHT * 3 - scroll_pixel,
                        color, 0, TXT_FLAG_NONE);
        txt_draw_string(scroll_lines[(scroll_offset + 4) % 5],
                        TEXTBOX_X, textbox_y + TXT_CHAR_HEIGHT * 4 - scroll_pixel,
                        color, 0, TXT_FLAG_NONE);

        // clear clipping rectangle
        txt_clear_clip_rectangle();

        // draw FPS counter at bottom (with solid bg to overwrite previous)
        txt_draw_string(fps_str, 56, GFX_SCREEN_HEIGHT - 10,
                        fg_color, bg_color, TXT_FLAG_SOLID_BG);

        // update screen
        switch (mode) {
            case CGA: cga_flip_buffers(); break;
            case EGA: ega_flip_buffers(); break;
            case VGA_13H:
            case VGA_X:
            case VGA_Y: vga_flip_buffers(); break;
        }

        frame++;

        // check for keypress
        if (kbhit() && getch() == ESC_KEY) {
            break;
        }
    }

    // cleanup
    free_background();
    txt_deinitialize();
    return 1;
}

static int parse_mode(int argc, char **argv, gfx_mode_t *mode) {
    int i;

    for (i = 1; i < argc; i++) {
        if (stricmp(argv[i], "CGA") == 0 || stricmp(argv[i], "cga") == 0) { *mode = CGA; return 1; }
        if (stricmp(argv[i], "EGA") == 0 || stricmp(argv[i], "ega") == 0) { *mode = EGA; return 1; }
        if (stricmp(argv[i], "VGA") == 0 || stricmp(argv[i], "vga") == 0) { *mode = VGA_13H; return 1; }
        if (stricmp(argv[i], "VGA-X") == 0 || stricmp(argv[i], "vga-x") == 0) { *mode = VGA_X; return 1; }
        if (stricmp(argv[i], "VGA-Y") == 0 || stricmp(argv[i], "vga-y") == 0) { *mode = VGA_Y; return 1; }
    }

    return 0; // no mode specified
}

static int parse_vsync(int argc, char **argv) {
    int i;

    for (i = 1; i < argc; i++) {
        if (stricmp(argv[i], "NO-VSYNC") == 0 || stricmp(argv[i], "no-vsync") == 0) {
            return 0;
        }
    }

    return 1; // vsync on by default
}

int main(int argc, char **argv) {
    gfx_mode_t mode;
    int vsync;
    int result = 0;

    if (!parse_mode(argc, argv, &mode)) {
        printf("Usage: %s [CGA|EGA|VGA|VGA-X|VGA-Y] [NO-VSYNC]\n\n", argv[0]);
        printf("For performance benchmarking use the NO-VSYNC command-line argument to avoid\n"
               "vertical sync which caps the frame rate to the monitor's refresh rate.\n");
        return 1;
    }

    vsync = parse_vsync(argc, argv);

    printf("Text drawing in graphics modes.\n");
    printf("Usage: %s [CGA|EGA|VGA|VGA-X|VGA-Y] [NO-VSYNC]\n\n", argv[0]);
    printf("For performance benchmarking use the NO-VSYNC command-line argument to avoid\n"
           "vertical sync which caps the frame rate to the monitor's refresh rate.\n\n");
    printf("Selected mode: %s\n", get_mode_name(mode));
    printf("V-Sync: %s\n\n", vsync ? "enabled" : "disabled");
    printf("Demonstrates:\n");
    printf("  - full ASCII character set\n");
    printf("  - transparent text overlay\n");
    printf("  - text with solid background\n");
    printf("  - centered text alignment\n");
    printf("  - smooth scrolling text with clipping\n\n");
    printf("When drawing dynamic text, the background beneath it must be restored before\n");
    printf("each text draw. In CGA and VGA-13H, partial-region restoration is used because\n");
    printf("their memory layouts make small updates efficient, whereas EGA and VGA-X/Y\n");
    printf("incur extra overhead from plane switching on partial updates, so full-screen\n");
    printf("blitting is used instead. Even with this optimization, planar graphics modes\n");
    printf("remain significantly slower than CGA and VGA-13H.\n\n");
    printf("(Press any key to continue...)\n");
    getch();

    switch (mode) {
        case CGA:
            result = cga_initialize();
            break;
        case EGA:
            result = ega_initialize(GFX_RAM_BACK_BUFFER);
            break;
        case VGA_13H:
            result = vga_initialize(VGA_13H, GFX_RAM_BACK_BUFFER);
            break;
        case VGA_X:
            result = vga_initialize(VGA_X, GFX_RAM_BACK_BUFFER);
            break;
        case VGA_Y:
            result = vga_initialize(VGA_Y, GFX_RAM_BACK_BUFFER);
            break;
    }

    if (!result) {
        switch (mode) {
            case CGA: cga_deinitialize(); break;
            case EGA: ega_deinitialize(); break;
            case VGA_13H:
            case VGA_X:
            case VGA_Y: vga_deinitialize(); break;
        }
        printf("Failed to initialize graphics mode.\n");
        return 1;
    }

    switch (mode) {
        case CGA:
            cga_set_palette(CGA_PALETTE_COOL, CGA_PALETTE_BRIGHT);
            cga_set_vsync_state(vsync);
            break;
        case EGA:
            ega_set_vsync_state(vsync);
            break;
        case VGA_13H:
        case VGA_X:
        case VGA_Y:
            vga_set_vsync_state(vsync);
            break;
    }

    result = test_draw_text(mode);

    switch (mode) {
        case CGA:
            cga_deinitialize();
            break;
        case EGA:
            ega_deinitialize();
            break;
        case VGA_13H:
        case VGA_X:
        case VGA_Y:
            vga_deinitialize();
            break;
    }

    if (!result) {
        printf("Text drawing test failed.\n");
    }

    return result ? 0 : 1;
}
