#include "moddec.h"

#include "src/gui/nowplaying/vumeter.h"

#include "src/system/core/config.h"

#include <libopenmpt/libopenmpt.h>
#include <libopenmpt/libopenmpt_stream_callbacks_file.h>

#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

// The rate the modules are rendered at. A module has no rate of its own -- its
// samples are resampled to whatever the mixer is asked for -- and 44.1 kHz is
// the rate the DAC and a Bluetooth link both take without a second resampler.
#define MOD_RATE 44100
#define MOD_CHANNELS 2

// The largest module read into memory to be played. The biggest real ones,
// with long 16-bit samples, are a few tens of megabytes; past this the file is
// almost certainly something else wearing a module's extension.
#define MOD_MAX_FILE (48L * 1024 * 1024)

// What a seek renders and drops, at most per call to libopenmpt.
#define MOD_SKIP_CHUNK 1024

// The decoder renders in pieces this long and notes where the song is after
// each: 23 ms, finer than a row at any tempo anyone writes. The ring holds 512
// of them, twelve seconds, far more than the audio thread runs ahead.
#define VIS_STEP 1024
#define VIS_RING 512

typedef struct {
	uint64_t frame; // where the piece this was noted after ends
	int16_t order, pattern, row;
	uint8_t vu[MODDEC_VIS_CHANNELS];
} vis_note_t;

struct moddec {
	// Held while libopenmpt is called. The audio thread renders under it; the
	// interface reads patterns under it.
	pthread_mutex_t lock;

	openmpt_module *mod;
	char path[600];
	uint64_t total_frames;
	uint64_t position; // frames handed out so far
	bool ended;		   // libopenmpt has nothing more: silence up to total_frames

	// The song once through, and the part a repeat plays again: from the
	// module's loop start to its end. In frames.
	uint64_t pass_frames, loop_frames;
	double loop_start; // seconds into the song
	int times;		   // how many times through, fixed at open
	unsigned applied;  // the settings generation last applied
	int channels;	   // in the module

	vis_note_t *vis; // VIS_RING of them, NULL when there was no memory
	int vis_head;	 // the next to write
	int vis_count;	 // how many are filled
	bool vis_shown;	 // in the table the interface asks; guarded by vis_lock

	char codec[48];
};

// ---------------------------------------------------------------------------
// names
// ---------------------------------------------------------------------------

// The extensions libopenmpt was built to read, from the library itself, so
// the list can never fall out of step with what it plays. Read once.
static pthread_once_t extensions_once = PTHREAD_ONCE_INIT;
static char *extensions; // the library's list, ';' turned into '\0'
static size_t extensions_len;

static void load_extensions(void) {
	const char *list = openmpt_get_supported_extensions();
	if (!list) {
		return;
	}
	size_t len = strlen(list);
	extensions = malloc(len + 1);
	if (extensions) {
		memcpy(extensions, list, len + 1);
		for (size_t i = 0; i < len; i++) {
			if (extensions[i] == ';') {
				extensions[i] = '\0';
			}
		}
		extensions_len = len;
	}
	openmpt_free_string(list);
}

static bool known_extension(const char *ext) {
	// Listed by the library but not playable in this build: J2B is deflated,
	// and libopenmpt is built without an inflate (see the Makefile).
	if (strcasecmp(ext, "j2b") == 0) {
		return false;
	}
	pthread_once(&extensions_once, load_extensions);
	for (size_t at = 0; extensions && at < extensions_len; at += strlen(extensions + at) + 1) {
		if (extensions[at] && strcasecmp(ext, extensions + at) == 0) {
			return true;
		}
	}
	return false;
}

// The file name without its directory.
static const char *base_name(const char *path) {
	const char *slash = strrchr(path, '/');
	return slash ? slash + 1 : path;
}

bool moddec_handles_name(const char *name) {
	if (!name) {
		return false;
	}
	const char *base = base_name(name);
	const char *dot = strrchr(base, '.');
	if (dot && dot != base && known_extension(dot + 1)) {
		return true;
	}
	// Amiga software named modules by type first: "mod.intro", the way the
	// Aminet and most disk rips still have them. libopenmpt recognises the
	// format from the contents, so the name only has to get the file here.
	return strncasecmp(base, "mod.", 4) == 0 && base[4] != '\0';
}

// ---------------------------------------------------------------------------
// settings
//
// Plain ints: one thread writes them, the audio thread reads them, and a word
// is read and written whole on this processor. `generation` moves after the
// value it announces, so a decoder that sees the new generation sees the new
// value too.
// ---------------------------------------------------------------------------

#define CONFIG_SECTION "openmpt"

static volatile int set_separation = 100;
static volatile int set_amiga = MODDEC_AMIGA_DEFAULT;
static volatile int set_repeat = 1;
static volatile int set_ramping = 1;
static volatile int set_gain = 0;
static volatile int set_pattern_view = 1;
static volatile int set_interpolation = MODDEC_INTERPOLATION_DEFAULT;
static volatile int set_vu_attack = VUMETER_ATTACK_DEFAULT;
static volatile int set_vu_decay = VUMETER_DECAY_DEFAULT;
static volatile unsigned generation = 1;

static const int VU_ATTACK[] = VUMETER_ATTACK_CHOICES;
static const int VU_DECAY[] = VUMETER_DECAY_CHOICES;

// The filter lengths libopenmpt takes: none, linear, cubic, windowed sinc.
static int nearest_taps(long taps) { return taps <= 1 ? 1 : (taps <= 2 ? 2 : (taps <= 4 ? 4 : 8)); }

static int clamp_int(long v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : (int)v); }

static void changed(void) {
	__sync_synchronize();
	generation++;
}

void moddec_settings_load(void) {
	int sep = clamp_int(config_get_int(CONFIG_SECTION, "separation", 100), 0, MODDEC_SEPARATION_MAX);
	set_separation = sep / MODDEC_SEPARATION_STEP * MODDEC_SEPARATION_STEP;
	set_amiga = clamp_int(config_get_int(CONFIG_SECTION, "amiga", MODDEC_AMIGA_DEFAULT), MODDEC_AMIGA_OFF, MODDEC_AMIGA_UNFILTERED);
	set_repeat = clamp_int(config_get_int(CONFIG_SECTION, "repeat", 1), 1, MODDEC_REPEAT_MAX);
	set_ramping = config_get_bool(CONFIG_SECTION, "ramping", true) ? 1 : 0;
	set_gain = clamp_int(config_get_int(CONFIG_SECTION, "gain", 0), MODDEC_GAIN_MIN_DB, MODDEC_GAIN_MAX_DB);
	set_pattern_view = config_get_bool(CONFIG_SECTION, "pattern_view", true) ? 1 : 0;
	set_interpolation = nearest_taps(config_get_int(CONFIG_SECTION, "interpolation", MODDEC_INTERPOLATION_DEFAULT));
	set_vu_attack = vumeter_nearest((int)config_get_int(CONFIG_SECTION, "vu_attack", VUMETER_ATTACK_DEFAULT), VU_ATTACK, VUMETER_ATTACK_COUNT);
	set_vu_decay = vumeter_nearest((int)config_get_int(CONFIG_SECTION, "vu_decay", VUMETER_DECAY_DEFAULT), VU_DECAY, VUMETER_DECAY_COUNT);
	changed();
}

int moddec_get_separation(void) { return set_separation; }
moddec_amiga_t moddec_get_amiga(void) { return (moddec_amiga_t)set_amiga; }
int moddec_get_repeat(void) { return set_repeat; }
bool moddec_get_ramping(void) { return set_ramping != 0; }
int moddec_get_gain_db(void) { return set_gain; }
bool moddec_get_pattern_view(void) { return set_pattern_view != 0; }
int moddec_get_interpolation(void) { return set_interpolation; }
int moddec_get_vu_attack(void) { return set_vu_attack; }
int moddec_get_vu_decay(void) { return set_vu_decay; }

void moddec_set_interpolation(int taps) {
	set_interpolation = nearest_taps(taps);
	changed();
	config_set_int(CONFIG_SECTION, "interpolation", set_interpolation);
	config_save();
}

void moddec_set_vu_attack(int ms) {
	set_vu_attack = vumeter_nearest(ms, VU_ATTACK, VUMETER_ATTACK_COUNT);
	config_set_int(CONFIG_SECTION, "vu_attack", set_vu_attack);
	config_save();
}

void moddec_set_vu_decay(int ms) {
	set_vu_decay = vumeter_nearest(ms, VU_DECAY, VUMETER_DECAY_COUNT);
	config_set_int(CONFIG_SECTION, "vu_decay", set_vu_decay);
	config_save();
}

void moddec_set_separation(int percent) {
	set_separation = clamp_int(percent, 0, MODDEC_SEPARATION_MAX) / MODDEC_SEPARATION_STEP * MODDEC_SEPARATION_STEP;
	changed();
	config_set_int(CONFIG_SECTION, "separation", set_separation);
	config_save();
}

void moddec_set_amiga(moddec_amiga_t mode) {
	set_amiga = clamp_int(mode, MODDEC_AMIGA_OFF, MODDEC_AMIGA_UNFILTERED);
	changed();
	config_set_int(CONFIG_SECTION, "amiga", set_amiga);
	config_save();
}

void moddec_set_repeat(int times) {
	set_repeat = clamp_int(times, 1, MODDEC_REPEAT_MAX);
	changed();
	config_set_int(CONFIG_SECTION, "repeat", set_repeat);
	config_save();
}

void moddec_set_ramping(bool on) {
	set_ramping = on ? 1 : 0;
	changed();
	config_set_bool(CONFIG_SECTION, "ramping", on);
	config_save();
}

void moddec_set_gain_db(int db) {
	set_gain = clamp_int(db, MODDEC_GAIN_MIN_DB, MODDEC_GAIN_MAX_DB);
	changed();
	config_set_int(CONFIG_SECTION, "gain", set_gain);
	config_save();
}

void moddec_set_pattern_view(bool on) {
	set_pattern_view = on ? 1 : 0;
	config_set_bool(CONFIG_SECTION, "pattern_view", on);
	config_save();
}

// Everything but the repeat count, onto a module that may be playing. Called
// with the decoder's lock held.
static void apply_settings(moddec_t *m) {
	unsigned gen = generation;
	if (m->applied == gen) {
		return;
	}
	__sync_synchronize();
	openmpt_module_set_render_param(m->mod, OPENMPT_MODULE_RENDER_STEREOSEPARATION_PERCENT, set_separation);
	openmpt_module_set_render_param(m->mod, OPENMPT_MODULE_RENDER_MASTERGAIN_MILLIBEL, set_gain * 100);
	// -1 is libopenmpt's own amount; 0 is none at all.
	openmpt_module_set_render_param(m->mod, OPENMPT_MODULE_RENDER_VOLUMERAMPING_STRENGTH, set_ramping ? -1 : 0);
	// Without the Amiga resampler, how samples are interpolated. The longer
	// the filter, the cleaner the high notes and the more of the CPU it takes.
	openmpt_module_set_render_param(m->mod, OPENMPT_MODULE_RENDER_INTERPOLATIONFILTER_LENGTH, set_interpolation);

	static const char *const AMIGA_TYPES[] = {"auto", "auto", "a500", "a1200", "unfiltered"};
	int amiga = set_amiga;
	openmpt_module_ctl_set_boolean(m->mod, "render.resampler.emulate_amiga", amiga != MODDEC_AMIGA_OFF);
	if (amiga != MODDEC_AMIGA_OFF) {
		openmpt_module_ctl_set_text(m->mod, "render.resampler.emulate_amiga_type", AMIGA_TYPES[amiga]);
	}
	m->applied = gen;
}

// ---------------------------------------------------------------------------
// opening
// ---------------------------------------------------------------------------

// The whole file, malloc'd. NULL when it cannot be read or is implausibly
// large for a module.
static void *read_file(const char *path, size_t *size) {
	FILE *f = fopen(path, "rb");
	if (!f) {
		return NULL;
	}
	void *buf = NULL;
	long len = -1;
	if (fseek(f, 0, SEEK_END) == 0) {
		len = ftell(f);
	}
	if (len > 0 && len <= MOD_MAX_FILE && fseek(f, 0, SEEK_SET) == 0) {
		buf = malloc((size_t)len);
		if (buf && fread(buf, 1, (size_t)len, f) != (size_t)len) {
			free(buf);
			buf = NULL;
		}
	}
	fclose(f);
	*size = len > 0 ? (size_t)len : 0;
	return buf;
}

// Copies a metadata item of the module into `out`, empty when there is none.
static void copy_metadata(openmpt_module *mod, const char *key, char *out, size_t size) {
	if (!out || size == 0) {
		return;
	}
	out[0] = '\0';
	const char *value = openmpt_module_get_metadata(mod, key);
	if (value) {
		snprintf(out, size, "%s", value);
		openmpt_free_string(value);
	}
}

// Where a second time through the song starts: libopenmpt does not say, but
// it goes there itself when a song that has ended is read on. So the module is
// put at its end, told to carry on, read for one frame, and asked which row it
// is on. Then back to the start, set to stop at the end again.
static double find_loop_start(openmpt_module *mod, double duration) {
	int16_t frame[MOD_CHANNELS * 4];
	openmpt_module_ctl_set_text(mod, "play.at_end", "continue");
	openmpt_module_set_position_seconds(mod, duration);
	int guard = 0;
	while (openmpt_module_read_interleaved_stereo(mod, MOD_RATE, 4, frame) > 0 && guard++ < 4096) {
		// still before the end: read on until it says it is there
	}
	openmpt_module_read_interleaved_stereo(mod, MOD_RATE, 1, frame);
	double start = openmpt_module_get_time_at_position(mod, openmpt_module_get_current_order(mod), openmpt_module_get_current_row(mod));
	openmpt_module_ctl_set_text(mod, "play.at_end", "stop");
	openmpt_module_set_position_seconds(mod, 0.0);
	return start >= 0.0 && start < duration ? start : 0.0;
}

moddec_t *moddec_open(const char *filepath) {
	size_t size = 0;
	void *data = read_file(filepath, &size);
	if (!data) {
		fprintf(stderr, "moddec: %s cannot be read\n", filepath);
		return NULL;
	}

	// "stop": at the end of the song, nothing more -- not the short fade-out
	// libopenmpt adds by default, which would run past the length it reports.
	static const openmpt_module_initial_ctl ctls[] = {
		{"play.at_end", "stop"},
		{NULL, NULL},
	};
	int error = 0;
	const char *message = NULL;
	openmpt_module *mod = openmpt_module_create_from_memory2(data, size, openmpt_log_func_silent, NULL, openmpt_error_func_store, NULL, &error, &message, ctls);
	free(data); // libopenmpt keeps what it needs
	if (!mod) {
		fprintf(stderr, "moddec: %s does not load (libopenmpt error %d: %s)\n", filepath, error, message ? message : "no reason given");
		openmpt_free_string(message);
		return NULL;
	}
	openmpt_free_string(message);

	double seconds = openmpt_module_get_duration_seconds(mod);
	if (!(seconds > 0.0)) {
		fprintf(stderr, "moddec: %s has no length\n", filepath);
		openmpt_module_destroy(mod);
		return NULL;
	}

	moddec_t *m = calloc(1, sizeof(*m));
	if (!m) {
		openmpt_module_destroy(mod);
		return NULL;
	}
	pthread_mutex_init(&m->lock, NULL);
	m->mod = mod;
	snprintf(m->path, sizeof(m->path), "%s", filepath);
	m->channels = openmpt_module_get_num_channels(mod);
	m->pass_frames = (uint64_t)(seconds * MOD_RATE + 0.5);
	m->times = set_repeat;
	if (m->times > 1) {
		m->loop_start = find_loop_start(mod, seconds);
		m->loop_frames = (uint64_t)((seconds - m->loop_start) * MOD_RATE + 0.5);
		openmpt_module_set_repeat_count(mod, m->times - 1);
	}
	m->total_frames = m->pass_frames + (uint64_t)(m->times - 1) * m->loop_frames;
	m->vis = calloc(VIS_RING, sizeof(*m->vis));

	// The format as libopenmpt identified it from the contents, in full and
	// with its version where the file records one: "Impulse Tracker 2.14",
	// "FastTracker 2 v1.04", "ProTracker MOD (M.K.)". The short name ("IT")
	// when there is no long one.
	copy_metadata(mod, "type_long", m->codec, sizeof(m->codec));
	if (!m->codec[0]) {
		copy_metadata(mod, "type", m->codec, sizeof(m->codec));
		for (char *c = m->codec; *c; c++) {
			*c = (char)toupper((unsigned char)*c);
		}
	}
	if (!m->codec[0]) {
		snprintf(m->codec, sizeof(m->codec), "MOD");
	}
	return m;
}

static void vis_hide(moddec_t *m);

void moddec_close(moddec_t *m) {
	if (!m) {
		return;
	}
	vis_hide(m); // after this the interface cannot reach it
	openmpt_module_destroy(m->mod);
	pthread_mutex_destroy(&m->lock);
	free(m->vis);
	free(m);
}

int moddec_channels(const moddec_t *m) { return m ? MOD_CHANNELS : 0; }
int moddec_sample_rate(const moddec_t *m) { return m ? MOD_RATE : 0; }
uint64_t moddec_total_frames(const moddec_t *m) { return m ? m->total_frames : 0; }
const char *moddec_codec_name(const moddec_t *m) { return m ? m->codec : ""; }

// ---------------------------------------------------------------------------
// reading
// ---------------------------------------------------------------------------

static void vis_show(moddec_t *m);

// Where the song is now, against the frame it was rendered up to. Lock held.
static void vis_note(moddec_t *m, uint64_t frame) {
	if (!m->vis) {
		return;
	}
	vis_note_t *n = &m->vis[m->vis_head];
	n->frame = frame;
	n->order = (int16_t)openmpt_module_get_current_order(m->mod);
	n->pattern = (int16_t)openmpt_module_get_current_pattern(m->mod);
	n->row = (int16_t)openmpt_module_get_current_row(m->mod);
	int channels = m->channels < MODDEC_VIS_CHANNELS ? m->channels : MODDEC_VIS_CHANNELS;
	for (int c = 0; c < channels; c++) {
		float vu = openmpt_module_get_current_channel_vu_mono(m->mod, c);
		n->vu[c] = vu <= 0.0f ? 0 : (vu >= 1.0f ? 255 : (uint8_t)(vu * 255.0f));
	}
	m->vis_head = (m->vis_head + 1) % VIS_RING;
	if (m->vis_count < VIS_RING) {
		m->vis_count++;
	}
}

uint64_t moddec_read_s16(moddec_t *m, uint64_t frames, short *out) {
	if (!m || !out) {
		return 0;
	}
	vis_show(m); // a lock and a test, once per read: cheap
	pthread_mutex_lock(&m->lock);
	apply_settings(m);

	uint64_t left = m->total_frames > m->position ? m->total_frames - m->position : 0;
	if (frames > left) {
		frames = left;
	}

	uint64_t done = 0;
	while (done < frames && !m->ended) {
		uint64_t want = frames - done < VIS_STEP ? frames - done : VIS_STEP;
		size_t got = openmpt_module_read_interleaved_stereo(m->mod, MOD_RATE, (size_t)want, (int16_t *)(out + done * MOD_CHANNELS));
		if (got == 0) {
			m->ended = true;
			break;
		}
		done += got;
		vis_note(m, m->position + done);
	}
	// The replay is over a little before the length worked out: the rest of
	// the track is silence.
	if (done < frames) {
		memset(out + done * MOD_CHANNELS, 0, (size_t)(frames - done) * MOD_CHANNELS * sizeof(short));
		done = frames;
	}
	m->position += done;
	pthread_mutex_unlock(&m->lock);
	return done;
}

bool moddec_seek(moddec_t *m, uint64_t frame) {
	if (!m) {
		return false;
	}
	if (frame > m->total_frames) {
		frame = m->total_frames;
	}
	pthread_mutex_lock(&m->lock);
	apply_settings(m);

	// Which time through the song the frame is in, and where that is in the
	// song: the first pass is the whole of it, each repeat the loop only.
	// libopenmpt is told how many repeats are still to come from there.
	double target = (double)frame / MOD_RATE;
	uint64_t pass_base = 0; // the frame the pass holding `frame` starts at
	double song_offset = 0.0;
	int repeats_left = m->times - 1;
	if (frame >= m->pass_frames && m->loop_frames > 0) {
		uint64_t past = frame - m->pass_frames;
		uint64_t pass = past / m->loop_frames; // 0 for the first repeat
		repeats_left = m->times - 2 - (int)pass;
		if (repeats_left < 0) {
			repeats_left = 0;
		}
		pass_base = m->pass_frames + pass * m->loop_frames;
		song_offset = m->loop_start;
		target = m->loop_start + (double)(frame - pass_base) / MOD_RATE;
	}
	openmpt_module_set_repeat_count(m->mod, repeats_left);

	// libopenmpt moves to the start of a row and says which: the first row
	// starting at or after the time asked. Starting there would skip the
	// stretch before it, so the request is pulled back, a step longer each
	// time, until the row it lands on starts at or before the frame. The rest
	// of the way is rendered and thrown away.
	double ask = target;
	double landed = openmpt_module_set_position_seconds(m->mod, ask);
	for (int tries = 0; landed > target && ask > 0.0 && tries < 16; tries++) {
		double over = landed - target;
		ask -= 2.0 * (over > 0.001 ? over : 0.001);
		if (tries == 15 || ask < 0.0) {
			ask = 0.0; // from the very start: always at or before the frame
		}
		landed = openmpt_module_set_position_seconds(m->mod, ask);
	}
	m->ended = false;
	m->vis_count = 0; // what was noted belongs to the other side of the seek

	double from_pass = landed - song_offset;
	uint64_t at = pass_base + (from_pass > 0.0 ? (uint64_t)(from_pass * MOD_RATE + 0.5) : 0);
	if (at > frame) {
		at = frame;
	}
	int16_t scratch[MOD_SKIP_CHUNK * MOD_CHANNELS];
	while (at < frame) {
		uint64_t want = frame - at < MOD_SKIP_CHUNK ? frame - at : MOD_SKIP_CHUNK;
		size_t got = openmpt_module_read_interleaved_stereo(m->mod, MOD_RATE, (size_t)want, scratch);
		if (got == 0) {
			m->ended = true; // at or past the end: silence from here
			break;
		}
		at += got;
	}
	m->position = frame;
	pthread_mutex_unlock(&m->lock);
	return true;
}

// ---------------------------------------------------------------------------
// tags
// ---------------------------------------------------------------------------

// The module opened for what it says about itself only. NULL when libopenmpt
// does not take the file.
static openmpt_module *open_header(const char *filepath) {
	FILE *f = fopen(filepath, "rb");
	if (!f) {
		return NULL;
	}
	// Read through the file rather than from a copy of it, and without the
	// samples and the patterns: the library scan asks this of every module on
	// the card, and the samples are most of every file.
	static const openmpt_module_initial_ctl ctls[] = {
		{"load.skip_samples", "1"}, {"load.skip_patterns", "1"}, {"load.skip_plugins", "1"}, {"load.skip_subsongs_init", "1"}, {NULL, NULL},
	};
	openmpt_module *mod = openmpt_module_create2(openmpt_stream_get_file_callbacks2(), f, openmpt_log_func_silent, NULL, openmpt_error_func_ignore, NULL, NULL, NULL, ctls);
	fclose(f);
	return mod;
}

bool moddec_tags(const char *filepath, char *title, size_t title_size, char *artist, size_t artist_size) {
	if (title && title_size) {
		title[0] = '\0';
	}
	if (artist && artist_size) {
		artist[0] = '\0';
	}
	openmpt_module *mod = open_header(filepath);
	if (!mod) {
		return false;
	}
	copy_metadata(mod, "title", title, title_size);
	copy_metadata(mod, "artist", artist, artist_size);
	openmpt_module_destroy(mod);
	return true;
}

bool moddec_tracker(const char *filepath, char *out, size_t size) {
	if (!out || size == 0) {
		return false;
	}
	out[0] = '\0';
	openmpt_module *mod = open_header(filepath);
	if (!mod) {
		return false;
	}
	copy_metadata(mod, "tracker", out, size);
	openmpt_module_destroy(mod);
	return out[0] != '\0';
}

// ---------------------------------------------------------------------------
// the decoders the interface can ask about
//
// A table of two, under its own lock: the track playing and the one opened
// next for a gapless change. A decoder goes in on its first read -- not at
// open, which the library scan does for every module to learn its length --
// and comes out when it is closed. Lock order: vis_lock, then a decoder's.
// ---------------------------------------------------------------------------

static pthread_mutex_t vis_lock = PTHREAD_MUTEX_INITIALIZER;
static moddec_t *vis_table[2];

static void vis_show(moddec_t *m) {
	pthread_mutex_lock(&vis_lock);
	if (!m->vis_shown) {
		// The newer one goes in second; when both places are taken the
		// older is the one that is no longer playing.
		if (vis_table[0] && vis_table[1]) {
			vis_table[0]->vis_shown = false;
			vis_table[0] = vis_table[1];
			vis_table[1] = NULL;
		}
		vis_table[vis_table[0] ? 1 : 0] = m;
		m->vis_shown = true;
	}
	pthread_mutex_unlock(&vis_lock);
}

static void vis_hide(moddec_t *m) {
	pthread_mutex_lock(&vis_lock);
	for (int i = 0; i < 2; i++) {
		if (vis_table[i] == m) {
			vis_table[i] = NULL;
		}
	}
	if (!vis_table[0] && vis_table[1]) {
		vis_table[0] = vis_table[1];
		vis_table[1] = NULL;
	}
	m->vis_shown = false;
	pthread_mutex_unlock(&vis_lock);
}

// The decoder playing `filepath`, with vis_lock held; the newest when the same
// file is up twice (a track that follows itself on repeat).
static moddec_t *vis_find(const char *filepath) {
	for (int i = 1; i >= 0; i--) {
		if (vis_table[i] && strcmp(vis_table[i]->path, filepath) == 0) {
			return vis_table[i];
		}
	}
	return NULL;
}

bool moddec_vis_state(const char *filepath, double seconds, moddec_vis_t *out) {
	if (!filepath || !out) {
		return false;
	}
	bool ok = false;
	pthread_mutex_lock(&vis_lock);
	moddec_t *m = vis_find(filepath);
	if (m) {
		pthread_mutex_lock(&m->lock);
		if (m->vis && m->vis_count > 0) {
			uint64_t frame = seconds > 0.0 ? (uint64_t)(seconds * MOD_RATE) : 0;
			// The newest note at or before the frame; the oldest one kept
			// when the frame is further back than the ring reaches.
			int oldest = (m->vis_head - m->vis_count + VIS_RING) % VIS_RING;
			const vis_note_t *pick = &m->vis[oldest];
			for (int k = 0; k < m->vis_count; k++) {
				const vis_note_t *n = &m->vis[(oldest + k) % VIS_RING];
				if (n->frame > frame) {
					break;
				}
				pick = n;
			}
			out->channels = m->channels;
			out->order = pick->order;
			out->orders = openmpt_module_get_num_orders(m->mod);
			out->pattern = pick->pattern;
			out->row = pick->row;
			out->rows = openmpt_module_get_pattern_num_rows(m->mod, pick->pattern);
			memcpy(out->vu, pick->vu, sizeof(out->vu));
			ok = true;
		}
		pthread_mutex_unlock(&m->lock);
	}
	pthread_mutex_unlock(&vis_lock);
	return ok;
}

// One command of a cell into `out`, three characters at most.
static void cell_command(openmpt_module *mod, int pattern, int row, int channel, int command, char *out) {
	const char *text = openmpt_module_format_pattern_row_channel_command(mod, pattern, row, channel, command);
	snprintf(out, 4, "%s", text ? text : "");
	openmpt_free_string(text);
}

int moddec_vis_pattern(const char *filepath, int pattern, int first, int count, moddec_vis_cell_t *cells, int max_rows) {
	if (!filepath || !cells || count <= 0 || max_rows <= 0 || first < 0) {
		return 0;
	}
	int rows = 0;
	pthread_mutex_lock(&vis_lock);
	moddec_t *m = vis_find(filepath);
	if (m) {
		pthread_mutex_lock(&m->lock);
		rows = openmpt_module_get_pattern_num_rows(m->mod, pattern);
		if (rows > max_rows) {
			rows = max_rows;
		}
		for (int r = 0; r < rows; r++) {
			for (int c = 0; c < count; c++) {
				moddec_vis_cell_t *cell = &cells[r * count + c];
				int ch = first + c;
				if (ch >= m->channels) {
					memset(cell, 0, sizeof(*cell));
					continue;
				}
				cell_command(m->mod, pattern, r, ch, OPENMPT_MODULE_COMMAND_NOTE, cell->note);
				cell_command(m->mod, pattern, r, ch, OPENMPT_MODULE_COMMAND_INSTRUMENT, cell->instrument);

				// The volume column is a kind and a value, written as one
				// ("v64"); an empty one is the value's dots alone.
				char kind[4], value[4];
				cell_command(m->mod, pattern, r, ch, OPENMPT_MODULE_COMMAND_VOLUMEEFFECT, kind);
				cell_command(m->mod, pattern, r, ch, OPENMPT_MODULE_COMMAND_VOLUME, value);
				if (kind[0] == ' ' || kind[0] == '\0') {
					snprintf(cell->volume, sizeof(cell->volume), "%.2s", value);
				} else {
					snprintf(cell->volume, sizeof(cell->volume), "%c%.2s", kind[0], value);
				}

				char effect[4], param[4];
				cell_command(m->mod, pattern, r, ch, OPENMPT_MODULE_COMMAND_EFFECT, effect);
				cell_command(m->mod, pattern, r, ch, OPENMPT_MODULE_COMMAND_PARAMETER, param);
				snprintf(cell->effect, sizeof(cell->effect), "%c%.2s", effect[0] ? effect[0] : '.', param);
			}
		}
		pthread_mutex_unlock(&m->lock);
	}
	pthread_mutex_unlock(&vis_lock);
	return rows < 0 ? 0 : rows;
}
