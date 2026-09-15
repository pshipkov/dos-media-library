// tests VGA functions and capabilities

#include <conio.h>  // getch - keyboard input for DOS
#include <time.h>   // clock functions for animation timing
#include <stdio.h>  // standard I/O functions

#include "gfx.h"
#include "vga.h"

#define ENTER_KEY 13

void wait_for_seconds(int seconds) {
    clock_t start_time = clock();
    clock_t end_time = start_time + (seconds * CLOCKS_PER_SEC);
    while (clock() < end_time) {}
}

// test 1: pixel operations
void pixel_operations(void) {
    unsigned int x, y, color;
    unsigned char read_color;

    printf("Test 1: Pixel set/get operations.\n");
    printf("(Press any key to continue...)\n");
    getch();

    // initialize VGA graphics mode
    if (!vga_initialize(VGA_13H, GFX_RAM_BACK_BUFFER)) {
        printf("Failed to initialize VGA mode.\n");
        return;
    }

    // test setting and getting pixels
    for (y = 20; y < 50; y++) {
        for (x = 10; x < 50; x++) {
            color = ((x + y) % 256);

            // write pixel to back buffer
            vga_set_pixel(x, y, color);

            // verify pixel was set correctly by reading from back buffer
            // this tests the memory write operation was successful
            // reads from the same address calculation as the write
            read_color = vga_get_pixel(x, y);
            if (read_color != color) {
                vga_deinitialize();
                printf("ERROR: Pixel mismatch at (%d,%d): expected %d, got %d\n", 
                       x, y, color, read_color);
                return;
            }
        }
    }

    // copy back buffer to video memory with vsync synchronization
    vga_flip_buffers();

    wait_for_seconds(2);
    vga_deinitialize();
    printf("Pixel operations test PASSED.\n");
    printf("(Press any key to continue...)\n\n");
    getch();
}

// test 2: pixel operations using direct buffer access
void pixel_operations_2(void) {
    unsigned char *back_ptr;

    printf("Test 2: Pixel operations using direct buffer access.\n");
    printf("(Press any key to continue...)\n");
    getch();

    if (!vga_initialize(VGA_13H, GFX_RAM_BACK_BUFFER)) {
        printf("Failed to initialize VGA mode.\n");
        return;
    }

    back_ptr = vga_get_back_buffer();
    if (!back_ptr) {
        vga_deinitialize();
        printf("ERROR: Failed to get back buffer pointer\n");
        return;
    }

    // write raw bytes using the documented linear layout: offset = y * 320 + x
    back_ptr[0] = 15;                          // (0,0)  white (standard EGA color)
    back_ptr[1] = 64;                          // (1,0)  darker extended palette color
    back_ptr[2] = 128;                         // (2,0)  medium extended palette color
    back_ptr[10 * GFX_SCREEN_WIDTH + 5] = 255; // (5,10) bright white

    // verify through the pixel API that direct writes landed on the right pixels
    if (vga_get_pixel(0, 0) != 15 ||
        vga_get_pixel(1, 0) != 64 ||
        vga_get_pixel(2, 0) != 128 ||
        vga_get_pixel(5, 10) != 255) {
        vga_deinitialize();
        printf("ERROR: Direct buffer write does not match pixel API read\n");
        return;
    }

    // reverse direction: an API write must land at the computed byte offset
    vga_set_pixel(7, 3, 42);
    if (back_ptr[3 * GFX_SCREEN_WIDTH + 7] != 42) {
        vga_deinitialize();
        printf("ERROR: Pixel API write does not match direct buffer layout\n");
        return;
    }

    // transfer back buffer to VGA video memory with vsync synchronization
    // waits for vertical retrace period to prevent tearing artifacts
    vga_flip_buffers();

    wait_for_seconds(2);
    vga_deinitialize();
    printf("Pixel operations test PASSED.\n");
    printf("(Press any key to continue...)\n\n");
    getch();
}

// test 3: full color spectrum
void color_spectrum(void) {
    unsigned int x, y, _y;
    unsigned char color;

    printf("Test 3: Full 256-color spectrum.\n");
    printf("(Press any key to continue...)\n");
    getch();

    if (!vga_initialize(VGA_13H, GFX_RAM_BACK_BUFFER)) {
        printf("Failed to initialize VGA mode.\n");
        return;
    }

    // create full spectrum display demonstrating 256-color capability:
    // a 16x16 grid of 20x12-pixel cells, one cell per color index 0-255
    for (y = 0; y < GFX_SCREEN_HEIGHT; y++) {
        _y = y / 12;
        if (_y > 15) _y = 15; // clamp the last 8 rows into the final band
        for (x = 0; x < GFX_SCREEN_WIDTH; x++) {
            color = (unsigned char)((_y << 4) | (x / 20));
            vga_set_pixel(x, y, color);
        }
    }

    vga_flip_buffers();

    wait_for_seconds(2);
    vga_deinitialize();
    printf("Color spectrum test PASSED.\n");
    printf("(Press any key to continue...)\n\n");
    getch();
}

// test 4: palette switching - demonstrates VGA palette animation
void palette_cycling(void) {
    unsigned char rgb[768], rgb2[768];    // RGB palette data (256 colors × 3 components)
    unsigned int i, x, y, palette_type;
    unsigned int switch_interval = 1; // second
    clock_t last_change, current_time, next_switch;

    palette_type = 0;

    printf("Test 4: Palettes switching.\n");
    printf("(Press any key to continue...)\n");
    getch();

    if (!vga_initialize(VGA_13H, GFX_RAM_BACK_BUFFER)) {
        printf("Failed to initialize VGA mode.\n");
        return;
    }

    // create rainbow gradient palette
    for (i = 0; i < 256; i++) {
        if (i < 64) {
            rgb[i*3] = 255;           // red component
            rgb[i*3+1] = i * 4;       // green component (gradient)  
            rgb[i*3+2] = 0;           // blue component
        } else if (i < 128) {
            rgb[i*3] = 255 - (i-64) * 4;
            rgb[i*3+1] = 255;
            rgb[i*3+2] = 0;
        } else if (i < 192) {
            rgb[i*3] = 0;
            rgb[i*3+1] = 255;
            rgb[i*3+2] = (i-128) * 4;
        } else {
            rgb[i*3] = 0;
            rgb[i*3+1] = 255 - (i-192) * 4;
            rgb[i*3+2] = 255;
        }
    }

    // create warm color palette using separate R,G,B arrays
    for (i = 0; i < 256; i++) {
        if (i < 85) {
            rgb2[i*3] = i * 3;          // red gradient
            rgb2[i*3+1] = 0;            // no green
            rgb2[i*3+2] = 0;            // no blue
        } else if (i < 170) {
            rgb2[i*3] = 255;            // full red
            rgb2[i*3+1] = (i - 85) * 3; // green gradient
            rgb2[i*3+2] = 0;            // no blue
        } else {
            rgb2[i*3] = 255;             // full red
            rgb2[i*3+1] = 255;           // full green  
            rgb2[i*3+2] = (i - 170) * 3; // blue gradient
        }
    }

    // program VGA DAC with second palette using separate R,G,B arrays
    // this writes to VGA DAC registers via ports 0x3C8 (index) and 0x3C9 (data)
    // each color component is 6-bit (0-63) in VGA hardware
    vga_set_palette(rgb);

    last_change = clock();
    next_switch = last_change + (switch_interval * CLOCKS_PER_SEC);

    // Draw the gradient pattern once. Color indices stay constant and only the
    // VGA DAC palette changes, so the framebuffer is never redrawn or
    // re-flipped - reprogramming the DAC recolors the frame already on screen.
    for (y = 0; y < GFX_SCREEN_HEIGHT; y++) {
        unsigned char color = y % 256;
        for (x = 0; x < GFX_SCREEN_WIDTH; x++) {
            vga_set_pixel(x, y, color);
        }
    }
    vga_flip_buffers();

    i = 0;
    while (i < 5) { // cycle palettes 5 times
        // Cycle between two palettes on the timer. Reprogramming the DAC
        // instantly recolors the displayed frame (no redraw).
        current_time = clock();
        if (current_time >= next_switch) {
            palette_type = (palette_type + 1) % 2;
            if (palette_type == 0) {
                // interleaved RGB format: 768 bytes R0,G0,B0,R1,G1,B1,...
                vga_set_palette(rgb);
            } else {
                vga_set_palette(rgb2);
            }
            next_switch = current_time + (switch_interval * CLOCKS_PER_SEC);
            i++;
        }
    }

    vga_clear_screen(0);
    vga_reset_palette(); // restore default VGA palette

    vga_deinitialize();
    printf("Palette switching test PASSED.\n");
    printf("(Press any key to continue...)\n\n");
    getch();
}

// test 5: performance benchmark - measures VGA drawing speed
void performance_benchmark(void) {
    clock_t start_time, end_time;
    unsigned long elapsed_cs;  // elapsed time in centiseconds (1/100 sec)
    unsigned long fps_x10;     // framerate × 10
    unsigned int x, y, frames = 0;

    printf("Test 5: Performance benchmark for 5 seconds.\n");
    printf("(Press any key to continue...)\n");
    getch();

    if (!vga_initialize(VGA_13H, GFX_RAM_BACK_BUFFER)) {
        printf("Failed to initialize VGA mode.\n");
        return;
    }

    start_time = clock();
    end_time = start_time + (5 * CLOCKS_PER_SEC); // 5 second test

    while (clock() < end_time) {
        // draw animated pattern to back buffer
        // this tests pixel write performance to system RAM
        for (y = 0; y < GFX_SCREEN_HEIGHT; y++) {
            for (x = 0; x < GFX_SCREEN_WIDTH; x++) {
                unsigned char color = ((x + y + frames) / 4) % 256;
                vga_set_pixel(x, y, color);
            }
        }

        vga_flip_buffers();
        frames++;
    }

    // elapsed time in centiseconds (1/100 sec) for integer display
    elapsed_cs = ((unsigned long)(clock() - start_time) * 100UL) / CLOCKS_PER_SEC;
    // framerate × 10 = (frames × 10 × CLOCKS_PER_SEC) / elapsed_ticks
    fps_x10 = ((unsigned long)frames * 10UL * CLOCKS_PER_SEC) / (unsigned long)(clock() - start_time);

    vga_deinitialize();
    printf("Performance benchmark completed: %u frames in %lu.%02lu seconds (%lu.%lu FPS).\n", 
            frames, elapsed_cs / 100UL, elapsed_cs % 100UL, fps_x10 / 10UL, fps_x10 % 10UL);
}

int main(void) {
    pixel_operations();
    pixel_operations_2();
    color_spectrum();
    palette_cycling();
    performance_benchmark();

    return 0;
}
