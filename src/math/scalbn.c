#include <stdint.h>

double scalbn(double x, int n)
{
	union {double f; uint64_t i;} u;
	double y = x;

	if (n > 1023) {
		y *= 0x1p1023;
		n -= 1023;
		if (n > 1023) {
			y *= 0x1p1023;
			n -= 1023;
			if (n > 1023)
				n = 1023;
		}
	} else if (n < -1022) {
		/* Leave at least 53 bits of scaling for the final multiplication
		   so that a subnormal result is rounded only once (969 = 1022 - 53). */
		y *= 0x1p-969;
		n += 969;
		if (n < -1022) {
			y *= 0x1p-969;
			n += 969;
			if (n < -1022)
				n = -1022;
		}
	}
	u.i = (uint64_t)(0x3ff+n)<<52;
	x = y * u.f;
	return x;
}
