// extended memory specification (XMS) library for 16-bit DOS mode
//
// Features:
// - XMS 2.0/3.0 specification compliance
// - access to extended memory above 1MB barrier from real mode
// - handle-based memory management (allocate, free, resize)
// - block copy operations between conventional and extended memory
// - automatic handle tracking for leak detection on cleanup
// - human-readable errors via get_last_error()
//
// Architecture:
// In 16-bit real mode, the CPU can only directly address 1MB of memory.
// XMS provides access to memory above 1MB through a software interface.
//
//     memory layout
//   +---------------+ 0x00000
//   | conventional  |  <- directly addressable (640KB usable)
//   +---------------+ 0xA0000
//   | video/ROM/etc |  <- memory-mapped hardware
//   +---------------+ 0x100000 (1MB boundary)
//   | extended      |  <- accessible via XMS handles and copy operations
//   +---------------+ top of RAM
//
// The XMS driver (HIMEM.SYS) temporarily switches to protected mode
// internally to perform memory operations, then returns to real mode.
// This is transparent to the application.
//
// Memory access model:
// - XMS memory cannot be accessed directly via pointers, as it exposes
//   handles that refer to allocated memory blocks
// - copy functions are used to transfer data between conventional and
//   extended memory
// - for direct access, lock the block to get a 32-bit linear address
//   (this address is unusable in real mode without unreal mode enabled)
//
// Requirements:
// - XMS driver (HIMEM.SYS) must be loaded in CONFIG.SYS
//
// Usage:
//    xms_initialize()
//    handle = xms_allocate_block(1024)      // allocate 1MB
//    xms_copy_to_xms(handle, 0, data, len)  // copy data to XMS
//    xms_copy_from_xms(handle, 0, buf, len) // copy data from XMS
//    xms_free_block(handle)
//    xms_deinitialize()
//
// Contracts:
// - Call xms_initialize() before any other XMS API and xms_deinitialize() for
//   cleanup/leak checks.
// - XMS blocks are referenced by handles, not direct pointers, data transfer
//   happens through copy APIs.
// - Conventional buffers passed to XMS moves must satisfy the XMS segment/length
//   rules documented below.
// - Returned handles are caller-owned and must be released with xms_free_block().

#ifndef XMS_H
#define XMS_H

#include <dos.h>      // int86, int86x - BIOS/DOS interrupts, far pointers

// XMS uses DOS multiplex interrupt 2Fh for driver detection.
// Once detected, all XMS functions are called through the entry point
// obtained via function 4310h, NOT through interrupts.

#define XMS_MULTIPLEX_INT 0x2F      // DOS multiplex interrupt for XMS
#define XMS_INSTALL_CHECK 0x4300    // AX value: check if XMS driver installed
#define XMS_GET_ENTRY_POINT 0x4310  // AX value: get XMS driver entry point
#define XMS_DRIVER_SIGNATURE 0x80   // AL return value when driver is installed

// XMS function codes.
// Passed in AH register when calling XMS driver entry point.
// Most mutating functions return AX (1=success, 0=failure) plus BL error.
// Query functions 00h and 08h use AX/DX as data channels as documented below.
#define XMS_GET_VERSION 0x00        // get XMS version and HMA status
#define XMS_ALLOCATE_HMA 0x01       // request High Memory Area (64KB-16 bytes)
#define XMS_FREE_HMA 0x02           // release High Memory Area
#define XMS_GLOBAL_ENABLE_A20 0x03  // enable A20 line globally
#define XMS_GLOBAL_DISABLE_A20 0x04 // disable A20 line globally
#define XMS_LOCAL_ENABLE_A20 0x05   // enable A20 line locally (nested)
#define XMS_LOCAL_DISABLE_A20 0x06  // disable A20 line locally (nested)
#define XMS_QUERY_A20 0x07          // query A20 line status
#define XMS_QUERY_FREE_XMS 0x08     // query free extended memory size
#define XMS_ALLOCATE_XMS 0x09       // allocate extended memory block
#define XMS_FREE_XMS 0x0A           // free extended memory block
#define XMS_MOVE_BLOCK 0x0B         // move/copy memory block
#define XMS_LOCK_BLOCK 0x0C         // lock block, get linear address
#define XMS_UNLOCK_BLOCK 0x0D       // unlock previously locked block
#define XMS_GET_HANDLE_INFO 0x0E    // get handle information (size, lock count)
#define XMS_REALLOCATE_BLOCK 0x0F   // resize existing block

#define XMS_MAX_HANDLES 64          // maximum handles tracked by this library
#define XMS_HANDLE_INVALID 0        // returned on allocation failure
#define XMS_CONVENTIONAL_MEMORY 0   // handle 0 = conventional memory in move struct

// XMS memory copy descriptor (XMS function 0Bh)
// This structure must match the XMS specification exactly.
// Passed to the XMS driver via DS:SI register pair.
//
// For conventional memory (handle=0), the offset field contains
// a real-mode segment:offset packed as (segment << 16) | offset.
// For XMS memory (handle!=0), the offset is a byte offset into the block.
typedef struct {
    unsigned long length;           // number of bytes to transfer (must be even)
    unsigned int source_handle;     // source handle (0 = conventional memory)
    unsigned long source_offset;    // source offset or seg:off if conventional
    unsigned int dest_handle;       // destination handle (0 = conventional)
    unsigned long dest_offset;      // destination offset or seg:off if conventional
} xms_move_struct_t;

// XMS driver state container
// Populated by xms_initialize() and cached for subsequent operations.
typedef struct {
    int driver_present;             // 1 = XMS driver detected, 0 = not found
    void (far *entry_point)(void);  // far pointer to XMS driver entry point
    unsigned int version;           // XMS version in BCD (0x0300 = v3.00)
    unsigned int driver_revision;   // driver internal revision number
    int hma_exists;                 // 1 = HMA available, 0 = not available
    unsigned long total_free_kb;    // total free extended memory in KB (DX from XMS fn 08h)
    unsigned long largest_free_block_kb; // largest allocatable free XMS block in KB (AX from XMS fn 08h)
} xms_driver_info_t;

// Initialize XMS system and detect driver.
// Must be called before any other XMS functions.
// Detects HIMEM.SYS, obtains entry point, queries version and memory status.
//
// returns: 1 if XMS driver found and initialized, 0 otherwise
int xms_initialize(void);

// Cleanup XMS resources and free all allocated blocks.
// Automatically frees any blocks that were not explicitly freed (leak detection).
// Safe to call even if xms_initialize() failed.
void xms_deinitialize(void);

// get XMS driver version information
//
// parameters:
//   version: pointer to receive version number in BCD format
//            (high byte = major, low byte = minor, e.g., 0x0300 = v3.00)
//   revision: pointer to receive driver internal revision number
//   hma_exists: pointer to receive HMA availability (1 = exists, 0 = not)
//
// returns: 1 on success, 0 on failure
int xms_get_version(unsigned int *version, unsigned int *revision, int *hma_exists);

// Query XMS free-memory status.
// XMS function 08h reports:
// - AX = size of the largest free XMS block (KB)
// - DX = total free XMS memory (KB)
// Updates cached values in driver state and returns current status.
//
// parameters:
//   total_free_kb: pointer to receive total free XMS memory in kilobytes
//   largest_free_block_kb: pointer to receive largest free XMS block in kilobytes
//
// returns: 1 on success, 0 on failure
int xms_query_memory(unsigned long *total_free_kb, unsigned long *largest_free_block_kb);

// check if XMS driver is present and functional
//
// returns: 1 if driver present, 0 if not
int xms_is_driver_present(void);

// Process-wide A20 control (enable=1 to enable, enable=0 to disable).
// Prefer local control for a subsystem that can balance its own lifetime.
int xms_set_a20_state(int enable);

// Nested/local A20 control. Each successful enable must be paired with one
// disable. The XMS driver preserves other clients' enable counts.
int xms_set_local_a20_state(int enable);

// get complete XMS driver information structure
//
// returns: read-only pointer to driver info, or NULL if not initialized
const xms_driver_info_t *xms_get_driver_info(void);

// print XMS memory status to console
void xms_print_memory_status(void);

// Allocate XMS memory block.
// The returned handle is used for all subsequent operations on this block.
// Blocks are automatically tracked for leak detection on deinitialize.
//
// parameters:
//   size_kb: block size in kilobytes (1 KB minimum)
//
// returns: handle to allocated block, or XMS_HANDLE_INVALID (0) on failure
//
// note: on failure, get_last_error() returns a descriptive message
unsigned int xms_allocate_block(unsigned long size_kb);

// Free previously allocated XMS block.
// The handle becomes invalid after this call.
// Attempting to free an invalid handle returns failure.
//
// parameters:
//   handle: handle returned by xms_allocate_block()
//
// returns: 1 on success, 0 on failure (invalid handle, block locked, etc.)
int xms_free_block(unsigned int handle);

// These functions transfer data between conventional memory (below 1MB)
// and extended memory (above 1MB). The XMS driver handles the protected
// mode switching internally.
//
// IMPORTANT: Length must be even (XMS specification requirement).
// Odd lengths will be rejected to avoid driver-specific behavior.

// Copy data from conventional memory to XMS.
// Equivalent to: memcpy(xms_block + xms_offset, conv_ptr, length)
//
// parameters:
//   handle: destination XMS block handle
//   xms_offset: byte offset within the XMS block
//   conv_ptr: far pointer to source data in conventional memory
//   length: number of bytes to copy (must be <= 64KB per call)
//
// returns: 1 on success, 0 on failure
int xms_copy_to_xms(unsigned int handle, unsigned long xms_offset,
                    void far *conv_ptr, unsigned long length);

// Copy data from XMS to conventional memory.
// Equivalent to: memcpy(conv_ptr, xms_block + xms_offset, length)
//
// parameters:
//   handle: source XMS block handle
//   xms_offset: byte offset within the XMS block
//   conv_ptr: far pointer to destination buffer in conventional memory
//   length: number of bytes to copy (must be <= 64KB per call)
//
// returns: 1 on success, 0 on failure
int xms_copy_from_xms(unsigned int handle, unsigned long xms_offset,
                      void far *conv_ptr, unsigned long length);

// Copy data between two XMS blocks.
// High-performance transfer without conventional memory buffer.
// Useful for reorganizing data within extended memory.
//
// parameters:
//   src_handle: source XMS block handle
//   src_offset: byte offset within source block
//   dest_handle: destination XMS block handle
//   dest_offset: byte offset within destination block
//   length: number of bytes to copy (must be <= 64KB per call)
//
// returns: 1 on success, 0 on failure
//
// note: source and destination may be the same handle if regions don't overlap
int xms_copy_xms_to_xms(unsigned int src_handle, unsigned long src_offset,
                        unsigned int dest_handle, unsigned long dest_offset,
                        unsigned long length);

// Locking an XMS block returns a 32-bit linear address. However, this
// address cannot be used directly in 16-bit real mode (only 20-bit
// addresses are accessible). Locking is primarily used to:
// - prevent the XMS driver from moving the block
// - obtain the physical address for DMA operations
// - access via "unreal mode" (flat real mode) if enabled
//
// Blocks can be locked multiple times (lock count up to 255).
// Each lock must be matched with an unlock.

// Query a block's current size and lock count with XMS function 0Eh.
// Any output pointer may be NULL.
int xms_get_handle_info(unsigned int handle, unsigned long *size_kb,
                        unsigned char *lock_count,
                        unsigned char *free_handle_count);

// lock XMS block and get 32-bit linear address
//
// parameters:
//   handle: XMS block handle to lock
//   linear_address: pointer to receive 32-bit linear address
//
// returns: 1 on success, 0 on failure
//
// note: the linear address is NOT usable in standard real mode
int xms_lock_block(unsigned int handle, unsigned long *linear_address);

// Unlock previously locked XMS block.
// Decrements lock count; block is movable again when count reaches 0.
//
// parameters:
//   handle: XMS block handle to unlock
//
// returns: 1 on success, 0 on failure (not locked, invalid handle)
int xms_unlock_block(unsigned int handle);

#endif
