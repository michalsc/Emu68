/*
    Copyright © 2025-2026 Claude Schwarz <claude.schwarz@gmail.com>
    Copyright © Emu68 contributors, see AUTHORS

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#include <stdint.h>
#include <stdbool.h>
#include <string.h>

#include "A64.h"
#include "address_space.h"
#include "devicetree.h"
#include "globals.h"
#include "libdeflate.h"
#include "mmu.h"
#include "support.h"
#include "tlsf.h"

extern void *tlsf;

void bcm2712_configure_memory_dt(void)
{
    /*
     * Configure Pi 5 / CM5 `/memory` as up to two clean blocks below 2 GiB (0x80000000):
     *   - Block 0: 0x00000000 .. 0x3D000000 (976 MiB, <= 1 GiB so mmu_init() carves /emu68/vc4-mem
     *              at 0x3C000000..0x3CFFFFFF, leaving 0x3D000000..0x3D1FFFFF for uncached Split-Bus
     *              DMA/telemetry/fan and 0x3DB00000..0x3FFFFFFF completely untouched for Pi 5 VC_MEM!)
     *   - Block 1: 0x42000000 .. 0x7F800000 (984 MiB, leaves 0x40000000..0x41FFFFFF free for
     *              Zorro-III Autoconfig Emu68 ROM board, stays strictly below 2 GiB AmigaOS limit)
     *   - Gives AmigaOS ~1.8 GiB FastRAM while leaving 0x80000000..0xF1FFFFFF free for large PCIe1 BARs.
     */
    of_node_t *e = dt_find_node("/memory");
    if (!e) {
        return;
    }

    of_property_t *mp = dt_find_property(e, "reg");
    if (!mp || !mp->op_value) {
        return;
    }

    int sc = dt_get_property_value_u32(e, "#size-cells", 1, TRUE);
    int ac = dt_get_property_value_u32(e, "#address-cells", 1, TRUE);
    int entry_words = ac + sc;
    int old_blocks = mp->op_length / (4 * entry_words);
    uint32_t *old_r = (uint32_t *)mp->op_value;
    uint64_t max_pa = 0;

    for (int b = 0; b < old_blocks; b++) {
        uint64_t ba = 0;
        uint64_t bs = 0;
        for (int i = 0; i < ac; i++) {
            ba = (ba << 32) | BE32(old_r[b * entry_words + i]);
        }
        for (int i = 0; i < sc; i++) {
            bs = (bs << 32) | BE32(old_r[b * entry_words + ac + i]);
        }
        if (ba + bs > max_pa) {
            max_pa = ba + bs;
        }
    }

    uint64_t b0_size = (max_pa < 0x3D000000ULL) ? (max_pa & ~0x1FFFFFULL) : 0x3D000000ULL;
    int new_blocks = (max_pa >= 0x46000000ULL) ? 2 : 1;
    uint32_t *nr = (uint32_t *)tlsf_malloc(tlsf, new_blocks * 4 * entry_words);
    if (!nr) {
        return;
    }

    memset(nr, 0, new_blocks * 4 * entry_words);
    /* Block 0: 0x00000000, b0_size */
    nr[ac + sc - 1] = BE32((uint32_t)b0_size);

    if (new_blocks == 2) {
        uint64_t top_pa = (max_pa > 0x7F800000ULL) ? 0x7F800000ULL : (max_pa & ~0x1FFFFFULL);
        uint64_t b1_base = 0x42000000ULL;
        uint64_t b1_size = top_pa - b1_base;
        nr[entry_words + ac - 1] = BE32((uint32_t)b1_base);
        nr[entry_words + ac + sc - 1] = BE32((uint32_t)b1_size);
    }

    mp->op_value = nr;
    mp->op_length = new_blocks * 4 * entry_words;
}

#ifdef PISTORM
void bcm2712_load_efinix_firmware(void *firmware_file, size_t firmware_size)
{
    if (firmware_file == NULL || firmware_size == 0) {
        #include "firmware_ps32_bcm2712.bin.gz.h"

        struct libdeflate_decompressor *decomp = libdeflate_alloc_decompressor();
        if (decomp != NULL) {
            void *out_buffer = tlsf_malloc(tlsf, 3 * 1024 * 1024);
            size_t in_size = 0;
            size_t out_size = 0;
            enum libdeflate_result result = libdeflate_gzip_decompress_ex(
                decomp, firmware_ps32_bcm2712_bin_gz, firmware_ps32_bcm2712_bin_gz_len,
                out_buffer, 3 * 1024 * 1024, &in_size, &out_size);

            if (result == LIBDEFLATE_SUCCESS || result == LIBDEFLATE_SHORT_OUTPUT) {
                firmware_file = out_buffer;
                firmware_size = out_size;
                tlsf_realloc(tlsf, out_buffer, out_size);
            } else {
                tlsf_free(tlsf, out_buffer);
            }
            libdeflate_free_decompressor(decomp);
        }
    }

    if (firmware_file != NULL && firmware_size != 0) {
        extern int bcm2712_efinix_load_bitstream(const uint8_t *bitstream, uint32_t length_bytes);
        (void)bcm2712_efinix_load_bitstream((const uint8_t *)firmware_file, (uint32_t)firmware_size);
    }
}
#endif

void bcm2712_map_mmio_and_dt(void)
{
    /* Reserve all fixed BCM2712 MMIO & PCIe1 windows in Emu68's high-memory allocator */
    addressSpaceAllocFixed(0x80000000u, 0x30000000u, "BCM2712 PCIe1 BAR");
    addressSpaceAllocFixed(0xf2003000u, 0x00001000u, "BCM2712 SysTimer");
    addressSpaceAllocFixed(0xf2480000u, 0x00003000u, "BCM2712 GIC-400");
    addressSpaceAllocFixed(0xf2484000u, 0x00001000u, "BCM2712 RP1 APBS");
    addressSpaceAllocFixed(0xf2517000u, 0x00001000u, "BCM2712 GIO_AON");
    addressSpaceAllocFixed(0xf2c00000u, 0x0000d000u, "BCM2712 V3D 7.1");
    addressSpaceAllocFixed(0xf2fff000u, 0x00001000u, "BCM2712 SDHCI");
    addressSpaceAllocFixed(0xf3000000u, 0x00400000u, "BCM2712 RP1");
    addressSpaceAllocFixed(0xf4000000u, 0x02000000u, "BCM2712 VC7/SoC");
    addressSpaceAllocFixed(0xf6000000u, 0x02000000u, "BCM2712 Main-AXI");

    /*
     * Aggregate Pi 5 / CM5 MMIO windows (2 MiB block-aligned, Device-nGnRE) so all current and future
     * 68k drivers (xHCI, DWC2, RP1 GbE, I2C/FrameThrower, VC7 HDMI Video/Audio, HVS, DMA, SPI, I2S,
     * UART, GPIO, SDIO2, Fan, PCIe1 RC, etc.) share one clean mapping with zero duplicate aliases:
     *   0xf3000000 ( 4 MiB) -> PA 0x1f_0000_0000  (full RP1 southbridge)
     *   0xf4000000 (32 MiB) -> PA 0x10_7c00_0000  (BCM2712 VC7/HDMI/HVS/Mailbox/Timer/PM/GIO/AON/Thermal)
     *   0xf6000000 (32 MiB) -> PA 0x10_0000_0000  (BCM2712 Main-AXI: DMA, PCIe, DWC2, SDHCI, SDIO2)
     */
    mmu_map(0x1f00000000ULL, 0xf3000000ULL, 0x00400000ULL,
            MMU_ACCESS | MMU_ALLOW_EL0 | MMU_ATTR_DEVICE, 0);
    mmu_map(0x107c000000ULL, 0xf4000000ULL, 0x02000000ULL,
            MMU_ACCESS | MMU_ALLOW_EL0 | MMU_ATTR_DEVICE, 0);
    mmu_map(0x1000000000ULL, 0xf6000000ULL, 0x02000000ULL,
            MMU_ACCESS | MMU_ALLOW_EL0 | MMU_ATTR_DEVICE, 0);

    /* Special-case mappings outside the 3 aggregate windows or required for binary compatibility */
    /* 1. PCIe1 768 MiB outbound BAR window (0x1b_0000_0000 -> 0x80000000, strictly Device-nGnRE) */
    mmu_map(0x1b00000000ULL, 0x80000000ULL, 0x30000000ULL,
            MMU_ACCESS | MMU_ALLOW_EL0 | MMU_ATTR_DEVICE, 0);
    /* 2. BCM2712 GIC-400 (0x10_7fff_9000 -> 0xf2480000, outside 32 MiB VC7 window) */
    mmu_map(0x107fff9000ULL, 0xf2480000ULL, 0x3000ULL,
            MMU_ACCESS | MMU_ALLOW_EL0 | MMU_ATTR_DEVICE, 0);
    /* 3. BCM2712 V3D 7.1 (0x10_0200_0000+, outside 32 MiB AXI window) */
    mmu_map(0x1002000000ULL, 0xf2c00000ULL, 0x4000ULL,
            MMU_ACCESS | MMU_ALLOW_EL0 | MMU_ATTR_DEVICE, 0);
    mmu_map(0x1002008000ULL, 0xf2c04000ULL, 0x6000ULL,
            MMU_ACCESS | MMU_ALLOW_EL0 | MMU_ATTR_DEVICE, 0);
    mmu_map(0x1002030000ULL, 0xf2c0c000ULL, 0x1000ULL,
            MMU_ACCESS | MMU_ALLOW_EL0 | MMU_ATTR_DEVICE, 0);
    /* 4. Legacy fixed-address compatibility shims (timing.h 1MHz timer, brcm-emmc SDHCI+GIO_AON, xhci APBS MSI-X) */
    mmu_map(0x107c003000ULL, 0xf2003000ULL, 0x1000ULL,
            MMU_ACCESS | MMU_ALLOW_EL0 | MMU_ATTR_DEVICE, 0);
    mmu_map(0x1000fff000ULL, 0xf2fff000ULL, 0x1000ULL,
            MMU_ACCESS | MMU_ALLOW_EL0 | MMU_ATTR_DEVICE, 0);
    mmu_map(0x107d517000ULL, 0xf2517000ULL, 0x1000ULL,
            MMU_ACCESS | MMU_ALLOW_EL0 | MMU_ATTR_DEVICE, 0);
    mmu_map(0x1f00108000ULL, 0xf2484000ULL, 0x1000ULL,
            MMU_ACCESS | MMU_ALLOW_EL0 | MMU_ATTR_DEVICE, 0);
    __asm__ volatile("dsb sy; tlbi vmalle1; dsb sy; isb" ::: "memory");

    kprintf("[MMIO] BCM2712 aggregate windows: RP1=0xf3000000(4M) VC7=0xf4000000(32M) AXI=0xf6000000(32M)\n");

    /* Rewrite /soc@107c000000 ranges to our compact 32-bit mapped windows so stock
     * DT-walking drivers (gic400.library, brcm-emmc.device, mailbox.resource, etc.)
     * translate BCM2712 peripherals cleanly without needing 40-bit ranges or custom
     * /emu68/ shims. Format: <child_addr(1) parent_addr_hi(1) parent_addr_lo(1) size(1)>. */
    of_node_t *soc_node = NULL;
    of_node_t *sym_node = dt_find_node("/__symbols__");
    if (sym_node) {
        of_property_t *sp = dt_find_property(sym_node, "soc");
        if (sp && sp->op_value)
            soc_node = dt_find_node((const char *)sp->op_value);
    }
    if (!soc_node)
        soc_node = dt_find_node("/soc@107c000000");
    if (soc_node &&
        dt_get_property_value_u32(dt_find_node("/"), "#address-cells", 1, 0) == 2 &&
        dt_get_property_value_u32(soc_node, "#address-cells", 1, 1) == 1 &&
        dt_get_property_value_u32(soc_node, "#size-cells", 1, 1) == 1) {
        static const uint32_t soc_ranges[] = {
            /* 1. VC7 / SoC 32 MiB window (timer, mailbox, disp_intr, hvs, gio_aon, pinctrl) */
            0x7c000000u, 0x00000000u, 0xf4000000u, 0x02000000u,
            /* 2. GIC-400 12 KiB window (GICD @ 0xf2480000, GICC @ 0xf2481000) */
            0x7fff9000u, 0x00000000u, 0xf2480000u, 0x00003000u,
            /* 3. Main-AXI 32 MiB window (SDHCI @ 0xf6fff000, DWC2 @ 0xf6480000, SDIO2 @ 0xf7100000) */
            0x00000000u, 0x00000000u, 0xf6000000u, 0x02000000u,
        };
        of_property_t *rp = dt_find_property(soc_node, "ranges");
        if (rp) {
            rp->op_value  = (void *)soc_ranges;
            rp->op_length = sizeof(soc_ranges);
        } else {
            dt_add_property(soc_node, "ranges", soc_ranges, sizeof(soc_ranges));
        }
    }

    of_node_t *emu68_node = dt_find_node("/emu68");

    /* Publish aggregate 40-bit -> 32-bit MMIO windows (<phys_hi phys_lo m68k_va size>) */
    of_node_t *mmio_node = dt_make_node("bcm2712-mmio");
    if (mmio_node) {
        uint32_t rp1_win[4]     = { 0x0000001fu, 0x00000000u, 0xf3000000u, 0x00400000u };
        uint32_t soc_vc7_win[4] = { 0x00000010u, 0x7c000000u, 0xf4000000u, 0x02000000u };
        uint32_t soc_axi_win[4] = { 0x00000010u, 0x00000000u, 0xf6000000u, 0x02000000u };
        dt_add_property(mmio_node, "rp1", rp1_win, sizeof(rp1_win));
        dt_add_property(mmio_node, "soc-vc7", soc_vc7_win, sizeof(soc_vc7_win));
        dt_add_property(mmio_node, "soc-axi", soc_axi_win, sizeof(soc_axi_win));
        dt_add_node(emu68_node, mmio_node);
    }

    extern void bcm2712_v3d_init(void);
    bcm2712_v3d_init();
    of_node_t *v3d_node = dt_make_node("bcm2712-v3d");
    if (v3d_node) {
        uint32_t v3d_regs[4] = { 0xf2c00000u, 0xf2c04000u, 0xf2c0c800u, 0xf5200000u };
        uint32_t v3d_ver = 71u;
        dt_add_property(v3d_node, "reg", v3d_regs, sizeof(v3d_regs));
        dt_add_property(v3d_node, "version", &v3d_ver, 4);
        dt_add_node(emu68_node, v3d_node);
    }

    volatile uint32_t *hvs = (volatile uint32_t *)0xf4580000ULL;
    uint32_t hvs_ver = __builtin_bswap32(hvs[0x000 / 4]);
    uint32_t hvs_cxm = __builtin_bswap32(hvs[0x004 / 4]);
    uint32_t hvs_ubm = __builtin_bswap32(hvs[0x00c / 4]);
    uint32_t is_d0   = ((hvs_ver & 0xffu) >= 0x54u) ? 1u : 0u;
    uint32_t ch0_off = is_d0 ? 0x100u : 0x030u;
    uint32_t ch0_ctrl = __builtin_bswap32(hvs[ch0_off / 4]);
    uint32_t ch0_stat = __builtin_bswap32(hvs[(ch0_off + (is_d0 ? 0x18u : 0x14u)) / 4]);
    uint32_t ch0_dl   = __builtin_bswap32(hvs[(ch0_off + (is_d0 ? 0x1cu : 0x18u)) / 4]);
    kprintf("[HVS] BCM2712 HVS @ 0xf4580000: ver=0x%08x (%s) cxm=%u ubm=%u ch0_ctrl=0x%08x stat=0x%08x dl=%u\n",
            hvs_ver, is_d0 ? "D0" : "C0", hvs_cxm, hvs_ubm, ch0_ctrl, ch0_stat, ch0_dl & 0xfffu);
    kprintf("[HVS] BCM2712 Mailbox @ 0xf4013880, RP1 CFE CSI0/1 @ 0xf3110000 (192 KiB)\n");

    of_node_t *hvs_node = dt_make_node("bcm2712-hvs");
    if (hvs_node) {
        uint32_t hvs_reg[2]  = { 0xf4580000u, 0x0001a000u };
        uint32_t mbox_reg[2] = { 0xf4013880u, 0x00000040u };
        uint32_t cfe_reg[2]  = { 0xf3110000u, 0x00030000u };
        dt_add_property(hvs_node, "reg", hvs_reg, sizeof(hvs_reg));
        dt_add_property(hvs_node, "mbox-reg", mbox_reg, sizeof(mbox_reg));
        dt_add_property(hvs_node, "cfe-reg", cfe_reg, sizeof(cfe_reg));
        dt_add_property(hvs_node, "version", &hvs_ver, 4);
        dt_add_property(hvs_node, "cxm-size", &hvs_cxm, 4);
        dt_add_property(hvs_node, "ubm-size", &hvs_ubm, 4);
        dt_add_node(emu68_node, hvs_node);
    }

    /* Release RP1 GPIO 32 (Bank 1, Pin 4 = ETH_RST_N) so BCM54213PE GbE PHY is online */
    {
        volatile uint32_t *io1   = (volatile uint32_t *)0xf30d4000ULL;
        volatile uint32_t *rio1  = (volatile uint32_t *)0xf30e4000ULL;
        volatile uint32_t *pads1 = (volatile uint32_t *)0xf30f4000ULL;
        uint64_t frq;
        uint64_t tstart;
        __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frq));
        pads1[(0x04 + 4 * 4) / 4] = __builtin_bswap32(0x50u); /* IE=1, drive=4mA, OD=0 */
        io1[(4 * 8 + 4) / 4]      = __builtin_bswap32(5u);    /* FUNCSEL = SYS_RIO */
        rio1[(0x3000 + 0x00) / 4] = __builtin_bswap32(1u << 4); /* OUT CLR (reset LOW) */
        rio1[(0x2000 + 0x04) / 4] = __builtin_bswap32(1u << 4); /* OE SET */
        __asm__ volatile("mrs %0, cntpct_el0" : "=r"(tstart));
        while (({ uint64_t now; __asm__ volatile("mrs %0, cntpct_el0" : "=r"(now)); now - tstart < (frq / 100u); })) {}
        rio1[(0x2000 + 0x00) / 4] = __builtin_bswap32(1u << 4); /* OUT SET (release HIGH) */
        __asm__ volatile("mrs %0, cntpct_el0" : "=r"(tstart));
        while (({ uint64_t now; __asm__ volatile("mrs %0, cntpct_el0" : "=r"(now)); now - tstart < (frq / 100u); })) {}

        volatile uint32_t *xhci0 = (volatile uint32_t *)0xf3200000ULL;
        volatile uint32_t *xhci1 = (volatile uint32_t *)0xf3300000ULL;
        uint32_t v0 = __builtin_bswap32(xhci0[0]) >> 16;
        uint32_t v1 = __builtin_bswap32(xhci1[0]) >> 16;
        kprintf("[XHCI] RP1 xHCI0 @ 0xf3200000 (ver=0x%04x), xHCI1 @ 0xf3300000 (ver=0x%04x), RP1 GbE @ 0xf3100000 (PHY reset released)\n",
                v0, v1);

        of_node_t *xhci_node = dt_make_node("bcm2712-xhci");
        if (xhci_node) {
            uint32_t xhci_reg[4]  = { 0xf3200000u, 0x00010000u, 0xf3300000u, 0x00010000u };
            uint32_t xhci_irqs[2] = { 191u, 196u }; /* MIP0 SPI 128+31, 128+36 */
            uint32_t dma_hi       = 0x00000010u;    /* PCIe2 RC_BAR2 inbound DRAM @ 0x10_0000_0000 */
            dt_add_property(xhci_node, "reg", xhci_reg, sizeof(xhci_reg));
            dt_add_property(xhci_node, "gic-irqs", xhci_irqs, sizeof(xhci_irqs));
            dt_add_property(xhci_node, "dma-hi", &dma_hi, 4);
            dt_add_node(emu68_node, xhci_node);
        }

        of_node_t *eth_node = dt_make_node("bcm2712-eth");
        if (eth_node) {
            uint32_t eth_reg[2]   = { 0xf3100000u, 0x00004000u };
            uint32_t phy_rst[3]   = { 0xf30d4000u, 0xf30e4000u, 0xf30f4000u };
            uint32_t eth_irq      = 166u;        /* MIP0 SPI 128+6 */
            uint32_t eth_msix_set = 0xf3108020u; /* RP1 APBS + 0x08 + 4*6 (MSIX_CFG(6)) */
            uint32_t dma_hi       = 0x00000010u;
            dt_add_property(eth_node, "reg", eth_reg, sizeof(eth_reg));
            dt_add_property(eth_node, "phy-reset-regs", phy_rst, sizeof(phy_rst));
            dt_add_property(eth_node, "gic-irq", &eth_irq, 4);
            dt_add_property(eth_node, "msix-set", &eth_msix_set, 4);
            dt_add_property(eth_node, "dma-hi", &dma_hi, 4);
            dt_add_node(emu68_node, eth_node);
        }

        of_node_t *pcie1_node = dt_make_node("bcm2712-pcie1");
        if (pcie1_node) {
            uint32_t p1_reg[2]  = { 0xf6110000u, 0x00010000u };
            uint32_t p1_virt[2] = { 0x80000000u, 0x30000000u };
            uint32_t p1_phys[2] = { 0x0000001bu, 0x00000000u };
            uint32_t p1_bus[2]  = { 0x00000000u, 0xc0000000u };
            dt_add_property(pcie1_node, "reg", p1_reg, sizeof(p1_reg));
            dt_add_property(pcie1_node, "bar-virt", p1_virt, sizeof(p1_virt));
            dt_add_property(pcie1_node, "bar-phys", p1_phys, sizeof(p1_phys));
            dt_add_property(pcie1_node, "bar-bus", p1_bus, sizeof(p1_bus));
            dt_add_node(emu68_node, pcie1_node);
        }

        of_node_t *gic_node = dt_make_node("bcm2712-gic400");
        if (gic_node) {
            uint32_t gic_reg[4] = { 0xf2480000u, 0x00001000u, 0xf2481000u, 0x00002000u };
            dt_add_property(gic_node, "reg", gic_reg, sizeof(gic_reg));
            dt_add_node(emu68_node, gic_node);
        }

        /* Expose BCM2712 VPU Property Mailbox @ 0xf4013880 via /aliases/mailbox so
         * stock Emu68 mailbox.resource works out-of-the-box on Pi 5 / CM5. */
        of_node_t *mbox_node = dt_make_node("bcm2712-mbox");
        if (mbox_node) {
            uint32_t ac = 1u;
            uint32_t mbox_reg[2] = { 0xf4013880u, 0x00000040u };
            dt_add_property(mbox_node, "#address-cells", &ac, 4);
            dt_add_property(mbox_node, "reg", mbox_reg, sizeof(mbox_reg));
            dt_add_node(emu68_node, mbox_node);

            of_node_t *aliases = dt_find_node("/aliases");
            if (aliases) {
                static const char mbox_path[] = "/emu68/bcm2712-mbox";
                of_property_t *ap = dt_find_property(aliases, "mailbox");
                if (ap) {
                    ap->op_value  = (void *)mbox_path;
                    ap->op_length = sizeof(mbox_path);
                } else {
                    dt_add_property(aliases, "mailbox", mbox_path, sizeof(mbox_path));
                }
            }
        }

        /* Expose BCM2712 integrated Synopsys DWC2 USB OTG controller under /emu68/bcm2712-dwc2 (GIC SPI 73 = INTID 105) */
        {
            volatile uint32_t *dwc2 = (volatile uint32_t *)0xf6480000ULL;
            uint32_t snpsid = __builtin_bswap32(dwc2[0x40 / 4]);
            kprintf("[DWC2] BCM2712 DWC2 OTG @ 0xf6480000 (GSNPSID=0x%08x, GIC IRQ 105)\n", snpsid);

            of_node_t *dwc2_node = dt_make_node("bcm2712-dwc2");
            if (dwc2_node) {
                uint32_t dwc2_reg[2] = { 0xf6480000u, 0x00010000u };
                uint32_t dwc2_irq    = 105u;        /* GIC SPI 73 -> INTID 32+73 = 105 */
                uint32_t dwc2_mbox   = 0xf4013880u; /* BCM2712 VPU Property Mailbox */
                uint32_t dwc2_timer  = 0xf4003000u; /* BCM2712 1 MHz System Timer */
                dt_add_property(dwc2_node, "reg", dwc2_reg, sizeof(dwc2_reg));
                dt_add_property(dwc2_node, "gic-irq", &dwc2_irq, 4);
                dt_add_property(dwc2_node, "mailbox", &dwc2_mbox, 4);
                dt_add_property(dwc2_node, "systimer", &dwc2_timer, 4);
                dt_add_node(emu68_node, dwc2_node);
            }
        }
    }

    /* Configure BCM2712 sdio2_30_pins (GPIO 30..35 -> sd2) + WL_ON (GIO 28) for CYW43455 WiFi */
    {
        volatile uint32_t *pctl = (volatile uint32_t *)0xf5504100ULL;
        volatile uint32_t *gio  = (volatile uint32_t *)0xf5508500ULL;
        volatile uint32_t *sd2  = (volatile uint32_t *)0xf7100000ULL;
        uint64_t cntfrq;
        uint64_t t0;
        __asm__ volatile("mrs %0, CNTFRQ_EL0" : "=r"(cntfrq));

        if (!is_d0) {
            /* BCM2712 C0: GPIO 28 (mr=3,mb=4)->0, GPIO 30(mr=3,mb=6)->4, 31(3,7)->4,
             * 32(4,0)->4, 33(4,1)->3, 34(4,2)->4, 35(4,3)->3; pad pulls in pr=9 */
            uint32_t r3 = __builtin_bswap32(pctl[3]);
            r3 = (r3 & ~((0xfu << 16) | (0xfu << 24) | (0xfu << 28))) | (4u << 24) | (4u << 28);
            pctl[3] = __builtin_bswap32(r3);
            uint32_t r4 = __builtin_bswap32(pctl[4]);
            r4 = (r4 & ~0xffffu) | (4u << 0) | (3u << 4) | (4u << 8) | (3u << 12);
            pctl[4] = __builtin_bswap32(r4);
            uint32_t p9 = __builtin_bswap32(pctl[9]);
            p9 &= ~(0x3u << 14);
            p9 = (p9 & ~(0x3ffu << 16)) | (2u << 16) | (2u << 18) | (2u << 20) | (2u << 22) | (2u << 24);
            pctl[9] = __builtin_bswap32(p9);
        } else {
            /* BCM2712 D0: GPIO 28(mr=2,mb=4)->0, GPIO 30(2,6)->1, 31(2,7)->1, 32..35(3,0..3)->1 */
            uint32_t r2 = __builtin_bswap32(pctl[2]);
            r2 = (r2 & ~((0xfu << 16) | (0xfu << 24) | (0xfu << 28))) | (1u << 24) | (1u << 28);
            pctl[2] = __builtin_bswap32(r2);
            uint32_t r3 = __builtin_bswap32(pctl[3]);
            r3 = (r3 & ~0xffffu) | (1u << 0) | (1u << 4) | (1u << 8) | (1u << 12);
            pctl[3] = __builtin_bswap32(r3);
            uint32_t p5 = __builtin_bswap32(pctl[5]);
            p5 = (p5 & ~(0x3fu << 24)) | (0u << 24) | (2u << 26) | (2u << 28);
            pctl[5] = __builtin_bswap32(p5);
            uint32_t p6 = __builtin_bswap32(pctl[6]);
            p6 = (p6 & ~0x3fu) | (2u << 0) | (2u << 2) | (2u << 4);
            pctl[6] = __builtin_bswap32(p6);
        }

        /* CM5 Wi-Fi/BT antenna switch (AON GPIO 5 = ANT1, 6 = ANT2) from DeviceTree hogs */
        {
            static const char *const ant_paths[2] = {
                "/soc@107c000000/gpio@7d517c00/ant1-hog",
                "/soc@107c000000/gpio@7d517c00/ant2-hog",
            };
            uint32_t ant_mask = 0;
            uint32_t ant_val = 0;

            for (int i = 0; i < 2; i++) {
                of_node_t *hog = dt_find_node(ant_paths[i]);
                if (!hog)
                    continue;

                of_property_t *st = dt_find_property(hog, "status");
                if (st && st->op_value && st->op_length >= 8 &&
                    __builtin_memcmp(st->op_value, "disabled", 8) == 0)
                    continue;

                uint32_t pin = (uint32_t)(5 + i);
                uint32_t active_low = 0;
                of_property_t *gp = dt_find_property(hog, "gpios");
                if (gp && gp->op_value && gp->op_length >= 8) {
                    const uint32_t *cells = (const uint32_t *)gp->op_value;
                    pin = cells[0];
                    active_low = cells[1] & 1u;
                }
                if (pin != 5u && pin != 6u)
                    continue;

                int high = -1;
                if (dt_find_property(hog, "output-high"))
                    high = active_low ? 0 : 1;
                else if (dt_find_property(hog, "output-low"))
                    high = active_low ? 1 : 0;
                if (high < 0)
                    continue;

                ant_mask |= (1u << pin);
                if (high)
                    ant_val |= (1u << pin);
            }

            if (ant_mask != 0) {
                /* On CM5, AON GPIO 5 is repurposed from SD_CD_N (active-low) to ANT1.
                 * Driving ANT1 high makes the SDHCI controller see card-removed unless
                 * CFG_CTRL (SDHCI+0x400) forces SDCD_N test override (bit31=1, bit30=0). */
                volatile uint32_t *sdhci_cfg = (volatile uint32_t *)0xf2fff400ULL;
                uint32_t cfg = __builtin_bswap32(*sdhci_cfg);
                *sdhci_cfg = __builtin_bswap32((cfg | (1u << 31)) & ~(1u << 30));

                volatile uint32_t *aon_pctl = (volatile uint32_t *)0xf5510700ULL;
                volatile uint32_t *gio_aon  = (volatile uint32_t *)0xf5517c00ULL;

                uint32_t mux3 = __builtin_bswap32(aon_pctl[3]);
                uint32_t new_mux3 = mux3;
                if (ant_mask & (1u << 5)) new_mux3 &= ~(0xfu << 20);
                if (ant_mask & (1u << 6)) new_mux3 &= ~(0xfu << 24);
                if (new_mux3 != mux3)
                    aon_pctl[3] = __builtin_bswap32(new_mux3);

                /* Set data bits BEFORE enabling output direction; preserve SD_VCC/SD_1V8/ACT_LED */
                uint32_t aon_data = __builtin_bswap32(gio_aon[0x04 / 4]);
                aon_data = (aon_data & ~ant_mask) | ant_val;
                gio_aon[0x04 / 4] = __builtin_bswap32(aon_data);

                uint32_t aon_dir = __builtin_bswap32(gio_aon[0x08 / 4]);
                aon_dir &= ~ant_mask; /* 0 = output */
                gio_aon[0x08 / 4] = __builtin_bswap32(aon_dir);

                kprintf("[WIFI] CM5 antenna switch: ANT1=%u ANT2=%u (mask=0x%x data=0x%08x dir=0x%08x)\n",
                        (ant_val >> 5) & 1u, (ant_val >> 6) & 1u, ant_mask, aon_data, aon_dir);
            }
        }

        /* Pulse WL_ON (GIO bank 0, bit 28): LOW 20 ms -> HIGH 150 ms */
        uint32_t iodir = __builtin_bswap32(gio[0x08 / 4]);
        iodir &= ~(1u << 28);
        gio[0x08 / 4] = __builtin_bswap32(iodir);
        uint32_t gdata = __builtin_bswap32(gio[0x04 / 4]);
        gio[0x04 / 4] = __builtin_bswap32(gdata & ~(1u << 28));
        __asm__ volatile("mrs %0, CNTPCT_EL0" : "=r"(t0));
        while (1) {
            uint64_t now;
            __asm__ volatile("mrs %0, CNTPCT_EL0" : "=r"(now));
            if (now - t0 >= (cntfrq / 50)) {
                break;
            }
        }
        gio[0x04 / 4] = __builtin_bswap32(gdata | (1u << 28));
        __asm__ volatile("mrs %0, CNTPCT_EL0" : "=r"(t0));
        while (1) {
            uint64_t now;
            __asm__ volatile("mrs %0, CNTPCT_EL0" : "=r"(now));
            if (now - t0 >= (cntfrq * 15 / 100)) {
                break;
            }
        }

        uint32_t sd2_ver  = __builtin_bswap32(sd2[0xfc / 4]);
        uint32_t sd2_stat = __builtin_bswap32(sd2[0x24 / 4]);
        kprintf("[WIFI] BCM2712 SDIO2 @ 0xf7100000: ver=0x%08x stat=0x%08x WL_ON=1\n", sd2_ver, sd2_stat);

        of_node_t *sd2_node = dt_make_node("bcm2712-sdio2");
        if (sd2_node) {
            uint32_t sd2_reg[2]  = { 0xf7100000u, 0x00001000u };
            uint32_t mbox_reg[2] = { 0xf4013880u, 0x00000040u };
            uint32_t clk_hz      = 200000000u;
            dt_add_property(sd2_node, "reg", sd2_reg, sizeof(sd2_reg));
            dt_add_property(sd2_node, "mbox-reg", mbox_reg, sizeof(mbox_reg));
            dt_add_property(sd2_node, "clock-hz", &clk_hz, 4);
            dt_add_node(emu68_node, sd2_node);
        }
    }
}

void bcm2712_start_secondary_cores(volatile uint8_t *boot_lock_ptr,
                                   volatile uint64_t *temp_stack_ptr,
                                   void (*secondary_start)(void))
{
    /* Dedicated 4 KiB uncached page for BCM2712 thermal fan controller (PA 0x3D0C0000 -> M68k 0xF22C0000) */
    addressSpaceAllocFixed(0xf22c0000u, 0x00001000u, "BCM2712 Fan Ctrl");
    mmu_map(0x3d0c0000ULL, 0xf22c0000ULL, 0x1000ULL,
            MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_ATTR_UNCACHED, 0);
#ifdef SWD_68K
    /* Optional SWD_68K: map 256 KiB uncached shared-RAM mailbox (PA 0x3D080000 -> M68k 0xF2280000) */
    addressSpaceAllocFixed(0xf2280000u, 0x00040000u, "BCM2712 SWD Mailbox");
    mmu_map(0x3d080000ULL, 0xf2280000ULL, 0x40000ULL,
            MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_ATTR_UNCACHED, 0);
#endif
    __asm__ volatile("dsb sy; tlbi vmalle1; dsb sy; isb" ::: "memory");
#ifdef SWD_68K
    {
        volatile uint32_t *smcp = (volatile uint32_t *)0xf2280000ULL;
        for (int i = 0; i < 64; i++) {
            smcp[i] = 0;
        }
    }
#endif
#ifdef PISTORM
    {
        extern void bcm2712_fan_init(uint32_t min_pct);
        uint32_t fan_min = 35u;
        of_node_t *chosen = dt_find_node("/chosen");
        of_property_t *bargs = chosen ? dt_find_property(chosen, "bootargs") : NULL;
        const char *ftok = (bargs && bargs->op_value) ? find_token((const char *)bargs->op_value, "fan_min=") : NULL;
        if (ftok) {
            uint32_t v = 0u;
            ftok += 8;
            while (*ftok >= '0' && *ftok <= '9') {
                v = v * 10u + (uint32_t)(*ftok - '0');
                ftok++;
            }
            if (v <= 100u) {
                fan_min = v;
            }
        }
        bcm2712_fan_init(fan_min);
        of_node_t *fan_node = dt_make_node("bcm2712-fan");
        if (fan_node) {
            uint32_t fan_reg[2] = { 0xf22c0000u, 0x00000040u };
            uint32_t fan_ver = 1u;
            dt_add_property(fan_node, "reg", fan_reg, sizeof(fan_reg));
            dt_add_property(fan_node, "version", &fan_ver, 4);
            dt_add_node(dt_find_node("/emu68"), fan_node);
        }
    }
#endif

    uintptr_t sec_pa = mmu_virt2phys((intptr_t)secondary_start);

    /* Wake CPU 2 (PiStorm bus/interrupt core) and optionally CPU 3 (PowerPC JIT core) */
    uint32_t target_cores[2] = { 2u, 3u };
    uint32_t core_count = globals.ppc_enable ? 2u : 1u;

    for (uint32_t idx = 0; idx < core_count; idx++) {
        uint32_t core = target_cores[idx];

        while (__atomic_test_and_set(boot_lock_ptr, __ATOMIC_ACQUIRE)) {
            __asm__ volatile("yield");
        }
        *temp_stack_ptr = (uintptr_t)tlsf_malloc(tlsf, 65536) + 65536;
        clear_entire_dcache();

        /* Also write warm-reload mailbox (@ PA 0x3D010018 for CPU 2, 0x3D010020 for CPU 3) */
        *(volatile uint64_t *)(0xffffffb03d010008ULL + (uint64_t)core * 8ULL) = LE64(sec_pa);
        __asm__ volatile("dsb sy" ::: "memory");

        register uint64_t x0 __asm__("x0") = 0xC4000003ULL;           /* PSCI_0_2_FN64_CPU_ON */
        register uint64_t x1 __asm__("x1") = ((uint64_t)core << 8);   /* BCM2712 Cortex-A76 Aff1 = core */
        register uint64_t x2 __asm__("x2") = sec_pa;
        register uint64_t x3 __asm__("x3") = 0ULL;
        __asm__ volatile("smc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3) : "memory");
        int64_t psci_rc = (int64_t)x0;
        __asm__ volatile("sev" ::: "memory");
        kprintf("[BOOT] Waking CPU %u via PSCI_CPU_ON(0x%x, %p) -> rc=%d, stack=%p\n",
                core, core << 8, (void *)sec_pa, (int)psci_rc, (void *)*temp_stack_ptr);

        for (uint32_t wait = 0; wait < 5000000u; wait++) {
            if (!__atomic_test_and_set(boot_lock_ptr, __ATOMIC_ACQUIRE)) {
                break;
            }
            __asm__ volatile("yield");
        }
        __atomic_clear(boot_lock_ptr, __ATOMIC_RELEASE);
    }
}
