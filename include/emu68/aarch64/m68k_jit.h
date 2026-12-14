/*
    Copyright © 2019 Michal Schulz <michal.schulz@gmx.de>
    Copyright © Emu68 contributors, see AUTHORS
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#ifndef EMU68_AARCH64_M68K_JIT_H
#define EMU68_AARCH64_M68K_JIT_H

#include <stdint.h>
#include <stdarg.h>

#include <emu68/m68k/state.h>
#include <emu68/m68k/opcode.h>

#include "nodes.h"
#include "md5.h"
#include "lists.h"

#ifdef __cplusplus
extern "C" {
#endif

struct M68KLocalState
{
    void *          mls_M68kPtr;
    uint32_t        mls_ARMOffset;
    uint8_t         mls_RegMap[16];
    int32_t         mls_PCRel;
};

struct M68KTranslationUnit
{
    /* Hot part of the structure shall preferably reside in one or at most two cache lines */
    struct Node         mt_HashNode;        /* 00: 2 x 8 bytes - prev and next pointer in the has table bucket */
    union {
        struct {
            uint32_t    mt_Epoch;           /* 16: 2 x 4 bytes - first 32-bit epoch incremented after every cache flush */
            uint32_t    mt_M68kAddress;     /*                   followed by 32-bit m68k entry address */
        };
        uint64_t        mt_Key;             /*     1 x 8 bytes - match key, the two above combined */
    };
    void *              mt_ARMEntryPoint;   /* 24: 1 x 8 bytes - entry point for AArch64 code */

    /* Less hot part - in case cache line is 32 bytes long, only */
    struct Node         mt_LRUNode;         /* 32: 2 x 8 bytes - LRU node */
    uint32_t            mt_CRC32;           /* 48: 1 x 4 bytes - CRC32 of the whole block*/
    uint32_t            mt_Fingerprint;     /* 52: 1 x 4 bytes - *mt_M68kAddress ^ *(mt_M68kAddress + 4) */
    uint32_t            mt_M68kLow;         /* 56: 1 x 4 bytes - lowest m68k address in this block */
    uint32_t            mt_M68kHigh;        /* 60: 1 x 4 bytes - highest m68k address in this block */

    /* Cold part of the structure */
    uint32_t        mt_JIT_CONTROL;
    uint32_t        mt_JIT_CONTROL2;
    uint32_t        mt_PrologueSize;
    uint32_t        mt_EpilogueSize;
    uint32_t        mt_Conditionals;
    uint32_t        mt_M68kInsnCnt;
    uint32_t        mt_ARMInsnCnt;
    uint64_t        mt_UseCount;
    uint64_t        mt_FetchCount;
    struct M68KLocalState *  mt_LocalState;

    uint32_t        mt_ARMCode[] __attribute__((aligned(64)));
};

struct ExitBlock
{
    struct Node eb_Node;
    uint32_t    eb_Type;
    uint32_t    eb_InstructionCount;
    uint32_t    eb_LoopFixup;
    uint32_t    eb_FixupType;
    uint32_t *  eb_FixupLocation;
    uint32_t    eb_ARMCode[];
};

struct DoubleExitBlock
{
    struct Node eb_Node;
    uint32_t    eb_Type;
    uint32_t    eb_InstructionCount;
    uint32_t    eb_LoopFixup;
    uint32_t    eb_Fixup1Type;
    uint32_t *  eb_Fixup1Location;
    uint32_t    eb_Fixup2Type;
    uint32_t *  eb_Fixup2Location;
    uint32_t    eb_ARMCode[];
};

#define FIXUP_BCC           0x00000bcc
#define FIXUP_TBZ           0x00000036

/*
    Chain slot embedded in the ARM code right after a chained unit exit. It links the exit
    with the entry point of the translation unit for cs_M68kAddress. The link is valid as
    long as cs_Epoch is equal to JIT_EPOCH.
*/
struct ChainSlot
{
    uint64_t    cs_ARMEntry;
    uint64_t    cs_Epoch;
    uint32_t    cs_M68kAddress;
} __attribute__((packed, aligned(4), may_alias));

#define CHAIN_EPOCH_NONE    0x8000000000000000ULL   /* never reached by JIT_EPOCH */

/*
    JIT_EPOCH is one 64-bit counter. Its upper half is the epoch of the translation units:
    it advances when m68k code may have changed and every unit has to be verified again.
    The lower half advances when units are removed. Links between units need the whole
    value to be unchanged.
*/
#define JIT_EPOCH_UNITS(epoch)      ((uint32_t)((epoch) >> 32))
#define JIT_EPOCH_NEXT_UNITS(epoch) (((epoch) | 0xffffffffULL) + 1)

#define MARKER_EXIT_BLOCK   0xffffaa55
#define MARKER_DOUBLE_EXIT  0xffffaa56
#define MARKER_STOP         0xffffffff
#define MARKER_BREAK        0xfffffff1

struct TranslatorContext {
    uint32_t *      tc_CodeStart;
    uint32_t *      tc_CodeEnd;
    uint32_t *      tc_CodePtr;
    union {
        uint16_t *  tc_M68kCodeStart;
        uint32_t *  tc_PPCCodeStart;
    };
    union {
        uint16_t *  tc_M68kCodePtr;
        uint32_t *  tc_PPCCodePtr;
    };
    union {
        uint16_t *  tc_OrigM68kCodePtr;
        uint32_t *  tc_OrigPPCCodePtr;
    };
};

// Set in host flags when NZCV aarch64 are synced with FPU flags
#define FP_FLAGS    0x80

#define REG_PC    18

#define REG_D0    19
#define REG_D1    20
#define REG_D2    21
#define REG_D3    22
#define REG_D4    23
#define REG_D5    24
#define REG_D6    25
#define REG_D7    26

#define REG_A0    13
#define REG_A1    14
#define REG_A2    15
#define REG_A3    16
#define REG_A4    17
#define REG_A5    27
#define REG_A6    28
#define REG_A7    29

#define REG_PROTECT ((1 << 30) | (1 << (REG_A0)) | (1 << (REG_A1)) | (1 << (REG_A2)) | (1 << (REG_A3)) | (1 << (REG_A4)) | (1 << (REG_PC)))

#define REG_FP0   8
#define REG_FP1   9
#define REG_FP2   10
#define REG_FP3   11
#define REG_FP4   12
#define REG_FP5   13
#define REG_FP6   14
#define REG_FP7   15

#define REG_FPSR_VN 19
#define REG_FPSR_SIZE TS_S
#define REG_FPSR_POS 0
#define REG_FPSR_ASM "v19.s[0]"

#define REG_FPIAR_VN 19
#define REG_FPIAR_SIZE TS_S
#define REG_FPIAR_POS 1
#define REG_FPIAR_ASM "v19.s[1]"

#define REG_FPCR_VN 19
#define REG_FPCR_SIZE TS_H
#define REG_FPCR_POS 4
#define REG_FPCR_ASM "v19.h[4]"

#define REG_FPSR    REG_FPSR_VN,REG_FPSR_SIZE,REG_FPSR_POS
#define REG_FPIAR   REG_FPIAR_VN,REG_FPIAR_SIZE,REG_FPIAR_POS
#define REG_FPCR    REG_FPCR_VN,REG_FPCR_SIZE,REG_FPCR_POS

#define REG_CACR_VN 21
#define REG_CACR_SIZE TS_S
#define REG_CACR_POS 0
#define REG_CACR_ASM "v21.s[0]"

#define REG_USP_VN 21
#define REG_USP_SIZE TS_S
#define REG_USP_POS 1
#define REG_USP_ASM "v21.s[1]"

#define REG_ISP_VN 21
#define REG_ISP_SIZE TS_S
#define REG_ISP_POS 2
#define REG_ISP_ASM "v21.s[2]"

#define REG_MSP_VN 21
#define REG_MSP_SIZE TS_S
#define REG_MSP_POS 3
#define REG_MSP_ASM "v21.s[3]"

#define CTX_POINTER_VN 20
#define CTX_POINTER_SIZE TS_D
#define CTX_POINTER_POS 1
#define CTX_POINTER_ASM "v20.d[1]"

#define CTX_INSN_COUNT_VN 20
#define CTX_INSN_COUNT_SIZE TS_D
#define CTX_INSN_COUNT_POS 0
#define CTX_INSN_COUNT_ASM "v20.d[0]"

#define REG_SR_VN 19
#define REG_SR_SIZE TS_H
#define REG_SR_POS 5
#define REG_SR_ASM "v19.h[5]"

#define CTX_LAST_PC_VN 19
#define CTX_LAST_PC_SIZE TS_S
#define CTX_LAST_PC_POS 3
#define CTX_LAST_PC_ASM "v19.s[3]"

#define REG_CACR        REG_CACR_VN,REG_CACR_SIZE,REG_CACR_POS
#define REG_USP         REG_USP_VN,REG_USP_SIZE,REG_USP_POS
#define REG_ISP         REG_ISP_VN,REG_ISP_SIZE,REG_ISP_POS
#define REG_MSP         REG_MSP_VN,REG_MSP_SIZE,REG_MSP_POS
#define REG_SR          REG_SR_VN,REG_SR_SIZE,REG_SR_POS

#define CTX_POINTER     CTX_POINTER_VN,CTX_POINTER_SIZE,CTX_POINTER_POS
#define CTX_INSN_COUNT  CTX_INSN_COUNT_VN,CTX_INSN_COUNT_SIZE,CTX_INSN_COUNT_POS
#define CTX_LAST_PC     CTX_LAST_PC_VN,CTX_LAST_PC_SIZE,CTX_LAST_PC_POS

/* FPU constants */
enum {
    C_PI = 0,
    C_PI_2,
    C_PI_4,
    C_1_PI,
    C_2_PI,
    C_2_SQRTPI,
    C_1_2PI,
    C_SQRT2,
    C_SQRT1_2,
    C_0_5,
    C_1_5,
    C_LOG10_2 = 0x0b,
    C_E,
    C_LOG2E,
    C_LOG10E,
    C_ZERO,
    C_SIN_COEFF = 0x10,  /* 21-poly for sine approximation - error margin within double precision */
    C_COS_COEFF = 0x20,  /* 20-poly for cosine approximation -error margin within double precision */

    C_SIN_COEFF_SINGLE = 0x1a,
    C_COS_COEFF_SINGLE = 0x2a,

    C_LN2 = 0x30,
    C_LN10,
    C_10P0,
    C_10P1,
    C_10P2,
    C_10P4,
    C_10P8,
    C_10P16,
    C_10P32,
    C_10P64,
    C_10P128,
    C_10P256,
    C_10P512,
    C_10P1024,
    C_10P2048,
    C_10P4096,

    C_TWO54,
    C_LN2HI,
    C_LN2LO,
    C_LG1,
    C_LG2,
    C_LG3,
    C_LG4,
    C_LG5,
    C_LG6,
    C_LG7
};

/* FPU constants are stored here */
extern double const FPUConstants[128];

void EMIT_GetOffsetPC(struct TranslatorContext *ctx, int8_t *offset);
void EMIT_AdvancePC(struct TranslatorContext *ctx, uint8_t offset);
void EMIT_FlushPC(struct TranslatorContext *ctx);
void EMIT_ResetOffsetPC(struct TranslatorContext *ctx);
void EMIT_LoadFromEffectiveAddress(struct TranslatorContext *ctx, uint8_t size, uint8_t *arm_reg, uint8_t ea, uint8_t *ext_words, uint8_t read_only, int32_t *imm_offset);
void EMIT_StoreToEffectiveAddress(struct TranslatorContext *ctx, uint8_t size, uint8_t *arm_reg, uint8_t ea, uint8_t *ext_words, int sign_extend);
void EMIT_Exception(struct TranslatorContext *ctx, uint16_t exception, uint8_t format, ...);
bool EMIT_LocalExit(struct TranslatorContext *ctx, uint32_t insn_count_fixup, uint16_t *pc);
bool EMIT_ChainedExit(struct TranslatorContext *ctx, uint32_t insn_count_fixup, uint16_t *target);
void EMIT_JumpOnCondition(struct TranslatorContext *ctx, uint8_t m68k_condition, uint32_t distance, uint32_t *type);
void EMIT_JumpOnFPUCondition(struct TranslatorContext *ctx, uint8_t fpu_condition, uint32_t distance, uint32_t *jump_type);

/* Swap V and C flags, used when storing SR/CCR to memory or loading from there */
[[gnu::always_inline]] inline uint32_t swapVC(uint32_t src)
{
    uint32_t retval;
    uint32_t tmp;

    asm volatile("rbit %w0, %w1":"=r"(tmp):"r"(src));
    retval = (src & ~3) | ((tmp >> 30) & 3);

    return retval;
}

void EMIT_LoadImmediate(struct TranslatorContext *ctx, uint8_t rd, uint32_t immed);
void EMIT_InjectPrintContext(struct TranslatorContext *ctx);
#ifdef __cplusplus
#define restrict __restrict__
#endif
void EMIT_InjectDebugStringV(struct TranslatorContext *ctx, const char * restrict format, va_list args);
void EMIT_InjectDebugString(struct TranslatorContext *ctx, const char * restrict format, ...);

void M68K_PushReturnAddress(uint16_t *ret_addr);
uint16_t *M68K_PopReturnAddress(uint8_t *success);
void M68K_ResetReturnStack();

uint8_t EMIT_TestCondition(struct TranslatorContext *ctx, uint8_t m68k_condition);
uint8_t EMIT_TestFPUCondition(struct TranslatorContext *ctx, uint8_t m68k_condition);
uint8_t M68K_GetSRMask(uint16_t *m68k_stream);
void M68K_InitializeCache();
struct M68KTranslationUnit *M68K_GetTranslationUnit(uint16_t *ptr);
void *M68K_TranslateNoCache(uint16_t *m68kcodeptr);
struct M68KTranslationUnit *M68K_VerifyUnit(struct M68KTranslationUnit *unit);
struct M68KTranslationUnit *M68K_VerifyUnitCRC32(struct M68KTranslationUnit *unit);
void M68K_DumpStats();
uint8_t M68K_GetCC(uint32_t **ptr);
uint8_t M68K_ModifyCC(uint32_t **ptr);
void M68K_FlushCC(uint32_t **ptr);

//void LRU_InsertBlock(struct M68KTranslationUnit *unit);
void LRU_InvalidateAll();
void LRU_InvalidateByM68kAddress(uint32_t addr);
void LRU_InvalidateByARMAddress(uint32_t *addr);
//uint32_t *LRU_FindBlock(uint32_t address);
void LRU_MarkForVerify(uint32_t *addr);

extern uint8_t host_flags;

#ifdef __cplusplus
}
#endif

#endif /* EMU68_AARCH64_M68K_JIT_H */
