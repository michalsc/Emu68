/*
    Copyright © 2027 Emu68 contributors, see AUTHORS

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#ifndef EMU68_PPC_PPC_MMU750_H
#define EMU68_PPC_PPC_MMU750_H

/*
    Address translation of the PowerPC 750 (32-bit OEA, chapters 6 and 7 of the Programming
    Environments Manual): BATs, segment registers and the hashed page table searched by the CPU.
    There is no TLB here, the shadow tables are the TLB. R is set on every hit, also on a protection
    violation, as the 750 does; C only by a store which is allowed.

    Ported from PowerPCMMU of x86ume. The host is big endian like the guest, no byte swapping.
*/

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The MMU registers, placed in PPCState in this order (checked in PPC_ExecutionLoop.cpp) */
struct ppc_mmu_regs {
    uint32_t SDR1;
    uint32_t SR[16];
    uint32_t IBAT[16];      /* IBAT0U, IBAT0L, ... IBAT7L (750GX/FX: SPR 528-535, 560-567) */
    uint32_t DBAT[16];      /* DBAT0U, DBAT0L, ... DBAT7L (750GX/FX: SPR 536-543, 568-575) */
};

enum ppc750_access {
    PPC750_FETCH = 0,
    PPC750_LOAD,
    PPC750_STORE
};

/* Causes, as in DSISR for data accesses and in SRR1 for instruction fetches */
#define PPC750_OK               0
#define PPC750_NOT_FOUND        0x40000000  /* no BAT, no PTE */
#define PPC750_NO_EXECUTE       0x10000000  /* fetch: N segment, direct-store segment or guarded page */
#define PPC750_PROTECTION       0x08000000
#define PPC750_DIRECT_STORE     0x04000000  /* data access to a direct-store segment (T = 1) */
#define PPC750_DSISR_STORE      0x02000000

/* MSR bits used here */
#define PPC750_MSR_DR           0x00000010
#define PPC750_MSR_IR           0x00000020
#define PPC750_MSR_IP           0x00000040
#define PPC750_MSR_ME           0x00001000
#define PPC750_MSR_PR           0x00004000
#define PPC750_MSR_ILE          0x00010000
#define PPC750_MSR_LE           0x00000001

struct ppc750_result {
    uint32_t pa;            /* physical address, offset within the page included */
    uint32_t fault;         /* PPC750_OK or a cause */
    uint32_t wimg;          /* W I M G in bits 6..3, as in the PTE */
    uint32_t block_mask;    /* BAT hit: address bits taken from the BAT, 0 for a page */
    uint8_t  writable;      /* a store is allowed and needs no other walk (C is set already) */
    uint8_t  bat;           /* translated by a BAT */
    uint8_t  real;          /* translation is off */
};

/*
    Host address of the 64-byte PTE group at physical address pa, NULL if it is not memory. NULL as
    the callback: through the physical window of the main map, see M68K_PHYS_WINDOW.
*/
typedef volatile uint64_t *(*ppc750_map_pteg)(uint32_t pa, void *arg);

/*
    Translate ea for the given access with msr and the MMU registers. R and C in the page table are
    updated as the 750 does it.
*/
void ppc750_translate(const struct ppc_mmu_regs *mmu, uint32_t msr, enum ppc750_access access, uint32_t ea,
                      struct ppc750_result *r, ppc750_map_pteg map, void *arg);

/* DSISR of a data access fault */
static inline uint32_t ppc750_dsisr(uint32_t fault, enum ppc750_access access)
{
    return fault | (access == PPC750_STORE ? PPC750_DSISR_STORE : 0);
}

/*
    Self test with a page table of its own, no guest memory is used. Prints the results and returns
    the number of failures. Only where kprintf may be used.
*/
int ppc750_selftest(void);

#ifdef __cplusplus
}
#endif

#endif /* EMU68_PPC_PPC_MMU750_H */
