#include <stdlib.h>
#include <string.h>

#include "cmn.h"
#include "clr.h"
#include "img_cmn.h"
#include "img_gfx.h"
#include "cga.h"
#include "ega.h"
#include "vga.h"

// serpentine Floyd-Steinberg dithering parameters
#define DITHER_FS_DIV 16
#define DITHER_FS_W_R 7
#define DITHER_FS_W_DL 3
#define DITHER_FS_W_D 5
#define DITHER_FS_W_DR 1

// RGB555 nearest-color LUT (32x32x32 = 32768 entries)
#define DITHER_LUT_SIZE 32768U

#define DITHER_CLAMP_8BIT(v) ((v) < 0 ? 0 : ((v) > 255 ? 255 : (v)))

// RGB to LAB color space conversion using lookup tables (FPU-free)
// All values use 12.4 fixed-point (scale factor 16) for intermediate calculations

// sRGB gamma linearization table: maps byte (0-255) to linearized value (0-4096)
// Formula: pow((i/255 + 0.055) / 1.055, 2.4) * 4096 for i > 10, else i/255/12.92 * 4096
static const unsigned int _gamma_lut[256] = {
       0,    1,    2,    3,    4,    5,    6,    7,    8,    9,   10,   11,   13,   15,   17,   19,
      22,   25,   28,   31,   35,   39,   43,   48,   53,   58,   64,   70,   76,   83,   90,   98,
     106,  114,  123,  132,  142,  152,  163,  174,  185,  197,  210,  223,  236,  250,  265,  280,
     295,  311,  328,  345,  362,  381,  399,  418,  438,  459,  480,  501,  523,  546,  569,  593,
     617,  642,  668,  694,  721,  749,  777,  806,  835,  865,  896,  927,  960,  992, 1026, 1060,
    1095, 1130, 1166, 1203, 1241, 1279, 1318, 1358, 1398, 1439, 1481, 1524, 1567, 1611, 1656, 1702,
    1748, 1795, 1843, 1892, 1941, 1991, 2042, 2094, 2146, 2200, 2254, 2309, 2364, 2421, 2478, 2536,
    2595, 2655, 2716, 2777, 2839, 2902, 2966, 3031, 3097, 3163, 3231, 3299, 3368, 3438, 3509, 3580,
    3653, 3726, 3801, 3876, 3952, 4029, 4107, 4186, 4265, 4346, 4428, 4510, 4594, 4678, 4763, 4849,
    4936, 5024, 5113, 5203, 5294, 5386, 5479, 5573, 5668, 5763, 5860, 5958, 6057, 6156, 6257, 6359,
    6461, 6565, 6670, 6776, 6882, 6990, 7099, 7209, 7320, 7432, 7545, 7659, 7774, 7890, 8007, 8126,
    8245, 8366, 8487, 8610, 8734, 8859, 8985, 9112, 9240, 9369, 9500, 9631, 9764, 9898, 10033,10169,
   10306,10445,10584,10725,10867,11010,11154,11300,11446,11594,11743,11893,12045,12197,12351,12506,
   12662,12820,12978,13138,13299,13462,13625,13790,13956,14124,14292,14462,14633,14806,14979,15154,
   15330,15508,15687,15867,16048,16231,16415,16600,16787,16975,17164,17355,17547,17740,17935,18131,
   18328,18527,18727,18929,19131,19336,19541,19748,19956,20166,20377,20590,20803,21019,21235,21453
};

// Cube root table for XYZ to LAB conversion
// Maps scaled XYZ value (0-4096) to cube root (0-4096)
// Formula: pow(i/4096, 1/3) * 4096 for i > 36, else (7.787 * i/4096 + 16/116) * 4096
// Table covers 0-256 in steps, with linear interpolation for intermediate values
static const unsigned int _cbrt_lut[257] = {
     563,  690,  795,  874,  941, 1000, 1052, 1099, 1143, 1183, 1221, 1256, 1290, 1321, 1352, 1381,
    1408, 1435, 1460, 1485, 1509, 1532, 1554, 1575, 1596, 1617, 1636, 1656, 1674, 1693, 1711, 1728,
    1745, 1762, 1778, 1794, 1810, 1825, 1840, 1855, 1870, 1884, 1898, 1912, 1925, 1939, 1952, 1965,
    1977, 1990, 2002, 2014, 2026, 2038, 2050, 2061, 2072, 2084, 2095, 2106, 2116, 2127, 2137, 2148,
    2158, 2168, 2178, 2188, 2198, 2207, 2217, 2226, 2236, 2245, 2254, 2263, 2272, 2281, 2290, 2299,
    2307, 2316, 2324, 2333, 2341, 2349, 2357, 2365, 2373, 2381, 2389, 2397, 2405, 2412, 2420, 2427,
    2435, 2442, 2450, 2457, 2464, 2471, 2478, 2485, 2492, 2499, 2506, 2513, 2520, 2526, 2533, 2540,
    2546, 2553, 2559, 2566, 2572, 2578, 2585, 2591, 2597, 2603, 2609, 2615, 2621, 2627, 2633, 2639,
    2645, 2651, 2657, 2662, 2668, 2674, 2679, 2685, 2690, 2696, 2701, 2707, 2712, 2718, 2723, 2728,
    2734, 2739, 2744, 2749, 2754, 2760, 2765, 2770, 2775, 2780, 2785, 2790, 2795, 2800, 2804, 2809,
    2814, 2819, 2824, 2828, 2833, 2838, 2842, 2847, 2852, 2856, 2861, 2865, 2870, 2874, 2879, 2883,
    2888, 2892, 2896, 2901, 2905, 2909, 2914, 2918, 2922, 2926, 2931, 2935, 2939, 2943, 2947, 2951,
    2955, 2959, 2964, 2968, 2972, 2976, 2980, 2984, 2987, 2991, 2995, 2999, 3003, 3007, 3011, 3014,
    3018, 3022, 3026, 3029, 3033, 3037, 3040, 3044, 3048, 3051, 3055, 3058, 3062, 3066, 3069, 3073,
    3076, 3080, 3083, 3086, 3090, 3093, 3097, 3100, 3104, 3107, 3110, 3114, 3117, 3120, 3124, 3127,
    3130, 3133, 3137, 3140, 3143, 3146, 3150, 3153, 3156, 3159, 3162, 3165, 3168, 3172, 3175, 3178,
    3181
};

// Fixed-point cube root with linear interpolation
// Input: value scaled by 4096, Output: cube root scaled by 4096
static unsigned int _fp_cbrt(unsigned int x) {
    unsigned int idx, frac, v0, v1;
    if (x >= 65536) x = 65535;  // clamp to table range
    idx = x >> 8;               // table index (0-255)
    frac = x & 0xFF;            // fractional part for interpolation
    v0 = _cbrt_lut[idx];
    v1 = _cbrt_lut[idx + 1];
    return v0 + (((v1 - v0) * frac) >> 8);
}

// RGB to LAB using fixed-point lookup tables
// output L: 0-100 scaled by 16, a/b: -128 to 127 scaled by 16
static void _rgb_to_lab(unsigned char r, unsigned char g, unsigned char b,
                        int *l, int *a, int *lab_b) {
    unsigned long rf, gf, bf;
    unsigned long x, y, z;
    unsigned int fx, fy, fz;

    // linearize RGB using gamma LUT (output 0-21453 for full white)
    rf = _gamma_lut[r];
    gf = _gamma_lut[g];
    bf = _gamma_lut[b];

    // RGB to XYZ matrix multiplication (coefficients scaled by 4096)
    // Then normalize by D65 white point (coefficients pre-divided)
    // x = (rf*0.4124564 + gf*0.3575761 + bf*0.1804375) / 0.95047
    // y = (rf*0.2126729 + gf*0.7151522 + bf*0.0721750) / 1.00000
    // z = (rf*0.0193339 + gf*0.1191920 + bf*0.9503041) / 1.08883
    // Pre-combined coefficients (matrix / whitepoint * 4096):
    x = (rf * 1778UL + gf * 1541UL + bf * 778UL) >> 12;   // /0.95047
    y = (rf *  871UL + gf * 2930UL + bf * 296UL) >> 12;   // /1.00000
    z = (rf *   73UL + gf *  449UL + bf * 3575UL) >> 12;  // /1.08883

    // XYZ to LAB (cube root transformation)
    fx = _fp_cbrt((unsigned int)x);
    fy = _fp_cbrt((unsigned int)y);
    fz = _fp_cbrt((unsigned int)z);

    // LAB calculation (scaled by 16 for fixed-point output)
    // L = 116 * fy - 16  (range 0-100, scaled by 16 = 0-1600)
    // a = 500 * (fx - fy) (range approx -128 to 127, scaled)
    // b = 200 * (fy - fz) (range approx -128 to 127, scaled)
    *l = (int)((116L * fy - 16L * 4096L) >> 8);
    *a = (int)((500L * ((long)fx - (long)fy)) >> 8);
    *lab_b = (int)((200L * ((long)fy - (long)fz)) >> 8);
}

static unsigned long _color_distance_lab(const unsigned char *color1, const unsigned char *color2) {
    int l1, a1, b1, l2, a2, b2;
    long dl, da, db;

    // convert both colors to LAB (fixed-point)
    _rgb_to_lab(color1[0], color1[1], color1[2], &l1, &a1, &b1);
    _rgb_to_lab(color2[0], color2[1], color2[2], &l2, &a2, &b2);

    // Euclidean distance in LAB space (Delta E)
    dl = (long)l1 - (long)l2;
    da = (long)a1 - (long)a2;
    db = (long)b1 - (long)b2;

    // return squared distance (scaled, but consistent for comparisons)
    return (unsigned long)(dl * dl + da * da + db * db);
}

static unsigned long _lab_distance_sq(const int *lab1, const int *lab2) {
    long dl = (long)lab1[0] - (long)lab2[0];
    long da = (long)lab1[1] - (long)lab2[1];
    long db = (long)lab1[2] - (long)lab2[2];
    return (unsigned long)(dl * dl + da * da + db * db);
}

// Convert indexed image to target indexed palette in place using
// Floyd-Steinberg error diffusion with serpentine scan order.
// The function remaps image->pixels and replaces image->palette.
void img_dither(img_t *image, const unsigned char *target_palette, unsigned int target_palette_size) {
    unsigned char *new_palette = NULL;
    unsigned char *dither_lut;
    unsigned int target_palette_bytes;
    unsigned int target_num_colors;
    unsigned int src_num_colors;
    unsigned int key;
    unsigned int r5, g5, b5;
    unsigned int width, height, x, y;
    unsigned int px;
    unsigned int pos;
    unsigned int err_len;
    unsigned long err_bytes;
    unsigned long row_offset;
    int left_to_right;
    int src_r, src_g, src_b;
    int work_r, work_g, work_b;
    int err_r, err_g, err_b;
    unsigned char r8, g8, b8;
    unsigned char src_idx, dst_idx;
    unsigned char huge *dst_row;
    unsigned char huge *src_row;
    int *err_r_curr, *err_g_curr, *err_b_curr;
    int *err_r_next, *err_g_next, *err_b_next;
    int *tmp_ptr;

    if (!image || !image->palette || !image->pixels || !target_palette) {
        LAST_ERROR = "Invalid image data";
        return;
    }

    if (target_palette_size == 0 || (target_palette_size % 3) != 0) {
        LAST_ERROR = "Invalid target palette size for dithering";
        return;
    }

    // source/target palette cardinalities
    src_num_colors = image->palette_size / 3;
    target_palette_bytes = target_palette_size;
    target_num_colors = target_palette_size / 3;

    if (src_num_colors == 0 || target_num_colors == 0) {
        LAST_ERROR = "Invalid parameters for dithering";
        return;
    }

    // clamp both palettes to 256 entries
    if (src_num_colors > 256) {
        src_num_colors = 256;
    }
    if (target_num_colors > 256) {
        target_num_colors = 256;
        target_palette_bytes = 256 * 3;
    }

    // early-out when both source and destination are already at similar depth
    if ((target_num_colors == 4 && src_num_colors == 4) ||
        (target_num_colors == 16 && src_num_colors == 16) ||
        (target_num_colors > 16 && src_num_colors > 16)) {
        return;
    }

    // Build 15-bit RGB lookup table (5 bits/channel) for fast nearest-color queries.
    dither_lut = (unsigned char *)malloc(DITHER_LUT_SIZE);
    if (!dither_lut) {
        LAST_ERROR = "Failed to build nearest-color lookup table";
        return;
    }

    for (key = 0; key < DITHER_LUT_SIZE; key++) {
        r5 = (key >> 10) & 31;
        g5 = (key >> 5) & 31;
        b5 = key & 31;

        r8 = (unsigned char)((r5 << 3) | (r5 >> 2));
        g8 = (unsigned char)((g5 << 3) | (g5 >> 2));
        b8 = (unsigned char)((b5 << 3) | (b5 >> 2));

        dither_lut[key] = clr_find_nearest_index(r8, g8, b8, target_palette, target_num_colors);
    }

    width = image->width;
    height = image->height;

    // error rows use +2 guard cells to simplify left/right neighbor updates
    err_len = width + 2;
    err_bytes = (unsigned long)err_len * sizeof(int);

    err_r_curr = (int *)malloc((unsigned int)err_bytes);
    err_g_curr = (int *)malloc((unsigned int)err_bytes);
    err_b_curr = (int *)malloc((unsigned int)err_bytes);
    err_r_next = (int *)malloc((unsigned int)err_bytes);
    err_g_next = (int *)malloc((unsigned int)err_bytes);
    err_b_next = (int *)malloc((unsigned int)err_bytes);

    if (!err_r_curr || !err_g_curr || !err_b_curr ||
        !err_r_next || !err_g_next || !err_b_next) {
        free(err_r_curr);
        free(err_g_curr);
        free(err_b_curr);
        free(err_r_next);
        free(err_g_next);
        free(err_b_next);
        free(dither_lut);
        LAST_ERROR = "Failed to allocate buffers";
        return;
    }

    // Reserve a larger replacement palette before mutating any pixels.
    // The existing palette remains available as the source during dithering.
    if (image->palette_size < target_palette_bytes) {
        new_palette = (unsigned char *)malloc(target_palette_bytes);
        if (!new_palette) {
            free(err_r_curr);
            free(err_g_curr);
            free(err_b_curr);
            free(err_r_next);
            free(err_g_next);
            free(err_b_next);
            free(dither_lut);
            LAST_ERROR = "Failed to resize image palette buffer";
            return;
        }
        memcpy(new_palette, target_palette, target_palette_bytes);
    }

    // current row starts with zero propagated error
    memset(err_r_curr, 0, (unsigned int)err_bytes);
    memset(err_g_curr, 0, (unsigned int)err_bytes);
    memset(err_b_curr, 0, (unsigned int)err_bytes);

    // serpentine scan: even rows L->R, odd rows R->L
    for (y = 0; y < height; y++) {
        row_offset = (unsigned long)y * width;
        src_row = image->pixels + row_offset;
        dst_row = image->pixels + row_offset;
        left_to_right = ((y & 1) == 0);

        memset(err_r_next, 0, (unsigned int)err_bytes);
        memset(err_g_next, 0, (unsigned int)err_bytes);
        memset(err_b_next, 0, (unsigned int)err_bytes);

        if (left_to_right) {
            for (x = 0; x < width; x++) {
                pos = x + 1;
                src_idx = src_row[x];
                if (src_idx >= src_num_colors) {
                    src_idx = 0;
                }

                src_r = image->palette[src_idx * 3];
                src_g = image->palette[src_idx * 3 + 1];
                src_b = image->palette[src_idx * 3 + 2];

                work_r = DITHER_CLAMP_8BIT(src_r + (err_r_curr[pos] / DITHER_FS_DIV));
                work_g = DITHER_CLAMP_8BIT(src_g + (err_g_curr[pos] / DITHER_FS_DIV));
                work_b = DITHER_CLAMP_8BIT(src_b + (err_b_curr[pos] / DITHER_FS_DIV));

                // quantize working RGB to 5:5:5 and resolve via precomputed LUT
                key = (((unsigned int)((unsigned char)work_r >> 3)) << 10) |
                      (((unsigned int)((unsigned char)work_g >> 3)) << 5) |
                      ((unsigned int)((unsigned char)work_b >> 3));
                dst_idx = dither_lut[key];
                dst_row[x] = dst_idx;

                // diffuse quantization residual to FS neighbors
                err_r = work_r - target_palette[dst_idx * 3];
                err_g = work_g - target_palette[dst_idx * 3 + 1];
                err_b = work_b - target_palette[dst_idx * 3 + 2];

                err_r_curr[pos + 1] += err_r * DITHER_FS_W_R;
                err_g_curr[pos + 1] += err_g * DITHER_FS_W_R;
                err_b_curr[pos + 1] += err_b * DITHER_FS_W_R;

                err_r_next[pos - 1] += err_r * DITHER_FS_W_DL;
                err_g_next[pos - 1] += err_g * DITHER_FS_W_DL;
                err_b_next[pos - 1] += err_b * DITHER_FS_W_DL;

                err_r_next[pos] += err_r * DITHER_FS_W_D;
                err_g_next[pos] += err_g * DITHER_FS_W_D;
                err_b_next[pos] += err_b * DITHER_FS_W_D;

                err_r_next[pos + 1] += err_r * DITHER_FS_W_DR;
                err_g_next[pos + 1] += err_g * DITHER_FS_W_DR;
                err_b_next[pos + 1] += err_b * DITHER_FS_W_DR;
            }
        } else {
            for (x = width; x > 0; x--) {
                px = x - 1;
                pos = px + 1;
                src_idx = src_row[px];
                if (src_idx >= src_num_colors) {
                    src_idx = 0;
                }

                src_r = image->palette[src_idx * 3];
                src_g = image->palette[src_idx * 3 + 1];
                src_b = image->palette[src_idx * 3 + 2];

                work_r = DITHER_CLAMP_8BIT(src_r + (err_r_curr[pos] / DITHER_FS_DIV));
                work_g = DITHER_CLAMP_8BIT(src_g + (err_g_curr[pos] / DITHER_FS_DIV));
                work_b = DITHER_CLAMP_8BIT(src_b + (err_b_curr[pos] / DITHER_FS_DIV));

                // reverse pass mirrors horizontal diffusion neighbors
                key = (((unsigned int)((unsigned char)work_r >> 3)) << 10) |
                      (((unsigned int)((unsigned char)work_g >> 3)) << 5) |
                      ((unsigned int)((unsigned char)work_b >> 3));
                dst_idx = dither_lut[key];
                dst_row[px] = dst_idx;

                err_r = work_r - target_palette[dst_idx * 3];
                err_g = work_g - target_palette[dst_idx * 3 + 1];
                err_b = work_b - target_palette[dst_idx * 3 + 2];

                err_r_curr[pos - 1] += err_r * DITHER_FS_W_R;
                err_g_curr[pos - 1] += err_g * DITHER_FS_W_R;
                err_b_curr[pos - 1] += err_b * DITHER_FS_W_R;

                err_r_next[pos + 1] += err_r * DITHER_FS_W_DL;
                err_g_next[pos + 1] += err_g * DITHER_FS_W_DL;
                err_b_next[pos + 1] += err_b * DITHER_FS_W_DL;

                err_r_next[pos] += err_r * DITHER_FS_W_D;
                err_g_next[pos] += err_g * DITHER_FS_W_D;
                err_b_next[pos] += err_b * DITHER_FS_W_D;

                err_r_next[pos - 1] += err_r * DITHER_FS_W_DR;
                err_g_next[pos - 1] += err_g * DITHER_FS_W_DR;
                err_b_next[pos - 1] += err_b * DITHER_FS_W_DR;
            }
        }

        // next row becomes current row for subsequent iteration
        tmp_ptr = err_r_curr; err_r_curr = err_r_next; err_r_next = tmp_ptr;
        tmp_ptr = err_g_curr; err_g_curr = err_g_next; err_g_next = tmp_ptr;
        tmp_ptr = err_b_curr; err_b_curr = err_b_next; err_b_next = tmp_ptr;
    }

    free(err_r_curr);
    free(err_g_curr);
    free(err_b_curr);
    free(err_r_next);
    free(err_g_next);
    free(err_b_next);
    free(dither_lut);

    // replace source palette with destination palette after pixel remap
    if (new_palette) {
        free(image->palette);
        image->palette = new_palette;
    } else {
        memcpy(image->palette, target_palette, target_palette_bytes);
    }
    image->palette_size = target_palette_bytes;
}

int img_set_palette(img_t *image, gfx_mode_t mode) {
    unsigned int i, num_colors;
    unsigned char *color_indices;

    if (!image || !image->palette || !image->pixels) {
        LAST_ERROR = "Invalid image data";
        return 0;
    }

    switch (mode) {
        case CGA: break; // palette is meaningless for CGA mode

        case EGA:
            num_colors = image->palette_size / 3;
            if (num_colors > 16) {
                num_colors = 16;

                // image quantization into 16 colors for conformance to EGA hardware palette
                // in a production environment all source content (bitmaps) are supposed to
                // share common palette, but this is a general purpose library that has to
                // offer on-the-fly converions/conformance techniques
                if (!img_quantize(image, 16)) {
                    return 0;
                }
            }

            color_indices = (unsigned char *)malloc(num_colors);
            if (!color_indices) {
                LAST_ERROR = "Failed to allocate indices array";
                return 0;
            }

            for (i = 0; i < num_colors; i++) {
                color_indices[i] = clr_find_nearest_index(image->palette[i * 3],
                                                        image->palette[i * 3 + 1],
                                                        image->palette[i * 3 + 2],
                                                        EGA_PALETTE_16, 16);

                // introspecting against the default 16-color palette requires
                // one more level of indirection to find the actual 64-color index
                if (num_colors <= 16) {
                    color_indices[i] = EGA_DEFAULT_PALETTE_INDICES[color_indices[i]];
                }
            }

            ega_set_palette(color_indices, num_colors);
            free(color_indices);
            break;

        case VGA_13H:
        case VGA_X:
        case VGA_Y:
            // image->palette may be smaller than 768 bytes vga_set_palette() reads
            if (image->palette_size < 768) {
                // stage the palette in a full-size buffer and zero-fill the remainder
                static unsigned char vga_palette[768];
                unsigned int palette_size = image->palette_size;
                if (palette_size > 768) palette_size = 768;
                memcpy(vga_palette, image->palette, palette_size);
                memset(vga_palette + palette_size, 0, 768 - palette_size);
                vga_set_palette(vga_palette);
            } else {
                vga_set_palette(image->palette);
            }
            break;

        default:
            LAST_ERROR = "Unsupported graphics mode";
            return 0;
    }

    return 1;
}

void img_draw(img_t *image, gfx_mode_t mode) {
    unsigned int img_width, img_height;
    unsigned int start_x, start_y;
    int needs_padding;

    // get image dimensions (clamped to screen size)
    img_width = (image->width > GFX_SCREEN_WIDTH) ? GFX_SCREEN_WIDTH : image->width;
    img_height = (image->height > GFX_SCREEN_HEIGHT) ? GFX_SCREEN_HEIGHT : image->height;

    // centering offsets
    start_x = (GFX_SCREEN_WIDTH - img_width) / 2;
    start_y = (GFX_SCREEN_HEIGHT - img_height) / 2;

    // determine if padding is needed
    needs_padding = (img_width < GFX_SCREEN_WIDTH) || (img_height < GFX_SCREEN_HEIGHT);

    switch (mode) {
        case CGA:
            {
                unsigned char *back_buffer = cga_get_back_buffer();
                unsigned int x, y, line_in_bank, byte_in_line, shift, screen_x, screen_y;
                unsigned long src_offset, dst_offset;
                unsigned char pixel_value, dst_byte;

                // clear screen to color 0 (black) only if padding is needed
                if (needs_padding) {
                    memset(back_buffer, 0, CGA_BUFFER_SIZE);
                }

                // convert RGB palette to CGA indices, repack pixels from
                // linear row-major 8-bits per pixel format into CGA's
                // interleaved row-major 2-bits per pixel format and update
                // back buffer
                for (y = 0; y < img_height; y++) {
                    screen_y = start_y + y;
                    line_in_bank = screen_y >> 1;  // y / 2

                    for (x = 0; x < img_width; x++) {
                        screen_x = start_x + x;

                        // get source pixel and convert to CGA color index
                        src_offset = (unsigned long)y * image->width + x;
                        pixel_value = clr_match_rgb_to_cga(
                            image->palette[image->pixels[src_offset] * 3],
                            image->palette[image->pixels[src_offset] * 3 + 1],
                            image->palette[image->pixels[src_offset] * 3 + 2]
                        );

                        // repack and write to back buffer
                        byte_in_line = screen_x >> 2;  // x / 4
                        dst_offset = (line_in_bank * CGA_SCANLINE_SIZE) + byte_in_line;
                        if (screen_y & 1) dst_offset += CGA_ODD_START;

                        shift = 6 - ((screen_x & 3) * 2);
                        dst_byte = back_buffer[dst_offset];
                        dst_byte = (dst_byte & ~(3 << shift)) | ((pixel_value & 3) << shift);
                        back_buffer[dst_offset] = dst_byte;
                    }
                }
            }
            break;

        case EGA:
            {
                unsigned char **back_buffer = ega_get_planar_back_buffer();
                unsigned char far *back_page = ega_get_planar_back_page();
                unsigned char huge *src_row;
                unsigned int x, y, plane, screen_x, screen_y, offset, bit_pos;
                unsigned char pixel_value;

                if (back_buffer) {
                    // clear all planes if padding is needed
                    if (needs_padding) {
                        for (plane = 0; plane < 4; plane++) {
                            memset(back_buffer[plane], 0, EGA_PLANE_SIZE); // 8000 bytes per plane
                        }
                    }

                    // write image data directly to planar back buffer
                    for (y = 0; y < img_height; y++) {
                        src_row = image->pixels + (unsigned long)y * image->width;
                        screen_y = start_y + y;

                        // deinterleave and write directly to planes
                        for (x = 0; x < img_width; x++) {
                            screen_x = start_x + x;
                            pixel_value = src_row[x];

                            // calculate byte and bit position
                            offset = (screen_y * EGA_SCANLINE_SIZE) + (screen_x >> 3);
                            bit_pos = 7 - (screen_x & 7);

                            // distribute pixel bits across 4 planes
                            for (plane = 0; plane < 4; plane++) {
                                if ((pixel_value >> plane) & 1) {
                                    back_buffer[plane][offset] |= (1 << bit_pos);
                                } else {
                                    back_buffer[plane][offset] &= ~(1 << bit_pos);
                                }
                            }
                        }
                    }
                } else if (back_page) {
                    // write image data plane by plane
                    for (plane = 0; plane < 4; plane++) {
                        ega_set_write_plane(plane);
                        ega_set_read_plane(plane);

                        // clear the entire plane if the image doesn't cover the full screen
                        if (needs_padding) _fmemset(back_page, 0, EGA_PLANE_SIZE);

                        // directly write bits into the back page for this plane
                        for (y = 0; y < img_height; y++) {
                            screen_y = start_y + y;
                            for (x = 0; x < img_width; x++) {
                                screen_x = start_x + x;
                                pixel_value = image->pixels[(unsigned long)y * image->width + x];

                                // offset and bit position in planar format
                                offset = (screen_y * EGA_SCANLINE_SIZE) + (screen_x >> 3);
                                bit_pos = 7 - (screen_x & 7);
                                if ((pixel_value >> plane) & 1) {
                                    back_page[offset] |= (1 << bit_pos);
                                } else {
                                    back_page[offset] &= ~(1 << bit_pos);
                                }
                            }
                        }
                    }
                }
            }
            break;

        case VGA_13H:
            {
                unsigned char *back_buffer = vga_get_back_buffer();
                unsigned int x, y, screen_x, screen_y;

                // clear screen to color index 0 only if padding is needed
                if (needs_padding) {
                    memset(back_buffer, 0, VGA_13H_PAGE_SIZE);

                    // copy image data with centering
                    for (y = 0; y < img_height; y++) {
                        screen_y = start_y + y;
                        for (x = 0; x < img_width; x++) {
                            screen_x = start_x + x;
                            back_buffer[screen_y * GFX_SCREEN_WIDTH + screen_x] = 
                                image->pixels[y * image->width + x];
                        }
                    }
                } else {
                    // only safe when the source stride matches the screen stride
                    if (image->width == GFX_SCREEN_WIDTH && image->height == GFX_SCREEN_HEIGHT) {
                        memcpy(back_buffer, image->pixels, VGA_13H_PAGE_SIZE);
                    } else {
                        for (y = 0; y < GFX_SCREEN_HEIGHT; y++) {
                            memcpy(back_buffer + (unsigned long)y * GFX_SCREEN_WIDTH,
                                   image->pixels + (unsigned long)y * image->width,
                                   GFX_SCREEN_WIDTH);
                        }
                    }
                }
            }
            break;

        case VGA_X:
        case VGA_Y:
            {
                unsigned char **back_buffer = vga_get_planar_back_buffer();
                unsigned char far *back_page = vga_get_planar_back_page();
                unsigned int x, y, plane, screen_x, screen_y, dst_offset;
                unsigned int dst_stride = GFX_SCREEN_WIDTH >> 2; // always 80 bytes for RAM buffer
                unsigned char huge *src_row;

                if (back_buffer) {
                    // clear all planes if padding is needed
                    if (needs_padding) {
                        unsigned long plane_size = (mode == VGA_X) ? VGA_X_PAGE_SIZE : VGA_Y_PAGE_SIZE;
                        for (plane = 0; plane < 4; plane++) {
                            memset(back_buffer[plane], 0, plane_size);
                        }
                    }

                    // write image data directly to planar back buffer
                    for (y = 0; y < img_height; y++) {
                        src_row = image->pixels + (unsigned long)y * image->width;
                        screen_y = start_y + y;
                        dst_offset = screen_y * dst_stride;

                        // deinterleave and write directly to planes
                        for (x = 0; x < img_width; x++) {
                            screen_x = start_x + x;
                            plane = screen_x & 3;
                            back_buffer[plane][dst_offset + (screen_x >> 2)] = src_row[x];
                        }
                    }
                } else if (back_page) {
                    unsigned int first_x;
                    unsigned long row_base, plane_offset;
                    unsigned long page_size = (mode == VGA_X) ? VGA_X_PAGE_SIZE : VGA_Y_PAGE_SIZE;
   
                    // write image data plane by plane to avoid per-pixel VGA port I/O
                    for (plane = 0; plane < 4; plane++) {
                        vga_set_write_plane(plane);

                        // clear the entire plane if the image doesn't cover the full screen
                        if (needs_padding) _fmemset(back_page, 0, page_size);

                        first_x = (plane + 4 - (start_x & 3)) & 3;

                        // visit only pixels that map to the currently selected VGA plane
                        for (y = 0; y < img_height; y++) {
                            src_row = image->pixels + (unsigned long)y * image->width;
                            screen_y = start_y + y;
                            row_base = (unsigned long)screen_y * dst_stride;

                            for (x = first_x; x < img_width; x += 4) {
                                plane_offset = row_base + ((start_x + x) >> 2);
                                back_page[plane_offset] = src_row[x];
                            }
                        }
                    }
                }
            }
            break;
    }
}

int img_quantize(img_t *image, unsigned char num_quantized_colors) {
    unsigned int num_colors, iteration;
    unsigned long pixel_count, i, j, k;
    unsigned long min_distance, distance;
    unsigned int closest_cluster;
    unsigned int *color_usage, *cluster_counts;
    unsigned long *cluster_sums_r, *cluster_sums_g, *cluster_sums_b;
    unsigned char *cluster_centers, *new_palette, *palette_to_cluster_map;
    unsigned char pixel_value;

    if (!image || !image->palette || num_quantized_colors == 0 || num_quantized_colors > 255) {
        LAST_ERROR = "Invalid parameters for quantization";
        return 0;
    }

    // number of colors in the original palette
    num_colors = image->palette_size / 3;
    if (num_colors <= num_quantized_colors) {
        return 1; // already has fewer colors than requested
    }

    // allocate all dynamic arrays to reduce stack usage
    color_usage = (unsigned int*)malloc(256 * sizeof(unsigned int));
    cluster_counts = (unsigned int*)malloc(256 * sizeof(unsigned int));
    cluster_sums_r = (unsigned long*)malloc(256 * sizeof(unsigned long));
    cluster_sums_g = (unsigned long*)malloc(256 * sizeof(unsigned long));
    cluster_sums_b = (unsigned long*)malloc(256 * sizeof(unsigned long));
    palette_to_cluster_map = (unsigned char*)malloc(256 * sizeof(unsigned char));
    cluster_centers = (unsigned char*)malloc(num_quantized_colors * 3);

    // check all allocations
    if (!color_usage || !cluster_counts || !cluster_sums_r || !cluster_sums_g || 
        !cluster_sums_b || !palette_to_cluster_map || !cluster_centers) {
        // cleanup any successful allocations
        free(color_usage);
        free(cluster_counts);
        free(cluster_sums_r);
        free(cluster_sums_g);
        free(cluster_sums_b);
        free(palette_to_cluster_map);
        free(cluster_centers);
        LAST_ERROR = "Failed to allocate quantization buffers";
        return 0;
    }

    // step 1: count frequency of each palette color in the actual image
    for (i = 0; i < 256; i++) color_usage[i] = 0;
    pixel_count = (unsigned long)image->width * image->height;

    for (i = 0; i < pixel_count; i++) {
        pixel_value = image->pixels[i];
        if (pixel_value < num_colors) {
            if (color_usage[pixel_value] < 65535U)
                color_usage[pixel_value]++;
        }
    }

    // step 2: improved initialization - balance frequency with brightness distribution
    {
        unsigned char *used_indices;
        unsigned int max_usage, max_index;
        unsigned int freq_centers, brightness_centers;

        used_indices = (unsigned char*)malloc(256 * sizeof(unsigned char));
        if (!used_indices) {
            free(color_usage);
            free(cluster_counts);
            free(cluster_sums_r);
            free(cluster_sums_g);
            free(cluster_sums_b);
            free(palette_to_cluster_map);
            free(cluster_centers);
            LAST_ERROR = "Failed to allocate quantization index buffer";
            return 0;
        }

        for (i = 0; i < 256; i++) used_indices[i] = 0;

        // use 70% frequency-based + 30% brightness-distributed centers
        freq_centers = (num_quantized_colors * 7) / 10;
        brightness_centers = num_quantized_colors - freq_centers;

        // select most frequent colors 
        for (k = 0; k < freq_centers; k++) {
            max_usage = 0;
            max_index = 0;

            // find most frequent unused color
            for (i = 0; i < num_colors; i++) {
                if (!used_indices[i] && color_usage[i] > max_usage) {
                    max_usage = color_usage[i];
                    max_index = i;
                }
            }

            if (max_usage > 0) {
                // copy RGB triplet to cluster centers
                cluster_centers[k * 3]     = image->palette[max_index * 3];
                cluster_centers[k * 3 + 1] = image->palette[max_index * 3 + 1]; 
                cluster_centers[k * 3 + 2] = image->palette[max_index * 3 + 2];
                used_indices[max_index] = 1;
            } else {
                freq_centers = k; // no more frequent colors
                brightness_centers = num_quantized_colors - freq_centers;
                break;
            }
        }

        // ensure good brightness distribution for remaining centers
        if (brightness_centers > 0) {
            unsigned char *brightness_levels;
            unsigned int best_index;

            brightness_levels = (unsigned char*)malloc(256 * sizeof(unsigned char));
            if (!brightness_levels) {
                free(used_indices);
                free(color_usage);
                free(cluster_counts);
                free(cluster_sums_r);
                free(cluster_sums_g);
                free(cluster_sums_b);
                free(palette_to_cluster_map);
                free(cluster_centers);
                LAST_ERROR = "Failed to allocate brightness analysis buffer";
                return 0;
            }

            // brightness level for each color (fixed-point BT.601 luminance)
            for (i = 0; i < num_colors; i++) {
                if (color_usage[i] > 0) {
                    brightness_levels[i] = (unsigned char)(
                        (77U * image->palette[i * 3] +
                        150U * image->palette[i * 3 + 1] +
                         29U * image->palette[i * 3 + 2]) >> 8);
                } else {
                    brightness_levels[i] = 0;
                }
            }

            // select colors that provide good brightness coverage
            for (k = freq_centers; k < num_quantized_colors; k++) {
                unsigned int max_min_brightness_dist = 0;
                best_index = 0;

                // find color that maximizes minimum brightness distance to existing centers
                for (i = 0; i < num_colors; i++) {
                    unsigned int min_brightness_dist = 255;

                    if (used_indices[i] || color_usage[i] == 0) continue;

                    // find minimum brightness distance to existing centers
                    for (j = 0; j < k; j++) {
                        unsigned char center_brightness = (unsigned char)(
                        (77U * cluster_centers[j * 3] +
                        150U * cluster_centers[j * 3 + 1] +
                         29U * cluster_centers[j * 3 + 2]) >> 8);
                        unsigned int brightness_diff = (brightness_levels[i] > center_brightness) ? 
                                                    (brightness_levels[i] - center_brightness) : 
                                                    (center_brightness - brightness_levels[i]);

                        if (brightness_diff < min_brightness_dist) {
                            min_brightness_dist = brightness_diff;
                        }
                    }

                    // prefer colors with good brightness separation
                    if (min_brightness_dist > max_min_brightness_dist) {
                        max_min_brightness_dist = min_brightness_dist;
                        best_index = i;
                    }
                }

                if (max_min_brightness_dist > 10) { // minimum brightness separation threshold
                    cluster_centers[k * 3]     = image->palette[best_index * 3];
                    cluster_centers[k * 3 + 1] = image->palette[best_index * 3 + 1];
                    cluster_centers[k * 3 + 2] = image->palette[best_index * 3 + 2];
                    used_indices[best_index] = 1;
                } else {
                    // fallback: use evenly spaced colors from palette
                    unsigned int fallback_index = ((k - freq_centers) * num_colors) / brightness_centers;
                    while (fallback_index < num_colors && used_indices[fallback_index]) {
                        fallback_index = (fallback_index + 1) % num_colors;
                    }
                    if (fallback_index < num_colors) {
                        cluster_centers[k * 3]     = image->palette[fallback_index * 3];
                        cluster_centers[k * 3 + 1] = image->palette[fallback_index * 3 + 1];
                        cluster_centers[k * 3 + 2] = image->palette[fallback_index * 3 + 2];
                        used_indices[fallback_index] = 1;
                    }
                }
            }

            free(brightness_levels);
        }

        free(used_indices);
    }

    // pre-convert palette colors to LAB once (avoids repeated RGB->LAB in inner loops)
    {
        int *palette_lab;   // num_colors * 3 ints (L, a, b per entry)
        int *centers_lab;   // num_quantized_colors * 3 ints
        unsigned char *centers_lab_dirty;

        palette_lab = (int *)malloc(num_colors * 3 * sizeof(int));
        centers_lab = (int *)malloc(num_quantized_colors * 3 * sizeof(int));
        centers_lab_dirty = (unsigned char *)malloc(num_quantized_colors);
        if (!palette_lab || !centers_lab || !centers_lab_dirty) {
            free(palette_lab);
            free(centers_lab);
            free(centers_lab_dirty);
            free(color_usage);
            free(cluster_counts);
            free(cluster_sums_r);
            free(cluster_sums_g);
            free(cluster_sums_b);
            free(palette_to_cluster_map);
            free(cluster_centers);
            LAST_ERROR = "Failed to allocate quantization LAB buffers";
            return 0;
        }

        for (i = 0; i < num_colors; i++) {
            _rgb_to_lab(image->palette[i * 3], image->palette[i * 3 + 1], image->palette[i * 3 + 2],
                        &palette_lab[i * 3], &palette_lab[i * 3 + 1], &palette_lab[i * 3 + 2]);
        }

        for (k = 0; k < num_quantized_colors; k++) {
            _rgb_to_lab(cluster_centers[k * 3], cluster_centers[k * 3 + 1], cluster_centers[k * 3 + 2],
                        &centers_lab[k * 3], &centers_lab[k * 3 + 1], &centers_lab[k * 3 + 2]);
        }

        // step 3: k-means clustering with empty cluster handling
        for (iteration = 0; iteration < 8; iteration++) {
            unsigned int clusters_changed = 0;

            for (k = 0; k < num_quantized_colors; k++) {
                cluster_counts[k] = 0;
                cluster_sums_r[k] = 0;
                cluster_sums_g[k] = 0;
                cluster_sums_b[k] = 0;
                centers_lab_dirty[k] = 0;
            }

            // assign each palette color to nearest cluster (weighted by usage)
            for (i = 0; i < num_colors; i++) {
                if (color_usage[i] == 0) continue;

                min_distance = 0xFFFFFFFFUL;
                closest_cluster = 0;

                for (k = 0; k < num_quantized_colors; k++) {
                    distance = _lab_distance_sq(&palette_lab[i * 3], &centers_lab[k * 3]);
                    if (distance < min_distance) {
                        min_distance = distance;
                        closest_cluster = k;
                    }
                }

                cluster_counts[closest_cluster] += color_usage[i];
                cluster_sums_r[closest_cluster] += (unsigned long)image->palette[i * 3]     * color_usage[i];
                cluster_sums_g[closest_cluster] += (unsigned long)image->palette[i * 3 + 1] * color_usage[i];
                cluster_sums_b[closest_cluster] += (unsigned long)image->palette[i * 3 + 2] * color_usage[i];
            }

            // update cluster centers and reseed any empty clusters from the
            // palette color that is furthest from all the other centers
            for (k = 0; k < num_quantized_colors; k++) {
                unsigned char old_r = cluster_centers[k * 3];
                unsigned char old_g = cluster_centers[k * 3 + 1];
                unsigned char old_b = cluster_centers[k * 3 + 2];

                if (cluster_counts[k] > 0) {
                    cluster_centers[k * 3]     = (unsigned char)(cluster_sums_r[k] / cluster_counts[k]);
                    cluster_centers[k * 3 + 1] = (unsigned char)(cluster_sums_g[k] / cluster_counts[k]);
                    cluster_centers[k * 3 + 2] = (unsigned char)(cluster_sums_b[k] / cluster_counts[k]);
                } else {
                    unsigned long max_distance = 0;
                    unsigned int best_color_idx = 0;
                    unsigned long dist;

                    for (i = 0; i < num_colors; i++) {
                        unsigned long min_dist_to_centers = 0xFFFFFFFFUL;

                        if (color_usage[i] == 0) continue;

                        for (j = 0; j < num_quantized_colors; j++) {
                            if (j == k) continue;
                            dist = _lab_distance_sq(&palette_lab[i * 3], &centers_lab[j * 3]);
                            if (dist < min_dist_to_centers) {
                                min_dist_to_centers = dist;
                            }
                        }

                        if (min_dist_to_centers > max_distance) {
                            max_distance = min_dist_to_centers;
                            best_color_idx = i;
                        }
                    }

                    if (max_distance > 0) {
                        cluster_centers[k * 3]     = image->palette[best_color_idx * 3];
                        cluster_centers[k * 3 + 1] = image->palette[best_color_idx * 3 + 1];
                        cluster_centers[k * 3 + 2] = image->palette[best_color_idx * 3 + 2];
                    }
                }

                if (abs((int)cluster_centers[k * 3] - (int)old_r) > 2 ||
                    abs((int)cluster_centers[k * 3 + 1] - (int)old_g) > 2 ||
                    abs((int)cluster_centers[k * 3 + 2] - (int)old_b) > 2) {
                    clusters_changed++;
                }

                if (cluster_centers[k * 3] != old_r ||
                    cluster_centers[k * 3 + 1] != old_g ||
                    cluster_centers[k * 3 + 2] != old_b) {
                    centers_lab_dirty[k] = 1;
                }
            }

            // Refresh only centers that changed. Keep centers_lab stable during
            // assignment/reseed so each iteration uses one coherent center set.
            for (k = 0; k < num_quantized_colors; k++) {
                if (centers_lab_dirty[k]) {
                    _rgb_to_lab(cluster_centers[k * 3], cluster_centers[k * 3 + 1], cluster_centers[k * 3 + 2],
                                &centers_lab[k * 3], &centers_lab[k * 3 + 1], &centers_lab[k * 3 + 2]);
                }
            }

            if (clusters_changed == 0 && iteration >= 3) {
                break;
            }
        }

        // step 4: create mapping from original palette indices to cluster indices
        for (i = 0; i < 256; i++) {
            palette_to_cluster_map[i] = 0;
        }

        for (i = 0; i < num_colors; i++) {
            min_distance = 0xFFFFFFFFUL;
            closest_cluster = 0;

            for (k = 0; k < num_quantized_colors; k++) {
                distance = _lab_distance_sq(&palette_lab[i * 3], &centers_lab[k * 3]);
                if (distance < min_distance) {
                    min_distance = distance;
                    closest_cluster = (unsigned int)k;
                }
            }

            palette_to_cluster_map[i] = (unsigned char)closest_cluster;
        }

        free(centers_lab);
        free(centers_lab_dirty);
        free(palette_lab);
    }

    // reserve the replacement palette before remapping image pixels so an
    // allocation failure leaves the original image fully intact
    new_palette = (unsigned char*)malloc(num_quantized_colors * 3);
    if (!new_palette) {
        free(color_usage);
        free(cluster_counts);
        free(cluster_sums_r);
        free(cluster_sums_g);
        free(cluster_sums_b);
        free(palette_to_cluster_map);
        free(cluster_centers);
        LAST_ERROR = "Failed to allocate quantized palette";
        return 0;
    }

    // copy quantized colors to new palette
    for (i = 0; i < num_quantized_colors * 3; i++) {
        new_palette[i] = cluster_centers[i];
    }

    // step 5: remap all image pixels to use the new cluster indices
    for (i = 0; i < pixel_count; i++) {
        pixel_value = image->pixels[i];
        if (pixel_value < num_colors) {
            image->pixels[i] = palette_to_cluster_map[pixel_value];
        } else {
            image->pixels[i] = 0; // invalid pixel value, map to cluster 0
        }
    }

    // step 6: replace the image palette with the quantized colors
    // free old palette and update image container
    free(image->palette);
    image->palette = new_palette;
    image->palette_size = num_quantized_colors * 3;

    // cleanup all dynamic arrays
    free(color_usage);
    free(cluster_counts);
    free(cluster_sums_r);
    free(cluster_sums_g);
    free(cluster_sums_b);
    free(palette_to_cluster_map);
    free(cluster_centers);

    return 1;
}
