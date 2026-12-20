/*
    Copyright © 2020 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#ifndef _MMU_H
#define _MMU_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include "address_space.h"

/* Low attributes passed to mmu_map(). */
#define MMU_NG          0x800
#define MMU_ACCESS      0x400
#define MMU_ISHARE      0x300
#define MMU_OSHARE      0x200
#define MMU_READ_ONLY   0x080
#define MMU_ALLOW_EL0   0x040
#define MMU_NS          0x020
#define MMU_ATTR(x)     (((x) & 7) << 2)

#define MMU_ATTR_CACHED         MMU_ATTR(1)
#define MMU_ATTR_DEVICE         MMU_ATTR(0)
#define MMU_ATTR_UNCACHED       MMU_ATTR(2)
#define MMU_ATTR_WRITETHROUGH   MMU_ATTR(3)
#define MMU_ATTR_DEVICE_GRE     MMU_ATTR(4)

void mmu_init();
uintptr_t mmu_virt2phys(uintptr_t addr);
void mmu_map(uintptr_t phys, uintptr_t virt, uintptr_t length, uint32_t attr_low, uint32_t attr_high);
void mmu_unmap(uintptr_t virt, uintptr_t length);
void mmu_print_stats(void);

/*
 * Map one validated device resource, e.g. a PCIe window or a BAR outside
 * that window. The caller resolves the bus address and checks ownership.
 * Return the guest address of the first byte, preserving the page offset.
 */
static inline uint32_t mmu_map_device(uintptr_t phys, uintptr_t size, const char *name)
{
    const uintptr_t mask = AS_PAGE_SIZE - 1;
    const uintptr_t offset = phys & mask;

    if (!size || size > AS_SIZE - offset || phys > UINTPTR_MAX - (size - 1))
        return AS_INVALID;

    const uint32_t length = (size + offset + mask) & ~mask;
    const uint32_t virt = addressSpaceAlloc(length, name);
    if (virt == AS_INVALID)
        return AS_INVALID;

    mmu_map(phys - offset, virt, length, MMU_ACCESS | MMU_ALLOW_EL0 | MMU_ATTR_DEVICE, 0);
    return virt + offset;
}

#ifdef __cplusplus
}
#endif

#endif /* _MMU_H */