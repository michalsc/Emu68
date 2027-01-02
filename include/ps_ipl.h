/*
    Copyright © 2027 Michal Schulz <michal.schulz@gmx.de>
    Copyright © Emu68 contributors, see AUTHORS
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#ifndef _PS_IPL_H
#define _PS_IPL_H

#include <stdint.h>
#include "M68k.h"

/*
    Report the interrupt level requested by the Amiga to the core which owns it: the m68k, or the
    PPC if the m68k has set JC2_DISOWN_IPL in JITCTRL2. The other one sees no request. As long as
    the PPC has not been started the bit is ignored.

    The PPC gets a level, not an edge: INT.IPL stays set until Paula withdraws the request, and
    external interrupt is taken whenever MSR[EE] allows it. PiStorm classic knows only 0 and 1 here.

    INT.IPL shares the cache line with INT64 and JIT_EPOCH, which the PPC reads at every chained
    jump, and "wait" holds an exclusive reservation on it. Therefore it is written on change only.
*/
static inline void ps_publish_ipl(struct M68KState *ctx, uint8_t ipl)
{
    volatile uint8_t *ppc_ipl = *(volatile uint8_t * volatile *)&ctx->PPC_IPL_FLAG;
    const uint32_t control = *(volatile uint32_t *)&ctx->JIT_CONTROL2;
    const int to_ppc = ppc_ipl != NULL && (control & JC2F_DISOWN_IPL) != 0;

    ctx->INTF.IPL = to_ppc ? 0 : ipl;

    if (ppc_ipl != NULL)
    {
        const uint8_t level = to_ppc ? ipl : 0;

        if (*ppc_ipl != level)
            *ppc_ipl = level;
    }

    if (ipl)
        __asm__ volatile("dsb ishst; sev":::"memory");
}

#endif /* _PS_IPL_H */
