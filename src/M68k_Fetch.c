/*
    Copyright © 2026 Emu68 contributors, see AUTHORS

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

/*
    Reads of 68k instruction stream when the 68040 MMU is active. Called with 68k registers live:
    this file is compiled with 68k registers fixed and without the use of FPU/SIMD.
*/

#include <stdint.h>
#include <stdbool.h>
#include "cache.h"
#include <emu68/m68k/mmu040.h>

struct fetch_window {
    uint32_t tag;               /* logical page | valid | supervisor */
    uint32_t phys;
    const uint8_t *host;        /* NULL if the page is on the 68k bus */
};

#define TAG_VALID   2
#define TAG_SUPER   1

/* Separate windows for the interpreter and the JIT translator */
static struct fetch_window window[2];

uint32_t mmu040_jit_fetch;
uint32_t mmu040_jit_fetch_failed;
uint32_t mmu040_jit_fetch_addr;
uint32_t mmu040_jit_fetch_base;
struct mmu040_span mmu040_jit_span[MMU040_SPANS];
uint32_t mmu040_jit_spans;

extern void mmu040_bus_cache_flush(void);
extern void mmu040_call_c(uint64_t a, uint64_t b, uint64_t c, uint64_t d, void *func);

extern void SYSBusRead(uint64_t phys, uint64_t size, uint64_t *out);

static void bus_fetch16(uint64_t phys, uint64_t, uint16_t *out)
{
    /* The software cache covers the first 16MB only, above that it would read the address directly */
    if (phys >= 0x01000000)
    {
        uint64_t v[2] = { 0, 0 };
        SYSBusRead(phys, 2, v);
        *out = v[0];
        return;
    }

    /* Instruction cache is tagged with physical addresses, no translation here */
    const uint32_t saved = mmu040_jit_fetch;

    mmu040_jit_fetch = 0;
    *out = cache_read_16(ICACHE, phys);
    mmu040_jit_fetch = saved;
}

/* Translations of code pages for the JIT. Entries of older epochs are not valid */
#define CODE_TLB_SIZE   256

static struct {
    uint32_t tag;               /* logical page | valid | supervisor */
    uint32_t phys;
    uint32_t epoch;
} code_tlb[CODE_TLB_SIZE];

static uint32_t code_tlb_epoch;

/* Units were made from pages which are not global: user, supervisor */
uint32_t mmu040_code_nonglobal[2];

void mmu040_fetch_flush(void)
{
    code_tlb_epoch++;
    window[0].tag = 0;
    window[1].tag = 0;
    mmu040_bus_cache_flush();
}

static bool window_load(struct fetch_window *w, uint32_t va)
{
    const bool super = mmu040_shadow_is_super();
    const uint32_t tag = (va & 0xfffff000) | TAG_VALID | (super ? TAG_SUPER : 0);

    if (w->tag == tag)
        return true;

    mmu040_xlat_t x = mmu040_translate(va, MMU040_FETCH | (super ? MMU040_SUPER : 0));

    if (x.result != MMU040_OK)
        return false;

    struct m68k_target t;
    m68k_phys_resolve(x.phys, &t);

    w->phys = x.phys & 0xfffff000;
    w->host = t.desc ? (const uint8_t *)(M68K_PHYS_WINDOW + w->phys) : NULL;
    w->tag = tag;

    return true;
}

static uint16_t window_read16(const struct fetch_window *w, uint32_t va)
{
    const uint32_t offset = va & 0xfff;

    if (w->host)
        return *(const uint16_t *)(w->host + offset);

    uint16_t value = 0;
    mmu040_call_c(w->phys + offset, 0, (uintptr_t)&value, 0, bus_fetch16);
    return value;
}

/*
    Get a pointer to size bytes (2 or 4) of instruction stream. The pointer has to be used
    immediately. Raises an access fault if va is not accessible.
*/
const void *mmu040_fetch(uint32_t va, unsigned size)
{
    static uint16_t bounce[8][2] __attribute__((aligned(4)));
    static uint8_t bounce_idx;

    struct fetch_window *w = &window[0];
    const uint32_t fault_ssw = SSW_ATC | SSW_RW | SSW_SIZE_LONG | 2;

    if (!window_load(w, va))
        mmu040_abort_insn(va, fault_ssw | (mmu040_shadow_is_super() ? 4 : 0));

    if (w->host && (va & 0xfff) + size <= 4096)
        return w->host + (va & 0xfff);

    uint16_t *out = bounce[bounce_idx++ & 7];

    out[0] = window_read16(w, va);

    if (size > 2)
    {
        if (!window_load(w, va + 2))
            mmu040_abort_insn(va + 2, fault_ssw | (mmu040_shadow_is_super() ? 4 : 0));
        out[1] = window_read16(w, va + 2);
    }

    return out;
}

/*
    Read for the JIT translator. Never raises a fault, the address which could not be read is
    remembered and opcode of ILLEGAL is returned instead.
*/
uint16_t mmu040_jit_read16(uint32_t va)
{
    struct fetch_window *w = &window[1];
    bool readable = true;

    /*
        The code of the unit depends on everything what was read here, so all of it has to be
        covered by the checksum. The look-ahead must not go to a page which is not used yet, only
        the instruction being translated can do it.
    */
    if (mmu040_jit_fetch)
    {
        struct mmu040_span *span = NULL;

        for (uint32_t i = 0; i < mmu040_jit_spans; i++)
        {
            if (((va ^ mmu040_jit_span[i].low) & 0xfffff000) == 0)
            {
                span = &mmu040_jit_span[i];
                break;
            }
        }

        if (span == NULL)
            readable = mmu040_jit_spans < MMU040_SPANS && va - mmu040_jit_fetch_base < 24;

        if (readable && window_load(w, va))
        {
            if (span == NULL)
            {
                span = &mmu040_jit_span[mmu040_jit_spans++];
                span->low = va;
                span->high = va + 2;
            }

            if (va < span->low)
                span->low = va;
            if (va + 2 > span->high)
                span->high = va + 2;

            return window_read16(w, va);
        }
    }

    if (!readable || !window_load(w, va))
    {
        /* Words of the instruction itself matter more than what the look-ahead has tried to read */
        if (!mmu040_jit_fetch_failed || va - mmu040_jit_fetch_base < mmu040_jit_fetch_addr - mmu040_jit_fetch_base)
        {
            mmu040_jit_fetch_failed = 1;
            mmu040_jit_fetch_addr = va;
        }
        return 0x4afc;
    }

    return window_read16(w, va);
}

/* Can the unit be continued with code at this address? */
bool mmu040_jit_page_known(uint32_t va)
{
    uint32_t phys;

    for (uint32_t i = 0; i < mmu040_jit_spans; i++)
        if (((va ^ mmu040_jit_span[i].low) & 0xfffff000) == 0)
            return true;

    return mmu040_jit_spans < MMU040_UNIT_PAGES && mmu040_jit_translate(va, mmu040_shadow_is_super(), &phys);
}

/* Pointer to the code at given address for the current space, NULL if it is not in memory */
const uint8_t *mmu040_jit_host(uint32_t va)
{
    struct fetch_window *w = &window[1];

    if (!window_load(w, va) || w->host == NULL)
        return NULL;

    return w->host + (va & 0xfff);
}

/* Physical page of the code at given address, false if the code is not accessible */
bool mmu040_jit_translate(uint32_t va, bool super, uint32_t *phys)
{
    const uint32_t tag = (va & 0xfffff000) | TAG_VALID | (super ? TAG_SUPER : 0);
    const uint32_t idx = (va >> 12) & (CODE_TLB_SIZE - 1);

    if (code_tlb[idx].tag == tag && code_tlb[idx].epoch == code_tlb_epoch)
    {
        *phys = code_tlb[idx].phys;
        return true;
    }

    mmu040_xlat_t x = mmu040_translate(va, MMU040_FETCH | (super ? MMU040_SUPER : 0));

    *phys = x.phys & 0xfffff000;

    if (x.result == MMU040_OK)
    {
        code_tlb[idx].tag = tag;
        code_tlb[idx].phys = *phys;
        code_tlb[idx].epoch = code_tlb_epoch;

        if (!x.transparent && (x.status & MMU040_SR_G) == 0)
            mmu040_code_nonglobal[super ? 1 : 0] = 1;
    }

    return x.result == MMU040_OK;
}
