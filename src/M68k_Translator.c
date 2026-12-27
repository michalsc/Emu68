/*
    Copyright © 2019 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#define _GNU_SOURCE 1

#include "support.h"
#include "EmuFeatures.h"
#include "M68k.h"
#include "RegisterAllocator.h"
#include "lists.h"
#include "tlsf.h"
#include "config.h"
#include "DuffCopy.h"
#include "disasm.h"
#include "cache.h"
#include "globals.h"
#include <emu68/m68k/mmu040.h>
#include <emu68/m68k/mmu040_report.h>

#if SET_FEATURES_AT_RUNTIME
features_t Features;
#endif

#if SET_OPTIONS_AT_RUNTIME
options_t Options = {
    EMU68_M68K_INSN_DEPTH,
    1,
};
#endif

static inline int globalDebug() {
    return globals.debug;
}

static inline bool globalDisasm() {
    return globals.disasm;
}

struct List ICache[EMU68_HASHSIZE];
struct List LRU;
static struct M68KLocalState *local_state;

/*
    Scratch buffer for code generation. The translator always writes here. Once translation is
    complete, the translation unit is allocated with its exact size and the code is copied into it.
    This works because the generated code is position independent: branches within the unit are
    pc-relative and calls to helpers load absolute addresses.

    Nothing may move during translation, since emitters keep pointers into the buffer (fixups,
    chain slots, exit blocks).
*/
#define JIT_SCRATCH_SIZE        (256 * 1024)
/* Stop fetching further m68k instructions when less than this is left in the scratch buffer */
#define JIT_SCRATCH_RESERVE     (16 * 1024)
/* If a translation was stopped by the reserve, grow the buffer by this step for the next one, up to the maximum */
#define JIT_SCRATCH_STEP        (64 * 1024)
#define JIT_SCRATCH_MAX         (1024 * 1024)
static uint32_t *jit_scratch;
static uint32_t jit_scratch_size;
static int jit_scratch_exhausted;

/*
    Replace the scratch buffer with a larger one. Only called between translations, when nothing
    points into the buffer. The old contents are not needed, so no copy is made. If the allocation
    fails, the old buffer stays in use.
*/
static void M68k_GrowScratch(void)
{
    if (jit_scratch_size >= JIT_SCRATCH_MAX)
        return;

    uint32_t new_size = jit_scratch_size + JIT_SCRATCH_STEP;
    uint32_t *new_scratch = tlsf_malloc_aligned(tlsf, new_size, 64);

    if (new_scratch == NULL)
    {
        kprintf("[ICache] Could not grow JIT scratch buffer to %d kB\n", new_size / 1024);
        return;
    }

    tlsf_free(tlsf, jit_scratch);
    jit_scratch = new_scratch;
    jit_scratch_size = new_size;

    kprintf("[ICache] JIT scratch buffer grown to %d kB at %p\n", jit_scratch_size / 1024, jit_scratch);
}

int32_t _pc_rel = 0;

void EMIT_GetOffsetPC(struct TranslatorContext *ctx, int8_t *offset)
{
    // Calculate new PC relative offset
    int new_offset = _pc_rel + *offset;

    // If overflow would occur then compute PC and get new offset
    if (new_offset > 127 || new_offset < -127)
    {
        if (_pc_rel > 0)
            EMIT(ctx, add_immed(REG_PC, REG_PC, _pc_rel));
        else
            EMIT(ctx, sub_immed(REG_PC, REG_PC, -_pc_rel));

        _pc_rel = 0;
        new_offset = *offset;
    }

    *offset = new_offset;
}

void EMIT_AdvancePC(struct TranslatorContext *ctx, uint8_t offset)
{
//if (debug)    kprintf("Emit_AdvancePC(pc_rel=%d, off=%d)\n", _pc_rel, (int)offset);
    // Calculate new PC relative offset
    _pc_rel += (int)offset;

    // If overflow would occur then compute PC and get new offset
    if (_pc_rel > 120 || _pc_rel < -120)
    {
        if (_pc_rel > 0)
            EMIT(ctx, add_immed(REG_PC, REG_PC, _pc_rel));
        else
            EMIT(ctx, sub_immed(REG_PC, REG_PC, -_pc_rel));

        _pc_rel = 0;
    }
}

void EMIT_FlushPC(struct TranslatorContext *ctx)
{
    if (_pc_rel > 0)
            EMIT(ctx, add_immed(REG_PC, REG_PC, _pc_rel));
    else if (_pc_rel < 0)
            EMIT(ctx, sub_immed(REG_PC, REG_PC, -_pc_rel));

    _pc_rel = 0;
}

void EMIT_ResetOffsetPC(struct TranslatorContext *)
{
    _pc_rel = 0;
}

uint32_t EMIT_lineA(struct TranslatorContext *ctx)
{
    uint16_t opcode = cache_read_16(ICACHE, (uintptr_t)ctx->tc_M68kCodePtr++);

    EMIT_FlushPC(ctx);
    if (globals.debug) {
        EMIT_InjectDebugString(ctx, "[JIT] LINE A exception (opcode %04x) at %08x not implemented\n", opcode, ctx->tc_M68kCodePtr - 1);
    }

    EMIT_Exception(ctx, VECTOR_LINE_A, 0);

    EMIT(ctx, INSN_TO_LE(0xffffffff));

    return 1;
}

static uint32_t (*line_array[16])(struct TranslatorContext *ctx) = {
    EMIT_line0,
    EMIT_move,
    EMIT_move,
    EMIT_move,
    EMIT_line4,
    EMIT_line5,
    EMIT_line6,
    EMIT_moveq,
    EMIT_line8,
    EMIT_line9,
    EMIT_lineA,
    EMIT_lineB,
    EMIT_lineC,
    EMIT_lineD,
    EMIT_lineE,
    EMIT_lineF
};

extern struct M68KState *__m68k_state;

static inline uint32_t EmitINSN(struct TranslatorContext *ctx)
{
    if (unlikely((uintptr_t)ctx->tc_M68kCodePtr & 1)) {
        EMIT_FlushPC(ctx);
        EMIT_Exception(ctx, VECTOR_ADDRESS_ERROR, 2, (uint32_t)(uintptr_t)(ctx->tc_M68kCodePtr));
        EMIT(ctx, INSN_TO_LE(0xffffffff));
        return 1;
    } else {
        uint16_t opcode = cache_read_16(ICACHE, (uint32_t)(uintptr_t)ctx->tc_M68kCodePtr);
        uint8_t group = opcode >> 12;

        host_flags = 0;
        if (globals.debug > 2)
        {
            EMIT(ctx,
                hint(0),
                mov_immed_u16(31, opcode, 0),
                movk_immed_u16(31, ((uintptr_t)ctx->tc_M68kCodePtr) >> 16, 1),
                movk_immed_u16(31, ((uintptr_t)ctx->tc_M68kCodePtr), 0)
            );
        }
        if (globals.debug > 1)
            EMIT(ctx, hint(1));

        if ((__m68k_state->JIT_CONTROL2 & JC2F_CHIP_SLOWDOWN) && (uintptr_t)ctx->tc_M68kCodePtr < 0x200000)
        {
            static uint32_t counter;
            const uint32_t repeat_every = 1 + ((__m68k_state->JIT_CONTROL2 >> JC2B_CHIP_SLOWDOWN_RATIO) & JC2_CHIP_SLOWDOWN_RATIO_MASK);
            if (counter++ % repeat_every == 0)
            {
                int8_t off = 0;
                EMIT_GetOffsetPC(ctx, &off);
                EMIT(ctx, ldurh_offset(REG_PC, 0, off));
            }
        }

        return line_array[group](ctx);
    }
}

void __clear_cache(void *begin, void *end)
{
    arm_flush_cache((uintptr_t)begin, (uintptr_t)end - (uintptr_t)begin);
    arm_icache_invalidate((uintptr_t)begin, (uintptr_t)end - (uintptr_t)begin);
}

#define RTSTACK_SIZE    32
uint16_t *ReturnStack[RTSTACK_SIZE];
uint16_t ReturnStackDepth = 0;

void M68K_PushReturnAddress(uint16_t *ret_addr)
{
    if (EMU68_USE_RETURN_STACK) {
        if (ReturnStackDepth >= RTSTACK_SIZE) {
            for (int i=1; i < RTSTACK_SIZE; i++) {
                ReturnStack[i-1] = ReturnStack[i];
            }
            ReturnStackDepth--;
        }

        ReturnStack[ReturnStackDepth++] = ret_addr;
    }
}

uint16_t *M68K_PopReturnAddress(uint8_t *success)
{
    uint16_t *ptr;

    if (EMU68_USE_RETURN_STACK && ReturnStackDepth > 0)
    {
        ptr = ReturnStack[--ReturnStackDepth];

        if (success)
            *success = 1;
    }
    else
    {
        ptr = (uint16_t *)0xffffffff;
        if (success)
            *success = 0;
    }

    return ptr;
}

void M68K_ResetReturnStack()
{
    ReturnStackDepth = 0;
}

uint16_t *m68k_high;
uint16_t *m68k_low;
uint32_t insn_count;
uint32_t prologue_size = 0;
uint32_t epilogue_size = 0;
uint32_t conditionals_count = 0;

// Bad hack: two registers holding addresses of Load96bit and Save96bit
uint8_t reg_Load96;
uint8_t reg_Save96;
uint32_t val_FPIAR;

bool EMIT_LocalExit(struct TranslatorContext *ctx, uint32_t insn_fixup, uint16_t *pc)
{
    uint8_t cpuctx = 0xff;

    /* Check if inner loop is an option */
    bool inner_loop = ctx->tc_OrigM68kCodePtr == pc;

    if (inner_loop) {
        //kprintf("[JIT] Doing inner loop from local exit!\n");
        cpuctx = RA_GetCTX(ctx);
    }

#if EMU68_INSN_COUNTER
    EMIT(ctx, mov_simd_to_reg(0, CTX_INSN_COUNT));
#endif

    RA_StoreDirtyFPURegs(ctx);
    RA_StoreDirtyM68kRegs(ctx);

    EMIT_FlushPC(ctx);

    RA_FlushCTX(ctx);
    RA_StoreCC(ctx);
    RA_StoreFPCR(ctx);
    RA_StoreFPSR(ctx);
    
    if (inner_loop) {
        EMIT(ctx, ldr64_offset(cpuctx, 1, __builtin_offsetof(struct M68KState, INT64)));
    }
    
#if EMU68_INSN_COUNTER
    EMIT(ctx,
        add64_immed(0, 0, (insn_count + insn_fixup) & 0xfff),
        mov_reg_to_simd(CTX_INSN_COUNT, 0)
    );
#else
    (void)insn_fixup;
#endif
    if (val_FPIAR != 0xffffffff)
    {
        EMIT_LoadImmediate(ctx, 0, val_FPIAR);
        EMIT(ctx, 
            mov_reg_to_simd(REG_FPIAR, 0)
        );
    }

    if (inner_loop)
    {
        EMIT(ctx, cbz_64(1, 0));
    }

    EMIT(ctx, bx_lr());

    return inner_loop;
}

static void EMIT_SyncContext(struct TranslatorContext *ctx, uint32_t insn_fixup)
{
#if EMU68_INSN_COUNTER
    EMIT(ctx, mov_simd_to_reg(0, CTX_INSN_COUNT));
#endif

    RA_StoreDirtyFPURegs(ctx);
    RA_StoreDirtyM68kRegs(ctx);

    EMIT_FlushPC(ctx);

    RA_StoreCC(ctx);
    RA_StoreFPCR(ctx);
    RA_StoreFPSR(ctx);

#if EMU68_INSN_COUNTER
    EMIT(ctx,
        add64_immed(0, 0, (insn_count + insn_fixup) & 0xfff),
        mov_reg_to_simd(CTX_INSN_COUNT, 0)
    );
#else
    (void)insn_fixup;
#endif
    if (val_FPIAR != 0xffffffff)
    {
        EMIT_LoadImmediate(ctx, 0, val_FPIAR);
        EMIT(ctx, 
            mov_reg_to_simd(REG_FPIAR, 0)
        );
    }
}

void EMIT_LocalExitNoLoop(struct TranslatorContext *ctx, uint32_t insn_fixup)
{
    EMIT_SyncContext(ctx, insn_fixup);

    EMIT(ctx, bx_lr());
}

/*
    Leave the unit with the m68k context in sync and PC set to target, an address known at
    the translation time. Instead of going back to the main loop, the code branches directly
    to the unit linked in the chain slot. This is done only if the link was made in current
    epoch, no interrupt is pending and the break of JIT loop was not requested (x12
    cleared). Otherwise the code returns to the main loop with address of the slot in x12,
    so that the main loop can link the slot with the unit it executes next.
*/
static void EMIT_ChainJump(struct TranslatorContext *ctx, uint16_t *target)
{
    EMIT(ctx,
        cbz_64(12, 11),
        ldr64_pcrel(0, 11),
        ldr64_pcrel(1, 12),
        mov_simd_to_reg(2, CTX_POINTER),
        ldr64_offset(2, 3, __builtin_offsetof(struct M68KState, JIT_EPOCH)),
        ldr64_offset(2, 2, __builtin_offsetof(struct M68KState, INT64)),
        cmp64_reg(1, 3, LSL, 0),
        ccmp64_reg(2, 31, 0, A64_CC_EQ),
        b_cc(A64_CC_NE, 2),
        br(0),
        adr(12, 8),
        bx_lr()
    );

    HostChainSlot *slot = (HostChainSlot *)ctx->tc_CodePtr;

    EMIT(ctx, 0, 0, 0, 0, 0);

    slot->cs_HostEntry = 0;
    slot->cs_Epoch = CHAIN_EPOCH_NONE;
    slot->cs_M68kAddress = (uint32_t)(uintptr_t)target;
}

/*
    Exit of the direction of a conditional branch which the translator does not follow. If it
    leads to the start of this unit, it loops inside the unit as EMIT_LocalExit does and needs
    no chain slot. Returns true in that case, the caller passes it on with the exit block.
*/
bool EMIT_ChainedExit(struct TranslatorContext *ctx, uint32_t insn_fixup, uint16_t *target)
{
    if (ctx->tc_OrigM68kCodePtr == target)
        return EMIT_LocalExit(ctx, insn_fixup, target);

    EMIT_SyncContext(ctx, insn_fixup);
    EMIT_ChainJump(ctx, target);

    return false;
}

uint16_t * m68k_entry_point;
uint8_t host_flags;

/*
    Translation with 68040 MMU active.

    An access fault takes the 68k state back to the beginning of the instruction, which is then
    executed again by the interpreter. This is possible if the state was not changed before the
    last access made by the instruction. The ARM code of every instruction is checked for that:

    - CC, FPCR and FPSR kept in temporary registers are stored before the instruction,
    - 68k registers changed too early are saved in a SIMD register before the instruction,
    - if nothing helps, the instruction is left to the interpreter.
*/
uint32_t mmu040_jit_insn;
static struct mmu040_insn mmu_insn[JCCB_INSN_DEPTH_MASK + 2];
/* The first instruction was not accessible completely, the unit is good for one use only */
static bool mmu_unit_unusable;

#define ARM_68K_REGS    ((1u << REG_D0) | (1u << REG_D1) | (1u << REG_D2) | (1u << REG_D3) | \
                         (1u << REG_D4) | (1u << REG_D5) | (1u << REG_D6) | (1u << REG_D7) | \
                         (1u << REG_A0) | (1u << REG_A1) | (1u << REG_A2) | (1u << REG_A3) | \
                         (1u << REG_A4) | (1u << REG_A5) | (1u << REG_A6) | (1u << REG_A7))

struct CodeCheck
{
    uint32_t    cc_Written;     /* registers changed before the last access */
    bool        cc_Helper;      /* memory is accessed by a helper function */
    bool        cc_Access;      /* there is an access to 68k memory or an exception */
    bool        cc_Bad;         /* cannot be restarted */
};

/* General purpose registers written by an ARM instruction, loads and stores excluded */
static uint32_t ARM_WrittenRegs(uint32_t op)
{
    const uint32_t rd = 1u << (op & 31);

    /* Data processing - immediate */
    if ((op & 0x1c000000) == 0x10000000)
        return rd;

    /* Branches and system: MRS */
    if ((op & 0x1c000000) == 0x14000000)
        return ((op & 0xfff00000) == 0xd5300000) ? rd : 0;

    /* Data processing - register. Conditional compare has no destination */
    if ((op & 0x0e000000) == 0x0a000000)
        return ((op & 0x1fe00000) == 0x1a400000) ? 0 : rd;

    /* SIMD and FPU: only moves and conversions to general purpose registers */
    if ((op & 0xbfe0fc00) == 0x0e003c00 || (op & 0xbfe0fc00) == 0x0e002c00)
        return rd;
    if ((op & 0x7f20fc00) == 0x1e200000 || (op & 0x7f200000) == 0x1e000000)
    {
        const uint32_t opcode = (op >> 16) & 7;
        return (opcode == 2 || opcode == 3 || opcode == 7) ? 0 : rd;
    }

    return 0;
}

static void CheckCode(const uint32_t *start, const uint32_t *end, const uint32_t *exit_start, uint32_t ctx_regs, struct CodeCheck *cc)
{
    uint32_t written = 0;
    bool state_written = false;
    bool load = false;
    bool store_after_load = false;

    cc->cc_Written = 0;
    cc->cc_Helper = false;
    cc->cc_Access = false;
    cc->cc_Bad = false;

    for (const uint32_t *p = start; p < end; p++)
    {
        const uint32_t op = LE32(*p);
        bool access = false;
        bool is_store = false;
        bool exclusive = false;
        uint32_t regs = 0;

        if ((op & 0x0a000000) == 0x08000000)
        {
            /* Loads and stores */
            const uint32_t rn = (op >> 5) & 31;
            const bool simd = (op & (1 << 26)) != 0;
            const bool literal = (op & 0x3b000000) == 0x18000000;

            exclusive = (op & 0x3f000000) == 0x08000000;
            access = !literal && rn != 31 && (ctx_regs & (1u << rn)) == 0;

            if (literal)
            {
                if (!simd) regs |= 1u << (op & 31);
            }
            else if (exclusive)
            {
                is_store = (op & (1 << 22)) == 0;
                regs |= is_store ? 1u << ((op >> 16) & 31) : 1u << (op & 31);
            }
            else if ((op & 0x3a000000) == 0x28000000)
            {
                /* Pairs */
                is_store = (op & (1 << 22)) == 0;
                if (!simd && !is_store) regs |= (1u << (op & 31)) | (1u << ((op >> 10) & 31));
                if (op & (1 << 23)) regs |= 1u << rn;
            }
            else if ((op & 0x3a000000) == 0x38000000)
            {
                /* Single registers */
                is_store = simd ? (op & (1 << 22)) == 0 : ((op >> 22) & 3) == 0;
                if (!simd && !is_store) regs |= 1u << (op & 31);
                if ((op & 0x01200400) == 0x00000400) regs |= 1u << rn;
            }
            else
            {
                /* SIMD structures, not used by the translator */
                cc->cc_Bad = true;
            }
        }
        else if ((op & 0xffe0001f) == 0xd4000001)
        {
            /* SVC: the exception restarts the instruction */
            access = ((op >> 5) & 0xffff) >= MMU040_SVC_RESTART;
        }
        else if ((op & 0xfffffc1f) == 0xd63f0000)
        {
            /* Helper function, it may load or store */
            access = true;
            cc->cc_Helper = true;
        }
        else if ((op & 0x7c000000) == 0x14000000 || (op & 0xff000000) == 0x54000000 || (op & 0x7c000000) == 0x34000000)
        {
            /* Branch backwards within the instruction. Loops of exclusive accesses are fine */
            int32_t distance;

            if ((op & 0x7c000000) == 0x14000000)
                distance = (int32_t)(op << 6) >> 6;
            else if ((op & 0x7e000000) == 0x36000000)
                distance = (int32_t)(op << 13) >> 18;
            else
                distance = (int32_t)(op << 8) >> 13;

            if (distance < 0 && p + distance >= start && cc->cc_Access)
            {
                bool locked = false;
                for (const uint32_t *q = p + distance; q < p; q++)
                    if ((LE32(*q) & 0x3f000000) == 0x08000000)
                        locked = true;
                if (!locked)
                    cc->cc_Bad = true;
            }
        }
        else
        {
            regs = ARM_WrittenRegs(op);

            /* Insertion into v19-v21, where SR, FPSR, stack pointers and other registers are */
            if ((op & 0xffe08400) == 0x4e000400 && ((op >> 11) & 15) == 3 && (op & 31) >= 19 && (op & 31) <= 21)
                state_written = true;
            if ((op & 0xffe08400) == 0x6e000400 && (op & 31) >= 19 && (op & 31) <= 21)
                state_written = true;
        }

        if (access)
        {
            cc->cc_Access = true;
            cc->cc_Written |= written;

            if (state_written)
                cc->cc_Bad = true;

            /* Something read by this instruction could have been changed by it already */
            if (store_after_load)
                cc->cc_Bad = true;

            /* Exit code is moved to another place, an access from there would not be recognized */
            if (exit_start != NULL && p >= exit_start && (op & 0xffe0001f) != 0xd4000001)
                cc->cc_Bad = true;

            if (is_store && load && !exclusive)
                store_after_load = true;
            else if (!is_store)
                load = true;
        }

        ctx_regs &= ~regs;
        written |= regs;

        /* mov xN, v20.d[1] - pointer to the CPU context */
        if ((op & 0xffffffe0) == 0x4e183e80)
            ctx_regs |= 1u << (op & 31);

        /* Chain slot follows: adr x12, #8; ret */
        if (op == 0xd65f03c0 && p > start && (LE32(p[-1]) & 0x9f00001f) == 0x1000000c)
            p += sizeof(HostChainSlot) / 4;
    }
}

/* Registers loaded by MOVEM can be loaded once more, unless they are used to compute the address */
static uint32_t MovemReloadable(uint16_t opcode, uint16_t *ptr)
{
    static const uint8_t arm_reg[16] = {
        REG_D0, REG_D1, REG_D2, REG_D3, REG_D4, REG_D5, REG_D6, REG_D7,
        REG_A0, REG_A1, REG_A2, REG_A3, REG_A4, REG_A5, REG_A6, REG_A7
    };
    uint32_t mask = 0;

    if ((opcode & 0xff80) != 0x4c80)
        return 0;

    const uint16_t list = cache_read_16(ICACHE, (uint32_t)(uintptr_t)(ptr + 1));
    const uint32_t mode = (opcode >> 3) & 7;

    for (int i = 0; i < 16; i++)
        if (list & (1 << i))
            mask |= 1u << arm_reg[i];

    if (mode >= 2 && mode <= 6)
        mask &= ~(1u << arm_reg[8 + (opcode & 7)]);

    if (mode == 6 || (opcode & 0x3f) == 0x3b)
        mask &= ~(1u << arm_reg[cache_read_16(ICACHE, (uint32_t)(uintptr_t)(ptr + 2)) >> 12]);

    return mask;
}

/* Instructions which change the address space, control registers or always end up with an exception */
static bool NeedsInterpreter(uint16_t opcode)
{
    switch (opcode)
    {
        case 0x007c: case 0x027c: case 0x0a7c:              /* ORI, ANDI, EORI to SR */
        case 0x0cfc: case 0x0efc:                           /* CAS2 */
        case 0x4afc:                                        /* ILLEGAL */
        case 0x4e70: case 0x4e72: case 0x4e73: case 0x4e77: /* RESET, STOP, RTE, RTR */
        case 0x4e7a: case 0x4e7b:                           /* MOVEC */
            return true;
    }

    return (opcode & 0xffc0) == 0x46c0 ||                   /* MOVE to SR */
           (opcode & 0xfff0) == 0x4e40 ||                   /* TRAP */
           ((opcode & 0xff00) == 0x0e00 && (opcode & 0x00c0) != 0x00c0) || /* MOVES */
           (opcode & 0xf000) == 0xa000 ||                   /* Line A */
           (opcode & 0xff00) == 0xf400 ||                   /* CINV, CPUSH */
           (opcode & 0xff00) == 0xf500 ||                   /* PFLUSH, PTEST */
           (opcode & 0xff80) == 0xf300;                     /* FSAVE, FRESTORE */
}

/* Leave the unit and execute the next instruction in the interpreter */
static void EMIT_InterpretNext(struct TranslatorContext *ctx)
{
    EMIT_SyncContext(ctx, 0);

    EMIT(ctx,
        mov_simd_to_reg(0, CTX_POINTER),
        mov_immed_u16(1, 1, 0),
        str_offset(0, 1, __builtin_offsetof(struct M68KState, MMU_STEP)),
        bx_lr(),
        INSN_TO_LE(MARKER_STOP)
    );
}

/*
    Translate one instruction. Returns 0 if the unit has to end before this instruction. This is
    never the case for the first one.
*/
static uint32_t EmitINSN_MMU(struct TranslatorContext *ctx)
{
    uint16_t * const m68k_ptr = ctx->tc_M68kCodePtr;
    uint32_t * const code_ptr = ctx->tc_CodePtr;
    const uint8_t saved_host_flags = host_flags;
    const uint8_t saved_Load96 = reg_Load96;
    const uint8_t saved_Save96 = reg_Save96;
    const int32_t saved_pc_rel = _pc_rel;
    const uint32_t saved_FPIAR = val_FPIAR;
    const uint16_t saved_depth = ReturnStackDepth;
    uint16_t *saved_stack[RTSTACK_SIZE];
    struct RAState saved_ra;
    uint32_t save_mask = 0;
    bool sync_state = false;
    uint32_t count = 0;

    struct mmu040_insn *insn = &mmu_insn[mmu040_jit_insn];

    /* No more space in the record, happens only if instructions do not count */
    if (mmu040_jit_insn >= sizeof(mmu_insn) / sizeof(mmu_insn[0]))
        return 0;

    insn->host_offset = ctx->tc_CodePtr - ctx->tc_CodeStart;
    insn->m68k = (uint32_t)(uintptr_t)m68k_ptr;
    insn->fpiar = val_FPIAR;
    insn->insn_count = insn_count;
    for (int i = 0; i < 4; i++)
        insn->saved[i] = 0xff;
    insn->reg_cc = insn->reg_fpcr = insn->reg_fpsr = 0xff;

    mmu040_jit_fetch_failed = 0;
    mmu040_jit_fetch_base = (uint32_t)(uintptr_t)m68k_ptr;

    const uint16_t opcode = ((uintptr_t)m68k_ptr & 1) ? 0 : cache_read_16(ICACHE, (uint32_t)(uintptr_t)m68k_ptr);
    bool interpret = mmu040_jit_fetch_failed || ((uintptr_t)m68k_ptr & 1) || NeedsInterpreter(opcode);

#if EMU68_MMU040_REPORT
    /* ADDQ.W and SUBQ.W #1,274(A6), see struct mmu040_report */
    if (!interpret && (opcode == 0x526e || opcode == 0x536e) && cache_read_16(ICACHE, (uint32_t)(uintptr_t)(m68k_ptr + 1)) == 274)
        interpret = true;
#endif

    if (!interpret)
    {
        RA_SaveAllocator(&saved_ra);
        for (int i = 0; i < saved_depth; i++)
            saved_stack[i] = ReturnStack[i];

        const uint32_t reloadable = MovemReloadable(opcode, m68k_ptr);
        uint32_t dirty_regs = 0;

        if (saved_ra.reg_CC != 0xff && saved_ra.mod_CC)
            dirty_regs |= 1u << (insn->reg_cc = saved_ra.reg_CC);
        if (saved_ra.reg_FPCR != 0xff && saved_ra.mod_FPCR)
            dirty_regs |= 1u << (insn->reg_fpcr = saved_ra.reg_FPCR);
        if (saved_ra.reg_FPSR != 0xff && saved_ra.mod_FPSR)
            dirty_regs |= 1u << (insn->reg_fpsr = saved_ra.reg_FPSR);

        for (int attempt = 0; ; attempt++)
        {
            struct CodeCheck check;
            uint32_t *exit_start = NULL;
            uint32_t *end;

            if (sync_state)
            {
                RA_SyncState(ctx);
                insn->reg_cc = insn->reg_fpcr = insn->reg_fpsr = 0xff;
            }

            /* Copy the registers which are changed too early */
            for (int r = 0, lane = 0; r < 32; r++)
            {
                if (save_mask & (1u << r))
                {
                    EMIT(ctx, mov_reg_to_simd(MMU040_SAVE_VN, TS_S, lane, r));
                    insn->saved[lane++] = r;
                }
            }

            const uint8_t cpuctx = RA_TryCTX(ctx);
            uint32_t * const body = ctx->tc_CodePtr;

            count = EmitINSN(ctx);

            /*
                Some part of this instruction is not accessible? Reads behind its end are made only
                to look for optimizations.
            */
            if (mmu040_jit_fetch_failed)
            {
                const uint32_t length = 2 * M68K_GetINSNLength(m68k_ptr);

                if (mmu040_jit_fetch_addr - (uint32_t)(uintptr_t)m68k_ptr < length)
                    interpret = true;
            }

            /* Data which the emitters leave behind the code */
            end = ctx->tc_CodePtr;
            if (end[-1] == INSN_TO_LE(MARKER_EXIT_BLOCK))
            {
                end -= 5;
                exit_start = end - end[2];
            }
            else if (end[-1] == INSN_TO_LE(MARKER_DOUBLE_EXIT))
            {
                end -= 7;
                exit_start = end - end[4];
            }
            else if (end[-1] == INSN_TO_LE(0xfffffffe))
            {
                end -= 3 + end[-3];
            }
            else if ((LE32(end[-1]) & 0xfffffff0) == 0xfffffff0)
            {
                end--;
            }

            CheckCode(body, end, exit_start, cpuctx < 32 ? 1u << cpuctx : 0, &check);

            const uint32_t needed = check.cc_Written & ARM_68K_REGS & ~reloadable;

            /*
                State which was not stored is taken from temporary registers, if they still have it
                at the last access. Helper functions can use these registers for something else.
            */
            const bool need_sync = check.cc_Access && RA_WasDirty(&saved_ra) &&
                (check.cc_Helper || (check.cc_Written & dirty_regs) != 0);

            if (check.cc_Bad || __builtin_popcount(needed | save_mask) > 4)
                interpret = true;

            if (interpret || ((needed & ~save_mask) == 0 && (!need_sync || sync_state)))
                break;

            /* Four registers and the state can be added one after another, it has to end some time */
            if (attempt > 6)
            {
                interpret = true;
                break;
            }

            save_mask |= needed;
            sync_state |= need_sync;

            /* Take everything back and try again */
            ctx->tc_CodePtr = code_ptr;
            ctx->tc_M68kCodePtr = m68k_ptr;
            RA_RestoreAllocator(&saved_ra);
            _pc_rel = saved_pc_rel;
            host_flags = saved_host_flags;
            val_FPIAR = saved_FPIAR;
            reg_Load96 = saved_Load96;
            reg_Save96 = saved_Save96;
            ReturnStackDepth = saved_depth;
            for (int i = 0; i < saved_depth; i++)
                ReturnStack[i] = saved_stack[i];
            mmu040_jit_fetch_failed = 0;
        }

        if (interpret)
        {
            ctx->tc_CodePtr = code_ptr;
            RA_RestoreAllocator(&saved_ra);
            _pc_rel = saved_pc_rel;
            val_FPIAR = saved_FPIAR;
            reg_Load96 = saved_Load96;
            reg_Save96 = saved_Save96;
            ReturnStackDepth = saved_depth;
        }
    }

    if (interpret)
    {
        ctx->tc_M68kCodePtr = m68k_ptr;
        host_flags = 0;

        /* Not accessible now, but this can change. End the unit here, or do not keep it */
        if (mmu040_jit_fetch_failed && mmu040_jit_fetch_addr - (uint32_t)(uintptr_t)m68k_ptr < 24)
        {
            if (mmu040_jit_insn != 0)
                return 0;
            mmu_unit_unusable = true;
        }

        for (int i = 0; i < 4; i++)
            insn->saved[i] = 0xff;
        insn->reg_cc = insn->reg_fpcr = insn->reg_fpsr = 0xff;

        EMIT_InterpretNext(ctx);
        count = 1;
    }

    mmu040_jit_insn++;

    return count;
}

/* Put the record behind the marker at the end of translated code. Returns its length in bytes */
static uint32_t M68K_PutRecord(struct TranslatorContext *ctx, bool super)
{
    struct mmu040_record *rec = (struct mmu040_record *)ctx->tc_CodePtr;
    const uint32_t length = sizeof(struct mmu040_record) + mmu040_jit_insn * sizeof(struct mmu040_insn);

    m68k_low = (uint16_t *)(uintptr_t)mmu040_jit_span[0].low;
    m68k_high = (uint16_t *)(uintptr_t)mmu040_jit_span[0].high;

    rec->magic[0] = MMU040_RECORD_MAGIC0;
    rec->magic[1] = MMU040_RECORD_MAGIC1;
    rec->code_words = ctx->tc_CodePtr - ctx->tc_CodeStart;
    rec->count = mmu040_jit_insn;
    rec->code_epoch = mmu040_code_epoch;
    rec->spans = mmu_unit_unusable ? 0 : mmu040_jit_spans;

    for (uint32_t i = 0; i < mmu040_jit_spans; i++)
    {
        struct mmu040_span *span = &rec->span[i];

        *span = mmu040_jit_span[i];
        mmu040_jit_translate(span->low, super, &span->phys);
        span->generation = mmu040_mark_code_page(span->low, super, span->phys);
    }

    for (uint32_t i = 0; i < mmu040_jit_insn; i++)
        rec->insn[i] = mmu_insn[i];

    return length;
}

struct DisasmOut {
    uint16_t *do_M68kAddr;
    uint32_t *do_ArmAddr;
    uint32_t do_M68kCount;
    uint32_t do_ArmCount;
} disasm_items[512], *disasm_ptr;

static inline uintptr_t M68K_Translate(struct TranslatorContext *ctx)
{
    struct List exitList;
    m68k_entry_point = ctx->tc_M68kCodeStart;
    uintptr_t hash = (uintptr_t)ctx->tc_M68kCodeStart;
    int var_EMU68_MAX_LOOP_COUNT = (__m68k_state->JIT_CONTROL >> JCCB_LOOP_COUNT) & JCCB_LOOP_COUNT_MASK;
    if (var_EMU68_MAX_LOOP_COUNT == 0)
        var_EMU68_MAX_LOOP_COUNT = JCCB_LOOP_COUNT_MASK + 1;
    uint32_t var_EMU68_M68K_INSN_DEPTH = (__m68k_state->JIT_CONTROL >> JCCB_INSN_DEPTH) & JCCB_INSN_DEPTH_MASK;
    if (var_EMU68_M68K_INSN_DEPTH == 0)
        var_EMU68_M68K_INSN_DEPTH = JCCB_INSN_DEPTH_MASK + 1;

    ctx->tc_CodePtr = ctx->tc_CodeStart;
    ctx->tc_OrigM68kCodePtr = ctx->tc_M68kCodeStart;
    ctx->tc_M68kCodePtr = ctx->tc_M68kCodeStart;

    uint16_t *last_rev_jump = (uint16_t *)0xffffffff;

    NEWLIST(&exitList);

    disasm_ptr = disasm_items;

    host_flags = 0;
    reg_Load96 = 0xff;
    reg_Save96 = 0xff;
    val_FPIAR = 0xffffffff;

    int debug = 0;
    int disasm = 0;

    if ((uint32_t)(uintptr_t)ctx->tc_M68kCodePtr >= globals.debug_range_min && (uint32_t)(uintptr_t)ctx->tc_M68kCodePtr <= globals.debug_range_max) {
        debug = globalDebug();
        disasm = globalDisasm();
    }

    if (RA_GetTempAllocMask()) {
        kprintf("[ICache] Temporary register alloc mask on translate start is non-zero %x\n", RA_GetTempAllocMask());

        while(1);
    }

    M68K_ResetReturnStack();

    if (debug) {
        uint32_t hash_calc = (hash >> EMU68_HASHSHIFT) & EMU68_HASHMASK;
        kprintf("[ICache] Creating new translation unit with hash %04x (m68k code @ %p)\n", hash_calc, (void*)ctx->tc_M68kCodePtr);
        if (debug > 1)
            M68K_PrintContext(__m68k_state);
    }

    int lr_is_saved = 0;
    
    prologue_size = 0;
    epilogue_size = 0;
    conditionals_count = 0;

    insn_count = 0;

    (void)prologue_size;
    (void)lr_is_saved;

    RA_ClearChangedMask();

    prologue_size = ctx->tc_CodePtr - ctx->tc_CodeStart;

    int break_loop = FALSE;
    uint32_t pending_exit_words = 0;
    int inner_loop = FALSE;
    int soft_break = FALSE;
    int max_rev_jumps = 0;

    int inner_loop_length = 0;
    int inner_loop_limit = 0;

    m68k_low = ctx->tc_M68kCodePtr;
    m68k_high = ctx->tc_M68kCodePtr + 2;

    /* Next page may be not accessible, take only the words which were really used */
    if (mmu040_active)
        m68k_high = m68k_low;

    /* Space for the record of the unit */
    const intptr_t scratch_reserve = (JIT_SCRATCH_RESERVE + (mmu040_active ? sizeof(mmu_insn) : 0)) / 4;
    mmu040_jit_insn = 0;

    while (break_loop == FALSE && soft_break == FALSE && insn_count < var_EMU68_M68K_INSN_DEPTH &&
           (intptr_t)(ctx->tc_CodeEnd - ctx->tc_CodePtr) - (intptr_t)pending_exit_words > scratch_reserve)
    {
        uint16_t insn_consumed;
        uint16_t * const in_code = ctx->tc_M68kCodePtr;
        uint32_t * const out_code = ctx->tc_CodePtr;

        if (insn_count && ((uintptr_t)ctx->tc_M68kCodePtr < (uintptr_t)local_state[insn_count-1].mls_M68kPtr))
        {
            int found = -1;

            for (int i=insn_count - 1; i >= 0; --i)
            {
                if (local_state[i].mls_M68kPtr == ctx->tc_M68kCodePtr)
                {
                    found = i;
                    break;
                }
            }

            if (found > 0)
            {
                if ((insn_count - found - 1) > (var_EMU68_M68K_INSN_DEPTH - insn_count))
                {
                    break;
                }
            }
        }

        local_state[insn_count].mls_HostOffset = ctx->tc_CodePtr - ctx->tc_CodeStart;
        local_state[insn_count].mls_M68kPtr = ctx->tc_M68kCodePtr;
        local_state[insn_count].mls_PCRel = _pc_rel;

        if (unlikely(mmu040_active))
        {
            insn_consumed = EmitINSN_MMU(ctx);

            /* The instruction could not be translated here, end the unit in front of it */
            if (insn_consumed == 0)
                break;
        }
        else
            insn_consumed = EmitINSN(ctx);

        if (ctx->tc_M68kCodePtr < m68k_low)
            m68k_low = ctx->tc_M68kCodePtr;
        if (ctx->tc_M68kCodePtr > m68k_high)
            m68k_high = ctx->tc_M68kCodePtr;

        insn_count+=insn_consumed;
        if (ctx->tc_CodePtr[-1] == INSN_TO_LE(0xfffffff0))
        {
            lr_is_saved = 1;
            ctx->tc_CodePtr--;
        }
        if (ctx->tc_CodePtr[-1] == INSN_TO_LE(MARKER_STOP))
        {
            ctx->tc_CodePtr--;
            break_loop = TRUE;
        }
        if (ctx->tc_CodePtr[-1] == INSN_TO_LE(MARKER_BREAK))
        {
            ctx->tc_CodePtr--;
            soft_break = TRUE;
        }
        if (ctx->tc_CodePtr[-1] == INSN_TO_LE(MARKER_EXIT_BLOCK))
        {
            struct ExitBlock *eb;
            
            ctx->tc_CodePtr -= 5;
            
            bool inner_loop = ctx->tc_CodePtr[3];
            uint32_t insn_count = ctx->tc_CodePtr[2];
            uint32_t fixup_type = ctx->tc_CodePtr[1];
            uint32_t fixup_target = ctx->tc_CodePtr[0];

            eb = tlsf_malloc(tlsf, sizeof(struct ExitBlock) + 4 * insn_count);

            eb->eb_Type = MARKER_EXIT_BLOCK;
            eb->eb_InstructionCount = insn_count;
            eb->eb_LoopFixup = inner_loop;
            eb->eb_FixupType = fixup_type;
            eb->eb_FixupLocation = ctx->tc_CodePtr - fixup_target;

            ctx->tc_CodePtr -= insn_count;

            for (unsigned i=0; i < insn_count; i++) {
                eb->eb_HostCode[i] = ctx->tc_CodePtr[i];
            }

            ADDTAIL(&exitList, &eb->eb_Node);
            pending_exit_words += insn_count;
        }
        if (ctx->tc_CodePtr[-1] == INSN_TO_LE(MARKER_DOUBLE_EXIT))
        {
            struct DoubleExitBlock *eb;

            ctx->tc_CodePtr -= 7;

            bool inner_loop = ctx->tc_CodePtr[5];
            uint32_t insn_count = ctx->tc_CodePtr[4];
            uint32_t fixup2_type = ctx->tc_CodePtr[3];
            uint32_t fixup2_target = ctx->tc_CodePtr[2];
            uint32_t fixup1_type = ctx->tc_CodePtr[1];
            uint32_t fixup1_target = ctx->tc_CodePtr[0];

            eb = tlsf_malloc(tlsf, sizeof(struct DoubleExitBlock) + 4 * insn_count);

            eb->eb_Type = MARKER_DOUBLE_EXIT;
            eb->eb_InstructionCount = insn_count;
            eb->eb_LoopFixup = inner_loop;
            eb->eb_Fixup1Type = fixup1_type;
            eb->eb_Fixup1Location = ctx->tc_CodePtr - fixup1_target;
            eb->eb_Fixup2Type = fixup2_type;
            eb->eb_Fixup2Location = ctx->tc_CodePtr - fixup2_target;

            ctx->tc_CodePtr -= insn_count;

            for (unsigned i = 0; i < insn_count; i++)
            {
                eb->eb_HostCode[i] = ctx->tc_CodePtr[i];
            }

            ADDTAIL(&exitList, &eb->eb_Node);
            pending_exit_words += insn_count;
        }
        if (ctx->tc_CodePtr[-1] == INSN_TO_LE(0xfffffffe))
        {
            uint32_t *tmpptr;
            uint32_t *branch_mod[10];
            uint32_t branch_cnt;
            int local_branch_done = 0;
            ctx->tc_CodePtr--;
            ctx->tc_CodePtr--;  /* Remove branch target (unused!) */
            branch_cnt = *--ctx->tc_CodePtr;

            for (unsigned i=0; i < branch_cnt; i++)
            {
                uintptr_t ptr = *(uint32_t *)--ctx->tc_CodePtr;
                ptr |= (uintptr_t)ctx->tc_CodePtr & 0xffffffff00000000;
                branch_mod[i] = (uint32_t *)ptr;
            }

            tmpptr = ctx->tc_CodePtr;

            conditionals_count++;

            if (!local_branch_done)
            {
                EMIT_LocalExitNoLoop(ctx, 0);
            }
            int distance = ctx->tc_CodePtr - tmpptr;

            for (unsigned i=0; i < branch_cnt; i++) {
                //kprintf("[ICache] Branch modification at %p : distance increase by %d\n", (void*) branch_mod[i], distance);
                *(branch_mod[i]) = INSN_TO_LE((INSN_TO_LE(*(branch_mod[i])) + (distance << 5)));
            }
            epilogue_size += distance;
        }

        /* With 68040 MMU active the number of pages is limited, and all of them have to be accessible */
        if (unlikely(mmu040_active) &&
            !mmu040_jit_page_known((uint32_t)(uintptr_t)ctx->tc_M68kCodePtr))
        {
            soft_break = TRUE;
        }

        if (disasm) {
            disasm_ptr->do_M68kAddr = in_code;
            disasm_ptr->do_ArmAddr = out_code;
            disasm_ptr->do_M68kCount = insn_consumed;
            disasm_ptr->do_ArmCount = ctx->tc_CodePtr - out_code;
            disasm_ptr++;
        }

        if (in_code > ctx->tc_M68kCodePtr)
        {
            if (last_rev_jump == ctx->tc_M68kCodePtr) {
                if (--max_rev_jumps == 0) {
                    break;
                }
            }
            else {
                last_rev_jump = ctx->tc_M68kCodePtr;
                max_rev_jumps = var_EMU68_MAX_LOOP_COUNT - 1;
            }
        }

        if (!break_loop && (ctx->tc_OrigM68kCodePtr == ctx->tc_M68kCodePtr))
        {
            inner_loop = TRUE;

            if (inner_loop_length == 0) {
                inner_loop_length = insn_count;
                int capacity = var_EMU68_M68K_INSN_DEPTH / insn_count;
                if (capacity > var_EMU68_MAX_LOOP_COUNT) capacity = var_EMU68_MAX_LOOP_COUNT;

                if (capacity <= 1) break;

                inner_loop_limit = capacity - 1;
            } else {
                if (--inner_loop_limit == 0) break;
            }

            if (soft_break) break;
        }
    }

    /* Translation was cut short by the scratch reserve? Let the caller grow the buffer for next time */
    if ((intptr_t)(ctx->tc_CodeEnd - ctx->tc_CodePtr) - (intptr_t)pending_exit_words <= scratch_reserve)
        jit_scratch_exhausted = 1;

    if (ctx->tc_OrigM68kCodePtr != ctx->tc_M68kCodePtr) inner_loop = FALSE;

    uint32_t *out_code = ctx->tc_CodePtr;
    uint32_t *tmpptr = ctx->tc_CodePtr;

#if EMU68_INSN_COUNTER
    EMIT(ctx, mov_simd_to_reg(0, CTX_INSN_COUNT));
#endif
    RA_FlushFPURegs(ctx);
    RA_FlushM68kRegs(ctx);

    EMIT_FlushPC(ctx);
    RA_FlushCC(ctx);
    RA_FlushFPCR(ctx);
    RA_FlushFPSR(ctx);

#if EMU68_INSN_COUNTER
    EMIT(ctx, add64_immed(0, 0, insn_count & 0xfff));
#endif

    uint8_t tmp2 = RA_AllocARMRegister(ctx);
    if (inner_loop)
    {
        uint8_t cpuctx = RA_GetCTX(ctx);
        EMIT(ctx, ldr64_offset(cpuctx, tmp2, __builtin_offsetof(struct M68KState, INT64)));
    }
#if EMU68_INSN_COUNTER
    EMIT(ctx, mov_reg_to_simd(CTX_INSN_COUNT, 0));
#endif
    if (val_FPIAR != 0xffffffff)
    {
        EMIT_LoadImmediate(ctx, 1, val_FPIAR);
        EMIT(ctx,
            mov_reg_to_simd(REG_FPIAR, 1)
        );
    }

    if (inner_loop)
    {
        uint32_t *tmpptr = ctx->tc_CodePtr;
        EMIT(ctx, cbz_64(tmp2, ctx->tc_CodeStart - tmpptr));
    }
    
    /* If translation has not stopped at a jump to unknown location, the unit ends at known address */
    if (break_loop || inner_loop)
        EMIT(ctx, bx_lr());
    else
        EMIT_ChainJump(ctx, ctx->tc_M68kCodePtr);
    
    uint32_t *_tmpptr = ctx->tc_CodePtr;
    RA_FreeARMRegister(ctx, tmp2);
    RA_FlushCTX(ctx);
    ctx->tc_CodePtr = _tmpptr;
    
    epilogue_size += ctx->tc_CodePtr - tmpptr;

    if (disasm) {
        disasm_ptr->do_M68kAddr = NULL;
        disasm_ptr->do_M68kCount = 0;
        disasm_ptr->do_ArmAddr = out_code;
        disasm_ptr->do_ArmCount = ctx->tc_CodePtr - out_code;
        disasm_ptr++;
    }

    /* Get all exit entries and append them here */
    union {
        struct Node *n;
        struct ExitBlock *eb;
        struct DoubleExitBlock *deb;
    } u;
    //int exit_num = 0;
    while ((u.n = REMHEAD(&exitList)))
    {
        uint32_t *old_end = ctx->tc_CodePtr;
        uint32_t op;

        if (u.eb->eb_Type == MARKER_DOUBLE_EXIT)
        {
            struct DoubleExitBlock *eb2 = u.deb;

            for (unsigned i = 0; i < eb2->eb_InstructionCount; i++)
            {
                EMIT(ctx, eb2->eb_HostCode[i]);
            }

            if (eb2->eb_LoopFixup) {
                ctx->tc_CodePtr[-2] |= LE32(((ctx->tc_CodeStart - ctx->tc_CodePtr + 2) & 0x7ffff) << 5);
            }

            switch (eb2->eb_Fixup1Type)
            {
                case FIXUP_BCC:
                    op = I32(*eb2->eb_Fixup1Location);
                    op &= ~(0x7ffff << 5);
                    op |= ((old_end - eb2->eb_Fixup1Location) & 0x7ffff) << 5;
                    *eb2->eb_Fixup1Location = I32(op);
                    break;

                case FIXUP_TBZ:
                    op = I32(*eb2->eb_Fixup1Location);
                    op &= ~(0x3fff << 5);
                    op |= ((old_end - eb2->eb_Fixup1Location) & 0x3fff) << 5;
                    *eb2->eb_Fixup1Location = I32(op);
                    break;

                default:
                    kprintf("[JIT] I don't know how to deal with fixup type 0x%08x\n", eb2->eb_Fixup1Type);
                    /* The jump has no valid target, stop here instead of running it */
                    *eb2->eb_Fixup1Location = udf(0x0bad);
                    break;
            }

            switch (eb2->eb_Fixup2Type)
            {
                case FIXUP_BCC:
                    op = I32(*eb2->eb_Fixup2Location);
                    op &= ~(0x7ffff << 5);
                    op |= ((old_end - eb2->eb_Fixup2Location) & 0x7ffff) << 5;
                    *eb2->eb_Fixup2Location = I32(op);
                    break;

                case FIXUP_TBZ:
                    op = I32(*eb2->eb_Fixup2Location);
                    op &= ~(0x3fff << 5);
                    op |= ((old_end - eb2->eb_Fixup2Location) & 0x3fff) << 5;
                    *eb2->eb_Fixup2Location = I32(op);
                    break;

                default:
                    kprintf("[JIT] I don't know how to deal with fixup type 0x%08x\n", eb2->eb_Fixup2Type);
                    /* The jump has no valid target, stop here instead of running it */
                    *eb2->eb_Fixup2Location = udf(0x0bad);
                    break;
            }
        }
        else
        {
            struct ExitBlock *eb = u.eb;
            
            for (unsigned i = 0; i < eb->eb_InstructionCount; i++)
            {
                EMIT(ctx, eb->eb_HostCode[i]);
            }

            if (eb->eb_LoopFixup) {
                ctx->tc_CodePtr[-2] |= LE32(((ctx->tc_CodeStart - ctx->tc_CodePtr + 2) & 0x7ffff) << 5);
            }

            switch (eb->eb_FixupType)
            {
                case FIXUP_BCC:
                    op = I32(*eb->eb_FixupLocation);
                    op &= ~(0x7ffff << 5);
                    op |= ((old_end - eb->eb_FixupLocation) & 0x7ffff) << 5;
                    *eb->eb_FixupLocation = I32(op);
                    break;

                case FIXUP_TBZ:
                    op = I32(*eb->eb_FixupLocation);
                    op &= ~(0x3fff << 5);
                    op |= ((old_end - eb->eb_FixupLocation) & 0x3fff) << 5;
                    *eb->eb_FixupLocation = I32(op);
                    break;

                default:
                    kprintf("[JIT] I don't know how to deal with fixup type 0x%08x\n", eb->eb_FixupType);
                    /* The jump has no valid target, stop here instead of running it */
                    *eb->eb_FixupLocation = udf(0x0bad);
                    break;
            }
        }

        if (disasm) {
            disasm_ptr->do_M68kAddr = NULL;
            disasm_ptr->do_M68kCount = 0;
            disasm_ptr->do_ArmAddr = old_end;
            disasm_ptr->do_ArmCount = ctx->tc_CodePtr - old_end;
            disasm_ptr++;
        }

        tlsf_free(tlsf, u.n);
    }

    disasm_ptr->do_ArmAddr = NULL;

    if (disasm) {
        int exit_num = 0;
        for (disasm_ptr = disasm_items; disasm_ptr->do_ArmAddr; disasm_ptr++)
        {
            if (disasm_ptr->do_M68kAddr == NULL) {
                if (exit_num == 0) {
                    kprintf("[JIT] EXIT_DEF:\n");
                } else {
                    kprintf("[JIT] EXIT_%03d:\n", exit_num);
                }
                exit_num++;
            }
            #ifdef EMU68_ENABLE_DISASM
            disasm_print(
                disasm_ptr->do_M68kAddr, disasm_ptr->do_M68kCount,
                disasm_ptr->do_ArmAddr, 4 * disasm_ptr->do_ArmCount, ctx->tc_CodeStart);
            #endif
        }
    }

    // Put a marker at the end of translation unit
    EMIT(ctx, 0xffffffff);

    if (reg_Load96)
        RA_FreeARMRegister(NULL, reg_Load96);
    
    if (reg_Save96)
        RA_FreeARMRegister(NULL, reg_Save96);

    if (debug)
    {
        kprintf("[ICache]   Translated %d M68k instructions to %d ARM instructions\n", insn_count, (int)(ctx->tc_CodePtr - ctx->tc_CodeStart));
        kprintf("[ICache]   Prologue size: %d, Epilogue size: %d, Conditionals: %d\n",
            prologue_size, epilogue_size, conditionals_count);
        kprintf("[ICache]   Mean epilogue size pro exit point: %d\n", epilogue_size / (1 + conditionals_count));
        uint32_t mean = 100 * (ctx->tc_CodePtr - ctx->tc_CodeStart - (prologue_size + epilogue_size));
        mean = mean / insn_count;
        uint32_t mean_n = mean / 100;
        uint32_t mean_f = mean % 100;
        kprintf("[ICache]   Mean ARM instructions per m68k instruction: %d.%02d\n", mean_n, mean_f);
    }

    if (ctx->tc_CodePtr > ctx->tc_CodeEnd) {
        kprintf("[JIT] The generated code exceeded allowed memory region by %d bytes!\n", 4 * (ctx->tc_CodePtr - ctx->tc_CodeEnd));
        while(1) asm volatile("wfi");
    }

    return (uintptr_t)ctx->tc_CodePtr - (uintptr_t)ctx->tc_CodeStart;
}

/*
    Verify if the translated code has changed since the unit was created. In order
    to do this fingerprint and crc32 of the block is compared with the previousy calculated one.

    If th sums are not same, the block is removed form LRU cache and hashtable and memory
    is released.

    The function returns poitner to verified unit or NULL if the unit changed
*/
struct M68KTranslationUnit *M68K_VerifyUnit(struct M68KTranslationUnit *unit)
{
    if (unit)
    {
        uint32_t crc = 0;

        /* If JIT settings from the moment of compilation are different than now, the unit is invalid */
        if (unit->mt_JIT_CONTROL != __m68k_state->JIT_CONTROL ||
            unit->mt_JIT_CONTROL2 != __m68k_state->JIT_CONTROL2)
        {
            LRU_InvalidateByM68kAddress(unit->mt_M68kAddress);
            REMOVE(&unit->mt_LRUNode);
            REMOVE(&unit->mt_HashNode);
            tlsf_free(jit_tlsf, unit);

            __m68k_state->JIT_UNIT_COUNT--;
            __m68k_state->JIT_CACHE_FREE = tlsf_get_free_size(jit_tlsf);

            return NULL;
        }

        /* Quick path - ROM is always valid as long as we don't use any fancy remapping, at least on Amiga */
        if (unit->mt_M68kAddress >= 0xf80000 && unit->mt_M68kAddress < 0x1000000) {
            /* Update EPOCH of the unit */
            unit->mt_Epoch = JIT_EPOCH_UNITS(__m68k_state->JIT_EPOCH);

            /* Move the unit to the beginning of LRU list */
            REMOVE(&unit->mt_LRUNode);
            ADDHEAD(&LRU, &unit->mt_LRUNode);
            return unit;
        }

        /* 
            First check fingerprint - if this one changed then there is no need to calculate CRC32
            of the whole block.

            HOWEVER - calculate fingerprint **only** if CRC32 block would take longer, i.e. block 
            is larger than 8 bytes!
        */
        uint32_t fp = 0;

        if (unit->mt_M68kHigh - unit->mt_M68kAddress > 8) {
            fp = cache_read_32(ICACHE, unit->mt_M68kAddress) ^ cache_read_32(ICACHE, unit->mt_M68kAddress + 4);
        } else {
            fp = unit->mt_Fingerprint;
        }

        /* If FP matches, calculate CRC32 */
        if (fp == unit->mt_Fingerprint)
        {
            crc = CalcCRC32((void *)(uintptr_t)unit->mt_M68kLow, (void*)(uintptr_t)unit->mt_M68kHigh);
        }

        /* In case of FP or CRC mismatch, remove the unit and reclaim memory */
        if (fp != unit->mt_Fingerprint || crc != unit->mt_CRC32)
        {
            LRU_InvalidateByM68kAddress(unit->mt_M68kAddress);   
            REMOVE(&unit->mt_LRUNode);
            REMOVE(&unit->mt_HashNode);
            tlsf_free(jit_tlsf, unit);

            __m68k_state->JIT_UNIT_COUNT--;
            __m68k_state->JIT_CACHE_FREE = tlsf_get_free_size(jit_tlsf);

            unit = NULL;
        }
        else
        {
            /* Update EPOCH of the unit */
            unit->mt_Epoch = JIT_EPOCH_UNITS(__m68k_state->JIT_EPOCH);

            /* Move the unit to the beginning of LRU list */
            REMOVE(&unit->mt_LRUNode);
            ADDHEAD(&LRU, &unit->mt_LRUNode);

            /* Move the unit to the beginning of bucket - need to check if really important */
            uint32_t hash = (unit->mt_M68kAddress >> EMU68_HASHSHIFT) & EMU68_HASHMASK;
            REMOVE(&unit->mt_HashNode);
            ADDHEAD(&ICache[hash], &unit->mt_HashNode);
        }
    }

    return unit;
}

/*
    Verify if the translated code has changed since the unit was created. In order
    to do this, only crc32 of the block is compared with the previousy calculated one.

    If th sums are not same, the block is removed form LRU cache and hashtable and memory
    is released.

    The function returns poitner to verified unit or NULL if the unit changed
*/
struct M68KTranslationUnit *M68K_VerifyUnitCRC32(struct M68KTranslationUnit *unit)
{
    if (unit)
    {
        uint32_t crc = CalcCRC32((void *)(uintptr_t)unit->mt_M68kLow, (void*)(uintptr_t)unit->mt_M68kHigh);

        /* In case of FP or CRC mismatch, remove the unit and reclaim memory */
        if (crc != unit->mt_CRC32)
        {
            LRU_InvalidateByM68kAddress(unit->mt_M68kAddress);
            REMOVE(&unit->mt_LRUNode);
            REMOVE(&unit->mt_HashNode);
            tlsf_free(jit_tlsf, unit);

            __m68k_state->JIT_UNIT_COUNT--;
            __m68k_state->JIT_CACHE_FREE = tlsf_get_free_size(jit_tlsf);

            unit = NULL;
        }
    }

    return unit;
}

/* Remove all translation units. The context has to be saved */
void M68K_FlushAllUnits(void)
{
    struct Node *n;

    while ((n = REMHEAD(&LRU)))
    {
        struct M68KTranslationUnit *unit = (void *)((char *)n - __builtin_offsetof(struct M68KTranslationUnit, mt_LRUNode));

        REMOVE(&unit->mt_HashNode);
        tlsf_free(jit_tlsf, unit);
        __m68k_state->JIT_UNIT_COUNT--;
    }

    __m68k_state->JIT_CACHE_FREE = tlsf_get_free_size(jit_tlsf);
    __m68k_state->JIT_EPOCH = JIT_EPOCH_NEXT_UNITS(__m68k_state->JIT_EPOCH);
    LRU_InvalidateAll();
}

/* Checksum of 68k code read through the 68040 MMU */
static uint32_t M68K_CodeCRC32_MMU(uint32_t crc, uint32_t low, uint32_t high)
{
    uint32_t addr = low;

    while (addr < high)
    {
        const uint32_t left_in_page = 4096 - (addr & 0xfff);
        uint32_t length = high - addr;
        const uint8_t *host = mmu040_jit_host(addr);

        if (length > left_in_page)
            length = left_in_page;

        if (host != NULL)
        {
            uint32_t n = length;

            for (; n >= 8; n -= 8, host += 8)
                __asm__ volatile("crc32cx %w0, %w0, %1":"+r"(crc):"r"(*(const uint64_t *)host));
            for (; n != 0; n -= 2, host += 2)
                __asm__ volatile("crc32ch %w0, %w0, %w1":"+r"(crc):"r"(*(const uint16_t *)host));
        }
        else
        {
            for (uint32_t i = 0; i < length; i += 2)
                __asm__ volatile("crc32ch %w0, %w0, %w1":"+r"(crc):"r"(mmu040_jit_read16(addr + i)));
        }

        addr += length;
    }

    return crc;
}

/*
    Find a unit for given address, with bit 0 set for supervisor mode. More than one unit can exist
    for one logical address, if it was mapped to different pages. A unit can be used if it was made
    from the physical pages which are seen now, and if the code there has not changed.
*/
struct M68KTranslationUnit *M68K_FindUnitMMU(uint32_t key)
{
    /* Units for the same address which are kept, one for each different code found there */
    enum { MAX_TWINS = 16 };

    struct Node *n;
    struct Node *next;
    struct List *bucket = &ICache[(key >> EMU68_HASHSHIFT) & EMU68_HASHMASK];
    struct M68KTranslationUnit *twin[MAX_TWINS];
    struct M68KTranslationUnit *found = NULL;
    const bool super = (key & 1) != 0;
    uint32_t phys[MMU040_SPANS];
    int twins = 0;

    /* The best case: a unit made from the pages which are seen now */
    for (n = bucket->lh_Head.ln_Next; n->ln_Next != NULL; n = next)
    {
        struct M68KTranslationUnit *unit = (struct M68KTranslationUnit *)n;
        next = n->ln_Next;

        REPORT(mmu040_report.visited++);

        if (unit->mt_M68kAddress != key)
            continue;

        struct mmu040_record *rec = (struct mmu040_record *)&unit->mt_HostCode[unit->mt_HostInsnCnt + 1];

        if (twins < MAX_TWINS && rec->spans != 0 &&
            unit->mt_JIT_CONTROL == __m68k_state->JIT_CONTROL && unit->mt_JIT_CONTROL2 == __m68k_state->JIT_CONTROL2)
        {
            bool same = rec->code_epoch == mmu040_code_epoch;

            for (uint32_t i = 0; i < rec->spans && same; i++)
                same = mmu040_jit_translate(rec->span[i].low, super, &phys[i]) && phys[i] == rec->span[i].phys &&
                       rec->span[i].generation == mmu040_code_generation(phys[i]);

            if (same)
            {
                found = unit;
                break;
            }

            twin[twins++] = unit;
            continue;
        }

        /* Other settings of the JIT, or too many different units */
        REMOVE(&unit->mt_LRUNode);
        REMOVE(&unit->mt_HashNode);
        tlsf_free(jit_tlsf, unit);
        __m68k_state->JIT_UNIT_COUNT--;
        __m68k_state->JIT_CACHE_FREE = tlsf_get_free_size(jit_tlsf);
        LRU_InvalidateByM68kAddress(key);
        mmu040_units_removed();
    }

    /*
        Otherwise compare the code. The same program or library can be seen in another physical page
        in every process, and a page can be loaded again. The unit depends on the logical address
        and on the code only, so it can be used for the new page as well.
    */
    for (int i = 0; i < twins && found == NULL; i++)
    {
        struct M68KTranslationUnit *unit = twin[i];
        const struct mmu040_record *rec = (struct mmu040_record *)&unit->mt_HostCode[unit->mt_HostInsnCnt + 1];
        bool accessible = true;
        uint32_t crc = 0;

        for (uint32_t s = 0; s < rec->spans && accessible; s++)
            accessible = mmu040_jit_translate(rec->span[s].low, super, &phys[s]);

        if (!accessible)
            continue;

        REPORT(mmu040_report.checked++);
        for (uint32_t s = 0; s < rec->spans; s++)
            crc = M68K_CodeCRC32_MMU(crc, rec->span[s].low, rec->span[s].high);

        if (crc == unit->mt_CRC32)
        {
            REPORT(mmu040_report.adopted++);
            found = unit;
        }
    }

    if (found == NULL)
    {
        REPORT(if (twins) mmu040_report.twins++);
        return NULL;
    }

    struct mmu040_record *rec = (struct mmu040_record *)&found->mt_HostCode[found->mt_HostInsnCnt + 1];

    rec->code_epoch = mmu040_code_epoch;
    for (uint32_t i = 0; i < rec->spans; i++)
    {
        rec->span[i].phys = phys[i];
        rec->span[i].generation = mmu040_mark_code_page(rec->span[i].low, super, phys[i]);
    }

    if (bucket->lh_Head.ln_Next != &found->mt_HashNode)
    {
        REMOVE(&found->mt_HashNode);
        ADDHEAD(bucket, &found->mt_HashNode);
    }

    /* The list tells which units to remove first. It does not have to be exact, but it is slow */
    static uint32_t counter;

    if ((counter++ & 7) == 0)
    {
        REMOVE(&found->mt_LRUNode);
        ADDHEAD(&LRU, &found->mt_LRUNode);
    }

    return found;
}

/* Create translation unit of specified size, evict least recently used units if necessary */
static struct M68KTranslationUnit *M68k_AllocUnit(uint64_t initial_alloc)
{
    struct M68KTranslationUnit *unit = NULL;

    do {
        /* Allocate as much as you can */
        unit = tlsf_malloc_aligned(jit_tlsf, initial_alloc, 64);

        /* Update free coutner */
        __m68k_state->JIT_CACHE_FREE = tlsf_get_free_size(jit_tlsf);

        if (unit == NULL)
        {
            if (globalDebug() > 0)
            {
                kprintf("[ICache] Requested block was %d bytes long\n", initial_alloc);
                kprintf("[ICache] JIT cache free: %d kB, total: %d kB\n", __m68k_state->JIT_CACHE_FREE, __m68k_state->JIT_CACHE_TOTAL);
            }

            for (int i=0; i < 64; i++) {
                struct Node *n = REMTAIL(&LRU);

                if (n == NULL)
                    break;

                void *ptr = (char *)n - __builtin_offsetof(struct M68KTranslationUnit, mt_LRUNode);
                REMOVE((struct Node *)ptr);

                // Fush the unit from LRU cache in case it was there
                struct M68KTranslationUnit *u = ptr;
                LRU_InvalidateByM68kAddress(u->mt_M68kAddress);
                REPORT(mmu040_report.evicted++);

                if (globalDebug() > 0)
                {    
                    kprintf("[ICache] Run out of cache. Removing least recently used cache line node @ %p\n", ptr);
                }
                tlsf_free(jit_tlsf, ptr);
                __m68k_state->JIT_UNIT_COUNT--;
            }
            __m68k_state->JIT_CACHE_FREE = tlsf_get_free_size(jit_tlsf);

            // Break the links to removed units
            __m68k_state->JIT_EPOCH++;
            
            __asm__ volatile("mov "CTX_LAST_PC_ASM", %w0"::"r"(0xffffffff));
        }
    } while(unit == NULL);
    
    return unit;
}

/*
    Get M68K code unit from the instruction cache. Return NULL if code was not found and needs to be
    translated first.

    If the code was found, update its position in the LRU cache.
*/
struct M68KTranslationUnit *M68K_GetTranslationUnit(uint16_t *m68kcodeptr)
{
    struct M68KTranslationUnit *unit = NULL;
    uintptr_t hash = (uintptr_t)m68kcodeptr;
    uint16_t *orig_m68kcodeptr = m68kcodeptr;

    int debug = 0;

    if ((uint32_t)(uintptr_t)m68kcodeptr >= globals.debug_range_min && (uint32_t)(uintptr_t)m68kcodeptr <= globals.debug_range_max) {
        debug = globalDebug();
    }

    /* Get 16-bit has from the pointer to m68k code */
    hash = (hash >> EMU68_HASHSHIFT) & EMU68_HASHMASK;

    if (debug > 2)
        kprintf("[ICache] GetTranslationUnit(%08x)\n[ICache] Hash: 0x%04x\n", (void*)m68kcodeptr, (int)hash);

    /* Translate into the scratch buffer */
    struct TranslatorContext ctx;
    ctx.tc_CodeStart = jit_scratch;
    ctx.tc_CodeEnd = (uint32_t *)((uintptr_t)jit_scratch + jit_scratch_size);
    ctx.tc_M68kCodeStart = m68kcodeptr;

    /* With 68040 MMU active the code is read through the translation tables */
    const bool mmu = mmu040_active != 0;
    const bool super = mmu && mmu040_shadow_is_super();
    mmu040_jit_fetch_base = (uint32_t)(uintptr_t)m68kcodeptr;
    mmu040_jit_spans = 0;
    mmu_unit_unusable = false;
    mmu040_jit_fetch = mmu;

    uintptr_t line_length = M68K_Translate(&ctx);
    uintptr_t arm_insn_count = line_length/4 - 1;

    if (mmu)
        line_length += M68K_PutRecord(&ctx, super);

    /* Allocate the translation unit with exact size and move the code there */
    uintptr_t unit_length = (line_length + 63 + sizeof(struct M68KTranslationUnit)) & ~63;
    unit = M68k_AllocUnit(unit_length);
    /* Both buffers are 64-byte aligned and unit_length is rounded up to 64 bytes */
    CopyAligned64(&unit->mt_HostCode[0], jit_scratch, line_length);

    /* The scratch buffer is free again. If this translation ran out of it, provide more space for the next one */
    if (jit_scratch_exhausted)
    {
        jit_scratch_exhausted = 0;
        M68k_GrowScratch();
    }

    /* Set-up entry point */
    unit->mt_HostEntryPoint = &unit->mt_HostCode[0];
    unit->mt_HostEntryPoint = (void *)((uintptr_t)unit->mt_HostEntryPoint | 0x0000001000000000ULL);

    /* The code is ready, so flush the caches*/
    arm_flush_dcache_for_jit((uintptr_t)&unit->mt_HostCode[0], line_length);
    arm_flush_icache_for_jit((uintptr_t)unit->mt_HostEntryPoint, line_length);

    /* Tell CPU we are going to execute the code soon, give it time to prefetch while CRC is still calculated */
    asm volatile ("prfm plil1keep, [%0]"::"r"(unit->mt_HostEntryPoint));
    /* If more than 16 ARM instructions were generated, prefetch another line of cache */
    if (arm_insn_count > 16)
        asm volatile ("prfm plil1keep, [%0, #64]"::"r"(unit->mt_HostEntryPoint));
    
    //m68k_low = (uint16_t *)(((uintptr_t)m68k_low) & ~7);
    //m68k_high = (uint16_t *)(((uintptr_t)m68k_high + 7) & ~7);

    unit->mt_Epoch = JIT_EPOCH_UNITS(__m68k_state->JIT_EPOCH);
    unit->mt_M68kInsnCnt = insn_count;
    unit->mt_HostInsnCnt = arm_insn_count;
    unit->mt_UseCount = 0;
    unit->mt_FetchCount = 0;
    unit->mt_M68kAddress = (uint32_t)(uintptr_t)orig_m68kcodeptr | (super ? 1 : 0);
    unit->mt_M68kLow = (uint32_t)(uintptr_t)m68k_low;
    unit->mt_M68kHigh = (uint32_t)(uintptr_t)m68k_high;
    if (unlikely(mmu))
    {
        unit->mt_Fingerprint = 0;
        mmu040_jit_fetch = 0;
        unit->mt_CRC32 = 0;
        for (uint32_t i = 0; i < mmu040_jit_spans; i++)
            unit->mt_CRC32 = M68K_CodeCRC32_MMU(unit->mt_CRC32, mmu040_jit_span[i].low, mmu040_jit_span[i].high);
    }
    else
    {
        unit->mt_Fingerprint = cache_read_32(ICACHE, unit->mt_M68kAddress) ^ cache_read_32(ICACHE, unit->mt_M68kAddress + 4);
        unit->mt_CRC32 = CalcCRC32(m68k_low, m68k_high);
    }
    unit->mt_PrologueSize = prologue_size;
    unit->mt_EpilogueSize = epilogue_size;
    unit->mt_Conditionals = conditionals_count;

    /* Remember settings of JIT for this compiled fragment */
    unit->mt_JIT_CONTROL = __m68k_state->JIT_CONTROL;
    unit->mt_JIT_CONTROL2 = __m68k_state->JIT_CONTROL2;

    ADDHEAD(&LRU, &unit->mt_LRUNode);
    ADDHEAD(&ICache[hash], &unit->mt_HashNode);

    __m68k_state->JIT_UNIT_COUNT++;
    __m68k_state->JIT_CACHE_MISS++;

    if (debug) {
        kprintf("[ICache]   Block checksum: %08x, Fingerprint: %08x\n", unit->mt_CRC32, unit->mt_Fingerprint);
        kprintf("[ICache]   ARM code at %p\n", unit->mt_HostEntryPoint);
    }

    if (debug)
    {
        kprintf("-- ARM Code dump --\n");
        for (uint32_t i=0; i < unit->mt_HostInsnCnt; i++)
        {
            if ((i % 5) == 0)
                kprintf("   ");
            uint32_t insn = LE32(unit->mt_HostCode[i]);
            kprintf(" %02x %02x %02x %02x", insn & 0xff, (insn >> 8) & 0xff, (insn >> 16) & 0xff, (insn >> 24) & 0xff);
            if ((i % 5) == 4)
                kprintf("\n");
        }
        if (unit->mt_HostInsnCnt % 5 != 0)
            kprintf("\n");
        if (debug > 3)
        {
            kprintf("\n-- Local State --\n");
            for (unsigned i=0; i < insn_count; i++)
            {
                kprintf("    %p -> %08x", local_state[i].mls_M68kPtr, local_state[i].mls_HostOffset);
                for (int r=0; r < 16; r++) {
                    if (local_state[i].mls_RegMap[r] != 0xff) {
                        kprintf(" %c%d=r%d%s", r < 8 ? 'D' : 'A', r % 8, local_state[i].mls_RegMap[r] & 15,
                        local_state[i].mls_RegMap[r] & 0x80 ? "!":"");
                    }
                }
                kprintf(" PC_Rel=%d\n", local_state[i].mls_PCRel);
            }
        }
    }

    return unit;
}

void M68K_InitializeCache()
{
    kprintf("[ICache] Initializing caches\n");

    kprintf("[ICache] Setting up LRU\n");
    NEWLIST(&LRU);

    kprintf("[ICache] Setting up ICache\n");

    jit_scratch_size = JIT_SCRATCH_SIZE;
    jit_scratch = tlsf_malloc_aligned(tlsf, jit_scratch_size, 64);
    /* M68K_StartEmu() calls this before it sets __m68k_state (and sets JIT_CACHE_FREE itself right after) */
    if (__m68k_state)
        __m68k_state->JIT_CACHE_FREE = tlsf_get_free_size(jit_tlsf);
    kprintf("[ICache] JIT scratch buffer at %p, %d kB\n", jit_scratch, jit_scratch_size / 1024);
    local_state = tlsf_malloc(tlsf, sizeof(struct M68KLocalState)*(JCCB_INSN_DEPTH_MASK + 1)*2);
    kprintf("[ICache] ICache array at %p\n", ICache);

    for (int i=0; i < 65536; i++)
        NEWLIST(&ICache[i]);
}

/*
    Throw all translation units away at once. Must not be called from translated code. The caller has to
    start a new epoch and to invalidate the LRU cache of the execution loop.
*/
void M68K_ResetCache()
{
    tlsf_reset(jit_tlsf);
    NEWLIST(&LRU);

    for (int i=0; i < EMU68_HASHSIZE; i++)
        NEWLIST(&ICache[i]);

    __m68k_state->JIT_UNIT_COUNT = 0;
    __m68k_state->JIT_CACHE_FREE = tlsf_get_free_size(jit_tlsf);
}

void M68K_DumpStats()
{
    struct M68KTranslationUnit *unit = NULL;
    struct Node *n;
    unsigned cnt = 0;
    uintptr_t size = 0;
    unsigned m68k_count = 0;
    unsigned arm_count = 0;
    unsigned total_arm_count = 0;

    if (globals.debug) {
        kprintf("[ICache] Listing translation units:\n");
    }

    ForeachNode(&LRU, n)
    {
        cnt++;
        unit = (void *)((char *)n - __builtin_offsetof(struct M68KTranslationUnit, mt_LRUNode));
        if (globals.debug) {
            kprintf("[ICache]   Unit %p, mt_UseCount=%lld, mt_FetchCount=%lld, M68K address %08x (range %08x-%08x)\n[ICache]      M68K insn count=%d, ARM insn count=%d\n", 
                (void*)unit, unit->mt_UseCount, unit->mt_FetchCount,
                unit->mt_M68kAddress, unit->mt_M68kLow, unit->mt_M68kHigh, 
                unit->mt_M68kInsnCnt, unit->mt_HostInsnCnt);
        }
        size = size + (uintptr_t)(&unit->mt_HostCode[unit->mt_HostInsnCnt]) - (uintptr_t)unit;
        m68k_count += unit->mt_M68kInsnCnt;
        total_arm_count += unit->mt_HostInsnCnt;
        arm_count += unit->mt_HostInsnCnt - (unit->mt_PrologueSize + unit->mt_EpilogueSize);
    }
    kprintf("[ICache] In total %d units (%d bytes) in cache\n", cnt, size);

    if (m68k_count > 0) {
        uint32_t mean = 100 * (arm_count);
        mean = mean / m68k_count;
        uint32_t mean_n = mean / 100;
        uint32_t mean_f = mean % 100;
        kprintf("[ICache] Mean ARM instructions per m68k instruction: %d.%02d\n", mean_n, mean_f);

        mean = 100 * (total_arm_count);
        mean = mean / m68k_count;
        mean_n = mean / 100;
        mean_f = mean % 100;
        kprintf("[ICache] Mean total ARM instructions per m68k instruction: %d.%02d\n", mean_n, mean_f);
    }
}

void EMIT_InjectPrintContext(struct TranslatorContext *ctx)
{
    union {
        uint64_t u64;
        uint16_t u16[4];
    } u;

    u.u64 = (uintptr_t)M68K_PrintContext;

    EMIT(ctx, 
        stp64_preindex(31, 0, 1, -80),
        stp64(31, 2, 3, 16),
        stp64(31, 4, 5, 32),
        stp64(31, 6, 7, 48),
        str64_offset(31, 30, 64),

        mov_simd_to_reg(0, CTX_POINTER),

        mov64_immed_u16(1, u.u16[3], 0),
        movk64_immed_u16(1, u.u16[2], 1),
        movk64_immed_u16(1, u.u16[1], 2),
        movk64_immed_u16(1, u.u16[0], 3),

        blr(1),

        ldp64(31, 2, 3, 16),
        ldp64(31, 4, 5, 32),
        ldp64(31, 6, 7, 48),
        ldr64_offset(31, 30, 64),
        ldp64_postindex(31, 0, 1, 80)
    );
}

static void put_to_stream(void *d, char c)
{
    char **pptr = (char**)d;
    char *ptr = *pptr;

    *ptr++ = c;

    *pptr = ptr;
}

void EMIT_InjectDebugStringV(struct TranslatorContext *ctx, const char * restrict format, va_list args)
{
    void *tmp;
    uint32_t *tmpptr;

    union {
        uint64_t u64;
        uint16_t u16[4];
    } u;

    u.u64 = (uintptr_t)kprintf;

    EMIT(ctx, stp64_preindex(31, 0, 1, -256));
    for (int i=2; i < 30; i += 2)
        EMIT(ctx, stp64(31, i, i+1, i*8));
    EMIT(ctx, str64_offset(31, 30, 240));

    tmpptr = ctx->tc_CodePtr;
    
    EMIT(ctx, 
        adr(0, 48),

        mov64_immed_u16(1, u.u16[3], 0),
        movk64_immed_u16(1, u.u16[2], 1),
        movk64_immed_u16(1, u.u16[1], 2),
        movk64_immed_u16(1, u.u16[0], 3),

        blr(1)
    );

    for (int i=2; i < 30; i += 2)
        EMIT(ctx, ldp64(31, i, i+1, i*8));
    
    EMIT(ctx, 
        ldr64_offset(31, 30, 240),
        ldp64_postindex(31, 0, 1, 256)
    );

    EMIT(ctx, b(0));
    tmp = ctx->tc_CodePtr;

    *tmpptr = adr(0, (uintptr_t)ctx->tc_CodePtr - (uintptr_t)tmpptr);

    vkprintf_raw(put_to_stream, &tmp, format, args);

    *(char*)tmp = 0;

    tmp = (void*)(((uintptr_t)tmp + 4) & ~3);

    ctx->tc_CodePtr[-1] = b(1 + ((uintptr_t)tmp - (uintptr_t)ctx->tc_CodePtr) / 4);
    
    ctx->tc_CodePtr = (uint32_t *)tmp;
}

void EMIT_InjectDebugString(struct TranslatorContext *ctx, const char * restrict format, ...)
{
    va_list v;
    va_start(v, format);
    EMIT_InjectDebugStringV(ctx, format, v);
    va_end(v);
}
