/*
    Copyright © 2026 Lukasz Winczura <rondoval@gmail.com>
    Copyright © Emu68 contributors, see AUTHORS

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#pragma once

#include "devicetree.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * The firmware's device tree describes the machine as the ARM sees it. The m68k sees the devices where
 * Emu68 maps them. In the tree handed over to the m68k ("guest tree") the root address space is the m68k
 * one, so the "ranges" of a bus directly below the root has to list what is mapped, and where, and its
 * "dma-ranges" which part of the m68k memory, and which of the mapped devices, a device on that bus reaches.
 *
 * The order of the calls at boot:
 *  1. The board maps its devices in platform_map_devices(), with guestTreeMapBridge() for the window of a PCIe bridge.
 *     After that it calls guestTreeRewriteAllRanges().
 *  2. boot() maps the RAM and records in sys_memory how much of it, on some boards before step 1. Then it maps the
 *     memory set aside for m68k drivers (RTG, Unicam, CMA) and calls guestTreeAddReservedMemory() for each region.
 *  3. After platform_post_init() everything is mapped. boot() calls guestTreeSetMemory(), then platform_mark_devices()
 *     of the board, and guestTreeMarkComplete().
 *
 * Without a PiStorm the m68k does not get this tree but a copy of the firmware's blob. Step 1 is needed there too,
 * because Emu68 itself finds the interrupt controller through "ranges". What step 2 adds to the tree has no effect, and
 * step 3 is left out.
 */

// A device and the "status" its node gets, see guestTreeSetStatus()
struct DeviceStatus {
    const char* path;       // Path of the node
    const char* status;     // "okay" or "reserved"
};

// Pins of one GPIO controller whose numbers follow each other
struct PinRange {
    uint32_t first;         // Number of the first pin
    uint32_t count;         // Number of pins
};

/**
 * Maps the peripherals of the board for the m68k and rewrites the "ranges" to match, step 1 above. Every board with a
 * guest tree has its own. Call it once, with the tree of the firmware and after mmu_init().
 */
void platform_map_devices(void);

/**
 * Marks which devices and pins m68k drivers may use and which Emu68 keeps for itself, with guestTreeSetStatus() and
 * guestTreeReservePins(). Every board has its own. For a PiStorm only.
 */
void platform_mark_devices(void);

/**
 * Rewrites the parent addresses in the "ranges" of every bus below the root from host physical to m68k addresses. The
 * child addresses stay, as the devices on the bus use them in their "reg".
 *
 * Every record is replaced by one record for each block mapped with mmu_map_device() or mmu_map_device_at() which
 * overlaps it, cut to the overlap, in the order of host physical addresses. If nothing is left, the property is
 * removed: the bus has no address the m68k could use. An empty "ranges" (child and parent addresses are equal) is not
 * touched.
 *
 * Call it once, with the "ranges" of the firmware and after everything on the buses is mapped.
 */
void guestTreeRewriteAllRanges(void);

/**
 * Maps the window of a PCIe host bridge to its devices for the m68k, and writes the windows a driver has to program
 * into the bridge. "ranges" gets one record, the mapped window. "dma-ranges" gets the window from the PCI devices to
 * the first 2 GB of memory, where a PCI address is equal to the m68k address. If the firmware's "dma-ranges" has a
 * record for the registers of the bridge's "msi-parent", it follows unchanged: devices send their messages (MSI) there.
 *
 * The parent addresses in "ranges" stay host physical: a driver writes them into the registers of the bridge. The
 * m68k address follows from the record of the bus the bridge is on.
 *
 * @param bridge Node of the bridge, with the "ranges" and "dma-ranges" of the firmware. If it has only
 *               one of them, the other is not added
 * @param window The window to the PCI devices: child is the PCI address, parent the host physical one, and the first
 *               of the cells is the kind of the address space
 * @param virt m68k address for the window, or AS_INVALID to choose any
 * @return m68k address of the window, or AS_INVALID if it could not be mapped. The tree is not changed then
 */
uint32_t guestTreeMapBridge(of_node_t* bridge, const struct BusRange* window, uint32_t virt);

/**
 * Adds a child of "/reserved-memory" for a region of memory which Emu68 took out of "/memory". A driver finds it by
 * its "compatible". The region has to be mapped with its m68k address equal to the host physical one. Call it before
 * guestTreeSetMemory(), which counts the region as memory of the m68k when it rewrites the "dma-ranges".
 *
 * @param name Name of the node, without the address
 * @param base Address of the region. Nothing happens if it is 0: Emu68 found no place for the region then
 * @param size Size of the region. Nothing happens if it is 0
 * @param compatible Value of "compatible", one string or several, each with its zero at the end
 * @param compatible_length Length of all these strings, zeros included
 * @param cache Value of "emu68,cache", how the m68k caches the region: "write-through" or "uncached"
 */
void guestTreeAddReservedMemory(const char* name, uint32_t base, uint32_t size, const char* compatible,
                                uint32_t compatible_length, const char* cache);

/**
 * Sets the "status" of devices. "okay" is for one m68k drivers use, as the firmware's tree has some of these disabled,
 * for example the HVS. "reserved" means that the device works, but Emu68 keeps it for itself. Nodes below a device
 * have their own "status" and are not changed.
 *
 * @param devices Array of the devices. One whose node does not exist is skipped
 * @param count Number of entries in the array
 */
void guestTreeSetStatus(const struct DeviceStatus* devices, uint32_t count);

/**
 * Writes "gpio-reserved-ranges", the pins Emu68 keeps for itself. The controller itself stays free for drivers
 * which use other pins.
 *
 * @param path Path of the GPIO controller. Nothing happens if it does not exist
 * @param pins Array of the pins to reserve
 * @param count Number of entries in the array
 */
void guestTreeReservePins(const char* path, const struct PinRange* pins, uint32_t count);

/**
 * Makes the tree match the memory of the m68k: "/memory" lists the RAM which is mapped, and "/reserved-memory" loses
 * the nodes for memory the m68k does not see at the same address. The "dma-ranges" of the buses below the root are cut
 * to the span from the lowest to the highest address of that RAM and the regions of guestTreeAddReservedMemory(). After
 * that follow the parts which lead to devices mapped with mmu_map_device(), at their m68k addresses.
 *
 * Call it once, after everything is mapped, including what only the board maps, like the memory of the VideoCore on a
 * Pi 4.
 */
void guestTreeSetMemory(void);

/**
 * Sets "guest-ranges" in "/emu68" to 1. It tells the drivers that the tree describes the machine as the m68k sees it.
 * Call it last.
 */
void guestTreeMarkComplete(void);

#ifdef __cplusplus
}
#endif
