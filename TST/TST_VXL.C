// Voxel Space terrain renderer test
//
// Demonstrates real-time 3D terrain rendering using the Voxel Space algorithm,
// similar to NovaLogic's Comanche (1992). The terrain is defined by two maps:
// a heightmap (elevation data) and a colormap (surface colors).
//
// Usage:
//   TST_VXL <heightmap.bmp> <colormap.bmp> [viewport_width] [viewport_height]
//
// Arguments:
//   heightmap.bmp    - grayscale image where brightness = terrain height
//   colormap.bmp     - color image defining terrain surface appearance
//   viewport_width   - optional render width (default: 320)
//   viewport_height  - optional render height (default: 200)
//
// Requirements:
//   - Maps must be square, power-of-two, minimum 256x256
//   - 386+ CPU, XMS extended memory
//   - VGA graphics adapter

#include <conio.h>
#include <stdio.h>
#include <stdlib.h>
#include <alloc.h>  // farmalloc, farfree
#include <string.h> // memset, memcpy
#include <mem.h>    // _fmemcpy
#include <dos.h>

#include "cmn.h"
#include "vga.h"
#include "vxl.h"
#include "txt.h"
#include "img_cmn.h"
#include "xms.h"

#define MAP_TILE_SIZE  256u
#define MAP_TILE_BYTES 65536UL
#define SKY_BANDS_COUNT 22

// sky gradient colors - blue tones from horizon to zenith
static const unsigned char _sky_colors[SKY_BANDS_COUNT][3] = {
    {100, 140, 179}, { 96, 134, 173}, { 91, 129, 167}, { 87, 123, 161},
    { 83, 117, 155}, { 79, 111, 149}, { 74, 106, 143}, { 70, 100, 137},
    { 66,  94, 131}, { 61,  89, 125}, { 57,  83, 119}, { 53,  77, 113},
    { 49,  71, 107}, { 44,  66, 101}, { 40,  60,  95}, { 36,  54,  89},
    { 31,  49,  83}, { 27,  43,  77}, { 23,  37,  71}, { 19,  31,  65},
    { 14,  26,  59}, { 10,  20,  53}
};

// keyboard handling
//
#define SC_ESC      0x01
#define SC_Q        0x10
#define SC_W        0x11
#define SC_E        0x12
#define SC_U        0x16
#define SC_A        0x1E
#define SC_S        0x1F
#define SC_D        0x20
#define SC_UP       0x48
#define SC_LEFT     0x4B
#define SC_RIGHT    0x4D
#define SC_DOWN     0x50

static volatile unsigned char key_state[128];
static void interrupt (*_old_int9)(void) = NULL;

#define KEY_PRESSED(sc) (key_state[(sc)] != 0)

static void interrupt _keyboard_handler(void) {
    unsigned char scan = inp(0x60);
    if (scan != 0xE0 && scan != 0xE1) {
        unsigned char code = (unsigned char)(scan & 0x7F);
        key_state[code] = (scan & 0x80) ? 0 : 1;
    }
    {
        unsigned char x = inp(0x61);
        outp(0x61, x | 0x80);
        outp(0x61, x);
    }
    outp(0x20, 0x20);
}

static void _keyboard_hook(void) {
    memset((void *)key_state, 0, sizeof(key_state));
    _old_int9 = getvect(9);
    setvect(9, _keyboard_handler);
}

static void _keyboard_unhook(void) {
    if (_old_int9) {
        setvect(9, _old_int9);
        _old_int9 = NULL;
    }
    // flush keyboard buffer to prevent stale keys affecting DOS
    while (kbhit()) getch();
    // clear INSERT mode flag in BIOS keyboard flags (0040:0017 bit 7)
    *((unsigned char far *)MK_FP(0x0040, 0x0017)) &= ~0x80;
}
//
// END - keyboard handling

// XMS upload sink: batches contiguous map rows in the staging buffer and
// flushes them to extended memory with a single XMS move per batch.
// Rows arrive in file storage order, so bottom-up BMPs fill the staging
// buffer back-to-front to keep each batch contiguous in map space.
typedef struct {
    unsigned int handle;        // destination XMS block
    unsigned int map_size;      // row length in bytes (maps are square)
    unsigned char far *batch;   // segment-aligned staging buffer
    unsigned int batch_rows;    // staging buffer capacity in rows
    unsigned int count;         // rows currently staged
    unsigned int first_y;       // map row of the first staged row
    unsigned int last_y;        // map row of the most recently staged row
    int dir;                    // staged row direction: +1, -1, 0 = unknown
    unsigned long rows_done;    // progress counter
    const char *label;          // progress label
    int track_max;              // nonzero while streaming the height map
    unsigned char max_value;    // exact maximum raw byte seen
} _map_upload_t;

// flush staged rows to extended memory with a single XMS move
static int _map_upload_flush(_map_upload_t *up) {
    unsigned char far *src;
    unsigned int lo_y;

    if (up->count == 0) {
        return 1;
    }

    if (up->dir < 0) {
        // rows were staged back-to-front, the buffer tail is ascending
        src = up->batch + (unsigned int)((up->batch_rows - up->count) * up->map_size);
        lo_y = up->last_y;
    } else {
        src = up->batch;
        lo_y = up->first_y;
    }

    if (!xms_copy_to_xms(up->handle,
                         (unsigned long)lo_y * up->map_size,
                         (void far *)src,
                         (unsigned long)up->count * up->map_size)) {
        return 0;
    }

    up->count = 0;
    up->dir = 0;
    return 1;
}

// VGA-13H flip buffer helpers
//
// The VGA library exposes a standard flip-full-buffer technique, but this
// test uses its own 386 REP MOVSD rectangle copy from the library's linear
// back buffer to VRAM, so a frame can flip only the rows below the skyline
// (see vxl_get_skyline) and the FPS strip. Several rectangles are flipped
// per frame without stacking vertical retrace waits.
//
static unsigned int _flip_src_segment = 0; // canonical back-buffer segment
static unsigned int _flip_src_offset = 0;  // canonical back-buffer offset

// cache the canonical segment:offset form of the VGA back buffer: with the
// offset reduced to 0..15, offset + 63,999 cannot wrap the 16-bit SI/DI
// cursors inside the row bursts below
static void _flip_initialize(void) {
    unsigned char *back_buffer = vga_get_back_buffer();
    unsigned long linear_address =
        ((unsigned long)FP_SEG((void far *)back_buffer) << 4) +
        (unsigned long)FP_OFF((void far *)back_buffer);
    _flip_src_segment = (unsigned int)(linear_address >> 4);
    _flip_src_offset = (unsigned int)(linear_address & 0x000FUL);
}

// copy one back-buffer rectangle to the VGA-13H screen page.  The rectangle
// is clamped to the screen and widened to whole dword columns. Full-width
// rows collapse into a single run (<= 16,000 dwords).
static void _flip_rect(unsigned int x, unsigned int y,
                       unsigned int w, unsigned int h) {
    unsigned int x2, y2, bytes_per_row, rows;
    unsigned int dword_count, dst_off, src_off, row_advance;

    if (x >= 320u || y >= 200u || w == 0 || h == 0) return;

    x2 = x + w;
    y2 = y + h;
    if (x2 > 320u) x2 = 320u;
    if (y2 > 200u) y2 = 200u;

    // widen to dword columns for whole-dword MOVSD bursts
    x &= ~3u;
    x2 = (x2 + 3u) & ~3u;
    if (x2 > 320u) x2 = 320u;

    bytes_per_row = x2 - x;
    rows = y2 - y;

    if (bytes_per_row == 320u) {
        // contiguous rows collapse into one run
        dword_count = rows * 80u;
        rows = 1;
    } else {
        dword_count = bytes_per_row >> 2;
    }
    row_advance = 320u - bytes_per_row;
    dst_off = y * 320u + x;
    src_off = _flip_src_offset + dst_off;

    // One MOVSD burst per row from a single register-resident loop: MOVSD
    // leaves SI/DI at the end of the copied row and BX advances them to the
    // next row. Locals stay readable through SS:BP after the DS switch.
    // Only the static source segment must be read before it.
    asm {
        push ds
        push es
        push si
        push di
        mov ax, _flip_src_segment
        mov si, src_off
        mov di, dst_off
        mov bx, row_advance
        mov dx, rows
        mov ds, ax
        mov ax, 0xA000
        mov es, ax
        mov ax, dword_count
        cld
        mov cx, ax
        db 0x66, 0xF3, 0xA5   // rep movsd
        add si, bx
        add di, bx
        dec dx
        db 0x75, 0xF4         // jnz back 12 bytes to "mov cx, ax"
        pop di
        pop si
        pop es
        pop ds
    }
}
//
// END - VGA-13H flip buffer helpers

// row sink for img_stream_from_file(): stages one map scanline, flushing
// the batch whenever the new row does not extend the staged range
static int _map_upload_row(void *user_data, unsigned int y,
                           const unsigned char *row, unsigned int width) {
    _map_upload_t *up = (_map_upload_t *)user_data;
    unsigned int i, slot;

    if (width != up->map_size) {
        LAST_ERROR = "Map row width mismatch";
        return 0;
    }

    if (up->track_max) {
        for (i = 0; i < width; i++) {
            if (row[i] > up->max_value) up->max_value = row[i];
        }
    }

    // flush when the batch is full or the row is not adjacent to the range
    if (up->count == up->batch_rows ||
        (up->count > 0 &&
         !(up->dir >= 0 && y == up->last_y + 1U) &&
         !(up->dir <= 0 && y + 1U == up->last_y))) {
        if (!_map_upload_flush(up)) {
            return 0;
        }
    }

    // the second row decides the staging direction; descending source order
    // restages the first row at the buffer end to keep the batch contiguous
    if (up->count == 1) {
        if (y + 1U == up->last_y) {
            _fmemcpy(up->batch + (unsigned int)((up->batch_rows - 1U) * up->map_size),
                     up->batch, up->map_size);
            up->dir = -1;
        } else {
            up->dir = 1;
        }
    }

    slot = (up->dir < 0) ? (up->batch_rows - 1U - up->count) : up->count;
    _fmemcpy(up->batch + (unsigned int)(slot * up->map_size),
             (const unsigned char far *)row, up->map_size);

    if (up->count == 0) {
        up->first_y = y;
    }
    up->last_y = y;
    up->count++;

    // progress indicator (one map is map_size rows)
    up->rows_done++;
    if ((up->rows_done & 63UL) == 0UL) {
        printf("\rUploading %s: %u%%", up->label,
               (unsigned int)((up->rows_done * 100UL) / up->map_size));
    }

    return 1;
}

int main(int argc, char *argv[]) {
    unsigned int viewport_width = 0;
    unsigned int viewport_height = 0;

    // terrain maps: heightmap defines elevation, colormap defines surface color
    const char *heightmap_file = NULL;
    const char *colormap_file = NULL;
    unsigned int xms_heightmap = XMS_HANDLE_INVALID;
    unsigned int xms_colormap = XMS_HANDLE_INVALID;
    unsigned int map_size;
    unsigned int heightmap_max = 255;
    unsigned long map_bytes, map_kb;

    // map file information (static: the palettes are too large for the stack)
    static img_info_t hm_info, cm_info;

    // staging buffer for batching map scanlines into single XMS moves
    unsigned char far *tile_raw = NULL;
    unsigned char far *tile_buf = NULL;
    _map_upload_t upload;

    // color palette
    unsigned char palette[768];
    unsigned char sky_color_idices[SKY_BANDS_COUNT];
    unsigned int sky_colors_count = 0;

    // on-screen text colors (derived from colormap palette)
    unsigned char text_fg_idx = 0;
    unsigned char text_bg_idx = 0;

    // 3D camera state for observing the world
    vxl_camera_t camera;
    const int *sin_table;
    const int *cos_table;

    // framerate counter
    unsigned long tick, last_tick;
    unsigned int frame_count = 0;
    unsigned int fps = 0;
    char fps_str[16];


    // parse command line arguments
    if (argc < 3) {
        printf("Usage: \n");
        printf("  TST_VXL <height map> <color map> [viewport width] [viewport height]\n\n");
        printf("Examples:\n");
        printf("  TST_VXL res\\vxl\\h01.bmp res\\vxl\\c01.bmp\n");
        printf("  TST_VXL res\\vxl\\h01.bmp res\\vxl\\c01.bmp 256 160\n");
        return 1;
    }
    heightmap_file = argv[1];
    colormap_file = argv[2];
    if (argc >= 4) viewport_width = (unsigned int)atoi(argv[3]);
    if (argc >= 5) viewport_height = (unsigned int)atoi(argv[4]);

    // display info and wait for user input
    {
        printf("Voxel Space terrain renderer.\n");
        printf("This test demonstrates real-time 3D terrain rendering using the Voxel Space\n");
        printf("algorithm, similar to NovaLogic's Comanche (1992).\n\n");
        printf("The terrain is defined by two bitmap images:\n");
        printf("  - height map: grayscale image where brightness represents elevation\n");
        printf("  - color map:  color image defining surface shading\n\n");
        printf("The renderer casts rays through each screen column, sampling terrain height\n");
        printf("at increasing distances. Closer terrain occludes farther terrain, creating\n");
        printf("a 3D perspective effect.\n\n");
        printf("Controls:\n");
        printf("    ARROWS  - move forward/back, turn left/right\n");
        printf("    Q/A     - move up/down\n");
        printf("    W/S     - tilt view up/down\n");
        printf("    U       - toggle render LOD\n");
        printf("    D       - toggle z-depth LOD\n");
        printf("    ESC     - exit\n\n");
        printf("(Press any key to continue...)\n");
        getch();
        printf("\n");
    }

    // probe terrain maps
    {
        printf("Loading terrain maps...\n");

        if (!img_probe_file(heightmap_file, &hm_info)) {
            printf("Heightmap probing failed: %s\n", get_last_error());
            return 1;
        }

        if (!img_probe_file(colormap_file, &cm_info)) {
            printf("Colormap probing failed: %s\n", get_last_error());
            return 1;
        }

        // both maps must be square and of the same dimensions
        if (hm_info.width != hm_info.height ||
            cm_info.width != cm_info.height ||
            hm_info.width != cm_info.width) {
            printf("Maps must be same NxN dimensions (got %ux%u and %ux%u)\n",
                hm_info.width, hm_info.height,
                cm_info.width, cm_info.height);
            return 1;
        }

        // maps size must be power-of-two and multiple of 256
        map_size = hm_info.width;
        if (map_size < MAP_TILE_SIZE ||
            (map_size % MAP_TILE_SIZE) != 0u ||
            (map_size & (map_size - 1u)) != 0u) {
            printf("Map size %u invalid (must be power-of-two, multiple of 256)\n", map_size);
            return 1;
        }

        map_bytes = (unsigned long)map_size * (unsigned long)map_size;
        map_kb = map_bytes >> 10;

        printf("Map size: %u x %u (%lu KB per map)\n",
               map_size, map_size, map_kb);
    }

    // extract color palette from colormap image
    memcpy(palette, cm_info.palette, sizeof(palette));

    // Find palette indices for sky gradient and on-screen text colors.
    // Sky uses "unused" black entries, text needs visible fg/bg colors.
    {
        unsigned char black_indices[256];
        unsigned int black_count = 0;
        unsigned char brightest_idx = 0;
        unsigned int brightest_sum = 0;
        unsigned int i;

        // find all pure black palette entries (candidates for sky colors)
        for (i = 0; i < 256; i++) {
            unsigned char r = palette[i * 3 + 0];
            unsigned char g = palette[i * 3 + 1];
            unsigned char b = palette[i * 3 + 2];
            if (r == 0 && g == 0 && b == 0) {
                black_indices[black_count++] = (unsigned char)i;
            }
        }

        // find brightest color for text foreground
        for (i = 0; i < 256; i++) {
            unsigned char r = palette[i * 3 + 0];
            unsigned char g = palette[i * 3 + 1];
            unsigned char b = palette[i * 3 + 2];
            unsigned int sum = (unsigned int)r + (unsigned int)g + (unsigned int)b;
            if (sum > brightest_sum) {
                brightest_sum = sum;
                brightest_idx = (unsigned char)i;
                if (r == 255 && g == 255 && b == 255) break;
            }
        }

        // reserve first black color index for text background
        text_bg_idx = (black_count > 0) ? black_indices[0] : 0;
        text_fg_idx = brightest_idx;

        // remaining black color indices used for sky gradient
        if (black_count > 1) {
            unsigned int avail = black_count - 1;
            sky_colors_count = (avail > SKY_BANDS_COUNT) ? SKY_BANDS_COUNT : avail;
            for (i = 0; i < sky_colors_count; i++) {
                sky_color_idices[i] = black_indices[i + 1];
            }
        } else {
            sky_colors_count = 1;
            sky_color_idices[0] = text_bg_idx;
        }

        // inject sky gradient RGB values into the selected palette slots
        if (black_count > 1) {
            for (i = 0; i < sky_colors_count; i++) {
                unsigned char idx = sky_color_idices[i];
                palette[idx * 3 + 0] = _sky_colors[i][0];
                palette[idx * 3 + 1] = _sky_colors[i][1];
                palette[idx * 3 + 2] = _sky_colors[i][2];
            }
        }
    }

    // Upload terrain maps to extended memory as data may not fit in conventional memory.
    // Renderer implemennts direct access via unreal mode (32-bit addressing from real mode).
    {
        if (!xms_initialize()) {
            printf("XMS initialization failed: %s\n", get_last_error());
            return 1;
        }

        // allocate XMS blocks for both maps
        xms_heightmap = xms_allocate_block(map_kb);
        xms_colormap = xms_allocate_block(map_kb);
        if (xms_heightmap == XMS_HANDLE_INVALID || xms_colormap == XMS_HANDLE_INVALID) {
            printf("XMS allocation failed (need %lu KB x 2): %s\n", map_kb, get_last_error());
            if (xms_heightmap != XMS_HANDLE_INVALID) xms_free_block(xms_heightmap);
            if (xms_colormap != XMS_HANDLE_INVALID) xms_free_block(xms_colormap);
            xms_deinitialize();
            return 1;
        }

        // allocate staging buffer aligned to segment boundary for XMS copy
        tile_raw = (unsigned char far *)farmalloc(MAP_TILE_BYTES + 16UL);
        if (tile_raw) {
            unsigned int seg = FP_SEG(tile_raw);
            unsigned int off = FP_OFF(tile_raw);
            seg = (unsigned int)(seg + ((off + 15u) >> 4));
            tile_buf = (unsigned char far *)MK_FP(seg, 0);
        }
        if (!tile_raw || !tile_buf) {
            printf("Staging buffer allocation failed\n");
            if (tile_raw) farfree(tile_raw);
            xms_free_block(xms_heightmap);
            xms_free_block(xms_colormap);
            xms_deinitialize();
            return 1;
        }

        // upload heightmap scanlines to XMS, batched into single XMS moves
        upload.handle = xms_heightmap;
        upload.map_size = map_size;
        upload.batch = tile_buf;
        upload.batch_rows = (unsigned int)(MAP_TILE_BYTES / map_size);
        upload.count = 0;
        upload.dir = 0;
        upload.rows_done = 0;
        upload.label = "heightmap";
        upload.track_max = 1;
        upload.max_value = 0;
        printf("Uploading heightmap: 0%%");
        if (!img_stream_from_file(heightmap_file, 0, 0,
                                  (int)map_size, (int)map_size,
                                  _map_upload_row, &upload) ||
            !_map_upload_flush(&upload)) {
            printf("\nHeight map XMS upload failed: %s\n", get_last_error());
            goto fail;
        }
        heightmap_max = upload.max_value;
        printf("\rUploading heightmap: 100%%\n");

        // upload colormap scanlines to XMS, batched into single XMS moves
        upload.handle = xms_colormap;
        upload.count = 0;
        upload.dir = 0;
        upload.rows_done = 0;
        upload.label = "colormap";
        upload.track_max = 0;
        printf("Uploading colormap: 0%%");
        if (!img_stream_from_file(colormap_file, 0, 0,
                                  (int)map_size, (int)map_size,
                                  _map_upload_row, &upload) ||
            !_map_upload_flush(&upload)) {
            printf("\nColor map XMS upload failed: %s\n", get_last_error());
            goto fail;
        }
        printf("\rUploading colormap: 100%%\n");

        // free the staging buffer
        farfree(tile_raw); tile_raw = NULL; tile_buf = NULL;
    }

    // initialize graphics and voxel renderer
    //
    if (!vga_initialize(VGA_13H, GFX_RAM_BACK_BUFFER)) {
        printf("VGA initialization failed\n");
        goto fail;
    }
    vga_set_palette(palette);

    if (!vxl_initialize(xms_heightmap, xms_colormap, map_size,
                        viewport_width, viewport_height,
                        sky_color_idices, sky_colors_count)) {
        printf("Voxel renderer initialization failed: %s\n", get_last_error());
        goto fail_gfx;
    }
    vxl_set_heightmap_max(heightmap_max);

    if (!txt_initialize(VGA_13H)) {
        printf("Text renderer initialization failed\n");
        goto fail_vxl;
    }

    // cache the canonical back-buffer address for the presentation helpers
    _flip_initialize();
    //
    // END - initialize ...

    // get trig tables for camera movement
    sin_table = vxl_get_sin_table();
    cos_table = vxl_get_cos_table();

    // position camera at center of map
    memset(&camera, 0, sizeof(camera));
    camera.pos_x = (long)((unsigned long)(map_size >> 1) << VXL_FP_SHIFT);
    camera.pos_y = (long)((unsigned long)(map_size >> 1) << VXL_FP_SHIFT);
    camera.pos_z = 80;      // altitude above terrain
    camera.yaw = 0;         // facing direction (0-255 = 0-360 degrees)
    camera.pitch = 100;     // horizon position on screen

    _keyboard_hook();

    last_tick = *(unsigned long far *)MK_FP(0x0040, 0x006C);
    sprintf(fps_str, "FPS: ---");

    // map wrap mask in 8.8
    {
        unsigned long map_fp_mask = ((unsigned long)map_size << VXL_FP_SHIFT) - 1UL;
        int running = 1;
        int skyline;
        int force_full_flip = 1;    // first flip must copy everything
        // effective viewport dimensions (mirrors vxl_initialize() clamping)
        unsigned int view_w = (viewport_width == 0u || viewport_width > 320u)
                              ? 320u : viewport_width;
        unsigned int view_h = (viewport_height == 0u || viewport_height > 200u)
                              ? 200u : viewport_height;

        // VXL overwrites every viewport pixel each frame.  Clear once so the
        // right/bottom bars of partial viewports remain a stable background.
        memset(vga_get_back_buffer(), text_bg_idx,
               (unsigned int)GFX_SCREEN_WIDTH * GFX_SCREEN_HEIGHT);

        while (running) {
            skyline = 0;

            if (fps >= 1000u) {
                memset(vga_get_back_buffer(), text_bg_idx,
                       (unsigned int)GFX_SCREEN_WIDTH * GFX_SCREEN_HEIGHT);
                force_full_flip = 1;
            }

            // render terrain and sky from camera viewpoint
            vxl_render(&camera);

            // update framerate counter, ~18.2 ticks per second
            frame_count++;
            tick = *(unsigned long far *)MK_FP(0x0040, 0x006C);
            if (tick - last_tick >= 18) {
                fps = (unsigned int)((frame_count * 182UL) / ((tick - last_tick) * 10UL));
                sprintf(fps_str, "FPS: %3u", fps);
                frame_count = 0;
                last_tick = tick;
            }

            // draw framerate overlay
            txt_draw_string(fps_str, 320 - 54, 2,
                            text_fg_idx, text_bg_idx, TXT_FLAG_SOLID_BG);

            // Viewport-rectangle + skyline dirty-row flip. VXL writes only
            // inside the viewport and the bars around it were painted once,
            // so after the first full flip only viewport rows can change.
            // Rows above the unchanged-sky line are already on screen, so
            // the copy starts at the skyline. The FPS strip (glyph rows
            // 2..9, x 264..319) is re-copied separately whenever the viewport
            // rect cannot have covered it.
            skyline = vxl_get_skyline();
            if (force_full_flip) {
                _flip_rect(0, 0, 320, 200);
                force_full_flip = 0;
            } else {
                if ((unsigned int)skyline < view_h) {
                    _flip_rect(0, (unsigned int)skyline, view_w,
                               view_h - (unsigned int)skyline);
                }
                if (view_w < 320u || view_h < 10u || skyline > 2) {
                    _flip_rect(264, 2, 56, 8);
                }
            }

            // exit
            if (KEY_PRESSED(SC_ESC)) {
                running = 0;
            }

            // horizontal movement (forward/back, turn)
            if (KEY_PRESSED(SC_UP)) {
                long dx = (long)cos_table[camera.yaw];
                long dy = (long)sin_table[camera.yaw];
                camera.pos_x += dx;
                camera.pos_y += dy;
            }
            if (KEY_PRESSED(SC_DOWN)) {
                long dx = (long)cos_table[camera.yaw];
                long dy = (long)sin_table[camera.yaw];
                camera.pos_x -= dx;
                camera.pos_y -= dy;
            }
            if (KEY_PRESSED(SC_LEFT)) {
                camera.yaw = (camera.yaw - 2) & 255;
            }
            if (KEY_PRESSED(SC_RIGHT)) {
                camera.yaw = (camera.yaw + 2) & 255;
            }

            // vertical movement
            if (KEY_PRESSED(SC_Q)) {
                camera.pos_z += 2;
                if (camera.pos_z > 100) camera.pos_z = 100;
            }
            if (KEY_PRESSED(SC_A)) {
                camera.pos_z -= 2;
                if (camera.pos_z < 0) camera.pos_z = 0;
            }

            // pitch (tilt view up/down)
            if (KEY_PRESSED(SC_W)) {
                camera.pitch += 2;
                if (camera.pitch > 140) camera.pitch = 140;
            }
            if (KEY_PRESSED(SC_S)) {
                camera.pitch -= 2;
                if (camera.pitch < 60) camera.pitch = 60;
            }

            // toggle render LOD
            if (KEY_PRESSED(SC_U)) {
                vxl_set_render_lod(!vxl_get_render_lod());
                while (KEY_PRESSED(SC_U)) { /* debounce */ }
            }

            // toggle z-depth LOD (sparse sampling)
            if (KEY_PRESSED(SC_D)) {
                vxl_set_z_depth_lod(!vxl_get_z_depth_lod());
                while (KEY_PRESSED(SC_D)) { /* debounce */ }
            }

            // wrap camera position at map boundaries (seamless world)
            camera.pos_x = (long)(((unsigned long)camera.pos_x) & map_fp_mask);
            camera.pos_y = (long)(((unsigned long)camera.pos_y) & map_fp_mask);
        }
    }

    // cleanup and exit
    _keyboard_unhook();
    txt_deinitialize();
    vxl_deinitialize();
    vga_deinitialize();
    xms_free_block(xms_heightmap);
    xms_free_block(xms_colormap);
    xms_deinitialize();

    return 0;

fail_vxl:
    vxl_deinitialize();
fail_gfx:
    vga_deinitialize();
fail:
    _keyboard_unhook();
    if (tile_raw) farfree(tile_raw);
    if (xms_heightmap != XMS_HANDLE_INVALID) xms_free_block(xms_heightmap);
    if (xms_colormap != XMS_HANDLE_INVALID) xms_free_block(xms_colormap);
    xms_deinitialize();

    return 1;
}
