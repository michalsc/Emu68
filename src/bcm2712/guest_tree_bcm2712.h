/*
    Copyright © 2026 Lukasz Winczura <rondoval@gmail.com>
    Copyright © Emu68 contributors, see AUTHORS

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#pragma once

/*
 * Where the m68k sees the devices of BCM2712. guest_tree_bcm2712.c maps them.
 */

/*
 * The window of PCIe1, the external connector. It is not the one of the firmware: a driver programs the bridge with
 * what the tree says, and the PCI address is above the window to the memory (0 to 2 GiB).
 */
#define PCIE1_WINDOW_PHYS       0x1b00000000ULL
#define PCIE1_WINDOW_VIRT       0x80000000u
#define PCIE1_WINDOW_PCI        0xc0000000u
#define PCIE1_WINDOW_SIZE       0x30000000u

/* m68k addresses of the other blocks */
#define RP1_VIRT                0xf3000000u
#define SOC_VIRT                0xf4000000u
#define AXI_VIRT                0xf6000000u
#define GIC_VIRT                0xf2480000u
#define V3D_HUB_VIRT            0xf2c00000u
#define V3D_CORE_VIRT           0xf2c04000u
#define V3D_SMS_VIRT            0xf2c0c000u
