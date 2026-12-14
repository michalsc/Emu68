/*
    Copyright © 2025 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#ifndef _PPC_H
#define _PPC_H

#include <emu68/ppc/PPCState.hpp>
#include <emu68/ppc/Emit.hpp>
#include <emu68/ppc/PPCTranslationUnit.hpp>

#if defined(__aarch64__)
#include <emu68/aarch64/ppc_jit.hpp>
#endif

#endif /* _PPC_H */
