#include <stdlib.h>
#include <string.h>
#include <dos.h>
#include <limits.h>
#include <stddef.h>

#include "cmn.h"
#include "vxl.h"
#include "vga.h"
#include "xms.h"

//
// constants / config
//

#define VXL_MAX_VIEWPORT_WIDTH 320
#define VXL_MAX_VIEWPORT_HEIGHT 200

// camera field of view: half-angle in 256-unit circle (32 = ~45 degrees)
#define VXL_CAMERA_FOV 32

// terrain collision: minimum height above ground and probe sampling distance
#define VXL_CAMERA_MIN_CLEARANCE 10
#define VXL_CAMERA_PROBE_OFFSET (2 << 8)

// Z-depth LOD configuration.
// The z-depth LOD system divides the viewing distance into bands with different
// sampling densities. Near terrain is sampled at every z-unit, far terrain skips
// slices to reduce overdraw and sampling cost.
//
// The first sampled slice starts at VXL_Z_LOD_START rather than 1: with the
// camera clamped at least VXL_CAMERA_MIN_CLEARANCE above the terrain, slices
// at z < 4 project below the viewport essentially always and are rejected
// after paying full sampling cost.
//
// Band counts and steps are otherwise unchanged: sparse mode still renders
// 240 active slices through z=589, preserving its established LOD density.
#define VXL_Z_LOD_START          4
#define VXL_Z_LOD_0_NUM_SLICES 100
#define VXL_Z_LOD_0_STEP_SIZE    1
#define VXL_Z_LOD_1_NUM_SLICES  50
#define VXL_Z_LOD_1_STEP_SIZE    2
#define VXL_Z_LOD_2_NUM_SLICES  30
#define VXL_Z_LOD_2_STEP_SIZE    3
#define VXL_Z_LOD_3_NUM_SLICES  60
#define VXL_Z_LOD_3_STEP_SIZE    5

// derived constant (computed from LOD config above)
#define VXL_VIEWING_DISTANCE ((VXL_Z_LOD_START - 1) + \
                              (VXL_Z_LOD_0_NUM_SLICES * VXL_Z_LOD_0_STEP_SIZE) + \
                              (VXL_Z_LOD_1_NUM_SLICES * VXL_Z_LOD_1_STEP_SIZE) + \
                              (VXL_Z_LOD_2_NUM_SLICES * VXL_Z_LOD_2_STEP_SIZE) + \
                              (VXL_Z_LOD_3_NUM_SLICES * VXL_Z_LOD_3_STEP_SIZE))

// sky gradient: band height in pixels, horizon offset, parallax factor
#define SKY_BAND_HEIGHT    10
#define SKY_HORIZON_OFFSET (-30)
#define SKY_ALTITUDE_SCALE 5

//
// unreal-mode XMS mappings (FS=height, GS=color)
//

// VXL locks both XMS blocks, builds descriptors whose bases are their linear
// addresses and whose limits cover map_size*map_size bytes, enters protected
// mode to load FS/GS, then returns to real mode. The cached bases and map-sized
// limits remain in the hidden segment state. Address-size overrides select
// 32-bit map offsets. The cached segment bases locate the locked XMS blocks.
//
// The C helpers and external kernel directly sample the height map through FS
// and color map through GS without staging data in conventional memory. FS/GS
// remain reserved for these mappings until vxl_deinitialize().
// Loading either register again, even POP of its saved selector, replaces
// the mapping. Interrupt handlers and other code must leave FS/GS untouched.
// This requires native 386+ real mode, with no V86 monitor or DOS extender.
// Initialization runs in foreground with interrupts enabled. Its mode switch
// executes CLI/STI and replaces GDTR. VXL does not restore the previous GDTR
// or previous FS/GS values. Teardown loads both registers from the current DS.
//
// GDT layout:
// - null descriptor (required by x86)
// - code segment (CS, 64KB limit for real mode compatibility)
// - stack segment (SS, 64KB limit)
// - FS = height map (XMS linear base, N*N-byte limit)
// - GS = color map (XMS linear base, N*N-byte limit)
#pragma pack(push, 1)
typedef struct {
    unsigned short limit_low;   // bits 0-15 of segment limit
    unsigned short base_low;    // bits 0-15 of base address
    unsigned char  base_mid;    // bits 16-23 of base address
    unsigned char  access;      // access rights (present, ring, type)
    unsigned char  granularity; // bits 16-19 of limit + flags (G, D/B, L, AVL)
    unsigned char  base_high;   // bits 24-31 of base address
} gdt_entry_t;

typedef struct {
    unsigned short limit;       // GDT size minus 1
    unsigned long  base;        // 32-bit linear address of GDT
} gdt_ptr_t;
#pragma pack(pop)

static gdt_entry_t _gdt[5];
static gdt_ptr_t   _gdt_ptr;

// protected mode selectors (GDT index * 8)
#define VXL_PM_CS_SEL 0x08
#define VXL_PM_SS_SEL 0x10
#define VXL_PM_FS_SEL 0x18
#define VXL_PM_GS_SEL 0x20

// populates a GDT descriptor entry with the given base address and limit
static void gdt_set_entry(gdt_entry_t *entry,
                          unsigned long base,
                          unsigned long limit_bytes,
                          unsigned char access,
                          int is_32bit) {
    // segment limits are 20 bits
    // value is (size - 1) since limits are inclusive
    unsigned long limit_20bit = (limit_bytes == 0) ? 0 : (limit_bytes - 1UL);
    unsigned char granularity = 0;

    // segments larger than 1MB use 4KB page granularity (G bit)
    if (limit_20bit > 0xFFFFFUL) {
        granularity |= 0x80;
        limit_20bit >>= 12;
    }

    // D/B bit controls default operand size (0=16-bit, 1=32-bit)
    if (is_32bit) {
        granularity |= 0x40;
    }

    // pack fields into the 8-byte descriptor format
    entry->limit_low   = (unsigned short)(limit_20bit & 0xFFFFUL);
    entry->base_low    = (unsigned short)(base & 0xFFFFUL);
    entry->base_mid    = (unsigned char)((base >> 16) & 0xFFUL);
    entry->access      = access;
    entry->granularity = (unsigned char)(granularity | ((limit_20bit >> 16) & 0x0FUL));
    entry->base_high   = (unsigned char)((base >> 24) & 0xFFUL);
}

//
// renderer state
//

static int _is_initialized = 0;

// height/color maps geometry
static unsigned int _map_size = 0;      // map dimension N (always power of 2)
static unsigned int _map_mask = 0;      // N-1, for fast coordinate wrapping via AND
static unsigned int _map_shift = 0;     // log2(N), row-major offset: (y << shift) + x

// XMS memory
static unsigned int _xms_heightmap_handle = XMS_HANDLE_INVALID;
static unsigned int _xms_colormap_handle = XMS_HANDLE_INVALID;
static unsigned long _xms_heightmap_addr = 0;   // 32-bit linear address for FS
static unsigned long _xms_colormap_addr = 0;    // 32-bit linear address for GS
static unsigned long _xms_map_bytes = 0;
static int _xms_heightmap_locked = 0;
static int _xms_colormap_locked = 0;
static int _a20_enabled_locally = 0;

// viewport dimensions
static unsigned int _viewport_width = 0;
static unsigned int _viewport_height = 0;

// 256-entry tables for 256 angles (full circle), values in 8.8 fixed-point
// precomputed sin(i * 2*pi/256) * 256, cos(i * 2*pi/256) * 256
static const int _sin_table[256] = {
       0,    6,   12,   18,   25,   31,   37,   43,   49,   56,   62,   68,   74,   80,   86,   92,
      97,  103,  109,  115,  120,  126,  131,  136,  142,  147,  152,  157,  162,  167,  171,  176,
     181,  185,  189,  193,  197,  201,  205,  209,  212,  216,  219,  222,  225,  228,  231,  234,
     236,  238,  241,  243,  244,  246,  248,  249,  251,  252,  253,  254,  254,  255,  255,  256,
     256,  256,  255,  255,  254,  254,  253,  252,  251,  249,  248,  246,  244,  243,  241,  238,
     236,  234,  231,  228,  225,  222,  219,  216,  212,  209,  205,  201,  197,  193,  189,  185,
     181,  176,  171,  167,  162,  157,  152,  147,  142,  136,  131,  126,  120,  115,  109,  103,
      97,   92,   86,   80,   74,   68,   62,   56,   49,   43,   37,   31,   25,   18,   12,    6,
       0,   -6,  -12,  -18,  -25,  -31,  -37,  -43,  -49,  -56,  -62,  -68,  -74,  -80,  -86,  -92,
     -97, -103, -109, -115, -120, -126, -131, -136, -142, -147, -152, -157, -162, -167, -171, -176,
    -181, -185, -189, -193, -197, -201, -205, -209, -212, -216, -219, -222, -225, -228, -231, -234,
    -236, -238, -241, -243, -244, -246, -248, -249, -251, -252, -253, -254, -254, -255, -255, -256,
    -256, -256, -255, -255, -254, -254, -253, -252, -251, -249, -248, -246, -244, -243, -241, -238,
    -236, -234, -231, -228, -225, -222, -219, -216, -212, -209, -205, -201, -197, -193, -189, -185,
    -181, -176, -171, -167, -162, -157, -152, -147, -142, -136, -131, -126, -120, -115, -109, -103,
     -97,  -92,  -86,  -80,  -74,  -68,  -62,  -56,  -49,  -43,  -37,  -31,  -25,  -18,  -12,   -6
};
static const int _cos_table[256] = {
     256,  256,  255,  255,  254,  254,  253,  252,  251,  249,  248,  246,  244,  243,  241,  238,
     236,  234,  231,  228,  225,  222,  219,  216,  212,  209,  205,  201,  197,  193,  189,  185,
     181,  176,  171,  167,  162,  157,  152,  147,  142,  136,  131,  126,  120,  115,  109,  103,
      97,   92,   86,   80,   74,   68,   62,   56,   49,   43,   37,   31,   25,   18,   12,    6,
       0,   -6,  -12,  -18,  -25,  -31,  -37,  -43,  -49,  -56,  -62,  -68,  -74,  -80,  -86,  -92,
     -97, -103, -109, -115, -120, -126, -131, -136, -142, -147, -152, -157, -162, -167, -171, -176,
    -181, -185, -189, -193, -197, -201, -205, -209, -212, -216, -219, -222, -225, -228, -231, -234,
    -236, -238, -241, -243, -244, -246, -248, -249, -251, -252, -253, -254, -254, -255, -255, -256,
    -256, -256, -255, -255, -254, -254, -253, -252, -251, -249, -248, -246, -244, -243, -241, -238,
    -236, -234, -231, -228, -225, -222, -219, -216, -212, -209, -205, -201, -197, -193, -189, -185,
    -181, -176, -171, -167, -162, -157, -152, -147, -142, -136, -131, -126, -120, -115, -109, -103,
     -97,  -92,  -86,  -80,  -74,  -68,  -62,  -56,  -49,  -43,  -37,  -31,  -25,  -18,  -12,   -6,
       0,    6,   12,   18,   25,   31,   37,   43,   49,   56,   62,   68,   74,   80,   86,   92,
      97,  103,  109,  115,  120,  126,  131,  136,  142,  147,  152,  157,  162,  167,  171,  176,
     181,  185,  189,  193,  197,  201,  205,  209,  212,  216,  219,  222,  225,  228,  231,  234,
     236,  238,  241,  243,  244,  246,  248,  249,  251,  252,  253,  254,  254,  255,  255,  256
};

// cached 320-byte VGA row offsets used by the C-side odd-width LOD tail copy
static unsigned int *_row_offset = NULL;

// precomputed map row byte offsets (y << map_shift) for the collision probes
static unsigned long *_map_row_offset = NULL;

// Skyline bookkeeping for vxl_get_skyline(): the topmost row terrain reached
// on the current rendered frame, plus the sky-content key (sky_bottom) and a
// configuration generation so any LOD/viewport change forces a full flip.
static int _skyline_have_frame = 0;
static int _skyline_cur_min = 0;
static int _skyline_cur_key = 0;
static int _skyline_prev_valid = 0;
static int _skyline_prev_min = 0;
static int _skyline_prev_key = 0;
static unsigned int _skyline_generation = 0;
static unsigned int _skyline_prev_generation = 0;

// the active slice count selects a sequential record prefix stored after the
// ASM-managed logical-ray y-buffer in the C-owned packed frame below
static int _z_depth_slices_count = 0;

static int _use_z_depth_lod = 1;

// Compact ray records are rebuilt when yaw, render LOD or z-depth LOD changes.
// Camera position is added in ASM and therefore does not invalidate them.
static int _ray_tables_ready = 0;
static int _camera_yaw = -1;
static unsigned int _heightmap_max = 255;       // conservative visibility bound

static unsigned int _render_stride = 0;         // bytes per row in render target
static unsigned int _num_rendered_columns = 0;  // columns to render (halved in render-lod mode)
static unsigned int _render_column_step = 1;    // output bytes advanced per logical column
static unsigned char *_render_target = NULL;

static int _use_render_lod = 1;
static unsigned int _inverse_frustum_width = 410; // in 8.8 fixed-point format

// virtual rendering viewport with aspect ratio correction
static unsigned int _virtual_frustum_width = 0;  // dimensions of aspect-correct frustum
static unsigned int _virtual_frustum_height = 0; // dimensions of aspect-correct frustum
static unsigned int _crop_offset_x = 0; // pixels to skip from virtual frustum edges
static unsigned int _crop_offset_y = 0; // pixels to skip from virtual frustum edges
static unsigned int _frustum_width = 0; // logical-ray width (may be halved by render LOD)
static unsigned int _crop_x = 0;        // logical-ray crop baked into each slice origin

// This packed frame is the explicit C/ASM memory ABI. FS/GS separately provide
// the implicit height/color mappings. The kernel initializes and maintains the
// logical-ray y-buffer at offset 64 and consumes compact slice records from
// offset 384. One canonical DS segment covers both, while ES remains fixed on
// the render target for the complete terrain call.
// Fields use little-endian 16-bit int and 32-bit long. Keep these layouts and
// the assertions below synchronized with the F_* and R_* EQU values in ASM.
#pragma pack(push, 1)
typedef struct {
    unsigned int z;                        // 00, C-side rebuild key
    unsigned int inverse_z;                // 02, projection scale
    long step_x;                           // 04, per-column 16.16 delta
    long step_y;                           // 08
    unsigned long relative_origin_x;       // 12, camera-relative 16.16
    unsigned long relative_origin_y;       // 16
} vxl386_slice_t;                          // 20 bytes

typedef struct {
    unsigned int target_offset;            // 00
    unsigned int target_segment;           // 02
    unsigned int reserved_04_27[12];       // 04..27
    unsigned int slice_count;              // 28
    unsigned int column_count;             // 30, logical rays / y-buffer entries
    unsigned int map_mask;                 // 32
    unsigned int map_shift;                // 34
    unsigned int viewport_height;          // 36
    unsigned int render_stride;            // 38, required 320-byte target stride
    unsigned int column_step;              // 40, output-byte advance (1 or 2)
    unsigned int span_width;               // 42, byte or replicated word store
    int camera_z;                          // 44
    int horizon_y;                         // 46

    unsigned long camera_base_x;           // 48, camera 8.8 -> 16.16
    unsigned long camera_base_y;           // 52
    unsigned int heightmap_max;            // 56, conservative visibility upper bound
    unsigned int reserved_58_63[3];        // 58..63
    unsigned char y_buffer[VXL_MAX_VIEWPORT_WIDTH]; // 64..383, dense logical rays
    vxl386_slice_t slices[VXL_VIEWING_DISTANCE];    // 384.., active prefix
} vxl386_frame_t;
#pragma pack(pop)

typedef char vxl386_slice_size_must_be_20[
    (sizeof(vxl386_slice_t) == 20u) ? 1 : -1];
typedef char vxl386_frame_size_must_be_12244[
    (sizeof(vxl386_frame_t) == 12244u) ? 1 : -1];

static vxl386_frame_t _vxl386_frame_storage;
static vxl386_frame_t far *_vxl386_frame = NULL;

// TASM USE16 far cdecl entry: one four-byte far pointer, offset then segment
// at SS:[BP+6]/[BP+8] after PUSH BP. The caller removes the argument. RETF
// removes the far return address. Use C calling conventions, not Pascal.
// Preserves BX, SI, DI, BP, DS and ES (16-bit values). FS/GS are never loaded.
// EAX/ECX/EDX, upper EBX/EBP halves and arithmetic flags are clobbered. DF is
// clear on return. This is a 16-bit C ABI, not a 32-bit register-preserving ABI.
// The kernel patches its own code and uses CS-local state - writable code and
// non-reentrant calls are required. The frame and target each fit one segment.
// VXL.C also requires far default data pointers - its LES operands read four
// bytes from ordinary C pointer variables.
extern void far vxl386_render_terrain(vxl386_frame_t far *frame);

// renderer-owned copy of caller-provided sky indices, horizon band upward
static unsigned char *_sky_color_indices = NULL;
static unsigned int _sky_colors_count = 0;

static void _vxl_add_depth_slice(unsigned int z, unsigned long proj_scale) {
    vxl386_slice_t far *slice;
    unsigned long v;

    if (!_vxl386_frame ||
        _z_depth_slices_count >= VXL_VIEWING_DISTANCE) return;

    slice = &_vxl386_frame->slices[_z_depth_slices_count++];
    v = (proj_scale * (65536UL / z)) >> 8;
    if (v > 0x7F00UL) v = 0x7F00UL;

    slice->z = z;
    slice->inverse_z = (unsigned int)v;
    slice->step_x = 0;
    slice->step_y = 0;
    slice->relative_origin_x = 0;
    slice->relative_origin_y = 0;
}

static void _vxl_rebuild_depth_slices(void) {
    int i;
    int z;
    unsigned long proj_scale =
        (unsigned long)_virtual_frustum_height / 2UL;

    if (proj_scale == 0) proj_scale = 1;
    _z_depth_slices_count = 0;

    if (_use_z_depth_lod) {
        z = VXL_Z_LOD_START;
        for (i = 0; i < VXL_Z_LOD_0_NUM_SLICES; i++) {
            _vxl_add_depth_slice((unsigned int)z, proj_scale);
            z += VXL_Z_LOD_0_STEP_SIZE;
        }
        for (i = 0; i < VXL_Z_LOD_1_NUM_SLICES; i++) {
            _vxl_add_depth_slice((unsigned int)z, proj_scale);
            z += VXL_Z_LOD_1_STEP_SIZE;
        }
        for (i = 0; i < VXL_Z_LOD_2_NUM_SLICES; i++) {
            _vxl_add_depth_slice((unsigned int)z, proj_scale);
            z += VXL_Z_LOD_2_STEP_SIZE;
        }
        for (i = 0; i < VXL_Z_LOD_3_NUM_SLICES; i++) {
            _vxl_add_depth_slice((unsigned int)z, proj_scale);
            z += VXL_Z_LOD_3_STEP_SIZE;
        }
    } else {
        for (i = 1; i <= VXL_VIEWING_DISTANCE; i++) {
            _vxl_add_depth_slice((unsigned int)i, proj_scale);
        }
    }

    if (_z_depth_slices_count == 0) {
        _vxl_add_depth_slice(1u, proj_scale);
    }
    if (_vxl386_frame) {
        _vxl386_frame->slice_count =
            (unsigned int)_z_depth_slices_count;
    }
    _ray_tables_ready = 0;
}

// 386 fill: replicated-byte REP STOSD plus a REP STOSB tail, about half the
// store transactions of the RTL's word-based memset. Unaligned head bytes are
// peeled in C (the back buffer is canonically dword-aligned and rows are 320
// bytes, so full-width fills never take that path).
static void _vxl_fill32(unsigned char *dst, unsigned char color,
                        unsigned int count) {
    while (count > 0 && ((unsigned int)FP_OFF((void far *)dst) & 3u) != 0u) {
        *dst++ = color;
        count--;
    }
    if (count == 0) return;
    asm {
        push es
        push di
        les di, DWORD PTR dst
        mov al, color
        mov ah, al
        mov bx, ax
        db 0x66, 0xC1, 0xE0, 0x10   // shl eax, 16
        mov ax, bx                  // EAX = color replicated x4
        mov cx, count
        cld
        mov bx, cx
        shr cx, 2
        db 0x66, 0xF3, 0xAB         // rep stosd
        mov cx, bx
        and cx, 3
        rep stosb
        pop di
        pop es
    }
}

// fill full-width viewport rows [y0, y1) clamped to [0, y_clip]
static void _vxl_fill_rows(unsigned char *target, int y0, int y1,
                           int y_clip, unsigned char color) {
    int y;

    if (y_clip > (int)_viewport_height) y_clip = (int)_viewport_height;
    if (y0 < 0) y0 = 0;
    if (y1 > y_clip) y1 = y_clip;
    if (y0 >= y1) return;

    if (_viewport_width == _render_stride) {
        unsigned int count = (unsigned int)(
            (unsigned long)(y1 - y0) * _render_stride);
        _vxl_fill32(target + (unsigned int)y0 * _render_stride,
                    color, count);
    } else {
        for (y = y0; y < y1; y++) {
            _vxl_fill32(target + (unsigned int)y * _render_stride,
                        color, _viewport_width);
        }
    }
}

// vertical fill of one logical column's sky run: `rows` pixels (doubled to
// word writes in half-LOD mode) starting at byte `offset`, one row apart
static void _vxl_fill_column_pixels(unsigned int offset, int rows,
                                    unsigned char color) {
    unsigned char *p;
    unsigned int s;

    if (rows <= 0) return;
    p = _render_target + offset;
    s = _render_stride;

    if (_render_column_step == 2) {
        asm {
            push es
            push di
            les di, DWORD PTR p
            mov al, color
            mov ah, al
            mov cx, rows
            mov bx, s
            db 0x26, 0x89, 0x05       // mov es:[di], ax
            add di, bx
            dec cx
            db 0x75, 0xF8             // jnz back 8 bytes
            pop di
            pop es
        }
    } else {
        asm {
            push es
            push di
            les di, DWORD PTR p
            mov al, color
            mov cx, rows
            mov bx, s
            db 0x26, 0x88, 0x05       // mov es:[di], al
            add di, bx
            dec cx
            db 0x75, 0xF8             // jnz back 8 bytes
            pop di
            pop es
        }
    }
}

// Extract the integer part of an 8.8 fixed-point long as one unaligned word
// read (bits 8..23), avoiding the RTL long-shift helper. Little-endian, the
// operand must be an addressable long lvalue.
#define VXL_FP_INT_WORD(v) (*(unsigned int *)((unsigned char *)&(v) + 1))

// sample height at the camera center and four cardinal offsets. Row terms
// come from the precomputed row-offset table (three rows, three columns for
// five probes), one inline-ASM block performs five FS reads and returns
// their maximum. vxl_render() clamps only its local Z copy
static int _vxl_sample_camera_height(unsigned long x,
                                     unsigned long y) {
    unsigned long offset0, offset1, offset2, offset3, offset4;
    unsigned long row0, rowp, rowm;
    unsigned int col0, colp, colm;
    long x0 = (long)x;
    long y0 = (long)y;
    long xp = (long)(x + (unsigned long)VXL_CAMERA_PROBE_OFFSET);
    long xm = (long)(x - (unsigned long)VXL_CAMERA_PROBE_OFFSET);
    long yp = (long)(y + (unsigned long)VXL_CAMERA_PROBE_OFFSET);
    long ym = (long)(y - (unsigned long)VXL_CAMERA_PROBE_OFFSET);
    unsigned char h0, h1, h2, h3, h4, max_height;

    row0 = _map_row_offset[VXL_FP_INT_WORD(y0) & _map_mask];
    rowp = _map_row_offset[VXL_FP_INT_WORD(yp) & _map_mask];
    rowm = _map_row_offset[VXL_FP_INT_WORD(ym) & _map_mask];
    col0 = VXL_FP_INT_WORD(x0) & _map_mask;
    colp = VXL_FP_INT_WORD(xp) & _map_mask;
    colm = VXL_FP_INT_WORD(xm) & _map_mask;

    offset0 = row0 + col0;
    offset1 = row0 + colp;
    offset2 = row0 + colm;
    offset3 = rowp + col0;
    offset4 = rowm + col0;

    asm {
        mov ax, WORD PTR offset0
        mov dx, WORD PTR offset0+2
        push dx
        push ax
        db 0x66, 0x58
        db 0x64, 0x67, 0x8A, 0x00
        mov h0, al

        mov ax, WORD PTR offset1
        mov dx, WORD PTR offset1+2
        push dx
        push ax
        db 0x66, 0x58
        db 0x64, 0x67, 0x8A, 0x00
        mov h1, al

        mov ax, WORD PTR offset2
        mov dx, WORD PTR offset2+2
        push dx
        push ax
        db 0x66, 0x58
        db 0x64, 0x67, 0x8A, 0x00
        mov h2, al

        mov ax, WORD PTR offset3
        mov dx, WORD PTR offset3+2
        push dx
        push ax
        db 0x66, 0x58
        db 0x64, 0x67, 0x8A, 0x00
        mov h3, al

        mov ax, WORD PTR offset4
        mov dx, WORD PTR offset4+2
        push dx
        push ax
        db 0x66, 0x58
        db 0x64, 0x67, 0x8A, 0x00
        mov h4, al
    }

    max_height = h0;
    if (h1 > max_height) max_height = h1;
    if (h2 > max_height) max_height = h2;
    if (h3 > max_height) max_height = h3;
    if (h4 > max_height) max_height = h4;
    return (int)max_height;
}


int vxl_initialize(unsigned int xms_heightmap_handle,
                   unsigned int xms_colormap_handle,
                   unsigned int map_size,
                   unsigned int viewport_width,
                   unsigned int viewport_height,
                   const unsigned char *sky_color_indices,
                   unsigned int sky_color_count) {
    int i;
    unsigned long lin_h, lin_c, linear_address;
    unsigned long map_bytes, required_kb;
    unsigned long heightmap_kb, colormap_kb, row_table_bytes;
    unsigned char *back_buffer = vga_get_back_buffer();

    // Only VGA-13H graphics mode is supported in this implementation.
    // A reliable way to check for VGA-13H is to use vga_get_back_buffer(),
    // which returns a non-NULL pointer for VGA-13H mode and NULL for all
    // other graphics modes.
    if (!back_buffer) {
        LAST_ERROR = "Voxel renderer requires VGA-13H mode";
        return 0; // VGA-13H mode is required
    }

    // validate XMS handles
    if (xms_heightmap_handle == XMS_HANDLE_INVALID ||
        xms_colormap_handle == XMS_HANDLE_INVALID) {
        LAST_ERROR = "Invalid XMS handles for voxel renderer";
        return 0;
    }
    if (map_size < 256 || (map_size & (map_size - 1u)) != 0u) {
        LAST_ERROR = "Voxel map size must be a power of two and at least 256";
        return 0; // power of 2, minimum 256
    }
    map_bytes = (unsigned long)map_size * (unsigned long)map_size;
    required_kb = (map_bytes + 1023UL) / 1024UL;
    row_table_bytes = (unsigned long)map_size * (unsigned long)sizeof(unsigned long);
    if (required_kb == 0 || required_kb > 65535UL) {
        LAST_ERROR = "Voxel map exceeds the representable XMS block size";
        return 0;
    }
    if (row_table_bytes > (unsigned long)UINT_MAX) {
        LAST_ERROR = "Voxel map row table exceeds conventional allocation limits";
        return 0;
    }

    // release any existing unreal-mode mappings before calling back into the
    // XMS driver to inspect replacement handles
    vxl_deinitialize();

    if (!xms_get_handle_info(xms_heightmap_handle, &heightmap_kb, NULL, NULL) ||
        !xms_get_handle_info(xms_colormap_handle, &colormap_kb, NULL, NULL)) {
        return 0;
    }
    if (heightmap_kb < required_kb || colormap_kb < required_kb) {
        LAST_ERROR = "Voxel XMS block is smaller than map_size squared";
        return 0;
    }

    // validate and clamp viewport dimensions
    if (viewport_width == 0) viewport_width = (unsigned int)GFX_SCREEN_WIDTH;
    if (viewport_height == 0) viewport_height = (unsigned int)GFX_SCREEN_HEIGHT;
    if (viewport_width > (unsigned int)GFX_SCREEN_WIDTH) viewport_width = (unsigned int)GFX_SCREEN_WIDTH;
    if (viewport_height > (unsigned int)GFX_SCREEN_HEIGHT) viewport_height = (unsigned int)GFX_SCREEN_HEIGHT;
    if (viewport_width > VXL_MAX_VIEWPORT_WIDTH) viewport_width = VXL_MAX_VIEWPORT_WIDTH;
    if (viewport_height > VXL_MAX_VIEWPORT_HEIGHT) viewport_height = VXL_MAX_VIEWPORT_HEIGHT;
    if (viewport_height > 255) viewport_height = 255; // y-buffer uses unsigned char

    // cache viewport dimensions
    _viewport_width = viewport_width;
    _viewport_height = viewport_height;
    _render_target = back_buffer;

    // C-only row-offset table, the external kernel receives its target
    // geometry through the packed frame and never dereferences this allocation
    _row_offset = (unsigned int *)malloc(_viewport_height * sizeof(unsigned int));
    if (!_row_offset) {
        LAST_ERROR = "Failed to allocate voxel renderer viewport buffers";
        return 0;
    }

    // map row byte offsets for the C-side collision probes (y << map_shift)
    _map_row_offset = (unsigned long *)malloc((unsigned int)row_table_bytes);
    if (!_map_row_offset) {
        free(_row_offset); _row_offset = NULL;
        LAST_ERROR = "Failed to allocate voxel renderer map row table";
        return 0;
    }

    // Cache a canonical far pointer to the static frame.  The 0..15 offset
    // keeps its y-buffer and compact records inside one 64KB segment.
    linear_address =
        ((unsigned long)FP_SEG((void far *)&_vxl386_frame_storage) << 4) +
        (unsigned long)FP_OFF((void far *)&_vxl386_frame_storage);
    _vxl386_frame = (vxl386_frame_t far *)MK_FP(
        (unsigned int)(linear_address >> 4),
        (unsigned int)(linear_address & 0x000FUL));
    memset(&_vxl386_frame_storage, 0, sizeof(_vxl386_frame_storage));

    // allocate and copy sky palette indices
    if (sky_color_indices && sky_color_count > 0) {
        _sky_color_indices = (unsigned char *)malloc(sky_color_count);
        if (!_sky_color_indices) {
            LAST_ERROR = "Failed to allocate voxel renderer sky palette";
            vxl_deinitialize();
            return 0;
        }
        for (i = 0; i < sky_color_count; i++) {
            _sky_color_indices[i] = sky_color_indices[i];
        }
        _sky_colors_count = sky_color_count;
    } else {
        _sky_color_indices = NULL;
        _sky_colors_count = 0;
    }

    _map_size = map_size;
    _map_mask = (unsigned int)(map_size - 1u);
    // compute log2(map_size)
    {
        unsigned int v = map_size, r = 0;
        while (v > 1u) { v >>= 1; r++; }
        _map_shift = r;
    }
    // populate the collision-probe row table now that the shift is known
    {
        unsigned int y;
        for (y = 0; y < map_size; y++) {
            _map_row_offset[y] = (unsigned long)y << _map_shift;
        }
    }
    _vxl386_frame->map_mask = _map_mask;
    _vxl386_frame->map_shift = _map_shift;
    _vxl386_frame->viewport_height = _viewport_height;
    _vxl386_frame->heightmap_max = _heightmap_max;

    // the target and canonical frame pointer remain stable for the complete
    // VGA/VXL lifetime, so descriptor setup is not repeated every frame
    linear_address =
        ((unsigned long)FP_SEG((void far *)_render_target) << 4) +
        (unsigned long)FP_OFF((void far *)_render_target);
    _vxl386_frame->target_offset =
        (unsigned int)(linear_address & 0x000FUL);
    _vxl386_frame->target_segment =
        (unsigned int)(linear_address >> 4);

    _xms_colormap_handle = xms_colormap_handle;
    _xms_heightmap_handle = xms_heightmap_handle;
    _xms_map_bytes = map_bytes;

    // hold one local A20 enable for exactly the renderer lifetime
    if (!xms_set_local_a20_state(1)) {
        vxl_deinitialize();
        return 0;
    }
    _a20_enabled_locally = 1;

    // lock blocks
    if (!xms_lock_block(_xms_heightmap_handle, &lin_h)) {
        vxl_deinitialize();
        return 0;
    }
    _xms_heightmap_locked = 1;
    if (!xms_lock_block(_xms_colormap_handle, &lin_c)) {
        vxl_deinitialize();
        return 0;
    }
    _xms_colormap_locked = 1;
    _xms_heightmap_addr = lin_h;
    _xms_colormap_addr = lin_c;

    // configure FS/GS segments for unreal mode XMS access
    {
        unsigned short rm_cs, rm_ss, ds_seg;

        asm mov rm_cs, cs
        asm mov rm_ss, ss

        // build GDT: null, code, stack, FS (height map), GS (color map)
        memset(_gdt, 0, sizeof(_gdt));
        gdt_set_entry(&_gdt[1], ((unsigned long)rm_cs << 4), 65536UL, 0x9A, 0);
        gdt_set_entry(&_gdt[2], ((unsigned long)rm_ss << 4), 65536UL, 0x92, 0);
        gdt_set_entry(&_gdt[3], _xms_heightmap_addr, _xms_map_bytes, 0x92, 1);
        gdt_set_entry(&_gdt[4], _xms_colormap_addr, _xms_map_bytes, 0x92, 1);

        // compute GDT linear address (DS segment base + offset)
        asm mov ds_seg, ds
        _gdt_ptr.limit = (unsigned short)(sizeof(_gdt) - 1u);
        _gdt_ptr.base  = ((unsigned long)ds_seg << 4) + (unsigned long)(unsigned)&_gdt;

        // Unreal mode transition sequence.
        // Turbo C doesn't support these instructions directly,
        // so emit raw opcodes via db directives.
        asm {
            cli                         // disable interrupts during mode switch
            db 0x0F, 0x01, 0x16         // lgdt [_gdt_ptr] - load GDT register
            dw OFFSET _gdt_ptr
            db 0x0F, 0x20, 0xC0         // mov eax, cr0
            db 0x66, 0x83, 0xC8, 0x01   // or eax, 1 - set PE (protection enable)
            db 0x0F, 0x22, 0xC0         // mov cr0, eax - enter protected mode
            db 0xEB, 0x00               // jmp short $+2 - flush prefetch queue
            mov ax, VXL_PM_FS_SEL       // load FS with height map descriptor
            db 0x8E, 0xE0               // mov fs, ax
            mov ax, VXL_PM_GS_SEL       // load GS with color map descriptor
            db 0x8E, 0xE8               // mov gs, ax
            db 0x0F, 0x20, 0xC0         // mov eax, cr0
            db 0x66, 0x83, 0xE0, 0xFE   // and eax, 0xFFFFFFFE - clear PE
            db 0x0F, 0x22, 0xC0         // mov cr0, eax - back to real mode
            db 0xEB, 0x00               // jmp short $+2 - flush prefetch queue
            sti                         // re-enable interrupts
        }
        // FS/GS retain the cached XMS bases and map-sized limits in real mode.
    }

    // virtual rendering viewport with aspect ratio correction
    //
    // When viewport aspect differs from screen aspect, compute a virtual
    // frustum that "covers" the viewport and is center-cropped its size.
    //
    // example: viewport=256x160, screen=320x200
    //   viewport aspect: 256/160 = 1.6
    //   screen aspect:   320/200 = 1.6 (same, no cropping needed)
    //
    // example: viewport=256x160, screen=320x240
    //   viewport aspect: 256/160 = 1.6
    //   screen aspect:   320/240 = 1.33 (narrower, crop x)
    {
        unsigned long lhs = (unsigned long)_viewport_width * (unsigned long)GFX_SCREEN_HEIGHT;
        unsigned long rhs = (unsigned long)_viewport_height * (unsigned long)GFX_SCREEN_WIDTH;

        if (lhs >= rhs) {
            // viewport is wider than screen: match width, crop vertically
            _virtual_frustum_width = _viewport_width;
            _virtual_frustum_height = (unsigned int)(lhs / (unsigned long)GFX_SCREEN_WIDTH);
            if (_virtual_frustum_height < _viewport_height)
                _virtual_frustum_height = _viewport_height;
            _crop_offset_x = 0;
            _crop_offset_y = (_virtual_frustum_height > _viewport_height) ?
                            ((_virtual_frustum_height - _viewport_height) / 2u) : 0;
        } else {
            // viewport is taller than screen: match height, crop horizontally
            _virtual_frustum_height = _viewport_height;
            _virtual_frustum_width = (unsigned int)(rhs / (unsigned long)GFX_SCREEN_HEIGHT);
            if (_virtual_frustum_width < _viewport_width)
                _virtual_frustum_width = _viewport_width;
            _crop_offset_y = 0;
            _crop_offset_x = (_virtual_frustum_width > _viewport_width) ?
            ((_virtual_frustum_width - _viewport_width) / 2u) : 0;
        }

        // align to even pixels for render-lod compatibility (divides by 2)
        _virtual_frustum_width &= ~1u;
        _crop_offset_x &= ~1u;
        if (_virtual_frustum_width == 0) _virtual_frustum_width = 2;
    }

    // row offsets + render window depend on runtime render-lod mode
    vxl_set_render_lod(_use_render_lod);

    // build the exact active z schedule and its projection factors
    _vxl_rebuild_depth_slices();
    _is_initialized = 1;
    return 1;
}

void vxl_deinitialize(void) {
    // release the implicit ASM inputs first, reset FS/GS to the current DS
    // before unlocking the borrowed XMS blocks that supplied their bases
    if (_is_initialized) {
        asm {
            mov ax, ds
            db 0x8E, 0xE0 // mov fs, ax
            db 0x8E, 0xE8 // mov gs, ax
        }
    }

    if (_xms_colormap_locked &&
        _xms_colormap_handle != XMS_HANDLE_INVALID) {
        xms_unlock_block(_xms_colormap_handle);
    }
    _xms_colormap_locked = 0;
    if (_xms_heightmap_locked &&
        _xms_heightmap_handle != XMS_HANDLE_INVALID) {
        xms_unlock_block(_xms_heightmap_handle);
    }
    _xms_heightmap_locked = 0;
    if (_a20_enabled_locally) {
        xms_set_local_a20_state(0);
        _a20_enabled_locally = 0;
    }
    _xms_heightmap_handle = XMS_HANDLE_INVALID;
    _xms_colormap_handle = XMS_HANDLE_INVALID;
    _xms_heightmap_addr = 0;
    _xms_colormap_addr = 0;
    _map_size = 0;
    _map_mask = 0;
    _map_shift = 0;
    _xms_map_bytes = 0;

    // Free only VXL-owned conventional-memory buffers. XMS handles remain
    // caller-owned, the local A20 enable above merely balances VXL's request.
    if (_row_offset) { free(_row_offset); _row_offset = NULL; }
    if (_map_row_offset) { free(_map_row_offset); _map_row_offset = NULL; }
    if (_sky_color_indices) { free(_sky_color_indices); _sky_color_indices = NULL; }
    _skyline_have_frame = 0;
    _skyline_prev_valid = 0;
    _skyline_generation++;
    _vxl386_frame = NULL;
    _render_target = NULL;
    _sky_colors_count = 0;

    _viewport_width = 0;
    _viewport_height = 0;
    _heightmap_max = 255;
    _is_initialized = 0;
    _ray_tables_ready = 0;
}

const int *vxl_get_sin_table(void) {
    return _sin_table;
}

const int *vxl_get_cos_table(void) {
    return _cos_table;
}

void vxl_render(const vxl_camera_t *camera) {
    int i, camera_pos_z, horizon_y;
    unsigned long camera_pos_x, camera_pos_y;

    if (!_is_initialized || !camera ||
        !_render_target || !_vxl386_frame) {
        return;
    }

    // cache camera position (8.8)
    camera_pos_x = (unsigned long)camera->pos_x;
    camera_pos_y = (unsigned long)camera->pos_y;

    // Rebuild compact camera-relative records only when ray geometry changes.
    // Camera X/Y are supplied once in the frame and added per slice by ASM,
    // so ordinary translation does not invalidate these records.
    if (!_ray_tables_ready || camera->yaw != _camera_yaw) {
        int camera_yaw_left, camera_yaw_right, cos_left, sin_left, cos_span, sin_span;
        long step_delta_x, step_delta_y, step_acc_x = 0, step_acc_y = 0;
        long dir_x, dir_y;
        long delta_x_by[6], delta_y_by[6];
        unsigned long dir_x_by[6], dir_y_by[6];
        unsigned long relative_acc_x = 0, relative_acc_y = 0;
        unsigned int slice_index, prev_z = 0;
        int k;
        vxl386_slice_t far *slice;

        camera_yaw_left  = (camera->yaw - VXL_CAMERA_FOV) & 255;
        camera_yaw_right = (camera->yaw + VXL_CAMERA_FOV) & 255;
        cos_left = _cos_table[camera_yaw_left];
        sin_left = _sin_table[camera_yaw_left];
        cos_span = _cos_table[camera_yaw_right] - cos_left;
        sin_span = _sin_table[camera_yaw_right] - sin_left;

        step_delta_x = (long)cos_span * _inverse_frustum_width;
        step_delta_y = (long)sin_span * _inverse_frustum_width;
        dir_x = (long)cos_left << 8;
        dir_y = (long)sin_left << 8;

        // grouped per-z deltas: advancing an accumulator by dz z-units in one
        // add is exact (32-bit adds are associative), so walking only the
        // active records replaces the old accumulate-at-every-z loop
        delta_x_by[1] = step_delta_x;
        delta_y_by[1] = step_delta_y;
        dir_x_by[1] = (unsigned long)dir_x;
        dir_y_by[1] = (unsigned long)dir_y;
        for (k = 2; k <= 5; k++) {
            delta_x_by[k] = delta_x_by[k - 1] + step_delta_x;
            delta_y_by[k] = delta_y_by[k - 1] + step_delta_y;
            dir_x_by[k] = dir_x_by[k - 1] + (unsigned long)dir_x;
            dir_y_by[k] = dir_y_by[k - 1] + (unsigned long)dir_y;
        }

        for (slice_index = 0;
             slice_index < (unsigned int)_z_depth_slices_count;
             slice_index++) {
            unsigned int dz;

            slice = &_vxl386_frame->slices[slice_index];
            dz = slice->z - prev_z;
            prev_z = slice->z;
            while (dz > 5u) {
                step_acc_x += delta_x_by[5];
                step_acc_y += delta_y_by[5];
                relative_acc_x += dir_x_by[5];
                relative_acc_y += dir_y_by[5];
                dz -= 5u;
            }
            if (dz) {
                step_acc_x += delta_x_by[dz];
                step_acc_y += delta_y_by[dz];
                relative_acc_x += dir_x_by[dz];
                relative_acc_y += dir_y_by[dz];
            }

            // step = acc >> 8 (arithmetic), composed from bytes to avoid the
            // RTL long-shift helper call per record
            {
                unsigned char *s = (unsigned char *)&step_acc_x;
                unsigned char *d = (unsigned char *)&slice->step_x;
                d[0] = s[1]; d[1] = s[2]; d[2] = s[3];
                d[3] = (unsigned char)((s[3] & 0x80u) ? 0xFFu : 0u);
                s = (unsigned char *)&step_acc_y;
                d = (unsigned char *)&slice->step_y;
                d[0] = s[1]; d[1] = s[2]; d[2] = s[3];
                d[3] = (unsigned char)((s[3] & 0x80u) ? 0xFFu : 0u);
            }

            if (_crop_x) {
                slice->relative_origin_x =
                    relative_acc_x +
                    (unsigned long)(slice->step_x * (long)_crop_x);
                slice->relative_origin_y =
                    relative_acc_y +
                    (unsigned long)(slice->step_y * (long)_crop_x);
            } else {
                slice->relative_origin_x = relative_acc_x;
                slice->relative_origin_y = relative_acc_y;
            }
        }

        _camera_yaw = camera->yaw;
        _ray_tables_ready = 1;
    }

    camera_pos_z = camera->pos_z;

    // clamp the effective frame Z to the maximum of center/+X/-X/+Y/-Y
    // height probes plus clearance
    {
        int terrain_height =
            _vxl_sample_camera_height(camera_pos_x, camera_pos_y);
        if (camera_pos_z < terrain_height + VXL_CAMERA_MIN_CLEARANCE) {
            camera_pos_z = terrain_height + VXL_CAMERA_MIN_CLEARANCE;
        }
    }

    // compute horizon y coordinate in the virtual viewport, then crop to the real VXL viewport
    if (GFX_SCREEN_HEIGHT > 0) {
        long virtual_horizon_y = (long)camera->pitch * (long)_virtual_frustum_height / (long)GFX_SCREEN_HEIGHT;
        horizon_y = (int)(virtual_horizon_y - (long)_crop_offset_y);
    } else {
        horizon_y = camera->pitch;
    }
    // clamp the horizon before the C sky fill and ASM projection
    if (horizon_y >= (int)_viewport_height) horizon_y = (int)_viewport_height - 1;
    if (horizon_y < 0) horizon_y = 0;

    // Terrain rendering crosses one far-call boundary into VXL386.ASM. The
    // kernel resets one dense y-buffer entry per logical ray, consumes compact
    // sequential slice records front-to-back, and derives a per-slice threshold
    // from heightmap_max to reject rays that cannot improve before computing a
    // map address. It reads height through FS, fetches GS color only for visible
    // spans, and writes byte pixels or replicated word pairs directly to the 320
    // byte-stride target. Rendering can stop once every logical ray reaches y=0.
    //
    // Terrain runs before the sky: per logical column the kernel's spans cover
    // exactly rows [y_buffer[c], viewport_height), so painting the sky only on
    // rows [0, y_buffer[c]) afterwards produces the identical frame while
    // skipping every sky write that terrain used to overdraw.
    _vxl386_frame->camera_z = camera_pos_z;
    _vxl386_frame->horizon_y = horizon_y;
    _vxl386_frame->camera_base_x = camera_pos_x << 8;
    _vxl386_frame->camera_base_y = camera_pos_y << 8;
    vxl386_render_terrain(_vxl386_frame);

    // Render sky from VXL's copied palette indices, ordered horizon upward.
    // Rows above the global skyline (the minimum y-buffer entry) are all sky
    // and use full-width 32-bit fills. The ragged band between the global
    // skyline and each column's terrain top is filled per column.
    {
        unsigned int sky_color_count = _sky_colors_count;
        unsigned char sky_base_color_index = (sky_color_count > 0) ? _sky_color_indices[0] : 0;
        int sky_bottom = horizon_y - SKY_HORIZON_OFFSET + (camera_pos_z / SKY_ALTITUDE_SCALE);
        unsigned char far *y_buffer = _vxl386_frame->y_buffer;
        unsigned int columns = _num_rendered_columns;
        int min_skyline = (int)_viewport_height;
        int y0, y1;

        for (i = 0; i < (int)columns; i++) {
            if ((int)y_buffer[i] < min_skyline) min_skyline = (int)y_buffer[i];
        }

        // full-width region: rows [0, min_skyline), same fills as before but
        // clipped to the skyline
        if (sky_color_count == 0) {
            // Preserve the no-gradient contract: only the base region is painted,
            // with the last row explicitly initialized when sky_bottom lies below
            // the viewport.
            if (sky_bottom <= 0) {
                _vxl_fill_rows(_render_target, 0,
                               (int)_viewport_height, min_skyline,
                               sky_base_color_index);
            } else if (sky_bottom < (int)_viewport_height) {
                _vxl_fill_rows(_render_target, sky_bottom,
                               (int)_viewport_height, min_skyline,
                               sky_base_color_index);
            } else {
                _vxl_fill_rows(_render_target,
                               (int)_viewport_height - 1,
                               (int)_viewport_height, min_skyline,
                               sky_base_color_index);
            }
        } else {
            // region at/below sky_bottom is the horizon color
            if (sky_bottom <= 0) {
                _vxl_fill_rows(_render_target, 0,
                               (int)_viewport_height, min_skyline,
                               sky_base_color_index);
            } else if (sky_bottom < (int)_viewport_height) {
                _vxl_fill_rows(_render_target, sky_bottom,
                               (int)_viewport_height, min_skyline,
                               sky_base_color_index);
            }

            // fill sky gradient bands
            for (i = 0; i < (int)sky_color_count; i++) {
                y0 = sky_bottom - (i + 1) * SKY_BAND_HEIGHT;
                y1 = sky_bottom - i * SKY_BAND_HEIGHT;
                if (y1 <= 0) break;
                _vxl_fill_rows(_render_target, y0, y1, min_skyline,
                               _sky_color_indices[i]);
            }

            // clamp the region above the top band to the top-band color
            y1 = sky_bottom - (int)sky_color_count * SKY_BAND_HEIGHT;
            if (y1 > 0) {
                _vxl_fill_rows(
                    _render_target, 0, y1, min_skyline,
                    _sky_color_indices[sky_color_count - 1]);
            }
        }

        // ragged region: per column, rows [min_skyline, y_buffer[c]) get the
        // same per-row colors the full-width fills would have written
        if (min_skyline < (int)_viewport_height) {
            // first row the old sky pass would paint (everything above it is
            // untouched history in no-gradient mode)
            int paint_top = 0;
            if (sky_color_count == 0) {
                if (sky_bottom > 0) {
                    paint_top = (sky_bottom < (int)_viewport_height)
                                ? sky_bottom : ((int)_viewport_height - 1);
                }
            }
            for (i = 0; i < (int)columns; i++) {
                int top = (int)y_buffer[i];
                int y = min_skyline;
                unsigned int column_offset =
                    (unsigned int)i * _render_column_step;

                if (y < paint_top) y = paint_top;
                while (y < top) {
                    unsigned char color;
                    int run_end;

                    if (y >= sky_bottom || sky_color_count == 0) {
                        color = sky_base_color_index;
                        run_end = top;
                    } else {
                        int band = (sky_bottom - 1 - y) / SKY_BAND_HEIGHT;
                        if (band >= (int)sky_color_count) {
                            color = _sky_color_indices[sky_color_count - 1];
                            run_end = sky_bottom -
                                      (int)sky_color_count * SKY_BAND_HEIGHT;
                        } else {
                            color = _sky_color_indices[band];
                            run_end = sky_bottom - band * SKY_BAND_HEIGHT;
                        }
                        if (run_end > top) run_end = top;
                    }
                    _vxl_fill_column_pixels(
                        _row_offset[y] + column_offset,
                        run_end - y, color);
                    y = run_end;
                }
            }
        }

        // publish this frame's skyline statistics for vxl_get_skyline()
        _skyline_cur_min = min_skyline;
        _skyline_cur_key = sky_bottom;
        _skyline_have_frame = 1;
    }

    // Half LOD traces floor(width/2) logical rays and ASM writes pixel pairs.
    // For an odd viewport with at least one pair, copy its right pixel into the
    // unpaired final physical column in C.
    if (_use_render_lod && (_viewport_width & 1u) &&
        _num_rendered_columns > 0) {
        unsigned int tail_x = _viewport_width - 1u;
        for (i = 0; i < (int)_viewport_height; i++) {
            unsigned int dst = _row_offset[i] + tail_x;
            _render_target[dst] = _render_target[dst - 1u];
        }
    }
}

int vxl_get_render_lod(void) {
    return _use_render_lod;
}

void vxl_set_render_lod(int mode) {
    int i;

    _use_render_lod = mode ? 1 : 0;
    _skyline_generation++;   // geometry changed: next partial flip unsafe

    if (_use_render_lod) {
        // half as many logical rays, written directly as pixel pairs.
        unsigned int half_width = _viewport_width / 2;
        for (i = 0; i < (int)_viewport_height; i++) {
            _row_offset[i] = i * (unsigned int)GFX_SCREEN_WIDTH;
        }
        _render_stride = (unsigned int)GFX_SCREEN_WIDTH;
        _num_rendered_columns = half_width;
        _render_column_step = 2;

        // ray stepping is based on the virtual viewport width
        _frustum_width = _virtual_frustum_width / 2;
        if (_frustum_width == 0) _frustum_width = 1;
        _crop_x = _crop_offset_x / 2;
        _inverse_frustum_width = (unsigned int)(65536UL / _frustum_width);
    } else {
        // full viewport rendered into VGA back buffer (stride = GFX_SCREEN_WIDTH)
        for (i = 0; i < (int)_viewport_height; i++) {
            _row_offset[i] = i * (unsigned int)GFX_SCREEN_WIDTH;
        }
        _render_stride = (unsigned int)GFX_SCREEN_WIDTH;
        _num_rendered_columns = _viewport_width;
        _render_column_step = 1;

        _frustum_width = _virtual_frustum_width;
        if (_frustum_width == 0) _frustum_width = 1;
        _crop_x = _crop_offset_x;
        _inverse_frustum_width = (unsigned int)(65536UL / _frustum_width);
    }

    if (_vxl386_frame) {
        _vxl386_frame->column_count = _num_rendered_columns;
        _vxl386_frame->render_stride = _render_stride;
        _vxl386_frame->column_step = _render_column_step;
        _vxl386_frame->span_width = _use_render_lod ? 2u : 1u;
    }

    // force-rebuild the compact camera-relative ray records
    _ray_tables_ready = 0;
}

int vxl_get_z_depth_lod(void) {
    return _use_z_depth_lod;
}

void vxl_set_z_depth_lod(int mode) {
    _use_z_depth_lod = mode ? 1 : 0;
    _skyline_generation++;   // schedule changed: next partial flip unsafe
    _vxl_rebuild_depth_slices();
}

int vxl_get_skyline(void) {
    int result = 0;

    if (!_is_initialized || !_skyline_have_frame) return 0;

    if (_sky_colors_count == 0) return 0;

    if (_skyline_prev_valid &&
        _skyline_prev_key == _skyline_cur_key &&
        _skyline_prev_generation == _skyline_generation) {
        result = (_skyline_cur_min < _skyline_prev_min)
                 ? _skyline_cur_min : _skyline_prev_min;
    }

    _skyline_prev_valid = 1;
    _skyline_prev_min = _skyline_cur_min;
    _skyline_prev_key = _skyline_cur_key;
    _skyline_prev_generation = _skyline_generation;
    return result;
}

void vxl_set_heightmap_max(unsigned int max_height) {
    if (max_height > 255u) max_height = 255u;
    _heightmap_max = max_height;
    if (_vxl386_frame) {
        _vxl386_frame->heightmap_max = max_height;
    }
}

void vxl_sample_terrain(long x, long y, int *out_height, unsigned char *out_color) {
    unsigned char h, c;
    unsigned long offset_32bit;

    if (!_is_initialized) {
        if (out_height) *out_height = 0;
        if (out_color) *out_color = 0;
        return;
    }

    // use the integer parts of 8.8 world coordinates, wrap each by the
    // power-of-two map mask, and flatten y*N+x to a 32-bit byte offset
    offset_32bit = (((y >> 8) & _map_mask) << _map_shift) + ((x >> 8) & _map_mask);

    // sample height map from FS segment
    if (out_height) {
        asm {
            // EAX is caller-clobbered, using it avoids corrupting callee-saved SI
            mov ax, WORD PTR offset_32bit    // AX = low 16 bits of offset
            mov dx, WORD PTR offset_32bit+2  // DX = high 16 bits of offset
            push dx                          // push high word first (little-endian)
            push ax                          // push low word second
            db 0x66, 0x58                    // pop eax
            // read byte from height map via unreal mode FS segment
            // 0x64 = FS segment override prefix
            // 0x67 = 32-bit address size override (use EAX not BX+SI)
            db 0x64, 0x67, 0x8A, 0x00        // mov al, fs:[eax]
            mov h, al                        // store result
        }
        *out_height = (int)h;
    }

    // sample color map from GS segment
    if (out_color) {
        asm {
            // same technique as above - load offset into caller-clobbered EAX
            mov ax, WORD PTR offset_32bit    // AX = low 16 bits of offset
            mov dx, WORD PTR offset_32bit+2  // DX = high 16 bits of offset
            push dx                          // push high word first
            push ax                          // push low word second
            db 0x66, 0x58                    // pop eax
            // read byte from color map via unreal mode GS segment
            db 0x65, 0x67, 0x8A, 0x00        // mov al, gs:[eax]
            mov c, al                        // store result
        }
        *out_color = c;
    }
}
