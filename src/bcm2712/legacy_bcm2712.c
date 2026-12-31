/*
    Copyright © 2025-2026 Claude Schwarz <claude.schwarz@gmail.com>
    Copyright © 2026 Lukasz Winczura <rondoval@gmail.com>
    Copyright © Emu68 contributors, see AUTHORS

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#include "legacy_bcm2712.h"
#include "guest_tree_bcm2712.h"

#include <stdint.h>

#include "address_space.h"
#include "devicetree.h"
#include "mmu.h"
#include "support.h"

/*
 * What only m68k drivers need which do not follow the guest tree. Emu68 itself uses none of it, so when the last of
 * these drivers is gone, this file can go as well.
 */

/*
 * The same registers at a second address, which m68k drivers have built in. All of them are inside of blocks which
 * platform_map_devices() maps.
 */
static const struct {
    uintptr_t phys;
    uint32_t virt;
    const char* name;
} LEGACY_ADDRESSES[] = {
    { 0x107c003000ULL, 0xf2003000u, "BCM2712 SysTimer" },   /* The 1 MHz timer */
    { 0x1f00108000ULL, 0xf2484000u, "BCM2712 RP1 APBS" },   /* Message interrupts of the RP1, for its xHCI */
    { 0x107d517000ULL, 0xf2517000u, "BCM2712 GIO_AON" },    /* Always-on GPIO controller, for the SD card */
    { 0x1000fff000ULL, 0xf2fff000u, "BCM2712 SDHCI" },      /* SD controller */
};

/* Every second address is for this many bytes */
#define LEGACY_ADDRESS_SIZE     0x1000u

/* Registers in more than one of the nodes below */
#define MAILBOX_VIRT            (SOC_VIRT + 0x00013880u)
#define RP1_MSIX_CFG(n)         (RP1_VIRT + 0x00108008u + 4u * (n))     /* Settings of message interrupt n */

/* Where the devices behind the RP1 see the memory: the high word of the PCI address */
#define RP1_DMA_HI              0x10u

#define LEGACY_MAILBOX          "bcm2712-mbox"
#define LEGACY_HVS              "bcm2712-hvs"

/* The most properties and cells in LEGACY_NODES */
#define LEGACY_PROPERTY_COUNT   5
#define LEGACY_CELL_COUNT       4

/*
 * Nodes in /emu68 for m68k drivers which do not read those of the firmware. All addresses in "reg" are m68k ones. The
 * interrupts are numbers of the GIC: 32 + SPI, and message n of the RP1 is SPI 128 + n.
 */
static const struct {
    const char* name;
    struct {
        const char* name;       /* NULL behind the last one */
        uint32_t count;         /* Number of cells */
        uint32_t cells[LEGACY_CELL_COUNT];
    } properties[LEGACY_PROPERTY_COUNT];
} LEGACY_NODES[] = {
    /* The large blocks as <high and low word of the host address, m68k address, size> */
    { "bcm2712-mmio", {
        { "rp1", 4, { 0x1fu, 0x00000000u, RP1_VIRT, 0x00400000u } },
        { "soc-vc7", 4, { 0x10u, 0x7c000000u, SOC_VIRT, 0x02000000u } },
        { "soc-axi", 4, { 0x10u, 0x00000000u, AXI_VIRT, 0x02000000u } },
    } },
    /* Hub, core, SMS and the power manager. Version 7.1 */
    { "bcm2712-v3d", {
        { "reg", 4, { V3D_HUB_VIRT, V3D_CORE_VIRT, V3D_SMS_VIRT + 0x800u, SOC_VIRT + 0x01200000u } },
        { "version", 1, { 71u } },
    } },
    /* bcm2712_add_legacy_nodes() adds what the registers say. "cfe-reg" are the camera ports of the RP1 */
    { LEGACY_HVS, {
        { "reg", 2, { SOC_VIRT + 0x00580000u, 0x0001a000u } },
        { "mbox-reg", 2, { MAILBOX_VIRT, 0x40u } },
        { "cfe-reg", 2, { RP1_VIRT + 0x00110000u, 0x00030000u } },
    } },
    /* Both controllers of the RP1, messages 31 and 36 */
    { "bcm2712-xhci", {
        { "reg", 4, { RP1_VIRT + 0x00200000u, 0x00010000u, RP1_VIRT + 0x00300000u, 0x00010000u } },
        { "gic-irqs", 2, { 191u, 196u } },
        { "dma-hi", 1, { RP1_DMA_HI } },
    } },
    /* Message 6. "phy-reset-regs" are the blocks of the RP1's GPIO bank 1: IO, RIO and pads */
    { "bcm2712-eth", {
        { "reg", 2, { RP1_VIRT + 0x00100000u, 0x00004000u } },
        { "phy-reset-regs", 3, { RP1_VIRT + 0x000d4000u, RP1_VIRT + 0x000e4000u, RP1_VIRT + 0x000f4000u } },
        { "gic-irq", 1, { 166u } },
        { "msix-set", 1, { RP1_MSIX_CFG(6u) } },
        { "dma-hi", 1, { RP1_DMA_HI } },
    } },
    /* The window, with its host and PCI address as <high low> */
    { "bcm2712-pcie1", {
        { "reg", 2, { AXI_VIRT + 0x00110000u, 0x00010000u } },
        { "bar-virt", 2, { PCIE1_WINDOW_VIRT, PCIE1_WINDOW_SIZE } },
        { "bar-phys", 2, { (uint32_t)(PCIE1_WINDOW_PHYS >> 32), (uint32_t)PCIE1_WINDOW_PHYS } },
        { "bar-bus", 2, { 0u, PCIE1_WINDOW_PCI } },
    } },
    /* Distributor and CPU interface */
    { "bcm2712-gic400", {
        { "reg", 4, { GIC_VIRT, 0x00001000u, GIC_VIRT + 0x1000u, 0x00002000u } },
    } },
    { LEGACY_MAILBOX, {
        { "#address-cells", 1, { 1u } },
        { "reg", 2, { MAILBOX_VIRT, 0x40u } },
    } },
    /* The USB OTG controller, SPI 73 */
    { "bcm2712-dwc2", {
        { "reg", 2, { AXI_VIRT + 0x00480000u, 0x00010000u } },
        { "gic-irq", 1, { 105u } },
        { "mailbox", 1, { MAILBOX_VIRT } },
        { "systimer", 1, { SOC_VIRT + 0x3000u } },
    } },
    /* The SD controller of the WiFi chip */
    { "bcm2712-sdio2", {
        { "reg", 2, { AXI_VIRT + 0x01100000u, 0x00001000u } },
        { "mbox-reg", 2, { MAILBOX_VIRT, 0x40u } },
        { "clock-hz", 1, { 200000000u } },
    } },
};

void bcm2712_map_legacy_addresses(void)
{
    /* mmu_map_device_at() does not map a block twice, so this goes around its list, and "ranges" does not have them */
    for (uint32_t i = 0; i < sizeof(LEGACY_ADDRESSES) / sizeof(LEGACY_ADDRESSES[0]); i++) {
        addressSpaceAllocFixed(LEGACY_ADDRESSES[i].virt, LEGACY_ADDRESS_SIZE, LEGACY_ADDRESSES[i].name);
        mmu_map(LEGACY_ADDRESSES[i].phys, LEGACY_ADDRESSES[i].virt, LEGACY_ADDRESS_SIZE,
                MMU_ACCESS | MMU_ALLOW_EL0 | MMU_ATTR_DEVICE, 0);
    }
}

/* Add a property with a list of numbers */
static void addCells(of_node_t* node, const char* name, const uint32_t* values, uint32_t count)
{
    uint32_t cells[LEGACY_CELL_COUNT];

    for (uint32_t i = 0; i < count; i++) {
        cells[i] = BE32(values[i]);
    }

    dt_add_property(node, name, cells, count * sizeof(uint32_t));
}

void bcm2712_add_legacy_nodes(uint32_t hvs_version, uint32_t hvs_cxm_size, uint32_t hvs_ubm_size)
{
    static const char mailbox_path[] = "/emu68/" LEGACY_MAILBOX;
    of_node_t* emu68 = dt_find_node("/emu68");

    for (uint32_t i = 0; i < sizeof(LEGACY_NODES) / sizeof(LEGACY_NODES[0]); i++) {
        of_node_t* node = dt_make_node(LEGACY_NODES[i].name);

        for (uint32_t p = 0; p < LEGACY_PROPERTY_COUNT && LEGACY_NODES[i].properties[p].name; p++) {
            addCells(node, LEGACY_NODES[i].properties[p].name, LEGACY_NODES[i].properties[p].cells,
                     LEGACY_NODES[i].properties[p].count);
        }
        dt_add_node(emu68, node);
    }

    of_node_t* hvs = dt_find_node("/emu68/" LEGACY_HVS);

    addCells(hvs, "version", &hvs_version, 1);
    addCells(hvs, "cxm-size", &hvs_cxm_size, 1);
    addCells(hvs, "ubm-size", &hvs_ubm_size, 1);

    /* Drivers which find the mailbox through this alias read "reg" without translating it */
    dt_set_property(dt_find_node("/aliases"), "mailbox", mailbox_path, sizeof(mailbox_path));
}
