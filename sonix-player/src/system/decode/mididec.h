#ifndef MIDI_DECODE_H
#define MIDI_DECODE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Standard MIDI files: .mid, .midi, .kar (karaoke, the same format) and .rmi
// (a MIDI file inside a RIFF wrapper). They are rendered here with a SoundFont,
// through TinySoundFont and TinyMidiLoader, two single-header MIT libraries
// kept under tsf/.
//
// A MIDI file holds notes and no sound, so a SoundFont (.sf2, or .sf3 with
// compressed samples) has to be on the card. The first one found is used:
//
//   1. one named like the song, beside it: "song.mid" plays with "song.sf2";
//   2. any SoundFont in the song's folder, the first by name;
//   3. in the SoundFonts folder at the root of the card: the one chosen in
//      Music > MIDI while it is there, the first by name otherwise.
//
// That way a folder of game music can carry its own instruments, and
// everything else uses one general MIDI set.
//
// The SoundFont is only loaded when the track is actually read: opening a
// file to learn its length -- the library scan does that for every track --
// parses the MIDI data and nothing more. While one MIDI track is playing and
// the next is being opened, the SoundFont is shared rather than loaded twice.
//
// What comes out is 44.1 kHz stereo, 16 bit, and as long as
// mididec_total_frames() says: the notes, plus a short tail for the last ones
// to fade.

typedef struct mididec mididec_t;

// True for the extensions above.
bool mididec_handles_name(const char *name);

// The card root, under which the SoundFonts folder is looked for. Set at start
// and on every card change, like the root of the Game Boy library: SoundFonts
// are the user's files and live where the music lives.
void mididec_set_root(const char *sd_root);

// NULL when the file is not a MIDI file TinyMidiLoader reads, or holds no
// notes; the reason goes to the log.
mididec_t *mididec_open(const char *filepath);
void mididec_close(mididec_t *m);

int mididec_channels(const mididec_t *m);
int mididec_sample_rate(const mididec_t *m);
uint64_t mididec_total_frames(const mididec_t *m);

// Interleaved stereo frames. Fewer than asked only at the end of the track, or
// when the SoundFont could not be loaded (then none at all).
uint64_t mididec_read_s16(mididec_t *m, uint64_t frames, short *out);

// Exact to the frame. The song is replayed from its start up to the frame
// without sound: program changes, controllers and pitch bends are applied, the
// notes are not.
bool mididec_seek(mididec_t *m, uint64_t frame);

// Reverb and chorus (see midifx.h), in percent, 0 for off, in steps of
// MIDIDEC_LEVEL_STEP. They apply from the next block played, and persist in
// the config. A song asks for each per channel (CC91, CC93); these say how
// much of what it asks for is heard. Load once at start, after the config.
#define MIDIDEC_LEVEL_STEP 10
#define MIDIDEC_LEVEL_MAX 100
#define MIDIDEC_REVERB_DEFAULT 50
#define MIDIDEC_CHORUS_DEFAULT 50
void mididec_settings_load(void);
int mididec_get_reverb(void);
int mididec_get_chorus(void);
void mididec_set_reverb(int percent);
void mididec_set_chorus(int percent);

// The most voices sounding at once. Fewer is less of the processor; past it
// the voice furthest into its release gives way to a new note. Applies from
// the next song.
// clang-format off
#define MIDIDEC_POLYPHONY_CHOICES {24, 32, 48, 64}
// clang-format on
#define MIDIDEC_POLYPHONY_COUNT 4
#define MIDIDEC_POLYPHONY_DEFAULT 48
int mididec_get_polyphony(void);
void mididec_set_polyphony(int voices);

// How the meters of the channel view move, in milliseconds (vumeter.h).
int mididec_get_vu_attack(void);
void mididec_set_vu_attack(int ms);
int mididec_get_vu_decay(void);
void mididec_set_vu_decay(int ms);

// Whether the player shows the channels (midiview.h) in place of the cover.
// On unless switched off.
bool mididec_get_channel_view(void);
void mididec_set_channel_view(bool on);

// ---------------------------------------------------------------------------
// The channel view
//
// While a MIDI file is being read the decoder notes, every few hundredths of
// a second, how loud each of the 16 channels is and which instrument it
// plays. The player asks for the note that matches the second it is showing,
// which is behind what has been decoded by however much audio is buffered.
// ---------------------------------------------------------------------------

#define MIDIDEC_VIS_CHANNELS 16

typedef struct {
	uint8_t level[MIDIDEC_VIS_CHANNELS];	   // 0..255, on a decibel scale
	bool used[MIDIDEC_VIS_CHANNELS];		   // has played a note so far
	char instrument[MIDIDEC_VIS_CHANNELS][24]; // the SoundFont's preset name
	int voices, max_voices;					   // sounding now, and the most there can be
	int bpm;								   // the tempo now
} mididec_vis_t;

// The state of the decoder reading `filepath` at `seconds` into it. False
// when no decoder is reading it, or it has noted nothing yet.
bool mididec_vis_state(const char *filepath, double seconds, mididec_vis_t *out);

// The words of a karaoke file (.kar, or any MIDI file with lyric events) as
// LRC text, a line per sung line, each stamped with when it starts. Malloc'd;
// NULL when the file has none.
char *mididec_lyrics(const char *filepath);

// The SoundFont that would play `filepath`, by the rules above. False when
// there is none, which the caller reports: without one there is nothing to
// hear.
bool mididec_find_soundfont(const char *filepath, char *out, size_t size);

// The SoundFont chosen in Music > MIDI: a file name in the card's SoundFonts
// folder, or "" for the first there by name. A SoundFont beside the song
// still comes first (mididec_find_soundfont). Persists in the config; applies
// from the next song.
void mididec_get_soundfont(char *out, size_t size);
void mididec_set_soundfont(const char *name);

typedef struct {
	char name[128]; // the file name
	int size_mb;	// of the file
	int need_mb;	// of memory, loaded
	bool fits;		// in what can be had now (the font loaded counts as free)
	bool loaded;	// the one loaded now
} mididec_soundfont_t;

// The SoundFonts in the card's SoundFonts folder, by name, up to `max`, each
// with what it would take. Reads every font's headers: for the settings page,
// not for playback. `free_mb` is what there is to load into, -1 when there is
// no telling.
int mididec_list_soundfonts(mididec_soundfont_t *out, int max, int *free_mb);

// Whether the SoundFont at `path` can be loaded with the memory available now:
// what loading it would take at its peak, worked out from its headers, must
// fit in MemAvailable with room to spare for the rest of the player. A font
// that does not fit is not even tried -- on 64 MB a load that runs out ends
// with the kernel killing the player. The font already loaded always fits.
// `need_mb` and `free_mb`, either may be NULL, say how much it would take and
// how much there is.
bool mididec_soundfont_fits(const char *path, int *need_mb, int *free_mb);

// What the file says about itself, for the library: the sequence name (the
// first track's name event), or for a karaoke file its @T lines, or for an .rmi
// the RIFF INFO list. Every field is left empty that the file does not fill.
// False when the file is not a MIDI file.
bool mididec_tags(const char *filepath, char *title, size_t title_size, char *artist, size_t artist_size, char *genre, size_t genre_size);

#endif /* MIDI_DECODE_H */
