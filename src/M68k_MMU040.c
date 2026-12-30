/*
    Copyright © 2026 Emu68 contributors, see AUTHORS

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

/*
    Table walker of the 68040 MMU. This is the only place where 68040 descriptors are interpreted.
    Called with 68k registers live and from the data abort handler: this file is compiled with
    68k registers fixed and without the use of FPU/SIMD.
*/

#include <stdint.h>
#include <stdbool.h>
#include "globals.h"
#include <emu68/m68k/mmu040.h>

#define DESC_RESIDENT       2       /* UDT: 2 and 3 are resident */
#define DESC_W              0x04
#define DESC_U              0x08
#define DESC_M              0x10
#define DESC_S              0x80
#define PDT_INVALID         0
#define PDT_INDIRECT        2

/* Bits of page descriptor reported in MMUSR without a change: G, U1, U0, S, CM, M */
#define PAGE_STATUS_MASK    0x07f0

static bool ttr_match(uint32_t ttr, uint32_t va, bool super)
{
    if ((ttr & MMU040_TTR_E) == 0)
        return false;

    /* S-field: 00 - user only, 01 - supervisor only, 1x - ignored */
    if ((ttr & 0x4000) == 0 && ((ttr & 0x2000) != 0) != super)
        return false;

    return ((va ^ ttr) & 0xff000000 & ~(ttr << 8)) == 0;
}

/* Translation (or write protection by TTR) is in use */
bool mmu040_wanted(void)
{
    const uint32_t protect = MMU040_TTR_E | MMU040_TTR_W;
    const struct M68KState *ctx = __m68k_state;

    /* Not requested by user? */
    if (!globals.m68k_mmu_enable)
        return false;

    return (ctx->TCR & MMU040_TC_E) ||
           (ctx->ITT0 & protect) == protect || (ctx->ITT1 & protect) == protect ||
           (ctx->DTT0 & protect) == protect || (ctx->DTT1 & protect) == protect;
}

mmu040_xlat_t mmu040_translate(uint32_t va, unsigned flags)
{
    const struct M68KState *ctx = __m68k_state;
    const bool write = (flags & MMU040_WRITE) != 0;
    const bool super = (flags & MMU040_SUPER) != 0;
    const bool fetch = (flags & MMU040_FETCH) != 0;
    const bool update = (flags & MMU040_PROBE) == 0;
    const bool page_8k = (ctx->TCR & MMU040_TC_P) != 0;
    mmu040_xlat_t x = { .phys = va, .status = 0, .result = MMU040_OK, .writable = 1, .transparent = 1 };

    const uint32_t ttr0 = fetch ? ctx->ITT0 : ctx->DTT0;
    const uint32_t ttr1 = fetch ? ctx->ITT1 : ctx->DTT1;
    uint32_t ttr = 0;

    if (ttr_match(ttr0, va, super))
        ttr = ttr0;
    else if (ttr_match(ttr1, va, super))
        ttr = ttr1;

    if (ttr != 0)
    {
        x.status = MMU040_SR_T | MMU040_SR_R;
        if (ttr & MMU040_TTR_W)
        {
            x.writable = 0;
            if (write)
                x.result = MMU040_WRITE_PROTECTED;
        }
        return x;
    }

    if ((ctx->TCR & MMU040_TC_E) == 0)
    {
        x.status = MMU040_SR_R;
        return x;
    }

    x.transparent = 0;
    x.writable = 0;
    x.result = MMU040_INVALID;

    uint32_t wp = 0;
    uint32_t addr = ((super ? ctx->SRP : ctx->URP) & 0xfffffe00) + ((va >> 25) << 2);

    /* Root and pointer level */
    for (int level = 0; level < 2; level++)
    {
        uint32_t desc = mmu040_phys_read32(addr);

        if ((desc & DESC_RESIDENT) == 0)
            return x;

        wp |= desc & DESC_W;

        if (update && (desc & DESC_U) == 0)
            mmu040_phys_write32(addr, desc | DESC_U);

        if (level == 0)
            addr = (desc & 0xfffffe00) + (((va >> 18) & 0x7f) << 2);
        else if (page_8k)
            addr = (desc & 0xffffff80) + (((va >> 13) & 0x1f) << 2);
        else
            addr = (desc & 0xffffff00) + (((va >> 12) & 0x3f) << 2);
    }

    /* Page level, with at most one indirection */
    uint32_t desc = mmu040_phys_read32(addr);

    if ((desc & 3) == PDT_INDIRECT)
    {
        addr = desc & ~3;
        desc = mmu040_phys_read32(addr);
        if ((desc & 3) == PDT_INDIRECT)
            return x;
    }

    if ((desc & 3) == PDT_INVALID)
        return x;

    wp |= desc & DESC_W;
    x.result = MMU040_OK;

    if ((desc & DESC_S) && !super)
        x.result = MMU040_SUPERVISOR_ONLY;
    else if (write && wp)
        x.result = MMU040_WRITE_PROTECTED;

    if (update)
    {
        uint32_t new_desc = desc | DESC_U;

        if (write && x.result == MMU040_OK)
            new_desc |= DESC_M;

        if (new_desc != desc)
        {
            mmu040_phys_write32(addr, new_desc);
            desc = new_desc;
        }
    }

    if (page_8k)
        x.phys = (desc & 0xffffe000) | (va & 0x1fff);
    else
        x.phys = (desc & 0xfffff000) | (va & 0x0fff);

    x.status = (desc & PAGE_STATUS_MASK) | wp | MMU040_SR_R;
    x.writable = (wp == 0 && (desc & DESC_M) != 0);

    return x;
}

void mmu040_ptest(uint32_t va, uint32_t fc, bool write)
{
    unsigned flags = 0;

    if (fc & 4)
        flags |= MMU040_SUPER;
    if ((fc & 3) == 2)
        flags |= MMU040_FETCH;
    if (write)
        flags |= MMU040_WRITE;

    mmu040_xlat_t x = mmu040_translate(va, flags);

    if (x.status & MMU040_SR_T)
        __m68k_state->MMUSR = x.status;
    else if (x.status & MMU040_SR_R)
        __m68k_state->MMUSR = (x.phys & 0xfffff000) | x.status;
    else
        __m68k_state->MMUSR = 0;
}
