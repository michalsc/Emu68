/*
    Copyright © 2026 Marlon Beijer <marlon@eevul.org>
    Copyright © 2026 Lukasz Winczura <rondoval@gmail.com>
    Copyright © Emu68 contributors, see AUTHORS

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#include "device_map.h"

#include <stdint.h>

#include "address_space.h"
#include "mmu.h"
#include "support.h"
#include "tlsf.h"

// What mmu_map_device() and mmu_map_device_at() have mapped
static struct MappedDevice* devices;

const struct MappedDevice* mmu_find_mapped_device(uintptr_t start, uintptr_t end)
{
    const struct MappedDevice* found = NULL;

    for (const struct MappedDevice* d = devices; d; d = d->next) {
        if (d->phys < end && d->phys + d->size > start && (!found || d->phys < found->phys)) {
            found = d;
        }
    }

    return found;
}

// Find the resource in a block mapped before, or map it. AS_INVALID as virt means: where the allocator finds room
static uint32_t findOrMapDevice(uintptr_t phys, uintptr_t size, uint32_t virt, const char* name)
{
    const uintptr_t mask = AS_PAGE_SIZE - 1;
    const uintptr_t offset = phys & mask;

    if (!size || size > AS_SIZE - offset || phys > UINTPTR_MAX - (size - 1)) {
        return AS_INVALID;
    }

    // Whole pages are mapped, so both addresses need the same offset within their page
    if (virt != AS_INVALID && (virt & mask) != offset) {
        return AS_INVALID;
    }

    // Look for a block which contains the whole resource. Last bytes are compared, an end address could be 2^64
    const uintptr_t last = phys + size - 1;

    for (const struct MappedDevice* d = devices; d; d = d->next) {
        const uintptr_t block_last = d->phys + d->size - 1;

        if (phys >= d->phys && last <= block_last) {
            const uint32_t mapped = d->virt + (phys - d->phys);

            // It cannot be moved to another address
            if (virt != AS_INVALID && virt != mapped) {
                return AS_INVALID;
            }

            return mapped;
        }
    }

    struct MappedDevice* device = tlsf_malloc(tlsf, sizeof(struct MappedDevice));
    if (!device) {
        return AS_INVALID;
    }

    const uint32_t length = (size + offset + mask) & ~mask;
    const uint32_t start = virt == AS_INVALID ? addressSpaceAlloc(length, name)
                                              : addressSpaceAllocFixed(virt - offset, length, name);
    if (start == AS_INVALID) {
        tlsf_free(tlsf, device);
        return AS_INVALID;
    }

    mmu_map(phys - offset, start, length, MMU_ACCESS | MMU_ALLOW_EL0 | MMU_ATTR_DEVICE, 0);

    device->phys = phys - offset;
    device->size = length;
    device->virt = start;
    device->next = devices;
    devices = device;

    kprintf("[BOOT] Mapped %s, phys: %p, size: %p, virt: %08x\n", name, device->phys, device->size, device->virt);

    return start + offset;
}

// Call findOrMapDevice() and log if the m68k cannot get the resource
static uint32_t mapDevice(uintptr_t phys, uintptr_t size, uint32_t virt, const char* name)
{
    const uint32_t mapped = findOrMapDevice(phys, size, virt, name);

    if (mapped == AS_INVALID) {
        kprintf("[BOOT] FATAL: Unable to map %s, phys: %p, size: %p\n", name, phys, size);
    }

    return mapped;
}

uint32_t mmu_map_device(uintptr_t phys, uintptr_t size, const char* name)
{
    return mapDevice(phys, size, AS_INVALID, name);
}

uint32_t mmu_map_device_at(uintptr_t phys, uintptr_t size, uint32_t virt, const char* name)
{
    return mapDevice(phys, size, virt, name);
}
