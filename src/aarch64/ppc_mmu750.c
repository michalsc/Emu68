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
#include "tlsf.h"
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

/* --- Self test --------------------------------------------------------------------------- */

/* Page table of the test at this physical address, placed in a buffer of its own */
#define TEST_HTAB       0x01000000
#define TEST_HTAB_SIZE  0x10000     /* HTABMASK 0: 1024 groups */

static volatile uint64_t *test_pteg(uint32_t pa, void *arg)
{
    if (pa < TEST_HTAB || pa >= TEST_HTAB + TEST_HTAB_SIZE)
        return 0;

    return (volatile uint64_t *)((uintptr_t)arg + (pa - TEST_HTAB));
}

static uint64_t *test_group(uint64_t *htab, uint32_t vsid, uint32_t ea, bool secondary)
{
    uint32_t hash = (vsid & 0x7ffff) ^ ((ea >> 12) & 0xffff);

    if (secondary)
        hash = ~hash;

    return htab + 8 * (hash & 0x3ff);
}

static void test_pte(uint64_t *htab, uint32_t vsid, uint32_t ea, bool secondary, int slot, uint32_t rpn, uint32_t low)
{
    const uint32_t word0 = 0x80000000 | (vsid << 7) | (secondary ? 0x40 : 0) | ((ea >> 22) & 0x3f);

    test_group(htab, vsid, ea, secondary)[slot] = ((uint64_t)word0 << 32) | (rpn & 0xfffff000) | low;
}

static uint32_t test_low(uint64_t *htab, uint32_t vsid, uint32_t ea, bool secondary, int slot)
{
    return (uint32_t)test_group(htab, vsid, ea, secondary)[slot];
}

static int failures;

static void check(const char *what, const struct ppc750_result *r, uint32_t fault, uint32_t pa, int writable)
{
    bool ok = r->fault == fault;

    if (fault == PPC750_OK) {
        ok = ok && r->pa == pa;
        if (writable >= 0)
            ok = ok && r->writable == writable;
    }

    if (!ok) {
        failures++;
        kprintf("[PPC] MMU self test FAILED: %s: fault %08x pa %08x writable %d, expected %08x %08x %d\n",
            what, r->fault, r->pa, r->writable, fault, pa, writable);
    }
}

static void check_bits(const char *what, uint32_t low, uint32_t bits, uint32_t expected)
{
    if ((low & bits) != expected) {
        failures++;
        kprintf("[PPC] MMU self test FAILED: %s: R/C %03x, expected %03x\n", what, low & bits, expected);
    }
}

int ppc750_selftest(void)
{
    uint64_t *htab = tlsf_malloc(tlsf, TEST_HTAB_SIZE);
    struct ppc_mmu_regs mmu;
    struct ppc750_result r;
    const uint32_t sup = PPC750_MSR_DR | PPC750_MSR_IR;
    const uint32_t usr = sup | PPC750_MSR_PR;
    const uint32_t vsid = 0x123456;

    if (htab == 0) {
        kprintf("[PPC] MMU self test: no memory\n");
        return 1;
    }

    failures = 0;

    for (uint32_t i = 0; i < TEST_HTAB_SIZE / 8; i++)
        htab[i] = 0;

    for (int i = 0; i < 16; i++)
        mmu.SR[i] = 0;
    for (int i = 0; i < 16; i++)
        mmu.IBAT[i] = mmu.DBAT[i] = 0;
    mmu.SDR1 = TEST_HTAB;

#define T(what, m, acc, ea, fault, pa, wr) \
    do { ppc750_translate(&mmu, (m), (acc), (ea), &r, test_pteg, htab); check((what), &r, (fault), (pa), (wr)); } while (0)

    /* Real mode */
    T("real mode load", 0, PPC750_LOAD, 0x12345678, PPC750_OK, 0x12345678, 1);
    T("real mode fetch", PPC750_MSR_DR, PPC750_FETCH, 0x00001000, PPC750_OK, 0x00001000, 1);

    /* DBAT0: 0x80000000, 128 KB, supervisor only, read/write, to 0x00100000 */
    mmu.DBAT[0] = 0x80000000 | (0 << 2) | BATU_VS;
    mmu.DBAT[1] = 0x00100000 | 0x10 | 2;
    T("BAT load", sup, PPC750_LOAD, 0x80001234, PPC750_OK, 0x00101234, 1);
    T("BAT store", sup, PPC750_STORE, 0x8001fffc, PPC750_OK, 0x0011fffc, 1);
    T("BAT end", sup, PPC750_LOAD, 0x80020000, PPC750_NOT_FOUND, 0, -1);
    T("BAT user", usr, PPC750_LOAD, 0x80001234, PPC750_NOT_FOUND, 0, -1);

    /* DBAT1: 0x90000000, 256 MB, user and supervisor, read only */
    mmu.DBAT[2] = 0x90000000 | (0x7ff << 2) | BATU_VS | BATU_VP;
    mmu.DBAT[3] = 0x20000000 | 1;
    T("BAT 256MB load", usr, PPC750_LOAD, 0x9abcdef0, PPC750_OK, 0x2abcdef0, 0);
    T("BAT read only store", usr, PPC750_STORE, 0x9abcdef0, PPC750_PROTECTION, 0, -1);
    if (r.block_mask != 0xf0000000) {
        failures++;
        kprintf("[PPC] MMU self test FAILED: BAT 256MB block mask %08x\n", r.block_mask);
    }

    /* DBAT2: no access */
    mmu.DBAT[4] = 0xa0000000 | BATU_VS;
    mmu.DBAT[5] = 0x30000000 | 0;
    T("BAT no access", sup, PPC750_LOAD, 0xa0000010, PPC750_PROTECTION, 0, -1);

    /* IBAT is not used for data, DBAT not for fetches */
    T("DBAT not for fetch", sup, PPC750_FETCH, 0x80001234, PPC750_NOT_FOUND, 0, -1);

    /* Pages: segment 1, Ks = 0, Kp = 1 */
    mmu.SR[1] = SEG_KP | vsid;
    test_pte(htab, vsid, 0x10005000, false, 3, 0x00abc000, 2);     /* PP 2: read/write */
    test_pte(htab, vsid, 0x10006000, true, 7, 0x00def000, 3);      /* secondary, PP 3: read only */
    test_pte(htab, vsid, 0x10007000, false, 0, 0x00aaa000, 1);     /* PP 1 */
    test_pte(htab, vsid, 0x10008000, false, 1, 0x00bbb000, 0);     /* PP 0 */
    test_pte(htab, vsid, 0x10009000, false, 2, 0x00ccc000, 0x8 | 2);  /* guarded, read/write */

    T("page load", sup, PPC750_LOAD, 0x10005678, PPC750_OK, 0x00abc678, 0);
    check_bits("page load R", test_low(htab, vsid, 0x10005000, false, 3), 0x180, 0x100);
    T("page store", sup, PPC750_STORE, 0x10005678, PPC750_OK, 0x00abc678, 1);
    check_bits("page store C", test_low(htab, vsid, 0x10005000, false, 3), 0x180, 0x180);
    T("page load after C", sup, PPC750_LOAD, 0x10005000, PPC750_OK, 0x00abc000, 1);
    T("page user store PP 2", usr, PPC750_STORE, 0x10005004, PPC750_OK, 0x00abc004, 1);

    T("secondary load", sup, PPC750_LOAD, 0x10006abc, PPC750_OK, 0x00defabc, 0);
    T("PP 3 store", sup, PPC750_STORE, 0x10006abc, PPC750_PROTECTION, 0, -1);
    check_bits("PP 3 store R, no C", test_low(htab, vsid, 0x10006000, true, 7), 0x180, 0x100);

    T("PP 1 supervisor store", sup, PPC750_STORE, 0x10007000, PPC750_OK, 0x00aaa000, 1);
    T("PP 1 user load", usr, PPC750_LOAD, 0x10007000, PPC750_OK, 0x00aaa000, -1);
    T("PP 1 user store", usr, PPC750_STORE, 0x10007000, PPC750_PROTECTION, 0, -1);

    T("PP 0 supervisor load", sup, PPC750_LOAD, 0x10008000, PPC750_OK, 0x00bbb000, 0);
    T("PP 0 user load", usr, PPC750_LOAD, 0x10008000, PPC750_PROTECTION, 0, -1);

    T("guarded load", sup, PPC750_LOAD, 0x10009000, PPC750_OK, 0x00ccc000, 0);
    T("guarded fetch", sup, PPC750_FETCH, 0x10009000, PPC750_NO_EXECUTE, 0, -1);

    T("page not found", sup, PPC750_LOAD, 0x1000a000, PPC750_NOT_FOUND, 0, -1);
    T("other VSID", sup, PPC750_LOAD, 0x20005678, PPC750_NOT_FOUND, 0, -1);

    /* Segment with N set: no fetch, data fine */
    mmu.SR[1] |= SEG_N;
    T("N segment fetch", sup, PPC750_FETCH, 0x10005000, PPC750_NO_EXECUTE, 0, -1);
    T("N segment load", sup, PPC750_LOAD, 0x10005000, PPC750_OK, 0x00abc000, -1);

    /* Direct-store segment */
    mmu.SR[2] = SEG_T | 0x1234;
    T("direct store load", sup, PPC750_LOAD, 0x20000000, PPC750_DIRECT_STORE, 0, -1);
    T("direct store fetch", sup, PPC750_FETCH, 0x20000000, PPC750_NO_EXECUTE, 0, -1);

    /* A BAT wins over the page table */
    mmu.DBAT[6] = 0x10000000 | BATU_VS;
    mmu.DBAT[7] = 0x05500000 | 2;
    T("BAT over page", sup, PPC750_LOAD, 0x10005678, PPC750_OK, 0x05505678, 1);

    /* A PTE group holds entries of other VSIDs too, the tag tells them apart */
    mmu.DBAT[6] = 0;
    mmu.SR[3] = vsid ^ 0x5;
    test_pte(htab, vsid ^ 0x5, 0x30000000, false, 5, 0x00777000, 2);
    T("other segment, same group", sup, PPC750_LOAD, 0x30000000, PPC750_OK, 0x00777000, 0);

#undef T

    tlsf_free(tlsf, htab);

    if (failures == 0)
        kprintf("[PPC] MMU self test passed\n");
    else
        kprintf("[PPC] MMU self test: %d failures\n", failures);

    return failures;
}
