/*
    Copyright © 2026 Lukasz Winczura <rondoval@gmail.com>
    Copyright © Emu68 contributors, see AUTHORS

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#include "guest_tree.h"

#include <stdint.h>
#include <stdio.h>

#include "address_space.h"
#include "device_map.h"
#include "devicetree.h"
#include "mmu.h"
#include "support.h"
#include "tlsf.h"

// The m68k has 32 bit addresses
#define ADDRESS_LIMIT           0x100000000ULL

// Memory a PCIe device reaches. The bridge takes a power of two only, and 4 GiB would cover the PCI address
// of the outbound window (0xc0000000). Drivers copy what is above
#define PCIE_INBOUND_SIZE       0x80000000

// All memory of the m68k is between these two addresses, Emu68's own regions included. Empty at first
static struct {
    uint64_t start;
    uint64_t end;           // Address behind the last byte
} memory_span = { .start = UINT64_MAX, .end = 0 };

/*
 * The value of "reg" in a node which describes RAM: "/memory" or a child of "/reserved-memory". It is a list of
 * records, each with the address and the size of one block.
 */
struct MemoryList {
    const uint32_t* cells;      // The first record. NULL if there is no "reg"
    uint32_t count;             // Number of records
    uint32_t address_cells;     // Cells of an address
    uint32_t size_cells;        // Cells of a size
};

/*
 * Set the "ranges" or "dma-ranges" of a bus to the first count records in the buffer, or remove the property if there
 * are none: an empty one would mean that child and parent addresses are equal.
 */
static void setBusRanges(of_node_t* bus, const char* propname, const uint32_t* records, uint32_t count,
                         uint32_t record_cells)
{
    if (count) {
        dt_set_property(bus, propname, records, count * record_cells * sizeof(uint32_t));
    } else {
        dt_rem_property(bus, dt_find_property(bus, propname));
    }
}

/*
 * Split one record of "ranges" or "dma-ranges" into the parts which are mapped, and give each its m68k address. Where
 * to cut follows from the list of mmu_map_device(): the record gets one part for each block in the list which overlaps
 * it, and the part is the overlap of the two. The child address is the one used on the bus, in "ranges" the one the
 * devices have in their "reg", so it has to keep its distance from the start of the record. For example the firmware of
 * the Pi 5 has one record in the "ranges" of /soc:
 * child 0, parent 0x1000000000, size 2 GB. Two of the blocks in it become:
 *
 *   mapped block                                    part of the record
 *   0x1000000000, 32 MB, m68k address 0xf6000000    child 0x00000000, parent 0xf6000000, size 32 MB
 *   0x107c000000, 32 MB, m68k address 0xf4000000    child 0x7c000000, parent 0xf4000000, size 32 MB
 *
 * Returns the number of records written to out, which may be NULL to count them only.
 */
static uint32_t splitRecord(const struct BusRanges* ranges, uint32_t index, uint32_t* out)
{
    const struct BusRange stock = dt_read_bus_range(ranges, index);
    const uint64_t end = stock.parent + stock.size;
    uint64_t position = stock.parent;
    uint32_t count = 0;

    // Go from one mapped block to the next, by host physical address. What is not mapped between them is left out
    while (position < end) {
        const struct MappedDevice* device = mmu_find_mapped_device(position, end);
        if (!device) {
            break;
        }

        // The overlap starts at the higher one of the two starts and ends at the lower one of the two ends
        const uint64_t device_end = device->phys + device->size;
        const uint64_t part_start = device->phys > position ? device->phys : position;
        const uint64_t part_end = device_end < end ? device_end : end;

        if (out) {
            // The child address stays the one the bus uses, the parent address becomes the one of the m68k
            const struct BusRange part = {
                .cells = stock.cells,
                .child = stock.child + (part_start - stock.parent),
                .parent = device->virt + (part_start - device->phys),
                .size = part_end - part_start,
            };
            out = dt_write_bus_range(ranges, out, &part);
        }

        count++;
        position = part_end;
    }

    return count;
}

// Rewrite the "ranges" of one bus below the root, see guestTreeRewriteAllRanges()
static void rewriteRanges(of_node_t* bus)
{
    struct BusRanges stock;
    uint32_t mapped = 0;

    if (!dt_get_bus_ranges(bus, "ranges", &stock)) {
        return;
    }

    // Count the new records first, to know how much space they need
    for (uint32_t i = 0; i < stock.count; i++) {
        mapped += splitRecord(&stock, i, NULL);
    }

    // One more than needed, so that the size is never 0
    uint32_t* guest = tlsf_malloc(tlsf, (mapped + 1) * stock.record_cells * sizeof(uint32_t));
    uint32_t* out = guest;

    for (uint32_t i = 0; i < stock.count; i++) {
        out += splitRecord(&stock, i, out) * stock.record_cells;
    }

    setBusRanges(bus, "ranges", guest, mapped, stock.record_cells);
    tlsf_free(tlsf, guest);
}

// Rewrite the "ranges" of every bus below the root, so that they lead to m68k addresses
void guestTreeRewriteAllRanges(void)
{
    for (of_node_t* bus = dt_find_node("/")->on_children; bus; bus = bus->on_next) {
        rewriteRanges(bus);
    }
}

/*
 * Rewrite the "dma-ranges" of one bus below the root to what its devices reach of the memory and the registers the m68k
 * sees. The memory comes first, as some drivers read only the first record: of every record of the firmware that part
 * stays which is between memory_start and memory_end, the address behind the last byte. The registers are those mapped
 * with mmu_map_device(), at their m68k addresses. A DMA controller reaches them to feed another device, for example the
 * HDMI audio.
 */
static void rewriteDmaRanges(of_node_t* bus, uint64_t memory_start, uint64_t memory_end)
{
    struct BusRanges stock;
    uint32_t memory_records = 0;
    uint32_t register_records = 0;

    if (!dt_get_bus_ranges(bus, "dma-ranges", &stock)) {
        return;
    }

    // Find out how many records the registers need. For the memory it is at most one per record of the firmware
    for (uint32_t i = 0; i < stock.count; i++) {
        register_records += splitRecord(&stock, i, NULL);
    }

    // One more than needed, so that the size is never 0
    uint32_t* guest = tlsf_malloc(tlsf, (stock.count + register_records + 1) * stock.record_cells * sizeof(uint32_t));
    uint32_t* out = guest;

    // Write the records for the memory. Those for registers are left out here: their addresses are not in the memory
    for (uint32_t i = 0; i < stock.count; i++) {
        struct BusRange range = dt_read_bus_range(&stock, i);

        // The part of the record which is inside the memory
        const uint64_t range_end = range.parent + range.size;
        const uint64_t part_start = range.parent > memory_start ? range.parent : memory_start;
        const uint64_t part_end = range_end < memory_end ? range_end : memory_end;

        if (part_start < part_end) {
            // Cut off at the start, the child address moves as far as the parent address
            range.child += part_start - range.parent;
            range.parent = part_start;
            range.size = part_end - part_start;
            out = dt_write_bus_range(&stock, out, &range);
            memory_records++;
        }
    }

    // Write the records for the registers. Those for memory are left out here: no device is mapped at their addresses
    for (uint32_t i = 0; i < stock.count; i++) {
        const uint32_t written = splitRecord(&stock, i, out);

        // The next records go behind the ones just written
        out += written * stock.record_cells;
    }

    setBusRanges(bus, "dma-ranges", guest, memory_records + register_records, stock.record_cells);
    tlsf_free(tlsf, guest);
}

// Rewrite the "dma-ranges" of every bus below the root, see rewriteDmaRanges(). A bus further down needs no change: its
// records lead to addresses of its parent bus, and from there the way is through the records written here
static void rewriteAllDmaRanges(uint64_t memory_start, uint64_t memory_end)
{
    for (of_node_t* bus = dt_find_node("/")->on_children; bus; bus = bus->on_next) {
        rewriteDmaRanges(bus, memory_start, memory_end);
    }
}

/*
 * The interrupt controller which takes the messages (MSI) of the devices behind a bridge, if it is on the same bus
 * as the bridge: true, and the address of its registers. For many bridges that is the bridge itself, which needs no
 * record in "dma-ranges" for it.
 */
static bool getMessageController(of_node_t* bridge, uint64_t* address)
{
    const uint32_t phandle = dt_get_property_value_u32(bridge, "msi-parent", 0, FALSE);
    of_node_t* controller = phandle ? dt_find_node_by_phandle(phandle) : NULL;

    if (!controller || controller->on_parent != bridge->on_parent) {
        return false;
    }

    const of_property_t* reg = dt_find_property(controller, "reg");
    const uint32_t address_cells =
        dt_get_property_value_u32(controller->on_parent, "#address-cells", DT_DEFAULT_ADDRESS_CELLS, FALSE);

    if (!reg || reg->op_length < address_cells * sizeof(uint32_t)) {
        return false;
    }
    *address = dt_read_cells(reg->op_value, address_cells);

    return true;
}

// Write the "ranges" of a PCIe bridge: one record, the window to the PCI devices
static void setBridgeRanges(of_node_t* bridge, const struct BusRange* window)
{
    struct BusRanges stock;

    if (!dt_get_bus_ranges(bridge, "ranges", &stock)) {
        return;
    }

    uint32_t* record = tlsf_malloc(tlsf, stock.record_cells * sizeof(uint32_t));

    dt_write_bus_range(&stock, record, window);
    setBusRanges(bridge, "ranges", record, 1, stock.record_cells);
    tlsf_free(tlsf, record);
}

/*
 * Write the "dma-ranges" of a PCIe bridge: the window from the PCI devices to the memory, then the firmware's record
 * for the controller which takes their messages, if there is one.
 */
static void setBridgeDmaRanges(of_node_t* bridge)
{
    struct BusRanges stock;

    if (!dt_get_bus_ranges(bridge, "dma-ranges", &stock) || !stock.count) {
        return;
    }

    // A PCI address has three cells. The first one is the kind of the address space, the firmware knows which one fits
    uint32_t cells[] = { stock.records[0] & BE32(PCI_SPACE_MASK), 0, 0 };
    // PCI address equal to m68k address, instead of the offset the firmware may have chosen
    const struct BusRange memory = { .cells = cells, .child = 0, .parent = 0, .size = PCIE_INBOUND_SIZE };

    uint64_t controller_address = 0;
    const bool has_controller = getMessageController(bridge, &controller_address);

    uint32_t* guest = tlsf_malloc(tlsf, (stock.count + 1) * stock.record_cells * sizeof(uint32_t));
    uint32_t* out = dt_write_bus_range(&stock, guest, &memory);
    uint32_t count = 1;

    for (uint32_t i = 0; i < stock.count; i++) {
        const struct BusRange range = dt_read_bus_range(&stock, i);

        if (has_controller && range.parent == controller_address) {
            out = dt_write_bus_range(&stock, out, &range);
            count++;
        }
    }

    setBusRanges(bridge, "dma-ranges", guest, count, stock.record_cells);
    tlsf_free(tlsf, guest);
}

// Map the window of a PCIe bridge to its devices, and write this window and the one to the memory into the tree
uint32_t guestTreeMapBridge(of_node_t* bridge, const struct BusRange* window, uint32_t virt)
{
    const uint32_t mapped = mmu_map_device_at(window->parent, window->size, virt, bridge->on_name);

    if (mapped != AS_INVALID) {
        setBridgeRanges(bridge, window);
        setBridgeDmaRanges(bridge);
    }

    return mapped;
}

// Make the span large enough to contain a block of memory
static void widenMemorySpan(uint64_t base, uint64_t size)
{
    if (base < memory_span.start) {
        memory_span.start = base;
    }
    if (base + size > memory_span.end) {
        memory_span.end = base + size;
    }
}

// Get the "reg" of a node which describes RAM. The list is empty if the node or its "reg" does not exist
static struct MemoryList getMemoryList(of_node_t* node)
{
    const of_property_t* reg = dt_find_property(node, "reg");
    struct MemoryList list = { .cells = NULL, .count = 0, .address_cells = 0, .size_cells = 0 };

    if (reg) {
        list.cells = reg->op_value;
        list.address_cells =
            dt_get_property_value_u32(node->on_parent, "#address-cells", DT_DEFAULT_ADDRESS_CELLS, FALSE);
        list.size_cells = dt_get_property_value_u32(node->on_parent, "#size-cells", DT_DEFAULT_SIZE_CELLS, FALSE);

        const uint32_t record_size = (list.address_cells + list.size_cells) * sizeof(uint32_t);

        list.count = record_size ? reg->op_length / record_size : 0;
    }

    return list;
}

// Read one record. It does not say how much of the block is mapped, so mb_SizeMapped is 0
static struct MemoryBlock readMemoryBlock(const struct MemoryList* list, uint32_t index)
{
    const uint32_t* cells = list->cells + index * (list->address_cells + list->size_cells);
    const struct MemoryBlock block = {
        .mb_Base = dt_read_cells(cells, list->address_cells),
        .mb_Size = dt_read_cells(cells + list->address_cells, list->size_cells),
    };

    return block;
}

// List in "/memory" what is mapped for the m68k, instead of what is installed
static void writeMemoryNode(void)
{
    of_node_t* memory = dt_find_node("/memory");
    const struct MemoryList installed = getMemoryList(memory);
    const uint32_t record_cells = installed.address_cells + installed.size_cells;

    if (!installed.count) {
        return;
    }

    uint32_t* records = tlsf_malloc(tlsf, installed.count * record_cells * sizeof(uint32_t));
    uint32_t* out = records;
    uint32_t count = 0;

    // mmu_init() made one entry in sys_memory for each record, in the same order, and the number of records has not
    // changed since. Blocks which are not mapped are left out
    for (uint32_t i = 0; i < installed.count; i++) {
        const struct MemoryBlock* block = &sys_memory[i];

        if (block->mb_SizeMapped) {
            dt_write_cells(out, installed.address_cells, block->mb_Base);
            dt_write_cells(out + installed.address_cells, installed.size_cells, block->mb_SizeMapped);
            out += record_cells;
            count++;
            widenMemorySpan(block->mb_Base, block->mb_SizeMapped);
        }
    }

    dt_set_property(memory, "reg", records, count * record_cells * sizeof(uint32_t));
    tlsf_free(tlsf, records);
}

// Check that the m68k address of every byte is equal to the host physical one
static bool isMappedInPlace(const struct MemoryBlock* block)
{
    // Compared like this because the end address could overflow
    if (block->mb_Size == 0 || block->mb_Base >= ADDRESS_LIMIT || block->mb_Size > ADDRESS_LIMIT - block->mb_Base) {
        return false;
    }

    const uintptr_t end = block->mb_Base + block->mb_Size;

    for (uintptr_t page = block->mb_Base & ~(AS_PAGE_SIZE - 1); page < end; page += AS_PAGE_SIZE) {
        if (mmu_virt2phys(page) != page) {
            return false;
        }
    }

    return true;
}

// Check that the m68k sees all RAM a node describes, at the addresses in its "reg". False if there is no "reg"
static bool isVisibleMemory(of_node_t* node)
{
    const struct MemoryList list = getMemoryList(node);

    for (uint32_t i = 0; i < list.count; i++) {
        const struct MemoryBlock block = readMemoryBlock(&list, i);

        if (!isMappedInPlace(&block)) {
            return false;
        }
    }

    return list.count != 0;
}

// Remove the properties of a node like "/aliases" whose value is the path of the given node or of one below it
static void removePathsTo(const of_node_t* node, const char* list_path)
{
    of_node_t* list = dt_find_node(list_path);
    of_property_t* next;

    for (of_property_t* p = list ? list->on_properties : NULL; p; p = next) {
        const of_node_t* target = p->op_length ? dt_find_node(p->op_value) : NULL;

        next = p->op_next;
        // Go up from the node the path leads to, until the given node or past the root
        while (target && target != node) {
            target = target->on_parent;
        }
        if (target == node) {
            dt_rem_property(list, p);
        }
    }
}

/*
 * Remove the children of "/reserved-memory" which are of no use for the m68k: the firmware lists memory there by
 * host physical address. Emu68's own regions stay, they are mapped in place. Call it after everything is mapped.
 */
static void removeHiddenMemory(void)
{
    of_node_t* reserved = dt_find_node("/reserved-memory");
    of_node_t* next;

    for (of_node_t* child = reserved ? reserved->on_children : NULL; child; child = next) {
        next = child->on_next;
        if (!isVisibleMemory(child)) {
            kprintf("[BOOT] Reserved memory %s is not visible for m68k, removed\n", child->on_name);
            // The paths first, they are looked up in the tree
            removePathsTo(child, "/aliases");
            removePathsTo(child, "/__symbols__");
            dt_rem_node(child);
        }
    }
}

/*
 * Find "/reserved-memory" or create it, with the three properties it needs to have. Its addresses are those of the
 * root: that is what the empty "ranges" means, and why it has the same cell counts.
 */
static of_node_t* getReservedMemory(void)
{
    of_node_t* reserved = dt_find_node("/reserved-memory");

    if (!reserved) {
        of_node_t* root = dt_find_node("/");
        const uint32_t address_cells =
            BE32(dt_get_property_value_u32(root, "#address-cells", DT_DEFAULT_ADDRESS_CELLS, FALSE));
        const uint32_t size_cells =
            BE32(dt_get_property_value_u32(root, "#size-cells", DT_DEFAULT_SIZE_CELLS, FALSE));

        reserved = dt_make_node("reserved-memory");
        dt_add_property(reserved, "#address-cells", &address_cells, sizeof(address_cells));
        dt_add_property(reserved, "#size-cells", &size_cells, sizeof(size_cells));
        dt_add_property(reserved, "ranges", NULL, 0);
        dt_add_node(root, reserved);
    }

    return reserved;
}

// Add a node to "/reserved-memory" for a region Emu68 set aside, and count the region as memory of the m68k
void guestTreeAddReservedMemory(const char* name, uint32_t base, uint32_t size, const char* compatible,
                                uint32_t compatible_length, const char* cache)
{
    if (!base || !size) {
        return;
    }

    of_node_t* reserved = getReservedMemory();
    const uint32_t address_cells =
        dt_get_property_value_u32(reserved, "#address-cells", DT_DEFAULT_ADDRESS_CELLS, FALSE);
    const uint32_t size_cells = dt_get_property_value_u32(reserved, "#size-cells", DT_DEFAULT_SIZE_CELLS, FALSE);
    const uint32_t reg_size = (address_cells + size_cells) * sizeof(uint32_t);
    uint32_t* reg = tlsf_malloc(tlsf, reg_size);
    char node_name[32];

    dt_write_cells(reg, address_cells, base);
    dt_write_cells(reg + address_cells, size_cells, size);
    sprintf(node_name, "%s@%x", name, base);

    of_node_t* node = dt_make_node(node_name);

    dt_add_property(node, "compatible", compatible, compatible_length);
    dt_add_property(node, "reg", reg, reg_size);
    // This memory is not for general use, only for the driver it is meant for
    dt_add_property(node, "no-map", NULL, 0);
    dt_add_property(node, "emu68,cache", cache, strlen(cache) + 1);
    dt_add_node(reserved, node);
    widenMemorySpan(base, size);

    tlsf_free(tlsf, reg);
}

// Mark which devices m68k drivers may use, and which of them Emu68 uses itself
void guestTreeSetStatus(const struct DeviceStatus* devices, uint32_t count)
{
    for (uint32_t i = 0; i < count; i++) {
        dt_set_property(dt_find_node(devices[i].path), "status", devices[i].status, strlen(devices[i].status) + 1);
    }
}

// List the pins of a GPIO controller which m68k drivers have to leave alone
void guestTreeReservePins(const char* path, const struct PinRange* pins, uint32_t count)
{
    const uint32_t size = count * 2 * sizeof(uint32_t);
    uint32_t* cells = tlsf_malloc(tlsf, size);

    // Two cells for each range: the first pin and the number of pins
    for (uint32_t i = 0; i < count; i++) {
        dt_write_cells(cells + 2 * i, 1, pins[i].first);
        dt_write_cells(cells + 2 * i + 1, 1, pins[i].count);
    }

    dt_set_property(dt_find_node(path), "gpio-reserved-ranges", cells, size);
    tlsf_free(tlsf, cells);
}

// Make the tree match the memory of the m68k. Everything has to be mapped before
void guestTreeSetMemory(void)
{
    // This is the first step because it completes the span, which the last one needs
    writeMemoryNode();
    removeHiddenMemory();
    rewriteAllDmaRanges(memory_span.start, memory_span.end);
}

// Tell the drivers that the tree describes the machine as the m68k sees it
void guestTreeMarkComplete(void)
{
    const uint32_t revision = BE32(1);

    dt_set_property(dt_find_node("/emu68"), "guest-ranges", &revision, sizeof(revision));

    kprintf("[BOOT] Guest tree complete, m68k memory: %p-%p\n", memory_span.start, memory_span.end - 1);
}
