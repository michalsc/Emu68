/*
    Copyright © 2027 Emu68 contributors, see AUTHORS

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

/*
    Address translation of the PowerPC 750, see emu68/ppc/ppc_mmu750.h.

    Used from the data abort handler of the PPC core with the PPC state live: this file is compiled
    with x13-x29 fixed and without the use of FPU/SIMD.
*/

#include <stdint.h>
#include <stdbool.h>
#include "support.h"
#include <emu68/m68k/mmu040.h>
#include <emu68/ppc/ppc_mmu750.h>

#define PTE_REFERENCED  0x00000100
#define PTE_CHANGED     0x00000080
#define PTE_WIMG        0x00000078
#define PTE_GUARDED     0x00000008

#define SEG_T            0x80000000
#define SEG_KS           0x40000000
#define SEG_KP           0x20000000
#define SEG_N            0x10000000

#define BATU_VS         0x00000002
#define BATU_VP         0x00000001

/* BAT protection is page protection with the key set */
static uint32_t protection(enum ppc750_access access, uint32_t entry, bool key)
{
    if (access == PPC750_FETCH && (entry & PTE_GUARDED))
        return PPC750_NO_EXECUTE;

    const uint32_t pp = entry & 3;

    if (key && pp == 0)
        return PPC750_PROTECTION;

    if (access == PPC750_STORE && (key ? pp != 2 : pp == 3))
        return PPC750_PROTECTION;

    return PPC750_OK;
}

/* Would a store to this page or block be allowed? */
static bool store_allowed(uint32_t entry, bool key)
{
    return protection(PPC750_STORE, entry, key) == PPC750_OK;
}

/* PTE group through the physical window of the main map, only if it is memory there */
static volatile uint64_t *window_pteg(uint32_t pa, void *arg)
{
    struct m68k_target t;

    (void)arg;

    m68k_phys_resolve(pa, &t);

    if (t.desc == 0)
        return 0;

    return (volatile uint64_t *)(M68K_PHYS_WINDOW + pa);
}

static void set_result(struct ppc750_result *r, uint32_t pa, uint32_t fault, uint32_t wimg, uint32_t block_mask,
                       bool writable, bool bat)
{
    r->pa = pa;
    r->fault = fault;
    r->wimg = wimg;
    r->block_mask = block_mask;
    r->writable = writable;
    r->bat = bat;
    r->real = 0;
}

/* Search of the hashed page table, primary and secondary PTE group */
static void walk(const struct ppc_mmu_regs *mmu, enum ppc750_access access, uint32_t ea, uint32_t vsid, bool key,
                 struct ppc750_result *r, ppc750_map_pteg map, void *arg)
{
    const uint32_t sdr1 = mmu->SDR1;
    const uint32_t mask = ((sdr1 & 0x1ff) << 10) | 0x3ff;
    uint32_t hash = (vsid & 0x7ffff) ^ ((ea >> 12) & 0xffff);
    uint32_t tag = 0x80000000 | ((vsid & 0xffffff) << 7) | ((ea >> 22) & 0x3f);

    for (int secondary = 0; secondary < 2; secondary++)
    {
        /* HTABORG has zeros where HTABMASK has ones, the hash is simply or-ed in */
        const uint32_t base = (sdr1 & 0xffff0000) | ((hash & mask) << 6);
        volatile uint64_t *group = map(base, arg);

        if (group != 0)
        {
            for (int i = 0; i < 8; i++)
            {
                /* Big endian: word 0 (V, VSID, H, API) is the upper half */
                uint64_t pair = __atomic_load_n(&group[i], __ATOMIC_ACQUIRE);

                while ((uint32_t)(pair >> 32) == tag)
                {
                    uint32_t entry = (uint32_t)pair;
                    const uint32_t fault = protection(access, entry, key);

                    /* A guarded page cannot be fetched from, nothing is recorded */
                    if (fault == PPC750_NO_EXECUTE) {
                        set_result(r, 0, fault, 0, 0, false, false);
                        return;
                    }

                    uint32_t bits = PTE_REFERENCED;
                    if (access == PPC750_STORE && fault == PPC750_OK)
                        bits |= PTE_CHANGED;

                    /* Another writer may replace the PTE meanwhile, compare both words again then */
                    if ((entry & bits) != bits)
                    {
                        const uint64_t updated = pair | bits;

                        if (!__atomic_compare_exchange_n(&group[i], &pair, updated, false,
                                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                            continue;

                        entry |= bits;
                    }

                    set_result(r, (entry & 0xfffff000) | (ea & 0xfff), fault, entry & PTE_WIMG, 0,
                        fault == PPC750_OK && store_allowed(entry, key) && (entry & PTE_CHANGED), false);
                    return;
                }
            }
        }

        hash = ~hash;
        tag |= 0x40;
    }

    set_result(r, 0, PPC750_NOT_FOUND, 0, 0, false, false);
}

void ppc750_translate(const struct ppc_mmu_regs *mmu, uint32_t msr, enum ppc750_access access, uint32_t ea,
                      struct ppc750_result *r, ppc750_map_pteg map, void *arg)
{
    const bool fetch = access == PPC750_FETCH;

    if (map == 0)
        map = window_pteg;

    if (!(msr & (fetch ? PPC750_MSR_IR : PPC750_MSR_DR)))
    {
        /* Real mode, addresses are physical. WIMG as in x86ume (M and G), not used by the shadow tables */
        set_result(r, ea, PPC750_OK, 0x18, 0, true, false);
        r->real = 1;
        return;
    }

    const bool user = (msr & PPC750_MSR_PR) != 0;
    const uint32_t *bat = fetch ? mmu->IBAT : mmu->DBAT;
    const uint32_t valid = user ? BATU_VP : BATU_VS;

    for (int i = 0; i < 16; i += 2)
    {
        const uint32_t upper = bat[i];

        if (!(upper & valid))
            continue;

        /* BL masks address bits 4-14, a BAT never covers more than one 256 MB segment */
        const uint32_t block_mask = 0xfffe0000 & ~((upper & 0x1ffc) << 15);

        if (((upper ^ ea) & block_mask) == 0)
        {
            const uint32_t lower = bat[i + 1];
            const uint32_t fault = protection(access, lower, true);

            set_result(r, (lower & block_mask) | (ea & ~block_mask), fault, lower & PTE_WIMG, block_mask,
                fault == PPC750_OK && store_allowed(lower, true), true);
            return;
        }
    }

    const uint32_t segment = mmu->SR[ea >> 28];

    if (fetch && (segment & (SEG_T | SEG_N))) {
        set_result(r, 0, PPC750_NO_EXECUTE, 0, 0, false, false);
        return;
    }

    if (segment & SEG_T) {
        set_result(r, 0, PPC750_DIRECT_STORE, 0, 0, false, false);
        return;
    }

    walk(mmu, access, ea, segment & 0x00ffffff, (segment & (user ? SEG_KP : SEG_KS)) != 0, r, map, arg);
}
