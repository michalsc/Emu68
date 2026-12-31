/*
    Copyright © 2026 Lukasz Winczura <rondoval@gmail.com>
    Copyright © Emu68 contributors, see AUTHORS

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Maps device registers for the m68k and keeps a list of what is mapped. To be used during boot only, on the boot
 * core: the list has no lock.
 */

// A block of device registers
struct MappedDevice {
    struct MappedDevice* next;
    uintptr_t phys;         // Host physical address, page aligned
    uintptr_t size;         // Size in bytes, multiple of the page size
    uint32_t virt;          // m68k address of the first byte
};

/**
 * Maps one validated device resource, e.g. a PCIe window or a BAR outside that window. A resource which lies
 * completely within a block mapped before gets its address in that block.
 *
 * @param phys Host physical address, does not have to be page aligned
 * @param size Size in bytes
 * @param name Name of the resource for the log and the address space dump, not copied
 * @return m68k address of the first byte, or AS_INVALID
 */
uint32_t mmu_map_device(uintptr_t phys, uintptr_t size, const char* name);

/**
 * Maps a device resource like mmu_map_device(), but at the given m68k address.
 *
 * @param phys Host physical address, does not have to be page aligned
 * @param size Size in bytes
 * @param virt m68k address for the first byte, with the same offset within its page as phys, or AS_INVALID to
 *             choose any like mmu_map_device()
 * @param name Name of the resource for the log and the address space dump, not copied
 * @return m68k address of the first byte, or AS_INVALID if the resource is already mapped elsewhere or a part of the
 *         range is in use
 */
uint32_t mmu_map_device_at(uintptr_t phys, uintptr_t size, uint32_t virt, const char* name);

/**
 * Finds a mapped block which overlaps a range of host physical addresses. If there are several, it is the one
 * with the lowest address, so a caller can walk through the range from block to block.
 *
 * @param start First address of the range
 * @param end First address behind the range
 * @return The block, or NULL if nothing in the range is mapped
 */
const struct MappedDevice* mmu_find_mapped_device(uintptr_t start, uintptr_t end);

#ifdef __cplusplus
}
#endif
