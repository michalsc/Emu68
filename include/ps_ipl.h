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

    Level 7 is not passed to the PPC. Paula never requests it, so the PPC would find no source and
    have nothing to acknowledge, and the interrupt would repeat as long as the level is held. PiStorm
    classic cannot tell it from the other levels here.
*/
static inline void ps_publish_ipl(struct M68KState *ctx, uint8_t ipl)
{
    volatile uint8_t *ppc_ipl = *(volatile uint8_t * volatile *)&ctx->PPC_IPL_FLAG;
    const uint32_t control = *(volatile uint32_t *)&ctx->JIT_CONTROL2;
    const int to_ppc = ppc_ipl != NULL && (control & JC2F_DISOWN_IPL) != 0;

    ctx->INTF.IPL = to_ppc ? 0 : ipl;

    if (ppc_ipl != NULL)
    {
        const uint8_t level = (to_ppc && ipl != 7) ? ipl : 0;

        if (*ppc_ipl != level)
            *ppc_ipl = level;
    }

    if (ipl)
        __asm__ volatile("dsb ishst; sev":::"memory");
}

#ifndef PISTORM_CLASSIC
/*
    As above, for the housekeeper. Level 7 is sensitive to the transition: the m68k takes it once
    when the level changes to 7, whatever the mask in SR is. The change is latched here, since the
    m68k core does not see the level going back to 0. Only for levels confirmed by a second read, a
    skew between the three lines could be taken for level 7 otherwise.
*/
static inline void ps_publish_ipl_filtered(struct M68KState *ctx, uint8_t ipl)
{
    static uint8_t last = 0;

    if (ipl == 7 && last != 7 && !(ctx->PPC_IPL_FLAG != NULL && (ctx->JIT_CONTROL2 & JC2F_DISOWN_IPL)))
    {
        /* Has to be visible before the level, see GetPendingIRQ() */
        ctx->INTF.NMI = 1;
        __asm__ volatile("dmb ishst":::"memory");
    }
    last = ipl;

    ps_publish_ipl(ctx, ipl);
}
#endif

#endif /* _PS_IPL_H */
