/*
    Copyright © 2019 Michal Schulz <michal.schulz@gmx.de>
    Copyright © Emu68 contributors, see AUTHORS
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#ifndef EMU68_M68K_TRANSLATION_UNIT_H
#define EMU68_M68K_TRANSLATION_UNIT_H

#include <stdint.h>
#include <emu68/jit_control.h>
#include "nodes.h"

#ifdef __cplusplus
extern "C" {
#endif

struct M68KLocalState
{
    void *          mls_M68kPtr;
    uint32_t        mls_HostOffset;
    uint8_t         mls_RegMap[16];
    int32_t         mls_PCRel;
};

struct M68KTranslationUnit
{
    /* Hot part of the structure shall preferably reside in one or at most two cache lines */
    struct Node         mt_HashNode;        /* 00: 2 x 8 bytes - prev and next pointer in the hash table bucket */
    union {
        struct {
            uint32_t    mt_Epoch;           /* 16: 2 x 4 bytes - first 32-bit epoch incremented after every cache flush */
            uint32_t    mt_M68kAddress;     /*                   followed by 32-bit m68k entry address */
        };
        uint64_t        mt_Key;             /*     1 x 8 bytes - match key, the two above combined */
    };
    void *              mt_HostEntryPoint;  /* 24: 1 x 8 bytes - entry point for generated code */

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
    uint32_t        mt_HostInsnCnt;
    uint64_t        mt_UseCount;
    uint64_t        mt_FetchCount;
    struct M68KLocalState *  mt_LocalState;

    uint32_t        mt_HostCode[] __attribute__((aligned(64)));
};

struct ExitBlock
{
    struct Node eb_Node;
    uint32_t    eb_Type;
    uint32_t    eb_InstructionCount;
    uint32_t    eb_LoopFixup;
    uint32_t    eb_FixupType;
    uint32_t *  eb_FixupLocation;
    uint32_t    eb_HostCode[];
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
    uint32_t    eb_HostCode[];
};

/*
    Chain slot embedded in the generated code right after a chained unit exit. It links the exit
    with the entry point of the translation unit for cs_M68kAddress. The link is valid as
    long as cs_Epoch is equal to JIT_EPOCH.
*/
struct ChainSlot
{
    uint64_t    cs_HostEntry;
    uint64_t    cs_Epoch;
    uint32_t    cs_M68kAddress;
} __attribute__((packed, may_alias));

#define CHAIN_EPOCH_NONE    0x8000000000000000ULL   /* never reached by JIT_EPOCH */

/*
    JIT_EPOCH is one 64-bit counter. Its upper half is the epoch of the translation units:
    it advances when m68k code may have changed and every unit has to be verified again.
    The lower half advances when units are removed. Links between units need the whole
    value to be unchanged.
*/
#define JIT_EPOCH_UNITS(epoch)      ((uint32_t)((epoch) >> 32))
#define JIT_EPOCH_NEXT_UNITS(epoch) (((epoch) | 0xffffffffULL) + 1)

void M68K_PushReturnAddress(uint16_t *ret_addr);
uint16_t *M68K_PopReturnAddress(uint8_t *success);
void M68K_ResetReturnStack();

uint8_t M68K_GetSRMask(uint16_t *m68k_stream);
void M68K_InitializeCache();
struct M68KTranslationUnit *M68K_GetTranslationUnit(uint16_t *ptr);
void *M68K_TranslateNoCache(uint16_t *m68kcodeptr);
struct M68KTranslationUnit *M68K_VerifyUnit(struct M68KTranslationUnit *unit);
struct M68KTranslationUnit *M68K_VerifyUnitCRC32(struct M68KTranslationUnit *unit);
void M68K_DumpStats();

void LRU_InvalidateAll();
void LRU_InvalidateByM68kAddress(uint32_t addr);
void LRU_MarkForVerify(uint32_t *addr);

#ifdef __cplusplus
}
#endif

#endif /* EMU68_M68K_TRANSLATION_UNIT_H */
