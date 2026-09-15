#include <dos.h>    // int86, inp, outp - BIOS interrupts and port I/O
#include <alloc.h>  // farmalloc, farfree
#include <string.h>
#include <mem.h>    // memset, _fmemset, _fmemcpy

#include "cmn.h"
#include "ega.h"

#define WIDTH 320
#define HEIGHT 200

// hardware ports
#define STATUS 0x3DA 	  	 // input status register - vsync status
#define ATTR_CTRL 0x3C0		 // attribute controller address/data
#define ATTR_DATA 0x3C1		 // attribute controller data read
#define SC_INDEX 0x3C4 	     // sequencer addr register (for bitplane selection)
#define SC_DATA 0x3C5        // sequencer data register
#define GC_INDEX 0x3CE       // graphics controller index
#define GC_DATA 0x3CF        // graphics controller data
#define READ_MAP 0x04        // read map Select register
#define MAP_MASK 0x02        // map mask register (sequencer)

// CRTC registers for hardware scrolling
#define CRTC_INDEX 0x3D4     // CRTC index register
#define CRTC_DATA 0x3D5      // CRTC data register
#define START_ADDR_HIGH 0x0C // start address high register
#define START_ADDR_LOW 0x0D  // start address low register

// Attribute Controller registers
#define AC_INDEX 0x3C0       // attribute controller index/data
#define AC_PEL_PANNING 0x13  // pel panning register (horizontal fine scroll)

// EGA video memory
// all 4 planes mapped to same address space at A000:0000
// each plane stores 1 bit per pixel for 64,000 pixels (320×200)
// plane 0: blue bits    (8000 bytes: 320×200÷8 bits per byte)
// plane 1: green bits   (8000 bytes)
// plane 2: red bits     (8000 bytes)  
// plane 3: intensity bits (8000 bytes)
// total: 32,000 bytes for complete frame buffer
// hardware selects which plane is accessible via sequencer map mask
static unsigned char far *_vram = (unsigned char far *)0xA0000000L;

// back buffer in RAM - matches video memory layout
static unsigned char *_back_buffer[4] = {NULL, NULL, NULL, NULL};

// EGA page management for double buffering. A 64KB adapter provides 16KB
// per plane, each 320x200 page consumes 8000 bytes in every plane.
#define EGA_NUM_PAGES 2
#define EGA_PAGE_STRIDE 8192U
#define EGA_PLANE_ADDRESS_SPACE 16384UL
static int _back_page = 0;       // page currently being drawn to
static int _screen_page = 0;     // page currently being displayed
static unsigned int _page_offset[EGA_NUM_PAGES] = {0, EGA_PAGE_STRIDE};
static gfx_draw_target_t _draw_target = GFX_RAM_BACK_BUFFER; // default to RAM

// hardware scrolling state
static int _scroll_x = 0;        // current horizontal scroll position
static int _scroll_y = 0;        // current vertical scroll position

// virtual framebuffer dimensions
static unsigned int _vfb_width;  // virtual framebuffer width in pixels
static unsigned int _vfb_height; // virtual framebuffer height in pixels

// EGA palette tracking buffer
// stores current VGA palette in 8-bit RGB format (0-255 per component)
static unsigned char _current_palette_indices[16];
static unsigned char _current_palette_colors[48];
static unsigned char _is_palette_initialized = 0;

// vsync state for controlling vertical retrace synchronization
static int _vsync_state = 1; // default to ON

const unsigned char EGA_DEFAULT_PALETTE_INDICES[16] = {
    0,   // 000000: black
    1,   // 0000aa: blue  
    2,   // 00aa00: green
    3,   // 00aaaa: cyan
    4,   // aa0000: red
    5,   // aa00aa: magenta
    20,  // aa5500: brown (special EGA value, not 6)
    7,   // aaaaaa: light gray
    56,  // 555555: dark gray (high intensity black)
    57,  // 5555ff: light blue
    58,  // 55ff55: light green  
    59,  // 55ffff: light cyan
    60,  // ff5555: light red
    61,  // ff55ff: light magenta
    62,  // ffff55: yellow
    63   // ffffff: white
};

const unsigned char EGA_PALETTE_16[EGA_PALETTE_16_BYTES] = {
    0, 0, 0,        // 0: 000000
    0, 0, 170,      // 1: 0000aa
    0, 170, 0,      // 2: 00aa00
    0, 170, 170,    // 3: 00aaaa
    170, 0, 0,      // 4: aa0000
    170, 0, 170,    // 5: aa00aa
    170, 85, 0,     // 20: aa5500
    170, 170, 170,  // 7: aaaaaa
    85, 85, 85,     // 56: 555555
    85, 85, 255,    // 57: 5555ff
    85, 255, 85,    // 58: 55ff55
    85, 255, 255,   // 59: 55ffff
    255, 85, 85,    // 60: ff5555
    255, 85, 255,   // 61: ff55ff
    255, 255, 85,   // 62: ffff55
    255, 255, 255   // 63: ffffff
};

const unsigned char EGA_PALETTE_64[EGA_PALETTE_64_BYTES] = {
    0, 0, 0,        // 0: 000000
    0, 0, 170,      // 1: 0000aa
    0, 170, 0,      // 2: 00aa00
    0, 170, 170,    // 3: 00aaaa
    170, 0, 0,      // 4: aa0000
    170, 0, 170,    // 5: aa00aa
    170, 170, 0,    // 6: aaaa00
    170, 170, 170,  // 7: aaaaaa
    0, 0, 85,       // 8: 000055
    0, 0, 255,      // 9: 0000ff
    0, 170, 85,     // 10: 00aa55
    0, 170, 255,    // 11: 00aaff
    170, 0, 85,     // 12: aa0055
    170, 0, 255,    // 13: aa00ff
    170, 170, 85,   // 14: aaaa55
    170, 170, 255,  // 15: aaaaff
    0, 85, 0,       // 16: 005500
    0, 85, 170,     // 17: 0055aa
    0, 255, 0,      // 18: 00ff00
    0, 255, 170,    // 19: 00ffaa
    170, 85, 0,     // 20: aa5500
    170, 85, 170,   // 21: aa55aa
    170, 255, 0,    // 22: aaff00
    170, 255, 170,  // 23: aaffaa
    0, 85, 85,      // 24: 005555
    0, 85, 255,     // 25: 0055ff
    0, 255, 85,     // 26: 00ff55
    0, 255, 255,    // 27: 00ffff
    170, 85, 85,    // 28: aa5555
    170, 85, 255,   // 29: aa55ff
    170, 255, 85,   // 30: aaff55
    170, 255, 255,  // 31: aaffff
    85, 0, 0,       // 32: 550000
    85, 0, 170,     // 33: 5500aa
    85, 170, 0,     // 34: 55aa00
    85, 170, 170,   // 35: 55aaaa
    255, 0, 0,      // 36: ff0000
    255, 0, 170,    // 37: ff00aa
    255, 170, 0,    // 38: ffaa00
    255, 170, 170,  // 39: ffaaaa
    85, 0, 85,      // 40: 550055
    85, 0, 255,     // 41: 5500ff
    85, 170, 85,    // 42: 55aa55
    85, 170, 255,   // 43: 55aaff
    255, 0, 85,     // 44: ff0055
    255, 0, 255,    // 45: ff00ff
    255, 170, 85,   // 46: ffaa55
    255, 170, 255,  // 47: ffaaff
    85, 85, 0,      // 48: 555500
    85, 85, 170,    // 49: 5555aa
    85, 255, 0,     // 50: 55ff00
    85, 255, 170,   // 51: 55ffaa
    255, 85, 0,     // 52: ff5500
    255, 85, 170,   // 53: ff55aa
    255, 255, 0,    // 54: ffff00
    255, 255, 170,  // 55: ffffaa
    85, 85, 85,     // 56: 555555
    85, 85, 255,    // 57: 5555ff
    85, 255, 85,    // 58: 55ff55
    85, 255, 255,   // 59: 55ffff
    255, 85, 85,    // 60: ff5555
    255, 85, 255,   // 61: ff55ff
    255, 255, 85,   // 62: ffff55
    255, 255, 255   // 63: ffffff
};


int ega_initialize(gfx_draw_target_t draw_target) {
    // set EGA mode via BIOS
    union REGS regs;
    int i;

    // reinitialization replaces, rather than orphans, the previous RAM planes
    for (i = 0; i < 4; i++) {
        if (_back_buffer[i]) {
            free(_back_buffer[i]);
            _back_buffer[i] = NULL;
        }
    }

    regs.h.ah = 0x00; // BIOS video service function 0 (set video mode)
    regs.h.al = 0x0D; // set EGA mode 0x0D, 320x200x16, 4 planes
    int86(0x10, &regs, &regs); // call BIOS interrupt 10h

    // set global screen dimensions
    GFX_SCREEN_WIDTH = WIDTH;
    GFX_SCREEN_HEIGHT = HEIGHT;

    // allocate separate back buffer for each bitplane
    {
        int j;
        for (i = 0; i < 4; i++) {
            _back_buffer[i] = (unsigned char *)malloc(EGA_PLANE_SIZE);
            if (!_back_buffer[i]) {
                for (j = 0; j < i; j++) {
                    free(_back_buffer[j]);
                    _back_buffer[j] = NULL;
                }
                LAST_ERROR = "Failed to initialize EGA mode - out of memory";
                GFX_SCREEN_WIDTH = 0;
                GFX_SCREEN_HEIGHT = 0;
                return 0;
            }
        }
    }

    // initialize EGA sequencer for plane management and enable all planes
    outp(SC_INDEX, 0x02);
    outp(SC_DATA, 0x0F);

    _draw_target = draw_target;
    _vfb_width = GFX_SCREEN_WIDTH;
    _vfb_height = GFX_SCREEN_HEIGHT;
    _scroll_x = 0;
    _scroll_y = 0;

    if (_draw_target == GFX_VRAM_BACK_PAGE) {
        unsigned int start_address;

        _back_page = 0;
        _screen_page = 1;

        // point the visible page to the second 8KB-per-plane slot so page 0
        // stays hidden while we draw into it
        start_address = _page_offset[_screen_page];

        outp(CRTC_INDEX, START_ADDR_LOW);
        outp(CRTC_DATA, start_address & 0xFF);
        outp(CRTC_INDEX, START_ADDR_HIGH);
        outp(CRTC_DATA, (start_address >> 8) & 0xFF);
    } else {
        _back_page = 0;
        _screen_page = 0;

        outp(CRTC_INDEX, START_ADDR_LOW);
        outp(CRTC_DATA, 0x00);
        outp(CRTC_INDEX, START_ADDR_HIGH);
        outp(CRTC_DATA, 0x00);
    }

    // initialize graphics state
    ega_clear_screen();
    ega_clear_back_buffer(0);
    ega_reset_palette();

	return 1;
}

void ega_deinitialize(void) {
    // return to text mode via BIOS
    union REGS regs;
	regs.h.ah = 0x00;
	regs.h.al = 0x03; // set video mode 3, 80x25 color text mode
	int86(0x10, &regs, &regs);

    // reset global screen dimensions
    GFX_SCREEN_WIDTH = 0;
    GFX_SCREEN_HEIGHT = 0;

    // free allocated plane buffers and reset pointers
    if (_back_buffer[0]) { free(_back_buffer[0]); _back_buffer[0] = NULL; }
    if (_back_buffer[1]) { free(_back_buffer[1]); _back_buffer[1] = NULL; }
    if (_back_buffer[2]) { free(_back_buffer[2]); _back_buffer[2] = NULL; }
    if (_back_buffer[3]) { free(_back_buffer[3]); _back_buffer[3] = NULL; }
}


void ega_reset_palette() {
    ega_set_palette(EGA_DEFAULT_PALETTE_INDICES, 16);
    _is_palette_initialized = 0;
}

void ega_set_palette(const unsigned char *color_indices, unsigned int size) {
    unsigned int i;

    inp(STATUS); // reset attribute controller flip-flop
    outp(ATTR_CTRL, 0x00); // disable video during palette change

    // set palette registers
    for (i = 0; i < 16; i++) {
        inp(STATUS); // reset flip-flop before each register access
        outp(ATTR_CTRL, i); // select palette register
        // set color index value to hardware palette register
        if (i < size) {
            outp(ATTR_CTRL, color_indices[i] & 0x3F);

            // cache current palette indices and colors
            _current_palette_indices[i] = color_indices[i];
            _current_palette_colors[i * 3] = EGA_PALETTE_64[color_indices[i] * 3];
            _current_palette_colors[i * 3 + 1] = EGA_PALETTE_64[color_indices[i] * 3 + 1];
            _current_palette_colors[i * 3 + 2] = EGA_PALETTE_64[color_indices[i] * 3 + 2];
        // if index is out of range, set to black
        } else {
            outp(ATTR_CTRL, 0x00);

            _current_palette_indices[i] = 0;
            _current_palette_colors[i * 3] = 0;
            _current_palette_colors[i * 3 + 1] = 0;
            _current_palette_colors[i * 3 + 2] = 0;
        }
    }

    inp(STATUS); // reset flip-flop and enable video
    outp(ATTR_CTRL, 0x20); // enable video

    _is_palette_initialized = 1;
}

const unsigned char *ega_get_palette_indices(void) {
    return !_is_palette_initialized ?
            (const unsigned char *)EGA_DEFAULT_PALETTE_INDICES :
            (const unsigned char *)_current_palette_indices;
}

const unsigned char *ega_get_palette_colors(void) {
    return !_is_palette_initialized ?
            (const unsigned char *)EGA_PALETTE_16 :
            (const unsigned char *)_current_palette_colors;
}


void ega_clear_screen() {
    unsigned int page_offset = _page_offset[_screen_page];
    unsigned int clear_size =
        (_vfb_width > GFX_SCREEN_WIDTH || _vfb_height > GFX_SCREEN_HEIGHT)
        ? (unsigned int)((unsigned long)ega_get_planar_stride_bytes() *
                         (unsigned long)_vfb_height)
        : EGA_PLANE_SIZE;
    // select and clear one plane at a time
    int plane;
    for (plane = 0; plane < 4; plane++) {
        // set write plane
        outp(SC_INDEX, MAP_MASK);
        outp(SC_DATA, 1 << plane);
        _fmemset(_vram + page_offset, 0x00, clear_size);
    }
}


unsigned char **ega_get_planar_back_buffer(void) {
    if (_draw_target == GFX_RAM_BACK_BUFFER) {
        return _back_buffer;
    }
    return NULL;
}

void ega_set_planar_back_buffer(const unsigned char * const pixels[4]) {
    int plane;

    if (_draw_target == GFX_RAM_BACK_BUFFER) {
        // write to planar back buffer in RAM
        for (plane = 0; plane < 4; plane++) {
            memcpy(_back_buffer[plane], pixels[plane], EGA_PLANE_SIZE);
        }
    } else {
        // write to back page in VRAM
        unsigned char far *vram_base = _vram + _page_offset[_back_page];
        for (plane = 0; plane < 4; plane++) {
            // set write plane
            outp(SC_INDEX, MAP_MASK);
            outp(SC_DATA, 1 << plane);
            // copy pixels
            _fmemcpy(vram_base, (const void far *)pixels[plane], EGA_PLANE_SIZE);
        }
    }
}

unsigned char far* ega_get_planar_back_page(void) {
    if (_draw_target == GFX_VRAM_BACK_PAGE) {
        return _vram + _page_offset[_back_page];
    }
    return NULL;
}

unsigned char far* ega_get_planar_screen_page(void) {
    if (_draw_target == GFX_VRAM_BACK_PAGE) {
        return _vram + _page_offset[_screen_page];
    }
    return NULL;
}

void ega_flip_buffers(void) {
    int vfb_active = (_vfb_width > GFX_SCREEN_WIDTH || _vfb_height > GFX_SCREEN_HEIGHT);

    // page flipping between GFX_VRAM_BACK_PAGE and VFB doesn't make sense
    // as their geometries are different, return without doing page flip
    if (vfb_active && _draw_target == GFX_VRAM_BACK_PAGE) {
        return;
    }

    if (_draw_target == GFX_RAM_BACK_BUFFER) {
        int plane;

        if (_vsync_state) {
            // sync to the start of the next vertical retrace
            while (inp(STATUS) & 0x08);
            while (!(inp(STATUS) & 0x08));
        }

        if (vfb_active) {
            // VFB active - copy to the scrolled position in VFB

            unsigned int vfb_stride = ega_get_planar_stride_bytes();
            unsigned char far *vram_base = _vram + _page_offset[_screen_page];
            unsigned int y, bytes_to_copy;
            unsigned char far *src, *dst;
            unsigned long dst_offset;
            int coarse_x = _scroll_x & ~7; // multiple of 8 pixels (EGA byte boundary)
            unsigned int byte_x = coarse_x >> 3; // convert pixels to bytes

            // copy each plane from RAM buffer to the scrolled position in VFB
            for (plane = 0; plane < 4; plane++) {
                // set write plane
                outp(SC_INDEX, MAP_MASK);
                outp(SC_DATA, 1 << plane);

                src = _back_buffer[plane];

                // copy line by line to handle VFB stride properly
                for (y = 0; y < GFX_SCREEN_HEIGHT; y++) {
                    // destination offset in VFB based on scroll position -
                    // use coarse X scroll (byte-aligned) for memory copy
                    dst_offset = (unsigned long)((_scroll_y + y) * vfb_stride) + 
                                (unsigned long)byte_x;

                    // bounds check to prevent writing outside VFB
                    if (dst_offset >= (unsigned long)(_vfb_height * vfb_stride)) {
                        break; // past VFB height
                    }

                    dst = vram_base + dst_offset;

                    // copy one scanline worth of data for this plane
                    bytes_to_copy = EGA_SCANLINE_SIZE;
                    if (byte_x + bytes_to_copy > vfb_stride) {
                        bytes_to_copy = vfb_stride - byte_x;
                    }

                    if (bytes_to_copy > 0) {
                        _fmemcpy(dst, src, bytes_to_copy);
                    }

                    src += EGA_SCANLINE_SIZE;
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
                _fmemcpy(vram, _back_buffer[plane], EGA_PLANE_SIZE);
            }
        }
    } else { // GFX_VRAM_BACK_PAGE
        // perform page flip when VFB inactive
        if (!vfb_active && _back_page >= 0 && _back_page < EGA_NUM_PAGES) {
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
    }
}

void ega_clear_back_buffer(unsigned char color_index) {
    if (_draw_target == GFX_RAM_BACK_BUFFER) {
        // clear each plane
        unsigned char fill = color_index & 1 ? 0xFF : 0x00;
        memset(_back_buffer[0], fill, EGA_PLANE_SIZE);
        fill = (color_index >> 1) & 1 ? 0xFF : 0x00;
        memset(_back_buffer[1], fill, EGA_PLANE_SIZE);
        fill = (color_index >> 2) & 1 ? 0xFF : 0x00;
        memset(_back_buffer[2], fill, EGA_PLANE_SIZE);
        fill = (color_index >> 3) & 1 ? 0xFF : 0x00;
        memset(_back_buffer[3], fill, EGA_PLANE_SIZE);
    } else { // clear VRAM back page directly
        unsigned int page_offset = _page_offset[_back_page];
        unsigned int clear_size =
            (_vfb_width > GFX_SCREEN_WIDTH || _vfb_height > GFX_SCREEN_HEIGHT)
            ? (unsigned int)((unsigned long)ega_get_planar_stride_bytes() *
                             (unsigned long)_vfb_height)
            : EGA_PLANE_SIZE;
        int plane;

        for (plane = 0; plane < 4; plane++) {
            unsigned char fill = (color_index >> plane) & 1 ? 0xFF : 0x00;
            // set write plane
            outp(SC_INDEX, MAP_MASK);
            outp(SC_DATA, 1 << plane);
            _fmemset(_vram + page_offset, fill, clear_size);
        }
    }
}


unsigned int ega_get_planar_stride_bytes(void) {
    return (_vfb_width >> 3); // width / 8 (8 pixels per byte)
}


// active virtual framebuffer dimensions
unsigned int ega_get_vfb_width(void) {
    return _vfb_width;
}
unsigned int ega_get_vfb_height(void) {
    return _vfb_height;
}


void ega_set_vfb_size(unsigned int width, unsigned int height) {
    unsigned long plane_size;
    unsigned int start_address;

    // clamp width to reasonable values (must be multiple of 8 for EGA)
    if (width < GFX_SCREEN_WIDTH) width = GFX_SCREEN_WIDTH;
    if (width > 1024) width = 1024; // max practical width
    width = (width + 7) & ~7;  // round up to multiple of 8

    // clamp height to reasonable values  
    if (height < GFX_SCREEN_HEIGHT) height = GFX_SCREEN_HEIGHT;

    // a 64KB EGA exposes 16KB of byte offsets in each of four planes
    plane_size = (unsigned long)(width >> 3) * (unsigned long)height;
    if (plane_size > EGA_PLANE_ADDRESS_SPACE) {
        unsigned int max_height =
            (unsigned int)(EGA_PLANE_ADDRESS_SPACE / (unsigned long)(width >> 3));
        if (max_height >= GFX_SCREEN_HEIGHT) {
            height = max_height;
        } else {
            height = GFX_SCREEN_HEIGHT;
            width = (unsigned int)
                ((EGA_PLANE_ADDRESS_SPACE / (unsigned long)height) << 3);
        }
    }

    _vfb_width = width;
    _vfb_height = height;
    _scroll_x = 0;
    _scroll_y = 0;

    // A VFB is one canvas, not a pair of display pages. Restore the normal
    // page pair when the requested geometry returns to screen size.
    if (_vfb_width > GFX_SCREEN_WIDTH || _vfb_height > GFX_SCREEN_HEIGHT) {
        _back_page = 0;
        _screen_page = 0;
    } else if (_draw_target == GFX_VRAM_BACK_PAGE) {
        _back_page = 0;
        _screen_page = 1;
    } else {
        _back_page = 0;
        _screen_page = 0;
    }

    start_address = _page_offset[_screen_page];
    outp(CRTC_INDEX, START_ADDR_HIGH);
    outp(CRTC_DATA, (start_address >> 8) & 0xFF);
    outp(CRTC_INDEX, START_ADDR_LOW);
    outp(CRTC_DATA, start_address & 0xFF);

    // update CRTC offset (words per scanline) so hardware stride matches VFB
    outp(CRTC_INDEX, 0x13);
    outp(CRTC_DATA, (ega_get_planar_stride_bytes() >> 1));
}


unsigned char ega_get_pixel(unsigned int x, unsigned int y) {
    unsigned int offset, bit_pos, plane;
    unsigned char pixel_value = 0;

    if (_vfb_width > GFX_SCREEN_WIDTH || _vfb_height > GFX_SCREEN_HEIGHT) {
        // VFB active - read from screen page VRAM with coordinate transformation

        // transform screen coordinates to VFB coordinates
        unsigned int vfb_x = x + _scroll_x;
        unsigned int vfb_y = y + _scroll_y;

        // don't read outside VFB
        if (vfb_x >= _vfb_width || vfb_y >= _vfb_height) {
            LAST_ERROR = "Pixel coordinates out of bounds";
            return 0;
        }

        // read from screen page VRAM with VFB transformation
        offset = (vfb_y * ega_get_planar_stride_bytes()) + (vfb_x >> 3);
        bit_pos = 7 - (vfb_x & 7);
        offset += _page_offset[_screen_page];

        for (plane = 0; plane < 4; plane++) {
            // set read plane
            outp(GC_INDEX, READ_MAP);
            outp(GC_DATA, plane);
            if (_vram[offset] & (1 << bit_pos)) {
                pixel_value |= (1 << plane);
            }
        }
    } else if (_draw_target == GFX_RAM_BACK_BUFFER) {
        // VFB inactive, RAM back buffer mode - read directly from RAM

        // bounds check
        if (x >= GFX_SCREEN_WIDTH || y >= GFX_SCREEN_HEIGHT) {
            LAST_ERROR = "Pixel coordinates out of bounds";
            return 0;
        }

        // planar pixel addressing
        offset = (y * EGA_SCANLINE_SIZE) + (x >> 3);
        bit_pos = 7 - (x & 7);

        // read from all 4 planes in back buffer
        for (plane = 0; plane < 4; plane++) {
            if (_back_buffer[plane][offset] & (1 << bit_pos)) {
                pixel_value |= (1 << plane);
            }
        }
    } else { // VFB inactive, VRAM back page mode
        // planar pixel addressing
        offset = (y * EGA_SCANLINE_SIZE) + (x >> 3);
        bit_pos = 7 - (x & 7);

        // read from back page in VRAM
        offset += _page_offset[_back_page];
        for (plane = 0; plane < 4; plane++) {
            // set read plane
            outp(GC_INDEX, READ_MAP);
            outp(GC_DATA, plane);
            if (_vram[offset] & (1 << bit_pos)) {
                pixel_value |= (1 << plane);
            }
        }
    }

    return pixel_value;
}

void ega_set_pixel(unsigned int x, unsigned int y, unsigned char color_index) {
    unsigned int offset, bit_pos, plane;

    if (_vfb_width > GFX_SCREEN_WIDTH || _vfb_height > GFX_SCREEN_HEIGHT) {
        // VFB active - write to screen page VRAM with coordinate transformation

        // transform screen coordinates to VFB coordinates
        unsigned int vfb_x = x + _scroll_x;
        unsigned int vfb_y = y + _scroll_y;

        // don't write outside VFB
        if (vfb_x >= _vfb_width || vfb_y >= _vfb_height) {
            return;
        }

        // planar pixel addressing
        offset = (vfb_y * ega_get_planar_stride_bytes()) + (vfb_x >> 3);
        bit_pos = 7 - (vfb_x & 7);
        offset += _page_offset[_screen_page];

        for (plane = 0; plane < 4; plane++) {
            unsigned char byte_val;

            // read current byte
            outp(GC_INDEX, READ_MAP);
            outp(GC_DATA, plane);
            byte_val = _vram[offset];

            // modify bit
            if ((color_index >> plane) & 1) {
                byte_val |= (1 << bit_pos);  // set bit
            } else {
                byte_val &= ~(1 << bit_pos); // clear bit
            }

            // write back
            outp(SC_INDEX, MAP_MASK);
            outp(SC_DATA, 1 << plane);
            _vram[offset] = byte_val;
        }
    } else if (_draw_target == GFX_RAM_BACK_BUFFER) {
        // VFB inactive, RAM back buffer mode - write directly to RAM

        // bounds check
        if (x >= GFX_SCREEN_WIDTH || y >= GFX_SCREEN_HEIGHT) return;

        // planar pixel addressing
        offset = (y * EGA_SCANLINE_SIZE) + (x >> 3);
        bit_pos = 7 - (x & 7);

        // write to all 4 planes based on color value bits
        for (plane = 0; plane < 4; plane++) {
            if ((color_index >> plane) & 1) {
                _back_buffer[plane][offset] |= (1 << bit_pos);
            } else {
                _back_buffer[plane][offset] &= ~(1 << bit_pos);
            }
        }
    } else { // VFB inactive, VRAM back page mode
        // planar pixel addressing
        offset = (y * EGA_SCANLINE_SIZE) + (x >> 3);
        bit_pos = 7 - (x & 7);

        // write to VRAM back page
        offset += _page_offset[_back_page];

        for (plane = 0; plane < 4; plane++) {
            unsigned char byte_val;

            // read current byte
            outp(GC_INDEX, READ_MAP);
            outp(GC_DATA, plane);
            byte_val = _vram[offset];

            // modify bit
            if ((color_index >> plane) & 1) {
                byte_val |= (1 << bit_pos); // set bit
            } else {
                byte_val &= ~(1 << bit_pos); // clear bit
            }

            // write back
            outp(SC_INDEX, MAP_MASK);
            outp(SC_DATA, 1 << plane);
            _vram[offset] = byte_val;
        }
    }
}

void ega_set_pixel_by_index(unsigned int pixel_index, unsigned char color_index) {
    ega_set_pixel(pixel_index % GFX_SCREEN_WIDTH, pixel_index / GFX_SCREEN_WIDTH, color_index);
}


void ega_get_region(gfx_region_t *region, const gfx_rectangle_t *src_rect, const gfx_rectangle_t *dst_rect) {
    int x, y, plane, src_x, src_y, dst_x, dst_y, vfb_x, vfb_y, transfer_width, transfer_height;
    unsigned char pixel, pixel_pair;
    unsigned char huge *pixels;
    unsigned char far *vram_base;
    unsigned int offset, bit_pos1, bit_pos2, dst_offset, dst_width, dst_height;
    int vfb_active = (_vfb_width > GFX_SCREEN_WIDTH || _vfb_height > GFX_SCREEN_HEIGHT);
    unsigned int stride_bytes = vfb_active ? ega_get_planar_stride_bytes() : EGA_SCANLINE_SIZE;
    int dst_row_stride;

    // dimensions from input rectangles
    transfer_width = (src_rect->max_x - src_rect->min_x + 1);
    transfer_height = (src_rect->max_y - src_rect->min_y + 1);
    dst_width = dst_rect->max_x - dst_rect->min_x + 1;
    dst_height = dst_rect->max_y - dst_rect->min_y + 1;
    if (dst_width < transfer_width) transfer_width = dst_width;
    if (dst_height < transfer_height) transfer_height = dst_height;

    // fullscreen fast path: copy 4 planes directly - native planar format (4 x EGA_PLANE_SIZE bytes)
    if (GFX_REGION_IS_SCREEN(region) &&
        GFX_RECT_SPANS_SCREEN(src_rect) &&
        GFX_RECT_SPANS_SCREEN(dst_rect) &&
        !vfb_active) {
        if (_draw_target == GFX_RAM_BACK_BUFFER) {
            _fmemcpy(region->pixels, (const void far *)_back_buffer[0], EGA_PLANE_SIZE);
            _fmemcpy(region->pixels + EGA_PLANE_SIZE,
                     (const void far *)_back_buffer[1], EGA_PLANE_SIZE);
            _fmemcpy(region->pixels + 2UL * EGA_PLANE_SIZE,
                     (const void far *)_back_buffer[2], EGA_PLANE_SIZE);
            _fmemcpy(region->pixels + 3UL * EGA_PLANE_SIZE,
                     (const void far *)_back_buffer[3], EGA_PLANE_SIZE);
        } else {
            // VRAM back page - read each plane
            vram_base = _vram + _page_offset[_back_page];
            for (plane = 0; plane < 4; plane++) {
                outp(GC_INDEX, READ_MAP);
                outp(GC_DATA, plane);
                _fmemcpy(region->pixels + (unsigned long)plane * EGA_PLANE_SIZE, 
                         vram_base, EGA_PLANE_SIZE);
            }
        }
        return;
    }

    dst_row_stride = (region->width + 1) >> 1; // bytes per row in destination buffer

    pixels = region->pixels;

    // back buffer (planar) -> RAM buffer (linear)
    // width is expected to be multiple of 8
    for (y = 0; y < transfer_height; y++) {
        src_y = src_rect->min_y + y;
        dst_y = dst_rect->min_y + y;

        // if both source and destination are byte-aligned and width is even, use fast path
        if (((dst_rect->min_x & 1) == 0) && ((src_rect->min_x & 1) == 0) && ((transfer_width & 1) == 0)) {
            // process 2 pixels (1 byte) at a time
            for (x = 0; x < transfer_width; x += 2) {
                src_x = src_rect->min_x + x;
                dst_x = dst_rect->min_x + x;
                pixel_pair = 0;

                if (vfb_active) {
                    // transform to VFB coordinates
                    vfb_x = src_x + _scroll_x;
                    vfb_y = src_y + _scroll_y;

                    // check bounds
                    if (vfb_x >= _vfb_width || vfb_y >= _vfb_height) {
                        continue;
                    }

                    offset = (vfb_y * stride_bytes) + (vfb_x >> 3);
                    vram_base = _vram + _page_offset[_screen_page] + offset;
                } else {
                    offset = (src_y * stride_bytes) + (src_x >> 3);
                }

                // get first pixel (high nibble)
                if (vfb_active) {
                    bit_pos1 = 7 - (vfb_x & 7);
                } else {
                    bit_pos1 = 7 - (src_x & 7);
                }

                if (vfb_active) {
                    // VFB active - read from screen page VRAM
                    for (plane = 0; plane < 4; plane++) {
                        outp(GC_INDEX, READ_MAP);
                        outp(GC_DATA, plane);
                        if (vram_base[0] & (1 << bit_pos1)) {
                            pixel_pair |= (1 << (plane + 4));
                        }
                    }
                } else if (_draw_target == GFX_RAM_BACK_BUFFER) {
                    for (plane = 0; plane < 4; plane++) {
                        if (_back_buffer[plane][offset] & (1 << bit_pos1)) {
                            pixel_pair |= (1 << (plane + 4));
                        }
                    }
                } else {
                    unsigned int vram_offset = offset + _page_offset[_back_page];
                    for (plane = 0; plane < 4; plane++) {
                        outp(GC_INDEX, READ_MAP);
                        outp(GC_DATA, plane);
                        if (_vram[vram_offset] & (1 << bit_pos1)) {
                            pixel_pair |= (1 << (plane + 4));
                        }
                    }
                }

                // get second pixel (low nibble)
                src_x++;
                if (vfb_active) {
                    vfb_x++;
                    // check bounds for second pixel
                    if (vfb_x >= _vfb_width) continue;

                    offset = (vfb_y * stride_bytes) + (vfb_x >> 3);
                    vram_base = _vram + _page_offset[_screen_page] + offset;
                    bit_pos2 = 7 - (vfb_x & 7);
                } else {
                    offset = (src_y * stride_bytes) + (src_x >> 3);
                    bit_pos2 = 7 - (src_x & 7);
                }

                if (vfb_active) { // VFB active - read from screen page VRAM
                    for (plane = 0; plane < 4; plane++) {
                        outp(GC_INDEX, READ_MAP);
                        outp(GC_DATA, plane);
                        if (vram_base[0] & (1 << bit_pos2)) {
                            pixel_pair |= (1 << plane);
                        }
                    }
                } else if (_draw_target == GFX_RAM_BACK_BUFFER) {
                    for (plane = 0; plane < 4; plane++) {
                        if (_back_buffer[plane][offset] & (1 << bit_pos2)) {
                            pixel_pair |= (1 << plane);
                        }
                    }
                } else {
                    unsigned int vram_offset = offset + _page_offset[_back_page];
                    for (plane = 0; plane < 4; plane++) {
                        outp(GC_INDEX, READ_MAP);
                        outp(GC_DATA, plane);
                        if (_vram[vram_offset] & (1 << bit_pos2)) {
                            pixel_pair |= (1 << plane);
                        }
                    }
                }

                dst_offset = (unsigned long)dst_y * dst_row_stride + (dst_x >> 1);
                pixels[dst_offset] = pixel_pair;
            }
        } else {
            // pixel-by-pixel for unaligned cases
            for (x = 0; x < transfer_width; x++) {
                pixel = ega_get_pixel(src_rect->min_x + x, src_y);
                dst_offset = (unsigned long)dst_y * dst_row_stride + ((dst_rect->min_x + x) >> 1);

                if ((dst_rect->min_x + x) & 1) {
                    pixels[dst_offset] = (pixels[dst_offset] & 0xF0) | (pixel & 0x0F);
                } else {
                    pixels[dst_offset] = (pixels[dst_offset] & 0x0F) | ((pixel & 0x0F) << 4);
                }
            }
        }
    }
}

void ega_set_region(const gfx_region_t *region, const gfx_rectangle_t *src_rect, const gfx_rectangle_t *dst_rect) {
    int x, y, plane, dst_x, dst_y, src_x, src_y, transfer_width, transfer_height, dst_width, dst_height;
    int vfb_active = (_vfb_width > GFX_SCREEN_WIDTH || _vfb_height > GFX_SCREEN_HEIGHT);
    unsigned char pixel, pixel_pair, color1, color2;
    const unsigned char huge *pixels;
    unsigned int src_offset, offset;
    unsigned int src_row_stride;

    // dimensions from input rectangles
    transfer_width = (src_rect->max_x - src_rect->min_x + 1);
    transfer_height = (src_rect->max_y - src_rect->min_y + 1);
    dst_width = dst_rect->max_x - dst_rect->min_x + 1;
    dst_height = dst_rect->max_y - dst_rect->min_y + 1;
    if (dst_width < transfer_width) transfer_width = dst_width;
    if (dst_height < transfer_height) transfer_height = dst_height;

    // fullscreen fast path: data is in native EGA four-plane format
    if (GFX_REGION_IS_SCREEN(region) &&
        GFX_RECT_SPANS_SCREEN(src_rect) &&
        GFX_RECT_SPANS_SCREEN(dst_rect) &&
        !region->spans && !vfb_active) {
        if (_draw_target == GFX_RAM_BACK_BUFFER) {
            _fmemcpy((void far *)_back_buffer[0], region->pixels, EGA_PLANE_SIZE);
            _fmemcpy((void far *)_back_buffer[1],
                     region->pixels + EGA_PLANE_SIZE, EGA_PLANE_SIZE);
            _fmemcpy((void far *)_back_buffer[2],
                     region->pixels + 2UL * EGA_PLANE_SIZE, EGA_PLANE_SIZE);
            _fmemcpy((void far *)_back_buffer[3],
                     region->pixels + 3UL * EGA_PLANE_SIZE, EGA_PLANE_SIZE);
        } else { // VRAM back page
            int p;
            unsigned char far *vram_base = _vram + _page_offset[_back_page];
            for (p = 0; p < 4; p++) {
                outp(SC_INDEX, MAP_MASK);
                outp(SC_DATA, 1 << p);
                _fmemcpy(vram_base, region->pixels + (unsigned long)p * EGA_PLANE_SIZE, EGA_PLANE_SIZE);
            }
        }
        return;
    }

    src_row_stride = (region->width + 1) >> 1; // bytes per row in source buffer

    // compressed transparent data - use spans for optimized drawing
    if (region->spans) {
        unsigned int line_idx, span_idx, pixel_idx, span_x, span_width, start_x, end_x, pixels_to_skip;
        gfx_span_line_t *line;
        gfx_span_header_t *header;
        gfx_span_collection_t *spans = (gfx_span_collection_t *)region->spans;

        // ensure row-major format
        if (spans->is_column_major) return;

        // process each row
        for (y = 0; y < transfer_height; y++) {
            dst_y = dst_rect->min_y + y;
            src_y = src_rect->min_y + y;

            // bounds check
            if (src_y >= spans->line_count) continue;

            line = &spans->lines[src_y];
            if (line->num_spans == 0) continue;

            // draw each span in the line
            pixel_idx = 0;
            for (span_idx = 0; span_idx < line->num_spans; span_idx++) {
                header = &line->headers[span_idx];
                span_x = header->start_offset;
                span_width = header->pixel_count;

                // clip span to source rectangle
                if (span_x >= src_rect->min_x + transfer_width) break;
                if (span_x + span_width <= src_rect->min_x) {
                    pixel_idx += span_width;
                    continue;
                }

                // adjust for clipping
                start_x = span_x;
                pixels_to_skip = 0;
                if (start_x < src_rect->min_x) {
                    pixels_to_skip = src_rect->min_x - start_x;
                    start_x = src_rect->min_x;
                }

                end_x = span_x + span_width;
                if (end_x > src_rect->min_x + transfer_width) {
                    end_x = src_rect->min_x + transfer_width;
                }

                // draw the visible portion of the span
                for (x = start_x; x < end_x; x++) {
                    dst_x = dst_rect->min_x + (x - src_rect->min_x);
                    pixel = line->pixel_data[pixel_idx + pixels_to_skip + (x - start_x)];
                    ega_set_pixel(dst_x, dst_y, pixel);
                }

                pixel_idx += span_width;
            }
        }
    } else {
        // uncompressed data - copy all pixels

        int px, vfb_x, vfb_y;
        unsigned char color;
        unsigned char plane_bytes[4] = {0, 0, 0, 0};
        unsigned int bit_pos1, bit_pos2, vram_offset;
        unsigned char pixel;

        pixels = region->pixels;

        // RAM buffer (linear) -> back buffer (planar)
        // byte-aligned fast path (8 pixels at once)
        // Also require even alignment to ensure nibble consistency
        if (((dst_rect->min_x & 7) == 0) &&
            ((src_rect->min_x & 7) == 0) &&
            ((src_rect->min_x & 1) == 0) &&
            ((transfer_width & 7) == 0)) {

            // process 8 pixels at once - write complete bytes to each plane
            int row;

            // process 4 rows at a time for better performance
            for (y = 0; y < (transfer_height & ~3); y += 4) {
                // process each row
                for (row = 0; row < 4; row++) {
                    dst_y = dst_rect->min_y + y + row;
                    src_y = src_rect->min_y + y + row;

                    for (x = 0; x < transfer_width; x += 8) {
                        plane_bytes[0] = plane_bytes[1] = plane_bytes[2] = plane_bytes[3] = 0;

                        // gather 8 pixels and distribute to plane bytes
                        for (px = 0; px < 8; px++) {
                            src_offset = (unsigned long)src_y * src_row_stride + ((src_rect->min_x + x + px) >> 1);

                            if ((src_rect->min_x + x + px) & 1) {
                                color = pixels[src_offset] & 0x0F;
                            } else {
                                color = (pixels[src_offset] >> 4) & 0x0F;
                            }

                            // distribute color bits to plane bytes
                            if (color & 1) plane_bytes[0] |= (1 << (7 - px));
                            if (color & 2) plane_bytes[1] |= (1 << (7 - px));
                            if (color & 4) plane_bytes[2] |= (1 << (7 - px));
                            if (color & 8) plane_bytes[3] |= (1 << (7 - px));
                        }

                        // write complete bytes to each plane
                        if (vfb_active) {
                            // VFB active - write to screen page VRAM with coordinate transform
                            vfb_x = dst_rect->min_x + x + _scroll_x;
                            vfb_y = dst_y + _scroll_y;

                            // check bounds
                            if (vfb_x < _vfb_width && vfb_y < _vfb_height) {
                                offset = (vfb_y * ega_get_planar_stride_bytes()) + (vfb_x >> 3);
                                vram_offset = offset + _page_offset[_screen_page];
                                for (plane = 0; plane < 4; plane++) {
                                    outp(SC_INDEX, MAP_MASK);
                                    outp(SC_DATA, 1 << plane);
                                    _vram[vram_offset] = plane_bytes[plane];
                                }
                            }
                        } else if (_draw_target == GFX_RAM_BACK_BUFFER) {
                            // VFB inactive, RAM back buffer mode - write directly to RAM
                            offset = (dst_y * EGA_SCANLINE_SIZE) + ((dst_rect->min_x + x) >> 3);
                            _back_buffer[0][offset] = plane_bytes[0];
                            _back_buffer[1][offset] = plane_bytes[1];
                            _back_buffer[2][offset] = plane_bytes[2];
                            _back_buffer[3][offset] = plane_bytes[3];
                        } else { // VFB inactive, VRAM back page mode
                            offset = (dst_y * EGA_SCANLINE_SIZE) + ((dst_rect->min_x + x) >> 3);
                            vram_offset = offset + _page_offset[_back_page];
                            for (plane = 0; plane < 4; plane++) {
                                outp(SC_INDEX, MAP_MASK);
                                outp(SC_DATA, 1 << plane);
                                _vram[vram_offset] = plane_bytes[plane];
                            }
                        }
                    }
                }
            }

            // handle remaining rows (0-3)
            for (; y < transfer_height; y++) {
                dst_y = dst_rect->min_y + y;
                src_y = src_rect->min_y + y;

                for (x = 0; x < transfer_width; x += 8) {
                    plane_bytes[0] = plane_bytes[1] = plane_bytes[2] = plane_bytes[3] = 0;

                    for (px = 0; px < 8; px++) {
                        src_offset = (unsigned long)src_y * src_row_stride + ((src_rect->min_x + x + px) >> 1);

                        if ((src_rect->min_x + x + px) & 1) {
                            color = pixels[src_offset] & 0x0F;
                        } else {
                            color = (pixels[src_offset] >> 4) & 0x0F;
                        }

                        if (color & 1) plane_bytes[0] |= (1 << (7 - px));
                        if (color & 2) plane_bytes[1] |= (1 << (7 - px));
                        if (color & 4) plane_bytes[2] |= (1 << (7 - px));
                        if (color & 8) plane_bytes[3] |= (1 << (7 - px));
                    }

                    if (vfb_active) {
                        // VFB active - write to screen page VRAM with coordinate transform
                        vfb_x = dst_rect->min_x + x + _scroll_x;
                        vfb_y = dst_y + _scroll_y;

                        // check bounds
                        if (vfb_x < _vfb_width && vfb_y < _vfb_height) {
                            offset = (vfb_y * ega_get_planar_stride_bytes()) + (vfb_x >> 3);
                            vram_offset = offset + _page_offset[_screen_page];
                            for (plane = 0; plane < 4; plane++) {
                                outp(SC_INDEX, MAP_MASK);
                                outp(SC_DATA, 1 << plane);
                                _vram[vram_offset] = plane_bytes[plane];
                            }
                        }
                    } else if (_draw_target == GFX_RAM_BACK_BUFFER) {
                        // VFB inactive, RAM back buffer mode - write directly to RAM
                        offset = (dst_y * EGA_SCANLINE_SIZE) + ((dst_rect->min_x + x) >> 3);
                        _back_buffer[0][offset] = plane_bytes[0];
                        _back_buffer[1][offset] = plane_bytes[1];
                        _back_buffer[2][offset] = plane_bytes[2];
                        _back_buffer[3][offset] = plane_bytes[3];
                    } else { // VFB inactive, VRAM back page mode
                        offset = (dst_y * EGA_SCANLINE_SIZE) + ((dst_rect->min_x + x) >> 3);
                        vram_offset = offset + _page_offset[_back_page];
                        for (plane = 0; plane < 4; plane++) {
                            outp(SC_INDEX, MAP_MASK);
                            outp(SC_DATA, 1 << plane);
                            _vram[vram_offset] = plane_bytes[plane];
                        }
                    }
                }
            }
        } else if (((dst_rect->min_x & 3) == 0) &&
                 ((src_rect->min_x & 1) == 0) && 
                 ((transfer_width & 3) == 0)) {
            // nibble-aligned path (process 4 pixels at once)

            unsigned char colors[4];
            for (y = 0; y < transfer_height; y++) {
                dst_y = dst_rect->min_y + y;
                src_y = src_rect->min_y + y;

                for (x = 0; x < transfer_width; x += 4) {
                    // get 4 pixels (2 bytes from source)
                    for (px = 0; px < 4; px++) {
                        src_offset = (unsigned long)src_y * src_row_stride + ((src_rect->min_x + x + px) >> 1);
                        if ((src_rect->min_x + x + px) & 1) {
                            colors[px] = pixels[src_offset] & 0x0F;
                        } else {
                            colors[px] = (pixels[src_offset] >> 4) & 0x0F;
                        }
                    }

                    // write 4 pixels with optimized bit manipulation
                    dst_x = dst_rect->min_x + x;
                    for (px = 0; px < 4; px++) {
                        if (vfb_active) {
                            // VFB active - write to screen page VRAM with coordinate transform
                            vfb_x = dst_x + px + _scroll_x;
                            vfb_y = dst_y + _scroll_y;

                            // check bounds
                            if (vfb_x < _vfb_width && vfb_y < _vfb_height) {
                                offset = (vfb_y * ega_get_planar_stride_bytes()) + (vfb_x >> 3);
                                bit_pos1 = 7 - (vfb_x & 7);
                                vram_offset = offset + _page_offset[_screen_page];

                                for (plane = 0; plane < 4; plane++) {
                                    unsigned char byte_val;

                                    // read current byte
                                    outp(GC_INDEX, READ_MAP);
                                    outp(GC_DATA, plane);
                                    byte_val = _vram[vram_offset];

                                    // modify bit
                                    if ((colors[px] >> plane) & 1) {
                                        byte_val |= (1 << bit_pos1);
                                    } else {
                                        byte_val &= ~(1 << bit_pos1);
                                    }

                                    // write back
                                    outp(SC_INDEX, MAP_MASK);
                                    outp(SC_DATA, 1 << plane);
                                    _vram[vram_offset] = byte_val;
                                }
                            }
                        } else if (_draw_target == GFX_RAM_BACK_BUFFER) {
                            // VFB inactive, RAM back buffer mode - update all 4 planes for this pixel in RAM buffer
                            offset = (dst_y * EGA_SCANLINE_SIZE) + ((dst_x + px) >> 3);
                            bit_pos1 = 7 - ((dst_x + px) & 7);
                            for (plane = 0; plane < 4; plane++) {
                                if ((colors[px] >> plane) & 1) {
                                    _back_buffer[plane][offset] |= (1 << bit_pos1);
                                } else {
                                    _back_buffer[plane][offset] &= ~(1 << bit_pos1);
                                }
                            }
                        } else {
                            // VFB inactive, VRAM back page mode - write to VRAM back page
                            offset = (dst_y * EGA_SCANLINE_SIZE) + ((dst_x + px) >> 3);
                            bit_pos1 = 7 - ((dst_x + px) & 7);
                            vram_offset = offset + _page_offset[_back_page];
                            for (plane = 0; plane < 4; plane++) {
                                unsigned char byte_val;

                                // read current byte
                                outp(GC_INDEX, READ_MAP);
                                outp(GC_DATA, plane);
                                byte_val = _vram[vram_offset];

                                // modify bit
                                if ((colors[px] >> plane) & 1) {
                                    byte_val |= (1 << bit_pos1);
                                } else {
                                    byte_val &= ~(1 << bit_pos1);
                                }

                                // write back
                                outp(SC_INDEX, MAP_MASK);
                                outp(SC_DATA, 1 << plane);
                                _vram[vram_offset] = byte_val;
                            }
                        }
                    }
                }
            }
        }
        else if (((src_rect->min_x & 1) == 0) && ((dst_rect->min_x & 1) == 0) && ((transfer_width & 1) == 0)) {
            // process 2 pixels (1 byte) at a time - both src and dst must be aligned

            unsigned int offset2;
            unsigned char color1, color2, pixel_pair;

            for (y = 0; y < transfer_height; y++) {
                dst_y = dst_rect->min_y + y;
                src_y = src_rect->min_y + y;

                for (x = 0; x < transfer_width; x += 2) {
                    dst_x = dst_rect->min_x + x;
                    src_offset = (unsigned long)src_y * src_row_stride + ((src_rect->min_x + x) >> 1);
                    pixel_pair = pixels[src_offset];

                    // extract both colors
                    color1 = (pixel_pair >> 4) & 0x0F;  // high nibble (even pixel)
                    color2 = pixel_pair & 0x0F;         // low nibble (odd pixel)

                    // positions for first pixel
                    offset = (dst_y * EGA_SCANLINE_SIZE) + (dst_x >> 3);
                    bit_pos1 = 7 - (dst_x & 7);

                    // positions for second pixel
                    offset2 = (dst_y * EGA_SCANLINE_SIZE) + ((dst_x + 1) >> 3);
                    bit_pos2 = 7 - ((dst_x + 1) & 7);

                    // write both pixels to all planes
                    if (vfb_active) {
                        // VFB active - write to screen page VRAM with coordinate transform
                        unsigned int vfb_x1 = dst_x + _scroll_x;
                        unsigned int vfb_y1 = dst_y + _scroll_y;
                        unsigned int vfb_x2 = dst_x + 1 + _scroll_x;
                        unsigned int vfb_y2 = dst_y + _scroll_y;

                        // check bounds for both pixels
                        if (vfb_x1 < _vfb_width && vfb_y1 < _vfb_height &&
                            vfb_x2 < _vfb_width && vfb_y2 < _vfb_height) {
                            unsigned int vram_offset1 = (vfb_y1 * ega_get_planar_stride_bytes()) + (vfb_x1 >> 3);
                            unsigned int vram_offset2 = (vfb_y2 * ega_get_planar_stride_bytes()) + (vfb_x2 >> 3);
                            unsigned int bit_pos1_vfb = 7 - (vfb_x1 & 7);
                            unsigned int bit_pos2_vfb = 7 - (vfb_x2 & 7);
                            vram_offset1 += _page_offset[_screen_page];
                            vram_offset2 += _page_offset[_screen_page];

                            for (plane = 0; plane < 4; plane++) {
                                unsigned char byte_val1, byte_val2;

                                // read current bytes
                                outp(GC_INDEX, READ_MAP);
                                outp(GC_DATA, plane);
                                byte_val1 = _vram[vram_offset1];

                                // modify bits for first pixel
                                if ((color1 >> plane) & 1) {
                                    byte_val1 |= (1 << bit_pos1_vfb);
                                } else {
                                    byte_val1 &= ~(1 << bit_pos1_vfb);
                                }

                                // check if both pixels are in the same byte
                                if (vram_offset1 == vram_offset2) {
                                    // modify bits for second pixel in the same byte
                                    if ((color2 >> plane) & 1) {
                                        byte_val1 |= (1 << bit_pos2_vfb);
                                    } else {
                                        byte_val1 &= ~(1 << bit_pos2_vfb);
                                    }

                                    // write back the single modified byte
                                    outp(SC_INDEX, MAP_MASK);
                                    outp(SC_DATA, 1 << plane);
                                    _vram[vram_offset1] = byte_val1;
                                } else {
                                    byte_val2 = _vram[vram_offset2];

                                    // modify bits for second pixel
                                    if ((color2 >> plane) & 1) {
                                        byte_val2 |= (1 << bit_pos2_vfb);
                                    } else {
                                        byte_val2 &= ~(1 << bit_pos2_vfb);
                                    }

                                    // write back both bytes
                                    outp(SC_INDEX, MAP_MASK);
                                    outp(SC_DATA, 1 << plane);
                                    _vram[vram_offset1] = byte_val1;
                                    _vram[vram_offset2] = byte_val2;
                                }
                            }
                        }
                    } else if (_draw_target == GFX_RAM_BACK_BUFFER) {
                        // VFB inactive, RAM back buffer mode
                        for (plane = 0; plane < 4; plane++) {
                            // first pixel
                            if ((color1 >> plane) & 1) {
                                _back_buffer[plane][offset] |= (1 << bit_pos1);
                            } else {
                                _back_buffer[plane][offset] &= ~(1 << bit_pos1);
                            }

                            // second pixel (may be in different byte)
                            if ((color2 >> plane) & 1) {
                                _back_buffer[plane][offset2] |= (1 << bit_pos2);
                            } else {
                                _back_buffer[plane][offset2] &= ~(1 << bit_pos2);
                            }
                        }
                    } else {
                        // VFB inactive, VRAM back page mode - write to VRAM back page
                        unsigned int vram_offset1 = offset + _page_offset[_back_page];
                        unsigned int vram_offset2 = offset2 + _page_offset[_back_page];

                        for (plane = 0; plane < 4; plane++) {
                            unsigned char byte_val1, byte_val2;

                            // read current bytes
                            outp(GC_INDEX, READ_MAP);
                            outp(GC_DATA, plane);
                            byte_val1 = _vram[vram_offset1];

                            // modify bits for first pixel
                            if ((color1 >> plane) & 1) {
                                byte_val1 |= (1 << bit_pos1);
                            } else {
                                byte_val1 &= ~(1 << bit_pos1);
                            }

                            // check if both pixels are in the same byte
                            if (offset == offset2) {
                                // modify bits for second pixel in the same byte
                                if ((color2 >> plane) & 1) {
                                    byte_val1 |= (1 << bit_pos2);
                                } else {
                                    byte_val1 &= ~(1 << bit_pos2);
                                }

                                // write back the single modified byte
                                outp(SC_INDEX, MAP_MASK);
                                outp(SC_DATA, 1 << plane);
                                _vram[vram_offset1] = byte_val1;
                            } else {
                                byte_val2 = _vram[vram_offset2];

                                // modify bits for second pixel
                                if ((color2 >> plane) & 1) {
                                    byte_val2 |= (1 << bit_pos2);
                                } else {
                                    byte_val2 &= ~(1 << bit_pos2);
                                }

                                // write back both bytes
                                outp(SC_INDEX, MAP_MASK);
                                outp(SC_DATA, 1 << plane);
                                _vram[vram_offset1] = byte_val1;
                                _vram[vram_offset2] = byte_val2;
                            }
                        }
                    }
                }
            }
        } else {
            // pixel-by-pixel for unaligned cases

            for (y = 0; y < transfer_height; y++) {
                dst_y = dst_rect->min_y + y;
                src_y = src_rect->min_y + y;

                for (x = 0; x < transfer_width; x++) {
                    src_offset = (unsigned long)src_y * src_row_stride + ((src_rect->min_x + x) >> 1);

                    if ((src_rect->min_x + x) & 1) {
                        pixel = pixels[src_offset] & 0x0F;
                    } else {
                        pixel = (pixels[src_offset] >> 4) & 0x0F;
                    }

                    ega_set_pixel(dst_rect->min_x + x, dst_y, pixel);
                }
            }
        }
    }
}

void ega_set_vsync_state(int state) {
    _vsync_state = state;
}

void ega_set_read_plane(unsigned int plane) {
    // validate plane index (0-3)
    if (plane > 3) {
        return;
    }

    // set the graphics controller read map select register to select the plane to read from
    // value 0 = plane 0, value 1 = plane 1, value 2 = plane 2, value 3 = plane 3
    outp(GC_INDEX, READ_MAP);
    outp(GC_DATA, plane);
}

void ega_set_write_plane(unsigned int plane) {
    // validate plane index (0-3)
    if (plane > 3) {
        return;
    }

    // set the sequencer map mask register to enable writing to the specified plane
    // bit 0 = plane 0, bit 1 = plane 1, bit 2 = plane 2, bit 3 = plane 3
    outp(SC_INDEX, MAP_MASK);
    outp(SC_DATA, 1 << plane);
}

int ega_set_screen_coordinates(int x, int y) {
    int max_x, max_y;

    // maximum screen positions based on VFB dimensions
    max_x = (_vfb_width > GFX_SCREEN_WIDTH) ? _vfb_width - GFX_SCREEN_WIDTH : 0;
    max_y = (_vfb_height > GFX_SCREEN_HEIGHT) ? _vfb_height - GFX_SCREEN_HEIGHT : 0;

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

void ega_shift_screen() {
    unsigned int new_start_address, bytes_per_line;
    unsigned long byte_addr;
    int coarse_x, fine_x;

    // get bytes per line based on virtual framebuffer pitch
    bytes_per_line = ega_get_planar_stride_bytes();

    // separate coarse and fine horizontal scrolling
    coarse_x = _scroll_x & ~7; // multiple of 8 pixels (character boundary)
    fine_x = _scroll_x & 7;    // 0-7 pixel remainder

    // byte-based addressing where each byte encodes 8 pixels
    byte_addr = (unsigned long)_page_offset[_screen_page];
    byte_addr += (unsigned long)(_scroll_y * bytes_per_line);
    byte_addr += (unsigned long)(coarse_x >> 3); // convert pixels to bytes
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
    inp(STATUS);                  // reset AC flip-flop
    outp(AC_INDEX, AC_PEL_PANNING | 0x20); // select register 0x13 and keep video enabled
    outp(AC_INDEX, fine_x);                // EGA uses direct 0-7 values
}
