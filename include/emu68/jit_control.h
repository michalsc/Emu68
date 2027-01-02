/*
    Copyright © 2019 Michal Schulz <michal.schulz@gmx.de>
    Copyright © Emu68 contributors, see AUTHORS
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#ifndef EMU68_JIT_CONTROL_H
#define EMU68_JIT_CONTROL_H

#define JCCB_SOFT               0
#define JCCF_SOFT               (1 << JCCB_SOFT)
#define JCCB_INTERPRETER        1
#define JCCF_INTERPRETER        (1 << JCCB_INTERPRETER)
#define JCCB_INSN_DEPTH         24
#define JCCB_INSN_DEPTH_MASK    0xff
#define JCCB_INLINE_RANGE       8
#define JCCB_INLINE_RANGE_MASK  0xffff
#define JCCB_LOOP_COUNT         4
#define JCCB_LOOP_COUNT_MASK    0xf

#define JC2B_CHIP_SLOWDOWN              0
#define JC2F_CHIP_SLOWDOWN              (1 << JC2B_CHIP_SLOWDOWN)
#define JC2B_DBF_SLOWDOWN               1
#define JC2F_DBF_SLOWDOWN               (1 << JC2B_DBF_SLOWDOWN)
#define JC2B_CCR_SCAN_DEPTH             3
#define JC2_CCR_SCAN_MASK               0x1f
#define JC2B_CHIP_SLOWDOWN_RATIO        8
#define JC2_CHIP_SLOWDOWN_RATIO_MASK    0x07
#define JC2B_BLITWAIT                   11
#define JC2F_BLITWAIT                   (1 << JC2B_BLITWAIT)
#define JC2B_DISOWN_IPL                 28
#define JC2F_DISOWN_IPL                 (1 << JC2B_DISOWN_IPL)
#define JC2B_INT_FROM_ARM               29
#define JC2F_INT_FROM_ARM               (1 << JC2B_INT_FROM_ARM)
#define JC2B_INT_FROM_PPC               30
#define JC2F_INT_FROM_PPC               (1 << JC2B_INT_FROM_PPC)
#define JC2B_CAUSE_PPCINT               31
#define JC2F_CAUSE_PPCINT               (1u << JC2B_CAUSE_PPCINT)

#define DCB_VERBOSE 0
#define DCB_VERBOSE_MASK 0x3
#define DCB_DISASM  2
#define DCF_DISASM  0x00000004

#define MARKER_EXIT_BLOCK   0xffffaa55
#define MARKER_DOUBLE_EXIT  0xffffaa56
#define MARKER_STOP         0xffffffff
#define MARKER_BREAK        0xfffffff1

/*
    JIT_EPOCH is one 64-bit counter. Its upper half is the epoch of the translation units:
    it advances when guest code may have changed and every unit has to be verified again.
    The lower half advances when units are removed. Links between units need the whole
    value to be unchanged.
*/
#define JIT_EPOCH_UNITS(epoch)      ((uint32_t)((epoch) >> 32))
#define JIT_EPOCH_NEXT_UNITS(epoch) (((epoch) | 0xffffffffULL) + 1)

#define CHAIN_EPOCH_NONE    0x8000000000000000ULL   /* never reached by JIT_EPOCH */

#endif /* EMU68_JIT_CONTROL_H */
