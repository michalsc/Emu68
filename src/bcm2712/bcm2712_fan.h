/*
    Copyright © 2025-2026 Claude Schwarz <claude.schwarz@gmail.com>
    Copyright © Emu68 contributors, see AUTHORS

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

/*
 * bcm2712_fan.h — Shared control block between Emu68 Pi 5 ps_housekeeper (ARM64)
 *             and AmigaOS CLI tools (M68k via devicetree.resource /emu68/bcm2712-fan).
 *
 * Both Emu68 EL1 and M68k are big-endian, so all 32-bit fields are accessed
 * natively without byte-swapping. Status fields are written only by ARM64;
 * config fields are initialized by Emu68 and edited live by AmigaOS.
 */
#ifndef BCM2712_FAN_H
#define BCM2712_FAN_H

#include <stdint.h>

#define BCM2712_FAN_CTRL_VA      0xf22c0000u /* Dedicated 4 KiB uncached page @ PA 0x3E0C0000 */
#define BCM2712_FAN_THERMAL_VA   0xf5542000u /* BCM2712 AVS_RO @ PA 0x107d542000 (VC7 win +0x1542000) */
#define BCM2712_FAN_PWM1_VA      0xf309c000u /* RP1 PWM1       @ PA 0x1f0009c000 (RP1 win +0x009c000) */

#define BCM2712_FAN_MAGIC        0x5046414Eu /* 'PFAN' */
#define BCM2712_FAN_VERSION      1u

#define BCM2712_FAN_MODE_AUTO    0u
#define BCM2712_FAN_MODE_MANUAL  1u

#define BCM2712_THROTTLE_NONE       0u
#define BCM2712_THROTTLE_UNDERVOLT  1u
#define BCM2712_THROTTLE_THERMAL    2u

typedef struct bcm2712_fan_ctrl {
    uint32_t magic;       /* BCM2712_FAN_MAGIC ('PFAN') */
    uint32_t version;     /* BCM2712_FAN_VERSION (1) */
    /* --- Read-Only Status (written by ps_housekeeper) --- */
    uint32_t temp_mc;     /* Current SoC temperature in millidegrees C */
    uint32_t pwm_pct;     /* Current fan PWM duty in % (0..100) */
    uint32_t ticks;       /* Update counter (incremented every 2 s) */
    uint32_t pwm_range;   /* RP1 PWM1 CH3 range register (typically 2078) */
    /* --- Read/Write Config (defaults set at boot, live-editable from AmigaOS) --- */
    uint32_t mode;        /* 0 = AUTO (thermal curve), 1 = MANUAL */
    uint32_t min_pct;     /* Minimum PWM % in AUTO mode (default 35) */
    uint32_t max_pct;     /* Maximum PWM % in AUTO mode (default 100) */
    uint32_t t_min_mc;    /* Ramp start temperature in mC (default 45000 = 45 C) */
    uint32_t t_max_mc;    /* Full-speed temperature in mC (default 72000 = 72 C) */
    uint32_t hyst_mc;     /* Down-ramp hysteresis in mC (default 2000 = 2 C) */
    uint32_t manual_pct;  /* Fixed PWM % when mode == MANUAL (default 50) */
    /* --- Zero-mailbox throttle monitor status / test override --- */
    uint32_t arm_mhz;         /* Measured ARM clock in MHz (PMCCNTR vs CNTPCT) */
    uint32_t throttle_state;  /* 0=NONE, 1=UNDERVOLT (10Hz strobe), 2=THERMAL (double-blink) */
    uint32_t led_test_mode;   /* 0=auto, 1=force undervolt blink, 2=force thermal blink */
} bcm2712_fan_ctrl_t;

#endif /* BCM2712_FAN_H */
