/*
    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#pragma once

#include <cstddef>
#include <cstdint>

#include "mmu.h"
#include "support.h"

/*
    From x86ume 8fd0a65 (Marlon Beijer): the first 8 KB of the PowerPC ROM, the high exception
    vectors (MSR[IP] = 1), are RAM initialised from the ROM image, so that a guest can install
    vectors of its own. The rest of the ROM stays read only.

    Emu68: the vectors are copied again from the image on every PowerPC restart (Amiga reset,
    reloadPPCVectors), otherwise a guest's vectors would survive into the next boot.
*/

namespace Emu68::PPC {

constexpr uint32_t PPC_ROM_BASE = 0xfff00000;
constexpr uint32_t PPC_VECTOR_SIZE = 0x2000;
extern unsigned int ppc_rom_img_len;
extern uint8_t ppc_vectors[PPC_VECTOR_SIZE];

/* The whole range of a unit is in the immutable part of the ROM. The exclusive end can wrap */
inline bool isFirmwareROM(uint32_t low, uint32_t high)
{
    return low >= PPC_ROM_BASE + PPC_VECTOR_SIZE && high > low &&
        high - PPC_ROM_BASE <= ppc_rom_img_len;
}

/* The vectors as in the ROM image. Translated units made from them are dropped by the JIT flush of a restart */
template<size_t Size>
inline void reloadPPCVectors(const uint8_t (&image)[Size])
{
    static_assert(Size > PPC_VECTOR_SIZE);
    memcpy(ppc_vectors, image, PPC_VECTOR_SIZE);
}

template<size_t Size>
inline void mapPPCFirmware(const uint8_t (&image)[Size])
{
    static_assert(Size > PPC_VECTOR_SIZE && Size % 4096 == 0);
    constexpr uint32_t attributes = MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_ATTR_CACHED;

    /* Start with the firmware handlers, but let the guest install its own high vectors */
    reloadPPCVectors(image);

    kprintf("[PPC] Mapping PPC vectors at 0x%08x - 0x%08x\n", PPC_ROM_BASE, PPC_ROM_BASE + PPC_VECTOR_SIZE - 1);
    mmu_map(mmu_virt2phys((uintptr_t)ppc_vectors), PPC_ROM_BASE, PPC_VECTOR_SIZE, attributes, 0);

    kprintf("[PPC] Mapping PPC ROM at 0x%08x - 0x%08x\n", PPC_ROM_BASE + PPC_VECTOR_SIZE, PPC_ROM_BASE + (uint32_t)Size - 1);
    mmu_map(mmu_virt2phys((uintptr_t)(image + PPC_VECTOR_SIZE)), PPC_ROM_BASE + PPC_VECTOR_SIZE,
        Size - PPC_VECTOR_SIZE, attributes | MMU_READ_ONLY, 0);
}

} // namespace Emu68::PPC
