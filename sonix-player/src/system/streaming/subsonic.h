#ifndef SUBSONIC_H
#define SUBSONIC_H

// A client for a Subsonic server -- Navidrome first of all, and anything else
// that speaks the Subsonic API (Gonic, Airsonic, Ampache, Jellyfin through its
// plugin): your own library, streamed over the network.
//
// Shaped like qobuz.h, so the page that browses it (navidromepage.c) is the
// Qobuz page's twin: the same lists, the same download-then-play cache
// (subsoniccache.h), the same prefetching. Everything here BLOCKS on the
// network and must be called from a worker thread.
//
// Sign-in is the Subsonic token scheme: every request carries the user name,
// a fresh random salt and md5(password + salt), never the password itself. The
// password is kept in the config (lightly scrambled, not encrypted) because the
// scheme needs it to make the token.

#include <stdbool.h>
#include <stddef.h>

// What is asked of the server for playback.
typedef enum {
	SUBSONIC_FORMAT_ORIGINAL = 0, // the file as it is on the server (FLAC stays FLAC)
	SUBSONIC_FORMAT_AUTO = 1,	  // the original while the network keeps up, else a smaller stream
								  // the server converts (MP3 320); older settings 1 and 2 land here
} subsonic_format_t;

int subsonic_get_format(void);
void subsonic_set_format(int format);

#define SUBSONIC_ID_MAX 72
#define SUBSONIC_TITLE_MAX 200
#define SUBSONIC_NAME_MAX 128
#define SUBSONIC_URL_MAX 768

typedef struct {
	long id;				   // the cache's number for it: a hash of `sid`
	char sid[SUBSONIC_ID_MAX]; // the server's id
	char title[SUBSONIC_TITLE_MAX];
	char artist[SUBSONIC_NAME_MAX];
	char album[SUBSONIC_TITLE_MAX];
	char album_id[SUBSONIC_ID_MAX]; // to reopen the album the track comes from
	char cover[SUBSONIC_URL_MAX];	// the cover's address, ready to fetch
	char suffix[12];				// "flac", "mp3"... of the file on the server
	int duration;					// seconds
	int track_number;
	bool hires;
	bool streamable; // always true; kept for the page's sake (qobuz.h has it)
	bool starred;
	int rating; // the user's, in whole stars 0-5 (the Subsonic API has no halves)
	int bit_depth;
	int sample_rate; // Hz
	long size;		 // bytes, of the file as the server keeps it; 0 when not said
	int bit_rate;	 // kbps, of that file; 0 when not said
} subsonic_track_t;

typedef struct {
	long id;
	char id_text[SUBSONIC_ID_MAX];
	char title[SUBSONIC_TITLE_MAX];
	char artist[SUBSONIC_NAME_MAX];
	char cover[SUBSONIC_URL_MAX];
	char released[16]; // the year
	int track_count;
	bool hires;
	bool starred;
} subsonic_album_t;

typedef struct {
	long id;
	char id_text[SUBSONIC_ID_MAX];
	char name[SUBSONIC_NAME_MAX];
	char image[SUBSONIC_URL_MAX];
	int album_count;
	char index[8]; // the letter of the server's index it is filed under ("B" for "The Beatles"), "" when none
} subsonic_artist_t;

typedef struct {
	long id;
	char id_text[SUBSONIC_ID_MAX];
	char name[SUBSONIC_TITLE_MAX];
	char owner[SUBSONIC_NAME_MAX];
	char image[SUBSONIC_URL_MAX];
	int track_count;
} subsonic_playlist_t;

void subsonic_init(void);
bool subsonic_logged_in(void);
const char *subsonic_display_name(void); // "user @ host", empty when not signed in
const char *subsonic_server(void);		 // the address as saved, for the sign-in page

// Checks the server and the account (ping) and keeps them on success.
bool subsonic_login(const char *server, const char *username, const char *password);
// Signs out of the server in use and forgets it; with other servers saved,
// the first of them is in use afterwards (subsonic_logged_in() says which).
void subsonic_logout(void);

// Every server signed in to is kept (a sign-in adds it, or updates it), and
// one of them is in use: the lists, the stars and the downloads are its.
#define SUBSONIC_ACCOUNTS_MAX 8
typedef struct {
	char label[SUBSONIC_NAME_MAX + 64]; // "user @ host"
	char kind[32];						// as subsonic_server_kind(), "" unknown
	char type[24];						// the product picked when adding it, "" other
	int format;							// SUBSONIC_FORMAT_*, this server's own
	bool scrobble;						// plays are sent to it
	bool az_pinned;						// its A-Z strip stays on screen
	bool rating;						// its ratings are on: shown and set (player stars, row badges, Rate)
	bool active;						// the one in use
} subsonic_account_t;
int subsonic_accounts(subsonic_account_t *out, int max);
// Uses saved account `index` from now on, without asking the server anything.
bool subsonic_account_use(int index);
// A saved server's own settings: the download quality and whether plays are
// sent to it. Take effect at once when it is the one in use.
bool subsonic_account_settings(int index, int format, bool scrobble);
// Forgets saved server `index`; for the one in use, as subsonic_logout().
bool subsonic_account_remove(int index);

// The two display switches of a server's settings.
typedef enum {
	SUBSONIC_FLAG_AZ_PINNED, // the A-Z strip beside Albums and Artists stays on screen
	SUBSONIC_FLAG_RATING,	 // its ratings are on: shown and set in the player and the lists
} subsonic_flag_t;
bool subsonic_account_set_flag(int index, subsonic_flag_t flag, bool on);
// The account in use's.
bool subsonic_az_pinned(void);
bool subsonic_player_rating(void);
// The product the server in use was added as ("navidrome", "jellyfin"...).
void subsonic_set_active_type(const char *type);
// What the signed-in server says it is, in lower case ("navidrome", "gonic",
// "airsonic-advanced"...), or "" when it does not say or nobody is signed in.
void subsonic_server_kind(char *out, size_t size);
const char *subsonic_last_error(void);

// The lists. Each fills `out` with up to `max` entries starting at `offset`
// and returns how many, or -1 on error (subsonic_last_error() says why).
//
// `type` is one of getAlbumList2's: "alphabeticalByName", "newest", "recent",
// "frequent", "random", "starred".
int subsonic_album_list(const char *type, int offset, subsonic_album_t *out, int max);
int subsonic_artists(int offset, subsonic_artist_t *out, int max);
// Where each letter starts among all artists, in the order subsonic_artists()
// lists them: firsts[bucket] is the offset of the first artist whose index
// letter (the server's own, as `bucket_of` files it) is that one, -1 for a
// letter none starts with. Returns how many artists
// there are, or -1.
int subsonic_artist_firsts(int (*bucket_of)(const char *name), int *firsts, int buckets);
int subsonic_artist_albums(const char *artist_id, int offset, subsonic_album_t *out, int max);
int subsonic_album_tracks(const char *album_id, int offset, subsonic_track_t *out, int max);
int subsonic_playlists(int offset, subsonic_playlist_t *out, int max);
int subsonic_playlist_tracks(const char *playlist_id, int offset, subsonic_track_t *out, int max);
int subsonic_starred_tracks(int offset, subsonic_track_t *out, int max);
int subsonic_search_tracks(const char *query, int offset, subsonic_track_t *out, int max);
int subsonic_search_albums(const char *query, int offset, subsonic_album_t *out, int max);
int subsonic_search_artists(const char *query, int offset, subsonic_artist_t *out, int max);

// Where to download `track` from in the chosen format, and what its file will
// be called by: the suffix of the original, or "mp3" when transcoding. The
// address carries a token and is good for one request.
bool subsonic_track_url(const subsonic_track_t *track, char *url, size_t url_size, char *mime, size_t mime_size);

// The address of the original file, whatever the quality chosen: for a
// download, which is always the original. Good for as long as the account.
bool subsonic_track_url_original(const subsonic_track_t *track, char *url, size_t url_size);

// The extension the cache will give `track` in the chosen format -- known
// before asking the server, so a whole queue can be named at once.
const char *subsonic_track_mime(const subsonic_track_t *track);

// Tells the server a track is being listened to (`submission` false: "now
// playing") or was listened to (true: counts as a play, on Navidrome too).
bool subsonic_scrobble(const char *track_sid, bool submission);

// Stars or unstars a track or an album (Navidrome's favourites).
bool subsonic_star_track(const char *track_sid, bool starred);
bool subsonic_star_album(const char *album_id, bool starred);

// Whether a track is starred on the server, as far as this session knows: from
// the lists it came in, and the stars given since. False when nothing is known.
// Any thread.
bool subsonic_starred_known(const char *sid, bool *starred);
void subsonic_note_starred(const char *sid, bool starred);

// The user's rating of a track on the server, in whole stars: 1-5, 0 to take
// it away (setRating). The known one comes from the lists and the ratings given
// since, -1 when nothing is known. Any thread.
// Adds a track to one of the user's playlists on the server, or makes a new
// playlist holding it (updatePlaylist / createPlaylist).
bool subsonic_playlist_add(const char *playlist_id, const char *song_sid);
bool subsonic_playlist_create(const char *name, const char *song_sid);
bool subsonic_set_rating(const char *track_sid, int stars);
int subsonic_rating_known(const char *sid);
void subsonic_note_rating(const char *sid, int stars);

// A track's lyrics from the server, as text for lyrics_from_text(): the timed
// ones of OpenSubsonic's getLyricsBySongId (Navidrome) as LRC when there are
// some, else the plain text of getLyrics by artist and title. NULL when the
// server has none. Blocks on the network: not on the interface thread.
char *subsonic_lyrics_text(const char *sid, const char *artist, const char *title);

// What a download measured at its start, for Auto: the bytes per second the
// network gave, those the track needed, and whether it was a converted stream.
// Any thread.
void subsonic_note_link_speed(double measured, double required, bool converted);

// The cache's number for a server id (see subsonic_track_t.id).
long subsonic_cache_id(const char *sid);

#endif /* SUBSONIC_H */
