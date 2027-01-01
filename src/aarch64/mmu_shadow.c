/*
    Copyright © 2026 Emu68 contributors, see AUTHORS

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

/*
    Shadow translation tables of the guest MMUs, see emu68/aarch64/shadow.h. They map logical
    addresses of a guest directly to real addresses. Each guest CPU has a context of its own,
    used on its core only. All entries can be dropped at any time, they are created again on
    demand by the data abort handler.

    The 68040 MMU uses the context m68k_shadow on CPU core 0, through the mmu040_shadow_*
    functions at the end of this file.

    Called with guest registers live and from the data abort handler: this file is compiled with
    68k registers fixed and without the use of FPU/SIMD.
*/

#include <stdint.h>
#include <stdbool.h>
#include "mmu.h"
#include "support.h"
#include "tlsf.h"
#include <emu68/aarch64/shadow.h>
#include <emu68/m68k/mmu040.h>

#define DESC_VALID          1ULL
#define DESC_TYPE_MASK      3ULL
#define DESC_BLOCK          1ULL
#define DESC_TABLE          3ULL
#define DESC_PAGE           3ULL
#define DESC_OA_MASK        0x0000fffffffff000ULL
#define DESC_AP_RO          0x080ULL
#define DESC_AP_EL0         0x040ULL
#define DESC_AF             0x400ULL
#define DESC_NG             0x800ULL
#define DESC_PXN            (1ULL << 53)
#define DESC_UXN            (1ULL << 54)
/* AttrIndx, NS, SH, AF - taken over from the main map */
#define DESC_INHERIT_MASK   0x73cULL

#define PHYS_VIRT_OFFSET    0xffffff9000000000ULL

#define ASID_SHIFT          48

struct shadow_table { uint64_t e[512]; };

struct shadow_space {
    struct shadow_table l1_low;     /* TTBR0 */
    struct shadow_table l1_high;    /* TTBR1: copy of the kernel table with own mapping of topmost 4GB */
    struct shadow_table l2[4];
};

/* Shared by all contexts, never written */
static struct shadow_table shadow_empty __attribute__((aligned(4096)));

/* Contexts which have been activated at least once, for shadow_kernel_l1_changed() */
#define MAX_CONTEXTS        2
static struct shadow_ctx * volatile contexts[MAX_CONTEXTS];

extern struct shadow_table mmu_user_L1;
extern struct shadow_table mmu_kernel_L1;
extern volatile uint32_t mmu_map_generation;

static inline void sync_tables(void)
{
    __asm__ volatile("dsb ishst; isb":::"memory");
}

static inline void tlbi_asid(uint64_t asid)
{
    __asm__ volatile("dsb nshst; tlbi aside1, %0; dsb nsh; isb"::"r"(asid << ASID_SHIFT):"memory");
}

static inline void tlbi_all_local(void)
{
    __asm__ volatile("dsb nshst; tlbi vmalle1; dsb nsh; isb":::"memory");
}

/* Drop the translation of given page and its two aliases */
static inline void tlbi_page(uint32_t va, uint64_t asid)
{
    const uint64_t page = (uint64_t)(va >> 12);

    __asm__ volatile("dsb nshst; tlbi vae1, %0; tlbi vae1, %1; tlbi vae1, %2; dsb nsh; isb"::
        "r"((asid << ASID_SHIFT) | page),
        "r"((asid << ASID_SHIFT) | page | (1ULL << 20)),
        "r"((asid << ASID_SHIFT) | page | 0xffffff00000ULL):"memory");
}

/*
    Find the 68k physical address in the main map. The result has a descriptor of 4K page which
    can be used in shadow tables, or 0 if there is nothing mapped and the address is on the bus.
*/
void m68k_phys_resolve(uint32_t phys, struct m68k_target *target)
{
    uint64_t d = mmu_user_L1.e[phys >> 30];

    target->desc = 0;
    target->block = 0;

    if ((d & DESC_VALID) == 0)
        return;

    if ((d & DESC_TYPE_MASK) == DESC_TABLE)
    {
        const struct shadow_table *t = (const struct shadow_table *)((d & DESC_OA_MASK) + PHYS_VIRT_OFFSET);
        d = t->e[(phys >> 21) & 511];

        if ((d & DESC_VALID) == 0)
            return;

        if ((d & DESC_TYPE_MASK) == DESC_TABLE)
        {
            t = (const struct shadow_table *)((d & DESC_OA_MASK) + PHYS_VIRT_OFFSET);
            d = t->e[(phys >> 12) & 511];

            if ((d & DESC_TYPE_MASK) != DESC_PAGE)
                return;
        }
        else
        {
            d += phys & 0x001ff000;
            target->block = 1;
        }
    }
    else
    {
        d += phys & 0x3ffff000;
        target->block = 1;
    }

    /*
        Without the access flag the page only marks a hole, as made for the debug port. ARM would
        take an abort on every access to it, no matter how often a shadow entry is made.
    */
    if ((d & DESC_AF) == 0)
    {
        target->block = 0;
        return;
    }

    target->desc = d | DESC_PAGE;
}

/*
    Call a function compiled with the normal ABI. It may use x12-x18, which hold 68k registers
    in the code calling us.
*/
extern void mmu040_call_c(uint64_t a, uint64_t b, uint64_t c, uint64_t d, void *func);
__asm__(
"       .globl  mmu040_call_c           \n"
"       .type   mmu040_call_c,%function \n"
"mmu040_call_c:                         \n"
"       stp     x12, x13, [sp, #-64]!   \n"
"       stp     x14, x15, [sp, #16]     \n"
"       stp     x16, x17, [sp, #32]     \n"
"       stp     x18, x30, [sp, #48]     \n"
"       blr     x4                      \n"
"       ldp     x14, x15, [sp, #16]     \n"
"       ldp     x16, x17, [sp, #32]     \n"
"       ldp     x18, x30, [sp, #48]     \n"
"       ldp     x12, x13, [sp], #64     \n"
"       ret                             \n"
);

/* aarch64/vectors.c */
extern void SYSBusRead(uint64_t phys, uint64_t size, uint64_t *out);
extern void SYSBusWrite(uint64_t phys, uint64_t size, uint64_t hi, uint64_t lo);

/* Access to 68k bus. Size is 1, 2, 4, 8 or 16; values shorter than 16 bytes are in the first item */
void mmu040_bus_read(uint32_t phys, unsigned size, uint64_t out[2])
{
    out[0] = out[1] = 0;
    mmu040_call_c(phys, size, (uintptr_t)out, 0, SYSBusRead);
}

void mmu040_bus_write(uint32_t phys, unsigned size, uint64_t hi, uint64_t lo)
{
    mmu040_call_c(phys, size, hi, lo, SYSBusWrite);
    mmu040_check_map_changed();
}

uint32_t mmu040_phys_read32(uint32_t phys)
{
    struct m68k_target t;

    m68k_phys_resolve(phys, &t);
    if (t.desc)
        return *(volatile uint32_t *)(M68K_PHYS_WINDOW + phys);

    uint64_t v[2];
    mmu040_bus_read(phys, 4, v);
    return v[0];
}

void mmu040_phys_write32(uint32_t phys, uint32_t value)
{
    struct m68k_target t;

    m68k_phys_resolve(phys, &t);
    if (t.desc && (t.desc & DESC_AP_RO) == 0)
        *(volatile uint32_t *)(M68K_PHYS_WINDOW + phys) = value;
    else
        mmu040_bus_write(phys, 4, value, 0);
}

/* --- Shadow tables of one context -------------------------------------------------------- */

static void clear_table(struct shadow_table *t)
{
    for (int i = 0; i < 512; i++)
        ((volatile uint64_t *)t->e)[i] = 0;
}

static inline struct shadow_table *pool_table(struct shadow_ctx *ctx, uint64_t desc)
{
    return (struct shadow_table *)((desc & DESC_OA_MASK) - ctx->pool_phys + (uintptr_t)ctx->pool);
}

static void dropped(struct shadow_ctx *ctx)
{
    if (ctx->dropped)
    {
        ctx->dropped();
        /*
            No tail call: an indirect sibcall must use x16 or x17, both are fixed for the 68k
            registers here and GCC fails in reload (ICE in lra-constraints).
        */
        __asm__ volatile("":::"memory");
    }
}

static void notify(struct shadow_ctx *ctx, unsigned event, uint32_t a, uint32_t b)
{
    if (ctx->notify)
    {
        ctx->notify(event, a, b);
        /* No tail call, see dropped() */
        __asm__ volatile("":::"memory");
    }
}

static bool alloc_memory(struct shadow_ctx *ctx)
{
    if (ctx->spaces == NULL)
    {
        struct shadow_space *spaces = tlsf_malloc_aligned(tlsf, ctx->nspaces * sizeof(struct shadow_space), 4096);

        if (spaces == NULL)
            return false;

        for (int s = 0; s < ctx->nspaces; s++)
        {
            clear_table(&spaces[s].l1_low);
            clear_table(&spaces[s].l1_high);
            for (int i = 0; i < 4; i++)
                clear_table(&spaces[s].l2[i]);
        }

        ctx->spaces = spaces;
        __asm__ volatile("dmb ish":::"memory");

        /* From now on shadow_kernel_l1_changed() keeps the copies of the kernel table up to date */
        for (int i = 0; i < MAX_CONTEXTS; i++)
        {
            if (contexts[i] == ctx)
                break;
            if (contexts[i] == NULL)
            {
                contexts[i] = ctx;
                break;
            }
        }
    }

    if (ctx->pool == NULL)
    {
        for (uint32_t pages = SHADOW_POOL_PAGES; pages >= SHADOW_POOL_PAGES_MIN; pages /= 2)
        {
            ctx->pool = tlsf_malloc_aligned(tlsf, pages * sizeof(struct shadow_table), 4096);
            if (ctx->pool != NULL)
            {
                ctx->pool_size = pages;
                break;
            }
        }

        if (ctx->pool == NULL)
            return false;

        ctx->pool_phys = mmu_virt2phys((uintptr_t)ctx->pool);

        for (uint32_t i = 0; i < ctx->pool_size; i++)
            ctx->pool_next[i] = (i + 1 < ctx->pool_size) ? i + 1 : 0xffff;
        ctx->pool_free = 0;
    }

    return true;
}

static struct shadow_table *pool_get(struct shadow_ctx *ctx, int space, uint64_t *phys)
{
    if (ctx->pool_free == 0xffff)
        return NULL;

    const uint16_t idx = ctx->pool_free;
    ctx->pool_free = ctx->pool_next[idx];

    ctx->pool_next[idx] = 0xffff;
    if (ctx->space_first[space] == 0xffff)
        ctx->space_first[space] = idx;
    else
        ctx->pool_next[ctx->space_last[space]] = idx;
    ctx->space_last[space] = idx;

    clear_table(&ctx->pool[idx]);
    *phys = ctx->pool_phys + idx * sizeof(struct shadow_table);

    ctx->space_tables[space]++;

    const uint32_t used = ctx->space_tables[0] + ctx->space_tables[1] + ctx->space_tables[2];
    if (used > ctx->pool_peak)
    {
        ctx->pool_peak = used;
        if (used >= 16 && (used & (used - 1)) == 0)
            notify(ctx, SHADOW_EV_POOL_PEAK, used, ctx->pool_size);
    }

    return &ctx->pool[idx];
}

void shadow_flush_space(struct shadow_ctx *ctx, int space)
{
    if (ctx->space_used[space] != 0)
        ctx->stats.space_flushes++;

    for (int i = 0; i < 4; i++)
        if (ctx->space_used[space] & (1 << i))
            clear_table(&ctx->spaces[space].l2[i]);

    ctx->space_used[space] = 0;
    ctx->space_nonglobal[space] = 0;

    tlbi_asid(ctx->asid[space]);

    /* Nothing refers to L3 tables of this space anymore, return them all */
    if (ctx->space_first[space] != 0xffff)
    {
        ctx->pool_next[ctx->space_last[space]] = ctx->pool_free;
        ctx->pool_free = ctx->space_first[space];
        ctx->space_first[space] = ctx->space_last[space] = 0xffff;
    }
    ctx->space_tables[space] = 0;

    dropped(ctx);
}

void shadow_flush_all(struct shadow_ctx *ctx)
{
    for (int s = 0; s < ctx->nspaces; s++)
        shadow_flush_space(ctx, s);
}

void shadow_flush_nonglobal(struct shadow_ctx *ctx)
{
    for (int s = 0; s < ctx->nspaces; s++)
        if (ctx->space_nonglobal[s])
            shadow_flush_space(ctx, s);
    dropped(ctx);
}

void shadow_flush_pages(struct shadow_ctx *ctx, int space, uint32_t va, uint32_t size)
{
    va &= ~(size - 1);
    ctx->stats.page_flushes++;

    /* Never activated: there is nothing to drop */
    if (ctx->spaces != NULL)
    {
        for (uint32_t offset = 0; offset < size; offset += 4096)
        {
            const uint32_t addr = va + offset;
            const uint64_t d = ctx->spaces[space].l2[addr >> 30].e[(addr >> 21) & 511];

            /* A block is made for transparent translation only, it is not affected */
            if ((d & DESC_TYPE_MASK) != DESC_TABLE)
                continue;

            pool_table(ctx, d)->e[(addr >> 12) & 511] = 0;
            tlbi_page(addr, ctx->asid[space]);
        }
    }

    dropped(ctx);
}

void shadow_install(struct shadow_ctx *ctx, int space, uint32_t va, uint64_t target_desc, bool block, unsigned flags)
{
    const uint64_t asid = ctx->asid[space];
    uint64_t desc = (target_desc & (DESC_OA_MASK | DESC_INHERIT_MASK | DESC_AP_RO)) | DESC_NG | DESC_PXN | DESC_UXN;

    if (!(flags & SHADOW_WRITABLE))
        desc |= DESC_AP_RO;

    uint64_t *e2 = &ctx->spaces[space].l2[va >> 30].e[(va >> 21) & 511];

    /*
        Large regions (transparent translation of the 68040 has at least 16MB): if the main map
        has a 2MB block here, the shadow tables can use it too. The offset of phys and va within
        2MB is the same.
    */
    if ((flags & SHADOW_LARGE) && block && (*e2 & DESC_TYPE_MASK) != DESC_TABLE)
    {
        if (*e2 != 0)
        {
            *e2 = 0;
            tlbi_page(va, asid);
        }
        *e2 = (desc & ~0x1ff000ULL) | DESC_BLOCK;
        ctx->space_used[space] |= 1 << (va >> 30);
        ctx->stats.blocks++;
        sync_tables();
        return;
    }

    if ((*e2 & DESC_TYPE_MASK) != DESC_TABLE)
    {
        uint64_t phys = 0;
        struct shadow_table *l3 = pool_get(ctx, space, &phys);

        if (l3 == NULL)
        {
            /* Out of tables. Drop all of them and start again */
            shadow_flush_all(ctx);
            ctx->stats.pool_full++;
            notify(ctx, SHADOW_EV_POOL_FULL, ctx->pool_size, ctx->stats.pool_full);
            l3 = pool_get(ctx, space, &phys);
        }

        if (*e2 != 0)
        {
            *e2 = 0;
            tlbi_page(va, asid);
        }

        (void)l3;
        sync_tables();
        *e2 = phys | DESC_TABLE;
        ctx->space_used[space] |= 1 << (va >> 30);
    }

    uint64_t *e3 = &pool_table(ctx, *e2)->e[(va >> 12) & 511];

    if (!(flags & SHADOW_GLOBAL))
        ctx->space_nonglobal[space] = 1;

    if (*e3 != 0)
    {
        *e3 = 0;
        tlbi_page(va, asid);
    }

    *e3 = desc | DESC_PAGE;
    ctx->stats.pages++;
    sync_tables();
}

/*
    Change translation tables of this core. Lower half goes through an empty table and unused ASID,
    otherwise a speculative access could mix an old table with the new ASID or vice versa.
*/
static void load_tables(struct shadow_ctx *ctx, uint64_t ttbr0, uint64_t ttbr1)
{
    const uint64_t empty = mmu_virt2phys((uintptr_t)&shadow_empty) | (ctx->asid_reserved << ASID_SHIFT);

    __asm__ volatile(
"       msr     TTBR0_EL1, %0   \n"
"       isb                     \n"
"       msr     TTBR1_EL1, %1   \n"
"       isb                     \n"
"       msr     TTBR0_EL1, %2   \n"
"       isb                     \n"::"r"(empty),"r"(ttbr1),"r"(ttbr0):"memory");
}

bool shadow_switch(struct shadow_ctx *ctx, int space)
{
    if (!ctx->active || ctx->current == space)
        return false;

    ctx->current = space;
    load_tables(ctx, ctx->space_ttbr0[space], ctx->space_ttbr1[space]);
    return true;
}

static inline uint64_t bench_cycles(void)
{
    uint64_t c;
    __asm__ volatile("isb; mrs %0, PMCCNTR_EL0" : "=r"(c) :: "memory");
    return c;
}

void shadow_switch_bench(struct shadow_ctx *ctx, int a, int b)
{
    enum { N = 1000 };
    const uint64_t empty = mmu_virt2phys((uintptr_t)&shadow_empty) | (ctx->asid_reserved << ASID_SHIFT);
    uint64_t ttbr0, ttbr1, t0, isb, same0, same1, to_empty, full, only0;

    if (!ctx->active)
        return;

    __asm__ volatile("mrs %0, TTBR0_EL1; mrs %1, TTBR1_EL1" : "=r"(ttbr0), "=r"(ttbr1));

    t0 = bench_cycles();
    for (int i = 0; i < N; i++)
        __asm__ volatile("isb" ::: "memory");
    isb = bench_cycles() - t0;

    /* Same value written again */
    t0 = bench_cycles();
    for (int i = 0; i < N; i++)
        __asm__ volatile("msr TTBR0_EL1, %0; isb" :: "r"(ttbr0) : "memory");
    same0 = bench_cycles() - t0;

    t0 = bench_cycles();
    for (int i = 0; i < N; i++)
        __asm__ volatile("msr TTBR1_EL1, %0; isb" :: "r"(ttbr1) : "memory");
    same1 = bench_cycles() - t0;

    /* TTBR0 to the empty table with the reserved ASID and back: ASID changes, TTBR1 stays */
    t0 = bench_cycles();
    for (int i = 0; i < N; i++)
        __asm__ volatile("msr TTBR0_EL1, %0; isb; msr TTBR0_EL1, %1; isb" :: "r"(empty), "r"(ttbr0) : "memory");
    to_empty = bench_cycles() - t0;

    /* The real switch, between a and b */
    t0 = bench_cycles();
    for (int i = 0; i < N; i++) {
        const int s = (i & 1) ? a : b;
        load_tables(ctx, ctx->space_ttbr0[s], ctx->space_ttbr1[s]);
    }
    full = bench_cycles() - t0;

    /* TTBR0 alone between a and b, TTBR1 of the space in use: not safe for the aliases, flushed below */
    load_tables(ctx, ctx->space_ttbr0[ctx->current], ctx->space_ttbr1[ctx->current]);
    t0 = bench_cycles();
    for (int i = 0; i < N; i++) {
        const int s = (i & 1) ? a : b;
        __asm__ volatile("msr TTBR0_EL1, %0; isb" :: "r"(ctx->space_ttbr0[s]) : "memory");
    }
    only0 = bench_cycles() - t0;

    /* Table base changes, ASID stays (that of a); ASID changes, table base stays (that of a). Flushed below */
    const uint64_t base_a = ctx->space_ttbr0[a] & ~(0xffffULL << ASID_SHIFT);
    const uint64_t base_b = ctx->space_ttbr0[b] & ~(0xffffULL << ASID_SHIFT);
    const uint64_t asid_a = ctx->asid[a] << ASID_SHIFT, asid_b = ctx->asid[b] << ASID_SHIFT;
    uint64_t base_only, asid_only;

    t0 = bench_cycles();
    for (int i = 0; i < N; i++)
        __asm__ volatile("msr TTBR0_EL1, %0; isb" :: "r"(((i & 1) ? base_a : base_b) | asid_a) : "memory");
    base_only = bench_cycles() - t0;

    t0 = bench_cycles();
    for (int i = 0; i < N; i++)
        __asm__ volatile("msr TTBR0_EL1, %0; isb" :: "r"(base_a | ((i & 1) ? asid_a : asid_b)) : "memory");
    asid_only = bench_cycles() - t0;

    load_tables(ctx, ctx->space_ttbr0[ctx->current], ctx->space_ttbr1[ctx->current]);
    tlbi_asid(ctx->asid[a]);
    tlbi_asid(ctx->asid[b]);
    tlbi_asid(ctx->asid_reserved);

    kprintf("[MMU] %s switch bench, cycles per operation (%d runs): isb %d, TTBR0 same+isb %d, TTBR1 same+isb %d, "
            "TTBR0 ASID change+isb %d, full switch %d, TTBR0 only switch %d, base only %d, ASID only %d\n", ctx->name, N,
            (int)(isb / N), (int)(same0 / N), (int)(same1 / N), (int)(to_empty / (2 * N)), (int)(full / N),
            (int)(only0 / N), (int)(base_only / N), (int)(asid_only / N));
}

void shadow_kernel_l1_changed(int idx, uint64_t desc)
{
    if (idx >= 508)
        return;

    for (int i = 0; i < MAX_CONTEXTS; i++)
    {
        struct shadow_ctx *ctx = contexts[i];

        if (ctx == NULL)
            break;

        for (int s = 0; s < ctx->nspaces; s++)
            ctx->spaces[s].l1_high.e[idx] = desc;
    }
}

static void prepare_spaces(struct shadow_ctx *ctx)
{
    for (int s = 0; s < ctx->nspaces; s++)
    {
        struct shadow_space *sp = &ctx->spaces[s];

        clear_table(&sp->l1_low);
        for (int i = 0; i < 508; i++)
            sp->l1_high.e[i] = mmu_kernel_L1.e[i];

        for (int i = 0; i < 4; i++)
        {
            clear_table(&sp->l2[i]);

            const uint64_t desc = mmu_virt2phys((uintptr_t)&sp->l2[i]) | DESC_TABLE;
            sp->l1_low.e[i] = desc;
            sp->l1_low.e[i + 4] = desc;
            sp->l1_high.e[i + 508] = desc;
        }

        ctx->space_ttbr0[s] = mmu_virt2phys((uintptr_t)&sp->l1_low) | (ctx->asid[s] << ASID_SHIFT);
        ctx->space_ttbr1[s] = mmu_virt2phys((uintptr_t)&sp->l1_high);
    }

    sync_tables();
}

bool shadow_activate(struct shadow_ctx *ctx, int space)
{
    if (ctx->active)
        return true;

    if (!alloc_memory(ctx))
        return false;

    prepare_spaces(ctx);
    ctx->stats.activations++;
    ctx->seen_generation = mmu_map_generation;
    ctx->current = space;
    ctx->active = 1;
    load_tables(ctx, ctx->space_ttbr0[space], ctx->space_ttbr1[space]);
    /* Entries of the main map are global, they would hide the shadow ones */
    tlbi_all_local();
    shadow_flush_all(ctx);

    return true;
}

void shadow_deactivate(struct shadow_ctx *ctx)
{
    if (!ctx->active)
        return;

    shadow_flush_all(ctx);
    ctx->active = 0;
    load_tables(ctx, mmu_virt2phys((uintptr_t)&mmu_user_L1), mmu_virt2phys((uintptr_t)&mmu_kernel_L1));
    tlbi_all_local();
}

bool shadow_map_changed(struct shadow_ctx *ctx)
{
    if (ctx->seen_generation == mmu_map_generation)
        return false;

    ctx->seen_generation = mmu_map_generation;

    if (!ctx->active)
        return false;

    shadow_flush_all(ctx);
    ctx->stats.map_changes++;
    notify(ctx, SHADOW_EV_MAP_CHANGED, ctx->stats.map_changes, 0);
    return true;
}

void shadow_log_stats(const struct shadow_ctx *ctx)
{
    if (ctx->pool == NULL)
    {
        kprintf("[MMU] %s shadow tables: never used\n", ctx->name);
        return;
    }

    kprintf("[MMU] %s shadow tables: %s, space %s, pool %d tables at %p (phys %p), in use %d+%d+%d, peak %d\n",
        ctx->name, ctx->active ? "active" : "inactive",
        ctx->current == SHADOW_SUPER ? "super" : ctx->current == SHADOW_REAL ? "real" : "user",
        ctx->pool_size, ctx->pool, ctx->pool_phys,
        ctx->space_tables[SHADOW_USER], ctx->space_tables[SHADOW_SUPER], ctx->space_tables[SHADOW_REAL], ctx->pool_peak);
    kprintf("[MMU] %s counters: activations %d, pages %d, blocks %d, page flushes %d, space flushes %d, pool full %d, map changes %d\n",
        ctx->name, ctx->stats.activations, ctx->stats.pages, ctx->stats.blocks, ctx->stats.page_flushes,
        ctx->stats.space_flushes, ctx->stats.pool_full, ctx->stats.map_changes);
}

/* --- 68040 MMU, CPU core 0 ---------------------------------------------------------------- */

#define ASID_68K_USER       1ULL
#define ASID_68K_SUPER      2ULL
#define ASID_68K_RESERVED   3ULL

static void m68k_notify(unsigned event, uint32_t a, uint32_t b)
{
    switch (event)
    {
        case SHADOW_EV_POOL_FULL:   mmu040_log(MMU040_EV_POOL_FULL, a, b, 0, 0); break;
        case SHADOW_EV_POOL_PEAK:   mmu040_log(MMU040_EV_POOL_PEAK, a, b, 0, 0); break;
        case SHADOW_EV_MAP_CHANGED: mmu040_log(MMU040_EV_MAP_CHANGED, a, 0, 0, 0); break;
    }
}

static struct shadow_ctx m68k_shadow = SHADOW_CTX_INIT("68040", ASID_68K_USER, ASID_68K_SUPER, ASID_68K_RESERVED,
                                                       mmu040_fetch_flush, m68k_notify);

uint32_t mmu040_active;

static inline int space_of(bool super)
{
    return super ? SHADOW_SUPER : SHADOW_USER;
}

/* Main map changed (overlay, Zorro, ROM)? Everything made from it is not valid anymore */
void mmu040_check_map_changed(void)
{
    /* Another memory or ROM may be visible at the same physical address */
    if (shadow_map_changed(&m68k_shadow))
        mmu040_code_changed(3, 0);
}

void mmu040_shadow_flush_space(bool super)
{
    shadow_flush_space(&m68k_shadow, space_of(super));
}

void mmu040_shadow_flush_all(void)
{
    shadow_flush_all(&m68k_shadow);
}

/* Drop everything except of the spaces with global entries only */
void mmu040_shadow_flush_nonglobal(void)
{
    shadow_flush_nonglobal(&m68k_shadow);
}

/* Drop one 4K or 8K 68k page */
void mmu040_shadow_flush_page(uint32_t va, bool super)
{
    shadow_flush_pages(&m68k_shadow, space_of(super), va, mmu040_page_mask() + 1);
}

void mmu040_shadow_install(uint32_t va, bool super, const mmu040_xlat_t *x, const struct m68k_target *t)
{
    unsigned flags = 0;

    if (x->writable)
        flags |= SHADOW_WRITABLE;
    if (x->transparent)
        flags |= SHADOW_LARGE | SHADOW_GLOBAL;
    else if (x->status & MMU040_SR_G)
        flags |= SHADOW_GLOBAL;

    shadow_install(&m68k_shadow, space_of(super), va, t->desc, t->block != 0, flags);
}

void mmu040_shadow_switch(bool super)
{
    if (shadow_switch(&m68k_shadow, space_of(super)))
        mmu040_epoch_select(super);
}

bool mmu040_shadow_is_super(void)
{
    return m68k_shadow.current != SHADOW_USER;
}

/* Normal C ABI only, see shadow_log_stats() */
void mmu040_shadow_log_stats(void)
{
    shadow_log_stats(&m68k_shadow);
}

/*
    Switch between the main map and shadow tables. Called with 68k context saved, supervisor mode is
    assumed - MMU registers cannot be changed in user mode.
*/
void mmu040_set_active(bool active)
{
    if ((mmu040_active != 0) == active)
        return;

    if (active)
    {
        if (!mmu040_code_table_alloc() || !shadow_activate(&m68k_shadow, SHADOW_SUPER))
        {
            kprintf("[MMU] No memory for the shadow tables, 68040 MMU stays off\n");
            return;
        }

        mmu040_active = 1;
        mmu040_epoch_init();

        if (mmu040_log_level >= 1)
            kprintf("[MMU] 68040 shadow tables on: pool %d tables, page size %dK, ASIDs %d/%d\n",
                m68k_shadow.pool_size, (mmu040_page_mask() + 1) / 1024, (int)ASID_68K_USER, (int)ASID_68K_SUPER);
    }
    else
    {
        shadow_deactivate(&m68k_shadow);
        mmu040_active = 0;

        if (mmu040_log_level >= 1)
            shadow_log_stats(&m68k_shadow);
    }
}
