/*
    Copyright © 2019 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#ifndef _DUFFCOPY_H
#define _DUFFCOPY_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include <stddef.h>

static inline __attribute__((always_inline)) void DuffCopy(uint32_t * to, const uint32_t * from, uint32_t count)
{
    /* With count == 0 the loop below would copy one word and then wrap n around */
    if (count == 0)
        return;

    uint32_t n = (count + 7) / 8;
    switch (count % 8) {
    case 0: do { *to++ = *from++; // Fallthrough
    case 7:      *to++ = *from++; // Fallthrough
    case 6:      *to++ = *from++; // Fallthrough
    case 5:      *to++ = *from++; // Fallthrough
    case 4:      *to++ = *from++; // Fallthrough
    case 3:      *to++ = *from++; // Fallthrough
    case 2:      *to++ = *from++; // Fallthrough
    case 1:      *to++ = *from++; // Fallthrough
            } while (--n != 0);
    }
}

/*
    Copy in blocks of 64 bytes. Both pointers must be 64-byte aligned. The size is rounded up to
    a multiple of 64, so up to 63 bytes beyond `bytes` are read from the source and written to the
    destination. Both areas must be large enough for that.
*/
static inline __attribute__((always_inline)) void CopyAligned64(void * to, const void * from, uint64_t bytes)
{
    __uint128_t *d = (__uint128_t *)__builtin_assume_aligned(to, 64);
    const __uint128_t *s = (const __uint128_t *)__builtin_assume_aligned(from, 64);

    for (uint64_t n = (bytes + 63) / 64; n != 0; n--, d += 4, s += 4)
    {
        __uint128_t a = s[0], b = s[1], c = s[2], e = s[3];
        d[0] = a; d[1] = b; d[2] = c; d[3] = e;
    }
}

#ifdef __cplusplus
}
#endif

#endif /* _DUFFCOPY_H */
