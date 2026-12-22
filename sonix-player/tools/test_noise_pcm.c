// Run from sonix-player/:
// cc -std=c11 -O2 -Wall -Wextra -Werror -I. tools/test_noise_pcm.c src/system/audio/noise_pcm.c -lm -o /tmp/test_noise_pcm
// /tmp/test_noise_pcm white && /tmp/test_noise_pcm pink && /tmp/test_noise_pcm brown
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "src/system/audio/noise_pcm.h"

#define FRAMES 2048
#define BLOCKS 64

// Compare mean spectral power at FFT bins around 400 Hz and 1600 Hz: two
// octaves apart, so the expected differences are 0, 6 and 12 dB.
static double power(const int16_t *pcm, int bin) {
	double re = 0.0, im = 0.0;
	for (int i = 0; i < FRAMES; i++) {
		double window = 0.5 - 0.5 * cos(6.283185307179586 * i / FRAMES);
		double phase = 6.283185307179586 * bin * i / FRAMES;
		re += window * pcm[2 * i] * cos(phase);
		im += window * pcm[2 * i] * sin(phase);
	}
	return re * re + im * im;
}

static void check_noise(noise_colour_t colour, double expected_db) {
	noise_pcm_t noise;
	int16_t pcm[FRAMES * 2], last[FRAMES * 2];
	double low = 0.0, high = 0.0, squared = 0.0;
	noise_pcm_init(&noise, colour, 42);
	noise_pcm_render(&noise, last, FRAMES);
	assert(last[0] == 0 && last[1] == 0);
	for (int block = 0; block < BLOCKS; block++) {
		noise_pcm_render(&noise, pcm, FRAMES);
		assert(memcmp(pcm, last, sizeof(pcm)) != 0);
		memcpy(last, pcm, sizeof(pcm));
		for (int i = 0; i < FRAMES; i++) {
			int sample = pcm[2 * i];
			assert(sample == pcm[2 * i + 1]);
			assert(sample >= -4096 && sample <= 4096);
			squared += (double)sample * sample;
		}
		for (int bin = 15; bin <= 22; bin++) {
			low += power(pcm, bin);
			high += power(pcm, 4 * bin);
		}
	}
	double rms = sqrt(squared / (FRAMES * BLOCKS)) / 32768.0;
	double tilt_db = 10.0 * log10(low / high);
	printf("RMS %.4f, tilt %.2f dB over two octaves\n", rms, tilt_db);
	assert(rms >= 0.025 && rms <= 0.040);
	assert(fabs(tilt_db - expected_db) < 1.25);
}

int main(int argc, char **argv) {
	if (argc != 2) {
		return 2;
	}
	if (strcmp(argv[1], "white") == 0) {
		check_noise(NOISE_WHITE, 0.0);
	} else if (strcmp(argv[1], "pink") == 0) {
		check_noise(NOISE_PINK, 6.0);
	} else if (strcmp(argv[1], "brown") == 0) {
		check_noise(NOISE_BROWN, 12.0);
	} else {
		return 2;
	}
	return 0;
}
