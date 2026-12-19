/*
    Copyright © 2019 Michal Schulz <michal.schulz@gmx.de>
    Copyright © Emu68 contributors, see AUTHORS
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#ifndef _M68K_H
#define _M68K_H

#include <emu68/m68k/state.h>
#include <emu68/m68k/opcode.h>
#include <emu68/m68k/translation_unit.h>

#if defined(__aarch64__)
#include <emu68/aarch64/m68k_jit.h>
#endif

#endif /* _M68K_H */
