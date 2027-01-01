/*
    Copyright © 2027 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#include <cstdint>

#include "PPC.h"
#include "cache.h"
#include "md5.h"
#include <emu68/m68k/mmu040.h>
#include <emu68/ppc/ppc_mmu750.h>
#include <emu68/ppc/ppc_mmu.h>
#include <emu68/ppc/PPCCodeFetch.hpp>

namespace Emu68::PPC {

CodeFetch code_fetch;

/* Below this the PPC reads through the bus cache, as cache_read_32_phys() and CalcCRC32() do */
static constexpr uint32_t BUS_LIMIT = 0x01000000;
static constexpr uint32_t PAGE_MASK = 0xfffff000;

bool CodeFetch::isMemory(uint32_t pa)
{
    struct m68k_target t;

    m68k_phys_resolve(pa, &t);
    return t.desc != 0;
}

bool CodeFetch::readPhysical(uint32_t pa, uint32_t &insn)
{
    if (pa < BUS_LIMIT) {
        insn = cache_read_32_phys(ICACHE, pa);
        return true;
    }

    if (!isMemory(pa))
        return false;

    insn = *reinterpret_cast<const volatile uint32_t *>(M68K_PHYS_WINDOW + pa);
    return true;
}

uint32_t CodeFetch::physical(uint32_t ea) const
{
    return mode == Mode::Translated ? page_pa | (ea & ~PAGE_MASK) : ea;
}

uint32_t CodeFetch::begin(const PPCState *ctx, uint32_t entry, bool ir, bool user_mode)
{
    if (!ppc_shadow_active) {
        mode = Mode::Direct;
        return 0;
    }

    if (!ir || !ppc_mmu_enabled) {
        mode = Mode::Physical;
        return isMemory(entry) || entry < BUS_LIMIT ? 0 : PPC750_NOT_FOUND;
    }

    struct ppc750_result r;
    const uint32_t msr = (ctx->MSR & ~PPC750_MSR_PR) | (user_mode ? PPC750_MSR_PR : 0);

    ppc750_translate(reinterpret_cast<const struct ppc_mmu_regs *>(&ctx->SDR1), msr, PPC750_FETCH,
                     entry, &r, nullptr, nullptr);

    if (r.fault != PPC750_OK)
        return r.fault;

    /* Translated to no memory: a 750 would fetch from the bus, here it is a page that is not there */
    if (r.pa >= BUS_LIMIT && !isMemory(r.pa))
        return PPC750_NOT_FOUND;

    mode = Mode::Translated;
    user = user_mode;
    page_ea = entry & PAGE_MASK;
    page_pa = r.pa & PAGE_MASK;

    return 0;
}

bool CodeFetch::contains(uint32_t ea) const
{
    return mode != Mode::Translated || (ea & PAGE_MASK) == page_ea;
}

bool CodeFetch::read(uint32_t ea, uint32_t &insn) const
{
    if (mode == Mode::Direct) {
        insn = cache_read_32_phys(ICACHE, ea);
        return true;
    }

    if (!contains(ea))
        return false;

    return readPhysical(physical(ea), insn);
}

uint32_t CodeFetch::fingerprint(uint32_t entry) const
{
    uint32_t first = 0, second = 0;

    read(entry, first);
    read(entry + 4, second);

    return first ^ second;
}

uint32_t CodeFetch::crc(uint32_t low, uint32_t high) const
{
    if (mode == Mode::Direct)
        return CalcCRC32(reinterpret_cast<void *>(uintptr_t(low)), reinterpret_cast<void *>(uintptr_t(high)));

    const uint32_t pa_low = physical(low);
    const uint32_t pa_high = pa_low + (high - low);

    /* Bus cache by physical address */
    if (pa_low < BUS_LIMIT)
        return CalcCRC32(reinterpret_cast<void *>(uintptr_t(pa_low)), reinterpret_cast<void *>(uintptr_t(pa_high)));

    return CalcCRC32(reinterpret_cast<void *>(M68K_PHYS_WINDOW + pa_low), reinterpret_cast<void *>(M68K_PHYS_WINDOW + pa_high));
}

} // namespace Emu68::PPC
