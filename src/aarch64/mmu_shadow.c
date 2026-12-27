/*
    Copyright © 2026 Emu68 contributors, see AUTHORS

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

/*
    Shadow translation tables of the 68040 MMU. They map 68k logical addresses directly to real
    addresses and are used by CPU core 0 only. All entries can be dropped at any time, they are
    created again on demand by the data abort handler.

    Called with 68k registers live and from the data abort handler: this file is compiled with
    68k registers fixed and without the use of FPU/SIMD.
*/

#include <stdint.h>
#include <stdbool.h>
#include "mmu.h"
#include "support.h"
#include "tlsf.h"
#include <emu68/m68k/mmu040.h>
#include <emu68/m68k/mmu040_report.h>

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

#define ASID_USER           1ULL
#define ASID_SUPER          2ULL
#define ASID_RESERVED       3ULL
#define ASID_SHIFT          48

#define POOL_PAGES          1024
#define POOL_PAGES_MIN      64

struct table { uint64_t e[512]; };

struct shadow_space {
    struct table l1_low;        /* TTBR0 */
    struct table l1_high;       /* TTBR1: copy of the kernel table with own mapping of topmost 4GB */
    struct table l2[4];
};

static struct shadow_space shadow_space[2] __attribute__((aligned(4096)));
static struct table shadow_empty __attribute__((aligned(4096)));

extern struct table mmu_user_L1;
extern struct table mmu_kernel_L1;
extern volatile uint32_t mmu_map_generation;

/* Pool of L3 tables. Tables of one space form a list in pool_next */
static struct table *pool;
static uint64_t pool_phys;
static uint32_t pool_size;
static uint16_t pool_next[POOL_PAGES];
static uint16_t pool_free = 0xffff;
static uint16_t space_first[2] = { 0xffff, 0xffff };
static uint16_t space_last[2] = { 0xffff, 0xffff };
static uint8_t space_used[2];
static uint8_t space_nonglobal[2];

static uint32_t seen_generation;
static uint8_t current_super;

uint32_t mmu040_active;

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
        const struct table *t = (const struct table *)((d & DESC_OA_MASK) + PHYS_VIRT_OFFSET);
        d = t->e[(phys >> 21) & 511];

        if ((d & DESC_VALID) == 0)
            return;

        if ((d & DESC_TYPE_MASK) == DESC_TABLE)
        {
            t = (const struct table *)((d & DESC_OA_MASK) + PHYS_VIRT_OFFSET);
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

/* Main map changed (overlay, Zorro, ROM)? Everything made from it is not valid anymore */
void mmu040_check_map_changed(void)
{
    if (seen_generation != mmu_map_generation)
    {
        seen_generation = mmu_map_generation;

        if (mmu040_active)
        {
            mmu040_shadow_flush_all();
            /* Another memory or ROM may be visible at the same physical address */
            mmu040_code_changed(3, 0);
        }
    }
}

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

static void clear_table(struct table *t)
{
    for (int i = 0; i < 512; i++)
        ((volatile uint64_t *)t->e)[i] = 0;
}

static bool pool_init(void)
{
    if (pool != NULL)
        return true;

    for (uint32_t pages = POOL_PAGES; pages >= POOL_PAGES_MIN; pages /= 2)
    {
        pool = tlsf_malloc_aligned(tlsf, pages * sizeof(struct table), 4096);
        if (pool != NULL)
        {
            pool_size = pages;
            break;
        }
    }

    if (pool == NULL)
        return false;

    pool_phys = mmu_virt2phys((uintptr_t)pool);

    for (uint32_t i = 0; i < pool_size; i++)
        pool_next[i] = (i + 1 < pool_size) ? i + 1 : 0xffff;
    pool_free = 0;

    return true;
}

static struct table *pool_get(int space, uint64_t *phys)
{
    if (pool_free == 0xffff)
        return NULL;

    const uint16_t idx = pool_free;
    pool_free = pool_next[idx];

    pool_next[idx] = 0xffff;
    if (space_first[space] == 0xffff)
        space_first[space] = idx;
    else
        pool_next[space_last[space]] = idx;
    space_last[space] = idx;

    clear_table(&pool[idx]);
    *phys = pool_phys + idx * sizeof(struct table);

    return &pool[idx];
}

void mmu040_shadow_flush_space(bool super)
{
    const int s = super ? 1 : 0;

    REPORT(if (super) mmu040_report.flush_super++; else mmu040_report.flush_user++);

    for (int i = 0; i < 4; i++)
        if (space_used[s] & (1 << i))
            clear_table(&shadow_space[s].l2[i]);

    space_used[s] = 0;
    space_nonglobal[s] = 0;

    tlbi_asid(super ? ASID_SUPER : ASID_USER);

    /* Nothing refers to L3 tables of this space anymore, return them all */
    if (space_first[s] != 0xffff)
    {
        pool_next[space_last[s]] = pool_free;
        pool_free = space_first[s];
        space_first[s] = space_last[s] = 0xffff;
    }

    mmu040_fetch_flush();
}

void mmu040_shadow_flush_all(void)
{
    mmu040_shadow_flush_space(false);
    mmu040_shadow_flush_space(true);
}

/* Drop everything except of the spaces with global entries only */
void mmu040_shadow_flush_nonglobal(void)
{
    if (space_nonglobal[0])
        mmu040_shadow_flush_space(false);
    if (space_nonglobal[1])
        mmu040_shadow_flush_space(true);
    mmu040_fetch_flush();
}

/* Drop one 4K or 8K 68k page */
void mmu040_shadow_flush_page(uint32_t va, bool super)
{
    const int s = super ? 1 : 0;
    const uint32_t mask = mmu040_page_mask();

    va &= ~mask;

    for (uint32_t offset = 0; offset <= mask; offset += 4096)
    {
        const uint32_t addr = va + offset;
        const uint64_t d = shadow_space[s].l2[addr >> 30].e[(addr >> 21) & 511];

        /* A block is made for transparent translation only, it is not affected */
        if ((d & DESC_TYPE_MASK) != DESC_TABLE)
            continue;

        struct table *l3 = (struct table *)((d & DESC_OA_MASK) - pool_phys + (uintptr_t)pool);
        l3->e[(addr >> 12) & 511] = 0;
        tlbi_page(addr, super ? ASID_SUPER : ASID_USER);
    }

    mmu040_fetch_flush();
}

void mmu040_shadow_install(uint32_t va, bool super, const mmu040_xlat_t *x, const struct m68k_target *t)
{
    const int s = super ? 1 : 0;
    const uint64_t asid = super ? ASID_SUPER : ASID_USER;
    REPORT(mmu040_report.installs++);
    uint64_t desc = (t->desc & (DESC_OA_MASK | DESC_INHERIT_MASK | DESC_AP_RO)) | DESC_NG | DESC_PXN | DESC_UXN;

    if (!x->writable)
        desc |= DESC_AP_RO;

    uint64_t *e2 = &shadow_space[s].l2[va >> 30].e[(va >> 21) & 511];

    /*
        Region of transparent translation has at least 16MB. If the main map has a 2MB block here,
        the shadow tables can use it too. The offset of phys and va within 2MB is the same.
    */
    if (x->transparent && t->block && (*e2 & DESC_TYPE_MASK) != DESC_TABLE)
    {
        if (*e2 != 0)
        {
            *e2 = 0;
            tlbi_page(va, asid);
        }
        *e2 = (desc & ~0x1ff000ULL) | DESC_BLOCK;
        space_used[s] |= 1 << (va >> 30);
        sync_tables();
        return;
    }

    if ((*e2 & DESC_TYPE_MASK) != DESC_TABLE)
    {
        uint64_t phys = 0;
        struct table *l3 = pool_get(s, &phys);

        if (l3 == NULL)
        {
            /* Out of tables. Drop all of them and start again */
            mmu040_shadow_flush_all();
            l3 = pool_get(s, &phys);
        }

        if (*e2 != 0)
        {
            *e2 = 0;
            tlbi_page(va, asid);
        }

        (void)l3;
        sync_tables();
        *e2 = phys | DESC_TABLE;
        space_used[s] |= 1 << (va >> 30);
    }

    struct table *l3 = (struct table *)((*e2 & DESC_OA_MASK) - pool_phys + (uintptr_t)pool);
    uint64_t *e3 = &l3->e[(va >> 12) & 511];

    if (!x->transparent && (x->status & MMU040_SR_G) == 0)
        space_nonglobal[s] = 1;

    if (*e3 != 0)
    {
        *e3 = 0;
        tlbi_page(va, asid);
    }

    *e3 = desc | DESC_PAGE;
    sync_tables();
}

/*
    Change translation tables of this core. Lower half goes through an empty table and unused ASID,
    otherwise a speculative access could mix an old table with the new ASID or vice versa.
*/
static void load_tables(uint64_t ttbr0, uint64_t ttbr1)
{
    const uint64_t empty = mmu_virt2phys((uintptr_t)&shadow_empty) | (ASID_RESERVED << ASID_SHIFT);

    __asm__ volatile(
"       msr     TTBR0_EL1, %0   \n"
"       isb                     \n"
"       msr     TTBR1_EL1, %1   \n"
"       isb                     \n"
"       msr     TTBR0_EL1, %2   \n"
"       isb                     \n"::"r"(empty),"r"(ttbr1),"r"(ttbr0):"memory");
}

static uint64_t space_ttbr0[2];
static uint64_t space_ttbr1[2];

void mmu040_shadow_switch(bool super)
{
    const int s = super ? 1 : 0;

    if (!mmu040_active || current_super == s)
        return;

    current_super = s;
    mmu040_epoch_select(super);
    load_tables(space_ttbr0[s], space_ttbr1[s]);
}

bool mmu040_shadow_is_super(void)
{
    return current_super != 0;
}

/* Entry of the kernel L1 table was changed. Called from mmu.c, on any core */
void mmu040_kernel_l1_changed(int idx, uint64_t desc)
{
    if (idx < 508)
    {
        shadow_space[0].l1_high.e[idx] = desc;
        shadow_space[1].l1_high.e[idx] = desc;
    }
}

static void prepare_spaces(void)
{
    for (int s = 0; s < 2; s++)
    {
        struct shadow_space *sp = &shadow_space[s];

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

        space_ttbr0[s] = mmu_virt2phys((uintptr_t)&sp->l1_low) | ((s ? ASID_SUPER : ASID_USER) << ASID_SHIFT);
        space_ttbr1[s] = mmu_virt2phys((uintptr_t)&sp->l1_high);
    }

    sync_tables();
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
        if (!pool_init() || !mmu040_code_table_alloc())
        {
            kprintf("[MMU] No memory for the shadow tables, 68040 MMU stays off\n");
            return;
        }

        REPORT(mmu040_report.stage = 3);
        prepare_spaces();
        REPORT(mmu040_report.stage = 4);

        seen_generation = mmu_map_generation;
        current_super = 1;
        mmu040_active = 1;
        load_tables(space_ttbr0[1], space_ttbr1[1]);
        REPORT(mmu040_report.stage = 5);
        /* Entries of the main map are global, they would hide the shadow ones */
        tlbi_all_local();
        mmu040_shadow_flush_all();
        mmu040_epoch_init();
    }
    else
    {
        mmu040_shadow_flush_all();
        mmu040_active = 0;
        load_tables(mmu_virt2phys((uintptr_t)&mmu_user_L1), mmu_virt2phys((uintptr_t)&mmu_kernel_L1));
        tlbi_all_local();
    }
}
