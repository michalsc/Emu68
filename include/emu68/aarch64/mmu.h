/*
    Copyright © 2019 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#ifndef EMU68_AARCH64_MMU_H
#define EMU68_AARCH64_MMU_H

#include <mmu.h>

/* Descriptor types for the initial L1 and L2 mappings. */
#define A64_MMU_TABLE               0x003
#define A64_MMU_BLOCK               0x001

#define A64_MMU_ATTR_DEVICE_nGnRnE  0x00
#define A64_MMU_ATTR_DEVICE_nGnRE   0x04
#define A64_MMU_ATTR_DEVICE_GRE     0x0c
#define A64_MMU_ATTR_UNCACHED       0x44
#define A64_MMU_ATTR_CACHED         0xff
#define A64_MMU_ATTR_WRITETHROUGH   0xbb

/* MAIR_EL1 slots follow the MMU_ATTR_* indices in mmu.h. */
#define A64_MMU_MAIR_EL1 ((A64_MMU_ATTR_CACHED << 8) | (A64_MMU_ATTR_DEVICE_nGnRE) | \
                          (A64_MMU_ATTR_UNCACHED << 16) | (A64_MMU_ATTR_WRITETHROUGH << 24) | \
                          (A64_MMU_ATTR_DEVICE_GRE << 32))

#endif /* EMU68_AARCH64_MMU_H */
