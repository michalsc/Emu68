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
        OEA memory management, as in PowerPC 750. The values are stored and read back only, there
        is no translation yet. Cleared on reset together with the rest of the state.
    */
    uint32_t SDR1;
    uint32_t SR[16];
    uint32_t IBAT[8];       /* IBAT0U, IBAT0L, ... IBAT3L - in SPR order */
    uint32_t DBAT[8];       /* DBAT0U, DBAT0L, ... DBAT3L */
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
