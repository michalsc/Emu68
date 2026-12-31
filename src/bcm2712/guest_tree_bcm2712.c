/*
    Copyright © 2025-2026 Claude Schwarz <claude.schwarz@gmail.com>
    Copyright © 2026 Lukasz Winczura <rondoval@gmail.com>
    Copyright © Emu68 contributors, see AUTHORS

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#include "guest_tree.h"
#include "guest_tree_bcm2712.h"

#include <stdint.h>

#include "address_space.h"
#include "device_map.h"
#include "devicetree.h"
#include "support.h"
#include "tlsf.h"

/*
 * The guest tree of BCM2712 (Pi 5, CM5).
 */

/*
 * What the m68k sees besides the window of PCIe1, and where. On other boards this comes from the "ranges" of the
 * firmware's tree. Here they cover more than 100 GiB, and m68k has 2 GiB of addresses for all devices.
 *
 * The addresses are fixed because the nodes below /emu68 and drivers in use have them built in.
 */
static const struct {
    uintptr_t phys;
    uint32_t size;
    uint32_t virt;
    const char* name;
} DEVICES[] = {
    { 0x1f00000000ULL, 0x00400000u, RP1_VIRT, "BCM2712 RP1" },
    { 0x107c000000ULL, 0x02000000u, SOC_VIRT, "BCM2712 VC7/SoC" },     /* HDMI, HVS, mailbox, timer, GPIO */
    { 0x1000000000ULL, 0x02000000u, AXI_VIRT, "BCM2712 Main-AXI" },    /* DMA, PCIe bridges, DWC2, SD, SDIO */
    { 0x107fff9000ULL, 0x00003000u, GIC_VIRT, "BCM2712 GIC-400" },
    { 0x1002000000ULL, 0x00004000u, V3D_HUB_VIRT, "BCM2712 V3D 7.1 hub" },
    { 0x1002008000ULL, 0x00006000u, V3D_CORE_VIRT, "BCM2712 V3D 7.1 core" },
    { 0x1002030000ULL, 0x00001000u, V3D_SMS_VIRT, "BCM2712 V3D 7.1 SMS" },
};

#define RP1                     "/axi/pcie@1000120000/rp1"
#define SOC                     "/soc@107c000000"

/* The activity LED, "gpios" is <&controller pin flags>. It is on this pin of the always-on controller */
#define ACT_LED                 "/leds/led-act"
#define ACT_LED_PIN             9
#define GPIO_ACTIVE_LOW         1

/*
 * The devices m68k drivers use although the firmware's tree has them disabled, and those Emu68 keeps for itself, so no
 * driver may touch them. On the RP1 the reserved ones are only those listed here, all others are for m68k.
 */
static const struct DeviceStatus DEVICE_STATUS[] = {
    { "/hvs", "okay" },                                 /* The display's scaler, for the graphics card's driver */
    { "/axi/pcie@1000120000", "reserved" },             /* PCIe2, link to the RP1: a reset stops all devices there */
    { "/axi/msi-controller@1000130000", "reserved" },   /* MIP0, turns messages of the RP1 into interrupts */
    { SOC "/serial@7d001000", "reserved" },             /* The log */
#ifdef PISTORM_ANY_MODEL
    { RP1 "/pio@178000", "reserved" },                  /* Runs the protocol of the PiStorm bus */
    { RP1 "/mailbox@8000", "reserved" },                /* To the RP1's firmware, sets the PIO up at every reset */
    { RP1 "/pwm@9c000", "reserved" },                   /* Speed of the fan */
    { "/cooling_fan", "reserved" },                     /* The fan itself, Emu68 controls it with the PWM */
    { "/rp1_firmware", "reserved" },                    /* Used through the mailbox */
#endif
};

#ifdef PISTORM_ANY_MODEL
/* GPIO 0 to 27 are the bus and the firmware loader, 29 is the speed signal of the fan and 45 its PWM */
static const struct PinRange RESERVED_PINS[] = { { 0, 28 }, { 29, 1 }, { 45, 1 } };

/*
 * The free channels of the RP1's DMA controller, which has 8. The one missing is the second, the controller calls
 * it 2: it fills the ring with the answers of the PiStorm bus.
 */
#define RP1_FREE_DMA_CHANNELS   0xfdu
#endif

/* Map the window of PCIe1 */
static void mapPcie1Window(void)
{
    uint32_t space[] = { BE32(PCI_SPACE_MEM32), 0, 0 };
    const struct BusRange window = {
        .cells = space,
        .child = PCIE1_WINDOW_PCI,
        .parent = PCIE1_WINDOW_PHYS,
        .size = PCIE1_WINDOW_SIZE,
    };
    of_node_t* bridge = dt_find_node("/axi/pcie@1000110000");

    if (bridge) {
        guestTreeMapBridge(bridge, &window, PCIE1_WINDOW_VIRT);
    }
}

/*
 * Some drivers translate the address of the system timer with the first record of its bus, whatever that record covers.
 * The firmware has one record for the whole bus. Of the several it became, the one with the timer has to be the first.
 */
static void putLegacyTimerRecordFirst(void)
{
    const of_property_t* timer_reg = dt_find_property(dt_find_node(SOC "/timer@7c003000"), "reg");
    struct BusRanges ranges;

    if (!timer_reg || !dt_get_bus_ranges(dt_find_node(SOC), "ranges", &ranges)) {
        return;
    }

    /* An address on /soc like the child addresses in its "ranges", so it has as many cells */
    const uint64_t timer_address = dt_read_cells(timer_reg->op_value, ranges.child_cells);

    /* Look for the record which contains the timer */
    for (uint32_t i = 0; i < ranges.count; i++) {
        const struct BusRange range = dt_read_bus_range(&ranges, i);

        if (timer_address >= range.child && timer_address < range.child + range.size) {
            const uint32_t record_size = ranges.record_cells * sizeof(uint32_t);
            uint32_t* timer_record = tlsf_malloc(tlsf, record_size);

            /* Found it: take it out, move the records before it up by one and put it in front of them */
            memcpy(timer_record, range.cells, record_size);
            memmove(ranges.records + ranges.record_cells, ranges.records, i * record_size);
            memcpy(ranges.records, timer_record, record_size);

            tlsf_free(tlsf, timer_record);
            return;
        }
    }
}

/*
 * The firmware does not say which memory the devices of this bus reach. The specification leaves open what a missing
 * "dma-ranges" means, and devicetree.resource takes it as none. The SD controller and others do reach the memory, at
 * the address the m68k uses. guestTreeSetMemory() cuts the record to it.
 */
static void addSocDmaRanges(void)
{
    of_node_t* soc = dt_find_node(SOC);
    /*
     * One record: address on the bus (1 cell, "#address-cells" of /soc), m68k address (2 cells, that of the root) and
     * size (1 cell). Both addresses are 0, and the memory of the m68k ends below the window of PCIe1.
     */
    const uint32_t record[] = { 0, 0, 0, BE32(PCIE1_WINDOW_VIRT) };

    /* A newer firmware may have it */
    if (!dt_find_property(soc, "dma-ranges")) {
        dt_set_property(soc, "dma-ranges", record, sizeof(record));
    }
}

/*
 * The HVS is not on a bus but directly below the root, so its own "reg" has to be a m68k address. The node keeps its
 * name with the old address, because the firmware's "/__symbols__" has its path.
 */
static void setHvsAddress(void)
{
    of_node_t* hvs = dt_find_node("/hvs");
    const of_property_t* reg = dt_find_property(hvs, "reg");
    uint32_t cells[4];

    if (!reg || reg->op_length != sizeof(cells)) {
        return;
    }

    memcpy(cells, reg->op_value, sizeof(cells));

    /* It is inside of a block from the list above, this only looks up the address */
    const uint32_t virt = mmu_map_device(dt_read_cells(cells, 2), dt_read_cells(cells + 2, 2), hvs->on_name);

    if (virt == AS_INVALID) {
        return;
    }

    dt_write_cells(cells, 2, virt);
    dt_set_property(hvs, "reg", cells, sizeof(cells));
}

/*
 * The pin of the activity LED is active-high: 1 turns it on. The firmware's tree has it as active-low, so that Linux
 * keeps the LED on as a power light and turns it off when the SD card is used. Emu68 has it off when idle: its fan
 * control (ps_bcm2712_protocol.c) turns it off at the start and blinks it when the Pi throttles. The SD card's driver
 * for the m68k switches the same LED and takes the polarity from here.
 */
static void setActLedPolarity(void)
{
    of_node_t* led = dt_find_node(ACT_LED);
    const of_property_t* gpios = dt_find_property(led, "gpios");
    uint32_t cells[3];

    if (!gpios || gpios->op_length != sizeof(cells)) {
        return;
    }

    memcpy(cells, gpios->op_value, sizeof(cells));

    /* The user can choose another pin in config.txt, with an LED of their own. Its flag is up to them */
    if (cells[1] != BE32(ACT_LED_PIN)) {
        return;
    }

    cells[2] &= ~BE32(GPIO_ACTIVE_LOW);
    dt_set_property(led, "gpios", cells, sizeof(cells));
}

/* Map the peripherals and the window of PCIe1, and rewrite the "ranges" of the buses to match */
void platform_map_devices(void)
{
    for (uint32_t i = 0; i < sizeof(DEVICES) / sizeof(DEVICES[0]); i++) {
        mmu_map_device_at(DEVICES[i].phys, DEVICES[i].size, DEVICES[i].virt, DEVICES[i].name);
    }

    mapPcie1Window();
    guestTreeRewriteAllRanges();
    putLegacyTimerRecordFirst();
    addSocDmaRanges();
    setHvsAddress();
    setActLedPolarity();
}

/* Mark which devices, pins and DMA channels m68k drivers may use and which they have to leave alone */
void platform_mark_devices(void)
{
    guestTreeSetStatus(DEVICE_STATUS, sizeof(DEVICE_STATUS) / sizeof(DEVICE_STATUS[0]));
#ifdef PISTORM_ANY_MODEL
    const uint32_t channels = BE32(RP1_FREE_DMA_CHANNELS);

    guestTreeReservePins(RP1 "/gpio@d0000", RESERVED_PINS, sizeof(RESERVED_PINS) / sizeof(RESERVED_PINS[0]));
    dt_set_property(dt_find_node(RP1 "/dma@188000"), "dma-channel-mask", &channels, sizeof(channels));
#endif
}
