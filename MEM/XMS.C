#include <stdio.h>
#include <string.h>

#include "cmn.h"
#include "xms.h"

static xms_driver_info_t _xms_driver_state = {0};

// handles for leak detection
typedef struct {
    unsigned int handle;
    unsigned long size_kb;
    int allocated;
} xms_tracked_handle_t;
static xms_tracked_handle_t _xms_tracked_handles[XMS_MAX_HANDLES];

static int _xms_handle_count = 0;
static char _xms_error_buffer[128];

static const char *_xms_get_error_string(unsigned char error_code) {
    switch (error_code) {
        case 0x00: return "Success";
        case 0x80: return "Function not implemented";
        case 0x81: return "VDISK device detected";
        case 0x82: return "A20 line error";
        case 0x8E: return "General driver error";
        case 0x8F: return "Unrecoverable driver error";
        case 0x90: return "HMA does not exist";
        case 0x91: return "HMA already in use";
        case 0x92: return "Invalid parameter (DX < 2)";
        case 0x93: return "HMA not allocated";
        case 0x94: return "A20 line still enabled";
        case 0xA0: return "All extended memory allocated";
        case 0xA1: return "All handles in use";
        case 0xA2: return "Invalid handle";
        case 0xA3: return "Invalid source handle";
        case 0xA4: return "Invalid source offset";
        case 0xA5: return "Invalid destination handle";
        case 0xA6: return "Invalid destination offset";
        case 0xA7: return "Invalid length";
        case 0xA8: return "Invalid overlap";
        case 0xA9: return "Parity error";
        case 0xAA: return "Block not locked";
        case 0xAB: return "Block is locked";
        case 0xAC: return "Lock count overflow";
        case 0xAD: return "Lock failed";
        default: return "Unknown error";
    }
}

static const char *_xms_format_error_from_code(const char *operation, unsigned char error_code) {
    sprintf(_xms_error_buffer, "%s: 0x%02X (%s)",
            operation, error_code, _xms_get_error_string(error_code));
    return _xms_error_buffer;
}

static const char *_xms_format_allocation_capacity_error(unsigned long requested_kb,
                                                         unsigned long available_kb) {
    sprintf(_xms_error_buffer,
            "XMS allocation failed: requested %lu KB, largest free block is %lu KB",
            requested_kb, available_kb);
    return _xms_error_buffer;
}

static const char *_xms_format_copy_length_error(unsigned long length) {
    sprintf(_xms_error_buffer,
            "XMS copy failed: invalid length %lu (must be between 1 and 65536 bytes)",
            length);
    return _xms_error_buffer;
}

// add handle to tracking table for resource management
// linear search acceptable for small handle counts
// returns 1 on success, 0 if the tracking table is full
static int _xms_track_handle(unsigned int handle, unsigned long size_kb) {
    int i;

    // Find free slot in handle table 
    for (i = 0; i < XMS_MAX_HANDLES; i++) {
        if (!_xms_tracked_handles[i].allocated) {
            _xms_tracked_handles[i].handle = handle;
            _xms_tracked_handles[i].size_kb = size_kb;
            _xms_tracked_handles[i].allocated = 1;
            _xms_handle_count++;
            return 1;
        }
    }
    return 0;
}

// remove handle from tracking table
static void _xms_untrack_handle(unsigned int handle) {
    int i;

    for (i = 0; i < XMS_MAX_HANDLES; i++) {
        if (_xms_tracked_handles[i].allocated && _xms_tracked_handles[i].handle == handle) {
            _xms_tracked_handles[i].allocated = 0;
            _xms_handle_count--;
            break;
        }
    }
}


int xms_initialize(void) {
    union REGS regs;
    struct SREGS sregs;
    int i;

    // already initialized: keep live allocation tracking intact so a
    // reinitialize cannot orphan tracked handles
    if (_xms_driver_state.driver_present) {
        return 1;
    }

    // clear driver state
    memset(&_xms_driver_state, 0, sizeof(_xms_driver_state));

    // clear handle tracking table 
    for (i = 0; i < XMS_MAX_HANDLES; i++) {
        _xms_tracked_handles[i].allocated = 0;
    }
    _xms_handle_count = 0;

    // check if XMS driver is installed 
    // uses DOS multiplex interrupt 2Fh
    regs.x.ax = XMS_INSTALL_CHECK; // AX = 4300h 
    int86(0x2F, &regs, &regs);

    if (regs.h.al != XMS_DRIVER_SIGNATURE) {  // AL should be 80h 
        LAST_ERROR = "XMS driver not found. Ensure HIMEM.SYS is loaded in CONFIG.SYS";
        return 0;
    }

    // get XMS driver entry point 
    // this gives us the address to call for XMS functions 
    regs.x.ax = XMS_GET_ENTRY_POINT; // AX = 4310h 
    segread(&sregs);
    int86x(0x2F, &regs, &regs, &sregs);

    // extract entry point from ES:BX 
    _xms_driver_state.entry_point = MK_FP(sregs.es, regs.x.bx);
    _xms_driver_state.driver_present = 1;

    printf("XMS driver found at %04X:%04X\n", sregs.es, regs.x.bx);

    // get XMS version and capabilities 
    if (xms_get_version(&_xms_driver_state.version, &_xms_driver_state.driver_revision,
                       &_xms_driver_state.hma_exists)) {
        printf("XMS version: %d.%02d, Driver revision: %d, HMA: %s\n",
               (_xms_driver_state.version >> 8) & 0xFF,
               _xms_driver_state.version & 0xFF,
               _xms_driver_state.driver_revision,
               _xms_driver_state.hma_exists ? "Available" : "not available");
    }

    // query initial memory status
    if (!xms_query_memory(&_xms_driver_state.total_free_kb,
                          &_xms_driver_state.largest_free_block_kb)) {
        memset(&_xms_driver_state, 0, sizeof(_xms_driver_state));
        return 0;
    }
    printf("XMS Memory: %lu KB total free, %lu KB largest free block\n",
           _xms_driver_state.total_free_kb,
           _xms_driver_state.largest_free_block_kb);

    return 1;
}

void xms_deinitialize(void) {
    int i, temp_result;
    unsigned int handle;
    unsigned long size_kb;
    unsigned char lock_count, temp_error;

    printf("Deinitialize XMS system...\n");

    // Free all tracked handles to prevent memory leaks.
    // Locked blocks cannot be freed by the XMS driver, so report them
    // accurately instead of printing a misleading successful cleanup message.
    for (i = 0; i < XMS_MAX_HANDLES; i++) {
        if (_xms_tracked_handles[i].allocated) {
            handle = _xms_tracked_handles[i].handle;
            size_kb = _xms_tracked_handles[i].size_kb;

            temp_result = 0;
            lock_count = 0;
            asm {
                push ds
                mov ah, 0x0E            // XMS function 0Eh - get handle info
                mov dx, handle
                call dword ptr _xms_driver_state.entry_point
                mov temp_result, ax
                mov lock_count, bh      // BH = lock count
                mov temp_error, bl
                pop ds
            }

            if (temp_result == 0) {
                printf("Could not query leaked XMS handle %d (%lu KB): %s\n",
                       handle,
                       size_kb,
                       _xms_format_error_from_code("XMS get handle info failed", temp_error));
            } else if (lock_count > 0) {
                // XMS blocks outlive the program in DOS, so a locked leak is
                // permanent; force-unlock before freeing
                printf("Leaked XMS handle %d (%lu KB) is still locked (%u); unlocking\n",
                       handle, size_kb, (unsigned int)lock_count);
                while (lock_count > 0 && xms_unlock_block(handle)) {
                    lock_count--;
                }
            }

            if (xms_free_block(handle)) {
                printf("Freed leaked XMS handle %d (%lu KB)\n",
                       handle,
                       size_kb);
            } else {
                printf("Failed to free leaked XMS handle %d (%lu KB): %s\n",
                       handle,
                       size_kb,
                       get_last_error());
            }
        }
    }

    // clear driver state 
    memset(&_xms_driver_state, 0, sizeof(_xms_driver_state));
    _xms_handle_count = 0;

}

int xms_get_version(unsigned int *version, unsigned int *revision, int *hma_exists) {
    unsigned int temp_version = 0;
    unsigned int temp_revision = 0;
    unsigned int temp_hma = 0;

    if (!_xms_driver_state.driver_present) {
        LAST_ERROR = "XMS driver not initialized";
        return 0;
    }

    asm {
        push ds
        push ax
        push bx
        push dx

        mov ah, 0x00                // XMS function 00h
        call dword ptr _xms_driver_state.entry_point

        mov temp_version, ax        // version in BCD format
        mov temp_revision, bx       // driver revision
        mov temp_hma, dx            // DX = 1 if HMA exists

        pop dx
        pop bx
        pop ax
        pop ds
    }

    if (version) *version = temp_version;
    if (revision) *revision = temp_revision;
    if (hma_exists) *hma_exists = (temp_hma != 0);

    return 1;
}

int xms_query_memory(unsigned long *total_free_kb, unsigned long *largest_free_block_kb) {
    unsigned int temp_largest_free_block = 0; // AX = largest free block in KB
    unsigned int temp_total_free = 0;         // DX = total free memory in KB
    unsigned char temp_error = 0;

    if (!_xms_driver_state.driver_present) {
        LAST_ERROR = "XMS driver not initialized";
        return 0;
    }

    // call XMS driver - results returned in DX and AX 
    asm {
        push ds
        push es
        push ax
        push bx
        push dx

        xor bx, bx
        mov ah, 0x08                // XMS function 08h
        call dword ptr _xms_driver_state.entry_point

        mov temp_largest_free_block, ax    // AX = largest free block in KB
        mov temp_total_free, dx            // DX = total free memory in KB
        mov temp_error, bl                  // BL = 80h/81h on query failure

        pop dx
        pop bx
        pop ax
        pop es
        pop ds
    }

    if (temp_error == 0x80 || temp_error == 0x81) {
        LAST_ERROR = _xms_format_error_from_code("XMS memory query failed", temp_error);
        return 0;
    }

    // update cached values
    _xms_driver_state.total_free_kb = (unsigned long)temp_total_free;
    _xms_driver_state.largest_free_block_kb = (unsigned long)temp_largest_free_block;

    // store results through pointers
    if (total_free_kb) *total_free_kb = _xms_driver_state.total_free_kb;
    if (largest_free_block_kb) {
        *largest_free_block_kb = _xms_driver_state.largest_free_block_kb;
    }

    return 1;
}

unsigned int xms_allocate_block(unsigned long size_kb) {
    unsigned int handle;
    unsigned int temp_result;
    unsigned char temp_error;

    if (!_xms_driver_state.driver_present) {
        LAST_ERROR = "XMS allocation failed: driver not initialized";
        return XMS_HANDLE_INVALID;
    }

    if (size_kb == 0) {
        LAST_ERROR = "XMS allocation failed: size_kb must be > 0";
        return XMS_HANDLE_INVALID;
    }

    if (_xms_handle_count >= XMS_MAX_HANDLES) {
        LAST_ERROR = "XMS allocation failed: local tracking table full";
        return XMS_HANDLE_INVALID;
    }

    // XMS allocate takes size in DX (16-bit KB units)
    if (size_kb > 65535UL) {
        LAST_ERROR = "XMS allocation failed: size_kb must be <= 65535";
        return XMS_HANDLE_INVALID;
    }

    // check if enough memory available 
    if (!xms_query_memory(&_xms_driver_state.total_free_kb,
                          &_xms_driver_state.largest_free_block_kb)) {
        return XMS_HANDLE_INVALID;
    }
    if (size_kb > _xms_driver_state.largest_free_block_kb) {
        LAST_ERROR = _xms_format_allocation_capacity_error(
            size_kb, _xms_driver_state.largest_free_block_kb);
        return XMS_HANDLE_INVALID;
    }

    // call XMS driver to allocate
    asm {
        push ds
        push es
        push si
        push di
        push ax
        push bx
        push cx
        push dx

        mov ah, 0x09                // XMS function 09h
        mov dx, word ptr size_kb    // DX = size in KB (16-bit)
        call dword ptr _xms_driver_state.entry_point

        mov temp_result, ax         // AX = success (1) / fail (0)
        mov handle, dx              // DX = handle on success
        mov temp_error, bl          // BL = error on failure

        pop dx
        pop cx
        pop bx
        pop ax
        pop di
        pop si
        pop es
        pop ds
    }

    if (temp_result == 0) { // AX = 0 means error 
        LAST_ERROR = _xms_format_error_from_code("XMS allocation failed", temp_error);
        return XMS_HANDLE_INVALID;
    }

    // track handle for resource management 
    if (!_xms_track_handle(handle, size_kb)) {
        xms_free_block(handle);
        LAST_ERROR = "XMS allocation failed: local tracking table full";
        return XMS_HANDLE_INVALID;
    }

    printf("XMS allocated: %lu KB, handle %d\n", size_kb, handle);
    return handle;
}

int xms_free_block(unsigned int handle) {
    unsigned int temp_result;
    unsigned char temp_error;

    if (!_xms_driver_state.driver_present) {
        LAST_ERROR = "XMS free failed: driver not initialized";
        return 0;
    }

    if (handle == XMS_HANDLE_INVALID) {
        LAST_ERROR = "XMS free failed: invalid handle";
        return 0;
    }

    asm {
        push ds
        mov ah, 0x0A                // XMS function 0Ah 
        mov dx, handle              // DX = handle to free 
        call dword ptr _xms_driver_state.entry_point
        mov temp_result, ax         // AX = success (1) or failure (0)
        mov temp_error, bl          // BL = error code 
        pop ds
    }

    if (temp_result == 0) {
        LAST_ERROR = _xms_format_error_from_code("XMS free failed", temp_error);
        return 0;
    }

    // remove from tracking table 
    _xms_untrack_handle(handle);

    printf("XMS freed: handle %d\n", handle);
    return 1;
}

static xms_move_struct_t xms_static_move_params;

int xms_copy_to_xms(unsigned int handle, unsigned long xms_offset,
                          void far *conv_ptr, unsigned long length) {
    unsigned int temp_result;
    unsigned char temp_error;
    unsigned int seg, off;
    unsigned long linear_addr;

    if (!_xms_driver_state.driver_present) {
        LAST_ERROR = "XMS copy: driver not initialized";
        return 0;
    }

    if (handle == XMS_HANDLE_INVALID) {
        LAST_ERROR = "XMS copy: Invalid destination handle";
        return 0;
    }

    if (!conv_ptr) {
        LAST_ERROR = "XMS copy: Invalid source buffer";
        return 0;
    }

    // validate length
    if (length == 0 || length > 65536UL) {
        LAST_ERROR = _xms_format_copy_length_error(length);
        return 0;
    }

    // XMS move requires an even length (spec requirement)
    if (length & 1) {
        LAST_ERROR = "XMS copy: length must be even";
        return 0;
    }

    // calculate linear address
    seg = FP_SEG(conv_ptr);
    off = FP_OFF(conv_ptr);

    // check for segment wrap-around
    if (off + length > 65536UL) {
        LAST_ERROR = "XMS copy: Buffer spans segment boundary";
        return 0;
    }

    // XMS expects real-mode segment:offset packed into a dword (segment in high word)
    linear_addr = ((unsigned long)seg << 16) | off;

//    printf("XMS copy: %lu bytes, conv=%04X:%04X (seg:off=%08lX), xms=handle %d+%lu\n",
//           length, seg, off, linear_addr, handle, xms_offset);

    // set up static container - guaranteed to be in data segment
    xms_static_move_params.length = length;
    xms_static_move_params.source_handle = 0;           // conventional memory
    xms_static_move_params.source_offset = linear_addr;
    xms_static_move_params.dest_handle = handle;
    xms_static_move_params.dest_offset = xms_offset;

    // simplified assembly call with maximum safety
    asm {
        push ds
        push es
        push si
        push di
        push ax
        push bx
        push cx
        push dx

        // get data segment where static container resides
        mov ax, seg xms_static_move_params
        mov ds, ax
        mov si, offset xms_static_move_params

        mov ah, 0x0B                        // XMS function 0Bh
        call dword ptr _xms_driver_state.entry_point

        mov temp_result, ax
        mov temp_error, bl

        pop dx
        pop cx
        pop bx
        pop ax
        pop di
        pop si
        pop es
        pop ds
    }

    if (temp_result == 0) {
        LAST_ERROR = _xms_format_error_from_code("XMS copy to XMS failed",
                                                 temp_error);
        return 0;
    }
    return 1;
}

int xms_copy_from_xms(unsigned int handle, unsigned long xms_offset,
                      void far *conv_ptr, unsigned long length) {
    unsigned int seg, off;
    unsigned long linear_addr;
    unsigned int temp_result;
    unsigned char temp_error;

    if (!_xms_driver_state.driver_present) {
        LAST_ERROR = "XMS copy: driver not initialized";
        return 0;
    }

    if (handle == XMS_HANDLE_INVALID) {
        LAST_ERROR = "XMS copy: Invalid source handle";
        return 0;
    }

    if (!conv_ptr) {
        LAST_ERROR = "XMS copy: Invalid destination buffer";
        return 0;
    }

    // validate length and buffer placement
    if (length == 0 || length > 65536UL) {
        LAST_ERROR = _xms_format_copy_length_error(length);
        return 0;
    }

    // XMS move requires an even length (spec requirement)
    if (length & 1) {
        LAST_ERROR = "XMS copy: length must be even";
        return 0;
    }

    seg = FP_SEG(conv_ptr);
    off = FP_OFF(conv_ptr);

    if (off + length > 65536UL) {
        LAST_ERROR = "XMS copy: Buffer spans segment boundary";
        return 0;
    }

    // XMS expects real-mode segment:offset packed into a dword (segment in high word)
    linear_addr = ((unsigned long)seg << 16) | off;

    // reuse static container in data segment for safe DS usage
    xms_static_move_params.length = length;
    xms_static_move_params.source_handle = handle;
    xms_static_move_params.source_offset = xms_offset;
    xms_static_move_params.dest_handle = XMS_CONVENTIONAL_MEMORY;
    xms_static_move_params.dest_offset = linear_addr;

    asm {
        push ds
        push es
        push si
        push di
        push ax
        push bx
        push cx
        push dx

        mov ax, seg xms_static_move_params
        mov ds, ax
        mov si, offset xms_static_move_params

        mov ah, 0x0B                // XMS function 0Bh
        call dword ptr _xms_driver_state.entry_point

        mov temp_result, ax
        mov temp_error, bl

        pop dx
        pop cx
        pop bx
        pop ax
        pop di
        pop si
        pop es
        pop ds
    }

    if (temp_result == 0) {
        LAST_ERROR = _xms_format_error_from_code("XMS copy from XMS failed", temp_error);
        return 0;
    }
    return 1;
}

int xms_copy_xms_to_xms(unsigned int src_handle, unsigned long src_offset,
                        unsigned int dest_handle, unsigned long dest_offset,
                        unsigned long length) {
    unsigned int temp_result;
    unsigned char temp_error;

    if (!_xms_driver_state.driver_present) {
        LAST_ERROR = "XMS copy: driver not initialized";
        return 0;
    }

    if (src_handle == XMS_HANDLE_INVALID) {
        LAST_ERROR = "XMS copy: Invalid source handle";
        return 0;
    }

    if (dest_handle == XMS_HANDLE_INVALID) {
        LAST_ERROR = "XMS copy: Invalid destination handle";
        return 0;
    }

    if (length == 0 || length > 65536UL || (length & 1)) {
        LAST_ERROR = "XMS copy: length must be even and <= 65536 bytes";
        return 0;
    }

    xms_static_move_params.length = length;
    xms_static_move_params.source_handle = src_handle;
    xms_static_move_params.source_offset = src_offset;
    xms_static_move_params.dest_handle = dest_handle;
    xms_static_move_params.dest_offset = dest_offset;

    asm {
        push ds
        push es
        push si
        push di
        push ax
        push bx
        push cx
        push dx

        mov ax, seg xms_static_move_params
        mov ds, ax
        mov si, offset xms_static_move_params

        mov ah, 0x0B                // XMS function 0Bh
        call dword ptr _xms_driver_state.entry_point

        mov temp_result, ax
        mov temp_error, bl

        pop dx
        pop cx
        pop bx
        pop ax
        pop di
        pop si
        pop es
        pop ds
    }

    if (temp_result == 0) {
        LAST_ERROR = _xms_format_error_from_code("XMS copy XMS-to-XMS failed", temp_error);
        return 0;
    }
    return 1;
}

int xms_get_handle_info(unsigned int handle, unsigned long *size_kb,
                        unsigned char *lock_count,
                        unsigned char *free_handle_count) {
    unsigned int temp_result;
    unsigned int temp_size;
    unsigned char temp_lock_count;
    unsigned char temp_free_handles;
    unsigned char temp_error;

    if (!_xms_driver_state.driver_present) {
        LAST_ERROR = "XMS handle query failed: driver not initialized";
        return 0;
    }
    if (handle == XMS_HANDLE_INVALID) {
        LAST_ERROR = "XMS handle query failed: invalid handle";
        return 0;
    }

    asm {
        push ds
        push ax
        push bx
        push dx

        mov ah, 0x0E
        mov dx, handle
        call dword ptr _xms_driver_state.entry_point

        mov temp_result, ax
        mov temp_size, dx
        mov temp_lock_count, bh
        mov temp_free_handles, bl
        mov temp_error, bl

        pop dx
        pop bx
        pop ax
        pop ds
    }

    if (temp_result == 0) {
        LAST_ERROR = _xms_format_error_from_code("XMS handle query failed",
                                                 temp_error);
        return 0;
    }

    if (size_kb) *size_kb = (unsigned long)temp_size;
    if (lock_count) *lock_count = temp_lock_count;
    if (free_handle_count) *free_handle_count = temp_free_handles;
    return 1;
}

int xms_lock_block(unsigned int handle, unsigned long *linear_address) {
    unsigned int temp_result;
    unsigned char temp_error;
    unsigned int temp_low, temp_high;

    if (!_xms_driver_state.driver_present) {
        LAST_ERROR = "XMS lock failed: driver not initialized";
        return 0;
    }

    if (handle == XMS_HANDLE_INVALID) {
        LAST_ERROR = "XMS lock failed: invalid handle";
        return 0;
    }

    if (!linear_address) {
        LAST_ERROR = "XMS lock failed: invalid destination pointer";
        return 0;
    }

    asm {
        push ds
        push es
        push ax
        push bx
        push cx
        push dx

        mov ah, 0x0C                 // XMS function 0Ch
        mov dx, handle
        call dword ptr _xms_driver_state.entry_point

        mov temp_result, ax          // AX = success/fail
        mov temp_low, bx             // BX:DX = linear address
        mov temp_high, dx
        mov temp_error, bl           // BL = error

        pop dx
        pop cx
        pop bx
        pop ax
        pop es
        pop ds
    }

    if (temp_result == 0) {
        LAST_ERROR = _xms_format_error_from_code("XMS lock failed", temp_error);
        return 0;
    }

    *linear_address = ((unsigned long)temp_high << 16) | temp_low;

    printf("XMS block %d locked at linear address %08lX\n",
           handle, *linear_address);
    return 1;
}

int xms_unlock_block(unsigned int handle) {
    unsigned int temp_result;
    unsigned char temp_error;

    if (!_xms_driver_state.driver_present) {
        LAST_ERROR = "XMS unlock failed: driver not initialized";
        return 0;
    }

    if (handle == XMS_HANDLE_INVALID) {
        LAST_ERROR = "XMS unlock failed: invalid handle";
        return 0;
    }

    asm {
        push ds
        push es
        push ax
        push bx
        push cx
        push dx

        mov ah, 0x0D                 // XMS function 0Dh
        mov dx, handle
        call dword ptr _xms_driver_state.entry_point

        mov temp_result, ax
        mov temp_error, bl

        pop dx
        pop cx
        pop bx
        pop ax
        pop es
        pop ds
    }

    if (temp_result == 0) {
        LAST_ERROR = _xms_format_error_from_code("XMS unlock failed", temp_error);
        return 0;
    }
    printf("XMS block %d unlocked\n", handle);
    return 1;
}

int xms_is_driver_present(void) {
    return _xms_driver_state.driver_present;
}

int xms_set_a20_state(int enable) {
    unsigned int result;
    unsigned char error;
    unsigned char func;

    if (!_xms_driver_state.driver_present || !_xms_driver_state.entry_point) {
        LAST_ERROR = "XMS A20 control failed: driver not initialized";
        return 0;
    }

    // XMS function 03h: Global Enable A20
    // XMS function 04h: Global Disable A20
    func = enable ? 0x03 : 0x04;

    asm {
        push ds
        push ax
        push bx
        push dx

        mov ah, func
        call dword ptr _xms_driver_state.entry_point

        mov result, ax
        mov error, bl

        pop dx
        pop bx
        pop ax
        pop ds
    }

    if (result == 0) {
        LAST_ERROR = _xms_format_error_from_code(enable ? "XMS A20 enable failed"
                                                        : "XMS A20 disable failed",
                                                 error);
        return 0;
    }
    return 1;
}

int xms_set_local_a20_state(int enable) {
    unsigned int result;
    unsigned char error;
    unsigned char func;

    if (!_xms_driver_state.driver_present || !_xms_driver_state.entry_point) {
        LAST_ERROR = "XMS local A20 control failed: driver not initialized";
        return 0;
    }

    func = enable ? XMS_LOCAL_ENABLE_A20 : XMS_LOCAL_DISABLE_A20;

    asm {
        push ds
        push ax
        push bx
        push dx

        mov ah, func
        call dword ptr _xms_driver_state.entry_point

        mov result, ax
        mov error, bl

        pop dx
        pop bx
        pop ax
        pop ds
    }

    if (result == 0) {
        LAST_ERROR = _xms_format_error_from_code(
            enable ? "XMS local A20 enable failed"
                   : "XMS local A20 disable failed",
            error);
        return 0;
    }
    return 1;
}

const xms_driver_info_t *xms_get_driver_info(void) {
    if (!_xms_driver_state.driver_present) {
        LAST_ERROR = "XMS driver not initialized";
        return NULL;
    }
    return &_xms_driver_state;
}

void xms_print_memory_status(void) {
    unsigned long total_free_kb, largest_free_block_kb;

    printf("\nXMS status:\n");
    printf("Driver present: %s\n", _xms_driver_state.driver_present ? "Yes" : "No");

    if (_xms_driver_state.driver_present) {
        printf("XMS version: %d.%02d\n",
               (_xms_driver_state.version >> 8) & 0xFF,
               _xms_driver_state.version & 0xFF);
        printf("Driver revision: %d\n", _xms_driver_state.driver_revision);
        printf("HMA available: %s\n", _xms_driver_state.hma_exists ? "Yes" : "No");

        if (xms_query_memory(&total_free_kb, &largest_free_block_kb)) {
            printf("Total free XMS memory: %lu KB (%lu MB)\n",
                   total_free_kb, total_free_kb / 1024);
            printf("Largest free XMS block: %lu KB (%lu MB)\n",
                   largest_free_block_kb, largest_free_block_kb / 1024);
        }

        printf("Tracked handles: %d / %d\n\n", _xms_handle_count, XMS_MAX_HANDLES);
    } else {
        printf("\n");
    }
}
