/*
    Copyright © 2019 Michal Schulz <michal.schulz@gmx.de>
    Copyright © 2026 Lukasz Winczura <rondoval@gmail.com>
    Copyright © Emu68 contributors, see AUTHORS

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#include "guest_tree.h"

#include <stdint.h>

#include "address_space.h"
#include "device_map.h"
#include "devicetree.h"
#include "support.h"

/*
 * The guest tree of BCM2837 (Pi 3, Zero 2 W) and BCM2711 (Pi 4, CM4). One kernel serves both, so what to map is read
 * from the firmware's tree.
 */

// m68k address of the main peripherals. Way too many drivers have it built in
#define PERIPHERALS_VIRT        0xf2000000

// Size of the PCIe window if /emu68 has no "pcie-window-size". The firmware's window is much larger than what the m68k
// can spare
#define PCIE_WINDOW_SIZE        0x04000000

// The buses below the root, in the order they are mapped
static const struct {
    const char* path;
    uint32_t first_virt;        // m68k address of the first record, AS_INVALID to choose any
    bool skip_identity;         // Skip records with equal child and parent address: these are RAM and PCIe
} BUSES[] = {
    { "/soc", PERIPHERALS_VIRT, false },
    { "/scb", AS_INVALID, true },
    { "/emmc2bus", AS_INVALID, false },
    { "/v3dbus", AS_INVALID, false },
};

// The devices m68k drivers use although the firmware's tree may have them disabled, and those Emu68 keeps for itself
static const struct DeviceStatus DEVICE_STATUS[] = {
    { "/soc/timer@7e003000", "okay" },
    { "/soc/hvs@7e400000", "okay" },    // The display's scaler, for the drivers of the graphics card and the camera
#ifndef PISTORM_ANY_MODEL
    { "/soc/serial@7e201000", "reserved" },     // The log
#endif
};

#ifdef PISTORM_ANY_MODEL
/*
 * GPIO 0 to 27 are the bus, the firmware loader and the log. The PiStorm protocol writes the function of pins 0 to
 * 29 with every change of the bus direction, so the last two are not free either.
 */
static const struct PinRange RESERVED_PINS[] = { { 0, 30 } };
#else
// The log is on GPIO 14 and 15
static const struct PinRange RESERVED_PINS[] = { { 14, 2 } };
#endif

// Map a range, from start to the address behind its last byte, but leave out what is mapped already. The buses share
// most of the peripherals, so an earlier bus may have mapped a part of it or all
static void mapUncovered(uintptr_t start, uintptr_t end, const char* name)
{
    uintptr_t position = start;

    while (position < end) {
        // The first block from here on which is mapped already
        const struct MappedDevice* mapped = mmu_find_mapped_device(position, end);

        if (!mapped) {
            mmu_map_device(position, end - position, name);
            return;
        }

        // Map the gap before that block, if there is one, and go on behind the block
        if (position < mapped->phys) {
            mmu_map_device(position, mapped->phys - position, name);
        }
        position = mapped->phys + mapped->size;
    }
}

// Map everything the "ranges" of a bus list. See BUSES for the parameters
static void mapBus(const char* path, uint32_t first_virt, bool skip_identity)
{
    of_node_t* bus = dt_find_node(path);
    struct BusRanges ranges;

    if (!bus || !dt_get_bus_ranges(bus, "ranges", &ranges)) {
        return;
    }

    for (uint32_t i = 0; i < ranges.count; i++) {
        const struct BusRange range = dt_read_bus_range(&ranges, i);

        if (skip_identity && range.child == range.parent) {
            continue;
        }

        if (i == 0 && first_virt != AS_INVALID) {
            mmu_map_device_at(range.parent, range.size, first_virt, bus->on_name);
        } else {
            mapUncovered(range.parent, range.parent + range.size, bus->on_name);
        }
    }
}

// Find the node of the PCIe bridge. NULL if there is none, as on a Pi 3
static of_node_t* findPcieBridge(void)
{
    const of_property_t* alias = dt_find_property(dt_find_node("/aliases"), "pcie0");

    return alias && alias->op_length ? dt_find_node(alias->op_value) : NULL;
}

// Find the window the m68k gets: the first one for 32-bit memory which is not prefetchable
static bool findPcieWindow(const struct BusRanges* ranges, struct BusRange* window)
{
    for (uint32_t i = 0; i < ranges->count; i++) {
        *window = dt_read_bus_range(ranges, i);

        const uint32_t space = BE32(window->cells[0]);

        if ((space & PCI_SPACE_MASK) == PCI_SPACE_MEM32 && !(space & PCI_PREFETCHABLE)) {
            return true;
        }
    }

    return false;
}

// Write the same window once more, for drivers which do not read it from the "ranges" of the bridge and of its bus
static void setLegacyPcieProperties(of_node_t* bridge, const struct BusRange* window, uint32_t virt)
{
    uint32_t cells[2];

    dt_write_cells(cells, 2, window->parent);
    dt_set_property(bridge, "emu68,pci-mmio-phys", cells, 2 * sizeof(uint32_t));
    dt_write_cells(cells, 1, virt);
    dt_set_property(bridge, "emu68,pci-mmio-virt", cells, sizeof(uint32_t));
    dt_write_cells(cells, 1, window->size);
    dt_set_property(bridge, "emu68,pci-mmio-size", cells, sizeof(uint32_t));
}

// Map the window of the PCIe bridge with the size set in /emu68
static void mapPcieWindow(void)
{
    of_node_t* bridge = findPcieBridge();
    struct BusRanges ranges;
    struct BusRange window;

    if (!bridge) {
        kprintf("[PCIE] No PCIe node, skipping\n");
        return;
    }

    if (!dt_get_bus_ranges(bridge, "ranges", &ranges) || !findPcieWindow(&ranges, &window)) {
        kprintf("[PCIE] FATAL: Unable to find a memory window of the PCIe bridge\n");
        return;
    }

    window.size = dt_get_property_value_u32(dt_find_node("/emu68"), "pcie-window-size", PCIE_WINDOW_SIZE, FALSE);

    const uint32_t virt = guestTreeMapBridge(bridge, &window, AS_INVALID);

    if (virt != AS_INVALID) {
        setLegacyPcieProperties(bridge, &window, virt);
    }
}

// Map the peripherals and the PCIe window, and rewrite the "ranges" of the buses to match
void platform_map_devices(void)
{
    for (uint32_t i = 0; i < sizeof(BUSES) / sizeof(BUSES[0]); i++) {
        mapBus(BUSES[i].path, BUSES[i].first_virt, BUSES[i].skip_identity);
    }

    mapPcieWindow();
    guestTreeRewriteAllRanges();
}

// Mark which devices m68k drivers may use and which pins they have to leave alone
void platform_mark_devices(void)
{
    guestTreeSetStatus(DEVICE_STATUS, sizeof(DEVICE_STATUS) / sizeof(DEVICE_STATUS[0]));
    guestTreeReservePins("/soc/gpio@7e200000", RESERVED_PINS, sizeof(RESERVED_PINS) / sizeof(RESERVED_PINS[0]));
}
