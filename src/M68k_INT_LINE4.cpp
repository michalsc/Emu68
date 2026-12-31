/*
    Copyright © 2019-2026 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#include <cstdint>
#include <arm_neon.h>
#include <array>
#include <limits>

#include <emu68/m68k/interpreter>
#include <emu68/m68k/bcd_arithmetic>

#include "RegisterMapping.h"

register uint64_t (*ARMCode)() __asm__("x12");

extern "C" {

void do_reset();
void check_cacr();

}

namespace Emu68::M68k::Interpreter::Line4 {

static inline struct M68KState *getCTX()
{
    struct M68KState *ctx;
    __asm__ volatile("mov %0, " CTX_POINTER_ASM:"=r"(ctx));
    return ctx;
}

template<uint8_t Mode, uint8_t Reg>
void MOVE_to_CCR(uint32_t)
{
    advancePC(2);
    WORD val = swapVC(loadFromEA<Mode, Reg, WORD>() & SR_CCR);
    SR = (SR & 0xff00) | (val & 0x00ff);
}

template<uint8_t Mode, uint8_t Reg>
void MOVE_to_SR(uint32_t)
{
    uint16_t sr = SR;
    uint16_t changed = sr;

    /* Modifying SR requires supervisor rights */
    if (sr & SR_S) {
        advancePC(2);
        commitPC();
        UWORD val = swapVC(loadFromEA<Mode, Reg, UWORD>()) & SR_ALL;

        sr = val;
        changed ^= sr;

        handleChangedSR(sr, changed);
        
        SR = sr;
        globals.trace_branch_flag = true;
    } else {
        raiseException(VECTOR_PRIVILEGE_VIOLATION, ExceptionFrameFormat::FORMAT_0, 0, 0);
    }
}

void STOP(uint32_t)
{
    uint32_t sr = SR;
    uint32_t changed = sr;

    /* Modifying SR requires supervisor rights */
    if (sr & SR_S) {
        uint32_t newSR = swapVC(fetchPC<uint16_t>(2));

        advancePC(4);

        sr = newSR;
        changed ^= sr;

        handleChangedSR(sr, changed);
        
        SR = sr;
        globals.trace_branch_flag = true;

        /* 
            SR is set to new value, start spinning on the pending IRQ's.
            If trace mode is active, do not enter the stopped state - the
            trace exception must be taken immediately after this instruction.
        */
        uint64_t t0, t1;
        asm volatile("mrs %0, CNTPCT_EL0":"=r"(t0));
        if ((sr & (SR_T0 | SR_T1)) == 0) {
            while(getCTX()->INT64 == 0) {
                asm volatile("wfe":::"memory");
            }
        }
        asm volatile("mrs %0, CNTPCT_EL0":"=r"(t1));
        getCTX()->IDLE_TIME += t1 - t0;
    } else {
        raiseException(VECTOR_PRIVILEGE_VIOLATION, ExceptionFrameFormat::FORMAT_0, 0, 0);
    }
}

template<uint8_t Mode, uint8_t Reg>
void MOVE_from_SR(uint32_t)
{
    uint32_t sr = SR;

    /* Reading SR requires supervisor rights */
    if (sr & SR_S) {
        advancePC(2);
        storeToEA<Mode, Reg, WORD>(swapVC(sr));
    } else {
        raiseException(VECTOR_PRIVILEGE_VIOLATION, ExceptionFrameFormat::FORMAT_0, 0, 0);
    }
}

template<uint8_t Mode, uint8_t Reg>
void MOVE_from_CCR(uint32_t)
{
    uint32_t sr = SR & SR_CCR;

    advancePC(2);
    commitPC();

    storeToEA<Mode, Reg, WORD>(swapVC(sr));
}

void MOVE_to_USP(uint32_t opcode)
{
    /* Accessing USP requires supervisor rights */
    if (SR & SR_S) {
        advancePC(2);
        
        USP = getA<ULONG>(opcode & 7);
        globals.trace_branch_flag = true;

    } else {
        raiseException(VECTOR_PRIVILEGE_VIOLATION, ExceptionFrameFormat::FORMAT_0, 0, 0);
    }
}

void MOVE_from_USP(uint32_t opcode)
{
    /* Accessing USP requires supervisor rights */
    if (SR & SR_S) {
        advancePC(2);
        
        setA<ULONG>(opcode & 7, USP);
        globals.trace_branch_flag = true;

    } else {
        raiseException(VECTOR_PRIVILEGE_VIOLATION, ExceptionFrameFormat::FORMAT_0, 0, 0);
    }
}

template<uint8_t Dn> requires (Dn < 8)
void SWAP(uint32_t)
{
    uint32_t sr = SR & ~SR_NZVC;
    uint32_t val = getD<Dn, uint32_t>();

    if (unlikely(val == 0)) {
        sr |= SR_Z;
    } else {
        val = (val >> 16) | (val << 16);
        if (val & 0x80000000) {
            sr |= SR_N;
        }
        setD<Dn, uint32_t>(val);
    }
    SR = sr;
    advancePC(2);
}

template<uint8_t Mode, uint8_t Reg, class Type>
void CLR(uint32_t)
{
    uint16_t sr = SR & ~SR_NZVC;
    SR = sr | SR_Z;
    advancePC(2);

    storeToEA<Mode, Reg, Type>(0);
}

template<uint8_t Mode, uint8_t Reg, class Type>
void TST(uint32_t)
{
    uint16_t sr = SR & ~SR_NZVC;
    advancePC(2);
    Type val = loadFromEA<Mode, Reg, Type>();
    if (val == 0) {
        sr |= SR_Z;
    } else if (val < 0) {
        sr |= SR_N;
    }
    SR = sr;
}

template<uint8_t Mode, uint8_t Reg, class Type>
void NOT(uint32_t)
{
    advancePC(2);
    readModifyWriteEA<Mode, Reg, Type>([&](Type v) -> Type {
        uint32_t sr = SR & ~SR_NZVC;
        
        v = ~v;
        
        if (v == 0) {
            sr |= SR_Z;
        } else if (v < 0) {
            sr |= SR_N;
        }
        SR = sr;

        return v;
    });
}

template<uint8_t Mode, uint8_t Reg, class Type>
void NEG(uint32_t)
{
    advancePC(2);
    readModifyWriteEA<Mode, Reg, Type>([&](Type v) -> Type {
        auto [result, ccr] = arithWithFlags<Type, true>(0, v);
        SR = (SR & ~(SR_X | SR_NZVC)) | ccr | ((ccr & SR_Calt) ? SR_X : 0);
        return result;
    });
}


void TRAP(uint32_t opcode)
{
    advancePC(2);
    commitPC();
    raiseException(VECTOR_INT_TRAP(opcode & 15), ExceptionFrameFormat::FORMAT_0, 0, 0);
}

void TRAPV(uint32_t)
{
    uint32_t orig_PC = getPC();
    advancePC(2);
    commitPC();
    if (SR & SR_Valt) {
        raiseException(VECTOR_TRAPcc, ExceptionFrameFormat::FORMAT_2, orig_PC, 0);
    }
}

void RESET(uint32_t)
{
    if (SR & SR_S) {
        advancePC(2);
        safeCall([]() { do_reset(); });
    } else {
        raiseException(VECTOR_PRIVILEGE_VIOLATION, ExceptionFrameFormat::FORMAT_0, 0, 0);
    }
}

void RTS(uint32_t)
{
    setPC(*(uint32_t *)(uintptr_t)getA<7, uint32_t>());
    A7 += 4;
    globals.trace_branch_flag = true;
}

void RTR(uint32_t)
{
    SR = (SR & ~SR_CCR) | swapVC((*(uint16_t*)(uintptr_t)A7 & SR_CCR));
    setPC(*(uint32_t *)(uintptr_t)(A7 + 2));
    A7 += 6;
    globals.trace_branch_flag = true;
}

void RTE(uint32_t)
{
    uint32_t sr, changedSR;

    sr = SR;
    changedSR = sr;

    if (SR & SR_S) {
        /* Fetch SR, PC and Frame format */
        ExceptionFrameFormat frame = static_cast<ExceptionFrameFormat>(*(uint16_t*)((uintptr_t)A7 + 6) & 0xf000);
        uint32_t newPC = *(uint32_t*)((uintptr_t)A7 + 2);
        
        sr = swapVC(*(uint16_t*)((uintptr_t)A7) & SR_ALL);

#if EMU68_MMU_INTERPRETER
        /* Access fault. Writes were already completed by software, only pending trace matters */
        if (static_cast<uint32_t>(frame) == 0x7000) {
            const uint16_t ssw = *(uint16_t*)((uintptr_t)A7 + 0x0c);

            A7 += 60;
            setPC(newPC);
            changedSR ^= sr;
            handleChangedSR(sr, changedSR);
            SR = sr;

            if (ssw & SSW_CT) {
                raiseException(VECTOR_TRACE, ExceptionFrameFormat::FORMAT_2, newPC, 0);
            }
            return;
        }
#endif

        if (frame != ExceptionFrameFormat::FORMAT_0 && frame != ExceptionFrameFormat::FORMAT_2) {
            raiseException(VECTOR_FORMAT_ERROR, ExceptionFrameFormat::FORMAT_0, 0, 0);
            return;
        }

        A7 += 8;
        if (frame == ExceptionFrameFormat::FORMAT_2) A7 += 4;

        setPC(newPC);
        globals.trace_branch_flag = true;
        changedSR ^= sr;

        handleChangedSR(sr, changedSR);

        SR = sr;
    } else {
        raiseException(VECTOR_PRIVILEGE_VIOLATION, ExceptionFrameFormat::FORMAT_0, 0, 0);
    }
}

void RTD(uint32_t)
{
    int32_t displacement = fetchPC<int16_t>(2);
    setPC(*(uint32_t *)(uintptr_t)A7);
    A7 += 4 + displacement;
    globals.trace_branch_flag = true;
}

void NOP(uint32_t)
{
    advancePC(2);
    /* Same as EMIT_NOP: NOP synchronises like on a 68040 */
    __asm__ volatile("dsb sy" ::: "memory");
    globals.trace_branch_flag = true;
}

template<uint8_t Mode, uint8_t Reg, uint8_t An>
void LEA(uint32_t)
{
    advancePC(2);
    setA<An, uint32_t>(getEA<Mode, Reg, uint32_t>());
}

template<uint8_t Mode, uint8_t Reg>
void PEA(uint32_t)
{
    advancePC(2);
    uint32_t ea = getEA<Mode, Reg, uint32_t>();
    A7 -= 4;
    *(uint32_t*)(uintptr_t)A7 = ea;
}

template<uint8_t Mode, uint8_t Reg>
void JMP(uint32_t)
{
    advancePC(2);
    setPC(getEA<Mode, Reg, uint32_t>());
    globals.trace_branch_flag = true;
}

template<uint8_t Mode, uint8_t Reg>
void JSR(uint32_t)
{
    uint32_t new_pc;
    advancePC(2);
    new_pc = getEA<Mode, Reg, uint32_t>();
    A7 -= 4;
    *(uint32_t*)(uintptr_t)A7 = getPC(); 
    setPC(new_pc);
    globals.trace_branch_flag = true;
}

template<uint8_t An>
void LINK_W(uint32_t)
{
    int16_t displ = fetchPC<int16_t>(2);
    A7 -= 4;
    *(uint32_t *)(uintptr_t)A7 = getA<An, uint32_t>();
    setA<An, uint32_t>(A7);
    A7 += displ;
    advancePC(4);
}

template<uint8_t An>
void LINK_L(uint32_t)
{
    int32_t displ = fetchPC<int32_t>(2);
    A7 -= 4;
    *(uint32_t *)(uintptr_t)A7 = getA<An, uint32_t>();
    setA<An, uint32_t>(A7);
    A7 += displ;
    advancePC(6);
}

template<uint8_t An>
void UNLK(uint32_t)
{
    uint32_t reg = getA<An, uint32_t>();
    A7 = reg;
    uint32_t new_an = *(uint32_t*)(uintptr_t)A7;
    A7 += 4;
    setA<An, uint32_t>(new_an);
    advancePC(2);
}

template<uint8_t Dn>
void EXT_B_to_W(uint32_t)
{
    uint32_t sr = SR & ~SR_NZVC;
    advancePC(2);
    WORD val = getD<Dn, BYTE>();
    setD<Dn, WORD>(val);

    if (val == 0) {
        sr |= SR_Z;
    } else if (val < 0) {
        sr |= SR_N;
    }

    SR = sr;
}

template<uint8_t Dn>
void EXT_W_to_L(uint32_t)
{
    uint32_t sr = SR & ~SR_NZVC;
    advancePC(2);
    LONG val = getD<Dn, WORD>();
    setD<Dn, LONG>(val);

    if (val == 0) {
        sr |= SR_Z;
    } else if (val < 0) {
        sr |= SR_N;
    }

    SR = sr;
}

template<uint8_t Dn>
void EXT_B_to_L(uint32_t)
{
    uint32_t sr = SR & ~SR_NZVC;
    advancePC(2);
    LONG val = getD<Dn, BYTE>();
    setD<Dn, LONG>(val);

    if (val == 0) {
        sr |= SR_Z;
    } else if (val < 0) {
        sr |= SR_N;
    }

    SR = sr;
}

void MOVEC(uint32_t opcode)
{
    /* MOVEC requires supervisor rights */
    if (SR & SR_S)
    {
        struct M68KState *ctx = getCTX();
        uint16_t opcode2 = fetchPC<uint16_t>(2);
        uint16_t cr = opcode2 & 0x0fff;
        uint8_t reg = (opcode2 >> 12) & 7;
        
        if (opcode & 1)
        {
            // Register to Control Register
            uint32_t dn = opcode2 & 0x8000 ? getA<uint32_t>(reg) : getD<uint32_t>(reg);

#if EMU68_MMU_INTERPRETER
            uint32_t old = 0;

            switch (cr) {
                case 0x003: old = ctx->TCR;     break;
                case 0x004: old = ctx->ITT0;    break;
                case 0x005: old = ctx->ITT1;    break;
                case 0x006: old = ctx->DTT0;    break;
                case 0x007: old = ctx->DTT1;    break;
                case 0x806: old = ctx->URP;     break;
                case 0x807: old = ctx->SRP;     break;
            }
#endif

            switch (cr) {
                case 0x000: ctx->SFC = dn & 7;                      break;
                case 0x001: ctx->DFC = dn & 7;                      break;
                case 0x002: {
                            CACR = dn & 0x80008000;
                            /* JIT units have to be freed if the instruction cache is switched off */
                            [[maybe_unused]] const uint64_t epoch = ctx->JIT_EPOCH;
                            safeCall([]() { check_cacr(); });
#if EMU68_MMU_INTERPRETER
                            /* User and supervisor space have separate epochs, both have to be changed */
                            if (ctx->JIT_EPOCH != epoch) mmu040_units_removed();
#endif
                            ARMCode = 0;                            break;
                }
                case 0x003: ctx->TCR = (dn & 0xc000);               break;
                case 0x004: ctx->ITT0 = dn & ~0x1c9b;               break;
                case 0x005: ctx->ITT1 = dn & ~0x1c9b;               break;
                case 0x006: ctx->DTT0 = dn & ~0x1c9b;               break;
                case 0x007: ctx->DTT1 = dn & ~0x1c9b;               break;
                case 0x800: USP = dn;                               break;
                case 0x801: ctx->VBR = dn;                          break;
                case 0x803: if (SR & SR_M) A7 = dn; else MSP = dn;  break;
                case 0x804: if (SR & SR_M) ISP = dn; else A7 = dn;  break;
                case 0x805: ctx->MMUSR = dn;                        break;
                case 0x806: ctx->URP = dn & 0xfffffe00;             break;
                case 0x807: ctx->SRP = dn & 0xfffffe00;             break;
                case 0x0ea: ctx->JIT_SOFTFLUSH_THRESH = dn;         break;
                case 0x0eb: ctx->JIT_CONTROL = dn; ARMCode = 0;     break;
                case 0x0ed: globals.debug = dn & 3;
                            globals.disasm = (dn >> 2) & 1;         break;
                case 0x0ee: globals.debug_range_min = dn;           break;
                case 0x0ef: globals.debug_range_max = dn;           break;
                case 0x1e0: ctx->JIT_CONTROL2 = dn & 0x1fffffff;
                            if (dn & 0x20000000) ctx->INTF.ARM = 0;
                            if (dn & 0x40000000) ctx->INTF.PPC = 0;
                            if (dn & 0x80000000) {
                                *ctx->PPC_EE_FLAG = 255;
                                asm volatile("dsb ishst; sev":::"memory");
                            }                                       break;
                default:    raiseException(VECTOR_ILLEGAL_INSTRUCTION, ExceptionFrameFormat::FORMAT_0, 0, 0);
                                                                    return;
            }

#if EMU68_MMU_INTERPRETER
            mmu040_reg_written(cr, old);
#endif
            /* Do not allow enabling MMU if it was not requested by user */
            if (!globals.m68k_mmu_enable) ctx->TCR &= ~0x8000;
            /* The main loop checks if the MMU was turned on or off */
            if (cr >= 0x003 && cr <= 0x007) ARMCode = 0;
        } else {
            // Control Register to Register
            uint64_t val = 0;

            switch (cr) {
                case 0x000: val = ctx->SFC;                                 break;
                case 0x001: val = ctx->DFC;                                 break;
                case 0x002: val = CACR;                                     break;
                case 0x800: val = USP;                                      break;
                case 0x801: val = ctx->VBR;                                 break;
                case 0x803: val = (SR & SR_M) ? A7 : MSP;                   break;
                case 0x804: val = (SR & SR_M) ? ISP : A7;                   break;
                case 0x0e0: asm volatile("mrs %0, CNTFRQ_EL0":"=r"(val));   break;
                case 0x0e1: asm volatile("mrs %0, CNTPCT_EL0":"=r"(val));   break;
                case 0x0e2: asm volatile("mrs %0, CNTPCT_EL0":"=r"(val)); 
                            val >>= 32;                                     break;
                case 0x0e3: asm volatile("mov %w0, v20.s[0]":"=r"(val));    break;
                case 0x0e4: asm volatile("mov %w0, v20.s[1]":"=r"(val));    break;
                case 0x0e5: asm volatile("mrs %0, PMCCNTR_EL0":"=r"(val));  break;
                case 0x0e6: asm volatile("mrs %0, PMCCNTR_EL0":"=r"(val));
                            val >>= 32;                                     break;
                case 0x0e7: val = ctx->JIT_CACHE_TOTAL;                     break;
                case 0x0e8: val = ctx->JIT_CACHE_FREE;                      break;
                case 0x0e9: val = ctx->JIT_UNIT_COUNT;                      break;
                case 0x0ea: val = ctx->JIT_SOFTFLUSH_THRESH;                break;
                case 0x0eb: val = ctx->JIT_CONTROL;                         break;
                case 0x0ec: val = ctx->JIT_CACHE_MISS;                      break;
                case 0x0ed: val = (globals.debug & 3);
                            val |= (globals.disasm ? 4 : 0);                break;
                case 0x0ee: val = globals.debug_range_min;                  break;
                case 0x0ef: val = globals.debug_range_max;                  break;
                case 0x1e0: val = ctx->JIT_CONTROL2;
                            val |= ctx->INTF.PPC ? 0x40000000 : 0;
                            val |= ctx->INTF.ARM ? 0x20000000 : 0;          break;
                case 0x1e1: val = ctx->IDLE_TIME;                           break;
                case 0x1e2: val = ctx->IDLE_TIME >> 32;                     break;
                case 0x003: val = ctx->TCR;                                 break;
                case 0x004: val = ctx->ITT0;                                break;
                case 0x005: val = ctx->ITT1;                                break;
                case 0x006: val = ctx->DTT0;                                break;
                case 0x007: val = ctx->DTT1;                                break;
                case 0x805: val = ctx->MMUSR;                               break;
                case 0x806: val = ctx->URP;                                 break;
                case 0x807: val = ctx->SRP;                                 break;
                default:    raiseException(VECTOR_ILLEGAL_INSTRUCTION, ExceptionFrameFormat::FORMAT_0, 0, 0);
                                                                            return;
            }

            if (opcode2 & 0x8000) {
                setA(reg, (uint32_t)val);
            } else {
                setD(reg, (uint32_t)val);
            }
        }
        globals.trace_branch_flag = true;
        advancePC(4);
    } else {
        raiseException(VECTOR_PRIVILEGE_VIOLATION, ExceptionFrameFormat::FORMAT_0, 0, 0);
    }
}

template<uint8_t Mode, uint8_t Reg>
void DIVU_L(uint32_t)
{
    uint32_t sr = SR & ~SR_NZVC;
    uint16_t opcode2 = fetchPC<uint16_t>(2);
    uint32_t orig_PC = getPC();

    advancePC(4);

    uint32_t _src = loadFromEA<Mode, Reg, uint32_t>();

    if (_src == 0) {
        SR &= ~SR_Calt;
        raiseException(VECTOR_DIVIDE_BY_ZERO, ExceptionFrameFormat::FORMAT_2, orig_PC, 0);
    } else {
        /* DIVS */
        if (opcode2 & (1 << 11))
        {
            int32_t src = (int32_t)_src;
            uint32_t dq = getD<uint32_t>((opcode2 >> 12) & 7);

            /* 64 / 32 -> 32 divide */
            if (opcode2 & (1 << 10)) {
                int64_t value = getD<uint32_t>(opcode2 & 7);
                value = (value << 32) | dq;

                if (unlikely(value == std::numeric_limits<int64_t>::min() && src == -1)) {
                    SR = (SR & ~SR_Calt) | SR_Valt;
                    return;
                }

                /* If reminder register is the same as destination, skip reminder */
                if ((opcode2 & 7) == ((opcode2 >> 12) & 7)) {
                    value = value / src;
                    
                    /* Overflow! */
                    if (value != (int64_t)(int32_t)value) {
                        SR = (SR & ~SR_Calt) | SR_Valt;
                        return;
                    }

                    setD((opcode2 >> 12) & 7, (uint32_t)value);
                } else {
                    int64_t rem;
                    rem = value % src;
                    value = value / src;

                    /* Overflow! */
                    if (value != (int64_t)(int32_t)value) {
                        SR = (SR & ~SR_Calt) | SR_Valt;
                        return;
                    }

                    setD(opcode2 & 7, (uint32_t)rem);
                    setD((opcode2 >> 12) & 7, (uint32_t)value);
                }

                if ((int32_t)value == 0) {
                    sr |= SR_Z;
                } else if ((int32_t)value < 0) {
                    sr |= SR_N;
                }

                SR = sr;
            } else  /* 32 / 32 -> 32 divide */ {
                int32_t dividend = static_cast<int32_t>(dq);

                if (unlikely(dividend == std::numeric_limits<int32_t>::min() && src == -1)) {
                    SR = (SR & ~SR_Calt) | SR_Valt;
                    return;
                }

                /* If reminder register is the same as destination, skip reminder */
                if ((opcode2 & 7) == ((opcode2 >> 12) & 7)) {
                    dq = dividend / src;
                    setD((opcode2 >> 12) & 7, dq);
                } else {
                    int32_t rem;
                    rem = dividend % src;
                    dq = dividend / src;

                    setD(opcode2 & 7, rem);
                    setD((opcode2 >> 12) & 7, dq);
                }

                if ((int32_t)dq == 0) {
                    sr |= SR_Z;
                } else if ((int32_t)dq < 0) {
                    sr |= SR_N;
                }

                SR = sr;
            }
        }
        /* DIVU */
        else
        {
            uint32_t src = _src;
            uint32_t dq = getD<uint32_t>((opcode2 >> 12) & 7);

            /* 64 / 32 -> 32 divide */
            if (opcode2 & (1 << 10)) {
                uint64_t value = getD<uint32_t>(opcode2 & 7);
                value = (value << 32) | dq;

                /* If reminder register is the same as destination, skip reminder */
                if ((opcode2 & 7) == ((opcode2 >> 12) & 7)) {
                    value = value / src;
                    
                    /* Overflow! */
                    if (value & 0xffffffff00000000ULL) {
                        SR = (SR & ~SR_Calt) | SR_Valt;
                        return;
                    }

                    setD((opcode2 >> 12) & 7, (uint32_t)value);
                } else {
                    uint64_t rem;
                    rem = value % src;
                    value = value / src;

                    /* Overflow! */
                    if (value & 0xffffffff00000000ULL) {
                        SR = (SR & ~SR_Calt) | SR_Valt;
                        return;
                    }

                    setD(opcode2 & 7, (uint32_t)rem);
                    setD((opcode2 >> 12) & 7, (uint32_t)value);
                }

                if ((int32_t)value == 0) {
                    sr |= SR_Z;
                } else if ((int32_t)value < 0) {
                    sr |= SR_N;
                }

                SR = sr;
            } else  /* 32 / 32 -> 32 divide */ {
                /* If reminder register is the same as destination, skip reminder */
                if ((opcode2 & 7) == ((opcode2 >> 12) & 7)) {
                    dq = dq / src;
                    setD((opcode2 >> 12) & 7, dq);
                } else {
                    uint32_t rem;
                    rem = dq % src;
                    dq = dq / src;

                    setD(opcode2 & 7, rem);
                    setD((opcode2 >> 12) & 7, dq);
                }

                if ((int32_t)dq == 0) {
                    sr |= SR_Z;
                } else if ((int32_t)dq < 0) {
                    sr |= SR_N;
                }

                SR = sr;
            }
        }
    }
}

template<uint8_t Mode, uint8_t Reg>
void MULU_L(uint32_t)
{
    uint32_t sr = SR & ~SR_NZVC;
    uint16_t opcode2 = fetchPC<uint16_t>(2);

    advancePC(4);

    /* Signed (bit 11 set) or unsigned (bit 11 clear) */
    if (opcode2 & (1 << 11)) {
        int32_t src = loadFromEA<Mode, Reg, int32_t>();
        int32_t di = getD<int32_t>((opcode2 >> 12) & 7);
        int64_t value = (int64_t)di * (int64_t)src;

        /* 32 * 32 -> 64 multiply */
        if (opcode2 & (1 << 10)) {
            setD(opcode2 & 7, (uint32_t)(value >> 32));
            setD((opcode2 >> 12) & 7, (uint32_t)value);
            
            if (value == 0) {
                sr |= SR_Z;
            } else if (value < 0) {
                sr |= SR_N;
            }

            SR = sr;
        } else /* 32 * 32 -> 32 multiply */ {
            setD((opcode2 >> 12) & 7, (uint32_t)value);

            /* 
                Overflow when 32 bit result sign extended to 64 bit differs 
                directly computed 64-bit result 
            */
            if (value != (int64_t)((int32_t)value)) {
                sr |= SR_Valt;
            }

            if ((int32_t)value == 0) {
                sr |= SR_Z;
            } else if ((int32_t)value < 0) {
                sr |= SR_N;
            }

            SR = sr;
        }
    }
    else {
        uint32_t src = loadFromEA<Mode, Reg, uint32_t>();
        uint32_t di = getD<uint32_t>((opcode2 >> 12) & 7);
        uint64_t value = (uint64_t)di * (uint64_t)src;

        /* 32 * 32 -> 64 multiply */
        if (opcode2 & (1 << 10)) {
            setD(opcode2 & 7, (uint32_t)(value >> 32));
            setD((opcode2 >> 12) & 7, (uint32_t)value);
            
            if ((int64_t)value == 0) {
                sr |= SR_Z;
            } else if ((int64_t)value < 0) {
                sr |= SR_N;
            }

            SR = sr;
        } else  /* 32 * 32 -> 32 multiply */ {
            setD((opcode2 >> 12) & 7, (uint32_t)value);

            if (value >> 32) {
                sr |= SR_Valt;
            }

            if ((int32_t)value == 0) {
                sr |= SR_Z;
            } else if ((int32_t)value < 0) {
                sr |= SR_N;
            }

            SR = sr;
        }
    } 
}

template<uint8_t Mode, uint8_t Reg, bool Write, class Type>
void MOVEM(uint32_t opcode)
{
    bool constexpr PreDecMode = Write && Mode == 4;
    const uint16_t regMask = fetchPC<uint16_t>(2);
    uint32_t baseptr;
    bool update_reg;

    advancePC(4);

    if constexpr (Mode == DEFAULT_EA || Reg == DEFAULT_EA) {
        uint32_t mode = (Mode == DEFAULT_EA) ? (opcode >> 3) & 7 : Mode;
        uint32_t reg = (Reg == DEFAULT_EA) ? (opcode & 7) : Reg;
        baseptr = getEA<void>(mode, reg);
        update_reg = mode == 3 || mode == 4;
    } else {
        baseptr = getEA<Mode, Reg, void>();
        update_reg = Mode == 3 || Mode == 4;
    }

    if constexpr (sizeof(Type) == 4) {
        uint32_t *base = (uint32_t*)(uintptr_t)baseptr;

        if (Write) {
            if (PreDecMode) {
                if (regMask & 0x0001) *--base = Reg == 7 ? A7 - 4 : A7;
                if (regMask & 0x0002) *--base = Reg == 6 ? A6 - 4 : A6;
                if (regMask & 0x0004) *--base = Reg == 5 ? A5 - 4 : A5;
                if (regMask & 0x0008) *--base = Reg == 4 ? A4 - 4 : A4;
                if (regMask & 0x0010) *--base = Reg == 3 ? A3 - 4 : A3;
                if (regMask & 0x0020) *--base = Reg == 2 ? A2 - 4 : A2;
                if (regMask & 0x0040) *--base = Reg == 1 ? A1 - 4 : A1;
                if (regMask & 0x0080) *--base = Reg == 0 ? A0 - 4 : A0;
                if (regMask & 0x0100) *--base = D7;
                if (regMask & 0x0200) *--base = D6;
                if (regMask & 0x0400) *--base = D5;
                if (regMask & 0x0800) *--base = D4;
                if (regMask & 0x1000) *--base = D3;
                if (regMask & 0x2000) *--base = D2;
                if (regMask & 0x4000) *--base = D1;
                if (regMask & 0x8000) *--base = D0;
            } else {
                if (regMask & 0x0001) *base++ = D0;
                if (regMask & 0x0002) *base++ = D1;
                if (regMask & 0x0004) *base++ = D2;
                if (regMask & 0x0008) *base++ = D3;
                if (regMask & 0x0010) *base++ = D4;
                if (regMask & 0x0020) *base++ = D5;
                if (regMask & 0x0040) *base++ = D6;
                if (regMask & 0x0080) *base++ = D7;
                if (regMask & 0x0100) *base++ = A0;
                if (regMask & 0x0200) *base++ = A1;
                if (regMask & 0x0400) *base++ = A2;
                if (regMask & 0x0800) *base++ = A3;
                if (regMask & 0x1000) *base++ = A4;
                if (regMask & 0x2000) *base++ = A5;
                if (regMask & 0x4000) *base++ = A6;
                if (regMask & 0x8000) *base++ = A7;
            }
        } else {
            if (regMask & 0x0001) D0 = *base++;
            if (regMask & 0x0002) D1 = *base++;
            if (regMask & 0x0004) D2 = *base++;
            if (regMask & 0x0008) D3 = *base++;
            if (regMask & 0x0010) D4 = *base++;
            if (regMask & 0x0020) D5 = *base++;
            if (regMask & 0x0040) D6 = *base++;
            if (regMask & 0x0080) D7 = *base++;
            if (regMask & 0x0100) A0 = *base++;
            if (regMask & 0x0200) A1 = *base++;
            if (regMask & 0x0400) A2 = *base++;
            if (regMask & 0x0800) A3 = *base++;
            if (regMask & 0x1000) A4 = *base++;
            if (regMask & 0x2000) A5 = *base++;
            if (regMask & 0x4000) A6 = *base++;
            if (regMask & 0x8000) A7 = *base++;
        }

        baseptr = (uint32_t)(uintptr_t)base;
    } else {
        int16_t *base = (int16_t*)(uintptr_t)baseptr;

        if (Write) {
            if (PreDecMode) {
                if (regMask & 0x0001) *--base = Reg == 7 ? A7 - 2 : A7;
                if (regMask & 0x0002) *--base = Reg == 6 ? A6 - 2 : A6;
                if (regMask & 0x0004) *--base = Reg == 5 ? A5 - 2 : A5;
                if (regMask & 0x0008) *--base = Reg == 4 ? A4 - 2 : A4;
                if (regMask & 0x0010) *--base = Reg == 3 ? A3 - 2 : A3;
                if (regMask & 0x0020) *--base = Reg == 2 ? A2 - 2 : A2;
                if (regMask & 0x0040) *--base = Reg == 1 ? A1 - 2 : A1;
                if (regMask & 0x0080) *--base = Reg == 0 ? A0 - 2 : A0;
                if (regMask & 0x0100) *--base = D7;
                if (regMask & 0x0200) *--base = D6;
                if (regMask & 0x0400) *--base = D5;
                if (regMask & 0x0800) *--base = D4;
                if (regMask & 0x1000) *--base = D3;
                if (regMask & 0x2000) *--base = D2;
                if (regMask & 0x4000) *--base = D1;
                if (regMask & 0x8000) *--base = D0;
            } else {
                if (regMask & 0x0001) *base++ = D0;
                if (regMask & 0x0002) *base++ = D1;
                if (regMask & 0x0004) *base++ = D2;
                if (regMask & 0x0008) *base++ = D3;
                if (regMask & 0x0010) *base++ = D4;
                if (regMask & 0x0020) *base++ = D5;
                if (regMask & 0x0040) *base++ = D6;
                if (regMask & 0x0080) *base++ = D7;
                if (regMask & 0x0100) *base++ = A0;
                if (regMask & 0x0200) *base++ = A1;
                if (regMask & 0x0400) *base++ = A2;
                if (regMask & 0x0800) *base++ = A3;
                if (regMask & 0x1000) *base++ = A4;
                if (regMask & 0x2000) *base++ = A5;
                if (regMask & 0x4000) *base++ = A6;
                if (regMask & 0x8000) *base++ = A7;
            }
        } else {
            if (regMask & 0x0001) D0 = (int32_t)*base++;
            if (regMask & 0x0002) D1 = (int32_t)*base++;
            if (regMask & 0x0004) D2 = (int32_t)*base++;
            if (regMask & 0x0008) D3 = (int32_t)*base++;
            if (regMask & 0x0010) D4 = (int32_t)*base++;
            if (regMask & 0x0020) D5 = (int32_t)*base++;
            if (regMask & 0x0040) D6 = (int32_t)*base++;
            if (regMask & 0x0080) D7 = (int32_t)*base++;
            if (regMask & 0x0100) A0 = (int32_t)*base++;
            if (regMask & 0x0200) A1 = (int32_t)*base++;
            if (regMask & 0x0400) A2 = (int32_t)*base++;
            if (regMask & 0x0800) A3 = (int32_t)*base++;
            if (regMask & 0x1000) A4 = (int32_t)*base++;
            if (regMask & 0x2000) A5 = (int32_t)*base++;
            if (regMask & 0x4000) A6 = (int32_t)*base++;
            if (regMask & 0x8000) A7 = (int32_t)*base++;
        }

        baseptr = (uint32_t)(uintptr_t)base;
    }

    if (update_reg) {
        if constexpr (Reg == DEFAULT_EA) {
            setA<uint32_t>(opcode & 7, baseptr);
        } else {
            setA<Reg, uint32_t>(baseptr);
        }
    }
}

template<uint8_t Mode, uint8_t Reg, class Type>
void NEGX(uint32_t)
{
    uint32_t sr = SR;
    uint8_t x_in = (sr & SR_X) ? 1 : 0;
    advancePC(2);
    readModifyWriteEA<Mode, Reg, Type>([&](Type v) -> Type {
        auto [result, ccr] = arithXWithFlags<Type, true>(0, v, x_in);
        ccr = (ccr & ~SR_Z) | (ccr & sr & SR_Z);
        SR = (sr & ~(SR_X | SR_NZVC)) | ccr | ((ccr & SR_Calt) ? SR_X : 0);
        return result;
    });
}

template<uint8_t Mode, uint8_t Reg>
requires (Mode != 1)
void NBCD(uint32_t opcode)
{
    advancePC(2);
    uint8_t x_in = (SR & SR_X) ? 1 : 0;
 
    auto oper = [&](uint8_t v) -> uint8_t {
        auto [result, carry] = bcdSub(0, v, x_in);
 
        uint32_t ccr = (result == 0 ? SR_Z : 0) | (carry ? SR_Calt : 0);
        uint32_t sr = SR;
        ccr = (ccr & ~SR_Z) | (ccr & sr & SR_Z);
        SR = (sr & ~(SR_X | SR_Z | SR_Calt)) | ccr | ((ccr & SR_Calt) ? SR_X : 0);
 
        return result;
    };
 
    if constexpr (Mode == DEFAULT_EA || Reg == DEFAULT_EA) {
        uint8_t mode = (Mode == DEFAULT_EA) ? ((opcode >> 3) & 7) : Mode;
        uint8_t reg = (Reg == DEFAULT_EA) ? (opcode & 7) : Reg;
        readModifyWriteEA<uint8_t>(mode, reg, oper);
    } else {
        readModifyWriteEA<Mode, Reg, uint8_t>(oper);
    }
}

template<uint8_t Mode, uint8_t Reg>
requires (Mode != 1)
void TAS(uint32_t opcode)
{
    uint32_t sr = SR & ~SR_NZVC;
    advancePC(2);

    auto setFlagsFromOriginal = [&](BYTE val) {
        if (val == 0) {
            sr |= SR_Z;
        } else if (val < 0) {
            sr |= SR_N;
        }
    };

    if constexpr (Mode == DEFAULT_EA || Reg == DEFAULT_EA) {
        uint32_t mode = (Mode == DEFAULT_EA) ? ((opcode >> 3) & 7) : Mode;
        uint32_t reg  = (Reg  == DEFAULT_EA) ? (opcode & 7)        : Reg;

        if (mode == 0) {
            BYTE val = getD<BYTE>(reg);
            setFlagsFromOriginal(val);
            setD<BYTE>(reg, val | 0x80);
        } else {
            UBYTE *addr = (UBYTE *)(uintptr_t)getEA<BYTE>(mode, reg);
            BYTE val = (BYTE)__atomic_fetch_or(addr, 0x80, __ATOMIC_SEQ_CST);
            setFlagsFromOriginal(val);
        }
    } else {
        if constexpr (Mode == 0) {
            BYTE val = getD<BYTE>(Reg);
            setFlagsFromOriginal(val);
            setD<BYTE>(Reg, val | 0x80);
        } else {
            UBYTE *addr = (UBYTE *)(uintptr_t)getEA<Mode, Reg, BYTE>();
            BYTE val = (BYTE)__atomic_fetch_or(addr, 0x80, __ATOMIC_SEQ_CST);
            setFlagsFromOriginal(val);
        }
    }

    SR = sr;
}

template<uint8_t Mode, uint8_t Reg, uint8_t Dn, class Type>
void CHK(uint32_t opcode)
{
    uint32_t opcode_address = getPC();

    advancePC(2);
    commitPC();

    Type bound;
    if constexpr (Mode == DEFAULT_EA || Reg == DEFAULT_EA) {
        uint32_t mode = (Mode == DEFAULT_EA) ? (opcode >> 3) & 7 : Mode;
        uint32_t reg = (Reg == DEFAULT_EA) ? (opcode & 7) : Reg;
        bound = loadFromEA<Type>(mode, reg);
    } else {
        bound = loadFromEA<Mode, Reg, Type>();
    }

    Type dn;
    if constexpr (Dn == DEFAULT_EA) {
        dn = getD<Type>((opcode >> 9) & 7);
    } else {
        dn = getD<Dn, Type>();
    }

    uint32_t sr = SR & ~(SR_N | SR_Calt);
    if (bound < 0) {
        sr |= SR_N;
    }

    if (dn < 0) {
        sr |= SR_N;
        SR = sr;
        raiseException(VECTOR_CHK, ExceptionFrameFormat::FORMAT_2, opcode_address, 0);
    } else if (dn > bound) {
        sr &= ~SR_N;
        SR = sr;
        raiseException(VECTOR_CHK, ExceptionFrameFormat::FORMAT_2, opcode_address, 0);
    } else {
        SR = sr;
    }
}

#define FILL_PEA_ALIKE(base_offset, name) \
    [&]<std::size_t... Areg>(int base, std::index_sequence<Areg...>) { \
        ((table[base + EA(2, Areg)] = \
             name<2, Areg>), ...); \
    }((base_offset), std::make_index_sequence<8>{}); \
    [&]<std::size_t... Is>(int base, std::index_sequence<Is...>) { \
        ((table[base + EA(5 + (Is >> 3), Is & 7)] = \
             name<5 + (Is >> 3), Is & 7>), ...); \
    }((base_offset), std::make_index_sequence<20>{});

#define FILL_LEA(base_offset, name, an) \
    [&]<std::size_t... Areg>(int base, std::index_sequence<Areg...>) { \
        ((table[base + EA(2, Areg)] = \
             name<2, Areg, an>), ...); \
    }((base_offset), std::make_index_sequence<8>{}); \
    [&]<std::size_t... Is>(int base, std::index_sequence<Is...>) { \
        ((table[base + EA(5 + (Is >> 3), Is & 7)] = \
             name<5 + (Is >> 3), Is & 7, an>), ...); \
    }((base_offset), std::make_index_sequence<20>{});

#define FILL_MOD0(base_offset, name) \
    [&]<std::size_t... Dreg>(int base, std::index_sequence<Dreg...>) { \
        ((table[base + EA(0, Dreg)] = \
            name<0, Dreg>), ...); \
    }((base_offset), std::make_index_sequence<8>{});

#define FILL_MOD0_size(base_offset, name, size) \
    [&]<std::size_t... Dreg>(int base, std::index_sequence<Dreg...>) { \
        ((table[base + EA(0, Dreg)] = \
            name<0, Dreg, size>), ...); \
    }((base_offset), std::make_index_sequence<8>{});

#define FILL_MOD0_reg_only(base_offset, name) \
    [&]<std::size_t... Dreg>(int base, std::index_sequence<Dreg...>) { \
        ((table[base + EA(0, Dreg)] = \
            name<Dreg>), ...); \
    }((base_offset), std::make_index_sequence<8>{});

#define FILL_MOD2_to_75(base_offset, name) \
    [&]<std::size_t... Is>(int base, std::index_sequence<Is...>) { \
        ((table[base + EA(2 + (Is >> 3), Is & 7)] = \
            name<2 + (Is >> 3), Is & 7>), ...); \
    }((base_offset), std::make_index_sequence<45>{});

#define FILL_MOD2_to_75_size(base_offset, name, size) \
    [&]<std::size_t... Is>(int base, std::index_sequence<Is...>) { \
        ((table[base + EA(2 + (Is >> 3), Is & 7)] = \
            name<2 + (Is >> 3), Is & 7, size>), ...); \
    }((base_offset), std::make_index_sequence<45>{});

#define FILL_MOD2_to_72(base_offset, name) \
    [&]<std::size_t... Is>(int base, std::index_sequence<Is...>) { \
        ((table[base + EA(2 + (Is >> 3), Is & 7)] = \
            name<2 + (Is >> 3), Is & 7>), ...); \
    }((base_offset), std::make_index_sequence<42>{});

#define FILL_MOD2_to_72_size(base_offset, name, size) \
    [&]<std::size_t... Is>(int base, std::index_sequence<Is...>) { \
        ((table[base + EA(2 + (Is >> 3), Is & 7)] = \
            name<2 + (Is >> 3), Is & 7, size>), ...); \
    }((base_offset), std::make_index_sequence<42>{});

#define FILL_ALL_RD_EAs(base_offset, name, size) \
    [&]<std::size_t... Is>(int base, std::index_sequence<Is...>) { \
        ((table[base + EA((Is >> 3), Is & 7)] = \
             name<(Is >> 3), Is & 7, size>), ...); \
    }((base_offset), std::make_index_sequence<61>{});

#define FILL_ALL_RD_EAs_no_An(base_offset, name, size) \
    [&]<std::size_t... Dreg>(int base, std::index_sequence<Dreg...>) { \
        ((table[base + EA(0, Dreg)] = \
            name<0, Dreg, size>), ...); \
    }((base_offset), std::make_index_sequence<8>{}); \
    [&]<std::size_t... Is>(int base, std::index_sequence<Is...>) { \
        ((table[base + EA(2 + (Is >> 3), Is & 7)] = \
             name<2 + (Is >> 3), Is & 7, size>), ...); \
    }((base_offset), std::make_index_sequence<45>{});

#define FILL_ALL_RD_EAs_no_An_no_size(base_offset, name) \
    [&]<std::size_t... Dreg>(int base, std::index_sequence<Dreg...>) { \
        ((table[base + EA(0, Dreg)] = \
            name<0, Dreg>), ...); \
    }((base_offset), std::make_index_sequence<8>{}); \
    [&]<std::size_t... Is>(int base, std::index_sequence<Is...>) { \
        ((table[base + EA(2 + (Is >> 3), Is & 7)] = \
             name<2 + (Is >> 3), Is & 7>), ...); \
    }((base_offset), std::make_index_sequence<45>{});

template <uint8_t Mode, uint8_t Reg, uint8_t Dn, class Type>
struct CHK_Op { static constexpr auto value = CHK<Mode, Reg, Dn, Type>; };

template <class Type, bool Write, template<uint8_t,uint8_t,bool,class> class Op,
          class EAF>
constexpr void fillEA(std::array<INTERPRET_Function, 4096>& table, int base)
{
    auto fillOne = [&]<std::size_t I>() {
        constexpr unsigned eaV  = I;

        if constexpr (EAF::template valid<eaV>()) {
            int idx = base + (eaV << EAF::bitOffset);
            table[idx] = Op<EAF::modeArg(eaV), EAF::regArg(eaV), Write, Type>::value;
        }
    };
    [&]<std::size_t... Is>(std::index_sequence<Is...>) {
        (fillOne.template operator()<Is>(), ...);
    }(std::make_index_sequence<EAF::size>{});
}

template <class Type, template<uint8_t,uint8_t,uint8_t,class> class Op,
          class EAF, class RegF>
constexpr void fillEAReg(std::array<INTERPRET_Function, 4096>& table, int base)
{
    auto fillOne = [&]<std::size_t I>() {
        constexpr unsigned eaV  = I / RegF::size;
        constexpr unsigned regV = I % RegF::size;

        if constexpr (EAF::template valid<eaV>() && RegF::valid(regV)) {
            int idx = base + (eaV << EAF::bitOffset) + (regV << RegF::bitOffset);
            table[idx] = Op<EAF::modeArg(eaV), EAF::regArg(eaV), RegF::arg(regV), Type>::value;
        }
    };
    [&]<std::size_t... Is>(std::index_sequence<Is...>) {
        (fillOne.template operator()<Is>(), ...);
    }(std::make_index_sequence<EAF::size * RegF::size>{});
}

inline constexpr uint32_t MMSrcSpecializeMask = 
      classBit(EAClass::Ind)     | classBit(EAClass::IndPost)
    | classBit(EAClass::D16An)   | classBit(EAClass::D16PC);

inline constexpr uint32_t MMDstSpecializeMask = 
      classBit(EAClass::Ind)     | classBit(EAClass::IndPre)  
    | classBit(EAClass::D16An);

inline constexpr uint32_t NBCDSpecializeMask = 0;

inline constexpr uint32_t AlterableNoAnMask =
      classBit(EAClass::Dn)      | classBit(EAClass::Ind)
    | classBit(EAClass::IndPost) | classBit(EAClass::IndPre)
    | classBit(EAClass::D16An)   | classBit(EAClass::D8AnXn)
    | classBit(EAClass::AbsW)    | classBit(EAClass::AbsL);

inline constexpr uint32_t TASSpecializeMask = 
      classBit(EAClass::Dn)      | classBit(EAClass::Ind);

inline constexpr uint32_t CHKEnabledMask = 
      classBit(EAClass::Dn)      | classBit(EAClass::Ind)
    | classBit(EAClass::IndPost) | classBit(EAClass::IndPre)
    | classBit(EAClass::D16An)   | classBit(EAClass::D8AnXn)
    | classBit(EAClass::AbsW)    | classBit(EAClass::AbsL)
    | classBit(EAClass::D16PC)   | classBit(EAClass::D8PCXn)
    | classBit(EAClass::Imm);

inline constexpr uint32_t CHKSpecializeMask = 0;

template <uint8_t Mode, uint8_t Reg, bool Write, class Type>
struct MOVEM_Op { static constexpr auto value = MOVEM<Mode, Reg, Write, Type>; };

template <uint8_t Mode, uint8_t Reg, bool Write, class Type>
struct NBCD_Op { static constexpr auto value = NBCD<Mode, Reg>; };

template <uint8_t Mode, uint8_t Reg, bool Write, class Type>
struct TAS_Op { static constexpr auto value = TAS<Mode, Reg>; };

// EA field combines Register and EA mode in one, gets
template <unsigned BitOffset, class Type, bool Write, uint32_t HotMask>
struct EAFieldMM : FieldBase<BitOffset, 6> {
    template <unsigned V>
    static constexpr bool valid() {
        constexpr unsigned mode = V >> 3, reg = V & 7;
        if constexpr (Write) return MemoryMode<mode> && DestEA7<mode, reg> && !PostIncMode<mode>;
        else                 return MemoryMode<mode> && !PreDecMode<mode> && (mode != 7 || reg < 4);
    }

    static constexpr bool hot(unsigned v) {
        return (HotMask >> static_cast<unsigned>(classifyEA(v >> 3, v & 7))) & 1u;
    }
    static constexpr uint8_t modeArg(unsigned v) { return hot(v) ? uint8_t(v >> 3) : DEFAULT_EA; }
    static constexpr uint8_t regArg(unsigned v)  { return hot(v) ? uint8_t(v & 7)  : DEFAULT_EA; }
};

template <unsigned BitOffset, class Type, bool Write, uint32_t HotMask>
struct EAFieldNBCD : FieldBase<BitOffset, 6> {
    template <unsigned V>
    static constexpr bool valid() {
        constexpr unsigned mode = V >> 3, reg = V & 7;
        return (MemoryMode<mode> || DRegMode<mode>) && DestEA7<mode, reg>;
    }

    static constexpr bool hot(unsigned v) {
        return (HotMask >> static_cast<unsigned>(classifyEA(v >> 3, v & 7))) & 1u;
    }
    static constexpr uint8_t modeArg(unsigned v) { return hot(v) ? uint8_t(v >> 3) : DEFAULT_EA; }
    static constexpr uint8_t regArg(unsigned v)  { return hot(v) ? uint8_t(v & 7)  : DEFAULT_EA; }
};

template <unsigned BitOffset, class Type, bool Write, uint32_t ValidMask, uint32_t HotMask>
struct EAField : FieldBase<BitOffset, 6> {
    template <unsigned V>
    static constexpr bool valid() {
        constexpr unsigned mode = V >> 3, reg = V & 7;
        if constexpr (Write) return DestEA7<mode, reg> 
                                 && ByteCompatibleMode<mode, Type>
                                 && ValidMask >> static_cast<unsigned>(classifyEA(mode, reg)) & 1u;
        else                 return SourceEA7<mode, reg> 
                                 && ByteCompatibleMode<mode, Type>
                                 && ValidMask >> static_cast<unsigned>(classifyEA(mode, reg)) & 1u;
    }

    static constexpr bool hot(unsigned v) {
        return (HotMask >> static_cast<unsigned>(classifyEA(v >> 3, v & 7))) & 1u;
    }

    static constexpr uint8_t modeArg(unsigned v) { return hot(v) ? uint8_t(v >> 3) : DEFAULT_EA; }
    static constexpr uint8_t regArg(unsigned v)  { return hot(v) ? uint8_t(v & 7)  : DEFAULT_EA; }
};

static constexpr std::array<INTERPRET_Function, 4096> buildInsnTable()
{
    std::array<INTERPRET_Function, 4096> table{};

    auto fill = [&table](int first, int last, INTERPRET_Function func) {
        for (int i = first; i <= last; ++i) {
            table[i] = func;
        }
    };

    auto EA = [](int mode, int reg) constexpr { return (mode << 3) | reg; };

    fill(00000, 07777, ILLEGAL);

    FILL_MOD0(              02300, MOVE_to_CCR);    /* MOVE to CCR Dn */
    FILL_MOD2_to_75(        02300, MOVE_to_CCR);    /* MOVE to CCR all other modes */

    FILL_MOD0(              03300, MOVE_to_SR);     /* MOVE to SR Dn */
    FILL_MOD2_to_75(        03300, MOVE_to_SR);     /* MOVE to SR all other modes */

    FILL_MOD0(              00300, MOVE_from_SR);   /* MOVE from SR Dn */
    FILL_MOD2_to_72(        00300, MOVE_from_SR);   /* MOVE from SR all other modes */

    FILL_MOD0(              01300, MOVE_from_CCR);   /* MOVE from SR Dn */
    FILL_MOD2_to_72(        01300, MOVE_from_CCR);   /* MOVE from SR all other modes */

    FILL_MOD0_reg_only(     04100, SWAP);           /* SWAP Dn */

    FILL_MOD0_size(         01000, CLR, BYTE);      /* CLR.B Dn */
    FILL_MOD2_to_72_size(   01000, CLR, BYTE);      /* CLR.B all other modes */
    FILL_MOD0_size(         01100, CLR, WORD);      /* CLR.W Dn */
    FILL_MOD2_to_72_size(   01100, CLR, WORD);      /* CLR.W all other modes */
    FILL_MOD0_size(         01200, CLR, LONG);      /* CLR.L Dn */
    FILL_MOD2_to_72_size(   01200, CLR, LONG);      /* CLR.L all other modes */

    FILL_ALL_RD_EAs_no_An(  05000, TST, BYTE);
    FILL_ALL_RD_EAs(        05100, TST, WORD);
    FILL_ALL_RD_EAs(        05200, TST, LONG);

    FILL_MOD0_size(         02000, NEG, BYTE);      /* NEG.B Dn */
    FILL_MOD2_to_72_size(   02000, NEG, BYTE);      /* NEG.B all other modes */
    FILL_MOD0_size(         02100, NEG, WORD);      /* NEG.W Dn */
    FILL_MOD2_to_72_size(   02100, NEG, WORD);      /* NEG.W all other modes */
    FILL_MOD0_size(         02200, NEG, LONG);      /* NEG.L Dn */
    FILL_MOD2_to_72_size(   02200, NEG, LONG);      /* NEG.L all other modes */

    FILL_MOD0_size(         00000, NEGX, BYTE);      /* NEGX.B Dn */
    FILL_MOD2_to_72_size(   00000, NEGX, BYTE);      /* NEGX.B all other modes */
    FILL_MOD0_size(         00100, NEGX, WORD);      /* NEGX.W Dn */
    FILL_MOD2_to_72_size(   00100, NEGX, WORD);      /* NEGX.W all other modes */
    FILL_MOD0_size(         00200, NEGX, LONG);      /* NEGX.L Dn */
    FILL_MOD2_to_72_size(   00200, NEGX, LONG);      /* NEGX.L all other modes */

    FILL_MOD0_size(         03000, NOT, BYTE);      /* NOT.B Dn */
    FILL_MOD2_to_72_size(   03000, NOT, BYTE);      /* NOT.B all other modes */
    FILL_MOD0_size(         03100, NOT, WORD);      /* NOT.W Dn */
    FILL_MOD2_to_72_size(   03100, NOT, WORD);      /* NOT.W all other modes */
    FILL_MOD0_size(         03200, NOT, LONG);      /* NOT.L Dn */
    FILL_MOD2_to_72_size(   03200, NOT, LONG);      /* NOT.L all other modes */

    FILL_PEA_ALIKE(         07200, JSR);            /* JSR all modes */
    FILL_PEA_ALIKE(         07300, JMP);            /* JMP all modes */
    FILL_PEA_ALIKE(         04100, PEA);            /* PEA all modes */
    FILL_LEA(               00700, LEA, 0);         /* LEA to A0 all modes */
    FILL_LEA(               01700, LEA, 1);         /* LEA to A1 all modes */
    FILL_LEA(               02700, LEA, 2);         /* LEA to A2 all modes */
    FILL_LEA(               03700, LEA, 3);         /* LEA to A3 all modes */
    FILL_LEA(               04700, LEA, 4);         /* LEA to A4 all modes */
    FILL_LEA(               05700, LEA, 5);         /* LEA to A5 all modes */
    FILL_LEA(               06700, LEA, 6);         /* LEA to A6 all modes */
    FILL_LEA(               07700, LEA, 7);         /* LEA to A7 all modes */

    FILL_MOD0_reg_only(     04010, LINK_L);         /* LINK.L #imm, An */
    FILL_MOD0_reg_only(     07120, LINK_W);         /* LINK.L #imm, An */
    FILL_MOD0_reg_only(     07130, UNLK);           /* UNLK An */

    FILL_MOD0_reg_only(     04200, EXT_B_to_W);     /* EXT.W Dn */
    FILL_MOD0_reg_only(     04300, EXT_W_to_L);     /* EXT.L Dn */
    FILL_MOD0_reg_only(     04700, EXT_B_to_L);     /* EXTB.L Dn */

    FILL_ALL_RD_EAs_no_An_no_size(  06100,  DIVU_L);
    FILL_ALL_RD_EAs_no_An_no_size(  06000,  MULU_L);

    fillEA<LONG, false, MOVEM_Op, EAFieldMM<0, LONG, false, MMSrcSpecializeMask>>(table, 06300);
    fillEA<WORD, false, MOVEM_Op, EAFieldMM<0, WORD, false, MMSrcSpecializeMask>>(table, 06200);
    fillEA<LONG, true, MOVEM_Op, EAFieldMM<0, LONG, true, MMDstSpecializeMask>>(table, 04300);
    fillEA<WORD, true, MOVEM_Op, EAFieldMM<0, WORD, true, MMDstSpecializeMask>>(table, 04200);

    fillEA<BYTE, true, NBCD_Op, EAFieldNBCD<0, BYTE, true, NBCDSpecializeMask>>(table, 04000);
    fillEA<BYTE, true, TAS_Op, EAFieldNBCD<0, BYTE, true, TASSpecializeMask>>(table, 05300);

    fillEAReg<WORD, CHK_Op, EAField<0, WORD, false, CHKEnabledMask, CHKSpecializeMask>, RegField<9>>(table, 00600);
    fillEAReg<LONG, CHK_Op, EAField<0, LONG, false, CHKEnabledMask, CHKSpecializeMask>, RegField<9>>(table, 00400);

    table[07160] =     RESET;
    table[07161] =     NOP;
    table[07162] =     STOP;
    table[07163] =     RTE;
    table[07164] =     RTD;
    table[07165] =     RTS;
    table[07166] =     TRAPV;
    table[07167] =     RTR;
    table[07172] =     MOVEC;
    table[07173] =     MOVEC;

    fill(07100, 07117, TRAP);
    fill(07140, 07147, MOVE_to_USP);
    fill(07150, 07157, MOVE_from_USP);

    #if 0
    
    [04110 ... 04117] = { EMIT_BKPT, NULL, SR_ALL, 0, 1, 0, 0 },      // BKPT

    [05300 ... 05307] = { EMIT_TAS, NULL, 0, SR_NZVC, 1, 0, 1 },
    [05320 ... 05347] = { EMIT_TAS, NULL, 0, SR_NZVC, 1, 0, 1 },
    [05350 ... 05371] = { EMIT_TAS, NULL, 0, SR_NZVC, 1, 1, 1 },

    [06000 ... 06007] = { EMIT_MUL_DIV, NULL, 0, SR_NZVC, 2, 0, 4 },
    [06020 ... 06047] = { EMIT_MUL_DIV, NULL, 0, SR_NZVC, 2, 0, 4 },
    [06050 ... 06074] = { EMIT_MUL_DIV, NULL, 0, SR_NZVC, 2, 1, 4 },
    [06100 ... 06107] = { EMIT_MUL_DIV, NULL, 0, SR_NZVC, 2, 0, 4 },
    [06120 ... 06147] = { EMIT_MUL_DIV, NULL, 0, SR_NZVC, 2, 0, 4 },
    [06150 ... 06174] = { EMIT_MUL_DIV, NULL, 0, SR_NZVC, 2, 1, 4 },

    [00600 ... 00607] = { EMIT_CHK, NULL, SR_CCR, SR_NZVC, 1, 0, 2 },
    [00620 ... 00647] = { EMIT_CHK, NULL, SR_CCR, SR_NZVC, 1, 0, 2 },
    [00650 ... 00674] = { EMIT_CHK, NULL, SR_CCR, SR_NZVC, 1, 1, 2 },
    [00400 ... 00407] = { EMIT_CHK, NULL, SR_CCR, SR_NZVC, 1, 0, 4 },
    [00420 ... 00447] = { EMIT_CHK, NULL, SR_CCR, SR_NZVC, 1, 0, 4 },
    [00450 ... 00474] = { EMIT_CHK, NULL, SR_CCR, SR_NZVC, 1, 1, 4 },

    [01600 ... 01607] = { EMIT_CHK, NULL, SR_CCR, SR_NZVC, 1, 0, 2 },
    [01620 ... 01647] = { EMIT_CHK, NULL, SR_CCR, SR_NZVC, 1, 0, 2 },
    [01650 ... 01674] = { EMIT_CHK, NULL, SR_CCR, SR_NZVC, 1, 1, 2 },
    [01400 ... 01407] = { EMIT_CHK, NULL, SR_CCR, SR_NZVC, 1, 0, 4 },
    [01420 ... 01447] = { EMIT_CHK, NULL, SR_CCR, SR_NZVC, 1, 0, 4 },
    [01450 ... 01474] = { EMIT_CHK, NULL, SR_CCR, SR_NZVC, 1, 1, 4 },

    [02600 ... 02607] = { EMIT_CHK, NULL, SR_CCR, SR_NZVC, 1, 0, 2 },
    [02620 ... 02647] = { EMIT_CHK, NULL, SR_CCR, SR_NZVC, 1, 0, 2 },
    [02650 ... 02674] = { EMIT_CHK, NULL, SR_CCR, SR_NZVC, 1, 1, 2 },
    [02400 ... 02407] = { EMIT_CHK, NULL, SR_CCR, SR_NZVC, 1, 0, 4 },
    [02420 ... 02447] = { EMIT_CHK, NULL, SR_CCR, SR_NZVC, 1, 0, 4 },
    [02450 ... 02474] = { EMIT_CHK, NULL, SR_CCR, SR_NZVC, 1, 1, 4 },

    [03600 ... 03607] = { EMIT_CHK, NULL, SR_CCR, SR_NZVC, 1, 0, 2 },
    [03620 ... 03647] = { EMIT_CHK, NULL, SR_CCR, SR_NZVC, 1, 0, 2 },
    [03650 ... 03674] = { EMIT_CHK, NULL, SR_CCR, SR_NZVC, 1, 1, 2 },
    [03400 ... 03407] = { EMIT_CHK, NULL, SR_CCR, SR_NZVC, 1, 0, 4 },
    [03420 ... 03447] = { EMIT_CHK, NULL, SR_CCR, SR_NZVC, 1, 0, 4 },
    [03450 ... 03474] = { EMIT_CHK, NULL, SR_CCR, SR_NZVC, 1, 1, 4 },

    [04600 ... 04607] = { EMIT_CHK, NULL, SR_CCR, SR_NZVC, 1, 0, 2 },
    [04620 ... 04647] = { EMIT_CHK, NULL, SR_CCR, SR_NZVC, 1, 0, 2 },
    [04650 ... 04674] = { EMIT_CHK, NULL, SR_CCR, SR_NZVC, 1, 1, 2 },
    [04400 ... 04407] = { EMIT_CHK, NULL, SR_CCR, SR_NZVC, 1, 0, 4 },
    [04420 ... 04447] = { EMIT_CHK, NULL, SR_CCR, SR_NZVC, 1, 0, 4 },
    [04450 ... 04474] = { EMIT_CHK, NULL, SR_CCR, SR_NZVC, 1, 1, 4 },

    [05600 ... 05607] = { EMIT_CHK, NULL, SR_CCR, SR_NZVC, 1, 0, 2 },
    [05620 ... 05647] = { EMIT_CHK, NULL, SR_CCR, SR_NZVC, 1, 0, 2 },
    [05650 ... 05674] = { EMIT_CHK, NULL, SR_CCR, SR_NZVC, 1, 1, 2 },
    [05400 ... 05407] = { EMIT_CHK, NULL, SR_CCR, SR_NZVC, 1, 0, 4 },
    [05420 ... 05447] = { EMIT_CHK, NULL, SR_CCR, SR_NZVC, 1, 0, 4 },
    [05450 ... 05474] = { EMIT_CHK, NULL, SR_CCR, SR_NZVC, 1, 1, 4 },

    [06600 ... 06607] = { EMIT_CHK, NULL, SR_CCR, SR_NZVC, 1, 0, 2 },
    [06620 ... 06647] = { EMIT_CHK, NULL, SR_CCR, SR_NZVC, 1, 0, 2 },
    [06650 ... 06674] = { EMIT_CHK, NULL, SR_CCR, SR_NZVC, 1, 1, 2 },
    [06400 ... 06407] = { EMIT_CHK, NULL, SR_CCR, SR_NZVC, 1, 0, 4 },
    [06420 ... 06447] = { EMIT_CHK, NULL, SR_CCR, SR_NZVC, 1, 0, 4 },
    [06450 ... 06474] = { EMIT_CHK, NULL, SR_CCR, SR_NZVC, 1, 1, 4 },

    [07600 ... 07607] = { EMIT_CHK, NULL, SR_CCR, SR_NZVC, 1, 0, 2 },
    [07620 ... 07647] = { EMIT_CHK, NULL, SR_CCR, SR_NZVC, 1, 0, 2 },
    [07650 ... 07674] = { EMIT_CHK, NULL, SR_CCR, SR_NZVC, 1, 1, 2 },
    [07400 ... 07407] = { EMIT_CHK, NULL, SR_CCR, SR_NZVC, 1, 0, 4 },
    [07420 ... 07447] = { EMIT_CHK, NULL, SR_CCR, SR_NZVC, 1, 0, 4 },
    [07450 ... 07474] = { EMIT_CHK, NULL, SR_CCR, SR_NZVC, 1, 1, 4 },
    #endif

    return table;
}

constexpr auto InsnTable __attribute__((used,section(INT_JUMPTABLE("4")))) = buildInsnTable();

} // Emu68::M68k::Interpreter::Line4
