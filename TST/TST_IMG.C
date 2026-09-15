// tests all IMG (image) functions and capabilities
//
// IMG library provides:
// - BMP image loading from disk files
// - palette extraction and hardware programming
// - image drawing to graphics buffers
// - support for CGA, EGA, and VGA graphics modes

#include <conio.h>   // getch - keyboard input for DOS
#include <time.h>    // clock functions for animation timing
#include <stdio.h>   // standard I/O functions
#include <stdlib.h>  // malloc, free functions
#include <string.h>  // strcpy function

#include "gfx.h"     // utility functions
#include "clr.h"     // color helpers
#include "img_cmn.h" // image creation/loading and lifecycle
#include "img_gfx.h" // image drawing and palette functions
#include "cga.h"     // CGA graphics functions
#include "ega.h"     // EGA graphics functions
#include "vga.h"     // VGA graphics functions

#define ENTER_KEY 13  // ASCII code for ENTER key

static int initialization_failed = 0;

int initialize(gfx_mode_t mode, char *message) {
    int result = 0;

    printf("%s\n(Press any key to continue...)\n", message);
    getch();

    switch (mode) {
        case CGA: result = cga_initialize(); break;
        case EGA: result = ega_initialize(GFX_RAM_BACK_BUFFER); break;
        case VGA_13H: result = vga_initialize(mode, GFX_RAM_BACK_BUFFER); break;
    }

    if (!result) {
        initialization_failed = 1;
        switch (mode) {
            case CGA: cga_deinitialize(); break;
            case EGA: ega_deinitialize(); break;
            case VGA_13H: vga_deinitialize(); break;
        }
        printf("Failed to initialize graphics mode.\n");
    }

    return result;
}

void deinitialize(gfx_mode_t mode, char *message) {

    // return to DOS command prompt
    switch (mode) {
        case CGA: cga_deinitialize(); break;
        case EGA: ega_deinitialize(); break;
        case VGA_13H: vga_deinitialize(); break;
    }

    printf("%s\n(Press any key to continue...)\n\n", message);
    getch();
}

void wait_for_seconds(int seconds) {
    clock_t start_time = clock();
    clock_t end_time = start_time + (seconds * CLOCKS_PER_SEC);
    while (clock() < end_time) {}
}

// test 1: basic image loading and display
void test_image_loading(gfx_mode_t mode) {
    img_t *image;
    int i;

    if (!initialize(mode, "\nTest 1: Basic image loading and display.")) {
        return;
    }

    // load and display a single image
    image = img_load_from_file(mode == EGA ? "RES/BG_EGA.BMP" : "RES/BG.BMP", 0, 0, 0, 0);
    if (!image) {
        deinitialize(mode, "Failed to load BG.BMP or BG_EGA.BMP.");
        return;
    } 

    // update hardware palette and draw the image on screen
    img_set_palette(image, mode);
    img_draw(image, mode);

    if (mode == CGA) {
        cga_flip_buffers();
    } else if (mode == EGA) {
        ega_flip_buffers();
    } else if (mode == VGA_X || mode == VGA_Y || mode == VGA_13H) {
        vga_flip_buffers();
    }

    // wait 3 seconds to display the result
    wait_for_seconds(3);

    // free allocated memory to prevent leaks
    img_free(image);

    deinitialize(mode, "Image loading test PASSED.");
}

// test 2: large image loading and display with cropping and scrolling
void test_large_image_loading_with_scrolling(gfx_mode_t mode) {
    img_t *image = NULL;
    int x_offset = 0, y_offset = 0;
    unsigned int max_x_offset, max_y_offset;
    int key;
    int need_redraw = 1;
    int scroll_step = 8; // pixels to scroll per key press
    const char *filename;

    if (!initialize(mode,
    "Test 2: User controlled scrolling of a large image.\n"
    "Forces repetative loads from file as a stress-test.\n"
    "Control keys:\n"
    "- arrows: scroll image in all directions\n"
    "- +/-: increase/decrease scroll step\n"
    "- escape: exit test")) {
        return;
    }

    // determine filename based on graphics mode
    filename = (mode == EGA) ? "RES/BG2_EGA.BMP" : "RES/BG2.BMP";

    // initial image load at offset (0,0)
    image = img_load_from_file(filename, x_offset, y_offset, 0, 0);
    if (!image) {
        deinitialize(mode, "Failed to load BG2.BMP or BG2_EGA.BMP.");
        return;
    }

    // calculate maximum scroll offsets based on original image dimensions
    max_x_offset = (image->original_width > GFX_SCREEN_WIDTH) ? image->original_width - GFX_SCREEN_WIDTH : 0;
    max_y_offset = (image->original_height > GFX_SCREEN_HEIGHT) ? image->original_height - GFX_SCREEN_HEIGHT : 0;

    // set hardware palette
    img_set_palette(image, mode);

    // main scrolling loop
    while (1) {
        // redraw image when needed
        if (need_redraw) {
            // draw the image on screen
            img_draw(image, mode);

            if (mode == CGA) {
                cga_flip_buffers();
            } else if (mode == EGA) {
                ega_flip_buffers();
            } else if (mode == VGA_X || mode == VGA_Y || mode == VGA_13H) {
                vga_flip_buffers();
            }

            need_redraw = 0;
        }

        // check for keyboard input (non-blocking)
        if (kbhit()) {
            key = getch();

            // handle special keys (arrow keys return 0 followed by scan code)
            if (key == 0) {

                int old_x_offset = x_offset;
                int old_y_offset = y_offset;
                key = getch(); // get the actual scan code
  
   
                switch (key) {
                    case 72:  // Up arrow
                        if (y_offset > 0) {
                            y_offset -= scroll_step;
                            if (y_offset < 0) y_offset = 0;
                        }
                        break;

                    case 80:  // Down arrow
                        if (y_offset < max_y_offset) {
                            y_offset += scroll_step;
                            if (y_offset > max_y_offset) y_offset = max_y_offset;
                        }
                        break;

                    case 75:  // Left arrow
                        if (x_offset > 0) {
                            x_offset -= scroll_step;
                            if (x_offset < 0) x_offset = 0;
                        }
                        break;

                    case 77:  // Right arrow
                        if (x_offset < max_x_offset) {
                            x_offset += scroll_step;
                            if (x_offset > max_x_offset) x_offset = max_x_offset;
                        }
                        break;
                }

                // if offset changed, reload image data from the new position
                if (x_offset != old_x_offset || y_offset != old_y_offset) {
                    // free current image
                    img_free(image);

                    // load new rectangle from the updated offset position
                    image = img_load_from_file(filename, x_offset, y_offset, 0, 0);
                    if (!image) {
                        printf("Failed to reload image at offset (%d, %d)\n", x_offset, y_offset);
                        goto exit_loop;
                    }

                    need_redraw = 1;
                }
            } else {
                // handle regular keys
                switch (key) {
                    case 27:  // ESC key - exit
                        goto exit_loop;

                    case '+':  // Increase scroll speed
                    case '=':
                        scroll_step += 2;
                        if (scroll_step > 32) scroll_step = 32;
                        printf("Scroll step: %d pixels\n", scroll_step);
                        break;

                    case '-':  // Decrease scroll speed
                        scroll_step -= 2;
                        if (scroll_step < 1) scroll_step = 1;
                        printf("Scroll step: %d pixels\n", scroll_step);
                        break;

                    case ' ':  // Spacebar - reset to center and reload
                        {
                            int old_x_offset = x_offset;
                            int old_y_offset = y_offset;

                            x_offset = max_x_offset / 2;
                            y_offset = max_y_offset / 2;

                            // reload image from center position
                            if (x_offset != old_x_offset || y_offset != old_y_offset) {
                                img_free(image);
                                image = img_load_from_file(filename, x_offset, y_offset, 0, 0);
                                if (!image) {
                                    printf("Failed to reload image at center position (%d, %d)\n", x_offset, y_offset);
                                    goto exit_loop;
                                }
                                need_redraw = 1;
                            }
                        }
                        break;
                } 
            }
        }

        // small delay to prevent excessive CPU usage
        // in a real application, this would be part of a game loop
        delay(50);
    }

exit_loop:
    // free allocated memory to prevent leaks
    if (image) {
        img_free(image);
    }

    deinitialize(mode, "Large image scrolling with dynamic loading test PASSED.");
}

// test 3: cycling between two images
void test_images_and_palettes_cycling(gfx_mode_t mode) {
    img_t *image1, *image2;
    unsigned char *palette1 = NULL;
    unsigned char *palette2 = NULL;

    if (!initialize(mode, "Test 3: Images and palettes cycling.")) {
        return;
    }

    // load first image
    image1 = img_load_from_file(mode == EGA ? "RES/BG5_EGA.BMP" : "RES/BG5.BMP", 0, 0, 0, 0);
    if (!image1) {
        deinitialize(mode, "Failed to load BG5_EGA.BMP or BG5.BMP.");
        return;
    }

    // load second image
    image2 = img_load_from_file(mode == EGA ? "RES/BG6_EGA.BMP" : "RES/BG6.BMP", 0, 0, 0, 0);
    if (!image2) {
        img_free(image1);
        deinitialize(mode, "Failed to load BG6_EGA.BMP or BG6.BMP.");
        return;
    }

    // cache palettes to reduce overhead in the loop below
    switch (mode) {
        case EGA:
            // EGA uses 16 colors
            img_set_palette(image2, mode);
            palette2 = (unsigned char *)malloc(16);
            memcpy(palette2, ega_get_palette_indices(), 16);
            break;
        case VGA_13H:
            // VGA uses 256 colors * 3 components
            img_set_palette(image2, mode);
            palette2 = (unsigned char *)malloc(768);
            memcpy(palette2, vga_get_palette(), 768);
            break;
    }

    switch (mode) {
        case EGA:
            img_set_palette(image1, mode);
            palette1 = (unsigned char *)malloc(16);
            memcpy(palette1, ega_get_palette_indices(), 16);
            break;
        case VGA_13H:
            img_set_palette(image1, mode);
            palette1 = (unsigned char *)malloc(768);
            memcpy(palette1, vga_get_palette(), 768);
            break;
    }

    // cycle the 2 images 2 times with 2-second pauses each
    {
        int cycle;
        for (cycle = 0; cycle < 4; cycle++) {
            // update hardware palette and draw the image on screen
            if (cycle % 2 == 0) {
                img_set_palette(image1, mode);
                img_draw(image1, mode);
            } else {
                img_set_palette(image2, mode);
                img_draw(image2, mode);
            }

            if (mode == CGA) {
                cga_flip_buffers();
            } else if (mode == EGA) {
                ega_flip_buffers();
            } else if (mode == VGA_X || mode == VGA_Y || mode == VGA_13H) {
                vga_flip_buffers();
            }

            // wait 2 seconds before next switch
            wait_for_seconds(2);
        }
    }

    // free allocated memory to prevent leaks
    img_free(image1);
    img_free(image2);
    free(palette1);
    free(palette2);

    deinitialize(mode, "Images and palettes cycling test PASSED.");
}

// test 4: image quantization and palette matching demonstration
void test_image_dithering_quantization_palette_matching() {
    img_t *image, *image2, *image3, *image4;
    const unsigned char *vga_palette;
    unsigned int i, x, y, pixel_index, src_num_colors;
    unsigned char pixel_value, color_indices[256], map_to_vga[256];
    unsigned char cga_to_vga[4];
    unsigned char *linear_buffer;

    int result = initialize(VGA_13H,
    "Test 4: Simultaneous visualization of VGA, EGA and CGA colors.\n"
    "Graphics mode is set to VGA. CGA and EGA modes are emulated.\n"
    "Top left: the original 256-color image.\n"
    "Top right: quantized version mapped to 16 colors from the EGA 64-color palette.\n"
    "Bottom left: dithered version mapped to the default 16-color EGA palette.\n"
    "Bottom right: color mapping to the CGA warm/bright palette.");

    if (result == 0) {
        printf("\nUnable to run image quantization test.\n");
        return;
    }

    // allocate local linear buffer 320x200
    linear_buffer = (unsigned char *)malloc(320L * 200L);
    if (!linear_buffer) {
        deinitialize(VGA_13H, "Failed to allocate linear buffer.");
        return;
    }
    memset(linear_buffer, 0, 320L * 200L);

    // load BG3.BMP image
    image = img_load_from_file("RES/BG3.BMP", 0, 0, 0, 0);
    if (!image) {
        free(linear_buffer);
        deinitialize(VGA_13H, "Failed to load BG3.BMP.");
        return;
    }

    // 1. Draw original image at position (0,0) and set VGA palette
    img_set_palette(image, VGA_13H);

    // copy original image to upper-left quadrant (0,0)
    for (y = 0; y < image->height && y < 100; y++) {
        for (x = 0; x < image->width && x < 160; x++) {
            linear_buffer[y * 320 + x] = image->pixels[y * image->width + x];
        }
    }

    // 2. Dither to 16 EGA colors and draw at position (0,100)

    // create a copy of the image for dithering
    image2 = img_create(0, 0, NULL, 0);
    if (!img_copy(image, image2)) {
        img_free(image);
        free(linear_buffer);
        deinitialize(VGA_13H, "Failed to duplicate image.");
        return;
    }

    img_dither(image2, EGA_PALETTE_16, EGA_PALETTE_16_BYTES);

    // get the active VGA color palette (256 8-bit RGB colors)
    vga_palette = vga_get_palette();

    // map each EGA palette color used by the dithered image to active VGA palette
    for (i = 0; i < 16; i++) {
        map_to_vga[i] = clr_find_nearest_index(
                                        image2->palette[i * 3],
                                        image2->palette[i * 3 + 1],
                                        image2->palette[i * 3 + 2],
                                        vga_palette, 256);
    }

    // remap all pixels to the active VGA palette:
    // image2 EGA index -> VGA color index
    for (y = 0; y < image2->height; y++) {
        for (x = 0; x < image2->width; x++) {
            pixel_index = y * image2->width + x;
            pixel_value = image2->pixels[pixel_index];
            if (pixel_value > 15) {
                pixel_value = 0;
            }
            image2->pixels[pixel_index] = map_to_vga[pixel_value];
        }
    }

    // copy dithered EGA image to lower-left quadrant (0,100)
    for (y = 0; y < image2->height && y < 100; y++) {
        for (x = 0; x < image2->width && x < 160; x++) {
            linear_buffer[(100 + y) * 320 + x] = image2->pixels[y * image2->width + x];
        }
    }

    // 3. Quantize to 16 colors, map to EGA 16-color palette, draw at position (160,0)

    // create a copy of the original image for quantization
    image3 = img_create(0, 0, NULL, 0);
    if (!img_copy(image, image3)) {
        img_free(image);
        img_free(image2);
        free(linear_buffer);
        deinitialize(VGA_13H, "Failed to duplicate image.");
        return;
    }

    img_quantize(image3, 16);

    // for each color in the quantized image palette, find the nearest EGA color index
    for (i = 0; i < 16; i++) {
        color_indices[i] = clr_find_nearest_index(
                            image3->palette[i * 3],
                            image3->palette[i * 3 + 1],
                            image3->palette[i * 3 + 2],
                            EGA_PALETTE_64, 64);
    }

    // map each selected EGA color to the nearest color in the active VGA palette
    for (i = 0; i < 16; i++) {
        map_to_vga[i] = clr_find_nearest_index(
                            EGA_PALETTE_64[color_indices[i] * 3],
                            EGA_PALETTE_64[color_indices[i] * 3 + 1],
                            EGA_PALETTE_64[color_indices[i] * 3 + 2],
                            vga_palette, 256);
    }

    // remap all pixels to the active VGA palette:
    // image3 color index -> EGA color index -> VGA color index
    for (y = 0; y < image3->height; y++) {
        for (x = 0; x < image3->width; x++) {
            pixel_index = y * image3->width + x;
            pixel_value = image3->pixels[pixel_index];
            image3->pixels[pixel_index] = map_to_vga[pixel_value];
        }
    }
    // copy EGA-mapped image to upper-right quadrant (160,0)
    for (y = 0; y < image3->height && y < 100; y++) {
        for (x = 0; x < image3->width && x < 160; x++) {
            linear_buffer[y * 320 + (160 + x)] = image3->pixels[y * image3->width + x];
        }
    }

    // 4. Map to CGA warm/bright colors and draw at position (160,100)

    // create a copy of the original image for CGA processing
    image4 = img_create(0, 0, NULL, 0);
    if (!img_copy(image, image4)) {
        img_free(image);
        img_free(image2);
        img_free(image3);
        free(linear_buffer);
        deinitialize(VGA_13H, "Failed to duplicate image.");
        return;
    }

    // for each color in the original image palette, find the nearest CGA color index
    for (i = 0; i < 256; i++) {
        color_indices[i] = clr_match_rgb_to_cga(
                            image4->palette[i * 3],
                            image4->palette[i * 3 + 1],
                            image4->palette[i * 3 + 2]);
    }

    // map each selected CGA color to the nearest color in the active VGA palette
    // use cool + dim palette (BCMG) as reference for CGA colors
    {
        const unsigned char *palette = cga_get_palette();
        for (i = 0; i < 256; i++) {
            map_to_vga[i] = clr_find_nearest_index(
                                CGA_PALETTE_COOL_BRIGHT[color_indices[i] * 3],
                                CGA_PALETTE_COOL_BRIGHT[color_indices[i] * 3 + 1],
                                CGA_PALETTE_COOL_BRIGHT[color_indices[i] * 3 + 2],
                                vga_palette, 256);
        }
    }

    // remap all pixels to the active VGA palette:
    // image color index -> CGA color index -> VGA color index
    for (y = 0; y < image4->height; y++) {
        for (x = 0; x < image4->width; x++) {
            pixel_index = y * image4->width + x;
            pixel_value = image4->pixels[pixel_index];
            image4->pixels[pixel_index] = map_to_vga[pixel_value];
        }
    }

    // copy CGA-mapped image to lower-right quadrant (160,100)
    for (y = 0; y < image4->height && y < 100; y++) {
        for (x = 0; x < image4->width && x < 160; x++) {
            linear_buffer[(100 + y) * 320 + (160 + x)] = image4->pixels[y * image4->width + x];
        }
    }

    // copy the linear buffer to VGA back buffer and flip it (display on screen)
    memcpy(vga_get_back_buffer(), linear_buffer, 320L * 200L);
    vga_flip_buffers();

    // free allocated memory to prevent leaks
    img_free(image);
    img_free(image2);
    img_free(image3);
    img_free(image4);
    free(linear_buffer);

    // wait 5 seconds before exiting
    wait_for_seconds(5);

    deinitialize(VGA_13H, "Simultaneous visualization of VGA, EGA and CGA modes test PASSED.");
}

int main(int argc, char **argv) {
    gfx_mode_t mode;

    if (argc > 1) {
        if (strcmp(argv[1], "CGA") == 0 || strcmp(argv[1], "cga") == 0) mode = CGA;
        else if (strcmp(argv[1], "EGA") == 0 || strcmp(argv[1], "ega") == 0) mode = EGA;
        else if (strcmp(argv[1], "VGA") == 0 || strcmp(argv[1], "vga") == 0) mode = VGA_13H;
        else {
            printf("Usage: %s [CGA|EGA|VGA]\n", argv[0]);
            return 1;
         }
    }
    else {
        printf("Usage: %s [CGA|EGA|VGA]\n", argv[0]);
        return 1;
    }

    test_image_loading(mode);
    test_large_image_loading_with_scrolling(mode);
    test_images_and_palettes_cycling(mode);
    if (mode == VGA_13H) {
        test_image_dithering_quantization_palette_matching();
    }

    return initialization_failed ? 1 : 0;
}
