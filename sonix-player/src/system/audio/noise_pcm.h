#ifndef NOISE_PCM_H
#define NOISE_PCM_H

#include <stddef.h>
#include <stdint.h>

#define NOISE_PCM_RATE 44100

typedef enum { NOISE_WHITE, NOISE_PINK, NOISE_BROWN } noise_colour_t;

typedef struct {
	noise_colour_t colour;
	uint32_t random;
	unsigned fade;
	float pink[7];
	float brown;
} noise_pcm_t;

void noise_pcm_init(noise_pcm_t *noise, noise_colour_t colour, uint32_t seed);
// Renders 44.1 kHz signed 16-bit stereo, with the same signal in each channel.
void noise_pcm_render(noise_pcm_t *noise, int16_t *out, size_t frames);

#endif
