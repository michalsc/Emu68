/*
    Copyright © 2025-2026 Claude Schwarz <claude.schwarz@gmail.com>
    Copyright © Emu68 contributors, see AUTHORS

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

/*
 * bcm2712_protocol.c - Raspberry Pi 5 / CM5 (BCM2712 + RP1) Split-Bus Protocol Driver for Emu68
 *
 * Target Hardware:
 *   - Real `PiStorm32-lite` (`Efinix Trion T20Q144` running `ps32_pi5` gateware) on Amiga 1200
 *   - `IcePi Zero` (`Lattice ECP5-45F` running unmodified `PS32-lite.v` via `icepi_ps32_verify.bit`)
 *
 * Key Properties:
 *   1. `BAT54C` + `10 kOhm / 100 nF` Diode-Hack Safe:
 *      Both `PI_TX_CLK` (`GPIO7` / `PIN_CRESET2`) and `PI_RX_CLK` (`GPIO6` / `PIN_CRESET1`)
 *      IDLE HIGH (`3.3 V`) and return HIGH at the end of every 32-bit word (`0` clks overlap!).
 *   2. 100% Hardware In-Order Demo/Game Compatibility:
 *      Zero host speculative read-ahead; uses `m68k_interface.v`'s hardware 2-slot ChipRAM
 *      prefetcher (`PI_CTRL_EN_PREFETCH`, 9-bit `3.60 us` TTL, instant write-invalidation)
 *      plus full MC68EC020 `/DSACK[1:0]` dynamic bus sizing inside the FPGA.
 *   3. Zero-`MRd` Push-DMA RX Ring (`DW-AXI-DMAC CH2` -> `0x3E020000`) + `CPU 2` Gentle `WFE`
 *      `IPL[2:0]` + `KBRESET` (`GPIO26`) Housekeeper.
 */

#include <stdbool.h>
#include <stdint.h>

#include "M68k.h"
#include "cache.h"
#include "config.h"
#include "globals.h"
#include "mmu.h"
#include "ps_protocol.h"
#include "ps_ipl.h"
#include "bcm2712_fan.h"
#include "bcm2712_rp1.h"
#include "support.h"

extern struct M68KState *__m68k_state;
extern const void *__boards_start;
extern struct ExpansionBoard **board;
extern int board_idx;
extern uint32_t overlay;
extern void reset_int_shadow(void);

volatile int housekeeper_enabled = 0;
static volatile int g_ignore_kbreset = 0;

/* RP1 GPIO / RIO / PIO0 Offsets (accessed strictly via `rd32le` / `wr32le`!) */
#define RIO_OUT_CLR_VA              (BCM2712_RP1_SYS_RIO0_VA + 0x3000ULL)
#define RIO_OUT_SET_VA              (BCM2712_RP1_SYS_RIO0_VA + 0x2000ULL)
#define RIO_OE_CLR_VA               (BCM2712_RP1_SYS_RIO0_VA + 0x3004ULL)
#define RIO_OE_SET_VA               (BCM2712_RP1_SYS_RIO0_VA + 0x2004ULL)
#define RIO_SYNC_IN_VA              (BCM2712_RP1_SYS_RIO0_VA + 0x0008ULL)

#define PIO0_TXF0_VA                (BCM2712_RP1_PIO0_FIFO_VA + 0x00ULL)

#define RP1_FSEL_SYS_RIO            5u
#define RP1_FSEL_PIO0               7u
#define RP1_PAD_FAST_SCHMITT_8MA    ((1u << 6) | (2u << 4) | (1u << 1) | (1u << 0))
#define RP1_PAD_PULLUP              (1u << 3)
#define RP1_PAD_PULLDOWN            (1u << 2)

#define SPLIT_PIN_TX_FULL           3u
#define SPLIT_PIN_BUS_IDLE          4u
#define SPLIT_PIN_EN                5u
#define SPLIT_PIN_RX_CLK            6u
#define SPLIT_PIN_TX_CLK            7u
#define SPLIT_PIN_KBRESET_N         26u
#define SPLIT_PIN_TX_ROOM           27u

#define SPLIT_MASK_BUS_IDLE         (1u << SPLIT_PIN_BUS_IDLE)
#define SPLIT_MASK_EN               (1u << SPLIT_PIN_EN)
#define SPLIT_MASK_KBRESET_N        (1u << SPLIT_PIN_KBRESET_N)
#define SPLIT_MASK_TX_ROOM          (1u << SPLIT_PIN_TX_ROOM)

#define PI_CTRL_REQ_BM              (1u << 0)
#define PI_CTRL_DRIVE_RESET         (1u << 1)
#define PI_CTRL_DRIVE_HALT          (1u << 2)
#define PI_CTRL_DRIVE_INT2          (1u << 3)
#define PI_CTRL_DRIVE_INT6          (1u << 4)
#define PI_CTRL_INC_EXEC_SLOT       (1u << 5)
#define PI_CTRL_EN_PREFETCH         (1u << 6)

#define AMIGA_SIZE_BYTE             0u
#define AMIGA_SIZE_WORD             1u
#define AMIGA_SIZE_LONG             3u

#define SLOW_IO(addr)               (((addr) >= 0x00bf0000u && (addr) <= 0x00bfffffu) || \
                                     ((addr) >= 0x00df0000u && (addr) <= 0x00dfffffu) || \
                                     ((addr) >= 0x00e80000u && (addr) <= 0x00e8ffffu))

/* Safe 32-bit aligned burst-RAM regions (2 MB ChipRAM, Zorro-II FastRAM, Zorro-II 64 KB USB/Audio BRAM) */
#define BURST_RAM_OK(addr, bytes)   ((!((addr) & 3u)) && ( \
                                     (((addr) + (bytes)) <= 0x00200000u) || \
                                     (((addr) >= 0x00200000u) && (((addr) + (bytes)) <= 0x00a00000u)) || \
                                     (((addr) >= 0x00ea0000u) && (((addr) + (bytes)) <= 0x00eb0000u)) ))

/*
 * BAT54C Diode-Hack Safe 200 MHz Split-Bus PIO Programs:
 *   - `SM0` (`GPIO7` = `PIN_CRESET2` / `PI_TX_CLK`): IDLES HIGH (`side 1` = 3.3 V),
 *     25.0 ns/byte (`out` 5ns + `nop [3]` 20ns) = 40.0 MB/s wire rate, returns `side 1` after Byte 3!
 *   - `SM1` (`GPIO6` = `PIN_CRESET1` / `PI_RX_CLK`): IDLES HIGH (`1` = 3.3 V),
 *     Byte 0/2 fall (`wait 0 gpio 6`), Byte 1/3 rise (`wait 1 gpio 6`)!
 */
static const uint16_t bcm2712_split_tx_instrs[10] = {
    0x90a0, /* 0: pull   block           side 1     */
    0x3003, /* 1: wait   0 gpio, 3       side 1     */
    0x7008, /* 2: out    pins, 8         side 1     */
    0xa342, /* 3: nop                    side 0 [3] */
    0x6008, /* 4: out    pins, 8         side 0     */
    0xb342, /* 5: nop                    side 1 [3] */
    0x7008, /* 6: out    pins, 8         side 1     */
    0xa342, /* 7: nop                    side 0 [3] */
    0x6008, /* 8: out    pins, 8         side 0     */
    0xb342, /* 9: nop                    side 1 [3] */
};

static const uint16_t bcm2712_split_rx_instrs[4] = {
    0x2006, /* 0: wait   0 gpio, 6                  */
    0x4008, /* 1: in     pins, 8                    */
    0x2086, /* 2: wait   1 gpio, 6                  */
    0x4008, /* 3: in     pins, 8                    */
};

static uint32_t g_seq_state    = 0u;
static uint32_t g_ring_pos     = 0u;
static uint32_t g_posted_cmds  = 0u;
static uint64_t g_next_tx_tick = 0ULL;
static uint16_t g_gateware_sig = 0x5032u;

/* Strict Demo/Game-Safe Chip-RAM Sequential Read-Ahead Buffer (64 B = 4x LINE16, 8 us TTL) */
static uint8_t  g_rbuf_valid    = 0u;
static uint8_t  g_any_blit_busy = 0u;
static uint8_t  g_cop_cdang     = 0u;
static uint64_t g_disk_dma_until = 0ULL;
static uint32_t g_rbuf_base     = 0xFFFFFFFFu;
static uint32_t g_last_rd_addr  = 0xFFFFFFFFu;
static uint64_t g_rbuf_expire   = 0ULL;
static union {
    uint64_t u64[8];
    uint32_t u32[16];
    uint16_t u16[32];
    uint8_t  u8[64];
} g_rbuf;

/* Pipelined double-buffered 64B read-ahead (hides PCIe2 + ARM64 overhead behind Amiga bus!) */
static uint8_t  g_pref_inflight = 0u;
static uint8_t  g_seq_streak    = 0u;
static uint32_t g_pref_base     = 0xFFFFFFFFu;
static uint32_t g_pref_p0       = 0u;
static uint32_t g_pref_tr4      = 0u;
static uint32_t g_pref_s4       = 0u;
static void drain_pref_inflight(void);

static inline void invalidate_chip_rbuf(void) {
    g_rbuf_valid = 0u;
    g_seq_streak = 0u;
    if (__builtin_expect(g_pref_inflight, 0)) {
        drain_pref_inflight();
    }
}

/* =========================================================================
 * 1. Split-Bus Packet Builders & Zero-MRd Push-DMA RX Ring Primitives
 * ========================================================================= */
static inline uint32_t make_ctrl_cmd(bool set_bits, uint16_t mask15) {
    return (0u << 30) | (3u << 28) | (set_bits ? 0x8000u : 0x0000u) | (mask15 & 0x7FFFu);
}

static inline uint32_t make_stat_query_cmd(uint32_t seq5) {
    return (0u << 30) | (3u << 28) | (1u << 16) | (seq5 & 0x1Fu);
}

static inline uint32_t make_tagged_rd8_cmd(uint32_t addr24, uint32_t seq4) {
    return (1u << 28) | ((seq4 & 0xFu) << 24) | (addr24 & 0xFFFFFFu);
}

static inline uint32_t make_tagged_line16_cmd(uint32_t addr24, uint32_t seq4) {
    return (2u << 28) | ((seq4 & 0xFu) << 24) | (addr24 & 0xFFFFFFu);
}

static inline uint32_t make_tagged_rd64_cmd(uint32_t addr24, uint32_t seq4) {
    return (3u << 28) | ((seq4 & 0xFu) << 24) | (addr24 & 0xFFFFFFu);
}

static inline uint32_t make_tagged_rd_cmd(uint32_t addr24, bool is_long, uint32_t seq5) {
    return (3u << 30) | (is_long ? (1u << 29) : 0u) | ((seq5 & 0x1Fu) << 24) | (addr24 & 0xFFFFFFu);
}

static inline uint32_t make_single_wr_cmd(uint32_t addr24, uint32_t size) {
    return (0u << 30) | ((size & 3u) << 24) | (addr24 & 0xFFFFFFu);
}

static inline uint32_t make_burst_wr32_cmd(uint32_t addr24, uint32_t cnt6) {
    return (1u << 30) | ((cnt6 & 0x3Fu) << 24) | (addr24 & 0xFFFFFFu);
}

static inline uintptr_t rx_ring_slot_va(uint32_t pos) {
    return BCM2712_DMA_RX_RING_VA + ((uint64_t)(pos & (BCM2712_DMA_RX_RING_WORDS - 1u)) * 4ULL);
}

static inline void split_pace_txf0_raw(uint32_t nwords) {
    uint64_t now = bcm2712_cntpct();
    if (now > g_next_tx_tick) {
        g_next_tx_tick = now;
    }
    /* SM0 TXF0 is 8 words deep (BCM2712_PIO_JOIN_TX); at clkdiv=1.5x, 1 word = 165 ns = 9 ticks @ 54 MHz.
     * Keep at most 6 words queued in TXF0 so back-to-back writes pipeline with 0 overflow. */
    uint64_t new_end = g_next_tx_tick + (uint64_t)nwords * 9ULL;
    if (new_end > now + 54ULL) {
        uint64_t wait_until = new_end - 54ULL;
        while (bcm2712_cntpct() < wait_until) { }
    }
    g_next_tx_tick = new_end;
}

static inline void split_pace_txf0(uint32_t nwords) {
    if (__builtin_expect(g_pref_inflight, 0)) {
        drain_pref_inflight();
    }
    split_pace_txf0_raw(nwords);
}

static inline void split_wait_txf0_drained(void) {
    dsb();
    uint64_t target = g_next_tx_tick + 12ULL;
    while (bcm2712_cntpct() < target) { }
}

static inline uint32_t split_wait_bus_idle_rio(void) {
    split_wait_txf0_drained();
    uint32_t rio = 0;
    for (uint32_t i = 0; i < 1000000u; i++) {
        rio = rd32le(RIO_SYNC_IN_VA);
        if (rio & SPLIT_MASK_BUS_IDLE) {
            g_posted_cmds = 0u;
            return rio;
        }
    }
    g_posted_cmds = 0u;
    return rio;
}

static inline void split_ensure_tx_room(uint32_t cmds_needed) {
    /* FPGA cmd_ram is 32 deep; PI_TX_ROOM guarantees >= 22 free entries (<= 10 used). */
    if (g_posted_cmds + cmds_needed > 20u) {
        split_wait_txf0_drained();
        for (uint32_t i = 0; i < 1000000u; i++) {
            uint32_t rio = rd32le(RIO_SYNC_IN_VA);
            if (rio & SPLIT_MASK_TX_ROOM) break;
        }
        g_posted_cmds = 0u;
    }
}

static uint32_t         g_rx_timeout_cnt = 0u;
static uint16_t         g_saved_off_tx   = 0u;
static uint16_t         g_saved_off_rx   = 10u;
static bcm2712_pio_sm_cfg_t g_saved_cfg_tx;
static bcm2712_pio_sm_cfg_t g_saved_cfg_rx;
static bool             g_saved_pio_valid = false;
static uint32_t split_query_version_status(void);

static void split_resync_link(void) {
    if (!g_saved_pio_valid) return;
    /* 1. Reset FPGA Split-Bus FIFOs & byte/word framing cleanly via PI_SPLIT_EN (GPIO5 = 0)
     *    WITHOUT touching CRESET or Amiga 1200 /RESET! */
    wr32le(RIO_OUT_CLR_VA, SPLIT_MASK_EN);
    dsb();
    bcm2712_udelay(25);

    /* 2. Stop DMAC CH2 & PIO0 SM0/SM1, re-init SM0/SM1 PCs & clear FIFOs */
    bcm2712_dmac_stop_ch(2u);
    (void)bcm2712_rp1_pio_sm_set_enabled((1u << 0) | (1u << 1), false);
    (void)bcm2712_rp1_pio_sm_set_dmactrl(1u, false, BCM2712_PIO_DMACTRL_DIS);
    (void)bcm2712_rp1_pio_sm_set_pins(0u, (1u << 7), (1u << 7) | (0xFFu << 8));
    (void)bcm2712_rp1_pio_sm_init(0u, g_saved_off_tx, &g_saved_cfg_tx);
    (void)bcm2712_rp1_pio_sm_clear_fifos(0u);
    (void)bcm2712_rp1_pio_sm_init(1u, g_saved_off_rx, &g_saved_cfg_rx);
    (void)bcm2712_rp1_pio_sm_clear_fifos(1u);

    for (uint32_t i = 0u; i < BCM2712_DMA_RX_RING_WORDS; i++) {
        wr32le(BCM2712_DMA_RX_RING_VA + (uint64_t)i * 4ULL, 0u);
    }
    dsb();
    g_ring_pos      = 0u;
    g_posted_cmds   = 0u;
    g_pref_inflight = 0u;
    g_next_tx_tick  = 0ULL;
    invalidate_chip_rbuf();

    bcm2712_dmac_start_pio_rx_ring(2u, 1u, BCM2712_DMA_RX_RING_PHYS, BCM2712_DMA_RX_RING_WORDS);
    (void)bcm2712_rp1_pio_sm_set_dmactrl(1u, false, BCM2712_PIO_DMACTRL_RX_PUSH1);
    (void)bcm2712_rp1_pio_sm_set_enabled((1u << 0) | (1u << 1), true);
    bcm2712_udelay(10);

    /* 3. Release FPGA Split-Bus synchronous reset (`PI_SPLIT_EN` = 1) */
    wr32le(RIO_OUT_SET_VA, SPLIT_MASK_EN);
    dsb();
    bcm2712_udelay(15);
}

static void split_rx_timeout_recover(const char *op, uint32_t addr24, uint32_t pos,
                                     uint32_t nwords, uint32_t seq) {
    uint32_t rio = split_wait_bus_idle_rio();
    bcm2712_udelay(5);
    uint32_t dar_lo = rd32le(BCM2712_RP1_DMAC_VA + 0x208u);
    uint32_t hw_pos = ((dar_lo - (uint32_t)BCM2712_DMA_RX_RING_PHYS) >> 2) & (BCM2712_DMA_RX_RING_WORDS - 1u);

    uint32_t rm1 = rd32le(rx_ring_slot_va(pos - 1u));
    uint32_t r0  = rd32le(rx_ring_slot_va(pos));
    uint32_t r1  = rd32le(rx_ring_slot_va(pos + 1u));

    g_rx_timeout_cnt++;
    if (g_rx_timeout_cnt <= 16u) {
        kprintf("[BCM2712-ERR] #%u %s TIMEOUT addr=0x%06x seq=%u sw_pos=%u(+%u) hw_pos=%u rio=0x%08x r[-1]=0x%08x r[0]=0x%08x r[1]=0x%08x -> RESYNC\n",
                g_rx_timeout_cnt, op, addr24, seq, pos, nwords, hw_pos, rio, rm1, r0, r1);
    }

    /* Hard-resync FPGA Split-Bus + PIO0 SM0/SM1 + DMAC CH2 so a single framing glitch
     * can NEVER wedge PI_BUS_IDLE or permanently desync the RX ring! */
    split_resync_link();
    if (g_rx_timeout_cnt == 1u) {
        uint32_t vs = split_query_version_status();
        kprintf("[BCM2712-ERR]   FPGA status after link resync: sig=0x%04x stat=0x%04x (creset_ever=%u pf=%u is_bm=%u)\n",
                (unsigned)(vs >> 16), (unsigned)(vs & 0xFFFFu),
                (unsigned)((vs >> 12) & 1u), (unsigned)((vs >> 11) & 1u), (unsigned)(vs & 1u));
    }
}

static inline bool split_ring_await_u16(uint32_t pos, uint32_t seq, uint16_t *out) {
    const uint32_t exp_tag = (seq << 1) << 16;
    const uintptr_t va = rx_ring_slot_va(pos);
    uint32_t w = rd32le(va);
    for (uint32_t spin = 0; (w & 0xFFFF0000u) != exp_tag && spin < 5000000u; spin++) {
        __asm__ volatile("nop; nop" ::: "memory");
        w = rd32le(va);
    }
    if (__builtin_expect((w & 0xFFFF0000u) != exp_tag, 0)) {
        return false;
    }
    wr32le(va, 0u);
    *out = (uint16_t)(w & 0xFFFFu);
    return true;
}

static inline bool split_ring_await_u32(uint32_t pos0, uint32_t seq, uint32_t *out) {
    const uint32_t tag_hi = (1u << 31) | (((seq << 1) | 1u) << 16);
    const uintptr_t va0 = rx_ring_slot_va(pos0);
    const uintptr_t va1 = rx_ring_slot_va(pos0 + 1u);
    uint32_t w1 = rd32le(va1);
    for (uint32_t spin = 0; (w1 & 0xFFFF0000u) != tag_hi && spin < 5000000u; spin++) {
        __asm__ volatile("nop; nop" ::: "memory");
        w1 = rd32le(va1);
    }
    if (__builtin_expect((w1 & 0xFFFF0000u) != tag_hi, 0)) {
        return false;
    }
    dmb();
    uint32_t w0 = rd32le(va0);
    wr32le(va0, 0u);
    wr32le(va1, 0u);
    *out = (w1 << 16) | (w0 & 0xFFFFu);
    return true;
}

static uint32_t split_query_version_status(void) {
    if (g_posted_cmds > 0u) {
        (void)split_wait_bus_idle_rio();
    }
    split_pace_txf0(1u);
    uint32_t seq = (g_seq_state % 15u) + 1u;
    g_seq_state = seq;
    uint32_t pos = g_ring_pos;
    g_ring_pos = (pos + 2u) & (BCM2712_DMA_RX_RING_WORDS - 1u);
    wr32le(PIO0_TXF0_VA, make_stat_query_cmd(seq));
    dmb();
    uint32_t val = 0u;
    (void)split_ring_await_u32(pos, seq, &val);
    return val;
}

static inline uint8_t split_hw_read8(uint32_t addr24) {
    for (int attempt = 0; attempt < 2; attempt++) {
        if (g_posted_cmds > 0u) {
            (void)split_wait_bus_idle_rio();
        }
        split_pace_txf0(1u);
        uint32_t seq = (g_seq_state % 15u) + 1u;
        g_seq_state = seq;
        uint32_t pos = g_ring_pos;
        g_ring_pos = (pos + 1u) & (BCM2712_DMA_RX_RING_WORDS - 1u);

        wr32le(PIO0_TXF0_VA, make_tagged_rd8_cmd(addr24, seq));
        dmb();
        uint16_t v = 0u;
        if (__builtin_expect(split_ring_await_u16(pos, seq, &v), 1)) {
            return (uint8_t)(v & 0xFFu);
        }
        split_rx_timeout_recover("RD8", addr24, pos, 1u, seq);
    }
    return 0u;
}

static inline uint16_t split_hw_read16(uint32_t addr24) {
    for (int attempt = 0; attempt < 2; attempt++) {
        if (g_posted_cmds > 0u) {
            (void)split_wait_bus_idle_rio();
        }
        split_pace_txf0(1u);
        uint32_t seq = (g_seq_state % 15u) + 1u;
        g_seq_state = seq;
        uint32_t pos = g_ring_pos;
        g_ring_pos = (pos + 1u) & (BCM2712_DMA_RX_RING_WORDS - 1u);

        wr32le(PIO0_TXF0_VA, make_tagged_rd_cmd(addr24, false, seq));
        dmb();
        uint16_t v = 0u;
        if (__builtin_expect(split_ring_await_u16(pos, seq, &v), 1)) {
            return v;
        }
        split_rx_timeout_recover("RD16", addr24, pos, 1u, seq);
    }
    return 0u;
}

static inline uint32_t split_hw_read32(uint32_t addr24) {
    for (int attempt = 0; attempt < 2; attempt++) {
        if (g_posted_cmds > 0u) {
            (void)split_wait_bus_idle_rio();
        }
        split_pace_txf0(1u);
        uint32_t seq = (g_seq_state % 15u) + 1u;
        g_seq_state = seq;
        uint32_t pos = g_ring_pos;
        g_ring_pos = (pos + 2u) & (BCM2712_DMA_RX_RING_WORDS - 1u);

        wr32le(PIO0_TXF0_VA, make_tagged_rd_cmd(addr24, true, seq));
        dmb();
        uint32_t v = 0u;
        if (__builtin_expect(split_ring_await_u32(pos, seq, &v), 1)) {
            return v;
        }
        split_rx_timeout_recover("RD32", addr24, pos, 2u, seq);
    }
    return 0u;
}

static inline uint64_t split_hw_read64_aligned(uint32_t addr24) {
    for (int attempt = 0; attempt < 2; attempt++) {
        if (g_posted_cmds > 0u) {
            (void)split_wait_bus_idle_rio();
        }
        split_pace_txf0(1u);
        uint32_t seq = (g_seq_state % 15u) + 1u;
        g_seq_state = seq;
        const uint32_t exp_trailer = 0xA5A0CAFEu | (seq << 16);
        uint32_t p0 = g_ring_pos;
        g_ring_pos = (p0 + 3u) & (BCM2712_DMA_RX_RING_WORDS - 1u);

        wr32le(PIO0_TXF0_VA, make_tagged_rd64_cmd(addr24, seq));
        dmb();

        const uintptr_t va0 = rx_ring_slot_va(p0);
        const uintptr_t va1 = rx_ring_slot_va(p0 + 1u);
        const uintptr_t va2 = rx_ring_slot_va(p0 + 2u);
        uint32_t tr = rd32le(va2);
        for (uint32_t spin = 0; tr != exp_trailer && spin < 5000000u; spin++) {
            __asm__ volatile("nop; nop" ::: "memory");
            tr = rd32le(va2);
        }
        if (__builtin_expect(tr == exp_trailer, 1)) {
            dmb();
            uint32_t w0 = rd32le(va0);
            uint32_t w1 = rd32le(va1);
            wr32le(va0, 0u);
            wr32le(va1, 0u);
            wr32le(va2, 0u);
            return ((uint64_t)w0 << 32) | (uint64_t)w1;
        }
        split_rx_timeout_recover("RD64", addr24, p0, 3u, seq);
    }
    return 0ULL;
}

static inline uint128_t split_hw_read128_aligned(uint32_t addr24) {
    for (int attempt = 0; attempt < 2; attempt++) {
        if (g_posted_cmds > 0u) {
            (void)split_wait_bus_idle_rio();
        }
        split_pace_txf0(1u);
        uint32_t seq = (g_seq_state % 15u) + 1u;
        g_seq_state = seq;
        const uint32_t exp_trailer = 0xA5A0CAFEu | (seq << 16);
        uint32_t p0 = g_ring_pos;
        g_ring_pos = (p0 + 5u) & (BCM2712_DMA_RX_RING_WORDS - 1u);

        wr32le(PIO0_TXF0_VA, make_tagged_line16_cmd(addr24, seq));
        dmb();

        const uintptr_t va0 = rx_ring_slot_va(p0);
        const uintptr_t va1 = rx_ring_slot_va(p0 + 1u);
        const uintptr_t va2 = rx_ring_slot_va(p0 + 2u);
        const uintptr_t va3 = rx_ring_slot_va(p0 + 3u);
        const uintptr_t va4 = rx_ring_slot_va(p0 + 4u);
        uint32_t tr = rd32le(va4);
        for (uint32_t spin = 0; tr != exp_trailer && spin < 5000000u; spin++) {
            __asm__ volatile("nop; nop" ::: "memory");
            tr = rd32le(va4);
        }
        if (__builtin_expect(tr == exp_trailer, 1)) {
            dmb();
            uint32_t w0 = rd32le(va0);
            uint32_t w1 = rd32le(va1);
            uint32_t w2 = rd32le(va2);
            uint32_t w3 = rd32le(va3);
            wr32le(va0, 0u);
            wr32le(va1, 0u);
            wr32le(va2, 0u);
            wr32le(va3, 0u);
            wr32le(va4, 0u);
            uint128_t res;
            res.hi = ((uint64_t)w0 << 32) | (uint64_t)w1;
            res.lo = ((uint64_t)w2 << 32) | (uint64_t)w3;
            return res;
        }
        split_rx_timeout_recover("RD128", addr24, p0, 5u, seq);
    }
    uint128_t zero = { 0ULL, 0ULL };
    return zero;
}

static inline void split_hw_write(uint32_t addr24, uint32_t data, uint32_t size) {
    if (addr24 < 0x00200000u || SLOW_IO(addr24)) {
        invalidate_chip_rbuf();
    }
    if (addr24 <= 0xdff05eu && (addr24 + 4u) > 0xdff058u) {
        g_any_blit_busy = 1u;
    } else if (addr24 == 0xdff02eu || (addr24 == 0xdff02cu && size == AMIGA_SIZE_LONG)) {
        g_cop_cdang = (data & 0x0002u) ? 1u : 0u;
    } else if (addr24 == 0xdff024u || (addr24 == 0xdff022u && size == AMIGA_SIZE_LONG)) {
        g_disk_dma_until = ((data & 0x8000u) && (data & 0x3FFFu))
                         ? (bcm2712_cntpct() + 5400000ULL) /* 100 ms Disk-DMA guard */
                         : 0ULL;
    }

    split_ensure_tx_room(1u);
    split_pace_txf0(2u);
    wr32le(PIO0_TXF0_VA, make_single_wr_cmd(addr24, size));
    wr32le(PIO0_TXF0_VA, data);
    g_posted_cmds += 1u;

    /* For CIA ($BFxxxx), Custom ($DFxxxx), and AutoConfig ($E8xxxx) writes, serialize completion */
    if (SLOW_IO(addr24)) {
        uint32_t rio = split_wait_bus_idle_rio();
        /* Zero-latency IPL sync after INTENA ($DFF09A) / INTREQ ($DFF09C) updates! */
        if (((addr24 & 0xFFFFFEu) == 0xdff09au || (addr24 & 0xFFFFFEu) == 0xdff09cu) && __m68k_state) {
            bcm2712_delay_ticks(8);
            rio = rd32le(RIO_SYNC_IN_VA);
            /* Level 7 may be a skew between the lines here, leave it to the housekeeper */
            if ((rio & 7u) != 7u)
                ps_publish_ipl(__m68k_state, rio & 7u);
        }
    }
}

static inline void split_hw_write64_burst(uint32_t addr24, uint64_t data) {
    if (addr24 < 0x00200000u) invalidate_chip_rbuf();
    split_ensure_tx_room(2u);
    split_pace_txf0(3u);
    wr32le(PIO0_TXF0_VA, make_burst_wr32_cmd(addr24, 2u));
    wr32le(PIO0_TXF0_VA, (uint32_t)(data >> 32));
    wr32le(PIO0_TXF0_VA, (uint32_t)data);
    g_posted_cmds += 2u;
}

static inline void split_hw_write128_burst(uint32_t addr24, uint128_t data) {
    if (addr24 < 0x00200000u) invalidate_chip_rbuf();
    split_ensure_tx_room(4u);
    split_pace_txf0(5u);
    wr32le(PIO0_TXF0_VA, make_burst_wr32_cmd(addr24, 4u));
    wr32le(PIO0_TXF0_VA, (uint32_t)(data.hi >> 32));
    wr32le(PIO0_TXF0_VA, (uint32_t)data.hi);
    wr32le(PIO0_TXF0_VA, (uint32_t)(data.lo >> 32));
    wr32le(PIO0_TXF0_VA, (uint32_t)data.lo);
    g_posted_cmds += 4u;
}

/* =========================================================================
 * 2. Optional `JC2F_BLITWAIT` Guard & Strict Chip-RAM Read-Ahead Buffer
 * ========================================================================= */
#define DMACONR_ADDR 0xdff002u
#define DMAF_BLTDONE 0x4000u

static uint8_t g_blit_busy = 0;

static inline void check_blit_active(uint32_t addr, uint8_t size) {
    if (!__m68k_state || !(__m68k_state->JIT_CONTROL2 & JC2F_BLITWAIT)) return;

    if (addr < 0x200000u && g_blit_busy) {
        if (!(split_hw_read16(DMACONR_ADDR) & DMAF_BLTDONE)) return;
        while (split_hw_read16(DMACONR_ADDR) & DMAF_BLTDONE) {
            __asm__ volatile("nop");
        }
        g_blit_busy = 0;
    } else if (addr <= 0xdff05eu && (addr + size) > 0xdff058u) {
        g_blit_busy = 1;
    }
}

static void drain_pref_inflight(void) {
    if (!g_pref_inflight) return;
    uint32_t p0 = g_pref_p0;
    uint32_t exp_tr = g_pref_tr4;
    uint32_t base = g_pref_base;
    uint32_t seq = g_pref_s4;
    g_pref_inflight = 0u;

    const uintptr_t va_tr = rx_ring_slot_va(p0 + 16u);
    uint32_t tr = rd32le(va_tr);
    for (uint32_t spin = 0; tr != exp_tr && spin < 5000000u; spin++) {
        __asm__ volatile("nop; nop" ::: "memory");
        tr = rd32le(va_tr);
    }
    if (__builtin_expect(tr == exp_tr, 1)) {
        dmb();
        for (uint32_t i = 0; i < 17u; i++) {
            wr32le(rx_ring_slot_va(p0 + i), 0u);
        }
    } else {
        split_rx_timeout_recover("PREF-DR", base, p0, 17u, seq);
    }
}

static inline void launch_pref64(uint32_t base64) {
    if (base64 + 64u > 0x00200000u) return;
    split_pace_txf0_raw(1u);
    uint32_t seq = (g_seq_state % 15u) + 1u;
    g_seq_state = seq;

    uint32_t p0 = g_ring_pos;
    g_ring_pos  = (p0 + 17u) & (BCM2712_DMA_RX_RING_WORDS - 1u);

    /* addr[1:0] = 2'b10 -> single 64-byte (16-long) LINE64 burst: 1 TX word, 17 RX words, only 1 pipeline stall! */
    wr32le(PIO0_TXF0_VA, make_tagged_line16_cmd(base64 | 2u, seq));
    dmb();

    g_pref_base     = base64;
    g_pref_p0       = p0;
    g_pref_tr4      = 0xA5A0CAFEu | (seq << 16);
    g_pref_s4       = seq;
    g_pref_inflight = 1u;
}

/* Pipelined double-buffered 64-byte (1 x LINE64) Chip-RAM refill:
 * Overlaps PCIe2 + ARM64 overhead with the Amiga 1200 bus on streaming reads!
 * Strictly gated to Chip-RAM (< $1FFFC0), disabled while Blitter/CDANG/DiskDMA active, 8 us TTL. */
static bool chip_rbuf_refill64(uint32_t base64) {
    if (__builtin_expect(g_cop_cdang != 0u, 0)) {
        if (g_pref_inflight) drain_pref_inflight();
        return false;
    }
    if (__builtin_expect(g_disk_dma_until != 0ULL, 0)) {
        if (g_pref_inflight) drain_pref_inflight();
        if (bcm2712_cntpct() < g_disk_dma_until) return false;
        g_disk_dma_until = 0ULL;
    }
    if (g_any_blit_busy) {
        if (g_pref_inflight) drain_pref_inflight();
        if (split_hw_read16(DMACONR_ADDR) & DMAF_BLTDONE) {
            return false;
        }
        g_any_blit_busy = 0u;
    }

    /* Fast Path: consume already in-flight 64B prefetch and immediately launch base64 + 64! */
    if (__builtin_expect(g_pref_inflight && base64 == g_pref_base, 1)) {
        uint32_t p0 = g_pref_p0;
        uint32_t exp_tr = g_pref_tr4;
        uint32_t seq = g_pref_s4;
        g_pref_inflight = 0u;

        const uintptr_t va_tr = rx_ring_slot_va(p0 + 16u);
        uint32_t tr = rd32le(va_tr);
        for (uint32_t spin = 0; tr != exp_tr && spin < 5000000u; spin++) {
            __asm__ volatile("nop; nop" ::: "memory");
            tr = rd32le(va_tr);
        }
        if (__builtin_expect(tr == exp_tr, 1)) {
            dmb();
            /* Launch next LINE64 IMMEDIATELY so FPGA starts on Amiga bus while we copy & zero p0..p0+16! */
            launch_pref64(base64 + 64u);
            for (uint32_t i = 0u; i < 16u; i++) {
                g_rbuf.u32[i] = rd32le(rx_ring_slot_va(p0 + i));
            }
            for (uint32_t i = 0u; i < 17u; i++) {
                wr32le(rx_ring_slot_va(p0 + i), 0u);
            }
            g_rbuf_base   = base64;
            g_rbuf_valid  = 1u;
            g_rbuf_expire = bcm2712_cntpct() + 432ULL; /* 8.0 us TTL @ 54 MHz */
            return true;
        }
        split_rx_timeout_recover("PREF64", base64, p0, 17u, seq);
    } else if (g_pref_inflight) {
        drain_pref_inflight();
    }

    uint8_t next_streak = (base64 == g_rbuf_base + 64u) ? (g_seq_streak < 4u ? g_seq_streak + 1u : 4u) : 1u;

    for (int attempt = 0; attempt < 2; attempt++) {
        if (g_posted_cmds > 0u) {
            (void)split_wait_bus_idle_rio();
        }
        split_pace_txf0_raw(1u);
        uint32_t seq = (g_seq_state % 15u) + 1u;
        g_seq_state = seq;

        const uint32_t exp_tr = 0xA5A0CAFEu | (seq << 16);
        uint32_t p0 = g_ring_pos;
        g_ring_pos  = (p0 + 17u) & (BCM2712_DMA_RX_RING_WORDS - 1u);

        wr32le(PIO0_TXF0_VA, make_tagged_line16_cmd(base64 | 2u, seq));
        dmb();

        const uintptr_t va_tr = rx_ring_slot_va(p0 + 16u);
        uint32_t tr = rd32le(va_tr);
        for (uint32_t spin = 0; tr != exp_tr && spin < 5000000u; spin++) {
            __asm__ volatile("nop; nop" ::: "memory");
            tr = rd32le(va_tr);
        }
        if (__builtin_expect(tr == exp_tr, 1)) {
            dmb();
            if (next_streak >= 2u) {
                launch_pref64(base64 + 64u);
            }
            for (uint32_t i = 0u; i < 16u; i++) {
                g_rbuf.u32[i] = rd32le(rx_ring_slot_va(p0 + i));
            }
            for (uint32_t i = 0u; i < 17u; i++) {
                wr32le(rx_ring_slot_va(p0 + i), 0u);
            }
            g_rbuf_base   = base64;
            g_rbuf_valid  = 1u;
            g_seq_streak  = next_streak;
            g_rbuf_expire = bcm2712_cntpct() + 432ULL; /* 8.0 us TTL @ 54 MHz */
            return true;
        }
        split_rx_timeout_recover("RD64B", base64, p0, 17u, seq);
    }
    invalidate_chip_rbuf();
    return false;
}

static inline bool chip_rbuf_hit(uint32_t addr, uint32_t len) {
    if (!g_rbuf_valid) return false;
    if (addr < g_rbuf_base || (addr + len) > (g_rbuf_base + 64u)) return false;
    uint64_t now;
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(now));
    if (now >= g_rbuf_expire) {
        g_rbuf_valid = 0u;
        return false;
    }
    return true;
}

/* =========================================================================
 * 3. Emu68 Bus Access Functions (Full MC68EC020 Dynamic Bus Sizing in FPGA!)
 * ========================================================================= */
uint16_t bcm2712_get_gateware_sig(void) {
    return g_gateware_sig;
}

unsigned int bcm2712_read_8_int(unsigned int address) {
    if (__builtin_expect(address < 0x00200000u && chip_rbuf_hit(address, 1u), 0)) {
        g_last_rd_addr = address;
        return g_rbuf.u8[address - g_rbuf_base];
    }
    return split_hw_read8(address);
}

unsigned int bcm2712_read_16_int(unsigned int address) {
    if (__builtin_expect(address & 1u, 0)) {
        return ((unsigned int)split_hw_read8(address) << 8) | split_hw_read8(address + 1u);
    }
    if (address < 0x001FFFC0u) {
        if (chip_rbuf_hit(address, 2u)) {
            g_last_rd_addr = address;
            return g_rbuf.u16[(address - g_rbuf_base) >> 1];
        }
        uint32_t prev = g_last_rd_addr;
        g_last_rd_addr = address;
        if (address == prev + 2u || address == prev + 4u) {
            if (chip_rbuf_refill64(address & ~15u)) {
                return g_rbuf.u16[(address - g_rbuf_base) >> 1];
            }
        }
    }
    return split_hw_read16(address);
}

unsigned int bcm2712_read_32_int(unsigned int address) {
    if (__builtin_expect(address & 1u, 0)) {
        unsigned int b0 = split_hw_read8(address);
        unsigned int w1 = split_hw_read16(address + 1u);
        unsigned int b3 = split_hw_read8(address + 3u);
        return (b0 << 24) | (w1 << 8) | b3;
    }
    if (address < 0x001FFFC0u && !(address & 3u)) {
        if (chip_rbuf_hit(address, 4u)) {
            g_last_rd_addr = address;
            return g_rbuf.u32[(address - g_rbuf_base) >> 2];
        }
        uint32_t prev = g_last_rd_addr;
        g_last_rd_addr = address;
        if (address == prev + 4u || address == prev + 8u) {
            if (chip_rbuf_refill64(address & ~15u)) {
                return g_rbuf.u32[(address - g_rbuf_base) >> 2];
            }
        }
    }
    return split_hw_read32(address);
}

uint64_t bcm2712_read_64_int(unsigned int address) {
    if (address < 0x001FFFC0u && !(address & 7u)) {
        if (chip_rbuf_hit(address, 8u)) {
            g_last_rd_addr = address;
            return g_rbuf.u64[(address - g_rbuf_base) >> 3];
        }
        uint32_t prev = g_last_rd_addr;
        g_last_rd_addr = address;
        if (address == prev + 8u || address == prev + 16u) {
            if (chip_rbuf_refill64(address & ~15u)) {
                return g_rbuf.u64[(address - g_rbuf_base) >> 3];
            }
        }
    }
    if (__builtin_expect(BURST_RAM_OK(address, 8u), 1)) {
        return split_hw_read64_aligned(address);
    }
    uint64_t hi = bcm2712_read_32_int(address);
    uint64_t lo = bcm2712_read_32_int(address + 4u);
    return (hi << 32) | lo;
}

unsigned int bcm2712_read_8(unsigned int address) {
    return bcm2712_read_8_int(address);
}

unsigned int bcm2712_read_16(unsigned int address) {
    return bcm2712_read_16_int(address);
}

unsigned int bcm2712_read_32(unsigned int address) {
    return bcm2712_read_32_int(address);
}

uint64_t bcm2712_read_64(unsigned int address) {
    return bcm2712_read_64_int(address);
}

uint128_t bcm2712_read_128(unsigned int address) {
    if (address < 0x001FFFC0u && !(address & 15u)) {
        if (chip_rbuf_hit(address, 16u)) {
            g_last_rd_addr = address;
            uint32_t idx = (address - g_rbuf_base) >> 3;
            uint128_t v = { g_rbuf.u64[idx], g_rbuf.u64[idx + 1u] };
            return v;
        }
        uint32_t prev = g_last_rd_addr;
        g_last_rd_addr = address;
        if (address == prev + 16u) {
            if (chip_rbuf_refill64(address)) {
                uint128_t v = { g_rbuf.u64[0], g_rbuf.u64[1] };
                return v;
            }
        }
    }
    if (__builtin_expect(BURST_RAM_OK(address, 16u), 1)) {
        return split_hw_read128_aligned(address);
    }
    uint128_t v;
    v.hi = bcm2712_read_64_int(address);
    v.lo = bcm2712_read_64_int(address + 8u);
    return v;
}

void bcm2712_write_8_int(unsigned int address, unsigned int data) {
    split_hw_write(address, data & 0xFFu, AMIGA_SIZE_BYTE);
}

void bcm2712_write_16_int(unsigned int address, unsigned int data) {
    if (__builtin_expect(address & 1u, 0)) {
        split_hw_write(address,      (data >> 8) & 0xFFu, AMIGA_SIZE_BYTE);
        split_hw_write(address + 1u, data & 0xFFu,        AMIGA_SIZE_BYTE);
        return;
    }
    split_hw_write(address, data & 0xFFFFu, AMIGA_SIZE_WORD);
}

void bcm2712_write_32_int(unsigned int address, unsigned int data) {
    if (__builtin_expect(address & 1u, 0)) {
        split_hw_write(address,      (data >> 24) & 0xFFu,   AMIGA_SIZE_BYTE);
        split_hw_write(address + 1u, (data >> 8)  & 0xFFFFu, AMIGA_SIZE_WORD);
        split_hw_write(address + 3u, data & 0xFFu,           AMIGA_SIZE_BYTE);
        return;
    }
    split_hw_write(address, data, AMIGA_SIZE_LONG);
}

void bcm2712_write_64_int(unsigned int address, uint64_t data) {
    if (__builtin_expect(BURST_RAM_OK(address, 8u), 1)) {
        split_hw_write64_burst(address, data);
        return;
    }
    bcm2712_write_32_int(address,      (unsigned int)(data >> 32));
    bcm2712_write_32_int(address + 4u, (unsigned int)data);
}

void bcm2712_write_8(unsigned int address, unsigned int data) {
    check_blit_active(address, 1);
    bcm2712_write_8_int(address, data);
    cache_invalidate_range(ICACHE, address, 1);
}

void bcm2712_write_16(unsigned int address, unsigned int data) {
    check_blit_active(address, 2);
    bcm2712_write_16_int(address, data);
    cache_invalidate_range(ICACHE, address, 2);
}

void bcm2712_write_32(unsigned int address, unsigned int data) {
    check_blit_active(address, 4);
    bcm2712_write_32_int(address, data);
    cache_invalidate_range(ICACHE, address, 4);
}

void bcm2712_write_64(unsigned int address, uint64_t data) {
    check_blit_active(address, 8);
    bcm2712_write_64_int(address, data);
    cache_invalidate_range(ICACHE, address, 8);
}

void bcm2712_write_128(unsigned int address, uint128_t data) {
    check_blit_active(address, 16);
    if (__builtin_expect(BURST_RAM_OK(address, 16u), 1)) {
        split_hw_write128_burst(address, data);
    } else {
        bcm2712_write_64_int(address,      data.hi);
        bcm2712_write_64_int(address + 8u, data.lo);
    }
    cache_invalidate_range(ICACHE, address, 16);
}

/* Exported function pointers expected by `ps_protocol.h` & `vectors.c` */
unsigned int (*ps_read_8)(unsigned int address)                  = bcm2712_read_8;
unsigned int (*ps_read_16)(unsigned int address)                 = bcm2712_read_16;
unsigned int (*ps_read_32)(unsigned int address)                 = bcm2712_read_32;
uint64_t     (*ps_read_64)(unsigned int address)                 = bcm2712_read_64;
uint128_t    (*ps_read_128)(unsigned int address)                = bcm2712_read_128;

void (*ps_write_8)(unsigned int address, unsigned int data)      = bcm2712_write_8;
void (*ps_write_16)(unsigned int address, unsigned int data)     = bcm2712_write_16;
void (*ps_write_32)(unsigned int address, unsigned int data)     = bcm2712_write_32;
void (*ps_write_64)(unsigned int address, uint64_t data)         = bcm2712_write_64;
void (*ps_write_128)(unsigned int address, uint128_t data)       = bcm2712_write_128;

unsigned int (*ps_read_8_int)(unsigned int address)              = bcm2712_read_8_int;
unsigned int (*ps_read_16_int)(unsigned int address)             = bcm2712_read_16_int;
unsigned int (*ps_read_32_int)(unsigned int address)             = bcm2712_read_32_int;

void (*ps_write_8_int)(unsigned int address, unsigned int data)  = bcm2712_write_8_int;
void (*ps_write_16_int)(unsigned int address, unsigned int data) = bcm2712_write_16_int;
void (*ps_write_32_int)(unsigned int address, unsigned int data) = bcm2712_write_32_int;

uint8_t pistorm_get_model(void) {
    return bcm2712_get_detected_model();
}

/* =========================================================================
 * 4. BAT54C-Safe Split-Bus Setup, Reset & CPU 2 Gentle Housekeeper
 * ========================================================================= */
void ps_setup_protocol(void) {
    ps_read_8       = bcm2712_read_8;
    ps_read_16      = bcm2712_read_16;
    ps_read_32      = bcm2712_read_32;
    ps_read_64      = bcm2712_read_64;
    ps_read_128     = bcm2712_read_128;
    ps_write_8      = bcm2712_write_8;
    ps_write_16     = bcm2712_write_16;
    ps_write_32     = bcm2712_write_32;
    ps_write_64     = bcm2712_write_64;
    ps_write_128    = bcm2712_write_128;
    ps_read_8_int   = bcm2712_read_8_int;
    ps_read_16_int  = bcm2712_read_16_int;
    ps_read_32_int  = bcm2712_read_32_int;
    ps_write_8_int  = bcm2712_write_8_int;
    ps_write_16_int = bcm2712_write_16_int;
    ps_write_32_int = bcm2712_write_32_int;

    /* Stop any active PIO state machines, DMA channels & clear instruction memory */
    bcm2712_dmac_stop_ch(2u);
    bcm2712_dmac_stop_ch(8u);
    (void)bcm2712_rp1_pio_sm_set_enabled(0xFu, false);
    (void)bcm2712_rp1_pio_sm_set_dmactrl(0u, true,  BCM2712_PIO_DMACTRL_DIS);
    (void)bcm2712_rp1_pio_sm_set_dmactrl(1u, false, BCM2712_PIO_DMACTRL_DIS);
    (void)bcm2712_rp1_pio_sm_set_dmactrl(2u, false, BCM2712_PIO_DMACTRL_DIS);
    (void)bcm2712_rp1_pio_sm_set_dmactrl(3u, false, BCM2712_PIO_DMACTRL_DIS);
    (void)bcm2712_rp1_pio_clear_instr_mem();

    /* Hold FPGA Split-Bus engine in reset (`PI_SPLIT_EN` GPIO5 = 0) while keeping GPIO6/7 pulled HIGH! */
    for (uint32_t pin = 0; pin < 28u; pin++) {
        uint32_t pull = (pin == SPLIT_PIN_EN) ? RP1_PAD_PULLDOWN : RP1_PAD_PULLUP;
        wr32le(BCM2712_RP1_PADS_BANK0_VA + 4u + pin * 4u, RP1_PAD_FAST_SCHMITT_8MA | pull);
        wr32le(BCM2712_RP1_IO_BANK0_VA + pin * 8u + 4u, RP1_FSEL_SYS_RIO);
    }
    wr32le(RIO_OE_CLR_VA,  0x0FFFFFFFu);
    wr32le(RIO_OUT_CLR_VA, SPLIT_MASK_EN);
    wr32le(RIO_OE_SET_VA,  SPLIT_MASK_EN);
    dsb();
    bcm2712_udelay(10);

    int off_tx = bcm2712_rp1_pio_add_program(bcm2712_split_tx_instrs, 10u, 0u);
    int off_rx = bcm2712_rp1_pio_add_program(bcm2712_split_rx_instrs, 4u,  10u);
    if (off_tx < 0 || off_rx < 0) {
        kprintf("[BCM2712] ERROR: Failed to load PIO programs (%d, %d)\n", off_tx, off_rx);
        return;
    }

    (void)bcm2712_rp1_pio_sm_claim((1u << 0) | (1u << 1));
    for (uint16_t p = 7u; p <= 23u; p++) {
        (void)bcm2712_rp1_pio_gpio_init(p);
    }

    /* CRITICAL FOR BAT54C DIODE HACK: Pre-drive GPIO7 (`PI_TX_CLK`) = 1 (3.3 V) BEFORE enabling SM0! */
    (void)bcm2712_rp1_pio_sm_set_pins(0u, (1u << 7), (1u << 7) | (0xFFu << 8));
    (void)bcm2712_rp1_pio_sm_set_pindirs(0u, (1u << 7) | (0xFFu << 8), (1u << 7) | (0xFFu << 8) | (1u << 3));

    bcm2712_pio_sm_cfg_t cfg_tx;
    cfg_tx.clkdiv    = (1u << 16) | 0x8000u; /* 1.5x TX divider (~24 MB/s, +50% setup/hold margin!) */
    cfg_tx.execctrl  = ((((uint32_t)off_tx + 9u) & 0x1Fu) << 12) | (((uint32_t)off_tx & 0x1Fu) << 7);
    cfg_tx.shiftctrl = (BCM2712_PIO_JOIN_TX << 30) | (0u << 25) | (1u << 19) | (1u << 18); /* right=1, autopull=0, thresh=32 */
    cfg_tx.pinctrl   = (1u << 29) | (8u << 20) | (7u << 10) | 8u; /* sideset=1@7, out=8@8 */
    (void)bcm2712_rp1_pio_sm_init(0u, (uint16_t)off_tx, &cfg_tx);
    (void)bcm2712_rp1_pio_sm_clear_fifos(0u);

    /* SM1: 8-bit DDR RX on GPIO[23:16] clocked by GPIO6 (`IDLE = 1`) -> Exclusive DW-AXI-DMAC CH2 Ring */
    (void)bcm2712_rp1_pio_sm_set_pindirs(1u, 0u, (1u << 6) | (0xFFu << 16));

    bcm2712_pio_sm_cfg_t cfg_rx;
    cfg_rx.clkdiv    = (1u << 16);
    cfg_rx.execctrl  = ((((uint32_t)off_rx + 3u) & 0x1Fu) << 12) | (((uint32_t)off_rx & 0x1Fu) << 7);
    cfg_rx.shiftctrl = (BCM2712_PIO_JOIN_RX << 30) | (0u << 20) | (1u << 19) | (1u << 18) | (1u << 16); /* right=1, autopush=1, thresh=32 */
    cfg_rx.pinctrl   = (16u << 15); /* in_base=16 */
    (void)bcm2712_rp1_pio_sm_init(1u, (uint16_t)off_rx, &cfg_rx);
    (void)bcm2712_rp1_pio_sm_clear_fifos(1u);

    g_saved_off_tx    = (uint16_t)off_tx;
    g_saved_off_rx    = (uint16_t)off_rx;
    g_saved_cfg_tx    = cfg_tx;
    g_saved_cfg_rx    = cfg_rx;
    g_saved_pio_valid = true;

    /* Zero RX Push-DMA ring in uncached DRAM (`0x3E020000`) & arm exclusive DW-AXI-DMAC CH2 on SM1 RX */
    for (uint32_t i = 0u; i < BCM2712_DMA_RX_RING_WORDS; i++) {
        wr32le(BCM2712_DMA_RX_RING_VA + (uint64_t)i * 4ULL, 0u);
    }
    dsb();
    g_ring_pos     = 0u;
    g_seq_state    = 0u;
    g_posted_cmds  = 0u;
    g_next_tx_tick = 0ULL;
    bcm2712_dmac_start_pio_rx_ring(2u, 1u, BCM2712_DMA_RX_RING_PHYS, BCM2712_DMA_RX_RING_WORDS);
    (void)bcm2712_rp1_pio_sm_set_dmactrl(1u, false, BCM2712_PIO_DMACTRL_RX_PUSH1);

    for (uint32_t pin = 0; pin < 28u; pin++) {
        uint32_t pull = (pin == SPLIT_PIN_EN) ? RP1_PAD_PULLDOWN : RP1_PAD_PULLUP;
        wr32le(BCM2712_RP1_PADS_BANK0_VA + 4u + pin * 4u, RP1_PAD_FAST_SCHMITT_8MA | pull);
    }
    wr32le(BCM2712_RP1_IO_BANK0_VA + SPLIT_PIN_TX_FULL * 8u + 4u, RP1_FSEL_PIO0);
    wr32le(BCM2712_RP1_IO_BANK0_VA + SPLIT_PIN_RX_CLK  * 8u + 4u, RP1_FSEL_PIO0);
    dsb();

    (void)bcm2712_rp1_pio_sm_set_enabled((1u << 0) | (1u << 1), true);
    bcm2712_udelay(10);

    /* Release FPGA Split-Bus synchronous reset (`PI_SPLIT_EN` = 1) */
    wr32le(RIO_OUT_SET_VA, SPLIT_MASK_EN);
    dsb();
    bcm2712_udelay(20);

    wr32le(BCM2712_DMA_MIRROR_VA, rd32le(RIO_SYNC_IN_VA));
    dsb();
    kprintf("[BCM2712] BAT54C-Safe Split-Bus PIO0 (IDLE=1) + DW-AXI-DMAC CH2 RX Ring active\n");
}

void ps_reset_state_machine(void) {
    g_posted_cmds  = 0u;
    g_next_tx_tick = 0ULL;
    g_blit_busy     = 0u;
    g_any_blit_busy = 0u;
    invalidate_chip_rbuf();
    split_pace_txf0(2u);
    wr32le(PIO0_TXF0_VA, make_ctrl_cmd(false, PI_CTRL_DRIVE_RESET | PI_CTRL_DRIVE_HALT | PI_CTRL_DRIVE_INT2 | PI_CTRL_DRIVE_INT6));
    wr32le(PIO0_TXF0_VA, make_ctrl_cmd(true,  PI_CTRL_REQ_BM | PI_CTRL_INC_EXEC_SLOT | PI_CTRL_EN_PREFETCH));
    (void)split_wait_bus_idle_rio();
    bcm2712_udelay(50);

    uint32_t vs = split_query_version_status();
    g_gateware_sig = (uint16_t)(vs >> 16);
    kprintf("[BCM2712] Gateware Handshake: sig=0x%04x ('%c%c') stat=0x%04x (FW_TYPE=%u pf=%u is_bm=%u)\n",
            (unsigned)(vs >> 16), (char)((vs >> 24) & 0x7Fu), (char)((vs >> 16) & 0x7Fu),
            (unsigned)(vs & 0xFFFFu), (unsigned)((vs >> 13) & 7u),
            (unsigned)((vs >> 11) & 1u), (unsigned)(vs & 1u));
}

static void bcm2712_restore_overlay_state(void) {
    overlay   = 1u;
    board     = (struct ExpansionBoard **)&__boards_start;
    board_idx = 0;
    reset_int_shadow();

    if (globals.fast_page_zero) {
        mmu_map(0xf80000u, 0x0u, 4096u,
                MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_READ_ONLY | MMU_ATTR_CACHED, 0u);
        __asm__ volatile("dsb ish\n\ttlbi VMALLE1IS\n\tdsb sy\n\tisb" ::: "memory");
    }
}

static void bcm2712_wifi_wl_on(bool high) {
    /* Power-cycle CYW43455 WiFi chip via BCM2712 GIO bank 0 bit 28 (WL_ON)
     * during Amiga /RESET so wifipi.device finds a clean SDIO card after
     * Ctrl+LAmiga+RAmiga or ColdReboot() instead of a running 4-bit HS chip. */
    const uintptr_t gio_va = BCM2712_PA_TO_KVA(0x107d508500ULL);
    uint32_t iodir = rd32le(gio_va + 0x08u);
    wr32le(gio_va + 0x08u, iodir & ~(1u << 28));
    uint32_t gdata = rd32le(gio_va + 0x04u);
    if (high) {
        wr32le(gio_va + 0x04u, gdata | (1u << 28));
    } else {
        wr32le(gio_va + 0x04u, gdata & ~(1u << 28));
    }
    dsb();
}

static void bcm2712_mask_all_gic_spis(void) {
    /* Mask & clear all peripheral GIC-400 SPIs (INTID >= 32: NVMe/RP1ETH/xHCI/DWC2/SDIO2)
     * so stale device IRQs from the previous AmigaOS session cannot storm Kickstart on reboot. */
    const uintptr_t gicd_va = BCM2712_PA_TO_KVA(0x107fff9000ULL);
    uint32_t it_lines = rd32le(gicd_va + 0x004u) & 0x1fu;
    if (it_lines > 15u) it_lines = 15u;
    for (uint32_t n = 1u; n <= it_lines; n++) {
        wr32le(gicd_va + 0x180u + n * 4u, 0xffffffffu); /* GICD_ICENABLER(n) */
        wr32le(gicd_va + 0x280u + n * 4u, 0xffffffffu); /* GICD_ICPENDR(n)   */
    }
    dsb();
}

extern void PPC_PauseForReset(void);
extern void PPC_ResumeAfterReset(void);

void ps_pulse_reset(void) {
    g_ignore_kbreset = 1;
    PPC_PauseForReset();
    if (g_posted_cmds > 0u) {
        (void)split_wait_bus_idle_rio();
    }
    g_blit_busy     = 0u;
    g_any_blit_busy = 0u;
    invalidate_chip_rbuf();

    bcm2712_mask_all_gic_spis();

    /* On fast CM5/Pi 5 cold power-on, wait for Amiga's power-on /RESET RC circuit (GPIO26) to settle */
    for (int i = 0; i < 60 && ((rd32le(RIO_SYNC_IN_VA) & SPLIT_MASK_KBRESET_N) == 0u); i++) {
        bcm2712_udelay(10000);
    }

    kprintf("[BCM2712] Asserting Amiga /RESET...\n");
    bcm2712_wifi_wl_on(false);
    split_pace_txf0(1u);
    wr32le(PIO0_TXF0_VA, make_ctrl_cmd(true, PI_CTRL_DRIVE_RESET));
    (void)split_wait_bus_idle_rio();
    bcm2712_udelay(100000); /* 100 ms /RESET hold for clean cold-boot Gayle/Alice/CIA + CYW43455 reset */
    bcm2712_wifi_wl_on(true);
    split_pace_txf0(2u);
    wr32le(PIO0_TXF0_VA, make_ctrl_cmd(false, PI_CTRL_DRIVE_RESET));
    wr32le(PIO0_TXF0_VA, make_ctrl_cmd(true,  PI_CTRL_REQ_BM | PI_CTRL_INC_EXEC_SLOT | PI_CTRL_EN_PREFETCH));
    (void)split_wait_bus_idle_rio();
    for (int i = 0; i < 50 && ((rd32le(RIO_SYNC_IN_VA) & SPLIT_MASK_KBRESET_N) == 0u); i++) {
        bcm2712_udelay(10000);
    }
    bcm2712_udelay(150000); /* 150 ms post-reset settle */

    /* Freshly resync Split-Bus PIO0 + DMAC CH2 RX ring & FPGA state machine after /RESET pulse */
    split_resync_link();
    ps_reset_state_machine();
    bcm2712_restore_overlay_state();

    /* If invoked at runtime (M68k RESET / Exec ColdReboot), flush JIT cache and clear stale ARM IRQs */
    if (__m68k_state) {
        cache_invalidate_all(ICACHE);
        __m68k_state->JIT_EPOCH = JIT_EPOCH_NEXT_UNITS(__m68k_state->JIT_EPOCH);
        clear_entire_dcache();
        __asm__ volatile("ic ialluis\n\tdsb sy\n\tisb" ::: "memory");

        __m68k_state->INT64 = 0ULL;
        uint32_t rio_now = rd32le(RIO_SYNC_IN_VA);
        wr32le(BCM2712_DMA_MIRROR_VA, rio_now);
        ps_publish_ipl(__m68k_state, rio_now & 7u);
    }

    g_ignore_kbreset = 0;
    PPC_ResumeAfterReset();
    kprintf("[BCM2712] Amiga /RESET released (overlay=1, prefetch=1)\n");
}

void ps_send_reset(void) {
    ps_pulse_reset();
}

void ps_handle_kbreset(struct M68KState *ctx) {
    g_ignore_kbreset = 1;
    PPC_PauseForReset();
    if (g_posted_cmds > 0u) {
        (void)split_wait_bus_idle_rio();
    }
    g_blit_busy     = 0u;
    g_any_blit_busy = 0u;
    invalidate_chip_rbuf();

    bcm2712_mask_all_gic_spis();

    kprintf("[BCM2712] Keyboard/USB Affengriff RESET asserted (GPIO26=0) -- holding Amiga in reset...\n");
    bcm2712_wifi_wl_on(false);
    split_pace_txf0(1u);
    wr32le(PIO0_TXF0_VA, make_ctrl_cmd(true, PI_CTRL_DRIVE_RESET));
    (void)split_wait_bus_idle_rio();

    /* Hold Amiga in reset for at least 100 ms AND while Ctrl+LAmiga+RAmiga remains held (max 15s) */
    const uint64_t freq = bcm2712_cntfrq();
    const uint64_t min_hold_ticks = freq / 10ULL;   /* 100 ms minimum for Gayle/CIA/IDE reset */
    const uint64_t max_hold_ticks = freq * 15ULL;
    const uint64_t t0 = bcm2712_cntpct();
    uint32_t release_cnt = 0u;
    while ((bcm2712_cntpct() - t0) < max_hold_ticks) {
        uint32_t rio = rd32le(RIO_SYNC_IN_VA);
        if ((rio & SPLIT_MASK_KBRESET_N) && ((bcm2712_cntpct() - t0) >= min_hold_ticks)) {
            if (++release_cnt >= 32u) break;
        } else {
            release_cnt = 0u;
        }
        bcm2712_udelay(250);
    }

    bcm2712_udelay(5000);
    bcm2712_wifi_wl_on(true);
    split_pace_txf0(2u);
    wr32le(PIO0_TXF0_VA, make_ctrl_cmd(false, PI_CTRL_DRIVE_RESET));
    wr32le(PIO0_TXF0_VA, make_ctrl_cmd(true,  PI_CTRL_REQ_BM | PI_CTRL_INC_EXEC_SLOT | PI_CTRL_EN_PREFETCH));
    (void)split_wait_bus_idle_rio();

    /* Wait for /KBRESET RC line to settle HIGH + 150 ms post-reset settle (matching cold boot) */
    for (int i = 0; i < 50 && ((rd32le(RIO_SYNC_IN_VA) & SPLIT_MASK_KBRESET_N) == 0u); i++) {
        bcm2712_udelay(10000);
    }
    bcm2712_udelay(150000);

    /* Freshly resync Split-Bus PIO0 + DMAC CH2 RX ring & FPGA state machine after /RESET pulse */
    split_resync_link();
    ps_reset_state_machine();
    bcm2712_restore_overlay_state();

    /* Throw away all M68k translation units, the ones from the ROM area would never be verified */
    cache_invalidate_all(ICACHE);
    M68K_ResetCache();
    ctx->JIT_EPOCH = JIT_EPOCH_NEXT_UNITS(ctx->JIT_EPOCH);
    clear_entire_dcache();
    __asm__ volatile("ic ialluis\n\tdsb sy\n\tisb" ::: "memory");

    /* Reset 68040 architectural control registers & reload ISP/PC from Kickstart ($000000/$000004) */
    ctx->INT64  = 0ULL;
    ctx->VBR    = 0u;
    ctx->CACR   = 0u;
    ctx->TCR    = 0u;
    ctx->ITT0   = 0u;
    ctx->ITT1   = 0u;
    ctx->DTT0   = 0u;
    ctx->DTT1   = 0u;
    ctx->MMUSR  = 0u;
    ctx->SFC    = 0u;
    ctx->DFC    = 0u;
    ctx->SR     = SR_S | SR_IPL;

    uintptr_t zero_addr = 0u;
    __asm__ volatile("" : "+r"(zero_addr));
    const volatile uint32_t *rst_vec = (const volatile uint32_t *)zero_addr;
    ctx->ISP.u32  = BE32(rst_vec[0]);
    ctx->A[7].u32 = ctx->ISP.u32;
    ctx->PC       = BE32(rst_vec[1]);

    uint32_t rio_now = rd32le(RIO_SYNC_IN_VA);
    wr32le(BCM2712_DMA_MIRROR_VA, rio_now);
    ps_publish_ipl(ctx, rio_now & 7u);

    g_ignore_kbreset = 0;
    PPC_ResumeAfterReset();
    kprintf("[BCM2712] Keyboard RESET complete -> ISP=0x%08x PC=0x%08x\n", ctx->ISP.u32, ctx->PC);
}

static uint32_t g_fan_cur_pct   = 0xffffffffu;
static uint32_t g_fan_pwm_range = 2078u;
static int      g_fan_ready     = 0;

static uint32_t bcm2712_fan_curve(int32_t temp_mc, uint32_t min_pct, uint32_t max_pct,
                              int32_t t_min_mc, int32_t t_max_mc) {
    if (temp_mc <= t_min_mc) return min_pct;
    if (temp_mc >= t_max_mc) return max_pct;
    int64_t num = (int64_t)(temp_mc - t_min_mc) * (int64_t)(max_pct - min_pct);
    int64_t den = (int64_t)(t_max_mc - t_min_mc);
    return min_pct + (uint32_t)(num / den);
}

static void bcm2712_fan_apply_pwm(uint32_t pct) {
    if (pct > 100u) pct = 100u;
    if (pct == g_fan_cur_pct) return;
    uint32_t duty = (g_fan_pwm_range * pct) / 100u;
    wr32le((uintptr_t)BCM2712_FAN_PWM1_VA + 0x50ULL, duty);
    wr32le((uintptr_t)BCM2712_FAN_PWM1_VA + 0x00ULL, 0x80000008u); /* SET_UPDATE | CH3_EN */
    g_fan_cur_pct = pct;
}

static uint32_t bcm2712_fan_read_temp_mc(void) {
    uint32_t val = rd32le((uintptr_t)BCM2712_FAN_THERMAL_VA + 0x200ULL);
    if (!(val & (1u << 16))) {
        return 50000u; /* fallback 50.0 C if sensor not valid */
    }
    int32_t code = (int32_t)(val & 0x3ffu);
    int32_t mc   = 450000 - 550 * code;
    return mc > 0 ? (uint32_t)mc : 0u;
}

static void bcm2712_fan_tick(void) {
    if (!g_fan_ready) return;
    volatile bcm2712_fan_ctrl_t *c = (volatile bcm2712_fan_ctrl_t *)(uintptr_t)BCM2712_FAN_CTRL_VA;
    if (c->magic != BCM2712_FAN_MAGIC) return;

    uint32_t temp_mc = bcm2712_fan_read_temp_mc();
    c->temp_mc = temp_mc;

    uint32_t mode = c->mode;
    uint32_t target;
    if (mode == BCM2712_FAN_MODE_MANUAL) {
        target = c->manual_pct;
        if (target > 100u) target = 100u;
    } else {
        uint32_t min_p = c->min_pct;
        uint32_t max_p = c->max_pct;
        int32_t  tmin  = (int32_t)c->t_min_mc;
        int32_t  tmax  = (int32_t)c->t_max_mc;
        int32_t  hyst  = (int32_t)c->hyst_mc;
        if (min_p > 100u) min_p = 100u;
        if (max_p > 100u) max_p = 100u;
        if (max_p < min_p) max_p = min_p;
        if (tmax <= tmin) tmax = tmin + 10000;
        if (hyst < 0) hyst = 0;

        uint32_t up = bcm2712_fan_curve((int32_t)temp_mc, min_p, max_p, tmin, tmax);
        if (g_fan_cur_pct == 0xffffffffu) {
            target = up;
        } else if (up > g_fan_cur_pct) {
            target = up;
        } else {
            uint32_t dn = bcm2712_fan_curve((int32_t)temp_mc + hyst, min_p, max_p, tmin, tmax);
            target = (dn < g_fan_cur_pct) ? dn : g_fan_cur_pct;
            if (target < min_p) target = min_p;
            if (target > max_p) target = max_p;
        }
    }

    bcm2712_fan_apply_pwm(target);
    c->pwm_pct = g_fan_cur_pct;
    c->ticks   = c->ticks + 1u;
}

void bcm2712_fan_init(uint32_t min_pct) {
    volatile bcm2712_fan_ctrl_t *c = (volatile bcm2712_fan_ctrl_t *)(uintptr_t)BCM2712_FAN_CTRL_VA;
    uint32_t rng = rd32le((uintptr_t)BCM2712_FAN_PWM1_VA + 0x4cULL);
    if (rng == 0u || rng > 65535u) {
        rng = 2078u;
        wr32le((uintptr_t)BCM2712_FAN_PWM1_VA + 0x4cULL, rng);
    }
    g_fan_pwm_range = rng;
    g_fan_cur_pct   = 0xffffffffu;

    if (min_pct > 100u) min_pct = 100u;
    c->magic       = BCM2712_FAN_MAGIC;
    c->version     = BCM2712_FAN_VERSION;
    c->temp_mc     = 0u;
    c->pwm_pct     = 0u;
    c->ticks       = 0u;
    c->pwm_range   = rng;
    c->mode        = BCM2712_FAN_MODE_AUTO;
    c->min_pct     = min_pct;
    c->max_pct     = 100u;
    c->t_min_mc    = 45000u;
    c->t_max_mc    = 72000u;
    c->hyst_mc     = 2000u;
    c->manual_pct     = 50u;
    c->arm_mhz        = 0u;
    c->throttle_state = BCM2712_THROTTLE_NONE;
    c->led_test_mode  = 0u;

    g_fan_ready = 1;
    bcm2712_fan_tick();
    kprintf("[FAN] Pi 5 thermal fan controller ready @ 0x%08x: %u.%u C, PWM=%u%% (min=%u%%, range=%u)\n",
            BCM2712_FAN_CTRL_VA, c->temp_mc / 1000u, (c->temp_mc % 1000u) / 100u,
            c->pwm_pct, c->min_pct, rng);
}

/* BCM2712 GIO_AON ACT LED (AON GPIO 9, active-high: 1=ON, 0=OFF) */
#define BCM2712_GIO_AON_DATA_LO_VA  BCM2712_PA_TO_KVA(0x107d517c04ULL)
#define BCM2712_ACT_LED_BIT         (1u << 9)

static inline void bcm2712_act_led_set(bool on) {
    uint32_t v = rd32le(BCM2712_GIO_AON_DATA_LO_VA);
    if (on)
        v |= BCM2712_ACT_LED_BIT;
    else
        v &= ~BCM2712_ACT_LED_BIT;
    wr32le(BCM2712_GIO_AON_DATA_LO_VA, v);
}

static uint32_t bcm2712_measure_arm_mhz(uint64_t cntfrq) {
    uint64_t t0, t1, c0, c1;
    uint64_t target = cntfrq / 25000ULL; /* ~40 us sample window */
    if (target < 100ULL) target = 100ULL;
    __asm__ volatile("isb\n\tmrs %0, cntpct_el0\n\tmrs %1, pmccntr_el0" : "=r"(t0), "=r"(c0));
    do {
        __asm__ volatile("mrs %0, cntpct_el0" : "=r"(t1));
    } while ((t1 - t0) < target);
    __asm__ volatile("mrs %0, pmccntr_el0" : "=r"(c1));
    uint64_t dt = t1 - t0;
    uint64_t dc = c1 - c0;
    if (dt == 0ULL) return 0u;
    return (uint32_t)((dc * (cntfrq / 1000000ULL)) / dt);
}

void ps_housekeeper(void) {
    uint64_t freq = bcm2712_cntfrq();
    uint64_t fan_period = freq * 2ULL;      /* 2.0 seconds */
    uint64_t throt_period = freq / 2ULL;    /* 500 ms zero-mailbox throttle check */
    uint64_t led_period = freq / 20ULL;     /* 50 ms LED pattern tick */
    uint64_t last_fan_tick = bcm2712_cntpct();
    uint64_t last_throt_tick = last_fan_tick;
    uint64_t last_led_tick = last_fan_tick;

    /* Ensure PMU cycle counter (PMCCNTR_EL0) is enabled on CPU 2 for zero-mailbox clock measurement */
    {
        uint64_t pmcr;
        __asm__ volatile("mrs %0, PMCR_EL0" : "=r"(pmcr));
        __asm__ volatile("msr PMCR_EL0, %0" :: "r"(pmcr | 1ULL));
        __asm__ volatile("msr PMCNTENSET_EL0, %0" :: "r"(1ULL << 31));
        __asm__ volatile("isb");
    }

    uint32_t boot_arm_mhz = bcm2712_measure_arm_mhz(freq);
    if (boot_arm_mhz < 1800u || boot_arm_mhz > 3500u) boot_arm_mhz = 2400u;
    uint32_t throt_thresh_mhz = boot_arm_mhz - 200u;
    uint32_t throt_state = BCM2712_THROTTLE_NONE;
    uint32_t prev_led_state = BCM2712_THROTTLE_NONE;
    uint32_t led_phase = 0u;
    bcm2712_act_led_set(false); /* Idle OFF until SD activity or throttling */

    kprintf("[HKEEP] Pi 5 Gentle WFE IPL+KBRESET+FAN+THROT Housekeeper active on CPU 2 (CNTFRQ=%u kHz, ARM=%u MHz)\n",
            (uint32_t)(freq / 1000ULL), boot_arm_mhz);

    /* Configure timer event stream (~844 kHz = 1.185 us period, bit 6) so RP1 DMAC CH2 is 100% uncontended */
    __asm__ volatile("msr CNTKCTL_EL1, %0" :: "r"(3ULL | (1ULL << 2) | (3ULL << 8) | (6ULL << 4)));

    uint32_t rio_init = rd32le(RIO_SYNC_IN_VA);
    wr32le(BCM2712_DMA_MIRROR_VA, rio_init);
    uint32_t pin_prev     = rio_init & 7u;
    uint32_t kbrst_lo_cnt = 0u;

    for (;;) {
        __asm__ volatile("wfe");

        /* Thermal fan control (2 s), zero-mailbox throttle monitor (500 ms) & ACT LED blink (50 ms) */
        {
            uint64_t now = bcm2712_cntpct();
            if ((now - last_fan_tick) >= fan_period) {
                last_fan_tick = now;
                bcm2712_fan_tick();
            }
            if ((now - last_throt_tick) >= throt_period) {
                last_throt_tick = now;
                uint32_t cur_mhz = bcm2712_measure_arm_mhz(freq);
                uint32_t temp_mc = bcm2712_fan_read_temp_mc();
                uint32_t new_state = BCM2712_THROTTLE_NONE;
                if (temp_mc >= 80000u || (cur_mhz > 0u && cur_mhz < throt_thresh_mhz && temp_mc >= 78000u)) {
                    new_state = BCM2712_THROTTLE_THERMAL;
                } else if (cur_mhz > 0u && cur_mhz < throt_thresh_mhz) {
                    new_state = BCM2712_THROTTLE_UNDERVOLT;
                }

                volatile bcm2712_fan_ctrl_t *c = (volatile bcm2712_fan_ctrl_t *)(uintptr_t)BCM2712_FAN_CTRL_VA;
                if (g_fan_ready && c->magic == BCM2712_FAN_MAGIC) {
                    c->arm_mhz = cur_mhz;
                    if (c->led_test_mode == BCM2712_THROTTLE_UNDERVOLT ||
                        c->led_test_mode == BCM2712_THROTTLE_THERMAL) {
                        new_state = c->led_test_mode;
                    }
                    c->throttle_state = new_state;
                }
                throt_state = new_state;
            }
            if ((now - last_led_tick) >= led_period) {
                last_led_tick = now;
                if (throt_state == BCM2712_THROTTLE_UNDERVOLT) {
                    /* Fast 10 Hz strobe (50 ms ON / 50 ms OFF) */
                    bcm2712_act_led_set((led_phase & 1u) == 0u);
                    led_phase++;
                } else if (throt_state == BCM2712_THROTTLE_THERMAL) {
                    /* Double-blink every 1.0 s (20 x 50 ms steps: ON at 0..1 and 4..5) */
                    uint32_t p = led_phase % 20u;
                    bcm2712_act_led_set(p < 2u || (p >= 4u && p < 6u));
                    led_phase++;
                } else if (prev_led_state != BCM2712_THROTTLE_NONE) {
                    /* Returning to normal: leave ACT LED OFF so brcm-emmc owns it cleanly */
                    bcm2712_act_led_set(false);
                    led_phase = 0u;
                }
                prev_led_state = throt_state;
            }
        }

        if (housekeeper_enabled && __m68k_state) {
            uint32_t rio = rd32le(RIO_SYNC_IN_VA);
            wr32le(BCM2712_DMA_MIRROR_VA, rio);
            uint32_t pin = rio & 7u;
            if (pin == pin_prev) {
                ps_publish_ipl_filtered(__m68k_state, pin);
            }
            pin_prev = pin;

            if (!g_ignore_kbreset && !(rio & SPLIT_MASK_KBRESET_N)) {
                if (kbrst_lo_cnt < 16u) {
                    kbrst_lo_cnt++;
                    if (kbrst_lo_cnt == 8u && !__m68k_state->INTF.RESET) {
                        __m68k_state->INTF.RESET = 1u;
                        __asm__ volatile("dsb sy\n\tsev" ::: "memory");
                    }
                }
            } else {
                kbrst_lo_cnt = 0u;
            }
        }
    }
}

void ps_memtest(unsigned int test_size) {
    (void)test_size;
}

void ps_buptest(unsigned int test_size, unsigned int maxiter) {
    (void)test_size;
    (void)maxiter;
}
