#include "midifx.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

// ---------------------------------------------------------------------------
// reverb
//
// Freeverb's tuning, in samples at 44.1 kHz. The right side runs 23 samples
// longer on every line, which is what makes the tail wide instead of a mono
// wash in the middle.
//
// It runs at half the rate: the send is averaged in pairs of samples, the
// lines are half as long (the same times), and what comes out is
// interpolated back up. A reverb's tail is damped above a few kHz anyway --
// that is what the damping is for -- so nothing it would have had above 11
// kHz is missed, and it costs half as much.
// ---------------------------------------------------------------------------

#define COMBS 8
#define ALLPASSES 4
#define STEREO_SPREAD 23

static const int COMB_TUNING[COMBS] = {1116, 1188, 1277, 1356, 1422, 1491, 1557, 1617};
static const int ALLPASS_TUNING[ALLPASSES] = {556, 441, 341, 225};

#define REVERB_INPUT_GAIN 0.015f // Freeverb's fixed gain: eight combs add up
#define REVERB_FEEDBACK 0.84f	 // room size 0.5: a mid-sized hall
#define REVERB_DAMP 0.2f		 // damping 0.5: the highs die first, as in a room
#define REVERB_WET 2.0f			 // a send of 100% at level 100%
#define ALLPASS_FEEDBACK 0.5f
#define REVERB_BLOCK 256 // half-rate samples worked on at a time

// After this long with nothing sent to it the tail is hundreds of dB down:
// the reverb stops running until something is sent again.
#define REVERB_IDLE_FRAMES (5 * 44100)

typedef struct {
	float *buf;
	int size, at;
	float store; // the low-passed feedback
} comb_t;

typedef struct {
	float *buf;
	int size, at;
} allpass_t;

// A reverb's tail decays towards zero forever, and on a processor without
// hardware support for denormals the last stretch of it -- numbers too small
// to be stored normally -- costs a trap per operation: the tail of a quiet
// song would load the CPU more than the song. Rather than test every value,
// a constant far below hearing (-300 dB) is added to what goes in. Combs and
// allpasses pass it, so nothing inside ever decays below it.
#define ANTI_DENORMAL 1e-15f

// One comb over a whole block, its state in registers for the length of it,
// adding into `out`.
static void comb_block(comb_t *c, const float *in, float *out, int frames) {
	float *buf = c->buf, store = c->store;
	int at = c->at, size = c->size;
	for (int n = 0; n < frames; n++) {
		float delayed = buf[at];
		store = delayed * (1.0f - REVERB_DAMP) + store * REVERB_DAMP;
		buf[at] = in[n] + store * REVERB_FEEDBACK;
		if (++at >= size) {
			at = 0;
		}
		out[n] += delayed;
	}
	c->store = store;
	c->at = at;
}

// One allpass over a whole block, in place.
static void allpass_block(allpass_t *a, float *io, int frames) {
	float *buf = a->buf;
	int at = a->at, size = a->size;
	for (int n = 0; n < frames; n++) {
		float delayed = buf[at];
		buf[at] = io[n] + delayed * ALLPASS_FEEDBACK;
		if (++at >= size) {
			at = 0;
		}
		io[n] = delayed - io[n];
	}
	a->at = at;
}

// ---------------------------------------------------------------------------
// chorus
// ---------------------------------------------------------------------------

#define CHORUS_LINE 2048			// samples, a power of two: 46 ms
#define CHORUS_BASE (15.0f * 44.1f) // the middle of the sweep, 15 ms
#define CHORUS_DEPTH (4.0f * 44.1f) // how far either way, 4 ms
#define CHORUS_RATE 0.35f			// sweeps a second
#define CHORUS_TAPS 3
#define CHORUS_WET 1.0f
#define CHORUS_STEP 8 // samples the taps stay put between two looks at the sweep
#define SINE_SIZE 1024

static float sine[SINE_SIZE];
static bool sine_ready;

// ---------------------------------------------------------------------------

struct midifx {
	comb_t comb[2][COMBS];
	allpass_t allpass[2][ALLPASSES];
	bool reverb_on;
	int reverb_idle;   // frames in a row with nothing sent
	bool half_pending; // the first of a pair is in `half_carry`
	float half_carry;
	float y_last[2], y_before[2]; // the last two half-rate outputs, each side

	float chorus_line[CHORUS_LINE];
	int chorus_at;
	float chorus_phase; // 0..1 of the sweep
	bool chorus_on;
	int chorus_idle; // frames in a row with nothing sent

	float *memory; // every reverb line, in one block
};

static int comb_size(int i, int side) { return (COMB_TUNING[i] + side * STEREO_SPREAD) / 2; }
static int allpass_size(int i, int side) { return (ALLPASS_TUNING[i] + side * STEREO_SPREAD) / 2; }

midifx_t *midifx_create(void) {
	if (!sine_ready) {
		for (int i = 0; i < SINE_SIZE; i++) {
			sine[i] = sinf(2.0f * (float)M_PI * (float)i / (float)SINE_SIZE);
		}
		sine_ready = true;
	}

	midifx_t *fx = calloc(1, sizeof(*fx));
	if (!fx) {
		return NULL;
	}
	size_t total = 0;
	for (int side = 0; side < 2; side++) {
		for (int i = 0; i < COMBS; i++) {
			total += (size_t)comb_size(i, side);
		}
		for (int i = 0; i < ALLPASSES; i++) {
			total += (size_t)allpass_size(i, side);
		}
	}
	fx->memory = calloc(total, sizeof(float));
	if (!fx->memory) {
		free(fx);
		return NULL;
	}
	float *p = fx->memory;
	for (int side = 0; side < 2; side++) {
		for (int i = 0; i < COMBS; i++) {
			fx->comb[side][i].buf = p;
			fx->comb[side][i].size = comb_size(i, side);
			p += fx->comb[side][i].size;
		}
		for (int i = 0; i < ALLPASSES; i++) {
			fx->allpass[side][i].buf = p;
			fx->allpass[side][i].size = allpass_size(i, side);
			p += fx->allpass[side][i].size;
		}
	}
	return fx;
}

void midifx_destroy(midifx_t *fx) {
	if (!fx) {
		return;
	}
	free(fx->memory);
	free(fx);
}

static void reverb_clear(midifx_t *fx) {
	for (int side = 0; side < 2; side++) {
		for (int i = 0; i < COMBS; i++) {
			comb_t *c = &fx->comb[side][i];
			memset(c->buf, 0, (size_t)c->size * sizeof(float));
			c->at = 0;
			c->store = 0.0f;
		}
		for (int i = 0; i < ALLPASSES; i++) {
			allpass_t *a = &fx->allpass[side][i];
			memset(a->buf, 0, (size_t)a->size * sizeof(float));
			a->at = 0;
		}
		fx->y_last[side] = fx->y_before[side] = 0.0f;
	}
	fx->half_pending = false;
	fx->half_carry = 0.0f;
	fx->reverb_idle = 0;
}

static void chorus_clear(midifx_t *fx) {
	memset(fx->chorus_line, 0, sizeof(fx->chorus_line));
	fx->chorus_at = 0;
	fx->chorus_idle = 0;
}

void midifx_clear(midifx_t *fx) {
	if (!fx) {
		return;
	}
	reverb_clear(fx);
	chorus_clear(fx);
}

static bool silent(const float *in, int frames) {
	for (int n = 0; n < frames; n++) {
		if (in[n] != 0.0f) {
			return false;
		}
	}
	return true;
}

// Comb by comb and allpass by allpass over the block, rather than every line
// for every sample: each line's position and state stay in registers.
static void reverb_run(midifx_t *fx, const float *in, float *stereo, int frames, float level) {
	float wet = level * REVERB_WET;
	float half[REVERB_BLOCK], side_out[REVERB_BLOCK];
	int from = 0;
	while (from < frames) {
		// Up to 2 * REVERB_BLOCK input frames into pairs, averaged. A frame
		// left over at the end waits for its partner in the next call.
		bool pending_at_start = fx->half_pending;
		int take = frames - from;
		int limit = 2 * REVERB_BLOCK - (pending_at_start ? 1 : 0);
		if (take > limit) {
			take = limit;
		}
		int m = 0;
		bool pending = pending_at_start;
		float carry = fx->half_carry;
		for (int k = 0; k < take; k++) {
			float x = in[from + k];
			if (pending) {
				half[m++] = (carry + x) * (0.5f * REVERB_INPUT_GAIN) + ANTI_DENORMAL;
				pending = false;
			} else {
				carry = x;
				pending = true;
			}
		}
		fx->half_pending = pending;
		fx->half_carry = carry;

		for (int side = 0; side < 2; side++) {
			memset(side_out, 0, sizeof(float) * (size_t)m);
			for (int i = 0; i < COMBS; i++) {
				comb_block(&fx->comb[side][i], half, side_out, m);
			}
			for (int i = 0; i < ALLPASSES; i++) {
				allpass_block(&fx->allpass[side][i], side_out, m);
			}

			// Back up to the full rate, a sample and a half late: the first
			// frame of a pair halfway between the two outputs before it, the
			// second on the last of them.
			float y_last = fx->y_last[side], y_before = fx->y_before[side];
			bool p = pending_at_start;
			int j = 0;
			float *o = stereo + 2 * from + side;
			for (int k = 0; k < take; k++) {
				float v;
				if (!p) {
					v = (y_before + y_last) * 0.5f;
					p = true;
				} else {
					v = y_last;
					y_before = y_last;
					y_last = side_out[j++];
					p = false;
				}
				o[2 * k] += v * wet;
			}
			fx->y_last[side] = y_last;
			fx->y_before[side] = y_before;
		}
		from += take;
	}
}

// The line read `delay` samples back, between two samples where it falls
// between them.
static inline float chorus_tap(const midifx_t *fx, int at, float delay) {
	float pos = (float)at - delay;
	if (pos < 0.0f) {
		pos += (float)CHORUS_LINE; // the delay is never longer than the line
	}
	int i = (int)pos;
	float frac = pos - (float)i;
	float a = fx->chorus_line[i & (CHORUS_LINE - 1)];
	float b = fx->chorus_line[(i + 1) & (CHORUS_LINE - 1)];
	return a + (b - a) * frac;
}

static void chorus_run(midifx_t *fx, const float *in, float *stereo, int frames, float level) {
	float wet = level * CHORUS_WET;
	float step = CHORUS_RATE / 44100.0f;
	int n = 0;
	while (n < frames) {
		// Where the three taps are for the next CHORUS_STEP samples: the
		// sweep moves a few hundredths of a sample in that time.
		float delay[CHORUS_TAPS];
		for (int t = 0; t < CHORUS_TAPS; t++) {
			float phase = fx->chorus_phase + (float)t / (float)CHORUS_TAPS;
			if (phase >= 1.0f) {
				phase -= 1.0f;
			}
			delay[t] = CHORUS_BASE + CHORUS_DEPTH * sine[(int)(phase * (float)SINE_SIZE) & (SINE_SIZE - 1)];
		}
		int end = n + CHORUS_STEP < frames ? n + CHORUS_STEP : frames;
		for (; n < end; n++) {
			int at = fx->chorus_at;
			fx->chorus_line[at] = in[n];
			float t0 = chorus_tap(fx, at, delay[0]), t1 = chorus_tap(fx, at, delay[1]), t2 = chorus_tap(fx, at, delay[2]);
			stereo[2 * n] += (t0 + 0.5f * t1) * wet;
			stereo[2 * n + 1] += (t2 + 0.5f * t1) * wet;
			fx->chorus_at = (at + 1) & (CHORUS_LINE - 1);
			fx->chorus_phase += step;
		}
		if (fx->chorus_phase >= 1.0f) {
			fx->chorus_phase -= 1.0f;
		}
	}
}

void midifx_process(midifx_t *fx, const float *reverb_in, const float *chorus_in, float *stereo, int frames, float reverb_level, float chorus_level) {
	if (!fx || frames <= 0) {
		return;
	}
	if (reverb_level > 0.0f && reverb_in) {
		// Nothing sent for long enough: the tail has died, nothing to run.
		if (silent(reverb_in, frames)) {
			fx->reverb_idle = fx->reverb_idle > REVERB_IDLE_FRAMES ? fx->reverb_idle : fx->reverb_idle + frames;
		} else {
			fx->reverb_idle = 0;
		}
		if (fx->reverb_idle <= REVERB_IDLE_FRAMES) {
			reverb_run(fx, reverb_in, stereo, frames, reverb_level);
		}
		fx->reverb_on = true;
	} else if (fx->reverb_on) {
		reverb_clear(fx);
		fx->reverb_on = false;
	}
	if (chorus_level > 0.0f && chorus_in) {
		// The chorus only delays: once the line has gone a whole length with
		// nothing in it, it has nothing to give.
		if (silent(chorus_in, frames)) {
			fx->chorus_idle = fx->chorus_idle > CHORUS_LINE ? fx->chorus_idle : fx->chorus_idle + frames;
		} else {
			fx->chorus_idle = 0;
		}
		if (fx->chorus_idle <= CHORUS_LINE) {
			chorus_run(fx, chorus_in, stereo, frames, chorus_level);
		}
		fx->chorus_on = true;
	} else if (fx->chorus_on) {
		chorus_clear(fx);
		fx->chorus_on = false;
	}
}
