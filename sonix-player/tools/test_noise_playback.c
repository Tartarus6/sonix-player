// Linux integration test: link against the host player objects with main
// renamed. Only ALSA's null PCM is used; nothing comes out of the speakers.
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "src/system/audio/audio.h"
#include "src/system/audio/noise_playback.h"

static void *try_other_writer(void *unused) {
	(void)unused;
	assert(!audio_external_begin_latency(44100, 2, 16, 80));
	int16_t pcm[32] = {0};
	assert(audio_external_write(pcm, 16) == 0);
	audio_external_end(); // can't close a PCM we did not claim
	return NULL;
}

static void check_exclusive_output(void) {
	assert(audio_external_begin_latency(44100, 2, 32, 80));
	pthread_t other;
	assert(pthread_create(&other, NULL, try_other_writer, NULL) == 0);
	assert(pthread_join(other, NULL) == 0);
	int32_t pcm[32] = {0};
	assert(audio_external_write(pcm, 16) == 16);
	audio_external_end();
}

static void wait_until_idle(void) {
	for (int tries = 0; tries < 100 && noise_playback_status() != NOISE_IDLE; tries++) {
		usleep(10000);
	}
	assert(noise_playback_status() == NOISE_IDLE);
}

static void check_handoff(void) {
	noise_playback_start(NOISE_PINK);
	usleep(200000); // noise has opened and primed the null PCM
	assert(noise_playback_status() == NOISE_ACTIVE);
	assert(audio_external_begin_latency(48000, 2, 32, 80));
	wait_until_idle();
	int32_t pcm[32] = {0};
	assert(audio_external_write(pcm, 16) == 16);
	audio_external_end();
}

static void check_local_track(void) {
	char path[] = "/tmp/sonix-noise-XXXXXX.wav";
	int fd = mkstemps(path, 4);
	assert(fd >= 0);
	FILE *file = fdopen(fd, "wb");
	assert(file);
	// 4096 silent frames, 16-bit stereo PCM at 44.1 kHz.
	const unsigned char header[] = {
		'R', 'I', 'F', 'F', 0x24, 0x40, 0, 0, 'W', 'A', 'V', 'E', 'f', 'm', 't', ' ', 16, 0, 0, 0, 1, 0, 2, 0, 0x44, 0xac, 0, 0, 0x10, 0xb1, 2, 0, 4, 0, 16, 0, 'd', 'a', 't', 'a', 0, 0x40, 0, 0,
	};
	const unsigned char frames[16384] = {0};
	assert(fwrite(header, sizeof(header), 1, file) == 1);
	assert(fwrite(frames, sizeof(frames), 1, file) == 1);
	assert(fclose(file) == 0);

	noise_playback_start(NOISE_BROWN);
	usleep(200000);
	assert(noise_playback_status() == NOISE_ACTIVE);
	assert(audio_play(path) == 0);
	wait_until_idle();
	bool completed = false;
	for (int i = 0; i < 100 && !(completed = audio_take_completion()); i++) {
		usleep(10000);
	}
	unlink(path);
	assert(completed);
}

int main(void) {
	assert(audio_init() == 0);
	audio_set_output_device("null");
	check_exclusive_output();
	check_handoff();
	for (int colour = NOISE_WHITE; colour <= NOISE_BROWN; colour++) {
		noise_playback_start((noise_colour_t)colour);
		usleep(200000);
		assert(noise_playback_status() == NOISE_ACTIVE);
		noise_playback_stop();
		wait_until_idle();
	}
	check_local_track();
	puts("Noise starts, stops and hands off the output without sharing it.");
	return 0;
}
