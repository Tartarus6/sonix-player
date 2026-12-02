#ifndef MOD_DECODE_H
#define MOD_DECODE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Tracker modules: .mod, .xm, .s3m, .it, .mptm and the Amiga and PC formats
// around them (OctaMED, Oktalyzer, DigiBooster, Future Composer, 669, MTM, ULT,
// MO3 and more). The player is libopenmpt, the replay engine of OpenMPT,
// compiled statically into the binary like WavPack.
//
// A module is a program rather than a recording, and most of them end by
// jumping back to an earlier pattern, which would play forever. This decoder
// plays the song a set number of times -- once unless the OpenMPT settings say
// otherwise -- and stops, so a module has a length like any other track, the
// progress bar means something and the queue moves on. A second time round
// starts where the module's own loop starts, not necessarily at its top, and
// the length counts that.
//
// What comes out is synthesised here: 44.1 kHz stereo, 16 bit. The track is
// exactly as long as moddec_total_frames() says -- if the replay ends a little
// earlier it is padded with silence -- because the playback loop takes a track
// that stops well short of its length for a broken download.

typedef struct moddec moddec_t;

// True for a file name libopenmpt is asked to play: one of the extensions the
// library itself lists, or the Amiga habit of a "mod." prefix ("mod.intro").
bool moddec_handles_name(const char *name);

// NULL when libopenmpt does not recognise or cannot load the file; the reason
// goes to the log.
moddec_t *moddec_open(const char *filepath);
void moddec_close(moddec_t *m);

int moddec_channels(const moddec_t *m);
int moddec_sample_rate(const moddec_t *m);
uint64_t moddec_total_frames(const moddec_t *m);

// The format as libopenmpt identifies it from the contents, for the format
// line: "Impulse Tracker 2.14", "FastTracker 2 v1.04", "ProTracker MOD
// (M.K.)", "OpenMPT MPTM". The short name ("IT") when there is no long one.
const char *moddec_codec_name(const moddec_t *m);

// Interleaved stereo frames. Fewer than asked only at the end of the track.
uint64_t moddec_read_s16(moddec_t *m, uint64_t frames, short *out);

// To the frame: libopenmpt is moved to the start of the row holding `frame`,
// and what lies between that row and the frame is rendered and dropped. The
// notes already sounding there are picked up where they would be; their
// effects (vibrato, envelopes) are as libopenmpt reconstructs them, which is
// close to a straight play-through but not always identical to the sample.
bool moddec_seek(moddec_t *m, uint64_t frame);

// The title and the artist stored in the module, for the library. The module
// is opened without its samples and patterns, which is quick even for a large
// one. Fields the module does not fill are left empty. False when libopenmpt
// does not take the file.
bool moddec_tags(const char *filepath, char *title, size_t title_size, char *artist, size_t artist_size);

// The program the module was last saved with, as far as libopenmpt can tell
// ("Schism Tracker 2012-01-05", "OpenMPT 1.31.07.00", "Generic ProTracker or
// compatible"). Read the same quick way. False when there is no telling.
bool moddec_tracker(const char *filepath, char *out, size_t size);

// ---------------------------------------------------------------------------
// Settings (Music > OpenMPT)
//
// Saved in the config file under [openmpt]. Read once at start by
// moddec_settings_load(), after config_init(). The setters are for the
// interface thread; the decoder picks a change up on its next read, so the
// separation, the Amiga resampler, the ramping and the gain change under a
// module that is playing. The repeat count decides a track's length and so
// applies from the next track opened.
// ---------------------------------------------------------------------------

typedef enum {
	MODDEC_AMIGA_OFF,		 // the module's samples through the normal interpolation
	MODDEC_AMIGA_AUTO,		 // Paula emulation, the model chosen by libopenmpt
	MODDEC_AMIGA_A500,		 // Paula with the A500's output filter
	MODDEC_AMIGA_A1200,		 // and with the A1200's
	MODDEC_AMIGA_UNFILTERED, // Paula without a model's filter
} moddec_amiga_t;

// Off by default. The emulation follows every step of every sample as Paula
// would, and on this processor that costs ten to forty times the ordinary
// mixing of the same module: a busy 4-channel MOD takes most of the core
// with it, and leaves the interface what is left.
#define MODDEC_AMIGA_DEFAULT MODDEC_AMIGA_OFF

#define MODDEC_SEPARATION_MAX 200 // percent; 0 is both channels as one
#define MODDEC_SEPARATION_STEP 10
#define MODDEC_REPEAT_MAX 4		 // times through the song
#define MODDEC_GAIN_MIN_DB (-12) // the master gain, in whole decibels
#define MODDEC_GAIN_MAX_DB 12

void moddec_settings_load(void);

int moddec_get_separation(void); // 0..200, percent
void moddec_set_separation(int percent);
moddec_amiga_t moddec_get_amiga(void);
void moddec_set_amiga(moddec_amiga_t mode);
int moddec_get_repeat(void); // 1..MODDEC_REPEAT_MAX
void moddec_set_repeat(int times);
bool moddec_get_ramping(void);
void moddec_set_ramping(bool on);
int moddec_get_gain_db(void);
void moddec_set_gain_db(int db);
bool moddec_get_pattern_view(void); // patterns on the player instead of the cover
void moddec_set_pattern_view(bool on);

// How samples are interpolated when the Amiga resampler does not apply: the
// length of the filter, 1 (none), 2 (linear), 4 (cubic) or 8 (windowed sinc,
// libopenmpt's own default). On this processor the sinc costs about a third
// more than cubic and three fifths more than linear on a busy module, so the
// default here is linear.
#define MODDEC_INTERPOLATION_DEFAULT 2
int moddec_get_interpolation(void);
void moddec_set_interpolation(int taps);

// How the meters of the pattern view move, in milliseconds (vumeter.h): the
// rise to a new level, and the fall from full scale to nothing.
int moddec_get_vu_attack(void);
void moddec_set_vu_attack(int ms);
int moddec_get_vu_decay(void);
void moddec_set_vu_decay(int ms);

// ---------------------------------------------------------------------------
// What the player shows instead of the cover
//
// The decoder runs ahead of what is heard, on the audio thread. As it renders
// it notes where the song is -- order, pattern, row and how loud each channel
// is -- against the frame, a few seconds of it, and the interface asks for the
// note that matches the second it is showing. The module itself is only
// touched under the decoder's lock, so asking is safe from any thread.
//
// A decoder can be asked about once it has been read from, and until it is
// closed; asked about anything else, these answer false and fill nothing. Two
// can be up at once, the one playing and the next one opened for a gapless
// change, which is why they are asked for by path.
// ---------------------------------------------------------------------------

#define MODDEC_VIS_CHANNELS 64 // the channels a level is kept for

typedef struct {
	int channels; // in the module
	int order, orders;
	int pattern, row, rows;			 // rows: in that pattern
	uint8_t vu[MODDEC_VIS_CHANNELS]; // 0..255, per channel
} moddec_vis_t;

// One cell of a pattern, as text: the note ("C-5", "===", "..."), the
// instrument ("01", ".."), the volume column ("v64", ".."), the effect and
// its parameter ("A0F", "...").
typedef struct {
	char note[4];
	char instrument[4];
	char volume[4];
	char effect[4];
} moddec_vis_cell_t;

bool moddec_vis_state(const char *filepath, double seconds, moddec_vis_t *out);

// The cells of `pattern` for channels first .. first + count - 1, row by row:
// cells[row * count + channel - first], for at most max_rows rows. Returns the
// rows filled, 0 when the decoder is not up or the pattern does not exist.
int moddec_vis_pattern(const char *filepath, int pattern, int first, int count, moddec_vis_cell_t *cells, int max_rows);

#endif /* MOD_DECODE_H */
