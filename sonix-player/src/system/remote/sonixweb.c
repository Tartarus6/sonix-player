#include "sonixweb.h"
#include "sonixweb_web.h"

#include "src/system/core/config.h"
#include "src/system/core/respath.h"
#include "src/system/db/sqlite3.h"
#include "src/system/image/art_shrink.h"
#include "src/system/library/albumart.h"
#include "src/system/library/library.h"
#include "src/system/library/lyrics.h"
#include "src/system/net/wifi.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <ifaddrs.h>
#include <limits.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

// ---------------------------------------------------------------------------
// Configuration & limits
// ---------------------------------------------------------------------------

#define TICK_MS 200
#define MAX_CLIENTS 12
#define REQUEST_MAX 2048
#define PEER_ALIVE_MS 20000
#define STREAM_CHUNK 16384
#define BROWSE_MAX 5000
#define WEB_PAGE_DEFAULT_LIMIT 100
#define WEB_PAGE_MAX_LIMIT 500
#define NAME_PATH RESOURCE_DIR "/bt_name"
#define DEFAULT_NAME "Sonix Player"

// ---------------------------------------------------------------------------
// Shared state
// ---------------------------------------------------------------------------

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t worker;
static bool worker_running;
static bool enabled;
static uint32_t accent_rgb = 0x3584e4u;

static char peer_text[64];
static char address_text[80];
static bool g_has_port80;
static uint32_t last_seen_ms;

static char db_path[600];
static char card_root[600];
static char device_name_text[128];

// Returns monotonic clock time in milliseconds for timeouts and activity tracking.
static uint32_t now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint32_t)(ts.tv_sec * 1000u + (uint32_t)(ts.tv_nsec / 1000000));
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

// Reads whether SonixWeb is enabled in config (defaults to on in HOST_BUILD).
bool sonixweb_get_enabled(void) {
	pthread_mutex_lock(&lock);
	bool on = enabled;
	pthread_mutex_unlock(&lock);
	return on;
}

// Persists the [wireless] sonixweb toggle and saves the device config.
void sonixweb_set_enabled(bool on) {
	pthread_mutex_lock(&lock);
	enabled = on;
	pthread_mutex_unlock(&lock);
	config_set_int("wireless", "sonixweb", on ? 1 : 0);
	config_save();
}

// Returns true if a browser client sent a request within the recent activity window.
bool sonixweb_is_active(void) {
	pthread_mutex_lock(&lock);
	bool active = last_seen_ms != 0 && (uint32_t)(now_ms() - last_seen_ms) < PEER_ALIVE_MS;
	pthread_mutex_unlock(&lock);
	return active;
}

// Reports whether the optional port 80 listener is currently bound.
bool sonixweb_has_port80(void) {
	pthread_mutex_lock(&lock);
	bool h = g_has_port80;
	pthread_mutex_unlock(&lock);
	return h;
}

// Copies the formatted server host:port address for display on the device UI.
void sonixweb_address(char *out, size_t out_size) {
	if (!out || out_size == 0) {
		return;
	}
	pthread_mutex_lock(&lock);
	snprintf(out, out_size, "%s", address_text);
	pthread_mutex_unlock(&lock);
}

// Copies the IP address of the most recently active browser client.
void sonixweb_peer(char *out, size_t out_size) {
	if (!out || out_size == 0) {
		return;
	}
	pthread_mutex_lock(&lock);
	snprintf(out, out_size, "%s", peer_text);
	pthread_mutex_unlock(&lock);
}

// Updates the UI accent colour (0xRRGGBB) exposed to the web player via /api/info.
void sonixweb_set_accent(uint32_t rgb) {
	pthread_mutex_lock(&lock);
	accent_rgb = rgb & 0xFFFFFFu;
	pthread_mutex_unlock(&lock);
}

// Stores the library.db path configured once at application startup.
void sonixweb_set_db_path(const char *path) {
	pthread_mutex_lock(&lock);
	snprintf(db_path, sizeof(db_path), "%s", path ? path : "");
	pthread_mutex_unlock(&lock);
}

// Stores the microSD root directory used to confine file and stream requests.
void sonixweb_set_card_root(const char *path) {
	pthread_mutex_lock(&lock);
	snprintf(card_root, sizeof(card_root), "%s", path ? path : "");
	size_t n = strlen(card_root);
	while (n > 1 && card_root[n - 1] == '/') {
		card_root[--n] = '\0';
	}
	pthread_mutex_unlock(&lock);
}

// Resolves the active SQLite library.db path into out.
static bool index_path(char *out, size_t out_size) {
	pthread_mutex_lock(&lock);
	snprintf(out, out_size, "%s", db_path);
	pthread_mutex_unlock(&lock);
	return out[0] != '\0';
}

// Persistent read-only SQLite connection kept open on the worker thread so
// browsing large libraries (10,000+ tracks) avoids reopen overhead per request.
// Automatically reopens if library.db is replaced or modified by a scan.
static sqlite3 *g_db;
static char g_db_opened_path[600];
static ino_t g_db_ino;
static time_t g_db_mtime;
static off_t g_db_size;
static bool g_formats_cache_valid;
static char g_formats_cache_json[1024];

// Closes the cached read-only SQLite handle and resets cached metadata timestamps.
static void db_cache_close(void) {
	if (g_db) {
		sqlite3_close(g_db);
		g_db = NULL;
	}
	g_db_opened_path[0] = '\0';
	g_db_ino = 0;
	g_db_mtime = 0;
	g_db_size = 0;
	g_formats_cache_valid = false;
}

static sqlite3 *db_get_readonly(void) {
	char path[sizeof(db_path)];
	if (!index_path(path, sizeof(path))) {
		db_cache_close();
		return NULL;
	}
	struct stat st;
	if (stat(path, &st) != 0) {
		db_cache_close();
		return NULL;
	}
	bool same = g_db && strcmp(g_db_opened_path, path) == 0 && g_db_ino == st.st_ino;
	if (same && (g_db_mtime != st.st_mtime || g_db_size != st.st_size)) {
		g_db_mtime = st.st_mtime;
		g_db_size = st.st_size;
		g_formats_cache_valid = false;
	}
	if (!same) {
		db_cache_close();
		if (sqlite3_open_v2(path, &g_db, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK) {
			db_cache_close();
			return NULL;
		}
		sqlite3_busy_timeout(g_db, 1000);
		snprintf(g_db_opened_path, sizeof(g_db_opened_path), "%s", path);
		g_db_ino = st.st_ino;
		g_db_mtime = st.st_mtime;
		g_db_size = st.st_size;
		g_formats_cache_valid = false;
	}
	return g_db;
}

// Reads the human-readable device name shown in /api/info and the web header.
static void read_device_name(char *out, size_t out_size) {
	FILE *f = fopen(NAME_PATH, "r");
	if (f) {
		if (fgets(out, (int)out_size, f)) {
			out[strcspn(out, "\r\n")] = '\0';
			fclose(f);
			if (out[0]) {
				return;
			}
		} else {
			fclose(f);
		}
	}
	snprintf(out, out_size, "%s", DEFAULT_NAME);
}

// Looks up the current IPv4 address of the player Wi-Fi interface.
static bool local_address(char *out, size_t out_size) {
	wifi_status_t status;
	wifi_get_status(&status);
	if (status.ip[0]) {
		snprintf(out, out_size, "%s", status.ip);
		return true;
	}
	struct ifaddrs *list = NULL;
	if (getifaddrs(&list) != 0) {
		return false;
	}
	bool found = false;
	for (struct ifaddrs *it = list; it && !found; it = it->ifa_next) {
		if (!it->ifa_addr || it->ifa_addr->sa_family != AF_INET) {
			continue;
		}
		if (!(it->ifa_flags & IFF_UP) || (it->ifa_flags & IFF_LOOPBACK)) {
			continue;
		}
		struct sockaddr_in *in = (struct sockaddr_in *)it->ifa_addr;
		if (inet_ntop(AF_INET, &in->sin_addr, out, (socklen_t)out_size)) {
			found = true;
		}
	}
	freeifaddrs(list);
	return found;
}

// ---------------------------------------------------------------------------
// Growable response buffer
// ---------------------------------------------------------------------------

typedef struct {
	char *data;
	size_t len;
	size_t cap;
	bool failed;
} buf_t;

// Frees heap memory owned by a dynamic response buffer.
static void buf_free(buf_t *b) {
	free(b->data);
	memset(b, 0, sizeof(*b));
}

// Ensures buf_t has capacity for at least extra additional bytes.
static bool buf_room(buf_t *b, size_t extra) {
	if (b->failed) {
		return false;
	}
	if (b->len + extra + 1 <= b->cap) {
		return true;
	}
	size_t want = b->cap ? b->cap : 512;
	while (want < b->len + extra + 1) {
		want *= 2;
	}
	char *next = realloc(b->data, want);
	if (!next) {
		b->failed = true;
		return false;
	}
	b->data = next;
	b->cap = want;
	return true;
}

// Appends n raw bytes to a dynamic response buffer.
static void buf_add(buf_t *b, const char *s, size_t n) {
	if (n == 0 || !buf_room(b, n)) {
		return;
	}
	memcpy(b->data + b->len, s, n);
	b->len += n;
	b->data[b->len] = '\0';
}

// Appends a null-terminated C string to a dynamic response buffer.
static void buf_str(buf_t *b, const char *s) { buf_add(b, s, strlen(s)); }

// Appends printf-formatted text to a dynamic response buffer.
static void buf_fmt(buf_t *b, const char *fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	int need = vsnprintf(NULL, 0, fmt, ap);
	va_end(ap);
	if (need <= 0 || !buf_room(b, (size_t)need)) {
		return;
	}
	va_start(ap, fmt);
	vsnprintf(b->data + b->len, (size_t)need + 1, fmt, ap);
	va_end(ap);
	b->len += (size_t)need;
}

// Appends a properly escaped JSON string literal (including quotes).
static void buf_json_string(buf_t *b, const char *s) {
	buf_str(b, "\"");
	for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
		switch (*p) {
		case '"': buf_str(b, "\\\""); break;
		case '\\': buf_str(b, "\\\\"); break;
		case '\n': buf_str(b, "\\n"); break;
		case '\r': buf_str(b, "\\r"); break;
		case '\t': buf_str(b, "\\t"); break;
		default:
			if (*p < 0x20) {
				buf_fmt(b, "\\u%04x", *p);
			} else {
				buf_add(b, (const char *)p, 1);
			}
			break;
		}
	}
	buf_str(b, "\"");
}

// Appends a "name":"value" JSON object field with optional leading comma.
static void buf_json_field(buf_t *b, const char *name, const char *value, bool comma) {
	buf_fmt(b, "\"%s\":", name);
	buf_json_string(b, value);
	if (comma) {
		buf_str(b, ",");
	}
}

// ---------------------------------------------------------------------------
// Client state
// ---------------------------------------------------------------------------

typedef struct {
	int fd;
	char request[REQUEST_MAX];
	size_t request_len;

	buf_t out;
	size_t sent;

	FILE *file;
	long long file_left;
	bool head_only;
	char chunk[STREAM_CHUNK];
	size_t chunk_len;
	size_t chunk_sent;
	uint32_t opened_ms;
} client_t;

static client_t clients[MAX_CLIENTS];

// Closes a client socket/file handle and releases all pending send buffers.
static void client_close(client_t *c) {
	if (c->fd >= 0) {
		close(c->fd);
	}
	if (c->file) {
		fclose(c->file);
	}
	buf_free(&c->out);
	memset(c, 0, sizeof(*c));
	c->fd = -1;
}

// Builds an HTTP/1.1 response header and optional body with CORS headers.
static void reply_raw(client_t *c, const char *status, const char *type, const char *body, size_t body_len) {
	buf_fmt(&c->out, "HTTP/1.1 %s\r\n", status);
	buf_fmt(&c->out, "Content-Type: %s\r\n", type);
	buf_fmt(&c->out, "Content-Length: %zu\r\n", body_len);
	buf_str(&c->out, "Access-Control-Allow-Origin: *\r\n");
	buf_str(&c->out, "Connection: close\r\n\r\n");
	if (!c->head_only && body && body_len) {
		buf_add(&c->out, body, body_len);
	}
}

// Sends a 200 OK JSON response and takes ownership of the dynamic buffer.
static void reply_json(client_t *c, buf_t *json) {
	buf_t head;
	memset(&head, 0, sizeof(head));
	buf_fmt(&head, "HTTP/1.1 200 OK\r\n");
	buf_str(&head, "Content-Type: application/json; charset=utf-8\r\n");
	buf_fmt(&head, "Content-Length: %zu\r\n", json->len);
	buf_str(&head, "Cache-Control: no-store\r\n");
	buf_str(&head, "Access-Control-Allow-Origin: *\r\n");
	buf_str(&head, "Connection: close\r\n\r\n");
	if (!c->head_only && json->data && json->len) {
		buf_add(&head, json->data, json->len);
	}
	buf_free(&c->out);
	c->out = head;
	buf_free(json);
}

// Sends a short plain-text/JSON error or status HTTP response.
static void reply_status(client_t *c, const char *status, const char *msg) {
	reply_raw(c, status, "text/plain; charset=utf-8", msg, strlen(msg));
}

// ---------------------------------------------------------------------------
// Query / header parsing
// ---------------------------------------------------------------------------

// Converts one ASCII hex digit to 0..15, or -1 if invalid.
static int hex_val(char ch) {
	if (ch >= '0' && ch <= '9') {
		return ch - '0';
	}
	if (ch >= 'a' && ch <= 'f') {
		return ch - 'a' + 10;
	}
	if (ch >= 'A' && ch <= 'F') {
		return ch - 'A' + 10;
	}
	return -1;
}

// Extracts and URL-decodes a single query string parameter by key.
static bool query_value(const char *query, const char *key, char *out, size_t out_size) {
	size_t key_len = strlen(key);
	const char *at = query;
	while (at && *at) {
		const char *end = strchr(at, '&');
		size_t pair_len = end ? (size_t)(end - at) : strlen(at);
		if (pair_len > key_len && at[key_len] == '=' && strncmp(at, key, key_len) == 0) {
			const char *val = at + key_len + 1;
			size_t val_len = pair_len - key_len - 1;
			size_t n = 0;
			for (size_t i = 0; i < val_len && n + 1 < out_size; i++) {
				if (val[i] == '%' && i + 2 < val_len) {
					int hi = hex_val(val[i + 1]);
					int lo = hex_val(val[i + 2]);
					if (hi >= 0 && lo >= 0) {
						out[n++] = (char)((hi << 4) | lo);
						i += 2;
						continue;
					}
				} else if (val[i] == '+') {
					out[n++] = ' ';
					continue;
				}
				out[n++] = val[i];
			}
			out[n] = '\0';
			return true;
		}
		at = end ? end + 1 : NULL;
	}
	return false;
}

// Performs a case-insensitive lookup of an HTTP request header value.
static bool request_header(const char *request, const char *name, char *out, size_t out_size) {
	size_t name_len = strlen(name);
	const char *at = strchr(request, '\n');
	if (!at) {
		return false;
	}
	at++;
	while (*at && *at != '\r' && *at != '\n') {
		const char *eol = strpbrk(at, "\r\n");
		size_t line_len = eol ? (size_t)(eol - at) : strlen(at);
		if (line_len > name_len && at[name_len] == ':' && strncasecmp(at, name, name_len) == 0) {
			const char *val = at + name_len + 1;
			size_t val_len = line_len - name_len - 1;
			while (val_len > 0 && (*val == ' ' || *val == '\t')) {
				val++;
				val_len--;
			}
			while (val_len > 0 && (val[val_len - 1] == ' ' || val[val_len - 1] == '\t')) {
				val_len--;
			}
			if (val_len >= out_size) {
				val_len = out_size - 1;
			}
			memcpy(out, val, val_len);
			out[val_len] = '\0';
			return true;
		}
		if (!eol) {
			break;
		}
		at = (eol[0] == '\r' && eol[1] == '\n') ? eol + 2 : eol + 1;
	}
	return false;
}

// Resolves a requested path via realpath() and rejects escapes outside card_root.
static bool resolve_under_card(const char *asked, char *real_out, size_t real_size, char *root_out, size_t root_size) {
	char root[sizeof(card_root)];
	pthread_mutex_lock(&lock);
	snprintf(root, sizeof(root), "%s", card_root);
	pthread_mutex_unlock(&lock);

	char real_root[PATH_MAX];
	char real[PATH_MAX];
	if (!root[0] || !realpath(root, real_root)) {
		return false;
	}
	if (!realpath(asked && asked[0] ? asked : root, real)) {
		return false;
	}
	size_t root_len = strlen(real_root);
	if (strncmp(real, real_root, root_len) != 0 || (real[root_len] != '\0' && real[root_len] != '/')) {
		return false;
	}
	if (real_out) {
		snprintf(real_out, real_size, "%s", real);
	}
	if (root_out) {
		snprintf(root_out, root_size, "%s", real_root);
	}
	return true;
}

static const char *audio_mime_for_path(const char *path) {
	const char *dot = path ? strrchr(path, '.') : NULL;
	if (!dot || !dot[1]) {
		return "application/octet-stream";
	}
	if (strcasecmp(dot, ".mp3") == 0) return "audio/mpeg";
	if (strcasecmp(dot, ".flac") == 0) return "audio/flac";
	if (strcasecmp(dot, ".wav") == 0) return "audio/wav";
	if (strcasecmp(dot, ".ogg") == 0) return "audio/ogg";
	if (strcasecmp(dot, ".opus") == 0) return "audio/opus";
	if (strcasecmp(dot, ".m4a") == 0 || strcasecmp(dot, ".m4b") == 0 || strcasecmp(dot, ".mp4") == 0) return "audio/mp4";
	if (strcasecmp(dot, ".aac") == 0) return "audio/aac";
	if (strcasecmp(dot, ".aif") == 0 || strcasecmp(dot, ".aiff") == 0 || strcasecmp(dot, ".aifc") == 0) return "audio/aiff";
	if (strcasecmp(dot, ".caf") == 0) return "audio/x-caf";
	if (strcasecmp(dot, ".wv") == 0 || strcasecmp(dot, ".wvc") == 0) return "audio/x-wavpack";
	if (strcasecmp(dot, ".ape") == 0) return "audio/x-ape";
	if (strcasecmp(dot, ".dsf") == 0) return "audio/x-dsf";
	if (strcasecmp(dot, ".dff") == 0) return "audio/x-dff";
	return "application/octet-stream";
}

static const char *art_mime_of(const unsigned char *data, size_t len) {
	if (len >= 8 && data[0] == 0x89 && data[1] == 'P' && data[2] == 'N' && data[3] == 'G') {
		return "image/png";
	}
	if (len >= 12 && memcmp(data, "RIFF", 4) == 0 && memcmp(data + 8, "WEBP", 4) == 0) {
		return "image/webp";
	}
	return "image/jpeg";
}

// ---------------------------------------------------------------------------
// Routes
// ---------------------------------------------------------------------------

// Handles GET /api/info: returns device name, accent hex, track count, and port.
static void route_info(client_t *c) {
	uint32_t acc;
	pthread_mutex_lock(&lock);
	acc = accent_rgb;
	pthread_mutex_unlock(&lock);

	int track_count = 0;
	sqlite3 *db = db_get_readonly();
	if (db) {
		sqlite3_stmt *st = NULL;
		if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM MEDIA_TABLE", -1, &st, NULL) == SQLITE_OK &&
			sqlite3_step(st) == SQLITE_ROW) {
			track_count = sqlite3_column_int(st, 0);
		}
		sqlite3_finalize(st);
	}

	char accent_hex[8];
	snprintf(accent_hex, sizeof(accent_hex), "#%06x", acc & 0xFFFFFFu);

	buf_t j;
	memset(&j, 0, sizeof(j));
	buf_str(&j, "{");
	buf_json_field(&j, "name", device_name_text[0] ? device_name_text : DEFAULT_NAME, true);
	buf_json_field(&j, "accent", accent_hex, true);
	buf_fmt(&j, "\"tracks\":%d,\"port\":%d}", track_count, SONIXWEB_PORT);
	reply_json(c, &j);
}

// Parses an HTTP Range: bytes=... header for 206 Partial Content seeking.
static int parse_byte_range(const char *range, long long total, long long *start, long long *end) {
	if (!range || !range[0] || strncasecmp(range, "bytes=", 6) != 0) {
		return 0;
	}
	const char *spec = range + 6;
	if (strchr(spec, ',') != NULL) {
		return 0;
	}
	if (total <= 0) {
		return -1;
	}
	const char *dash = strchr(spec, '-');
	if (!dash) {
		return 0;
	}
	if (dash == spec) {
		char *e = NULL;
		long long suffix = strtoll(dash + 1, &e, 10);
		if (e == dash + 1 || suffix <= 0) {
			return -1;
		}
		if (suffix > total) {
			suffix = total;
		}
		*start = total - suffix;
		*end = total - 1;
		return 1;
	}
	char *e1 = NULL;
	long long s = strtoll(spec, &e1, 10);
	if (e1 == spec || e1 != dash || s < 0 || s >= total) {
		return -1;
	}
	long long en = total - 1;
	if (dash[1] != '\0') {
		char *e2 = NULL;
		en = strtoll(dash + 1, &e2, 10);
		if (e2 == dash + 1 || en < s) {
			return -1;
		}
		if (en >= total) {
			en = total - 1;
		}
	}
	*start = s;
	*end = en;
	return 1;
}

// Handles GET/HEAD /api/stream with Range/206/416, >2 GB offsets, and &download=1.
static void route_stream(client_t *c, const char *query) {
	char asked[SONIXWEB_PATH_MAX] = "";
	if (!query_value(query, "path", asked, sizeof(asked)) || !asked[0]) {
		reply_status(c, "400 Bad Request", "no path");
		return;
	}
	char real[PATH_MAX];
	if (!resolve_under_card(asked, real, sizeof(real), NULL, 0)) {
		reply_status(c, "403 Forbidden", "not allowed");
		return;
	}
	struct stat st;
	if (stat(real, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
		reply_status(c, "404 Not Found", "not a file");
		return;
	}

	long long total = (long long)st.st_size;
	long long start = 0;
	long long end = total - 1;
	char range_hdr[128] = "";
	int range_res = 0;
	if (request_header(c->request, "Range", range_hdr, sizeof(range_hdr))) {
		range_res = parse_byte_range(range_hdr, total, &start, &end);
		if (range_res < 0) {
			buf_fmt(&c->out, "HTTP/1.1 416 Range Not Satisfiable\r\n");
			buf_fmt(&c->out, "Content-Range: bytes */%lld\r\n", total);
			buf_str(&c->out, "Accept-Ranges: bytes\r\n");
			buf_str(&c->out, "Content-Length: 0\r\n");
			buf_str(&c->out, "Access-Control-Allow-Origin: *\r\n");
			buf_str(&c->out, "Connection: close\r\n\r\n");
			return;
		}
	}

	long long length = end - start + 1;
	FILE *f = NULL;
	if (!c->head_only) {
		f = fopen(real, "rb");
		if (!f) {
			reply_status(c, "500 Internal Server Error", "cannot open file");
			return;
		}
		if (start > 0 && fseeko(f, (off_t)start, SEEK_SET) != 0) {
			fclose(f);
			reply_status(c, "500 Internal Server Error", "cannot seek file");
			return;
		}
	}

	char dl_flag[8] = "";
	bool download = query_value(query, "download", dl_flag, sizeof(dl_flag)) && dl_flag[0] == '1';

	buf_fmt(&c->out, "HTTP/1.1 %s\r\n", range_res == 1 ? "206 Partial Content" : "200 OK");
	buf_fmt(&c->out, "Content-Type: %s\r\n", audio_mime_for_path(real));
	buf_fmt(&c->out, "Content-Length: %lld\r\n", length);
	buf_str(&c->out, "Accept-Ranges: bytes\r\n");
	if (range_res == 1) {
		buf_fmt(&c->out, "Content-Range: bytes %lld-%lld/%lld\r\n", start, end, total);
	}
	if (download) {
		const char *base = strrchr(real, '/');
		base = base ? base + 1 : real;
		buf_str(&c->out, "Content-Disposition: attachment; filename=\"");
		for (const char *p = base; *p; p++) {
			char ch = (*p == '"' || *p == '\\' || *p == '\r' || *p == '\n') ? '_' : *p;
			buf_add(&c->out, &ch, 1);
		}
		buf_str(&c->out, "\"\r\n");
	}
	buf_str(&c->out, "Access-Control-Allow-Origin: *\r\n");
	buf_str(&c->out, "Access-Control-Expose-Headers: Content-Length, Content-Range, Accept-Ranges\r\n");
	buf_str(&c->out, "Cache-Control: private, max-age=300\r\n");
	buf_str(&c->out, "Connection: close\r\n\r\n");

	if (f) {
		c->file = f;
		c->file_left = length;
	}
}

// Parses optional &max=N thumbnail dimension clamp (0 means full original size).
static int parse_max_side(const char *query) {
	char text[16] = "";
	if (!query_value(query, "max", text, sizeof(text)) || !text[0]) {
		return 0;
	}
	int max_side = atoi(text);
	if (max_side < 64) max_side = 64;
	if (max_side > 1024) max_side = 1024;
	return max_side;
}

// Handles GET/HEAD /api/cover with optional JPEG resizing and ETag/304 caching.
static void route_cover(client_t *c, const char *query) {
	char asked[SONIXWEB_PATH_MAX] = "";
	if (!query_value(query, "path", asked, sizeof(asked)) || !asked[0]) {
		reply_status(c, "400 Bad Request", "no path");
		return;
	}
	struct stat st;
	if (stat(asked, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > 8 * 1024 * 1024) {
		reply_status(c, "404 Not Found", "no cover");
		return;
	}
	char etag[64];
	snprintf(etag, sizeof(etag), "\"c-%lx-%lx\"", (unsigned long)st.st_mtime, (unsigned long)st.st_size);
	char inm[128] = "";
	if (request_header(c->request, "If-None-Match", inm, sizeof(inm)) && strcmp(inm, etag) == 0) {
		buf_fmt(&c->out, "HTTP/1.1 304 Not Modified\r\nETag: %s\r\nCache-Control: public, max-age=86400\r\nAccess-Control-Allow-Origin: *\r\nConnection: close\r\n\r\n", etag);
		return;
	}
	int max_side = parse_max_side(query);
	if (max_side > 0 && st.st_size > 32768) {
		FILE *rf = fopen(asked, "rb");
		if (rf) {
			unsigned char *raw = malloc((size_t)st.st_size);
			if (raw && fread(raw, 1, (size_t)st.st_size, rf) == (size_t)st.st_size) {
				size_t slen = 0;
				uint8_t *shrunk = art_shrink_to_jpeg(raw, (size_t)st.st_size, max_side, 78, &slen);
				if (shrunk && slen > 0) {
					buf_fmt(&c->out, "HTTP/1.1 200 OK\r\nContent-Type: image/jpeg\r\nContent-Length: %zu\r\nETag: %s\r\nCache-Control: public, max-age=86400\r\nAccess-Control-Allow-Origin: *\r\nConnection: close\r\n\r\n", slen, etag);
					if (!c->head_only) buf_add(&c->out, (const char *)shrunk, slen);
					free(shrunk);
					free(raw);
					fclose(rf);
					return;
				}
				free(shrunk);
			}
			free(raw);
			fclose(rf);
		}
	}
	FILE *f = c->head_only ? NULL : fopen(asked, "rb");
	if (!c->head_only && !f) {
		reply_status(c, "404 Not Found", "no cover");
		return;
	}
	const char *type = "image/jpeg";
	size_t len = strlen(asked);
	if (len > 4 && strcasecmp(asked + len - 4, ".png") == 0) {
		type = "image/png";
	}
	buf_fmt(&c->out, "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nContent-Length: %lld\r\nETag: %s\r\nCache-Control: public, max-age=86400\r\nAccess-Control-Allow-Origin: *\r\nConnection: close\r\n\r\n", type, (long long)st.st_size, etag);
	if (f) {
		c->file = f;
		c->file_left = (long long)st.st_size;
	}
}

// Handles GET/HEAD /api/art (embedded/sidecar cover) with resizing and ETag/304.
static void route_art(client_t *c, const char *query) {
	char asked[SONIXWEB_PATH_MAX] = "";
	if (!query_value(query, "path", asked, sizeof(asked)) || !asked[0]) {
		reply_status(c, "400 Bad Request", "no path");
		return;
	}
	struct stat st;
	char etag[64] = "";
	if (stat(asked, &st) == 0) {
		snprintf(etag, sizeof(etag), "\"a-%lx-%lx\"", (unsigned long)st.st_mtime, (unsigned long)st.st_size);
		char inm[128] = "";
		if (request_header(c->request, "If-None-Match", inm, sizeof(inm)) && strcmp(inm, etag) == 0) {
			buf_fmt(&c->out, "HTTP/1.1 304 Not Modified\r\nETag: %s\r\nCache-Control: public, max-age=86400\r\nAccess-Control-Allow-Origin: *\r\nConnection: close\r\n\r\n", etag);
			return;
		}
	}
	albumart_t art;
	memset(&art, 0, sizeof(art));
	if (!albumart_load_for_file(asked, &art) || !art.data || art.size == 0 || albumart_faulted(&art)) {
		albumart_free(&art);
		reply_status(c, "404 Not Found", "no artwork");
		return;
	}
	int max_side = parse_max_side(query);
	if (max_side > 0) {
		size_t slen = 0;
		uint8_t *shrunk = art_shrink_to_jpeg(art.data, art.size, max_side, 78, &slen);
		if (shrunk && slen > 0) {
			buf_fmt(&c->out, "HTTP/1.1 200 OK\r\nContent-Type: image/jpeg\r\nContent-Length: %zu\r\n", slen);
			if (etag[0]) buf_fmt(&c->out, "ETag: %s\r\n", etag);
			buf_str(&c->out, "Cache-Control: public, max-age=86400\r\nAccess-Control-Allow-Origin: *\r\nConnection: close\r\n\r\n");
			if (!c->head_only) buf_add(&c->out, (const char *)shrunk, slen);
			free(shrunk);
			albumart_free(&art);
			return;
		}
		free(shrunk);
	}
	buf_fmt(&c->out, "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nContent-Length: %zu\r\n", art_mime_of(art.data, art.size), art.size);
	if (etag[0]) buf_fmt(&c->out, "ETag: %s\r\n", etag);
	buf_str(&c->out, "Cache-Control: public, max-age=86400\r\nAccess-Control-Allow-Origin: *\r\nConnection: close\r\n\r\n");
	if (!c->head_only) {
		buf_add(&c->out, (const char *)art.data, art.size);
	}
	albumart_free(&art);
}

// Handles GET /api/lyrics: returns synced LRC or plain lyrics via lyrics_load().
static void route_lyrics(client_t *c, const char *query) {
	char asked[SONIXWEB_PATH_MAX] = "";
	char title[SONIXWEB_TEXT_MAX] = "";
	if (!query_value(query, "path", asked, sizeof(asked)) || !asked[0]) {
		reply_status(c, "400 Bad Request", "no path");
		return;
	}
	query_value(query, "title", title, sizeof(title));
	char real[PATH_MAX];
	if (!resolve_under_card(asked, real, sizeof(real), NULL, 0)) {
		reply_status(c, "403 Forbidden", "not allowed");
		return;
	}
	lyrics_t lyr;
	memset(&lyr, 0, sizeof(lyr));
	buf_t j;
	memset(&j, 0, sizeof(j));
	if (!lyrics_load(real, title[0] ? title : NULL, &lyr) || lyr.count <= 0) {
		lyrics_free(&lyr);
		buf_str(&j, "{\"synced\":false,\"lines\":[]}");
		reply_json(c, &j);
		return;
	}
	buf_fmt(&j, "{\"synced\":%s,\"lines\":[", lyr.synced ? "true" : "false");
	for (int i = 0; i < lyr.count; i++) {
		if (i > 0) buf_str(&j, ",");
		buf_fmt(&j, "{\"ms\":%d,", (int)lyr.lines[i].ms);
		buf_json_field(&j, "text", lyr.lines[i].text ? lyr.lines[i].text : "", false);
		buf_str(&j, "}");
	}
	buf_str(&j, "]}");
	lyrics_free(&lyr);
	reply_json(c, &j);
}

// Parses and clamps offset/limit query parameters for paginated library endpoints.
static void parse_paging(const char *query, int *offset_out, int *limit_out) {
	char text[24] = "";
	int offset = 0;
	int limit = WEB_PAGE_DEFAULT_LIMIT;
	if (query_value(query, "offset", text, sizeof(text)) && text[0]) {
		offset = atoi(text);
	}
	if (query_value(query, "limit", text, sizeof(text)) && text[0]) {
		limit = atoi(text);
	}
	if (offset < 0) offset = 0;
	if (limit < 1) limit = 1;
	if (limit > WEB_PAGE_MAX_LIMIT) limit = WEB_PAGE_MAX_LIMIT;
	*offset_out = offset;
	*limit_out = limit;
}

// Binds a %query% pattern for case-insensitive SQLite LIKE filtering.
static void bind_like(sqlite3_stmt *st, int idx, const char *q) {
	char pat[SONIXWEB_TEXT_MAX + 4];
	snprintf(pat, sizeof(pat), "%%%s%%", q);
	sqlite3_bind_text(st, idx, pat, -1, SQLITE_TRANSIENT);
}

// Handles GET /api/tracks with search, album/artist/genre/ext/quality filters, sort, and paging.
static void route_tracks(client_t *c, const char *query) {
	int offset = 0, limit = WEB_PAGE_DEFAULT_LIMIT;
	parse_paging(query, &offset, &limit);

	char q[SONIXWEB_TEXT_MAX] = "";
	char album[SONIXWEB_TEXT_MAX] = "";
	char artist[SONIXWEB_TEXT_MAX] = "";
	char genre[SONIXWEB_TEXT_MAX] = "";
	char ext_list[192] = "";
	char quality[24] = "";
	char sort[32] = "";
	char dir[8] = "";
	query_value(query, "q", q, sizeof(q));
	query_value(query, "album", album, sizeof(album));
	query_value(query, "artist", artist, sizeof(artist));
	query_value(query, "genre", genre, sizeof(genre));
	query_value(query, "ext", ext_list, sizeof(ext_list));
	query_value(query, "quality", quality, sizeof(quality));
	query_value(query, "sort", sort, sizeof(sort));
	query_value(query, "dir", dir, sizeof(dir));

	bool desc = (strcasecmp(dir, "desc") == 0);
	const char *d = desc ? "DESC" : "ASC";

	char order_by[160];
	if (strcmp(sort, "artist") == 0) {
		snprintf(order_by, sizeof(order_by), "artist COLLATE NOCASE %s, album COLLATE NOCASE ASC, disc ASC, ck_id ASC, name COLLATE NOCASE ASC", d);
	} else if (strcmp(sort, "album") == 0) {
		snprintf(order_by, sizeof(order_by), "album COLLATE NOCASE %s, disc ASC, ck_id ASC, name COLLATE NOCASE ASC", d);
	} else if (strcmp(sort, "year") == 0) {
		snprintf(order_by, sizeof(order_by), "year %s, album COLLATE NOCASE ASC, disc ASC, ck_id ASC, name COLLATE NOCASE ASC", desc ? "ASC" : "DESC");
	} else if (strcmp(sort, "added") == 0) {
		snprintf(order_by, sizeof(order_by), "mtime %s, name COLLATE NOCASE ASC", desc ? "ASC" : "DESC");
	} else if (strcmp(sort, "track") == 0) {
		snprintf(order_by, sizeof(order_by), "disc %s, ck_id %s, name COLLATE NOCASE ASC", d, d);
	} else if (strcmp(sort, "duration") == 0) {
		snprintf(order_by, sizeof(order_by), "duration %s, name COLLATE NOCASE ASC", d);
	} else {
		snprintf(order_by, sizeof(order_by), "name COLLATE NOCASE %s, artist COLLATE NOCASE ASC", d);
	}

	char where[1024] = "WHERE path<>''";
	size_t wlen = strlen(where);
	if (q[0]) {
		wlen += (size_t)snprintf(where + wlen, sizeof(where) - wlen,
								 " AND (name LIKE ?1 OR artist LIKE ?1 OR album LIKE ?1 OR album_artist LIKE ?1)");
	}
	if (album[0]) {
		wlen += (size_t)snprintf(where + wlen, sizeof(where) - wlen, " AND album=?2 COLLATE NOCASE");
	}
	if (artist[0]) {
		wlen += (size_t)snprintf(where + wlen, sizeof(where) - wlen,
								 " AND (artist=?3 COLLATE NOCASE OR album_artist=?3 COLLATE NOCASE)");
	}
	if (genre[0]) {
		wlen += (size_t)snprintf(where + wlen, sizeof(where) - wlen, " AND genre=?4 COLLATE NOCASE");
	}
	if (strcmp(quality, "hires") == 0) {
		wlen += (size_t)snprintf(where + wlen, sizeof(where) - wlen, " AND (bit>=24 OR sample_rate>48000)");
	} else if (strcmp(quality, "lossless") == 0) {
		wlen += (size_t)snprintf(where + wlen, sizeof(where) - wlen,
								 " AND (LOWER(path) LIKE '%%.flac' OR LOWER(path) LIKE '%%.wav' OR LOWER(path) LIKE '%%.aif'"
								 " OR LOWER(path) LIKE '%%.aiff' OR LOWER(path) LIKE '%%.aifc' OR LOWER(path) LIKE '%%.wv'"
								 " OR LOWER(path) LIKE '%%.ape' OR LOWER(path) LIKE '%%.dsf' OR LOWER(path) LIKE '%%.dff' OR (bit>=16 AND format IN (0,1,4,7,8,9)))");
	} else if (strcmp(quality, "lossy") == 0) {
		wlen += (size_t)snprintf(where + wlen, sizeof(where) - wlen,
								 " AND (LOWER(path) LIKE '%%.mp3' OR LOWER(path) LIKE '%%.ogg' OR LOWER(path) LIKE '%%.opus'"
								 " OR LOWER(path) LIKE '%%.aac' OR (LOWER(path) LIKE '%%.m4a' AND format<>8))");
	}
	if (ext_list[0]) {
		char ext_copy[192];
		snprintf(ext_copy, sizeof(ext_copy), "%s", ext_list);
		bool first_ext = true;
		char *saveptr = NULL;
		for (char *tok = strtok_r(ext_copy, ",", &saveptr); tok; tok = strtok_r(NULL, ",", &saveptr)) {
			while (*tok == '.' || *tok == ' ') tok++;
			bool safe = tok[0] != '\0';
			for (const char *p = tok; *p; p++) {
				if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9'))) {
					safe = false;
					break;
				}
			}
			if (!safe || wlen + 36 >= sizeof(where)) continue;
			wlen += (size_t)snprintf(where + wlen, sizeof(where) - wlen,
									 "%sLOWER(path) LIKE '%%.%s'", first_ext ? " AND (" : " OR ", tok);
			first_ext = false;
		}
		if (!first_ext && wlen + 2 < sizeof(where)) {
			wlen += (size_t)snprintf(where + wlen, sizeof(where) - wlen, ")");
		}
	}

	buf_t j;
	memset(&j, 0, sizeof(j));
	int total = 0;

	sqlite3 *db = db_get_readonly();
	if (db) {
		char sql[1400];
		sqlite3_stmt *st = NULL;

		snprintf(sql, sizeof(sql), "SELECT COUNT(*) FROM MEDIA_TABLE %s", where);
		if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK) {
			if (q[0]) bind_like(st, 1, q);
			if (album[0]) sqlite3_bind_text(st, 2, album, -1, SQLITE_TRANSIENT);
			if (artist[0]) sqlite3_bind_text(st, 3, artist, -1, SQLITE_TRANSIENT);
			if (genre[0]) sqlite3_bind_text(st, 4, genre, -1, SQLITE_TRANSIENT);
			if (sqlite3_step(st) == SQLITE_ROW) total = sqlite3_column_int(st, 0);
		}
		sqlite3_finalize(st);
		st = NULL;

		buf_fmt(&j, "{\"total\":%d,\"offset\":%d,\"limit\":%d,\"tracks\":[", total, offset, limit);
		snprintf(sql, sizeof(sql),
				 "SELECT path,name,artist,album,album_artist,genre,year,disc,ck_id,duration,"
				 "sample_rate,bit_rate,bit,format,quality,album_pic_path FROM MEDIA_TABLE %s"
				 " ORDER BY %s LIMIT ?5 OFFSET ?6",
				 where, order_by);
		if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK) {
			if (q[0]) bind_like(st, 1, q);
			if (album[0]) sqlite3_bind_text(st, 2, album, -1, SQLITE_TRANSIENT);
			if (artist[0]) sqlite3_bind_text(st, 3, artist, -1, SQLITE_TRANSIENT);
			if (genre[0]) sqlite3_bind_text(st, 4, genre, -1, SQLITE_TRANSIENT);
			sqlite3_bind_int(st, 5, limit);
			sqlite3_bind_int(st, 6, offset);

			bool first = true;
			while (sqlite3_step(st) == SQLITE_ROW) {
				const char *p = (const char *)sqlite3_column_text(st, 0);
				if (!p || !p[0]) continue;
				const char *title = (const char *)sqlite3_column_text(st, 1);
				const char *ar = (const char *)sqlite3_column_text(st, 2);
				const char *al = (const char *)sqlite3_column_text(st, 3);
				const char *aa = (const char *)sqlite3_column_text(st, 4);
				const char *ge = (const char *)sqlite3_column_text(st, 5);
				const char *qual = (const char *)sqlite3_column_text(st, 14);
				const char *cov = (const char *)sqlite3_column_text(st, 15);
				buf_str(&j, first ? "{" : ",{");
				first = false;
				buf_json_field(&j, "path", p, true);
				buf_json_field(&j, "title", title ? title : "", true);
				buf_json_field(&j, "artist", ar ? ar : "", true);
				buf_json_field(&j, "album", al ? al : "", true);
				buf_json_field(&j, "album_artist", aa ? aa : "", true);
				buf_json_field(&j, "genre", ge ? ge : "", true);
				buf_fmt(&j, "\"year\":%d,\"disc\":%d,\"track\":%d,\"duration\":%d,",
						sqlite3_column_int(st, 6), sqlite3_column_int(st, 7),
						sqlite3_column_int(st, 8), sqlite3_column_int(st, 9));
				buf_fmt(&j, "\"sample_rate\":%d,\"bitrate\":%d,\"bits\":%d,\"format\":%d,",
						sqlite3_column_int(st, 10), sqlite3_column_int(st, 11),
						sqlite3_column_int(st, 12), sqlite3_column_int(st, 13));
				buf_json_field(&j, "quality", qual ? qual : "", true);
				buf_json_field(&j, "cover", cov ? cov : "", false);
				buf_str(&j, "}");
			}
		}
		sqlite3_finalize(st);
		buf_str(&j, "]}");
	} else {
		buf_fmt(&j, "{\"total\":0,\"offset\":%d,\"limit\":%d,\"tracks\":[]}", offset, limit);
	}
	reply_json(c, &j);
}

// Handles GET /api/albums: paginated album summary with track counts and cover paths.
static void route_albums(client_t *c, const char *query) {
	int offset = 0, limit = WEB_PAGE_DEFAULT_LIMIT;
	parse_paging(query, &offset, &limit);
	char q[SONIXWEB_TEXT_MAX] = "";
	query_value(query, "q", q, sizeof(q));

	buf_t j;
	memset(&j, 0, sizeof(j));
	int total = 0;

	sqlite3 *db = db_get_readonly();
	if (db) {
		const char *where = q[0] ? "WHERE album<>'' AND (album LIKE ?1 OR album_artist LIKE ?1 OR artist LIKE ?1)"
								 : "WHERE album<>''";
		char sql[640];
		sqlite3_stmt *st = NULL;

		snprintf(sql, sizeof(sql), "SELECT COUNT(*) FROM (SELECT 1 FROM MEDIA_TABLE %s GROUP BY album COLLATE NOCASE)", where);
		if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK) {
			if (q[0]) bind_like(st, 1, q);
			if (sqlite3_step(st) == SQLITE_ROW) total = sqlite3_column_int(st, 0);
		}
		sqlite3_finalize(st);
		st = NULL;

		buf_fmt(&j, "{\"total\":%d,\"offset\":%d,\"limit\":%d,\"albums\":[", total, offset, limit);
		snprintf(sql, sizeof(sql),
				 "SELECT album, COALESCE(NULLIF(MAX(album_artist),''), MAX(artist)), COUNT(*),"
				 " MAX(year), MIN(path), COALESCE(MAX(NULLIF(album_pic_path,'')),'')"
				 " FROM MEDIA_TABLE %s GROUP BY album COLLATE NOCASE ORDER BY album COLLATE NOCASE LIMIT ?2 OFFSET ?3",
				 where);
		if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK) {
			if (q[0]) bind_like(st, 1, q);
			sqlite3_bind_int(st, 2, limit);
			sqlite3_bind_int(st, 3, offset);
			bool first = true;
			while (sqlite3_step(st) == SQLITE_ROW) {
				const char *al = (const char *)sqlite3_column_text(st, 0);
				if (!al || !al[0]) continue;
				const char *ar = (const char *)sqlite3_column_text(st, 1);
				const char *sample = (const char *)sqlite3_column_text(st, 4);
				const char *cov = (const char *)sqlite3_column_text(st, 5);
				buf_str(&j, first ? "{" : ",{");
				first = false;
				buf_json_field(&j, "name", al, true);
				buf_json_field(&j, "artist", ar ? ar : "", true);
				buf_fmt(&j, "\"count\":%d,\"year\":%d,", sqlite3_column_int(st, 2), sqlite3_column_int(st, 3));
				buf_json_field(&j, "sample_path", sample ? sample : "", true);
				buf_json_field(&j, "cover", cov ? cov : "", false);
				buf_str(&j, "}");
			}
		}
		sqlite3_finalize(st);
		buf_str(&j, "]}");
	} else {
		buf_fmt(&j, "{\"total\":0,\"offset\":%d,\"limit\":%d,\"albums\":[]}", offset, limit);
	}
	reply_json(c, &j);
}

// Shared paginated SQLite GROUP BY handler for /api/artists and /api/genres.
static void route_grouped(client_t *c, const char *query, const char *col, const char *key) {
	int offset = 0, limit = WEB_PAGE_DEFAULT_LIMIT;
	parse_paging(query, &offset, &limit);
	char q[SONIXWEB_TEXT_MAX] = "";
	query_value(query, "q", q, sizeof(q));

	buf_t j;
	memset(&j, 0, sizeof(j));
	int total = 0;

	sqlite3 *db = db_get_readonly();
	if (db) {
		char sql[512];
		sqlite3_stmt *st = NULL;
		if (q[0]) {
			snprintf(sql, sizeof(sql),
					 "SELECT COUNT(*) FROM (SELECT 1 FROM MEDIA_TABLE WHERE %s<>'' AND %s LIKE ?1 GROUP BY %s COLLATE NOCASE)",
					 col, col, col);
		} else {
			snprintf(sql, sizeof(sql),
					 "SELECT COUNT(*) FROM (SELECT 1 FROM MEDIA_TABLE WHERE %s<>'' GROUP BY %s COLLATE NOCASE)",
					 col, col);
		}
		if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK) {
			if (q[0]) bind_like(st, 1, q);
			if (sqlite3_step(st) == SQLITE_ROW) total = sqlite3_column_int(st, 0);
		}
		sqlite3_finalize(st);
		st = NULL;

		buf_fmt(&j, "{\"total\":%d,\"offset\":%d,\"limit\":%d,\"%s\":[", total, offset, limit, key);
		if (q[0]) {
			snprintf(sql, sizeof(sql),
					 "SELECT %s, COUNT(*) FROM MEDIA_TABLE WHERE %s<>'' AND %s LIKE ?1"
					 " GROUP BY %s COLLATE NOCASE ORDER BY %s COLLATE NOCASE LIMIT ?2 OFFSET ?3",
					 col, col, col, col, col);
		} else {
			snprintf(sql, sizeof(sql),
					 "SELECT %s, COUNT(*) FROM MEDIA_TABLE WHERE %s<>''"
					 " GROUP BY %s COLLATE NOCASE ORDER BY %s COLLATE NOCASE LIMIT ?2 OFFSET ?3",
					 col, col, col, col);
		}
		if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK) {
			if (q[0]) bind_like(st, 1, q);
			sqlite3_bind_int(st, 2, limit);
			sqlite3_bind_int(st, 3, offset);
			bool first = true;
			while (sqlite3_step(st) == SQLITE_ROW) {
				const char *name = (const char *)sqlite3_column_text(st, 0);
				if (!name || !name[0]) continue;
				buf_str(&j, first ? "{" : ",{");
				first = false;
				buf_json_field(&j, "name", name, true);
				buf_fmt(&j, "\"count\":%d}", sqlite3_column_int(st, 1));
			}
		}
		sqlite3_finalize(st);
		buf_str(&j, "]}");
	} else {
		buf_fmt(&j, "{\"total\":0,\"offset\":%d,\"limit\":%d,\"%s\":[]}", offset, limit, key);
	}
	reply_json(c, &j);
}

// Handles GET /api/formats: returns cached track counts per audio file extension.
static void route_formats(client_t *c) {
	sqlite3 *db = db_get_readonly();
	if (db && g_formats_cache_valid && g_formats_cache_json[0]) {
		buf_t cached;
		memset(&cached, 0, sizeof(cached));
		buf_str(&cached, g_formats_cache_json);
		reply_json(c, &cached);
		return;
	}

	static const char *const KNOWN[] = {
		"mp3", "flac", "wav", "m4a", "m4b", "aac", "ogg", "opus",
		"aiff", "aif", "caf", "wv", "wvc", "ape", "dsf", "dff", "mp4"
	};
	int counts[sizeof(KNOWN) / sizeof(KNOWN[0])];
	memset(counts, 0, sizeof(counts));

	if (db) {
		sqlite3_stmt *st = NULL;
		if (sqlite3_prepare_v2(db, "SELECT path FROM MEDIA_TABLE WHERE path<>''", -1, &st, NULL) == SQLITE_OK) {
			while (sqlite3_step(st) == SQLITE_ROW) {
				const char *p = (const char *)sqlite3_column_text(st, 0);
				const char *dot = p ? strrchr(p, '.') : NULL;
				if (!dot || !dot[1]) continue;
				for (size_t i = 0; i < sizeof(KNOWN) / sizeof(KNOWN[0]); i++) {
					if (strcasecmp(dot + 1, KNOWN[i]) == 0) {
						counts[i]++;
						break;
					}
				}
			}
		}
		sqlite3_finalize(st);
	}

	buf_t j;
	memset(&j, 0, sizeof(j));
	buf_str(&j, "{\"formats\":[");
	for (size_t i = 0; i < sizeof(KNOWN) / sizeof(KNOWN[0]); i++) {
		if (i > 0) buf_str(&j, ",");
		buf_str(&j, "{");
		buf_json_field(&j, "ext", KNOWN[i], true);
		buf_fmt(&j, "\"count\":%d}", counts[i]);
	}
	buf_str(&j, "]}");
	if (db && j.data && j.len < sizeof(g_formats_cache_json)) {
		memcpy(g_formats_cache_json, j.data, j.len + 1);
		g_formats_cache_valid = true;
	}
	reply_json(c, &j);
}

// Handles POST /api/favourite: toggles a track in the player FAVOURITES SQLite table.
static void route_favourite_toggle(client_t *c, const char *query) {
	char asked[SONIXWEB_PATH_MAX] = "";
	char name[SONIXWEB_TEXT_MAX] = "";
	char artist[SONIXWEB_TEXT_MAX] = "";
	if (!query_value(query, "path", asked, sizeof(asked)) || !asked[0]) {
		reply_status(c, "400 Bad Request", "no path");
		return;
	}
	query_value(query, "name", name, sizeof(name));
	query_value(query, "artist", artist, sizeof(artist));

	char dbp[sizeof(db_path)];
	if (!index_path(dbp, sizeof(dbp))) {
		reply_status(c, "503 Service Unavailable", "no database");
		return;
	}

	bool starred = false;
	sqlite3 *rw = NULL;
	if (sqlite3_open_v2(dbp, &rw, SQLITE_OPEN_READWRITE, NULL) == SQLITE_OK) {
		sqlite3_busy_timeout(rw, 1500);
		sqlite3_stmt *st = NULL;
		bool exists = false;
		if (sqlite3_prepare_v2(rw, "SELECT 1 FROM FAVOURITES WHERE path=?1 LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
			sqlite3_bind_text(st, 1, asked, -1, SQLITE_TRANSIENT);
			exists = (sqlite3_step(st) == SQLITE_ROW);
		}
		sqlite3_finalize(st);
		st = NULL;

		if (exists) {
			if (sqlite3_prepare_v2(rw, "DELETE FROM FAVOURITES WHERE path=?1", -1, &st, NULL) == SQLITE_OK) {
				sqlite3_bind_text(st, 1, asked, -1, SQLITE_TRANSIENT);
				sqlite3_step(st);
			}
			sqlite3_finalize(st);
			starred = false;
		} else {
			if (sqlite3_prepare_v2(rw, "INSERT OR REPLACE INTO FAVOURITES(path,name,artist,added_at) VALUES(?1,?2,?3,?4)",
								   -1, &st, NULL) == SQLITE_OK) {
				sqlite3_bind_text(st, 1, asked, -1, SQLITE_TRANSIENT);
				sqlite3_bind_text(st, 2, name, -1, SQLITE_TRANSIENT);
				sqlite3_bind_text(st, 3, artist, -1, SQLITE_TRANSIENT);
				sqlite3_bind_int64(st, 4, (sqlite3_int64)time(NULL));
				sqlite3_step(st);
			}
			sqlite3_finalize(st);
			starred = true;
		}
	}
	sqlite3_close(rw);

	buf_t j;
	memset(&j, 0, sizeof(j));
	buf_fmt(&j, "{\"favourite\":%s}", starred ? "true" : "false");
	reply_json(c, &j);
}

// Handles GET /api/favourites: lists all tracks stored in the FAVOURITES table.
static void route_favourites(client_t *c) {
	buf_t j;
	memset(&j, 0, sizeof(j));
	buf_str(&j, "{\"favourites\":[");
	sqlite3 *db = db_get_readonly();
	if (db) {
		sqlite3_stmt *st = NULL;
		if (sqlite3_prepare_v2(db, "SELECT path,name,artist FROM FAVOURITES ORDER BY added_at DESC", -1, &st, NULL) == SQLITE_OK) {
			bool first = true;
			while (sqlite3_step(st) == SQLITE_ROW) {
				const char *p = (const char *)sqlite3_column_text(st, 0);
				if (!p || !p[0]) continue;
				const char *name = (const char *)sqlite3_column_text(st, 1);
				const char *artist = (const char *)sqlite3_column_text(st, 2);
				buf_str(&j, first ? "{" : ",{");
				first = false;
				buf_json_field(&j, "path", p, true);
				buf_json_field(&j, "name", name ? name : "", true);
				buf_json_field(&j, "artist", artist ? artist : "", false);
				buf_str(&j, "}");
			}
		}
		sqlite3_finalize(st);
	}
	buf_str(&j, "]}");
	reply_json(c, &j);
}

// Handles GET /api/playlists: lists all M3U_* playlists with track counts.
static void route_playlists(client_t *c) {
	buf_t j;
	memset(&j, 0, sizeof(j));
	buf_str(&j, "{\"playlists\":[");
	sqlite3 *db = db_get_readonly();
	if (db) {
		sqlite3_stmt *names = NULL;
		if (sqlite3_prepare_v2(db,
							   "SELECT name FROM sqlite_master WHERE type='table'"
							   " AND name LIKE 'M3U\\_%' ESCAPE '\\' ORDER BY name",
							   -1, &names, NULL) == SQLITE_OK) {
			bool first = true;
			while (sqlite3_step(names) == SQLITE_ROW) {
				const char *table = (const char *)sqlite3_column_text(names, 0);
				if (!table || strlen(table) <= 4 || strchr(table, '"')) continue;
				char sql[400];
				snprintf(sql, sizeof(sql), "SELECT COUNT(*) FROM \"%.300s\" WHERE present<>0", table);
				int count = 0;
				sqlite3_stmt *st = NULL;
				if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW) {
					count = sqlite3_column_int(st, 0);
				}
				sqlite3_finalize(st);
				buf_str(&j, first ? "{" : ",{");
				first = false;
				buf_json_field(&j, "name", table + 4, true);
				buf_fmt(&j, "\"count\":%d}", count);
			}
		}
		sqlite3_finalize(names);
	}
	buf_str(&j, "]}");
	reply_json(c, &j);
}

// Handles GET /api/playlist?name=...: lists the tracks belonging to one playlist.
static void route_playlist(client_t *c, const char *query) {
	char name[300];
	if (!query_value(query, "name", name, sizeof(name)) || !name[0] || strchr(name, '"')) {
		reply_status(c, "400 Bad Request", "which playlist?");
		return;
	}
	buf_t j;
	memset(&j, 0, sizeof(j));
	buf_str(&j, "{");
	buf_json_field(&j, "name", name, true);
	buf_str(&j, "\"tracks\":[");
	sqlite3 *db = db_get_readonly();
	if (db) {
		char sql[420];
		snprintf(sql, sizeof(sql), "SELECT path,title,artist FROM \"M3U_%s\" WHERE present<>0 ORDER BY idx", name);
		sqlite3_stmt *st = NULL;
		if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK) {
			bool first = true;
			while (sqlite3_step(st) == SQLITE_ROW) {
				const char *p = (const char *)sqlite3_column_text(st, 0);
				if (!p || !p[0]) continue;
				const char *title = (const char *)sqlite3_column_text(st, 1);
				const char *artist = (const char *)sqlite3_column_text(st, 2);
				buf_str(&j, first ? "{" : ",{");
				first = false;
				buf_json_field(&j, "path", p, true);
				buf_json_field(&j, "title", title ? title : "", true);
				buf_json_field(&j, "artist", artist ? artist : "", false);
				buf_str(&j, "}");
			}
		}
		sqlite3_finalize(st);
	}
	buf_str(&j, "]}");
	reply_json(c, &j);
}

// Handles GET /api/browse?path=...: lists folders and audio files under card_root.
static void route_browse(client_t *c, const char *query) {
	char asked[SONIXWEB_PATH_MAX] = "";
	query_value(query, "path", asked, sizeof(asked));
	char real[PATH_MAX], real_root[PATH_MAX];
	if (!resolve_under_card(asked, real, sizeof(real), real_root, sizeof(real_root))) {
		reply_status(c, "403 Forbidden", "outside the card");
		return;
	}
	DIR *dir = opendir(real);
	if (!dir) {
		reply_status(c, "404 Not Found", "not a folder");
		return;
	}
	char parent[PATH_MAX] = "";
	size_t rlen = strlen(real_root);
	if (real[rlen] != '\0') {
		snprintf(parent, sizeof(parent), "%s", real);
		char *slash = strrchr(parent, '/');
		if (slash) *slash = '\0';
	}

	buf_t j;
	memset(&j, 0, sizeof(j));
	buf_str(&j, "{");
	buf_json_field(&j, "path", real, true);
	buf_json_field(&j, "parent", parent, true);
	buf_str(&j, "\"items\":[");

	struct dirent *de;
	int count = 0;
	bool first = true;
	while ((de = readdir(dir)) != NULL && count < BROWSE_MAX) {
		if (de->d_name[0] == '.') continue;
		char full[PATH_MAX + 260];
		snprintf(full, sizeof(full), "%s/%s", real, de->d_name);
		struct stat st;
		if (lstat(full, &st) != 0) continue;
		bool is_dir = S_ISDIR(st.st_mode);
		if (!is_dir && !S_ISREG(st.st_mode)) continue;
		buf_str(&j, first ? "{" : ",{");
		first = false;
		buf_json_field(&j, "name", de->d_name, true);
		buf_json_field(&j, "path", full, true);
		buf_fmt(&j, "\"dir\":%s}", is_dir ? "true" : "false");
		count++;
	}
	closedir(dir);
	buf_str(&j, "]}");
	reply_json(c, &j);
}

// Handles GET /api/scan: kicks off a background library scan via library_scan_start().
static void route_scan(client_t *c) {
	char root[sizeof(card_root)];
	pthread_mutex_lock(&lock);
	snprintf(root, sizeof(root), "%s", card_root);
	pthread_mutex_unlock(&lock);

	bool started = root[0] && library_scan_start(root);
	g_formats_cache_valid = false;
	buf_t j;
	memset(&j, 0, sizeof(j));
	buf_fmt(&j, "{\"started\":%s}", started ? "true" : "false");
	reply_json(c, &j);
}

// Handles GET /manifest.json: serves the PWA web app manifest.
static void route_manifest(client_t *c) {
	static const char MANIFEST[] =
		"{\"name\":\"SonixWeb\",\"short_name\":\"SonixWeb\","
		"\"start_url\":\"/\",\"display\":\"standalone\","
		"\"background_color\":\"#1b1b1e\",\"theme_color\":\"#181818\","
		"\"icons\":[{\"src\":\"/icon.svg\",\"sizes\":\"any\",\"type\":\"image/svg+xml\",\"purpose\":\"any\"}]}";
	reply_raw(c, "200 OK", "application/manifest+json; charset=utf-8", MANIFEST, sizeof(MANIFEST) - 1);
}

// Handles GET /icon.svg: serves the vector favicon and PWA app icon.
static void route_icon_svg(client_t *c) {
	static const char ICON_SVG[] =
		"<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 112 112\">"
		"<defs><linearGradient id=\"g\" x1=\"0\" y1=\"0\" x2=\"1\" y2=\"1\">"
		"<stop offset=\"0%\" stop-color=\"#1877f2\"/><stop offset=\"100%\" stop-color=\"#00c8ff\"/></linearGradient></defs>"
		"<g transform=\"rotate(-18 42 42)\"><rect x=\"8\" y=\"14\" width=\"72\" height=\"56\" rx=\"13\" fill=\"url(#g)\"/></g>"
		"<rect x=\"42\" y=\"38\" width=\"62\" height=\"62\" rx=\"14\" fill=\"#4db8ff\" fill-opacity=\"0.88\" stroke=\"#ffffff\" stroke-opacity=\"0.7\" stroke-width=\"2\"/>"
		"<g fill=\"none\" stroke=\"#ffffff\" stroke-width=\"3.5\" stroke-linecap=\"round\">"
		"<circle cx=\"73\" cy=\"69\" r=\"19\"/><ellipse cx=\"73\" cy=\"69\" rx=\"9\" ry=\"19\"/>"
		"<line x1=\"54\" y1=\"69\" x2=\"92\" y2=\"69\"/>"
		"<line x1=\"56\" y1=\"60\" x2=\"90\" y2=\"60\"/><line x1=\"56\" y1=\"78\" x2=\"90\" y2=\"78\"/></g></svg>";
	reply_raw(c, "200 OK", "image/svg+xml", ICON_SVG, sizeof(ICON_SVG) - 1);
}

// Handles GET/HEAD /: serves the embedded single-file SonixWeb UI (sonixweb_web.h).
static void route_root(client_t *c) {
	size_t len = sizeof(SONIXWEB_PAGE) - 1;
	buf_fmt(&c->out, "HTTP/1.1 200 OK\r\n");
	buf_str(&c->out, "Content-Type: text/html; charset=utf-8\r\n");
	buf_fmt(&c->out, "Content-Length: %zu\r\n", len);
	buf_str(&c->out, "Cache-Control: no-cache\r\n");
	buf_str(&c->out, "Access-Control-Allow-Origin: *\r\n");
	buf_str(&c->out, "Connection: close\r\n\r\n");
	if (!c->head_only) {
		buf_add(&c->out, SONIXWEB_PAGE, len);
	}
}

// ---------------------------------------------------------------------------
// HTTP dispatch & socket loop
// ---------------------------------------------------------------------------

// Parses the HTTP request line/method and dispatches to the matching route handler.
static void serve_request(client_t *c) {
	char line[REQUEST_MAX];
	snprintf(line, sizeof(line), "%s", c->request);
	char *eol = strpbrk(line, "\r\n");
	if (eol) *eol = '\0';

	c->head_only = false;
	char *target = strchr(line, ' ');
	if (!target) {
		reply_status(c, "400 Bad Request", "malformed request");
		return;
	}
	if ((size_t)(target - line) == 4 && strncmp(line, "HEAD", 4) == 0) {
		c->head_only = true;
	} else if ((size_t)(target - line) == 7 && strncmp(line, "OPTIONS", 7) == 0) {
		buf_str(&c->out, "HTTP/1.1 204 No Content\r\n");
		buf_str(&c->out, "Access-Control-Allow-Origin: *\r\n");
		buf_str(&c->out, "Access-Control-Allow-Methods: GET, HEAD, OPTIONS\r\n");
		buf_str(&c->out, "Access-Control-Allow-Headers: Range\r\n");
		buf_str(&c->out, "Connection: close\r\n\r\n");
		return;
	}
	target++;
	char *after = strchr(target, ' ');
	if (after) *after = '\0';
	char *query = strchr(target, '?');
	if (query) *query++ = '\0';
	else query = (char *)"";

	if (strcmp(target, "/") == 0 || strcmp(target, "/index.html") == 0) {
		route_root(c);
	} else if (strcmp(target, "/manifest.json") == 0) {
		route_manifest(c);
	} else if (strcmp(target, "/icon.svg") == 0) {
		route_icon_svg(c);
	} else if (strcmp(target, "/api/info") == 0) {
		route_info(c);
	} else if (strcmp(target, "/api/ping") == 0) {
		reply_status(c, "200 OK", "ok");
	} else if (strcmp(target, "/api/tracks") == 0) {
		route_tracks(c, query);
	} else if (strcmp(target, "/api/albums") == 0) {
		route_albums(c, query);
	} else if (strcmp(target, "/api/artists") == 0) {
		route_grouped(c, query, "artist", "artists");
	} else if (strcmp(target, "/api/genres") == 0) {
		route_grouped(c, query, "genre", "genres");
	} else if (strcmp(target, "/api/formats") == 0) {
		route_formats(c);
	} else if (strcmp(target, "/api/favourites") == 0) {
		route_favourites(c);
	} else if (strcmp(target, "/api/favourite") == 0) {
		route_favourite_toggle(c, query);
	} else if (strcmp(target, "/api/playlists") == 0) {
		route_playlists(c);
	} else if (strcmp(target, "/api/playlist") == 0) {
		route_playlist(c, query);
	} else if (strcmp(target, "/api/browse") == 0) {
		route_browse(c, query);
	} else if (strcmp(target, "/api/cover") == 0) {
		route_cover(c, query);
	} else if (strcmp(target, "/api/art") == 0) {
		route_art(c, query);
	} else if (strcmp(target, "/api/lyrics") == 0) {
		route_lyrics(c, query);
	} else if (strcmp(target, "/api/stream") == 0) {
		route_stream(c, query);
	} else if (strcmp(target, "/api/scan") == 0) {
		route_scan(c);
	} else {
		reply_status(c, "404 Not Found", "no such endpoint");
	}
}

// Opens a non-blocking SO_REUSEADDR IPv4 TCP listener on the specified port.
static int listen_on(int port) {
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) return -1;
	int one = 1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons((uint16_t)port);
	addr.sin_addr.s_addr = htonl(INADDR_ANY);
	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(fd, 8) != 0) {
		close(fd);
		return -1;
	}
	return fd;
}

// Accepts an incoming browser connection into a free client slot.
static void accept_client(int listener) {
	struct sockaddr_in from;
	socklen_t len = sizeof(from);
	int fd = accept(listener, (struct sockaddr *)&from, &len);
	if (fd < 0) return;

	client_t *slot = NULL;
	for (int i = 0; i < MAX_CLIENTS; i++) {
		if (clients[i].fd < 0) {
			slot = &clients[i];
			break;
		}
	}
	if (!slot) {
		close(fd);
		return;
	}
	int one = 1;
	setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
	struct timeval tv = {.tv_sec = 5, .tv_usec = 0};
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

	slot->fd = fd;
	slot->opened_ms = now_ms();

	char who[INET_ADDRSTRLEN] = "";
	inet_ntop(AF_INET, &from.sin_addr, who, sizeof(who));
	pthread_mutex_lock(&lock);
	snprintf(peer_text, sizeof(peer_text), "%s", who);
	last_seen_ms = now_ms();
	pthread_mutex_unlock(&lock);
}

// Reads incoming HTTP request bytes non-blockingly and triggers request dispatch.
static void read_client(client_t *c) {
	ssize_t n = recv(c->fd, c->request + c->request_len, sizeof(c->request) - c->request_len - 1, 0);
	if (n <= 0) {
		if (n < 0 && (errno == EINTR || errno == EAGAIN)) return;
		client_close(c);
		return;
	}
	c->request_len += (size_t)n;
	c->request[c->request_len] = '\0';

	if (!strstr(c->request, "\r\n\r\n") && !strstr(c->request, "\n\n")) {
		if (c->request_len + 1 >= sizeof(c->request)) {
			reply_status(c, "431 Request Header Fields Too Large", "too long");
		}
		return;
	}
	serve_request(c);
}

// Streams queued response headers/body and file chunks across EAGAIN/EWOULDBLOCK.
static void write_client(client_t *c) {
	while (c->sent < c->out.len) {
		ssize_t n = send(c->fd, c->out.data + c->sent, c->out.len - c->sent, MSG_NOSIGNAL);
		if (n > 0) {
			c->sent += (size_t)n;
			c->opened_ms = now_ms();
			continue;
		}
		if (n < 0 && errno == EINTR) continue;
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
		client_close(c);
		return;
	}

	if (c->chunk_sent >= c->chunk_len) {
		if (!c->file || c->file_left <= 0) {
			client_close(c);
			return;
		}
		size_t want = sizeof(c->chunk);
		if ((long long)want > c->file_left) want = (size_t)c->file_left;
		size_t got = fread(c->chunk, 1, want, c->file);
		if (got == 0) {
			client_close(c);
			return;
		}
		c->chunk_len = got;
		c->chunk_sent = 0;
		c->file_left -= (long long)got;
	}

	while (c->chunk_sent < c->chunk_len) {
		ssize_t n = send(c->fd, c->chunk + c->chunk_sent, c->chunk_len - c->chunk_sent, MSG_NOSIGNAL);
		if (n > 0) {
			c->chunk_sent += (size_t)n;
			c->opened_ms = now_ms();
			continue;
		}
		if (n < 0 && errno == EINTR) continue;
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
		client_close(c);
		return;
	}

	if (!c->file || c->file_left <= 0) {
		client_close(c);
	}
}

// ---------------------------------------------------------------------------
// Minimal standalone mDNS responder for "sonixweb.local"
// ---------------------------------------------------------------------------

#define MDNS_ADDR "224.0.0.251"
#define MDNS_PORT 5353
#define MDNS_HOST "sonixweb"
#define MDNS_TTL 120
#define MDNS_ANNOUNCE_MS 30000

// Opens the multicast UDP socket for sonixweb.local bound to the active wlan0 IP.
static int mdns_open(const char *ip) {
	struct in_addr if_addr;
	if (!ip || !ip[0] || inet_pton(AF_INET, ip, &if_addr) != 1) return -1;

	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0) return -1;
	int one = 1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#ifdef SO_REUSEPORT
	setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one));
#endif
	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_ANY);
	addr.sin_port = htons(MDNS_PORT);
	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
		close(fd);
		return -1;
	}
	// Join specifically on the Wi-Fi interface IP (not INADDR_ANY) so the kernel
	// routes multicast mDNS queries/responses over wlan0 reliably.
	struct ip_mreq mreq;
	memset(&mreq, 0, sizeof(mreq));
	mreq.imr_multiaddr.s_addr = inet_addr(MDNS_ADDR);
	mreq.imr_interface.s_addr = if_addr.s_addr;
	if (setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) != 0) {
		close(fd);
		return -1;
	}
	unsigned char ttl = 255;
	setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));
	setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &if_addr, sizeof(if_addr));
	return fd;
}

// Checks whether an incoming mDNS query asks for sonixweb.local A/ANY records.
static bool mdns_asks_for_sonixweb(const uint8_t *pkt, size_t len, uint16_t *tx_id, bool *want_unicast) {
	if (len < 12) return false;
	if (pkt[2] & 0x80) return false;
	uint16_t id = (uint16_t)((pkt[0] << 8) | pkt[1]);
	uint16_t qd = (uint16_t)((pkt[4] << 8) | pkt[5]);
	size_t off = 12;
	for (uint16_t i = 0; i < qd && off < len; i++) {
		char name[128] = "";
		size_t n = 0;
		while (off < len && pkt[off] != 0) {
			uint8_t lab = pkt[off++];
			if ((lab & 0xC0) == 0xC0) {
				if (off < len) off++;
				break;
			}
			if ((lab & 0xC0) != 0 || off + lab > len) return false;
			if (n > 0 && n + 1 < sizeof(name)) name[n++] = '.';
			for (uint8_t k = 0; k < lab && n + 1 < sizeof(name); k++) {
				name[n++] = (char)pkt[off + k];
			}
			off += lab;
		}
		if (off < len && pkt[off] == 0) off++;
		if (off + 4 > len) return false;
		uint16_t qtype = (uint16_t)((pkt[off] << 8) | pkt[off + 1]);
		uint16_t qclass = (uint16_t)((pkt[off + 2] << 8) | pkt[off + 3]);
		off += 4;
		if ((qclass & 0x7FFF) == 1 && (qtype == 1 || qtype == 255) && strcasecmp(name, MDNS_HOST ".local") == 0) {
			if (tx_id) *tx_id = id;
			if (want_unicast) *want_unicast = (qclass & 0x8000) != 0;
			return true;
		}
	}
	return false;
}

// Sends an mDNS A-record response mapping sonixweb.local to the player IP.
static void mdns_send_a(int fd, const char *ip, uint16_t tx_id, const struct sockaddr_in *unicast_to) {
	struct in_addr in;
	if (fd < 0 || !ip || !ip[0] || inet_pton(AF_INET, ip, &in) != 1) return;

	uint8_t pkt[128];
	size_t o = 0;
	memset(pkt, 0, sizeof(pkt));
	pkt[0] = (uint8_t)((tx_id >> 8) & 0xFF);
	pkt[1] = (uint8_t)(tx_id & 0xFF);
	pkt[2] = 0x84; // authoritative response
	pkt[7] = 1;    // 1 answer
	o = 12;
	const char *l1 = MDNS_HOST;
	size_t l1len = strlen(l1);
	pkt[o++] = (uint8_t)l1len;
	memcpy(pkt + o, l1, l1len);
	o += l1len;
	pkt[o++] = 5;
	memcpy(pkt + o, "local", 5);
	o += 5;
	pkt[o++] = 0;
	pkt[o++] = 0; pkt[o++] = 1;       // TYPE A
	pkt[o++] = 0x80; pkt[o++] = 1;    // CLASS IN, cache-flush
	pkt[o++] = 0; pkt[o++] = 0;
	pkt[o++] = (uint8_t)((MDNS_TTL >> 8) & 0xFF);
	pkt[o++] = (uint8_t)(MDNS_TTL & 0xFF);
	pkt[o++] = 0; pkt[o++] = 4;
	memcpy(pkt + o, &in.s_addr, 4);
	o += 4;

	struct sockaddr_in to;
	if (unicast_to) {
		to = *unicast_to;
	} else {
		memset(&to, 0, sizeof(to));
		to.sin_family = AF_INET;
		to.sin_port = htons(MDNS_PORT);
		to.sin_addr.s_addr = inet_addr(MDNS_ADDR);
	}
	sendto(fd, pkt, o, 0, (struct sockaddr *)&to, sizeof(to));
}

static void *sonixweb_worker(void *arg) {
	(void)arg;
	int listener = -1;
	int listener80 = -1;
	int mdns = -1;
	char mdns_ip[64] = "";
	uint32_t last_mdns = 0;
	char ip[64] = "";

	for (;;) {
		if (!sonixweb_get_enabled()) {
			if (listener >= 0) {
				for (int i = 0; i < MAX_CLIENTS; i++) {
					if (clients[i].fd >= 0) client_close(&clients[i]);
				}
				close(listener);
				listener = -1;
				if (listener80 >= 0) {
					close(listener80);
					listener80 = -1;
				}
				if (mdns >= 0) {
					close(mdns);
					mdns = -1;
					mdns_ip[0] = '\0';
				}
				pthread_mutex_lock(&lock);
				address_text[0] = '\0';
				g_has_port80 = false;
				pthread_mutex_unlock(&lock);
				printf("sonixweb: off\n");
			}
			usleep(300 * 1000);
			continue;
		}

		if (listener < 0) {
			listener = listen_on(SONIXWEB_PORT);
			if (listener < 0) {
				sleep(1);
				continue;
			}
			listener80 = listen_on(80);
			last_mdns = 0;
			read_device_name(device_name_text, sizeof(device_name_text));
			printf("sonixweb: listening on port %d%s (%s.local)\n", SONIXWEB_PORT,
				   listener80 >= 0 ? " + 80" : "", MDNS_HOST);
		}

		bool have_ip = local_address(ip, sizeof(ip));
		if (have_ip && strcmp(mdns_ip, ip) != 0) {
			if (mdns >= 0) close(mdns);
			mdns = mdns_open(ip);
			snprintf(mdns_ip, sizeof(mdns_ip), "%s", ip);
			last_mdns = 0;
			if (mdns >= 0) printf("sonixweb: mDNS ready for %s.local on %s\n", MDNS_HOST, ip);
		}

		pthread_mutex_lock(&lock);
		g_has_port80 = (listener80 >= 0);
		if (have_ip) {
			if (listener80 >= 0) snprintf(address_text, sizeof(address_text), "%s", ip);
			else snprintf(address_text, sizeof(address_text), "%s:%d", ip, SONIXWEB_PORT);
		} else {
			address_text[0] = '\0';
		}
		pthread_mutex_unlock(&lock);

		if (have_ip && mdns >= 0 && (last_mdns == 0 || (uint32_t)(now_ms() - last_mdns) >= MDNS_ANNOUNCE_MS)) {
			last_mdns = now_ms();
			mdns_send_a(mdns, ip, 0, NULL);
		}

		struct pollfd fds[3 + MAX_CLIENTS];
		int owner[MAX_CLIENTS];
		int n = 0;
		fds[n].fd = listener;
		fds[n].events = POLLIN;
		fds[n].revents = 0;
		n++;

		int p80_slot = -1;
		if (listener80 >= 0) {
			p80_slot = n;
			fds[n].fd = listener80;
			fds[n].events = POLLIN;
			fds[n].revents = 0;
			n++;
		}

		int mdns_slot = -1;
		if (mdns >= 0) {
			mdns_slot = n;
			fds[n].fd = mdns;
			fds[n].events = POLLIN;
			fds[n].revents = 0;
			n++;
		}

		int first_client = n;
		int watched = 0;
		for (int i = 0; i < MAX_CLIENTS; i++) {
			if (clients[i].fd < 0) continue;
			bool writing = clients[i].out.len > clients[i].sent || clients[i].file ||
						   clients[i].chunk_sent < clients[i].chunk_len;
			fds[n].fd = clients[i].fd;
			fds[n].events = writing ? POLLOUT : POLLIN;
			fds[n].revents = 0;
			owner[watched++] = i;
			n++;
		}

		int ready = poll(fds, (nfds_t)n, TICK_MS);
		if (ready < 0 && errno != EINTR) {
			sleep(1);
			continue;
		}
		if (ready > 0) {
			if (fds[0].revents & POLLIN) {
				accept_client(listener);
			}
			if (p80_slot >= 0 && (fds[p80_slot].revents & POLLIN)) {
				accept_client(listener80);
			}
			if (mdns_slot >= 0 && (fds[mdns_slot].revents & POLLIN)) {
				uint8_t pkt[1500];
				struct sockaddr_in from;
				socklen_t from_len = sizeof(from);
				ssize_t got = recvfrom(mdns, pkt, sizeof(pkt), 0, (struct sockaddr *)&from, &from_len);
				if (got > 0 && have_ip) {
					uint16_t tx_id = 0;
					bool unicast = false;
					if (mdns_asks_for_sonixweb(pkt, (size_t)got, &tx_id, &unicast)) {
						mdns_send_a(mdns, ip, tx_id, unicast ? &from : NULL);
					}
				}
			}
			for (int w = 0; w < watched; w++) {
				client_t *c = &clients[owner[w]];
				if (c->fd < 0) continue;
				short ev = fds[first_client + w].revents;
				if (ev & (POLLHUP | POLLERR)) {
					client_close(c);
					continue;
				}
				if (ev & POLLIN) {
					pthread_mutex_lock(&lock);
					last_seen_ms = now_ms();
					pthread_mutex_unlock(&lock);
					read_client(c);
				} else if (ev & POLLOUT) {
					write_client(c);
				}
			}
		}

		uint32_t now = now_ms();
		for (int i = 0; i < MAX_CLIENTS; i++) {
			if (clients[i].fd < 0) continue;
			uint32_t idle = now - clients[i].opened_ms;
			bool busy = clients[i].out.len > clients[i].sent || clients[i].file ||
						clients[i].chunk_sent < clients[i].chunk_len;
			if ((!busy && idle > 10000) || (busy && idle > 30000)) {
				client_close(&clients[i]);
			}
		}
	}
	return NULL;
}

// Starts the background SonixWeb server & mDNS worker thread.
void sonixweb_init(void) {
	if (worker_running) {
		return;
	}
	for (int i = 0; i < MAX_CLIENTS; i++) {
		clients[i].fd = -1;
	}
	pthread_mutex_lock(&lock);
#ifdef HOST_BUILD
	enabled = config_get_int("wireless", "sonixweb", 1) != 0;
#else
	enabled = config_get_int("wireless", "sonixweb", 0) != 0;
#endif
	pthread_mutex_unlock(&lock);

	if (pthread_create(&worker, NULL, sonixweb_worker, NULL) != 0) {
		fprintf(stderr, "sonixweb: cannot start worker thread\n");
		return;
	}
	pthread_detach(worker);
	worker_running = true;
}
