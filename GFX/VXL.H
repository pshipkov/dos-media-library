// Voxel Space terrain renderer (Comanche-like) for 16-bit DOS, VGA mode 13H,
// and 80386+ processors
//
// Terrain consists of separate square NxN height and color maps. Each map
// contains one byte per cell in flat row-major order in a caller-owned XMS
// block. Heights are unsigned world-height values. Colors are VGA palette
// indices. N must be a power of two and at least 256. Integer map coordinates
// wrap modulo N.
//
// Sequence:
//   Rendering traverses depth slices near-to-far. At each slice, the kernel
//   advances one terrain ray per logical output column, reads height through
//   FS, projects it with a precomputed fixed-point inverse-z scale, and reads
//   color through GS only when a visible vertical span will be drawn. The
//   per-ray y-buffer permits spans only above nearer terrain, a zero entry is
//   fully occluded. A conservative height-map maximum can reject impossible
//   spans before sampling, and rendering stops when every logical ray is
//   occluded.
//
//   Horizontal LOD selects one logical ray per output pixel or one ray per
//   replicated two-pixel pair. Depth LOD independently selects a dense or
//   sparse near-to-far slice schedule.
//
// Implementation split:
//   VXL.C owns the public API, initialization/teardown, frame storage, depth
//   and camera-relative slice records, sky rendering, collision probes, the
//   odd-width half-LOD tail.
//   VXL386.ASM is USE16 386 terrain kernel called once per frame. The packed
//   far-call frame is its explicit memory ABI. FS and GS implicitly provide
//   the height-map and color-map mappings. The y-buffer is stored in the
//   C-owned frame but initialized and maintained by ASM.
//   Inline assembly remains in VXL.C for unreal-mode FS/GS setup/restore and
//   C-side terrain sampling used by collision and vxl_sample_terrain().
//
// Usage:
//    xms_initialize();
//    vga_initialize(VGA_13H, GFX_RAM_BACK_BUFFER);
//    // allocate and upload flat row-major maps to two caller-owned XMS blocks
//    vga_set_palette(color_palette);
//    vxl_initialize(height_handle, color_handle, map_size,
//                   viewport_width, viewport_height,
//                   sky_palette_indices, sky_palette_count);
//    vxl_set_heightmap_max(heightmap_max);
//    // set camera, call vxl_render(), then vga_flip_buffers() each frame
//    vxl_deinitialize();
//    vga_deinitialize();
//    xms_free_block(height_handle);
//    xms_free_block(color_handle);
//    xms_deinitialize();
//
// Contracts:
// - VGA mode 13H and XMS must be initialized before vxl_initialize().
// - Each XMS block must contain at least N*N bytes. VXL borrows and locks
//   both blocks until vxl_deinitialize(), it unlocks but never frees them.
// - Native 386+ real mode is required: initialization uses LGDT and changes
//   CR0 directly. V86 monitors (including EMM386) and DOS extenders are not
//   supported. Call initialization in foreground with interrupts enabled.
// - FS and GS are reserved while VXL is initialized. Interrupt handlers and
//   other code must not reload them, including POP of a saved selector: that
//   discards the unreal-mode mapping. Teardown sets FS=GS=DS; prior values and
//   the prior GDTR are not restored. VXL is not reentrant.
// - Build with far default data pointers and C calling conventions. The
//   renderer links a USE16 far cdecl assembly kernel.
//   Its code segment must be writable because it patches loop instructions.
// - Sky palette indices are copied during initialization.
// - VXL caches the VGA back-buffer address. Call vxl_deinitialize() before
//   freeing either map, deinitializing XMS, or re/deinitializing VGA.
// - VXL writes palette indices only, the caller configures the VGA palette.

#ifndef VXL_H
#define VXL_H

#include "gfx.h"

// fixed-point precision for camera coordinates (8.8 format)
#define VXL_FP_SHIFT     8
#define VXL_FP_ONE       (1 << VXL_FP_SHIFT)

// Camera state. X/Y use 8.8 world coordinates and wrap at map boundaries.
// Rendering applies terrain clearance to a local Z value and does not modify
// this structure.
typedef struct {
    long pos_x;             // world X position (8.8 fixed-point)
    long pos_y;             // world Y position (8.8 fixed-point)
    int pos_z;              // requested absolute Z in integer height units
    int yaw;                // direction, low 8 bits map to one full circle
    int pitch;              // full-screen horizon row, rescaled to viewport
} vxl_camera_t;

// initialize the voxel space renderer
//
// parameters:
//   xms_heightmap_handle - XMS handle for the height map data
//   xms_colormap_handle  - XMS handle for the color map data
//   map_size             - map size dimension, must be power-of-two, >= 256
//   viewport_width       - render viewport width (0 - use GFX_SCREEN_WIDTH)
//   viewport_height      - render viewport height (0 - use GFX_SCREEN_HEIGHT)
//   sky_palette_indices  - array of palette indices for sky gradient (or NULL)
//   sky_palette_count    - number of entries in sky_palette_indices (or 0)

// returns: 1 on success, 0 on failure

// The handles are borrowed and locked until vxl_deinitialize().
// map_size is the common NxN dimension and must be a power of two >= 256
// whose square fits an XMS 2.0 block (currently at most 4096). Initialization
// queries both borrowed handles and rejects undersized blocks. A zero viewport
// dimension selects the full screen. Larger values are clamped to 320x200.
//
// Sky indices are copied and ordered from the horizon/base band upward.
// NULL or a zero count selects no configured gradient.
int vxl_initialize(unsigned int xms_heightmap_handle,
                   unsigned int xms_colormap_handle,
                   unsigned int map_size,
                   unsigned int viewport_width,
                   unsigned int viewport_height,
                   const unsigned char *sky_palette_indices,
                   unsigned int sky_palette_count);

// Set a conservative upper bound for every byte in the active height map.
// The ASM kernel uses this only to reject samples that cannot improve the
// y-buffer. The default 255 is always safe. An understated value can reject
// visible terrain, values above 255 are clamped. Call after successful
// initialization because initialization resets the bound to 255.
void vxl_set_heightmap_max(unsigned int max_height);

// Reset FS/GS to the current DS, unlock borrowed XMS blocks, balance local A20
// enable, and free VXL-owned buffers. This does not free the XMS blocks or
// deinitialize XMS/VGA.
void vxl_deinitialize(void);

// Render ASM terrain followed by the C-side sky (drawn only above the
// kernel's per-ray y-buffer, so nothing is overdrawn) into the cached VGA-13H
// back buffer. The caller presents it with vga_flip_buffers(). No-op when
// uninitialized or camera is NULL. Camera is not modified.
void vxl_render(const vxl_camera_t *camera);

// Report how many top back-buffer rows the last vxl_render() left identical
// to what the previous flip put on screen, enabling partial flips: the caller
// may copy only rows [result, viewport_height). Valid only if the caller flips
// after every rendered frame and re-copies any overlay it draws above the
// skyline itself. Call at most once per rendered frame, after vxl_render().

// returns:
// Number of unchanged top rows, in [0, viewport_height]. A zero result means
// copy every viewport row, viewport_height means none need copying. The count
// is the smaller of the current and previous frames' terrain-top minima when
// their sky keys and configuration generations match. Returns zero before a
// frame is available, on the first query, after a sky-key or configuration
// change, or without a sky gradient. The sky key is the rendered horizon plus
// the quantized effective altitude. A query with a rendered frame and configured
// gradient advances the comparison history.
int vxl_get_skyline(void);

// Return renderer-owned, read-only 256-entry 8.8 sine/cosine tables.
// The pointers have static lifetime and must not be freed.
const int *vxl_get_sin_table(void);
const int *vxl_get_cos_table(void);

// Directly sample the active XMS maps at 8.8 world coordinates. Integer
// coordinates wrap modulo map_size. Either output may be NULL. If VXL is
// uninitialized, each non-NULL output is set to zero.
void vxl_sample_terrain(long x, long y, int *out_height, unsigned char *out_color);

// Control horizontal terrain-ray resolution. The initial mode is 1.
//   0 = one logical ray and one output pixel per viewport column
//   1 = floor(width/2) rays; ASM writes adjacent replicated pixel pairs.
//       When at least one pair exists, C copies its right pixel into an odd
//       final physical column.
int vxl_get_render_lod(void);
void vxl_set_render_lod(int mode);

// Control the depth-slice schedule. The initial mode is 1.
//   0 = dense: 593 slices, z=1..593 with step 1
//   1 = sparse: 240 slices, z=4..589 with successive steps 1, 2, 3, and 5
int vxl_get_z_depth_lod(void);
void vxl_set_z_depth_lod(int mode);

#endif
