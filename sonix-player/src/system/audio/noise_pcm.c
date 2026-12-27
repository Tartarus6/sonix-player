#include "noise_pcm.h"

#define FADE_FRAMES (NOISE_PCM_RATE / 25) // 40 ms

void noise_pcm_init(noise_pcm_t *noise, noise_colour_t colour, uint32_t seed) { *noise = (noise_pcm_t){.colour = colour, .random = seed ? seed : 1}; }

static float white_sample(noise_pcm_t *noise) {
	uint32_t n = noise->random;
	n ^= n << 13;
	n ^= n >> 17;
	n ^= n << 5;
	noise->random = n;
	return (float)(n >> 8) / 8388608.0f - 1.0f;
}

// Paul Kellet's 44.1 kHz pinking filter: sum one-pole responses to
// approximate a 3 dB/octave fall in power across the audible range.
static float pink_sample(float *p, float white) {
	p[0] = 0.99886f * p[0] + 0.0555179f * white;
	p[1] = 0.99332f * p[1] + 0.0750759f * white;
	p[2] = 0.96900f * p[2] + 0.1538520f * white;
	p[3] = 0.86650f * p[3] + 0.3104856f * white;
	p[4] = 0.55000f * p[4] + 0.5329522f * white;
	p[5] = -0.7616f * p[5] - 0.0168980f * white;
	float sum = p[0] + p[1] + p[2] + p[3] + p[4] + p[5] + p[6] + 0.5362f * white;
	p[6] = 0.115926f * white;
	return sum * 0.018f;
}

void noise_pcm_render(noise_pcm_t *noise, int16_t *out, size_t frames) {
	for (size_t i = 0; i < frames; i++) {
		float white = white_sample(noise);
		float sample = white * 0.055f;
		if (noise->colour == NOISE_PINK) {
			sample = pink_sample(noise->pink, white);
		} else if (noise->colour == NOISE_BROWN) {
			// A leaky integrator gives a 6 dB/octave fall, rolling off
			// below the audible range instead of wandering away from zero.
			noise->brown = 0.9975f * noise->brown + 0.0039f * white;
			sample = noise->brown;
		}
		// Leave at least 18 dBFS of peak headroom at any volume setting.
		if (sample > 0.125f) {
			sample = 0.125f;
		} else if (sample < -0.125f) {
			sample = -0.125f;
		}
		if (noise->fade < FADE_FRAMES) {
			sample *= (float)noise->fade++ / FADE_FRAMES;
		}
		int16_t pcm = (int16_t)(sample * 32768.0f);
		*out++ = pcm;
		*out++ = pcm;
	}
}
