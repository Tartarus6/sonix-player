#ifndef NOISE_PLAYBACK_H
#define NOISE_PLAYBACK_H

#include "noise_pcm.h"

typedef enum {
	NOISE_IDLE,
	NOISE_ACTIVE,
	NOISE_STOPPING,
	NOISE_OUTPUT_BUSY,
	NOISE_OUTPUT_ERROR,
} noise_status_t;

// Called on the GUI thread. Start and stop do not wait for the PCM.
void noise_playback_start(noise_colour_t colour);
void noise_playback_stop(void);
noise_status_t noise_playback_status(void);

#endif
