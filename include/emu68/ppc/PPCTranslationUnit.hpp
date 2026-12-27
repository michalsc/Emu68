/*
    Copyright © 2025 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#pragma once

#include <cstdint>
#include <emu68/jit_control.h>
#include <emu68/Node>
#include <emu68/ppc/PPCLocalState.hpp>

#include "config.h"

namespace Emu68::PPC {

struct PPCTranslationUnit;
struct TranslationUnitLRU : public Emu68::Node {
    PPCTranslationUnit *unit;
    TranslationUnitLRU(PPCTranslationUnit *node = nullptr) : unit(node) {}
};

struct PPCTranslationUnit : public Emu68::Node
{
    /* Hot part of the structure shall preferably reside in one or at most two cache lines */
    union {
        struct {
            uint32_t    ptu_Epoch;          /* 16: 2 x 4 bytes - first 32-bit epoch incremented after every cache flush */
            uint32_t    ptu_PPCAddress;     /*                   followed by 32-bit PPC entry address */
        };
        uint64_t        ptu_Key;            /*     1 x 8 bytes - match key, the two above combined */
    };
    void *              ptu_HostEntryPoint; /* 24: 1 x 8 bytes - entry point for generated code */

    /* Less hot part - in case cache line is 32 bytes long, only */
    uint32_t            ptu_CRC32;          /* 32: 1 x 4 bytes - CRC32 of the whole block*/
    uint32_t            ptu_Fingerprint;    /* 36: 1 x 4 bytes - *ptu_PPCAddress ^ *(ptu_PPCAddress + 4) */
    uint32_t            ptu_PPCLow;         /* 40: 1 x 4 bytes - lowest PPC address in this block */
    uint32_t            ptu_PPCHigh;        /* 44: 1 x 4 bytes - highest PPC address in this block */
    TranslationUnitLRU  ptu_LRU;

    /* Cold part of the structure */
    uint32_t            ptu_PPCInsnCnt;
    uint32_t            ptu_HostInsnCnt;
    uint32_t            ptu_CompileTime;
    uint32_t            ptu_VerifyTime;
    struct PPCLocalState * ptu_LocalState;

    uint32_t            ptu_HostCode[0] __attribute__((aligned(64)));
};

struct ExitBlock : public Emu68::Node
{
    uint32_t    eb_FixupCount;
    uint32_t    eb_InstructionCount;
    struct {
        uint32_t    type;
        uint32_t *  location;
    } *         eb_Fixup;
    uint32_t *  eb_HostCode;
};

/*
    Chain slot embedded in the generated code right after a chained unit exit. It links the exit
    with the entry point of the translation unit for cs_PPCAddress. The link is valid as long as
    cs_Epoch is equal to JIT_EPOCH.
*/
struct ChainSlot
{
    uint64_t    cs_HostEntry;
    uint64_t    cs_Epoch;
    uint32_t    cs_PPCAddress;
} __attribute__((packed, aligned(4), may_alias));

/*
    Direct mapped cache of units reached through exits with target not known at the translation time,
    e.g. blr or bctr. It is filled by the main loop and searched by the translated code, see
    PPCTranslatorContext::emitIndirectJump().

    Epoch of translation units is a part of the key, all entries become invalid when it advances. An
    entry has to be removed explicitly if its unit is released within the same epoch.
*/
struct JumpTarget
{
    uint64_t    jt_Key;         /* Epoch in upper half, PPC address in lower half */
    uint64_t    jt_HostEntry;
};

class JumpCache
{
    static constexpr uint32_t SIZE = 1 << EMU68_PPC_JUMP_CACHE_BITS;
    static constexpr uint64_t KEY_NONE = ~0ULL;     /* PPC address is never odd */

    JumpTarget targets[SIZE] __attribute__((aligned(64)));

    /* Higher bits of the address are mixed in, otherwise code placed 4 KB apart would use the same entry */
    JumpTarget& get(uint32_t address)
    {
        return targets[((address ^ (address >> EMU68_PPC_JUMP_CACHE_BITS)) >> 2) % SIZE];
    }

public:
    JumpTarget* getTargets() { return targets; }

    void insert(uint64_t epoch, uint32_t address, uint32_t *entry)
    {
        get(address) = { (epoch & 0xffffffff00000000ULL) | address, (uintptr_t)entry };
    }

    void invalidate(uint32_t address)
    {
        JumpTarget &target = get(address);

        if ((uint32_t)target.jt_Key == address)
            target.jt_Key = KEY_NONE;
    }

    void invalidateAll()
    {
        for (auto &target : targets)
            target.jt_Key = KEY_NONE;
    }
};

} // namespace Emu68::PPC
