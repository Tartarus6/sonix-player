#include "plex.h"

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "src/system/core/config.h"
#include "src/system/core/json.h"
#include "src/system/net/http.h"

#define PLEX_CFG_SECTION "plex"
#define PLEX_TV_BASE "https://plex.tv/api/v2"
#define PLEX_PRODUCT "SONIX Player"
#define PLEX_VERSION "1.0"
#define PLEX_DEVICE "HiBy-SONIX"
#define PLEX_PLATFORM "Linux"
#define PLEX_API_TIMEOUT 15
#define PLEX_API_LIMIT (512 * 1024) // 512 KB cap for paginated JSON responses

static char cfg_client_id[80];
static char cfg_token[128];
static char cfg_username[PLEX_NAME_MAX];
static char cfg_server_name[PLEX_NAME_MAX];
static char cfg_server_id[80];
static char cfg_server_url[PLEX_URL_MAX];
static char cfg_server_urls[PLEX_CONN_MAX][PLEX_URL_MAX];
static int cfg_server_url_count;
static char cfg_server_token[128];
static char cfg_lib_key[PLEX_ID_MAX];
static char cfg_lib_title[PLEX_NAME_MAX];
static int cfg_quality = PLEX_QUALITY_ORIGINAL;

static __thread char last_error[200];

static void set_error(const char *msg) {
	if (!msg || !msg[0]) {
		last_error[0] = '\0';
		return;
	}
	snprintf(last_error, sizeof(last_error), "%s", msg);
}

const char *plex_last_error(void) { return last_error; }

// FNV-1a 32-bit hash for stable cache key namespacing per server.
// Computes a stable FNV-1a 32-bit hash for namespacing cache files per server.
static unsigned long fnv1a(const char *s) {
	unsigned long h = 2166136261UL;
	if (!s) {
		return h;
	}
	while (*s) {
		h ^= (unsigned char)(*s++);
		h *= 16777619UL;
	}
	return h;
}

unsigned long plex_server_hash(void) {
	if (cfg_server_id[0]) {
		return fnv1a(cfg_server_id);
	}
	return fnv1a(cfg_server_url);
}

// Returns the server-specific access token when available, otherwise the
// account token obtained via plex.tv PIN auth.
static const char *active_token(void) {
	// Shared/owned servers may provide a server-specific accessToken from
	// /api/v2/resources; fall back to the user account token.
	return cfg_server_token[0] ? cfg_server_token : cfg_token;
}

// Generates a pseudo-random X-Plex-Client-Identifier persisted in config.
static void generate_client_id(char *out, size_t size) {
	unsigned long t = (unsigned long)time(NULL);
	unsigned int r1 = (unsigned int)rand();
	unsigned int r2 = (unsigned int)rand();
	unsigned int r3 = (unsigned int)rand();
	snprintf(out, size, "sonix-%08lx-%04x-%04x-%04x", t, r1 & 0xFFFFu, r2 & 0xFFFFu, r3 & 0xFFFFu);
}

// Builds standard Plex API request headers (JSON response + client identity).
static void build_headers(char *out, size_t size, const char *token) {
	if (token && token[0]) {
		snprintf(out, size,
				 "Accept: application/json\r\n"
				 "X-Plex-Product: " PLEX_PRODUCT "\r\n"
				 "X-Plex-Version: " PLEX_VERSION "\r\n"
				 "X-Plex-Client-Identifier: %s\r\n"
				 "X-Plex-Platform: " PLEX_PLATFORM "\r\n"
				 "X-Plex-Device: " PLEX_DEVICE "\r\n"
				 "X-Plex-Token: %s\r\n",
				 cfg_client_id, token);
	} else {
		snprintf(out, size,
				 "Accept: application/json\r\n"
				 "X-Plex-Product: " PLEX_PRODUCT "\r\n"
				 "X-Plex-Version: " PLEX_VERSION "\r\n"
				 "X-Plex-Client-Identifier: %s\r\n"
				 "X-Plex-Platform: " PLEX_PLATFORM "\r\n"
				 "X-Plex-Device: " PLEX_DEVICE "\r\n",
				 cfg_client_id);
	}
}

// Builds Plex API headers with X-Plex-Container-Start/Size pagination.
static void build_paged_headers(char *out, size_t size, const char *token, int offset, int max) {
	snprintf(out, size,
			 "Accept: application/json\r\n"
			 "X-Plex-Product: " PLEX_PRODUCT "\r\n"
			 "X-Plex-Version: " PLEX_VERSION "\r\n"
			 "X-Plex-Client-Identifier: %s\r\n"
			 "X-Plex-Platform: " PLEX_PLATFORM "\r\n"
			 "X-Plex-Device: " PLEX_DEVICE "\r\n"
			 "X-Plex-Token: %s\r\n"
			 "X-Plex-Container-Start: %d\r\n"
			 "X-Plex-Container-Size: %d\r\n",
			 cfg_client_id, token ? token : "", offset > 0 ? offset : 0, max > 0 ? max : 50);
}

static void copy_trim_slash(char *dst, size_t dst_size, const char *src) {
	snprintf(dst, dst_size, "%s", src ? src : "");
	size_t n = strlen(dst);
	while (n > 0 && dst[n - 1] == '/') {
		dst[--n] = '\0';
	}
}

void plex_init(void) {
	srand((unsigned int)(time(NULL) ^ (uintptr_t)cfg_client_id));

	const char *cid = config_get(PLEX_CFG_SECTION, "client_id", "");
	if (cid && cid[0]) {
		snprintf(cfg_client_id, sizeof(cfg_client_id), "%s", cid);
	} else {
		generate_client_id(cfg_client_id, sizeof(cfg_client_id));
		config_set(PLEX_CFG_SECTION, "client_id", cfg_client_id);
		config_save();
	}

	snprintf(cfg_token, sizeof(cfg_token), "%s", config_get(PLEX_CFG_SECTION, "token", ""));
	snprintf(cfg_username, sizeof(cfg_username), "%s", config_get(PLEX_CFG_SECTION, "username", ""));
	snprintf(cfg_server_name, sizeof(cfg_server_name), "%s", config_get(PLEX_CFG_SECTION, "server_name", ""));
	snprintf(cfg_server_id, sizeof(cfg_server_id), "%s", config_get(PLEX_CFG_SECTION, "server_id", ""));
	copy_trim_slash(cfg_server_url, sizeof(cfg_server_url), config_get(PLEX_CFG_SECTION, "server_url", ""));
	cfg_server_url_count = 0;
	if (cfg_server_url[0]) {
		snprintf(cfg_server_urls[cfg_server_url_count++], PLEX_URL_MAX, "%s", cfg_server_url);
	}
	for (int i = 0; i < PLEX_CONN_MAX - 1; i++) {
		char key[24];
		snprintf(key, sizeof(key), "server_alt_%d", i);
		const char *alt = config_get(PLEX_CFG_SECTION, key, "");
		if (alt && alt[0] && cfg_server_url_count < PLEX_CONN_MAX) {
			copy_trim_slash(cfg_server_urls[cfg_server_url_count++], PLEX_URL_MAX, alt);
		}
	}
	snprintf(cfg_server_token, sizeof(cfg_server_token), "%s", config_get(PLEX_CFG_SECTION, "server_token", ""));
	snprintf(cfg_lib_key, sizeof(cfg_lib_key), "%s", config_get(PLEX_CFG_SECTION, "section_key", ""));
	snprintf(cfg_lib_title, sizeof(cfg_lib_title), "%s", config_get(PLEX_CFG_SECTION, "section_title", ""));
	cfg_quality = (int)config_get_int(PLEX_CFG_SECTION, "quality", PLEX_QUALITY_ORIGINAL);
	if (cfg_quality < PLEX_QUALITY_ORIGINAL || cfg_quality > PLEX_QUALITY_MP3_192) {
		cfg_quality = PLEX_QUALITY_ORIGINAL;
	}
}

bool plex_logged_in(void) { return cfg_token[0] != '\0'; }
bool plex_has_server(void) { return cfg_server_url[0] != '\0'; }
bool plex_has_library(void) { return cfg_lib_key[0] != '\0'; }

const char *plex_display_name(void) { return cfg_username; }
const char *plex_server_name(void) { return cfg_server_name; }
const char *plex_server_id(void) { return cfg_server_id; }
const char *plex_server_url(void) { return cfg_server_url; }
const char *plex_library_key(void) { return cfg_lib_key; }
const char *plex_library_title(void) { return cfg_lib_title; }
const char *plex_client_id(void) { return cfg_client_id; }

int plex_get_quality(void) { return cfg_quality; }

void plex_set_quality(int quality) {
	if (quality < PLEX_QUALITY_ORIGINAL || quality > PLEX_QUALITY_MP3_192) {
		return;
	}
	cfg_quality = quality;
	config_set_int(PLEX_CFG_SECTION, "quality", cfg_quality);
	config_save();
}

const char *plex_quality_label(int quality) {
	switch (quality) {
	case PLEX_QUALITY_FLAC:
		return "FLAC (transcode)";
	case PLEX_QUALITY_MP3_320:
		return "MP3 320 kbps";
	case PLEX_QUALITY_MP3_192:
		return "MP3 192 kbps";
	case PLEX_QUALITY_ORIGINAL:
	default:
		return "Original (Direct Play)";
	}
}

const char *plex_expected_mime(int quality) {
	switch (quality) {
	case PLEX_QUALITY_MP3_320:
	case PLEX_QUALITY_MP3_192:
		return "audio/mpeg";
	case PLEX_QUALITY_FLAC:
	case PLEX_QUALITY_ORIGINAL:
	default:
		return "audio/flac";
	}
}

void plex_logout(void) {
	cfg_token[0] = '\0';
	cfg_username[0] = '\0';
	cfg_server_name[0] = '\0';
	cfg_server_id[0] = '\0';
	cfg_server_url[0] = '\0';
	cfg_server_url_count = 0;
	cfg_server_token[0] = '\0';
	cfg_lib_key[0] = '\0';
	cfg_lib_title[0] = '\0';

	config_set(PLEX_CFG_SECTION, "token", "");
	config_set(PLEX_CFG_SECTION, "username", "");
	config_set(PLEX_CFG_SECTION, "server_name", "");
	config_set(PLEX_CFG_SECTION, "server_id", "");
	config_set(PLEX_CFG_SECTION, "server_url", "");
	for (int i = 0; i < PLEX_CONN_MAX - 1; i++) {
		char key[24];
		snprintf(key, sizeof(key), "server_alt_%d", i);
		config_set(PLEX_CFG_SECTION, key, "");
	}
	config_set(PLEX_CFG_SECTION, "server_token", "");
	config_set(PLEX_CFG_SECTION, "section_key", "");
	config_set(PLEX_CFG_SECTION, "section_title", "");
	config_save();
}

// ---------------------------------------------------------------------------
// HTTP helpers
// ---------------------------------------------------------------------------

// Performs an HTTP/1.1 GET against plex.tv or PMS and maps HTTP/TLS failures
// into a thread-local user-facing message via plex_last_error(). If the request
// targets the active PMS and fails due to a network error, automatically tries
// the server's alternate connection URIs (LAN -> DIRECT -> REMOTE -> RELAY).
static bool plex_http_get_json_once(const char *url, const char *token, int offset, int max, char **out,
									int *status_out) {
	char headers[640];
	if (max > 0) {
		build_paged_headers(headers, sizeof(headers), token, offset, max);
	} else {
		build_headers(headers, sizeof(headers), token);
	}
	http_req_t req;
	memset(&req, 0, sizeof(req));
	req.method = "GET";
	req.extra_headers = headers;
	req.want_error_body = true;
	req.http11 = true;
	int status = 0;
	bool ok = http_request(url, &req, out, NULL, PLEX_API_LIMIT, PLEX_API_TIMEOUT, &status);
	if (status_out) {
		*status_out = status;
	}
	if (!ok) {
		const char *he = http_last_error();
		if (he && he[0]) {
			set_error(he);
		} else if (status > 0) {
			char buf[96];
			snprintf(buf, sizeof(buf), "Plex HTTP %d", status);
			set_error(buf);
		} else {
			set_error("Cannot reach Plex server");
		}
		return false;
	}
	if (status == 401 || status == 403) {
		free(*out);
		*out = NULL;
		set_error("Plex authorization expired");
		return false;
	}
	if (status >= 400) {
		free(*out);
		*out = NULL;
		char buf[96];
		snprintf(buf, sizeof(buf), "Plex error (HTTP %d)", status);
		set_error(buf);
		return false;
	}
	return true;
}

static bool plex_http_get_json(const char *url, const char *token, int offset, int max, char **out, int *status_out) {
	int st = 0;
	if (plex_http_get_json_once(url, token, offset, max, out, &st)) {
		if (status_out) {
			*status_out = st;
		}
		return true;
	}
	// Only fall back on transport errors against the active PMS base URL.
	size_t base_len = strlen(cfg_server_url);
	if (st > 0 || base_len == 0 || strncmp(url, cfg_server_url, base_len) != 0 || cfg_server_url_count <= 1) {
		if (status_out) {
			*status_out = st;
		}
		return false;
	}
	const char *suffix = url + base_len;
	for (int i = 0; i < cfg_server_url_count; i++) {
		if (strcmp(cfg_server_urls[i], cfg_server_url) == 0) {
			continue;
		}
		char alt_url[PLEX_URL_MAX + 512];
		snprintf(alt_url, sizeof(alt_url), "%s%s", cfg_server_urls[i], suffix);
		int alt_st = 0;
		if (plex_http_get_json_once(alt_url, token, offset, max, out, &alt_st)) {
			// Promote the working endpoint so subsequent calls hit it directly.
			snprintf(cfg_server_url, sizeof(cfg_server_url), "%s", cfg_server_urls[i]);
			config_set(PLEX_CFG_SECTION, "server_url", cfg_server_url);
			config_save();
			if (status_out) {
				*status_out = alt_st;
			}
			return true;
		}
	}
	if (status_out) {
		*status_out = st;
	}
	return false;
}

static const char *mime_for_container(const char *container) {
	if (!container || !container[0]) {
		return "audio/flac";
	}
	if (strcasecmp(container, "mp3") == 0) {
		return "audio/mpeg";
	}
	if (strcasecmp(container, "m4a") == 0 || strcasecmp(container, "mp4") == 0 || strcasecmp(container, "aac") == 0 ||
		strcasecmp(container, "alac") == 0) {
		return "audio/mp4";
	}
	if (strcasecmp(container, "ogg") == 0 || strcasecmp(container, "opus") == 0) {
		return "audio/ogg";
	}
	if (strcasecmp(container, "wav") == 0) {
		return "audio/wav";
	}
	if (strcasecmp(container, "aiff") == 0 || strcasecmp(container, "aif") == 0) {
		return "audio/aiff";
	}
	if (strcasecmp(container, "wv") == 0) {
		return "audio/x-wavpack";
	}
	return "audio/flac";
}

// ---------------------------------------------------------------------------
// Thumbnails
// ---------------------------------------------------------------------------

void plex_thumb_url(const char *thumb_path, int size_px, char *out, size_t out_size) {
	if (!out || out_size == 0) {
		return;
	}
	out[0] = '\0';
	if (!thumb_path || !thumb_path[0] || !cfg_server_url[0]) {
		return;
	}
	if (strncmp(thumb_path, "http://", 7) == 0 || strncmp(thumb_path, "https://", 8) == 0) {
		snprintf(out, out_size, "%s", thumb_path);
		return;
	}
	int sz = size_px > 0 ? size_px : 160;
	char enc_thumb[384];
	char enc_tok[192];
	http_url_encode(thumb_path, enc_thumb, sizeof(enc_thumb));
	http_url_encode(active_token(), enc_tok, sizeof(enc_tok));
	snprintf(out, out_size,
			 "%s/photo/:/transcode?url=%s&width=%d&height=%d&minSize=1&upscale=1&X-Plex-Token=%s",
			 cfg_server_url, enc_thumb, sz, sz, enc_tok);
}

// ---------------------------------------------------------------------------
// Auth (plex.tv PIN flow)
// ---------------------------------------------------------------------------

// Fetches the authenticated user's display name/email after PIN authorization.
static bool fetch_user_profile(void) {
	char *body = NULL;
	if (!plex_http_get_json(PLEX_TV_BASE "/user", cfg_token, 0, 0, &body, NULL)) {
		return false;
	}
	json_doc_t doc;
	if (json_parse(body, &doc)) {
		int root = json_root(&doc);
		char name[PLEX_NAME_MAX] = {0};
		if (!json_str(&doc, json_get(&doc, root, "username"), name, sizeof(name)) || !name[0]) {
			if (!json_str(&doc, json_get(&doc, root, "title"), name, sizeof(name)) || !name[0]) {
				json_str(&doc, json_get(&doc, root, "email"), name, sizeof(name));
			}
		}
		if (name[0]) {
			snprintf(cfg_username, sizeof(cfg_username), "%s", name);
			config_set(PLEX_CFG_SECTION, "username", cfg_username);
			config_save();
		}
		json_free(&doc);
	}
	free(body);
	return true;
}

bool plex_pin_begin(plex_pin_t *out) {
	if (!out) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	set_error("");

	char headers[512];
	build_headers(headers, sizeof(headers), NULL);

	http_req_t req;
	memset(&req, 0, sizeof(req));
	req.method = "POST";
	req.extra_headers = headers;
	req.body = "strong=false";
	req.content_type = "application/x-www-form-urlencoded";
	req.want_error_body = true;
	req.allow_empty_body = true; // plex.tv returns 201 Created
	req.http11 = true;

	char *body = NULL;
	int status = 0;
	if (!http_request(PLEX_TV_BASE "/pins", &req, &body, NULL, 64 * 1024, PLEX_API_TIMEOUT, &status)) {
		const char *he = http_last_error();
		set_error(he && he[0] ? he : "Failed to contact plex.tv");
		return false;
	}

	if (status >= 400) {
		free(body);
		char msg[96];
		snprintf(msg, sizeof(msg), "plex.tv returned HTTP %d", status);
		set_error(msg);
		return false;
	}

	json_doc_t doc;
	if (!json_parse(body, &doc)) {
		free(body);
		set_error("Invalid PIN response from plex.tv");
		return false;
	}

	int root = json_root(&doc);
	out->id = json_long(&doc, json_get(&doc, root, "id"), 0);
	json_str(&doc, json_get(&doc, root, "code"), out->code, sizeof(out->code));
	json_free(&doc);
	free(body);

	if (out->id <= 0 || !out->code[0]) {
		set_error("plex.tv did not return a valid PIN");
		return false;
	}
	snprintf(out->auth_url, sizeof(out->auth_url), "https://plex.tv/link");
	return true;
}

int plex_pin_poll(long pin_id) {
	if (pin_id <= 0) {
		set_error("Invalid PIN session");
		return -1;
	}
	set_error("");

	char url[192];
	snprintf(url, sizeof(url), PLEX_TV_BASE "/pins/%ld", pin_id);

	char *body = NULL;
	int status = 0;
	if (!plex_http_get_json(url, NULL, 0, 0, &body, &status)) {
		if (status == 404) {
			set_error("PIN expired, tap to get a new code");
		}
		return -1;
	}

	json_doc_t doc;
	if (!json_parse(body, &doc)) {
		free(body);
		set_error("Malformed response from plex.tv");
		return -1;
	}

	int root = json_root(&doc);
	char token[128] = {0};
	json_str(&doc, json_get(&doc, root, "authToken"), token, sizeof(token));
	json_free(&doc);
	free(body);

	if (!token[0]) {
		return 0; // still waiting
	}

	snprintf(cfg_token, sizeof(cfg_token), "%s", token);
	config_set(PLEX_CFG_SECTION, "token", cfg_token);
	config_save();

	fetch_user_profile();
	return 1;
}

// ---------------------------------------------------------------------------
// Server & library discovery
// ---------------------------------------------------------------------------

// Scores server connection endpoints so local *.plex.direct and LAN HTTP are
// preferred over remote HTTPS and Plex relay.
static int conn_score(const plex_conn_t *c) {
	// Prefer local direct TLS (*.plex.direct), then local HTTP (works on LAN
	// without custom CA), then remote HTTPS, and finally Plex relay.
	if (c->local && c->is_https && !c->relay) {
		return 400;
	}
	if (c->local && !c->is_https && !c->relay) {
		return 300;
	}
	if (!c->local && c->is_https && !c->relay) {
		return 200;
	}
	if (c->relay && c->is_https) {
		return 100;
	}
	return 50;
}

int plex_fetch_servers(plex_server_t *out, int max) {
	if (!out || max <= 0) {
		return 0;
	}
	if (!cfg_token[0]) {
		set_error("Not signed in to Plex");
		return -1;
	}
	set_error("");

	char *body = NULL;
	if (!plex_http_get_json(PLEX_TV_BASE "/resources?includeHttps=1&includeRelay=1", cfg_token, 0, 0, &body, NULL)) {
		return -1;
	}

	json_doc_t doc;
	if (!json_parse(body, &doc)) {
		free(body);
		set_error("Invalid server list from plex.tv");
		return -1;
	}

	int root = json_root(&doc);
	int n = json_len(&doc, root);
	int count = 0;

	for (int i = 0; i < n && count < max; i++) {
		int item = json_at(&doc, root, i);
		char provides[128] = {0};
		json_str(&doc, json_get(&doc, item, "provides"), provides, sizeof(provides));
		if (!strstr(provides, "server")) {
			continue;
		}

		plex_server_t *s = &out[count];
		memset(s, 0, sizeof(*s));
		json_str(&doc, json_get(&doc, item, "name"), s->name, sizeof(s->name));
		json_str(&doc, json_get(&doc, item, "clientIdentifier"), s->client_id, sizeof(s->client_id));
		json_str(&doc, json_get(&doc, item, "accessToken"), s->access_token, sizeof(s->access_token));
		s->owned = json_bool(&doc, json_get(&doc, item, "owned"), false);
		s->online = json_bool(&doc, json_get(&doc, item, "presence"), true);

		int conns = json_get(&doc, item, "connections");
		int cn = json_len(&doc, conns);
		int best_score = -1;

		for (int j = 0; j < cn; j++) {
			int cj = json_at(&doc, conns, j);
			char uri[PLEX_URL_MAX] = {0};
			char proto[16] = {0};
			json_str(&doc, json_get(&doc, cj, "uri"), uri, sizeof(uri));
			json_str(&doc, json_get(&doc, cj, "protocol"), proto, sizeof(proto));
			if (!uri[0]) {
				continue;
			}
			plex_conn_t c;
			memset(&c, 0, sizeof(c));
			copy_trim_slash(c.uri, sizeof(c.uri), uri);
			c.local = json_bool(&doc, json_get(&doc, cj, "local"), false);
			c.relay = json_bool(&doc, json_get(&doc, cj, "relay"), false);
			c.is_https = (strcasecmp(proto, "https") == 0) || (strncmp(c.uri, "https://", 8) == 0);

			if (s->conn_count < PLEX_CONN_MAX) {
				s->conns[s->conn_count++] = c;
			}
			int sc = conn_score(&c);
			if (sc > best_score) {
				best_score = sc;
				snprintf(s->best_uri, sizeof(s->best_uri), "%s", c.uri);
				s->best_local = c.local;
				s->best_relay = c.relay;
			}
		}

		if (s->best_uri[0]) {
			count++;
		}
	}

	json_free(&doc);
	free(body);
	return count;
}

void plex_select_server(const plex_server_t *server) {
	if (!server) {
		return;
	}
	bool changed = (strcmp(cfg_server_id, server->client_id) != 0);
	snprintf(cfg_server_name, sizeof(cfg_server_name), "%s", server->name);
	snprintf(cfg_server_id, sizeof(cfg_server_id), "%s", server->client_id);
	copy_trim_slash(cfg_server_url, sizeof(cfg_server_url), server->best_uri);
	cfg_server_url_count = 0;
	if (cfg_server_url[0]) {
		snprintf(cfg_server_urls[cfg_server_url_count++], PLEX_URL_MAX, "%s", cfg_server_url);
	}
	for (int i = 0; i < server->conn_count && cfg_server_url_count < PLEX_CONN_MAX; i++) {
		if (server->conns[i].uri[0] && strcmp(server->conns[i].uri, cfg_server_url) != 0) {
			copy_trim_slash(cfg_server_urls[cfg_server_url_count++], PLEX_URL_MAX, server->conns[i].uri);
		}
	}
	snprintf(cfg_server_token, sizeof(cfg_server_token), "%s", server->access_token);

	config_set(PLEX_CFG_SECTION, "server_name", cfg_server_name);
	config_set(PLEX_CFG_SECTION, "server_id", cfg_server_id);
	config_set(PLEX_CFG_SECTION, "server_url", cfg_server_url);
	for (int i = 0; i < PLEX_CONN_MAX - 1; i++) {
		char key[24];
		snprintf(key, sizeof(key), "server_alt_%d", i);
		config_set(PLEX_CFG_SECTION, key, (i + 1 < cfg_server_url_count) ? cfg_server_urls[i + 1] : "");
	}
	config_set(PLEX_CFG_SECTION, "server_token", cfg_server_token);

	if (changed) {
		cfg_lib_key[0] = '\0';
		cfg_lib_title[0] = '\0';
		config_set(PLEX_CFG_SECTION, "section_key", "");
		config_set(PLEX_CFG_SECTION, "section_title", "");
	}
	config_save();
}

int plex_fetch_libraries(plex_library_t *out, int max) {
	if (!out || max <= 0) {
		return 0;
	}
	if (!cfg_server_url[0]) {
		set_error("No Plex server selected");
		return -1;
	}
	set_error("");

	char url[PLEX_URL_MAX + 64];
	snprintf(url, sizeof(url), "%s/library/sections", cfg_server_url);

	char *body = NULL;
	if (!plex_http_get_json(url, active_token(), 0, 0, &body, NULL)) {
		return -1;
	}

	json_doc_t doc;
	if (!json_parse(body, &doc)) {
		free(body);
		set_error("Invalid library list from server");
		return -1;
	}

	int root = json_root(&doc);
	int dirs = json_path(&doc, root, "MediaContainer.Directory");
	int n = json_len(&doc, dirs);
	int count = 0;

	for (int i = 0; i < n && count < max; i++) {
		int d = json_at(&doc, dirs, i);
		char type[24] = {0};
		json_str(&doc, json_get(&doc, d, "type"), type, sizeof(type));
		if (strcmp(type, "artist") != 0) {
			continue; // music libraries only
		}
		plex_library_t *lib = &out[count];
		memset(lib, 0, sizeof(*lib));
		json_str(&doc, json_get(&doc, d, "key"), lib->key, sizeof(lib->key));
		json_str(&doc, json_get(&doc, d, "title"), lib->title, sizeof(lib->title));
		json_str(&doc, json_get(&doc, d, "uuid"), lib->uuid, sizeof(lib->uuid));
		if (lib->key[0]) {
			count++;
		}
	}

	json_free(&doc);
	free(body);
	return count;
}

void plex_select_library(const plex_library_t *lib) {
	if (!lib) {
		return;
	}
	snprintf(cfg_lib_key, sizeof(cfg_lib_key), "%s", lib->key);
	snprintf(cfg_lib_title, sizeof(cfg_lib_title), "%s", lib->title);
	config_set(PLEX_CFG_SECTION, "section_key", cfg_lib_key);
	config_set(PLEX_CFG_SECTION, "section_title", cfg_lib_title);
	config_save();
}

// ---------------------------------------------------------------------------
// JSON parsers for MediaContainer.Metadata
// ---------------------------------------------------------------------------

// Extracts the parent folder name from a server file path (handling both '/'
// and '\'), used when Plex groups untagged files as "[Unknown Album]".
static bool extract_folder_name(const char *file_path, char *out, size_t size) {
	if (!file_path || !file_path[0] || !out || size == 0) {
		return false;
	}
	const char *last = NULL;
	for (const char *p = file_path; *p; p++) {
		if (*p == '/' || *p == '\\') {
			last = p;
		}
	}
	if (!last || last == file_path) {
		return false;
	}
	const char *prev = NULL;
	for (const char *p = file_path; p < last; p++) {
		if (*p == '/' || *p == '\\') {
			prev = p;
		}
	}
	const char *start = prev ? prev + 1 : file_path;
	size_t len = (size_t)(last - start);
	if (len == 0) {
		return false;
	}
	if (len >= size) {
		len = size - 1;
	}
	memcpy(out, start, len);
	out[len] = '\0';
	return true;
}

static bool is_unknown_tag(const char *s) {
	return !s || !s[0] || strncasecmp(s, "[Unknown", 8) == 0;
}

// Parses a single MediaContainer.Metadata track object into plex_track_t.
static void parse_track_item(const json_doc_t *doc, int m, plex_track_t *t) {
	memset(t, 0, sizeof(*t));
	json_str(doc, json_get(doc, m, "ratingKey"), t->id, sizeof(t->id));
	json_str(doc, json_get(doc, m, "title"), t->title, sizeof(t->title));
	t->user_rating = (int)json_double(doc, json_get(doc, m, "userRating"), 0.0);

	if (!json_str(doc, json_get(doc, m, "originalTitle"), t->artist, sizeof(t->artist)) || !t->artist[0]) {
		json_str(doc, json_get(doc, m, "grandparentTitle"), t->artist, sizeof(t->artist));
	}
	json_str(doc, json_get(doc, m, "parentTitle"), t->album, sizeof(t->album));
	json_str(doc, json_get(doc, m, "parentRatingKey"), t->album_id, sizeof(t->album_id));

	char thumb[256] = {0};
	if (!json_str(doc, json_get(doc, m, "thumb"), thumb, sizeof(thumb)) || !thumb[0]) {
		json_str(doc, json_get(doc, m, "parentThumb"), thumb, sizeof(thumb));
	}
	if (thumb[0]) {
		// 320 px stays crisp on a 480 px screen while using ~55% less memory
		// and bandwidth than 480 px.
		plex_thumb_url(thumb, 320, t->thumb, sizeof(t->thumb));
	}

	t->duration = (int)(json_long(doc, json_get(doc, m, "duration"), 0) / 1000L);
	t->track_number = (int)json_long(doc, json_get(doc, m, "index"), 0);
	t->year = (int)json_long(doc, json_get(doc, m, "year"), 0);
	if (t->year <= 0) {
		t->year = (int)json_long(doc, json_get(doc, m, "parentYear"), 0);
	}

	char file_path[384] = {0};
	int media0 = json_at(doc, json_get(doc, m, "Media"), 0);
	if (media0 >= 0) {
		t->bitrate = (int)json_long(doc, json_get(doc, media0, "bitrate"), 0);
		json_str(doc, json_get(doc, media0, "container"), t->container, sizeof(t->container));
		int part0 = json_at(doc, json_get(doc, media0, "Part"), 0);
		if (part0 >= 0) {
			json_str(doc, json_get(doc, part0, "key"), t->part_key, sizeof(t->part_key));
			json_str(doc, json_get(doc, part0, "file"), file_path, sizeof(file_path));
			if (!t->container[0]) {
				json_str(doc, json_get(doc, part0, "container"), t->container, sizeof(t->container));
			}
			int stream0 = json_at(doc, json_get(doc, part0, "Stream"), 0);
			if (stream0 >= 0) {
				t->sample_rate = (int)json_long(doc, json_get(doc, stream0, "samplingRate"), 0);
				t->bit_depth = (int)json_long(doc, json_get(doc, stream0, "bitDepth"), 0);
			}
		}
	}

	// Replace Plex's "[Unknown Album]" / "[Unknown Artist]" placeholders with
	// the real parent folder name (e.g. "MAU P") when available.
	char folder[PLEX_NAME_MAX] = {0};
	if (extract_folder_name(file_path, folder, sizeof(folder))) {
		if (is_unknown_tag(t->album)) {
			snprintf(t->album, sizeof(t->album), "%s", folder);
		}
		if (is_unknown_tag(t->artist)) {
			snprintf(t->artist, sizeof(t->artist), "%s", folder);
		}
	}

	if (strcasecmp(t->container, "flac") == 0 || strcasecmp(t->container, "alac") == 0 ||
		strcasecmp(t->container, "wav") == 0 || strcasecmp(t->container, "aiff") == 0 ||
		strcasecmp(t->container, "wv") == 0 || t->bit_depth >= 16) {
		t->is_lossless = true;
	}
}

static int parse_tracks(const char *body, plex_track_t *out, int max) {
	json_doc_t doc;
	if (!json_parse(body, &doc)) {
		set_error("Invalid track list from server");
		return -1;
	}
	int root = json_root(&doc);
	int meta = json_path(&doc, root, "MediaContainer.Metadata");
	int n = json_len(&doc, meta);
	int count = 0;
	for (int i = 0; i < n && count < max; i++) {
		int m = json_at(&doc, meta, i);
		char type[24] = {0};
		json_str(&doc, json_get(&doc, m, "type"), type, sizeof(type));
		if (type[0] && strcmp(type, "track") != 0) {
			continue;
		}
		parse_track_item(&doc, m, &out[count]);
		if (out[count].id[0]) {
			count++;
		}
	}
	json_free(&doc);
	return count;
}

static int parse_albums(const char *body, plex_album_t *out, int max) {
	json_doc_t doc;
	if (!json_parse(body, &doc)) {
		set_error("Invalid album list from server");
		return -1;
	}
	int root = json_root(&doc);
	int meta = json_path(&doc, root, "MediaContainer.Metadata");
	int n = json_len(&doc, meta);
	int count = 0;
	for (int i = 0; i < n && count < max; i++) {
		int m = json_at(&doc, meta, i);
		char type[24] = {0};
		json_str(&doc, json_get(&doc, m, "type"), type, sizeof(type));
		if (type[0] && strcmp(type, "album") != 0) {
			continue;
		}
		plex_album_t *a = &out[count];
		memset(a, 0, sizeof(*a));
		json_str(&doc, json_get(&doc, m, "ratingKey"), a->id, sizeof(a->id));
		json_str(&doc, json_get(&doc, m, "title"), a->title, sizeof(a->title));
		json_str(&doc, json_get(&doc, m, "parentTitle"), a->artist, sizeof(a->artist));
		long yr = json_long(&doc, json_get(&doc, m, "year"), 0);
		if (yr > 0) {
			snprintf(a->year, sizeof(a->year), "%ld", yr);
		}
		a->track_count = (int)json_long(&doc, json_get(&doc, m, "leafCount"), 0);
		char thumb[256] = {0};
		json_str(&doc, json_get(&doc, m, "thumb"), thumb, sizeof(thumb));
		if (thumb[0]) {
			plex_thumb_url(thumb, 192, a->thumb, sizeof(a->thumb));
		}
		if (a->id[0]) {
			count++;
		}
	}
	json_free(&doc);
	return count;
}

static int parse_artists(const char *body, plex_artist_t *out, int max) {
	json_doc_t doc;
	if (!json_parse(body, &doc)) {
		set_error("Invalid artist list from server");
		return -1;
	}
	int root = json_root(&doc);
	int meta = json_path(&doc, root, "MediaContainer.Metadata");
	int n = json_len(&doc, meta);
	int count = 0;
	for (int i = 0; i < n && count < max; i++) {
		int m = json_at(&doc, meta, i);
		char type[24] = {0};
		json_str(&doc, json_get(&doc, m, "type"), type, sizeof(type));
		if (type[0] && strcmp(type, "artist") != 0) {
			continue;
		}
		plex_artist_t *a = &out[count];
		memset(a, 0, sizeof(*a));
		json_str(&doc, json_get(&doc, m, "ratingKey"), a->id, sizeof(a->id));
		json_str(&doc, json_get(&doc, m, "title"), a->name, sizeof(a->name));
		a->album_count = (int)json_long(&doc, json_get(&doc, m, "childCount"), 0);
		char thumb[256] = {0};
		json_str(&doc, json_get(&doc, m, "thumb"), thumb, sizeof(thumb));
		if (thumb[0]) {
			plex_thumb_url(thumb, 128, a->thumb, sizeof(a->thumb));
		}
		if (a->id[0]) {
			count++;
		}
	}
	json_free(&doc);
	return count;
}

static int parse_playlists(const char *body, plex_playlist_t *out, int max) {
	json_doc_t doc;
	if (!json_parse(body, &doc)) {
		set_error("Invalid playlist list from server");
		return -1;
	}
	int root = json_root(&doc);
	int meta = json_path(&doc, root, "MediaContainer.Metadata");
	int n = json_len(&doc, meta);
	int count = 0;
	for (int i = 0; i < n && count < max; i++) {
		int m = json_at(&doc, meta, i);
		char ptype[24] = {0};
		json_str(&doc, json_get(&doc, m, "playlistType"), ptype, sizeof(ptype));
		if (ptype[0] && strcmp(ptype, "audio") != 0) {
			continue;
		}
		plex_playlist_t *p = &out[count];
		memset(p, 0, sizeof(*p));
		json_str(&doc, json_get(&doc, m, "ratingKey"), p->id, sizeof(p->id));
		json_str(&doc, json_get(&doc, m, "title"), p->title, sizeof(p->title));
		json_str(&doc, json_get(&doc, m, "summary"), p->summary, sizeof(p->summary));
		p->track_count = (int)json_long(&doc, json_get(&doc, m, "leafCount"), 0);
		p->duration = (int)(json_long(&doc, json_get(&doc, m, "duration"), 0) / 1000L);
		char thumb[256] = {0};
		if (!json_str(&doc, json_get(&doc, m, "composite"), thumb, sizeof(thumb)) || !thumb[0]) {
			json_str(&doc, json_get(&doc, m, "thumb"), thumb, sizeof(thumb));
		}
		if (thumb[0]) {
			plex_thumb_url(thumb, 128, p->thumb, sizeof(p->thumb));
		}
		if (p->id[0]) {
			count++;
		}
	}
	json_free(&doc);
	return count;
}

static bool require_lib(void) {
	if (!cfg_server_url[0]) {
		set_error("No Plex server selected");
		return false;
	}
	if (!cfg_lib_key[0]) {
		set_error("No music library selected");
		return false;
	}
	return true;
}

// ---------------------------------------------------------------------------
// Browse & search endpoints
// ---------------------------------------------------------------------------

int plex_recently_added(int offset, plex_album_t *out, int max) {
	if (!require_lib()) {
		return -1;
	}
	char url[PLEX_URL_MAX + 96];
	snprintf(url, sizeof(url), "%s/library/sections/%s/recentlyAdded?type=9", cfg_server_url, cfg_lib_key);
	char *body = NULL;
	if (!plex_http_get_json(url, active_token(), offset, max, &body, NULL)) {
		return -1;
	}
	int count = parse_albums(body, out, max);
	free(body);
	return count;
}

int plex_recently_played(int offset, plex_track_t *out, int max) {
	if (!require_lib()) {
		return -1;
	}
	char url[PLEX_URL_MAX + 128];
	snprintf(url, sizeof(url), "%s/library/sections/%s/all?type=10&sort=lastViewedAt:desc", cfg_server_url,
			 cfg_lib_key);
	char *body = NULL;
	if (!plex_http_get_json(url, active_token(), offset, max, &body, NULL)) {
		return -1;
	}
	int count = parse_tracks(body, out, max);
	free(body);
	return count;
}

int plex_all_tracks(int offset, plex_track_t *out, int max) {
	if (!require_lib()) {
		return -1;
	}
	char url[PLEX_URL_MAX + 128];
	snprintf(url, sizeof(url), "%s/library/sections/%s/all?type=10&sort=titleSort:asc", cfg_server_url, cfg_lib_key);
	char *body = NULL;
	if (!plex_http_get_json(url, active_token(), offset, max, &body, NULL)) {
		return -1;
	}
	int count = parse_tracks(body, out, max);
	free(body);
	return count;
}

int plex_albums(int offset, plex_album_t *out, int max) {
	if (!require_lib()) {
		return -1;
	}
	char url[PLEX_URL_MAX + 96];
	snprintf(url, sizeof(url), "%s/library/sections/%s/all?type=9&sort=titleSort:asc", cfg_server_url, cfg_lib_key);
	char *body = NULL;
	if (!plex_http_get_json(url, active_token(), offset, max, &body, NULL)) {
		return -1;
	}
	int count = parse_albums(body, out, max);
	free(body);
	return count;
}

int plex_artists(int offset, plex_artist_t *out, int max) {
	if (!require_lib()) {
		return -1;
	}
	char url[PLEX_URL_MAX + 96];
	snprintf(url, sizeof(url), "%s/library/sections/%s/all?type=8&sort=titleSort:asc", cfg_server_url, cfg_lib_key);
	char *body = NULL;
	if (!plex_http_get_json(url, active_token(), offset, max, &body, NULL)) {
		return -1;
	}
	int count = parse_artists(body, out, max);
	free(body);
	return count;
}

int plex_playlists(int offset, plex_playlist_t *out, int max) {
	if (!cfg_server_url[0]) {
		set_error("No Plex server selected");
		return -1;
	}
	char url[PLEX_URL_MAX + 96];
	snprintf(url, sizeof(url), "%s/playlists?playlistType=audio", cfg_server_url);
	char *body = NULL;
	if (!plex_http_get_json(url, active_token(), offset, max, &body, NULL)) {
		return -1;
	}
	int count = parse_playlists(body, out, max);
	free(body);
	return count;
}

int plex_album_tracks(const char *album_id, int offset, plex_track_t *out, int max) {
	if (!cfg_server_url[0] || !album_id || !album_id[0]) {
		set_error("Invalid album");
		return -1;
	}
	char url[PLEX_URL_MAX + 96];
	snprintf(url, sizeof(url), "%s/library/metadata/%s/children", cfg_server_url, album_id);
	char *body = NULL;
	if (!plex_http_get_json(url, active_token(), offset, max, &body, NULL)) {
		return -1;
	}
	int count = parse_tracks(body, out, max);
	free(body);
	return count;
}

int plex_artist_albums(const char *artist_id, int offset, plex_album_t *out, int max) {
	if (!cfg_server_url[0] || !artist_id || !artist_id[0]) {
		set_error("Invalid artist");
		return -1;
	}
	char url[PLEX_URL_MAX + 96];
	snprintf(url, sizeof(url), "%s/library/metadata/%s/children", cfg_server_url, artist_id);
	char *body = NULL;
	if (!plex_http_get_json(url, active_token(), offset, max, &body, NULL)) {
		return -1;
	}
	int count = parse_albums(body, out, max);
	free(body);
	return count;
}

int plex_playlist_tracks(const char *playlist_id, int offset, plex_track_t *out, int max) {
	if (!cfg_server_url[0] || !playlist_id || !playlist_id[0]) {
		set_error("Invalid playlist");
		return -1;
	}
	char url[PLEX_URL_MAX + 96];
	snprintf(url, sizeof(url), "%s/playlists/%s/items", cfg_server_url, playlist_id);
	char *body = NULL;
	if (!plex_http_get_json(url, active_token(), offset, max, &body, NULL)) {
		return -1;
	}
	int count = parse_tracks(body, out, max);
	free(body);
	return count;
}

int plex_search_tracks(const char *query, int offset, plex_track_t *out, int max) {
	if (!require_lib() || !query || !query[0]) {
		return 0;
	}
	char enc[256];
	http_url_encode(query, enc, sizeof(enc));
	char url[PLEX_URL_MAX + 320];
	snprintf(url, sizeof(url), "%s/library/sections/%s/all?type=10&title=%s", cfg_server_url, cfg_lib_key, enc);
	char *body = NULL;
	if (!plex_http_get_json(url, active_token(), offset, max, &body, NULL)) {
		return -1;
	}
	int count = parse_tracks(body, out, max);
	free(body);
	return count;
}

int plex_search_albums(const char *query, int offset, plex_album_t *out, int max) {
	if (!require_lib() || !query || !query[0]) {
		return 0;
	}
	char enc[256];
	http_url_encode(query, enc, sizeof(enc));
	char url[PLEX_URL_MAX + 320];
	snprintf(url, sizeof(url), "%s/library/sections/%s/all?type=9&title=%s", cfg_server_url, cfg_lib_key, enc);
	char *body = NULL;
	if (!plex_http_get_json(url, active_token(), offset, max, &body, NULL)) {
		return -1;
	}
	int count = parse_albums(body, out, max);
	free(body);
	return count;
}

int plex_search_artists(const char *query, int offset, plex_artist_t *out, int max) {
	if (!require_lib() || !query || !query[0]) {
		return 0;
	}
	char enc[256];
	http_url_encode(query, enc, sizeof(enc));
	char url[PLEX_URL_MAX + 320];
	snprintf(url, sizeof(url), "%s/library/sections/%s/all?type=8&title=%s", cfg_server_url, cfg_lib_key, enc);
	char *body = NULL;
	if (!plex_http_get_json(url, active_token(), offset, max, &body, NULL)) {
		return -1;
	}
	int count = parse_artists(body, out, max);
	free(body);
	return count;
}

// ---------------------------------------------------------------------------
// Smart mixes, radio & genre/mood browsing
// ---------------------------------------------------------------------------

// Parses a MediaContainer.Directory list of genre or mood tags.
static int parse_tags(const char *body, plex_tag_t *out, int max) {
	json_doc_t doc;
	if (!json_parse(body, &doc)) {
		set_error("Invalid tag list from server");
		return -1;
	}
	int root = json_root(&doc);
	int dirs = json_path(&doc, root, "MediaContainer.Directory");
	int n = json_len(&doc, dirs);
	int count = 0;
	for (int i = 0; i < n && count < max; i++) {
		int d = json_at(&doc, dirs, i);
		plex_tag_t *t = &out[count];
		memset(t, 0, sizeof(*t));
		json_str(&doc, json_get(&doc, d, "key"), t->id, sizeof(t->id));
		json_str(&doc, json_get(&doc, d, "title"), t->title, sizeof(t->title));
		if (t->id[0] && t->title[0]) {
			count++;
		}
	}
	json_free(&doc);
	return count;
}

int plex_library_radio(plex_track_t *out, int max) {
	if (!require_lib()) {
		return -1;
	}
	char url[PLEX_URL_MAX + 128];
	snprintf(url, sizeof(url), "%s/library/sections/%s/all?type=10&sort=random", cfg_server_url, cfg_lib_key);
	char *body = NULL;
	if (!plex_http_get_json(url, active_token(), 0, max, &body, NULL)) {
		return -1;
	}
	int count = parse_tracks(body, out, max);
	free(body);
	return count;
}

int plex_top_tracks(int offset, plex_track_t *out, int max) {
	if (!require_lib()) {
		return -1;
	}
	char url[PLEX_URL_MAX + 128];
	snprintf(url, sizeof(url), "%s/library/sections/%s/all?type=10&sort=viewCount:desc", cfg_server_url, cfg_lib_key);
	char *body = NULL;
	if (!plex_http_get_json(url, active_token(), offset, max, &body, NULL)) {
		return -1;
	}
	int count = parse_tracks(body, out, max);
	free(body);
	return count;
}

int plex_genres(plex_tag_t *out, int max) {
	if (!require_lib()) {
		return -1;
	}
	char url[PLEX_URL_MAX + 96];
	snprintf(url, sizeof(url), "%s/library/sections/%s/genre?type=10", cfg_server_url, cfg_lib_key);
	char *body = NULL;
	if (!plex_http_get_json(url, active_token(), 0, max, &body, NULL)) {
		return -1;
	}
	int count = parse_tags(body, out, max);
	free(body);
	return count;
}

int plex_genre_tracks(const char *genre_id, int offset, plex_track_t *out, int max) {
	if (!require_lib() || !genre_id || !genre_id[0]) {
		return -1;
	}
	char url[PLEX_URL_MAX + 128];
	snprintf(url, sizeof(url), "%s/library/sections/%s/all?type=10&genre=%s&sort=random", cfg_server_url, cfg_lib_key,
			 genre_id);
	char *body = NULL;
	if (!plex_http_get_json(url, active_token(), offset, max, &body, NULL)) {
		return -1;
	}
	int count = parse_tracks(body, out, max);
	free(body);
	return count;
}

int plex_moods(plex_tag_t *out, int max) {
	if (!require_lib()) {
		return -1;
	}
	char url[PLEX_URL_MAX + 96];
	snprintf(url, sizeof(url), "%s/library/sections/%s/mood?type=10", cfg_server_url, cfg_lib_key);
	char *body = NULL;
	if (!plex_http_get_json(url, active_token(), 0, max, &body, NULL)) {
		return -1;
	}
	int count = parse_tags(body, out, max);
	free(body);
	return count;
}

int plex_mood_tracks(const char *mood_id, int offset, plex_track_t *out, int max) {
	if (!require_lib() || !mood_id || !mood_id[0]) {
		return -1;
	}
	char url[PLEX_URL_MAX + 128];
	snprintf(url, sizeof(url), "%s/library/sections/%s/all?type=10&mood=%s&sort=random", cfg_server_url, cfg_lib_key,
			 mood_id);
	char *body = NULL;
	if (!plex_http_get_json(url, active_token(), offset, max, &body, NULL)) {
		return -1;
	}
	int count = parse_tracks(body, out, max);
	free(body);
	return count;
}

// ---------------------------------------------------------------------------
// Stream resolution & timeline reporting
// ---------------------------------------------------------------------------

bool plex_resolve_stream(const plex_track_t *track, plex_stream_t *out) {
	if (!track || !out || !track->id[0]) {
		set_error("Invalid track");
		return false;
	}
	if (!cfg_server_url[0]) {
		set_error("No Plex server selected");
		return false;
	}
	memset(out, 0, sizeof(*out));
	out->duration = track->duration;

	char enc_tok[192];
	http_url_encode(active_token(), enc_tok, sizeof(enc_tok));

	if (cfg_quality == PLEX_QUALITY_ORIGINAL) {
		plex_track_t fetched;
		const plex_track_t *src = track;
		if (!src->part_key[0]) {
			char meta_url[PLEX_URL_MAX + 96];
			snprintf(meta_url, sizeof(meta_url), "%s/library/metadata/%s", cfg_server_url, track->id);
			char *body = NULL;
			if (!plex_http_get_json(meta_url, active_token(), 0, 0, &body, NULL)) {
				return false;
			}
			int cnt = parse_tracks(body, &fetched, 1);
			free(body);
			if (cnt <= 0 || !fetched.part_key[0]) {
				set_error("Track stream URL missing");
				return false;
			}
			src = &fetched;
			if (out->duration <= 0) {
				out->duration = fetched.duration;
			}
		}
		snprintf(out->url, sizeof(out->url), "%s%s?X-Plex-Token=%s", cfg_server_url, src->part_key, enc_tok);
		snprintf(out->mime, sizeof(out->mime), "%s", mime_for_container(src->container));
		return true;
	}

	// Universal transcode endpoint.
	char raw_path[96];
	snprintf(raw_path, sizeof(raw_path), "/library/metadata/%s", track->id);
	char enc_path[160];
	http_url_encode(raw_path, enc_path, sizeof(enc_path));

	const char *ext = "mp3";
	int max_bitrate = 320;
	if (cfg_quality == PLEX_QUALITY_FLAC) {
		ext = "flac";
		max_bitrate = 0;
		snprintf(out->mime, sizeof(out->mime), "audio/flac");
	} else if (cfg_quality == PLEX_QUALITY_MP3_192) {
		ext = "mp3";
		max_bitrate = 192;
		snprintf(out->mime, sizeof(out->mime), "audio/mpeg");
	} else {
		ext = "mp3";
		max_bitrate = 320;
		snprintf(out->mime, sizeof(out->mime), "audio/mpeg");
	}

	if (max_bitrate > 0) {
		snprintf(out->url, sizeof(out->url),
				 "%s/music/:/transcode/universal/start.%s?path=%s&mediaIndex=0&partIndex=0"
				 "&protocol=http&directPlay=0&directStream=0&maxAudioBitrate=%d"
				 "&X-Plex-Client-Identifier=%s&X-Plex-Token=%s",
				 cfg_server_url, ext, enc_path, max_bitrate, cfg_client_id, enc_tok);
	} else {
		snprintf(out->url, sizeof(out->url),
				 "%s/music/:/transcode/universal/start.%s?path=%s&mediaIndex=0&partIndex=0"
				 "&protocol=http&directPlay=0&directStream=0&audioCodec=flac"
				 "&X-Plex-Client-Identifier=%s&X-Plex-Token=%s",
				 cfg_server_url, ext, enc_path, cfg_client_id, enc_tok);
	}
	return true;
}

void plex_report_timeline(const char *rating_key, const char *state, int time_ms, int duration_ms) {
	if (!cfg_server_url[0] || !rating_key || !rating_key[0] || !state || !state[0]) {
		return;
	}
	char url[PLEX_URL_MAX + 256];
	snprintf(url, sizeof(url),
			 "%s/:/timeline?ratingKey=%s&key=/library/metadata/%s&state=%s&time=%d&duration=%d",
			 cfg_server_url, rating_key, rating_key, state, time_ms > 0 ? time_ms : 0,
			 duration_ms > 0 ? duration_ms : 0);
	char *body = NULL;
	if (plex_http_get_json(url, active_token(), 0, 0, &body, NULL)) {
		free(body);
	}
}

bool plex_rate_track(const char *rating_key, int rating) {
	if (!cfg_server_url[0] || !rating_key || !rating_key[0]) {
		return false;
	}
	char url[PLEX_URL_MAX + 256];
	snprintf(url, sizeof(url), "%s/:/rate?identifier=com.plexapp.plugins.library&key=%s&rating=%d",
			 cfg_server_url, rating_key, rating);
	char headers[640];
	build_headers(headers, sizeof(headers), active_token());
	http_req_t req;
	memset(&req, 0, sizeof(req));
	req.method = "PUT";
	req.extra_headers = headers;
	req.allow_empty_body = true;
	req.http11 = true;
	char *body = NULL;
	int status = 0;
	bool ok = http_request(url, &req, &body, NULL, 16 * 1024, PLEX_API_TIMEOUT, &status);
	free(body);
	return ok && status >= 200 && status < 300;
}

void plex_format_quality(const plex_track_t *track, char *out, size_t out_size) {
	if (!out || out_size == 0) {
		return;
	}
	out[0] = '\0';
	if (!track) {
		return;
	}
	char fmt[16] = {0};
	if (track->container[0]) {
		size_t i = 0;
		for (; track->container[i] && i + 1 < sizeof(fmt); i++) {
			fmt[i] = (char)toupper((unsigned char)track->container[i]);
		}
		fmt[i] = '\0';
	}
	if (track->is_lossless && track->bit_depth > 0 && track->sample_rate > 0) {
		int khz = track->sample_rate / 1000;
		snprintf(out, out_size, "%s %d/%d", fmt[0] ? fmt : "FLAC", track->bit_depth, khz);
	} else if (fmt[0] && track->bitrate > 0 && !track->is_lossless) {
		snprintf(out, out_size, "%s %d", fmt, track->bitrate);
	} else if (fmt[0]) {
		snprintf(out, out_size, "%s", fmt);
	} else if (track->bitrate > 0) {
		snprintf(out, out_size, "%d kbps", track->bitrate);
	}
}
