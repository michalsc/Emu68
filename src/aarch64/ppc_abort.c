/*
    Copyright © 2027 Emu68 contributors, see AUTHORS

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

/*
    Data aborts in translated PPC code: recovery of the PPC state at the beginning of the faulting
    instruction, see emu68/ppc/ppc_record.h, and shadow translation tables of the PPC (test mode
    only so far, see ppc_data_abort()).

    Runs in the exception handler of the PPC core. Registers x0-x18 of the interrupted code are in
    the frame, the others and SIMD are live: guest registers sit in x13-x29, in the lanes of v20-v26
    and in d0-d7. This file is compiled with x13-x29 fixed and without the use of FPU/SIMD, SIMD is
    touched by inline assembly only.
*/

#include <stdint.h>
#include <stdbool.h>
#include "config.h"
#include "support.h"
#include <emu68/ppc/ppc_record.h>
#include <emu68/aarch64/shadow.h>
#include <emu68/m68k/mmu040.h>

/* JIT area of the PPC, set by InitPPC() */
uintptr_t ppc_jit_base;
uintptr_t ppc_jit_size;

/* offsetof(PPCState, FPR), from PPC_ExecutionLoop.cpp */
extern const uint32_t ppc_state_fpr_offset;

/* Return to the main loop, in place of the unit. See PPC_ExecutionLoop.cpp */
extern void ppc_unit_landing(void);

/* Test of the recovery: every n-th data abort of the PPC is turned into a restart, 0 - off */
uint32_t ppc_restart_interval;
static uint32_t restart_counter;
volatile uint32_t ppc_restarts;
volatile uint32_t ppc_restarts_without_record;

#define EXEC_ALIAS      0x0000001000000000ULL
#define DESC_AP_RO      0x80ULL

/*
    Shadow tables of the PPC, used by CPU core of the PPC only. Its own ASIDs, the m68k has 1-3.
    So far only the supervisor space is used, with identity translation (see ppc_data_abort()).
*/
#define ASID_PPC_RESERVED   4
#define ASID_PPC_USER       5
#define ASID_PPC_SUPER      6

static struct shadow_ctx ppc_shadow = SHADOW_CTX_INIT("PPC", ASID_PPC_USER, ASID_PPC_SUPER, ASID_PPC_RESERVED, 0, 0);

volatile uint32_t ppc_shadow_active;

/* Chaos mode: every n-th fill restarts the instruction instead, every 256 * n fills drop everything */
uint32_t ppc_chaos_interval;
static uint32_t chaos_fill_counter;
static uint32_t chaos_drop_counter;
volatile uint32_t ppc_shadow_fills;
volatile uint32_t ppc_shadow_drops;

/* Home of the guest registers which are not fixed in host registers, see ppc_jit.hpp */
static void write_home(uint32_t guest, uint32_t value)
{
#define LANE(n, l) __asm__ volatile(".arch_extension simd\n\tins v" #n ".s[" #l "], %w0"::"r"(value)); break;
    switch (guest)
    {
        case 14: LANE(22, 0)
        case 15: LANE(22, 1)
        case 16: LANE(22, 2)
        case 17: LANE(22, 3)
        case 18: LANE(23, 0)
        case 19: LANE(23, 1)
        case 20: LANE(23, 2)
        case 21: LANE(23, 3)
        case 22: LANE(24, 0)
        case 23: LANE(24, 1)
        case 24: LANE(24, 2)
        case 25: LANE(24, 3)
        case 26: LANE(25, 0)
        case 27: LANE(25, 1)
        case 28: LANE(25, 2)
        case 29: LANE(25, 3)
        case 30: LANE(26, 0)
        case 31: LANE(26, 1)
        case 32: LANE(26, 2)    /* CR */
        case 33: LANE(26, 3)    /* XER */
        case 36: LANE(20, 0)    /* FPSCR */
        default: break;
    }
#undef LANE
}

/* Temporary FP registers of the translator, d0-d7 */
static uint64_t read_fp(uint32_t reg)
{
    uint64_t v = 0;

#define FP(n) case n: __asm__ volatile(".arch_extension fp\n\tfmov %0, d" #n:"=r"(v)); break;
    switch (reg)
    {
        FP(0) FP(1) FP(2) FP(3) FP(4) FP(5) FP(6) FP(7)
        default: break;
    }
#undef FP

    return v;
}

/*
    Bring the PPC state back to the beginning of the instruction which faulted at elr and return to
    the main loop with PC pointing to it. Returns 0 if elr is not in translated code, or its unit has
    no records; nothing is changed then.
*/
int ppc_recover(uint64_t *frame, uint64_t elr)
{
    const uintptr_t pc = elr & ~EXEC_ALIAS;

    if (pc < ppc_jit_base || pc >= ppc_jit_base + ppc_jit_size)
        return 0;

    const struct ppc_record *rec = ppc_record_find(pc, ppc_jit_base + ppc_jit_size);

    if (rec == 0)
        return 0;

    const uint32_t *code = ppc_record_code(rec);

    if (pc < (uintptr_t)code)
        return 0;

    const uint32_t offset = (pc - (uintptr_t)code) / 4;
    const struct ppc_insn_record *insn = ppc_record_insn(rec, offset);

    if (insn == 0)
        return 0;

    uintptr_t state;
    __asm__ volatile(".arch_extension simd\n\tumov %0, v21.d[1]":"=r"(state));

    const uint32_t *regs = ppc_record_regs(rec) + insn->regs;

    for (uint32_t i = 0; i < insn->nregs; i++)
    {
        const uint32_t e = regs[i];

        /* Written back before the fault, the home location is valid and the host register may be reused */
        if (PPC_RREG_STORED(e) != PPC_RREG_NOT_STORED && offset >= PPC_RREG_STORED(e))
            continue;

        if (e & PPC_RREG_FPR)
            ((uint64_t *)(state + ppc_state_fpr_offset))[PPC_RREG_GUEST(e)] = read_fp(PPC_RREG_HOST(e));
        else
            write_home(PPC_RREG_GUEST(e), (uint32_t)frame[PPC_RREG_HOST(e)]);
    }

    /* x18 holds PC */
    frame[18] = insn->ppc;

#if EMU68_INSN_COUNTER
    /* The unit adds its instructions to the counter at its exits only */
    uint64_t count;
    __asm__ volatile(".arch_extension simd\n\tumov %0, v21.d[0]":"=r"(count));
    count += insn->insn_count;
    __asm__ volatile(".arch_extension simd\n\tins v21.d[0], %0"::"r"(count));
#endif

    __asm__ volatile("msr ELR_EL1, %0"::"r"((uintptr_t)ppc_unit_landing));

    return 1;
}

/* Start using the shadow tables on the core of the PPC, in chaos mode only for now */
void ppc_shadow_start(void)
{
    if (ppc_chaos_interval == 0 || ppc_shadow_active)
        return;

    if (shadow_activate(&ppc_shadow, SHADOW_SUPER)) {
        ppc_shadow_active = 1;
        kprintf("[PPC] Shadow tables on (chaos mode): pool %d tables, ASIDs %d/%d\n",
            ppc_shadow.pool_size, ASID_PPC_USER, ASID_PPC_SUPER);
    } else {
        kprintf("[PPC] No memory for the shadow tables, chaos mode off\n");
    }
}

/* Back to the main map, e.g. when the PPC is parked for an Amiga reset */
void ppc_shadow_stop(void)
{
    if (!ppc_shadow_active)
        return;

    ppc_shadow_active = 0;
    shadow_deactivate(&ppc_shadow);
    shadow_log_stats(&ppc_shadow);
}

/*
    Main map changed (overlay, Zorro, ROM) since the shadow entries were made? Drop them. Called
    from the main loop with PPC registers live: this file uses no register of the PPC state.
*/
void ppc_shadow_check(void)
{
    if (shadow_map_changed(&ppc_shadow))
        ppc_shadow_drops++;
}

/*
    Data abort on the core of the PPC while its shadow tables are active. Chaos mode: the translation
    is the identity, guest address = address in the main map, as without shadow tables. A page which
    is memory in the main map gets a shadow entry and the access is repeated. Everything else (the
    Amiga bus, writes to read-only memory, cache maintenance) is left to the usual handlers.

    To test the recovery, every n-th fill restarts the instruction from the main loop through its
    record instead, and every 256 * n fills all shadow entries are dropped.
*/
int ppc_data_abort(uint64_t *frame, uint64_t elr, uint64_t esr, uint64_t far)
{
    const uint32_t dfsc = esr & 0x3f;
    const uint32_t half = far >> 32;

    /* Translation, access flag and permission faults, levels 0-3 */
    if (dfsc < 0x04 || dfsc > 0x0f)
        return 0;

    /* Guest addresses: lower 4GB and its aliases, see tlbi_page() in mmu_shadow.c */
    if (half != 0 && half != 1 && half != 0xffffffff)
        return 0;

    /* Cache maintenance by address */
    if (esr & (1 << 8))
        return 0;

    if (shadow_map_changed(&ppc_shadow))
        ppc_shadow_drops++;

    const uint32_t ea = (uint32_t)far;
    const bool write = (esr & (1 << 6)) != 0;
    struct m68k_target t;

    m68k_phys_resolve(ea, &t);

    if (t.desc == 0 || (write && (t.desc & DESC_AP_RO)))
        return 0;

    if (++chaos_fill_counter >= ppc_chaos_interval) {
        chaos_fill_counter = 0;

        /* The instruction faults again, then it gets its entry */
        if (ppc_recover(frame, elr)) {
            ppc_restarts++;
            return 1;
        }
    }

    /* 4K pages only, they fault more often */
    shadow_install(&ppc_shadow, SHADOW_SUPER, ea, t.desc, t.block != 0,
        ((t.desc & DESC_AP_RO) ? 0 : SHADOW_WRITABLE) | SHADOW_GLOBAL);
    ppc_shadow_fills++;

    if (++chaos_drop_counter >= 256 * ppc_chaos_interval) {
        chaos_drop_counter = 0;
        shadow_flush_all(&ppc_shadow);
        ppc_shadow_drops++;
    }

    return 1;
}

/* Test of the recovery, called for every data abort on the PPC core while it is enabled */
int ppc_restart_test(uint64_t *frame, uint64_t elr)
{
    /* The restarted instruction faults again, then it is handled as usual */
    if (++restart_counter < ppc_restart_interval)
        return 0;

    restart_counter = 0;

    if (ppc_recover(frame, elr)) {
        ppc_restarts++;
        return 1;
    }

    ppc_restarts_without_record++;
    return 0;
}
