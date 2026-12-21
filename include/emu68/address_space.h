/*
    Copyright © 2026 Michal Schulz <michal.schulz@gmx.de>
    Copyright © Emu68 contributors, see AUTHORS
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Buddy allocator for 32-bit address space in the window 0x80000000 - 0xffffffff.
 *
 * It hands out address ranges only, no memory is touched or mapped. Allocations are
 * power-of-two sized (minimum one 4K page) and naturally aligned. Every allocation is
 * placed as high as possible: the topmost free block of any sufficient order is used
 * and split from the top. This keeps the free range from 0x80000000 up to the first
 * allocated block as large as possible. Fixed ranges can be reserved at any
 * page-aligned position.
 *
 * Every function returning an address returns AS_INVALID (0) on failure. 0 can never
 * be a valid address in the managed window.
 */

#define AS_BASE         0x80000000UL
#define AS_SIZE         0x80000000UL
#define AS_PAGE_SHIFT   12
#define AS_PAGE_SIZE    (1UL << AS_PAGE_SHIFT)
#define AS_INVALID      0

/**
 * Initializes the allocator with the whole window free.
 */
void addressSpaceInit(void);

/**
 * Allocates a block of address space, placed as high as possible.
 *
 * @param size Requested size in bytes, rounded up to a power of two, minimum 4K
 * @return Start address of the block, aligned to its size, or AS_INVALID
 */
uint32_t addressSpaceAlloc(uint32_t size, const char *name);

/**
 * Reserves the fixed range [start, start + size). The range is widened to page boundaries.
 *
 * @param start First address of the range
 * @param size Size of the range in bytes
 * @return Page-aligned start of the reserved range, or AS_INVALID if any part is already allocated
 */
uint32_t addressSpaceAllocFixed(uint32_t start, uint32_t size, const char *name);

/**
 * Frees a block returned by addressSpaceAlloc.
 *
 * @param address Start address of the block
 * @return Size of the freed block, 0 on error (double free, address not at the start of a block)
 */
uint32_t addressSpaceFree(uint32_t address);

/**
 * Frees all blocks in the range [start, start + size), widened to page boundaries. The range must be
 * completely allocated and must not cut through any block. Works for fixed reservations as well as for
 * adjacent blocks from addressSpaceAlloc.
 *
 * @param start First address of the range
 * @param size Size of the range in bytes
 * @return 1 on success, 0 on error (nothing freed)
 */
int addressSpaceFreeRange(uint32_t start, uint32_t size);

/**
 * @return Total number of free bytes in the window
 */
uint32_t addressSpaceFreeBytes(void);

/**
 * @return Size of the largest free block
 */
uint32_t addressSpaceLargestFree(void);

/**
 * @return Lowest address of any allocated block (buddy or fixed), or AS_INVALID if nothing is allocated
 */
uint32_t addressSpaceLowestAllocated(void);

/**
 * @return Size of the contiguous free range starting at AS_BASE, i.e. up to the lowest allocated block
 */
uint32_t addressSpaceFreeAtBase(void);

/**
 * Prints allocator statistics with kprintf.
 */
void addressSpaceDump(void);

#ifdef __cplusplus
}
#endif
