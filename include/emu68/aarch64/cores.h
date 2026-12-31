/*
    Copyright © 2027 Emu68 contributors, see AUTHORS

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#ifndef EMU68_AARCH64_CORES_H
#define EMU68_AARCH64_CORES_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
    CPU cores running the guests. Each one is recorded by the guest's own core when it starts, so
    exception and interrupt handlers can pick the guest by the core they run on instead of
    assuming fixed numbers. EMU68_NO_CORE until the guest has started (PPC disabled: forever).
*/
#define EMU68_NO_CORE       0xffu

extern volatile uint32_t emu68_m68k_core;
extern volatile uint32_t emu68_ppc_core;

/* Number of the current core. Cortex-A76 (MT = 1) has it in Aff1, older cores in Aff0 */
static inline uint32_t emu68_core_id(void)
{
    uint64_t mpidr;

    __asm__ volatile("mrs %0, MPIDR_EL1":"=r"(mpidr));

    return (mpidr & (1ULL << 24)) ? ((mpidr >> 8) & 3) : (mpidr & 3);
}

#ifdef __cplusplus
}
#endif

#endif /* EMU68_AARCH64_CORES_H */
