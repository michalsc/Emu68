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
#define JC2B_INT_FROM_ARM               29
#define JC2F_INT_FROM_ARM               (1 << JC2B_INT_FROM_ARM)
#define JC2B_INT_FROM_PPC               30
#define JC2F_INT_FROM_PPC               (1 << JC2B_INT_FROM_PPC)
#define JC2B_CAUSE_PPCINT               31
#define JC2F_CAUSE_PPCINT               (1 << JC2F_CAUSE_PPCINT)

#define DCB_VERBOSE 0
#define DCB_VERBOSE_MASK 0x3
#define DCB_DISASM  2
#define DCF_DISASM  0x00000004

#define MARKER_EXIT_BLOCK   0xffffaa55
#define MARKER_DOUBLE_EXIT  0xffffaa56
#define MARKER_STOP         0xffffffff
#define MARKER_BREAK        0xfffffff1

#endif /* EMU68_JIT_CONTROL_H */
