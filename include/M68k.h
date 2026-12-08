/*
    Copyright © 2019 Michal Schulz <michal.schulz@gmx.de>
    Copyright © Emu68 contributors, see AUTHORS
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#ifndef _M68K_H
#define _M68K_H

#include <stdint.h>
#include <stdarg.h>

#include "nodes.h"
#include "md5.h"
#include "lists.h"

#ifdef __cplusplus
extern "C" {
#endif

/* M68k "native" types as used in AmigaOS */
typedef int32_t     LONG;
typedef int16_t     WORD;
typedef int8_t      BYTE;
typedef uint32_t    ULONG;
typedef uint16_t    UWORD;
typedef uint8_t     UBYTE;

struct M68KLocalState
{
    void *          mls_M68kPtr;
    uint32_t        mls_ARMOffset;
    uint8_t         mls_RegMap[16];
    int32_t         mls_PCRel;
};


struct M68KState
{
    /* Integer part */

    union {
        uint8_t u8[4];
        int8_t s8[4];
        uint16_t u16[2];
        int16_t s16[2];
        uint32_t u32;
        int32_t s32;
    } D[8];
    union {
        uint16_t u16[2];
        int16_t s16[2];
        uint32_t u32;
        int32_t s32;
    } A[8];
    union {
        uint16_t u16[2];
        int16_t s16[2];
        uint32_t u32;
        int32_t s32;
    } MSP, ISP, USP;

    uint32_t PC;
    uint16_t SR;
    uint32_t VBR;
    uint32_t CACR;

    /* FPU Part */
    uint32_t FPSR;
    uint32_t FPIAR;
    uint16_t FPCR;
    union {
		uint8_t B;
		uint16_t W;
		uint32_t L;
	    float S;
		double d;
		uint64_t u64;
		uint32_t u32[2];
    } FP[8];   // Double precision! Extended is "emulated" in load/store only

    /* More control registers.. */
    uint8_t  SFC;
    uint8_t  DFC;
    uint16_t TCR;
    uint32_t URP;
    uint32_t SRP;
    uint32_t MMUSR;
    uint32_t ITT0;
    uint32_t ITT1;
    uint32_t DTT0;
    uint32_t DTT1;

    /* Async IRQ part */
    volatile union {
        struct {
            uint8_t ARM;
            uint8_t ARM_err;
            uint8_t IPL;
            uint8_t RESET;
            uint8_t PPC;
        } INTF;
        uint64_t INT64;
    } __attribute__((aligned(8)));
    uint64_t INSN_COUNT;
    uint64_t IDLE_TIME;

    uint32_t JIT_CACHE_MISS;
    uint32_t JIT_UNIT_COUNT;
    uint32_t JIT_CACHE_TOTAL;
    uint32_t JIT_CACHE_FREE;
    uint32_t JIT_SOFTFLUSH_THRESH;
    uint32_t JIT_CONTROL;
    uint32_t JIT_CONTROL2;

    volatile uint8_t * PPC_EE_FLAG;

    uint64_t JIT_EPOCH;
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


#define JCCB_SOFT               0
#define JCCF_SOFT               (1 << JCCB_SOFT)
#define JCCB_INTERPRETER        1
#define JCCF_INTERPRETER        (1 << JCCB_INTERPRETER)
#define JCCB_INSN_DEPTH         24
#define JCCB_INSN_DEPTH_MASK    0xff
#define JCCB_INLINE_RANGE       8
#define JCCB_INLINE_RANGE_MASK  0xffff
#define JCCB_LOOP_COUNT         4
#define JCCB_LOOP_COUNT_MASK    0xf

#define JC2B_CHIP_SLOWDOWN              0
#define JC2F_CHIP_SLOWDOWN              (1 << JC2B_CHIP_SLOWDOWN)
#define JC2B_DBF_SLOWDOWN               1
#define JC2F_DBF_SLOWDOWN               (1 << JC2B_DBF_SLOWDOWN)
#define JC2B_CCR_SCAN_DEPTH             3
#define JC2_CCR_SCAN_MASK               0x1f
#define JC2B_CHIP_SLOWDOWN_RATIO        8
#define JC2_CHIP_SLOWDOWN_RATIO_MASK    0x07
#define JC2B_BLITWAIT                   11
#define JC2F_BLITWAIT                   (1 << JC2B_BLITWAIT)
#define JC2B_INT_FROM_ARM               29
#define JC2F_INT_FROM_ARM               (1 << JC2B_INT_FROM_ARM)
#define JC2B_INT_FROM_PPC               30
#define JC2F_INT_FROM_PPC               (1 << JC2B_INT_FROM_PPC)
#define JC2B_CAUSE_PPCINT               31
#define JC2F_CAUSE_PPCINT               (1 << JC2F_CAUSE_PPCINT)


#define DCB_VERBOSE 0
#define DCB_VERBOSE_MASK 0x3
#define DCB_DISASM  2
#define DCF_DISASM  0x00000004

#define CACR_DE 0x80000000
#define CACR_IE 0x00008000

#define CACRB_DE 31
#define CACRB_IE 15

//SR
#define SR_Calt 0x0002
#define SR_Valt 0x0001
#define SR_ZCalt 0x0006
#define SR_ZValt 0x0005
#define SR_NCalt 0x000a
#define SR_NValt 0x0009
#define SR_NZCalt 0x000e
#define SR_NZValt 0x000d
#define SR_XCalt 0x0012
#define SR_XValt 0x0011
#define SR_XZCalt 0x0016
#define SR_XZValt 0x0015
#define SR_XNCalt 0x001a
#define SR_XNValt 0x0019
#define SR_XNZCalt 0x001e
#define SR_XNZValt 0x001d

#define SR_C    0x0001
#define SR_V    0x0002
#define SR_VC   0x0003
#define SR_Z    0x0004
#define SR_ZC   0x0005
#define SR_ZV   0x0006
#define SR_ZVC  0x0007
#define SR_N    0x0008
#define SR_NC   0x0009
#define SR_NV   0x000a
#define SR_NVC  0x000b
#define SR_NZ   0x000c
#define SR_NZC  0x000d
#define SR_NZV  0x000e
#define SR_NZVC 0x000f
#define SR_X    0x0010
#define SR_XC   0x0011
#define SR_XV   0x0012
#define SR_XVC  0x0013
#define SR_XZ   0x0014
#define SR_XZC  0x0015
#define SR_XZV  0x0016
#define SR_XZVC 0x0017
#define SR_XN   0x0018
#define SR_XNC  0x0019
#define SR_XNV  0x001a
#define SR_XNVC 0x001b
#define SR_XNZ  0x001c
#define SR_XNZC 0x001d
#define SR_XNZV 0x001e
#define SR_CCR  0x001f
#define SR_IPL  0x0700
#define SR_M    0x1000
#define SR_S    0x2000
#define SR_T0   0x4000
#define SR_T1   0x8000

#define SR_ALL  0xf71f

#define SRB_Calt 1
#define SRB_Valt 0

#define SRB_C    0
#define SRB_V    1
#define SRB_Z    2
#define SRB_N    3
#define SRB_X    4
#define SRB_IPL  8
#define SRB_M    12
#define SRB_S    13
#define SRB_T0   14
#define SRB_T1   15

// EA calculations
#define M68K_EA_DA 0x8000
#define M68K_EA_REG 0x7000
#define M68K_EA_WL 0x0800
#define M68K_EA_SCALE 0x0600
#define M68K_EA_FULL 0x0100
#define M68K_EA_OFF8 0x00FF

#define M68K_EA_BS 0x0080
#define M68K_EA_IS 0x0040
#define M68K_EA_BD_SIZE 0x0030
#define M68K_EA_IIS 0x0007

#define M68K_EA_BD_SIZE_ILLEGAL 0x0000
#define M68K_EA_BD_SIZE_NULL 0x0010
#define M68K_EA_BD_SIZE_WORD 0x0020
#define M68K_EA_BD_SIZE_LONG 0x0030

//FPCR
#define FPCR_RND	0x00000030
#define FPCR_PREC	0x000000c0
#define FPCR_INEX1	0x00000100
#define FPCR_INEX2	0x00000200
#define FPCR_DZ		0x00000400
#define FPCR_UNFL	0x00000800
#define FPCR_OVFL	0x00001000
#define FPCR_OPERR	0x00002000
#define FPCR_SNAN	0x00004000
#define FPCR_BSUN	0x00008000

#define FPEE		0x0000ff00
#define FPMC		0x000000f0

#define FPCR_ALL	0x0000fff0

#define FPCRB_RND	4
#define FPCRB_PREC	6
#define FPCRB_INEX1	8
#define FPCRB_INEX2	9
#define FPCRB_DZ	10
#define FPCRB_UNFL	11
#define	FPCRB_OVFL	12
#define FPCRB_OPERR	13
#define FPCRB_SNAN	14
#define FPCRB_BSUN	15

//FPSR
#define FPSR_INEX	0x00000008
#define FPSR_IOP	0x00000080
#define FPSR_INEX1	0x00000100
#define FPSR_INEX2	0x00000200
#define FPSR_DZ		0x00000410	//these also appear in AEXC, this should be split for obvious reasons!
#define FPSR_UNFL	0x00000820	//these also appear in AEXC, this should be split for obvious reasons!
#define FPSR_OVFL	0x00001040	//these also appear in AEXC, this should be split for obvious reasons!
#define FPSR_OPERR	0x00002000
#define FPSR_SNAN	0x00004000
#define FPSR_BSUN	0x00008000
#define FPSR_Q		0x007F0000
#define FPSR_S		0x00800000
#define FPSR_N      0x08000000
#define FPSR_Z      0x04000000
#define FPSR_NZ		0x0c000000
#define FPSR_I      0x02000000
#define FPSR_NI		0x0a000000
#define FPSR_NAN    0x01000000
#define FPSR_NNAN	0x09000000

#define FPCC		0x0f000000
#define FPQB		0x00ff0000
#define FPEB		0x0000ff00
#define FPAEB		0x000000f8
#define FPEW		0x0000fff8  //Exception word; to be used when an expection is expected

#define FPSR_ALL	0x0ffffff8

#define FPSRB_INEX1	8
#define FPSRB_INEX2	9
#define FPSRB_DZ	10
#define FPSRB_UNFL	11
#define FPSRB_OVFL	12
#define FPSRB_OPERR	13
#define FPSRB_SNAN	14
#define FPSRB_BSUN	15
#define	FPSRB_S		23
#define FPSRB_N     27
#define FPSRB_Z     26
#define FPSRB_I     25
#define FPSRB_NAN   24

#define FPSRF_N     (1 << FPSRB_N)
#define FPSRF_Z     (1 << FPSRB_Z)
#define FPSRF_I     (1 << FPSRB_I)
#define FPSRF_NAN   (1 << FPSRB_NAN)

// Set in host flags when NZCV aarch64 are synced with FPU flags
#define FP_FLAGS    0x80

//Condition Codes
#define M_CC_T  0x00
#define M_CC_F  0x01
#define M_CC_HI 0x02
#define M_CC_LS 0x03
#define M_CC_CC 0x04
#define M_CC_CS 0x05
#define M_CC_NE 0x06
#define M_CC_EQ 0x07
#define M_CC_VC 0x08
#define M_CC_VS 0x09
#define M_CC_PL 0x0a
#define M_CC_MI 0x0b
#define M_CC_GE 0x0c
#define M_CC_LT 0x0d
#define M_CC_GT 0x0e
#define M_CC_LE 0x0f

#define F_CC_EQ     0x01
#define F_CC_NE     0x0e
#define F_CC_GT     0x12
#define F_CC_NGT    0x1d
#define F_CC_GE     0x13
#define F_CC_NGE    0x1c
#define F_CC_LT     0x14
#define F_CC_NLT    0x1b
#define F_CC_LE     0x15
#define F_CC_NLE    0x1a
#define F_CC_GL     0x16
#define F_CC_NGL    0x19
#define F_CC_GLE    0x17
#define F_CC_NGLE   0x18
#define F_CC_OGT    0x02
#define F_CC_ULE    0x0d
#define F_CC_OGE    0x03
#define F_CC_ULT    0x0c
#define F_CC_OLT    0x04
#define F_CC_UGE    0x0b
#define F_CC_OLE    0x05
#define F_CC_UGT    0x0a
#define F_CC_OGL    0x06
#define F_CC_UEQ    0x09
#define F_CC_OR     0x07
#define F_CC_UN     0x08
#define F_CC_F      0x00
#define F_CC_T      0x0f
#define F_CC_SF     0x10
#define F_CC_ST     0x1f
#define F_CC_SEQ    0x11
#define F_CC_SNE    0x1e

//Vectors Exception handling
#define VECTOR_RESET_ISP            0x000
#define VECTOR_RESET_PC             0x004
#define VECTOR_ACCESS_FAULT         0x008
#define VECTOR_ADDRESS_ERROR        0x00c
#define VECTOR_ILLEGAL_INSTRUCTION  0x010
#define VECTOR_DIVIDE_BY_ZERO       0x014
#define VECTOR_CHK                  0x018
#define VECTOR_TRAPcc               0x01c
#define VECTOR_PRIVILEGE_VIOLATION  0x020
#define VECTOR_TRACE                0x024
#define VECTOR_LINE_A               0x028
#define VECTOR_LINE_F               0x02c
#define VECTOR_FORMAT_ERROR         0x038
#define VECTOR_UNINITIALIZED_INT    0x03c
#define VECTOR_INT_SPURIOUS         0x060
#define VECTOR_INT_LEVEL1           0x064
#define VECTOR_INT_LEVEL2           0x068
#define VECTOR_INT_LEVEL3           0x06c
#define VECTOR_INT_LEVEL4           0x070
#define VECTOR_INT_LEVEL5           0x074
#define VECTOR_INT_LEVEL6           0x078
#define VECTOR_INT_LEVEL7           0x07c

#define VECTOR_INT_TRAP(n)          (0x080 + ((n) & 15)*4)
//FPU Vector Exception
#define VECTOR_UNORDERED_CONDITION  0xC0
#define VECTOR_INEXACT_RESULT       0xC4
#define VECTOR_FP_DIVIDE_BY_ZERO    0xC8
#define VECTOR_UNDERFLOW            0xCC
#define VECTOR_OPERAND_ERROR        0xD0
#define VECTOR_OVERFLOW             0xD4
#define VECTOR_SIGNALING_NAN        0xD8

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

#ifdef __cplusplus

enum class ExceptionFrameFormat {
    FORMAT_0 = 0x0000,
    FORMAT_1 = 0x1000,
    FORMAT_2 = 0x2000,
    FORMAT_3 = 0x3000,
    FORMAT_4 = 0x4000
};

#endif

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
int M68K_GetINSNLength(uint16_t *insn_stream);
int M68K_IsBranch(uint16_t *insn_stream);
uint16_t *M68K_TryFollowBranch(uint16_t *insn_stream);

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

#endif /* _M68K_H */
