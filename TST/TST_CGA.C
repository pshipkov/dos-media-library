// tests CGA functions and capabilities
//
// CGA (Color Graphics Adapter) notes:
// - CGA operates in 320x200 4-color mode with 16KB video memory at 0xB8000
// - uses an interlaced memory format
//      - even scanlines (0,2,4...) are stored at offset 0x0000-0x1F3F
//      - odd scanlines (1,3,5...) are stored at offset 0x2000-0x3F3F
// - each byte contains 4 pixels (2 bits per pixel) allowing 4 colors
// - palette selection affects which 4 colors from the 16-color palette are available

#include <conio.h>  // getch - keyboard input for DOS
#include <time.h>   // clock functions for animation timing
#include <stdio.h>  // standard I/O functions

#include "gfx.h"
#include "cga.h"

#define ENTER_KEY 13

typedef struct {
	int temperature;
	int intensity;
	char *name;
} palette_combo_t;

// CGA palette combinations: demonstrates the 4 possible palette settings
// palette 0 (cool): magenta, cyan, white on black background
// palette 1 (warm): red, green, yellow on black background  
// intensity affects brightness of colors (bright vs dim)
palette_combo_t combinations[4] = {
	{CGA_PALETTE_COOL, CGA_PALETTE_BRIGHT},
	{CGA_PALETTE_COOL, CGA_PALETTE_DIM},
	{CGA_PALETTE_WARM, CGA_PALETTE_BRIGHT},
	{CGA_PALETTE_WARM, CGA_PALETTE_DIM},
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
    // initialize CGA 320x200 4-color graphics mode
    if (!cga_initialize()) {
        printf("Failed to initialize CGA mode.\n");
        return;
    }

    // test setting and getting pixels with CGA 2-bit encoding
    for (y = 20; y < 50; y++) {
        for (x = 10; x < 50; x++) {
            color = ((x + y) % 4);

            // writes pixel to back buffer using CGA bit packing
            // converts 2-bit color value into correct bit position within byte
            // uses bit shifts and masks to preserve other pixels in same byte
            cga_set_pixel(x, y, color);

            // reads pixel from back buffer
            // extracts 2-bit color value from packed byte format
            // essential for verification and collision detection
            read_color = cga_get_pixel(x, y);
            if (read_color != color) {
                cga_deinitialize();
                printf("ERROR: Pixel mismatch at (%d,%d): expected %d, got %d\n", 
                       x, y, color, read_color);
                return;
            }
        }
    }

    // copies back buffer to CGA video memory (0xB8000)
    // performs the actual display update - makes drawn pixels visible
    // handles CGA's interlaced memory layout during transfer
    cga_flip_buffers();

    wait_for_seconds(2);
    cga_deinitialize();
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
    if (!cga_initialize()) {
        printf("Failed to initialize CGA mode.\n");
        return;
    }

    back_ptr = cga_get_back_buffer();
    if (!back_ptr) {
        cga_deinitialize();
        printf("ERROR: Failed to get back buffer pointer\n");
        return;
    }

    // write raw packed bytes using the documented interleaved layout:
    // even lines at offset 0, odd lines at CGA_ODD_START, 4 pixels per
    // byte with 2-bit colors packed MSB-first
    back_ptr[0] = 0x1B;             // line 0: pixels 0,1,2,3 = colors 0,1,2,3
    back_ptr[CGA_ODD_START] = 0xE4; // line 1: pixels 0,1,2,3 = colors 3,2,1,0

    // verify through the pixel API that direct writes match the bit packing
    if (cga_get_pixel(0, 0) != 0 ||
        cga_get_pixel(1, 0) != 1 ||
        cga_get_pixel(2, 0) != 2 ||
        cga_get_pixel(3, 0) != 3 ||
        cga_get_pixel(0, 1) != 3 ||
        cga_get_pixel(1, 1) != 2 ||
        cga_get_pixel(2, 1) != 1 ||
        cga_get_pixel(3, 1) != 0) {
        cga_deinitialize();
        printf("ERROR: Direct buffer write does not match pixel API read\n");
        return;
    }

    // reverse direction: API writes filling one byte of line 2 (even bank,
    // line-in-bank 1, byte 1) must produce the computed packed value
    cga_set_pixel(4, 2, 3);
    cga_set_pixel(5, 2, 2);
    cga_set_pixel(6, 2, 1);
    cga_set_pixel(7, 2, 0);
    if (back_ptr[1 * CGA_SCANLINE_SIZE + 1] != 0xE4) {
        cga_deinitialize();
        printf("ERROR: Pixel API write does not match direct buffer layout\n");
        return;
    }

    wait_for_seconds(2);
    cga_deinitialize();
    printf("Pixel operations test PASSED.\n");
    printf("(Press any key to continue...)\n\n");
    getch();
}

// test 3: buffer pointer operations
void buffer_pointers(void) {
    const unsigned char *back_ptr;

    printf("Test 3: Buffer pointer operations.\n");
    printf("(Press any key to continue...)\n");
    getch();

    // initialize CGA 320x200 4-color graphics mode
    if (!cga_initialize()) {
        printf("Failed to initialize CGA mode.\n");
        return;
    }

    // returns pointer to system memory back buffer
    // enables direct memory operations on off-screen buffer
    back_ptr = cga_get_back_buffer();

    if (!back_ptr) {
        cga_deinitialize();
        printf("ERROR: Failed to get buffer pointers\n");
        return;
    }

    // clears the back buffer in system memory to specific color
    // color 1 = cyan (in default palette) - used to test memory pattern
    cga_clear_back_buffer(1);
    cga_flip_buffers();

    // CGA memory format verification:
    // each byte contains 4 pixels, 2 bits each
    // color 1 in all positions should produce 0x55 pattern
    // byte layout: [pixel 0] [pixel 1] [pixel 2] [pixel 3]
    // bit layout:  [7-6]     [5-4]     [3-2]     [1-0]
    // color 1:     [01]      [01]      [01]      [01]
    if (back_ptr[0] != 0x55) { // expected result: 01010101 = 0x55
        printf("WARNING: Back buffer direct access may not reflect expected pattern\n");
        getch();
        wait_for_seconds(2);
        cga_deinitialize();
        printf("Buffer pointer operations test FAILED.\n");
        printf("(Press any key to continue...)\n\n");
        getch();
        return;
    }

    wait_for_seconds(2);
    cga_deinitialize();
    printf("Buffer pointer operations test PASSED.\n");
    printf("(Press any key to continue...)\n\n");
    getch();
}

// test 4: palette switching
void palette_display(void) {
    unsigned int i, x, y, color, combo_index = 0;
    unsigned int switch_interval = 1; // second
    clock_t last_change, current_time, next_switch;

    printf("Test 4: Palettes switching.\n");
    printf("(Press any key to continue...)\n");
    getch();
    if (!cga_initialize()) {
        printf("Failed to initialize CGA mode.\n");
        return;
    }

    cga_set_palette(combinations[0].temperature, combinations[0].intensity);

    last_change = clock();
    next_switch = last_change + (switch_interval * CLOCKS_PER_SEC);

    // Draw the test pattern once. Only the CGA palette register changes during
    // the demo, so the framebuffer never needs to be redrawn or re-flipped -
    // reprogramming the palette recolors the frame already shown on screen.
    // same pixel values produce different colors with different palettes
    for (y = 0; y < GFX_SCREEN_HEIGHT; y++) {
        color = (y / 50) % 4; // create horizontal color bands
        for (x = 0; x < GFX_SCREEN_WIDTH; x++) {
            cga_set_pixel(x, y, color);
        }
    }
    cga_flip_buffers();

    i = 0;
    while(i < 4) {
        // Cycle through CGA palette combinations on the timer. The palette
        // register write instantly recolors the displayed frame (no redraw).
        // Switches between cool/warm palettes and bright/dim intensity
        current_time = clock();
        if (current_time >= next_switch) {
            combo_index = (combo_index + 1) % 4;
            cga_set_palette(combinations[combo_index].temperature,
                           combinations[combo_index].intensity);
            next_switch = current_time + (switch_interval * CLOCKS_PER_SEC);
            i++;
        }
    }

    cga_clear_screen();
    cga_set_palette(combinations[0].temperature, combinations[0].intensity);

    wait_for_seconds(2);
    cga_deinitialize();
    printf("Palette switching test PASSED.\n");
    printf("(Press any key to continue...)\n\n");
    getch();
}

// test 5: performance benchmark - measure CGA rendering speed
void performance_benchmark(void) {
    clock_t start_time, end_time;
    unsigned long elapsed_cs;  // elapsed time in centiseconds (1/100 sec)
    unsigned long fps_x10;     // framerate × 10
    unsigned int frames = 0;
    unsigned int x, y;

    printf("Test 5: Performance benchmark for 5 seconds.\n");
    printf("(Press any key to continue...)\n");
    getch();
    if (!cga_initialize()) {
        printf("Failed to initialize CGA mode.\n");
        return;
    }

    start_time = clock();
    end_time = start_time + (5 * CLOCKS_PER_SEC);

    // CGA is slower than VGA due to complex interlaced memory layout
    // each pixel write requires address calculation and bit manipulation
    while (clock() < end_time) {
        // draw animated pattern to stress-test pixel operations
        // pattern changes each frame to ensure actual memory writes occur
        for (y = 0; y < GFX_SCREEN_HEIGHT; y++) {
            for (x = 0; x < GFX_SCREEN_WIDTH; x++) {
                unsigned int color = ((x + y + frames) / 10) % 4;
                cga_set_pixel(x, y, color);
            }
        }

        cga_flip_buffers();
        frames++;
    }

    // elapsed time in centiseconds (1/100 sec) for integer display
    elapsed_cs = ((unsigned long)(clock() - start_time) * 100UL) / CLOCKS_PER_SEC;
    // framerate × 10 = (frames × 10 × CLOCKS_PER_SEC) / elapsed_ticks
    fps_x10 = ((unsigned long)frames * 10UL * CLOCKS_PER_SEC) / (unsigned long)(clock() - start_time);

    cga_deinitialize();
    printf("Performance benchmark completed: %u frames in %lu.%02lu seconds (%lu.%lu FPS).\n",
            frames, elapsed_cs / 100UL, elapsed_cs % 100UL, fps_x10 / 10UL, fps_x10 % 10UL);
}

int main(void) {

    pixel_operations();
    pixel_operations_2();
    buffer_pointers();
    palette_display();
    performance_benchmark();

    return 0;
}
