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

/* FPU constants */
enum {
    C_PI = 0,
    C_PI_2,
    C_PI_4,
    C_1_PI,
    C_2_PI,
    C_2_SQRTPI,
    C_1_2PI,
    C_SQRT2,
    C_SQRT1_2,
    C_0_5,
    C_1_5,
    C_LOG10_2 = 0x0b,
    C_E,
    C_LOG2E,
    C_LOG10E,
    C_ZERO,
    C_SIN_COEFF = 0x10,  /* 21-poly for sine approximation - error margin within double precision */
    C_COS_COEFF = 0x20,  /* 20-poly for cosine approximation -error margin within double precision */

    C_SIN_COEFF_SINGLE = 0x1a,
    C_COS_COEFF_SINGLE = 0x2a,

    C_LN2 = 0x30,
    C_LN10,
    C_10P0,
    C_10P1,
    C_10P2,
    C_10P4,
    C_10P8,
    C_10P16,
    C_10P32,
    C_10P64,
    C_10P128,
    C_10P256,
    C_10P512,
    C_10P1024,
    C_10P2048,
    C_10P4096,

    C_TWO54,
    C_LN2HI,
    C_LN2LO,
    C_LG1,
    C_LG2,
    C_LG3,
    C_LG4,
    C_LG5,
    C_LG6,
    C_LG7
};

/* FPU constants are stored here */
extern double const FPUConstants[128];

enum FPUOpSize {
    SIZE_L = 0,
    SIZE_S = 1,
    SIZE_X = 2,
    SIZE_P = 3,
    SIZE_W = 4,
    SIZE_D = 5,
    SIZE_B = 6,
    SIZE_Pdyn = 7,
};

extern uint8_t FPUDataSize[8];

typedef union
{
    uint8_t  c[12];
    uint32_t i[3];
} packed_t;

double PackedToDouble(packed_t value);
packed_t DoubleToPacked(double value, int k);

struct rq;
struct rq FPU_FREM(double dst, double src);
struct rq FPU_FMOD(double dst, double src);
double FPU_FSCALE(double value, double scale);

uint64_t Load96bit(uintptr_t __ignore, uintptr_t base);
void Store96bit(uint64_t value, uintptr_t base);

#ifdef __cplusplus
}
#endif

#endif /* EMU68_M68K_FPU_H */
