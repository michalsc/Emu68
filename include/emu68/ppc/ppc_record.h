/*
    Copyright © 2027 Emu68 contributors, see AUTHORS

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#ifndef EMU68_PPC_PPC_RECORD_H
#define EMU68_PPC_PPC_RECORD_H

/*
    Recovery records of PPC translation units. With them an access fault in the translated code can
    be turned back into the PPC state at the beginning of the faulting instruction, as needed for a
    precise DSI, without an interpreter.

    There is one record per translated instruction (or per group of PPC instructions translated
    together). It holds the guest address of the instruction, where its host code begins, the number
    of instructions completed in the unit before it, and the guest registers which were dirty in host
    registers when the instruction began. At a fault inside the instruction the state at its
    beginning is:

    - guest registers with a fixed host register: the host register,
    - the dirty registers of the record, unless the instruction had written them back (and may have
      reused the host register) before the fault: the host register,
    - everything else: its home location, the SIMD lane or PPCState.

    This holds as long as an instruction does not write its target registers before its last access
    which can fault. lmw and the string loads may be left partly done, as the architecture allows.

    The records are placed behind the stop marker of the unit's code and found by scanning forward
    from the faulting address for the magic words.
*/

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PPC_RECORD_MAGIC0       0x50504330      /* "PPC0" */
#define PPC_RECORD_MAGIC1       0xffff0750

/* Scan limit, in words. A unit has at most a few thousand words of code and exits */
#define PPC_RECORD_SCAN_WORDS   0x10000

struct ppc_insn_record {
    uint32_t ppc;           /* guest address of the instruction */
    uint16_t host_offset;   /* words from the beginning of the unit's code */
    uint16_t insn_count;    /* instructions completed in the unit before this one */
    uint16_t regs;          /* index of the first register entry */
    uint8_t  nregs;         /* number of register entries */
    uint8_t  pad;
};

/*
    Register entry: guest register number (0-31 GPR or FPR, CR 32, XER 33, FPSCR 36, as in
    PPCLocalState), the FPR flag, the host register, and the position right behind the host
    instruction which wrote the register back to its home location, 0xffff if not written back in
    this instruction. A fault at that position or later must not take the host register.
*/
#define PPC_RREG_GUEST(e)       ((e) & 0x3f)
#define PPC_RREG_FPR            0x40
#define PPC_RREG_HOST(e)        (((e) >> 8) & 0x1f)
#define PPC_RREG_STORED(e)      ((e) >> 16)
#define PPC_RREG_NOT_STORED     0xffff
#define PPC_RREG(guest, fpr, host) \
    ((uint32_t)(guest) | ((fpr) ? PPC_RREG_FPR : 0) | ((uint32_t)(host) << 8) | ((uint32_t)PPC_RREG_NOT_STORED << 16))

struct ppc_record {
    uint32_t magic[2];
    uint32_t code_words;    /* distance of this record from the beginning of the unit's code */
    uint32_t count;         /* instruction records */
    uint32_t nregs;         /* register entries, behind the instruction records */
    struct ppc_insn_record insn[];
};

/* Records are produced by the translator when this is not zero. Changes need a flush of the JIT cache */
extern uint32_t ppc_records_enabled;

static inline const uint32_t *ppc_record_regs(const struct ppc_record *r)
{
    return (const uint32_t *)&r->insn[r->count];
}

/* Record of the unit holding host_pc, NULL if there is none before end (the end of the JIT area) */
static inline const struct ppc_record *ppc_record_find(uint64_t host_pc, uint64_t end)
{
    /* The code is executed through an alias, see PPC_GetTranslationUnit() */
    const uint32_t *p = (const uint32_t *)((host_pc & ~0x0000001000000000ULL) & ~3ULL);

    for (uint32_t i = 0; i < PPC_RECORD_SCAN_WORDS && (uint64_t)(uintptr_t)(p + 2) <= end; i++, p++)
    {
        if (p[0] == PPC_RECORD_MAGIC0 && p[1] == PPC_RECORD_MAGIC1)
            return (const struct ppc_record *)p;
    }

    return (const struct ppc_record *)0;
}

/* Host code of the unit, offsets of the records count from here */
static inline const uint32_t *ppc_record_code(const struct ppc_record *r)
{
    return (const uint32_t *)r - r->code_words;
}

/*
    Record of the instruction whose code holds the word at offset. The last one beginning at or
    before it: an instruction without any code shares its offset with the next one.
*/
static inline const struct ppc_insn_record *ppc_record_insn(const struct ppc_record *r, uint32_t offset)
{
    uint32_t lo = 0, hi = r->count;

    if (hi == 0 || r->insn[0].host_offset > offset)
        return (const struct ppc_insn_record *)0;

    /* Find the first record beginning after offset */
    while (lo < hi)
    {
        uint32_t mid = (lo + hi) / 2;

        if (r->insn[mid].host_offset <= offset)
            lo = mid + 1;
        else
            hi = mid;
    }

    return &r->insn[lo - 1];
}

#ifdef __cplusplus
}
#endif

#endif /* EMU68_PPC_PPC_RECORD_H */
