/*
    Copyright © 2025-2026 Claude Schwarz <claude.schwarz@gmail.com>
    Copyright © Emu68 contributors, see AUTHORS

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

/*
 * bcm2712_efinix.c - Big-Endian-Safe RP1 Efinix Trion Bitstream Loader for Emu68 (`TARGET=bcm2712`)
 *
 * Implements:
 *   1. Zero-contention pad check & `BAT54C` + `10 kOhm / 100 nF` RC `CRESET_B` reset
 *      (`GPIO5 = 0` first -> `GPIO6 = 0, GPIO7 = 0` for 50 ms -> auto-detect PS32 vs PS16).
 *   2. 25.0 MHz `PROC_PIO0` MSB-first x1 Passive-Serial SPI streamer (`CCK` = `GPIO22`,
 *      `CDI0` = `GPIO10`, `20 ns` setup / `20 ns` hold), flashing the 641 KB `Trion T20Q144`
 *      bitstream in ~219 ms with zero PCIe MMIO jitter.
 *   3. Clean `BAT54C`-safe handoff (`GPIO6 = 1, GPIO7 = 1`, `GPIO5 = 0`) into `ps_setup_protocol()`.
 */

#include <stdbool.h>
#include <stdint.h>

#include "ps_protocol.h"
#include "bcm2712_rp1.h"
#include "support.h"

#define RP1_FSEL_SYS_RIO            5u
#define RP1_PAD_FAST_SCHMITT_8MA    ((1u << 6) | (2u << 4) | (1u << 1) | (1u << 0))
#define RP1_PAD_PULLUP              (1u << 3)
#define RP1_PAD_PULLDOWN            (1u << 2)

#define RIO_OUT_SET_VA              (BCM2712_RP1_SYS_RIO0_VA + 0x2000ULL)
#define RIO_OE_SET_VA               (BCM2712_RP1_SYS_RIO0_VA + 0x2004ULL)
#define RIO_OUT_CLR_VA              (BCM2712_RP1_SYS_RIO0_VA + 0x3000ULL)
#define RIO_OE_CLR_VA               (BCM2712_RP1_SYS_RIO0_VA + 0x3004ULL)
#define RIO_SYNC_IN_VA              (BCM2712_RP1_SYS_RIO0_VA + 0x0008ULL)
#define PIO0_TXF0_VA                (BCM2712_RP1_PIO0_FIFO_VA + 0x00ULL)

/* Efinix Passive-Serial x1 SPI Configuration Pins on 40-Pin Pi Header */
#define EFX_PIN_SPLIT_EN            5u   /* Driven LOW first so Split-Bus FPGA tri-states all pads! */
#define EFX_PIN_CRESET1             6u   /* BAT54C Anode 1 -> FPGA_CRESET_B */
#define EFX_PIN_CRESET2             7u   /* BAT54C Anode 2 -> FPGA_CRESET_B */
#define EFX_PIN_CDI0                10u  /* SPI MOSI */
#define EFX_PIN_CBUS0               14u  /* Mode [0] */
#define EFX_PIN_CBUS1               15u  /* Mode [1] */
#define EFX_PIN_TESTN               17u  /* Active-low Test_N (pulled high on PS32/PS16) */
#define EFX_PIN_CBUS2               18u  /* Mode [2] */
#define EFX_PIN_CCK                 22u  /* SPI CCLK */
#define EFX_PIN_SS                  24u  /* Slave Select (pulled low on PS32, high on PS16) */
#define EFX_PIN_CSI                 27u  /* Chip Select (PS16) */

static uint8_t g_detected_pistorm_model = PISTORM_MODEL_32;

static void efx_set_pin_rio(uint32_t pin, uint32_t pull_flags) {
    wr32le(BCM2712_RP1_PADS_BANK0_VA + 4u + pin * 4u, RP1_PAD_FAST_SCHMITT_8MA | pull_flags);
    wr32le(BCM2712_RP1_IO_BANK0_VA   + pin * 8u + 4u, RP1_FSEL_SYS_RIO);
}

static void efx_pulse_creset_50ms(void) {
    const uint32_t split_mask  = (1u << EFX_PIN_SPLIT_EN);
    const uint32_t creset_mask = (1u << EFX_PIN_CRESET1) | (1u << EFX_PIN_CRESET2);

    /* 1. Ensure PI_SPLIT_EN (GPIO5) = 0 first so any running gateware tri-states GPIO6..27 */
    efx_set_pin_rio(EFX_PIN_SPLIT_EN, RP1_PAD_PULLDOWN);
    wr32le(RIO_OUT_CLR_VA, split_mask);
    wr32le(RIO_OE_SET_VA,  split_mask);
    dsb();
    bcm2712_udelay(20);

    /* 2. Drive BOTH GPIO6 (CRESET1) & GPIO7 (CRESET2) LOW for 50 ms (50 * tau of 10k*100nF = 1ms) */
    efx_set_pin_rio(EFX_PIN_CRESET1, RP1_PAD_PULLUP);
    efx_set_pin_rio(EFX_PIN_CRESET2, RP1_PAD_PULLUP);
    wr32le(RIO_OUT_CLR_VA, creset_mask);
    wr32le(RIO_OE_SET_VA,  creset_mask);
    dsb();
    bcm2712_udelay(50000);

    /* 3. Drive BOTH GPIO6 & GPIO7 HIGH (3.3 V) to charge 100 nF & latch CBUS mode straps */
    wr32le(RIO_OUT_SET_VA, creset_mask);
    dsb();
    bcm2712_udelay(5000);
}

uint8_t bcm2712_efinix_detect_model(void) {
    bcm2712_dmac_stop_ch(2u);
    bcm2712_dmac_stop_ch(8u);
    (void)bcm2712_rp1_pio_sm_set_enabled(0xFu, false);

    for (uint32_t p = 0; p < 28u; p++) {
        efx_set_pin_rio(p, (p == EFX_PIN_SPLIT_EN) ? RP1_PAD_PULLDOWN : 0u);
    }
    wr32le(RIO_OE_CLR_VA,  0x0FFFFFFFu);
    wr32le(RIO_OUT_CLR_VA, (1u << EFX_PIN_SPLIT_EN));
    wr32le(RIO_OE_SET_VA,  (1u << EFX_PIN_SPLIT_EN));
    dsb();
    bcm2712_udelay(20);

    efx_pulse_creset_50ms();

    /* Probe GPIO17 (TESTN) and GPIO24 (SS) with internal pull-ups:
     *   PiStorm32-lite : GPIO17 = 1, GPIO24 = 0 (PCB pull-down on SS) -> PISTORM_MODEL_32 (1)
     *   PiStorm16      : GPIO17 = 1, GPIO24 = 1                       -> PISTORM_MODEL_16 (3)
     */
    efx_set_pin_rio(EFX_PIN_TESTN, RP1_PAD_PULLUP);
    efx_set_pin_rio(EFX_PIN_SS,    RP1_PAD_PULLUP);
    dsb();
    bcm2712_udelay(10000);

    uint32_t in = rd32le(RIO_SYNC_IN_VA);
    if (in & (1u << EFX_PIN_TESTN)) {
        g_detected_pistorm_model = (in & (1u << EFX_PIN_SS)) ? PISTORM_MODEL_16 : PISTORM_MODEL_32;
    } else {
        g_detected_pistorm_model = PISTORM_MODEL_32;
    }
    return g_detected_pistorm_model;
}

uint8_t bcm2712_get_detected_model(void) {
    return g_detected_pistorm_model;
}

int bcm2712_efinix_load_bitstream(const uint8_t *bitstream, uint32_t length_bytes) {
    if (!bitstream || length_bytes == 0u) return -1;

    bcm2712_dmac_stop_ch(2u);
    bcm2712_dmac_stop_ch(8u);
    (void)bcm2712_rp1_pio_sm_set_enabled(0xFu, false);
    (void)bcm2712_rp1_pio_clear_instr_mem();

    /* 1. Drive PI_SPLIT_EN (GPIO5) = 0 and pulse CRESET (GPIO6+GPIO7 = 0 for 50 ms)
     *    so any warm-booted Efinix Trion T20/T13 or Split-Bus gateware tri-states GPIO6..27,
     *    and auto-detect PiStorm32-lite vs PiStorm16 strap resistors. */
    uint8_t model = bcm2712_efinix_detect_model();

    /* 2. Contention guard: only skip SPI flash if an external bench FPGA (e.g. NanoMig)
     *    ignores GPIO5=0 + CRESET and actively drives GPIO22 (PI_RX_D[6]) hard LOW. */
    efx_set_pin_rio(EFX_PIN_CCK, RP1_PAD_PULLUP);
    dsb();
    bcm2712_udelay(20);
    uint32_t pu_cck = (rd32le(RIO_SYNC_IN_VA) >> EFX_PIN_CCK) & 1u;
    if (pu_cck == 0u) {
        kprintf("[PI5] External push-pull FPGA driving GPIO22 LOW -- skipping Efinix SPI flash\n");
        return 1;
    }

    /* Drive Efinix x1 Passive-Serial mode straps (`CBUS[2:0] = 3'b111`, `TESTN = 1`, `SS = 0` for PS32) */
    const uint32_t strap_outs = (1u << EFX_PIN_SPLIT_EN)
                              | (1u << EFX_PIN_CRESET1)
                              | (1u << EFX_PIN_CRESET2)
                              | (1u << EFX_PIN_CBUS0)
                              | (1u << EFX_PIN_CBUS1)
                              | (1u << EFX_PIN_CBUS2)
                              | (1u << EFX_PIN_TESTN)
                              | (1u << EFX_PIN_SS)
                              | (1u << EFX_PIN_CSI);

    for (uint32_t p = 0; p < 28u; p++) {
        efx_set_pin_rio(p, (p == EFX_PIN_SPLIT_EN) ? RP1_PAD_PULLDOWN : RP1_PAD_PULLUP);
    }
    wr32le(RIO_OE_CLR_VA,  0x0FFFFFFFu);
    wr32le(RIO_OUT_CLR_VA, (1u << EFX_PIN_SPLIT_EN) | (1u << EFX_PIN_SS));
    wr32le(RIO_OUT_SET_VA,
           (1u << EFX_PIN_CRESET1) | (1u << EFX_PIN_CRESET2) |
           (1u << EFX_PIN_CBUS0)   | (1u << EFX_PIN_CBUS1)   |
           (1u << EFX_PIN_CBUS2)   | (1u << EFX_PIN_TESTN)   |
           (1u << EFX_PIN_CSI));
    wr32le(RIO_OE_SET_VA, strap_outs);
    dsb();

    /* Pulse CRESET_B (GPIO6+GPIO7 LOW for 50 ms) so Trion T20/T13 latches x1 Passive-Serial SPI mode! */
    efx_pulse_creset_50ms();
    bcm2712_udelay(5000);

    /* Program 3-instruction 25.0 MHz MSB-first Passive-Serial SPI shifter on PROC_PIO0 SM0:
     *   0: pull block       side 0     (CCK=0 idle)
     *   1: out  pins, 1     side 0 [3] (CDI0 setup on GPIO10, CCK=0 for 20 ns)
     *   2: jmp  !osre, 1    side 1 [3] (CCK=1 rising edge on GPIO22 for 20 ns, loop all 32 bits)
     */
    uint16_t spi_prog[3] = {
        0x80a0u,
        0x6301u,
        0x13e1u, /* target patched with off + 1 below */
    };
    int off = bcm2712_rp1_pio_add_program(spi_prog, 3u, 0u);
    if (off >= 0 && off != 0) {
        (void)bcm2712_rp1_pio_clear_instr_mem();
        spi_prog[2] = (uint16_t)(0x13e0u | (((uint32_t)off + 1u) & 0x1Fu));
        off = bcm2712_rp1_pio_add_program(spi_prog, 3u, (uint16_t)off);
    }

    uint64_t t0 = bcm2712_cntpct();

    if (off >= 0) {
        (void)bcm2712_rp1_pio_sm_claim(1u << 0);
        (void)bcm2712_rp1_pio_gpio_init(EFX_PIN_CDI0);
        (void)bcm2712_rp1_pio_gpio_init(EFX_PIN_CCK);
        (void)bcm2712_rp1_pio_sm_set_pins(0u, 0u, (1u << EFX_PIN_CDI0) | (1u << EFX_PIN_CCK));
        (void)bcm2712_rp1_pio_sm_set_pindirs(0u,
                                         (1u << EFX_PIN_CDI0) | (1u << EFX_PIN_CCK),
                                         (1u << EFX_PIN_CDI0) | (1u << EFX_PIN_CCK));

        bcm2712_pio_sm_cfg_t cfg;
        cfg.clkdiv    = (1u << 16); /* 200 MHz PIO clock -> 8 clks/bit = 25.0 MHz CCLK */
        cfg.execctrl  = ((((uint32_t)off + 2u) & 0x1Fu) << 12) | (((uint32_t)off & 0x1Fu) << 7);
        cfg.shiftctrl = (BCM2712_PIO_JOIN_TX << 30); /* FJOIN_TX=8 words, out_shift_right=0 (MSB-first!), autopull=0 */
        cfg.pinctrl   = (1u << 29) | (1u << 20) | (EFX_PIN_CCK << 10) | EFX_PIN_CDI0;
        (void)bcm2712_rp1_pio_sm_init(0u, (uint16_t)off, &cfg);
        (void)bcm2712_rp1_pio_sm_clear_fifos(0u);
        (void)bcm2712_rp1_pio_sm_set_enabled(1u << 0, true);

        /* Stream all bitstream bytes + 1000 startup dummy bytes (8000 CCLKs), paced at 72 ticks/word (1.333 us) */
        const uint32_t total_words = (length_bytes + 3u) / 4u + 250u;
        uint64_t next_tick = bcm2712_cntpct();
        for (uint32_t w = 0u; w < total_words; w++) {
            uint32_t idx = w * 4u;
            uint32_t w32 = 0u;
            if (idx < length_bytes) {
                uint8_t b0 = bitstream[idx];
                uint8_t b1 = (idx + 1u < length_bytes) ? bitstream[idx + 1u] : 0u;
                uint8_t b2 = (idx + 2u < length_bytes) ? bitstream[idx + 2u] : 0u;
                uint8_t b3 = (idx + 3u < length_bytes) ? bitstream[idx + 3u] : 0u;
                w32 = ((uint32_t)b0 << 24) | ((uint32_t)b1 << 16) | ((uint32_t)b2 << 8) | (uint32_t)b3;
            }
            if (w >= 6u) {
                while (bcm2712_cntpct() < next_tick) { }
                next_tick += 72ULL; /* 72 / 54 MHz = 1,333.3 ns >= 1,285 ns wire time */
            } else {
                next_tick = bcm2712_cntpct() + 72ULL;
            }
            wr32le(PIO0_TXF0_VA, w32);
        }
        dsb();
        bcm2712_udelay(20);
        (void)bcm2712_rp1_pio_sm_set_enabled(1u << 0, false);
        (void)bcm2712_rp1_pio_clear_instr_mem();
    } else {
        /* Pure SYS_RIO fallback */
        efx_set_pin_rio(EFX_PIN_CDI0, RP1_PAD_PULLUP);
        efx_set_pin_rio(EFX_PIN_CCK,  RP1_PAD_PULLUP);
        wr32le(RIO_OE_SET_VA, (1u << EFX_PIN_CDI0) | (1u << EFX_PIN_CCK));
        const uint32_t cck  = (1u << EFX_PIN_CCK);
        const uint32_t cdi0 = (1u << EFX_PIN_CDI0);
        for (uint32_t i = 0; i < length_bytes + 1000u; i++) {
            uint8_t b = (i < length_bytes) ? bitstream[i] : 0u;
            for (uint8_t m = 0x80u; m != 0u; m >>= 1) {
                if (b & m) {
                    wr32le(RIO_OUT_CLR_VA, cck);
                    wr32le(RIO_OUT_SET_VA, cdi0);
                } else {
                    wr32le(RIO_OUT_CLR_VA, cck | cdi0);
                }
                wr32le(RIO_OUT_SET_VA, cck);
            }
            wr32le(RIO_OUT_CLR_VA, cck);
        }
    }

    /* Park GPIO6=1, GPIO7=1 (BAT54C safe!) and GPIO5=0 (PI_SPLIT_EN=0), release other config pins */
    efx_set_pin_rio(EFX_PIN_CDI0, RP1_PAD_PULLUP);
    efx_set_pin_rio(EFX_PIN_CCK,  RP1_PAD_PULLUP);
    const uint32_t keep_driven = (1u << EFX_PIN_SPLIT_EN)
                               | (1u << EFX_PIN_CRESET1)
                               | (1u << EFX_PIN_CRESET2);
    wr32le(RIO_OE_CLR_VA, 0x0FFFFFFFu & ~keep_driven);
    dsb();
    bcm2712_udelay(2000);

    uint64_t ms = ((bcm2712_cntpct() - t0) * 1000ULL) / bcm2712_cntfrq();
    kprintf("[PI5] Efinix Passive-Serial flashed %u bytes (+1000 dummy) in %u ms (model=%s)\n",
            length_bytes, (unsigned)ms,
            (model == PISTORM_MODEL_32) ? "PiStorm32-lite" : "PiStorm16/Ext");
    return 0;
}
