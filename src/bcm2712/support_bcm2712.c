/*
    Copyright © 2025-2026 Claude Schwarz <claude.schwarz@gmail.com>
    Copyright © Emu68 contributors, see AUTHORS

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

/*
 * support_rpi5.c - Minimal-Invasive Raspberry Pi 5 (BCM2712 + RP1) Platform Layer for Emu68
 *
 * - Endian-safe (`-mbig-endian` / `SCTLR_EL1.EE = 1`) MMIO & SRAM mailbox access via `rd32le`/`wr32le`/`LE32`
 * - Protects `BL31` (`0x00000000..0x0007FFFF`) and uses `0x3E000000..0x3E1FFFFF` uncached for SWD + DMA
 * - Streams all `kprintf` + `0xdeadbeef` output live into the SWD telemetry buffer at `0x3E000000`
 * - Boosts Cortex-A76 to 2.4 GHz via BCM2712 VPU mailbox (`0x107C013880`)
 * - Brings up BCM2712 PCIe2 Gen2 x4 + RP1 Southbridge (`0x20001927`), sets Pi 5 fan to 50% speed,
 *   initializes RP1 Cortex-M3 `PROC_PIO0` firmware mailbox, and provides `DW-AXI-DMAC` helpers
 */

#include <emu68/m68k/mmu040.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>

#include "A64.h"
#include "config.h"
#include "devicetree.h"
#include "EmuLogo.h"
#include "globals.h"
#include "mmu.h"
#include "tlsf.h"
#include "version.h"
#ifdef PISTORM
#include "ps_protocol.h"
#endif
#include "bcm2712_rp1.h"
#include "support.h"
#include "support_rpi.h"
#include "logo/logo_emu68.h"
#include "logo/logo_ppc.h"
#include "logo/logo_pistorm.h"

/* VC7 boot splash framebuffer globals (referenced by generic RasPi/PPC code) */
void    *framebuffer = NULL;
uint32_t pitch       = 0;
uint32_t fb_width    = 0;
uint32_t fb_height   = 0;

extern const uint32_t topaz8_charloc[];
extern const uint8_t  topaz8_chardata[];

static int               g_serial_up         = 0;
static int               g_rp1_pio_fw_failed = 0;
static volatile uint32_t g_print_owner       = 0; /* 0 = free, (cpu_id + 1) = held */

static inline uint32_t bcm2712_cur_cpu_tag(void) {
    uint64_t mpidr;
    __asm__ volatile("mrs %0, MPIDR_EL1" : "=r"(mpidr));
    return (uint32_t)((((mpidr >> 8) | mpidr) & 3ULL) + 1ULL);
}

static inline bool bcm2712_print_lock_acquire(void) {
    uint32_t me = bcm2712_cur_cpu_tag();
    if (__atomic_load_n(&g_print_owner, __ATOMIC_RELAXED) == me) {
        return false; /* Reentrant call (e.g. exception handler) on same CPU */
    }
    uint32_t expected = 0;
    while (!__atomic_compare_exchange_n(&g_print_owner, &expected, me, false,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        expected = 0;
        __asm__ volatile("yield");
    }
    return true;
}

static inline void bcm2712_print_lock_release(bool acquired) {
    if (acquired) {
        __atomic_store_n(&g_print_owner, 0u, __ATOMIC_RELEASE);
    }
}

/* =========================================================================
 * 1. SWD Telemetry Logger (@ PA 0x3E000000 / Uncached VA 0xffffffb03e000000)
 * ========================================================================= */
void bcm2712_early_init(void) {
    uint32_t opt_flags = rd32le(BCM2712_TELEMETRY_VA + 0x10u);
    memset((void *)BCM2712_TELEMETRY_VA, 0, 0x10000u);
    wr32le(BCM2712_TELEMETRY_VA + 0x00u, BCM2712_TELE_MAGIC_RUNNING);
    wr32le(BCM2712_TELEMETRY_VA + 0x04u, 0x10u);
    wr32le(BCM2712_TELEMETRY_VA + 0x08u, 0u);
    wr32le(BCM2712_TELEMETRY_VA + 0x10u, opt_flags);
    dsb();
    g_serial_up = 1;
}

static inline void bcm2712_uart10_putc(char c) {
    /* BCM2712 Debug UART10 (PL011 @ 0x10_7D00_1000): active when `uart_2ndstage=1` in config.txt */
    if ((rd32le(BCM2712_BCM2712_UART10_VA + 0x30u) & 0x0101u) == 0x0101u) { /* UARTEN | TXE */
        for (uint32_t sp = 0; sp < 4000u; sp++) {
            if ((rd32le(BCM2712_BCM2712_UART10_VA + 0x18u) & (1u << 5)) == 0u) { /* !TXFF */
                wr32le(BCM2712_BCM2712_UART10_VA + 0x00u, (uint32_t)(uint8_t)c);
                break;
            }
        }
    }
}

void bcm2712_tele_putc(char c) {
    if (!g_serial_up) return;
    uint32_t pos = rd32le(BCM2712_TELEMETRY_VA + 0x08u);
    if (pos + 1u < BCM2712_TELE_LOG_CAP) {
        volatile uint8_t *log_buf = (volatile uint8_t *)(BCM2712_TELEMETRY_VA + BCM2712_TELE_LOG_OFF);
        log_buf[pos]      = (uint8_t)c;
        log_buf[pos + 1u] = 0u;
        wr32le(BCM2712_TELEMETRY_VA + 0x08u, pos + 1u);
    }
    if (c == '\n') bcm2712_uart10_putc('\r');
    bcm2712_uart10_putc(c);
}

static void bcm2712_putc_cb(void *io_base, char chr) {
    (void)io_base;
    bcm2712_tele_putc(chr);
}

void put_char(uint8_t c) {
    (void)c;
}

void serial_writer(void) {
    for (;;) {
        __asm__ volatile("wfe");
    }
}

void setup_serial(void) {
    g_serial_up = 1;
}

bool is_serial_up(void) {
    return g_serial_up != 0;
}

void __printf_chk(int flag, const char *restrict format, ...) {
    (void)flag;
    va_list v;
    va_start(v, format);
    bool acq = bcm2712_print_lock_acquire();
    vkprintf_pc(bcm2712_putc_cb, NULL, format, v);
    bcm2712_print_lock_release(acq);
    va_end(v);
}

void __fprintf_chk(void *stream, int flag, const char *restrict format, ...) {
    (void)stream;
    (void)flag;
    va_list v;
    va_start(v, format);
    bool acq = bcm2712_print_lock_acquire();
    vkprintf_pc(bcm2712_putc_cb, NULL, format, v);
    bcm2712_print_lock_release(acq);
    va_end(v);
}

void kprintf(const char *restrict format, ...) {
    va_list v;
    va_start(v, format);
    bool acq = bcm2712_print_lock_acquire();
    vkprintf_pc(bcm2712_putc_cb, NULL, format, v);
    bcm2712_print_lock_release(acq);
    va_end(v);
}

void vkprintf(const char *restrict format, va_list args) {
    bool acq = bcm2712_print_lock_acquire();
    vkprintf_pc(bcm2712_putc_cb, NULL, format, args);
    bcm2712_print_lock_release(acq);
}

/* =========================================================================
 * 2. BCM2712 VPU Property Mailbox (@ PA 0x107C013880) — 2.4 GHz CPU Boost
 * ========================================================================= */
#define MBOX0_READ_VA               (BCM2712_BCM2712_MBOX_VA + 0x00ULL)
#define MBOX0_STATUS_VA             (BCM2712_BCM2712_MBOX_VA + 0x18ULL)
#define MBOX1_WRITE_VA              (BCM2712_BCM2712_MBOX_VA + 0x20ULL)
#define MBOX1_STATUS_VA             (BCM2712_BCM2712_MBOX_VA + 0x38ULL)
#define MBOX_STATUS_FULL            0x80000000u
#define MBOX_STATUS_EMPTY           0x40000000u
#define MBOX_CH_PROP                8u

bool bcm2712_vpu_mbox_call(void) {
    uint32_t bus_addr = ((uint32_t)BCM2712_VPU_PROP_PHYS & ~0xC0000000u) | 0xC0000000u;
    dsb();

    for (int i = 0; i < 16; i++) {
        if (rd32le(MBOX0_STATUS_VA) & MBOX_STATUS_EMPTY) break;
        (void)rd32le(MBOX0_READ_VA);
    }
    for (int i = 0; i < 100000; i++) {
        if ((rd32le(MBOX1_STATUS_VA) & MBOX_STATUS_FULL) == 0u) break;
        bcm2712_udelay(1);
    }
    wr32le(MBOX1_WRITE_VA, (bus_addr & ~0xFu) | MBOX_CH_PROP);
    dsb();

    for (int i = 0; i < 200000; i++) {
        if ((rd32le(MBOX0_STATUS_VA) & MBOX_STATUS_EMPTY) == 0u) {
            uint32_t r = rd32le(MBOX0_READ_VA);
            if ((r & 0xFu) == MBOX_CH_PROP) {
                dsb();
                return (rd32le(BCM2712_VPU_PROP_VA + 4u) == 0x80000000u);
            }
        }
        bcm2712_udelay(1);
    }
    return false;
}

static uint32_t bcm2712_vpu_get_clock_hz(uint32_t tag, uint32_t clk_id) {
    wr32le(BCM2712_VPU_PROP_VA +  0u, 8u * 4u);
    wr32le(BCM2712_VPU_PROP_VA +  4u, 0u);
    wr32le(BCM2712_VPU_PROP_VA +  8u, tag);
    wr32le(BCM2712_VPU_PROP_VA + 12u, 8u);
    wr32le(BCM2712_VPU_PROP_VA + 16u, 0u);
    wr32le(BCM2712_VPU_PROP_VA + 20u, clk_id);
    wr32le(BCM2712_VPU_PROP_VA + 24u, 0u);
    wr32le(BCM2712_VPU_PROP_VA + 28u, 0u);
    if (!bcm2712_vpu_mbox_call()) return 0u;
    return rd32le(BCM2712_VPU_PROP_VA + 24u);
}

uint32_t bcm2712_vpu_boost_arm_clock(void) {
    uint32_t max_hz = bcm2712_vpu_get_clock_hz(0x00030004u, 3u);
    if (max_hz == 0u) max_hz = 2400000000u;

    uint32_t meas = 0u;
    for (int attempt = 0; attempt < 5; attempt++) {
        wr32le(BCM2712_VPU_PROP_VA +  0u, 9u * 4u);
        wr32le(BCM2712_VPU_PROP_VA +  4u, 0u);
        wr32le(BCM2712_VPU_PROP_VA +  8u, 0x00038002u); /* SET_CLOCK_RATE */
        wr32le(BCM2712_VPU_PROP_VA + 12u, 12u);
        wr32le(BCM2712_VPU_PROP_VA + 16u, 0u);
        wr32le(BCM2712_VPU_PROP_VA + 20u, 3u);          /* CLOCK_ID_ARM */
        wr32le(BCM2712_VPU_PROP_VA + 24u, max_hz);
        wr32le(BCM2712_VPU_PROP_VA + 28u, 0u);
        wr32le(BCM2712_VPU_PROP_VA + 32u, 0u);
        (void)bcm2712_vpu_mbox_call();
        bcm2712_udelay(attempt == 0 ? 1000u : 50000u);
        meas = bcm2712_vpu_get_clock_hz(0x00030047u, 3u);
        if (meas >= (max_hz > 100000000u ? max_hz - 100000000u : max_hz)) break;
    }
    return meas ? meas : max_hz;
}

/* =========================================================================
 * 2a. BCM2712 VPU Property Mailbox Boot Splash (Emu68 + PiStorm Logo)
 * ========================================================================= */
struct Size get_display_size(void) {
    struct Size sz = { 0, 0 };
    wr32le(BCM2712_VPU_PROP_VA +  0u, 8u * 4u);
    wr32le(BCM2712_VPU_PROP_VA +  4u, 0u);
    wr32le(BCM2712_VPU_PROP_VA +  8u, 0x00040003u); /* GET_PHYSICAL_WIDTH_HEIGHT */
    wr32le(BCM2712_VPU_PROP_VA + 12u, 8u);
    wr32le(BCM2712_VPU_PROP_VA + 16u, 0u);
    wr32le(BCM2712_VPU_PROP_VA + 20u, 0u);
    wr32le(BCM2712_VPU_PROP_VA + 24u, 0u);
    wr32le(BCM2712_VPU_PROP_VA + 28u, 0u);
    if (!bcm2712_vpu_mbox_call()) return sz;
    sz.width  = rd32le(BCM2712_VPU_PROP_VA + 20u);
    sz.height = rd32le(BCM2712_VPU_PROP_VA + 24u);
    return sz;
}

void init_display(struct Size dimensions, void **fb_out, uint32_t *pitch_out) {
    if (fb_out)    *fb_out    = NULL;
    if (pitch_out) *pitch_out = 0;
    if (dimensions.width == 0 || dimensions.height == 0) return;

    uint32_t c = 1u;
    wr32le(BCM2712_VPU_PROP_VA + (c++) * 4u, 0u);

    wr32le(BCM2712_VPU_PROP_VA + (c++) * 4u, 0x00048003u); /* SET_PHYSICAL_WIDTH_HEIGHT */
    wr32le(BCM2712_VPU_PROP_VA + (c++) * 4u, 8u);
    wr32le(BCM2712_VPU_PROP_VA + (c++) * 4u, 0u);
    wr32le(BCM2712_VPU_PROP_VA + (c++) * 4u, dimensions.width);
    wr32le(BCM2712_VPU_PROP_VA + (c++) * 4u, dimensions.height);

    wr32le(BCM2712_VPU_PROP_VA + (c++) * 4u, 0x00048004u); /* SET_VIRTUAL_WIDTH_HEIGHT */
    wr32le(BCM2712_VPU_PROP_VA + (c++) * 4u, 8u);
    wr32le(BCM2712_VPU_PROP_VA + (c++) * 4u, 0u);
    wr32le(BCM2712_VPU_PROP_VA + (c++) * 4u, dimensions.width);
    wr32le(BCM2712_VPU_PROP_VA + (c++) * 4u, dimensions.height);

    wr32le(BCM2712_VPU_PROP_VA + (c++) * 4u, 0x00048005u); /* SET_DEPTH (16-bit RGB565) */
    wr32le(BCM2712_VPU_PROP_VA + (c++) * 4u, 4u);
    wr32le(BCM2712_VPU_PROP_VA + (c++) * 4u, 0u);
    wr32le(BCM2712_VPU_PROP_VA + (c++) * 4u, 16u);

    wr32le(BCM2712_VPU_PROP_VA + (c++) * 4u, 0x00040001u); /* ALLOCATE_BUFFER */
    wr32le(BCM2712_VPU_PROP_VA + (c++) * 4u, 8u);
    wr32le(BCM2712_VPU_PROP_VA + (c++) * 4u, 0u);
    uint32_t pos_base = c;
    wr32le(BCM2712_VPU_PROP_VA + (c++) * 4u, 64u);
    wr32le(BCM2712_VPU_PROP_VA + (c++) * 4u, 0u);

    wr32le(BCM2712_VPU_PROP_VA + (c++) * 4u, 0x00040008u); /* GET_PITCH */
    wr32le(BCM2712_VPU_PROP_VA + (c++) * 4u, 4u);
    wr32le(BCM2712_VPU_PROP_VA + (c++) * 4u, 0u);
    uint32_t pos_pitch = c;
    wr32le(BCM2712_VPU_PROP_VA + (c++) * 4u, 0u);

    wr32le(BCM2712_VPU_PROP_VA + (c++) * 4u, 0u);          /* END TAG */
    wr32le(BCM2712_VPU_PROP_VA + 0u, c * 4u);

    if (!bcm2712_vpu_mbox_call()) return;

    uint32_t bus_base = rd32le(BCM2712_VPU_PROP_VA + pos_base * 4u);
    uint32_t fb_pitch = rd32le(BCM2712_VPU_PROP_VA + pos_pitch * 4u);
    if (bus_base == 0u || fb_pitch == 0u) return;

    uint32_t pa = bus_base & ~0xC0000000u;
    void *va = (void *)(uintptr_t)BCM2712_PA_TO_UNCACHED_KVA(pa);
    kprintf("[BOOT] Display %ux%u, FB bus=0x%08x pa=0x%08x pitch=%u\n",
            dimensions.width, dimensions.height, bus_base, pa, fb_pitch);

    /* A 68k that draws to this buffer itself (a native graphics.library, no
     * chipset, no RTG board) must reach it directly: left out of its map,
     * each write traps and lands through the cached kernel alias, where
     * the pixels wait in the data cache while the display reads memory. */
    uint32_t fb_size = rd32le(BCM2712_VPU_PROP_VA + (pos_base + 1u) * 4u);
    static uint32_t mapped_pa, mapped_size;
    if (fb_size && (pa != mapped_pa || fb_size != mapped_size)) {
        uintptr_t fb_start = (uintptr_t)pa & ~(uintptr_t)0xfff;
        uintptr_t fb_end = ((uintptr_t)pa + fb_size + 0xfff) & ~(uintptr_t)0xfff;
        mmu_map(fb_start, fb_start, fb_end - fb_start,
                MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_ATTR_UNCACHED, 0);
        mapped_pa = pa;
        mapped_size = fb_size;
        kprintf("[BOOT] Display buffer %p-%p mapped for the 68k\n", fb_start, fb_end - 1);
    }

    if (fb_out)    *fb_out    = va;
    if (pitch_out) *pitch_out = fb_pitch;
}

static enum LogoTheme g_logo_theme = GRAY;
static uint32_t g_text_x = 0;
static uint32_t g_text_y = 0;

static uint16_t g_bg_color = 0;

/* Log on the screen (dtoverlay=logger,screen), turned off in src/boards/emu68rom.c */
void (*putc_screen)(char c) = NULL;

static uint16_t bcm2712_map_color(uint8_t gray) {
    int r = gray, g = gray, b = gray;
    if (g_logo_theme == BLACK) {
        g = ((120 - (int)gray) * 5) / 4;
        if (g < 0) g = 0;
        if (g > 255) g = 255;
        return (uint16_t)((g >> 3) | ((g >> 2) << 5) | ((g >> 3) << 11));
    }
    if (g_logo_theme != GRAY) {
        int gi = 240 - (int)gray;
        switch (g_logo_theme) {
            case CLAY:   r = -385 + ((gi *  902) >> 8); g = -171 + ((gi *  434) >> 8); b =  -71 + ((gi *  211) >> 8); break;
            case REGAL:  r = -456 + ((gi * 1030) >> 8); g = -271 + ((gi *  668) >> 8); b =   69 + ((gi *   11) >> 8); break;
            case REEF:   r = -540 + ((gi * 1191) >> 8); g =  -97 + ((gi *  334) >> 8); b =  -18 + ((gi *  167) >> 8); break;
            case ORCHID: r = -229 + ((gi *  584) >> 8); g = -473 + ((gi * 1069) >> 8); b = -302 + ((gi *  768) >> 8); break;
            case DUNE:   r = -426 + ((gi * 1007) >> 8); g = -315 + ((gi *  796) >> 8); b = -173 + ((gi *  518) >> 8); break;
            case EMBER:  r = -432 + ((gi *  996) >> 8); g = -239 + ((gi *  584) >> 8); b = -239 + ((gi *  584) >> 8); break;
            case MOSS:   r =  806 + ((gi * -1197) / 256); g = 684 + ((gi * -941) / 256); b = 708 + ((gi * -1002) / 256); break;
            case BONE:   r = -510 + ((gi * 1152) >> 8); g = -492 + ((gi * 1113) >> 8); b = -439 + ((gi * 1007) >> 8); break;
            case PURPLE: r = -330 + ((gi *  848) >> 8); g = -343 + ((gi *  768) >> 8); b =  -91 + ((gi *  341) >> 8); break;
            case WB13:   r = -665 + ((gi * 1419) >> 8); g =  -48 + ((gi *  284) >> 8); b =  613 + ((gi * -946) / 256); break;
            case WB20i:  r =  -75 + ((gi *  378) >> 8); g =   47 + ((gi *  189) >> 8); b =  232 + ((gi *  -95) / 256); break;
            case WB20:   r =  347 + ((gi * -378) / 256); g = 259 + ((gi * -189) / 256); b = 126 + ((gi *   95) >> 8); break;
            default: break;
        }
        if (r < 0) r = 0; else if (r > 255) r = 255;
        if (g < 0) g = 0; else if (g > 255) g = 255;
        if (b < 0) b = 0; else if (b > 255) b = 255;
    }
    return (uint16_t)((b >> 3) | ((g >> 2) << 5) | ((r >> 3) << 11));
}

static void bcm2712_fb_putc(void *unused, char ch) {
    (void)unused;
    uint8_t c = (uint8_t)ch;
    if (!framebuffer || !pitch) return;
    if (c == 10) {
        g_text_x = 0;
        g_text_y++;
        return;
    }
    if (c < 32) return;
    uint16_t *pos = (uint16_t *)((uintptr_t)framebuffer + (g_text_y * 16u + 5u) * pitch);
    pos += 4u + g_text_x * 8u;
    uint32_t loc = (topaz8_charloc[c - 32] >> 16) >> 3;
    const uint8_t *data = &topaz8_chardata[loc];
    const uint16_t color = LE16(bcm2712_map_color(40));
    for (int y = 0; y < 16; y++) {
        uint8_t byte = *data;
        for (int x = 0; x < 8; x++) {
            if (byte & (0x80u >> x)) pos[x] = color;
        }
        if (y & 1) data += 192;
        pos += pitch / 2u;
    }
    g_text_x++;
}

static void bcm2712_logger_putc(char c) {
    if ((uint8_t)c >= 32u) {
        /* No room for a glyph on this line: drop it, the next one starts at the left edge again */
        if (4u + g_text_x * 8u + 8u > fb_width) return;

        /* Below the last line: move the picture up by four lines of text */
        if (g_text_y * 16u + 5u + 16u > fb_height) {
            const uint32_t scroll = 64u;
            const uint32_t step = scroll * pitch / 8u;
            const uint32_t total = fb_height * pitch / 8u;
            const uint64_t bg = g_bg_color * 0x0001000100010001ULL;
            uint64_t *fb = (uint64_t *)framebuffer;

            /* The framebuffer is mapped uncached, hence 64 bits at once */
            for (uint32_t i = 0; i < total - step; i++) fb[i] = fb[i + step];
            for (uint32_t i = total - step; i < total; i++) fb[i] = bg;

            g_text_y -= scroll / 16u;
        }
    }

    bcm2712_fb_putc(NULL, c);
}

static struct EmuLogo *bcm2712_rle_decode(uint8_t *logo_rle, uint32_t length) {
    uint32_t w = 0, h = 0;
    uint8_t *p = logo_rle;
    while (1) {
        w = (w << 7) | (*p & 0x7fu);
        if ((*p++ & 0x80u) == 0u) break;
    }
    while (1) {
        h = (h << 7) | (*p & 0x7fu);
        if ((*p++ & 0x80u) == 0u) break;
    }
    uint32_t hdr = (uint32_t)(p - logo_rle);
    if (hdr >= length) return NULL;
    logo_rle = p;
    length  -= hdr;

    uint32_t total = w * h;
    struct EmuLogo *logo = (struct EmuLogo *)tlsf_malloc(tlsf, sizeof(struct EmuLogo) + total);
    if (!logo) return NULL;
    logo->el_Width  = w;
    logo->el_Height = h;
    logo->el_Data   = (uint8_t *)((uintptr_t)logo + sizeof(struct EmuLogo));

    uint32_t pos = 0, outpos = 0;
    while (pos < length && outpos < total) {
        unsigned char c = logo_rle[pos++];
        int diff = (c & 0x40u) ? 1 : 0;
        uint32_t count = c & 0x3fu;
        while ((c & 0x80u) && pos < length) {
            count <<= 7;
            c = logo_rle[pos++];
            count |= c & 0x7fu;
        }
        if (diff) {
            for (uint32_t i = 0; i < count && pos < length && outpos < total; i++) {
                logo->el_Data[outpos++] = logo_rle[pos++];
            }
        } else {
            if (pos >= length) break;
            uint8_t pix = logo_rle[pos++];
            for (uint32_t i = 0; i < count && outpos < total; i++) {
                logo->el_Data[outpos++] = pix;
            }
        }
    }
    return logo;
}

static void bcm2712_draw_logo(struct EmuLogo *logo, uint32_t start_x, uint32_t start_y) {
    if (!logo || !framebuffer || !pitch) return;
    uint32_t pix_cnt = logo->el_Width * logo->el_Height;
    uint32_t x = 0;
    uint8_t *data = logo->el_Data;
    uint16_t *buff = (uint16_t *)((uintptr_t)framebuffer + pitch * start_y) + start_x;
    while (pix_cnt--) {
        buff[x++] = LE16(bcm2712_map_color(*data++));
        if (x >= logo->el_Width) {
            buff += pitch / 2u;
            x = 0;
        }
    }
}

extern bool bcm2712_hdmi0_get_overlay_mode(uint32_t *w_out, uint32_t *h_out, uint32_t *refresh_out, bool *dvi_out);
extern bool bcm2712_hdmi0_apply_mode(uint32_t w, uint32_t h, uint32_t refresh, bool dvi);

static void bcm2712_display_logo(void) {
    uint32_t ov_w = 0u, ov_h = 0u, ov_r = 60u;
    bool ov_dvi = false;
    bool use_overlay = bcm2712_hdmi0_get_overlay_mode(&ov_w, &ov_h, &ov_r, &ov_dvi);

    struct Size sz = (use_overlay && ov_w && ov_h) ? (struct Size){ ov_w, ov_h } : get_display_size();
    if (sz.width == 0 || sz.height == 0) {
        kprintf("[BOOT] No HDMI display detected, skipping splash screen\n");
        return;
    }

    of_node_t *e = dt_find_node("/emu68");
    if (e) {
        of_property_t *prop = dt_find_property(e, "logo-color");
        if (prop && prop->op_value) {
            g_logo_theme = (enum LogoTheme)(*(uint32_t *)prop->op_value);
        }
    }

    /* Cap VPU boot-splash framebuffer to <= 1920x1080 (16bpp): requesting a
     * larger framebuffer (e.g. 1920x1200 = 4.6 MiB) via VPU ALLOCATE_BUFFER
     * can lock up the BCM2712 VPU firmware mailbox. The HVS scales cleanly. */
    if (sz.width > 1920u || sz.height > 1080u) {
        sz.width  = 1280u;
        sz.height = 720u;
    }

    fb_width  = sz.width;
    fb_height = sz.height;
    init_display(sz, &framebuffer, &pitch);
    if (!framebuffer || !pitch) {
        if (use_overlay) {
            (void)bcm2712_hdmi0_apply_mode(ov_w, ov_h, ov_r, ov_dvi);
        }
        return;
    }

    struct EmuLogo *emu68logo = bcm2712_rle_decode(logo_emu68, logo_emu68_len);
    if (!emu68logo) {
        if (use_overlay) {
            (void)bcm2712_hdmi0_apply_mode(ov_w, ov_h, ov_r, ov_dvi);
        }
        return;
    }

    /* Clear entire screen to background color from top-left pixel of logo */
    uint16_t bg = LE16(bcm2712_map_color(emu68logo->el_Data[0]));
    g_bg_color = bg;
    for (uint32_t y = 0; y < sz.height; y++) {
        uint16_t *row = (uint16_t *)((uintptr_t)framebuffer + y * pitch);
        for (uint32_t x = 0; x < sz.width; x++) row[x] = bg;
    }

    uint32_t start_x = (sz.width  > emu68logo->el_Width)  ? (sz.width  - emu68logo->el_Width)  / 2u : 0u;
    uint32_t start_y = (sz.height > emu68logo->el_Height) ? (sz.height - emu68logo->el_Height) / 2u : 0u;

    g_text_y = (fb_height > 21u) ? (fb_height - 16u - 5u) / 16u : 0u;
    uint32_t ver_len = (uint32_t)strlen(&VERSION_STRING[6]);
#ifdef PISTORM
    struct EmuLogo *pistormlogo = bcm2712_rle_decode(logo_pistorm, logo_pistorm_len);
    if (pistormlogo && start_y > (pistormlogo->el_Height + 10u) / 2u) {
        start_y -= (pistormlogo->el_Height + 10u) / 2u;
    }
    const char *board_prefix = "PiStorm32lite, ";
    ver_len += (uint32_t)strlen(board_prefix);
#endif
    g_text_x = (fb_width > ver_len * 8u + 8u) ? (fb_width - ver_len * 8u - 1u) / 8u : 0u;

    bcm2712_draw_logo(emu68logo, start_x, start_y);
    if (e && dt_find_property(e, "enable-ppc")) {
        struct EmuLogo *ppclogo = bcm2712_rle_decode(logo_ppc, logo_ppc_len);
        if (ppclogo) {
            bcm2712_draw_logo(ppclogo, start_x + emu68logo->el_Width, start_y + 49u);
            tlsf_free(tlsf, ppclogo);
        }
    }
    start_y += emu68logo->el_Height + 10u;
    tlsf_free(tlsf, emu68logo);

#ifdef PISTORM
    if (pistormlogo) {
        uint32_t px = (sz.width > pistormlogo->el_Width) ? (sz.width - pistormlogo->el_Width) / 2u : 0u;
        if (start_y + pistormlogo->el_Height <= sz.height) {
            bcm2712_draw_logo(pistormlogo, px, start_y);
        }
        tlsf_free(tlsf, pistormlogo);
    }
    for (const char *p = board_prefix; *p; p++) bcm2712_fb_putc(NULL, *p);
#endif
    for (const char *p = &VERSION_STRING[6]; *p; p++) bcm2712_fb_putc(NULL, *p);
    g_text_x = 0;
    g_text_y = 0;

    if (g_rp1_pio_fw_failed) {
        const uint16_t col_red   = LE16(0xF800u); /* Bright red */
        const uint16_t col_dark  = LE16(0x1800u); /* Dark red/maroon panel */
        const uint16_t col_white = LE16(0xFFFFu); /* White */
        const uint16_t col_yel   = LE16(0xFFE0u); /* Yellow */

        const uint32_t s_title = (fb_width >= 1280u) ? 5u : 3u;
        const uint32_t s_sub   = (fb_width >= 1280u) ? 3u : 2u;
        const uint32_t s_hint  = (fb_width >= 1280u) ? 2u : 1u;

        const char *l1 = "!! PI 5 / CM5 EEPROM TOO OLD !!";
        const char *l2 = "RP1 PIO FIRMWARE MISSING - CANNOT BOOT";
        const char *l3 = "UPDATE BOOTLOADER EEPROM (>= 2025-01)";
        const char *l4 = "RASPBERRY PI IMAGER -> MISC UTILITY IMAGES -> BOOTLOADER";

        uint32_t pad_x = (fb_width >= 1280u) ? 40u : 16u;
        uint32_t bx0 = pad_x;
        uint32_t bx1 = (fb_width > pad_x) ? (fb_width - pad_x) : fb_width;
        uint32_t by0 = (fb_height >= 720u) ? 24u : 10u;
        uint32_t h1  = 8u * s_title + 24u;
        uint32_t bh  = h1 + (8u * s_sub) + 2u * (8u * s_hint) + 72u;
        if (by0 + bh > fb_height) bh = fb_height - by0;

        /* Fill dark panel + thick bright red border + bright red header bar */
        for (uint32_t y = by0; y < by0 + bh; y++) {
            uint16_t *row = (uint16_t *)((uintptr_t)framebuffer + y * pitch);
            int border_y = (y < by0 + 6u) || (y >= by0 + bh - 6u);
            int header_y = (y >= by0 + 6u) && (y < by0 + 6u + h1);
            for (uint32_t x = bx0; x < bx1; x++) {
                int border_x = (x < bx0 + 6u) || (x >= bx1 - 6u);
                if (border_y || border_x || header_y) row[x] = col_red;
                else row[x] = col_dark;
            }
        }

        /* Helper lambda-style macro to draw centered scaled Topaz8 string */
        #define DRAW_CENTERED(STR, CY, SCALE, COL) do { \
            const char *_s = (STR); \
            uint32_t _len = (uint32_t)strlen(_s); \
            uint32_t _w = _len * 8u * (SCALE); \
            uint32_t _x0 = (fb_width > _w) ? (fb_width - _w) / 2u : 0u; \
            for (uint32_t _i = 0; _i < _len; _i++) { \
                uint8_t _c = (uint8_t)_s[_i]; \
                if (_c < 32u || _c > 127u) continue; \
                uint32_t _loc = (topaz8_charloc[_c - 32u] >> 16) >> 3; \
                const uint8_t *_gd = &topaz8_chardata[_loc]; \
                for (uint32_t _gy = 0; _gy < 8u; _gy++) { \
                    uint8_t _bits = _gd[_gy * 192u]; \
                    for (uint32_t _gx = 0; _gx < 8u; _gx++) { \
                        if (!(_bits & (0x80u >> _gx))) continue; \
                        uint32_t _px = _x0 + (_i * 8u + _gx) * (SCALE); \
                        uint32_t _py = (CY) + _gy * (SCALE); \
                        for (uint32_t _sy = 0; _sy < (SCALE) && (_py + _sy) < fb_height; _sy++) { \
                            uint16_t *_r = (uint16_t *)((uintptr_t)framebuffer + (_py + _sy) * pitch); \
                            for (uint32_t _sx = 0; _sx < (SCALE) && (_px + _sx) < fb_width; _sx++) { \
                                _r[_px + _sx] = (COL); \
                            } \
                        } \
                    } \
                } \
            } \
        } while (0)

        uint32_t cy = by0 + 18u;
        DRAW_CENTERED(l1, cy, s_title, col_white);
        cy = by0 + 6u + h1 + 16u;
        DRAW_CENTERED(l2, cy, s_sub, col_red);
        cy += 8u * s_sub + 16u;
        DRAW_CENTERED(l3, cy, s_hint, col_yel);
        cy += 8u * s_hint + 12u;
        DRAW_CENTERED(l4, cy, s_hint, col_white);

        #undef DRAW_CENTERED

        dsb();
        if (use_overlay) {
            (void)bcm2712_hdmi0_apply_mode(ov_w, ov_h, ov_r, ov_dvi);
        }
        kprintf("[PI5] Halting on splash screen due to outdated Pi 5/CM5 bootloader EEPROM.\n");
        for (;;) {
            __asm__ volatile("wfe");
        }
    }
    dsb();
    if (use_overlay) {
        (void)bcm2712_hdmi0_apply_mode(ov_w, ov_h, ov_r, ov_dvi);
    }
}

/* =========================================================================
 * 2b. BCM2712 V3D 7.1.7 (VideoCore VII) Power-On & SMS Reset
 * ========================================================================= */
void bcm2712_v3d_init(void) {
    /* 1. Enable VPU Clock ID 5 (RPI_FIRMWARE_V3D_CLK_ID = 5) and set max rate */
    uint32_t max_hz = bcm2712_vpu_get_clock_hz(0x00030004u, 5u);
    if (max_hz == 0u) max_hz = 800000000u;

    /* SET_CLOCK_STATE (0x00038001): clk_id=5, state=1 (ON) */
    wr32le(BCM2712_VPU_PROP_VA +  0u, 8u * 4u);
    wr32le(BCM2712_VPU_PROP_VA +  4u, 0u);
    wr32le(BCM2712_VPU_PROP_VA +  8u, 0x00038001u);
    wr32le(BCM2712_VPU_PROP_VA + 12u, 8u);
    wr32le(BCM2712_VPU_PROP_VA + 16u, 8u);
    wr32le(BCM2712_VPU_PROP_VA + 20u, 5u);
    wr32le(BCM2712_VPU_PROP_VA + 24u, 1u);
    wr32le(BCM2712_VPU_PROP_VA + 28u, 0u);
    (void)bcm2712_vpu_mbox_call();

    /* SET_CLOCK_RATE (0x00038002): clk_id=5, rate=max_hz */
    wr32le(BCM2712_VPU_PROP_VA +  0u, 9u * 4u);
    wr32le(BCM2712_VPU_PROP_VA +  4u, 0u);
    wr32le(BCM2712_VPU_PROP_VA +  8u, 0x00038002u);
    wr32le(BCM2712_VPU_PROP_VA + 12u, 12u);
    wr32le(BCM2712_VPU_PROP_VA + 16u, 12u);
    wr32le(BCM2712_VPU_PROP_VA + 20u, 5u);
    wr32le(BCM2712_VPU_PROP_VA + 24u, max_hz);
    wr32le(BCM2712_VPU_PROP_VA + 28u, 0u);
    wr32le(BCM2712_VPU_PROP_VA + 32u, 0u);
    (void)bcm2712_vpu_mbox_call();
    bcm2712_udelay(100);

    uint32_t cur_hz = bcm2712_vpu_get_clock_hz(0x00030002u, 5u);

    /* 2. Ensure PM_GRAFX_2712 (0xf5200304 = VC7 win +0x1200304) has PM_V3DRSTN (BIT(6)) deasserted */
    const uintptr_t pm_grafx = M68K_PHYS_WINDOW + 0xf5200304ULL;
    uint32_t pm = rd32le(pm_grafx);
    if ((pm & (1u << 6)) == 0u) {
        wr32le(pm_grafx, 0x5a000000u | pm | (1u << 6));
        bcm2712_udelay(50);
        pm = rd32le(pm_grafx);
    }

    /* 3. Wake V3D 7.1 SMS (0xf2c0c800 REE_CS, 0xf2c0cc00 TEE_CS) */
    const uintptr_t sms_ree = M68K_PHYS_WINDOW + 0xf2c0c800ULL;
    const uintptr_t sms_tee = M68K_PHYS_WINDOW + 0xf2c0cc00ULL;
    wr32le(sms_tee, (1u << 29)); /* V3D_SMS_CLEAR_POWER_OFF */
    for (int i = 0; i < 10000; i++) {
        if ((rd32le(sms_tee) & 0xFu) == 0u) break; /* V3D_SMS_IDLE */
        bcm2712_udelay(10);
    }
    wr32le(sms_ree, 0x4u); /* v3d_reset_sms(): V3D_SMS_STATE = 0x4 */
    for (int i = 0; i < 10000; i++) {
        uint32_t st = rd32le(sms_ree) & 0xFu;
        if (st != 1u && st != 2u) break; /* != ISOLATING_FOR_RESET && != RESETTING */
        bcm2712_udelay(10);
    }
    dsb();

    /* 4. Read HUB identification registers (CORE0 probed after confirming SMS/clock) */
    const uintptr_t hub = M68K_PHYS_WINDOW + 0xf2c00000ULL;
    uint32_t uifcfg = rd32le(hub + 0x04u);
    uint32_t hid0   = rd32le(hub + 0x08u);
    uint32_t hid1   = rd32le(hub + 0x0cu);
    uint32_t hid2   = rd32le(hub + 0x10u);
    uint32_t hid3   = rd32le(hub + 0x14u);
    uint32_t mmudbg = rd32le(hub + 0x120cu);

    kprintf("[V3D] BCM2712 V3D 7.1 init: clk=%u MHz (max=%u) pm=0x%08x sms_ree=0x%08x sms_tee=0x%08x\n",
            cur_hz / 1000000u, max_hz / 1000000u, pm, rd32le(sms_ree), rd32le(sms_tee));
    kprintf("[V3D] HUB: UIFCFG=0x%08x ID0=0x%08x ID1=0x%08x ID2=0x%08x ID3=0x%08x MMU_DBG=0x%08x\n",
            uifcfg, hid0, hid1, hid2, hid3, mmudbg);
}

/* =========================================================================
 * 3. Big-Endian-Safe BCM2712 PCIe2 + RP1 + 50% Cooling Fan Initialization
 * ========================================================================= */
static inline void wr_fld_le(uintptr_t va, uint32_t mask, int shift, uint32_t val) {
    uint32_t r = rd32le(va);
    r = (r & ~mask) | ((val << shift) & mask);
    wr32le(va, r);
}

#define PCIE_CAP_REGS                           0x00ACu
#define PCIE_RC_CFG_VENDOR_REG1                 0x0188u
#define PCIE_RC_CFG_PRIV1_ID_VAL3               0x043Cu
#define PCIE_RC_CFG_PRIV1_LINK_CAP              0x04DCu
#define PCIE_RC_TL_VDM_CTL1                     0x0A0Cu
#define PCIE_RC_TL_VDM_CTL0                     0x0A20u
#define PCIE_RC_DL_MDIO_ADDR                    0x1100u
#define PCIE_RC_DL_MDIO_WR_DATA                 0x1104u
#define PCIE_RC_DL_MDIO_RD_DATA                 0x1108u
#define PCIE_RC_PL_PHY_CTL_15                   0x184Cu
#define PCIE_MISC_MISC_CTRL                     0x4008u
#define PCIE_MISC_CPU_2_PCIE_MEM_WIN0_LO        0x400Cu
#define PCIE_MISC_CPU_2_PCIE_MEM_WIN0_HI        0x4010u
#define PCIE_MISC_RC_BAR1_CONFIG_LO             0x402Cu
#define PCIE_MISC_RC_BAR1_CONFIG_HI             0x4030u
#define PCIE_MISC_RC_BAR2_CONFIG_LO             0x4034u
#define PCIE_MISC_RC_BAR2_CONFIG_HI             0x4038u
#define PCIE_MISC_RC_BAR3_CONFIG_LO             0x403Cu
#define PCIE_MISC_RC_CONFIG_RETRY_TIMEOUT       0x405Cu
#define PCIE_MISC_PCIE_CTRL                     0x4064u
#define PCIE_MISC_PCIE_STATUS                   0x4068u
#define PCIE_MISC_REVISION                      0x406Cu
#define PCIE_MISC_CPU_2_PCIE_MEM_WIN0_BASE_LIMIT 0x4070u
#define PCIE_MISC_CPU_2_PCIE_MEM_WIN0_BASE_HI   0x4080u
#define PCIE_MISC_CPU_2_PCIE_MEM_WIN0_LIMIT_HI  0x4084u
#define PCIE_MISC_CTRL_1                        0x40A0u
#define PCIE_MISC_UBUS_CTRL                     0x40A4u
#define PCIE_MISC_UBUS_TIMEOUT                  0x40A8u
#define PCIE_MISC_UBUS_BAR1_CONFIG_REMAP        0x40ACu
#define PCIE_MISC_UBUS_BAR1_CONFIG_REMAP_HI     0x40B0u
#define PCIE_MISC_UBUS_BAR2_CONFIG_REMAP        0x40B4u
#define PCIE_MISC_UBUS_BAR2_CONFIG_REMAP_HI     0x40B8u
#define PCIE_MISC_VDM_PRIORITY_TO_QOS_MAP_HI    0x4164u
#define PCIE_MISC_VDM_PRIORITY_TO_QOS_MAP_LO    0x4168u
#define PCIE_MISC_AXI_INTF_CTRL                 0x416Cu
#define PCIE_MISC_AXI_READ_ERROR_DATA           0x4170u
#define PCIE_MISC_HARD_DEBUG                    0x4304u
#define  PCIE_HARD_DEBUG_CLKREQ_MASK            (0x2u | 0x10000u | 0x100000u | 0x200000u)
#define  PCIE_HARD_DEBUG_SERDES_IDDQ            0x08000000u
#define PCIE_EXT_CFG_DATA                       0x8000u
#define PCIE_EXT_CFG_INDEX                      0x9000u

#define PCI_COMMAND                             0x04u
#define  PCI_COMMAND_MEMORY                     0x0002u
#define  PCI_COMMAND_MASTER                     0x0004u
#define  PCI_COMMAND_PARITY                     0x0040u
#define  PCI_COMMAND_SERR                       0x0100u
#define PCI_CACHE_LINE_SIZE                     0x0Cu
#define PCI_BASE_ADDRESS_0                      0x10u
#define PCI_BASE_ADDRESS_1                      0x14u
#define PCI_BASE_ADDRESS_2                      0x18u
#define PCI_SECONDARY_BUS                       0x19u
#define PCI_SUBORDINATE_BUS                     0x1Au
#define PCI_MEMORY_BASE                         0x20u
#define PCI_MEMORY_LIMIT                        0x22u
#define PCI_INTERRUPT_PIN                       0x3Du
#define PCI_BRIDGE_CONTROL                      0x3Eu
#define  PCI_BRIDGE_CTL_PARITY                  0x01u
#define PCI_EXP_LNKCAP                          0x0Cu
#define PCI_EXP_LNKSTA                          0x12u
#define PCI_EXP_RTCTL                           0x1Cu
#define  PCI_EXP_RTCTL_CRSSVE                   0x10u
#define PCI_EXP_LNKCTL2                         0x30u

static int bcm2712_rescal_deassert(void) {
    uint32_t start = rd32le(BCM2712_BCM2712_RESCAL_VA + 0x00u);
    wr32le(BCM2712_BCM2712_RESCAL_VA + 0x00u, start | 1u);
    (void)rd32le(BCM2712_BCM2712_RESCAL_VA + 0x00u);
    for (uint32_t i = 0; i < 2000u; i++) {
        if (rd32le(BCM2712_BCM2712_RESCAL_VA + 0x08u) & 1u) {
            uint32_t r = rd32le(BCM2712_BCM2712_RESCAL_VA + 0x00u);
            wr32le(BCM2712_BCM2712_RESCAL_VA + 0x00u, r & ~1u);
            return 0;
        }
        bcm2712_udelay(10);
    }
    return -1;
}

static void bcm2712_reset_line(uint32_t id, bool assert_rst) {
    const uintptr_t bank_va = BCM2712_BCM2712_RESET_VA + (uintptr_t)((id >> 5) * 0x18u);
    const uint32_t  bit     = (1u << (id & 31u));
    if (assert_rst) {
        wr32le(bank_va + 0x00u, bit);
        (void)rd32le(bank_va + 0x08u);
    } else {
        wr32le(bank_va + 0x04u, bit);
        (void)rd32le(bank_va + 0x08u);
        bcm2712_udelay(150);
    }
}

static void pcie2_mdio_write(uint8_t port, uint8_t regad, uint16_t wrdata) {
    uint32_t pkt = ((uint32_t)port << 16) | (uint32_t)regad;
    wr32le(BCM2712_BCM2712_PCIE2_VA + PCIE_RC_DL_MDIO_ADDR, pkt);
    (void)rd32le(BCM2712_BCM2712_PCIE2_VA + PCIE_RC_DL_MDIO_ADDR);
    wr32le(BCM2712_BCM2712_PCIE2_VA + PCIE_RC_DL_MDIO_WR_DATA, 0x80000000u | wrdata);
    for (int tries = 0; tries < 20; tries++) {
        if ((rd32le(BCM2712_BCM2712_PCIE2_VA + PCIE_RC_DL_MDIO_WR_DATA) & 0x80000000u) == 0u) return;
        bcm2712_udelay(10);
    }
}

static void pcie2_munge_pll_54mhz(void) {
    static const uint8_t  regs[7] = { 0x16,   0x17,   0x18,   0x19,   0x1B,   0x1C,   0x1E   };
    static const uint16_t vals[7] = { 0x50B9, 0xBDA1, 0x0094, 0x97B4, 0x5030, 0x5030, 0x0007 };
    pcie2_mdio_write(0, 0x1F, 0x1600);
    for (int i = 0; i < 7; i++) pcie2_mdio_write(0, regs[i], vals[i]);
    bcm2712_udelay(150);
}

static uintptr_t pcie2_map_conf(uint32_t bus, uint32_t slot, uint32_t func) {
    if (bus == 0u) return (slot == 0u && func == 0u) ? BCM2712_BCM2712_PCIE2_VA : 0u;
    uint32_t idx = (bus << 20) | ((slot & 0x1Fu) << 15) | ((func & 0x7u) << 12);
    wr32le(BCM2712_BCM2712_PCIE2_VA + PCIE_EXT_CFG_INDEX, idx);
    dmb();
    return BCM2712_BCM2712_PCIE2_VA + PCIE_EXT_CFG_DATA;
}

static bool pcie2_link_is_up(void) {
    return ((rd32le(BCM2712_BCM2712_PCIE2_VA + PCIE_MISC_PCIE_STATUS) & 0x30u) == 0x30u);
}

void bcm2712_rp1_fan_set_percent(uint32_t duty_pct) {
    if (duty_pct > 100u) duty_pct = 100u;

    /* 1. Enable RP1 CLK_PWM1 from 50 MHz XOSC (AUXSRC = 2, DIV_INT = 1) */
    wr32le(BCM2712_RP1_CLOCKS_VA + 0x088u, 1u);
    wr32le(BCM2712_RP1_CLOCKS_VA + 0x08Cu, 0u);
    wr32le(BCM2712_RP1_CLOCKS_VA + 0x084u, (1u << 11) | (2u << 5));

    /* 2. Route RP1 GPIO45 (Bank 2, pin 11) -> ALT0 (pwm1 ch3) & GPIO29 -> FAN_TACH */
    wr32le(BCM2712_RP1_PADS_BANK0_VA + 0x8004u + 11u * 4u, 0x00000054u);
    wr32le(BCM2712_RP1_IO_BANK0_VA   + 0x8000u + 11u * 8u + 4u, 0x00u);
    wr32le(BCM2712_RP1_PADS_BANK0_VA + 0x4004u +  1u * 4u, 0x00000048u);

    /* 3. Program RP1_PWM1 Channel 3 @ 24.06 kHz (range = 2078, 50% -> duty = 1039, inverted) */
    const uint32_t range = 2078u;
    const uint32_t duty  = (range * duty_pct + 50u) / 100u;
    wr32le(BCM2712_RP1_PWM1_VA + 0x44u, (1u << 8) | (1u << 3) | 1u);
    wr32le(BCM2712_RP1_PWM1_VA + 0x48u, range);
    wr32le(BCM2712_RP1_PWM1_VA + 0x50u, duty);
    uint32_t gctrl = rd32le(BCM2712_RP1_PWM1_VA + 0x00u);
    wr32le(BCM2712_RP1_PWM1_VA + 0x00u, gctrl | (1u << 3) | (1u << 31));
    dmb();
}

static void bcm2712_rp1_msix_init(void) {
    /* Configure BCM2712 MIP0 (0x10_0013_0000 -> GIC SPI 128..191 = GIC IRQ 160..223) */
    uintptr_t mip0 = BCM2712_PA_TO_KVA(BCM2712_BCM2712_MIP0_PHYS);
    wr32le(mip0 + 0x40u, 0x00000000u); /* MIP_INT_MASKL_HOST: unmask 0..31 */
    wr32le(mip0 + 0x50u, 0x00000000u); /* MIP_INT_MASKH_HOST: unmask 32..63 */
    wr32le(mip0 + 0x60u, 0xFFFFFFFFu); /* MIP_INT_MASKL_VPU: mask 0..31 */
    wr32le(mip0 + 0x70u, 0xFFFFFFFFu); /* MIP_INT_MASKH_VPU: mask 32..63 */
    wr32le(mip0 + 0x20u, 0xFFFFFFFFu); /* MIP_INT_CFGL_HOST: edge-triggered */
    wr32le(mip0 + 0x30u, 0xFFFFFFFFu); /* MIP_INT_CFGH_HOST: edge-triggered */

    /* Program RP1 MSI-X Table (BAR0 @ 0x1F_0041_0000) for all 64 vectors -> MIP0 (0xFF_FFFF_F000) */
    for (uint32_t vec = 0; vec < 64u; vec++) {
        uintptr_t entry = BCM2712_RP1_BAR0_VA + (uint64_t)vec * 16ULL;
        wr32le(entry + 0x00u, 0xFFFFF000u); /* MsgAddrLo -> RC_BAR1 -> MIP0 */
        wr32le(entry + 0x04u, 0x000000FFu); /* MsgAddrHi */
        wr32le(entry + 0x08u, vec);         /* MsgData = vector -> GIC IRQ 160+vec */
        wr32le(entry + 0x0Cu, 0x00000000u); /* VectorCtrl = unmasked */
    }

    /* Enable MSI-X in RP1 PCIe Endpoint Config Space (Capability ID 0x11) */
    uintptr_t ep_cfg = pcie2_map_conf(1, 0, 0);
    uint8_t cap = rd8(ep_cfg + 0x34u);
    for (int hops = 0; hops < 32 && cap >= 0x40u; hops++) {
        uint8_t cap_id = rd8(ep_cfg + cap);
        if (cap_id == 0x11u) {
            uint16_t flags = rd16le(ep_cfg + cap + 2u);
            flags = (uint16_t)((flags & ~(1u << 14)) | (1u << 15)); /* Enable, !FunctionMask */
            wr16le(ep_cfg + cap + 2u, flags);
            break;
        }
        cap = rd8(ep_cfg + cap + 1u);
    }

    /* Enable RP1 APBS MSIX_CFG with IACK_EN for level-triggered ETH (6), xHCI0 (31), xHCI1 (36) */
    uintptr_t apbs = BCM2712_RP1_BAR1_VA + 0x108000ULL;
    wr32le(apbs + 0x08u + 4u * 6u,  0x09u); /* ETH:   ENABLE | IACK_EN */
    wr32le(apbs + 0x08u + 4u * 31u, 0x09u); /* xHCI0: ENABLE | IACK_EN */
    wr32le(apbs + 0x08u + 4u * 36u, 0x09u); /* xHCI1: ENABLE | IACK_EN */
    dsb();
}

int bcm2712_pcie2_rp1_init(void) {
    if (pcie2_link_is_up() && (rd16le(BCM2712_BCM2712_PCIE2_VA + PCI_COMMAND) & PCI_COMMAND_MEMORY)) {
        uint32_t cid = rd32le(BCM2712_RP1_SYSINFO_VA);
        if (cid == BCM2712_RP1_C0_CHIP_ID) {
            bcm2712_rp1_msix_init();
            bcm2712_rp1_fan_set_percent(50u);
            kprintf("[PCIe2] Warm link UP (RP1 CHIP_ID=0x%08x, MIP0 MSI-X ready, Fan=50%%)\n", cid);
            return 0;
        }
    }

    /* Cold-boot BCM2712 PCIe2 -> RP1 without ever asserting PERST# (preserves RP1 SRAM firmware!) */
    bcm2712_reset_line(44u, false);
    if (bcm2712_rescal_deassert() != 0) {
        kprintf("[PCIe2] ERROR: RESCAL timeout!\n");
        return -1;
    }
    bcm2712_reset_line(44u, true);
    bcm2712_udelay(150);
    bcm2712_reset_line(44u, false);

    wr_fld_le(BCM2712_BCM2712_PCIE2_VA + PCIE_MISC_HARD_DEBUG, PCIE_HARD_DEBUG_SERDES_IDDQ, 27, 0);
    (void)rd32le(BCM2712_BCM2712_PCIE2_VA + PCIE_MISC_HARD_DEBUG);
    bcm2712_udelay(200);

    pcie2_munge_pll_54mhz();
    uint32_t phy15 = rd32le(BCM2712_BCM2712_PCIE2_VA + PCIE_RC_PL_PHY_CTL_15);
    wr32le(BCM2712_BCM2712_PCIE2_VA + PCIE_RC_PL_PHY_CTL_15, (phy15 & ~0xFFu) | 0x12u);

    uint32_t misc = rd32le(BCM2712_BCM2712_PCIE2_VA + PCIE_MISC_MISC_CTRL);
    misc |= (1u << 12) | (1u << 13) | (1u << 10) | (1u << 7);
    misc  = (misc & ~0x00300000u) | (2u << 20);
    wr32le(BCM2712_BCM2712_PCIE2_VA + PCIE_MISC_MISC_CTRL, misc);

    /* QoS / AXI chicken bits */
    uint32_t r = rd32le(BCM2712_BCM2712_PCIE2_VA + PCIE_MISC_AXI_INTF_CTRL);
    r = (r & ~(1u << 7)) | (1u << 13) | (1u << 12) | (1u << 11);
    wr32le(BCM2712_BCM2712_PCIE2_VA + PCIE_MISC_AXI_INTF_CTRL, r);
    r = rd32le(BCM2712_BCM2712_PCIE2_VA + PCIE_MISC_AXI_INTF_CTRL);
    if ((r & (1u << 12)) == 0u) {
        wr32le(BCM2712_BCM2712_PCIE2_VA + PCIE_MISC_AXI_INTF_CTRL, (r & ~0x3Fu) | 15u);
    }
    r = rd32le(BCM2712_BCM2712_PCIE2_VA + PCIE_MISC_CTRL_1);
    wr32le(BCM2712_BCM2712_PCIE2_VA + PCIE_MISC_CTRL_1, r & ~(1u << 5));
    wr32le(BCM2712_BCM2712_PCIE2_VA + PCIE_MISC_CTRL_1, r |  (1u << 5));
    wr32le(BCM2712_BCM2712_PCIE2_VA + PCIE_MISC_VDM_PRIORITY_TO_QOS_MAP_LO, 0xBBAA9888u);
    wr32le(BCM2712_BCM2712_PCIE2_VA + PCIE_MISC_VDM_PRIORITY_TO_QOS_MAP_HI, 0xBBAA9888u);
    wr32le(BCM2712_BCM2712_PCIE2_VA + PCIE_RC_TL_VDM_CTL1, 0u);
    wr32le(BCM2712_BCM2712_PCIE2_VA + PCIE_RC_TL_VDM_CTL0,
           rd32le(BCM2712_BCM2712_PCIE2_VA + PCIE_RC_TL_VDM_CTL0) | 0x70000u);

    /* Inbound DMA RC_BAR2: PCIe 0x10_0000_0000 -> CPU DRAM 0x00_0000_0000 (64 GB) */
    const uint64_t rc_bar2_offset = 0x1000000000ULL;
    const uint32_t size_enc_64gb  = 21u;
    wr32le(BCM2712_BCM2712_PCIE2_VA + PCIE_MISC_RC_BAR2_CONFIG_LO, (uint32_t)rc_bar2_offset | size_enc_64gb);
    wr32le(BCM2712_BCM2712_PCIE2_VA + PCIE_MISC_RC_BAR2_CONFIG_HI, (uint32_t)(rc_bar2_offset >> 32));
    wr32le(BCM2712_BCM2712_PCIE2_VA + PCIE_MISC_UBUS_BAR2_CONFIG_REMAP,    0x00000001u);
    wr32le(BCM2712_BCM2712_PCIE2_VA + PCIE_MISC_UBUS_BAR2_CONFIG_REMAP_HI, 0x00000000u);
    wr_fld_le(BCM2712_BCM2712_PCIE2_VA + PCIE_MISC_MISC_CTRL, 0xF8000000u, 27, size_enc_64gb);

    wr32le(BCM2712_BCM2712_PCIE2_VA + PCIE_MISC_UBUS_CTRL,
           rd32le(BCM2712_BCM2712_PCIE2_VA + PCIE_MISC_UBUS_CTRL) | (1u << 13) | (1u << 19));
    wr32le(BCM2712_BCM2712_PCIE2_VA + PCIE_MISC_AXI_READ_ERROR_DATA, 0xFFFFFFFFu);
    wr32le(BCM2712_BCM2712_PCIE2_VA + PCIE_MISC_UBUS_TIMEOUT, 0x0B2D0000u);
    wr32le(BCM2712_BCM2712_PCIE2_VA + PCIE_MISC_RC_CONFIG_RETRY_TIMEOUT, 0x0ABA0000u);

    wr_fld_le(BCM2712_BCM2712_PCIE2_VA + PCIE_MISC_RC_BAR3_CONFIG_LO, 0x1Fu, 0, 0u);
    wr32le(BCM2712_BCM2712_PCIE2_VA + PCIE_MISC_RC_BAR1_CONFIG_LO, 0xFFFFF000u | 0x1Cu);
    wr32le(BCM2712_BCM2712_PCIE2_VA + PCIE_MISC_RC_BAR1_CONFIG_HI, 0x000000FFu);
    wr32le(BCM2712_BCM2712_PCIE2_VA + PCIE_MISC_UBUS_BAR1_CONFIG_REMAP, (uint32_t)BCM2712_BCM2712_MIP0_PHYS | 1u);
    wr32le(BCM2712_BCM2712_PCIE2_VA + PCIE_MISC_UBUS_BAR1_CONFIG_REMAP_HI, (uint32_t)(BCM2712_BCM2712_MIP0_PHYS >> 32));

    wr_fld_le(BCM2712_BCM2712_PCIE2_VA + PCIE_RC_CFG_PRIV1_LINK_CAP, 0xC00u, 10, 3u);
    wr_fld_le(BCM2712_BCM2712_PCIE2_VA + PCIE_RC_CFG_PRIV1_LINK_CAP, 0x00Fu, 0,  2u);
    wr32le(BCM2712_BCM2712_PCIE2_VA + PCIE_CAP_REGS + PCI_EXP_LNKCAP,
           (rd32le(BCM2712_BCM2712_PCIE2_VA + PCIE_CAP_REGS + PCI_EXP_LNKCAP) & ~0xFu) | 2u);
    wr16le(BCM2712_BCM2712_PCIE2_VA + PCIE_CAP_REGS + PCI_EXP_LNKCTL2,
           (rd16le(BCM2712_BCM2712_PCIE2_VA + PCIE_CAP_REGS + PCI_EXP_LNKCTL2) & ~0xFu) | 2u);
    wr_fld_le(BCM2712_BCM2712_PCIE2_VA + PCIE_RC_CFG_PRIV1_ID_VAL3, 0xFFFFFFu, 0, 0x060400u);

    /* Outbound Win 0: CPU 0x1F_0000_0000 -> PCIe 0x00_0000_0000 (4 GB) */
    wr32le(BCM2712_BCM2712_PCIE2_VA + PCIE_MISC_CPU_2_PCIE_MEM_WIN0_LO, 0u);
    wr32le(BCM2712_BCM2712_PCIE2_VA + PCIE_MISC_CPU_2_PCIE_MEM_WIN0_HI, 0u);
    uint64_t base_mb  = BCM2712_RP1_WIN_CPU_PHYS >> 20;
    uint64_t limit_mb = (BCM2712_RP1_WIN_CPU_PHYS + 0xFFFFFFFCULL - 1ULL) >> 20;
    wr_fld_le(BCM2712_BCM2712_PCIE2_VA + PCIE_MISC_CPU_2_PCIE_MEM_WIN0_BASE_LIMIT, 0x0000FFF0u, 4,  (uint32_t)base_mb);
    wr_fld_le(BCM2712_BCM2712_PCIE2_VA + PCIE_MISC_CPU_2_PCIE_MEM_WIN0_BASE_LIMIT, 0xFFF00000u, 20, (uint32_t)limit_mb);
    wr_fld_le(BCM2712_BCM2712_PCIE2_VA + PCIE_MISC_CPU_2_PCIE_MEM_WIN0_BASE_HI,    0x000000FFu, 0,  (uint32_t)(base_mb >> 12));
    wr_fld_le(BCM2712_BCM2712_PCIE2_VA + PCIE_MISC_CPU_2_PCIE_MEM_WIN0_LIMIT_HI,   0x000000FFu, 0,  (uint32_t)(limit_mb >> 12));
    wr_fld_le(BCM2712_BCM2712_PCIE2_VA + PCIE_RC_CFG_VENDOR_REG1, 0xCu, 2, 0u);

    wr32le(BCM2712_BCM2712_PCIE2_VA + PCIE_MISC_HARD_DEBUG,
           rd32le(BCM2712_BCM2712_PCIE2_VA + PCIE_MISC_HARD_DEBUG) & ~PCIE_HARD_DEBUG_CLKREQ_MASK);
    wr32le(BCM2712_BCM2712_PCIE2_VA + PCIE_MISC_PCIE_CTRL,
           (rd32le(BCM2712_BCM2712_PCIE2_VA + PCIE_MISC_PCIE_CTRL) & ~0x1u) | 0x4u);

    bcm2712_udelay(100000);
    for (int ms = 0; ms < 250 && !pcie2_link_is_up(); ms += 5) {
        bcm2712_udelay(5000);
    }
    if (!pcie2_link_is_up()) {
        kprintf("[PCIe2] ERROR: Cold-boot link DOWN!\n");
        return -2;
    }

    uintptr_t rc_cfg = pcie2_map_conf(0, 0, 0);
    wr8(rc_cfg + PCI_CACHE_LINE_SIZE, 16);
    wr8(rc_cfg + PCI_SECONDARY_BUS,   1);
    wr8(rc_cfg + PCI_SUBORDINATE_BUS, 1);
    wr16le(rc_cfg + PCI_MEMORY_BASE,  0x0000u);
    wr16le(rc_cfg + PCI_MEMORY_LIMIT, 0x00F0u);
    wr8(rc_cfg + PCI_BRIDGE_CONTROL,  PCI_BRIDGE_CTL_PARITY);
    wr8(rc_cfg + PCIE_CAP_REGS + PCI_EXP_RTCTL, PCI_EXP_RTCTL_CRSSVE);
    wr16le(rc_cfg + PCI_COMMAND,
           PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER | PCI_COMMAND_PARITY | PCI_COMMAND_SERR);
    dmb();

    uintptr_t ep_cfg = pcie2_map_conf(1, 0, 0);
    wr8(ep_cfg + PCI_CACHE_LINE_SIZE, 16);
    wr32le(ep_cfg + PCI_BASE_ADDRESS_0, 0x00410000u);
    wr32le(ep_cfg + PCI_BASE_ADDRESS_1, 0x00000000u);
    wr32le(ep_cfg + PCI_BASE_ADDRESS_2, 0x00400000u);
    if (rd8(ep_cfg + PCI_INTERRUPT_PIN) != 1u) wr8(ep_cfg + PCI_INTERRUPT_PIN, 1u);
    wr16le(ep_cfg + PCI_COMMAND,
           PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER | PCI_COMMAND_PARITY | PCI_COMMAND_SERR);
    dsb();

    uint32_t chip_id = rd32le(BCM2712_RP1_SYSINFO_VA);
    if (chip_id != BCM2712_RP1_C0_CHIP_ID) {
        kprintf("[PCIe2] ERROR: Unexpected RP1 CHIP_ID=0x%08x\n", chip_id);
        return -3;
    }

    bcm2712_rp1_msix_init();

    bcm2712_rp1_fan_set_percent(50u);
    kprintf("[PCIe2] Cold-boot Link UP: RP1 CHIP_ID=0x%08x, MIP0 MSI-X ready (ETH=166 xHCI0=191 xHCI1=196), Fan=50%%\n", chip_id);
    return 0;
}

/* =========================================================================
 * 4. Big-Endian-Safe RP1 Cortex-M3 Firmware Mailbox (`PROC_PIO0`)
 * ========================================================================= */
#define SYSCFG_PROC_EVENTS_SET_VA       (BCM2712_RP1_SYSCFG_VA + 0x2008ULL)
#define SYSCFG_HOST_EVENTS_VA           (BCM2712_RP1_SYSCFG_VA + 0x000CULL)
#define SYSCFG_HOST_EVENTS_CLR_VA       (BCM2712_RP1_SYSCFG_VA + 0x300CULL)
#define SYSCFG_HOST_EVENT_IRQ_EN_SET_VA (BCM2712_RP1_SYSCFG_VA + 0x2010ULL)

enum {
    PIO_OP_ADD_PROGRAM      = 1,
    PIO_OP_CLEAR_INSTR_MEM  = 3,
    PIO_OP_SM_CLAIM         = 4,
    PIO_OP_SM_INIT          = 7,
    PIO_OP_SM_CLEAR_FIFOS   = 10,
    PIO_OP_SM_SET_PINS      = 12,
    PIO_OP_SM_SET_PINDIRS   = 13,
    PIO_OP_SM_SET_ENABLED   = 14,
    PIO_OP_SM_SET_DMACTRL   = 20,
    PIO_OP_GPIO_INIT        = 21,
    PIO_OP_GPIO_SET_FN      = 22,
};

static uint16_t g_pio_op_base  = 0;
static uint16_t g_pio_op_count = 0;

/* Note: `data` bytes are already formatted in Little-Endian byte order by callers! */
static int rp1_fw_mbox_raw(uint16_t op, const void *data, uint32_t data_len,
                           void *resp, uint32_t resp_space) {
    if (data_len + 4u > 256u) return -1;

    wr32le(SYSCFG_HOST_EVENT_IRQ_EN_SET_VA, 1u);
    wr32le(SYSCFG_HOST_EVENTS_CLR_VA, 1u);
    dsb();

    uint8_t tmp_in[252];
    uint32_t padded = (data_len + 3u) & ~3u;
    for (uint32_t i = 0; i < padded; i++) tmp_in[i] = 0;
    if (data && data_len > 0u) memcpy(tmp_in, data, data_len);

    /* Byte-invariant 32-bit copy preserves exact byte stream into RP1 SRAM */
    const uint32_t *src32 = (const uint32_t *)tmp_in;
    volatile uint32_t *mb = (volatile uint32_t *)BCM2712_RP1_FW_MBOX_VA;
    uint32_t nwords = padded >> 2;
    for (uint32_t i = 0; i < nwords; i++) {
        mb[1u + i] = src32[i];
    }

    wr32le(BCM2712_RP1_FW_MBOX_VA, ((uint32_t)op << 16) | (data_len & 0xFFFFu));
    dsb();
    wr32le(SYSCFG_PROC_EVENTS_SET_VA, 1u);
    dsb();

    uint32_t waited_us = 0;
    while ((rd32le(SYSCFG_HOST_EVENTS_VA) & 1u) == 0u) {
        bcm2712_udelay(2);
        waited_us += 2u;
        if (waited_us > 100000u) return -110;
    }
    wr32le(SYSCFG_HOST_EVENTS_CLR_VA, 1u);
    dsb();

    uint32_t rc = rd32le(BCM2712_RP1_FW_MBOX_VA);
    if (rc & 0x80000000u) return (int)(int32_t)rc;

    uint32_t copy_len = (rc < resp_space) ? rc : resp_space;
    if (resp && copy_len > 0u) {
        uint32_t out_words[64];
        uint32_t nw = (copy_len + 3u) >> 2;
        for (uint32_t i = 0; i < nw; i++) {
            out_words[i] = mb[1u + i];
        }
        memcpy(resp, out_words, copy_len);
    }
    return (int)copy_len;
}

static int rp1_pio_fw_call(uint16_t pio_op, const void *args_le, uint32_t args_len) {
    if (!g_pio_op_base || pio_op >= g_pio_op_count) return -95;
    uint32_t rc_le = 0;
    int ret = rp1_fw_mbox_raw(g_pio_op_base + pio_op, args_le, args_len, &rc_le, sizeof(rc_le));
    if (ret == 4) return (int)(int32_t)LE32(rc_le);
    return ret;
}

int bcm2712_rp1_pio_fw_init(void) {
    uint32_t ver_le[5] = {0};
    int ret = rp1_fw_mbox_raw(0x0001u, NULL, 0, ver_le, sizeof(ver_le));
    if (ret != (int)sizeof(ver_le)) {
        g_rp1_pio_fw_failed = 1;
        kprintf("[RP1-FW] ERROR: GET_FIRMWARE_VERSION returned %d (Pi 5/CM5 pieeprom too old? Update bootloader EEPROM >= 2025-01!)\n", ret);
        return -1;
    }

    uint32_t fourcc_le = LE32(0x50494F20u); /* "PIO " in LE */
    struct { uint32_t op_base_le; uint32_t op_count_le; } feat = {0, 0};
    ret = rp1_fw_mbox_raw(0x0002u, &fourcc_le, sizeof(fourcc_le), &feat, sizeof(feat));
    uint32_t op_base  = LE32(feat.op_base_le);
    uint32_t op_count = LE32(feat.op_count_le);
    if (ret < (int)sizeof(feat) || op_base == 0u) {
        g_rp1_pio_fw_failed = 1;
        kprintf("[RP1-FW] ERROR: GET_FEATURE('PIO ') returned %d (base=%u) - update Pi 5/CM5 pieeprom >= 2025-01!\n", ret, op_base);
        return -2;
    }
    g_pio_op_base  = (uint16_t)op_base;
    g_pio_op_count = (uint16_t)op_count;
    kprintf("[RP1-FW] PIO0 ready (op_base=%u, op_count=%u)\n", op_base, op_count);
    return 0;
}

int bcm2712_rp1_pio_clear_instr_mem(void) {
    return rp1_pio_fw_call(PIO_OP_CLEAR_INSTR_MEM, NULL, 0);
}

int bcm2712_rp1_pio_add_program(const uint16_t *instrs, uint16_t num_instrs, uint16_t origin) {
    struct {
        uint16_t num_instrs_le;
        uint16_t origin_le;
        uint16_t instrs_le[32];
    } args;
    memset(&args, 0, sizeof(args));
    args.num_instrs_le = LE16(num_instrs);
    args.origin_le     = LE16(origin);
    for (uint16_t i = 0; i < num_instrs && i < 32u; i++) {
        args.instrs_le[i] = LE16(instrs[i]);
    }
    return rp1_pio_fw_call(PIO_OP_ADD_PROGRAM, &args, sizeof(args));
}

int bcm2712_rp1_pio_sm_claim(uint16_t mask) {
    struct { uint16_t mask_le; } args = { LE16(mask) };
    return rp1_pio_fw_call(PIO_OP_SM_CLAIM, &args, sizeof(args));
}

int bcm2712_rp1_pio_sm_init(uint16_t sm, uint16_t initial_pc, const bcm2712_pio_sm_cfg_t *cfg) {
    struct {
        uint16_t sm_le;
        uint16_t initial_pc_le;
        uint32_t clkdiv_le;
        uint32_t execctrl_le;
        uint32_t shiftctrl_le;
        uint32_t pinctrl_le;
    } args = {
        LE16(sm),
        LE16(initial_pc),
        LE32(cfg->clkdiv),
        LE32(cfg->execctrl),
        LE32(cfg->shiftctrl),
        LE32(cfg->pinctrl)
    };
    return rp1_pio_fw_call(PIO_OP_SM_INIT, &args, sizeof(args));
}

int bcm2712_rp1_pio_sm_set_pins(uint16_t sm, uint32_t values, uint32_t mask) {
    struct {
        uint16_t sm_le;
        uint16_t rsvd_le;
        uint32_t values_le;
        uint32_t mask_le;
    } args = { LE16(sm), 0, LE32(values), LE32(mask) };
    return rp1_pio_fw_call(PIO_OP_SM_SET_PINS, &args, sizeof(args));
}

int bcm2712_rp1_pio_sm_set_pindirs(uint16_t sm, uint32_t dirs, uint32_t mask) {
    struct {
        uint16_t sm_le;
        uint16_t rsvd_le;
        uint32_t dirs_le;
        uint32_t mask_le;
    } args = { LE16(sm), 0, LE32(dirs), LE32(mask) };
    return rp1_pio_fw_call(PIO_OP_SM_SET_PINDIRS, &args, sizeof(args));
}

int bcm2712_rp1_pio_sm_clear_fifos(uint16_t sm) {
    struct { uint16_t sm_le; } args = { LE16(sm) };
    return rp1_pio_fw_call(PIO_OP_SM_CLEAR_FIFOS, &args, sizeof(args));
}

int bcm2712_rp1_pio_sm_set_enabled(uint16_t mask, bool enable) {
    struct {
        uint16_t mask_le;
        uint8_t  enable;
        uint8_t  rsvd;
    } args = { LE16(mask), enable ? 1u : 0u, 0u };
    return rp1_pio_fw_call(PIO_OP_SM_SET_ENABLED, &args, sizeof(args));
}

int bcm2712_rp1_pio_sm_set_dmactrl(uint16_t sm, bool is_tx, uint32_t ctrl) {
    struct {
        uint16_t sm_le;
        uint8_t  is_tx;
        uint8_t  rsvd;
        uint32_t ctrl_le;
    } args = { LE16(sm), is_tx ? 1u : 0u, 0u, LE32(ctrl) };
    return rp1_pio_fw_call(PIO_OP_SM_SET_DMACTRL, &args, sizeof(args));
}

int bcm2712_rp1_pio_gpio_init(uint16_t gpio) {
    struct { uint16_t gpio_le; } g1 = { LE16(gpio) };
    struct { uint16_t gpio_le; uint16_t fn_le; } g2 = { LE16(gpio), LE16(7u) };
    (void)rp1_pio_fw_call(PIO_OP_GPIO_INIT, &g1, sizeof(g1));
    return rp1_pio_fw_call(PIO_OP_GPIO_SET_FN, &g2, sizeof(g2));
}

/* =========================================================================
 * 5. RP1 Synopsys DW-AXI-DMAC CH8 Autonomous Zero-MRd IPL[2:0] Mirror
 * ========================================================================= */
#define DMAC_CFG_OFF            0x010u
#define DMAC_CHEN_OFF           0x018u
#define DMAC_CH_BASE(ch)        ((uint32_t)(ch) * 0x100u)
#define CH_SAR_OFF              0x000u
#define CH_DAR_OFF              0x008u
#define CH_BLOCK_TS_OFF         0x010u
#define CH_CTL_L_OFF            0x018u
#define CH_CTL_H_OFF            0x01Cu
#define CH_CFG_L_OFF            0x020u
#define CH_CFG_H_OFF            0x024u
#define CH_LLP_OFF              0x028u
#define CH_INTSTATUS_ENA_OFF    0x080u
#define CH_INTSIGNAL_ENA_OFF    0x090u
#define CH_INTCLEAR_OFF         0x098u

static inline void dmac_wr64_le(uint32_t off, uint64_t val) {
    wr32le(BCM2712_RP1_DMAC_VA + off,      (uint32_t)val);
    wr32le(BCM2712_RP1_DMAC_VA + off + 4u, (uint32_t)(val >> 32));
}

void bcm2712_dmac_stop_ch(uint32_t ch) {
    uint32_t bit = ch - 1u;
    uint32_t cb  = DMAC_CH_BASE(ch);
    dmac_wr64_le(DMAC_CHEN_OFF, (1ULL << (bit + 16u)) | (1ULL << (bit + 24u)));
    bcm2712_udelay(5);
    dmac_wr64_le(DMAC_CHEN_OFF, (0ULL << bit) | (1ULL << (bit + 8u)));
    bcm2712_udelay(5);
    dmac_wr64_le(DMAC_CHEN_OFF, (0ULL << (bit + 16u)) | (1ULL << (bit + 24u)));
    dmac_wr64_le(cb + CH_INTSIGNAL_ENA_OFF, 0ULL);
    dmac_wr64_le(cb + CH_INTCLEAR_OFF, 0xFFFFFFFFULL);
}

void bcm2712_dmac_start_gpio_mirror(uint32_t ch, uint64_t dst_phys) {
    bcm2712_dmac_stop_ch(ch);

    uint32_t cb = DMAC_CH_BASE(ch);
    dmac_wr64_le(cb + CH_SAR_OFF, BCM2712_RP1_AXI_RIO0_SYNC_IN);
    dmac_wr64_le(cb + CH_DAR_OFF, BCM2712_RP1_AXI_HOST_DRAM_BASE + dst_phys);
    dmac_wr64_le(cb + CH_BLOCK_TS_OFF, 4095ULL);
    dmac_wr64_le(cb + CH_LLP_OFF, 0ULL);

    uint32_t ctl_l = (1u << 4) | (1u << 6) | (2u << 8) | (2u << 11);
    uint32_t ctl_h = (1u << 6) | (1u << 15);
    wr32le(BCM2712_RP1_DMAC_VA + cb + CH_CTL_L_OFF, ctl_l);
    wr32le(BCM2712_RP1_DMAC_VA + cb + CH_CTL_H_OFF, ctl_h);

    uint32_t cfg_l = (1u << 0) | (1u << 2);
    uint32_t cfg_h = (1u << 3) | (1u << 4);
    wr32le(BCM2712_RP1_DMAC_VA + cb + CH_CFG_L_OFF, cfg_l);
    wr32le(BCM2712_RP1_DMAC_VA + cb + CH_CFG_H_OFF, cfg_h);

    dmac_wr64_le(cb + CH_INTSTATUS_ENA_OFF, 0ULL);
    dmac_wr64_le(cb + CH_INTSIGNAL_ENA_OFF, 0ULL);

    uint32_t cfg = rd32le(BCM2712_RP1_DMAC_VA + DMAC_CFG_OFF);
    if ((cfg & 1u) == 0u) wr32le(BCM2712_RP1_DMAC_VA + DMAC_CFG_OFF, cfg | 1u);
    dmb();
    uint32_t bit = ch - 1u;
    wr32le(BCM2712_RP1_DMAC_VA + DMAC_CHEN_OFF,
           (1u << bit) | (1u << (bit + 8u)) | (1u << (bit + 24u)));
    dmb();
}

void bcm2712_dmac_start_pio_rx_ring(uint32_t ch, uint32_t sm_rx, uint64_t ring_phys, uint32_t ring_words) {
    bcm2712_dmac_stop_ch(ch);

    uint32_t cb   = DMAC_CH_BASE(ch);
    uint32_t dreq = BCM2712_RP1_DREQ_PIO_RX(sm_rx);

    dmac_wr64_le(cb + CH_SAR_OFF, BCM2712_RP1_AXI_PIO0_RXF(sm_rx));
    dmac_wr64_le(cb + CH_DAR_OFF, BCM2712_RP1_AXI_HOST_DRAM_BASE + ring_phys);
    dmac_wr64_le(cb + CH_BLOCK_TS_OFF, (uint64_t)(ring_words - 1u));
    dmac_wr64_le(cb + CH_LLP_OFF, 0ULL);

    /* Immediate 1-word flush: SINC=FIXED, DINC=INC, 32b->32b, MSIZE=1, ARLEN=0, AWLEN=0 */
    uint32_t ctl_l = (1u << 4) | (0u << 6) | (2u << 8) | (2u << 11) | (0u << 14) | (0u << 18);
    uint32_t ctl_h = (1u << 6) | (0u << 7) | (1u << 15) | (0u << 16);
    wr32le(BCM2712_RP1_DMAC_VA + cb + CH_CTL_L_OFF, ctl_l);
    wr32le(BCM2712_RP1_DMAC_VA + cb + CH_CTL_H_OFF, ctl_h);

    /* CH_CFG2: SRC_MULTBLK=RELOAD, DST_MULTBLK=RELOAD, SRC_PER=dreq, PER_TO_MEM_DMAC(2), HW SRC HS, PRIOR=7 */
    uint32_t cfg_l = (1u << 0) | (1u << 2) | ((dreq & 0x3Fu) << 4);
    uint32_t cfg_h = 2u | (0u << 3) | (1u << 4) | (7u << 20);
    wr32le(BCM2712_RP1_DMAC_VA + cb + CH_CFG_L_OFF, cfg_l);
    wr32le(BCM2712_RP1_DMAC_VA + cb + CH_CFG_H_OFF, cfg_h);

    wr32le(BCM2712_RP1_DMAC_VA + cb + CH_INTCLEAR_OFF, 0xFFFFFFFFu);
    dmac_wr64_le(cb + CH_INTSTATUS_ENA_OFF, 0ULL);
    dmac_wr64_le(cb + CH_INTSIGNAL_ENA_OFF, 0ULL);

    uint32_t cfg = rd32le(BCM2712_RP1_DMAC_VA + DMAC_CFG_OFF);
    if ((cfg & 1u) == 0u) wr32le(BCM2712_RP1_DMAC_VA + DMAC_CFG_OFF, cfg | 1u);
    dmb();
    uint32_t bit = ch - 1u;
    wr32le(BCM2712_RP1_DMAC_VA + DMAC_CHEN_OFF,
           (1u << bit) | (1u << (bit + 8u)) | (1u << (bit + 24u)));
    dmb();
}

/* =========================================================================
 * 6. Emu68 Platform Hooks (`platform_init` & `platform_post_init`)
 * ========================================================================= */
extern void mmu_unmap(uintptr_t virt, uintptr_t length);

void platform_init(void) {
    /*
     * Note:
     *   - `mmu_init()` (`PISTORM_ANY_MODEL`) already starts `sys_memory` at `0x01000000` (16 MB),
     *     leaving `BL31` (`0x00000000..0x0007FFFF`) completely untouched.
     *   - `L1[192]` (`0xffffffb000000000`) is mapped Inner-Shareable Normal Non-Cacheable from `_start`,
     *     so we never split `L1[64]` (`PHYS_VIRT_OFFSET = 0xffffff9000000000`) at runtime.
     */
    if (rd32le(BCM2712_TELEMETRY_VA + 0x00u) != BCM2712_TELE_MAGIC_RUNNING) {
        bcm2712_early_init();
    }
    wr32le(BCM2712_TELEMETRY_VA + 0x04u, 1u);
    dsb();
    g_serial_up = 1;

    uint32_t arm_hz = bcm2712_vpu_boost_arm_clock();
    kprintf("[PI5] BCM2712 Cortex-A76 boosted to %u MHz\n", arm_hz / 1000000u);

    if (bcm2712_pcie2_rp1_init() != 0) {
        kprintf("[PI5] FATAL: bcm2712_pcie2_rp1_init failed!\n");
    }
    if (bcm2712_rp1_pio_fw_init() != 0) {
        kprintf("[PI5] FATAL: bcm2712_rp1_pio_fw_init failed!\n");
    }
}

void platform_post_init(void) {
    wr32le(BCM2712_TELEMETRY_VA + 0x04u, 2u);
    bcm2712_display_logo();

    if (framebuffer && pitch && dt_find_property(dt_find_node("/emu68/diag"), "log-to-screen")) {
        putc_screen = bcm2712_logger_putc;
    }

#ifdef PISTORM
    uint16_t gw_sig = bcm2712_get_gateware_sig();
    kprintf("[PI5] Pulsing Amiga /RESET (%s)...\n",
            (gw_sig == 0x4E4Du) ? "IcePi Zero AGA NanoMig" : "PiStorm32-lite");
    ps_pulse_reset();

    if (gw_sig == 0x4E4Du) {
        /* AGA NanoMig fixed 2 MB Chip-RAM config: no $C00000 SlowRAM, no $DA0000 Gayle IDE */
        globals.block_c0     = true;
        globals.scsi_disable = true;
    }

    uint16_t vposr   = (uint16_t)ps_read_16_int(0xdff004u);
    uint16_t lisa_id = (uint16_t)ps_read_16_int(0xdff07cu);
    uint8_t  ac00    = (uint8_t)ps_read_8_int(0xe80000u);
    uint8_t  ac02    = (uint8_t)ps_read_8_int(0xe80002u);
    uint8_t  ac04    = (uint8_t)~ps_read_8_int(0xe80004u);
    uint8_t  ac06    = (uint8_t)~ps_read_8_int(0xe80006u);
    uint8_t  z2_type = (uint8_t)((ac00 & 0xF0u) | ((ac02 >> 4) & 0x0Fu));
    uint8_t  z2_prod = (uint8_t)((ac04 & 0xF0u) | ((ac06 >> 4) & 0x0Fu));
    kprintf("[PI5] Amiga Bus Online: VPOSR=0x%04x (%s) LISAID=0x%04x Z2_AutoConfig=0x%02x/Prod=0x%02x\n",
            vposr, (vposr & 0x1000u) ? "NTSC" : "PAL", lisa_id, z2_type, z2_prod);

    /* Non-destructive ChipRAM byte/word/long sanity check at $080000 (above OVL, saves & restores RAD:!) */
    uint32_t save0 = ps_read_32_int(0x080000u);
    uint32_t save1 = ps_read_32_int(0x080004u);
    ps_write_32_int(0x080000u, 0x12345678u);
    ps_write_8_int (0x080004u, 0xAAu);
    ps_write_8_int (0x080005u, 0x55u);
    ps_write_16_int(0x080006u, 0xCAFEu);
    uint32_t r0 = ps_read_32_int(0x080000u);
    uint32_t r1 = ps_read_32_int(0x080004u);
    ps_write_32_int(0x080000u, save0);
    ps_write_32_int(0x080004u, save1);
    kprintf("[PI5] Chip-RAM Sanity: r0=0x%08x (exp 0x12345678) r1=0x%08x (exp 0xaa55cafe)\n", r0, r1);

    uint16_t bat_mon = (uint16_t)ps_read_16_int(0xdff1feu);
    if ((bat_mon & 0xFE00u) == 0xB400u) {
        uint32_t efx_hdr  = ps_read_32_int(0xdff1f0u);
        uint32_t efx_cnt  = ps_read_32_int(0xdff1f4u);
        uint16_t bat_peak = (uint16_t)ps_read_16_int(0xdff1fcu);
        kprintf("[PI5-HIL] IcePi Sniffer: Efinix_SPI_hdr=0x%08x sync_168A2236=%u CCLK_bits=%u BAT54C_trips=%u peak_low=%u clks\n",
                efx_hdr, (efx_cnt >> 31) & 1u, efx_cnt & 0x00FFFFFFu, bat_mon & 0xFFu, bat_peak);
    }

#endif /* PISTORM */

    /* BCM2712 SDHCI (0x10_00fff000 -> 0xF2FFF000) is driven 100% in M68k by brcm-emmc.device */
    wr32le(BCM2712_TELEMETRY_VA + 0x04u, 3u);
}
