/*
    Copyright © 2027 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#pragma once

#include <cstdint>

namespace Emu68::PPC {

struct PPCState;

/*
    Reads PPC code for the translator and for the verification of translation units. The way is
    chosen per unit by begin():

    - Direct: no shadow tables in use. Code is read by its address, as it always was: the bus cache
      below 16 MB, plain loads above. Nothing changes as long as the guest does not use the MMU.
    - Physical: shadow tables in use, MSR[IR] = 0. The effective address is physical. It is read
      through the bus cache below 16 MB or through the physical window of the main map above, never
      through the data translation of the core (which follows MSR[DR]).
    - Translated: MSR[IR] = 1. The entry page is translated once, with IBATs, segment registers and
      the page table (R is set as a fetch by the 750 would). Only code in that page can be read, a
      unit never spans pages then; a single translation and CRC range per unit.

    The instruction translation and, with it, the privilege level are a part of the unit key (bits 0
    and 1 of the address, see keyBits()).
*/
class CodeFetch
{
public:
    /*
        Prepare reading a unit starting at entry, with ir = MSR[IR] and user = MSR[PR] of the guest;
        the fetch is checked with the keys and BAT valid bits of that mode. Returns 0 or the cause of
        an ISI as in SRR1: 0x40000000 not found, 0x10000000 no-execute (N, G or direct-store segment),
        0x08000000 protection.
    */
    uint32_t begin(const PPCState *ctx, uint32_t entry, bool ir, bool user);

    /* One instruction. false if ea is not readable for this unit (other page when translated, no memory) */
    bool read(uint32_t ea, uint32_t &insn) const;

    /* Can the unit grow to ea */
    bool contains(uint32_t ea) const;

    /* First instruction xor the second one, the second one is 0 if outside the unit's page */
    uint32_t fingerprint(uint32_t entry) const;

    /* CRC32 of [low, high), both within what contains() allows */
    uint32_t crc(uint32_t low, uint32_t high) const;

    /*
        Bits 0 and 1 of the unit key: 1 for translated code, plus 2 if it was made for user mode. A unit
        made for supervisor mode is never run in user mode, whatever the page allows.
    */
    uint32_t keyBits() const { return mode == Mode::Translated ? (user ? 3 : 1) : 0; }

private:
    enum class Mode { Direct, Physical, Translated };

    Mode        mode = Mode::Direct;
    bool        user = false;       /* Translated: made for MSR[PR] = 1 */
    uint32_t    page_ea = 0;        /* Translated: effective address of the entry page */
    uint32_t    page_pa = 0;        /* Translated: its physical address */

    uint32_t physical(uint32_t ea) const;
    static bool readPhysical(uint32_t pa, uint32_t &insn);
    static bool isMemory(uint32_t pa);
};

/* Used by the translator and the main loop of the PPC core only */
extern CodeFetch code_fetch;

} // namespace Emu68::PPC
