#ifndef SONIX_TSF_FASTMATH_H
#define SONIX_TSF_FASTMATH_H

// The powers TinySoundFont takes for every voice, every 64 samples: the pitch
// (2 to the power of cents/1200), the gain (10 to the power of dB/20) and an
// envelope's exponential step (slope to the power of 64). With libm each is a
// pow() or powf() of several hundred instructions on a MIPS32 core; forty
// voices make it a tenth of the synthesiser's time.
//
// These do the same with a polynomial and the float's own exponent bits: 2^x
// to within 1e-7 of the true value (a ten-thousandth of a cent of pitch),
// log2 to within 1e-6. Defined as TSF_POW and TSF_POWF before tsf.h is
// included; everything else goes to libm.

#include <math.h>
#include <stdint.h>
#include <string.h>

// 2^x for x in [-126, 127]; 0 below, the largest float above.
static inline float sonix_exp2f(float x) {
	if (x < -126.0f) {
		return 0.0f;
	}
	if (x > 127.0f) {
		x = 127.0f;
	}
	// floor(x) without libm: truncation, one down for a negative fraction.
	int32_t i = (int32_t)x;
	if ((float)i > x) {
		i--;
	}
	float f = x - (float)i; // [0, 1)
	// Degree-6 polynomial for 2^f on [0, 1), fitted on Chebyshev nodes.
	float p = 2.1877510659590682e-4f;
	p = p * f + 1.2387826472691614e-3f;
	p = p * f + 9.684578964638261e-3f;
	p = p * f + 5.5480427736478204e-2f;
	p = p * f + 2.402305014824339e-1f;
	p = p * f + 6.93146928782238e-1f;
	p = p * f + 1.0f;
	int32_t e = i + 127;
	uint32_t bits = (uint32_t)e << 23;
	float scale;
	memcpy(&scale, &bits, sizeof(scale));
	return p * scale;
}

// log2(x) for x > 0; a large negative number for 0 and below.
static inline float sonix_log2f(float x) {
	if (!(x > 0.0f)) {
		return -1000.0f;
	}
	uint32_t bits;
	memcpy(&bits, &x, sizeof(bits));
	int32_t e = (int32_t)((bits >> 23) & 0xFF) - 127;
	bits = (bits & 0x007FFFFF) | 0x3F800000; // the mantissa, in [1, 2)
	float m;
	memcpy(&m, &bits, sizeof(m));
	if (m > 1.41421356f) { // into [0.707, 1.414], where the series is short
		m *= 0.5f;
		e++;
	}
	// log(m) = 2 atanh(z), z = (m-1)/(m+1), |z| <= 0.172
	float z = (m - 1.0f) / (m + 1.0f), z2 = z * z;
	float s = z * (2.0f + z2 * (2.0f / 3.0f + z2 * (2.0f / 5.0f + z2 * (2.0f / 7.0f + z2 * (2.0f / 9.0f)))));
	return (float)e + s * 1.44269504088896341f;
}

static inline float sonix_powf(float a, float b) {
	if (a == 2.0f) {
		return sonix_exp2f(b);
	}
	if (a == 10.0f) {
		return sonix_exp2f(b * 3.32192809488736235f);
	}
	if (a > 0.0f) {
		return sonix_exp2f(b * sonix_log2f(a));
	}
	return powf(a, b);
}

// For the double pow TinySoundFont uses for the pitch, 2^(cents/1200): the
// float result is far finer than anyone hears. Anything else to libm.
static inline double sonix_pow(double a, double b) {
	if (a == 2.0 && b > -126.0 && b < 127.0) {
		return (double)sonix_exp2f((float)b);
	}
	return pow(a, b);
}

#define TSF_POW sonix_pow
#define TSF_POWF sonix_powf
#define TSF_EXPF expf
#define TSF_LOG log
#define TSF_TAN tanf // the low-pass's corner, every block: float is plenty
#define TSF_LOG10 log10
#define TSF_SQRT sqrt
#define TSF_SQRTF sqrtf

#endif /* SONIX_TSF_FASTMATH_H */
