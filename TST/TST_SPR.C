// test sprite creation, transparency, clipping, 
// and animation across CGA/EGA/VGA graphics modes

#include <conio.h>  // getch - keyboard input for DOS
#include <time.h>   // clock functions for animation timing
#include <stdio.h>  // standard I/O functions
#include <stdlib.h> // rand, srand functions for randomness
#include <string.h> // strcmp for command line parsing
#include <alloc.h>  // farmalloc, farfree
#include <dos.h>

#include "gfx.h"
#include "img_cmn.h"
#include "img_gfx.h"
#include "cga.h"
#include "ega.h"
#include "vga.h"
#include "spr.h"

#define NUM_FRAMES 100

// structure to store FPS results
typedef struct {
    char test_name[50];
    char back_buffer_type[20];
    unsigned long fps_10_x10;  // framerate × 10 (e.g., 123 = 12.3 FPS)
    unsigned long fps_50_x10;  // framerate × 10 (e.g., 456 = 45.6 FPS)
} fps_result_t;

fps_result_t results[12];
int fps_result_count = 0;
static int initialization_failed = 0;

void store_fps_result(const char *test_name, const char *back_buffer_type, int num_sprites, unsigned long fps_x10) {
    int i;
    // find existing entry or create new one
    for (i = 0; i < fps_result_count; i++) {
        if (strcmp(results[i].test_name, test_name) == 0 && 
            strcmp(results[i].back_buffer_type, back_buffer_type) == 0) {
            // found existing entry, update it
            if (num_sprites == 10) {
                results[i].fps_10_x10 = fps_x10;
            } else if (num_sprites == 50 || num_sprites == 40) {
                results[i].fps_50_x10 = fps_x10;
            }
            return;
        }
    }

    // create new entry
    if (fps_result_count < 12) {
        strcpy(results[fps_result_count].test_name, test_name);
        strcpy(results[fps_result_count].back_buffer_type, back_buffer_type);
        results[fps_result_count].fps_10_x10 = 0UL;
        results[fps_result_count].fps_50_x10 = 0UL;

        if (num_sprites == 10) {
            results[fps_result_count].fps_10_x10 = fps_x10;
        } else if (num_sprites == 50 || num_sprites == 40) {
            results[fps_result_count].fps_50_x10 = fps_x10;
        }
        fps_result_count++;
    }
}

void display_results(gfx_mode_t mode, int vsync) {
    int i;

    char * _vsync;
    if (vsync) {
        _vsync = "on";
    } else {
        _vsync = "off";
    }

    if (mode == CGA) {
        printf("CGA graphics mode, v-sync %s, performance summary:\n\n", _vsync);
    } else if (mode == EGA) {
        printf("EGA graphics mode, v-sync %s, performance summary:\n\n", _vsync);
    } else if (mode == VGA_13H) {
        printf("VGA-13H graphics mode, v-sync %s, performance summary:\n\n", _vsync);
    } else if (mode == VGA_X) {
        printf("VGA-X graphics mode, v-sync %s, performance summary:\n\n", _vsync);
    } else {
        printf("VGA-Y graphics mode, v-sync %s, performance summary:\n\n", _vsync);
    }
    printf("sprites drawing with ...               10 sprites       50 sprites\n");
    printf("------------------------------------------------------------------\n");

    for (i = 0; i < fps_result_count; i++) {
        printf("%-37s", results[i].test_name);

        // for VGA-X/Y print back buffer type on second line
        if (strlen(results[i].back_buffer_type) > 0) {
            printf("\n  %-35s", results[i].back_buffer_type);
        }

        if (results[i].fps_10_x10 > 0) {
            printf("%5lu.%lu fps", results[i].fps_10_x10 / 10UL, results[i].fps_10_x10 % 10UL);
        } else {
            printf("%13s", "N/A");
        }

        if (results[i].fps_50_x10 > 0) {
            printf("%10lu.%lu fps", results[i].fps_50_x10 / 10UL, results[i].fps_50_x10 % 10UL);
        } else {
            printf("%13s", "N/A");
        }

        printf("\n");

        // add separator after each test type (when buffer type changes)
        if (i + 1 < fps_result_count && 
            strcmp(results[i].test_name, results[i + 1].test_name) != 0) {
            printf("------------------------------------------------------------------\n");
        }
    }

}

static void deinitialize_graphics(gfx_mode_t mode) {
    switch (mode) {
        case CGA: cga_deinitialize(); break;
        case EGA: ega_deinitialize(); break;
        case VGA_13H:
        case VGA_X:
        case VGA_Y:
            vga_deinitialize(); break;
    }
}

int initialize(gfx_mode_t mode, char *message, gfx_draw_target_t draw_target, int vsync) {
    int result = 0;

    printf("%s\n(Press any key to continue...)\n", message);
    getch();

    switch (mode) {
        case CGA: result = cga_initialize(); break;
        case EGA: result = ega_initialize(draw_target); break;
        case VGA_13H:
        case VGA_X:
        case VGA_Y:
            result = vga_initialize(mode, draw_target); break;
    }

    if (!result) {
        initialization_failed = 1;
        deinitialize_graphics(mode);
        printf("Failed to initialize graphics mode.\n");
        return 0;
    }

    // set vsync state
    switch (mode) {
        case CGA: cga_set_vsync_state(vsync); break;
        case EGA: ega_set_vsync_state(vsync); break;
        case VGA_13H:
        case VGA_X:
        case VGA_Y:
            vga_set_vsync_state(vsync); break;
    }

    if (!spr_initialize(mode)) {
        initialization_failed = 1;
        deinitialize_graphics(mode);
        printf("Failed to initialize sprite system.\n");
        return 0;
    }

    return 1;
}

void deinitialize(gfx_mode_t mode, char *message) {
    spr_deinitialize();

    switch (mode) {
        case CGA:
            cga_clear_back_buffer(0);
            cga_flip_buffers();
            break;
        case EGA:
            ega_clear_back_buffer(0);
            ega_flip_buffers();
            ega_reset_palette();
            break;
        case VGA_13H:
        case VGA_X:
        case VGA_Y:
            vga_clear_back_buffer(0);
            vga_flip_buffers();
            vga_reset_palette();
            break;
    }

    // restore original graphics mode and hardware state
    switch (mode) {
        case CGA: cga_deinitialize(); break;
        case EGA: ega_deinitialize(); break;
        case VGA_13H:
        case VGA_X:
        case VGA_Y:
            vga_deinitialize(); break;
    }

    printf("%s\n(Press any key to continue...)\n\n", message);
    getch();
}

// test 1: sprite creation and positioning
void test_basic_drawing(gfx_mode_t mode, int vsync) {
    int x, y;
    spr_t *sprite;
    img_t *image;
    unsigned char color_index;

    // each graphics mode requires different hardware setup procedures
    // this includes setting video modes, initializing palettes, and allocating buffers
    if (!initialize(mode,
        "Sprites positioning and drawing.\n"
        "Each sprite pixel represents an index into the color palette of the\n"
        "current graphics mode.",
        GFX_RAM_BACK_BUFFER, vsync)) {
        return;
    }

    // create an image first
    // draw pixels on it
    // convert to sprite
    // draw the sprite on screen at different positions

    // each mode has different color capabilities requiring different approaches
    switch (mode) {
        // 4-color grid (2x2 blocks of 16x16 pixels)
        case CGA:
            image = img_create(32, 32, CGA_PALETTE_COOL_BRIGHT, 4);

            for (y = 0; y < 32; y++) {
                for (x = 0; x < 32; x++) {
                    // divide sprite into quadrants to show all 4 colors
                    if (y < 16) {
                        color_index = (x < 16) ? 0 : 1; // top half: black/cyan
                    } else {
                        color_index = (x < 16) ? 2 : 3; // bottom half: magenta/white
                    }
                    img_set_pixel(image, x, y, color_index);
                }
            }
            break;

        // 16-color grid (4x4 blocks of 8x8 pixels)
        case EGA:
            image = img_create(32, 32, EGA_PALETTE_16, 16);

            for (y = 0; y < 32; y++) {
                int block_y = y / 8; // divide into 4 vertical blocks
                for (x = 0; x < 32; x++) {
                    // create 4x4 grid of 8x8 pixel blocks
                    // each block shows a different EGA color
                    int block_x = x / 8; // divide into 4 horizontal blocks
                    color_index = (unsigned char)(block_y * 4 + block_x);
                    img_set_pixel(image, x, y, color_index);
                }
            }
            break;

        // full 256-color grid (16x16 blocks of 2x2 pixels)
        case VGA_13H:
        case VGA_X:
        case VGA_Y:
            image = img_create(32, 32, VGA_PALETTE_256, 256);

            for (y = 0; y < 32; y++) {
                int palette_y = y / 2; // 16 vertical palette bands
                for (x = 0; x < 32; x++) {
                    int palette_x = x / 2; // 16 horizontal palette bands
                    // color value represents palette index (0-255)
                    color_index = (unsigned char)(palette_y * 16 + palette_x);
                    img_set_pixel(image, x, y, color_index);
                }
            }
            break;
    }

    // create sprite from image
    // SPR_OPAQUE means no transparency = densesely packed pixels
    sprite = spr_create_from_image(image, SPR_OPAQUE);
    img_free(image);
    if (!sprite) {
        deinitialize(mode, "Failed to create sprite.");
        return;
    }

    // draw multiple sprites at different positions
    // coordinates are in pixels with (0,0) at top-left corner
    spr_draw(sprite, 50, 50, SPR_FLAG_CLIP); // top row
    spr_draw(sprite, 150, 50, SPR_FLAG_CLIP);
    spr_draw(sprite, 250, 50, SPR_FLAG_CLIP);

    spr_draw(sprite, 50, 100, SPR_FLAG_CLIP); // bottom row
    spr_draw(sprite, 150, 100, SPR_FLAG_CLIP);
    spr_draw(sprite, 250, 100, SPR_FLAG_CLIP);

    // to eliminate flickering and tearing artifacts
    // all routines draw to a back buffer that at the
    // end of the frame gets memcpy'd to screen (CGA/EGA/VGA-13H)
    // or hardware page flipping is used (VGA-X/Y)
    switch (mode) {
        case CGA: cga_flip_buffers(); break;
        case EGA: ega_flip_buffers(); break;
        case VGA_13H:
        case VGA_X:
        case VGA_Y:
            vga_flip_buffers(); break;
    }

    // free allocated memory to prevent leaks
    spr_free(sprite);

    delay(3000);

    deinitialize(mode, "Basic sprites drawing and positioning test PASSED.");
}

unsigned long test_animation_without_background_restoration(gfx_mode_t mode,
            int num_sprites, gfx_draw_target_t draw_target, int vsync) {
    img_t *image;
    spr_t *sprite;
    int i, x[50], y[50], dx[50], dy[50], hw, hh, initialized;
    clock_t start_time;
    unsigned long elapsed_time;
    char *filename;

    if (mode == EGA) {
        if (draw_target == GFX_RAM_BACK_BUFFER) {
            initialized = initialize(mode,
                "Sprites animation without background restoration.\n"
                "EGA can use back buffer in RAM or back page in VRAM as a target (staging area)\n"
                "for the drawing routines before displaying the final result on screen.\n"
                "This test run utilizes the RAM BACK BUFFER which requires 32Kb of RAM but\n"
                "improves performance by utilizing the fast CPU-to-RAM access.\n"
                "Sprites are drawn on screen without background restoration - effectively\n"
                "creating a trail effect.",
                draw_target, vsync);
        } else {
            initialized = initialize(mode,
                "Sprites animation without background restoration.\n"
                "EGA can use back buffer in RAM or back page in VRAM as a target (staging area)\n"
                "for the drawing routines before displaying the final result on screen.\n"
                "This test run utilizes the VRAM BACK PAGE which saves 32Kb of RAM but at the\n"
                "expense of additional overhead from accessing VRAM through the bus connecting\n"
                "CPU to video card.\n"
                "The nature of hardware page flipping makes creating a trail effect more\n"
                "complex. The rendering process works as follows:\n"
                " - initialize both screen and back pages with the same background image\n"
                " - for each frame, draw the sprites on the back page, perform a page flip,\n"
                "   then draw them again on the new back page - effectively doubling the amount\n"
                "   of sprite drawing operations to achieve the trails.",
                draw_target, vsync);
        }
    } else if (mode == VGA_X || mode == VGA_Y) {
        if (draw_target == GFX_RAM_BACK_BUFFER) {
            initialized = initialize(mode,
                "Sprites animation without background restoration.\n"
                "VGA modes X and Y can use back buffer in RAM or back page in VRAM as a target\n"
                "(staging area) for the drawing routines before displaying the final result on\n"
                "screen.\n"
                "This test run utilizes the RAM BACK BUFFER which requires 76.8Kb of RAM for VGA\n"
                "mode X and 64Kb for VGA mode Y but improves performance by utilizing the fast\n"
                "CPU-to-RAM access.\n"
                "Sprites are drawn on screen without background restoration - effectively\n"
                "creating a trail effect.",
                draw_target, vsync);
        } else {
            initialized = initialize(mode,
                "Sprites animation without background restoration.\n"
                "VGA modes X and Y can use back buffer in RAM or back page in VRAM as a target\n"
                "(staging area) for the drawing routines before displaying the final result on\n"
                "screen.\n"
                "This test run utilizes the VRAM BACK PAGE which saves 76.8Kb of RAM for VGA\n"
                "mode X and 64Kb for VGA mode Y but at the expense of additional overhead from\n"
                "accessing VRAM through the bus connecting CPU to video card.\n"
                "The nature of hardware page flipping makes creating a trail effect more\n"
                "complex. The rendering process works as follows:\n"
                " - initialize both screen and back pages with the same background image\n"
                " - for each frame, draw the sprites on the back page, perform a page flip,\n"
                "   then draw them again on the new back page - effectively doubling the amount\n"
                "   of sprite drawing operations to achieve the trails.",
                draw_target, vsync);
        }
    } else {
        initialized = initialize(mode, "Sprites animation without background restoration.", draw_target, vsync);
    }

    if (!initialized) return 0UL;

    // load background image
    if (mode == VGA_X) {
        filename = "RES/BG_VGAX.BMP";
    } else if (mode == EGA) {
        filename = "RES/BG_EGA.BMP";
    } else {
        filename = "RES/BG.BMP";
    }
    image = img_load_from_file(filename, 0, 0, 0, 0);
    if (!image) { printf("Failed to load %s\n", filename); return; }

    // setup palette
    img_set_palette(image, mode);

    // draw background
    img_draw(image, mode);
    if (draw_target == GFX_VRAM_BACK_PAGE) {
        if (mode == EGA) {
            ega_flip_buffers();
        } else if (mode == VGA_X || mode == VGA_Y) {
            vga_flip_buffers();
        }
        img_draw(image, mode);
    }
    img_free(image);

    // load foreground sprite
    filename = (mode == EGA) ? "RES/SPR_EGA.BMP" : "RES/SPR.BMP";
    image = img_load_from_file(filename, 0, 0, 0, 0);
    if (!image) { printf("Failed to load %s\n", filename); return; }
    sprite = spr_create_from_image(image, 0);
    img_free(image);

    hw = sprite->width/2;
    hh = sprite->height/2;

    // seed random number generator
    srand((unsigned int)time(NULL));

    // initialize random positions and velocities for each sprite
    for (i = 0; i < num_sprites; i++) {
        // random position within screen bounds
        x[i] = hw + (rand() % (GFX_SCREEN_WIDTH - 2 * hw));
        y[i] = hh + (rand() % (GFX_SCREEN_HEIGHT - 2 * hh));

        // random velocity (-2 to +2, but not 0)
        dx[i] = (rand() % 5) - 2;
        if (dx[i] == 0) dx[i] = 1;
        dy[i] = (rand() % 5) - 2;
        if (dy[i] == 0) dy[i] = 1;
    }

    start_time = clock();

    {
        int frame;
        for (frame = 0; frame < NUM_FRAMES; frame++) {
            // calculate new sprite positions
            for (i = 0; i < num_sprites; i++) {
                x[i] += dx[i];
                y[i] += dy[i];

                // bounce off screen edges
                if (x[i] <= hw || x[i] >= (int)GFX_SCREEN_WIDTH - hw) {
                    dx[i] = -dx[i];
                    x[i] = (x[i] <= hw) ? hw : GFX_SCREEN_WIDTH - hw;
                }
                if (y[i] <= hh || y[i] >= (int)GFX_SCREEN_HEIGHT - hh) {
                    dy[i] = -dy[i];
                    y[i] = (y[i] <= hh) ? hh : GFX_SCREEN_HEIGHT - hh;
                }
            }

            // draw sprite in back buffer at calculated
            // position with transparency and clipping
            for (i = 0; i < num_sprites; i++) {
                spr_draw(sprite, x[i], y[i], SPR_FLAG_CLIP);
            }

            // write back buffer to video memory
            switch (mode) {
                case CGA: cga_flip_buffers(); break;
                case EGA: ega_flip_buffers(); break;
                case VGA_13H:
                case VGA_X:
                case VGA_Y:
                    vga_flip_buffers(); break;
            }

            if (draw_target == GFX_VRAM_BACK_PAGE) {
                // draw sprites again in the screen page that is now back page
                // after the page flip above to prevent the trails from flickering
                for (i = 0; i < num_sprites; i++) {
                    spr_draw(sprite, x[i], y[i], SPR_FLAG_CLIP);
                }

                if (mode == EGA) {
                    ega_flip_buffers();
                } else if (mode == VGA_X || mode == VGA_Y) {
                    vga_flip_buffers();
                }
            }
        }
    }

    // calculate total test execution time
    elapsed_time = ((clock() - start_time) * 1000L) / CLOCKS_PER_SEC;

    spr_free(sprite);

    {
        char msg[150];
        // framerate × 10 = (frames × 10 × 1000) / elapsed_ms = (100 × 10 × 1000) / elapsed_time
        unsigned long fps_x10 = (elapsed_time > 0) ? (1000UL * 1000UL / elapsed_time) : 0UL;
        sprintf(msg, "Sprites animation test without background restoration PASSED.\n"
                    "%d sprites, %lu.%lu FPS", num_sprites, fps_x10 / 10UL, fps_x10 % 10UL);
        deinitialize(mode, msg);
        return fps_x10;
    }
}

unsigned long test_animation_with_per_sprite_background_restoration(gfx_mode_t mode,
                int num_sprites, gfx_draw_target_t draw_target, int vsync) {
    img_t *image;
    spr_t *sprite, *bg_sprites[50], *bg_sprites2[50];
    int i, x[50], y[50], dx[50], dy[50], hw, hh, x2[50], y2[50], initialized;
    clock_t start_time;
    unsigned long elapsed_time;
    char *filename;

    if (mode == EGA) {
        if (draw_target == GFX_RAM_BACK_BUFFER) {
            initialized = initialize(mode,
                "Sprites animation with per-sprite background restoration.\n"
                "EGA can use back buffer in RAM or back page in VRAM as a target (staging area)\n"
                "for the drawing routines before displaying the final result on screen.\n"
                "This test run utilizes the RAM BACK BUFFER which requires 32Kb of RAM but\n"
                "improves performance by utilizing the fast CPU-to-RAM access.\n"
                "Rendering technique:\n"
                " - current frame:\n"
                "     - compute sprite positions\n"
                "     - store the background under each all sprites before drawing them\n"
                "     - draw all sprites\n"
                " - next frame\n"
                "     - restore all previously stored background patches\n"
                "     - compute sprite positions\n"
                "     - store the background under each all sprites before drawing them\n"
                "     - draw all sprites\n"
                " - next frame (repeat) ...",
                draw_target, vsync);
        } else {
            initialized = initialize(mode,
                "Sprites animation with per-sprite background restoration.\n"
                "EGA can use back buffer in RAM or back page in VRAM as a target (staging area)\n"
                "for the drawing routines before displaying the final result on screen.\n"
                "This test run utilizes the VRAM BACK PAGE which saves 32Kb of RAM but at the\n"
                "expense of additional overhead from accessing VRAM through the bus connecting\n"
                "CPU to video card.\n"
                "Rendering technique:\n"
                " - current frame:\n"
                "     - compute sprite positions\n"
                "     - store the background under each all sprites before drawing them\n"
                "     - draw all sprites\n"
                " - next frame\n"
                "     - restore all previously stored background patches\n"
                "     - compute sprite positions\n"
                "     - store the background under each all sprites before drawing them\n"
                "     - draw all sprites\n"
                " - next frame (repeat) ...",
                draw_target, vsync);
        }
    } else if (mode == VGA_X || mode == VGA_Y) {
        if (draw_target == GFX_RAM_BACK_BUFFER) {
            initialized = initialize(mode,
                "Sprites animation with per-sprite background restoration.\n"
                "VGA modes X and Y can use back buffer in RAM or back page in VRAM as a target\n"
                "(staging area) for the drawing routines before displaying the final result on\n"
                "screen.\n"
                "This test run utilizes the RAM BACK BUFFER which requires 76.8Kb of RAM for VGA\n"
                "mode X and 64Kb for VGA mode Y but improves performance by utilizing the fast\n"
                "CPU-to-RAM access.\n"
                "Rendering technique:\n"
                " - current frame:\n"
                "     - compute sprite positions\n"
                "     - store the background under each all sprites before drawing them\n"
                "     - draw all sprites\n"
                " - next frame\n"
                "     - restore all previously stored background patches\n"
                "     - compute sprite positions\n"
                "     - store the background under each all sprites before drawing them",
                draw_target, vsync);

        } else {
            initialized = initialize(mode,
                "Sprites animation with per-sprite background restoration.\n"
                "VGA modes X and Y can use back buffer in RAM or back page in VRAM as a target\n"
                "(staging area) for the drawing routines before displaying the final result on\n"
                "screen.\n"
                "This test run utilizes the VRAM BACK PAGE which saves 76.8Kb of RAM for VGA\n"
                "mode X and 64Kb for VGA mode Y but at the expense of additional overhead from\n"
                "accessing VRAM through the bus connecting CPU to video card.\n"
                "Rendering technique:\n"
                " - current frame:\n"
                "     - compute sprite positions\n"
                "     - store the background under each all sprites before drawing them\n"
                "     - draw all sprites\n"
                " - next frame\n"
                "     - restore all previously stored background patches\n"
                "     - compute sprite positions\n"
                "     - store the background under each all sprites before drawing them",
                draw_target, vsync);
        }
    } else {
        initialized = initialize(mode,
                "Sprites animation with per-sprite background restoration.",
                draw_target, vsync);
    }

    if (!initialized) return 0UL;

    // load background image
    if (mode == VGA_X) {
        filename = "RES/BG_VGAX.BMP";
    } else if (mode == EGA) {
        filename = "RES/BG_EGA.BMP";
    } else {
        filename = "RES/BG.BMP";
    }
    image = img_load_from_file(filename, 0, 0, 0, 0);
    if (!image) { printf("Failed to load %s\n", filename); return; }

    // set palette
    img_set_palette(image, mode);

    // draw background
    img_draw(image, mode);
    if (draw_target == GFX_VRAM_BACK_PAGE) {
        if (mode == EGA) {
            ega_flip_buffers();
        } else if (mode == VGA_X || mode == VGA_Y) {
            vga_flip_buffers();
        }
        img_draw(image, mode);
    }
    img_free(image);

    // load foreground sprite
    filename = (mode == EGA) ? "RES/SPR_EGA.BMP" : "RES/SPR.BMP";
    image = img_load_from_file(filename, 0, 0, 0, 0);
    if (!image) { printf("Failed to load %s\n", filename); return; }
    sprite = spr_create_from_image(image, 0);
    img_free(image);

    hw = sprite->width/2;
    hh = sprite->height/2;

    // create buffers for storing and restoring the background under each sprite
    for (i = 0; i < 50; i++) {
        bg_sprites[i] = spr_create(sprite->width, sprite->height);
    }
    if ((mode == EGA || mode == VGA_X || mode == VGA_Y) && draw_target == GFX_VRAM_BACK_PAGE) {
        for (i = 0; i < 50; i++) {
            bg_sprites2[i] = spr_create(sprite->width, sprite->height);
        }
    }

    // seed random number generator
    srand((unsigned int)time(NULL));

    // initialize random positions and velocities for each sprite
    for (i = 0; i < num_sprites; i++) {
        // random position within screen bounds
        x[i] = hw + (rand() % (GFX_SCREEN_WIDTH - 2 * hw));
        y[i] = hh + (rand() % (GFX_SCREEN_HEIGHT - 2 * hh));

        // random velocity (-2 to +2, but not 0)
        dx[i] = (rand() % 5) - 2;
        if (dx[i] == 0) dx[i] = 1;
        dy[i] = (rand() % 5) - 2;
        if (dy[i] == 0) dy[i] = 1;
    }

    start_time = clock();

    {
        int frame;
        for (frame = 0; frame < 100; frame++) {
            if (frame > 0) {
                // restore background for each sprite from data captured in the previous frame
                for (i = 0; i < num_sprites; i++) {
                   spr_restore_background(bg_sprites[i], x[i], y[i]);
                }

                if ((mode == EGA || mode == VGA_X || mode == VGA_Y) && draw_target == GFX_VRAM_BACK_PAGE) {
                    // store background for each sprite at positions from the previous frame
                    // to patch the previous screen page (which becomes a back page after flip
                    // at the end of the frame)
                    for (i = 0; i < num_sprites; i++) {
                        x2[i] = x[i];
                        y2[i] = y[i];
                        spr_store_background(bg_sprites2[i], x2[i], y2[i]);
                    }
                }
            }

            // calculate new sprite positions and store background under each sprite
            for (i = 0; i < num_sprites; i++) {
                x[i] += dx[i];
                y[i] += dy[i];

                // bounce off screen edges
                if (x[i] <= hw || x[i] >= (int)GFX_SCREEN_WIDTH - hw) {
                    dx[i] = -dx[i];
                    x[i] = (x[i] <= hw) ? hw : GFX_SCREEN_WIDTH - hw;
                }
                if (y[i] <= hh || y[i] >= (int)GFX_SCREEN_HEIGHT - hh) {
                    dy[i] = -dy[i];
                    y[i] = (y[i] <= hh) ? hh : GFX_SCREEN_HEIGHT - hh;
                }

                // store the region under sprite before drawing it
                spr_store_background(bg_sprites[i], x[i], y[i]);
            }

            // draw sprite in back buffer at calculated
            // position with transparency and clipping
            for (i = 0; i < num_sprites; i++) {
                spr_draw(sprite, x[i], y[i], SPR_FLAG_CLIP);
            }

            // write back buffer to video memory
            switch (mode) {
                case CGA: cga_flip_buffers(); break;
                case EGA: ega_flip_buffers(); break;
                case VGA_13H:
                case VGA_X:
                case VGA_Y:
                    vga_flip_buffers(); break;
            }

            if ((mode == EGA || mode == VGA_X || mode == VGA_Y) && draw_target == GFX_VRAM_BACK_PAGE && frame > 0) {
                // restore background for the screen page that is now back page
                // after the page flip above
                for (i = 0; i < num_sprites; i++) {
                    spr_restore_background(bg_sprites2[i], x2[i], y2[i]);
                }
            }
        }
    }

    // calculate total test execution time
    elapsed_time = ((clock() - start_time) * 1000L) / CLOCKS_PER_SEC;

    // free allocated memory to prevent leaks
    for (i = 0; i < 50; i++) {
        spr_free(bg_sprites[i]);
    }
    if ((mode == EGA || mode == VGA_X || mode == VGA_Y) && draw_target == GFX_VRAM_BACK_PAGE) {
        for (i = 0; i < 50; i++) {
            spr_free(bg_sprites2[i]);
        }
    }

    spr_free(sprite);

    {
        char msg[150];
        // framerate × 10 = (frames × 10 × 1000) / elapsed_ms = (100 × 10 × 1000) / elapsed_time
        unsigned long fps_x10 = (elapsed_time > 0) ? (1000UL * 1000UL / elapsed_time) : 0UL;
        sprintf(msg, "Sprites animation with per-sprite background restoration test PASSED.\n"
                    "%d sprites, %lu.%lu FPS", num_sprites, fps_x10 / 10UL, fps_x10 % 10UL);
        deinitialize(mode, msg);
        return fps_x10;
    }
}

unsigned long test_animation_with_single_pass_background_restoration(gfx_mode_t mode,
                int num_sprites, gfx_draw_target_t draw_target, int vsync) {
    img_t *bg_image, *fg_image;
    spr_t *sprite;
    int i, frame, x[50], y[50], dx[50], dy[50], hw, hh, initialized;
    clock_t start_time;
    unsigned long elapsed_time;
    char *filename;
    // use get_region/set_region with native format buffer for all modes
    unsigned char huge *bg_pixels = NULL;
    gfx_region_t bg_region;
    gfx_rectangle_t src_rect, dst_rect;

    if (mode == EGA) {
        if (draw_target == GFX_RAM_BACK_BUFFER) {
            initialized = initialize(mode,
                "Sprites animation with single-pass background restoration.\n"
                "EGA can use back buffer in RAM or back page in VRAM as a target (staging area)\n"
                "for the drawing routines before displaying the final result on screen.\n"
                "This test run utilizes the RAM BACK BUFFER which requires 32Kb of RAM but\n"
                "improves performance by utilizing the fast CPU-to-RAM access.\n"
                "Drawing technique - background is drawn at the beginning of each frame and then\n"
                "all sprites are drawn on top of it.",
                draw_target, vsync);
        } else {
            initialized = initialize(mode,
                "Sprites animation with single-pass background restoration.\n"
                "EGA can use back buffer in RAM or back page in VRAM as a target (staging area)\n"
                "for the drawing routines before displaying the final result on screen.\n"
                "This test run utilizes the VRAM BACK PAGE which saves 32Kb of RAM but at the\n"
                "expense of additional overhead from accessing VRAM through the bus connecting\n"
                "CPU to video card.\n"
                "Drawing technique - background is drawn at the beginning of each frame and then\n"
                "all sprites are drawn on top of it.",
                draw_target, vsync);
        }
    } else if (mode == VGA_X || mode == VGA_Y) {
        if (draw_target == GFX_RAM_BACK_BUFFER) {
            initialized = initialize(mode,
                "Sprites animation with single-pass background restoration.\n"
                "VGA modes X and Y can use back buffer in RAM or back page in VRAM as a target\n"
                "(staging area) for the drawing routines before displaying the final result on\n"
                "screen.\n"
                "This test utilizes the RAM BACK BUFFER which requires 76.8Kb of RAM for VGA\n"
                "mode X and 64Kb for VGA mode Y but improves performance by utilizing the fast\n"
                "CPU-to-RAM access.\n"
                "Drawing technique - background is drawn at the beginning of each frame and then\n"
                "all sprites are drawn on top of it.",
                draw_target, vsync);

        } else {
            initialized = initialize(mode,
                "Sprites animation with single-pass background restoration.\n"
                "VGA modes X and Y can use back buffer in RAM or back page in VRAM as a target\n"
                "(staging area) for the drawing routines before displaying the final result on\n"
                "screen.\n"
                "This test run utilizes the VRAM BACK PAGE which saves 76.8Kb of RAM for VGA\n"
                "mode X and 64Kb for VGA mode Y but at the expense of additional overhead from\n"
                "accessing VRAM through the bus connecting CPU to video card.\n"
                "Drawing technique - background is drawn at the beginning of each frame and then\n"
                "the beginning of each frame and then sprites are drawn on top of it.",
                draw_target, vsync);
        }
    } else {
        initialized = initialize(mode,
                "Sprites animation with single-pass background restoration.",
                draw_target, vsync);
    }

    if (!initialized) return 0UL;

    // load background image
    if (mode == VGA_X) {
        filename = "RES/BG_VGAX.BMP";
    } else if (mode == EGA) {
        filename = "RES/BG_EGA.BMP";
    } else {
        filename = "RES/BG.BMP";
    }
    bg_image = img_load_from_file(filename, 0, 0, 0, 0);
    if (!bg_image) { printf("Failed to load %s\n", filename); return; }

    // set palette
    img_set_palette(bg_image, mode);

    // draw background image to back buffer
    img_draw(bg_image, mode);

    // save a copy of the back buffer for quick restoration in each frame
    // store background
    {
        // allocate buffer
        unsigned long buffer_size;
        if (mode == CGA) {
            buffer_size = CGA_BUFFER_SIZE;
        } else if (mode == EGA) {
            buffer_size = 4UL * EGA_PLANE_SIZE;
        } else if (mode == VGA_13H) {
            buffer_size = VGA_13H_PAGE_SIZE;
        } else { // VGA-X/Y
            buffer_size = 4UL * ((mode == VGA_X) ? VGA_X_PAGE_SIZE : VGA_Y_PAGE_SIZE);
        }
        bg_pixels = (unsigned char huge *)farmalloc(buffer_size);

        // set up region descriptor for fullscreen
        bg_region.pixels = bg_pixels;
        bg_region.spans = NULL;
        bg_region.layout = GFX_REGION_SCREEN;
        bg_region.width = GFX_SCREEN_WIDTH;
        bg_region.height = GFX_SCREEN_HEIGHT;
        // set up rectangles for fullscreen copy
        src_rect.min_x = src_rect.min_y = 0;
        src_rect.max_x = GFX_SCREEN_WIDTH - 1;
        src_rect.max_y = GFX_SCREEN_HEIGHT - 1;
        dst_rect.min_x = dst_rect.min_y = 0;
        dst_rect.max_x = GFX_SCREEN_WIDTH - 1;
        dst_rect.max_y = GFX_SCREEN_HEIGHT - 1;

        // capture fullscreen in native format using get_region
        switch (mode) {
            case CGA: cga_get_region(&bg_region, &src_rect, &dst_rect); break;
            case EGA: ega_get_region(&bg_region, &src_rect, &dst_rect); break;
            case VGA_13H:
            case VGA_X:
            case VGA_Y: vga_get_region(&bg_region, &src_rect, &dst_rect); break;
        }
    }

    img_free(bg_image);
    bg_image = NULL;

    // load foreground sprite
    {
        char *filename = (mode == EGA) ? "RES/SPR_EGA.BMP" : "RES/SPR.BMP";
        fg_image = img_load_from_file(filename, 0, 0, 0, 0);
        if (!fg_image) { printf("Failed to load %s\n", filename); return; }
        sprite = spr_create_from_image(fg_image, 0);
        img_free(fg_image);
    }

    hw = sprite->width/2;
    hh = sprite->height/2;

    // seed random number generator
    srand((unsigned int)time(NULL));

    // initialize random positions and velocities for each sprite
    for (i = 0; i < num_sprites; i++) {
        // random position within screen bounds
        x[i] = hw + (rand() % (GFX_SCREEN_WIDTH - 2 * hw));
        y[i] = hh + (rand() % (GFX_SCREEN_HEIGHT - 2 * hh));

        // random velocity (-2 to +2, but not 0)
        dx[i] = (rand() % 5) - 2;
        if (dx[i] == 0) dx[i] = 1;
        dy[i] = (rand() % 5) - 2;
        if (dy[i] == 0) dy[i] = 1;
    }

    start_time = clock();

    for (frame = 0; frame < NUM_FRAMES; frame++) {
        // draw background using set_region for all modes (fullscreen fast path)
        switch (mode) {
            case CGA: cga_set_region(&bg_region, &src_rect, &dst_rect); break;
            case EGA: ega_set_region(&bg_region, &src_rect, &dst_rect); break;
            case VGA_13H:
            case VGA_X:
            case VGA_Y: vga_set_region(&bg_region, &src_rect, &dst_rect); break;
        }

        // sprite positions
        for (i = 0; i < num_sprites; i++) {
            // calculate new position
            x[i] += dx[i];
            y[i] += dy[i];

            // bounce off screen edges
            if (x[i] <= hw || x[i] >= (int)GFX_SCREEN_WIDTH - hw) {
                dx[i] = -dx[i];
                x[i] = (x[i] <= hw) ? hw : GFX_SCREEN_WIDTH - hw;
            }
            if (y[i] <= hh || y[i] >= (int)GFX_SCREEN_HEIGHT - hh) {
                dy[i] = -dy[i];
                y[i] = (y[i] <= hh) ? hh : GFX_SCREEN_HEIGHT - hh;
            }
        }

        // draw sprite in back buffer at calculated
        // position with transparency and clipping
        for (i = 0; i < num_sprites; i++) {
            spr_draw(sprite, x[i], y[i], SPR_FLAG_CLIP);
        }

        // write back buffer to video memory
        switch (mode) {
            case CGA: cga_flip_buffers(); break;
            case EGA: ega_flip_buffers(); break;
            case VGA_13H:
            case VGA_X:
            case VGA_Y:
                vga_flip_buffers(); break;
        }
    }

    // calculate total test execution time
    elapsed_time = ((clock() - start_time) * 1000L) / CLOCKS_PER_SEC;

    // free region buffer (used by all modes)
    if (bg_pixels) {
        farfree(bg_pixels);
    }

    spr_free(sprite);

    {
        char msg[150];
        // framerate × 10 = (frames × 10 × 1000) / elapsed_ms = (100 × 10 × 1000) / elapsed_time
        unsigned long fps_x10 = (elapsed_time > 0) ? (1000UL * 1000UL / elapsed_time) : 0UL;
        sprintf(msg, "Sprite animation with single-pass background restoration test PASSED.\n"
                    "%d sprites, %lu.%lu FPS", num_sprites, fps_x10 / 10UL, fps_x10 % 10UL);
        deinitialize(mode, msg);
        return fps_x10;
    }
}

int main(int argc, char **argv) {
    gfx_mode_t mode;
    int vsync = 1;
    int i;
    unsigned long fps_x10;

    if (argc < 2) goto exit;

    // parse graphics mode (first argument)
    if (strcmp(argv[1], "CGA") == 0 || strcmp(argv[1], "cga") == 0) {mode = CGA;}
    else if (strcmp(argv[1], "EGA") == 0 || strcmp(argv[1], "ega") == 0) {mode = EGA;}
    else if (strcmp(argv[1], "VGA") == 0 || strcmp(argv[1], "vga") == 0) {mode = VGA_13H;}
    else if (strcmp(argv[1], "VGA-X") == 0 || strcmp(argv[1], "vga-x") == 0) {mode = VGA_X;}
    else if (strcmp(argv[1], "VGA-Y") == 0 || strcmp(argv[1], "vga-y") == 0) {mode = VGA_Y;}
    else {goto exit;}

    // check for optional NO-VSYNC argument
    for (i = 2; i < argc; i++) {
        if (strcmp(argv[i], "NO-VSYNC") == 0 || strcmp(argv[i], "no-vsync") == 0) {
            vsync = 0;
            break;
        }
    }

    test_basic_drawing(mode, vsync);

    // no background restoration
    fps_x10 = test_animation_without_background_restoration(mode, 10, GFX_RAM_BACK_BUFFER, vsync);
    store_fps_result("no background restoration", 
                     (mode == EGA || mode == VGA_X || mode == VGA_Y) ? "RAM back buffer" : "", 10, fps_x10);

    if (mode == EGA || mode == VGA_X || mode == VGA_Y) {
        fps_x10 = test_animation_without_background_restoration(mode, 10, GFX_VRAM_BACK_PAGE, vsync);
        store_fps_result("no background restoration", "VRAM back page", 10, fps_x10);
    }

    fps_x10 = test_animation_without_background_restoration(mode, 50, GFX_RAM_BACK_BUFFER, vsync);
    store_fps_result("no background restoration", 
                     (mode == EGA || mode == VGA_X || mode == VGA_Y) ? "RAM back buffer" : "", 50, fps_x10);

    if (mode == EGA || mode == VGA_X || mode == VGA_Y) {
        fps_x10 = test_animation_without_background_restoration(mode, 50, GFX_VRAM_BACK_PAGE, vsync);
        store_fps_result("no background restoration", "VRAM back page", 50, fps_x10);
    }

    // multi-pass background restoration
    fps_x10 = test_animation_with_per_sprite_background_restoration(mode, 10, GFX_RAM_BACK_BUFFER, vsync);
    store_fps_result("per-sprite background restoration", 
                     (mode == EGA || mode == VGA_X || mode == VGA_Y) ? "RAM back buffer" : "", 10, fps_x10);

    if (mode == EGA || mode == VGA_X || mode == VGA_Y) {
        fps_x10 = test_animation_with_per_sprite_background_restoration(mode, 10, GFX_VRAM_BACK_PAGE, vsync);
        store_fps_result("per-sprite background restoration", "VRAM back page", 10, fps_x10);
    }

    fps_x10 = test_animation_with_per_sprite_background_restoration(mode, 50, GFX_RAM_BACK_BUFFER, vsync);
    store_fps_result("per-sprite background restoration", 
                     (mode == EGA || mode == VGA_X || mode == VGA_Y) ? "RAM back buffer" : "", 50, fps_x10);

    if (mode == EGA || mode == VGA_X || mode == VGA_Y) {
        fps_x10 = test_animation_with_per_sprite_background_restoration(mode, 50, GFX_VRAM_BACK_PAGE, vsync);
        store_fps_result("per-sprite background restoration", "VRAM back page", 50, fps_x10);
    }

    // single-pass background restoration
    fps_x10 = test_animation_with_single_pass_background_restoration(mode, 10, GFX_RAM_BACK_BUFFER, vsync);
    store_fps_result("single-pass background restoration", 
                     (mode == EGA || mode == VGA_X || mode == VGA_Y) ? "RAM back buffer" : "", 10, fps_x10);

    if (mode == EGA || mode == VGA_X || mode == VGA_Y) {
        fps_x10 = test_animation_with_single_pass_background_restoration(mode, 10, GFX_VRAM_BACK_PAGE, vsync);
        store_fps_result("single-pass background restoration", "VRAM back page", 10, fps_x10);
    }

    fps_x10 = test_animation_with_single_pass_background_restoration(mode, 50, GFX_RAM_BACK_BUFFER, vsync);
    store_fps_result("single-pass background restoration", 
                     (mode == EGA || mode == VGA_X || mode == VGA_Y) ? "RAM back buffer" : "", 50, fps_x10);

    if (mode == EGA || mode == VGA_X || mode == VGA_Y) {
        fps_x10 = test_animation_with_single_pass_background_restoration(mode, 50, GFX_VRAM_BACK_PAGE, vsync);
        store_fps_result("single-pass background restoration", "VRAM back page", 50, fps_x10);
    }

    display_results(mode, vsync);

    return initialization_failed ? 1 : 0;

exit:
    printf("Usage: %s [CGA|EGA|VGA|VGA-X|VGA-Y] [NO-VSYNC]\n\n", argv[0]);
    printf("For performance benchmarking use the NO-VSYNC command-line argument to avoid\n"
       "vertical sync which caps the frame rate to the monitor's refresh rate.\n");
    return 1;
}
