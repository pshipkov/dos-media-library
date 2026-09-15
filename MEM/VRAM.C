#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include "cmn.h"
#include "vram.h"

#define VRAM_ADDRESS_SPACE_SIZE 65536UL

// VRAM data block structure
typedef struct vram_block {
    unsigned int offset;
    unsigned int size;
    struct vram_block *next;
} vram_block_t;
static vram_block_t *_free_vram_blocks = NULL; // linked list of free VRAM blocks

static unsigned long _next_free_offset = 0;
static unsigned long _memory_pool_start = 0;
static unsigned long _memory_pool_end = 0;      // absolute end of addressable window

static int _align_to_4(unsigned long value, unsigned long *aligned_value) {
    if (value > ~0UL - 3UL) {
        return 0;
    }

    *aligned_value = (value + 3UL) & ~3UL;
    return 1;
}

void vram_initialize(unsigned long page_size, unsigned long total_memory) {
    vram_block_t *current, *next;

    // clean up any existing free list
    current = _free_vram_blocks;
    while (current != NULL) {
        next = current->next;
        free(current);
        current = next;
    }
    _free_vram_blocks = NULL;

    _next_free_offset = 0;
    _memory_pool_start = 0;
    _memory_pool_end = 0;

    if (page_size == 0 || total_memory == 0 || page_size > (~0UL / 2UL)) {
        LAST_ERROR = "Invalid VRAM page or memory size";
        return;
    }

    // the pool starts after two display pages. Offsets are 16-bit, so its
    // exclusive end cannot extend beyond the 64KB planar address window
    _memory_pool_start = page_size * 2UL;
    _memory_pool_end = (total_memory < VRAM_ADDRESS_SPACE_SIZE)
                     ? total_memory : VRAM_ADDRESS_SPACE_SIZE;
    if (_memory_pool_start == 0 ||
        _memory_pool_start >= _memory_pool_end ||
        _memory_pool_start > (unsigned long)UINT_MAX) {
        _memory_pool_start = 0;
        _memory_pool_end = 0;
        LAST_ERROR = "VRAM display pages leave no allocatable pool";
        return;
    }

    _next_free_offset = _memory_pool_start;
}

void vram_deinitialize(void) {
    vram_block_t *current, *next;

    // free all blocks in the free list
    current = _free_vram_blocks;
    while (current != NULL) {
        next = current->next;
        free(current);
        current = next;
    }
    _free_vram_blocks = NULL;

    // reset allocation state
    _next_free_offset = 0;
    _memory_pool_start = 0;
    _memory_pool_end = 0;
}

unsigned int vram_allocate(unsigned int size_bytes) {
    vram_block_t *current, *prev;
    unsigned int allocated_offset;
    unsigned long aligned_size, aligned_offset;

    if (size_bytes == 0) {
        LAST_ERROR = "VRAM allocation size must be greater than zero";
        return 0;
    }
    if (_memory_pool_start == 0 || _memory_pool_end <= _memory_pool_start) {
        LAST_ERROR = "VRAM allocator is not initialized";
        return 0;
    }

    // align in unsigned long so Turbo C's 16-bit unsigned int cannot wrap
    // before the result is checked for representability
    if (!_align_to_4((unsigned long)size_bytes, &aligned_size) ||
        aligned_size > (unsigned long)UINT_MAX) {
        LAST_ERROR = "VRAM allocation size is too large";
        return 0;
    }
    size_bytes = (unsigned int)aligned_size;

    // initialize next free offset if needed
    if (_next_free_offset == 0) {
        _next_free_offset = _memory_pool_start;
    }

    // first, try to find a suitable block in the free list (first-fit)
    prev = NULL;
    current = _free_vram_blocks;
    while (current != NULL) {
        if (current->size >= size_bytes) {
            // found a suitable block
            allocated_offset = current->offset;
            if ((unsigned long)allocated_offset > _memory_pool_end ||
                aligned_size > _memory_pool_end - (unsigned long)allocated_offset) {
                prev = current;
                current = current->next;
                continue;
            }

            if (current->size == size_bytes) {
                // exact fit - remove block from free list
                if (prev == NULL) {
                    _free_vram_blocks = current->next;
                } else {
                    prev->next = current->next;
                }
                free(current);
            } else {
                // split the block
                current->offset += size_bytes;
                current->size -= size_bytes;
            }

            return allocated_offset;
        }
        prev = current;
        current = current->next;
    }

    // no suitable free block found, allocate from end
    if (!_align_to_4(_next_free_offset, &aligned_offset) ||
        aligned_offset > (unsigned long)UINT_MAX ||
        aligned_offset > _memory_pool_end ||
        aligned_size > _memory_pool_end - aligned_offset) {
        LAST_ERROR = "Insufficient VRAM space";
        return 0;
    }
    allocated_offset = (unsigned int)aligned_offset;

    // update next free offset
    _next_free_offset = aligned_offset + aligned_size;

    return allocated_offset;
}

// Free VRAM block
void vram_free(unsigned int offset, unsigned int size) {
    vram_block_t *new_block, *current, *prev, *next;
    unsigned long aligned_size, free_end;

    // keep allocator/free alignment consistent without allowing 16-bit wrap
    if (!_align_to_4((unsigned long)size, &aligned_size) ||
        aligned_size > (unsigned long)UINT_MAX) {
        return;
    }
    size = (unsigned int)aligned_size;

    if (offset < _memory_pool_start || size == 0 ||
        (unsigned long)offset > _memory_pool_end ||
        aligned_size > _memory_pool_end - (unsigned long)offset) {
        return;
    }

    free_end = (unsigned long)offset + aligned_size;

    // reject if the region overlaps any existing free block
    for (current = _free_vram_blocks; current != NULL; current = current->next) {
        unsigned long blk_end = (unsigned long)current->offset + (unsigned long)current->size;
        if (offset < blk_end && free_end > (unsigned long)current->offset) {
            return;
        }
    }

    // create new free block
    new_block = (vram_block_t *)malloc(sizeof(vram_block_t));
    if (!new_block) {
        return;
    }

    new_block->offset = offset;
    new_block->size = size;

    // insert into free list, sorted by offset
    prev = NULL;
    current = _free_vram_blocks;

    while (current != NULL && current->offset < offset) {
        prev = current;
        current = current->next;
    }

    new_block->next = current;

    if (prev == NULL) {
        _free_vram_blocks = new_block;
    } else {
        prev->next = new_block;
    }

    // merge adjacent free blocks to reduce fragmentation
    current = _free_vram_blocks;
    while (current != NULL && current->next != NULL) {
        next = current->next;

        // check if current block is adjacent to next block
        if ((unsigned long)current->offset + (unsigned long)current->size == (unsigned long)next->offset &&
            (unsigned long)current->size + (unsigned long)next->size <=
                (unsigned long)UINT_MAX) {
            // merge blocks
            current->size += next->size;
            current->next = next->next;
            free(next);
            // continue checking from current block again
        } else {
            current = current->next;
        }
    }
}
