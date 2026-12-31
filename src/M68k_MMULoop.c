/*
    Copyright © 2026 Emu68 contributors, see AUTHORS

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

/*
    Execution of 68k code with the 68040 MMU active. Translated code is used as long as nothing
    special happens. On an access fault, on an exception and for instructions which change the
    address space, the state is taken back to the beginning of the 68k instruction and this one
    instruction is executed by the interpreter, which builds the frames.

    As in ExecutionLoop.c, 68k registers are fixed in this file.
*/

#include <stdint.h>
#include <stdbool.h>
#include <M68k.h>
#include <support.h>
#include <config.h>
#include <arm_neon.h>

#include "RegisterMapping.h"
#include "globals.h"
#include <emu68/m68k/mmu040.h>

register uint64_t (*ARMCode)() __asm__("x12");

void M68K_LoadContext(struct M68KState *ctx);
void M68K_SaveContext(struct M68KState *ctx);
void M68K_PrintContext(struct M68KState *ctx);

/* ExecutionLoop.c */
uint32_t *M68K_LRUFind(uint32_t key);
void M68K_LRUInsert(struct M68KTranslationUnit *unit);
void M68K_LRUInvalidateSpaces(uint32_t spaces);
extern HostChainSlot *M68K_ExitSlot;
void M68K_FastLoopMMU(void);
int M68K_GetRequestedIRQ(struct M68KState *ctx);

/* M68k_Interpreter.cpp, variant for the MMU */
void M68K_MMU_RaiseTraceException(uint32_t address);
void M68K_MMU_RaiseUnalignedPCException(void);
void M68K_MMU_RaiseInterrupt(uint32_t level);

/* M68k_AccessFault.c, aarch64/mmu_abort.c */
extern uint32_t mmu040_saved_regs[4];
extern uint64_t mmu040_host_pc;
extern uint64_t mmu040_host_lr;
extern int32_t mmu040_host_insn;
extern uint64_t mmu040_host_regs[12];

extern INTERPRET_Function __interpreter_mmu_jumptable_start[65536] __attribute__((aligned(4096)));

/* Value of ARMCode which means: do not leave the loop */
#define KEEP_RUNNING    ((void *)1)

/* 68k registers which an instruction can change before its last memory access */
static struct {
    uint64_t gpr[8];
    uint64_t pc;
    uint64_t q19[2];
    uint64_t q21[2];
} snapshot __attribute__((aligned(16)));

static inline void snapshot_save(void)
{
    __asm__ volatile(
        "stp    w19, w20, [%0]      \n"
        "stp    w21, w22, [%0, #8]  \n"
        "stp    w23, w24, [%0, #16] \n"
        "stp    w25, w26, [%0, #24] \n"
        "stp    w13, w14, [%0, #32] \n"
        "stp    w15, w16, [%0, #40] \n"
        "stp    w17, w27, [%0, #48] \n"
        "stp    w28, w29, [%0, #56] \n"
        "str    x18, [%0, #64]      \n"
        "stur   q19, [%0, #72]      \n"
        "stur   q21, [%0, #88]      \n"::"r"(&snapshot):"memory");
}

/* Not inline, the compiler has to know that 68k registers are changed */
[[gnu::noinline]] static void snapshot_restore(void)
{
    __asm__ volatile(
        "ldp    w19, w20, [%0]      \n"
        "ldp    w21, w22, [%0, #8]  \n"
        "ldp    w23, w24, [%0, #16] \n"
        "ldp    w25, w26, [%0, #24] \n"
        "ldp    w13, w14, [%0, #32] \n"
        "ldp    w15, w16, [%0, #40] \n"
        "ldp    w17, w27, [%0, #48] \n"
        "ldp    w28, w29, [%0, #56] \n"
        "ldr    x18, [%0, #64]      \n"
        "ldur   q19, [%0, #72]      \n"
        "ldur   q21, [%0, #88]      \n"::"r"(&snapshot):"memory");
}

static inline void sync_space(void)
{
    mmu040_shadow_switch((getSR() & SR_S) != 0);
}

/* Print the events stored by mmu040_log(). kprintf uses the normal C ABI, save the 68k context */
[[gnu::noinline]] static void log_flush(struct M68KState *ctx)
{
    M68K_SaveContext(ctx);
    mmu040_log_flush();
    M68K_LoadContext(ctx);
}

static inline void log_poll(struct M68KState *ctx)
{
    if (unlikely(mmu040_log_pending))
        log_flush(ctx);
}

/* Machine is stopped, tell as much as possible */
static void crash_report(const char *why)
{
    mmu040_log_flush();
    mmu040_log_state(why);
    mmu040_log_history(16);
}

/* Format 7 stack frame, 60 bytes */
static uint16_t frame[30] __attribute__((aligned(4)));

static inline void frame_long(int offset, uint32_t value)
{
    frame[offset / 2] = value >> 16;
    frame[offset / 2 + 1] = value;
}

/* Runs under a guard */
static void push_access_fault(void)
{
    const uint32_t sp = A7 - sizeof(frame);
    volatile uint32_t *dst = (volatile uint32_t *)(uintptr_t)sp;

    for (unsigned i = 0; i < sizeof(frame) / 4; i++)
        dst[i] = ((uint32_t)frame[2 * i] << 16) | frame[2 * i + 1];

    const uint32_t vector = *(volatile uint32_t *)(uintptr_t)(__m68k_state->VBR + 0x008);

    A7 = sp;
    PC = vector;
}

[[noreturn]] static void double_fault(struct M68KState *ctx, const struct mmu040_fault *first)
{
    M68K_SaveContext(ctx);

    kprintf("[MMU] Double bus fault, CPU halted\n");
    kprintf("[MMU] First fault at %08x (SSW %04x), second at %08x (SSW %04x)\n",
        first->addr, first->ssw, mmu040_fault.addr, mmu040_fault.ssw);
    kprintf("[MMU] TC=%04x URP=%08x SRP=%08x ITT0=%08x ITT1=%08x DTT0=%08x DTT1=%08x\n",
        ctx->TCR, ctx->URP, ctx->SRP, ctx->ITT0, ctx->ITT1, ctx->DTT0, ctx->DTT1);
    M68K_PrintContext(ctx);
    crash_report("double bus fault");

    while (1) __asm__ volatile("wfe");
}

/* Take the access fault described in mmu040_fault. PC and other registers are as in the frame */
static void deliver_fault(struct M68KState *ctx, uint32_t extra_ssw)
{
    const struct mmu040_fault fault = mmu040_fault;
    const uint32_t ssw = fault.ssw | extra_ssw;

    uint32_t sr = getSR();

    mmu040_log(MMU040_EV_FAULT, fault.addr, ssw, PC, sr | (fault.pending ? 0x10000 : 0));

    mmu040_fault.pending = 0;
    mmu040_fault.taken = 0;
    mmu040_writeback_allowed = 0;
    mmu040_locked = 0;

    for (unsigned i = 0; i < sizeof(frame) / 2; i++)
        ((volatile uint16_t *)frame)[i] = 0;

    frame[0] = swapVC(sr);
    frame_long(0x02, PC);
    frame[3] = 0x7008;
    frame_long(0x08, fault.addr);           /* Effective address */
    frame[6] = ssw;
    frame_long(0x14, fault.addr);           /* Fault address */

    if (fault.pending)
    {
        frame[8] = WBS_VALID | (ssw & 0x7f);    /* WB2S */
        frame_long(0x20, fault.addr);           /* WB2A */
        frame_long(0x24, fault.data);           /* WB2D */
    }

    if ((sr & SR_S) == 0)
    {
        setUSP(A7);
        A7 = (sr & SR_M) ? getMSP() : getISP();
    }

    sr |= SR_S;
    sr &= ~(SR_T0 | SR_T1);
    setSR(sr);
    sync_space();

    if (mmu040_guard_call(push_access_fault))
        double_fault(ctx, &fault);
}

/* Runs under a guard */
static void interpret_insn(void)
{
    if (unlikely((PC & 1) != 0))
    {
        M68K_MMU_RaiseUnalignedPCException();
        return;
    }

    const uint32_t opcode = *(const uint16_t *)mmu040_fetch(PC, 2);
    uint32_t ext = 0;

    /* The second word tells what kind of FPU instruction it is */
    if ((opcode & 0xffc0) == 0xf200)
        ext = *(const uint16_t *)mmu040_fetch(PC + 2, 2);

    mmu040_writeback_allowed = mmu040_store_is_final(opcode, ext);

    /* TAS, CAS and CAS2 */
    mmu040_locked = (opcode & 0xffc0) == 0x4ac0 || ((opcode & 0xf9c0) == 0x08c0 && (opcode & 0x0600) != 0);

    __interpreter_mmu_jumptable_start[opcode](opcode);

    /* Not a tail call. It would need x16 or x17, which hold 68k registers */
    __asm__ volatile("");
}

/* Set by the interpreter when it raises an exception */
uint32_t mmu040_exception_taken;

static uint32_t trace_address;

static void raise_trace(void)
{
    M68K_MMU_RaiseTraceException(trace_address);
}

/* Interpret one instruction, with everything what may happen on the way */
static void step(struct M68KState *ctx)
{
    sync_space();
    snapshot_save();

    const uint32_t address = PC;
    /*
        Trace depends on the T bits from the beginning of the instruction. In particular, RTE which
        sets them is not traced itself: the exception comes after the instruction it returns to.
    */
    const uint32_t tbits = getSR() & (SR_T0 | SR_T1);
    globals.trace_branch_flag = false;
    mmu040_fault.pending = 0;
    mmu040_exception_taken = 0;

    if (unlikely(mmu040_guard_call(interpret_insn)))
    {
        snapshot_restore();
        deliver_fault(ctx, 0);
        return;
    }

    mmu040_writeback_allowed = 0;
    mmu040_locked = 0;

    /* Increase instruction counter */
    reserved_reg_q20 = vaddq_u64(reserved_reg_q20, vsetq_lane_u64(1, vdupq_n_u64(0), 0));

    const bool trace = !mmu040_exception_taken &&
        (tbits == SR_T1 || (tbits == SR_T0 && globals.trace_branch_flag));

    if (unlikely(mmu040_fault.pending))
    {
        /* Trace has to wait until the access fault is handled, RTE will take it */
        deliver_fault(ctx, trace ? SSW_CT : 0);
    }
    else if (unlikely(trace))
    {
        trace_address = address;
        sync_space();
        snapshot_save();
        if (mmu040_guard_call(raise_trace))
        {
            snapshot_restore();
            deliver_fault(ctx, SSW_CT);
        }
    }

    sync_space();
}

static uint32_t irq_level;

static void raise_irq(void)
{
    M68K_MMU_RaiseInterrupt(irq_level);
}

static void process_irq(struct M68KState *ctx)
{
#ifdef PISTORM_ANY_MODEL
    if (unlikely(ctx->INTF.RESET))
    {
        ARMCode = 0;
        return;
    }
#endif

    const uint32_t level = M68K_GetRequestedIRQ(ctx);

    if (level == 7 || level > ((getSR() & SR_IPL) >> SRB_IPL))
    {
        irq_level = level;
        sync_space();
        snapshot_save();

        if (unlikely(mmu040_guard_call(raise_irq)))
        {
            snapshot_restore();
            deliver_fault(ctx, 0);
        }

        sync_space();
    }
}

static void set_register(uint32_t arm_reg, uint32_t value)
{
    switch (arm_reg)
    {
        case REG_D0: D0 = value; break;
        case REG_D1: D1 = value; break;
        case REG_D2: D2 = value; break;
        case REG_D3: D3 = value; break;
        case REG_D4: D4 = value; break;
        case REG_D5: D5 = value; break;
        case REG_D6: D6 = value; break;
        case REG_D7: D7 = value; break;
        case REG_A0: A0 = value; break;
        case REG_A1: A1 = value; break;
        case REG_A2: A2 = value; break;
        case REG_A3: A3 = value; break;
        case REG_A4: A4 = value; break;
        case REG_A5: A5 = value; break;
        case REG_A6: A6 = value; break;
        case REG_A7: A7 = value; break;
    }
}

/* Find the record of translation unit from an address within its code */
static const struct mmu040_record *find_record(uint64_t pc)
{
    const uint64_t base = (uint64_t)globals.m68k_jit_virt_base;
    const uint64_t offset = (pc & ~0x0000001000000000ULL) - base;
    const uint64_t total = globals.m68k_jit_size;

    if ((pc & 3) != 0 || offset >= total)
        return NULL;

    const uint32_t *start = (const uint32_t *)(base + offset);
    const uint32_t *end = (const uint32_t *)(base + total - sizeof(struct mmu040_record));

    for (const uint32_t *p = start; p < end; p++)
    {
        if (p[0] == MMU040_RECORD_MAGIC0 && p[1] == MMU040_RECORD_MAGIC1)
        {
            const struct mmu040_record *rec = (const struct mmu040_record *)p;

            if (rec->count != 0 && (uint64_t)(p - start) <= rec->code_words)
                return rec;
        }
    }

    return NULL;
}

/* Translated code was aborted. Restore the 68k state from the beginning of the instruction */
static void recover_unit(struct M68KState *ctx)
{
    const struct mmu040_record *rec = find_record(mmu040_host_pc);
    uint64_t pc = mmu040_host_pc;

    if (rec == NULL)
    {
        /* Helper function called by the translated code */
        pc = mmu040_host_lr - 4;
        rec = find_record(pc);
    }

    if (rec == NULL)
    {
        M68K_SaveContext(ctx);
        kprintf("[MMU] Access fault at unknown location, PC=%p, LR=%p, address %08x\n",
            mmu040_host_pc, mmu040_host_lr, mmu040_fault.addr);
        M68K_PrintContext(ctx);
        crash_report("access fault at unknown location");
        while (1) __asm__ volatile("wfe");
    }

    const uint64_t host = pc & ~0x0000001000000000ULL;
    const uint32_t offset = rec->code_words - (uint32_t)(((uint64_t)rec - host) / 4);
    uint32_t i = 0;

    if (mmu040_host_insn >= 0 && (uint32_t)mmu040_host_insn < rec->count)
        i = mmu040_host_insn;
    else
        while (i + 1 < rec->count && rec->insn[i + 1].host_offset <= offset)
            i++;

    const struct mmu040_insn *insn = &rec->insn[i];

    for (int r = 0; r < 4; r++)
        if (insn->saved[r] != 0xff)
            set_register(insn->saved[r], mmu040_saved_regs[r]);

    if (insn->reg_cc < 12)
        setSR((uint16_t)mmu040_host_regs[insn->reg_cc]);
    if (insn->reg_fpcr < 12)
        setFPCR((uint16_t)mmu040_host_regs[insn->reg_fpcr]);
    if (insn->reg_fpsr < 12)
        setFPSR((uint32_t)mmu040_host_regs[insn->reg_fpsr]);

    PC = insn->m68k;

    if (insn->fpiar != 0xffffffff)
        setFPIAR(insn->fpiar);

    reserved_reg_q20 = vaddq_u64(reserved_reg_q20, vsetq_lane_u64(insn->insn_count, vdupq_n_u64(0), 0));

    mmu040_fault.taken = 0;
}

static void interpreter_loop(struct M68KState *ctx)
{
    ARMCode = KEEP_RUNNING;

    do
    {
#ifndef PISTORM_ANY_MODEL
        if (unlikely(PC == 0))
            return;
#endif
        step(ctx);

        if (unlikely(ctx->INT64 != 0))
            process_irq(ctx);

        log_poll(ctx);

        /* Back to translated code as soon as possible, e.g. in the handler of trace exception */
    } while (likely(ARMCode != NULL) && ((getSR() & (SR_T0 | SR_T1)) != 0 || (getCACR() & CACR_IE) == 0));
}

static void jit_loop(struct M68KState *ctx)
{
    HostChainSlot *slot = NULL;
    uint64_t slot_epoch = 0;

    while (1)
    {
#ifndef PISTORM_ANY_MODEL
        if (unlikely(PC == 0))
            return;
#endif
        if (unlikely(mmu040_remap_pending))
        {
            const uint32_t spaces = mmu040_remap_pending;

            mmu040_remap_pending = 0;
            M68K_LRUInvalidateSpaces(spaces);
        }

        log_poll(ctx);

        if (unlikely(PC & 1))
        {
            slot = NULL;
            ARMCode = KEEP_RUNNING;
            step(ctx);
            if (ARMCode == NULL)
                return;
            continue;
        }

        const bool super = (getSR() & SR_S) != 0;
        const uint32_t key = PC | (super ? 1 : 0);

        mmu040_shadow_switch(super);

        uint32_t *code = M68K_LRUFind(key);

        if (unlikely(code == NULL))
        {
            uint32_t phys;

            /*
                Code which is not accessible now, usually a page to be loaded by the system. Let the
                interpreter raise the fault. A unit made here could never be used again, it would
                only take space in the JIT cache and make the hash table longer.
            */
            if (!mmu040_jit_translate(PC, super, &phys))
            {
                slot = NULL;
                ARMCode = KEEP_RUNNING;
                step(ctx);

                if (unlikely(ctx->INT64 != 0))
                    process_irq(ctx);
                if (unlikely(ARMCode == NULL))
                    return;
                continue;
            }

            M68K_SaveContext(ctx);

            struct M68KTranslationUnit *unit = M68K_FindUnitMMU(key);

            if (unit == NULL)
            {
                const uint64_t epoch = ctx->JIT_EPOCH;

                unit = M68K_GetTranslationUnit((uint16_t *)(uintptr_t)(key & ~1));

                /* Some units were removed to make place for this one */
                if (ctx->JIT_EPOCH != epoch)
                    mmu040_units_removed();
            }

            M68K_LRUInsert(unit);
            code = unit->mt_HostEntryPoint;

            M68K_LoadContext(ctx);
        }

        /* Previous unit was left through a chained exit leading here, link them */
        if (slot != NULL && slot_epoch == ctx->JIT_EPOCH && slot->cs_M68kAddress == PC)
        {
            slot->cs_HostEntry = (uintptr_t)code;
            slot->cs_Epoch = slot_epoch;
        }
        slot = NULL;

        ARMCode = (void *)code;

        const int aborted = mmu040_guard_call(M68K_FastLoopMMU);

        if (unlikely(aborted))
        {
            recover_unit(ctx);
            ARMCode = KEEP_RUNNING;
            step(ctx);
        }
        else if (unlikely(ctx->MMU_STEP))
        {
            ctx->MMU_STEP = 0;
            ARMCode = KEEP_RUNNING;
            step(ctx);
        }
        else
        {
            /* A chained exit which was not linked yet */
            slot = M68K_ExitSlot;
            slot_epoch = ctx->JIT_EPOCH;
        }

        if (unlikely(ctx->INT64 != 0))
        {
            slot = NULL;
            process_irq(ctx);
        }

        if (unlikely(ARMCode == NULL))
            return;
    }
}

/*
    Start or stop using shadow tables, depending on the MMU registers. Returns true if the MMU is
    active. Code translated in one mode is not valid in the other.
*/
bool mmu040_update_mode(struct M68KState *ctx)
{
    const bool wanted = mmu040_wanted();

    if (likely(!wanted && !mmu040_active))
        return false;

    if (wanted != (mmu040_active != 0))
    {
        M68K_SaveContext(ctx);
        mmu040_log_flush();
        M68K_FlushAllUnits();
        kprintf("[MMU] 68040 MMU %s at PC=%08x: TC=%04x URP=%08x SRP=%08x ITT0=%08x ITT1=%08x DTT0=%08x DTT1=%08x\n",
            wanted ? "on" : "off", ctx->PC, ctx->TCR, ctx->URP, ctx->SRP, ctx->ITT0, ctx->ITT1, ctx->DTT0, ctx->DTT1);
        mmu040_set_active(wanted);
        mmu040_remap_pending = 0;
        ctx->MMU_STEP = 0;
        M68K_LoadContext(ctx);

        if (mmu040_active)
            sync_space();
    }

    return mmu040_active != 0;
}

void mmu040_main_loop(struct M68KState *ctx)
{
    while (1)
    {
        bool leave = false;

#ifdef PISTORM_ANY_MODEL
        if (unlikely(ctx->INTF.RESET))
            leave = true;
#endif
#ifndef PISTORM_ANY_MODEL
        if (unlikely(PC == 0))
            leave = true;
#endif
        if (leave)
        {
            /* The machine is going to be restarted, or the program has ended */
            ctx->TCR &= ~MMU040_TC_E;
            ctx->ITT0 &= ~MMU040_TTR_E;
            ctx->ITT1 &= ~MMU040_TTR_E;
            ctx->DTT0 &= ~MMU040_TTR_E;
            ctx->DTT1 &= ~MMU040_TTR_E;
        }

        if (!mmu040_update_mode(ctx))
            return;

        if ((getSR() & (SR_T0 | SR_T1)) == 0 && (getCACR() & CACR_IE))
            jit_loop(ctx);
        else
            interpreter_loop(ctx);
    }
}
