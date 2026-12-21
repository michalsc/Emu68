/*
    Copyright © 2026 Michal Schulz <michal.schulz@gmx.de>
    Copyright © Emu68 contributors, see AUTHORS
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#include <emu68/address_space.h>

#include <stdbool.h>
#include <stdint.h>

#include "spinlock.h"
#include "support.h"
#include "nodes.h"
#include "lists.h"
#include "tlsf.h"


struct List alloc_list;
struct Allocation {
    struct Node a_N;
    const char *name;
    uint64_t base;
    uint64_t size;
};

/*
 * The window is an implicit complete binary tree, numbered like a heap:
 *
 *     node 1                  - order AS_MAX_ORDER (2GB), the whole window
 *     nodes 2, 3              - order AS_MAX_ORDER - 1 (1GB each)
 *     ...
 *     nodes 2^19 .. 2^20-1    - order 0 (4K pages)
 *
 * Children of node n are 2n (lower half) and 2n+1 (upper half). Order o occupies
 * node ids [2^(MAX-o), 2^(MAX-o+1)), so the index of a node within its order is
 * id - 2^(MAX-o) and its offset from AS_BASE is index << (AS_PAGE_SHIFT + o).
 * Within one order, a higher node id therefore means a higher address.
 *
 * State of a node is described by two bitmaps:
 *
 *     free  - node is a free block
 *     split - node is divided, its state is described by its children
 *
 * A node which is neither free nor split, but whose parent is split (or which is the
 * root), is an allocated block. Nodes below a free or allocated block have both bits
 * cleared and are meaningless. Order 0 nodes cannot be split, so the split bitmap
 * covers only orders >= 1.
 */

#define AS_MAX_ORDER    19                          // 2GB >> 12 == 2^19 pages
#define AS_NUM_ORDERS   (AS_MAX_ORDER + 1)
#define AS_NUM_NODES    (1U << AS_NUM_ORDERS)       // ids 1 .. 2^20-1, id 0 unused
#define AS_NUM_INNER    (1U << AS_MAX_ORDER)        // ids 1 .. 2^19-1 may be split

struct AddressSpace {
    uint64_t free[AS_NUM_NODES / 64];
    uint64_t split[AS_NUM_INNER / 64];
    uint32_t free_count[AS_NUM_ORDERS];
    spinlock_t lock;
};

static struct AddressSpace as;

// First node id of given order
static inline uint32_t FIRST_ID(int order)
{
    return 1U << (AS_MAX_ORDER - order);
}

static inline uint32_t BLOCK_SIZE(int order)
{
    return 1U << (AS_PAGE_SHIFT + order);
}

// Offset of node from AS_BASE
static inline uint32_t NODE_OFFSET(uint32_t id, int order)
{
    return (id - FIRST_ID(order)) << (AS_PAGE_SHIFT + order);
}

// Node of given order containing offset
static inline uint32_t NODE_AT(uint32_t offset, int order)
{
    return FIRST_ID(order) + (offset >> (AS_PAGE_SHIFT + order));
}

static inline bool testBit(const uint64_t* bitmap, uint32_t n)
{
    return (bitmap[n >> 6] >> (n & 63)) & 1;
}

static inline void setBit(uint64_t* bitmap, uint32_t n)
{
    bitmap[n >> 6] |= 1ULL << (n & 63);
}

static inline void clearBit(uint64_t* bitmap, uint32_t n)
{
    bitmap[n >> 6] &= ~(1ULL << (n & 63));
}

static inline bool isFree(uint32_t id)
{
    return testBit(as.free, id);
}

static inline bool isSplit(uint32_t id, int order)
{
    return order > 0 && testBit(as.split, id);
}

static inline void markFree(uint32_t id, int order)
{
    setBit(as.free, id);
    as.free_count[order]++;
}

static inline void unmarkFree(uint32_t id, int order)
{
    clearBit(as.free, id);
    as.free_count[order]--;
}

static inline void markSplit(uint32_t id)
{
    setBit(as.split, id);
}

static inline void unmarkSplit(uint32_t id)
{
    clearBit(as.split, id);
}

// Highest set bit in [lo, hi), or 0 if none. Bit 0 is never a valid node, so 0 means "not found"
static uint32_t findHighestSet(const uint64_t* bitmap, uint32_t lo, uint32_t hi)
{
    uint32_t word = (hi - 1) >> 6;
    const uint32_t word_lo = lo >> 6;
    uint64_t mask = ~0ULL >> (63 - ((hi - 1) & 63));

    for (;;) {
        uint64_t v = bitmap[word] & mask;
        if (word == word_lo) {
            v &= ~0ULL << (lo & 63);
        }
        if (v) {
            return (word << 6) + 63 - __builtin_clzll(v);
        }
        if (word == word_lo) {
            return 0;
        }
        word--;
        mask = ~0ULL;
    }
}

// Order of smallest block holding size bytes, or -1 if too large
static int orderForSize(uint32_t size)
{
    if (size <= AS_PAGE_SIZE) {
        return 0;
    }

    const int order = 32 - __builtin_clz(size - 1) - AS_PAGE_SHIFT;

    return order > AS_MAX_ORDER ? -1 : order;
}

// Walk down from the root to the leaf block (free or allocated) containing offset
static uint32_t findBlock(uint32_t offset, int* order_out)
{
    int order = AS_MAX_ORDER;
    uint32_t id = 1;

    while (isSplit(id, order)) {
        order--;
        id = NODE_AT(offset, order);
    }

    *order_out = order;
    return id;
}

// Return an allocated block to the free pool, merging with free buddies
static void releaseBlock(uint32_t id, int order)
{
    while (order < AS_MAX_ORDER && isFree(id ^ 1)) {
        unmarkFree(id ^ 1, order);
        id >>= 1;
        order++;
        unmarkSplit(id);
    }
    markFree(id, order);
}

// Page-align [start, start + size) outwards and convert to offsets. Returns false if outside the window
static bool rangeToOffsets(uint32_t start, uint32_t size, uint32_t* s, uint32_t* e)
{
    const uint64_t lo = start & ~(uint64_t)(AS_PAGE_SIZE - 1);
    const uint64_t hi = ((uint64_t)start + size + AS_PAGE_SIZE - 1) & ~(uint64_t)(AS_PAGE_SIZE - 1);

    if (size == 0 || lo < AS_BASE || hi > AS_BASE + AS_SIZE) {
        return false;
    }

    *s = (uint32_t)(lo - AS_BASE);
    *e = (uint32_t)(hi - AS_BASE);
    return true;
}

void addressSpaceInit(void)
{
    for (uint32_t i = 0; i < AS_NUM_NODES / 64; i++) {
        as.free[i] = 0;
    }
    for (uint32_t i = 0; i < AS_NUM_INNER / 64; i++) {
        as.split[i] = 0;
    }
    for (int i = 0; i < AS_NUM_ORDERS; i++) {
        as.free_count[i] = 0;
    }
    spinlock_init(&as.lock);
    NEWLIST(&alloc_list);

    markFree(1, AS_MAX_ORDER);
}

uint32_t addressSpaceAlloc(uint32_t size, const char *name)
{
    const int order = orderForSize(size);
    uint32_t id = 0;
    uint32_t top_offset = 0;
    int o = 0;

    if (size == 0 || order < 0) {
        return AS_INVALID;
    }

    spinlock_acquire(&as.lock);

    /*
     * Check every order large enough for the request, from the top of the window downwards, and take
     * the topmost free block among them. Free blocks never overlap, so the block with the highest start
     * also lies entirely above all others. A small hole low in the window is never used while there is
     * any room above it, which keeps the free range starting at AS_BASE as large as possible.
     */
    for (int i = order; i <= AS_MAX_ORDER; i++) {
        if (as.free_count[i] == 0) {
            continue;
        }

        const uint32_t candidate = findHighestSet(as.free, FIRST_ID(i), FIRST_ID(i) << 1);
        const uint32_t offset = NODE_OFFSET(candidate, i);

        if (id == 0 || offset > top_offset) {
            id = candidate;
            o = i;
            top_offset = offset;
        }
    }

    if (id == 0) {
        spinlock_release(&as.lock);
        return AS_INVALID;
    }

    // Split down to requested order, always keeping the upper half and freeing the lower one
    unmarkFree(id, o);
    while (o > order) {
        markSplit(id);
        o--;
        id <<= 1;
        markFree(id, o);
        id |= 1;
    }

    spinlock_release(&as.lock);

    struct Allocation *a = tlsf_malloc(tlsf, sizeof(struct Allocation));
    a->base = AS_BASE + NODE_OFFSET(id, order);
    a->size = size;
    a->name = name;
    ADDTAIL(&alloc_list, &a->a_N);

    return AS_BASE + NODE_OFFSET(id, order);
}

static bool fixedRangeAvailable(uint32_t id, int order, uint32_t s, uint32_t e)
{
    const uint32_t node_start = NODE_OFFSET(id, order);
    const uint32_t node_end = node_start + BLOCK_SIZE(order);

    if (node_end <= s || node_start >= e) {
        return true;
    }
    if (isFree(id)) {
        return true;
    }
    if (isSplit(id, order)) {
        return fixedRangeAvailable(id << 1, order - 1, s, e) &&
               fixedRangeAvailable((id << 1) | 1, order - 1, s, e);
    }
    return false;
}

static void fixedRangeReserve(uint32_t id, int order, uint32_t s, uint32_t e)
{
    const uint32_t node_start = NODE_OFFSET(id, order);
    const uint32_t node_end = node_start + BLOCK_SIZE(order);

    if (node_end <= s || node_start >= e) {
        return;
    }

    if (isFree(id)) {
        unmarkFree(id, order);

        // Completely covered - the node itself becomes an allocated block
        if (node_start >= s && node_end <= e) {
            return;
        }

        // Partially covered, split. Order 0 is never partially covered since the range is page aligned
        markSplit(id);
        markFree(id << 1, order - 1);
        markFree((id << 1) | 1, order - 1);
    }

    fixedRangeReserve(id << 1, order - 1, s, e);
    fixedRangeReserve((id << 1) | 1, order - 1, s, e);
}

uint32_t addressSpaceAllocFixed(uint32_t start, uint32_t size, const char *name)
{
    uint32_t s;
    uint32_t e;

    if (!rangeToOffsets(start, size, &s, &e)) {
        return AS_INVALID;
    }

    spinlock_acquire(&as.lock);

    // Check first, modify afterwards, so that a failed request leaves no trace
    if (!fixedRangeAvailable(1, AS_MAX_ORDER, s, e)) {
        spinlock_release(&as.lock);
        return AS_INVALID;
    }
    fixedRangeReserve(1, AS_MAX_ORDER, s, e);

    spinlock_release(&as.lock);

    struct Allocation *a = tlsf_malloc(tlsf, sizeof(struct Allocation));
    a->base = AS_BASE + s;
    a->size = e - s;
    a->name = name;
    ADDTAIL(&alloc_list, &a->a_N);

    return AS_BASE + s;
}

uint32_t addressSpaceFree(uint32_t address)
{
    uint32_t offset;
    uint32_t id;
    int order;

    if (address < AS_BASE || (address & (AS_PAGE_SIZE - 1))) {
        return 0;
    }
    offset = address - AS_BASE;

    spinlock_acquire(&as.lock);

    id = findBlock(offset, &order);

    // Double free, or address points into the middle of a block
    if (isFree(id) || NODE_OFFSET(id, order) != offset) {
        spinlock_release(&as.lock);
        return 0;
    }

    releaseBlock(id, order);

    spinlock_release(&as.lock);

    return BLOCK_SIZE(order);
}

int addressSpaceFreeRange(uint32_t start, uint32_t size)
{
    uint32_t s;
    uint32_t e;
    uint32_t offset;
    uint32_t id;
    int order;

    if (!rangeToOffsets(start, size, &s, &e)) {
        return 0;
    }

    spinlock_acquire(&as.lock);

    // Validate: the range must consist of whole allocated blocks only
    for (offset = s; offset < e; offset += BLOCK_SIZE(order)) {
        id = findBlock(offset, &order);
        if (isFree(id) || NODE_OFFSET(id, order) != offset || offset + BLOCK_SIZE(order) > e) {
            spinlock_release(&as.lock);
            return 0;
        }
    }

    /*
     * Release. Merging can only go through free buddies, and every block still pending in
     * the range is allocated, so walking from the start stays valid after each release.
     */
    for (offset = s; offset < e; offset += BLOCK_SIZE(order)) {
        id = findBlock(offset, &order);
        releaseBlock(id, order);
    }

    spinlock_release(&as.lock);

    return 1;
}

uint32_t addressSpaceFreeBytes(void)
{
    uint64_t total = 0;

    for (int o = 0; o <= AS_MAX_ORDER; o++) {
        total += (uint64_t)as.free_count[o] << (AS_PAGE_SHIFT + o);
    }

    return total > 0xffffffffULL ? 0xffffffffU : (uint32_t)total;
}

uint32_t addressSpaceLargestFree(void)
{
    for (int o = AS_MAX_ORDER; o >= 0; o--) {
        if (as.free_count[o]) {
            return BLOCK_SIZE(o);
        }
    }
    return 0;
}

uint32_t addressSpaceLowestAllocated(void)
{
    uint32_t id = 1;
    int order = AS_MAX_ORDER;

    spinlock_acquire(&as.lock);

    if (isFree(id)) {
        spinlock_release(&as.lock);
        return AS_INVALID;
    }

    /*
     * A split node never has two free children (they would have been merged), so every split subtree
     * holds at least one allocated block. Descend into the lower child unless it is free.
     */
    while (isSplit(id, order)) {
        order--;
        id <<= 1;
        if (isFree(id)) {
            id |= 1;
        }
    }

    spinlock_release(&as.lock);

    return AS_BASE + NODE_OFFSET(id, order);
}

uint32_t addressSpaceFreeAtBase(void)
{
    const uint32_t lowest = addressSpaceLowestAllocated();

    return lowest == AS_INVALID ? AS_SIZE : lowest - AS_BASE;
}

void addressSpaceDump(void)
{
    kprintf("[AS] Address space %08x-%08x, %u bytes free, largest block %u\n",
            (uint32_t)AS_BASE, (uint32_t)(AS_BASE + AS_SIZE - 1), addressSpaceFreeBytes(), addressSpaceLargestFree());
    kprintf("[AS] Lowest allocated address %08x, %u bytes free from base\n",
            addressSpaceLowestAllocated(), addressSpaceFreeAtBase());

    for (int o = AS_MAX_ORDER; o >= 0; o--) {
        if (as.free_count[o] == 0) {
            continue;
        }
        kprintf("[AS]   order %2d (%08x): %u free\n", o, BLOCK_SIZE(o), as.free_count[o]);
    }

    kprintf("[AS] List of assigned regions (in order of allocation):\n");
    struct Allocation *a;
    ForeachNode(&alloc_list, a) {
        kprintf("[AS]   Allocation 0x%08x - 0x%08x: %s\n", a->base, a->base + a->size - 1, a->name ? a->name : "");
    }
}
