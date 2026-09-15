// interactive 2D fluid simulation test
//
// Usage:
//   CFD.EXE [RESOLUTION] [BOUNDARY] [DISSIPATION] [MAX_FRAMES]
//
//   RESOLUTION: 0=10x10, 1=40x25 (default), 2=80x50, 3=160x100 (max)
//   BOUNDARY: 0=none (default), 1=walls
//   DISSIPATION: 0.0-1.0 (default: 0.9)
//   MAX_FRAMES: limit frames (default: unlimited)
//
// Controls:
//   Left mouse button: emit density into the grid
//   ESC key: exit

#include <dos.h>
#include <conio.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "vga.h"
#include "cfd.h"

#define ESC_KEY 27

// rendering constants
#define GFX_SCREEN_WIDTH 320
#define GFX_SCREEN_HEIGHT 200

// globals
static cfd_state_t *g_fluid = NULL;
static cfd_config_t g_config;
static int g_max_frames = -1;
static int g_mouse_x = 0, g_mouse_y = 0, g_mouse_btn = 0;
static unsigned char g_cursor_color = 255;

// mouse driver functions
static int mouse_init(void) {
    union REGS regs;
    regs.x.ax = 0;
    int86(0x33, &regs, &regs);
    return (regs.x.ax != 0);
}

static void mouse_poll(void) {
    union REGS regs;
    regs.x.ax = 3;
    int86(0x33, &regs, &regs);
    g_mouse_x = regs.x.cx / 2;
    g_mouse_y = regs.x.dx;
    g_mouse_btn = regs.x.bx & 1;
}

// set up heat-map palette (black -> red -> orange -> yellow -> white)
static void set_palette(void) {
    unsigned char palette[768];
    int i, r, g, b;

    for (i = 0; i < 256; i++) {
        if (i == 255) {
            r = g = b = 255;
        }
        else if (i == 0) {
            r = g = b = 0;
        }
        else if (i >= 127) {
            r = (int)(i * 1.5f);
            g = (int)((i - 127) * 2.5f);
            b = 0;
        }
        else {
            r = (int)(i * 1.5f);
            g = b = 0;
        }

        if (r > 255) r = 255;
        if (g > 255) g = 255;
        if (b > 255) b = 255;

        palette[i * 3] = r;
        palette[i * 3 + 1] = g;
        palette[i * 3 + 2] = b;
    }

    vga_set_palette(palette);
}

// render density grid as colored tiles
static void draw_density(unsigned char *buffer, float *density, 
                         int nx, int ny, int boundary) {
    int i, j, x, y;
    int x1, x2, y1, y2;
    int run_start;
    int tile_w = GFX_SCREEN_WIDTH / nx;
    int tile_h = GFX_SCREEN_HEIGHT / ny;
    int offset_x = tile_w / 4;  // center offset
    int span_end = nx * tile_w - offset_x;
    float d;
    unsigned char color, run_color;
    unsigned char *row;

    if (span_end < 0) span_end = 0;
    if (span_end > GFX_SCREEN_WIDTH) span_end = GFX_SCREEN_WIDTH;

    for (j = 0; j < ny; j++) {
        y1 = j * tile_h;
        y2 = y1 + tile_h;
        if (y2 > GFX_SCREEN_HEIGHT) y2 = GFX_SCREEN_HEIGHT;
        if (y1 >= y2) continue;

        row = &buffer[(unsigned long)y1 * GFX_SCREEN_WIDTH];
        run_start = 0;
        run_color = 0;

        for (i = 0; i <= nx; i++) {
            // force edges black when boundary mode is enabled
            if (i < nx) {
                if (boundary && (i == 0 || i == nx - 1 || j == 0 || j == ny - 1)) {
                    color = 0;
                } else {
                    d = density[i + j * nx];
                    if (d > 1.0f) d = 1.0f;
                    color = (unsigned char)(d * 254);
                }
            }

            if (i == 0) {
                run_color = color;
            } else if (i == nx || color != run_color) {
                x1 = run_start * tile_w - offset_x;
                x2 = i * tile_w - offset_x;
                if (x1 < 0) x1 = 0;
                if (x2 > GFX_SCREEN_WIDTH) x2 = GFX_SCREEN_WIDTH;
                for (x = x1; x < x2; x++) {
                    row[x] = run_color;
                }

                run_start = i;
                run_color = color;
            }
        }

        // duplicate the completed grid row instead of redrawing every tile
        for (y = y1 + 1; y < y2; y++) {
            memcpy(&buffer[(unsigned long)y * GFX_SCREEN_WIDTH], row, span_end);
        }
    }
}

// draw mouse cursor
static void draw_cursor(unsigned char *buffer, int nx, int ny) {
    int dx, dy, x, y, px, py;
    float fx, fy;
    int tile_w = GFX_SCREEN_WIDTH / nx;
    int tile_h = GFX_SCREEN_HEIGHT / ny;
    int half_tile_x = tile_w / 2;
    int half_tile_y = tile_h / 2;
    int mouse_limit_x = GFX_SCREEN_WIDTH - tile_w * 3;
    int mouse_limit_y = GFX_SCREEN_HEIGHT - tile_h * 3;
    int mx = g_mouse_x, my = g_mouse_y;

    if (mx > mouse_limit_x) mx = mouse_limit_x;
    if (my > mouse_limit_y) my = mouse_limit_y;

    fx = (float)mx * nx / GFX_SCREEN_WIDTH;
    fy = (float)my * ny / GFX_SCREEN_HEIGHT;

    // draw 3x3 cursor
    for (dx = -1; dx <= 1; dx++) {
        for (dy = -1; dy <= 1; dy++) {
            x = (int)fx + dx + 1;
            y = (int)fy + dy + 1;
            px = x * GFX_SCREEN_WIDTH / nx + half_tile_x;
            py = y * GFX_SCREEN_HEIGHT / ny + half_tile_y;

            if (px >= 0 && px < GFX_SCREEN_WIDTH && py >= 0 && py < GFX_SCREEN_HEIGHT) {
                buffer[(unsigned long)py * GFX_SCREEN_WIDTH + px] = g_cursor_color;
            }
        }
    }
}

// emit density at mouse position
static void emit_density(void) {
    int dx, dy, x, y, amount;
    float fx, fy;
    int nx = cfd_get_num_cells_x(g_fluid);
    int ny = cfd_get_num_cells_y(g_fluid);
    int mouse_limit_x = GFX_SCREEN_WIDTH - GFX_SCREEN_WIDTH / nx * 3;
    int mouse_limit_y = GFX_SCREEN_HEIGHT - GFX_SCREEN_HEIGHT / ny * 3;
    int mx = g_mouse_x, my = g_mouse_y;

    if (!g_mouse_btn) return;

    if (mx > mouse_limit_x) mx = mouse_limit_x;
    if (my > mouse_limit_y) my = mouse_limit_y;

    fx = (float)mx * nx / GFX_SCREEN_WIDTH;
    fy = (float)my * ny / GFX_SCREEN_HEIGHT;

    // emit less density if grid resolution is too low (first command
    // argument value is0 or 1)
    amount = g_config.nx >= 80 ? 75 : 25;

    // emit 3x3 pattern
    for (dx = -1; dx <= 1; dx++) {
        for (dy = -1; dy <= 1; dy++) {
            x = (int)fx + dx + 1;
            y = (int)fy + dy + 1;
            if (x > 1 && x < nx - 2 && y > 1 && y < ny - 2) {
                cfd_add_density(g_fluid, x, y, (float)(rand() % amount));
            }
        }
    }
}

// parse command-line arguments
static void parse_args(int argc, char **argv) {
    int value;

    // defaults
    cfd_get_default_config(&g_config);

    if (argc > 1) {
        value = atoi(argv[1]);
        // 320x200 is intentionally unavailable as the solver keeps eight near
        // float arrays capped at 64 KB each (~16K cells), so 160x100 is the
        // largest grid it can allocate.
        switch (value) {
            case 3: g_config.nx = 160; g_config.ny = 100; break;
            case 2: g_config.nx = 80;  g_config.ny = 50;  break;
            case 1: g_config.nx = 40;  g_config.ny = 25;  break;
            case 0: g_config.nx = 10;  g_config.ny = 10;  break;
            default: g_config.nx = 40; g_config.ny = 25;  break;
        }
    }

    if (argc > 2) {
        g_config.boundary = atoi(argv[2]);
    }

    if (argc > 3) {
        g_config.dissipation = (float)atof(argv[3]);
        if (g_config.dissipation < 0.0f) g_config.dissipation = 0.0f;
        if (g_config.dissipation > 10.0f) g_config.dissipation = 10.0f;
    }

    if (argc > 4) {
        g_max_frames = atoi(argv[4]);
    }
}

int main(int argc, char **argv) {
    int frames = 0;
    clock_t start_time, end_time;
    unsigned long fps_x10;
    unsigned long elapsed_ticks;
    unsigned char *buffer;
    float *density;
    int nx, ny;

    // check mouse driver
    if (!mouse_init()) {
        printf("Mouse driver not found.\n");
        return 1;
    }

    // parse command line
    parse_args(argc, argv);

    // initialize fluid simulation
    g_fluid = cfd_initialize(&g_config);
    if (!g_fluid) {
        printf("Out of memory!\n");
        return 1;
    }

    nx = cfd_get_num_cells_x(g_fluid);
    ny = cfd_get_num_cells_y(g_fluid);

    // initialize VGA graphics
    if (!vga_initialize(VGA_13H, GFX_RAM_BACK_BUFFER)) {
        printf("Failed to initialize VGA mode!\n");
        cfd_deinitialize(g_fluid);
        return 1;
    }
    vga_set_vsync_state(0);

    set_palette();
    buffer = vga_get_back_buffer();

    // main loop
    start_time = clock();

    while (!kbhit() || getch() != ESC_KEY) {
        mouse_poll();

        // simulation step
        cfd_clear_sources(g_fluid);
        emit_density();
        cfd_step(g_fluid);

        // render
        vga_clear_back_buffer(0);
        density = cfd_get_density(g_fluid);
        draw_density(buffer, density, nx, ny, g_config.boundary);
        draw_cursor(buffer, nx, ny);
        vga_flip_buffers();

        // frame limit check
        frames++;
        if (g_max_frames > 0 && frames >= g_max_frames) break;
    }

    end_time = clock();

    // cleanup
    cfd_deinitialize(g_fluid);
    vga_deinitialize();

    // print stats
    elapsed_ticks = (unsigned long)(end_time - start_time);
    fps_x10 = (elapsed_ticks > 0)
        ? (unsigned long)(((double)frames * 10.0 * (double)CLOCKS_PER_SEC) /
                          (double)elapsed_ticks)
        : 0UL;
    printf("Average framerate (fps): %lu.%lu\n", fps_x10 / 10UL, fps_x10 % 10UL);

    return 0;
}

