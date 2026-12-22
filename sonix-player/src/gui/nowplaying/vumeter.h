#ifndef VUMETER_H
#define VUMETER_H

#include <math.h>
#include <stdint.h>

// How the LED meters of the pattern view (patternview.h) and the channel view
// (midiview.h) move: how fast they rise to a new level (attack), how fast they
// fall back (decay), and the peak LED that is held a moment and then follows.
//
// In milliseconds, not in ticks of the timer that drives the views: a tick
// that comes late -- the interface busy -- moves the meters by as much more,
// so they fall at the speed set whatever the frame rate.
//
// The choices offered in the settings, and the defaults: an instant rise and
// a fall to nothing in about 0.9 s.

// clang-format off
#define VUMETER_ATTACK_CHOICES {0, 20, 50, 100, 200, 300}
// clang-format on
#define VUMETER_ATTACK_COUNT 6
#define VUMETER_ATTACK_DEFAULT 0

// clang-format off
#define VUMETER_DECAY_CHOICES {150, 300, 500, 700, 900, 1200, 1600, 2000, 3000}
// clang-format on
#define VUMETER_DECAY_COUNT 9
#define VUMETER_DECAY_DEFAULT 900

#define VUMETER_PEAK_HOLD_MS 700 // the peak LED stays lit this long
#define VUMETER_PEAK_FALL 1.6f	 // then falls the whole scale in this many decays

// The choice nearest `ms` among `choices`: what a value from the config, or
// from an older version of it, is taken as.
static inline int vumeter_nearest(int ms, const int *choices, int count) {
	int best = choices[0];
	for (int i = 1; i < count; i++) {
		int d = choices[i] - ms, bd = best - ms;
		if ((d < 0 ? -d : d) < (bd < 0 ? -bd : bd)) {
			best = choices[i];
		}
	}
	return best;
}

// One step of one meter: `*level` towards `target` over `dt` milliseconds,
// both 0..1, and the held peak after it. `*peak_ms` is how long the peak has
// been held.
static inline void vumeter_step(float *level, float *peak, uint32_t *peak_ms, float target, uint32_t dt, int attack_ms, int decay_ms) {
	if (dt > 500) {
		dt = 500; // back from a pause or a stall: no leap
	}
	if (target > *level) {
		if (attack_ms <= 0) {
			*level = target;
		} else {
			// 95% of the way in attack_ms
			*level += (target - *level) * (1.0f - expf(-3.0f * (float)dt / (float)attack_ms));
		}
	} else {
		// from full scale to 5% in decay_ms
		float fallen = *level * expf(-2.9957f * (float)dt / (float)(decay_ms > 0 ? decay_ms : 1));
		*level = fallen > target ? fallen : target;
	}

	if (*level >= *peak) {
		*peak = *level;
		*peak_ms = 0;
	} else {
		*peak_ms += dt;
		if (*peak_ms > VUMETER_PEAK_HOLD_MS) {
			*peak -= (float)dt / ((float)decay_ms * VUMETER_PEAK_FALL);
			if (*peak < *level) {
				*peak = *level;
			}
		}
	}
}

#endif /* VUMETER_H */
