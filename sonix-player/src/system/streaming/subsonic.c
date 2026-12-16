// A client for a Subsonic server (Navidrome) -- see subsonic.h.
#include "subsonic.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "src/system/core/config.h"
#include "src/system/core/json.h"
#include "src/system/core/lang.h"
#include "src/system/core/md5.h"
#include "src/system/net/http.h"

#define SUBSONIC_API_VERSION "1.16.1"
#define SUBSONIC_CLIENT "Sonix"
#define SUBSONIC_TIMEOUT_SECS 15
// A big playlist or a long artist list is a few hundred kilobytes of JSON.
#define SUBSONIC_BODY_LIMIT (4 * 1024 * 1024)
// The size asked of getCoverArt for list rows and for the player.
#define SUBSONIC_COVER_PX 600

static char server[256]; // "http://host:4533", no trailing slash
static char user[128];
static char password[128];
static char display_name[SUBSONIC_NAME_MAX + 64];
// What the server says it is ("navidrome", "gonic"...: the OpenSubsonic
// "type" every answer carries), "" when it says nothing. Noted from any answer,
// so a server signed in to before this was kept still gets named; read by the
// interface while the workers write it, hence the lock.
static char server_kind[32];
static pthread_mutex_t kind_lock = PTHREAD_MUTEX_INITIALIZER;
static int format = SUBSONIC_FORMAT_AUTO;
static bool scrobble_on = true;	  // the account in use sends what is played
static bool az_pinned_on = false; // the A-Z strip stays on screen (the account in use)
static bool rating_on = true;	  // its ratings are on: shown and set (player stars, row badges, Rate)

static __thread char last_error[256];

const char *subsonic_last_error(void) { return last_error; }

static void set_error(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static void set_error(const char *fmt, ...) {
	va_list args;
	va_start(args, fmt);
	vsnprintf(last_error, sizeof(last_error), fmt, args);
	va_end(args);
}

// ---------------------------------------------------------------------------
// the saved account
//
// The password is needed in the clear to make each request's token, so it is
// kept -- XORed with a fixed key and written as hex, which keeps it from being
// read at a glance in the config file and is no protection beyond that.
// ---------------------------------------------------------------------------

static const char SCRAMBLE[] = "sonix-subsonic";

static void scramble(const char *in, char *out, size_t size) {
	size_t n = strlen(in);
	if (size < n * 2 + 1) {
		out[0] = '\0';
		return;
	}
	for (size_t i = 0; i < n; i++) {
		snprintf(out + i * 2, 3, "%02x", (unsigned char)in[i] ^ (unsigned char)SCRAMBLE[i % (sizeof(SCRAMBLE) - 1)]);
	}
	out[n * 2] = '\0';
}

static void unscramble(const char *in, char *out, size_t size) {
	size_t n = strlen(in) / 2;
	if (size < n + 1) {
		out[0] = '\0';
		return;
	}
	for (size_t i = 0; i < n; i++) {
		unsigned int byte = 0;
		sscanf(in + i * 2, "%2x", &byte);
		out[i] = (char)(byte ^ (unsigned char)SCRAMBLE[i % (sizeof(SCRAMBLE) - 1)]);
	}
	out[n] = '\0';
}

static void make_display_name(void) {
	const char *host = strstr(server, "://");
	host = host ? host + 3 : server;
	// A long name and address are cut to what the row can show anyway.
	snprintf(display_name, sizeof(display_name), "%.60s @ %.120s", user, host);
}

// ---------------------------------------------------------------------------
// the saved accounts
// ---------------------------------------------------------------------------
//
// Every server signed in to is kept, [subsonic] a<N>_server, _user, _secret
// and _kind for N below "accounts"; the one in use is also server, user,
// secret and kind, as it was before there was a list. Interface thread, and
// the sign-in worker.

typedef struct {
	char server[sizeof(server)];
	char user[sizeof(user)];
	char secret[2 * sizeof(password) + 1];
	char kind[sizeof(server_kind)];
	char type[24]; // the product chosen when it was added: "navidrome", "jellyfin"... "" other
	int format;	   // SUBSONIC_FORMAT_*
	bool scrobble;
	bool az_pinned;
	bool rating;
} account_t;

static void account_key(char *out, size_t size, int i, const char *field) { snprintf(out, size, "a%d_%s", i, field); }

static int accounts_read(account_t *out) {
	int n = (int)config_get_int("subsonic", "accounts", 0);
	n = n < 0 ? 0 : n > SUBSONIC_ACCOUNTS_MAX ? SUBSONIC_ACCOUNTS_MAX : n;
	char key[32];
	for (int i = 0; i < n; i++) {
		account_key(key, sizeof(key), i, "server");
		snprintf(out[i].server, sizeof(out[i].server), "%s", config_get("subsonic", key, ""));
		account_key(key, sizeof(key), i, "user");
		snprintf(out[i].user, sizeof(out[i].user), "%s", config_get("subsonic", key, ""));
		account_key(key, sizeof(key), i, "secret");
		snprintf(out[i].secret, sizeof(out[i].secret), "%s", config_get("subsonic", key, ""));
		account_key(key, sizeof(key), i, "kind");
		snprintf(out[i].kind, sizeof(out[i].kind), "%s", config_get("subsonic", key, ""));
		account_key(key, sizeof(key), i, "type");
		snprintf(out[i].type, sizeof(out[i].type), "%s", config_get("subsonic", key, ""));
		account_key(key, sizeof(key), i, "format");
		out[i].format = (int)config_get_int("subsonic", key, SUBSONIC_FORMAT_AUTO);
		if (out[i].format != SUBSONIC_FORMAT_ORIGINAL) {
			out[i].format = SUBSONIC_FORMAT_AUTO; // the MP3 choices of before included
		}
		account_key(key, sizeof(key), i, "scrobble");
		out[i].scrobble = config_get_bool("subsonic", key, true);
		account_key(key, sizeof(key), i, "az_pinned");
		out[i].az_pinned = config_get_bool("subsonic", key, false);
		account_key(key, sizeof(key), i, "rating");
		out[i].rating = config_get_bool("subsonic", key, true);
	}
	return n;
}

static void accounts_write(const account_t *a, int n) {
	int before = (int)config_get_int("subsonic", "accounts", 0);
	char key[32];
	for (int i = 0; i < SUBSONIC_ACCOUNTS_MAX && (i < n || i < before); i++) {
		static const char *const FIELDS[] = {"server", "user", "secret", "kind", "type"};
		for (int f = 0; f < 5; f++) {
			const char *value = "";
			if (i < n) {
				value = f == 0 ? a[i].server : f == 1 ? a[i].user : f == 2 ? a[i].secret : f == 3 ? a[i].kind : a[i].type;
			}
			account_key(key, sizeof(key), i, FIELDS[f]);
			config_set("subsonic", key, value);
		}
		account_key(key, sizeof(key), i, "format");
		config_set_int("subsonic", key, i < n ? a[i].format : SUBSONIC_FORMAT_ORIGINAL);
		account_key(key, sizeof(key), i, "scrobble");
		config_set_bool("subsonic", key, i < n ? a[i].scrobble : true);
		account_key(key, sizeof(key), i, "az_pinned");
		config_set_bool("subsonic", key, i < n ? a[i].az_pinned : false);
		account_key(key, sizeof(key), i, "rating");
		config_set_bool("subsonic", key, i < n ? a[i].rating : true);
	}
	config_set_int("subsonic", "accounts", n);
	config_save();
}

static int accounts_find(const account_t *a, int n, const char *srv, const char *usr) {
	for (int i = 0; i < n; i++) {
		if (strcmp(a[i].server, srv) == 0 && strcmp(a[i].user, usr) == 0) {
			return i;
		}
	}
	return -1;
}

// The account in use into the list: updated where it is, added at the end
// otherwise (the oldest goes when the list is full).
static void account_keep_current(void) {
	if (!subsonic_logged_in()) {
		return;
	}
	account_t list[SUBSONIC_ACCOUNTS_MAX];
	int n = accounts_read(list);
	int at = accounts_find(list, n, server, user);
	if (at < 0) {
		if (n == SUBSONIC_ACCOUNTS_MAX) {
			memmove(list, list + 1, (size_t)(n - 1) * sizeof(list[0]));
			n--;
		}
		at = n++;
		memset(&list[at], 0, sizeof(list[at]));
		list[at].format = format;
		list[at].scrobble = true;
		list[at].rating = true;
	}
	snprintf(list[at].server, sizeof(list[at].server), "%s", server);
	snprintf(list[at].user, sizeof(list[at].user), "%s", user);
	scramble(password, list[at].secret, sizeof(list[at].secret));
	pthread_mutex_lock(&kind_lock);
	snprintf(list[at].kind, sizeof(list[at].kind), "%s", server_kind);
	pthread_mutex_unlock(&kind_lock);
	accounts_write(list, n);
}

static void known_clear(void);

// Makes `a` the account in use, without asking the server anything.
static void account_load(const account_t *a) {
	snprintf(server, sizeof(server), "%s", a->server);
	snprintf(user, sizeof(user), "%s", a->user);
	unscramble(a->secret, password, sizeof(password));
	pthread_mutex_lock(&kind_lock);
	snprintf(server_kind, sizeof(server_kind), "%s", a->kind);
	pthread_mutex_unlock(&kind_lock);
	config_set("subsonic", "server", server);
	config_set("subsonic", "user", user);
	config_set("subsonic", "secret", a->secret);
	config_set("subsonic", "kind", a->kind);
	format = a->format;
	scrobble_on = a->scrobble;
	az_pinned_on = a->az_pinned;
	rating_on = a->rating;
	config_set_int("subsonic", "format", format);
	config_save();
	make_display_name();
	known_clear(); // another server's ids
}

// The index of the account in use in `list`, -1 for none.
static int active_index(const account_t *list, int n) { return subsonic_logged_in() ? accounts_find(list, n, server, user) : -1; }

int subsonic_accounts(subsonic_account_t *out, int max) {
	account_t list[SUBSONIC_ACCOUNTS_MAX];
	int n = accounts_read(list);
	int got = 0;
	for (int i = 0; i < n && got < max; i++) {
		const char *host = strstr(list[i].server, "://");
		host = host ? host + 3 : list[i].server;
		snprintf(out[got].label, sizeof(out[got].label), "%.60s @ %.120s", list[i].user, host);
		snprintf(out[got].kind, sizeof(out[got].kind), "%s", list[i].kind);
		snprintf(out[got].type, sizeof(out[got].type), "%s", list[i].type);
		out[got].format = list[i].format;
		out[got].scrobble = list[i].scrobble;
		out[got].az_pinned = list[i].az_pinned;
		out[got].rating = list[i].rating;
		out[got].active = subsonic_logged_in() && strcmp(list[i].server, server) == 0 && strcmp(list[i].user, user) == 0;
		got++;
	}
	return got;
}

bool subsonic_account_use(int index) {
	account_t list[SUBSONIC_ACCOUNTS_MAX];
	int n = accounts_read(list);
	if (index < 0 || index >= n) {
		return false;
	}
	account_load(&list[index]);
	printf("subsonic: switched to %s\n", server);
	return subsonic_logged_in();
}

bool subsonic_account_settings(int index, int fmt, bool scrobble) {
	account_t list[SUBSONIC_ACCOUNTS_MAX];
	int n = accounts_read(list);
	if (index < 0 || index >= n || fmt < SUBSONIC_FORMAT_ORIGINAL || fmt > SUBSONIC_FORMAT_AUTO) {
		return false;
	}
	list[index].format = fmt;
	list[index].scrobble = scrobble;
	accounts_write(list, n);
	if (index == active_index(list, n)) {
		format = fmt;
		scrobble_on = scrobble;
		config_set_int("subsonic", "format", format);
		config_save();
	}
	return true;
}

bool subsonic_account_set_flag(int index, subsonic_flag_t flag, bool on) {
	account_t list[SUBSONIC_ACCOUNTS_MAX];
	int n = accounts_read(list);
	if (index < 0 || index >= n) {
		return false;
	}
	if (flag == SUBSONIC_FLAG_AZ_PINNED) {
		list[index].az_pinned = on;
	} else {
		list[index].rating = on;
	}
	accounts_write(list, n);
	if (index == active_index(list, n)) {
		az_pinned_on = list[index].az_pinned;
		rating_on = list[index].rating;
	}
	return true;
}

bool subsonic_az_pinned(void) { return az_pinned_on; }
bool subsonic_player_rating(void) { return rating_on; }

void subsonic_set_active_type(const char *type) {
	account_t list[SUBSONIC_ACCOUNTS_MAX];
	int n = accounts_read(list);
	int at = active_index(list, n);
	if (at >= 0) {
		snprintf(list[at].type, sizeof(list[at].type), "%s", type ? type : "");
		accounts_write(list, n);
	}
}

bool subsonic_account_remove(int index) {
	account_t list[SUBSONIC_ACCOUNTS_MAX];
	int n = accounts_read(list);
	if (index < 0 || index >= n) {
		return false;
	}
	if (index == active_index(list, n)) {
		subsonic_logout(); // forgets it, and moves to the next one if any
		return true;
	}
	memmove(list + index, list + index + 1, (size_t)(n - index - 1) * sizeof(list[0]));
	accounts_write(list, n - 1);
	return true;
}

void subsonic_init(void) {
	snprintf(server, sizeof(server), "%s", config_get("subsonic", "server", ""));
	snprintf(user, sizeof(user), "%s", config_get("subsonic", "user", ""));
	unscramble(config_get("subsonic", "secret", ""), password, sizeof(password));
	format = (int)config_get_int("subsonic", "format", SUBSONIC_FORMAT_AUTO);
	if (format != SUBSONIC_FORMAT_ORIGINAL) {
		format = SUBSONIC_FORMAT_AUTO;
	}
	if (subsonic_logged_in()) {
		make_display_name();
		snprintf(server_kind, sizeof(server_kind), "%s", config_get("subsonic", "kind", ""));
		account_keep_current(); // a build before the list kept just this one
		account_t list[SUBSONIC_ACCOUNTS_MAX];
		int n = accounts_read(list);
		int at = active_index(list, n);
		if (at >= 0) {
			format = list[at].format;
			scrobble_on = list[at].scrobble;
			az_pinned_on = list[at].az_pinned;
			rating_on = list[at].rating;
		}
	}
	printf("subsonic: %s\n", subsonic_logged_in() ? "saved account" : "no account");
}

bool subsonic_logged_in(void) { return server[0] && user[0] && password[0]; }
const char *subsonic_display_name(void) { return subsonic_logged_in() ? display_name : ""; }
const char *subsonic_server(void) { return server; }

int subsonic_get_format(void) { return format; }

void subsonic_set_format(int wanted) {
	if (wanted < SUBSONIC_FORMAT_ORIGINAL || wanted > SUBSONIC_FORMAT_AUTO) {
		return;
	}
	format = wanted;
	config_set_int("subsonic", "format", format);
	config_save();
	account_t list[SUBSONIC_ACCOUNTS_MAX];
	int n = accounts_read(list);
	int at = active_index(list, n);
	if (at >= 0) {
		list[at].format = wanted;
		accounts_write(list, n);
	}
}

void subsonic_server_kind(char *out, size_t size) {
	pthread_mutex_lock(&kind_lock);
	snprintf(out, size, "%s", subsonic_logged_in() ? server_kind : "");
	pthread_mutex_unlock(&kind_lock);
}

static void set_kind(const char *kind) {
	pthread_mutex_lock(&kind_lock);
	bool changed = strcmp(server_kind, kind) != 0;
	if (changed) {
		snprintf(server_kind, sizeof(server_kind), "%s", kind);
	}
	pthread_mutex_unlock(&kind_lock);
	if (changed) {
		config_set("subsonic", "kind", kind);
		config_save();
		printf("subsonic: the server is %s\n", kind[0] ? kind : "not saying what it is");
		// And in the list, where the account is there already (a sign-in adds
		// it, kind and all, once the ping has answered).
		account_t list[SUBSONIC_ACCOUNTS_MAX];
		int n = accounts_read(list);
		int at = accounts_find(list, n, server, user);
		if (at >= 0) {
			snprintf(list[at].kind, sizeof(list[at].kind), "%s", kind);
			accounts_write(list, n);
		}
	}
}

void subsonic_logout(void) {
	// Off the list; with another server left on it, that one is used now.
	account_t list[SUBSONIC_ACCOUNTS_MAX];
	int n = accounts_read(list);
	int at = accounts_find(list, n, server, user);
	if (at >= 0) {
		memmove(list + at, list + at + 1, (size_t)(n - at - 1) * sizeof(list[0]));
		n--;
		accounts_write(list, n);
	}
	if (n > 0) {
		account_load(&list[0]);
		printf("subsonic: signed out; now %s\n", server);
		return;
	}
	known_clear();
	password[0] = '\0';
	display_name[0] = '\0';
	set_kind("");
	config_set("subsonic", "secret", "");
	config_save();
	printf("subsonic: signed out\n");
}

long subsonic_cache_id(const char *sid) {
	// FNV-1a folded to a positive long: the cache names files by number. Two
	// ids sharing a number would have to both be in the cache at once to
	// matter, among a few hundred files.
	uint32_t h = 2166136261u;
	for (const unsigned char *p = (const unsigned char *)(sid ? sid : ""); *p; p++) {
		h ^= *p;
		h *= 16777619u;
	}
	long id = (long)(h & 0x7fffffff);
	return id ? id : 1;
}

// ---------------------------------------------------------------------------
// making a request
// ---------------------------------------------------------------------------

// The authentication part of every address: user, salt, token, version,
// client, format.
static void auth_query(char *out, size_t size) {
	char salt[17];
	static const char HEX[] = "0123456789abcdef";
	static unsigned int counter;
	unsigned int seed = (unsigned int)time(NULL) ^ (unsigned int)(uintptr_t)&counter ^ (++counter * 2654435761u);
	for (int i = 0; i < 16; i++) {
		seed = seed * 1103515245u + 12345u;
		salt[i] = HEX[(seed >> 16) & 15];
	}
	salt[16] = '\0';

	char both[sizeof(password) + sizeof(salt)];
	snprintf(both, sizeof(both), "%s%s", password, salt);
	char token[MD5_HEX_LEN];
	md5_hex(both, strlen(both), token);

	char user_enc[3 * sizeof(user)];
	http_url_encode(user, user_enc, sizeof(user_enc));
	if (snprintf(out, size, "u=%s&t=%s&s=%s&v=" SUBSONIC_API_VERSION "&c=" SUBSONIC_CLIENT "&f=json", user_enc, token, salt) >= (int)size) {
		out[0] = '\0'; // a cut query would only be refused: none at all says so plainly
	}
}

// "<server>/rest/<method>?<auth>&<params>"
static void build_url(char *out, size_t size, const char *method, const char *params) {
	char auth[256];
	auth_query(auth, sizeof(auth));
	snprintf(out, size, "%s/rest/%s?%s%s%s", server, method, auth, params && params[0] ? "&" : "", params ? params : "");
}

// The response object inside {"subsonic-response": {...}}, or -1 with
// last_error set.
static int api_call(const char *method, const char *params, char **body, json_doc_t *doc) {
	last_error[0] = '\0';
	*body = NULL;
	if (!server[0] || !user[0] || !password[0]) {
		set_error("%s", tr("navidrome_not_signed_in"));
		return -1;
	}

	char url[1536];
	build_url(url, sizeof(url), method, params);

	int status = 0;
	size_t len = 0;
	if (!http_get_ex(url, NULL, true, body, &len, SUBSONIC_BODY_LIMIT, SUBSONIC_TIMEOUT_SECS, &status)) {
		const char *why = http_last_error();
		set_error("%s", why && why[0] ? why : tr("navidrome_no_reply"));
		return -1;
	}
	if (!json_parse(*body, doc)) {
		free(*body);
		*body = NULL;
		set_error("%s", status != 200 ? tr("navidrome_no_reply") : tr("navidrome_unreadable"));
		return -1;
	}

	int resp = json_get(doc, json_root(doc), "subsonic-response");
	char state[16] = "";
	if (resp >= 0) {
		json_obj_str(doc, resp, "status", state, sizeof(state));
	}
	if (resp < 0 || strcmp(state, "ok") != 0) {
		// {"status":"failed","error":{"code":40,"message":"Wrong username or password"}}
		char message[200] = "";
		int error = resp >= 0 ? json_get(doc, resp, "error") : -1;
		if (error >= 0) {
			json_obj_str(doc, error, "message", message, sizeof(message));
		}
		if (message[0]) {
			set_error("%s", message);
		} else {
			set_error(tr("navidrome_answered_with"), status);
		}
		json_free(doc);
		free(*body);
		*body = NULL;
		return -1;
	}
	char kind[sizeof(server_kind)] = "";
	json_obj_str(doc, resp, "type", kind, sizeof(kind));
	for (char *c = kind; *c; c++) {
		if (*c >= 'A' && *c <= 'Z') {
			*c = (char)(*c - 'A' + 'a');
		}
	}
	set_kind(kind);
	return resp;
}

static void api_done(char *body, json_doc_t *doc) {
	json_free(doc);
	free(body);
}

static void cover_url(const char *cover_id, char *out, size_t size) {
	out[0] = '\0';
	if (!cover_id || !cover_id[0]) {
		return;
	}
	char id_enc[3 * SUBSONIC_ID_MAX];
	char params[3 * SUBSONIC_ID_MAX + 32];
	http_url_encode(cover_id, id_enc, sizeof(id_enc));
	snprintf(params, sizeof(params), "id=%s&size=%d", id_enc, SUBSONIC_COVER_PX);
	build_url(out, size, "getCoverArt", params);
}

// ---------------------------------------------------------------------------
// reading entries
// ---------------------------------------------------------------------------

static void read_track(const json_doc_t *doc, int obj, subsonic_track_t *t) {
	memset(t, 0, sizeof(*t));
	json_obj_str(doc, obj, "id", t->sid, sizeof(t->sid));
	t->id = subsonic_cache_id(t->sid);
	json_obj_str(doc, obj, "title", t->title, sizeof(t->title));
	json_obj_str(doc, obj, "artist", t->artist, sizeof(t->artist));
	json_obj_str(doc, obj, "album", t->album, sizeof(t->album));
	json_obj_str(doc, obj, "albumId", t->album_id, sizeof(t->album_id));
	json_obj_str(doc, obj, "suffix", t->suffix, sizeof(t->suffix));
	char cover_id[SUBSONIC_ID_MAX] = "";
	json_obj_str(doc, obj, "coverArt", cover_id, sizeof(cover_id));
	cover_url(cover_id, t->cover, sizeof(t->cover));
	t->duration = (int)json_obj_long(doc, obj, "duration", 0);
	t->track_number = (int)json_obj_long(doc, obj, "track", 0);
	t->bit_depth = (int)json_obj_long(doc, obj, "bitDepth", 0);
	t->sample_rate = (int)json_obj_long(doc, obj, "samplingRate", 0);
	t->size = json_obj_long(doc, obj, "size", 0);
	t->bit_rate = (int)json_obj_long(doc, obj, "bitRate", 0);
	t->hires = t->bit_depth > 16 || t->sample_rate > 48000;
	t->streamable = t->sid[0] != '\0';
	t->starred = json_get(doc, obj, "starred") >= 0;
	subsonic_note_starred(t->sid, t->starred);
	t->rating = (int)json_obj_long(doc, obj, "userRating", 0);
	subsonic_note_rating(t->sid, t->rating);
	if (!t->title[0]) {
		snprintf(t->title, sizeof(t->title), "%s", t->sid);
	}
}

static void read_album(const json_doc_t *doc, int obj, subsonic_album_t *a) {
	memset(a, 0, sizeof(*a));
	json_obj_str(doc, obj, "id", a->id_text, sizeof(a->id_text));
	a->id = subsonic_cache_id(a->id_text);
	if (!json_obj_str(doc, obj, "name", a->title, sizeof(a->title)) || !a->title[0]) {
		json_obj_str(doc, obj, "title", a->title, sizeof(a->title));
	}
	json_obj_str(doc, obj, "artist", a->artist, sizeof(a->artist));
	char cover_id[SUBSONIC_ID_MAX] = "";
	json_obj_str(doc, obj, "coverArt", cover_id, sizeof(cover_id));
	cover_url(cover_id, a->cover, sizeof(a->cover));
	long year = json_obj_long(doc, obj, "year", 0);
	if (year > 0 && year < 10000) {
		snprintf(a->released, sizeof(a->released), "%d", (int)year);
	}
	a->track_count = (int)json_obj_long(doc, obj, "songCount", 0);
	a->starred = json_get(doc, obj, "starred") >= 0;
}

static void read_artist(const json_doc_t *doc, int obj, subsonic_artist_t *a) {
	memset(a, 0, sizeof(*a));
	json_obj_str(doc, obj, "id", a->id_text, sizeof(a->id_text));
	a->id = subsonic_cache_id(a->id_text);
	json_obj_str(doc, obj, "name", a->name, sizeof(a->name));
	char cover_id[SUBSONIC_ID_MAX] = "";
	json_obj_str(doc, obj, "coverArt", cover_id, sizeof(cover_id));
	cover_url(cover_id, a->image, sizeof(a->image));
	a->album_count = (int)json_obj_long(doc, obj, "albumCount", 0);
}

static void read_playlist(const json_doc_t *doc, int obj, subsonic_playlist_t *p) {
	memset(p, 0, sizeof(*p));
	json_obj_str(doc, obj, "id", p->id_text, sizeof(p->id_text));
	p->id = subsonic_cache_id(p->id_text);
	json_obj_str(doc, obj, "name", p->name, sizeof(p->name));
	json_obj_str(doc, obj, "owner", p->owner, sizeof(p->owner));
	char cover_id[SUBSONIC_ID_MAX] = "";
	json_obj_str(doc, obj, "coverArt", cover_id, sizeof(cover_id));
	cover_url(cover_id, p->image, sizeof(p->image));
	p->track_count = (int)json_obj_long(doc, obj, "songCount", 0);
}

// The entries of the array `key` inside `obj`, `skip` of them skipped (the
// server does not page these lists itself), at most `max` read.
typedef void (*reader_t)(const json_doc_t *doc, int obj, void *out);

static int read_array(const json_doc_t *doc, int obj, const char *key, int skip, void *out, size_t item_size, int max, reader_t read) {
	int arr = obj >= 0 ? json_get(doc, obj, key) : -1;
	if (arr < 0) {
		return 0;
	}
	int n = json_len(doc, arr);
	int got = 0;
	for (int i = skip; i < n && got < max; i++) {
		read(doc, json_at(doc, arr, i), (char *)out + (size_t)got * item_size);
		got++;
	}
	return got;
}

static void rd_track(const json_doc_t *d, int o, void *out) { read_track(d, o, out); }
static void rd_album(const json_doc_t *d, int o, void *out) { read_album(d, o, out); }
static void rd_artist(const json_doc_t *d, int o, void *out) { read_artist(d, o, out); }
static void rd_playlist(const json_doc_t *d, int o, void *out) { read_playlist(d, o, out); }

// ---------------------------------------------------------------------------
// sign-in
// ---------------------------------------------------------------------------

bool subsonic_login(const char *address, const char *username, const char *pass) {
	last_error[0] = '\0';
	if (!address || !address[0] || !username || !username[0] || !pass || !pass[0]) {
		set_error("%s", tr("credentials_required"));
		return false;
	}

	// "nas:4533" is taken to mean http://nas:4533 -- a home server rarely has
	// a certificate -- and a trailing slash is dropped.
	char wanted[sizeof(server)];
	if (strstr(address, "://")) {
		snprintf(wanted, sizeof(wanted), "%s", address);
	} else {
		snprintf(wanted, sizeof(wanted), "http://%s", address);
	}
	size_t n = strlen(wanted);
	while (n > 0 && wanted[n - 1] == '/') {
		wanted[--n] = '\0';
	}

	char old_server[sizeof(server)], old_user[sizeof(user)], old_password[sizeof(password)];
	memcpy(old_server, server, sizeof(server));
	memcpy(old_user, user, sizeof(user));
	memcpy(old_password, password, sizeof(password));

	snprintf(server, sizeof(server), "%s", wanted);
	snprintf(user, sizeof(user), "%s", username);
	snprintf(password, sizeof(password), "%s", pass);

	char *body = NULL;
	json_doc_t doc;
	int resp = api_call("ping", NULL, &body, &doc);
	if (resp < 0) {
		memcpy(server, old_server, sizeof(server));
		memcpy(user, old_user, sizeof(user));
		memcpy(password, old_password, sizeof(password));
		return false;
	}
	api_done(body, &doc);

	char secret[2 * sizeof(password) + 1];
	scramble(password, secret, sizeof(secret));
	config_set("subsonic", "server", server);
	config_set("subsonic", "user", user);
	config_set("subsonic", "secret", secret);
	config_save();
	make_display_name();
	known_clear(); // perhaps another server's ids
	account_keep_current();
	printf("subsonic: signed in to %s\n", server);
	return true;
}

// ---------------------------------------------------------------------------
// the lists
// ---------------------------------------------------------------------------

int subsonic_album_list(const char *type, int offset, subsonic_album_t *out, int max) {
	char params[96];
	snprintf(params, sizeof(params), "type=%s&size=%d&offset=%d", type, max, offset);
	char *body;
	json_doc_t doc;
	int resp = api_call("getAlbumList2", params, &body, &doc);
	if (resp < 0) {
		return -1;
	}
	int list = json_get(&doc, resp, "albumList2");
	int n = read_array(&doc, list, "album", 0, out, sizeof(*out), max, rd_album);
	api_done(body, &doc);
	return n;
}

int subsonic_artists(int offset, subsonic_artist_t *out, int max) {
	char *body;
	json_doc_t doc;
	int resp = api_call("getArtists", NULL, &body, &doc);
	if (resp < 0) {
		return -1;
	}
	// {"artists":{"index":[{"name":"A","artist":[...]}, ...]}}, every letter in
	// turn: walked as one list, `offset` entries in.
	int index = json_get(&doc, json_get(&doc, resp, "artists"), "index");
	int got = 0, seen = 0;
	int letters = index >= 0 ? json_len(&doc, index) : 0;
	for (int l = 0; l < letters && got < max; l++) {
		int group = json_at(&doc, index, l);
		char letter[8] = "";
		json_obj_str(&doc, group, "name", letter, sizeof(letter));
		int arr = json_get(&doc, group, "artist");
		int n = arr >= 0 ? json_len(&doc, arr) : 0;
		for (int i = 0; i < n && got < max; i++, seen++) {
			if (seen >= offset) {
				read_artist(&doc, json_at(&doc, arr, i), &out[got]);
				snprintf(out[got].index, sizeof(out[got].index), "%s", letter);
				got++;
			}
		}
	}
	api_done(body, &doc);
	return got;
}

int subsonic_artist_firsts(int (*bucket_of)(const char *name), int *firsts, int buckets) {
	for (int b = 0; b < buckets; b++) {
		firsts[b] = -1;
	}
	char *body;
	json_doc_t doc;
	int resp = api_call("getArtists", NULL, &body, &doc);
	if (resp < 0) {
		return -1;
	}
	// Walked in the same order as subsonic_artists() lists them, so a position
	// found here is an offset for it. A letter is taken only where the walk has
	// reached it, never behind the one before.
	int index = json_get(&doc, json_get(&doc, resp, "artists"), "index");
	int seen = 0, reached = -1;
	int letters = index >= 0 ? json_len(&doc, index) : 0;
	for (int l = 0; l < letters; l++) {
		int group = json_at(&doc, index, l);
		char letter[8] = "";
		json_obj_str(&doc, group, "name", letter, sizeof(letter));
		int arr = json_get(&doc, group, "artist");
		int n = arr >= 0 ? json_len(&doc, arr) : 0;
		// The server's own letter for the whole group: it files "The Beatles"
		// under B, and so does the strip.
		int b = bucket_of(letter);
		if (n > 0 && b > reached && b < buckets) {
			firsts[b] = seen;
			reached = b;
		}
		seen += n;
	}
	api_done(body, &doc);
	return seen;
}

int subsonic_artist_albums(const char *artist_id, int offset, subsonic_album_t *out, int max) {
	char id_enc[3 * SUBSONIC_ID_MAX];
	char params[3 * SUBSONIC_ID_MAX + 8];
	http_url_encode(artist_id ? artist_id : "", id_enc, sizeof(id_enc));
	snprintf(params, sizeof(params), "id=%s", id_enc);
	char *body;
	json_doc_t doc;
	int resp = api_call("getArtist", params, &body, &doc);
	if (resp < 0) {
		return -1;
	}
	int n = read_array(&doc, json_get(&doc, resp, "artist"), "album", offset, out, sizeof(*out), max, rd_album);
	api_done(body, &doc);
	return n;
}

int subsonic_album_tracks(const char *album_id, int offset, subsonic_track_t *out, int max) {
	char id_enc[3 * SUBSONIC_ID_MAX];
	char params[3 * SUBSONIC_ID_MAX + 8];
	http_url_encode(album_id ? album_id : "", id_enc, sizeof(id_enc));
	snprintf(params, sizeof(params), "id=%s", id_enc);
	char *body;
	json_doc_t doc;
	int resp = api_call("getAlbum", params, &body, &doc);
	if (resp < 0) {
		return -1;
	}
	int n = read_array(&doc, json_get(&doc, resp, "album"), "song", offset, out, sizeof(*out), max, rd_track);
	api_done(body, &doc);
	return n;
}

int subsonic_playlists(int offset, subsonic_playlist_t *out, int max) {
	char *body;
	json_doc_t doc;
	int resp = api_call("getPlaylists", NULL, &body, &doc);
	if (resp < 0) {
		return -1;
	}
	int n = read_array(&doc, json_get(&doc, resp, "playlists"), "playlist", offset, out, sizeof(*out), max, rd_playlist);
	api_done(body, &doc);
	return n;
}

int subsonic_playlist_tracks(const char *playlist_id, int offset, subsonic_track_t *out, int max) {
	char id_enc[3 * SUBSONIC_ID_MAX];
	char params[3 * SUBSONIC_ID_MAX + 8];
	http_url_encode(playlist_id ? playlist_id : "", id_enc, sizeof(id_enc));
	snprintf(params, sizeof(params), "id=%s", id_enc);
	char *body;
	json_doc_t doc;
	int resp = api_call("getPlaylist", params, &body, &doc);
	if (resp < 0) {
		return -1;
	}
	int n = read_array(&doc, json_get(&doc, resp, "playlist"), "entry", offset, out, sizeof(*out), max, rd_track);
	api_done(body, &doc);
	return n;
}

int subsonic_starred_tracks(int offset, subsonic_track_t *out, int max) {
	char *body;
	json_doc_t doc;
	int resp = api_call("getStarred2", NULL, &body, &doc);
	if (resp < 0) {
		return -1;
	}
	int n = read_array(&doc, json_get(&doc, resp, "starred2"), "song", offset, out, sizeof(*out), max, rd_track);
	api_done(body, &doc);
	return n;
}

// search3, one kind at a time: the other two counts at 0.
static int search(const char *query, const char *kind, int offset, int max, const char *key, void *out, size_t item_size, reader_t read) {
	char query_enc[3 * 256];
	http_url_encode(query ? query : "", query_enc, sizeof(query_enc));
	char params[3 * 256 + 160];
	snprintf(params, sizeof(params), "query=%s&songCount=%d&songOffset=%d&albumCount=%d&albumOffset=%d&artistCount=%d&artistOffset=%d", query_enc, strcmp(kind, "song") == 0 ? max : 0, offset, strcmp(kind, "album") == 0 ? max : 0, offset, strcmp(kind, "artist") == 0 ? max : 0, offset);
	char *body;
	json_doc_t doc;
	int resp = api_call("search3", params, &body, &doc);
	if (resp < 0) {
		return -1;
	}
	int n = read_array(&doc, json_get(&doc, resp, "searchResult3"), key, 0, out, item_size, max, read);
	api_done(body, &doc);
	return n;
}

int subsonic_search_tracks(const char *query, int offset, subsonic_track_t *out, int max) { return search(query, "song", offset, max, "song", out, sizeof(*out), rd_track); }

int subsonic_search_albums(const char *query, int offset, subsonic_album_t *out, int max) { return search(query, "album", offset, max, "album", out, sizeof(*out), rd_album); }

int subsonic_search_artists(const char *query, int offset, subsonic_artist_t *out, int max) { return search(query, "artist", offset, max, "artist", out, sizeof(*out), rd_artist); }

// ---------------------------------------------------------------------------
// playback
// ---------------------------------------------------------------------------

// The extensions the player's decoders know (decode.c). Anything else is
// asked for as MP3, which every server can make.
static bool playable_suffix(const char *s) {
	static const char *const KNOWN[] = {"flac", "mp3", "ogg", "opus", "m4a", "m4b", "mp4", "aac", "wav", "wv", "ape", "dsf", "dff", "aif", "aiff", "aifc", "caf", NULL};
	for (int i = 0; KNOWN[i]; i++) {
		if (strcasecmp(s, KNOWN[i]) == 0) {
			return true;
		}
	}
	return false;
}

// Auto's judgement of the network, from the downloads' starts: slow when an
// original arrived at under one and a half times the speed it plays at, fast
// again when even a converted stream came in at hi-res FLAC speed and more
// (judging the original by the small MP3 would flip back and forth).
#define LINK_ORIGINAL_MARGIN 1.5
#define LINK_FAST_BYTES (600.0 * 1024)
static volatile bool link_slow;

void subsonic_note_link_speed(double measured, double required, bool converted) {
	if (measured <= 0) {
		return;
	}
	bool was = link_slow;
	if (!converted && required > 0) {
		link_slow = measured < required * LINK_ORIGINAL_MARGIN;
	} else if (converted && measured >= LINK_FAST_BYTES) {
		link_slow = false;
	}
	if (was != link_slow) {
		printf("subsonic: the network is %s: %s from now on\n", link_slow ? "slow" : "fast enough", link_slow ? "converted streams" : "originals");
	}
}

// The original, or for Auto on a slow network, the server's conversion.
static bool want_original(void) { return format == SUBSONIC_FORMAT_ORIGINAL || !link_slow; }

const char *subsonic_track_mime(const subsonic_track_t *track) {
	if (!want_original() || !track || !playable_suffix(track->suffix)) {
		return "mp3";
	}
	return track->suffix;
}

bool subsonic_track_url(const subsonic_track_t *track, char *url, size_t url_size, char *mime, size_t mime_size) {
	if (!track || !track->sid[0]) {
		set_error("%s", tr("navidrome_no_track_address"));
		return false;
	}
	const char *ext = subsonic_track_mime(track);
	bool original = want_original() && strcmp(ext, "mp3") != 0;
	if (want_original() && strcasecmp(track->suffix, "mp3") == 0) {
		original = true; // an MP3 is played as it is
	}
	char id_enc[3 * SUBSONIC_ID_MAX];
	char params[3 * SUBSONIC_ID_MAX + 64];
	http_url_encode(track->sid, id_enc, sizeof(id_enc));
	if (original) {
		snprintf(params, sizeof(params), "id=%s&format=raw", id_enc);
	} else {
		snprintf(params, sizeof(params), "id=%s&format=mp3&maxBitRate=320", id_enc);
	}
	build_url(url, url_size, "stream", params);
	if (mime && mime_size) {
		snprintf(mime, mime_size, "%s", ext);
	}
	return true;
}

bool subsonic_track_url_original(const subsonic_track_t *track, char *url, size_t url_size) {
	if (!track || !track->sid[0]) {
		set_error("%s", tr("navidrome_no_track_address"));
		return false;
	}
	char id_enc[3 * SUBSONIC_ID_MAX];
	char params[3 * SUBSONIC_ID_MAX + 32];
	http_url_encode(track->sid, id_enc, sizeof(id_enc));
	snprintf(params, sizeof(params), "id=%s&format=raw", id_enc);
	build_url(url, url_size, "stream", params);
	return true;
}

static bool simple_call(const char *method, const char *params) {
	char *body;
	json_doc_t doc;
	int resp = api_call(method, params, &body, &doc);
	if (resp < 0) {
		return false;
	}
	api_done(body, &doc);
	return true;
}

bool subsonic_scrobble(const char *track_sid, bool submission) {
	if (!scrobble_on) {
		return true; // switched off for this server: nothing to tell it
	}
	char id_enc[3 * SUBSONIC_ID_MAX];
	char params[3 * SUBSONIC_ID_MAX + 32];
	http_url_encode(track_sid ? track_sid : "", id_enc, sizeof(id_enc));
	snprintf(params, sizeof(params), "id=%s&submission=%s", id_enc, submission ? "true" : "false");
	return simple_call("scrobble", params);
}

bool subsonic_star_track(const char *track_sid, bool starred) {
	char id_enc[3 * SUBSONIC_ID_MAX];
	char params[3 * SUBSONIC_ID_MAX + 8];
	http_url_encode(track_sid ? track_sid : "", id_enc, sizeof(id_enc));
	snprintf(params, sizeof(params), "id=%s", id_enc);
	bool ok = simple_call(starred ? "star" : "unstar", params);
	if (ok) {
		subsonic_note_starred(track_sid, starred);
	}
	return ok;
}

// What is known of the tracks' stars and ratings: every track a list brought
// back, and every star or rating given since. An open-addressed table by the
// track's hash -- a few hundred tracks is a long session -- where a full
// neighbourhood simply overwrites its first slot.
#define STARRED_SLOTS 512
#define STARRED_PROBE 8
static struct {
	char sid[SUBSONIC_ID_MAX];
	bool starred, starred_set;
	int rating; // whole stars, 0-5; -1 not known
} starred_known[STARRED_SLOTS];
static pthread_mutex_t starred_lock = PTHREAD_MUTEX_INITIALIZER;

// The slot for `sid`, found or taken (call with the lock held).
static int known_slot(const char *sid, bool take) {
	unsigned base = (unsigned)subsonic_cache_id(sid) % STARRED_SLOTS;
	for (int i = 0; i < STARRED_PROBE; i++) {
		unsigned at = (base + i) % STARRED_SLOTS;
		if (strcmp(starred_known[at].sid, sid) == 0) {
			return (int)at;
		}
	}
	if (!take) {
		return -1;
	}
	for (int i = 0; i < STARRED_PROBE; i++) {
		unsigned at = (base + i) % STARRED_SLOTS;
		if (!starred_known[at].sid[0]) {
			base = at;
			break;
		}
	}
	snprintf(starred_known[base].sid, sizeof(starred_known[base].sid), "%s", sid);
	starred_known[base].starred_set = false;
	starred_known[base].rating = -1;
	return (int)base;
}

static void known_clear(void) {
	pthread_mutex_lock(&starred_lock);
	memset(starred_known, 0, sizeof(starred_known));
	pthread_mutex_unlock(&starred_lock);
}

void subsonic_note_starred(const char *sid, bool starred) {
	if (!sid || !sid[0]) {
		return;
	}
	pthread_mutex_lock(&starred_lock);
	int slot = known_slot(sid, true);
	starred_known[slot].starred = starred;
	starred_known[slot].starred_set = true;
	pthread_mutex_unlock(&starred_lock);
}

bool subsonic_starred_known(const char *sid, bool *starred) {
	if (!sid || !sid[0]) {
		return false;
	}
	pthread_mutex_lock(&starred_lock);
	int slot = known_slot(sid, false);
	bool found = slot >= 0 && starred_known[slot].starred_set;
	if (found && starred) {
		*starred = starred_known[slot].starred;
	}
	pthread_mutex_unlock(&starred_lock);
	return found;
}

void subsonic_note_rating(const char *sid, int stars) {
	if (!sid || !sid[0] || stars < 0 || stars > 5) {
		return;
	}
	pthread_mutex_lock(&starred_lock);
	starred_known[known_slot(sid, true)].rating = stars;
	pthread_mutex_unlock(&starred_lock);
}

int subsonic_rating_known(const char *sid) {
	if (!sid || !sid[0]) {
		return -1;
	}
	pthread_mutex_lock(&starred_lock);
	int slot = known_slot(sid, false);
	int stars = slot >= 0 ? starred_known[slot].rating : -1;
	pthread_mutex_unlock(&starred_lock);
	return stars;
}

bool subsonic_playlist_add(const char *playlist_id, const char *song_sid) {
	char pl_enc[3 * SUBSONIC_ID_MAX], id_enc[3 * SUBSONIC_ID_MAX];
	char params[6 * SUBSONIC_ID_MAX + 40];
	http_url_encode(playlist_id ? playlist_id : "", pl_enc, sizeof(pl_enc));
	http_url_encode(song_sid ? song_sid : "", id_enc, sizeof(id_enc));
	snprintf(params, sizeof(params), "playlistId=%s&songIdToAdd=%s", pl_enc, id_enc);
	return simple_call("updatePlaylist", params);
}

bool subsonic_playlist_create(const char *name, const char *song_sid) {
	char name_enc[3 * SUBSONIC_TITLE_MAX], id_enc[3 * SUBSONIC_ID_MAX];
	char params[3 * SUBSONIC_TITLE_MAX + 3 * SUBSONIC_ID_MAX + 24];
	http_url_encode(name ? name : "", name_enc, sizeof(name_enc));
	http_url_encode(song_sid ? song_sid : "", id_enc, sizeof(id_enc));
	snprintf(params, sizeof(params), "name=%s&songId=%s", name_enc, id_enc);
	return simple_call("createPlaylist", params);
}

bool subsonic_set_rating(const char *track_sid, int stars) {
	if (stars < 0 || stars > 5) {
		return false;
	}
	char id_enc[3 * SUBSONIC_ID_MAX];
	char params[3 * SUBSONIC_ID_MAX + 24];
	http_url_encode(track_sid ? track_sid : "", id_enc, sizeof(id_enc));
	snprintf(params, sizeof(params), "id=%s&rating=%d", id_enc, stars); // 0 takes it away
	bool ok = simple_call("setRating", params);
	if (ok) {
		subsonic_note_rating(track_sid, stars);
	}
	return ok;
}

bool subsonic_star_album(const char *album_id, bool starred) {
	char id_enc[3 * SUBSONIC_ID_MAX];
	char params[3 * SUBSONIC_ID_MAX + 16];
	http_url_encode(album_id ? album_id : "", id_enc, sizeof(id_enc));
	snprintf(params, sizeof(params), "albumId=%s", id_enc);
	return simple_call(starred ? "star" : "unstar", params);
}

// ---------------------------------------------------------------------------
// lyrics
// ---------------------------------------------------------------------------

#define LYRICS_TEXT_MAX (64 * 1024)

// Appends to a growing text; false when it is full.
static bool text_add(char *text, size_t *len, const char *fmt, ...) {
	if (*len >= LYRICS_TEXT_MAX - 1) {
		return false;
	}
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(text + *len, LYRICS_TEXT_MAX - *len, fmt, ap);
	va_end(ap);
	if (n < 0 || (size_t)n >= LYRICS_TEXT_MAX - *len) {
		text[*len] = '\0';
		return false;
	}
	*len += (size_t)n;
	return true;
}

// OpenSubsonic's getLyricsBySongId (Navidrome has it): the timed set when
// there is one, else the first; as LRC, "[mm:ss.mmm]line" per line.
static char *lyrics_by_id(const char *sid) {
	char id_enc[3 * SUBSONIC_ID_MAX];
	char params[3 * SUBSONIC_ID_MAX + 8];
	http_url_encode(sid, id_enc, sizeof(id_enc));
	snprintf(params, sizeof(params), "id=%s", id_enc);
	char *body;
	json_doc_t doc;
	int resp = api_call("getLyricsBySongId", params, &body, &doc);
	if (resp < 0) {
		return NULL;
	}
	int sets = json_path(&doc, resp, "lyricsList.structuredLyrics");
	int n = sets >= 0 ? json_len(&doc, sets) : 0;
	int chosen = -1;
	for (int i = 0; i < n && chosen < 0; i++) {
		if (json_obj_bool(&doc, json_at(&doc, sets, i), "synced", false)) {
			chosen = json_at(&doc, sets, i);
		}
	}
	if (chosen < 0 && n > 0) {
		chosen = json_at(&doc, sets, 0);
	}
	char *text = NULL;
	if (chosen >= 0) {
		bool synced = json_obj_bool(&doc, chosen, "synced", false);
		long offset = json_obj_long(&doc, chosen, "offset", 0);
		int lines = json_get(&doc, chosen, "line");
		int count = lines >= 0 ? json_len(&doc, lines) : 0;
		text = count > 0 ? malloc(LYRICS_TEXT_MAX) : NULL;
		size_t len = 0;
		char value[1024];
		for (int i = 0; text && i < count; i++) {
			int line = json_at(&doc, lines, i);
			value[0] = '\0';
			json_obj_str(&doc, line, "value", value, sizeof(value));
			long start = json_obj_long(&doc, line, "start", -1);
			if (synced && start >= 0) {
				long ms = start + offset < 0 ? 0 : start + offset;
				if (!text_add(text, &len, "[%02ld:%02ld.%03ld]%s\n", ms / 60000, (ms / 1000) % 60, ms % 1000, value)) {
					break;
				}
			} else if (!text_add(text, &len, "%s\n", value)) {
				break;
			}
		}
		if (text && len == 0) {
			free(text);
			text = NULL;
		}
	}
	api_done(body, &doc);
	return text;
}

// The classic getLyrics, by artist and title: plain text, untimed.
static char *lyrics_by_name(const char *artist, const char *title) {
	if (!title || !title[0]) {
		return NULL;
	}
	char artist_enc[3 * SUBSONIC_NAME_MAX], title_enc[3 * SUBSONIC_TITLE_MAX];
	char params[sizeof(artist_enc) + sizeof(title_enc) + 24];
	http_url_encode(artist ? artist : "", artist_enc, sizeof(artist_enc));
	http_url_encode(title, title_enc, sizeof(title_enc));
	snprintf(params, sizeof(params), "artist=%s&title=%s", artist_enc, title_enc);
	char *body;
	json_doc_t doc;
	int resp = api_call("getLyrics", params, &body, &doc);
	if (resp < 0) {
		return NULL;
	}
	char *text = malloc(LYRICS_TEXT_MAX);
	int lyrics = json_get(&doc, resp, "lyrics");
	if (text && (lyrics < 0 || !json_obj_str(&doc, lyrics, "value", text, LYRICS_TEXT_MAX) || !text[0])) {
		free(text);
		text = NULL;
	}
	api_done(body, &doc);
	return text;
}

char *subsonic_lyrics_text(const char *sid, const char *artist, const char *title) {
	char *text = sid && sid[0] ? lyrics_by_id(sid) : NULL;
	return text ? text : lyrics_by_name(artist, title);
}
