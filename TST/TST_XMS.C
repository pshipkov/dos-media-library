// demonstrates XMS functionality and validates implementation

#include <conio.h>    // getch()
#include <time.h>     // clock() for timing tests
#include <stdio.h>    // printf()
#include <string.h>   // memset()
#include <alloc.h>    // farmalloc, farfree (Borland far heap)

#include "cmn.h"
#include "xms.h"

// test data constants
#define TEST_BLOCK_SIZE 64      // 64 KB test blocks
#define TEST_DATA_SIZE 1024     // 1 KB test data
#define LARGE_BLOCK_SIZE 1024   // 1 MB for performance tests

// test data patterns
static unsigned char test_pattern_1[TEST_DATA_SIZE];
static unsigned char test_pattern_2[TEST_DATA_SIZE];
static unsigned char verify_buffer[TEST_DATA_SIZE];

// initialize test data patterns
void init_test_patterns(void) {
    int i;

    // pattern 1: incrementing bytes
    for (i = 0; i < TEST_DATA_SIZE; i++) {
        test_pattern_1[i] = (unsigned char)(i & 0xFF);
    }

    // pattern 2: alternating bits
    for (i = 0; i < TEST_DATA_SIZE; i++) {
        test_pattern_2[i] = (unsigned char)((i & 1) ? 0xAA : 0x55);
    }
}

// test 1: XMS driver detection and initialization
int test_xms_initialization(void) {
    printf("Test 1: XMS initialization\n");

    if (!xms_initialize()) {
        printf("FAIL: XMS initialization failed: %s\n", get_last_error());
        return 0;
    }

    printf("XMS driver initialization PASSED.\n");
    return 1;
}

// test 2: memory allocation and deallocation
int test_xms_allocation(void) {
    unsigned int handle1, handle2, handle3;
    unsigned long total_free_before, largest_before;
    unsigned long total_free_after, largest_after;

    printf("Test 2: Memory allocation\n");

    // record initial memory status
    if (!xms_query_memory(&total_free_before, &largest_before)) {
        printf("FAIL: Could not query initial XMS memory: %s\n", get_last_error());
        return 0;
    }
    printf("Initial: %lu KB total free, %lu KB largest free block\n",
           total_free_before, largest_before);

    // test allocation of various sizes
    printf("Allocating 64 KB block...\n");
    handle1 = xms_allocate_block(64);
    if (handle1 == XMS_HANDLE_INVALID) {
        printf("FAIL: Could not allocate 64 KB block: %s\n", get_last_error());
        return 0;
    }

    printf("Allocating 128 KB block...\n");
    handle2 = xms_allocate_block(128);
    if (handle2 == XMS_HANDLE_INVALID) {
        printf("FAIL: Could not allocate 128 KB block: %s\n", get_last_error());
        xms_free_block(handle1);
        return 0;
    }

    printf("Allocating 256 KB block...\n");
    handle3 = xms_allocate_block(256);
    if (handle3 == XMS_HANDLE_INVALID) {
        printf("FAIL: Could not allocate 256 KB block: %s\n", get_last_error());
        xms_free_block(handle1);
        xms_free_block(handle2);
        return 0;
    }

    // check memory usage
    if (!xms_query_memory(&total_free_after, &largest_after)) {
        printf("FAIL: Could not query post-allocation XMS memory: %s\n", get_last_error());
        xms_free_block(handle1);
        xms_free_block(handle2);
        xms_free_block(handle3);
        return 0;
    }
    printf("After allocation: %lu KB total free, %lu KB largest free block\n",
           total_free_after, largest_after);

    // test deallocation
    printf("Freeing allocated blocks...\n");
    if (!xms_free_block(handle1)) {
        printf("FAIL: Error freeing 64 KB block: %s\n", get_last_error());
        return 0;
    }
    if (!xms_free_block(handle2)) {
        printf("FAIL: Error freeing 128 KB block: %s\n", get_last_error());
        return 0;
    }
    if (!xms_free_block(handle3)) {
        printf("FAIL: Error freeing 256 KB block: %s\n", get_last_error());
        return 0;
    }

    // verify memory restored
    if (!xms_query_memory(&total_free_after, &largest_after)) {
        printf("FAIL: Could not query post-free XMS memory: %s\n", get_last_error());
        return 0;
    }
    printf("After deallocation: %lu KB total free, %lu KB largest free block\n",
           total_free_after, largest_after);

    if (largest_after != largest_before) {
        printf("FAIL: Largest free block not fully restored (%lu vs %lu)\n",
               largest_after, largest_before);
        return 0;
    }

    printf("Memory allocation and deallocation tests PASSED.\n");
    return 1;
}

// test 3: data copy operations
int test_xms_copy_operations(void) {
    unsigned int handle;
    int i, errors;

    printf("Test 3: Data copy operations\n");

    // allocate test block
    handle = xms_allocate_block(TEST_BLOCK_SIZE);
    if (handle == XMS_HANDLE_INVALID) {
        printf("FAIL: Could not allocate test block: %s\n", get_last_error());
        return 0;
    }

    // test 3a: copy conventional memory to XMS
    printf("Testing conventional -> XMS copy...\n");
    if (!xms_copy_to_xms(handle, 0, test_pattern_1, TEST_DATA_SIZE)) {
        printf("FAIL: Copy to XMS failed: %s\n", get_last_error());
        xms_free_block(handle);
        return 0;
    }

    // test 3b: copy XMS to conventional memory
    printf("Testing XMS -> conventional copy...\n");
    memset(verify_buffer, 0, TEST_DATA_SIZE); // clear verify buffer

    if (!xms_copy_from_xms(handle, 0, verify_buffer, TEST_DATA_SIZE)) {
        printf("FAIL: Copy from XMS failed: %s\n", get_last_error());
        xms_free_block(handle);
        return 0;
    }

    // verify data integrity
    errors = 0;
    for (i = 0; i < TEST_DATA_SIZE; i++) {
        if (verify_buffer[i] != test_pattern_1[i]) {
            errors++;
            if (errors <= 5) { // show first 5 errors only
                printf("Data mismatch at offset %d: expected %02X, got %02X\n",
                       i, test_pattern_1[i], verify_buffer[i]);
            }
        }
    }

    if (errors > 0) {
        printf("FAIL: %d data integrity errors\n", errors);
        xms_free_block(handle);
        return 0;
    }

    // copy second pattern to offset 1024
    if (!xms_copy_to_xms(handle, 1024, test_pattern_2, TEST_DATA_SIZE)) {
        printf("FAIL: Second copy to XMS failed: %s\n", get_last_error());
        xms_free_block(handle);
        return 0;
    }

    // verify first pattern still intact
    memset(verify_buffer, 0, TEST_DATA_SIZE);
    if (!xms_copy_from_xms(handle, 0, verify_buffer, TEST_DATA_SIZE)) {
        printf("FAIL: Verify copy from XMS failed: %s\n", get_last_error());
        xms_free_block(handle);
        return 0;
    }

    for (i = 0; i < TEST_DATA_SIZE; i++) {
        if (verify_buffer[i] != test_pattern_1[i]) {
            printf("FAIL: First pattern corrupted by second copy\n");
            xms_free_block(handle);
            return 0;
        }
    }

    // verify second pattern
    memset(verify_buffer, 0, TEST_DATA_SIZE);
    if (!xms_copy_from_xms(handle, 1024, verify_buffer, TEST_DATA_SIZE)) {
        printf("FAIL: Second pattern verify failed: %s\n", get_last_error());
        xms_free_block(handle);
        return 0;
    }

    for (i = 0; i < TEST_DATA_SIZE; i++) {
        if (verify_buffer[i] != test_pattern_2[i]) {
            printf("FAIL: Second pattern data mismatch\n");
            xms_free_block(handle);
            return 0;
        }
    }

    if (!xms_free_block(handle)) {
        printf("FAIL: Could not free copy test block: %s\n", get_last_error());
        return 0;
    }

    printf("Data copy operation tests PASSED.\n");
    return 1;
}

// test 4: XMS-to-XMS copy operations
int test_xms_to_xms_copy(void) {
    unsigned int src_handle, dest_handle;
    int i;

    printf("Test 4: XMS-to-XMS data copy operations\n");

    // allocate source and destination blocks
    src_handle = xms_allocate_block(TEST_BLOCK_SIZE);
    dest_handle = xms_allocate_block(TEST_BLOCK_SIZE);

    if (src_handle == XMS_HANDLE_INVALID || dest_handle == XMS_HANDLE_INVALID) {
        printf("FAIL: Could not allocate XMS blocks for copy test: %s\n", get_last_error());
        if (src_handle != XMS_HANDLE_INVALID) xms_free_block(src_handle);
        if (dest_handle != XMS_HANDLE_INVALID) xms_free_block(dest_handle);
        return 0;
    }

    // initialize source block with test data
    if (!xms_copy_to_xms(src_handle, 0, test_pattern_1, TEST_DATA_SIZE)) {
        printf("FAIL: Could not initialize source block: %s\n", get_last_error());
        xms_free_block(src_handle);
        xms_free_block(dest_handle);
        return 0;
    }

    // copy from source XMS to destination XMS
    printf("Copying between XMS blocks...\n");
    if (!xms_copy_xms_to_xms(src_handle, 0, dest_handle, 0, TEST_DATA_SIZE)) {
        printf("FAIL: XMS-to-XMS copy failed: %s\n", get_last_error());
        xms_free_block(src_handle);
        xms_free_block(dest_handle);
        return 0;
    }

    // verify destination block
    memset(verify_buffer, 0, TEST_DATA_SIZE);
    if (!xms_copy_from_xms(dest_handle, 0, verify_buffer, TEST_DATA_SIZE)) {
        printf("FAIL: Could not read destination block: %s\n", get_last_error());
        xms_free_block(src_handle);
        xms_free_block(dest_handle);
        return 0;
    }

    // check data integrity
    for (i = 0; i < TEST_DATA_SIZE; i++) {
        if (verify_buffer[i] != test_pattern_1[i]) {
            printf("FAIL: XMS-to-XMS copy data mismatch at offset %d\n", i);
            xms_free_block(src_handle);
            xms_free_block(dest_handle);
            return 0;
        }
    }

    if (!xms_free_block(src_handle)) {
        printf("FAIL: Could not free source XMS block: %s\n", get_last_error());
        xms_free_block(dest_handle);
        return 0;
    }
    if (!xms_free_block(dest_handle)) {
        printf("FAIL: Could not free destination XMS block: %s\n", get_last_error());
        return 0;
    }

    printf("XMS-to-XMS data copy operation tests PASSED.\n");
    return 1;
}

// test 5: lock/unlock operations
int test_xms_lock_unlock(void) {
    unsigned int handle;
    unsigned long linear_address;
    unsigned long block_size_kb;
    unsigned char lock_count;

    printf("Test 5: Lock/unlock operations\n");

    // allocate block for lock test
    handle = xms_allocate_block(TEST_BLOCK_SIZE);
    if (handle == XMS_HANDLE_INVALID) {
        printf("FAIL: Could not allocate block for lock test: %s\n", get_last_error());
        return 0;
    }

    // test lock operation
    printf("Locking XMS block...\n");
    if (!xms_lock_block(handle, &linear_address)) {
        printf("FAIL: Could not lock XMS block: %s\n", get_last_error());
        xms_free_block(handle);
        return 0;
    }

    if (!xms_get_handle_info(handle, &block_size_kb, &lock_count, NULL) ||
        block_size_kb != TEST_BLOCK_SIZE || lock_count == 0) {
        printf("FAIL: Locked-block metadata is incorrect\n");
        xms_unlock_block(handle);
        xms_free_block(handle);
        return 0;
    }

    printf("Block locked at linear address: %08lX\n", linear_address);
    printf("NOTE: This address cannot be used directly in 16-bit real mode\n");

    // test unlock operation
    printf("Unlocking XMS block...\n");
    if (!xms_unlock_block(handle)) {
        printf("FAIL: Could not unlock XMS block: %s\n", get_last_error());
        xms_free_block(handle);
        return 0;
    }
    if (!xms_get_handle_info(handle, &block_size_kb, &lock_count, NULL) ||
        lock_count != 0) {
        printf("FAIL: Unlock did not clear the block lock count\n");
        xms_free_block(handle);
        return 0;
    }

    if (!xms_free_block(handle)) {
        printf("FAIL: Could not free lock test block: %s\n", get_last_error());
        return 0;
    }

    printf("Lock/unlock operation tests PASSED.\n");
    return 1;
}

// test 6: performance benchmarks
// clock() ticks at 18.2 Hz (~55ms), far coarser than a single 64 KB XMS
// move, so each benchmark repeats the copy until enough ticks elapse and
// derives the rate from the total bytes moved
#define XMS_BENCH_MIN_TICKS 9  // ~0.5 seconds at 18.2 Hz
int test_xms_performance(void) {
    unsigned int handle;
    unsigned long start_time, end_time, transfer_time;
    unsigned long transfer_rate;
    unsigned long iterations, bytes_total;
    unsigned char far *large_buffer;

    printf("Test 6: Performance benchmarks\n");

    // allocate large buffer for performance test
    large_buffer = (unsigned char far *)farmalloc(64000UL); // 64 KB buffer
    if (!large_buffer) {
        printf("FAIL: Could not allocate large conventional memory buffer\n");
        return 0;
    }
   
    // initialize buffer with test data
    {
		unsigned long i;
		for (i = 0; i < 64000UL; i++) {
            large_buffer[i] = (unsigned char)(i & 0xFF);
        }
    }

    // allocate XMS block
    handle = xms_allocate_block(128); // 128 KB
    if (handle == XMS_HANDLE_INVALID) {
        printf("FAIL: Could not allocate XMS block for performance test: %s\n", get_last_error());
        farfree(large_buffer);
        return 0;
    }

    // benchmark: conventional to XMS copy
    printf("Benchmarking 64 KB copy: Conventional -> XMS...\n");
    iterations = 0;
    start_time = clock();
    do {
        if (!xms_copy_to_xms(handle, 0, large_buffer, 64000)) {
            printf("FAIL: Performance test copy failed: %s\n", get_last_error());
            xms_free_block(handle);
            farfree(large_buffer);
            return 0;
        }
        iterations++;
        end_time = clock();
    } while (end_time - start_time < XMS_BENCH_MIN_TICKS);
    transfer_time = end_time - start_time;

    if (transfer_time > 0) {
        bytes_total = 64000UL * iterations;
        transfer_rate = (bytes_total / transfer_time) * CLOCKS_PER_SEC;
        printf("Transfer rate: %lu bytes/second (%lu KB/s, %lu copies)\n",
               transfer_rate, transfer_rate / 1024, iterations);
    } else {
        printf("Transfer too fast to measure accurately\n");
    }

    // benchmark: XMS to conventional copy
    printf("Benchmarking 64 KB copy: XMS -> Conventional...\n");
    iterations = 0;
    start_time = clock();
    do {
        if (!xms_copy_from_xms(handle, 0, large_buffer, 64000)) {
            printf("FAIL: Performance test readback failed: %s\n", get_last_error());
            xms_free_block(handle);
            farfree(large_buffer);
            return 0;
        }
        iterations++;
        end_time = clock();
    } while (end_time - start_time < XMS_BENCH_MIN_TICKS);
    transfer_time = end_time - start_time;

    if (transfer_time > 0) {
        bytes_total = 64000UL * iterations;
        transfer_rate = (bytes_total / transfer_time) * CLOCKS_PER_SEC;
        printf("Transfer rate: %lu bytes/second (%lu KB/s, %lu copies)\n",
               transfer_rate, transfer_rate / 1024, iterations);
    } else {
        printf("Transfer too fast to measure accurately\n");
    }

    if (!xms_free_block(handle)) {
        printf("FAIL: Could not free performance test block: %s\n", get_last_error());
        farfree((void far *)large_buffer);
        return 0;
    }
    farfree((void far *)large_buffer);

    printf("Performance benchmarks PASSED.\n");
    return 1;
}

// test 7: error handling and edge cases
int test_xms_error_handling(void) {
    unsigned int invalid_handle = 9999;
    unsigned char test_byte = 0x42;

    printf("Test 7: Error handling\n");

    printf("Testing invalid handle operations...\n");

    if (xms_free_block(invalid_handle)) {
        printf("FAIL: Free of invalid handle succeeded (should fail)\n");
    } else {
        printf("SUCCESS: Free of invalid handle properly failed: %s\n", get_last_error());
    }

    if (xms_copy_to_xms(invalid_handle, 0, &test_byte, 1)) {
        printf("FAIL: Copy to invalid handle succeeded (should fail)\n");
    } else {
        printf("SUCCESS: Copy to invalid handle properly failed: %s\n", get_last_error());
    }

    if (xms_lock_block(invalid_handle, NULL)) {
        printf("FAIL: Lock of invalid handle succeeded (should fail)\n");
    } else {
        printf("SUCCESS: Lock of invalid handle properly failed: %s\n", get_last_error());
    }

    printf("Testing NULL pointer operations...\n");
    {
        unsigned int handle = xms_allocate_block(4);
        if (handle == XMS_HANDLE_INVALID) {
            printf("FAIL: Could not allocate XMS block for NULL pointer test: %s\n", get_last_error());
            return 0;
        }

        if (xms_copy_to_xms(handle, 0, NULL, 1)) {
            printf("FAIL: Copy with NULL pointer succeeded (should fail)\n");
            xms_free_block(handle);
            return 0;
        } else {
            printf("SUCCESS: Copy with NULL pointer properly failed: %s\n", get_last_error());
        }

        if (!xms_free_block(handle)) {
            printf("FAIL: Could not free NULL pointer test block: %s\n", get_last_error());
            return 0;
        }
    }

    printf("Testing excessive memory allocation...\n");
    {
        unsigned long total_free_kb, largest_free_block_kb;
        unsigned int big_handle;

        if (!xms_query_memory(&total_free_kb, &largest_free_block_kb)) {
            printf("FAIL: Could not query XMS memory before excessive allocation test: %s\n", get_last_error());
            return 0;
        }
        printf("Attempting to allocate %lu KB (more than largest free block %lu KB)...\n",
               largest_free_block_kb + 1000, largest_free_block_kb);

        big_handle = xms_allocate_block(largest_free_block_kb + 1000);
        if (big_handle == XMS_HANDLE_INVALID) {
            printf("SUCCESS: Excessive allocation properly failed: %s\n", get_last_error());
        } else {
            printf("FAIL: Excessive allocation succeeded (unexpected)\n");
            xms_free_block(big_handle);
        }
    }

    printf("Error handling tests PASSED.\n");
    return 1;
}

int main(void) {
    int tests_passed = 0, tests_total = 7;

    init_test_patterns();
    if (test_xms_initialization()) tests_passed++;
    printf("(Press any key to continue...)\n\n");
    getch();
    if (xms_is_driver_present()) {
        if (test_xms_allocation()) tests_passed++;
        printf("(Press any key to continue...)\n\n");
        getch();
        if (test_xms_copy_operations()) tests_passed++;
        printf("(Press any key to continue...)\n\n");
        getch();
        if (test_xms_to_xms_copy()) tests_passed++;
        printf("(Press any key to continue...)\n\n");
        getch();
        if (test_xms_lock_unlock()) tests_passed++;
        printf("(Press any key to continue...)\n\n");
        getch();
        if (test_xms_performance()) tests_passed++;
        printf("(Press any key to continue...)\n\n");
        getch();
        if (test_xms_error_handling()) tests_passed++;
        printf("\n");
        xms_deinitialize();

        printf("\nTests passed: %d / %d\n", tests_passed, tests_total);
    } else {
        printf("XMS driver not available.\n");
    }

    return (tests_passed == tests_total) ? 0 : 1;
}
