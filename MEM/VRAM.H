// VRAM memory management library for 16-bit DOS mode.
// Provides allocation and deallocation of video memory regions.
// Maintains a linked list of free VRAM blocks with first-fit allocation.
// Adjacent free blocks are merged to reduce fragmentation.

// An opt-in offset allocator. Callers must coordinate the same
// planar byte-address layout with the active graphics module.
//
// Contracts:
// - Initialize this allocator after selecting the graphics mode and pass the
//   per-plane byte size of one display page.
// - Returned values are VRAM offsets, not host pointers.
// - Blocks are not relocatable, callers must track the exact offset/size
//   pair and free both later.
// - Offset 0 is reserved as the allocation-failure sentinel.

#ifndef VRAM_H
#define VRAM_H

// initialize VRAM management system
// parameters:
//   page_size: size of each display page (e.g., VGA_X_PAGE_SIZE or VGA_Y_PAGE_SIZE)
//   total_memory: total VRAM available (typically 65536 for VGA)
void vram_initialize(unsigned long page_size, unsigned long total_memory);

// deinitialize VRAM management system and free all tracking structures
void vram_deinitialize(void);

// allocate a block of VRAM
// parameters:
//   size_bytes: number of bytes to allocate
// returns: offset into VRAM if successful, 0 if allocation failed
unsigned int vram_allocate(unsigned int size_bytes);

// free a previously allocated VRAM block
// parameters:
//   offset: VRAM offset returned by vram_allocate
//   size: size of the block to free
void vram_free(unsigned int offset, unsigned int size);

#endif
