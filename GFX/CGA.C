#include <dos.h>    // int86, inp, outp
#include <alloc.h>  // farmalloc, farfree
#include <string.h> // memset
#include <mem.h>    // _fmemcpy

#include "cmn.h"
#include "cga.h"

#define WIDTH 320
#define HEIGHT 200

// hardware ports
#define STATUS 0x3DA		// status register - vertical retrace detection
#define MODE_CTRL 0x3D8		// mode control register - graphics mode settings
#define COLOR_CTRL 0x3D9	// color control register - palette selection

// back buffer for double buffering
// must match CGA's interleaved memory layout exactly
// even lines: 8000 bytes + gap: 192 bytes
// odd lines: 8000 bytes + gap: 192 bytes
static unsigned char *_back_buffer = NULL;

// CGA video memory
// video memory located at B800:0000
// total addressable 16KB with interleaved even/odd line layout
static unsigned char far *_vram = (unsigned char far *)0xB8000000L;

// vsync state for controlling vertical retrace synchronization
static int _vsync_state = 1; // default to ON

// cached palette selection for callers that need palette introspection
static unsigned char _is_palette_initialized = 0;
static unsigned int _palette_temperature = CGA_PALETTE_COOL;
static unsigned int _palette_intensity = CGA_PALETTE_BRIGHT;


const unsigned char CGA_PALETTE_COOL_BRIGHT[12] = {
    0, 0, 0,        // 0: black
    0, 255, 255,    // 1: cyan  
    255, 0, 255,    // 2: magenta
    255, 255, 255 // 3: white
};
const unsigned char CGA_PALETTE_COOL_DIM[12] = {
    0, 0, 0,        // 0: black
    0, 170, 170,    // 1: cyan  
    170, 0, 170,    // 2: magenta
    170, 170, 170 // 3: gray
};
const unsigned char CGA_PALETTE_WARM_BRIGHT[12] = {
    0, 0, 0,        // 0: black
    0, 255, 0,      // 1: green
    255, 0, 0,      // 2: red
    255, 255, 85, // 3: yellow
};
const unsigned char CGA_PALETTE_WARM_DIM[12] = {
    0, 0, 0,        // 0: black
    0, 170, 0,      // 1: green
    170, 0, 0,      // 2: red
    170, 85, 0    // 3: brown
};


int cga_initialize(void) {
    // set CGA mode via BIOS interrupt
    union REGS regs;

    if (_back_buffer) {
        free(_back_buffer);
        _back_buffer = NULL;
    }

    regs.h.ah = 0x00; // BIOS video service function 0 (set video mode)
    regs.h.al = 0x04; // set CGA mode 4: 320×200×4 colors, interleaved memory
    int86(0x10, &regs, &regs); // call BIOS interrupt 10h

    // set global screen dimensions
    GFX_SCREEN_WIDTH = WIDTH;
    GFX_SCREEN_HEIGHT = HEIGHT;

    // allocate back buffer
    _back_buffer = (unsigned char *)malloc(CGA_BUFFER_SIZE);
    if (!_back_buffer) {
        LAST_ERROR = "Failed to initialize CGA mode - out of memory";
        GFX_SCREEN_WIDTH = 0;
        GFX_SCREEN_HEIGHT = 0;
        return 0;
    }

    // initialize graphics state
	cga_clear_screen();
	cga_clear_back_buffer(0);
	cga_set_palette(CGA_PALETTE_COOL, CGA_PALETTE_BRIGHT);
    return 1; 
}

void cga_deinitialize(void) {
    // return to text mode via BIOS
    union REGS regs;
	regs.h.ah = 0x00;
	regs.h.al = 0x03; // video mode 3 (80x25 color text mode)
	int86(0x10, &regs, &regs);

    // reset global screen dimensions
    GFX_SCREEN_WIDTH = 0;
    GFX_SCREEN_HEIGHT = 0;

    // free allocated back buffer and reset pointer
	free(_back_buffer);
	_back_buffer = NULL;
}


void cga_set_palette(unsigned int temperature, unsigned int intensity) {
    union REGS regs;

    temperature = temperature ? 1 : 0;
    intensity = intensity ? 1 : 0;

	// set color palette using INT 10h, AH=0Bh, BH=01h
    regs.h.ah = 0x0B; // BIOS palette function
    regs.h.bh = 0x01; // palette selection
    regs.h.bl = temperature; // 0 = red/green/brown, 1 = cyan/magenta/white
    int86(0x10, &regs, &regs);

    // set intensity using INT 10h, AH=0Bh, BH=00h
    regs.h.ah = 0x0B; // BIOS intensity function
    regs.h.bh = 0x00; // intensity selection
	regs.h.bl = intensity ? 0x10 : 0x00; // 0x10=bright, 0x00=dim
	int86(0x10, &regs, &regs);

    _is_palette_initialized = 1;
    _palette_temperature = temperature;
    _palette_intensity = intensity;
}

const unsigned char *cga_get_palette(void) {
    if (!_is_palette_initialized) {
        return CGA_PALETTE_COOL_BRIGHT;
    }

    if (_palette_temperature == CGA_PALETTE_COOL) {
        if (_palette_intensity == CGA_PALETTE_BRIGHT) {
            return CGA_PALETTE_COOL_BRIGHT;
        } else {
            return CGA_PALETTE_COOL_DIM;
        }
    } else {
        if (_palette_intensity == CGA_PALETTE_BRIGHT) {
            return CGA_PALETTE_WARM_BRIGHT;
        } else {
            return CGA_PALETTE_WARM_DIM;
        }
    }
}

void cga_clear_screen(void) {
      _fmemset(_vram, 0, CGA_BUFFER_SIZE);
}

void cga_clear_back_buffer(unsigned char color) {
    // replicate color across all 4 pixel positions in each byte
	unsigned char _color = color & 3;
    // create fill byte with color in all 4 pixel positions
    // byte format: [PP][PP][PP][PP] where P = pixel bits
    // example: color 1 becomes 01010101 binary = 0x55
	unsigned char fill_byte = _color | (_color << 2) |
								(_color << 4) | (_color << 6);
	memset(_back_buffer, fill_byte, CGA_BUFFER_SIZE);
}

unsigned char *cga_get_back_buffer(void) {
    return _back_buffer;
}

void cga_set_back_buffer(const unsigned char *pixels) {
    memcpy(_back_buffer, pixels, CGA_BUFFER_SIZE);
}

void cga_flip_buffers(void) {
    if (_vsync_state) {
        // vsync synchronization for tear-free display updates
        while (inp(STATUS) & 8);      // wait until not in vertical retrace
        while (!(inp(STATUS) & 8));   // wait until vertical retrace starts
    }

    // copy back buffer (16KB) to video memory
    _fmemcpy(_vram, _back_buffer, CGA_BUFFER_SIZE);
}


unsigned char cga_get_pixel(unsigned int x, unsigned int y) {
    unsigned int line_in_bank, byte_in_line, offset, shift;
    unsigned char pixel_byte, pixel_value;

    // CGA interleaved addressing
    line_in_bank = y >> 1; // which line within even/odd bank (÷2)
    byte_in_line = x >> 2; // which byte within line (÷4 pixels)
    offset = (line_in_bank * CGA_SCANLINE_SIZE) + byte_in_line; // base offset
    if (y & 1) offset += CGA_ODD_START; // add 8192 if odd scan line

    // extract pixel from byte (2 bits per pixel)
    shift = 6 - ((x & 3) << 1); // bit shift: 6,4,2,0 for pixels 0,1,2,3
    pixel_byte = _back_buffer[offset];
    pixel_value = (pixel_byte >> shift) & 3; // extract 2-bit color value

    return pixel_value;
}

void cga_set_pixel(unsigned int x, unsigned int y, unsigned char color_index) {
    unsigned int line_in_bank, byte_in_line, offset, shift, pixel_value;

    // CGA interleaved addressing
	line_in_bank = (y) >> 1; // which line within even/odd bank (÷2) 
	byte_in_line = (x) >> 2; // Which byte within line (÷4 pixels)
	offset = (line_in_bank * CGA_SCANLINE_SIZE) + byte_in_line; // base offset
	if ((y) & 1) offset += CGA_ODD_START; // add 8192 if odd scan line
    // pixel positioning within byte (2 bits per pixel)
	shift = 6 - (((x) & 3) << 1); // bit shift: 6,4,2,0 for pixels 0,1,2,3
	pixel_value = (color_index) & 3; // ensure 2-bit color value (0-3)
    // update pixel with bit masking to preserve other pixels in byte
	_back_buffer[offset] = (_back_buffer[offset] & ~(3 << shift)) |
								(pixel_value << shift);
}

void cga_set_pixel_by_index(unsigned int pixel_index, unsigned char color_index) {
	cga_set_pixel(pixel_index % GFX_SCREEN_WIDTH, pixel_index / GFX_SCREEN_WIDTH, color_index);
} 


void cga_get_region(gfx_region_t *region, const gfx_rectangle_t *src_rect, const gfx_rectangle_t *dst_rect) {
    int x, y, dst_line_size, src_line_in_bank, src_byte_in_line,
        dst_line_in_bank, dst_byte_in_line, src_y, dst_y, src_x, dst_x,
        dst_width, dst_height, transfer_width, transfer_height;
    unsigned int src_offset, dst_offset, src_odd_start;
    unsigned char pixel, src_shift, dst_shift;
    unsigned char huge *pixels;

    pixels = region->pixels;

    // dimensions from input rectangles
    transfer_width = (src_rect->max_x - src_rect->min_x + 1);
    transfer_height = (src_rect->max_y - src_rect->min_y + 1);
    dst_width = dst_rect->max_x - dst_rect->min_x + 1;
    dst_height = dst_rect->max_y - dst_rect->min_y + 1;
    if (dst_width < transfer_width) transfer_width = dst_width;
    if (dst_height < transfer_height) transfer_height = dst_height;

    // fullscreen fast path: store in native CGA interleaved format
    // (even lines at 0-7999, gap at 8000-8191, odd lines at 8192-16191)
    if (GFX_REGION_IS_SCREEN(region) &&
        GFX_RECT_SPANS_SCREEN(src_rect) &&
        GFX_RECT_SPANS_SCREEN(dst_rect)) {
        _fmemcpy(pixels, (const void far *)_back_buffer, CGA_BUFFER_SIZE);
        return;
    }

    // Destination line size in bytes (region->width is full buffer width in pixels).
    // Region buffer is stored in compact interleaved format:
    //  - even lines first (ceil(height/2) lines)
    //  - odd lines second (floor(height/2) lines)
    dst_line_size = (region->width + 3) >> 2; // 4 pixels per byte, rounded up for partial bytes
    {
        unsigned int even_lines = (unsigned int)((region->height + 1) >> 1);
        unsigned int odd_start = GFX_REGION_IS_SCREEN(region)
                               ? CGA_ODD_START
                               : even_lines * dst_line_size;

        if (((src_rect->min_x & 3) == 0) && 
            ((dst_rect->min_x & 3) == 0) && 
            ((transfer_width & 3) == 0)) {
            // byte-aligned copy

            for (y = 0; y < transfer_height; y++) {
                src_y = src_rect->min_y + y;
                dst_y = dst_rect->min_y + y;

                // source offset in interleaved format
                src_line_in_bank = src_y >> 1;
                src_byte_in_line = src_rect->min_x >> 2;
                src_offset = (src_line_in_bank * CGA_SCANLINE_SIZE) + src_byte_in_line;
                if (src_y & 1) src_offset += CGA_ODD_START;

                // destination offset in compact interleaved format
                dst_line_in_bank = dst_y >> 1;
                dst_byte_in_line = dst_rect->min_x >> 2;
                dst_offset = (dst_line_in_bank * dst_line_size) + dst_byte_in_line;
                if (dst_y & 1) dst_offset += odd_start;

                // copy whole bytes
                _fmemcpy(pixels + dst_offset,
                         (const void far *)(_back_buffer + src_offset),
                         transfer_width >> 2);
            }
        } else {
            // pixel-by-pixel for unaligned cases

            for (y = 0; y < transfer_height; y++) {
                src_y = src_rect->min_y + y;
                dst_y = dst_rect->min_y + y;

                for (x = 0; x < transfer_width; x++) {
                    src_x = src_rect->min_x + x;
                    dst_x = dst_rect->min_x + x;

                    // get pixel from source using CGA interleaved format
                    src_line_in_bank = src_y >> 1;
                    src_byte_in_line = src_x >> 2;
                    src_offset = (src_line_in_bank * CGA_SCANLINE_SIZE) + src_byte_in_line;
                    if (src_y & 1) src_offset += CGA_ODD_START;
                    src_shift = 6 - ((src_x & 3) << 1);
                    pixel = (_back_buffer[src_offset] >> src_shift) & 3;

                    // set pixel in destination using compact interleaved format
                    dst_line_in_bank = dst_y >> 1;
                    dst_byte_in_line = dst_x >> 2;
                    dst_offset = (dst_line_in_bank * dst_line_size) + dst_byte_in_line;
                    if (dst_y & 1) dst_offset += odd_start;
                    dst_shift = 6 - ((dst_x & 3) << 1);
                    pixels[dst_offset] = (pixels[dst_offset] & ~(3 << dst_shift)) |
                                            (pixel << dst_shift);
                }
            }
        }
    }
}

void cga_set_region(const gfx_region_t *region, const gfx_rectangle_t *src_rect, const gfx_rectangle_t *dst_rect) {
    int x, y, dst_y, src_y, src_x, dst_x, src_line_size, src_line_in_bank,
            src_byte_in_line, dst_line_in_bank, dst_byte_in_line,
            dst_width, dst_height, transfer_width, transfer_height;
    unsigned int src_offset, dst_offset, src_odd_start;
    unsigned char pixel, src_shift, dst_shift;
    const unsigned char huge *pixels;

    // fullscreen fast path: data is in native CGA interleaved format
    // (even lines at 0-7999, gap at 8000-8191, odd lines at 8192-16191)
    if (GFX_REGION_IS_SCREEN(region) &&
        GFX_RECT_SPANS_SCREEN(src_rect) &&
        GFX_RECT_SPANS_SCREEN(dst_rect) &&
        !region->spans) {
        _fmemcpy((void far *)_back_buffer, region->pixels, CGA_BUFFER_SIZE);
        return;
    }

    if (region->spans) { // compressed transparent data
        unsigned int line_idx, span_idx, pixel_idx, dst_line_start_x, skip;
        int copy_start, copy_count;
        gfx_span_line_t *line;
        gfx_span_header_t *header;
        gfx_span_collection_t *spans = (gfx_span_collection_t *)region->spans;

        if (spans->is_column_major) return; // wrong format for CGA

        // dimensions from input rectangles
        transfer_width = (src_rect->max_x - src_rect->min_x + 1);
        transfer_height = (src_rect->max_y - src_rect->min_y + 1);
        dst_width = dst_rect->max_x - dst_rect->min_x + 1;
        dst_height = dst_rect->max_y - dst_rect->min_y + 1;
        if (dst_width < transfer_width) transfer_width = dst_width;
        if (dst_height < transfer_height) transfer_height = dst_height;

        // process each visible row
        for (y = 0; y < transfer_height; y++) {
            // determine which source row to use
            line_idx = src_rect->min_y + y;
            if (line_idx >= spans->line_count) continue;

            line = &spans->lines[line_idx];
            if (line->num_spans == 0) continue;

            // destination row info
            dst_y = dst_rect->min_y + y;
            dst_line_start_x = dst_rect->min_x;

            // draw all spans in this row
            pixel_idx = 0;
            for (span_idx = 0; span_idx < line->num_spans; span_idx++) {
                header = &line->headers[span_idx];

                // clipped span bounds
                copy_start = header->start_offset;
                copy_count = (int)header->pixel_count;
                skip = 0; // reset per span

                // clip to rectangle bounds
                if (copy_start < src_rect->min_x) {
                    skip = src_rect->min_x - copy_start;
                    copy_count -= (int)skip;
                    copy_start = src_rect->min_x;
                }

                if (copy_start + copy_count > src_rect->min_x + transfer_width) {
                    copy_count = src_rect->min_x + transfer_width - copy_start;
                }

                // skip if span is outside clipped area
                if (copy_count <= 0) {
                    pixel_idx += header->pixel_count;
                    continue;
                }

                // copy span pixels
                dst_x = dst_line_start_x + (copy_start - src_rect->min_x);

                // copy pixel by pixel due to the interleaved format
                for (x = 0; x < copy_count; x++) {
                    pixel = line->pixel_data[pixel_idx + skip + x];

                    // destination offset in interleaved format
                    dst_line_in_bank = dst_y >> 1;
                    dst_byte_in_line = (dst_x + x) >> 2;
                    dst_offset = (dst_line_in_bank * CGA_SCANLINE_SIZE) + dst_byte_in_line;
                    if (dst_y & 1) dst_offset += CGA_ODD_START;
                    dst_shift = 6 - (((dst_x + x) & 3) << 1);

                    _back_buffer[dst_offset] = (_back_buffer[dst_offset] & ~(3 << dst_shift)) |
                                                (pixel << dst_shift);
                }

                // advance past the original span exactly once, including clipped pixels
                pixel_idx += header->pixel_count;
            }
        }
        return;
    }

    pixels = region->pixels;

    // dimensions from input rectangles
    transfer_width = (src_rect->max_x - src_rect->min_x + 1);
    transfer_height = (src_rect->max_y - src_rect->min_y + 1);
    dst_width = dst_rect->max_x - dst_rect->min_x + 1;
    dst_height = dst_rect->max_y - dst_rect->min_y + 1;
    if (dst_width < transfer_width) transfer_width = dst_width;
    if (dst_height < transfer_height) transfer_height = dst_height;

    // source line size in bytes (region->width is full buffer width in pixels)
    src_line_size = (region->width + 3) >> 2; // 4 pixels per byte, rounded up for partial bytes
    src_odd_start = GFX_REGION_IS_SCREEN(region)
                  ? CGA_ODD_START
                  : ((region->height + 1) >> 1) * src_line_size;

        // byte-aligned copy with loop unrolling
        if (((dst_rect->min_x & 3) == 0) && // screen position x alignment
        ((src_rect->min_x & 3) == 0) && // input region x position alignment
        ((transfer_width & 3) == 0)) {
        unsigned int bytes_per_row = transfer_width >> 2;
        unsigned int src_offsets[4], dst_offsets[4];
        int row;

        // process 4 rows at a time for better pipeline utilization
        for (y = 0; y < (transfer_height & ~3); y += 4) {
            // offsets for 4 consecutive rows
            for (row = 0; row < 4; row++) {
                dst_y = dst_rect->min_y + y + row;
                src_y = src_rect->min_y + y + row;

                // input region offset
                src_line_in_bank = src_y >> 1;
                src_byte_in_line = src_rect->min_x >> 2;
                src_offsets[row] = (src_line_in_bank * src_line_size) + src_byte_in_line;
                if (src_y & 1) src_offsets[row] += src_odd_start;

                // screen offset
                dst_line_in_bank = dst_y >> 1;
                dst_byte_in_line = dst_rect->min_x >> 2;
                dst_offsets[row] = (dst_line_in_bank * CGA_SCANLINE_SIZE) + dst_byte_in_line;
                if (dst_y & 1) dst_offsets[row] += CGA_ODD_START;
            }

            // batch memory operations for better throughput
            _fmemcpy((void far *)(_back_buffer + dst_offsets[0]),
                     pixels + src_offsets[0], bytes_per_row);
            _fmemcpy((void far *)(_back_buffer + dst_offsets[1]),
                     pixels + src_offsets[1], bytes_per_row);
            _fmemcpy((void far *)(_back_buffer + dst_offsets[2]),
                     pixels + src_offsets[2], bytes_per_row);
            _fmemcpy((void far *)(_back_buffer + dst_offsets[3]),
                     pixels + src_offsets[3], bytes_per_row);
        }

        // handle remaining rows (0-3)
        for (; y < transfer_height; y++) {
            dst_y = dst_rect->min_y + y;
            src_y = src_rect->min_y + y;

            src_line_in_bank = src_y >> 1;
            src_byte_in_line = src_rect->min_x >> 2;
            src_offset = (src_line_in_bank * src_line_size) + src_byte_in_line;
            if (src_y & 1) src_offset += src_odd_start;

            dst_line_in_bank = dst_y >> 1;
            dst_byte_in_line = dst_rect->min_x >> 2;
            dst_offset = (dst_line_in_bank * CGA_SCANLINE_SIZE) + dst_byte_in_line;
            if (dst_y & 1) dst_offset += CGA_ODD_START;

            _fmemcpy((void far *)(_back_buffer + dst_offset),
                     pixels + src_offset, bytes_per_row);
        }
    } else if (((dst_rect->min_x & 1) == 0) &&
               ((src_rect->min_x & 1) == 0) &&
               ((transfer_width & 1) == 0)) {
        // 2-pixel aligned path (half-byte aligned)

        // process 2 pixels at a time (nibble-aligned)
        unsigned char two_pixels;

        for (y = 0; y < transfer_height; y++) {
            dst_y = dst_rect->min_y + y;
            src_y = src_rect->min_y + y;

            // process 2 pixels (4 bits) at a time
            for (x = 0; x < transfer_width; x += 2) {
                src_x = src_rect->min_x + x; // source in input region
                dst_x = dst_rect->min_x + x; // destination on screen

                // get 2 source pixels
                src_line_in_bank = src_y >> 1;
                src_byte_in_line = src_x >> 2;
                src_offset = (src_line_in_bank * src_line_size) + src_byte_in_line;
                if (src_y & 1) src_offset += src_odd_start;

                if (src_x & 2) {
                    // pixels are in low nibble
                    two_pixels = pixels[src_offset] & 0x0F;
                } else {
                    // pixels are in high nibble
                    two_pixels = (pixels[src_offset] >> 4) & 0x0F;
                }

                // set 2 destination pixels
                dst_line_in_bank = dst_y >> 1;
                dst_byte_in_line = dst_x >> 2;
                dst_offset = (dst_line_in_bank * CGA_SCANLINE_SIZE) + dst_byte_in_line;
                if (dst_y & 1) dst_offset += CGA_ODD_START;

                if (dst_x & 2) {
                    // set low nibble
                    _back_buffer[dst_offset] = (_back_buffer[dst_offset] & 0xF0) | two_pixels;
                } else {
                    // set high nibble
                    _back_buffer[dst_offset] = (_back_buffer[dst_offset] & 0x0F) | (two_pixels << 4);
                }
            }
        }
    } else {
        // unaligned cases with 8-pixel unrolling

        unsigned char pixels_8[8];
        int px;

        for (y = 0; y < transfer_height; y++) {
            dst_y = dst_rect->min_y + y;
            src_y = src_rect->min_y + y;

            // process 8 pixels at a time when possible
            for (x = 0; x < (transfer_width & ~7); x += 8) {
                // extract 8 pixels
                for (px = 0; px < 8; px++) {
                    src_x = src_rect->min_x + x + px;
                    src_line_in_bank = src_y >> 1;
                    src_byte_in_line = src_x >> 2;
                    src_offset = (src_line_in_bank * src_line_size) + src_byte_in_line;
                    if (src_y & 1) src_offset += src_odd_start;
                    src_shift = 6 - ((src_x & 3) << 1);
                    pixels_8[px] = (pixels[src_offset] >> src_shift) & 3;
                }

                // write 8 pixels
                for (px = 0; px < 8; px++) {
                    dst_x = dst_rect->min_x + x + px;
                    dst_line_in_bank = dst_y >> 1;
                    dst_byte_in_line = dst_x >> 2;
                    dst_offset = (dst_line_in_bank * CGA_SCANLINE_SIZE) + dst_byte_in_line;
                    if (dst_y & 1) dst_offset += CGA_ODD_START;
                    dst_shift = 6 - ((dst_x & 3) << 1);
                    _back_buffer[dst_offset] = (_back_buffer[dst_offset] & ~(3 << dst_shift)) |
                                                (pixels_8[px] << dst_shift);
                }
            }

            // handle remaining pixels (0-7)
            for (; x < transfer_width; x++) {
                src_x = src_rect->min_x + x;
                dst_x = dst_rect->min_x + x;

                src_line_in_bank = src_y >> 1;
                src_byte_in_line = src_x >> 2;
                src_offset = (src_line_in_bank * src_line_size) + src_byte_in_line;
                if (src_y & 1) src_offset += src_odd_start;
                src_shift = 6 - ((src_x & 3) << 1);
                pixel = (pixels[src_offset] >> src_shift) & 3;

                dst_line_in_bank = dst_y >> 1;
                dst_byte_in_line = dst_x >> 2;
                dst_offset = (dst_line_in_bank * CGA_SCANLINE_SIZE) + dst_byte_in_line;
                if (dst_y & 1) dst_offset += CGA_ODD_START;
                dst_shift = 6 - ((dst_x & 3) << 1);
                _back_buffer[dst_offset] = (_back_buffer[dst_offset] & ~(3 << dst_shift)) |
                                            (pixel << dst_shift);
            }
        }
    }
}

void cga_set_vsync_state(int state) {
    _vsync_state = state;
}
