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
#include <bit>
#include <limits>

#include <emu68/m68k/interpreter>
#include <emu68/m68k/fpu.h>

#include "RegisterMapping.h"

extern "C" {

#include "math/libm.h"
#include "cache.h"
#include "disasm.h"
#include "globals.h"

void invalidate_entire_dcache(void);
extern struct M68KState *__m68k_state;

void M68K_LoadContext(struct M68KState *ctx);
void M68K_SaveContext(struct M68KState *ctx);

static inline struct M68KState *getCTX()
{
    struct M68KState *ctx;
    __asm__ volatile("mov %0, " CTX_POINTER_ASM:"=r"(ctx));
    return ctx;
}

}

namespace Emu68::M68k::Interpreter::LineF {

[[gnu::noinline]] void resetFPUState()
{
    union {
        uint64_t u64;
        double d;
    } nan_union;

    /* Quiet NaN as used by 68881/2 */
    nan_union.u64 = 0x7fffffffffffffffULL;

    FP0 = nan_union.d;
    FP1 = nan_union.d;
    FP2 = nan_union.d;
    FP3 = nan_union.d;
    FP4 = nan_union.d;
    FP5 = nan_union.d;
    FP6 = nan_union.d;
    FP7 = nan_union.d;

    FPCR = 0;
    FPSR = 0;
    FPIAR = 0;

    asm volatile("msr FPCR, %0"::"r"(0));
}

[[gnu::noinline]] void updateFlagsFPU(double value)
{
    /* Comparing with zero loses the sign of zero and cannot identify infinity. */
    uint64_t bits = std::bit_cast<uint64_t>(value);
    uint64_t magnitude = bits & 0x7fffffffffffffffULL;
    uint32_t flags = bits >> 63 ? FPSR_N : 0;

    if (magnitude == 0) { flags |= FPSR_Z; }
    else if (magnitude == 0x7ff0000000000000ULL) { flags |= FPSR_I; }
    else if (magnitude > 0x7ff0000000000000ULL) { flags |= FPSR_NAN; }

    FPSR = (FPSR & ~FPCC) | flags;
}

/*
    Set flags as for dst - src. The subtraction itself must not be used here, it gives NaN for two
    infinities of the same sign.
*/
[[gnu::noinline]] void updateFlagsFPUCompare(double dst, double src)
{
    uint32_t fpsr = FPSR;
    uint64_t tmp;
    asm volatile(
        "fcmp   %d2, %d3            \n\t"
        "bic    %w0, %w0, 0x0f000000  \n\t"
        "mrs    %1, NZCV            \n\t"
        "bic    %w1, %w1, 0x20000000  \n\t"
        "orr    %w0, %w0, %w1, LSR #4  \n\t"
        :"=&r"(fpsr),"=&r"(tmp):"w"(dst),"w"(src),"0"(fpsr):"cc");
    FPSR = fpsr;
}

/* Quotient byte of FPSR: sign in bit 7 and seven least significant bits of the magnitude */
[[gnu::always_inline]] inline void setQuotient(bool negative, uint32_t quotient)
{
    FPSR = (FPSR & 0xff00ffff) | (negative ? 0x00800000 : 0) | ((quotient & 0x7f) << 16);
}

[[gnu::always_inline]] inline double roundToInt(double value)
{
    double result;
    asm volatile("frinti %d0, %d1":"=w"(result):"w"(value));
    return result;
}

[[gnu::always_inline]] inline double roundToIntZero(double value)
{
    double result;
    asm volatile("frintz %d0, %d1":"=w"(result):"w"(value));
    return result;
}

[[gnu::always_inline]] inline double roundToSingle(double value)
{
    float f;
    asm volatile("fcvt %s0, %d1" : "=w"(f) : "w"(value));
    double result;
    asm volatile("fcvt %d0, %s1" : "=w"(result) : "w"(f));
    return result;
}

/* Convert to integer using rounding mode from FPCR. Values which do not fit in the destination are saturated */
template<class Type>
[[gnu::always_inline]] inline Type convertToInt(double value)
{
    int32_t result;
    asm volatile("fcvtzs %w0, %d1":"=r"(result):"w"(roundToInt(value)));

    if (result < std::numeric_limits<Type>::min()) { return std::numeric_limits<Type>::min(); }
    if (result > std::numeric_limits<Type>::max()) { return std::numeric_limits<Type>::max(); }

    return result;
}

template<uint8_t Mode = DEFAULT_EA, uint8_t Reg = DEFAULT_EA>
void FSAVE(uint32_t opcode)
{
    uint8_t mode = (Mode == DEFAULT_EA) ? ((opcode >> 3) & 7) : Mode;
    uint8_t reg = (Reg == DEFAULT_EA) ? (opcode & 7) : Reg;

    /* FSAVE requires supervisor rights */
    if (!(SR & SR_S)) {
        raiseException(VECTOR_PRIVILEGE_VIOLATION, ExceptionFrameFormat::FORMAT_0, 0, 0);
        return;
    }

    advancePC(2);
    globals.trace_branch_flag = true;

    /* Save only IDLE frame, we not need to record any changes here */
    if constexpr (Mode == DEFAULT_EA || Reg == DEFAULT_EA) { 
        storeToEA<uint32_t>(mode, reg, 0x41000000);
    } else {
        storeToEA<Mode, Reg, uint32_t>(0x41000000);
    }
}

template<uint8_t Mode = DEFAULT_EA, uint8_t Reg = DEFAULT_EA>
void FRESTORE(uint32_t opcode)
{
    uint32_t state;
    uint8_t mode = (Mode == DEFAULT_EA) ? ((opcode >> 3) & 7) : Mode;
    uint8_t reg = (Reg == DEFAULT_EA) ? (opcode & 7) : Reg;

    /* FRESTORE requires supervisor rights */
    if (!(SR & SR_S)) {
        raiseException(VECTOR_PRIVILEGE_VIOLATION, ExceptionFrameFormat::FORMAT_0, 0, 0);
        return;
    }

    advancePC(2);
    globals.trace_branch_flag = true;

    /* Restore frame header */
    if constexpr (Mode == DEFAULT_EA || Reg == DEFAULT_EA) {
        state = loadFromEA<LONG>(mode, reg);
    } else { 
        state = loadFromEA<Mode, Reg, uint32_t>();
    }

    /* If restored NULL frame, reset FPU state */
    if ((state & 0xff000000) == 0) {
        resetFPUState();
    }
    /* In postincrement mode skip the rest of 28 bytes long IDLE frame of 68881 */
    else if (mode == 3 && ((state >> 16) & 0xff) == 0x18) {
        setA<uint32_t>(reg, getA<uint32_t>(reg) + 28 - 4);
    }
}

void ILLEGAL_LINE_F(uint32_t)
{
    raiseException(VECTOR_LINE_F, ExceptionFrameFormat::FORMAT_0, 0, 0);
}

bool ILLEGAL_LINE_F(uint32_t opcode, uint32_t)
{
    advancePC(-4);

    ILLEGAL_LINE_F(opcode);

    return 0;
}

[[gnu::noinline]] bool loadFromEA(uint32_t mode, uint32_t reg, uint32_t format, double& out)
{
    union {
        uint64_t u64;
        double d;
    } u;
    packed_t p;
    uint32_t addr = 0;

    /* Load from Dn allowed only if type is char, short, int or single */
    if (mode == 0 && (format == 0 || format == 1 || format == 4 || format == 6)) {
        union {
            uint32_t u32;
            float f;
        } u32;
        switch (format) {
            case 0: out = (double)getD<int32_t>(reg); return true;
            case 1: u32.u32 = getD<int32_t>(reg); out = u32.f; return true;
            case 4: out = (double)getD<int16_t>(reg); return true;
            case 6: out = (double)getD<int8_t>(reg); return true;
        }
    }

    /* Anything else with mode 0 or mode 1 is a reserved/illegal encoding. */
    if (mode < 2) {
        return false;
    }

    /* Dynamic packed format is only valid for stores. */
    const uint8_t size = format < SIZE_Pdyn ? FPUDataSize[format] : 0;

    switch (size)
    {
        case 1: addr = getEA<uint8_t>(mode, reg); break;
        case 2: addr = getEA<uint16_t>(mode, reg); break;
        case 4: addr = getEA<float>(mode, reg); break;
        case 8: addr = getEA<double>(mode, reg); break;
        case 12: addr = getEA<uint32_t[3]>(mode, reg); break;
    }

    switch (format) {
        case 0: out = *(int32_t *)(uintptr_t)addr; break;
        case 1: out = *(float *)(uintptr_t)addr; break;
        case 2: u.u64 = Load96bit(0, addr); out = u.d; break;
        case 3:
            p = *(packed_t *)(uintptr_t)addr;
            safeCall([&]() { out = PackedToDouble(p); });
            break;
        case 4: out = *(int16_t *)(uintptr_t)addr; break;
        case 5: out = *(double *)(uintptr_t)addr; break;
        case 6: out = *(int8_t *)(uintptr_t)addr; break;
    }

    return true;
}

template<bool LongJump, uint8_t InstCC>
void FBcc(uint32_t)
{
    uint32_t pc = getPC<uint32_t>(2);
    uint32_t next_pc = pc;
    int32_t bra_off;

    if constexpr (LongJump) {
        bra_off = *(int32_t*)(uintptr_t)(pc);
        next_pc += 4;
    } else {
        bra_off = *(int16_t*)(uintptr_t)(pc);
        next_pc += 2;
    }

    if (evalCondFPU<InstCC>()) {
        pc += bra_off;
        globals.trace_branch_flag = true;
    } else {
        pc = next_pc;
    }

    setPC(pc);
}

template<bool RegToReg, uint8_t DstReg, uint8_t SrcReg, bool UpdateDst = true, class Fn>
bool MONADIC(uint32_t opcode, uint32_t opcode2, Fn&& modify)
{
    uint8_t src = (SrcReg == DEFAULT_EA) ? (opcode2 >> 10) & 7 : SrcReg;
    uint8_t dst = (DstReg == DEFAULT_EA) ? (opcode2 >> 7) & 7 : DstReg;
    double value;

    if constexpr (RegToReg) {
        if constexpr (DstReg == DEFAULT_EA) {
            value = modify(getFP<double>(src));
            if constexpr (UpdateDst) { setFP<double>(dst, value); }
        } else if constexpr (SrcReg == DEFAULT_EA) {
            value = modify(getFP<double>(src));
            if constexpr (UpdateDst) { setFP<DstReg, double>(value); }
        } else {
            value = modify(getFP<SrcReg, double>());
            if constexpr (UpdateDst) { setFP<DstReg, double>(value); }
        }
    } else {
        uint32_t mode = (opcode >> 3) & 7;
        uint32_t reg = opcode & 7;
        uint32_t format = (opcode2 >> 10) & 7;

        if (!loadFromEA(mode, reg, format, value)) { return false; }
        
        value = modify(value);

        if constexpr (DstReg == DEFAULT_EA) {
            if constexpr (UpdateDst) setFP<double>(dst, value);
        } else {
            if constexpr (UpdateDst) setFP<DstReg, double>(value);
        }
    }

    updateFlagsFPU(value);

    return true;
}

template<bool RegToReg, uint8_t DstReg, uint8_t SrcReg, bool UpdateDst = true, class Fn>
bool DYADIC(uint32_t opcode, uint32_t opcode2, Fn&& modify)
{
    uint8_t src = (SrcReg == DEFAULT_EA) ? (opcode2 >> 10) & 7 : SrcReg;
    uint8_t dst = (DstReg == DEFAULT_EA) ? (opcode2 >> 7) & 7 : DstReg;
    double value;

    if constexpr (RegToReg) {
        if constexpr (DstReg == DEFAULT_EA) {
            value = modify(getFP<double>(src), getFP<double>(dst));
            if constexpr (UpdateDst) { setFP<double>(dst, value); }
        } else if constexpr (SrcReg == DEFAULT_EA) {
            value = modify(getFP<double>(src), getFP<DstReg, double>());
            if constexpr (UpdateDst) { setFP<DstReg, double>(value); }
        } else {
            value = modify(getFP<SrcReg, double>(), getFP<DstReg, double>());
            if constexpr (UpdateDst) { setFP<DstReg, double>(value); }
        }
    } else {
        uint32_t mode = (opcode >> 3) & 7;
        uint32_t reg = opcode & 7;
        uint32_t format = (opcode2 >> 10) & 7;

        if (!loadFromEA(mode, reg, format, value)) { return false; }

        if constexpr (DstReg == DEFAULT_EA) {
            value = modify(value, getFP<double>(dst));
            if constexpr (UpdateDst) { setFP<double>(dst, value); }
        } else {
            value = modify(value, getFP<DstReg, double>());
            if constexpr (UpdateDst) { setFP<DstReg, double>(value); }
        }
    }

    updateFlagsFPU(value);

    return true;
}

/* Fetch source operand of instructions which do not fit into MONADIC and DYADIC */
template<bool RegToReg>
bool loadSource(uint32_t opcode, uint32_t opcode2, double& value)
{
    if constexpr (RegToReg) {
        value = getFP<double>((opcode2 >> 10) & 7);
        return true;
    } else {
        return loadFromEA((opcode >> 3) & 7, opcode & 7, (opcode2 >> 10) & 7, value);
    }
}

/* Dyadic operations */

template<bool RegToReg, uint8_t DstReg = DEFAULT_EA, uint8_t SrcReg = DEFAULT_EA, bool SingleRounding = false>
bool FADD(uint32_t opcode, uint32_t opcode2)
{
    return DYADIC<RegToReg, DstReg, SrcReg>(opcode, opcode2, [](double op1, double op2) -> double { 
        double result = op1 + op2; 
        if constexpr (SingleRounding) { result = roundToSingle(result); }
        return result;
    });
}

template<bool RegToReg>
bool FCMP(uint32_t opcode, uint32_t opcode2)
{
    double value;

    if (!loadSource<RegToReg>(opcode, opcode2, value)) { return false; }

    updateFlagsFPUCompare(getFP<double>((opcode2 >> 7) & 7), value);

    return true;
}

template<bool RegToReg, uint8_t DstReg = DEFAULT_EA, uint8_t SrcReg = DEFAULT_EA, bool SingleRounding = false>
bool FDIV(uint32_t opcode, uint32_t opcode2)
{
    return DYADIC<RegToReg, DstReg, SrcReg>(opcode, opcode2, [](double op1, double op2) -> double { 
        double result = op2 / op1; 
        if constexpr (SingleRounding) { result = roundToSingle(result); }
        return result;
    });
}

template<bool RegToReg, uint8_t DstReg = DEFAULT_EA, uint8_t SrcReg = DEFAULT_EA, bool SingleRounding = false>
bool FSGLDIV(uint32_t opcode, uint32_t opcode2)
{
    return DYADIC<RegToReg, DstReg, SrcReg>(opcode, opcode2, [](double op1, double op2) -> double { 
        double result = op2 / op1; 
        return roundToSingle(result);
    });
}

/*
    Remainder of dst / src with the quotient rounded to the nearest integer (FREM) or towards zero
    (FMOD). Updates quotient byte of FPSR.
*/
template<bool RoundToZero>
double computeRemainder(double src, double dst)
{
    const struct rq result = remquo(dst, src);
    const bool negative = __builtin_signbit(dst) != __builtin_signbit(src);
    uint32_t quotient = __builtin_abs((int32_t)result.quo);
    double rem = result.rem;

    /* If the quotient was rounded up, the remainder has different sign than dst. Step one back then */
    if constexpr (RoundToZero) {
        if ((rem < 0.0 && dst > 0.0) || (rem > 0.0 && dst < 0.0)) {
            rem += __builtin_copysign(src, dst);
            quotient--;
        }
    }

    setQuotient(negative, quotient);

    return rem;
}

template<bool RegToReg, uint8_t DstReg = DEFAULT_EA, uint8_t SrcReg = DEFAULT_EA>
bool FMOD(uint32_t opcode, uint32_t opcode2)
{
    return DYADIC<RegToReg, DstReg, SrcReg>(opcode, opcode2, [](double op1, double op2) -> double { return computeRemainder<true>(op1, op2); });
}

template<bool RegToReg, uint8_t DstReg = DEFAULT_EA, uint8_t SrcReg = DEFAULT_EA, bool SingleRounding = false>
bool FMUL(uint32_t opcode, uint32_t opcode2)
{
    return DYADIC<RegToReg, DstReg, SrcReg>(opcode, opcode2, [](double op1, double op2) -> double { 
        double result = op2 * op1; 
        if constexpr (SingleRounding) { result = roundToSingle(result); }
        return result;
    });
}

template<bool RegToReg, uint8_t DstReg = DEFAULT_EA, uint8_t SrcReg = DEFAULT_EA, bool SingleRounding = false>
bool FSGLMUL(uint32_t opcode, uint32_t opcode2)
{
    return DYADIC<RegToReg, DstReg, SrcReg>(opcode, opcode2, [](double op1, double op2) -> double { 
        double result = op2 * op1; 
        return roundToSingle(result);
    });
}

template<bool RegToReg, uint8_t DstReg = DEFAULT_EA, uint8_t SrcReg = DEFAULT_EA>
bool FREM(uint32_t opcode, uint32_t opcode2)
{
    return DYADIC<RegToReg, DstReg, SrcReg>(opcode, opcode2, [](double op1, double op2) -> double { return computeRemainder<false>(op1, op2); });
}

template<bool RegToReg, uint8_t DstReg = DEFAULT_EA, uint8_t SrcReg = DEFAULT_EA>
bool FSCALE(uint32_t opcode, uint32_t opcode2)
{
    return DYADIC<RegToReg, DstReg, SrcReg>(opcode, opcode2, [](double op1, double op2) -> double {
        /* Infinity is not a valid scale, NaN shall be propagated */
        if (isnan(op1) || __builtin_isinf(op1)) { return op2 + (op1 - op1); }

        /* The scale is truncated. The limit is sufficient to bring any number to infinity or zero */
        return scalbn(op2, op1 > 4096.0 ? 4096 : op1 < -4096.0 ? -4096 : (int)op1);
    });
}

template<bool RegToReg, uint8_t DstReg = DEFAULT_EA, uint8_t SrcReg = DEFAULT_EA, bool SingleRounding = false>
bool FSUB(uint32_t opcode, uint32_t opcode2)
{
    return DYADIC<RegToReg, DstReg, SrcReg>(opcode, opcode2, [](double op1, double op2) -> double { 
        double result = op2 - op1; 
        if constexpr (SingleRounding) { result = roundToSingle(result); }
        return result;
    });
}

/* Monadic operations */

template<bool RegToReg, uint8_t DstReg = DEFAULT_EA, uint8_t SrcReg = DEFAULT_EA, bool SingleRounding = false>
bool FABS(uint32_t opcode, uint32_t opcode2)
{
    return MONADIC<RegToReg, DstReg, SrcReg>(opcode, opcode2, [](double value) -> double { 
        if constexpr (SingleRounding) { return roundToSingle(fabs(value)); }
        else { return fabs(value); }
    });
}

template<bool RegToReg, uint8_t DstReg = DEFAULT_EA, uint8_t SrcReg = DEFAULT_EA>
bool FACOS(uint32_t opcode, uint32_t opcode2)
{
    return MONADIC<RegToReg, DstReg, SrcReg>(opcode, opcode2, [](double value) -> double { return acos(value); });
}

template<bool RegToReg, uint8_t DstReg = DEFAULT_EA, uint8_t SrcReg = DEFAULT_EA>
bool FASIN(uint32_t opcode, uint32_t opcode2)
{
    return MONADIC<RegToReg, DstReg, SrcReg>(opcode, opcode2, [](double value) -> double { return asin(value); });
}

template<bool RegToReg, uint8_t DstReg = DEFAULT_EA, uint8_t SrcReg = DEFAULT_EA>
bool FATAN(uint32_t opcode, uint32_t opcode2)
{
    return MONADIC<RegToReg, DstReg, SrcReg>(opcode, opcode2, [](double value) -> double { return atan(value); });
}

template<bool RegToReg, uint8_t DstReg = DEFAULT_EA, uint8_t SrcReg = DEFAULT_EA>
bool FATANH(uint32_t opcode, uint32_t opcode2)
{
    return MONADIC<RegToReg, DstReg, SrcReg>(opcode, opcode2, [](double value) -> double { return atanh(value); });
}

template<bool RegToReg, uint8_t DstReg = DEFAULT_EA, uint8_t SrcReg = DEFAULT_EA>
bool FCOS(uint32_t opcode, uint32_t opcode2)
{
    return MONADIC<RegToReg, DstReg, SrcReg>(opcode, opcode2, [](double value) -> double { return cos(value); });
}

template<bool RegToReg, uint8_t DstReg = DEFAULT_EA, uint8_t SrcReg = DEFAULT_EA>
bool FCOSH(uint32_t opcode, uint32_t opcode2)
{
    return MONADIC<RegToReg, DstReg, SrcReg>(opcode, opcode2, [](double value) -> double { return cosh(value); });
}

template<bool RegToReg, uint8_t DstReg = DEFAULT_EA, uint8_t SrcReg = DEFAULT_EA>
bool FETOX(uint32_t opcode, uint32_t opcode2)
{
    return MONADIC<RegToReg, DstReg, SrcReg>(opcode, opcode2, [](double value) -> double { return exp(value); });
}

template<bool RegToReg, uint8_t DstReg = DEFAULT_EA, uint8_t SrcReg = DEFAULT_EA>
bool FETOXM1(uint32_t opcode, uint32_t opcode2)
{
    return MONADIC<RegToReg, DstReg, SrcReg>(opcode, opcode2, [](double value) -> double { return expm1(value); });
}

/* Split non-zero, finite value into unbiased exponent and mantissa in range 1.0 <= |mantissa| < 2.0 */
static void splitFP(double value, int& exponent, double& mantissa)
{
    uint64_t bits = std::bit_cast<uint64_t>(value);
    uint64_t fraction = bits & 0x000fffffffffffffULL;

    exponent = (bits >> 52) & 0x7ff;

    /* Denormals of double precision are regular numbers in extended precision, normalize them */
    if (exponent == 0) {
        const int shift = std::countl_zero(fraction) - 11;
        fraction = (fraction << shift) & 0x000fffffffffffffULL;
        exponent = 1 - shift;
    }

    exponent -= 1023;
    mantissa = std::bit_cast<double>((bits & 0x8000000000000000ULL) | 0x3ff0000000000000ULL | fraction);
}

template<bool RegToReg, uint8_t DstReg = DEFAULT_EA, uint8_t SrcReg = DEFAULT_EA>
bool FGETEXP(uint32_t opcode, uint32_t opcode2)
{
    return MONADIC<RegToReg, DstReg, SrcReg>(opcode, opcode2, [](double value) -> double {
        int exponent;
        double mantissa;

        /* Preserve signed zero and quiet signalling NaNs as the JIT does. */
        if (value == 0.0) { return value; }
        if (!__builtin_isfinite(value)) { return value - value; }

        splitFP(value, exponent, mantissa);
        return exponent;
    });
}

template<bool RegToReg, uint8_t DstReg = DEFAULT_EA, uint8_t SrcReg = DEFAULT_EA>
bool FGETMAN(uint32_t opcode, uint32_t opcode2)
{
    return MONADIC<RegToReg, DstReg, SrcReg>(opcode, opcode2, [](double value) -> double {
        int exponent;
        double mantissa;

        /* Preserve signed zero and quiet signalling NaNs as the JIT does. */
        if (value == 0.0) { return value; }
        if (!__builtin_isfinite(value)) { return value - value; }

        splitFP(value, exponent, mantissa);
        return mantissa;
    });
}

template<bool RegToReg, uint8_t DstReg = DEFAULT_EA, uint8_t SrcReg = DEFAULT_EA>
bool FINT(uint32_t opcode, uint32_t opcode2)
{
    return MONADIC<RegToReg, DstReg, SrcReg>(opcode, opcode2, [](double value) -> double { return roundToInt(value); });
}

template<bool RegToReg, uint8_t DstReg = DEFAULT_EA, uint8_t SrcReg = DEFAULT_EA>
bool FINTRZ(uint32_t opcode, uint32_t opcode2)
{
    return MONADIC<RegToReg, DstReg, SrcReg>(opcode, opcode2, [](double value) -> double { return roundToIntZero(value); });
}

template<bool RegToReg, uint8_t DstReg = DEFAULT_EA, uint8_t SrcReg = DEFAULT_EA>
bool FLOG10(uint32_t opcode, uint32_t opcode2)
{
    return MONADIC<RegToReg, DstReg, SrcReg>(opcode, opcode2, [](double value) -> double { return log10(value); });
}

template<bool RegToReg, uint8_t DstReg = DEFAULT_EA, uint8_t SrcReg = DEFAULT_EA>
bool FLOG2(uint32_t opcode, uint32_t opcode2)
{
    return MONADIC<RegToReg, DstReg, SrcReg>(opcode, opcode2, [](double value) -> double { return log2(value); });
}

template<bool RegToReg, uint8_t DstReg = DEFAULT_EA, uint8_t SrcReg = DEFAULT_EA>
bool FLOGN(uint32_t opcode, uint32_t opcode2)
{
    return MONADIC<RegToReg, DstReg, SrcReg>(opcode, opcode2, [](double value) -> double { return log(value); });
}

template<bool RegToReg, uint8_t DstReg = DEFAULT_EA, uint8_t SrcReg = DEFAULT_EA>
bool FLOGNP1(uint32_t opcode, uint32_t opcode2)
{
    return MONADIC<RegToReg, DstReg, SrcReg>(opcode, opcode2, [](double value) -> double { return log1p(value); });
}

template<bool RegToReg, uint8_t DstReg = DEFAULT_EA, uint8_t SrcReg = DEFAULT_EA, bool SingleRounding = false>
bool FMOVE(uint32_t opcode, uint32_t opcode2)
{
    return MONADIC<RegToReg, DstReg, SrcReg>(opcode, opcode2, [](double value) -> double { 
        if constexpr (SingleRounding) { return roundToSingle(value); }
        else { return value; }
    });
}

template<bool RegToReg, uint8_t DstReg = DEFAULT_EA, uint8_t SrcReg = DEFAULT_EA, bool SingleRounding = false>
bool FNEG(uint32_t opcode, uint32_t opcode2)
{
    return MONADIC<RegToReg, DstReg, SrcReg>(opcode, opcode2, [](double value) -> double { 
        if constexpr (SingleRounding) { return roundToSingle(-value); }
        else { return -value; }
    });
}

template<bool RegToReg, uint8_t DstReg = DEFAULT_EA, uint8_t SrcReg = DEFAULT_EA>
bool FSIN(uint32_t opcode, uint32_t opcode2)
{
    return MONADIC<RegToReg, DstReg, SrcReg>(opcode, opcode2, [](double value) -> double { return sin(value); });
}

template<bool RegToReg>
bool FSINCOS(uint32_t opcode, uint32_t opcode2)
{
    double value;

    if (!loadSource<RegToReg>(opcode, opcode2, value)) { return false; }

    const struct double2 result = sincos(value);

    /* If both destinations are the same register, sine is the one which stays there */
    setFP<double>(opcode2 & 7, result.d[1]);
    setFP<double>((opcode2 >> 7) & 7, result.d[0]);

    updateFlagsFPU(result.d[0]);

    return true;
}

template<bool RegToReg, uint8_t DstReg = DEFAULT_EA, uint8_t SrcReg = DEFAULT_EA>
bool FSINH(uint32_t opcode, uint32_t opcode2)
{
    return MONADIC<RegToReg, DstReg, SrcReg>(opcode, opcode2, [](double value) -> double { return sinh(value); });
}

template<bool RegToReg, uint8_t DstReg = DEFAULT_EA, uint8_t SrcReg = DEFAULT_EA, bool SingleRounding = false>
bool FSQRT(uint32_t opcode, uint32_t opcode2)
{
    return MONADIC<RegToReg, DstReg, SrcReg>(opcode, opcode2, [](double value) -> double { 
        if constexpr (SingleRounding) { return roundToSingle(sqrt(value)); }
        else { return sqrt(value); }
    });
}

template<bool RegToReg, uint8_t DstReg = DEFAULT_EA, uint8_t SrcReg = DEFAULT_EA>
bool FTAN(uint32_t opcode, uint32_t opcode2)
{
    return MONADIC<RegToReg, DstReg, SrcReg>(opcode, opcode2, [](double value) -> double { return tan(value); });
}

template<bool RegToReg, uint8_t DstReg = DEFAULT_EA, uint8_t SrcReg = DEFAULT_EA>
bool FTANH(uint32_t opcode, uint32_t opcode2)
{
    return MONADIC<RegToReg, DstReg, SrcReg>(opcode, opcode2, [](double value) -> double { return tanh(value); });
}

template<bool RegToReg, uint8_t DstReg = DEFAULT_EA, uint8_t SrcReg = DEFAULT_EA>
bool FTENTOX(uint32_t opcode, uint32_t opcode2)
{
    return MONADIC<RegToReg, DstReg, SrcReg>(opcode, opcode2, [](double value) -> double { return exp10(value); });
}

template<bool RegToReg, uint8_t DstReg = DEFAULT_EA, uint8_t SrcReg = DEFAULT_EA>
bool FTST(uint32_t opcode, uint32_t opcode2)
{
    return MONADIC<RegToReg, DstReg, SrcReg, false>(opcode, opcode2, [](double value) -> double { return value; });
}

template<bool RegToReg, uint8_t DstReg = DEFAULT_EA, uint8_t SrcReg = DEFAULT_EA>
bool FTWOTOX(uint32_t opcode, uint32_t opcode2)
{
    return MONADIC<RegToReg, DstReg, SrcReg>(opcode, opcode2, [](double value) -> double { return exp2(value); });
}

bool FMOVECR(uint8_t ry, uint8_t extension)
{
    setFP<double>(ry, FPUConstants[extension]);
    updateFlagsFPU(FPUConstants[extension]);

    return true;
}

bool FMOVEM_to_EA(uint32_t opcode, uint32_t opcode2)
{
    uint8_t reglist = opcode2 & 0xff;
    uint8_t mode = (opcode >> 3) & 7;
    uint8_t reg = opcode & 7;
    bool postinc_mode = (opcode2 & (1 << 12)) != 0;
    uint32_t addr;
    union {
        uint64_t u64;
        double d;
    } f64;

    /* Dn, An, (An)+ not supported */
    if (mode < 2 || mode == 3) {
        return false;
    }
    
    /* PC-Relative not supported */
    if (mode == 7 && reg > 1) {
        return false;
    }

    /* Dynamic register list? Get registers from integer reg */
    if ((opcode2 & (1 << 11)) != 0) {
        reglist = getD<uint8_t>((reglist >> 4) & 7);
    }
    
    /* Predecrement mode is different as we need to update the address */
    if (mode == 4) {
        addr = getA<uint32_t>(reg);

        if (postinc_mode) {
            if (reglist & 0b10000000) { addr -= 12; f64.d = FP0; Store96bit(f64.u64, addr); }
            if (reglist & 0b01000000) { addr -= 12; f64.d = FP1; Store96bit(f64.u64, addr); }
            if (reglist & 0b00100000) { addr -= 12; f64.d = FP2; Store96bit(f64.u64, addr); }
            if (reglist & 0b00010000) { addr -= 12; f64.d = FP3; Store96bit(f64.u64, addr); }
            if (reglist & 0b00001000) { addr -= 12; f64.d = FP4; Store96bit(f64.u64, addr); }
            if (reglist & 0b00000100) { addr -= 12; f64.d = FP5; Store96bit(f64.u64, addr); }
            if (reglist & 0b00000010) { addr -= 12; f64.d = FP6; Store96bit(f64.u64, addr); }
            if (reglist & 0b00000001) { addr -= 12; f64.d = FP7; Store96bit(f64.u64, addr); }
        } else {
            if (reglist & 0b10000000) { addr -= 12; f64.d = FP7; Store96bit(f64.u64, addr); }
            if (reglist & 0b01000000) { addr -= 12; f64.d = FP6; Store96bit(f64.u64, addr); }
            if (reglist & 0b00100000) { addr -= 12; f64.d = FP5; Store96bit(f64.u64, addr); }
            if (reglist & 0b00010000) { addr -= 12; f64.d = FP4; Store96bit(f64.u64, addr); }
            if (reglist & 0b00001000) { addr -= 12; f64.d = FP3; Store96bit(f64.u64, addr); }
            if (reglist & 0b00000100) { addr -= 12; f64.d = FP2; Store96bit(f64.u64, addr); }
            if (reglist & 0b00000010) { addr -= 12; f64.d = FP1; Store96bit(f64.u64, addr); }
            if (reglist & 0b00000001) { addr -= 12; f64.d = FP0; Store96bit(f64.u64, addr); }
        }

        setA<uint32_t>(reg, addr);
    } else {
        addr = getEA<void>(mode, reg);
        if (postinc_mode) {
            if (reglist & 0b10000000) { f64.d = FP0; Store96bit(f64.u64, addr); addr += 12; }
            if (reglist & 0b01000000) { f64.d = FP1; Store96bit(f64.u64, addr); addr += 12; }
            if (reglist & 0b00100000) { f64.d = FP2; Store96bit(f64.u64, addr); addr += 12; }
            if (reglist & 0b00010000) { f64.d = FP3; Store96bit(f64.u64, addr); addr += 12; }
            if (reglist & 0b00001000) { f64.d = FP4; Store96bit(f64.u64, addr); addr += 12; }
            if (reglist & 0b00000100) { f64.d = FP5; Store96bit(f64.u64, addr); addr += 12; }
            if (reglist & 0b00000010) { f64.d = FP6; Store96bit(f64.u64, addr); addr += 12; }
            if (reglist & 0b00000001) { f64.d = FP7; Store96bit(f64.u64, addr); addr += 12; }
        } else {
            if (reglist & 0b10000000) { f64.d = FP7; Store96bit(f64.u64, addr); addr += 12; }
            if (reglist & 0b01000000) { f64.d = FP6; Store96bit(f64.u64, addr); addr += 12; }
            if (reglist & 0b00100000) { f64.d = FP5; Store96bit(f64.u64, addr); addr += 12; }
            if (reglist & 0b00010000) { f64.d = FP4; Store96bit(f64.u64, addr); addr += 12; }
            if (reglist & 0b00001000) { f64.d = FP3; Store96bit(f64.u64, addr); addr += 12; }
            if (reglist & 0b00000100) { f64.d = FP2; Store96bit(f64.u64, addr); addr += 12; }
            if (reglist & 0b00000010) { f64.d = FP1; Store96bit(f64.u64, addr); addr += 12; }
            if (reglist & 0b00000001) { f64.d = FP0; Store96bit(f64.u64, addr); addr += 12; }
        }
    }

    return true;
}

bool FMOVEM_from_EA(uint32_t opcode, uint32_t opcode2)
{
    uint8_t reglist = opcode2 & 0xff;
    uint8_t mode = (opcode >> 3) & 7;
    uint8_t reg = opcode & 7;
    bool postinc_mode = (opcode2 & (1 << 12)) != 0;
    uint32_t addr;
    union {
        uint64_t u64;
        double d;
    } f64;

    /* Dn, An, -(An) not supported */
    if (mode < 2 || mode == 4) {
        return false;
    }
    
    /* Immediate not supported */
    if (mode == 7 && reg > 3) {
        return false;
    }

    /* Dynamic register list? Get registers from integer reg */
    if ((opcode2 & (1 << 11)) != 0) {
        reglist = getD<uint8_t>((reglist >> 4) & 7);
    }
    
    addr = getEA<void>(mode, reg);

    if (postinc_mode) {
        if (reglist & 0b10000000) { f64.u64 = Load96bit(0, addr); FP0 = f64.d; addr += 12; }
        if (reglist & 0b01000000) { f64.u64 = Load96bit(0, addr); FP1 = f64.d; addr += 12; }
        if (reglist & 0b00100000) { f64.u64 = Load96bit(0, addr); FP2 = f64.d; addr += 12; }
        if (reglist & 0b00010000) { f64.u64 = Load96bit(0, addr); FP3 = f64.d; addr += 12; }
        if (reglist & 0b00001000) { f64.u64 = Load96bit(0, addr); FP4 = f64.d; addr += 12; }
        if (reglist & 0b00000100) { f64.u64 = Load96bit(0, addr); FP5 = f64.d; addr += 12; }
        if (reglist & 0b00000010) { f64.u64 = Load96bit(0, addr); FP6 = f64.d; addr += 12; }
        if (reglist & 0b00000001) { f64.u64 = Load96bit(0, addr); FP7 = f64.d; addr += 12; }
    } else {
        if (reglist & 0b10000000) { f64.u64 = Load96bit(0, addr); FP7 = f64.d; addr += 12; }
        if (reglist & 0b01000000) { f64.u64 = Load96bit(0, addr); FP6 = f64.d; addr += 12; }
        if (reglist & 0b00100000) { f64.u64 = Load96bit(0, addr); FP5 = f64.d; addr += 12; }
        if (reglist & 0b00010000) { f64.u64 = Load96bit(0, addr); FP4 = f64.d; addr += 12; }
        if (reglist & 0b00001000) { f64.u64 = Load96bit(0, addr); FP3 = f64.d; addr += 12; }
        if (reglist & 0b00000100) { f64.u64 = Load96bit(0, addr); FP2 = f64.d; addr += 12; }
        if (reglist & 0b00000010) { f64.u64 = Load96bit(0, addr); FP1 = f64.d; addr += 12; }
        if (reglist & 0b00000001) { f64.u64 = Load96bit(0, addr); FP0 = f64.d; addr += 12; }
    }
    
    /* Postincrement mode: update the address */
    if (mode == 3) {
        setA<uint32_t>(reg, addr);
    }

    return true;
}

bool FMOVE_Sys_to_EA(uint32_t opcode, uint32_t opcode2)
{
    uint8_t reglist = (opcode2 >> 10) & 7;
    uint8_t mode = (opcode >> 3) & 7;
    uint8_t reg = opcode & 7;
    bool handled = true;

    if (reglist == 0) { return false; }

    /* Dn mode allows moving only one system register to Dn */
    if (mode == 0) {
        switch (reglist) {
            case 4: setD<uint32_t>(reg, FPCR); break;
            case 2: setD<uint32_t>(reg, FPSR); break;
            case 1: setD<uint32_t>(reg, FPIAR); break;
            default: handled = false;
        }
    } else if (mode == 1) {
        if (reglist == 1) setA<uint32_t>(reg, FPIAR);
        else handled = false;
    } else {
        uint32_t size = 0;
        uint32_t addr = 0;

        if (reglist & 1) size += 4;
        if (reglist & 2) size += 4;
        if (reglist & 4) size += 4;

        switch (size) {
            case 4: addr = getEA<uint32_t>(mode, reg); break;
            case 8: addr = getEA<uint32_t[2]>(mode, reg); break;
            case 12: addr = getEA<uint32_t[3]>(mode, reg); break;
        }

        if (reglist & 4) { *(uint32_t*)(uintptr_t)addr = FPCR; addr += 4; }
        if (reglist & 2) { *(uint32_t*)(uintptr_t)addr = FPSR; addr += 4; }
        if (reglist & 1) { *(uint32_t*)(uintptr_t)addr = FPIAR; addr += 4; }
    }

    return handled;
}

bool FMOVE_EA_to_Sys(uint32_t opcode, uint32_t opcode2)
{
    uint8_t reglist = (opcode2 >> 10) & 7;
    uint8_t mode = (opcode >> 3) & 7;
    uint8_t reg = opcode & 7;
    bool handled = true;

    if (reglist == 0) { return false; }

    /* Dn mode allows moving only one system register to Dn */
    if (mode == 0) {
        switch (reglist) {
            case 4: FPCR = getD<uint32_t>(reg); break;
            case 2: FPSR = getD<uint32_t>(reg); break;
            case 1: FPIAR = getD<uint32_t>(reg); break;
            default: handled = false;
        }
    } else if (mode == 1) {
        if (reglist == 1) FPIAR = getA<uint32_t>(reg);
        else handled = false;
    } else {
        uint32_t size = 0;
        uint32_t addr = 0;

        if (reglist & 1) size += 4;
        if (reglist & 2) size += 4;
        if (reglist & 4) size += 4;

        switch (size) {
            case 4: addr = getEA<uint32_t>(mode, reg); break;
            case 8: addr = getEA<uint32_t[2]>(mode, reg); break;
            case 12: addr = getEA<uint32_t[3]>(mode, reg); break;
        }

        if (reglist & 4) { FPCR = *(uint32_t*)(uintptr_t)addr; addr += 4; }
        if (reglist & 2) { FPSR = *(uint32_t*)(uintptr_t)addr; addr += 4; }
        if (reglist & 1) { FPIAR = *(uint32_t*)(uintptr_t)addr; addr += 4; }
    }

    /* If instruction was handled and FPCR was updated, set ARM fpcr to adjust rounding */
    if (handled && (reglist & 4)) {
        uint64_t arm_fpcr;
        uint32_t fpcr = (FPCR >> 4) & 3; /* Extract rounding bits from m68k FPCR */

        asm volatile("mrs %0, FPCR":"=r"(arm_fpcr));

        /* Invert bits accordingly */
        fpcr = (-fpcr + 4) & 3;

        /* Insert to ARM fpcr and update it*/
        arm_fpcr = (arm_fpcr & ~(3 << 22)) | fpcr << 22;

        asm volatile("msr FPCR, %0"::"r"(arm_fpcr));
    }

    return handled;
}

bool FMOVE_to_EA(uint32_t opcode, uint32_t opcode2)
{
    uint8_t mode = (opcode >> 3) & 7;
    uint8_t reg = opcode & 7;
    uint8_t format = (opcode2 >> 10) & 7;
    int k;
    packed_t packed;
    union {
        uint64_t u64;
        double d;
    } f64;
    union {
        uint32_t u32;
        float f;
    } f32;

    double value = getFP<double>((opcode2 >> 7) & 7);

    if (mode == 1) { return false; }

    if (mode == 0 && (format == 0 || format == 1 || format == 4 || format == 6)) {
        switch (format) {
            case 0: setD<int32_t>(reg, convertToInt<int32_t>(value)); break;
            case 1: f32.f = value; setD<uint32_t>(reg, f32.u32); break;
            case 4: setD<int16_t>(reg, convertToInt<int16_t>(value)); break;
            case 6: setD<int8_t>(reg, convertToInt<int8_t>(value)); break;
        }
        return true;
    } else {
        if (mode < 2) { return false; }

        switch (format) {
            case 0: 
                *(int32_t*)(uintptr_t)getEA<uint32_t>(mode, reg) = convertToInt<int32_t>(value); 
                break;
            case 1: 
                *(float*)(uintptr_t)getEA<float>(mode, reg) = (float)value;
                break;
            case 2: 
                f64.d = value;
                Store96bit(f64.u64, getEA<uint32_t[3]>(mode, reg));
                break;
            case 3:
                k = opcode2 & 0x7f;
                safeCall([&]() { packed = DoubleToPacked(value, k); });
                *(packed_t*)(uintptr_t)getEA<uint32_t[3]>(mode, reg) = packed;
                break;
            case 4: 
                *(int16_t*)(uintptr_t)getEA<uint16_t>(mode, reg) = convertToInt<int16_t>(value);
                break;
            case 5: 
                *(double*)(uintptr_t)getEA<double>(mode, reg) = value;
                break;
            case 6:
                *(int8_t*)(uintptr_t)getEA<uint8_t>(mode, reg) = convertToInt<int8_t>(value); 
                break;
            case 7: 
                k = getD<uint8_t>((opcode2 >> 4) & 7); 
                safeCall([&]() { packed = DoubleToPacked(value, k); });
                *(packed_t*)(uintptr_t)getEA<uint32_t[3]>(mode, reg) = packed;
                break;
        }
    }

    return true;
}

template<bool RegToReg>
static consteval std::array<INTERPRET_FPU_Function, 128> buildExtensionFieldService()
{
    std::array<INTERPRET_FPU_Function, 128> table{};

    for (int i = 0; i < 128; ++i) {
        table[i] = ILLEGAL_LINE_F;
    }

    table[0x00] = FMOVE<RegToReg>;
    table[0x01] = FINT<RegToReg>;
    table[0x02] = FSINH<RegToReg>;
    table[0x03] = FINTRZ<RegToReg>;
    table[0x04] = FSQRT<RegToReg>;
    table[0x41] = FSQRT<RegToReg, DEFAULT_EA, DEFAULT_EA, true>;  // FSSQRT
    table[0x45] = FSQRT<RegToReg>;  // FDSQRT
    table[0x06] = FLOGNP1<RegToReg>;
    table[0x08] = FETOXM1<RegToReg>;
    table[0x09] = FTANH<RegToReg>;
    table[0x0A] = FATAN<RegToReg>;
    table[0x0C] = FASIN<RegToReg>;
    table[0x0D] = FATANH<RegToReg>;
    table[0x0E] = FSIN<RegToReg>;
    table[0x0F] = FTAN<RegToReg>;
    table[0x10] = FETOX<RegToReg>;
    table[0x11] = FTWOTOX<RegToReg>;
    table[0x12] = FTENTOX<RegToReg>;
    table[0x14] = FLOGN<RegToReg>;
    table[0x15] = FLOG10<RegToReg>;
    table[0x16] = FLOG2<RegToReg>;
    table[0x18] = FABS<RegToReg>;
    table[0x58] = FABS<RegToReg, DEFAULT_EA, DEFAULT_EA, true>;   // FSABS
    table[0x5C] = FABS<RegToReg>;   // FDABS
    table[0x19] = FCOSH<RegToReg>;
    table[0x1A] = FNEG<RegToReg>;
    table[0x5A] = FNEG<RegToReg, DEFAULT_EA, DEFAULT_EA, true>;   // FSNEG
    table[0x5E] = FNEG<RegToReg>;   // FDNEG
    table[0x1C] = FACOS<RegToReg>;
    table[0x1D] = FCOS<RegToReg>;
    table[0x1E] = FGETEXP<RegToReg>;
    table[0x1F] = FGETMAN<RegToReg>;
    table[0x20] = FDIV<RegToReg>;
    table[0x60] = FDIV<RegToReg, DEFAULT_EA, DEFAULT_EA, true>;   // FSDIV
    table[0x64] = FDIV<RegToReg>;   // FDDIV
    table[0x21] = FMOD<RegToReg>;
    table[0x22] = FADD<RegToReg>;
    table[0x62] = FADD<RegToReg, DEFAULT_EA, DEFAULT_EA, true>;   // FSADD
    table[0x66] = FADD<RegToReg>;   // FDADD
    table[0x23] = FMUL<RegToReg>;
    table[0x63] = FMUL<RegToReg, DEFAULT_EA, DEFAULT_EA, true>;   // FSMUL
    table[0x67] = FMUL<RegToReg>;   // FDMUL
    table[0x24] = FSGLDIV<RegToReg>;
    table[0x25] = FREM<RegToReg>;
    table[0x26] = FSCALE<RegToReg>;
    table[0x27] = FSGLMUL<RegToReg>;
    table[0x28] = FSUB<RegToReg>;
    table[0x68] = FSUB<RegToReg, DEFAULT_EA, DEFAULT_EA, true>;   // FSSUB
    table[0x6c] = FSUB<RegToReg>;   // FDSUB
    for (int i = 0x30; i <= 0x37; ++i) {
        table[i] = FSINCOS<RegToReg>;
    }
    table[0x38] = FCMP<RegToReg>;
    table[0x3A] = FTST<RegToReg>;
    table[0x40] = FMOVE<RegToReg, DEFAULT_EA, DEFAULT_EA, true>; // FSMOVE
    table[0x44] = FMOVE<RegToReg>; // FDMOVE

    return table;
}

static constexpr auto ExtensionFieldService_RegToReg = buildExtensionFieldService<true>();
static constexpr auto ExtensionFieldService_EaToReg = buildExtensionFieldService<false>();

void handleGeneralType(uint32_t opcode)
{
    uint32_t opcode2 = fetchPC<uint16_t>(2);
    uint8_t opclass = (opcode2 >> 13) & 7;
    uint8_t rx = (opcode2 >> 10) & 7;
    uint8_t ry = (opcode2 >> 7) & 7;
    uint8_t extension = opcode2 & 0x7f;
    bool handled = false;

    advancePC(4);

    if ((opclass == 0) && ((opcode & 0x3f) == 0)) {
        handled = ExtensionFieldService_RegToReg[extension](opcode, opcode2);
    }
    else if ((opclass == 2) && (rx != 7)) {
        handled = ExtensionFieldService_EaToReg[extension](opcode, opcode2);
    }
    else if ((opclass == 2) && (rx == 7) && ((opcode & 0x3f) == 0)) {
        handled = FMOVECR(ry, extension);
    }
    else if ((opclass == 3)) {
        handled = FMOVE_to_EA(opcode, opcode2);
    }
    else if ((opclass == 4) && (ry == 0) && (extension == 0)) {
        handled = FMOVE_EA_to_Sys(opcode, opcode2);
    }
    else if ((opclass == 5) && (ry == 0) && (extension == 0)) {
        handled = FMOVE_Sys_to_EA(opcode, opcode2);
    }
    else if ((opclass == 6) && ((ry & 6) == 0)) {
        handled = FMOVEM_from_EA(opcode, opcode2);
        if (handled) globals.trace_branch_flag = true;
    }
    else if ((opclass == 7) && ((ry & 6) == 0)) {
        handled = FMOVEM_to_EA(opcode, opcode2);
        if (handled) globals.trace_branch_flag = true;
    }

    if (!handled) {
        ILLEGAL_LINE_F(opcode, opcode2);
    }
}

void FDBcc(uint32_t opcode)
{
    uint32_t predicate = fetchPC<uint16_t>(2) & 0x1f;
    uint32_t pc_continue = getPC<uint32_t>(6);
    uint32_t pc_loop = getPC<uint32_t>(4) + fetchPC<int16_t>(4);

    if (evalCondFPU(predicate)) {
        setPC(pc_continue);
    } else {
        const int reg = opcode & 7;
        int16_t cnt = getD<int16_t>(reg) - 1;
        setD<int16_t>(reg, cnt);
        if (unlikely(cnt == -1)) {
            setPC(pc_continue);
        } else {
            setPC(pc_loop);
        }
    }

    globals.trace_branch_flag = true;
    commitPC();
}

void FScc(uint32_t opcode)
{
    uint32_t predicate = fetchPC<uint16_t>(2) & 0x1f;

    advancePC(4);
    commitPC();

    if (evalCondFPU(predicate)) {
        storeToEA<uint8_t>((opcode >> 3) & 7, opcode & 7, 0xff);
    } else {
        storeToEA<uint8_t>((opcode >> 3) & 7, opcode & 7, 0);
    }
}

void FTRAPcc(uint32_t opcode)
{
    uint32_t predicate = fetchPC<uint16_t>(2) & 0x1f;
    uint32_t orig_PC = getPC();

    switch (opcode & 7) {
        case 2: advancePC(6); break;
        case 3: advancePC(8); break;
        case 4: advancePC(4); break;
        default: __builtin_unreachable();
    }
    
    commitPC();

    if (evalCondFPU(predicate)) {
        raiseException(VECTOR_TRAPcc, ExceptionFrameFormat::FORMAT_2, orig_PC, 0);
    }
}

/* PFLUSH in all variants is ignored as long as the MMU is not active */
void PFLUSH([[maybe_unused]] uint32_t opcode)
{
    /* PFLUSH requires supervisor rights */
    if (SR & SR_S) {
#if EMU68_MMU_INTERPRETER
        mmu040_pflush(opcode, getA<uint32_t>(opcode & 7));
#endif
        advancePC(2);
        globals.trace_branch_flag = true;
    } else {
        raiseException(VECTOR_PRIVILEGE_VIOLATION, ExceptionFrameFormat::FORMAT_0, 0, 0);
    }
}

/* PTEST in all variants is ignored as long as the MMU is not active */
void PTEST([[maybe_unused]] uint32_t opcode)
{
    /* PTEST requires supervisor rights */
    if (SR & SR_S) {
#if EMU68_MMU_INTERPRETER
        const uint32_t addr = getA<uint32_t>(opcode & 7);
        const uint32_t fc = __m68k_state->DFC;

        mmu040_shadow_flush_page(addr, (fc & 4) != 0);
        mmu040_ptest(addr, fc, (opcode & 0x20) == 0);
#endif
        advancePC(2);
        globals.trace_branch_flag = true;
    } else {
        raiseException(VECTOR_PRIVILEGE_VIOLATION, ExceptionFrameFormat::FORMAT_0, 0, 0);
    }
}

enum class CacheOp { IVAC, CVAC, CIVAC };

/*
    Data cache maintenance of one line. CINV and CPUSH use physical addresses, the range operation
    of Emu68 uses logical ones.
*/
template<CacheOp Op>
[[gnu::always_inline]] inline void cacheLineOp(uint32_t address, [[maybe_unused]] bool logical = false)
{
#if EMU68_MMU_INTERPRETER
    struct m68k_target target;

    if (logical) {
        mmu040_xlat_t x = mmu040_translate(address, MMU040_PROBE | MMU040_SUPER);
        if (x.result != MMU040_OK) return;
        address = x.phys;
    }

    m68k_phys_resolve(address, &target);
    if (target.desc == 0) return;

    const uint64_t ptr = M68K_PHYS_WINDOW + address;
#else
    const uint64_t ptr = address;
#endif

    if constexpr (Op == CacheOp::IVAC) {
        asm volatile("dc ivac, %0"::"r"(ptr));
    } else if constexpr (Op == CacheOp::CVAC) {
        asm volatile("dc cvac, %0"::"r"(ptr));
    } else {
        asm volatile("dc civac, %0"::"r"(ptr));
    }
}

/* CINV - cache invalidate */
void CINV(uint32_t opcode)
{
    /* CINV requires supervisor rights, unless cache maintenance is allowed in user mode */
    if ((SR & SR_S) || globals.user_cache_ops) {
        const bool data_cache = (opcode & (1 << 6)) != 0;
        const bool insn_cache = (opcode & (1 << 7)) != 0;
        const int scope = (opcode >> 3) & 3;

        if (scope == 0) {
            raiseException(VECTOR_PRIVILEGE_VIOLATION, ExceptionFrameFormat::FORMAT_0, 0, 0);
        } else {
            advancePC(2);
            globals.trace_branch_flag = true;

            if (data_cache) {
                uint32_t tmp;

                switch (scope) {
                    case 1: // Line
                        tmp = getA<uint32_t>(opcode & 7);
                        tmp &= ~((1 << globals.dcache_mask_bits) - 1);
                        cacheLineOp<CacheOp::IVAC>(tmp);
                        asm volatile("dsb sy");
                        break;
                    case 2: // Page
                        tmp = getA<uint32_t>(opcode & 7);
                        tmp = tmp & ~4095;
                        for (int i=0; i < (1 << (12 - globals.dcache_mask_bits)); i++) {
                            cacheLineOp<CacheOp::IVAC>(tmp);
                            tmp += 1 << globals.dcache_mask_bits;
                        }
                        asm volatile("dsb sy");
                        break;
                    case 3: // All
#if EMU68_MMU_INTERPRETER
                        /* Without a write back also dirty lines of Emu68 would be lost, shadow tables among them */
                        clear_entire_dcache();
#else
                        invalidate_entire_dcache();
#endif
                        break;
                }
            }

            if (insn_cache) {
#if EMU68_MMU_INTERPRETER
                const uint32_t addr = getA<uint32_t>(opcode & 7);

                /* Software cache is used for code in the lowest 16MB only */
                if (scope == 3 || addr < 0x01000000) {
                    safeCall([]() { cache_invalidate_all(ICACHE); });
                }
                mmu040_code_changed(scope, addr);
#else
                cache_invalidate_all(ICACHE);
                LRU_InvalidateAll();
                __m68k_state->JIT_EPOCH = JIT_EPOCH_NEXT_UNITS(__m68k_state->JIT_EPOCH);
#endif
            }
        }
    } else {
        raiseException(VECTOR_PRIVILEGE_VIOLATION, ExceptionFrameFormat::FORMAT_0, 0, 0);
    }
}

/* CPUSH - cache flush and invalidate */
void CPUSH(uint32_t opcode)
{
    /* CPUSH requires supervisor rights, unless cache maintenance is allowed in user mode */
    if ((SR & SR_S) || globals.user_cache_ops) {
        const bool data_cache = (opcode & (1 << 6)) != 0;
        const bool insn_cache = (opcode & (1 << 7)) != 0;
        const int scope = (opcode >> 3) & 3;

        if (scope == 0) {
            raiseException(VECTOR_PRIVILEGE_VIOLATION, ExceptionFrameFormat::FORMAT_0, 0, 0);
        } else {
            advancePC(2);
            globals.trace_branch_flag = true;

            if (data_cache) {
                uint32_t tmp;

                switch (scope) {
                    case 1: // Line
                        tmp = getA<uint32_t>(opcode & 7);
                        tmp &= ~((1 << globals.dcache_mask_bits) - 1);
                        cacheLineOp<CacheOp::CIVAC>(tmp);
                        asm volatile("dsb sy");
                        break;
                    case 2: // Page
                        tmp = getA<uint32_t>(opcode & 7);
                        tmp = tmp & ~4095;
                        for (int i=0; i < (1 << (12 - globals.dcache_mask_bits)); i++) {
                            cacheLineOp<CacheOp::CIVAC>(tmp);
                            tmp += 1 << globals.dcache_mask_bits;
                        }
                        asm volatile("dsb sy");
                        break;
                    case 3: // All
                        clear_entire_dcache();
                        break;
                }
            }

            if (insn_cache) {
#if EMU68_MMU_INTERPRETER
                const uint32_t addr = getA<uint32_t>(opcode & 7);

                /* Software cache is used for code in the lowest 16MB only */
                if (scope == 3 || addr < 0x01000000) {
                    safeCall([]() { cache_invalidate_all(ICACHE); });
                }
                mmu040_code_changed(scope, addr);
#else
                cache_invalidate_all(ICACHE);
                LRU_InvalidateAll();
                __m68k_state->JIT_EPOCH = JIT_EPOCH_NEXT_UNITS(__m68k_state->JIT_EPOCH);
#endif
            }
        }
    } else {
        raiseException(VECTOR_PRIVILEGE_VIOLATION, ExceptionFrameFormat::FORMAT_0, 0, 0);
    }
}

/* CACHE DMA RANGE: data-cache maintenance over [An, An+Dn) in one pass,
 * stepping by the real cache-line size and closed by a single trailing DSB.
 * No leading barrier: ARMv8 orders a DC-by-VA op in program order against
 * earlier loads/stores to Normal cacheable memory within the same line
 * (ARM ARM, "Ordering and completion of data and instruction cache
 * instructions"), which is exactly the stores this range maintains — the
 * same reasoning as Linux arm64 dcache_by_line_op. The legacy CINV/CPUSH
 * handlers below keep their leading dsb.
 *
 * Encoding: SCOPE (4:3) is 00, reserved and illegal on a real 68040.
 *   Operation word  1111 0100 CC P 00 nnn
 *     CC  (7:6) cache field, must be 01 (data). 00/10/11 with this scope
 *               reach no handler and take the Line-F vector
 *     P   (5)   0 = CINV  -> invalidate        (dc ivac)
 *               1 = CPUSH -> clean+invalidate  (dc civac), or with N set
 *                            clean only, line stays valid (dc cvac)
 *     nnn (2:0) An = base address
 *   Extension word  0 ddd s N S 000000000
 *     ddd (14:12) Dn = byte length
 *     s   (11)    0 = word length, 1 = long length
 *     N   (10)    no-invalidate (only meaningful with CPUSH)
 *     S   (9)     no-sync: suppress the trailing DSB. Batch by issuing N
 *                 ranges with S set, then closing with one non-S op or an
 *                 m68k NOP (a bare dsb sy). A zero-length range emits
 *                 nothing at all, so it never acts as a barrier.
 *
 * CINV is a sharp primitive: we are at EL1 with stage 2 MMU (hypervisor) off, so 
 * dc ivac genuinely discards. The loop maintains whole lines, so the caller
 * must own every line the range touches — a partial end line loses whatever
 * a neighbour had dirtied there. Callers that cannot promise that must clean
 * the two end lines first, which is what 68040.library's CachePostDMA does.
 *
 * Data cache only, translated code is untouched, so translation continues.
 */
void CACHE_DMA_RANGE(uint32_t opcode)
{
    uint32_t opcode2 = fetchPC<uint16_t>(2);
    const bool is_cpush = (opcode & (1 << 5)) != 0;
    const bool is_cinv = !is_cpush;
    const int nnn = opcode & 7;
    const int ddd = (opcode2 >> 12) & 7;
    const bool word_length = (opcode2 & (1 << 11)) == 0;
    const bool no_invalidate = (opcode2 & (1 << 10)) != 0;
    const bool no_sync = (opcode2 & (1 << 9)) != 0;

    /* The same rights as for CINV and CPUSH */
    if (!(SR & SR_S) && !globals.user_cache_ops) {
        raiseException(VECTOR_PRIVILEGE_VIOLATION, ExceptionFrameFormat::FORMAT_0, 0, 0);
        return;
    }

    advancePC(4);
    commitPC();

    uint32_t length = getD<uint32_t>(ddd);
    uint32_t base = getA<uint32_t>(nnn);

    /* If length is word, trim the value obtained form Dn */
    if (word_length) {
        length &= 0xffff;
    }

    /* If length is not zero, perform operation, otherwise it is a no-op */
    if (length != 0)
    {
        const uint32_t end = base + length;

        /* Round base down to cache line size */
        base &= ~(uint32_t)((1 << globals.dcache_mask_bits) - 1);

        /* Repeat for whole range, go line by line */
        while (base < end) {
            if (is_cinv) {
                cacheLineOp<CacheOp::IVAC>(base, true);
            }
            else if (no_invalidate) {
                cacheLineOp<CacheOp::CVAC>(base, true);
            }
            else {
                cacheLineOp<CacheOp::CIVAC>(base, true);
            }

            base += 1 << globals.dcache_mask_bits;
        }

        if (!no_sync) {
            asm volatile("dsb sy");
        }
    }
}

template<bool RegToReg, uint8_t Reg, uint8_t Mode>
void MOVE16(uint32_t)
{
    if constexpr (RegToReg) {
        uint32_t regAy = (fetchPC<uint16_t>(2) >> 12) & 7;
        uint32_t regAyAddr = getA<uint32_t>(regAy);
        uint128_t* src;
        uint128_t* dst;

        advancePC(4);
        commitPC();

        dst = (uint128_t*)((uintptr_t)regAyAddr & ~15);
        src = (uint128_t*)((uintptr_t)getA<Reg, uint32_t>() & ~15);
        
        *dst = *src;

        setA<Reg, uint32_t>(getA<Reg, uint32_t>() + 16);
        setA<uint32_t>(regAy, regAyAddr + 16);
    } else {
        uintptr_t mem = fetchPC<uint32_t>(2) & ~15;

        advancePC(6);
        commitPC();

        uint128_t* memaddr = (uint128_t*)mem;
        uint128_t* regaddr = (uint128_t*)((uintptr_t)getA<Reg, uint32_t>() & ~15);

        /* If bit 0 of opmode is set, direction is memory addr to reg addr */
        if constexpr ((Mode & 1) == 1) {
            *regaddr = *memaddr;
        } else {
            *memaddr = *regaddr;
        }

        /* If bit 1 of opmode is clear, update Reg */
        if constexpr ((Mode & 2) == 0) {
            setA<Reg, uint32_t>(getA<Reg, uint32_t>() + 16);
        }
    }
}

#define FILL_MOD(base_offset, mod, rmin, rmax, name, specialized) \
    [&]<std::size_t... Dreg>(int base, std::index_sequence<Dreg...>) { \
        if constexpr (specialized) ((table[base + EA(mod, (rmin + Dreg))] = \
            name<mod, (rmin + Dreg)>), ...); \
        else ((table[base + EA(mod, (rmin) + Dreg)] = \
            name<DEFAULT_EA, DEFAULT_EA>), ...); \
    }((base_offset), std::make_index_sequence<(rmax - rmin + 1)>{});

#define FILL_Bcc(long) \
    [&]<std::size_t... cc>(std::index_sequence<cc...>) { \
        if constexpr(long) ((table[cc + 01300] = \
            FBcc<true, cc>), ...); \
        else ((table[cc + 01200] = \
            FBcc<false, cc>), ...); \
    }(std::make_index_sequence<32>{});
#if 0
static consteval std::array<INTERPRET_Function, 512> buildFPUTable()
{
    std::array<INTERPRET_Function, 512> table{};

    auto fill = [&table](int first, int last, INTERPRET_Function func) {
        for (int i = first; i <= last; ++i) {
            table[i] = func;
        }
    };

    auto EA = [](int mode, int reg) constexpr { return (mode << 3) | reg; };

    /* Make all entries unimplemented first */
    fill(00000, 0777, ILLEGAL);

    /* Type 0b000: General FPU instructions */
    fill(0x000, 0077, handleGeneralType);

    /* Type 0b001: FDBcc, FScc, FTRAPcc */

    /* Type 0b010: FBcc.W */
    FILL_Bcc(false);

    /* Type 0b011: FBcc.L */
    FILL_Bcc(true);

    /* Type 0b100: FSAVE, specialized and generic version */
    FILL_MOD(0400, 2, 0, 7, FSAVE, true);
    FILL_MOD(0400, 4, 0, 7, FSAVE, true);
    FILL_MOD(0400, 5, 0, 7, FSAVE, false);
    FILL_MOD(0400, 6, 0, 7, FSAVE, false);
    FILL_MOD(0400, 7, 0, 1, FSAVE, false);

    /* Type 0b101:FRESTORE, specialized and generic version */
    FILL_MOD(0500, 2, 0, 7, FRESTORE, true);
    FILL_MOD(0500, 3, 0, 7, FRESTORE, true);
    FILL_MOD(0500, 5, 0, 7, FRESTORE, false);
    FILL_MOD(0500, 6, 0, 7, FRESTORE, false);
    FILL_MOD(0500, 7, 0, 3, FRESTORE, false);

    return table;
}
#endif


template <uint8_t Reg, uint8_t Mode>
struct MOVE16_RegMem_Op { static constexpr auto value = MOVE16<false, Reg, Mode>; };

template <uint8_t Reg>
struct MOVE16_RegReg_Op { static constexpr auto value = MOVE16<true, Reg, 0>; };

template <template<uint8_t,uint8_t> class Op, class F1, class F2>
constexpr void fillRegReg(std::array<INTERPRET_Function, 4096>& table, int base)
{
    auto fillOne = [&]<std::size_t I>() {
        constexpr unsigned v1 = I / F2::size;
        constexpr unsigned v2 = I % F2::size;
        if constexpr (F1::valid(v1) && F2::valid(v2)) {
            int idx = base + (v1 << F1::bitOffset) + (v2 << F2::bitOffset);
            table[idx] = Op<F1::arg(v1), F2::arg(v2)>::value;
        }
    };
    [&]<std::size_t... Is>(std::index_sequence<Is...>) {
        (fillOne.template operator()<Is>(), ...);
    }(std::make_index_sequence<F1::size * F2::size>{});
}

template <template<uint8_t> class Op, class F>
constexpr void fillReg(std::array<INTERPRET_Function, 4096>& table, int base)
{
    auto fillOne = [&]<std::size_t I>() {
        if constexpr (F::valid(I)) {
            int idx = base + (I << F::bitOffset);
            table[idx] = Op<F::arg(I)>::value;
        }
    };
    [&]<std::size_t... Is>(std::index_sequence<Is...>) {
        (fillOne.template operator()<Is>(), ...);
    }(std::make_index_sequence<F::size>{});
}

static constexpr std::array<INTERPRET_Function, 4096> buildInsnTable()
{
    std::array<INTERPRET_Function, 4096> table{};
    for (auto& e : table) e = ILLEGAL_LINE_F;

    auto EA = [](int mode, int reg) constexpr { return (mode << 3) | reg; };
    auto fill = [&table](int first, int last, INTERPRET_Function func) {
        for (int i = first; i <= last; ++i) {
            table[i] = func;
        }
    };

    /* Type 0b000: General FPU instructions */
    fill(01000, 01077, handleGeneralType);

    /* Type 0b001: FDBcc, FScc, FTRAPcc */
    fill(01100, 01107, FScc);
    fill(01120, 01167, FScc);
    fill(01170, 01171, FScc);
    fill(01110, 01117, FDBcc);
    fill(01172, 01174, FTRAPcc);

    /* Type 0b010: FBcc.W */
    FILL_Bcc(false);

    /* Type 0b011: FBcc.L */
    FILL_Bcc(true);

    /* Type 0b100: FSAVE, specialized and generic version */
    FILL_MOD(01400, 2, 0, 7, FSAVE, true);
    FILL_MOD(01400, 4, 0, 7, FSAVE, true);
    FILL_MOD(01400, 5, 0, 7, FSAVE, false);
    FILL_MOD(01400, 6, 0, 7, FSAVE, false);
    FILL_MOD(01400, 7, 0, 1, FSAVE, false);

    /* Type 0b101:FRESTORE, specialized and generic version */
    FILL_MOD(01500, 2, 0, 7, FRESTORE, true);
    FILL_MOD(01500, 3, 0, 7, FRESTORE, true);
    FILL_MOD(01500, 5, 0, 7, FRESTORE, false);
    FILL_MOD(01500, 6, 0, 7, FRESTORE, false);
    FILL_MOD(01500, 7, 0, 3, FRESTORE, false);

    /* PFLUSH/PFLUSHA */
    fill(02400, 02437, PFLUSH);

    /* PTEST */
    fill(02510, 02517, PTEST);
    fill(02550, 02557, PTEST);

    /* CINV */
    fill(02010, 02037, CINV);
    fill(02110, 02137, CINV);
    fill(02210, 02237, CINV);
    fill(02310, 02337, CINV);

    /* CPUSH */
    fill(02050, 02077, CPUSH);
    fill(02150, 02177, CPUSH);
    fill(02250, 02277, CPUSH);
    fill(02350, 02377, CPUSH);

    fill(02100, 02107, CACHE_DMA_RANGE);
    fill(02140, 02147, CACHE_DMA_RANGE);

    fillReg<MOVE16_RegReg_Op, RegField<0, 3>>(table, 03040);
    fillRegReg<MOVE16_RegMem_Op, RegField<0, 3>, RegField<3, 2>>(table, 03000);

    return table;
}

constexpr auto InsnTable __attribute__((used,aligned(4096),section(INT_JUMPTABLE("f")))) = buildInsnTable();

} // Emu68::M68k::Interpreter::LineF
