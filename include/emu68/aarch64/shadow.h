/*
    Copyright © 2026 Emu68 contributors, see AUTHORS

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#ifndef EMU68_AARCH64_SHADOW_H
#define EMU68_AARCH64_SHADOW_H

/*
    Shadow translation tables of a guest MMU. One context per guest CPU: it maps the logical
    addresses of that guest directly to real addresses, in two spaces (user and supervisor), each
    with an ASID of its own. All entries can be dropped at any time, the data abort handler of the
    guest creates them again.

    A context is used only by the CPU core of its guest: the TLB maintenance here is not
    broadcast. Only shadow_kernel_l1_changed() may be called from any core.
*/

#include <stdint.h>
#include <stdbool.h>

#define SHADOW_USER             0
#define SHADOW_SUPER            1
#define SHADOW_REAL             2   /* translation off, only in contexts with three spaces */
#define SHADOW_MAX_SPACES       3

#define SHADOW_POOL_PAGES       1024
#define SHADOW_POOL_PAGES_MIN   64

/* Flags for shadow_install() */
#define SHADOW_WRITABLE         1   /* stores are allowed */
#define SHADOW_LARGE            2   /* a 2MB block may be used if the main map has one there */
#define SHADOW_GLOBAL           4   /* the page is not dropped by shadow_flush_nonglobal() */

/* Events passed to the notify callback of a context */
#define SHADOW_EV_POOL_FULL     1   /* a: tables in the pool, b: how often it happened. All entries were dropped */
#define SHADOW_EV_POOL_PEAK     2   /* a: tables in use (a power of two), b: tables in the pool */
#define SHADOW_EV_MAP_CHANGED   3   /* a: how often it happened. All entries were dropped */

/* Counters of a context, for the log */
struct shadow_stats {
    uint32_t                pages;          /* 4K entries made */
    uint32_t                blocks;         /* 2MB entries made */
    uint32_t                page_flushes;   /* shadow_flush_pages() calls */
    uint32_t                space_flushes;  /* spaces dropped completely */
    uint32_t                pool_full;      /* pool was empty, everything was dropped */
    uint32_t                map_changes;    /* main map changed, everything was dropped */
    uint32_t                activations;
};

struct shadow_space;
struct shadow_table;

struct shadow_ctx {
    /* Set up by the owner, see SHADOW_CTX_INIT */
    const char *            name;
    uint8_t                 nspaces;        /* 2: user and supervisor, 3: also real */
    uint64_t                asid[SHADOW_MAX_SPACES];
    uint64_t                asid_reserved;  /* used while TTBR0 is switched */
    void                    (*dropped)(void);   /* called after translations were dropped, may be NULL */
    void                    (*notify)(unsigned event, uint32_t a, uint32_t b);  /* SHADOW_EV_*, may be NULL */

    /* Allocated on the first activation */
    struct shadow_space *   spaces;         /* [SHADOW_USER], [SHADOW_SUPER] (and [SHADOW_REAL]) */
    struct shadow_table *   pool;           /* L3 tables */
    uint64_t                pool_phys;
    uint32_t                pool_size;

    uint32_t                seen_generation;
    uint8_t                 active;
    uint8_t                 current;        /* space in use */
    uint8_t                 space_used[SHADOW_MAX_SPACES];      /* bit n: entries in the n-th GB */
    uint8_t                 space_nonglobal[SHADOW_MAX_SPACES];
    uint16_t                pool_free;
    uint16_t                space_first[SHADOW_MAX_SPACES];     /* L3 tables of a space form a list in pool_next */
    uint16_t                space_last[SHADOW_MAX_SPACES];
    uint16_t                pool_next[SHADOW_POOL_PAGES];
    uint64_t                space_ttbr0[SHADOW_MAX_SPACES];
    uint64_t                space_ttbr1[SHADOW_MAX_SPACES];

    uint16_t                space_tables[SHADOW_MAX_SPACES];    /* L3 tables in use by the space */
    uint32_t                pool_peak;          /* most L3 tables in use at once */
    struct shadow_stats     stats;
};

#define SHADOW_CTX_INIT(_name, _asid_user, _asid_super, _asid_reserved, _dropped, _notify) { \
    .name = (_name),                                                \
    .nspaces = 2,                                                   \
    .asid = { (_asid_user), (_asid_super), 0 },                     \
    .asid_reserved = (_asid_reserved),                              \
    .dropped = (_dropped),                                          \
    .notify = (_notify),                                            \
    .pool_free = 0xffff,                                            \
    .space_first = { 0xffff, 0xffff, 0xffff },                      \
    .space_last = { 0xffff, 0xffff, 0xffff },                       \
}

/* Context with a third space for accesses with translation off (identity) */
#define SHADOW_CTX_INIT3(_name, _asid_user, _asid_super, _asid_real, _asid_reserved, _dropped, _notify) { \
    .name = (_name),                                                \
    .nspaces = 3,                                                   \
    .asid = { (_asid_user), (_asid_super), (_asid_real) },          \
    .asid_reserved = (_asid_reserved),                              \
    .dropped = (_dropped),                                          \
    .notify = (_notify),                                            \
    .pool_free = 0xffff,                                            \
    .space_first = { 0xffff, 0xffff, 0xffff },                      \
    .space_last = { 0xffff, 0xffff, 0xffff },                       \
}

/*
    Start using the shadow tables on this core, with the given space. Memory is allocated on the
    first call. Returns false if there is not enough of it, nothing is changed then.
*/
bool shadow_activate(struct shadow_ctx *ctx, int space);

/* Drop all shadow entries and go back to the main map on this core */
void shadow_deactivate(struct shadow_ctx *ctx);

/* Use the other space. Returns true if it was changed */
bool shadow_switch(struct shadow_ctx *ctx, int space);

/* Debug: cycles of the parts of a switch between spaces a and b, printed. The context has to be active. */
void shadow_switch_bench(struct shadow_ctx *ctx, int a, int b);

/*
    Map one 4K page of logical address va. desc is the descriptor of the main map for the
    destination, block is true if the main map has a 2MB block there (see m68k_phys_resolve).
*/
void shadow_install(struct shadow_ctx *ctx, int space, uint32_t va, uint64_t desc, bool block, unsigned flags);

/* Drop the pages from va (rounded down to size) up to va + size, size a multiple of 4K */
void shadow_flush_pages(struct shadow_ctx *ctx, int space, uint32_t va, uint32_t size);
void shadow_flush_space(struct shadow_ctx *ctx, int space);
void shadow_flush_all(struct shadow_ctx *ctx);
/* Drop the spaces which have entries without SHADOW_GLOBAL */
void shadow_flush_nonglobal(struct shadow_ctx *ctx);

/*
    Did the main map change (overlay, Zorro, ROM) since the last call? If it did and the context
    is active, all entries are dropped and true is returned.
*/
bool shadow_map_changed(struct shadow_ctx *ctx);

/*
    Print the state and counters of the context with kprintf. Only where the normal C ABI may be
    used, i.e. not with live guest registers and not from the abort handler.
*/
void shadow_log_stats(const struct shadow_ctx *ctx);

/* Entry of the kernel L1 table was changed. Called from mmu.c, on any core */
void shadow_kernel_l1_changed(int idx, uint64_t desc);

#endif /* EMU68_AARCH64_SHADOW_H */
