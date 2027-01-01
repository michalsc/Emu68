/*
    Copyright © 2027 Emu68 contributors, see AUTHORS

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

/*
    Data aborts in translated PPC code: recovery of the PPC state at the beginning of the faulting
    instruction, see emu68/ppc/ppc_record.h, and data translation of the PPC with shadow tables
    (see emu68/ppc/ppc_mmu.h): one space for each of MSR[DR] = 0 (identity), supervisor and user.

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
#include <emu68/ppc/ppc_mmu.h>
#include <emu68/ppc/ppc_mmu750.h>

/* JIT area of the PPC, set by InitPPC() */
uintptr_t ppc_jit_base;
uintptr_t ppc_jit_size;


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
    Shadow tables of the PPC, used by the core of the PPC only. Its own ASIDs, the m68k has 1-3.
    While they are active the main map is never used by the PPC: MSR[DR] = 0 has a space of its own
    with identity translation, otherwise the global entries of the main map would have to be dropped
    from the TLB at every switch.
*/
#define ASID_PPC_RESERVED   4
#define ASID_PPC_USER       5
#define ASID_PPC_SUPER      6
#define ASID_PPC_REAL       7

static struct shadow_ctx ppc_shadow = SHADOW_CTX_INIT3("PPC", ASID_PPC_USER, ASID_PPC_SUPER, ASID_PPC_REAL,
                                                       ASID_PPC_RESERVED, 0, 0);

volatile uint32_t ppc_shadow_active;
volatile uint32_t ppc_mmu_enabled;
uint32_t ppc_records_forced;
uint32_t ppc_switch_bench;

/* MMU registers the shadow entries were made from, compared lazily (see ppc_mmu_work()) */
static struct ppc_mmu_regs seen_regs;

volatile uint32_t ppc_mmu_dsi;
volatile uint32_t ppc_mmu_switches;
volatile uint32_t ppc_mmu_checks;
volatile uint32_t ppc_mmu_changes;
volatile uint32_t ppc_mmu_tlbies;
uint32_t ppc_mmu_isi;               /* PPC core only */
uint32_t ppc_code_changed;
uint32_t ppc_mmu_trips;             /* PPC core only, as the two below */
uint64_t ppc_mmu_trip_cycles;
uint64_t ppc_mmu_switch_cycles;
volatile uint32_t ppc_mmu_last_dar;
volatile uint32_t ppc_mmu_last_dsisr;

#define MSR_DR          PPC750_MSR_DR
#define MSR_IR          PPC750_MSR_IR
#define MSR_PR          PPC750_MSR_PR
#define MSR_IP          PPC750_MSR_IP
#define MSR_ME          PPC750_MSR_ME
#define MSR_ILE         PPC750_MSR_ILE

#define STATE32(state, field)   (*(volatile uint32_t *)((uintptr_t)(state) + ppc_state_offsets.field))
#define STATE8(state, field)    (*(volatile uint8_t *)((uintptr_t)(state) + ppc_state_offsets.field))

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
            ((uint64_t *)(state + ppc_state_offsets.fpr))[PPC_RREG_GUEST(e)] = read_fp(PPC_RREG_HOST(e));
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

static int space_of(uint32_t msr)
{
    if (!(msr & MSR_DR))
        return SHADOW_REAL;

    return (msr & MSR_PR) ? SHADOW_USER : SHADOW_SUPER;
}

static void snapshot_regs(const void *state)
{
    const struct ppc_mmu_regs *mmu = (const struct ppc_mmu_regs *)((uintptr_t)state + ppc_state_offsets.mmu);

    seen_regs = *mmu;
}

/* Chaos mode: shadow tables from the start, in the space with identity translation */
void ppc_shadow_start(void)
{
    if (ppc_chaos_interval == 0 || ppc_shadow_active)
        return;

    if (shadow_activate(&ppc_shadow, SHADOW_REAL)) {
        ppc_shadow_active = 1;
        kprintf("[PPC] Shadow tables on (chaos mode): pool %d tables, ASIDs %d/%d/%d\n",
            ppc_shadow.pool_size, ASID_PPC_USER, ASID_PPC_SUPER, ASID_PPC_REAL);
    } else {
        kprintf("[PPC] No memory for the shadow tables, chaos mode off\n");
    }
}

/* Back to the main map, when the PPC is parked for an Amiga reset. Translation starts off again */
void ppc_shadow_stop(void)
{
    ppc_mmu_enabled = 0;
    ppc_records_enabled = ppc_records_forced;

    if (!ppc_shadow_active)
        return;

    ppc_shadow_active = 0;
    shadow_deactivate(&ppc_shadow);
    shadow_log_stats(&ppc_shadow);
    kprintf("[PPC] MMU: %d DSI, %d ISI exceptions, %d space switches, %d register checks (%d changed), %d tlbie\n",
        ppc_mmu_dsi, ppc_mmu_isi, ppc_mmu_switches, ppc_mmu_checks, ppc_mmu_changes, ppc_mmu_tlbies);
    if (ppc_mmu_switches && ppc_mmu_trips)
        kprintf("[PPC] MMU: %d main loop trips, %d cycles each; %d cycles per space switch\n",
            ppc_mmu_trips, (uint32_t)(ppc_mmu_trip_cycles / ppc_mmu_trips),
            (uint32_t)(ppc_mmu_switch_cycles / ppc_mmu_switches));
    ppc_mmu_switches = ppc_mmu_checks = ppc_mmu_changes = ppc_mmu_tlbies = ppc_mmu_trips = 0;
    ppc_mmu_trip_cycles = ppc_mmu_switch_cycles = 0;
}

void ppc_shadow_check(void)
{
    if (shadow_map_changed(&ppc_shadow))
        ppc_shadow_drops++;
}

void ppc_mmu_sync(void *state)
{
    const uint32_t msr = STATE32(state, msr);

    /* 0 until translation is on: only MSR[DR] is checked by the translated code then */
    STATE32(state, mmu_mode) = ppc_mmu_enabled ? msr & (MSR_DR | MSR_PR) : 0;

    if (ppc_shadow_active) {
        const uint64_t t0 = ppc_mmu_cycles();

        if (shadow_switch(&ppc_shadow, space_of(msr))) {
            ppc_mmu_switches++;
            ppc_mmu_switch_cycles += ppc_mmu_cycles() - t0;
        }
    }
}

void ppc_mmu_enable(void *state)
{
    snapshot_regs(state);
    STATE32(state, mmu_regs) = 0;

    if (!ppc_shadow_active) {
        if (!shadow_activate(&ppc_shadow, space_of(STATE32(state, msr)))) {
            kprintf("[PPC] MMU: no memory for the shadow tables, translation is ignored!\n");
            return;
        }
        ppc_shadow_active = 1;
    }

    ppc_mmu_sync(state);

    if (ppc_switch_bench)
        shadow_switch_bench(&ppc_shadow, SHADOW_USER, SHADOW_SUPER);

    kprintf("[PPC] MMU: translation turned on, MSR=%08x SDR1=%08x, pool %d tables\n",
        STATE32(state, msr), seen_regs.SDR1, ppc_shadow.pool_size);
}

/*
    tlbie: a PTE belongs to a VSID, not to an effective segment, and several segments may hold the
    same VSID. The page index is dropped in all 16 segments of both translated spaces. BAT blocks
    are not affected, shadow_flush_pages() skips blocks.
*/
static void drop_tlbie(uint32_t ea)
{
    for (uint32_t seg = 0; seg < 16; seg++) {
        const uint32_t va = (seg << 28) | (ea & 0x0ffff000);

        shadow_flush_pages(&ppc_shadow, SHADOW_USER, va, 4096);
        shadow_flush_pages(&ppc_shadow, SHADOW_SUPER, va, 4096);
    }
}

int ppc_mmu_work(void *state)
{
    const uint32_t msr = STATE32(state, msr);

    if (!ppc_mmu_enabled) {
        if (msr & (MSR_DR | MSR_IR)) {
            ppc_mmu_enabled = 1;
            ppc_records_enabled = 1;
            return 1;
        }

        /* Nothing to do yet */
        STATE32(state, tlbie_ea) = 0;
        STATE32(state, mmu_mode) = 0;
        return 0;
    }

    if (!ppc_shadow_active)
        return 0;

    const uint32_t tlbie = STATE32(state, tlbie_ea);

    if (tlbie & 1) {
        STATE32(state, tlbie_ea) = 0;
        drop_tlbie(tlbie);
        ppc_mmu_tlbies++;

        /* The page may hold code. Only translated units are affected, all are verified (phase 6: per page) */
        ppc_code_changed = 1;
    }

    /*
        Lazy comparison, only after SDR1, an SR or a BAT was written: guests reload all SRs and BATs
        at every task switch, mostly with the same values. A changed SR, DBAT or SDR1 drops both
        translated spaces; a changed SR, IBAT or SDR1 makes all code units verified again. A change of
        MSR[DR]/MSR[PR] alone (every exception and rfi) goes straight to the switch below.
    */
    if (STATE32(state, mmu_regs)) {
        const struct ppc_mmu_regs *mmu = (const struct ppc_mmu_regs *)((uintptr_t)state + ppc_state_offsets.mmu);
        bool changed = mmu->SDR1 != seen_regs.SDR1;
        bool code = changed;

        STATE32(state, mmu_regs) = 0;
        ppc_mmu_checks++;

        for (int i = 0; i < 16 && !changed; i++)
            changed = mmu->SR[i] != seen_regs.SR[i];
        code = code || changed;
        for (int i = 0; i < 16 && !code; i++)
            code = mmu->IBAT[i] != seen_regs.IBAT[i];
        for (int i = 0; i < 16 && !changed; i++)
            changed = mmu->DBAT[i] != seen_regs.DBAT[i];

        /* SDR1 and the SRs serve both sides, IBATs only code, DBATs only data */
        if (changed) {
            shadow_flush_space(&ppc_shadow, SHADOW_USER);
            shadow_flush_space(&ppc_shadow, SHADOW_SUPER);
            ppc_mmu_changes++;
        }
        if (code)
            ppc_code_changed = 1;
        if (changed || code)
            snapshot_regs(state);
    }

    ppc_mmu_sync(state);

    return 0;
}

/*
    DSI at the instruction which faulted at elr: the state goes back to its beginning through the
    record, then the exception is entered as on the 750.
*/
static int deliver_dsi(uint64_t *frame, uint64_t elr, uint32_t ea, uint32_t dsisr)
{
    if (!ppc_recover(frame, elr)) {
        kprintf("[PPC] MMU: DSI at %08x (DSISR %08x) outside of translated code, ELR=%p\n", ea, dsisr, elr);
        return 0;
    }

    uintptr_t state;
    __asm__ volatile(".arch_extension simd\n\tumov %0, v21.d[1]":"=r"(state));

    const uint32_t msr = STATE32(state, msr);

    STATE32(state, srr0) = (uint32_t)frame[18];
    STATE32(state, srr1) = msr & 0x87c0ffff;
    STATE32(state, dar) = ea;
    STATE32(state, dsisr) = dsisr;
    STATE32(state, msr) = msr & (MSR_IP | MSR_ILE | MSR_ME);
    frame[18] = ((msr & MSR_IP) ? 0xfff00000 : 0) | 0x300;

    /* The main loop switches to the space of MSR[DR] = 0 */
    STATE8(state, int_mmu) = 1;

    ppc_mmu_dsi++;
    ppc_mmu_last_dar = ea;
    ppc_mmu_last_dsisr = dsisr;

    return 1;
}

/*
    Data abort on the core of the PPC while its shadow tables are active. The space in use follows
    MSR: identity for MSR[DR] = 0, otherwise the 750 translation. A page which is memory in the main
    map gets a shadow entry and the access is repeated; pages with C = 0 are entered read only, the
    first store comes here again and sets C. A translation fault becomes a DSI. Accesses to the Amiga
    bus and writes to read-only memory are left to the usual handlers.

    Cache maintenance (dcbf, dcbst, dcbi emit DC CIVAC/CVAC) faults on pages not in the shadow yet.
    The 750 translates these like loads: a page that is not there or not readable gives a DSI,
    otherwise the instruction is skipped (the caches of the host are coherent, nothing is entered).

    Chaos mode: every n-th fill restarts the instruction through its record instead, every 256 * n
    fills all entries are dropped.
*/
int ppc_data_abort(uint64_t *frame, uint64_t elr, uint64_t esr, uint64_t far, int64_t *delta)
{
    const uint32_t dfsc = esr & 0x3f;
    const uint32_t half = far >> 32;

    /* Translation, access flag and permission faults, levels 0-3 */
    if (dfsc < 0x04 || dfsc > 0x0f)
        return 0;

    /* Guest addresses: lower 4GB and its aliases, see tlbi_page() in mmu_shadow.c */
    if (half != 0 && half != 1 && half != 0xffffffff)
        return 0;

    if (shadow_map_changed(&ppc_shadow))
        ppc_shadow_drops++;

    const uint32_t ea = (uint32_t)far;

    /* Cache maintenance by address. WnR is always set for it, dcbi is checked as a load too */
    if (esr & (1 << 8))
    {
        if (ppc_shadow.current != SHADOW_REAL)
        {
            uintptr_t state;
            __asm__ volatile(".arch_extension simd\n\tumov %0, v21.d[1]":"=r"(state));

            struct ppc750_result r;

            ppc750_translate((const struct ppc_mmu_regs *)(state + ppc_state_offsets.mmu), STATE32(state, msr),
                             PPC750_LOAD, ea, &r, 0, 0);

            if (r.fault != PPC750_OK)
                return deliver_dsi(frame, elr, ea, ppc750_dsisr(r.fault, PPC750_LOAD));
        }

        __asm__ volatile("msr ELR_EL1, %0"::"r"(elr + 4));
        return 1;
    }
    const bool write = (esr & (1 << 6)) != 0;
    const int space = ppc_shadow.current;
    uint32_t pa = ea;
    bool writable = true;
    bool large = false;

    if (space != SHADOW_REAL)
    {
        uintptr_t state;
        __asm__ volatile(".arch_extension simd\n\tumov %0, v21.d[1]":"=r"(state));

        const enum ppc750_access access = write ? PPC750_STORE : PPC750_LOAD;
        struct ppc750_result r;

        ppc750_translate((const struct ppc_mmu_regs *)(state + ppc_state_offsets.mmu), STATE32(state, msr),
                         access, ea, &r, 0, 0);

        if (r.fault != PPC750_OK)
            return deliver_dsi(frame, elr, ea, ppc750_dsisr(r.fault, access));

        pa = r.pa;
        writable = r.writable;

        /* A BAT of 2MB or more, with the same offset in the 2MB block: one AArch64 block */
        large = r.bat && (r.block_mask & 0x001fffff) == 0 && ((ea ^ pa) & 0x001fffff) == 0;
    }

    struct m68k_target t;

    m68k_phys_resolve(pa, &t);

    if (t.desc == 0 || (write && (t.desc & DESC_AP_RO))) {
        /* The usual handlers emulate the access at the physical address */
        *delta = (int64_t)pa - (int64_t)ea;
        return 0;
    }

    if (ppc_chaos_interval && ++chaos_fill_counter >= ppc_chaos_interval) {
        chaos_fill_counter = 0;

        /* The instruction faults again, then it gets its entry */
        if (ppc_recover(frame, elr)) {
            ppc_restarts++;
            return 1;
        }
    }

    unsigned flags = SHADOW_GLOBAL;

    if (writable && !(t.desc & DESC_AP_RO))
        flags |= SHADOW_WRITABLE;
    if (large)
        flags |= SHADOW_LARGE;

    shadow_install(&ppc_shadow, space, ea, t.desc, t.block != 0, flags);
    ppc_shadow_fills++;

    if (ppc_chaos_interval && ++chaos_drop_counter >= 256 * ppc_chaos_interval) {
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
