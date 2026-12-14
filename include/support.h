/*
    Copyright © 2019 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#ifndef _SUPPORT_H
#define _SUPPORT_H

#if defined(__aarch64__)
#include <emu68/aarch64/support.h>
#endif

#include <emu68/support.h>

#ifdef NULL
#undef NULL
#endif
#define NULL ((void*)0)
#define __used__        __attribute__((used))

#ifdef RASPI
#ifdef __cplusplus
extern "C" {
#endif
#include "support_rpi.h"
#ifdef __cplusplus
}
#endif
#endif

#endif /* _SUPPORT_H */
