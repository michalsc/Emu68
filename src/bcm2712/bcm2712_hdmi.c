/*
    Copyright © 2025-2026 Claude Schwarz <claude.schwarz@gmail.com>
    Copyright © Emu68 contributors, see AUTHORS

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

/*
 * bcm2712_hdmi.c - Baremetal BCM2712 (Raspberry Pi 5 / CM5) HDMI0 Boot Modeset
 *
 * Allows overriding the EDID-negotiated physical HDMI0 resolution via
 * `dtoverlay=vc5-hdmi,width=<W>,height=<H>,refresh=<R>` in config.txt
 * (DeviceTree node `/emu68/vc5-hdmi`).
 *
 * The HVS scaler in VideoCore5.card remains completely unchanged: it auto-detects
 * the active HVS channel 0 resolution (`CTRL0`) and scales all Picasso96 modes
 * onto the fixed physical HDMI0 output configured here.
 *
 * Register layout & sequences verified against Raspberry Pi Linux `vc4` (VC6 / BCM2712)
 * and live hardware register dumps on BCM2712 C0 and D0.
 */

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#include "devicetree.h"
#include "bcm2712_rp1.h"
#include "support.h"

/* BCM2712 Display Pipeline MMIO bases (identical on C0 and D0; inside 0x10_7c000000) */
#define PV0_VA          BCM2712_PA_TO_KVA(0x107C410000ULL)
#define HVS_VA          BCM2712_PA_TO_KVA(0x107C580000ULL)
#define HDMI0_CSC_VA    BCM2712_PA_TO_KVA(0x107C700100ULL)
#define HDMI0_DVP_VA    BCM2712_PA_TO_KVA(0x107C701000ULL)
#define HDMI0_CORE_VA   BCM2712_PA_TO_KVA(0x107C701400ULL)
#define HDMI0_PHY_VA    BCM2712_PA_TO_KVA(0x107C701D00ULL)
#define HDMI0_RM_VA     BCM2712_PA_TO_KVA(0x107C702000ULL)
#define HDMI0_HD_VA     BCM2712_PA_TO_KVA(0x107C720000ULL)

/* PixelValve 0 registers */
#define PV_CONTROL              0x00u
#define PV_V_CONTROL            0x04u
#define PV_VSYNCD_EVEN          0x08u
#define PV_HORZA                0x0cu
#define PV_HORZB                0x10u
#define PV_VERTA                0x14u
#define PV_VERTB                0x18u
#define PV_MUX_CFG              0x34u
#define PV_PIPE_INIT_CTRL       0x94u

/* HDMI0 Core registers (offsets from HDMI0_CORE_VA = 0x10_7c701400) */
#define HDMI_FIFO_CTL           0x07cu
#define HDMI_SCHEDULER_CONTROL  0x0e8u
#define HDMI_HORZA              0x0ecu
#define HDMI_HORZB              0x0f0u
#define HDMI_VERTA0             0x0f4u
#define HDMI_VERTB0             0x0f8u
#define HDMI_VERTA1             0x100u
#define HDMI_VERTB1             0x104u
#define HDMI_MISC_CONTROL       0x114u
#define HDMI_DEEP_COLOR_CFG_1   0x18cu
#define HDMI_GCP_CONFIG         0x194u
#define HDMI_GCP_WORD_1         0x198u
#define HDMI_SCRAMBLER_CTL      0x1e4u

/* HDMI0 DVP registers (offsets from HDMI0_DVP_VA = 0x10_7c701000) */
#define HDMI_CLOCK_STOP         0x0bcu
#define HDMI_VEC_IF_CFG         0x0f0u
#define HDMI_VEC_IF_XBAR        0x0f4u

/* HDMI0 PHY registers (offsets from HDMI0_PHY_VA = 0x10_7c701d00) */
#define PHY_RESET_CTL           0x000u
#define PHY_POWERUP_CTL         0x004u
#define PHY_CTL_0               0x008u
#define PHY_CTL_1               0x00cu
#define PHY_CTL_2               0x010u
#define PHY_CTL_CK              0x014u
#define PHY_PLL_REFCLK          0x01cu
#define PHY_PLL_POST_KDIV       0x028u
#define PHY_PLL_VCOCLK_DIV      0x02cu
#define PHY_PLL_CFG             0x044u
#define PHY_TMDS_CLK_WORD_SEL   0x054u
#define PHY_PLL_MISC_0          0x060u
#define PHY_PLL_MISC_1          0x064u
#define PHY_PLL_MISC_2          0x068u
#define PHY_PLL_MISC_3          0x06cu
#define PHY_PLL_MISC_4          0x070u
#define PHY_PLL_MISC_5          0x074u
#define PHY_PLL_MISC_6          0x078u
#define PHY_PLL_MISC_7          0x07cu
#define PHY_PLL_MISC_8          0x080u
#define PHY_PLL_RESET_CTL       0x190u
#define PHY_PLL_POWERUP_CTL     0x194u

/* HDMI0 Rate Manager registers (offsets from HDMI0_RM_VA = 0x10_7c702000) */
#define RM_OFFSET               0x018u

/* HDMI0 HD registers (offsets from HDMI0_HD_VA = 0x10_7c720000) */
#define HD_VID_CTL              0x044u

/* HDMI0 CSC registers (offsets from HDMI0_CSC_VA = 0x10_7c700100) */
#define CSC_CTL                 0x000u
#define CSC_12_11               0x004u
#define CSC_14_13               0x008u
#define CSC_22_21               0x00cu
#define CSC_24_23               0x010u
#define CSC_32_31               0x014u
#define CSC_34_33               0x018u
#define CSC_CHANNEL_CTL         0x02cu

#define VC6_VCO_MIN_FREQ        8000000000ULL
#define VC6_VCO_MAX_FREQ        12000000000ULL
#define VC6_OSC_FREQ            54000000ULL

extern bool bcm2712_vpu_mbox_call(void);

typedef struct {
    uint16_t width;
    uint16_t height;
    uint16_t refresh;
    uint32_t pclk_hz;
    uint16_t hfp;
    uint16_t hsync;
    uint16_t hbp;
    uint16_t vfp;
    uint16_t vsync;
    uint16_t vbp;
    uint8_t  hsync_pos;
    uint8_t  vsync_pos;
} bcm2712_hdmi_mode_t;

/*
 * Standard CEA-861 / VESA DMT / CVT-RB progressive modes.
 * All horizontal timings are even (required for BCM2712 PV0 ppc=2).
 */
static const bcm2712_hdmi_mode_t g_hdmi_modes[] = {
    /*  W     H    Hz   pclk_hz      hfp  hsync hbp   vfp vsync vbp  hp vp */
    {  640,  480,  50,  25200000u,   160,   96,  64,   10,   2,  33,  0, 0 },
    {  640,  480,  60,  25175000u,    16,   96,  48,   10,   2,  33,  0, 0 },
    {  800,  600,  50,  33000000u,    40,  128,  88,    1,   4,  20,  1, 1 },
    {  800,  600,  60,  40000000u,    40,  128,  88,    1,   4,  23,  1, 1 },
    { 1024,  768,  50,  54000000u,    24,  136, 160,    3,   6,  27,  0, 0 },
    { 1024,  768,  60,  65000000u,    24,  136, 160,    3,   6,  29,  0, 0 },
    { 1280,  720,  50,  74250000u,   440,   40, 220,    5,   5,  20,  1, 1 },
    { 1280,  720,  60,  74250000u,   110,   40, 220,    5,   5,  20,  1, 1 },
    { 1280,  800,  50,  59250000u,    48,   32,  80,    3,   6,  14,  1, 0 },
    { 1280,  800,  60,  71000000u,    48,   32,  80,    3,   6,  14,  1, 0 },
    { 1280, 1024,  50,  90000000u,    48,  112, 248,    1,   3,  38,  1, 1 },
    { 1280, 1024,  60, 108000000u,    48,  112, 248,    1,   3,  38,  1, 1 },
    { 1360,  768,  50,  71250000u,    64,  112, 256,    3,   6,  18,  1, 1 },
    { 1360,  768,  60,  85500000u,    64,  112, 256,    3,   6,  18,  1, 1 },
    { 1366,  768,  50,  60250000u,    48,   32,  80,    3,   5,  14,  1, 0 },
    { 1366,  768,  60,  72000000u,    48,   32,  80,    3,   5,  14,  1, 0 },
    { 1440,  900,  50,  88750000u,    80,  152, 232,    3,   6,  25,  0, 1 },
    { 1440,  900,  60, 106500000u,    80,  152, 232,    3,   6,  25,  0, 1 },
    { 1600,  900,  50,  90000000u,    24,   80,  96,    1,   3,  96,  1, 1 },
    { 1600,  900,  60, 108000000u,    24,   80,  96,    1,   3,  96,  1, 1 },
    { 1680, 1050,  50,  99250000u,    48,   32,  80,    3,   6,  21,  1, 0 },
    { 1680, 1050,  60, 119000000u,    48,   32,  80,    3,   6,  21,  1, 0 },
    { 1920, 1080,  50, 148500000u,   528,   44, 148,    4,   5,  36,  1, 1 },
    { 1920, 1080,  60, 148500000u,    88,   44, 148,    4,   5,  36,  1, 1 },
    { 1920, 1200,  50, 128500000u,    48,   32,  80,    3,   6,  26,  1, 0 },
    { 1920, 1200,  60, 154000000u,    48,   32,  80,    3,   6,  26,  1, 0 },
};

static inline uint32_t dt_read_be32(const void *p) {
    const uint8_t *b = (const uint8_t *)p;
    return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) |
           ((uint32_t)b[2] << 8)  |  (uint32_t)b[3];
}

static void vpu_set_clock(uint32_t clk_id, uint32_t rate_hz) {
    /* Enable clock state */
    wr32le(BCM2712_VPU_PROP_VA +  0u, 8u * 4u);
    wr32le(BCM2712_VPU_PROP_VA +  4u, 0u);
    wr32le(BCM2712_VPU_PROP_VA +  8u, 0x00038001u); /* SET_CLOCK_STATE */
    wr32le(BCM2712_VPU_PROP_VA + 12u, 8u);
    wr32le(BCM2712_VPU_PROP_VA + 16u, 0u);
    wr32le(BCM2712_VPU_PROP_VA + 20u, clk_id);
    wr32le(BCM2712_VPU_PROP_VA + 24u, 1u);
    wr32le(BCM2712_VPU_PROP_VA + 28u, 0u);
    (void)bcm2712_vpu_mbox_call();

    /* Set clock rate */
    wr32le(BCM2712_VPU_PROP_VA +  0u, 9u * 4u);
    wr32le(BCM2712_VPU_PROP_VA +  4u, 0u);
    wr32le(BCM2712_VPU_PROP_VA +  8u, 0x00038002u); /* SET_CLOCK_RATE */
    wr32le(BCM2712_VPU_PROP_VA + 12u, 12u);
    wr32le(BCM2712_VPU_PROP_VA + 16u, 0u);
    wr32le(BCM2712_VPU_PROP_VA + 20u, clk_id);
    wr32le(BCM2712_VPU_PROP_VA + 24u, rate_hz);
    wr32le(BCM2712_VPU_PROP_VA + 28u, 0u);
    wr32le(BCM2712_VPU_PROP_VA + 32u, 0u);
    (void)bcm2712_vpu_mbox_call();
}

static uint64_t vc6_get_vco_freq(uint64_t tmds_rate, uint32_t *vco_div_out) {
    uint32_t div = 1u;
    while (tmds_rate * (uint64_t)div * 10ULL < VC6_VCO_MIN_FREQ) {
        div++;
    }
    uint32_t min_div = div;
    while (tmds_rate * (uint64_t)(div + 1u) * 10ULL < VC6_VCO_MAX_FREQ) {
        div++;
    }
    uint32_t max_div = div;
    div = min_div + (max_div - min_div) / 2u;
    *vco_div_out = div;
    return tmds_rate * (uint64_t)div * 10ULL;
}

static uint32_t vc6_get_rm_offset(uint64_t vco_freq) {
    /* RM offset in 9.22 fixed point: ((vco_freq * 2) << 22) / 54e6 >> 2 */
    uint64_t num = vco_freq << 21;
    uint64_t off = num / VC6_OSC_FREQ;
    return (uint32_t)(off & 0x7FFFFFFFu);
}

static void vc6_hdmi0_phy_init(uint32_t pclk_hz) {
    uint32_t vco_div = 0u;
    uint64_t vco_freq = vc6_get_vco_freq((uint64_t)pclk_hz, &vco_div);
    uint32_t rm_off   = vc6_get_rm_offset(vco_freq);

    /* Reset PHY */
    wr32le(HDMI0_PHY_VA + PHY_RESET_CTL, 0u);
    wr32le(HDMI0_PHY_VA + PHY_POWERUP_CTL, 0u);
    wr32le(HDMI0_PHY_VA + PHY_PLL_POST_KDIV, (1u << 4)); /* BYPASS_EN */
    dsb();

    /* VC6 PLL calibration constants (from raspberrypi/linux vc4_hdmi_phy.c) */
    wr32le(HDMI0_PHY_VA + PHY_PLL_MISC_0, 0x810c6000u);
    wr32le(HDMI0_PHY_VA + PHY_PLL_MISC_1, 0x00b8c451u);
    wr32le(HDMI0_PHY_VA + PHY_PLL_MISC_2, 0x46402e31u);
    wr32le(HDMI0_PHY_VA + PHY_PLL_MISC_3, 0x00b8c005u);
    wr32le(HDMI0_PHY_VA + PHY_PLL_MISC_4, 0x42410261u);
    wr32le(HDMI0_PHY_VA + PHY_PLL_MISC_5, 0xcc021001u);
    wr32le(HDMI0_PHY_VA + PHY_PLL_MISC_6, 0xc8301c80u);
    wr32le(HDMI0_PHY_VA + PHY_PLL_MISC_7, 0xb0804444u);
    wr32le(HDMI0_PHY_VA + PHY_PLL_MISC_8, 0xf80f8000u);

    /* 54 MHz CMOS reference clock */
    wr32le(HDMI0_PHY_VA + PHY_PLL_REFCLK, (1u << 13) | 54u);
    wr32le(HDMI0_PHY_VA + PHY_RESET_CTL, 0x7fu);

    /* Rate Manager offset & VCO divider */
    wr32le(HDMI0_RM_VA  + RM_OFFSET, (1u << 31) | rm_off);
    wr32le(HDMI0_PHY_VA + PHY_PLL_VCOCLK_DIV, (1u << 10) | (vco_div & 0x3ffu));
    wr32le(HDMI0_PHY_VA + PHY_PLL_CFG, 0u);
    wr32le(HDMI0_PHY_VA + PHY_PLL_POST_KDIV, (2u << 2) | 1u);

    /* Lane drive settings (0..222 MHz: 0x80828700; 222..297 MHz: 0xC0870000) */
    uint32_t lane_ctl = (pclk_hz <= 222000000u) ? 0x80828700u : 0xC0870000u;
    wr32le(HDMI0_PHY_VA + PHY_CTL_0,  lane_ctl);
    wr32le(HDMI0_PHY_VA + PHY_CTL_1,  lane_ctl);
    wr32le(HDMI0_PHY_VA + PHY_CTL_2,  lane_ctl);
    wr32le(HDMI0_PHY_VA + PHY_CTL_CK, lane_ctl);

    wr32le(HDMI0_PHY_VA + PHY_TMDS_CLK_WORD_SEL, (pclk_hz >= 340000000u) ? 3u : 0u);

    /* Power up analog blocks + all 4 TMDS lanes + PLL */
    wr32le(HDMI0_PHY_VA + PHY_POWERUP_CTL,
           (1u << 8) | (1u << 7) | (1u << 6) | (1u << 3) | (1u << 2) | (1u << 1) | 1u);
    wr32le(HDMI0_PHY_VA + PHY_PLL_POWERUP_CTL, 1u);

    /* Toggle PLL_RESETB */
    uint32_t prst = rd32le(HDMI0_PHY_VA + PHY_PLL_RESET_CTL);
    wr32le(HDMI0_PHY_VA + PHY_PLL_RESET_CTL, prst & ~1u);
    bcm2712_udelay(50);
    wr32le(HDMI0_PHY_VA + PHY_PLL_RESET_CTL, prst | 1u);
    bcm2712_udelay(500);
}

static const bcm2712_hdmi_mode_t *find_hdmi_mode(uint32_t w, uint32_t h, uint32_t refresh) {
    const bcm2712_hdmi_mode_t *best = NULL;
    size_t n = sizeof(g_hdmi_modes) / sizeof(g_hdmi_modes[0]);
    for (size_t i = 0; i < n; i++) {
        if (g_hdmi_modes[i].width == w && g_hdmi_modes[i].height == h) {
            if (g_hdmi_modes[i].refresh == refresh) {
                return &g_hdmi_modes[i];
            }
            if (!best) best = &g_hdmi_modes[i];
        }
    }
    return best;
}

/*
 * Check if `/emu68/vc5-hdmi` overlay is present in the DeviceTree.
 * Returns true and fills *w_out, *h_out, *refresh_out if a valid mode is requested.
 */
bool bcm2712_hdmi0_get_overlay_mode(uint32_t *w_out, uint32_t *h_out, uint32_t *refresh_out, bool *dvi_out) {
    of_node_t *node = dt_find_node("/emu68/vc5-hdmi");
    if (!node) return false;

    uint32_t w = 0u, h = 0u, r = 60u, dvi = 0u;
    of_property_t *pw = dt_find_property(node, "width");
    of_property_t *ph = dt_find_property(node, "height");
    of_property_t *pr = dt_find_property(node, "refresh");
    of_property_t *pd = dt_find_property(node, "dvi");
    if (pw && pw->op_value && pw->op_length >= 4) w   = dt_read_be32(pw->op_value);
    if (ph && ph->op_value && ph->op_length >= 4) h   = dt_read_be32(ph->op_value);
    if (pr && pr->op_value && pr->op_length >= 4) r   = dt_read_be32(pr->op_value);
    if (pd && pd->op_value && pd->op_length >= 4) dvi = dt_read_be32(pd->op_value);

    if (w == 0u || h == 0u) {
        if (dvi == 0u) return false;
        if (w_out)       *w_out       = 0u;
        if (h_out)       *h_out       = 0u;
        if (refresh_out) *refresh_out = 0u;
        if (dvi_out)     *dvi_out     = true;
        return true;
    }

    const bcm2712_hdmi_mode_t *m = find_hdmi_mode(w, h, r);
    if (!m) {
        kprintf("[HDMI0] vc5-hdmi overlay: unsupported mode %ux%u@%u (keeping EDID mode)\n", w, h, r);
        return false;
    }

    if (w_out)       *w_out       = m->width;
    if (h_out)       *h_out       = m->height;
    if (refresh_out) *refresh_out = m->refresh;
    if (dvi_out)     *dvi_out     = (dvi != 0u);
    return true;
}

/*
 * Program BCM2712 HDMI0 + PixelValve0 + HVS Channel 0 to the requested mode,
 * or switch the existing EDID mode to pure DVI when w==0 && h==0 && dvi==true.
 */
bool bcm2712_hdmi0_apply_mode(uint32_t w, uint32_t h, uint32_t refresh, bool dvi) {
    if (w == 0u || h == 0u) {
        if (!dvi) return false;
        wr32le(HDMI0_CORE_VA + HDMI_SCHEDULER_CONTROL,
               rd32le(HDMI0_CORE_VA + HDMI_SCHEDULER_CONTROL) & ~1u); /* DVI mode */
        for (uint32_t i = 0; i < 1000u; i++) {
            if ((rd32le(HDMI0_CORE_VA + HDMI_SCHEDULER_CONTROL) & (1u << 1)) == 0u) break;
            bcm2712_udelay(100);
        }
        uint32_t sched = rd32le(HDMI0_CORE_VA + HDMI_SCHEDULER_CONTROL);
        kprintf("[HDMI0] Switched EDID mode to DVI, SCHED=0x%08x (HDMI_ACTIVE=%u)\n",
                sched, (sched >> 1) & 1u);
        return true;
    }

    const bcm2712_hdmi_mode_t *m = find_hdmi_mode(w, h, refresh);
    if (!m) return false;

    uint32_t hvs_ver = rd32le(HVS_VA + 0x00u);
    bool is_d0 = ((hvs_ver & 0xFFu) >= 0x54u);
    uint64_t hvs_ch0_ctrl = HVS_VA + (is_d0 ? 0x100ULL : 0x030ULL);

    kprintf("[HDMI0] Applying vc5-hdmi overlay mode %ux%u@%uHz %s (pclk=%u kHz, HVS %s)\n",
            m->width, m->height, m->refresh, dvi ? "DVI" : "HDMI", m->pclk_hz / 1000u, is_d0 ? "D0" : "C0");

    /* 1. BCM2712 boot firmware already runs PIXEL_BVB at 324 MHz (sufficient for up to 4K60);
     *    do NOT call vpu_set_clock(13=M2MC / 14=PIXEL_BVB) as lowering/changing them can lock up the VPU. */
    (void)vpu_set_clock;

    /* 2. Disable PixelValve0 and HDMI0 video output cleanly before reconfiguring */
    wr32le(PV0_VA + PV_V_CONTROL, 0u);
    wr32le(PV0_VA + PV_CONTROL, (1u << 1)); /* FIFO_CLR */
    wr32le(HDMI0_HD_VA + HD_VID_CTL,
           rd32le(HDMI0_HD_VA + HD_VID_CTL) & ~(1u << 31)); /* clear ENABLE */
    dsb();
    bcm2712_udelay(500);

    /* 3. Disable scrambling (not needed for <= 340 MHz modes) & program VC6 HDMI0 PHY PLL */
    wr32le(HDMI0_CORE_VA + HDMI_SCRAMBLER_CTL, 0u);
    vc6_hdmi0_phy_init(m->pclk_hz);

    /* 4. Configure HDMI0 scheduler & timing generator */
    uint32_t sched = rd32le(HDMI0_CORE_VA + HDMI_SCHEDULER_CONTROL);
    sched |= (1u << 15) | (1u << 5); /* MANUAL_FORMAT | IGNORE_VSYNC_PREDICTS */
    wr32le(HDMI0_CORE_VA + HDMI_SCHEDULER_CONTROL, sched);

    uint32_t horza = ((uint32_t)m->hfp << 16) |
                     (m->vsync_pos ? (1u << 15) : 0u) |
                     (m->hsync_pos ? (1u << 14) : 0u) |
                     ((uint32_t)m->width & 0x3fffu);
    uint32_t horzb = ((uint32_t)m->hbp << 16) | ((uint32_t)m->hsync & 0x7ffu);
    uint32_t verta = ((uint32_t)m->vsync << 24) |
                     ((uint32_t)m->vfp << 16) |
                     ((uint32_t)m->height & 0x1fffu);
    uint32_t htotal = (uint32_t)m->width + m->hfp + m->hsync + m->hbp;
    uint32_t vertb0 = (uint32_t)m->vbp & 0x1ffu;
    uint32_t vertb1 = ((htotal >> 1) << 16) | ((uint32_t)m->vbp & 0x1ffu);

    wr32le(HDMI0_CORE_VA + HDMI_HORZA,  horza);
    wr32le(HDMI0_CORE_VA + HDMI_HORZB,  horzb);
    wr32le(HDMI0_CORE_VA + HDMI_VERTA0, verta);
    wr32le(HDMI0_CORE_VA + HDMI_VERTA1, verta);
    wr32le(HDMI0_CORE_VA + HDMI_VERTB0, vertb0);
    wr32le(HDMI0_CORE_VA + HDMI_VERTB1, vertb1);

    /* 8-bpc RGB deep color & GCP clear AVMUTE */
    uint32_t dcc = rd32le(HDMI0_CORE_VA + HDMI_DEEP_COLOR_CFG_1);
    dcc = (dcc & ~((7u << 8) | 0xfu)) | (2u << 8);
    wr32le(HDMI0_CORE_VA + HDMI_DEEP_COLOR_CFG_1, dcc);

    uint32_t gcp1 = rd32le(HDMI0_CORE_VA + HDMI_GCP_WORD_1);
    gcp1 = (gcp1 & ~0xffffu) | (1u << 4); /* CLEAR_AVMUTE */
    wr32le(HDMI0_CORE_VA + HDMI_GCP_WORD_1, gcp1);
    wr32le(HDMI0_CORE_VA + HDMI_GCP_CONFIG, rd32le(HDMI0_CORE_VA + HDMI_GCP_CONFIG) | (1u << 31));

    uint32_t misc = rd32le(HDMI0_CORE_VA + HDMI_MISC_CONTROL);
    wr32le(HDMI0_CORE_VA + HDMI_MISC_CONTROL, misc & ~0xfu); /* pixel_rep = 0 (1x) */
    wr32le(HDMI0_DVP_VA + HDMI_CLOCK_STOP, 0u);

    /* 5. If CSC was never initialized (cold boot without EDID), set full-range RGB identity */
    if ((rd32le(HDMI0_CSC_VA + CSC_CTL) & 1u) == 0u) {
        wr32le(HDMI0_CSC_VA + CSC_12_11, 0x00001000u);
        wr32le(HDMI0_CSC_VA + CSC_14_13, 0x00000000u);
        wr32le(HDMI0_CSC_VA + CSC_22_21, 0x10000000u);
        wr32le(HDMI0_CSC_VA + CSC_24_23, 0x00000000u);
        wr32le(HDMI0_CSC_VA + CSC_32_31, 0x00000000u);
        wr32le(HDMI0_CSC_VA + CSC_34_33, 0x00001000u);
        wr32le(HDMI0_DVP_VA + HDMI_VEC_IF_CFG, 0u);
        wr32le(HDMI0_DVP_VA + HDMI_VEC_IF_XBAR, 0x00354021u);
        wr32le(HDMI0_CSC_VA + CSC_CHANNEL_CTL, 0u);
        wr32le(HDMI0_CSC_VA + CSC_CTL, 0x0000003bu);
    }

    wr32le(HDMI0_CORE_VA + HDMI_FIFO_CTL, 1u); /* MASTER_SLAVE_N */

    /* 6. Update HVS Channel 0 physical output size (width-1, height-1) */
    uint32_t hvs_ctrl0 = (1u << 31) |
                         (((uint32_t)(m->width  - 1u) & 0x1fffu) << 16) |
                          ((uint32_t)(m->height - 1u) & 0x1fffu);
    wr32le(hvs_ch0_ctrl, hvs_ctrl0);
    dsb();

    /* 7. Program PixelValve 0 (ppc=2 matching Pi 5 boot firmware) */
    wr32le(PV0_VA + PV_HORZA, (((uint32_t)m->hbp / 2u) << 16) | ((uint32_t)m->hsync / 2u));
    wr32le(PV0_VA + PV_HORZB, (((uint32_t)m->hfp / 2u) << 16) | ((uint32_t)m->width / 2u));
    wr32le(PV0_VA + PV_VERTA, ((uint32_t)m->vbp << 16) | (uint32_t)m->vsync);
    wr32le(PV0_VA + PV_VERTB, ((uint32_t)m->vfp << 16) | (uint32_t)m->height);
    wr32le(PV0_VA + PV_VSYNCD_EVEN, 0u);
    wr32le(PV0_VA + PV_MUX_CFG, (8u << 2)); /* NO_SWAP */
    wr32le(PV0_VA + PV_PIPE_INIT_CTRL, (1u << 8) | (1u << 4) | 1u);
    /* PV_CONTROL: FIFO_LEVEL=0x3a (live firmware value 0x07174001) + WAIT_HSTART + CLR_AT_START + EN */
    wr32le(PV0_VA + PV_CONTROL, 0x07174003u); /* FIFO_CLR | EN */
    wr32le(PV0_VA + PV_CONTROL, 0x07174001u); /* EN */
    wr32le(PV0_VA + PV_V_CONTROL, 0x00000003u); /* CONTINUOUS | VIDEN */
    dsb();

    /* 8. Enable HDMI0 video output & HDMI mode */
    uint32_t vid_ctl = (1u << 31) | /* ENABLE */
                       (1u << 30) | /* UNDERFLOW_ENABLE */
                       (1u << 29) | /* FRAME_COUNTER_RESET */
                       (1u << 23) | /* CLRRGB */
                       (1u << 16) | /* BLANK_INSERT_EN */
                       (m->vsync_pos ? 0u : (1u << 28)) |
                       (m->hsync_pos ? 0u : (1u << 27));
    wr32le(HDMI0_HD_VA + HD_VID_CTL, vid_ctl);
    if (dvi) {
        wr32le(HDMI0_CORE_VA + HDMI_SCHEDULER_CONTROL,
               rd32le(HDMI0_CORE_VA + HDMI_SCHEDULER_CONTROL) & ~1u); /* DVI mode */
        for (uint32_t i = 0; i < 1000u; i++) {
            if ((rd32le(HDMI0_CORE_VA + HDMI_SCHEDULER_CONTROL) & (1u << 1)) == 0u) break;
            bcm2712_udelay(100);
        }
    } else {
        wr32le(HDMI0_CORE_VA + HDMI_SCHEDULER_CONTROL,
               rd32le(HDMI0_CORE_VA + HDMI_SCHEDULER_CONTROL) | 1u); /* MODE_HDMI */
        for (uint32_t i = 0; i < 1000u; i++) {
            if (rd32le(HDMI0_CORE_VA + HDMI_SCHEDULER_CONTROL) & (1u << 1)) break;
            bcm2712_udelay(100);
        }
    }

    /* 9. Recenter HDMI0 FIFO */
    uint32_t drift = rd32le(HDMI0_CORE_VA + HDMI_FIFO_CTL) & 0xefffu;
    wr32le(HDMI0_CORE_VA + HDMI_FIFO_CTL, drift & ~(1u << 6));
    wr32le(HDMI0_CORE_VA + HDMI_FIFO_CTL, drift |  (1u << 6));
    bcm2712_udelay(1100);
    wr32le(HDMI0_CORE_VA + HDMI_FIFO_CTL, drift & ~(1u << 6));
    wr32le(HDMI0_CORE_VA + HDMI_FIFO_CTL, drift |  (1u << 6));
    for (uint32_t i = 0; i < 100u; i++) {
        if (rd32le(HDMI0_CORE_VA + HDMI_FIFO_CTL) & (1u << 14)) break;
        bcm2712_udelay(100);
    }

    uint32_t final_ctrl0 = rd32le(hvs_ch0_ctrl);
    uint32_t final_sched = rd32le(HDMI0_CORE_VA + HDMI_SCHEDULER_CONTROL);
    kprintf("[HDMI0] Modeset complete: %ux%u@%uHz (%s), HVS_CH0=0x%08x, SCHED=0x%08x (HDMI_ACTIVE=%u)\n",
            m->width, m->height, m->refresh, dvi ? "DVI" : "HDMI",
            final_ctrl0, final_sched, (final_sched >> 1) & 1u);
    return true;
}
