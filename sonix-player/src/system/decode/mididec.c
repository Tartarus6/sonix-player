#include "mididec.h"

#include "midifx.h"
#include "src/gui/nowplaying/vumeter.h"
#include "src/system/core/config.h"

#include <dirent.h>
#include <malloc.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

// SF3 SoundFonts keep their samples as Ogg Vorbis. TinySoundFont decodes them
// with stb_vorbis when it sees the stb_vorbis header's guard macro defined, and
// stb_vorbis.c is already compiled into the player for .ogg files. Its two
// functions TinySoundFont calls are declared here, by hand, the way
// stb_vorbis_decl.h declares the ones decode.c uses.
#include "stb_vorbis_decl.h"
#define STB_VORBIS_INCLUDE_STB_VORBIS_H
extern stb_vorbis *stb_vorbis_open_memory(const unsigned char *data, int len, int *error, const stb_vorbis_alloc *alloc_buffer);
extern int stb_vorbis_get_frame_float(stb_vorbis *f, int *channels, float ***output);

#include "tsf/fastmath.h" // pow and powf for the synthesiser, see there
#define TSF_IMPLEMENTATION
#include "tsf/tsf.h"
#define TML_IMPLEMENTATION
#include "tsf/tml.h"

#define MIDI_RATE 44100
#define MIDI_CHANNELS 2

// After the last event of the file: time for the notes still sounding to fade
// out. They are cut at the end of it.
#define MIDI_TAIL_MS 1500

// The synthesiser works in blocks this long, and the events of the file are
// applied between blocks. 64 frames is under a millisecond and a half, finer
// than anyone can hear a note to be early or late.
#define MIDI_BLOCK 64

// A note can start several voices (a layered piano is two or three). The
// polyphony setting is the most that sound at once; past it the one furthest
// into its release gives way. It also bounds what rendering costs: each voice
// is a share of the processor, on a file that holds the sustain pedal down
// for minutes as on any other.

// Headroom for the sum of all the voices: General MIDI files are mixed for
// synthesisers that are quieter than TinySoundFont at unity gain.
#define MIDI_GAIN_DB (-6.0f)

// Larger than any MIDI file anyone writes by hand; past it the file is
// probably not MIDI at all.
#define MIDI_MAX_FILE (8L * 1024 * 1024)

#define SOUNDFONT_DIR "SoundFonts"

static const char *const MIDI_EXTENSIONS[] = {".mid", ".midi", ".kar", ".rmi"};

struct mididec {
	char path[600];
	tml_message *messages; // the whole song, in time order
	tml_message *next;	   // the first event not applied yet
	uint64_t total_frames;
	uint64_t position; // frames handed out so far

	tsf *synth;		   // NULL until the first read
	bool synth_failed; // no SoundFont, or it would not load: stays silent
	midifx_t *fx;	   // reverb and chorus; NULL if it could not be had, then dry
	int max_voices;	   // the polyphony it was opened with

	// For the channel view (mididec_vis_state). `lock` keeps the interface
	// thread's reads of the ring apart from the audio thread's writes.
	pthread_mutex_t lock;
	struct vis_note *vis; // VIS_RING of them, NULL when there was no memory
	int vis_head, vis_count;
	uint64_t vis_last; // the frame the newest note was taken at
	bool vis_shown;	   // in the table the interface asks; guarded by vis_lock
	uint16_t used;	   // a bit for every channel that has had a note
	int tempo_us;	   // microseconds per quarter note, now
};

// The view's state is noted every VIS_EVERY frames, and VIS_RING notes are
// kept: about twelve seconds, more than the audio buffered ahead of what is
// heard, so there is always one for the second the player is showing.
#define VIS_EVERY 1024
#define VIS_RING 512

struct vis_note {
	uint64_t frame;
	uint8_t level[MIDIDEC_VIS_CHANNELS];
	uint16_t preset[MIDIDEC_VIS_CHANNELS]; // the SoundFont's preset index
	uint16_t used;
	uint8_t voices;
	uint16_t bpm;
};

// ---------------------------------------------------------------------------
// names and files
// ---------------------------------------------------------------------------

static bool ends_with(const char *name, const char *ext) {
	size_t n = strlen(name), e = strlen(ext);
	return n >= e && strcasecmp(name + n - e, ext) == 0;
}

bool mididec_handles_name(const char *name) {
	if (!name) {
		return false;
	}
	for (size_t i = 0; i < sizeof(MIDI_EXTENSIONS) / sizeof(MIDI_EXTENSIONS[0]); i++) {
		if (ends_with(name, MIDI_EXTENSIONS[i])) {
			return true;
		}
	}
	return false;
}

static bool is_soundfont_name(const char *name) { return name[0] != '.' && (ends_with(name, ".sf2") || ends_with(name, ".sf3")); }

static uint32_t be32(const unsigned char *p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3]; }

static uint32_t le32(const unsigned char *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }

// The whole file, malloc'd. NULL when it cannot be read or is implausibly
// large for a MIDI file.
static unsigned char *read_file(const char *path, long *size) {
	FILE *f = fopen(path, "rb");
	if (!f) {
		return NULL;
	}
	unsigned char *buf = NULL;
	long len = -1;
	if (fseek(f, 0, SEEK_END) == 0) {
		len = ftell(f);
	}
	if (len >= 14 && len <= MIDI_MAX_FILE && fseek(f, 0, SEEK_SET) == 0) {
		buf = malloc((size_t)len);
		if (buf && fread(buf, 1, (size_t)len, f) != (size_t)len) {
			free(buf);
			buf = NULL;
		}
	}
	fclose(f);
	*size = len;
	return buf;
}

// Calls `fn` for every chunk of an RMID file ("RIFF" ... "RMID"): its id, its
// data and the data's length, as long as `fn` returns true. False when the
// buffer is not an RMID file.
static bool riff_chunks(const unsigned char *buf, long len, bool (*fn)(void *user, const char *id, const unsigned char *data, uint32_t size), void *user) {
	if (len < 12 || memcmp(buf, "RIFF", 4) != 0 || memcmp(buf + 8, "RMID", 4) != 0) {
		return false;
	}
	long at = 12;
	while (at + 8 <= len) {
		uint32_t size = le32(buf + at + 4);
		if (size > (uint32_t)(len - at - 8)) {
			size = (uint32_t)(len - at - 8); // a truncated file: what is there
		}
		char id[5];
		memcpy(id, buf + at, 4);
		id[4] = '\0';
		if (!fn(user, id, buf + at + 8, size)) {
			break;
		}
		at += 8 + (long)size + (size & 1);
	}
	return true;
}

typedef struct {
	const unsigned char *data;
	uint32_t size;
} span_t;

static bool find_data_chunk(void *user, const char *id, const unsigned char *data, uint32_t size) {
	span_t *s = user;
	if (strcmp(id, "data") == 0) {
		s->data = data;
		s->size = size;
		return false;
	}
	return true;
}

// Where the standard MIDI file starts in `buf`: at the beginning, or inside
// the "data" chunk of an RMID. False when there is none.
static bool smf_span(const unsigned char *buf, long len, span_t *out) {
	out->data = NULL;
	out->size = 0;
	if (len >= 14 && memcmp(buf, "MThd", 4) == 0) {
		out->data = buf;
		out->size = (uint32_t)len;
		return true;
	}
	riff_chunks(buf, len, find_data_chunk, out);
	return out->data && out->size >= 14 && memcmp(out->data, "MThd", 4) == 0;
}

// TinyMidiLoader allocates each track at the length its header declares before
// reading it, and does not check the allocation. A damaged file can declare
// two gigabytes, which on this device fails, and the read that follows writes
// through a NULL pointer. Every length is cut here to what the file really
// holds -- in the copy read into memory -- so a truncated file plays as far as
// it goes.
static void clamp_track_lengths(unsigned char *smf, uint32_t size) {
	uint32_t at = 14; // where TinyMidiLoader takes the first track to start
	int tracks = (smf[10] << 8) | smf[11];
	for (int i = 0; i < tracks && at <= size && size - at >= 8; i++) {
		if (memcmp(smf + at, "MTrk", 4) != 0) {
			return;
		}
		uint32_t len = be32(smf + at + 4);
		uint32_t room = size - at - 8;
		if (len > room) {
			len = room;
			smf[at + 4] = (unsigned char)(len >> 24);
			smf[at + 5] = (unsigned char)(len >> 16);
			smf[at + 6] = (unsigned char)(len >> 8);
			smf[at + 7] = (unsigned char)len;
		}
		at += 8 + len;
	}
}

// ---------------------------------------------------------------------------
// finding a SoundFont
// ---------------------------------------------------------------------------

static char card_root[512];
static char chosen_font[256]; // a file name in the SoundFonts folder; "" = the first
static pthread_mutex_t root_lock = PTHREAD_MUTEX_INITIALIZER;

void mididec_set_root(const char *sd_root) {
	pthread_mutex_lock(&root_lock);
	snprintf(card_root, sizeof(card_root), "%s", sd_root ? sd_root : "");
	pthread_mutex_unlock(&root_lock);
}

// The first SoundFont in `dir` by name, into `out`. False when there is none.
static bool first_soundfont_in(const char *dir, char *out, size_t size) {
	DIR *d = opendir(dir);
	if (!d) {
		return false;
	}
	char best[256] = "";
	struct dirent *de;
	while ((de = readdir(d)) != NULL) {
		if (!is_soundfont_name(de->d_name)) {
			continue;
		}
		if (!best[0] || strcasecmp(de->d_name, best) < 0) {
			snprintf(best, sizeof(best), "%s", de->d_name);
		}
	}
	closedir(d);
	return best[0] && (size_t)snprintf(out, size, "%s/%s", dir, best) < size;
}

static bool is_file(const char *path) {
	struct stat st;
	return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

bool mididec_find_soundfont(const char *filepath, char *out, size_t size) {
	if (!filepath || !out || size == 0) {
		return false;
	}
	char dir[600];
	snprintf(dir, sizeof(dir), "%s", filepath);
	char *slash = strrchr(dir, '/');
	if (slash) {
		*slash = '\0';
	} else {
		snprintf(dir, sizeof(dir), ".");
	}

	// 1. song.mid -> song.sf2 or song.sf3
	char stem[600];
	snprintf(stem, sizeof(stem), "%s", filepath);
	char *dot = strrchr(stem, '.');
	if (dot && (!slash || dot > stem + (slash - dir))) {
		*dot = '\0';
		static const char *const SF_EXTS[] = {".sf2", ".sf3", ".SF2", ".SF3"};
		for (size_t i = 0; i < sizeof(SF_EXTS) / sizeof(SF_EXTS[0]); i++) {
			if ((size_t)snprintf(out, size, "%s%s", stem, SF_EXTS[i]) < size && is_file(out)) {
				return true;
			}
		}
	}

	// 2. any SoundFont in the song's folder
	if (first_soundfont_in(dir, out, size)) {
		return true;
	}

	// 3. the card's SoundFonts folder: the one chosen in the settings while
	// it is there, the first by name otherwise
	char shared[600], chosen[256];
	pthread_mutex_lock(&root_lock);
	bool have_root = card_root[0] && (size_t)snprintf(shared, sizeof(shared), "%s/%s", card_root, SOUNDFONT_DIR) < sizeof(shared);
	snprintf(chosen, sizeof(chosen), "%s", chosen_font);
	pthread_mutex_unlock(&root_lock);
	if (have_root && chosen[0] && (size_t)snprintf(out, size, "%s/%s", shared, chosen) < size && is_file(out)) {
		return true;
	}
	if (have_root && first_soundfont_in(shared, out, size)) {
		return true;
	}
	out[0] = '\0';
	return false;
}

// ---------------------------------------------------------------------------
// the shared SoundFont
//
// A General MIDI SoundFont of a few megabytes takes a moment to read and its
// own size in memory (see "what a SoundFont costs" below). With gapless
// playback the next track is opened while this one still plays, so each
// decoder holds a copy of one loaded font -- tsf_copy() shares the presets and
// the samples and has voices and channels of its own -- and the font is
// released when the last copy is.
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// what a SoundFont costs in memory
//
// TinySoundFont keeps every sample of a font in memory for as long as it is
// loaded, 16-bit (see tsf/README.md). For an SF2 that is the sample chunk
// read as it is: the font's own size and a little for the presets. An SF3
// keeps its samples compressed in the file, and they are decoded on load:
// what they take is not the file's size but their length, which each Ogg
// stream records in the granule position of its last page. While they are
// decoded the compressed chunk is in memory too, and the decoded buffer grows
// by reallocation, so the peak is above what stays.
//
// The player runs on 64 MB with nothing to page out to but a little zram, and
// a font that does not fit does not fail cleanly: the kernel starts killing.
// So a font is loaded only when this says it fits in what is available now,
// with room left for everything else.
// ---------------------------------------------------------------------------

#ifdef HOST_BUILD
#define FONT_RESERVE_BYTES (64ull << 20)
#else
#define FONT_RESERVE_BYTES (10ull << 20) // the rest of the player, a cover, buffers
#endif
#define FONT_SF3_PEAK 2.5 // decoded bytes at the peak of a load, per decoded byte kept

// Where a chunk of `id` starts and how long it is, among the chunks from
// `start` to `end` of the file, descending into LISTs. False if there is none.
static bool riff_find(FILE *f, long start, long end, const char *id, long *at, uint32_t *size) {
	long pos = start;
	unsigned char head[12];
	while (pos + 8 <= end) {
		if (fseek(f, pos, SEEK_SET) != 0 || fread(head, 1, 8, f) != 8) {
			return false;
		}
		uint32_t len = le32(head + 4);
		if ((long)len > end - pos - 8) {
			return false;
		}
		if (memcmp(head, id, 4) == 0) {
			*at = pos + 8;
			*size = len;
			return true;
		}
		if (memcmp(head, "LIST", 4) == 0 && riff_find(f, pos + 12, pos + 8 + (long)len, id, at, size)) {
			return true;
		}
		pos += 8 + (long)len + (len & 1);
	}
	return false;
}

// The samples of one Ogg stream that ends at `end` in the file: the granule
// position of its last page. 0 when no page is found.
static uint64_t ogg_samples(FILE *f, long start, long end) {
	static unsigned char tail[65536 + 4];
	for (long want = 8192; want <= 65536; want *= 8) {
		long from = end - want < start ? start : end - want;
		size_t n = (size_t)(end - from);
		if (fseek(f, from, SEEK_SET) != 0 || fread(tail, 1, n, f) != n) {
			return 0;
		}
		for (long i = (long)n - 27; i >= 0; i--) {
			if (memcmp(tail + i, "OggS", 4) == 0) {
				uint64_t g = 0;
				for (int k = 7; k >= 0; k--) {
					g = (g << 8) | tail[i + 6 + k];
				}
				return g == (uint64_t)-1 ? 0 : g;
			}
		}
		if (from == start) {
			break;
		}
	}
	return 0;
}

// The memory loading the font at `path` would take at its peak, in bytes. 0
// when the file is not a SoundFont this can read.
static uint64_t font_cost(const char *path) {
	FILE *f = fopen(path, "rb");
	if (!f) {
		return 0;
	}
	uint64_t cost = 0;
	unsigned char head[12];
	long smpl_at, shdr_at;
	uint32_t smpl_size, shdr_size;
	if (fread(head, 1, 12, f) != 12 || memcmp(head, "RIFF", 4) != 0 || memcmp(head + 8, "sfbk", 4) != 0) {
		goto done;
	}
	long end = 8 + (long)le32(head + 4);
	if (!riff_find(f, 12, end, "smpl", &smpl_at, &smpl_size) && !riff_find(f, 12, end, "smpo", &smpl_at, &smpl_size)) {
		goto done;
	}
	// The presets and their regions: small next to the samples.
	uint64_t presets = 1u << 20;
	if (!riff_find(f, 12, end, "shdr", &shdr_at, &shdr_size) || shdr_size < 46) {
		cost = smpl_size + presets;
		goto done;
	}

	uint64_t decoded = 0; // bytes, 16-bit
	bool compressed = false;
	unsigned char rec[46];
	for (uint32_t i = 0; i + 1 < shdr_size / 46; i++) { // the last is the terminator
		if (fseek(f, shdr_at + (long)i * 46, SEEK_SET) != 0 || fread(rec, 1, 46, f) != 46) {
			break;
		}
		uint32_t start = le32(rec + 20), stop = le32(rec + 24);
		uint16_t type = (uint16_t)(rec[44] | (rec[45] << 8));
		if (type & 0x30) {
			compressed = true;
			if (stop > start && stop <= smpl_size) {
				decoded += 2 * ogg_samples(f, smpl_at + (long)start, smpl_at + (long)stop);
			}
		} else if (stop > start) {
			decoded += 2ull * (stop - start);
		}
	}
	if (!compressed) {
		cost = smpl_size + presets; // the chunk read is the samples kept
	} else {
		cost = smpl_size + (uint64_t)(decoded * FONT_SF3_PEAK) + presets;
	}

done:
	fclose(f);
	return cost;
}

static uint64_t mem_available(void) {
	FILE *f = fopen("/proc/meminfo", "r");
	if (!f) {
		return 0;
	}
	char line[128];
	unsigned long long kb = 0;
	while (fgets(line, sizeof(line), f)) {
		if (sscanf(line, "MemAvailable: %llu kB", &kb) == 1) {
			break;
		}
	}
	fclose(f);
	return (uint64_t)kb << 10;
}

static pthread_mutex_t font_lock = PTHREAD_MUTEX_INITIALIZER;
static tsf *font;			// the loaded font, the source of the copies
static char font_path[600]; // which file it was loaded from
static time_t font_mtime;	// and when that file was written
static int font_users;		// decoders holding a copy
static uint64_t font_bytes; // what it was reckoned to take when it was loaded

// The last font measured, so that a folder of MIDI files does not read the
// same font's headers once per track.
static char cost_path[600];
static time_t cost_mtime;
static off_t cost_size;
static uint64_t cost_bytes;

// Whether the font at `path` can be loaded now. The one already loaded
// always can; another must fit in what is available with FONT_RESERVE_BYTES
// to spare. Called with font_lock held.
static bool font_fits_locked(const char *path, const struct stat *st, uint64_t *need, uint64_t *avail) {
	*need = *avail = 0;
	if (font && strcmp(font_path, path) == 0 && font_mtime == st->st_mtime) {
		return true;
	}
	if (strcmp(cost_path, path) != 0 || cost_mtime != st->st_mtime || cost_size != st->st_size) {
		cost_bytes = font_cost(path);
		snprintf(cost_path, sizeof(cost_path), "%s", path);
		cost_mtime = st->st_mtime;
		cost_size = st->st_size;
	}
	*need = cost_bytes ? cost_bytes : (uint64_t)st->st_size;
	uint64_t free_now = mem_available();
	if (free_now == 0) {
		return true; // no /proc: nothing to go by, and not this device
	}
	// A font of the same name being replaced frees the old one first.
	*avail = free_now > FONT_RESERVE_BYTES ? free_now - FONT_RESERVE_BYTES : 0;
	return *need <= *avail;
}

bool mididec_soundfont_fits(const char *path, int *need_mb, int *free_mb) {
	struct stat st;
	if (need_mb) {
		*need_mb = 0;
	}
	if (free_mb) {
		*free_mb = 0;
	}
	if (!path || stat(path, &st) != 0) {
		return true; // the load says it fails, with its own message
	}
	uint64_t need, avail;
	pthread_mutex_lock(&font_lock);
	bool fits = font_fits_locked(path, &st, &need, &avail);
	pthread_mutex_unlock(&font_lock);
	if (need_mb) {
		*need_mb = (int)((need + (1u << 20) - 1) >> 20);
	}
	if (free_mb) {
		*free_mb = (int)(avail >> 20);
	}
	return fits;
}

static tsf *font_acquire(const char *path) {
	struct stat st;
	if (stat(path, &st) != 0) {
		return NULL;
	}

	pthread_mutex_lock(&font_lock);
	if (font && (strcmp(font_path, path) != 0 || font_mtime != st.st_mtime)) {
		// Another font, or the same file replaced. The copies still playing
		// keep the old one alive until they close.
		tsf_close(font);
		font = NULL;
	}
	if (!font) {
		uint64_t need, avail;
		if (!font_fits_locked(path, &st, &need, &avail)) {
			pthread_mutex_unlock(&font_lock);
			fprintf(stderr, "mididec: the SoundFont %s needs %llu MB, %llu MB can be had: not loaded\n", path, (unsigned long long)(need >> 20), (unsigned long long)(avail >> 20));
			return NULL;
		}
		font = tsf_load_filename(path);
#ifdef __GLIBC__
		// What the load allocated and freed -- the compressed samples of an
		// SF3, the buffers outgrown -- back to the system, not kept for later.
		malloc_trim(0);
#endif
		if (!font) {
			pthread_mutex_unlock(&font_lock);
			fprintf(stderr, "mididec: the SoundFont %s does not load\n", path);
			return NULL;
		}
		snprintf(font_path, sizeof(font_path), "%s", path);
		font_mtime = st.st_mtime;
		font_bytes = need;
		fprintf(stderr, "mididec: loaded the SoundFont %s, %d presets\n", path, tsf_get_presetcount(font));
	}
	tsf *copy = tsf_copy(font);
	if (copy) {
		font_users++;
	}
	pthread_mutex_unlock(&font_lock);
	return copy;
}

static void font_release(tsf *copy) {
	if (!copy) {
		return;
	}
	pthread_mutex_lock(&font_lock);
	tsf_close(copy);
	if (--font_users == 0 && font) {
		tsf_close(font);
		font = NULL;
		font_path[0] = '\0';
		font_bytes = 0;
	}
	pthread_mutex_unlock(&font_lock);
}

// ---------------------------------------------------------------------------
// choosing a SoundFont
// ---------------------------------------------------------------------------

void mididec_get_soundfont(char *out, size_t size) {
	if (!out || size == 0) {
		return;
	}
	pthread_mutex_lock(&root_lock);
	snprintf(out, size, "%s", chosen_font);
	pthread_mutex_unlock(&root_lock);
}

void mididec_set_soundfont(const char *name) {
	pthread_mutex_lock(&root_lock);
	snprintf(chosen_font, sizeof(chosen_font), "%s", name && !strchr(name, '/') ? name : "");
	pthread_mutex_unlock(&root_lock);
	config_set("midi", "soundfont", name && !strchr(name, '/') ? name : "");
	config_save();
}

static int name_cmp(const void *a, const void *b) { return strcasecmp(((const mididec_soundfont_t *)a)->name, ((const mididec_soundfont_t *)b)->name); }

int mididec_list_soundfonts(mididec_soundfont_t *out, int max, int *free_mb) {
	if (free_mb) {
		*free_mb = 0;
	}
	char dir[600];
	pthread_mutex_lock(&root_lock);
	bool have_root = card_root[0] && (size_t)snprintf(dir, sizeof(dir), "%s/%s", card_root, SOUNDFONT_DIR) < sizeof(dir);
	pthread_mutex_unlock(&root_lock);
	if (!have_root || !out || max <= 0) {
		return 0;
	}
	DIR *d = opendir(dir);
	if (!d) {
		return 0;
	}
	int n = 0;
	struct dirent *de;
	while ((de = readdir(d)) != NULL && n < max) {
		if (!is_soundfont_name(de->d_name) || strlen(de->d_name) >= sizeof(out[n].name)) {
			continue;
		}
		snprintf(out[n].name, sizeof(out[n].name), "%s", de->d_name);
		n++;
	}
	closedir(d);
	if (n > 1) {
		qsort(out, (size_t)n, sizeof(out[0]), name_cmp);
	}

	// What there is to load into: free memory now, less the reserve, plus the
	// font loaded at the moment, which a change of font lets go of.
	pthread_mutex_lock(&font_lock);
	uint64_t reclaim = font ? font_bytes : 0;
	char loaded[600];
	snprintf(loaded, sizeof(loaded), "%s", font ? font_path : "");
	pthread_mutex_unlock(&font_lock);
	uint64_t free_now = mem_available();
	uint64_t avail = free_now == 0 ? UINT64_MAX : (free_now > FONT_RESERVE_BYTES ? free_now - FONT_RESERVE_BYTES : 0) + reclaim;
	if (free_mb) {
		*free_mb = avail == UINT64_MAX ? -1 : (int)(avail >> 20);
	}

	for (int i = 0; i < n; i++) {
		char path[900];
		struct stat st;
		snprintf(path, sizeof(path), "%s/%s", dir, out[i].name);
		out[i].size_mb = 0;
		out[i].need_mb = 0;
		out[i].fits = true;
		out[i].loaded = strcmp(path, loaded) == 0;
		if (stat(path, &st) != 0) {
			continue;
		}
		uint64_t need = font_cost(path);
		if (need == 0) {
			need = (uint64_t)st.st_size;
		}
		out[i].size_mb = (int)(((uint64_t)st.st_size + (1u << 19)) >> 20);
		out[i].need_mb = (int)((need + (1u << 20) - 1) >> 20);
		out[i].fits = out[i].loaded || need <= avail;
	}
	return n;
}

// ---------------------------------------------------------------------------
// settings
//
// Plain ints, written by the GUI thread and read by the audio thread a block
// at a time: a word is read whole on this processor, and a level that changes
// between two blocks is simply heard from the next one.
// ---------------------------------------------------------------------------

#define CONFIG_SECTION "midi"

static volatile int set_reverb = MIDIDEC_REVERB_DEFAULT;
static volatile int set_chorus = MIDIDEC_CHORUS_DEFAULT;
static volatile int set_channel_view = 1;
static volatile int set_polyphony = MIDIDEC_POLYPHONY_DEFAULT;
static volatile int set_vu_attack = VUMETER_ATTACK_DEFAULT;
static volatile int set_vu_decay = VUMETER_DECAY_DEFAULT;

static const int VU_ATTACK[] = VUMETER_ATTACK_CHOICES;
static const int VU_DECAY[] = VUMETER_DECAY_CHOICES;
static const int POLYPHONY[] = MIDIDEC_POLYPHONY_CHOICES;

static int clamp_level(long v) {
	v = v < 0 ? 0 : (v > MIDIDEC_LEVEL_MAX ? MIDIDEC_LEVEL_MAX : v);
	return (int)v / MIDIDEC_LEVEL_STEP * MIDIDEC_LEVEL_STEP;
}

void mididec_settings_load(void) {
	set_reverb = clamp_level(config_get_int(CONFIG_SECTION, "reverb", MIDIDEC_REVERB_DEFAULT));
	set_chorus = clamp_level(config_get_int(CONFIG_SECTION, "chorus", MIDIDEC_CHORUS_DEFAULT));
	set_channel_view = config_get_bool(CONFIG_SECTION, "channel_view", true) ? 1 : 0;
	set_polyphony = vumeter_nearest((int)config_get_int(CONFIG_SECTION, "polyphony", MIDIDEC_POLYPHONY_DEFAULT), POLYPHONY, MIDIDEC_POLYPHONY_COUNT);
	set_vu_attack = vumeter_nearest((int)config_get_int(CONFIG_SECTION, "vu_attack", VUMETER_ATTACK_DEFAULT), VU_ATTACK, VUMETER_ATTACK_COUNT);
	set_vu_decay = vumeter_nearest((int)config_get_int(CONFIG_SECTION, "vu_decay", VUMETER_DECAY_DEFAULT), VU_DECAY, VUMETER_DECAY_COUNT);
	const char *chosen = config_get(CONFIG_SECTION, "soundfont", "");
	pthread_mutex_lock(&root_lock);
	snprintf(chosen_font, sizeof(chosen_font), "%s", chosen && !strchr(chosen, '/') ? chosen : "");
	pthread_mutex_unlock(&root_lock);
}

int mididec_get_polyphony(void) { return set_polyphony; }
int mididec_get_vu_attack(void) { return set_vu_attack; }
int mididec_get_vu_decay(void) { return set_vu_decay; }

void mididec_set_polyphony(int voices) {
	set_polyphony = vumeter_nearest(voices, POLYPHONY, MIDIDEC_POLYPHONY_COUNT);
	config_set_int(CONFIG_SECTION, "polyphony", set_polyphony);
	config_save();
}

void mididec_set_vu_attack(int ms) {
	set_vu_attack = vumeter_nearest(ms, VU_ATTACK, VUMETER_ATTACK_COUNT);
	config_set_int(CONFIG_SECTION, "vu_attack", set_vu_attack);
	config_save();
}

void mididec_set_vu_decay(int ms) {
	set_vu_decay = vumeter_nearest(ms, VU_DECAY, VUMETER_DECAY_COUNT);
	config_set_int(CONFIG_SECTION, "vu_decay", set_vu_decay);
	config_save();
}

bool mididec_get_channel_view(void) { return set_channel_view != 0; }

void mididec_set_channel_view(bool on) {
	set_channel_view = on ? 1 : 0;
	config_set_bool(CONFIG_SECTION, "channel_view", on);
	config_save();
}

int mididec_get_reverb(void) { return set_reverb; }
int mididec_get_chorus(void) { return set_chorus; }

void mididec_set_reverb(int percent) {
	set_reverb = clamp_level(percent);
	config_set_int(CONFIG_SECTION, "reverb", set_reverb);
	config_save();
}

void mididec_set_chorus(int percent) {
	set_chorus = clamp_level(percent);
	config_set_int(CONFIG_SECTION, "chorus", set_chorus);
	config_save();
}

// ---------------------------------------------------------------------------
// the synthesiser
// ---------------------------------------------------------------------------

// Every channel back to its power-on state: piano, centred, no bend. Channel
// 10 (9 counting from zero) is the drum kit in General MIDI.
static void reset_channels(tsf *t) {
	tsf_reset(t);
	for (int ch = 0; ch < 16; ch++) {
		tsf_channel_set_presetnumber(t, ch, 0, ch == 9);
	}
}

static bool ensure_synth(mididec_t *m) {
	if (m->synth) {
		return true;
	}
	if (m->synth_failed) {
		return false;
	}
	char sf[600];
	if (!mididec_find_soundfont(m->path, sf, sizeof(sf))) {
		fprintf(stderr, "mididec: no SoundFont for %s\n", m->path);
		m->synth_failed = true;
		return false;
	}
	tsf *t = font_acquire(sf);
	m->max_voices = set_polyphony; // a change applies from the next song
	if (!t || !tsf_set_max_voices(t, m->max_voices)) {
		font_release(t);
		m->synth_failed = true;
		return false;
	}
	tsf_set_output(t, TSF_STEREO_INTERLEAVED, MIDI_RATE, MIDI_GAIN_DB);
	reset_channels(t);
	m->synth = t;
	m->fx = midifx_create(); // without it the song still plays, dry
	return true;
}

// One event of the file, applied to the synthesiser. With `sound` false the
// notes are left out: that is how a seek walks up to its frame.
static void apply(mididec_t *m, tml_message *msg, bool sound) {
	tsf *t = m->synth;
	int ch = msg->channel & 15;
	switch (msg->type) {
	case TML_SET_TEMPO:
		m->tempo_us = tml_get_tempo_value(msg);
		break;
	case TML_PROGRAM_CHANGE:
		tsf_channel_set_presetnumber(t, ch, msg->program & 127, ch == 9);
		break;
	case TML_NOTE_ON:
		if (msg->velocity) {
			m->used |= (uint16_t)(1u << ch);
		}
		if (sound) {
			tsf_channel_note_on(t, ch, msg->key & 127, (float)(msg->velocity & 127) / 127.0f);
		}
		break;
	case TML_NOTE_OFF:
		if (sound) {
			tsf_channel_note_off(t, ch, msg->key & 127);
		}
		break;
	case TML_PITCH_BEND:
		tsf_channel_set_pitchwheel(t, ch, msg->pitch_bend);
		break;
	case TML_CONTROL_CHANGE:
		tsf_channel_midi_control(t, ch, msg->control & 127, msg->control_value & 127);
		break;
	default:
		break;
	}
}

// The time of a frame, in the milliseconds the events are stamped with.
static uint64_t frame_ms(uint64_t frame) { return frame * 1000 / MIDI_RATE; }

// ---------------------------------------------------------------------------
// the decoder
// ---------------------------------------------------------------------------

mididec_t *mididec_open(const char *filepath) {
	long len = 0;
	unsigned char *buf = read_file(filepath, &len);
	if (!buf) {
		fprintf(stderr, "mididec: %s cannot be read\n", filepath);
		return NULL;
	}
	span_t smf;
	tml_message *messages = NULL;
	if (smf_span(buf, len, &smf)) {
		// The span points into buf, which is this function's own copy.
		clamp_track_lengths(buf + (smf.data - buf), smf.size);
		messages = tml_load_memory(smf.data, (int)smf.size);
	}
	free(buf);
	if (!messages) {
		fprintf(stderr, "mididec: %s is not a MIDI file this decoder reads\n", filepath);
		return NULL;
	}

	unsigned int length_ms = 0;
	if (tml_get_info(messages, NULL, NULL, NULL, NULL, &length_ms) <= 0) {
		fprintf(stderr, "mididec: %s holds no notes\n", filepath);
		tml_free(messages);
		return NULL;
	}

	mididec_t *m = calloc(1, sizeof(*m));
	if (!m) {
		tml_free(messages);
		return NULL;
	}
	snprintf(m->path, sizeof(m->path), "%s", filepath);
	m->messages = messages;
	m->next = messages;
	m->total_frames = ((uint64_t)length_ms + MIDI_TAIL_MS) * MIDI_RATE / 1000;
	m->tempo_us = 500000; // 120 BPM until the file says otherwise
	pthread_mutex_init(&m->lock, NULL);
	return m;
}

static void vis_show(mididec_t *m);
static void vis_hide(mididec_t *m);

void mididec_close(mididec_t *m) {
	if (!m) {
		return;
	}
	vis_hide(m); // after this the interface cannot reach it
	pthread_mutex_destroy(&m->lock);
	free(m->vis);
	font_release(m->synth);
	midifx_destroy(m->fx);
	tml_free(m->messages);
	free(m);
}

int mididec_channels(const mididec_t *m) { return m ? MIDI_CHANNELS : 0; }
int mididec_sample_rate(const mididec_t *m) { return m ? MIDI_RATE : 0; }
uint64_t mididec_total_frames(const mididec_t *m) { return m ? m->total_frames : 0; }

// One block: the voices into the dry mix and the two effect sends, the effects
// added on top, and the sum to 16 bits.
static void render_block(mididec_t *m, short *out, int frames) {
	float mix[MIDI_BLOCK * MIDI_CHANNELS];
	float reverb_in[MIDI_BLOCK], chorus_in[MIDI_BLOCK];
	float reverb = (float)set_reverb / 100.0f, chorus = (float)set_chorus / 100.0f;

	bool wet = m->fx && (reverb > 0.0f || chorus > 0.0f);
	if (wet) {
		memset(reverb_in, 0, sizeof(float) * (size_t)frames);
		memset(chorus_in, 0, sizeof(float) * (size_t)frames);
		m->synth->reverbIn = reverb > 0.0f ? reverb_in : NULL;
		m->synth->chorusIn = chorus > 0.0f ? chorus_in : NULL;
	}
	tsf_render_float(m->synth, mix, frames, 0);
	m->synth->reverbIn = m->synth->chorusIn = NULL;
	if (m->fx) {
		// Called with both levels at 0 too: that is how it clears its lines.
		midifx_process(m->fx, reverb_in, chorus_in, mix, frames, wet ? reverb : 0.0f, wet ? chorus : 0.0f);
	}

	for (int i = 0; i < frames * MIDI_CHANNELS; i++) {
		float v = mix[i] * 32767.5f;
		out[i] = (short)(v < -32768.0f ? -32768 : (v > 32767.0f ? 32767 : (int)v));
	}
}

// How loud each channel is now: the voices it is playing, each at its note's
// gain and where its envelope is, added up, on a scale of decibels where the
// loudest single note there can be fills it.
static void vis_note(mididec_t *m, uint64_t frame) {
	if (!m->vis) {
		return;
	}
	struct vis_note *n = &m->vis[m->vis_head];
	float sum[MIDIDEC_VIS_CHANNELS] = {0};
	int voices = 0;
	struct tsf_voice *v = m->synth->voices, *end = v + m->synth->voiceNum;
	for (; v != end; v++) {
		if (v->playingPreset == -1) {
			continue;
		}
		voices++;
		if (v->playingChannel >= 0 && v->playingChannel < MIDIDEC_VIS_CHANNELS) {
			sum[v->playingChannel] += tsf_decibelsToGain(v->noteGainDB - MIDI_GAIN_DB) * v->ampenv.level;
		}
	}
	for (int c = 0; c < MIDIDEC_VIS_CHANNELS; c++) {
		float level = 0.0f;
		if (sum[c] > 0.0f) {
			level = (20.0f * log10f(sum[c]) + 42.0f) / 42.0f; // -42 dB .. 0 dB
		}
		n->level[c] = level <= 0.0f ? 0 : (level >= 1.0f ? 255 : (uint8_t)(level * 255.0f));
		n->preset[c] = (uint16_t)tsf_channel_get_preset_index(m->synth, c);
	}
	n->frame = frame;
	n->used = m->used;
	n->voices = (uint8_t)(voices > 255 ? 255 : voices);
	n->bpm = (uint16_t)(m->tempo_us > 0 ? (60000000 + m->tempo_us / 2) / m->tempo_us : 0);
	m->vis_last = frame;
	m->vis_head = (m->vis_head + 1) % VIS_RING;
	if (m->vis_count < VIS_RING) {
		m->vis_count++;
	}
}

static uint64_t read_locked(mididec_t *m, uint64_t frames, short *out);

uint64_t mididec_read_s16(mididec_t *m, uint64_t frames, short *out) {
	if (!m || !out) {
		return 0;
	}
	vis_show(m); // a lock and a test, once per read: cheap
	pthread_mutex_lock(&m->lock);
	uint64_t done = read_locked(m, frames, out);
	pthread_mutex_unlock(&m->lock);
	return done;
}

static uint64_t read_locked(mididec_t *m, uint64_t frames, short *out) {
	if (!ensure_synth(m)) {
		return 0;
	}
	if (!m->vis) {
		m->vis = calloc(VIS_RING, sizeof(*m->vis)); // NULL: no view, the song still plays
	}
	uint64_t left = m->total_frames > m->position ? m->total_frames - m->position : 0;
	if (frames > left) {
		frames = left;
	}

	uint64_t done = 0;
	while (done < frames) {
		// Everything due by the start of this block, then the block.
		uint64_t now_ms = frame_ms(m->position + done);
		while (m->next && m->next->time <= now_ms) {
			apply(m, m->next, true);
			m->next = m->next->next;
		}
		int block = (int)(frames - done < MIDI_BLOCK ? frames - done : MIDI_BLOCK);
		render_block(m, out + done * MIDI_CHANNELS, block);
		done += (uint64_t)block;
		uint64_t at = m->position + done;
		if (m->vis_count == 0 || at - m->vis_last >= VIS_EVERY) {
			vis_note(m, at);
		}
	}
	m->position += done;
	return done;
}

static bool seek_locked(mididec_t *m, uint64_t frame);

bool mididec_seek(mididec_t *m, uint64_t frame) {
	if (!m) {
		return false;
	}
	pthread_mutex_lock(&m->lock);
	bool ok = seek_locked(m, frame);
	pthread_mutex_unlock(&m->lock);
	return ok;
}

static bool seek_locked(mididec_t *m, uint64_t frame) {
	if (frame > m->total_frames) {
		frame = m->total_frames;
	}
	m->position = frame;
	m->next = m->messages;
	if (!ensure_synth(m)) {
		return true; // nothing will sound anyway; the position is right
	}

	// From the start, silently: the instruments, volumes, pans and bends in
	// force at the frame are the ones the events before it set.
	reset_channels(m->synth);
	midifx_clear(m->fx);
	m->used = 0;
	m->tempo_us = 500000;
	m->vis_count = 0; // what was noted belongs to the other side of the seek
	uint64_t target_ms = frame_ms(frame);
	while (m->next && m->next->time < target_ms) {
		apply(m, m->next, false);
		m->next = m->next->next;
	}
	return true;
}

// ---------------------------------------------------------------------------
// tags
//
// TinyMidiLoader keeps the events that make sound and drops the text, so the
// text is read here, straight from the file: the meta events of the first
// track, which is where a sequencer writes the song's name.
// ---------------------------------------------------------------------------

typedef struct {
	char *title;
	size_t title_size;
	char *artist;
	size_t artist_size;
	char *genre;
	size_t genre_size;
	int kar_titles; // @T lines seen: the song's name, then its artist
} midi_tags_t;

static void set_text(char *dst, size_t size, const unsigned char *src, uint32_t len) {
	if (!dst || size == 0 || dst[0]) {
		return; // the first one found wins
	}
	while (len > 0 && (src[len - 1] == '\0' || src[len - 1] == ' ')) {
		len--;
	}
	size_t n = len < size - 1 ? len : size - 1;
	memcpy(dst, src, n);
	dst[n] = '\0';
}

// A variable-length quantity at `*at`, moved past. False past `end`.
static bool read_vlq(const unsigned char *buf, uint32_t end, uint32_t *at, uint32_t *value) {
	uint32_t v = 0;
	for (int i = 0; i < 4; i++) {
		if (*at >= end) {
			return false;
		}
		unsigned char b = buf[(*at)++];
		v = (v << 7) | (b & 0x7F);
		if (!(b & 0x80)) {
			*value = v;
			return true;
		}
	}
	return false;
}

// The meta events of one track, until its first note or its end. A karaoke
// file keeps its song information in text events that start with "@T", and
// they come before the lyrics.
static void scan_track(const unsigned char *trk, uint32_t len, midi_tags_t *t) {
	uint32_t at = 0;
	unsigned char status = 0;
	while (at < len) {
		uint32_t delta;
		if (!read_vlq(trk, len, &at, &delta) || at >= len) {
			return;
		}
		unsigned char b = trk[at];
		if (b == 0xFF) {
			uint32_t size;
			at++;
			if (at >= len) {
				return;
			}
			unsigned char type = trk[at++];
			if (!read_vlq(trk, len, &at, &size) || size > len - at) {
				return;
			}
			const unsigned char *text = trk + at;
			if (type == 0x03) {
				set_text(t->title, t->title_size, text, size);
			} else if (type == 0x01 && size > 2 && text[0] == '@' && text[1] == 'T') {
				if (t->kar_titles == 0) {
					set_text(t->title, t->title_size, text + 2, size - 2);
				} else if (t->kar_titles == 1) {
					set_text(t->artist, t->artist_size, text + 2, size - 2);
				}
				t->kar_titles++;
			} else if (type == 0x2F) {
				return; // end of track
			}
			at += size;
			status = 0;
		} else if (b == 0xF0 || b == 0xF7) {
			uint32_t size;
			at++;
			if (!read_vlq(trk, len, &at, &size) || size > len - at) {
				return;
			}
			at += size;
			status = 0;
		} else {
			if (b & 0x80) {
				status = b;
				at++;
			} else if (!status) {
				return; // running status with nothing to run on: damaged
			}
			if ((status & 0xF0) == 0x90) {
				return; // the music has started; the names come before it
			}
			int data = ((status & 0xF0) == 0xC0 || (status & 0xF0) == 0xD0) ? 1 : 2;
			at += (uint32_t)data;
		}
	}
}

// The first track names the sequence. Format 1 keeps the tempo map and the
// song's name in it; a karaoke file's @T lines are in its second track, which
// is looked at too when the first had nothing.
static void scan_smf(const unsigned char *smf, uint32_t size, midi_tags_t *t) {
	if (size < 14 || memcmp(smf, "MThd", 4) != 0) {
		return;
	}
	uint32_t header = be32(smf + 4);
	if (header > size - 8) {
		return;
	}
	uint32_t at = 8 + header;
	int tracks = (smf[10] << 8) | smf[11];
	for (int i = 0; i < tracks && i < 2 && size - at >= 8; i++) {
		uint32_t len = be32(smf + at + 4);
		if (memcmp(smf + at, "MTrk", 4) != 0 || len > size - at - 8) {
			return;
		}
		scan_track(smf + at + 8, len, t);
		if (t->title[0]) {
			return;
		}
		at += 8 + len;
	}
}

// The INFO list of an RMID: INAM, IART and IGNR, which is where Windows
// writes the name, the artist and the genre.
static bool info_chunk(void *user, const char *id, const unsigned char *data, uint32_t size) {
	midi_tags_t *t = user;
	if (strcmp(id, "LIST") != 0 || size < 4 || memcmp(data, "INFO", 4) != 0) {
		return true;
	}
	uint32_t at = 4;
	while (at + 8 <= size) {
		uint32_t len = le32(data + at + 4);
		if (len > size - at - 8) {
			break;
		}
		const unsigned char *text = data + at + 8;
		if (memcmp(data + at, "INAM", 4) == 0) {
			set_text(t->title, t->title_size, text, len);
		} else if (memcmp(data + at, "IART", 4) == 0) {
			set_text(t->artist, t->artist_size, text, len);
		} else if (memcmp(data + at, "IGNR", 4) == 0) {
			set_text(t->genre, t->genre_size, text, len);
		}
		at += 8 + len + (len & 1);
	}
	return true;
}

bool mididec_tags(const char *filepath, char *title, size_t title_size, char *artist, size_t artist_size, char *genre, size_t genre_size) {
	char dummy[1];
	midi_tags_t t = {
		.title = title_size ? title : dummy,
		.title_size = title_size ? title_size : sizeof(dummy),
		.artist = artist_size ? artist : dummy,
		.artist_size = artist_size ? artist_size : sizeof(dummy),
		.genre = genre_size ? genre : dummy,
		.genre_size = genre_size ? genre_size : sizeof(dummy),
	};
	t.title[0] = t.artist[0] = t.genre[0] = '\0';

	long len = 0;
	unsigned char *buf = read_file(filepath, &len);
	if (!buf) {
		return false;
	}
	span_t smf;
	bool ok = smf_span(buf, len, &smf);
	if (ok) {
		// The RIFF INFO list first: it is what the person who saved the file
		// typed in, where the track name is whatever the sequencer left there.
		riff_chunks(buf, len, info_chunk, &t);
		scan_smf(smf.data, smf.size, &t);
	}
	free(buf);
	return ok;
}

// ---------------------------------------------------------------------------
// the channel view
//
// The decoders being read are kept in a table the interface can look a file
// up in: the one playing and, during a gapless change, the one after it. A
// decoder goes in on its first read and comes out when it is closed. Lock
// order: vis_lock, then a decoder's.
// ---------------------------------------------------------------------------

static pthread_mutex_t vis_lock = PTHREAD_MUTEX_INITIALIZER;
static mididec_t *vis_table[2];

static void vis_show(mididec_t *m) {
	pthread_mutex_lock(&vis_lock);
	if (!m->vis_shown) {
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

static void vis_hide(mididec_t *m) {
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

bool mididec_vis_state(const char *filepath, double seconds, mididec_vis_t *out) {
	if (!filepath || !out) {
		return false;
	}
	bool ok = false;
	pthread_mutex_lock(&vis_lock);
	mididec_t *m = NULL;
	for (int i = 1; i >= 0 && !m; i--) {
		if (vis_table[i] && strcmp(vis_table[i]->path, filepath) == 0) {
			m = vis_table[i];
		}
	}
	if (m) {
		pthread_mutex_lock(&m->lock);
		if (m->vis && m->vis_count > 0 && m->synth) {
			uint64_t frame = seconds > 0.0 ? (uint64_t)(seconds * MIDI_RATE) : 0;
			// The newest note at or before the frame; the oldest one kept
			// when the frame is further back than the ring reaches.
			int oldest = (m->vis_head - m->vis_count + VIS_RING) % VIS_RING;
			const struct vis_note *pick = &m->vis[oldest];
			for (int k = 0; k < m->vis_count; k++) {
				const struct vis_note *n = &m->vis[(oldest + k) % VIS_RING];
				if (n->frame > frame) {
					break;
				}
				pick = n;
			}
			for (int c = 0; c < MIDIDEC_VIS_CHANNELS; c++) {
				out->level[c] = pick->level[c];
				out->used[c] = (pick->used >> c) & 1;
				// The presets are the loaded font's and do not change while
				// a copy of it is held.
				const char *name = tsf_get_presetname(m->synth, pick->preset[c]);
				snprintf(out->instrument[c], sizeof(out->instrument[c]), "%s", name ? name : "");
			}
			out->voices = pick->voices;
			out->max_voices = m->max_voices;
			out->bpm = pick->bpm;
			ok = true;
		}
		pthread_mutex_unlock(&m->lock);
	}
	pthread_mutex_unlock(&vis_lock);
	return ok;
}

// ---------------------------------------------------------------------------
// karaoke lyrics
//
// A .kar file carries its words as text events, a syllable each, in a track
// of their own: "/" in front of a syllable starts a new line, "\\" a new
// verse, and "@" marks the song's information rather than words. Other files
// use lyric events (meta type 5) the same way, or end a line with a newline.
// The events are timed in ticks, so the tempo map -- which may be in another
// track -- turns them into milliseconds, and the result is LRC text, which the
// player's lyrics view already follows line by line.
// ---------------------------------------------------------------------------

typedef struct {
	uint32_t tick;
	uint32_t value; // a tempo: microseconds per quarter note
} tempo_event_t;

typedef struct {
	uint32_t tick;
	uint32_t order; // in the file, to keep syllables of one tick in order
	unsigned char type;
	const unsigned char *text;
	uint32_t len;
} text_event_t;

typedef struct {
	tempo_event_t *tempos;
	int tempo_count, tempo_cap;
	text_event_t *texts;
	int text_count, text_cap;
	uint32_t order;
} smf_events_t;

static bool grow(void **array, int *cap, int count, size_t item) {
	if (count < *cap) {
		return true;
	}
	int bigger = *cap ? *cap * 2 : 64;
	void *p = realloc(*array, (size_t)bigger * item);
	if (!p) {
		return false;
	}
	*array = p;
	*cap = bigger;
	return true;
}

// The tempo changes and the text and lyric events of one track, with the tick
// each falls on.
static void collect_track(const unsigned char *trk, uint32_t len, smf_events_t *ev) {
	uint32_t at = 0, tick = 0;
	unsigned char status = 0;
	while (at < len) {
		uint32_t delta;
		if (!read_vlq(trk, len, &at, &delta) || at >= len) {
			return;
		}
		tick += delta;
		unsigned char b = trk[at];
		if (b == 0xFF) {
			uint32_t size;
			at++;
			if (at >= len) {
				return;
			}
			unsigned char type = trk[at++];
			if (!read_vlq(trk, len, &at, &size) || size > len - at) {
				return;
			}
			if (type == 0x51 && size == 3) {
				if (grow((void **)&ev->tempos, &ev->tempo_cap, ev->tempo_count, sizeof(tempo_event_t))) {
					ev->tempos[ev->tempo_count++] = (tempo_event_t){tick, ((uint32_t)trk[at] << 16) | ((uint32_t)trk[at + 1] << 8) | trk[at + 2]};
				}
			} else if ((type == 0x01 || type == 0x05) && size > 0) {
				if (grow((void **)&ev->texts, &ev->text_cap, ev->text_count, sizeof(text_event_t))) {
					ev->texts[ev->text_count++] = (text_event_t){tick, ev->order++, type, trk + at, size};
				}
			} else if (type == 0x2F) {
				return;
			}
			at += size;
			status = 0;
		} else if (b == 0xF0 || b == 0xF7) {
			uint32_t size;
			at++;
			if (!read_vlq(trk, len, &at, &size) || size > len - at) {
				return;
			}
			at += size;
			status = 0;
		} else {
			if (b & 0x80) {
				status = b;
				at++;
			} else if (!status) {
				return;
			}
			at += ((status & 0xF0) == 0xC0 || (status & 0xF0) == 0xD0) ? 1u : 2u;
		}
	}
}

static int tempo_cmp(const void *a, const void *b) {
	const tempo_event_t *x = a, *y = b;
	return x->tick < y->tick ? -1 : (x->tick > y->tick ? 1 : 0);
}

static int text_cmp(const void *a, const void *b) {
	const text_event_t *x = a, *y = b;
	if (x->tick != y->tick) {
		return x->tick < y->tick ? -1 : 1;
	}
	return x->order < y->order ? -1 : (x->order > y->order ? 1 : 0);
}

// The milliseconds a tick falls at, through the tempo map.
static uint32_t tick_ms(const smf_events_t *ev, uint32_t division, uint32_t tick) {
	double ms = 0.0;
	uint32_t from = 0, tempo = 500000;
	for (int i = 0; i < ev->tempo_count && ev->tempos[i].tick < tick; i++) {
		ms += (double)(ev->tempos[i].tick - from) * tempo / division / 1000.0;
		from = ev->tempos[i].tick;
		tempo = ev->tempos[i].value;
	}
	ms += (double)(tick - from) * tempo / division / 1000.0;
	return (uint32_t)(ms + 0.5);
}

static bool valid_utf8(const unsigned char *p, uint32_t len) {
	uint32_t i = 0;
	while (i < len) {
		unsigned char c = p[i];
		uint32_t more = c < 0x80 ? 0 : ((c & 0xE0) == 0xC0 ? 1 : ((c & 0xF0) == 0xE0 ? 2 : ((c & 0xF8) == 0xF0 ? 3 : 99)));
		if (more == 99 || more >= len - i) {
			return more == 0;
		}
		for (uint32_t k = 1; k <= more; k++) {
			if ((p[i + k] & 0xC0) != 0x80) {
				return false;
			}
		}
		i += more + 1;
	}
	return true;
}

typedef struct {
	char *buf;
	size_t len, cap;
	bool failed;
} text_buf_t;

static void put(text_buf_t *t, const char *s, size_t n) {
	if (t->failed) {
		return;
	}
	if (t->len + n + 1 > t->cap) {
		size_t cap = t->cap ? t->cap * 2 : 1024;
		while (cap < t->len + n + 1) {
			cap *= 2;
		}
		char *p = realloc(t->buf, cap);
		if (!p) {
			t->failed = true;
			return;
		}
		t->buf = p;
		t->cap = cap;
	}
	memcpy(t->buf + t->len, s, n);
	t->len += n;
	t->buf[t->len] = '\0';
}

// A syllable, into the line being built: UTF-8 kept as it is, anything else
// read as Latin-1, which is what karaoke files from the nineties are in.
// Control characters are dropped.
static void put_syllable(text_buf_t *line, const unsigned char *p, uint32_t len, bool utf8) {
	for (uint32_t i = 0; i < len; i++) {
		unsigned char c = p[i];
		if (c < 0x20) {
			continue;
		}
		if (c < 0x80 || utf8) {
			put(line, (const char *)&c, 1);
		} else {
			char two[2] = {(char)(0xC0 | (c >> 6)), (char)(0x80 | (c & 0x3F))};
			put(line, two, 2);
		}
	}
}

static void flush_line(text_buf_t *out, text_buf_t *line, uint32_t ms, bool *open) {
	if (!*open) {
		return;
	}
	char stamp[16];
	snprintf(stamp, sizeof(stamp), "[%02u:%02u.%02u]", ms / 60000, (ms / 1000) % 60, (ms % 1000) / 10);
	put(out, stamp, strlen(stamp));
	// Leading spaces are the gap after the previous line's last syllable.
	size_t skip = 0;
	while (line->buf && skip < line->len && line->buf[skip] == ' ') {
		skip++;
	}
	if (line->buf) {
		put(out, line->buf + skip, line->len - skip);
	}
	put(out, "\n", 1);
	line->len = 0;
	if (line->buf) {
		line->buf[0] = '\0';
	}
	*open = false;
}

char *mididec_lyrics(const char *filepath) {
	long len = 0;
	unsigned char *buf = read_file(filepath, &len);
	if (!buf) {
		return NULL;
	}
	span_t smf;
	char *result = NULL;
	smf_events_t ev = {0};
	if (!smf_span(buf, len, &smf) || smf.size < 14) {
		goto done;
	}
	uint32_t header = be32(smf.data + 4);
	uint32_t division = ((uint32_t)smf.data[12] << 8) | smf.data[13];
	if (header > smf.size - 8 || division == 0 || (division & 0x8000)) {
		goto done; // no tracks to speak of, or SMPTE time: no lyrics
	}
	int tracks = (smf.data[10] << 8) | smf.data[11];
	uint32_t at = 8 + header;
	for (int i = 0; i < tracks && smf.size - at >= 8; i++) {
		uint32_t tlen = be32(smf.data + at + 4);
		if (memcmp(smf.data + at, "MTrk", 4) != 0) {
			break;
		}
		if (tlen > smf.size - at - 8) {
			tlen = smf.size - at - 8;
		}
		collect_track(smf.data + at + 8, tlen, &ev);
		at += 8 + tlen;
	}
	if (ev.text_count == 0) {
		goto done;
	}
	if (ev.tempo_count > 1) {
		qsort(ev.tempos, (size_t)ev.tempo_count, sizeof(tempo_event_t), tempo_cmp);
	}
	qsort(ev.texts, (size_t)ev.text_count, sizeof(text_event_t), text_cmp);

	// Lyric events when the file has them -- they are meant to be sung.
	// Otherwise the text events, but only a karaoke file's: plain text events
	// are just as often a copyright line or a track's notes.
	int lyric_events = 0, kar_marks = 0;
	for (int i = 0; i < ev.text_count; i++) {
		if (ev.texts[i].type == 0x05) {
			lyric_events++;
		} else if (ev.texts[i].text[0] == '/' || ev.texts[i].text[0] == '\\' || ev.texts[i].text[0] == '@') {
			kar_marks++;
		}
	}
	unsigned char type = lyric_events > 0 ? 0x05 : 0x01;
	if (type == 0x01 && kar_marks == 0) {
		goto done;
	}

	text_buf_t out = {0}, line = {0};
	bool open = false;
	uint32_t line_ms = 0;
	int lines = 0;
	for (int i = 0; i < ev.text_count; i++) {
		const text_event_t *t = &ev.texts[i];
		if (t->type != type) {
			continue;
		}
		const unsigned char *p = t->text;
		uint32_t n = t->len;
		if (type == 0x01 && p[0] == '@') {
			continue; // @T title, @L language, @I information: not words
		}
		uint32_t ms = tick_ms(&ev, division, t->tick);
		if (p[0] == '/' || p[0] == '\\') {
			bool verse = p[0] == '\\';
			flush_line(&out, &line, line_ms, &open);
			if (verse && lines > 0) {
				// An empty timed line: the pause between two verses.
				char stamp[16];
				snprintf(stamp, sizeof(stamp), "[%02u:%02u.%02u]\n", ms / 60000, (ms / 1000) % 60, (ms % 1000) / 10);
				put(&out, stamp, strlen(stamp));
			}
			p++;
			n--;
		}
		bool ends = n > 0 && (p[n - 1] == '\r' || p[n - 1] == '\n');
		if (n > 0) {
			if (!open) {
				open = true;
				line_ms = ms;
				lines++;
			}
			put_syllable(&line, p, n, valid_utf8(p, n));
		}
		if (ends) {
			flush_line(&out, &line, line_ms, &open);
		}
		if (open && line.len == 0) {
			open = false; // a syllable of nothing but control characters
			lines--;
		}
	}
	// The last line, and the flushes above, each stamped with when it began.
	if (open) {
		flush_line(&out, &line, line_ms, &open);
	}
	free(line.buf);
	if (out.failed || lines == 0) {
		free(out.buf);
	} else {
		result = out.buf;
	}

done:
	free(ev.tempos);
	free(ev.texts);
	free(buf);
	return result;
}
