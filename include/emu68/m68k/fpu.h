/*
    Copyright © 2019 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#ifndef EMU68_M68K_FPU_H
#define EMU68_M68K_FPU_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef union
{
    uint8_t  c[12];
    uint32_t i[3];
} packed_t;

double PackedToDouble(packed_t value);
packed_t DoubleToPacked(double value, int k);

uint64_t Load96bit(uintptr_t __ignore, uintptr_t base);
void Store96bit(uint64_t value, uintptr_t base);

#ifdef __cplusplus
}
#endif

#endif /* EMU68_M68K_FPU_H */
