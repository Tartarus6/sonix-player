#ifndef MIDIFX_H
#define MIDIFX_H

#include <stdbool.h>

// The two effects a General MIDI synthesiser is expected to have and
// TinySoundFont does not: reverb and chorus. Every voice sends part of itself
// to each -- how much is the channel's CC91 (reverb) and CC93 (chorus) plus
// what the SoundFont's instrument asks for -- into two mono buffers, and these
// turn those buffers into stereo that is added to the dry mix.
//
// The reverb is the Freeverb design (Jezar at Dreampoint, public domain): eight
// parallel comb filters with a damped feedback and four allpasses in series,
// per side, the right side's delays a little longer than the left's for width.
// The chorus is three taps into one delay line, each swept by its own phase of
// a slow sine, the outer two to the left and right and the middle one to both.
//
// Both are written for 44.1 kHz, plain float, and cheap enough to run beside
// the synthesiser on one core: a few hundred thousand multiply-adds a second.

typedef struct midifx midifx_t;

midifx_t *midifx_create(void);
void midifx_destroy(midifx_t *fx);

// Silence in every delay line, as after a seek: the tail of what played before
// it does not belong after it.
void midifx_clear(midifx_t *fx);

// Adds the effects of `frames` frames of the two sends into `stereo`
// (interleaved). A level of 0 leaves that effect out, and its delay lines are
// cleared so that it starts clean when it is turned up again. Levels are 0..1.
void midifx_process(midifx_t *fx, const float *reverb_in, const float *chorus_in, float *stereo, int frames, float reverb_level, float chorus_level);

#endif /* MIDIFX_H */
