/*
    Copyright © 2025-2026 Claude Schwarz <claude.schwarz@gmail.com>
    Copyright © Emu68 contributors, see AUTHORS

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

/*
 * bcm2712_rp1_hw.h - Big-Endian-Safe BCM2712 PCIe2 + RP1 + Fan + PIO0 + DW-AXI-DMAC Layer for Emu68
 *
 * NOTE: Emu68 runs AArch64 in Big-Endian data mode (`-mbig-endian`, `SCTLR_EL1.EE = 1`).
 *       All BCM2712/RP1 MMIO registers, RP1 Cortex-M3 SRAM mailbox payloads, VPU property
 *       buffers, and SWD/DMA telemetry words MUST be accessed via `rd32le`/`wr32le`/`LE32`!
 *
 * Virtual Address Mapping in Emu68 (`mmu_kernel_L1` 1:1 base = `0xffffff9000000000`):
 *   - `0xffffffb03e000000 .. +0x200000` -> PA `0x00_3E000000` (Uncached SWD Telemetry + DMA Mirror + RX Ring)
 *   - `0xffffffa000000000 .. +0x80000000` -> PA `0x10_00000000` (2 GB BCM2712 SoC Device-nGnRE)
 *   - `0xffffffaf00000000 .. +0x40000000` -> PA `0x1F_00000000` (1 GB RP1 PCIe2 BARs Device-nGnRE)
 */

#ifndef BCM2712_EMU68_RP1_HW_H
#define BCM2712_EMU68_RP1_HW_H

#include <stdbool.h>
#include <stdint.h>
#include "support.h"

#define BCM2712_KVA_BASE                0xffffff9000000000ULL
#define BCM2712_PA_TO_KVA(pa)           (BCM2712_KVA_BASE + (uint64_t)(pa))
#define BCM2712_UNCACHED_KVA_BASE       0xffffffb000000000ULL
#define BCM2712_PA_TO_UNCACHED_KVA(pa)  (BCM2712_UNCACHED_KVA_BASE + (uint64_t)(pa))

/* Uncached DRAM Window (`0x3D000000 .. 0x3D1FFFFF` via L1[192] `0xffffffb03D000000`,
 * strictly below Pi 5 / CM5 VC firmware VC_MEM (`0x3DB00000..0x3FFFFFFF`) and above
 * Block 0 / vc4-mem (`0x00000000..0x3CFFFFFF`) — zero overlap with VPU/HVS!) */
#define BCM2712_TELEMETRY_PHYS          0x3D000000ULL
#define BCM2712_TELEMETRY_VA            BCM2712_PA_TO_UNCACHED_KVA(BCM2712_TELEMETRY_PHYS)
#define BCM2712_DMA_MIRROR_PHYS         0x3D010000ULL
#define BCM2712_DMA_MIRROR_VA           BCM2712_PA_TO_UNCACHED_KVA(BCM2712_DMA_MIRROR_PHYS)
#define BCM2712_SEC_MBOX_VA             BCM2712_PA_TO_UNCACHED_KVA(0x3D010010ULL) /* [0]=stop_flag, [1]=entry_pa */
#define BCM2712_VPU_PROP_PHYS           0x3D01FC00ULL
#define BCM2712_VPU_PROP_VA             BCM2712_PA_TO_UNCACHED_KVA(BCM2712_VPU_PROP_PHYS)
#define BCM2712_DMA_RX_RING_PHYS        0x3D020000ULL
#define BCM2712_DMA_RX_RING_VA          BCM2712_PA_TO_UNCACHED_KVA(BCM2712_DMA_RX_RING_PHYS)
#define BCM2712_DMA_RX_RING_WORDS       4096u

#define BCM2712_TELE_MAGIC_RUNNING      0x50533501u
#define BCM2712_TELE_LOG_OFF            0x040u
#define BCM2712_TELE_LOG_CAP            (64u * 1024u - BCM2712_TELE_LOG_OFF)

/* BCM2712 SoC Peripherals (`0x10_xxxx_xxxx`) */
#define BCM2712_BCM2712_RESCAL_VA       BCM2712_PA_TO_KVA(0x1000119500ULL)
#define BCM2712_BCM2712_PCIE2_VA        BCM2712_PA_TO_KVA(0x1000120000ULL)
#define BCM2712_BCM2712_MIP0_PHYS       0x1000130000ULL
#define BCM2712_BCM2712_RESET_VA        BCM2712_PA_TO_KVA(0x1001504318ULL)
#define BCM2712_BCM2712_MBOX_VA         BCM2712_PA_TO_KVA(0x107C013880ULL)

/* RP1 PCIe2 Outbound Window (`0x1F_0000_0000`) */
#define BCM2712_RP1_WIN_CPU_PHYS        0x1F00000000ULL
#define BCM2712_RP1_BAR1_VA             BCM2712_PA_TO_KVA(0x1F00000000ULL)
#define BCM2712_RP1_BAR2_VA             BCM2712_PA_TO_KVA(0x1F00400000ULL)
#define BCM2712_RP1_BAR0_VA             BCM2712_PA_TO_KVA(0x1F00410000ULL)

#define BCM2712_RP1_SYSINFO_VA          (BCM2712_RP1_BAR1_VA + 0x000000ULL)
#define BCM2712_RP1_SYSCFG_VA           (BCM2712_RP1_BAR1_VA + 0x008000ULL)
#define BCM2712_RP1_CLOCKS_VA           (BCM2712_RP1_BAR1_VA + 0x018000ULL)
#define BCM2712_RP1_PWM1_VA             (BCM2712_RP1_BAR1_VA + 0x09C000ULL)
#define BCM2712_RP1_IO_BANK0_VA         (BCM2712_RP1_BAR1_VA + 0x0D0000ULL)
#define BCM2712_RP1_SYS_RIO0_VA         (BCM2712_RP1_BAR1_VA + 0x0E0000ULL)
#define BCM2712_RP1_PADS_BANK0_VA       (BCM2712_RP1_BAR1_VA + 0x0F0000ULL)
#define BCM2712_RP1_PIO0_FIFO_VA        (BCM2712_RP1_BAR1_VA + 0x178000ULL)
#define BCM2712_RP1_DMAC_VA             (BCM2712_RP1_BAR1_VA + 0x188000ULL)
#define BCM2712_RP1_FW_MBOX_VA          (BCM2712_RP1_BAR2_VA + 0x00FF00ULL)

#define BCM2712_RP1_C0_CHIP_ID          0x20001927u

/* RP1 Internal 64-bit AXI Addresses (seen by RP1 DW-AXI-DMAC Master) */
#define BCM2712_RP1_AXI_HOST_DRAM_BASE  0x1000000000ULL
#define BCM2712_RP1_AXI_RIO0_SYNC_IN    0xC0400E0008ULL
#define BCM2712_RP1_AXI_PIO0_TXF(sm)    (0xC040178000ULL + (uint64_t)(sm) * 4ULL)
#define BCM2712_RP1_AXI_PIO0_RXF(sm)    (0xC040178010ULL + (uint64_t)(sm) * 4ULL)
#define BCM2712_RP1_DREQ_PIO_RX(sm)     (0x39u + 2u * (uint32_t)(sm))

/* Timing helpers using ARM Generic Timer (54 MHz on BCM2712).
 * IMPORTANT: On out-of-order Cortex-A76, `mrs cntpct_el0` can execute speculatively hundreds
 * of cycles ahead of preceding Device-nGnRE MMIO loads/stores unless serialized by `isb`. */
static inline uint64_t bcm2712_cntfrq(void) {
    uint64_t f;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
    return f ? f : 54000000ULL;
}

static inline uint64_t bcm2712_cntpct(void) {
    uint64_t c;
    __asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(c) :: "memory");
    return c;
}

static inline void bcm2712_delay_ticks(uint64_t ticks) {
    uint64_t t0 = bcm2712_cntpct();
    while ((bcm2712_cntpct() - t0) < ticks) { }
}

static inline void bcm2712_udelay(uint32_t us) {
    uint64_t ticks = ((uint64_t)us * bcm2712_cntfrq()) / 1000000ULL;
    bcm2712_delay_ticks(ticks + 1ULL);
}

/* RP1 PIO State Machine Config (host native uint32_t; swapped to LE32 on mailbox send) */
typedef struct {
    uint32_t clkdiv;
    uint32_t execctrl;
    uint32_t shiftctrl;
    uint32_t pinctrl;
} bcm2712_pio_sm_cfg_t;

#define BCM2712_PIO_JOIN_NONE           0u
#define BCM2712_PIO_JOIN_TX             1u
#define BCM2712_PIO_JOIN_RX             2u
#define BCM2712_PIO_DMACTRL_RX_PUSH1    0x80000001u
#define BCM2712_PIO_DMACTRL_DIS         0x00000000u

int  bcm2712_pcie2_rp1_init(void);
void bcm2712_rp1_fan_set_percent(uint32_t duty_pct);
int  bcm2712_rp1_pio_fw_init(void);

int  bcm2712_rp1_pio_clear_instr_mem(void);
int  bcm2712_rp1_pio_add_program(const uint16_t *instrs, uint16_t num_instrs, uint16_t origin);
int  bcm2712_rp1_pio_sm_claim(uint16_t mask);
int  bcm2712_rp1_pio_sm_init(uint16_t sm, uint16_t initial_pc, const bcm2712_pio_sm_cfg_t *cfg);
int  bcm2712_rp1_pio_sm_set_pins(uint16_t sm, uint32_t values, uint32_t mask);
int  bcm2712_rp1_pio_sm_set_pindirs(uint16_t sm, uint32_t dirs, uint32_t mask);
int  bcm2712_rp1_pio_sm_clear_fifos(uint16_t sm);
int  bcm2712_rp1_pio_sm_set_enabled(uint16_t mask, bool enable);
int  bcm2712_rp1_pio_sm_set_dmactrl(uint16_t sm, bool is_tx, uint32_t ctrl);
int  bcm2712_rp1_pio_gpio_init(uint16_t gpio);

void bcm2712_dmac_stop_ch(uint32_t ch);
void bcm2712_dmac_start_gpio_mirror(uint32_t ch, uint64_t dst_phys);
void bcm2712_dmac_start_pio_rx_ring(uint32_t ch, uint32_t sm_rx, uint64_t ring_phys, uint32_t ring_words);

#define BCM2712_TELE_OPT_BUSTEST        0x42555354u /* "BUST" @ PA 0x00200010 */

uint32_t bcm2712_vpu_boost_arm_clock(void);
void     bcm2712_tele_putc(char c);
bool     bcm2712_bustest_enabled(void);
void     bcm2712_bustest_hook(uint32_t far, uint32_t val);

uint8_t  bcm2712_efinix_detect_model(void);
uint8_t  bcm2712_get_detected_model(void);
uint16_t bcm2712_get_gateware_sig(void);
int      bcm2712_efinix_load_bitstream(const uint8_t *bitstream, uint32_t length_bytes);

#define BCM2712_BCM2712_UART10_VA       BCM2712_PA_TO_KVA(0x107D001000ULL)

#endif /* BCM2712_EMU68_RP1_HW_H */
