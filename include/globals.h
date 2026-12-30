/*
    Copyright © 2019-2026 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#pragma once

#include <stdint.h>

struct Globals
{
    // Globals in /emu68
    bool zorro_disable;
    bool fpu_disable;
    bool ppc_enable;
    bool m68k_mmu_enable;
    bool user_cache_ops;        /* cache maintenance is allowed in user mode */
    bool scsi_disable;
    bool beamcon0_pal_clear;
    bool beamcon0_pal_set;
    bool move_slow_to_chip;
    bool soft_reset;
    uint8_t swap_df0_with_dfx;

    // Globals in /emu68/defaults
    bool fast_page_zero;

    // Trace mode: set by an interpreted instruction that constitutes
    // a "change of flow" per the trace-on-change-of-flow (T0) mode.
    // Cleared at the start of every TraceInterpreterLoop() iteration.
    bool trace_branch_flag;
    bool debug_not_implemented;
    bool disasm;
    bool block_c0;
    int dcache_mask_bits;
    int debug;

    /* Debug ranges */
    uint32_t debug_range_min;
    uint32_t debug_range_max;

    // Location of JIT buffers for M68k and PPC
    void* m68k_jit_phys_base;
    void* ppc_jit_phys_base;
    void* m68k_jit_virt_base;
    uint32_t m68k_jit_size;    /* size of the whole mapping, larger than what tlsf reports */
    void* ppc_jit_virt_base;

    // Debug port address
    uint32_t debug_port_addr;
    // WinUAE putmsg-alike port address;
    uint32_t putmsg_port_addr;
};

#ifndef __cplusplus
static_assert(sizeof(_Bool) == 1, "bool is not 1 byte");
#endif

extern struct Globals globals;
