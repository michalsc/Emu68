/*
    Copyright © 2019 Michal Schulz <michal.schulz@gmx.de>
    Copyright © Emu68 contributors, see AUTHORS
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#ifndef EMU68_M68K_OPCODE_H
#define EMU68_M68K_OPCODE_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct TranslatorContext;

uint32_t EMIT_line0(struct TranslatorContext *ctx);
uint32_t EMIT_line4(struct TranslatorContext *ctx);
uint32_t EMIT_line5(struct TranslatorContext *ctx);
uint32_t EMIT_line6(struct TranslatorContext *ctx);
uint32_t EMIT_moveq(struct TranslatorContext *ctx);
uint32_t EMIT_line8(struct TranslatorContext *ctx);
uint32_t EMIT_line9(struct TranslatorContext *ctx);
uint32_t EMIT_lineB(struct TranslatorContext *ctx);
uint32_t EMIT_lineC(struct TranslatorContext *ctx);
uint32_t EMIT_lineD(struct TranslatorContext *ctx);
uint32_t EMIT_lineE(struct TranslatorContext *ctx);
uint32_t EMIT_lineF(struct TranslatorContext *ctx);
uint32_t EMIT_move (struct TranslatorContext *ctx);
uint32_t EMIT_line7(struct TranslatorContext *ctx);
uint32_t EMIT_line1(struct TranslatorContext *ctx);
uint32_t EMIT_line2(struct TranslatorContext *ctx);
uint32_t EMIT_line3(struct TranslatorContext *ctx);
uint32_t EMIT_MUL_DIV(struct TranslatorContext *ctx, uint16_t opcode);

void EMIT_JumpOnCondition(struct TranslatorContext *ctx, uint8_t m68k_condition, uint32_t distance, uint32_t *type);
void EMIT_JumpOnFPUCondition(struct TranslatorContext *ctx, uint8_t fpu_condition, uint32_t distance, uint32_t *jump_type);
uint8_t EMIT_TestCondition(struct TranslatorContext *ctx, uint8_t m68k_condition);
uint8_t EMIT_TestFPUCondition(struct TranslatorContext *ctx, uint8_t m68k_condition);

uint32_t GetSR_Line0(uint16_t opcode);
uint32_t GetSR_Line1(uint16_t opcode);
uint32_t GetSR_Line2(uint16_t opcode);
uint32_t GetSR_Line3(uint16_t opcode);
uint32_t GetSR_Line4(uint16_t opcode);
uint32_t GetSR_Line5(uint16_t opcode);
uint32_t GetSR_Line6(uint16_t opcode);
uint32_t GetSR_Line7(uint16_t opcode);
uint32_t GetSR_Line8(uint16_t opcode);
uint32_t GetSR_Line9(uint16_t opcode);
uint32_t GetSR_LineB(uint16_t opcode);
uint32_t GetSR_LineC(uint16_t opcode);
uint32_t GetSR_LineD(uint16_t opcode);
uint32_t GetSR_LineE(uint16_t opcode);

int M68K_GetLine0Length(uint16_t *insn_stream);
int M68K_GetLine1Length(uint16_t *insn_stream);
int M68K_GetLine2Length(uint16_t *insn_stream);
int M68K_GetLine3Length(uint16_t *insn_stream);
int M68K_GetLine4Length(uint16_t *insn_stream);
int M68K_GetLine5Length(uint16_t *insn_stream);
int M68K_GetLine6Length(uint16_t *insn_stream);
int M68K_GetLine7Length(uint16_t *insn_stream);
int M68K_GetLine8Length(uint16_t *insn_stream);
int M68K_GetLine9Length(uint16_t *insn_stream);
int M68K_GetLineBLength(uint16_t *insn_stream);
int M68K_GetLineCLength(uint16_t *insn_stream);
int M68K_GetLineDLength(uint16_t *insn_stream);
int M68K_GetLineELength(uint16_t *insn_stream);
int M68K_GetLineFLength(uint16_t *insn_stream);
uint8_t SR_GetEALength(uint16_t *insn_stream, uint8_t ea, uint8_t imm_size);
int FPSR_Update_Needed(uint16_t *ptr, int level);

typedef uint32_t (*EMIT_Function)(struct TranslatorContext *ctx, uint16_t opcode);
typedef void (*INTERPRET_Function)(uint32_t opcode);
typedef bool (*INTERPRET_FPU_Function)(uint32_t opcode, uint32_t opcode2);

struct OpcodeDef {
    EMIT_Function       od_Emit;
    INTERPRET_Function  od_Interpret;   // Not used yet.
    uint16_t            od_SRNeeds;
    uint16_t            od_SRSets;
    uint8_t             od_BaseLength;
    uint8_t             od_HasEA;
    uint8_t             od_OpSize;
};

struct FPUOpcodeDef {
    EMIT_Function       od_Emit;
    INTERPRET_Function  od_Interpret;   // Not used yet.
    uint32_t            od_FPSRNeeds;
    uint32_t            od_FPSRSets;
    uint8_t             od_BaseLength;
    uint8_t             od_HasEA;
    uint8_t             od_OpSize;
};

static inline bool M68K_IsFMoveToMem(uint16_t opcode, uint16_t opcode2)
{
    /* Packed stores encode an immediate or register k-factor in the low bits. */
    return (opcode & 0xffc0) == 0xf200 &&
        ((opcode2 & 0xe07f) == 0x6000 || (opcode2 & 0xfc00) == 0x6c00 || (opcode2 & 0xfc0f) == 0x7c00);
}

int M68K_GetINSNLength(uint16_t *insn_stream);
int M68K_IsBranch(uint16_t *insn_stream);
uint16_t *M68K_TryFollowBranch(uint16_t *insn_stream);

#ifdef __cplusplus
}
#endif

#endif /* EMU68_M68K_OPCODE_H */
