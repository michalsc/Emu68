/*
    Copyright © 2025 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#pragma once

#include <stdint.h>
#include <emu68/jit_control.h>

namespace Emu68::PPC {

struct JumpTarget;

struct PPCState
{
    /* UISA - integer part */
    uint32_t GPR[32];
    uint32_t CR;    /* Must follow GPR immediately! */
    uint32_t XER;   /* Must follow CR immediately! */
    uint32_t LR;
    uint32_t CTR;   /* Must follow LR immediately! */
    uint32_t PC;

    /* UISA - FPU Part */
    uint32_t FPSCR;
    union {
        double FPR[32];
        uint64_t FPR_u64[32];
    } __attribute__((aligned(8)));

    /* VEA */
    uint64_t TB_offset;

    /* Async IRQ part */
    union {
        struct {
            volatile uint8_t ARM;
            volatile uint8_t ARM_err;
            volatile uint8_t EXT;
            volatile uint8_t RESET;
            volatile uint8_t DEC;
            volatile uint8_t MMU;   /* MMU work for the main loop, see src/aarch64/ppc_abort.c */
            volatile uint8_t IPL;   /* Amiga IPL, a level: written by ps_publish_ipl() only, see ps_ipl.h */
        } INT;
        volatile uint64_t INT64;
    };
    uint64_t JIT_EPOCH;     /* Must follow INT64 immediately! */

    /* OEA */
    uint32_t MSR;
    uint32_t SRR0;
    uint32_t SRR1;
    uint32_t SPRG[8];
    uint32_t DAR;
    uint32_t DSISR;

    uint64_t IDLE_TIME;
    uint64_t INSN_COUNT;
    uint32_t JIT_CACHE_MISS;
    uint32_t JIT_UNIT_COUNT;
    uint32_t JIT_CACHE_TOTAL;
    uint32_t JIT_CACHE_FREE;
    uint32_t JIT_CONTROL;
    uint32_t JIT_CONTROL2;
    uint32_t BASEREG;
    uint8_t * M68K_FLAG;
    JumpTarget * JUMP_CACHE;

    /*
        OEA memory management, as in PowerPC 750GX/FX (eight BAT pairs). Data translation uses
        them once the guest turns it on (src/aarch64/ppc_abort.c). Cleared on reset together with
        the rest of the state.
    */
    uint32_t SDR1;
    uint32_t SR[16];
    uint32_t IBAT[16];      /* IBAT0U, IBAT0L, ... IBAT7L - eight pairs as in 750GX/FX */
    uint32_t DBAT[16];      /* DBAT0U, DBAT0L, ... DBAT7L */

    /*
        MSR[DR] and MSR[PR] of the shadow space in use. A change of either (mtmsr, rfi, exceptions)
        sets INT.MMU, the main loop switches the space then.
    */
    uint32_t MMU_MODE;
    /* Effective address of a tlbie to be done by the main loop, bit 0 set if pending */
    uint32_t TLBIE_EA;
    /*
        Not 0 if SDR1, a segment register or a BAT was written since the main loop compared them
        with the values the shadow entries were made from. A change of MSR[DR]/MSR[PR] alone only
        switches the space.
    */
    uint32_t MMU_REGS;

    /*
        KSCRATCH0/KSCRATCH1 (SPR 945/946): two supervisor registers free for the PowerPC kernel,
        like BASE. powerpc.library stages SRR0 and SRR1 in them across exception entry and exit,
        so that SPRG0 and SPRG1 are left to guests that expect them (iFUSION). Cleared on reset.
    */
    uint32_t KSCRATCH[2];

    /*
        Time base = CNTPCT_EL0 + TB_OFFSET. mttbl/mttbu (SPR 284/285) change the offset, so that a
        guest can set the time base (the OS4 HAL writes 0 and reads it back after 50 ms to find the
        decrementer frequency). Cleared on reset: the time base starts as CNTPCT_EL0, which is also
        what the m68k reads through MOVEC 0x0e1/0x0e2.
    */
    uint64_t TB_OFFSET;
};

#define MSR_LE      0x000001
#define MSR_RI      0x000002
#define MSR_DR      0x000010
#define MSR_IR      0x000020
#define MSR_IP      0x000040
#define MSR_FE1     0x000100
#define MSR_BE      0x000200
#define MSR_SE      0x000400
#define MSR_FE0     0x000800
#define MSR_ME      0x001000
#define MSR_FP      0x002000
#define MSR_PR      0x004000
#define MSR_EE      0x008000
#define MSR_ILE     0x010000
#define MSR_POW     0x040000

} // namespace Emu68::PPC
