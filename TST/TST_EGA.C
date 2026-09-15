// tests EGA functions and capabilities
//
// EGA (Enhanced Graphics Adapter) notes:
// - EGA operates in 320x200 16-color mode with 32KB video memory at 0xA0000
// - uses planar memory architecture: 4 color planes (red, green, blue, intensity)
//      - each plane contains 1 bit per pixel for that color component
//      - color value = combination of bits from all 4 planes
// - 16 simultaneous colors from 64-color palette (6-bit RGB: 2 bits per component)

#include <conio.h>  // getch - keyboard input for DOS
#include <time.h>   // clock functions for animation timing
#include <stdio.h>  // standard I/O functions

#include "gfx.h"
#include "ega.h"

#define ENTER_KEY 13

// grayscale palette for monochrome effect
static const unsigned char grayscale_palette[16] = {
    0, 7, 56, 7, 56, 7, 56, 7, 0, 7, 56, 7, 56, 7, 56, 7
};

void wait_for_seconds(int seconds) {
    clock_t start_time = clock();
    clock_t end_time = start_time + (seconds * CLOCKS_PER_SEC);
    while (clock() < end_time) {}
}

// test 1: pixel operations
void pixel_operations(void) {
    int x, y, color;
    unsigned char read_color;

    printf("Test 1: Pixel set/get operations.\n");
    printf("(Press any key to continue...)\n");
    getch();
    // initialize EGA 320x200 16-color graphics mode
    if (!ega_initialize(GFX_RAM_BACK_BUFFER)) {
        printf("Failed to initialize EGA mode.\n");
        return;
    }

    // test setting and getting pixels with EGA planar addressing
    for (y = 20; y < 50; y++) {
        for (x = 10; x < 50; x++) {
            color = ((x + y) % 16);

            // write to multiple color planes simultaneously
            ega_set_pixel(x, y, color);

            // verify pixel was set correctly
            read_color = ega_get_pixel(x, y);
            if (read_color != color) {
                ega_deinitialize();
                printf("ERROR: Pixel mismatch at (%d,%d): expected %d, got %d\n", 
                       x, y, color, read_color);
                return;
            }
        }
    }

    // copy all 4 color planes to EGA video memory
    ega_flip_buffers();

    wait_for_seconds(2);
    ega_deinitialize();
    printf("Pixel operations test PASSED.\n");
    printf("(Press any key to continue...)\n\n");
    getch();
}

// test 2: pixel operations using direct buffer access
void pixel_operations_2(void) {
    unsigned char **planes;

    printf("Test 2: Pixel operations using direct buffer access.\n");
    printf("(Press any key to continue...)\n");
    getch();
    // initialize EGA 320x200 16-color graphics mode
    if (!ega_initialize(GFX_RAM_BACK_BUFFER)) {
        printf("Failed to initialize EGA mode.\n");
        return;
    }

    planes = ega_get_planar_back_buffer();
    if (!planes) {
        ega_deinitialize();
        printf("ERROR: Failed to get planar back buffer pointers\n");
        return;
    }

    // start from a known state so raw byte comparisons are deterministic
    ega_clear_back_buffer(0);

    // write raw plane bytes using the documented planar layout: 4 planes of
    // EGA_PLANE_SIZE bytes, offset = y * 40 + (x >> 3), 1 bit per pixel per
    // plane packed MSB-first, plane N holds color bit N
    planes[0][0] = 0x80;  // (0,0) bit in plane 0
    planes[2][0] = 0x80;  // (0,0) bit in plane 2 -> color 5 (0101b)
    planes[3][40] = 0xFF; // (0..7,1) bits in plane 3 -> color 8 (1000b)

    // verify through the pixel API that direct writes match the planar layout
    if (ega_get_pixel(0, 0) != 5 ||
        ega_get_pixel(1, 0) != 0 ||
        ega_get_pixel(0, 1) != 8 ||
        ega_get_pixel(7, 1) != 8) {
        ega_deinitialize();
        printf("ERROR: Direct buffer write does not match pixel API read\n");
        return;
    }

    // reverse direction: an API write must set the computed bit in all planes
    ega_set_pixel(8, 0, 15); // white -> byte 1, bit 7 of every plane
    if (planes[0][1] != 0x80 ||
        planes[1][1] != 0x80 ||
        planes[2][1] != 0x80 ||
        planes[3][1] != 0x80) {
        ega_deinitialize();
        printf("ERROR: Pixel API write does not match direct buffer layout\n");
        return;
    }

    wait_for_seconds(2);
    ega_deinitialize();
    printf("Pixel operations test PASSED.\n");
    printf("(Press any key to continue...)\n\n");
    getch();
}

// test 3: buffer pointer operations
void buffer_pointers(void) {
    const unsigned char * const *back_ptr; // pointer to array of 4 plane pointers

    printf("Test 3: Buffer pointer operations.\n");
    printf("(Press any key to continue...)\n");
    getch();

    // initialize EGA 320x200 16-color graphics mode
    if (!ega_initialize(GFX_RAM_BACK_BUFFER)) {
        printf("Failed to initialize EGA mode.\n");
        return;
    }

    // get direct access pointer to back buffer
    // enables direct memory operations on off-screen buffer
    back_ptr = ega_get_planar_back_buffer();

    if (!back_ptr) {
        ega_deinitialize();
        printf("ERROR: Failed to get buffer pointers\n");
        return;
    }

    // clear back buffer using fast memory operations
    // this sets all 64,000 bytes (320x200) to black (color index 0)
    ega_clear_back_buffer(0);
    ega_flip_buffers(); 

    if (back_ptr[0][0] != 0x00) {
        printf("WARNING: Back buffer direct access may not reflect expected pattern\n");
        getch();
        wait_for_seconds(2);
        ega_deinitialize();
        printf("Buffer pointer operations test FAILED.\n");
        printf("(Press any key to continue...)\n\n");
        getch();
        return;
    }

    wait_for_seconds(2);
    ega_deinitialize();
    printf("Buffer pointer operations test PASSED.\n");
    printf("(Press any key to continue...)\n\n");
    getch();
}

// test 4: planar architecture demonstration
void planar_operations(void) {
    unsigned int x, y;
    unsigned char color;

    printf("Test 4: EGA planar architecture demonstration.\n");
    printf("(Press any key to continue...)\n");
    getch();
    // initialize EGA 320x200 16-color graphics mode
    if (!ega_initialize(GFX_RAM_BACK_BUFFER)) {
        printf("Failed to initialize EGA mode.\n");
        return;
    }

    // demonstrate individual color planes

    // draw red component (plane 2) - color 4 = red plane only
    for (y = 0; y < 50; y++) {
        for (x = 0; x < 160; x++) {
            ega_set_pixel(x, y, 4); // red only
        }
    }

    // draw green component (plane 1) - color 2 = green plane only
    for (y = 50; y < 100; y++) {
        for (x = 0; x < 160; x++) {
            ega_set_pixel(x, y, 2); // green only
        }
    }

    // draw blue component (plane 0) - color 1 = blue plane only
    for (y = 100; y < 150; y++) {
        for (x = 0; x < 160; x++) {
            ega_set_pixel(x, y, 1); // blue only
        }
    }

    // demonstrate combined color planes

    for (y = 0; y < 50; y++) {
        for (x = 160; x < 320; x++) {
            ega_set_pixel(x, y, 7); // white (all RGB planes)
        }
    }

    for (y = 50; y < 100; y++) {
        for (x = 160; x < 320; x++) {
            ega_set_pixel(x, y, 6); // yellow (red + green)
        }
    }

    for (y = 100; y < 150; y++) {
        for (x = 160; x < 320; x++) {
            ega_set_pixel(x, y, 5); // magenta (red + blue)
        }
    }

    ega_flip_buffers();

    wait_for_seconds(2);
    ega_deinitialize();
    printf("Planar operations test PASSED.\n");
    printf("(Press any key to continue...)\n\n");
    getch();
}

// test 5: palette switching - demonstrates EGA palette animation
void palette_switching(void) {
    unsigned int i, x, y, color, palette_index, switch_interval;
    clock_t last_change, current_time, next_switch;

    palette_index = 0;

    printf("Test 5: Palette switching.\n");
    printf("(Press any key to continue...)\n");
    getch();
    // initialize EGA 320x200 16-color graphics mode
    if (!ega_initialize(GFX_RAM_BACK_BUFFER)) {
        printf("Failed to initialize EGA mode.\n");
        return;
    }

    switch_interval = 1; // second
  
    last_change = clock();
    next_switch = last_change + (switch_interval * CLOCKS_PER_SEC);

    // Draw the 16-color test pattern once. The demo only reprograms EGA palette
    // registers, so the framebuffer is never redrawn or re-flipped - the
    // palette change recolors the frame already shown on screen.
    for (y = 0; y < GFX_SCREEN_HEIGHT; y++) {
        color = (y / 12) % 16;
        for (x = 0; x < GFX_SCREEN_WIDTH; x++) {
            ega_set_pixel(x, y, color);
        }
    }
    ega_flip_buffers();

    i = 0;
    while (i < 5) {
        // Toggle between default and grayscale palettes on the timer. The
        // palette register write instantly recolors the displayed frame.
        current_time = clock();
        if (current_time >= next_switch) {
            palette_index = (palette_index + 1) % 2;
            if (palette_index == 1) {
                ega_set_palette(grayscale_palette, 16);
            } else {
                ega_reset_palette();
            }
            next_switch = current_time + (switch_interval * CLOCKS_PER_SEC);
            i++;
        }
    }

    ega_clear_screen();
    ega_reset_palette();

    wait_for_seconds(2);
    ega_deinitialize();
    printf("Palette switching test PASSED.\n");
    printf("(Press any key to continue...)\n\n");
    getch();
}

// test 6: performance benchmark - measures EGA drawing speed
void performance_benchmark(void) {
    clock_t start_time, end_time;
    unsigned long elapsed_cs;  // elapsed time in centiseconds (1/100 sec)
    unsigned long fps_x10;     // framerate × 10
    unsigned int x, y, frames = 0;

    printf("Test 6: Performance benchmark for 5 seconds.\n");
    printf("(Press any key to continue...)\n");
    getch();
    // initialize EGA 320x200 16-color graphics mode
    if (!ega_initialize(GFX_RAM_BACK_BUFFER)) {
        printf("Failed to initialize EGA mode.\n");
        return;
    }

    start_time = clock();
    end_time = start_time + (5 * CLOCKS_PER_SEC);

    while (clock() < end_time) {
        // draw animated pattern
        for (y = 0; y < GFX_SCREEN_HEIGHT; y++) {
            for (x = 0; x < GFX_SCREEN_WIDTH; x++) {
                unsigned int color = ((x + y + frames) / 8) % 16;
                ega_set_pixel(x, y, color);
            }
        }

        ega_flip_buffers();
        frames++;
    }

    // elapsed time in centiseconds (1/100 sec) for integer display
    elapsed_cs = ((unsigned long)(clock() - start_time) * 100UL) / CLOCKS_PER_SEC;
    // framerate × 10 = (frames × 10 × CLOCKS_PER_SEC) / elapsed_ticks
    fps_x10 = ((unsigned long)frames * 10UL * CLOCKS_PER_SEC) / (unsigned long)(clock() - start_time);

    ega_deinitialize();
    printf("Performance benchmark completed: %u frames in %lu.%02lu seconds (%lu.%lu FPS).\n", 
           frames, elapsed_cs / 100UL, elapsed_cs % 100UL, fps_x10 / 10UL, fps_x10 % 10UL);
}

int main(void) {
    pixel_operations();
    pixel_operations_2();
    buffer_pointers();
    planar_operations();
    palette_switching();
    performance_benchmark();

    return 0;
}
 