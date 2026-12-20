#include "noise_playback.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

#include "src/system/audio/audio.h"
#include "src/system/audio/swvolume.h"
#include "src/system/audio/usbdac.h"
#include "src/system/bluetooth/btreceiver.h"
#include "src/system/core/utils.h"
#include "src/system/net/wifitransfer.h"
#include "src/system/remote/airplay.h"
#include "src/system/streaming/radio.h"

#define CHUNK_MS 10
#define CHUNK (NOISE_PCM_RATE * CHUNK_MS / 1000)
#define BUFFER_MS 80

static atomic_int status = NOISE_IDLE;
// The GUI thread alone starts and joins the worker. The chosen colour is fixed
// until that worker exits; status is the only state shared while it runs.
static pthread_t worker;
static bool joinable;
static noise_colour_t selected_colour;

static uint64_t now_us(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static bool output_busy(void) {
	if (audio_get_status() == AUDIO_STATUS_PLAYING || radio_is_playing() || radio_is_connecting() || btreceiver_is_streaming() || usbdac_is_active()) {
		return true;
	}
	if (airplay_running()) {
		airplay_state_t airplay;
		airplay_get_state(&airplay);
		return airplay.playing;
	}
	return false;
}

static void finish(noise_status_t result) {
	// A stop requested during an open or failed write isn't an error to show.
	int expected = NOISE_ACTIVE;
	if (!atomic_compare_exchange_strong(&status, &expected, result)) {
		atomic_store(&status, NOISE_IDLE);
	}
}

static void *play_noise(void *unused) {
	(void)unused;
	if (output_busy()) {
		finish(NOISE_OUTPUT_BUSY);
		return NULL;
	}
	if (noise_playback_status() != NOISE_ACTIVE) {
		finish(NOISE_IDLE);
		return NULL;
	}
	if (!audio_external_begin_yielding(NOISE_PCM_RATE, 2, 16, BUFFER_MS)) {
		fprintf(stderr, "noise: could not open audio output\n");
		finish(NOISE_OUTPUT_ERROR);
		return NULL;
	}
	thread_be_realtime("noise", 10);

	noise_pcm_t noise;
	int16_t pcm[CHUNK * 2];
	uint64_t deadline = now_us();
	noise_pcm_init(&noise, selected_colour, (uint32_t)deadline);
	noise_status_t result = NOISE_IDLE;
	while (noise_playback_status() == NOISE_ACTIVE && !audio_external_wanted()) {
		noise_pcm_render(&noise, pcm, CHUNK);
		swvolume_apply_s16(pcm, CHUNK * 2);
		uint64_t before = now_us();
		if (audio_external_write(pcm, CHUNK) != CHUNK) {
			if (!audio_external_wanted() && noise_playback_status() == NOISE_ACTIVE) {
				fprintf(stderr, "noise: could not write audio\n");
				result = NOISE_OUTPUT_ERROR;
			}
			break;
		}
		// ALSA normally paces the generator. Cap the lead if it doesn't
		// (for example, when running with an ALSA null output).
		uint64_t after = now_us();
		deadline += CHUNK_MS * 1000u;
		uint64_t limit = after + BUFFER_MS * 1000u;
		if (after - before >= 1000) {
			deadline = limit;
		} else if (deadline > limit) {
			usleep((useconds_t)(deadline - limit));
		}
	}
	audio_external_end();
	finish(result);
	return NULL;
}

void noise_playback_start(noise_colour_t colour) {
	noise_status_t current = noise_playback_status();
	if (current == NOISE_ACTIVE || current == NOISE_STOPPING) {
		return;
	}
	if (joinable) {
		pthread_join(worker, NULL);
		joinable = false;
	}
	if (wifitransfer_running()) {
		atomic_store(&status, NOISE_OUTPUT_BUSY);
		return;
	}
	selected_colour = colour;
	atomic_store(&status, NOISE_ACTIVE);
	int err = pthread_create(&worker, NULL, play_noise, NULL);
	if (err != 0) {
		fprintf(stderr, "noise: could not start playback thread (%d)\n", err);
		atomic_store(&status, NOISE_OUTPUT_ERROR);
		return;
	}
	joinable = true;
}

void noise_playback_stop(void) {
	int expected = NOISE_ACTIVE;
	atomic_compare_exchange_strong(&status, &expected, NOISE_STOPPING);
}

noise_status_t noise_playback_status(void) { return atomic_load(&status); }
