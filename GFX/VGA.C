#include <mem.h>    // for _fmemset, _fmemcpy
#include <dos.h>    // int86, inp, outp - BIOS interrupts and port I/O
#include <alloc.h>  // malloc, free
#include <string.h> // memset, _fmemset, _fmemcpy

#include "cmn.h"
#include "vga.h"

#define WIDTH 320
#define HEIGHT 200

#define VGA_X_HEIGHT 240

#define PALETTE_WRITE 0x3C8 // palette write index - selects color to modify
#define PALETTE_DATA 0x3C9  // palette data port - RGB values (6-bit each)

#define STATUS 0x3DA        // input status register 1

// VGA-X/Y hardware ports
#define SC_INDEX 0x3C4      // sequence controller index
#define SC_DATA 0x3C5       // sequence controller data
#define GC_INDEX 0x3CE      // graphics controller index  
#define GC_DATA 0x3CF       // graphics controller data
#define CRTC_INDEX 0x3D4    // CRT controller index
#define CRTC_DATA 0x3D5     // CRT controller data

// VGA-X/Y register indices
#define MAP_MASK 0x02        // sequence controller map mask register
#define READ_MAP 0x04        // graphics controller read map register
#define START_ADDR_HIGH 0x0C // CRTC start address high byte
#define START_ADDR_LOW 0x0D  // CRTC start address low byte
#define CRTC_OVERFLOW 0x07    // CRTC overflow register (line compare bit 8)
#define CRTC_MAX_SCAN 0x09    // CRTC max scan line (line compare bit 9)
#define CRTC_LINE_CMP 0x18    // CRTC line compare (bits 0-7)
#define AC_INDEX 0x3C0       // Attribute Controller Index/Data
#define AC_HPP 0x13          // Attribute Controller Horizontal Pixel Panning

// VGA-X/Y hardware constants
#define VGA_NUM_PAGES 4      // maximum pages that fit in 256KB video memory

// current video mode tracking
static gfx_mode_t _mode;

// draw target for VGA-X/Y modes - determines where drawing operations occur
// GFX_RAM_BACK_BUFFER: fast CPU access, requires RAM-to-VRAM copy on flip
// GFX_VRAM_BACK_PAGE: direct VRAM access, no copy needed but slower draws
//                 for systems with ISA/VLB/PCI bus frequencies slower
//                 than Front Side Bus (FSB)
static gfx_draw_target_t _draw_target = GFX_RAM_BACK_BUFFER;

// plane size in bytes
// VGA-13H: not used (linear mode)
// VGA-X: 19200 bytes (320*240/4)
// VGA-Y: 16000 bytes (320*200/4)
static unsigned long _plane_size = 0;

// video memory pointer
// memory layouts:
//   - VGA-13H: linear, row-major, 64000 bytes
//   - VGA-X: planar, column-major, 19200 bytes per plane
//   - VGA-Y: planar, column-major, 16000 bytes per plane
static unsigned char far *_vram = (unsigned char far *)0xA0000000L;

// VGA-13H back buffer in RAM, matches video memory layout
static unsigned char *_linear_back_buffer = NULL;

// Scroll state tracking
static int _scroll_x = 0;           // current X scroll offset
static int _scroll_y = 0;           // current Y scroll offset

// VGA-X/Y back buffer in RAM - matches video memory layout
static unsigned char *_planar_back_buffer[4] = {NULL, NULL, NULL, NULL};

// VGA-X/Y page management
static int _back_page = 0; // page currently being drawn to
static int _screen_page = 0; // page currently being displayed
static unsigned int _page_offset[VGA_NUM_PAGES]; // video memory offsets for each page
static unsigned int _vfb_width; // virtual framebuffer width in pixels (Mode X/Y)
static unsigned int _vfb_height; // virtual framebuffer height in pixels (Mode X/Y)

// palette tracking buffer (768 bytes = 256 colors x 3 RGB components)
// stores current VGA palette in 8-bit RGB format (0-255 per component)
static unsigned char _palette[768];
static unsigned char _is_custom_palette = 0;

// vsync state for controlling vertical retrace synchronization
static int _vsync_state = 1; // default to ON


// page management (public)
const unsigned long VGA_13H_PAGE_SIZE = (unsigned long)WIDTH * HEIGHT;
const unsigned long VGA_X_PAGE_SIZE = (unsigned long)WIDTH * VGA_X_HEIGHT / 4;
const unsigned long VGA_Y_PAGE_SIZE = (unsigned long)WIDTH * HEIGHT / 4;

const unsigned char VGA_PALETTE_256[768] = {
    // 0-15: default EGA colors
    0,0,0,    0,0,170,   0,170,0,   0,170,170,
    170,0,0,  170,0,170, 170,85,0,  170,170,170,
    85,85,85, 85,85,255, 85,255,85, 85,255,255,
    255,85,85, 255,85,255, 255,255,85, 255,255,255,
    // 16-31: grayscale ramp
    0,0,0,    16,16,16,  32,32,32,  53,53,53,
    69,69,69, 85,85,85, 101,101,101,117,117,117,
    138,138,138,154,154,154,170,170,170,186,186,186,
    202,202,202,223,223,223,239,239,239,255,255,255,
    // 32-255: color cube
    0,4,255,  65,4,255,  130,3,255, 190,2,255, 253,0,255, 254,0,190, 255,0,130, 255,0,65,
    255,0,8,  255,65,5,  255,130,0, 255,190,0, 255,255,0, 190,255,0, 130,255,0, 65,255,1,
    36,255,0, 34,255,66, 29,255,130, 18,255,190, 0,255,255, 0,190,255, 1,130,255, 0,65,255,
    130,130,255, 158,130,255, 190,130,255, 223,130,255, 253,130,255, 254,130,223, 255,130,190, 255,130,158,
    255,130,130, 255,158,130, 255,190,130, 255,223,130, 255,255,130, 223,255,130, 190,255,130, 158,255,130,
    130,255,130, 130,255,158, 130,255,190, 130,255,223, 130,255,255, 130,223,255, 130,190,255, 130,158,255,
    186,186,255, 202,186,255, 223,186,255, 239,186,255, 254,186,255, 254,186,239, 255,186,223, 255,186,202,
    255,186,186, 255,202,186, 255,223,186, 255,239,186, 255,255,186, 239,255,186, 223,255,186, 202,255,187,
    186,255,186, 186,255,202, 186,255,223, 186,255,239, 186,255,255, 186,239,255, 186,223,255, 186,202,255,
    1,1,113,  28,1,113,  57,1,113,  85,0,113,  113,0,113,  113,0,85,  113,0,57,  113,0,28,
    113,0,1,  113,28,1,  113,57,0,  113,85,0,  113,113,0,  85,113,0,  57,113,0,  28,113,0,
    9,113,0,  9,113,28,  6,113,57,  3,113,85,  0,113,113,  0,85,113,  0,57,113,  0,28,113,
    57,57,113, 69,57,113, 85,57,113, 97,57,113, 113,57,113, 113,57,97, 113,57,85, 113,57,69,
    113,57,57, 113,69,57, 113,85,57, 113,97,57, 113,113,57, 97,113,57, 85,113,57, 69,113,58,
    57,113,57, 57,113,69, 57,113,85, 57,113,97, 57,113,113, 57,97,113, 57,85,113, 57,69,114,
    81,81,113, 89,81,113, 97,81,113, 105,81,113, 113,81,113, 113,81,105, 113,81,97, 113,81,89,
    113,81,81, 113,89,81, 113,97,81, 113,105,81, 113,113,81, 105,113,81, 97,113,81, 89,113,81,
    81,113,81, 81,113,90, 81,113,97, 81,113,105, 81,113,113, 81,105,113, 81,97,113, 81,89,113,
    0,0,66,  17,0,65,  32,0,65,  49,0,65,  65,0,65,  65,0,50,  65,0,32,  65,0,16,
    65,0,0,  65,16,0,  65,32,0,  65,49,0,  65,65,0,  49,65,0,  32,65,0,  16,65,0,
    3,65,0,  3,65,16,  2,65,32,  1,65,49,  0,65,65,  0,49,65,  0,32,65,  0,16,65,
    32,32,65, 40,32,65, 49,32,65, 57,32,65, 65,32,65, 65,32,57, 65,32,49, 65,32,40,
    65,32,32, 65,40,32, 65,49,32, 65,57,33, 65,65,32, 57,65,32, 49,65,32, 40,65,32,
    32,65,32, 32,65,40, 32,65,49, 32,65,57, 32,65,65, 32,57,65, 32,49,65, 32,40,65,
    45,45,65, 49,45,65, 53,45,65, 61,45,65, 65,45,65, 65,45,61, 65,45,53, 65,45,49,
    65,45,45, 65,49,45, 65,53,45, 65,61,45, 65,65,45, 61,65,45, 53,65,45, 49,65,45,
    45,65,45, 45,65,49, 45,65,53, 45,65,61, 45,65,65, 45,61,65, 45,53,65, 45,49,65
};

// padding to work around Turbo C data segment issue as the last 24
// bytes of VGA_PALETTE_256 seem to be corrupted by the compiler
static const unsigned char palette_padding[32] = {
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0
};

int vga_initialize(gfx_mode_t mode, gfx_draw_target_t draw_target) {
    union REGS regs;
    int i, j;

    if (_linear_back_buffer) {
        free(_linear_back_buffer);
        _linear_back_buffer = NULL;
    }
    for (i = 0; i < 4; i++) {
        if (_planar_back_buffer[i]) {
            free(_planar_back_buffer[i]);
            _planar_back_buffer[i] = NULL;
        }
    }

    _mode = mode;
    _draw_target = draw_target;

    // set VGA-13H first
    regs.h.ah = 0x00; // BIOS video service function 0 (set video mode)
    regs.h.al = 0x13; // set mode 13h, 320x200x256, linear addressing
    int86(0x10, &regs, &regs); // call BIOS interrupt 10h

    if (_mode == VGA_X) { // establish VGA-X (320x240, 256 colors) with hardware pages
        static unsigned short crt_parms[] = {
            0x0D06,  // vertical total
            0x3E07,  // overflow (bit 8 of vertical counts)
            0x4109,  // cell height (2 to double-scan)
            0xEA10,  // v sync start
            0xAC11,  // v sync end and protect cr0-cr7
            0xDF12,  // vertical displayed
            0x0014,  // turn off dword mode
            0xE715,  // v blank start
            0x0616,  // v blank end
            0xE317   // turn on byte mode
        };
 
        GFX_SCREEN_WIDTH = WIDTH;
        GFX_SCREEN_HEIGHT = VGA_X_HEIGHT;
        _plane_size = VGA_X_PAGE_SIZE;

        // disable chain4 mode to enable planar VGA-X
        outp(SC_INDEX, 0x04);
        outp(SC_DATA, 0x06);

        // synchronous reset while switching clocks
        outp(SC_INDEX, 0x00);
        outp(SC_DATA, 0x01);

        // select 25 MHz dot clock & 60 Hz scanning rate
        outp(0x3C2, 0xE3);

        // undo reset (restart sequencer)
        outp(SC_INDEX, 0x00);
        outp(SC_DATA, 0x03);

        // 256-color mode
        outp(GC_INDEX, 0x05);
        outp(GC_DATA, 0x40);

        // graphics mode, map A000
        outp(GC_INDEX, 0x06);
        outp(GC_DATA, 0x05);

        // reprogram the CRT controller
        // remove write protect on CRTC registers 0-7
        outp(CRTC_INDEX, 0x11);
        outp(CRTC_DATA, inp(CRTC_INDEX + 1) & 0x7F);

        // set CRT parameters for 320x240 VGA-X
        for (i = 0; i < 10; i++) {
            outp(CRTC_INDEX, crt_parms[i] & 0xFF);
            outp(CRTC_DATA, (crt_parms[i] >> 8) & 0xFF);
        }

        // initialize the VFB size to screen size before touching the CRTC's CR13 register
        _vfb_width = GFX_SCREEN_WIDTH;
        _vfb_height = GFX_SCREEN_HEIGHT;

        // ensure correct words-per-scanline for planar addressing (80 bytes => 40 words)
        outp(CRTC_INDEX, 0x13);
        outp(CRTC_DATA, (vga_get_planar_stride_bytes() >> 1)); // words per scanline

        // initialize Preset Row Scan to 0 (no vertical offset)
        outp(CRTC_INDEX, 0x08);
        outp(CRTC_DATA, 0x00);

        // initialize VGA-X page management
        // pages are stored sequentially in video memory
        for (i = 0; i < VGA_NUM_PAGES; i++) {
            _page_offset[i] = i * VGA_X_PAGE_SIZE;
        }

        // set up proper double buffering: draw to page 0, display page 1
        _back_page = 0;   // draw to page 0
        _screen_page = 1; // display page 1

        // set initial display to page 1 by setting CRTC start
        // address registers for hardware page flipping
        outp(CRTC_INDEX, START_ADDR_HIGH);
        outp(CRTC_DATA, (_page_offset[1] >> 8) & 0xFF);
        outp(CRTC_INDEX, START_ADDR_LOW);
        outp(CRTC_DATA, _page_offset[1] & 0xFF);

        // allocate planar RAM back buffers if using RAM target
        if (_draw_target == GFX_RAM_BACK_BUFFER) {
            if (_plane_size > 65535UL) {
                LAST_ERROR = "Planar RAM back buffer size exceeds conventional allocation limit";
                GFX_SCREEN_WIDTH = 0;
                GFX_SCREEN_HEIGHT = 0;
                return 0;
            }
            for (i = 0; i < 4; i++) {
                _planar_back_buffer[i] = malloc((unsigned int)_plane_size);
                if (!_planar_back_buffer[i]) {
                    for (j = 0; j < i; j++) {
                        free(_planar_back_buffer[j]);
                        _planar_back_buffer[j] = NULL;
                    }
                    LAST_ERROR = "Failed to allocate planar RAM back buffer";
                    GFX_SCREEN_WIDTH = 0;
                    GFX_SCREEN_HEIGHT = 0;
                    return 0;
                }
            }
        }
    } else if (_mode == VGA_Y) { // establish VGA-Y (320x200, 256 colors) planar with hardware pages
        GFX_SCREEN_WIDTH = WIDTH;
        GFX_SCREEN_HEIGHT = HEIGHT;
        _plane_size = VGA_Y_PAGE_SIZE;

        // disable chain4 mode to enable planar VGA-Y
        outp(SC_INDEX, 0x04);
        outp(SC_DATA, 0x06);

        // synchronous reset while switching clocks
        outp(SC_INDEX, 0x00);
        outp(SC_DATA, 0x01);

        // select 25 MHz dot clock & 60 Hz scanning rate
        outp(0x3C2, 0xE3);

        // undo reset (restart sequencer)
        outp(SC_INDEX, 0x00);
        outp(SC_DATA, 0x03);

        // 256-color mode
        outp(GC_INDEX, 0x05);
        outp(GC_DATA, 0x40);

        // graphics mode, map A000
        outp(GC_INDEX, 0x06);
        outp(GC_DATA, 0x05);

        // remove write protect on CRTC registers 0-7
        outp(CRTC_INDEX, 0x11);
        outp(CRTC_DATA, inp(CRTC_INDEX + 1) & 0x7F);

        // initialize the VFB size to screen size before touching the CRTC's CR13 register
        _vfb_width = GFX_SCREEN_WIDTH;
        _vfb_height = GFX_SCREEN_HEIGHT;

        // keep 200-line timing from 13h, but ensure planar addressing
        // byte mode on, dword mode off, and proper offset (words per scanline = 40)
        outp(CRTC_INDEX, 0x17);
        outp(CRTC_DATA, 0xE3);
        outp(CRTC_INDEX, 0x14);
        outp(CRTC_DATA, 0x00);
        outp(CRTC_INDEX, 0x13);
        outp(CRTC_DATA, (vga_get_planar_stride_bytes() >> 1));

        // initialize Preset Row Scan to 0 (no vertical offset)
        outp(CRTC_INDEX, 0x08);
        outp(CRTC_DATA, 0x00);

        // initialize VGA-Y page management (4 pages of 16KB)
        for (i = 0; i < VGA_NUM_PAGES; i++) {
            _page_offset[i] = i * VGA_Y_PAGE_SIZE;
        }

        // set up double buffering: draw to page 0, display page 1
        _back_page = 0;
        _screen_page = 1;

        // set display to page 1
        outp(CRTC_INDEX, START_ADDR_HIGH);
        outp(CRTC_DATA, (_page_offset[1] >> 8) & 0xFF);
        outp(CRTC_INDEX, START_ADDR_LOW);
        outp(CRTC_DATA, _page_offset[1] & 0xFF);

        // allocate planar RAM back buffers if using RAM target
        if (_draw_target == GFX_RAM_BACK_BUFFER) {
            if (_plane_size > 65535UL) {
                LAST_ERROR = "Planar RAM back buffer size exceeds conventional allocation limit";
                GFX_SCREEN_WIDTH = 0;
                GFX_SCREEN_HEIGHT = 0;
                return 0;
            }
            for (i = 0; i < 4; i++) {
                _planar_back_buffer[i] = malloc((unsigned int)_plane_size);
                if (!_planar_back_buffer[i]) {
                    for (j = 0; j < i; j++) {
                        free(_planar_back_buffer[j]);
                        _planar_back_buffer[j] = NULL;
                    }
                    LAST_ERROR = "Failed to allocate planar RAM back buffer";
                    GFX_SCREEN_WIDTH = 0;
                    GFX_SCREEN_HEIGHT = 0;
                    return 0;
                }
            }
        }
    } else { // VGA-13H
        GFX_SCREEN_WIDTH = WIDTH;
        GFX_SCREEN_HEIGHT = HEIGHT;
        _plane_size = 0; // not used for linear mode
        _vfb_width = GFX_SCREEN_WIDTH;
        _vfb_height = GFX_SCREEN_HEIGHT;

        // allocate linear back buffer for double buffering
        _linear_back_buffer = (unsigned char *)malloc(VGA_13H_PAGE_SIZE);
        if (!_linear_back_buffer) {
            LAST_ERROR = "Failed to initialize VGA mode - out of memory";
            GFX_SCREEN_WIDTH = 0;
            GFX_SCREEN_HEIGHT = 0;
            return 0;
        }
    }

    vga_reset_palette();
    vga_clear_screen(0);
    vga_clear_back_buffer(0);

    return 1;
}

void vga_deinitialize(void) {
    // return to text mode via BIOS
    union REGS regs;
    regs.h.ah = 0x00; // BIOS video service function 0 (set video mode)
    regs.h.al = 0x03; // video mode 3 (80x25 color text mode)
    int86(0x10, &regs, &regs); // call BIOS interrupt 10h

    // reset global screen dimensions
    GFX_SCREEN_WIDTH = 0;
    GFX_SCREEN_HEIGHT = 0;
    _plane_size = 0;

    // free linear back buffer
    if (_linear_back_buffer) {
        free(_linear_back_buffer);
        _linear_back_buffer = NULL;
    }
    // free planar back buffer
    if (_planar_back_buffer[0]) { free(_planar_back_buffer[0]); _planar_back_buffer[0] = NULL; }
    if (_planar_back_buffer[1]) { free(_planar_back_buffer[1]); _planar_back_buffer[1] = NULL; }
    if (_planar_back_buffer[2]) { free(_planar_back_buffer[2]); _planar_back_buffer[2] = NULL; }
    if (_planar_back_buffer[3]) { free(_planar_back_buffer[3]); _planar_back_buffer[3] = NULL; }
}


void vga_reset_palette(void) {
    vga_set_palette(VGA_PALETTE_256);
    _is_custom_palette = 0;
}

void vga_set_palette(const unsigned char *rgb) {
    unsigned int i;
    unsigned char value;

    // vsync synchronization to prevent palette corruption during display
    // while (inp(STATUS) & 0x08); // wait until not in vertical retrace
    while (!(inp(STATUS) & 0x08)); // wait until vertical retrace starts

    // program all 256 palette entries from rgb triplet array
    // perform 8-bit (0-255) to 6-bit (0-63) VGA color space conversion if requested
    outp(PALETTE_WRITE, 0); // start at palette index 0
    for (i = 0; i < 768; i++) { // 768 = 256 colors x 3 components (rgb)
        // VGA palette programming is infrequent, so accuracy is prioritized over speed.
        // Convert 8-bit RGB values (0-255) to 6-bit VGA hardware format (0-63)
        // using precise rounding rather than simple bit shifting.
        // A fast conversion macro is provided in GFX.H as a reference.
        // If performance is a concern, it can be used instead.
        value = ACCURATE_8TO6BIT(rgb[i]); 
        outp(PALETTE_DATA, value); // write to VGA palette data port
        // update palette tracking buffer
        _palette[i] = rgb[i];
    }

    _is_custom_palette = 1;
} 

const unsigned char *vga_get_palette(void) {
    return !_is_custom_palette ?
            (const unsigned char *)VGA_PALETTE_256 : // default palette
            (const unsigned char *)_palette; // current palette
}


void vga_clear_screen(unsigned char color_index) {
    if (_mode == VGA_X || _mode == VGA_Y) {
        int plane;
        unsigned int page_offset = _page_offset[_screen_page];
        unsigned int clear_size =
            (_vfb_width > GFX_SCREEN_WIDTH || _vfb_height > GFX_SCREEN_HEIGHT)
            ? (unsigned int)((unsigned long)vga_get_planar_stride_bytes() *
                             (unsigned long)_vfb_height)
            : (unsigned int)_plane_size;
        for (plane = 0; plane < 4; plane++) {
            // set write plane
            outp(SC_INDEX, MAP_MASK);
            outp(SC_DATA, 1 << plane);
            _fmemset(_vram + page_offset, color_index, clear_size);
        }
    } else { // VGA-13H
        _fmemset(_vram, color_index, VGA_13H_PAGE_SIZE);
    }
}


unsigned char* vga_get_back_buffer(void) {
    if (_mode == VGA_13H) {
        return _linear_back_buffer;
    }
    return NULL;
}

void vga_set_back_buffer(const unsigned char *pixels) {
    if (_mode == VGA_13H && _linear_back_buffer) {
        memcpy(_linear_back_buffer, pixels, VGA_13H_PAGE_SIZE);
    }
}

unsigned char **vga_get_planar_back_buffer(void) {
    if ((_mode == VGA_X || _mode == VGA_Y) && (_draw_target == GFX_RAM_BACK_BUFFER)) {
        return _planar_back_buffer;
    }
    return NULL;
}

void vga_set_planar_back_buffer(const unsigned char * const pixels[4]) {
    if (_mode == VGA_X || _mode == VGA_Y) {
        int plane;

        if (_draw_target == GFX_RAM_BACK_BUFFER) {
            // write to planar back buffer in RAM
            for (plane = 0; plane < 4; plane++) {
                memcpy(_planar_back_buffer[plane], pixels[plane], _plane_size);
            }
        } else {
            // write to back page in VRAM
            unsigned char far *vram_base = _vram + _page_offset[_back_page];
            for (plane = 0; plane < 4; plane++) {
                // select write plane
                outp(SC_INDEX, MAP_MASK);
                outp(SC_DATA, 1 << plane);
                // copy pixels
                _fmemcpy(vram_base, (const void far *)pixels[plane], _plane_size);
            }
        }
    }
}

unsigned char far* vga_get_planar_back_page(void) {
    if ((_mode == VGA_X || _mode == VGA_Y) && (_draw_target == GFX_VRAM_BACK_PAGE)) {
        return _vram + _page_offset[_back_page];
    }
    return NULL;
}

unsigned char far* vga_get_planar_screen_page(void) {
    if (_mode == VGA_X || _mode == VGA_Y) {
        return _vram + _page_offset[_screen_page];
    }
    return NULL;
}

void vga_flip_buffers(void) {
    if (_mode == VGA_X || _mode == VGA_Y) {
        int vfb_active = (_vfb_width > GFX_SCREEN_WIDTH || _vfb_height > GFX_SCREEN_HEIGHT);

        // page flipping between GFX_VRAM_BACK_PAGE and VFB doesn't make sense
        // as their geometries are different, return without doing page flip
        if (vfb_active && _draw_target == GFX_VRAM_BACK_PAGE) {
            return;
        }

        if (_draw_target == GFX_RAM_BACK_BUFFER) {
            int plane;

            if (vfb_active) {
                // VFB active - copy to the scrolled position in VFB

                unsigned int vfb_stride = vga_get_planar_stride_bytes();
                unsigned char far *vram_base = _vram + _page_offset[_screen_page];
                unsigned int y, bytes_per_row;
                unsigned char far *src;
                unsigned char far *dst;
                int coarse_x = _scroll_x & ~3; // multiple of 4 pixels
                int fine_x = _scroll_x & 3; // AC fine pan (0..3 pixels)
                unsigned int plane_x = coarse_x >> 2;
                unsigned long dst_offset;
                unsigned char last_byte;

                if (_vsync_state) {
                    // sync to the start of the next vertical retrace
                    while (inp(STATUS) & 0x08);
                    while (!(inp(STATUS) & 0x08));
                }

                // copy each plane from RAM buffer to the scrolled position in VFB
                for (plane = 0; plane < 4; plane++) {
                    src = _planar_back_buffer[plane];

                    // set write plane
                    outp(SC_INDEX, MAP_MASK);
                    outp(SC_DATA, 1 << plane);

                    // copy line by line to handle VFB stride properly
                    for (y = 0; y < GFX_SCREEN_HEIGHT; y++) {
                        // destination offset in VFB based on scroll position -
                        // use coarse X scroll (byte-aligned) for memory copy
                        dst_offset = (unsigned long)((_scroll_y + y) * vfb_stride) + 
                                                  (unsigned long)plane_x;
                        dst = vram_base + dst_offset;

                        // copy one scanline worth of data for this plane
                        {
                            bytes_per_row = (GFX_SCREEN_WIDTH >> 2);
                            last_byte = src[bytes_per_row - 1];
                            _fmemcpy(dst, src, bytes_per_row);
                            // populate guard byte to avoid black pixels if fine pan is non-zero
                            if (fine_x && (plane_x + bytes_per_row < vfb_stride)) {
                                dst[bytes_per_row] = last_byte;
                            }
                            src += bytes_per_row;
                        }
                    }
                }
            } else {
                // VFB inactive - copy to back page

                unsigned char far *vram = _vram + _page_offset[_back_page];
                for (plane = 0; plane < 4; plane++) {
                    // set write plane
                    outp(SC_INDEX, MAP_MASK);
                    outp(SC_DATA, 1 << plane);
                    // copy entire plane at once
                    _fmemcpy(vram, _planar_back_buffer[plane], _plane_size);
                }
            }
        }

        // perform page flip when VFB inactive
        if (!vfb_active && _back_page >= 0 && _back_page < VGA_NUM_PAGES) {
            if (_vsync_state) {
                // update start address during retrace to minimize tearing
                while (inp(STATUS) & 0x08);
                while (!(inp(STATUS) & 0x08));
            }

            // update CRTC start address during vertical retrace
            outp(CRTC_INDEX, START_ADDR_HIGH);
            outp(CRTC_DATA, (_page_offset[_back_page] >> 8) & 0xFF);
            outp(CRTC_INDEX, START_ADDR_LOW);
            outp(CRTC_DATA, _page_offset[_back_page] & 0xFF);

            // switch pages
            {
                int old_back = _back_page;
                _back_page = (_back_page == 0) ? 1 : 0;
                _screen_page = old_back;
            }
        }
    } else { // VGA-13H
        // copy linear back buffer in RAM to screen page in VRAM

        if (_vsync_state) {
            // sync to the start of the next vertical retrace
            while (inp(STATUS) & 0x08);
            while (!(inp(STATUS) & 0x08));
        }

        _fmemcpy(_vram, _linear_back_buffer, VGA_13H_PAGE_SIZE);
    }
}

void vga_clear_back_buffer(unsigned char color_index) {
    if (_mode == VGA_X || _mode == VGA_Y) {
        int plane;

        if (_draw_target == GFX_RAM_BACK_BUFFER) {
            // clear planar RAM back buffer
            for (plane = 0; plane < 4; plane++) {
                if (_planar_back_buffer[plane]) {
                    memset(_planar_back_buffer[plane], color_index, _plane_size);
                }
            }
        } else {
            // clear VRAM back page directly
            unsigned int page_offset = _page_offset[_back_page];
            unsigned int clear_size =
                (_vfb_width > GFX_SCREEN_WIDTH || _vfb_height > GFX_SCREEN_HEIGHT)
                ? (unsigned int)((unsigned long)vga_get_planar_stride_bytes() *
                                 (unsigned long)_vfb_height)
                : (unsigned int)_plane_size;
            for (plane = 0; plane < 4; plane++) {
                // set write plane
                outp(SC_INDEX, MAP_MASK);
                outp(SC_DATA, 1 << plane);
                _fmemset(_vram + page_offset, color_index, clear_size);
            }
        }
    } else { // VGA-13H
        // clear linear back buffer
        memset(_linear_back_buffer, color_index, VGA_13H_PAGE_SIZE);
    }
}


unsigned int vga_get_planar_stride_bytes(void) {
    if (_mode == VGA_X || _mode == VGA_Y) {
        return (_vfb_width >> 2);
    }
    return 0;
}


// active virtual framebuffer dimensions (clamped to 256KB VRAM in vga_set_vfb_size)
unsigned int vga_get_vfb_width(void) {
    return (_mode == VGA_X || _mode == VGA_Y) ? _vfb_width : 0;
}
unsigned int vga_get_vfb_height(void) {
    return (_mode == VGA_X || _mode == VGA_Y) ? _vfb_height : 0;
}


void vga_set_vfb_size(unsigned int width, unsigned int height) {
    unsigned long plane_size;
    unsigned int start_address;

    if (_mode != VGA_X && _mode != VGA_Y) return;

    // clamp width to reasonable values
    if (width < GFX_SCREEN_WIDTH) width = GFX_SCREEN_WIDTH;
    if (width > 1024) width = 1024; // max practical width
    width = (width + 3) & ~3; // round up to multiple of 4 (pixels)

    // clamp height to reasonable values  
    if (height < GFX_SCREEN_HEIGHT) height = GFX_SCREEN_HEIGHT;

    // Planar VGA exposes one 64KB byte-offset space shared by four planes.
    // Keep the largest generated offset representable by unsigned int.
    plane_size = (unsigned long)(width >> 2) * (unsigned long)height;
    if (plane_size > 65535UL) {
        height = (unsigned int)(65535UL / (unsigned long)(width >> 2));
    }

    _vfb_width = width;
    _vfb_height = height;
    _scroll_x = 0;
    _scroll_y = 0;

    // VFB mode consumes one planar canvas. Native geometry restores the
    // ordinary front/back page pair and its screen-page start address.
    if (_vfb_width > GFX_SCREEN_WIDTH || _vfb_height > GFX_SCREEN_HEIGHT) {
        _back_page = 0;
        _screen_page = 0;
    } else {
        _back_page = 0;
        _screen_page = 1;
    }

    // CR13 expects words per scanline
    // update CRTC offset (words per scanline) so hardware stride matches VFB
    outp(CRTC_INDEX, 0x13);
    outp(CRTC_DATA, (vga_get_planar_stride_bytes() >> 1));

    start_address = _page_offset[_screen_page];
    outp(CRTC_INDEX, START_ADDR_HIGH);
    outp(CRTC_DATA, (start_address >> 8) & 0xFF);
    outp(CRTC_INDEX, START_ADDR_LOW);
    outp(CRTC_DATA, start_address & 0xFF);
}


unsigned char vga_get_pixel(unsigned int x, unsigned int y) {
    if (_mode == VGA_X || _mode == VGA_Y) {
        if (_vfb_width > GFX_SCREEN_WIDTH || _vfb_height > GFX_SCREEN_HEIGHT) { // VFB active
            unsigned int offset;
            int plane;

            // transform screen coordinates to VFB coordinates
            unsigned int vfb_x = x + _scroll_x;
            unsigned int vfb_y = y + _scroll_y;

            // if outside VFB, return color index 0
            if (vfb_x >= _vfb_width || vfb_y >= _vfb_height) {
                LAST_ERROR = "Pixel coordinates out of bounds";
                return 0;
            }

            // When VFB is active, always read from screen page VRAM
            offset = vfb_y * vga_get_planar_stride_bytes() + (vfb_x >> 2);
            plane = vfb_x & 3;
            offset += _page_offset[_screen_page];

            // set read plane
            outp(GC_INDEX, READ_MAP);
            outp(GC_DATA, plane);
            return _vram[offset];
        } else {
            unsigned int offset = y * (GFX_SCREEN_WIDTH >> 2) + (x >> 2);
            int plane = x & 3;

            if (x >= GFX_SCREEN_WIDTH || y >= GFX_SCREEN_HEIGHT) {
                LAST_ERROR = "Pixel coordinates out of bounds";
                return 0;
            }

            if (_draw_target == GFX_RAM_BACK_BUFFER) {
                // read from planar back buffer in RAM
                return _planar_back_buffer[plane][offset];
            } else {
                // read from back page in VRAM
                offset += _page_offset[_back_page];
                // set read plane
                outp(GC_INDEX, READ_MAP);
                outp(GC_DATA, plane);
                return _vram[offset];
            }
        } 
    } else { // VGA-13H
        // read from linear back buffer
        if (x >= GFX_SCREEN_WIDTH || y >= GFX_SCREEN_HEIGHT) {
            LAST_ERROR = "Pixel coordinates out of bounds";
            return 0;
        }
        return _linear_back_buffer[y * GFX_SCREEN_WIDTH + x];
    }
}

void vga_set_pixel(unsigned int x, unsigned int y, unsigned char color_index) {
    if (_mode == VGA_X || _mode == VGA_Y) {

        if (_vfb_width > GFX_SCREEN_WIDTH || _vfb_height > GFX_SCREEN_HEIGHT) { // VFB active
            unsigned int offset;
            int plane;

            // transform screen coordinates to VFB coordinates
            unsigned int vfb_x = x + _scroll_x;
            unsigned int vfb_y = y + _scroll_y;

            // don't write outside VFB
            if (vfb_x >= _vfb_width || vfb_y >= _vfb_height) {
                return;
            }

            // When VFB is active, always write to screen page VRAM
            offset = vfb_y * vga_get_planar_stride_bytes() + (vfb_x >> 2);
            plane = vfb_x & 3;
            offset += _page_offset[_screen_page];

            // set write plane
            outp(SC_INDEX, MAP_MASK);
            outp(SC_DATA, 1 << plane);
            _vram[offset] = color_index;
        } else {
            unsigned int offset = y * (GFX_SCREEN_WIDTH >> 2) + (x >> 2);
            int plane = x & 3;

            if (_draw_target == GFX_RAM_BACK_BUFFER) {
                // write to planar RAM back buffer
                _planar_back_buffer[plane][offset] = color_index;
            } else {
                // write to VRAM back page
                offset += _page_offset[_back_page];
                // set write plane
                outp(SC_INDEX, MAP_MASK);
                outp(SC_DATA, 1 << plane);
                _vram[offset] = color_index;
            }
        }
    } else { // VGA-13H
        // write to linear back buffer
        _linear_back_buffer[y * GFX_SCREEN_WIDTH + x] = color_index;
    }
}

void vga_set_pixel_by_index(unsigned int pixel_index, unsigned char color_index) {
    if (_mode == VGA_X || _mode == VGA_Y) {
        // convert linear index to x,y coordinates
        unsigned int x = pixel_index % GFX_SCREEN_WIDTH;
        unsigned int y = pixel_index / GFX_SCREEN_WIDTH;
        vga_set_pixel(x, y, color_index);
    } else { // VGA-13H
        // direct indexing
        _linear_back_buffer[pixel_index] = color_index;
    }
}


void vga_get_region(gfx_region_t *region, const gfx_rectangle_t *src_rect, const gfx_rectangle_t *dst_rect) {
    int y, x, src_column, src_row_base;
    int vfb_active = (_vfb_width > GFX_SCREEN_WIDTH || _vfb_height > GFX_SCREEN_HEIGHT);
    unsigned long src_offset, dst_offset, dst_column_base;
    unsigned char far *vram_base;

    // dimensions from input rectangles
    int src_width = src_rect->max_x - src_rect->min_x + 1;
    int src_height = src_rect->max_y - src_rect->min_y + 1;
    int dst_width = dst_rect->max_x - dst_rect->min_x + 1;
    int dst_height = dst_rect->max_y - dst_rect->min_y + 1;

    // use minimum dimensions for actual transfer
    int transfer_width = (src_width < dst_width) ? src_width : dst_width;
    int transfer_height = (src_height < dst_height) ? src_height : dst_height;

    // both VGA-13H layouts are linear, planar modes require explicit screen format storage
    if ((GFX_REGION_IS_SCREEN(region) ||
         (_mode == VGA_13H && region->width == GFX_SCREEN_WIDTH &&
          region->height == GFX_SCREEN_HEIGHT)) &&
        GFX_RECT_SPANS_SCREEN(src_rect) &&
        GFX_RECT_SPANS_SCREEN(dst_rect) &&
        !vfb_active) {
        if (_mode == VGA_13H) {
            // linear mode - direct memcpy
            _fmemcpy(region->pixels, (const void far *)_linear_back_buffer, VGA_13H_PAGE_SIZE);
            return;
        } else if (_mode == VGA_X || _mode == VGA_Y) {
            // copy 4 planes directly - screen planar format (4 x _plane_size bytes)
            int plane;
            if (_draw_target == GFX_RAM_BACK_BUFFER) {
                _fmemcpy(region->pixels, (const void far *)_planar_back_buffer[0],
                         (unsigned int)_plane_size);
                _fmemcpy(region->pixels + _plane_size,
                         (const void far *)_planar_back_buffer[1],
                         (unsigned int)_plane_size);
                _fmemcpy(region->pixels + 2 * _plane_size,
                         (const void far *)_planar_back_buffer[2],
                         (unsigned int)_plane_size);
                _fmemcpy(region->pixels + 3 * _plane_size,
                         (const void far *)_planar_back_buffer[3],
                         (unsigned int)_plane_size);
            } else {
                // VRAM back page - read each plane
                vram_base = _vram + _page_offset[_back_page];
                for (plane = 0; plane < 4; plane++) {
                    outp(GC_INDEX, READ_MAP);
                    outp(GC_DATA, plane);
                    _fmemcpy(region->pixels + plane * _plane_size, vram_base, _plane_size);
                }
            }
            return;
        }
    }

    if (_mode == VGA_X || _mode == VGA_Y) {
        // planar back buffer -> RAM buffer (column-major)

        int plane, src_x, src_y;

        if (vfb_active) {
            // VFB active - read from screen page VRAM

            const int src_stride = vga_get_planar_stride_bytes(); // use VFB stride

            // transform rectangle from screen space to VFB space
            int vfb_left = src_rect->min_x + _scroll_x;
            int vfb_top = src_rect->min_y + _scroll_y;

            // maximum rows to prevent reading beyond VFB boundaries
            int max_rows = transfer_height;
            if (vfb_top + max_rows > (int)_vfb_height) {
                max_rows = _vfb_height - vfb_top;
            }
            if (max_rows <= 0) return; // nothing to read

            vram_base = _vram + _page_offset[_screen_page];

            // process by columns for optimal output layout
            for (x = 0; x < transfer_width; x++) {
                src_x = vfb_left + x;

                // skip columns outside VFB width
                if (src_x >= (int)_vfb_width) continue;

                plane = src_x & 3;
                src_column = src_x >> 2;

                // When VFB is active, always read from VRAM
                outp(GC_INDEX, READ_MAP);
                outp(GC_DATA, plane);

                src_row_base = vfb_top * src_stride; // top row contribution in VFB
                dst_column_base = (unsigned long)(dst_rect->min_x + x) *
                                    (unsigned long)dst_height +
                                    (unsigned long)dst_rect->min_y;

                // process column with 4-pixel unrolling for better performance
                for (y = 0; y < (max_rows & ~3); y += 4) {
                    // base offsets for this 4-pixel block (using VFB coordinates)
                    src_offset = (unsigned long)(src_row_base + y * src_stride) +
                                    (unsigned long)src_column;
                    dst_offset = dst_column_base + (unsigned long)y;

                    // if VFB is active - always read from VRAM
                    region->pixels[dst_offset] = vram_base[src_offset];

                    src_offset += src_stride; dst_offset++;
                    region->pixels[dst_offset] = vram_base[src_offset];

                    src_offset += src_stride; dst_offset++;
                    region->pixels[dst_offset] = vram_base[src_offset];

                    src_offset += src_stride; dst_offset++;
                    region->pixels[dst_offset] = vram_base[src_offset];
                }

                // handle remaining pixels
                for (; y < max_rows; y++) {
                    src_y = vfb_top + y;  // Use VFB coordinates
                    src_offset = (unsigned long)(src_y * src_stride) +
                                    (unsigned long)src_column;
                    dst_offset = dst_column_base + (unsigned long)y;
                    // VFB active - always read from VRAM
                    region->pixels[dst_offset] = vram_base[src_offset];
                }
            }
        } else {
            // VFB inactive - read from back page in VRAM

            const int src_stride = GFX_SCREEN_WIDTH >> 2; // screen-sized stride
            vram_base = _vram + _page_offset[_back_page];

            // process by columns for optimal output layout
            for (x = 0; x < transfer_width; x++) {
                src_x = src_rect->min_x + x;
                plane = src_x & 3;
                src_column = src_x >> 2;

                dst_column_base = (unsigned long)(dst_rect->min_x + x) *
                                    (unsigned long)dst_height +
                                    (unsigned long)dst_rect->min_y;

                if (_draw_target == GFX_RAM_BACK_BUFFER) {
                    // read from RAM back buffer
                    for (y = 0; y < transfer_height; y++) {
                        src_y = src_rect->min_y + y;
                        src_offset = (unsigned long)(src_y * src_stride) +
                                        (unsigned long)src_column;
                        dst_offset = dst_column_base + (unsigned long)y;
                        region->pixels[dst_offset] = _planar_back_buffer[plane][src_offset];
                    }
                } else {
                    // read from VRAM back page
                    outp(GC_INDEX, READ_MAP);
                    outp(GC_DATA, plane);

                    for (y = 0; y < transfer_height; y++) {
                        src_y = src_rect->min_y + y;
                        src_offset = (unsigned long)(src_y * src_stride) +
                                        (unsigned long)src_column;
                        dst_offset = dst_column_base + (unsigned long)y;
                        region->pixels[dst_offset] = vram_base[src_offset];
                    }
                }
            }
        }
    } else {
        // VGA-13H - linear back buffer -> RAM buffer

        for (y = 0; y < transfer_height; y++) {
            src_offset = (unsigned long)(src_rect->min_y + y) *
                            (unsigned long)GFX_SCREEN_WIDTH +
                            (unsigned long)src_rect->min_x;
            dst_offset = (unsigned long)(dst_rect->min_y + y) *
                            (unsigned long)region->width +
                            (unsigned long)dst_rect->min_x;
            _fmemcpy(region->pixels + dst_offset,
                     (const void far *)(_linear_back_buffer + src_offset),
                     transfer_width);
        }
    }
}

void vga_set_region(const gfx_region_t *region, const gfx_rectangle_t *src_rect, const gfx_rectangle_t *dst_rect) {
    int y, x, plane, plane_x, dst_x, span_y, span_start, base_plane_offset, pixels_to_copy, pixels_copied;
    int vfb_active = (_vfb_width > GFX_SCREEN_WIDTH || _vfb_height > GFX_SCREEN_HEIGHT);
    unsigned long src_offset, dst_offset, src_column_offset;
    unsigned char far *vram_base;

    // dimensions from input rectangles
    int src_width = src_rect->max_x - src_rect->min_x + 1;
    int src_height = src_rect->max_y - src_rect->min_y + 1;
    int dst_width = dst_rect->max_x - dst_rect->min_x + 1;
    int dst_height = dst_rect->max_y - dst_rect->min_y + 1;

    // use minimum dimensions for actual transfer
    int transfer_width = (src_width < dst_width) ? src_width : dst_width;
    int transfer_height = (src_height < dst_height) ? src_height : dst_height;

    // both VGA-13H layouts are linear, planar modes require explicit screen format storage
    if ((GFX_REGION_IS_SCREEN(region) ||
         (_mode == VGA_13H && region->width == GFX_SCREEN_WIDTH &&
          region->height == GFX_SCREEN_HEIGHT)) &&
        GFX_RECT_SPANS_SCREEN(src_rect) &&
        GFX_RECT_SPANS_SCREEN(dst_rect) &&
        !region->spans && !vfb_active) {
        if (_mode == VGA_13H) {
            _fmemcpy((void far *)_linear_back_buffer, region->pixels,
                     (unsigned int)((unsigned long)GFX_SCREEN_WIDTH *
                                    (unsigned long)GFX_SCREEN_HEIGHT));
            return;
        } else if ((_mode == VGA_X || _mode == VGA_Y)) {
            unsigned long plane_size = ((unsigned long)GFX_SCREEN_WIDTH >> 2) * (unsigned long)GFX_SCREEN_HEIGHT;   
            if (_draw_target == GFX_RAM_BACK_BUFFER) {
                _fmemcpy((void far *)_planar_back_buffer[0], region->pixels,
                         (unsigned int)plane_size);
                _fmemcpy((void far *)_planar_back_buffer[1],
                         region->pixels + plane_size, (unsigned int)plane_size);
                _fmemcpy((void far *)_planar_back_buffer[2],
                         region->pixels + 2 * plane_size, (unsigned int)plane_size);
                _fmemcpy((void far *)_planar_back_buffer[3],
                         region->pixels + 3 * plane_size, (unsigned int)plane_size);
            } else { // VRAM back page
                vram_base = _vram + _page_offset[_back_page];
                for (plane = 0; plane < 4; plane++) {
                    outp(SC_INDEX, MAP_MASK);
                    outp(SC_DATA, 1 << plane);
                    _fmemcpy(vram_base, region->pixels + plane * plane_size, (unsigned int)plane_size);
                }
            }
            return;
        }
    }

    if (_mode == VGA_X || _mode == VGA_Y) {
        // RAM buffer -> planar back buffer (column-oriented rendering)

        if (vfb_active) {
            // VFB active - write to screen page VRAM

            const int dst_stride = vga_get_planar_stride_bytes(); // Use VFB stride

            // transform destination from screen space to VFB space
            int vfb_left = dst_rect->min_x + _scroll_x;
            int vfb_top = dst_rect->min_y + _scroll_y;

            // maximum rows to prevent writing beyond VFB boundaries
            int max_rows = transfer_height;
            if (vfb_top + max_rows > (int)_vfb_height) {
                max_rows = _vfb_height - vfb_top;
            }
            if (max_rows <= 0) return; // nothing to write

            vram_base = _vram + _page_offset[_screen_page];

            if (region->spans) {
                // compressed transparent data

                unsigned int line_idx, span_idx, pixel_idx;
                gfx_span_line_t *line;
                gfx_span_header_t *header;
                unsigned char *pixels;
                gfx_span_collection_t *spans = (gfx_span_collection_t *)region->spans;
                int first_x;

                // process by planes for better performance
                for (plane = 0; plane < 4; plane++) {
                    // VFB active - always write to VRAM

                    outp(SC_INDEX, MAP_MASK);
                    outp(SC_DATA, 1 << plane);

                    // find first column in clipped rectangle that belongs to this plane (in VFB space)
                    first_x = 0;
                    while (((vfb_left + first_x) & 3) != plane && first_x < transfer_width) first_x++;

                    // process all columns for this plane
                    for (x = first_x; x < transfer_width; x += 4) {
                        // determine which source column to use
                        line_idx = src_rect->min_x + x;
                        if (line_idx >= spans->line_count) continue;

                        line = &spans->lines[line_idx];
                        if (line->num_spans == 0) continue;

                        // destination VFB X coordinate
                        dst_x = vfb_left + x;

                        // skip columns outside VFB width
                        if (dst_x >= (int)_vfb_width) continue;

                        plane_x = dst_x >> 2;
                        base_plane_offset = vfb_top * dst_stride + plane_x;

                        // draw all spans in this column
                        pixel_idx = 0;
                        for (span_idx = 0; span_idx < line->num_spans; span_idx++) {
                            header = &line->headers[span_idx];

                            // check if span intersects visible area
                            y = header->start_offset - src_rect->min_y;
                            if (y >= transfer_height) break;
                            if (y + header->pixel_count <= 0) {
                                pixel_idx += header->pixel_count;
                                continue;
                            }

                            // clip span to visible area, tracking how many source pixels the top clip consumed
                            pixels_to_copy = header->pixel_count;
                            span_start = 0;
                            if (y < 0) {
                                span_start = -y;
                                pixels_to_copy -= span_start;
                                y = 0;
                            }

                            // copy span pixels with 4-pixel unrolling
                            pixels = line->pixel_data + pixel_idx + span_start;
                            pixels_copied = 0;

                            // unrolled loop for 4 pixels at a time
                            while (y < max_rows - 3 && pixels_copied < pixels_to_copy - 3) {
                                dst_offset = (unsigned long)(base_plane_offset + y * dst_stride);
                                // if VFB is active - always write to VRAM
                                vram_base[dst_offset] = *pixels++;
                                vram_base[dst_offset + dst_stride] = *pixels++;
                                vram_base[dst_offset + 2 * dst_stride] = *pixels++;
                                vram_base[dst_offset + 3 * dst_stride] = *pixels++;
                                y += 4;
                                pixels_copied += 4;
                            }

                            // handle remaining pixels
                            while (y < max_rows && pixels_copied < pixels_to_copy) {
                                dst_offset = (unsigned long)(base_plane_offset + y * dst_stride);
                                // if VFB is active - always write to VRAM
                                vram_base[dst_offset] = *pixels++;
                                y++;
                                pixels_copied++;
                            }

                            // advance past the whole span exactly once
                            pixel_idx += header->pixel_count;
                        }
                    }
                }
            } else if (region->pixels) {
                // opaque copy - rectangle's width is expected to be multiple of 8

                unsigned long base_src, base_dst;

                if ((vfb_left & 3) == 0 && (transfer_width & 3) == 0) {
                    // aligned start and width, process by planes
                    for (plane = 0; plane < 4; plane++) {
                        // if VFB is active - always write to VRAM
                        outp(SC_INDEX, MAP_MASK);
                        outp(SC_DATA, 1 << plane);

                        // process all columns for this plane
                        for (x = plane; x < transfer_width; x += 4) {
                            dst_x = vfb_left + x;

                            // skip columns outside VFB width
                            if (dst_x >= (int)_vfb_width) continue;

                            plane_x = dst_x >> 2;

                            // source column offset
                            src_column_offset = (unsigned long)(src_rect->min_x + x) * 
                                                            (unsigned long)src_height;

                            // copy column with 8-pixel unrolling when possible
                            for (y = 0; y < (max_rows & ~7); y += 8) {
                                base_src = src_column_offset + src_rect->min_y + y;
                                base_dst = (vfb_top + y) * dst_stride + plane_x;

                                // if VFB is active - always write to VRAM
                                vram_base[base_dst] = region->pixels[base_src];
                                vram_base[base_dst + dst_stride] = region->pixels[base_src + 1];
                                vram_base[base_dst + 2 * dst_stride] = region->pixels[base_src + 2];
                                vram_base[base_dst + 3 * dst_stride] = region->pixels[base_src + 3];
                                vram_base[base_dst + 4 * dst_stride] = region->pixels[base_src + 4];
                                vram_base[base_dst + 5 * dst_stride] = region->pixels[base_src + 5];
                                vram_base[base_dst + 6 * dst_stride] = region->pixels[base_src + 6];
                                vram_base[base_dst + 7 * dst_stride] = region->pixels[base_src + 7];
                            }

                            // handle remaining pixels
                            for (; y < max_rows; y++) {
                                src_offset = src_column_offset + (unsigned long)(src_rect->min_y + y);
                                dst_offset = (unsigned long)(vfb_top + y) * (unsigned long)dst_stride + 
                                            (unsigned long)plane_x;
                                // if VFB is active - always write to VRAM
                                vram_base[dst_offset] = region->pixels[src_offset];
                            }
                        }
                    }
                } else {
                    // slow path: unaligned, process columns in order

                    for (x = 0; x < transfer_width; x++) {
                        dst_x = vfb_left + x;

                        // skip columns outside VFB width
                        if (dst_x >= (int)_vfb_width) continue;

                        plane = dst_x & 3;
                        plane_x = dst_x >> 2;

                        // if VFB is active - always write to VRAM
                        outp(SC_INDEX, MAP_MASK);
                        outp(SC_DATA, 1 << plane);

                        src_column_offset = (unsigned long)(src_rect->min_x + x) * (unsigned long)src_height;

                        for (y = 0; y < max_rows; y++) {
                            src_offset = src_column_offset + (unsigned long)(src_rect->min_y + y);
                            dst_offset = (unsigned long)(vfb_top + y) * (unsigned long)dst_stride + (unsigned long)plane_x;
                            // if VFB is active - always write to VRAM
                            vram_base[dst_offset] = region->pixels[src_offset];
                        }
                    }
                }
            }
        } else {
            // VFB inactive - write to back page in VRAM

            const int dst_stride = GFX_SCREEN_WIDTH >> 2; // screen-sized stride

            if (_draw_target == GFX_VRAM_BACK_PAGE) {
                vram_base = _vram + _page_offset[_back_page];
            }

            if (region->spans) {
                // handle transparency - only write non-transparent pixels

                unsigned int line_idx, span_idx, pixel_idx;
                gfx_span_line_t *line;
                gfx_span_header_t *header;
                unsigned char *pixels;
                gfx_span_collection_t *spans = (gfx_span_collection_t *)region->spans;
                int first_x;

                // process by planes for better performance
                for (plane = 0; plane < 4; plane++) {
                    if (_draw_target == GFX_VRAM_BACK_PAGE) {
                        outp(SC_INDEX, MAP_MASK);
                        outp(SC_DATA, 1 << plane);
                    }

                    // find first column that belongs to this plane
                    first_x = 0;
                    while (((dst_rect->min_x + first_x) & 3) != plane && first_x < transfer_width) first_x++;

                    // process all columns for this plane
                    for (x = first_x; x < transfer_width; x += 4) {
                        // determine which source column to use
                        line_idx = src_rect->min_x + x;
                        if (line_idx >= spans->line_count) continue;

                        line = &spans->lines[line_idx];
                        if (line->num_spans == 0) continue;

                        dst_x = dst_rect->min_x + x;
                        plane_x = dst_x >> 2;
                        base_plane_offset = dst_rect->min_y * dst_stride + plane_x;

                        // draw all spans in this column
                        pixel_idx = 0;
                        for (span_idx = 0; span_idx < line->num_spans; span_idx++) {
                            header = &line->headers[span_idx];

                            // check if span intersects visible area
                            y = header->start_offset - src_rect->min_y;
                            if (y >= transfer_height) break;
                            if (y + header->pixel_count <= 0) {
                                pixel_idx += header->pixel_count;
                                continue;
                            }

                            // clip span to visible area, tracking how many source pixels the top clip consumed
                            pixels_to_copy = header->pixel_count;
                            pixels_copied = 0;
                            if (y < 0) {
                                pixels_copied = -y;
                                pixels_to_copy -= (-y);
                                y = 0;
                            }
                            if (y + pixels_to_copy > transfer_height) {
                                pixels_to_copy = transfer_height - y;
                            }

                            // copy span pixels, starting after the clipped ones
                            pixels = line->pixel_data + pixel_idx + pixels_copied;
                            while (pixels_to_copy > 0) {
                                dst_offset = (unsigned long)(base_plane_offset + y * dst_stride);
                                if (_draw_target == GFX_RAM_BACK_BUFFER) {
                                    _planar_back_buffer[plane][dst_offset] = *pixels++;
                                } else {
                                    vram_base[dst_offset] = *pixels++;
                                }
                                y++;
                                pixels_to_copy--;
                            }

                            // advance past the whole span exactly once
                            pixel_idx += header->pixel_count;
                        }
                    }
                }
            } else if (region->pixels) {
                // handle opacity - write all pixels

                for (x = 0; x < transfer_width; x++) {
                    dst_x = dst_rect->min_x + x;
                    plane = dst_x & 3;
                    plane_x = dst_x >> 2;

                    if (_draw_target == GFX_VRAM_BACK_PAGE) {
                        outp(SC_INDEX, MAP_MASK);
                        outp(SC_DATA, 1 << plane);
                    }

                    src_column_offset = (unsigned long)(src_rect->min_x + x) * (unsigned long)src_height;

                    for (y = 0; y < transfer_height; y++) {
                        src_offset = src_column_offset + (unsigned long)(src_rect->min_y + y);
                        dst_offset = (unsigned long)(dst_rect->min_y + y) * (unsigned long)dst_stride + (unsigned long)plane_x;

                        if (_draw_target == GFX_RAM_BACK_BUFFER) {
                            _planar_back_buffer[plane][dst_offset] = region->pixels[src_offset];
                        } else {
                            vram_base[dst_offset] = region->pixels[src_offset];
                        }
                    }
                }
            }
        }
    } else {
        // VGA-13H (RAM buffer -> RAM linear back buffer)

        if (region->spans) {
            // compressed transparent data

            unsigned int line_idx, span_idx, pixel_idx;
            unsigned char *dst_row;
            gfx_span_line_t *line;
            gfx_span_header_t *header;
            int copy_start, copy_count;
            gfx_span_collection_t *spans = (gfx_span_collection_t *)region->spans;

            // process each visible row
            for (y = 0; y < transfer_height; y++) {
                // determine which source row to use
                line_idx = src_rect->min_y + y;
                if (line_idx >= spans->line_count) continue;

                line = &spans->lines[line_idx];
                if (line->num_spans == 0) continue;

                // destination row pointer
                dst_row = _linear_back_buffer + 
                          (dst_rect->min_y + y) * GFX_SCREEN_WIDTH + 
                          dst_rect->min_x;

                // draw all spans in this row
                pixel_idx = 0;
                for (span_idx = 0; span_idx < line->num_spans; span_idx++) {
                    header = &line->headers[span_idx];

                    // check if span intersects visible area
                    x = header->start_offset - src_rect->min_x;
                    if (x >= transfer_width) break;
                    if (x + header->pixel_count <= 0) {
                        pixel_idx += header->pixel_count;
                        continue;
                    }

                    // clip span to visible area
                    copy_start = 0;
                    copy_count = header->pixel_count;
                    if (x < 0) {
                        copy_start = -x;
                        copy_count -= copy_start;
                        x = 0;
                    }
                    if (x + copy_count > transfer_width) {
                        copy_count = transfer_width - x;
                    }

                    // copy span pixels using memcpy
                    if (copy_count > 0) {
                        memcpy(dst_row + x, 
                               line->pixel_data + pixel_idx + copy_start, 
                               copy_count);
                    }

                    pixel_idx += header->pixel_count;
                }
            }
        } else if (region->pixels) {
            // opaque data - use memcpy

            for (y = 0; y < transfer_height; y++) {
                // the source is the region, so its rows are region->width apart;
                // the destination is the screen, whose rows are GFX_SCREEN_WIDTH
                src_offset = (unsigned long)(src_rect->min_y + y) *
                                (unsigned long)region->width +
                             (unsigned long)src_rect->min_x;
                dst_offset = (unsigned long)(dst_rect->min_y + y) *
                                (unsigned long)GFX_SCREEN_WIDTH +
                                (unsigned long)dst_rect->min_x;
                _fmemcpy((void far *)(_linear_back_buffer + dst_offset),
                        region->pixels + src_offset,
                        transfer_width);
            }
        }
    }
}


void vga_set_vsync_state(int state) {
    _vsync_state = state;
}


void vga_set_write_plane(unsigned int plane) {
    // VGA-X/Y modes only
    if (_mode != VGA_X && _mode != VGA_Y) {
        return;
    }

    // validate plane index (0-3)
    if (plane > 3) {
        return;
    }

    // set the sequencer map mask register to
    // enable writing to the specified plane
    outp(SC_INDEX, MAP_MASK);
    outp(SC_DATA, 1 << plane);
}

void vga_set_read_plane(unsigned int plane) {
    // VGA-X/Y modes only
    if (_mode != VGA_X && _mode != VGA_Y) {
        return;
    }

    // validate plane index (0-3)
    if (plane > 3) {
        return;
    }

    // set the graphics controller read map select
    // register to select the plane to read from
    outp(GC_INDEX, READ_MAP);
    outp(GC_DATA, plane);
}


int vga_set_screen_coordinates(int x, int y) {
    int max_x, max_y;

    if (_mode != VGA_X && _mode != VGA_Y) {
        LAST_ERROR = "Screen coordinates supported only in VGA-X and VGA-Y modes";
        return 0;
    }

    // maximum screen positions
    max_x = (_vfb_width > WIDTH) ? _vfb_width - WIDTH : 0;
    max_y = (_vfb_height > ((_mode == VGA_X) ? VGA_X_HEIGHT : HEIGHT)) ? 
            _vfb_height - ((_mode == VGA_X) ? VGA_X_HEIGHT : HEIGHT) : 0;

    // check if coordinates would place screen outside VFB boundaries
    if (x < 0 || y < 0 || x > max_x || y > max_y) {
        LAST_ERROR = "Screen coordinates out of VFB bounds";
        return 0;
    }

    // accept and store new screen position
    _scroll_x = x;
    _scroll_y = y;

    return 1;
}

void vga_shift_screen() {
    unsigned int new_start_address, bytes_per_line;
    int coarse_x, fine_x;
    unsigned long byte_addr;
    static unsigned char panning_values[4] = {0, 2, 4, 6};

    if (_mode != VGA_X && _mode != VGA_Y) {
        return;
    }

    // get bytes per line based on virtual framebuffer pitch
    bytes_per_line = vga_get_planar_stride_bytes();

    // separate coarse and fine horizontal scrolling
    coarse_x = _scroll_x & ~3; // multiple of 4 pixels (byte boundary)
    fine_x = _scroll_x & 3;    // 0-3 pixel remainder

    // new start address in bytes, include current screen page base
    byte_addr = (unsigned long)_page_offset[_screen_page];
    byte_addr += (unsigned long)(_scroll_y * bytes_per_line);
    byte_addr += (unsigned long)(coarse_x >> 2); // convert to words
    if (byte_addr >= 65536UL) return;
    new_start_address = (unsigned int)byte_addr;

    // CRTC address (coarse scrolling)
    outp(CRTC_INDEX, START_ADDR_LOW);
    outp(CRTC_DATA, new_start_address & 0xFF);
    outp(CRTC_INDEX, START_ADDR_HIGH);
    outp(CRTC_DATA, (new_start_address >> 8) & 0xFF);

    // wait for the vertical retrace to begin
    if (_vsync_state) {
        while (!(inp(STATUS) & 0x08));
    }

    // AC panning (fine)
    inp(STATUS);                            // reset AC flip-flop
    outp(AC_INDEX, AC_HPP | 0x20);          // select register 0x13 and keep video enabled
    outp(AC_INDEX, panning_values[fine_x]); // write panning value to same port
}
