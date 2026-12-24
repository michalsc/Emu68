#include <stdint.h>

#define unlikely(x)    __builtin_expect(!!(x), 0)

uint64_t Load96bit(uintptr_t __ignore, uintptr_t base)
{
    (void)__ignore;
    
    uint16_t exp = *(uint16_t *)base;
    uint64_t mant = *(uint64_t *)(base + 4);
    uint64_t ret;
    int32_t e;

    /* Extract sign of the number */
    if (exp & 0x8000)
        ret = 0x8000000000000000ULL;
    else
        ret = 0;

    /* Load infinities */
    if (unlikely((exp & 0x7fff) == 0x7fff && (mant & 0x7fffffffffffffffULL) == 0)) {
        return ret | 0x7ff0000000000000ULL;
    }

    /* Load NaN, keeping the upper fraction bits (the quiet bit included) */
    if (unlikely((exp & 0x7fff) == 0x7fff)) {
        uint64_t frac = (mant >> 11) & 0xfffffffffffffULL;

        /* A payload only in the lowest 11 bits must still give a NaN, not an infinity */
        if (frac == 0)
            frac = 0x8000000000000ULL;

        return ret | 0x7ff0000000000000ULL | frac;
    }

    /* Load zero, positive or negative */
    if (unlikely((exp & 0x7fff) == 0 && mant == 0)) {
        return ret;
    }

    e = exp & 0x7fff;

    /* Extended denormal: the scale of exponent 1 without the integer bit. Normalize it */
    if (unlikely(e == 0)) {
        int lz = __builtin_clzll(mant);
        mant <<= lz;
        e = 1 - lz;
    }

    // Rescale exponent
    e = e - 0x3fff + 0x3ff;

    /* Too large for a double: infinity */
    if (unlikely(e >= 0x7ff)) {
        return ret | 0x7ff0000000000000ULL;
    }

    /* Too small for a normalized double: subnormal, or zero below the smallest subnormal */
    if (unlikely(e <= 0)) {
        if (12 - e < 64)
            ret |= mant >> (12 - e);
        return ret;
    }

    ret |= (uint64_t)e << 52;

    /* Insert mantissa */
    ret |= (mant >> 11) & 0xfffffffffffffULL;

    return ret;
}

void Store96bit(uint64_t value, uintptr_t base)
{
    uint32_t exp = (value & 0x8000000000000000ULL) >> 32;
    uint64_t mant = 0x8000000000000000ULL;

    /* Store zero, positive or negative */
    if (unlikely((value & 0x7fffffffffffffffULL) == 0))
    {
        *(uint64_t *)base = value;
        *(uint32_t *)(base + 8) = 0;
        return;
    }

    /* Store plus/minus infinity */
    if (unlikely((value & 0x7fffffffffffffffULL) == 0x7ff0000000000000ULL))
    {
        *(uint64_t *)base = value | 0x000f000000000000ULL;
        *(uint32_t *)(base + 8) = 0;
        return;
    }

    /* Store NaN, keeping the fraction bits (the quiet bit included) */
    if (unlikely((value & 0x7ff0000000000000ULL) == 0x7ff0000000000000ULL && (value & 0x000fffffffffffff) != 0))
    {
        *(uint32_t *)base = ((value >> 32) | 0x000f0000ULL) & 0xffff0000;
        *(uint64_t *)(base + 4) = mant | ((value & 0x000fffffffffffffULL) << 11);
        return;
    }

    /* Store double subnormal: normalize it, the extended format has the range for it */
    if (unlikely((value & 0x7ff0000000000000ULL) == 0))
    {
        uint64_t frac = value & 0x000fffffffffffffULL;
        int lz = __builtin_clzll(frac);

        *(uint32_t *)base = exp | ((uint32_t)(0x3fff - 0x3ff + 1 + 11 - lz) << 16);
        *(uint64_t *)(base + 4) = frac << lz;
        return;
    }

    exp |= (((value >> 52) & 0x7ff) - 0x3ff + 0x3fff) << 16;
    mant |= (value & 0x000fffffffffffffULL) << 11;

    *(uint32_t *)base = exp;
    *(uint64_t *)(base + 4) = mant;
}
