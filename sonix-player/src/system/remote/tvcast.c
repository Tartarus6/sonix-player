#define _GNU_SOURCE 1

#include "tvcast.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "airplay_hap.h"
#include "src/system/core/config.h"
#include "src/system/core/json.h"
#include "src/system/core/lang.h"
#include "src/system/core/utils.h"
#include "src/system/decode/decode.h"
#include "src/system/library/albumart.h"
#include "src/system/net/http.h"
#include "src/system/net/tls.h"
#include "src/system/net/wifi.h"

#define HTTP_BUF_SIZE 32768
#define HTTP_MAX_CLIENTS 6
#define CAST_DEFAULT_APP "CC1AD845" // Google Default Media Receiver
#define CAST_PING_INTERVAL_MS 5000
#define CAST_STATUS_INTERVAL_MS 4000
#define DLNA_POLL_INTERVAL_MS 1500
#define AIRPLAY_POLL_INTERVAL_MS 1500
#define SCAN_DURATION_MS 2600

// ---------------------------------------------------------------------------
// Helpers: time, local IP, MIME types, escaping
// ---------------------------------------------------------------------------

static int64_t now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static bool local_ipv4(char *out, size_t size) {
	if (wifi_interface_address(out, size) && out[0]) {
		return true;
	}
	// Fallback (especially useful on host simulator where wlan0 may not exist):
	// ask the kernel's routing table via an unconnected UDP socket.
	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0) {
		return false;
	}
	struct sockaddr_in dst;
	memset(&dst, 0, sizeof(dst));
	dst.sin_family = AF_INET;
	dst.sin_port = htons(53);
	inet_pton(AF_INET, "8.8.8.8", &dst.sin_addr);
	bool ok = false;
	if (connect(fd, (struct sockaddr *)&dst, sizeof(dst)) == 0) {
		struct sockaddr_in src;
		socklen_t len = sizeof(src);
		if (getsockname(fd, (struct sockaddr *)&src, &len) == 0) {
			if (inet_ntop(AF_INET, &src.sin_addr, out, (socklen_t)size) && strcmp(out, "0.0.0.0") != 0) {
				ok = true;
			}
		}
	}
	close(fd);
	return ok;
}

static const char *file_ext(const char *path) {
	if (!path) {
		return "";
	}
	const char *dot = strrchr(path, '.');
	const char *slash = strrchr(path, '/');
	if (!dot || (slash && dot < slash)) {
		return "";
	}
	return dot + 1;
}

static const char *mime_for_path(const char *path) {
	const char *ext = file_ext(path);
	if (strcasecmp(ext, "mp3") == 0) {
		return "audio/mpeg";
	}
	if (strcasecmp(ext, "flac") == 0) {
		return "audio/flac";
	}
	if (strcasecmp(ext, "wav") == 0) {
		return "audio/wav";
	}
	if (strcasecmp(ext, "m4a") == 0 || strcasecmp(ext, "mp4") == 0 || strcasecmp(ext, "m4b") == 0) {
		return "audio/mp4";
	}
	if (strcasecmp(ext, "aac") == 0) {
		return "audio/aac";
	}
	if (strcasecmp(ext, "ogg") == 0 || strcasecmp(ext, "oga") == 0) {
		return "audio/ogg";
	}
	if (strcasecmp(ext, "opus") == 0) {
		return "audio/ogg";
	}
	if (strcasecmp(ext, "aiff") == 0 || strcasecmp(ext, "aif") == 0) {
		return "audio/aiff";
	}
	return NULL;
}

static void json_escape(const char *in, char *out, size_t size) {
	if (!out || size == 0) {
		return;
	}
	size_t w = 0;
	for (const unsigned char *p = (const unsigned char *)(in ? in : ""); *p && w + 2 < size; p++) {
		if (*p == '"' || *p == '\\') {
			if (w + 2 >= size) {
				break;
			}
			out[w++] = '\\';
			out[w++] = (char)*p;
		} else if (*p == '\n') {
			if (w + 2 >= size) {
				break;
			}
			out[w++] = '\\';
			out[w++] = 'n';
		} else if (*p == '\r' || *p == '\t') {
			out[w++] = ' ';
		} else if (*p >= 0x20) {
			out[w++] = (char)*p;
		}
	}
	out[w] = '\0';
}

static void xml_escape(const char *in, char *out, size_t size) {
	if (!out || size == 0) {
		return;
	}
	size_t w = 0;
	for (const char *p = in ? in : ""; *p && w + 6 < size; p++) {
		const char *rep = NULL;
		switch (*p) {
		case '&':
			rep = "&amp;";
			break;
		case '<':
			rep = "&lt;";
			break;
		case '>':
			rep = "&gt;";
			break;
		case '"':
			rep = "&quot;";
			break;
		case '\'':
			rep = "&apos;";
			break;
		default:
			break;
		}
		if (rep) {
			size_t rl = strlen(rep);
			if (w + rl >= size) {
				break;
			}
			memcpy(out + w, rep, rl);
			w += rl;
		} else if ((unsigned char)*p >= 0x20) {
			out[w++] = *p;
		}
	}
	out[w] = '\0';
}

static double parse_hms(const char *s) {
	if (!s || !s[0]) {
		return 0.0;
	}
	int h = 0, m = 0;
	double sec = 0.0;
	if (sscanf(s, "%d:%d:%lf", &h, &m, &sec) == 3) {
		return (double)h * 3600.0 + (double)m * 60.0 + sec;
	}
	if (sscanf(s, "%d:%lf", &m, &sec) == 2) {
		return (double)m * 60.0 + sec;
	}
	return atof(s);
}

static void format_hms(double seconds, char *out, size_t size) {
	if (seconds < 0) {
		seconds = 0;
	}
	int total = (int)(seconds + 0.5);
	int h = total / 3600;
	int m = (total % 3600) / 60;
	int s = total % 60;
	snprintf(out, size, "%02d:%02d:%02d", h, m, s);
}

static bool send_all_fd(int fd, const void *data, size_t len) {
	const uint8_t *p = (const uint8_t *)data;
	while (len > 0) {
		ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
		if (n <= 0) {
			if (n < 0 && errno == EINTR) {
				continue;
			}
			return false;
		}
		p += n;
		len -= (size_t)n;
	}
	return true;
}

static int tcp_connect_timeout(const char *ip, uint16_t port, int timeout_ms) {
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) {
		return -1;
	}
	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons(port);
	if (inet_pton(AF_INET, ip, &addr.sin_addr) != 1) {
		close(fd);
		return -1;
	}
	int flags = fcntl(fd, F_GETFL, 0);
	if (flags >= 0) {
		fcntl(fd, F_SETFL, flags | O_NONBLOCK);
	}
	int rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
	if (rc < 0 && errno != EINPROGRESS) {
		close(fd);
		return -1;
	}
	if (rc < 0) {
		struct pollfd pfd = {.fd = fd, .events = POLLOUT};
		int pr = poll(&pfd, 1, timeout_ms);
		if (pr <= 0) {
			close(fd);
			return -1;
		}
		int err = 0;
		socklen_t elen = sizeof(err);
		if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) != 0 || err != 0) {
			close(fd);
			return -1;
		}
	}
	if (flags >= 0) {
		fcntl(fd, F_SETFL, flags);
	}
	struct timeval tv;
	tv.tv_sec = 5;
	tv.tv_usec = 0;
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	return fd;
}

// ---------------------------------------------------------------------------
// Shared state
// ---------------------------------------------------------------------------

static pthread_mutex_t state_lock = PTHREAD_MUTEX_INITIALIZER;

// Discovery state.
static tvcast_device_t found_devices[TVCAST_MAX_DEVICES];
static int found_count;
static uint32_t found_serial;
static bool scanning;

// Embedded HTTP server state.
static pthread_mutex_t http_lock = PTHREAD_MUTEX_INITIALIZER;
static int http_listen_fd = -1;
static uint16_t http_port;
static bool http_running;
static pthread_t http_thread;
static int http_active_clients;
static uint32_t media_token = 1;
static char served_path[512];

// Active session state.
static tvcast_state_t sess_state = TVCAST_STATE_IDLE;
static tvcast_device_t active_dev;
static char sess_error[160];
static char local_ip[40];
static bool sess_thread_running;
static pthread_t sess_thread;
static int wake_pipe[2] = {-1, -1};

// Playback & track state mirrored for device_state.c.
static audio_status_t pb_status = AUDIO_STATUS_STOPPED;
static double pb_pos;
static double pb_dur;
static int64_t pb_pos_ts;
static bool pb_completed;
static int pb_volume = 50;

// Pending commands queued from UI -> session thread.
static bool cmd_disconnect;
static bool cmd_load;
static char cmd_load_path[512];
static song_metadata_t cmd_load_meta;
static double cmd_load_pos;
static bool cmd_load_paused;
static bool cmd_play;
static bool cmd_pause;
static bool cmd_stop;
static bool cmd_seek;
static double cmd_seek_pos;
static bool cmd_volume;
static int cmd_volume_val;
static bool cmd_pin_ready;
static char cmd_pin[32];
static tvcast_remote_cmd_t pending_remote_cmd = TVCAST_REMOTE_NONE;

static void tvcast_post_remote_cmd(tvcast_remote_cmd_t cmd) {
	if (cmd == TVCAST_REMOTE_NONE) {
		return;
	}
	pthread_mutex_lock(&state_lock);
	pending_remote_cmd = cmd;
	pthread_mutex_unlock(&state_lock);
}

static void wake_session(void) {
	if (wake_pipe[1] >= 0) {
		char b = 1;
		ssize_t unused = write(wake_pipe[1], &b, 1);
		(void)unused;
	}
}

static void drain_wake(void) {
	if (wake_pipe[0] >= 0) {
		char buf[32];
		while (read(wake_pipe[0], buf, sizeof(buf)) > 0) {
		}
	}
}

// ---------------------------------------------------------------------------
// Embedded HTTP media server (serves /media/<tok>.<ext> and /cover/<tok>)
// ---------------------------------------------------------------------------

static void *http_client_main(void *arg) {
	int fd = (int)(intptr_t)arg;
	struct timeval tv = {.tv_sec = 8, .tv_usec = 0};
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

	char req[2048];
	size_t used = 0;
	while (used + 1 < sizeof(req)) {
		ssize_t n = recv(fd, req + used, sizeof(req) - 1 - used, 0);
		if (n <= 0) {
			break;
		}
		used += (size_t)n;
		req[used] = '\0';
		if (strstr(req, "\r\n\r\n")) {
			break;
		}
	}
	if (used == 0) {
		goto done;
	}

	char method[16] = "", uri[256] = "";
	if (sscanf(req, "%15s %255s", method, uri) != 2) {
		goto done;
	}
	bool is_head = strcasecmp(method, "HEAD") == 0;
	bool is_get = strcasecmp(method, "GET") == 0;
	if (!is_head && !is_get) {
		const char *resp = "HTTP/1.1 405 Method Not Allowed\r\nConnection: close\r\n\r\n";
		send_all_fd(fd, resp, strlen(resp));
		goto done;
	}

	// DACP remote control commands sent from TV remote (Roku / Apple TV / AirPlay).
	if (strncmp(uri, "/ctrl-int/1/", 12) == 0) {
		const char *cmd = uri + 12;
		if (strncmp(cmd, "playpause", 9) == 0) {
			tvcast_post_remote_cmd(TVCAST_REMOTE_PLAYPAUSE);
		} else if (strncmp(cmd, "playresume", 10) == 0 || strncmp(cmd, "play", 4) == 0) {
			tvcast_post_remote_cmd(TVCAST_REMOTE_PLAY);
		} else if (strncmp(cmd, "pause", 5) == 0) {
			tvcast_post_remote_cmd(TVCAST_REMOTE_PAUSE);
		} else if (strncmp(cmd, "stop", 4) == 0) {
			tvcast_post_remote_cmd(TVCAST_REMOTE_STOP);
		} else if (strncmp(cmd, "nextitem", 8) == 0) {
			tvcast_post_remote_cmd(TVCAST_REMOTE_NEXT);
		} else if (strncmp(cmd, "previtem", 8) == 0) {
			tvcast_post_remote_cmd(TVCAST_REMOTE_PREV);
		} else if (strncmp(cmd, "volumeup", 8) == 0) {
			tvcast_post_remote_cmd(TVCAST_REMOTE_VOL_UP);
		} else if (strncmp(cmd, "volumedown", 10) == 0) {
			tvcast_post_remote_cmd(TVCAST_REMOTE_VOL_DOWN);
		}
		fprintf(stderr, "tvcast-dacp: received %s\n", uri);
		const char *resp = "HTTP/1.1 204 No Content\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
		send_all_fd(fd, resp, strlen(resp));
		goto done;
	}

	char path[512];
	pthread_mutex_lock(&http_lock);
	snprintf(path, sizeof(path), "%s", served_path);
	pthread_mutex_unlock(&http_lock);

	if (strncmp(uri, "/cover/", 7) == 0) {
		albumart_t art;
		memset(&art, 0, sizeof(art));
		if (!path[0] || !albumart_load_for_file(path, &art) || !art.data || art.size == 0) {
			albumart_free(&art);
			const char *resp = "HTTP/1.1 404 Not Found\r\nConnection: close\r\nContent-Length: 0\r\n\r\n";
			send_all_fd(fd, resp, strlen(resp));
			goto done;
		}
		const char *ctype = "image/jpeg";
		if (art.size >= 4 && art.data[0] == 0x89 && art.data[1] == 'P' && art.data[2] == 'N' && art.data[3] == 'G') {
			ctype = "image/png";
		}
		char hdr[512];
		int hl = snprintf(hdr, sizeof(hdr),
						  "HTTP/1.1 200 OK\r\n"
						  "Content-Type: %s\r\n"
						  "Content-Length: %zu\r\n"
						  "Access-Control-Allow-Origin: *\r\n"
						  "Cache-Control: no-cache\r\n"
						  "Connection: close\r\n\r\n",
						  ctype, art.size);
		if (send_all_fd(fd, hdr, (size_t)hl) && !is_head) {
			send_all_fd(fd, art.data, art.size);
		}
		albumart_free(&art);
		goto done;
	}

	if (strncmp(uri, "/media/", 7) == 0 && path[0]) {
		FILE *f = fopen(path, "rb");
		if (!f) {
			const char *resp = "HTTP/1.1 404 Not Found\r\nConnection: close\r\nContent-Length: 0\r\n\r\n";
			send_all_fd(fd, resp, strlen(resp));
			goto done;
		}
		struct stat st;
		if (fstat(fileno(f), &st) != 0 || st.st_size <= 0) {
			fclose(f);
			const char *resp = "HTTP/1.1 404 Not Found\r\nConnection: close\r\nContent-Length: 0\r\n\r\n";
			send_all_fd(fd, resp, strlen(resp));
			goto done;
		}

		long long total = (long long)st.st_size;
		long long start = 0, end = total - 1;
		bool partial = false;

		const char *rh = strcasestr(req, "\r\nRange:");
		if (rh) {
			const char *eq = strstr(rh, "bytes=");
			if (eq) {
				eq += 6;
				if (*eq == '-') {
					long long suffix = strtoll(eq + 1, NULL, 10);
					if (suffix > 0 && suffix < total) {
						start = total - suffix;
					}
					partial = true;
				} else {
					char *dash = NULL;
					long long s = strtoll(eq, &dash, 10);
					if (dash && *dash == '-') {
						start = s;
						if (isdigit((unsigned char)dash[1])) {
							end = strtoll(dash + 1, NULL, 10);
						}
						partial = true;
					}
				}
			}
		}

		if (start < 0 || start >= total || end < start) {
			fclose(f);
			char hdr[256];
			int hl = snprintf(hdr, sizeof(hdr),
							  "HTTP/1.1 416 Range Not Satisfiable\r\n"
							  "Content-Range: bytes */%lld\r\n"
							  "Connection: close\r\n\r\n",
							  total);
			send_all_fd(fd, hdr, (size_t)hl);
			goto done;
		}
		if (end >= total) {
			end = total - 1;
		}
		long long clen = end - start + 1;
		const char *mime = mime_for_path(path);
		if (!mime) {
			mime = "application/octet-stream";
		}

		char hdr[512];
		int hl;
		if (partial) {
			hl = snprintf(hdr, sizeof(hdr),
						  "HTTP/1.1 206 Partial Content\r\n"
						  "Content-Type: %s\r\n"
						  "Content-Length: %lld\r\n"
						  "Content-Range: bytes %lld-%lld/%lld\r\n"
						  "Accept-Ranges: bytes\r\n"
						  "Access-Control-Allow-Origin: *\r\n"
						  "transferMode.dlna.org: Streaming\r\n"
						  "Connection: close\r\n\r\n",
						  mime, clen, start, end, total);
		} else {
			hl = snprintf(hdr, sizeof(hdr),
						  "HTTP/1.1 200 OK\r\n"
						  "Content-Type: %s\r\n"
						  "Content-Length: %lld\r\n"
						  "Accept-Ranges: bytes\r\n"
						  "Access-Control-Allow-Origin: *\r\n"
						  "transferMode.dlna.org: Streaming\r\n"
						  "Connection: close\r\n\r\n",
						  mime, clen);
		}

		if (send_all_fd(fd, hdr, (size_t)hl) && !is_head) {
			if (fseeko(f, (off_t)start, SEEK_SET) == 0) {
				uint8_t *buf = malloc(HTTP_BUF_SIZE);
				if (buf) {
					long long left = clen;
					while (left > 0) {
						size_t want = left > HTTP_BUF_SIZE ? HTTP_BUF_SIZE : (size_t)left;
						size_t got = fread(buf, 1, want, f);
						if (got == 0) {
							break;
						}
						if (!send_all_fd(fd, buf, got)) {
							break;
						}
						left -= (long long)got;
					}
					free(buf);
				}
			}
		}
		fclose(f);
		goto done;
	}

	{
		const char *resp = "HTTP/1.1 404 Not Found\r\nConnection: close\r\nContent-Length: 0\r\n\r\n";
		send_all_fd(fd, resp, strlen(resp));
	}

done:
	close(fd);
	pthread_mutex_lock(&http_lock);
	if (http_active_clients > 0) {
		http_active_clients--;
	}
	pthread_mutex_unlock(&http_lock);
	return NULL;
}

static void *http_accept_main(void *arg) {
	(void)arg;
	thread_be_background("tvcast-http");
	for (;;) {
		int lfd;
		pthread_mutex_lock(&http_lock);
		lfd = http_listen_fd;
		bool run = http_running;
		pthread_mutex_unlock(&http_lock);
		if (!run || lfd < 0) {
			break;
		}
		struct sockaddr_in peer;
		socklen_t plen = sizeof(peer);
		int cfd = accept(lfd, (struct sockaddr *)&peer, &plen);
		if (cfd < 0) {
			if (errno == EINTR) {
				continue;
			}
			break;
		}
		pthread_mutex_lock(&http_lock);
		if (!http_running || http_active_clients >= HTTP_MAX_CLIENTS) {
			pthread_mutex_unlock(&http_lock);
			close(cfd);
			continue;
		}
		http_active_clients++;
		pthread_mutex_unlock(&http_lock);

		pthread_t t;
		if (pthread_create(&t, NULL, http_client_main, (void *)(intptr_t)cfd) == 0) {
			pthread_detach(t);
		} else {
			close(cfd);
			pthread_mutex_lock(&http_lock);
			http_active_clients--;
			pthread_mutex_unlock(&http_lock);
		}
	}
	return NULL;
}

static bool http_server_start(void) {
	pthread_mutex_lock(&http_lock);
	if (http_running) {
		pthread_mutex_unlock(&http_lock);
		return true;
	}
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) {
		pthread_mutex_unlock(&http_lock);
		return false;
	}
	int one = 1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_ANY);
	addr.sin_port = 0; // ephemeral port: zero conflict with wifitransfer or dmrd
	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(fd, 8) != 0) {
		close(fd);
		pthread_mutex_unlock(&http_lock);
		return false;
	}
	socklen_t alen = sizeof(addr);
	if (getsockname(fd, (struct sockaddr *)&addr, &alen) != 0) {
		close(fd);
		pthread_mutex_unlock(&http_lock);
		return false;
	}
	http_listen_fd = fd;
	http_port = ntohs(addr.sin_port);
	http_running = true;
	if (pthread_create(&http_thread, NULL, http_accept_main, NULL) != 0) {
		http_running = false;
		close(http_listen_fd);
		http_listen_fd = -1;
		http_port = 0;
		pthread_mutex_unlock(&http_lock);
		return false;
	}
	pthread_mutex_unlock(&http_lock);
	fprintf(stderr, "tvcast: HTTP media server on port %u\n", (unsigned)http_port);
	return true;
}

static void http_server_stop(void) {
	pthread_mutex_lock(&http_lock);
	if (!http_running) {
		pthread_mutex_unlock(&http_lock);
		return;
	}
	http_running = false;
	int fd = http_listen_fd;
	http_listen_fd = -1;
	http_port = 0;
	served_path[0] = '\0';
	pthread_mutex_unlock(&http_lock);

	if (fd >= 0) {
		shutdown(fd, SHUT_RDWR);
		close(fd);
	}
	pthread_join(http_thread, NULL);
}

static uint32_t http_set_media(const char *path) {
	pthread_mutex_lock(&http_lock);
	snprintf(served_path, sizeof(served_path), "%s", path ? path : "");
	media_token++;
	if (media_token == 0) {
		media_token = 1;
	}
	uint32_t tok = media_token;
	pthread_mutex_unlock(&http_lock);
	return tok;
}

// ---------------------------------------------------------------------------
// Discovery: Google Cast (mDNS) + UPnP/DLNA MediaRenderer (SSDP)
// ---------------------------------------------------------------------------

static void devices_add(const tvcast_device_t *dev) {
	if (!dev->name[0] || !dev->ip[0]) {
		return;
	}
	pthread_mutex_lock(&state_lock);
	for (int i = 0; i < found_count; i++) {
		if (found_devices[i].proto == dev->proto &&
			((dev->id[0] && strcmp(found_devices[i].id, dev->id) == 0) ||
			 (strcmp(found_devices[i].ip, dev->ip) == 0 && found_devices[i].port == dev->port))) {
			found_devices[i] = *dev;
			found_serial++;
			pthread_mutex_unlock(&state_lock);
			return;
		}
	}
	if (found_count < TVCAST_MAX_DEVICES) {
		found_devices[found_count++] = *dev;
		found_serial++;
	}
	pthread_mutex_unlock(&state_lock);
}

// --- mDNS decoder for _googlecast._tcp.local and _airplay._tcp.local ---

static int dns_read_name(const uint8_t *pkt, size_t len, size_t off, char *out, size_t out_size) {
	size_t cur = off;
	size_t w = 0;
	int end_off = -1;
	int hops = 0;
	while (cur < len && hops < 16) {
		uint8_t b = pkt[cur];
		if (b == 0) {
			if (end_off < 0) {
				end_off = (int)(cur + 1);
			}
			break;
		}
		if ((b & 0xC0) == 0xC0) {
			if (cur + 1 >= len) {
				return -1;
			}
			if (end_off < 0) {
				end_off = (int)(cur + 2);
			}
			cur = ((size_t)(b & 0x3F) << 8) | pkt[cur + 1];
			hops++;
			continue;
		}
		cur++;
		if (cur + b > len) {
			return -1;
		}
		if (w > 0 && w + 1 < out_size) {
			out[w++] = '.';
		}
		size_t copy = b;
		if (w + copy >= out_size) {
			copy = out_size > w + 1 ? out_size - 1 - w : 0;
		}
		if (copy > 0) {
			memcpy(out + w, pkt + cur, copy);
			w += copy;
		}
		cur += b;
	}
	if (out_size > 0) {
		out[w] = '\0';
	}
	return end_off;
}

typedef struct {
	tvcast_proto_t proto;
	char instance[160];
	char host[160];
	char name[TVCAST_NAME_MAX];
	char model[64];
	char id[96];
	char ip[40];
	uint16_t port;
	uint32_t ap_flags;
	bool ap_needs_hap;
} mdns_cast_t;

#define MDNS_MAX_PENDING 32
typedef struct {
	mdns_cast_t items[MDNS_MAX_PENDING];
	int count;
	char host_names[MDNS_MAX_PENDING][160];
	char host_ips[MDNS_MAX_PENDING][40];
	int host_count;
} mdns_bag_t;

static mdns_cast_t *mdns_find_or_add(mdns_bag_t *bag, const char *instance, tvcast_proto_t proto) {
	for (int i = 0; i < bag->count; i++) {
		if (bag->items[i].proto == proto && strcasecmp(bag->items[i].instance, instance) == 0) {
			return &bag->items[i];
		}
	}
	if (bag->count >= MDNS_MAX_PENDING) {
		return NULL;
	}
	mdns_cast_t *c = &bag->items[bag->count++];
	memset(c, 0, sizeof(*c));
	c->proto = proto;
	snprintf(c->instance, sizeof(c->instance), "%.*s", (int)sizeof(c->instance) - 1, instance);
	c->port = (proto == TVCAST_PROTO_AIRPLAY) ? 7000 : 8009;
	return c;
}

static bool mdns_service_proto(const char *name, tvcast_proto_t *out) {
	if (strcasestr(name, "_googlecast._tcp") != NULL) {
		*out = TVCAST_PROTO_CAST;
		return true;
	}
	if (strcasestr(name, "_airplay._tcp") != NULL) {
		*out = TVCAST_PROTO_AIRPLAY;
		return true;
	}
	return false;
}

static void mdns_note_host_ip(mdns_bag_t *bag, const char *host, const char *ip) {
	for (int i = 0; i < bag->host_count; i++) {
		if (strcasecmp(bag->host_names[i], host) == 0) {
			snprintf(bag->host_ips[i], sizeof(bag->host_ips[i]), "%s", ip);
			return;
		}
	}
	if (bag->host_count < MDNS_MAX_PENDING) {
		snprintf(bag->host_names[bag->host_count], sizeof(bag->host_names[0]), "%.*s",
				 (int)sizeof(bag->host_names[0]) - 1, host);
		snprintf(bag->host_ips[bag->host_count], sizeof(bag->host_ips[0]), "%s", ip);
		bag->host_count++;
	}
}

static void mdns_parse_pkt(const uint8_t *pkt, size_t len, mdns_bag_t *bag) {
	if (len < 12) {
		return;
	}
	uint16_t qdcount = (uint16_t)((pkt[4] << 8) | pkt[5]);
	uint16_t ancount = (uint16_t)((pkt[6] << 8) | pkt[7]);
	uint16_t nscount = (uint16_t)((pkt[8] << 8) | pkt[9]);
	uint16_t arcount = (uint16_t)((pkt[10] << 8) | pkt[11]);

	size_t off = 12;
	char name[256];
	for (uint16_t q = 0; q < qdcount; q++) {
		int next = dns_read_name(pkt, len, off, name, sizeof(name));
		if (next < 0 || (size_t)next + 4 > len) {
			return;
		}
		off = (size_t)next + 4;
	}

	uint32_t total_rr = (uint32_t)ancount + nscount + arcount;
	for (uint32_t r = 0; r < total_rr && off < len; r++) {
		int next = dns_read_name(pkt, len, off, name, sizeof(name));
		if (next < 0 || (size_t)next + 10 > len) {
			break;
		}
		off = (size_t)next;
		uint16_t rtype = (uint16_t)((pkt[off] << 8) | pkt[off + 1]);
		uint16_t rdlen = (uint16_t)((pkt[off + 8] << 8) | pkt[off + 9]);
		off += 10;
		if (off + rdlen > len) {
			break;
		}

		tvcast_proto_t proto = TVCAST_PROTO_CAST;
		if (rtype == 12 && mdns_service_proto(name, &proto)) { // PTR
			char inst[160];
			if (dns_read_name(pkt, len, off, inst, sizeof(inst)) > 0 && inst[0]) {
				mdns_find_or_add(bag, inst, proto);
			}
		} else if (rtype == 33 && mdns_service_proto(name, &proto) && rdlen >= 6) { // SRV
			uint16_t port = (uint16_t)((pkt[off + 4] << 8) | pkt[off + 5]);
			char target[160];
			if (dns_read_name(pkt, len, off + 6, target, sizeof(target)) > 0) {
				mdns_cast_t *c = mdns_find_or_add(bag, name, proto);
				if (c) {
					c->port = port ? port : (proto == TVCAST_PROTO_AIRPLAY ? 7000 : 8009);
					snprintf(c->host, sizeof(c->host), "%s", target);
				}
			}
		} else if (rtype == 16 && mdns_service_proto(name, &proto)) { // TXT
			mdns_cast_t *c = mdns_find_or_add(bag, name, proto);
			if (c) {
				size_t p = off;
				size_t end = off + rdlen;
				while (p < end) {
					uint8_t slen = pkt[p++];
					if (p + slen > end) {
						break;
					}
					char kv[256];
					size_t cp = slen < sizeof(kv) - 1 ? slen : sizeof(kv) - 1;
					memcpy(kv, pkt + p, cp);
					kv[cp] = '\0';
					if (proto == TVCAST_PROTO_CAST) {
						if (strncmp(kv, "fn=", 3) == 0 && kv[3]) {
							snprintf(c->name, sizeof(c->name), "%.*s", (int)sizeof(c->name) - 1, kv + 3);
						} else if (strncmp(kv, "id=", 3) == 0 && kv[3]) {
							snprintf(c->id, sizeof(c->id), "%.*s", (int)sizeof(c->id) - 1, kv + 3);
						} else if (strncmp(kv, "md=", 3) == 0 && kv[3]) {
							snprintf(c->model, sizeof(c->model), "%.*s", (int)sizeof(c->model) - 1, kv + 3);
						}
					} else if (proto == TVCAST_PROTO_AIRPLAY) {
						if (strncmp(kv, "deviceid=", 9) == 0 && kv[9]) {
							snprintf(c->id, sizeof(c->id), "%.*s", (int)sizeof(c->id) - 1, kv + 9);
						} else if (strncmp(kv, "model=", 6) == 0 && kv[6]) {
							snprintf(c->model, sizeof(c->model), "%.*s", (int)sizeof(c->model) - 1, kv + 6);
						} else if (strncmp(kv, "pk=", 3) == 0 && kv[3]) {
							c->ap_needs_hap = true;
						} else if (strncmp(kv, "flags=", 6) == 0 && kv[6]) {
							c->ap_flags = (uint32_t)strtoul(kv + 6, NULL, 0);
						} else if (strncmp(kv, "features=", 9) == 0 && kv[9]) {
							const char *comma = strchr(kv + 9, ',');
							if (comma && comma[1]) {
								uint32_t hi = (uint32_t)strtoul(comma + 1, NULL, 0);
								// Bits 38 (0x40), 46 (0x4000), 48 (0x10000), 51 (0x80000): HAP/CoreUtils pairing
								if ((hi & 0x94040u) != 0) {
									c->ap_needs_hap = true;
								}
							}
						}
					}
					p += slen;
				}
			}
		} else if (rtype == 1 && rdlen == 4) { // A
			char ip[40];
			snprintf(ip, sizeof(ip), "%u.%u.%u.%u", pkt[off], pkt[off + 1], pkt[off + 2], pkt[off + 3]);
			mdns_note_host_ip(bag, name, ip);
		}
		off += rdlen;
	}
}

static void mdns_emit_bag(mdns_bag_t *bag, const char *my_ip) {
	for (int i = 0; i < bag->count; i++) {
		mdns_cast_t *c = &bag->items[i];
		if (!c->ip[0] && c->host[0]) {
			for (int h = 0; h < bag->host_count; h++) {
				if (strcasecmp(bag->host_names[h], c->host) == 0) {
					snprintf(c->ip, sizeof(c->ip), "%s", bag->host_ips[h]);
					break;
				}
			}
		}
		if (!c->ip[0] || (my_ip[0] && strcmp(c->ip, my_ip) == 0)) {
			continue;
		}
		tvcast_device_t dev;
		memset(&dev, 0, sizeof(dev));
		dev.proto = c->proto;
		snprintf(dev.ip, sizeof(dev.ip), "%s", c->ip);
		dev.port = c->port ? c->port : (c->proto == TVCAST_PROTO_AIRPLAY ? 7000 : 8009);
		dev.ap_flags = c->ap_flags;
		dev.ap_needs_hap = c->ap_needs_hap;

		const char *prefix = (c->proto == TVCAST_PROTO_AIRPLAY) ? "airplay" : "cast";
		if (c->id[0]) {
			snprintf(dev.id, sizeof(dev.id), "%s:%.84s", prefix, c->id);
		} else {
			snprintf(dev.id, sizeof(dev.id), "%s:%s:%u", prefix, dev.ip, (unsigned)dev.port);
		}

		if (c->name[0]) {
			snprintf(dev.name, sizeof(dev.name), "%s", c->name);
		} else {
			// For AirPlay, the friendly TV name is the mDNS instance label before "._airplay._tcp".
			const char *svc = strcasestr(c->instance, "._airplay._tcp");
			if (!svc) {
				svc = strcasestr(c->instance, "._googlecast._tcp");
			}
			if (!svc) {
				svc = strchr(c->instance, '.');
			}
			size_t n = svc ? (size_t)(svc - c->instance) : strlen(c->instance);
			if (n == 0 && c->model[0]) {
				snprintf(dev.name, sizeof(dev.name), "%s", c->model);
			} else {
				if (n >= sizeof(dev.name)) {
					n = sizeof(dev.name) - 1;
				}
				memcpy(dev.name, c->instance, n);
				dev.name[n] = '\0';
			}
		}
		devices_add(&dev);
	}
}

static void mdns_send_query(int fd) {
	// DNS-SD PTR query for "_googlecast._tcp.local", QTYPE=PTR(12), QCLASS=IN(1)|QU(0x8000)
	static const uint8_t Q_CAST[] = {
		0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		11,   '_',  'g',  'o',  'o',  'g',  'l',  'e',  'c',  'a',  's',  't',
		4,    '_',  't',  'c',  'p',
		5,    'l',  'o',  'c',  'a',  'l',
		0,
		0x00, 0x0C, // PTR
		0x80, 0x01, // QU unicast-response + IN
	};
	// DNS-SD PTR query for "_airplay._tcp.local", QTYPE=PTR(12), QCLASS=IN(1)|QU(0x8000)
	static const uint8_t Q_AIRPLAY[] = {
		0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		8,    '_',  'a',  'i',  'r',  'p',  'l',  'a',  'y',
		4,    '_',  't',  'c',  'p',
		5,    'l',  'o',  'c',  'a',  'l',
		0,
		0x00, 0x0C, // PTR
		0x80, 0x01, // QU unicast-response + IN
	};
	struct sockaddr_in dst;
	memset(&dst, 0, sizeof(dst));
	dst.sin_family = AF_INET;
	dst.sin_port = htons(5353);
	inet_pton(AF_INET, "224.0.0.251", &dst.sin_addr);
	sendto(fd, Q_CAST, sizeof(Q_CAST), 0, (struct sockaddr *)&dst, sizeof(dst));
	sendto(fd, Q_AIRPLAY, sizeof(Q_AIRPLAY), 0, (struct sockaddr *)&dst, sizeof(dst));
}

// --- SSDP & UPnP description XML parser for MediaRenderer:1 ---

static bool xml_tag_value(const char *xml, const char *end, const char *tag, char *out, size_t size) {
	char open[64], close[64];
	snprintf(open, sizeof(open), "<%s", tag);
	snprintf(close, sizeof(close), "</%s>", tag);
	const char *p = xml;
	while (p && p < end) {
		const char *s = strcasestr(p, open);
		if (!s || s >= end) {
			return false;
		}
		const char *gt = strchr(s, '>');
		if (!gt || gt >= end) {
			return false;
		}
		const char *e = strcasestr(gt + 1, close);
		if (!e || e > end) {
			return false;
		}
		size_t n = (size_t)(e - (gt + 1));
		if (n >= size) {
			n = size - 1;
		}
		memcpy(out, gt + 1, n);
		out[n] = '\0';
		// Trim whitespace.
		char *a = out;
		while (*a && isspace((unsigned char)*a)) {
			a++;
		}
		if (a != out) {
			memmove(out, a, strlen(a) + 1);
		}
		size_t l = strlen(out);
		while (l > 0 && isspace((unsigned char)out[l - 1])) {
			out[--l] = '\0';
		}
		return out[0] != '\0';
	}
	return false;
}

static void resolve_url(const char *base, const char *rel, char *out, size_t size) {
	if (!rel || !rel[0]) {
		out[0] = '\0';
		return;
	}
	if (strncasecmp(rel, "http://", 7) == 0 || strncasecmp(rel, "https://", 8) == 0) {
		snprintf(out, size, "%s", rel);
		return;
	}
	const char *scheme = strstr(base, "://");
	if (!scheme) {
		out[0] = '\0';
		return;
	}
	const char *host_end = strchr(scheme + 3, '/');
	size_t origin_len = host_end ? (size_t)(host_end - base) : strlen(base);
	if (rel[0] == '/') {
		snprintf(out, size, "%.*s%s", (int)origin_len, base, rel);
	} else {
		const char *last_slash = strrchr(base, '/');
		if (last_slash && last_slash > scheme + 2) {
			snprintf(out, size, "%.*s%s", (int)(last_slash - base + 1), base, rel);
		} else {
			snprintf(out, size, "%.*s/%s", (int)origin_len, base, rel);
		}
	}
}

static void url_extract_host_port(const char *url, char *ip, size_t ip_size, uint16_t *port) {
	ip[0] = '\0';
	*port = 80;
	const char *p = strstr(url, "://");
	if (!p) {
		return;
	}
	p += 3;
	const char *slash = strchr(p, '/');
	const char *colon = strchr(p, ':');
	if (colon && (!slash || colon < slash)) {
		size_t n = (size_t)(colon - p);
		if (n >= ip_size) {
			n = ip_size - 1;
		}
		memcpy(ip, p, n);
		ip[n] = '\0';
		int v = atoi(colon + 1);
		if (v > 0 && v <= 65535) {
			*port = (uint16_t)v;
		}
	} else {
		size_t n = slash ? (size_t)(slash - p) : strlen(p);
		if (n >= ip_size) {
			n = ip_size - 1;
		}
		memcpy(ip, p, n);
		ip[n] = '\0';
	}
}

static void ssdp_inspect_location(const char *loc, const char *my_ip) {
	char host[64];
	uint16_t port = 80;
	url_extract_host_port(loc, host, sizeof(host), &port);
	if (!host[0] || (my_ip[0] && strcmp(host, my_ip) == 0)) {
		return; // ignore our own HiBy dmrd receiver!
	}

	char *xml = NULL;
	size_t xlen = 0;
	if (!http_get(loc, &xml, &xlen, 65536, 2) || !xml) {
		return;
	}

	const char *end = xml + xlen;
	tvcast_device_t dev;
	memset(&dev, 0, sizeof(dev));
	dev.proto = TVCAST_PROTO_DLNA;
	snprintf(dev.ip, sizeof(dev.ip), "%.*s", (int)sizeof(dev.ip) - 1, host);
	dev.port = port;

	if (!xml_tag_value(xml, end, "friendlyName", dev.name, sizeof(dev.name))) {
		snprintf(dev.name, sizeof(dev.name), "%s", host);
	}
	char udn[96] = "";
	if (xml_tag_value(xml, end, "UDN", udn, sizeof(udn))) {
		snprintf(dev.id, sizeof(dev.id), "dlna:%.88s", udn);
	} else {
		snprintf(dev.id, sizeof(dev.id), "dlna:%.60s:%u", host, (unsigned)port);
	}

	// Scan <service>...</service> blocks for AVTransport and RenderingControl.
	const char *p = xml;
	while ((p = strcasestr(p, "<service>")) != NULL && p < end) {
		const char *se = strcasestr(p, "</service>");
		if (!se || se > end) {
			break;
		}
		char stype[160] = "", curl[256] = "";
		if (xml_tag_value(p, se, "serviceType", stype, sizeof(stype)) &&
			xml_tag_value(p, se, "controlURL", curl, sizeof(curl))) {
			if (strcasestr(stype, "AVTransport") && !dev.control_url[0]) {
				resolve_url(loc, curl, dev.control_url, sizeof(dev.control_url));
			} else if (strcasestr(stype, "RenderingControl") && !dev.rc_url[0]) {
				resolve_url(loc, curl, dev.rc_url, sizeof(dev.rc_url));
			}
		}
		p = se + 10;
	}
	free(xml);

	if (dev.control_url[0]) {
		devices_add(&dev);
	}
}

static void ssdp_send_search(int fd) {
	static const char REQ[] =
		"M-SEARCH * HTTP/1.1\r\n"
		"HOST: 239.255.255.250:1900\r\n"
		"MAN: \"ssdp:discover\"\r\n"
		"MX: 2\r\n"
		"ST: urn:schemas-upnp-org:device:MediaRenderer:1\r\n\r\n";
	struct sockaddr_in dst;
	memset(&dst, 0, sizeof(dst));
	dst.sin_family = AF_INET;
	dst.sin_port = htons(1900);
	inet_pton(AF_INET, "239.255.255.250", &dst.sin_addr);
	sendto(fd, REQ, sizeof(REQ) - 1, 0, (struct sockaddr *)&dst, sizeof(dst));
}

static void *scan_main(void *arg) {
	(void)arg;
	thread_be_background("tvcast-scan");

	char my_ip[40] = "";
	local_ipv4(my_ip, sizeof(my_ip));

	int mfd = socket(AF_INET, SOCK_DGRAM, 0);
	int sfd = socket(AF_INET, SOCK_DGRAM, 0);
	unsigned char ttl = 1;
	if (mfd >= 0) {
		setsockopt(mfd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));
		if (my_ip[0]) {
			struct in_addr iface;
			if (inet_pton(AF_INET, my_ip, &iface) == 1) {
				setsockopt(mfd, IPPROTO_IP, IP_MULTICAST_IF, &iface, sizeof(iface));
			}
		}
		mdns_send_query(mfd);
	}
	if (sfd >= 0) {
		setsockopt(sfd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));
		if (my_ip[0]) {
			struct in_addr iface;
			if (inet_pton(AF_INET, my_ip, &iface) == 1) {
				setsockopt(sfd, IPPROTO_IP, IP_MULTICAST_IF, &iface, sizeof(iface));
			}
		}
		ssdp_send_search(sfd);
	}

	mdns_bag_t *bag = calloc(1, sizeof(*bag));
	char locs[16][TVCAST_URL_MAX];
	int loc_n = 0;

	int64_t t0 = now_ms();
	bool resent = false;
	uint8_t buf[2048];

	while (now_ms() - t0 < SCAN_DURATION_MS) {
		if (!resent && now_ms() - t0 >= 800) {
			resent = true;
			if (mfd >= 0) {
				mdns_send_query(mfd);
			}
			if (sfd >= 0) {
				ssdp_send_search(sfd);
			}
		}

		struct pollfd pfds[2];
		int nfds = 0;
		int mi = -1, si = -1;
		if (mfd >= 0) {
			mi = nfds;
			pfds[nfds++] = (struct pollfd){.fd = mfd, .events = POLLIN};
		}
		if (sfd >= 0) {
			si = nfds;
			pfds[nfds++] = (struct pollfd){.fd = sfd, .events = POLLIN};
		}
		if (nfds == 0) {
			break;
		}
		int pr = poll(pfds, (nfds_t)nfds, 180);
		if (pr <= 0) {
			continue;
		}

		if (mi >= 0 && (pfds[mi].revents & POLLIN) && bag) {
			ssize_t n = recvfrom(mfd, buf, sizeof(buf), 0, NULL, NULL);
			if (n > 12) {
				mdns_parse_pkt(buf, (size_t)n, bag);
				mdns_emit_bag(bag, my_ip);
			}
		}
		if (si >= 0 && (pfds[si].revents & POLLIN)) {
			ssize_t n = recvfrom(sfd, buf, sizeof(buf) - 1, 0, NULL, NULL);
			if (n > 0) {
				buf[n] = '\0';
				const char *lh = strcasestr((const char *)buf, "\r\nLOCATION:");
				if (!lh) {
					lh = strcasestr((const char *)buf, "\nLOCATION:");
				}
				if (lh) {
					lh = strchr(lh, ':') + 1;
					while (*lh == ' ' || *lh == '\t') {
						lh++;
					}
					const char *eol = strpbrk(lh, "\r\n");
					size_t ll = eol ? (size_t)(eol - lh) : strlen(lh);
					if (ll > 7 && ll < TVCAST_URL_MAX) {
						char url[TVCAST_URL_MAX];
						memcpy(url, lh, ll);
						url[ll] = '\0';
						bool dup = false;
						for (int k = 0; k < loc_n && !dup; k++) {
							dup = strcmp(locs[k], url) == 0;
						}
						if (!dup && loc_n < 16) {
							snprintf(locs[loc_n++], TVCAST_URL_MAX, "%s", url);
						}
					}
				}
			}
		}
	}

	if (mfd >= 0) {
		close(mfd);
	}
	if (sfd >= 0) {
		close(sfd);
	}
	if (bag) {
		mdns_emit_bag(bag, my_ip);
		free(bag);
	}

	// Fetch UPnP description XMLs for discovered MediaRenderers.
	for (int i = 0; i < loc_n; i++) {
		ssdp_inspect_location(locs[i], my_ip);
	}

	pthread_mutex_lock(&state_lock);
	scanning = false;
	found_serial++;
	pthread_mutex_unlock(&state_lock);
	return NULL;
}

void tvcast_scan_start(void) {
	pthread_mutex_lock(&state_lock);
	if (scanning) {
		pthread_mutex_unlock(&state_lock);
		return;
	}
	// Keep the currently connected TV in the list while refreshing the rest.
	if (sess_state != TVCAST_STATE_IDLE && active_dev.ip[0]) {
		found_devices[0] = active_dev;
		found_count = 1;
	} else {
		found_count = 0;
	}
	scanning = true;
	found_serial++;
	pthread_mutex_unlock(&state_lock);

	pthread_t t;
	if (pthread_create(&t, NULL, scan_main, NULL) == 0) {
		pthread_detach(t);
	} else {
		pthread_mutex_lock(&state_lock);
		scanning = false;
		pthread_mutex_unlock(&state_lock);
	}
}

bool tvcast_scan_running(void) {
	pthread_mutex_lock(&state_lock);
	bool r = scanning;
	pthread_mutex_unlock(&state_lock);
	return r;
}

uint32_t tvcast_devices_serial(void) {
	pthread_mutex_lock(&state_lock);
	uint32_t s = found_serial;
	pthread_mutex_unlock(&state_lock);
	return s;
}

int tvcast_get_devices(tvcast_device_t *out, int max) {
	if (!out || max <= 0) {
		return 0;
	}
	pthread_mutex_lock(&state_lock);
	int n = found_count < max ? found_count : max;
	if (n > 0) {
		memcpy(out, found_devices, sizeof(*out) * (size_t)n);
	}
	pthread_mutex_unlock(&state_lock);
	return n;
}

// ---------------------------------------------------------------------------
// Google Cast V2 minimal Protobuf framing
// ---------------------------------------------------------------------------

static size_t pb_put_varint(uint8_t *dst, uint64_t v) {
	size_t n = 0;
	do {
		uint8_t b = (uint8_t)(v & 0x7F);
		v >>= 7;
		if (v) {
			b |= 0x80;
		}
		dst[n++] = b;
	} while (v);
	return n;
}

static size_t pb_put_str(uint8_t *dst, size_t cap, uint8_t tag, const char *s) {
	size_t slen = strlen(s);
	uint8_t vbuf[10];
	size_t vn = pb_put_varint(vbuf, slen);
	if (1 + vn + slen > cap) {
		return 0;
	}
	dst[0] = tag;
	memcpy(dst + 1, vbuf, vn);
	memcpy(dst + 1 + vn, s, slen);
	return 1 + vn + slen;
}

static bool pb_get_varint(const uint8_t *src, size_t len, size_t *off, uint64_t *out) {
	uint64_t v = 0;
	int shift = 0;
	while (*off < len && shift < 64) {
		uint8_t b = src[(*off)++];
		v |= (uint64_t)(b & 0x7F) << shift;
		if ((b & 0x80) == 0) {
			*out = v;
			return true;
		}
		shift += 7;
	}
	return false;
}

static bool tls_write_all(tls_conn_t *c, const void *data, size_t len) {
	const uint8_t *p = (const uint8_t *)data;
	while (len > 0) {
		int chunk = len > 16384 ? 16384 : (int)len;
		int n = tls_write(c, p, chunk);
		if (n <= 0) {
			return false;
		}
		p += n;
		len -= (size_t)n;
	}
	return true;
}

static bool tls_read_exact(tls_conn_t *c, uint8_t *dst, size_t len) {
	size_t got = 0;
	while (got < len) {
		int n = tls_read(c, dst + got, (int)(len - got));
		if (n <= 0) {
			return false;
		}
		got += (size_t)n;
	}
	return true;
}

static bool cast_send(tls_conn_t *c, const char *dest, const char *ns, const char *json) {
	size_t need = 64 + strlen(dest) + strlen(ns) + strlen(json);
	uint8_t *buf = malloc(need + 4);
	if (!buf) {
		return false;
	}
	size_t w = 4; // reserve 4-byte big-endian length header
	buf[w++] = 0x08;
	buf[w++] = 0x00; // protocol_version = CASTV2_1_0 (0)
	w += pb_put_str(buf + w, need + 4 - w, 0x12, "sender-0");
	w += pb_put_str(buf + w, need + 4 - w, 0x1A, dest);
	w += pb_put_str(buf + w, need + 4 - w, 0x22, ns);
	buf[w++] = 0x28;
	buf[w++] = 0x00; // payload_type = STRING (0)
	w += pb_put_str(buf + w, need + 4 - w, 0x32, json);

	uint32_t plen = (uint32_t)(w - 4);
	buf[0] = (uint8_t)((plen >> 24) & 0xFF);
	buf[1] = (uint8_t)((plen >> 16) & 0xFF);
	buf[2] = (uint8_t)((plen >> 8) & 0xFF);
	buf[3] = (uint8_t)(plen & 0xFF);

	bool ok = tls_write_all(c, buf, w);
	free(buf);
	return ok;
}

typedef struct {
	char src[96];
	char ns[96];
	char *payload; // malloc'd NUL-terminated UTF-8 JSON
} cast_msg_t;

static bool cast_recv(tls_conn_t *c, cast_msg_t *out) {
	memset(out, 0, sizeof(*out));
	uint8_t hdr[4];
	if (!tls_read_exact(c, hdr, 4)) {
		return false;
	}
	uint32_t plen = ((uint32_t)hdr[0] << 24) | ((uint32_t)hdr[1] << 16) | ((uint32_t)hdr[2] << 8) | hdr[3];
	if (plen == 0 || plen > 256 * 1024) {
		return false;
	}
	uint8_t *buf = malloc(plen);
	if (!buf) {
		return false;
	}
	if (!tls_read_exact(c, buf, plen)) {
		free(buf);
		return false;
	}

	size_t off = 0;
	while (off < plen) {
		uint64_t tag = 0;
		if (!pb_get_varint(buf, plen, &off, &tag)) {
			break;
		}
		uint32_t field = (uint32_t)(tag >> 3);
		uint32_t wire = (uint32_t)(tag & 7);
		if (wire == 0) {
			uint64_t dummy = 0;
			if (!pb_get_varint(buf, plen, &off, &dummy)) {
				break;
			}
		} else if (wire == 2) {
			uint64_t slen = 0;
			if (!pb_get_varint(buf, plen, &off, &slen) || off + slen > plen) {
				break;
			}
			if (field == 2) {
				size_t cp = slen < sizeof(out->src) - 1 ? (size_t)slen : sizeof(out->src) - 1;
				memcpy(out->src, buf + off, cp);
				out->src[cp] = '\0';
			} else if (field == 4) {
				size_t cp = slen < sizeof(out->ns) - 1 ? (size_t)slen : sizeof(out->ns) - 1;
				memcpy(out->ns, buf + off, cp);
				out->ns[cp] = '\0';
			} else if (field == 6) {
				free(out->payload);
				out->payload = malloc((size_t)slen + 1);
				if (out->payload) {
					memcpy(out->payload, buf + off, (size_t)slen);
					out->payload[slen] = '\0';
				}
			}
			off += (size_t)slen;
		} else if (wire == 5 && off + 4 <= plen) {
			off += 4;
		} else if (wire == 1 && off + 8 <= plen) {
			off += 8;
		} else {
			break;
		}
	}
	free(buf);
	return true;
}

// ---------------------------------------------------------------------------
// UPnP / DLNA SOAP helper
// ---------------------------------------------------------------------------

static bool dlna_soap(const char *url, const char *service, const char *action, const char *inner_xml, char **resp_out) {
	if (!url || !url[0]) {
		return false;
	}
	char soap_hdr[256];
	snprintf(soap_hdr, sizeof(soap_hdr), "SOAPACTION: \"%s#%s\"\r\n", service, action);

	size_t body_cap = 512 + strlen(service) + strlen(action) * 2 + strlen(inner_xml);
	char *body = malloc(body_cap);
	if (!body) {
		return false;
	}
	snprintf(body, body_cap,
			 "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
			 "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
			 "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
			 "<s:Body><u:%s xmlns:u=\"%s\">%s</u:%s></s:Body></s:Envelope>",
			 action, service, inner_xml, action);

	http_req_t req;
	memset(&req, 0, sizeof(req));
	req.method = "POST";
	req.extra_headers = soap_hdr;
	req.body = body;
	req.content_type = "text/xml; charset=\"utf-8\"";
	req.allow_empty_body = true;

	char *resp = NULL;
	size_t rlen = 0;
	int status = 0;
	bool ok = http_request(url, &req, &resp, &rlen, 32768, 4, &status);
	free(body);
	if (!ok || status < 200 || status >= 300) {
		free(resp);
		return false;
	}
	if (resp_out) {
		*resp_out = resp;
	} else {
		free(resp);
	}
	return true;
}

// ---------------------------------------------------------------------------
// Session worker (drives either Google Cast or UPnP/DLNA)
// ---------------------------------------------------------------------------

typedef struct {
	bool do_disconnect;
	bool do_load;
	char load_path[512];
	song_metadata_t load_meta;
	double load_pos;
	bool load_paused;
	bool do_play;
	bool do_pause;
	bool do_stop;
	bool do_seek;
	double seek_pos;
	bool do_vol;
	int vol_val;
} pending_cmds_t;

static void take_pending_cmds(pending_cmds_t *out) {
	memset(out, 0, sizeof(*out));
	pthread_mutex_lock(&state_lock);
	out->do_disconnect = cmd_disconnect;
	out->do_load = cmd_load;
	if (cmd_load) {
		snprintf(out->load_path, sizeof(out->load_path), "%s", cmd_load_path);
		out->load_meta = cmd_load_meta;
		out->load_pos = cmd_load_pos;
		out->load_paused = cmd_load_paused;
		cmd_load = false;
	}
	out->do_play = cmd_play;
	cmd_play = false;
	out->do_pause = cmd_pause;
	cmd_pause = false;
	out->do_stop = cmd_stop;
	cmd_stop = false;
	out->do_seek = cmd_seek;
	out->seek_pos = cmd_seek_pos;
	cmd_seek = false;
	out->do_vol = cmd_volume;
	out->vol_val = cmd_volume_val;
	cmd_volume = false;
	pthread_mutex_unlock(&state_lock);
}

static void run_cast_session(const tvcast_device_t *dev) {
	int fd = tcp_connect_timeout(dev->ip, dev->port ? dev->port : 8009, 5000);
	if (fd < 0) {
		pthread_mutex_lock(&state_lock);
		snprintf(sess_error, sizeof(sess_error), "%s", tr("connection_failed"));
		pthread_mutex_unlock(&state_lock);
		return;
	}
	char err[160] = "";
	tls_conn_t *tls = tls_client_insecure(fd, err, sizeof(err));
	if (!tls) {
		close(fd);
		pthread_mutex_lock(&state_lock);
		snprintf(sess_error, sizeof(sess_error), "%s", err[0] ? err : tr("connection_failed"));
		pthread_mutex_unlock(&state_lock);
		return;
	}

	int req_id = 1;
	char transport_id[96] = "";
	long long media_sid = 0;
	bool app_connected = false;
	bool launched = false;
	bool have_deferred_load = false;
	char def_path[512] = "";
	song_metadata_t def_meta;
	memset(&def_meta, 0, sizeof(def_meta));
	double def_pos = 0;
	bool def_paused = false;

	if (!cast_send(tls, "receiver-0", "urn:x-cast:com.google.cast.tp.connection", "{\"type\":\"CONNECT\"}")) {
		goto out;
	}
	char launch_json[128];
	snprintf(launch_json, sizeof(launch_json), "{\"type\":\"LAUNCH\",\"appId\":\"%s\",\"requestId\":%d}",
			 CAST_DEFAULT_APP, req_id++);
	if (!cast_send(tls, "receiver-0", "urn:x-cast:com.google.cast.receiver", launch_json)) {
		goto out;
	}
	launched = true;

	int64_t last_ping = now_ms();
	int64_t last_status = now_ms();

	for (;;) {
		pending_cmds_t c;
		take_pending_cmds(&c);
		if (c.do_disconnect) {
			if (app_connected && media_sid > 0) {
				char j[128];
				snprintf(j, sizeof(j), "{\"type\":\"STOP\",\"mediaSessionId\":%lld,\"requestId\":%d}", media_sid,
						 req_id++);
				cast_send(tls, transport_id, "urn:x-cast:com.google.cast.media", j);
			}
			cast_send(tls, "receiver-0", "urn:x-cast:com.google.cast.tp.connection", "{\"type\":\"CLOSE\"}");
			break;
		}

		if (c.do_load) {
			snprintf(def_path, sizeof(def_path), "%s", c.load_path);
			def_meta = c.load_meta;
			def_pos = c.load_pos;
			def_paused = c.load_paused;
			have_deferred_load = true;
		}

		if (app_connected && have_deferred_load) {
			have_deferred_load = false;
			const char *mime = mime_for_path(def_path);
			if (!mime) {
				pthread_mutex_lock(&state_lock);
				snprintf(sess_error, sizeof(sess_error), "%s", tr("tvcast_unsupported_format"));
				pb_status = AUDIO_STATUS_STOPPED;
				pthread_mutex_unlock(&state_lock);
			} else {
				uint32_t tok = http_set_media(def_path);
				const char *ext = file_ext(def_path);
				char media_url[256], cover_url[256];
				snprintf(media_url, sizeof(media_url), "http://%s:%u/media/%u.%s", local_ip, (unsigned)http_port, tok,
						 ext[0] ? ext : "mp3");
				snprintf(cover_url, sizeof(cover_url), "http://%s:%u/cover/%u", local_ip, (unsigned)http_port, tok);

				char jtitle[256], jartist[256], jalbum[256];
				json_escape(def_meta.title[0] ? def_meta.title : "", jtitle, sizeof(jtitle));
				json_escape(def_meta.artist[0] ? def_meta.artist : "", jartist, sizeof(jartist));
				json_escape(def_meta.album[0] ? def_meta.album : "", jalbum, sizeof(jalbum));

				char payload[2048];
				snprintf(payload, sizeof(payload),
						 "{\"type\":\"LOAD\",\"requestId\":%d,\"autoplay\":%s,\"currentTime\":%.2f,"
						 "\"media\":{\"contentId\":\"%s\",\"contentType\":\"%s\",\"streamType\":\"BUFFERED\","
						 "\"metadata\":{\"metadataType\":3,\"title\":\"%s\",\"artist\":\"%s\",\"albumName\":\"%s\","
						 "\"images\":[{\"url\":\"%s\"}]}}}",
						 req_id++, def_paused ? "false" : "true", def_pos > 0 ? def_pos : 0.0, media_url, mime, jtitle,
						 jartist, jalbum, cover_url);
				if (!cast_send(tls, transport_id, "urn:x-cast:com.google.cast.media", payload)) {
					break;
				}
				pthread_mutex_lock(&state_lock);
				sess_error[0] = '\0';
				pb_status = def_paused ? AUDIO_STATUS_PAUSED : AUDIO_STATUS_PLAYING;
				pb_pos = def_pos > 0 ? def_pos : 0.0;
				pb_pos_ts = now_ms();
				pb_completed = false;
				pthread_mutex_unlock(&state_lock);
			}
		}

		if (app_connected && media_sid > 0) {
			if (c.do_pause) {
				char j[128];
				snprintf(j, sizeof(j), "{\"type\":\"PAUSE\",\"mediaSessionId\":%lld,\"requestId\":%d}", media_sid,
						 req_id++);
				if (!cast_send(tls, transport_id, "urn:x-cast:com.google.cast.media", j)) {
					break;
				}
			}
			if (c.do_play) {
				char j[128];
				snprintf(j, sizeof(j), "{\"type\":\"PLAY\",\"mediaSessionId\":%lld,\"requestId\":%d}", media_sid,
						 req_id++);
				if (!cast_send(tls, transport_id, "urn:x-cast:com.google.cast.media", j)) {
					break;
				}
			}
			if (c.do_stop) {
				char j[128];
				snprintf(j, sizeof(j), "{\"type\":\"STOP\",\"mediaSessionId\":%lld,\"requestId\":%d}", media_sid,
						 req_id++);
				if (!cast_send(tls, transport_id, "urn:x-cast:com.google.cast.media", j)) {
					break;
				}
			}
			if (c.do_seek) {
				char j[160];
				snprintf(j, sizeof(j),
						 "{\"type\":\"SEEK\",\"mediaSessionId\":%lld,\"currentTime\":%.2f,\"requestId\":%d}", media_sid,
						 c.seek_pos > 0 ? c.seek_pos : 0.0, req_id++);
				if (!cast_send(tls, transport_id, "urn:x-cast:com.google.cast.media", j)) {
					break;
				}
			}
		}
		if (c.do_vol) {
			double lvl = (double)c.vol_val / 100.0;
			if (lvl < 0.0) {
				lvl = 0.0;
			}
			if (lvl > 1.0) {
				lvl = 1.0;
			}
			char j[160];
			snprintf(j, sizeof(j),
					 "{\"type\":\"SET_VOLUME\",\"volume\":{\"level\":%.2f,\"muted\":false},\"requestId\":%d}", lvl,
					 req_id++);
			if (!cast_send(tls, "receiver-0", "urn:x-cast:com.google.cast.receiver", j)) {
				break;
			}
		}

		int64_t t = now_ms();
		if (t - last_ping >= CAST_PING_INTERVAL_MS) {
			last_ping = t;
			if (!cast_send(tls, "receiver-0", "urn:x-cast:com.google.cast.tp.heartbeat", "{\"type\":\"PING\"}")) {
				break;
			}
		}
		if (app_connected && t - last_status >= CAST_STATUS_INTERVAL_MS) {
			last_status = t;
			char j[96];
			snprintf(j, sizeof(j), "{\"type\":\"GET_STATUS\",\"requestId\":%d}", req_id++);
			cast_send(tls, transport_id, "urn:x-cast:com.google.cast.media", j);
		}

		bool readable = tls_pending(tls) > 0;
		if (!readable) {
			struct pollfd pfds[2] = {
				{.fd = fd, .events = POLLIN},
				{.fd = wake_pipe[0], .events = POLLIN},
			};
			int pr = poll(pfds, 2, 400);
			if (pr < 0) {
				if (errno == EINTR) {
					continue;
				}
				break;
			}
			if (pfds[1].revents & POLLIN) {
				drain_wake();
			}
			if (pfds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
				break;
			}
			readable = (pfds[0].revents & POLLIN) != 0;
		}
		if (!readable) {
			continue;
		}

		cast_msg_t msg;
		if (!cast_recv(tls, &msg)) {
			break;
		}
		if (msg.payload) {
			json_doc_t doc;
			if (json_parse(msg.payload, &doc)) {
				int root = json_root(&doc);
				char type[64] = "";
				json_obj_str(&doc, root, "type", type, sizeof(type));

				if (strcmp(type, "PING") == 0) {
					cast_send(tls, msg.src[0] ? msg.src : "receiver-0", "urn:x-cast:com.google.cast.tp.heartbeat",
							  "{\"type\":\"PONG\"}");
				} else if (strcmp(type, "RECEIVER_STATUS") == 0) {
					int status = json_get(&doc, root, "status");
					int vol = json_get(&doc, status, "volume");
					if (vol >= 0) {
						double lv = json_double(&doc, json_get(&doc, vol, "level"), -1.0);
						if (lv >= 0.0 && lv <= 1.0) {
							pthread_mutex_lock(&state_lock);
							pb_volume = (int)(lv * 100.0 + 0.5);
							pthread_mutex_unlock(&state_lock);
						}
					}
					int apps = json_get(&doc, status, "applications");
					int n_apps = json_len(&doc, apps);
					for (int i = 0; i < n_apps; i++) {
						int app = json_at(&doc, apps, i);
						char tid[96] = "";
						if (json_obj_str(&doc, app, "transportId", tid, sizeof(tid)) && tid[0]) {
							if (strcmp(transport_id, tid) != 0) {
								snprintf(transport_id, sizeof(transport_id), "%s", tid);
								if (cast_send(tls, transport_id, "urn:x-cast:com.google.cast.tp.connection",
											  "{\"type\":\"CONNECT\"}")) {
									app_connected = true;
									pthread_mutex_lock(&state_lock);
									sess_state = TVCAST_STATE_CONNECTED;
									sess_error[0] = '\0';
									pthread_mutex_unlock(&state_lock);
								}
							}
							break;
						}
					}
					if (!app_connected && !launched) {
						snprintf(launch_json, sizeof(launch_json),
								 "{\"type\":\"LAUNCH\",\"appId\":\"%s\",\"requestId\":%d}", CAST_DEFAULT_APP, req_id++);
						cast_send(tls, "receiver-0", "urn:x-cast:com.google.cast.receiver", launch_json);
						launched = true;
					}
				} else if (strcmp(type, "MEDIA_STATUS") == 0) {
					int arr = json_get(&doc, root, "status");
					if (json_len(&doc, arr) > 0) {
						int st = json_at(&doc, arr, 0);
						long long sid = json_obj_llong(&doc, st, "mediaSessionId", 0);
						if (sid > 0) {
							media_sid = sid;
						}
						char pstate[32] = "", reason[32] = "";
						json_obj_str(&doc, st, "playerState", pstate, sizeof(pstate));
						json_obj_str(&doc, st, "idleReason", reason, sizeof(reason));
						double cur = json_double(&doc, json_get(&doc, st, "currentTime"), -1.0);
						double dur = json_double(&doc, json_path(&doc, st, "media.duration"), -1.0);

						pthread_mutex_lock(&state_lock);
						if (cur >= 0.0) {
							pb_pos = cur;
							pb_pos_ts = now_ms();
						}
						if (dur > 0.0) {
							pb_dur = dur;
						}
						if (strcmp(pstate, "PLAYING") == 0 || strcmp(pstate, "BUFFERING") == 0) {
							pb_status = AUDIO_STATUS_PLAYING;
						} else if (strcmp(pstate, "PAUSED") == 0) {
							pb_status = AUDIO_STATUS_PAUSED;
						} else if (strcmp(pstate, "IDLE") == 0) {
							pb_status = AUDIO_STATUS_STOPPED;
							if (strcmp(reason, "FINISHED") == 0) {
								pb_completed = true;
							}
						}
						pthread_mutex_unlock(&state_lock);
					}
				} else if (strcmp(type, "CLOSE") == 0 && strcmp(msg.src, transport_id) == 0) {
					app_connected = false;
					media_sid = 0;
					transport_id[0] = '\0';
					launched = false;
				}
				json_free(&doc);
			}
			free(msg.payload);
		}
	}

out:
	tls_free(tls);
	close(fd);
}

static void run_dlna_session(const tvcast_device_t *dev) {
	static const char *AVT = "urn:schemas-upnp-org:service:AVTransport:1";
	static const char *RC = "urn:schemas-upnp-org:service:RenderingControl:1";

	// Quick reachability check via GetTransportInfo.
	char *resp = NULL;
	if (!dlna_soap(dev->control_url, AVT, "GetTransportInfo", "<InstanceID>0</InstanceID>", &resp)) {
		pthread_mutex_lock(&state_lock);
		snprintf(sess_error, sizeof(sess_error), "%s", tr("connection_failed"));
		pthread_mutex_unlock(&state_lock);
		return;
	}
	free(resp);

	// Read initial volume if RenderingControl is available.
	if (dev->rc_url[0]) {
		char *vresp = NULL;
		if (dlna_soap(dev->rc_url, RC, "GetVolume", "<InstanceID>0</InstanceID><Channel>Master</Channel>", &vresp) &&
			vresp) {
			char vstr[16] = "";
			if (xml_tag_value(vresp, vresp + strlen(vresp), "CurrentVolume", vstr, sizeof(vstr))) {
				int v = atoi(vstr);
				if (v >= 0 && v <= 100) {
					pthread_mutex_lock(&state_lock);
					pb_volume = v;
					pthread_mutex_unlock(&state_lock);
				}
			}
			free(vresp);
		}
	}

	pthread_mutex_lock(&state_lock);
	sess_state = TVCAST_STATE_CONNECTED;
	sess_error[0] = '\0';
	pthread_mutex_unlock(&state_lock);

	int64_t last_poll = 0;
	bool was_playing = false;

	for (;;) {
		pending_cmds_t c;
		take_pending_cmds(&c);
		if (c.do_disconnect) {
			dlna_soap(dev->control_url, AVT, "Stop", "<InstanceID>0</InstanceID>", NULL);
			break;
		}

		if (c.do_load) {
			const char *mime = mime_for_path(c.load_path);
			if (!mime) {
				pthread_mutex_lock(&state_lock);
				snprintf(sess_error, sizeof(sess_error), "%s", tr("tvcast_unsupported_format"));
				pb_status = AUDIO_STATUS_STOPPED;
				pthread_mutex_unlock(&state_lock);
			} else {
				uint32_t tok = http_set_media(c.load_path);
				const char *ext = file_ext(c.load_path);
				char media_url[256], cover_url[256];
				snprintf(media_url, sizeof(media_url), "http://%s:%u/media/%u.%s", local_ip, (unsigned)http_port, tok,
						 ext[0] ? ext : "mp3");
				snprintf(cover_url, sizeof(cover_url), "http://%s:%u/cover/%u", local_ip, (unsigned)http_port, tok);

				char xtitle[256], xartist[256], xalbum[256];
				xml_escape(c.load_meta.title[0] ? c.load_meta.title : "Track", xtitle, sizeof(xtitle));
				xml_escape(c.load_meta.artist[0] ? c.load_meta.artist : "", xartist, sizeof(xartist));
				xml_escape(c.load_meta.album[0] ? c.load_meta.album : "", xalbum, sizeof(xalbum));

				char didl[1800];
				snprintf(didl, sizeof(didl),
						 "<DIDL-Lite xmlns=\"urn:schemas-upnp-org:metadata-1-0/DIDL-Lite/\" "
						 "xmlns:dc=\"http://purl.org/dc/elements/1.1/\" "
						 "xmlns:upnp=\"urn:schemas-upnp-org:metadata-1-0/upnp/\">"
						 "<item id=\"1\" parentID=\"0\" restricted=\"1\">"
						 "<dc:title>%.240s</dc:title>"
						 "<upnp:artist>%.240s</upnp:artist>"
						 "<upnp:album>%.240s</upnp:album>"
						 "<upnp:albumArtURI>%.240s</upnp:albumArtURI>"
						 "<upnp:class>object.item.audioItem.musicTrack</upnp:class>"
						 "<res protocolInfo=\"http-get:*:%s:DLNA.ORG_OP=01;DLNA.ORG_FLAGS=01700000000000000000000000000000\">%.240s</res>"
						 "</item></DIDL-Lite>",
						 xtitle, xartist, xalbum, cover_url, mime, media_url);

				char didl_esc[2600];
				xml_escape(didl, didl_esc, sizeof(didl_esc));

				char inner[3100];
				snprintf(inner, sizeof(inner),
						 "<InstanceID>0</InstanceID>"
						 "<CurrentURI>%s</CurrentURI>"
						 "<CurrentURIMetaData>%s</CurrentURIMetaData>",
						 media_url, didl_esc);

				if (dlna_soap(dev->control_url, AVT, "SetAVTransportURI", inner, NULL)) {
					if (!c.load_paused) {
						dlna_soap(dev->control_url, AVT, "Play", "<InstanceID>0</InstanceID><Speed>1</Speed>", NULL);
					}
					if (c.load_pos > 1.0) {
						char hms[32], seek_in[160];
						format_hms(c.load_pos, hms, sizeof(hms));
						snprintf(seek_in, sizeof(seek_in),
								 "<InstanceID>0</InstanceID><Unit>REL_TIME</Unit><Target>%s</Target>", hms);
						dlna_soap(dev->control_url, AVT, "Seek", seek_in, NULL);
					}
					was_playing = !c.load_paused;
					pthread_mutex_lock(&state_lock);
					sess_error[0] = '\0';
					pb_status = c.load_paused ? AUDIO_STATUS_PAUSED : AUDIO_STATUS_PLAYING;
					pb_pos = c.load_pos > 0 ? c.load_pos : 0.0;
					pb_pos_ts = now_ms();
					pb_completed = false;
					pthread_mutex_unlock(&state_lock);
				}
			}
		}

		if (c.do_pause) {
			dlna_soap(dev->control_url, AVT, "Pause", "<InstanceID>0</InstanceID>", NULL);
			was_playing = false;
		}
		if (c.do_play) {
			dlna_soap(dev->control_url, AVT, "Play", "<InstanceID>0</InstanceID><Speed>1</Speed>", NULL);
			was_playing = true;
		}
		if (c.do_stop) {
			dlna_soap(dev->control_url, AVT, "Stop", "<InstanceID>0</InstanceID>", NULL);
			was_playing = false;
		}
		if (c.do_seek) {
			char hms[32], seek_in[160];
			format_hms(c.seek_pos, hms, sizeof(hms));
			snprintf(seek_in, sizeof(seek_in),
					 "<InstanceID>0</InstanceID><Unit>REL_TIME</Unit><Target>%s</Target>", hms);
			dlna_soap(dev->control_url, AVT, "Seek", seek_in, NULL);
		}
		if (c.do_vol && dev->rc_url[0]) {
			char vin[160];
			snprintf(vin, sizeof(vin),
					 "<InstanceID>0</InstanceID><Channel>Master</Channel><DesiredVolume>%d</DesiredVolume>",
					 c.vol_val);
			dlna_soap(dev->rc_url, RC, "SetVolume", vin, NULL);
		}

		int64_t t = now_ms();
		if (t - last_poll >= DLNA_POLL_INTERVAL_MS) {
			last_poll = t;
			char *tresp = NULL;
			if (!dlna_soap(dev->control_url, AVT, "GetTransportInfo", "<InstanceID>0</InstanceID>", &tresp)) {
				break; // TV unreachable
			}
			char tstate[48] = "";
			if (tresp) {
				xml_tag_value(tresp, tresp + strlen(tresp), "CurrentTransportState", tstate, sizeof(tstate));
				free(tresp);
			}

			char *presp = NULL;
			double rel = -1.0, dur = -1.0;
			if (dlna_soap(dev->control_url, AVT, "GetPositionInfo", "<InstanceID>0</InstanceID>", &presp) && presp) {
				char rstr[32] = "", dstr[32] = "";
				if (xml_tag_value(presp, presp + strlen(presp), "RelTime", rstr, sizeof(rstr))) {
					rel = parse_hms(rstr);
				}
				if (xml_tag_value(presp, presp + strlen(presp), "TrackDuration", dstr, sizeof(dstr))) {
					dur = parse_hms(dstr);
				}
				free(presp);
			}

			pthread_mutex_lock(&state_lock);
			if (rel >= 0.0) {
				pb_pos = rel;
				pb_pos_ts = now_ms();
			}
			if (dur > 0.0) {
				pb_dur = dur;
			}
			if (strcmp(tstate, "PLAYING") == 0 || strcmp(tstate, "TRANSITIONING") == 0) {
				pb_status = AUDIO_STATUS_PLAYING;
				was_playing = true;
			} else if (strcmp(tstate, "PAUSED_PLAYBACK") == 0) {
				pb_status = AUDIO_STATUS_PAUSED;
				was_playing = false;
			} else if (strcmp(tstate, "STOPPED") == 0 || strcmp(tstate, "NO_MEDIA_PRESENT") == 0) {
				pb_status = AUDIO_STATUS_STOPPED;
				if (was_playing) {
					was_playing = false;
					pb_completed = true;
				}
			}
			pthread_mutex_unlock(&state_lock);
		}

		struct pollfd pfd = {.fd = wake_pipe[0], .events = POLLIN};
		if (poll(&pfd, 1, 300) > 0 && (pfd.revents & POLLIN)) {
			drain_wake();
		}
	}
}

// ---------------------------------------------------------------------------
// AirPlay 1 & AirPlay 2 (HAP transient / PIN pairing + HTTP /play) session
// ---------------------------------------------------------------------------

static void make_uuid_v4(char out[40]) {
	uint8_t b[16];
	int rfd = open("/dev/urandom", O_RDONLY);
	bool ok = false;
	if (rfd >= 0) {
		ok = (read(rfd, b, sizeof(b)) == (ssize_t)sizeof(b));
		close(rfd);
	}
	if (!ok) {
		uint64_t t = (uint64_t)now_ms();
		for (int i = 0; i < 16; i++) {
			b[i] = (uint8_t)((t >> ((i & 7) * 8)) ^ (uint64_t)(i * 37 + 13));
		}
	}
	b[6] = (uint8_t)((b[6] & 0x0F) | 0x40);
	b[8] = (uint8_t)((b[8] & 0x3F) | 0x80);
	snprintf(out, 40, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", b[0], b[1], b[2], b[3],
			 b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
}

static bool airplay_reconnect(airplay_conn_t *conn, const tvcast_device_t *dev, const char *session_id) {
	if (conn->fd >= 0) {
		close(conn->fd);
		conn->fd = -1;
	}
	uint16_t port = dev->port ? dev->port : 7000;
	int fd = tcp_connect_timeout(dev->ip, port, 4000);
	if (fd < 0) {
		return false;
	}
	airplay_conn_init(conn, fd, dev->ip, port, session_id);
	return true;
}

static void airplay_creds_key(const char *dev_id, char *out, size_t cap) {
	size_t w = 0;
	if (cap < 8) {
		return;
	}
	out[w++] = 'a';
	out[w++] = 'p';
	out[w++] = '_';
	for (const char *p = dev_id ? dev_id : ""; *p && w + 1 < cap; p++) {
		if (isalnum((unsigned char)*p)) {
			out[w++] = (char)tolower((unsigned char)*p);
		}
	}
	out[w] = '\0';
}

static bool airplay_creds_load(const char *dev_id, airplay_hap_creds_t *out) {
	if (!dev_id || !dev_id[0] || !out) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	char key[64];
	airplay_creds_key(dev_id, key, sizeof(key));
	const char *val = config_get("tvcast_airplay", key, "");
	if (!val || !val[0]) {
		return false;
	}
	const char *colon = strchr(val, ':');
	if (!colon) {
		return false;
	}
	size_t id_len = (size_t)(colon - val);
	if (id_len < 8 || id_len >= sizeof(out->client_id)) {
		return false;
	}
	const char *hex = colon + 1;
	if (strlen(hex) < 64) {
		return false;
	}
	memcpy(out->client_id, val, id_len);
	out->client_id[id_len] = '\0';
	for (int i = 0; i < 32; i++) {
		unsigned int b = 0;
		if (sscanf(hex + i * 2, "%2x", &b) != 1) {
			return false;
		}
		out->client_seed[i] = (uint8_t)b;
	}
	ap_ed25519_publickey(out->client_pk, out->client_seed);
	out->valid = true;
	return true;
}

static void airplay_creds_save(const char *dev_id, const airplay_hap_creds_t *creds) {
	if (!dev_id || !dev_id[0] || !creds || !creds->valid) {
		return;
	}
	char key[64];
	airplay_creds_key(dev_id, key, sizeof(key));
	char val[160];
	int pos = snprintf(val, sizeof(val), "%s:", creds->client_id);
	if (pos <= 0 || pos + 65 >= (int)sizeof(val)) {
		return;
	}
	for (int i = 0; i < 32; i++) {
		snprintf(val + pos + i * 2, 3, "%02x", creds->client_seed[i]);
	}
	config_set("tvcast_airplay", key, val);
	config_save();
}

static bool airplay_wait_for_pin(char *pin_out, size_t pin_cap) {
	int64_t deadline = now_ms() + 90000;
	pthread_mutex_lock(&state_lock);
	cmd_pin_ready = false;
	cmd_pin[0] = '\0';
	sess_state = TVCAST_STATE_PIN_REQUIRED;
	pthread_mutex_unlock(&state_lock);

	for (;;) {
		pthread_mutex_lock(&state_lock);
		if (cmd_disconnect) {
			pthread_mutex_unlock(&state_lock);
			return false;
		}
		if (cmd_pin_ready) {
			snprintf(pin_out, pin_cap, "%s", cmd_pin);
			cmd_pin_ready = false;
			cmd_pin[0] = '\0';
			sess_state = TVCAST_STATE_CONNECTING;
			sess_error[0] = '\0';
			pthread_mutex_unlock(&state_lock);
			return pin_out[0] != '\0';
		}
		pthread_mutex_unlock(&state_lock);

		int64_t rem = deadline - now_ms();
		if (rem <= 0) {
			return false;
		}
		struct pollfd pfd = {.fd = wake_pipe[0], .events = POLLIN};
		int wait_ms = rem > 300 ? 300 : (int)rem;
		if (poll(&pfd, 1, wait_ms) > 0 && (pfd.revents & POLLIN)) {
			drain_wake();
		}
	}
}

static bool airplay_authenticate_hap(airplay_conn_t *conn, const tvcast_device_t *dev, const char *session_id,
									 bool try_transient_first, airplay_hap_creds_t *creds_out,
									 bool *used_pair_verify_out) {
	int st = 0;
	uint8_t tlv_err = 0;
	*used_pair_verify_out = false;
	memset(creds_out, 0, sizeof(*creds_out));

	// 1. If we already paired with this TV before, authenticate immediately via pair-verify (no PIN).
	airplay_hap_creds_t saved;
	if (airplay_creds_load(dev->id, &saved)) {
		if (airplay_hap_pair_verify(conn, &saved, &st, &tlv_err)) {
			fprintf(stderr, "tvcast-ap: pair-verify ok with saved creds\n");
			*creds_out = saved;
			*used_pair_verify_out = true;
			return true;
		}
		fprintf(stderr, "tvcast-ap: saved pair-verify failed (http=%d tlv=%u), re-pairing\n", st, (unsigned)tlv_err);
		if (!airplay_reconnect(conn, dev, session_id)) {
			pthread_mutex_lock(&state_lock);
			snprintf(sess_error, sizeof(sess_error), "%s", tr("connection_failed"));
			pthread_mutex_unlock(&state_lock);
			return false;
		}
	}

	// 2. Try passwordless transient pairing ("3939") when the TV doesn't advertise a PIN requirement.
	if (try_transient_first) {
		if (airplay_hap_pair_transient(conn, "3939", &st, &tlv_err)) {
			fprintf(stderr, "tvcast-ap: transient pair-setup (3939) ok\n");
			return true;
		}
		fprintf(stderr, "tvcast-ap: transient pair-setup failed (http=%d tlv=%u)\n", st, (unsigned)tlv_err);
	}

	// 3. Full HAP PIN pairing (pair-pin-start -> pair-setup M1..M6 -> pair-verify M1..M4).
	for (int attempt = 0; attempt < 5; attempt++) {
		if (!airplay_reconnect(conn, dev, session_id)) {
			pthread_mutex_lock(&state_lock);
			snprintf(sess_error, sizeof(sess_error), "%s", tr("connection_failed"));
			pthread_mutex_unlock(&state_lock);
			return false;
		}
		airplay_pair_pin_start(conn, &st);
		fprintf(stderr, "tvcast-ap: pair-pin-start http=%d\n", st);

		char pin[32] = "";
		if (!airplay_wait_for_pin(pin, sizeof(pin))) {
			return false;
		}

		airplay_hap_creds_t fresh;
		airplay_creds_generate(&fresh);
		if (airplay_hap_pair_setup_full(conn, pin, &fresh, &st, &tlv_err)) {
			fprintf(stderr, "tvcast-ap: pair-setup M1..M6 ok, saving creds and running pair-verify\n");
			airplay_creds_save(dev->id, &fresh);

			// Establish encrypted session via pair-verify on a fresh TCP connection.
			if (airplay_reconnect(conn, dev, session_id) &&
				airplay_hap_pair_verify(conn, &fresh, &st, &tlv_err)) {
				fprintf(stderr, "tvcast-ap: pair-verify M1..M4 ok (encrypted channel active)\n");
				*creds_out = fresh;
				*used_pair_verify_out = true;
				return true;
			}
			fprintf(stderr, "tvcast-ap: pair-verify after setup failed (http=%d tlv=%u)\n", st, (unsigned)tlv_err);
			pthread_mutex_lock(&state_lock);
			snprintf(sess_error, sizeof(sess_error), "AirPlay verify %d", st);
			pthread_mutex_unlock(&state_lock);
			return false;
		}
		fprintf(stderr, "tvcast-ap: pair-setup M1..M6 failed (http=%d tlv=%u)\n", st, (unsigned)tlv_err);
		pthread_mutex_lock(&state_lock);
		snprintf(sess_error, sizeof(sess_error), "%s", tr("tvcast_pin_invalid"));
		pthread_mutex_unlock(&state_lock);
	}
	return false;
}

// ---------------------------------------------------------------------------
// AirPlay 2 Real-Time Audio PCM source (decode.h + WAV + 44.1 kHz resampler)
// ---------------------------------------------------------------------------

typedef struct {
	bool open;
	bool is_wav;
	decoder_t *dec;
	FILE *wav_fp;
	long wav_data_off;
	uint64_t wav_total_frames;
	uint64_t wav_cur_frame;
	int wav_bits;
	int src_rate;
	int src_ch;
	uint64_t total_frames;
	uint64_t read_frames;
	// Resampler input ring (stereo S16 at src_rate)
	int16_t in_buf[2048 * 2];
	int in_len;
	double phase;
} ap_pcm_src_t;

static void ap_pcm_close(ap_pcm_src_t *s) {
	if (!s) {
		return;
	}
	if (s->dec) {
		decoder_close(s->dec);
		s->dec = NULL;
	}
	if (s->wav_fp) {
		fclose(s->wav_fp);
		s->wav_fp = NULL;
	}
	memset(s, 0, sizeof(*s));
}

static bool ap_pcm_open_wav(ap_pcm_src_t *s, const char *path) {
	FILE *f = fopen(path, "rb");
	if (!f) {
		return false;
	}
	uint8_t riff[12];
	if (fread(riff, 1, 12, f) != 12 || memcmp(riff, "RIFF", 4) != 0 || memcmp(riff + 8, "WAVE", 4) != 0) {
		fclose(f);
		return false;
	}
	int fmt_ch = 0, fmt_rate = 0, fmt_bits = 0, fmt_tag = 0;
	long data_off = -1;
	uint32_t data_bytes = 0;

	uint8_t chdr[8];
	while (fread(chdr, 1, 8, f) == 8) {
		uint32_t csz = (uint32_t)chdr[4] | ((uint32_t)chdr[5] << 8) | ((uint32_t)chdr[6] << 16) |
					   ((uint32_t)chdr[7] << 24);
		if (memcmp(chdr, "fmt ", 4) == 0 && csz >= 16) {
			uint8_t fmt[16];
			if (fread(fmt, 1, 16, f) != 16) {
				break;
			}
			fmt_tag = fmt[0] | (fmt[1] << 8);
			fmt_ch = fmt[2] | (fmt[3] << 8);
			fmt_rate = fmt[4] | (fmt[5] << 8) | (fmt[6] << 16) | (fmt[7] << 24);
			fmt_bits = fmt[14] | (fmt[15] << 8);
			if (csz > 16) {
				fseek(f, (long)(csz - 16), SEEK_CUR);
			}
		} else if (memcmp(chdr, "data", 4) == 0) {
			data_off = ftell(f);
			data_bytes = csz;
			break;
		} else {
			fseek(f, (long)(csz + (csz & 1u)), SEEK_CUR);
		}
	}

	if ((fmt_tag != 1 && fmt_tag != 0xFFFE) || fmt_ch < 1 || fmt_ch > 2 || fmt_rate < 8000 ||
		(fmt_bits != 16 && fmt_bits != 24) || data_off < 0 || data_bytes == 0) {
		fclose(f);
		return false;
	}
	int bpf = fmt_ch * (fmt_bits / 8);
	s->open = true;
	s->is_wav = true;
	s->wav_fp = f;
	s->wav_data_off = data_off;
	s->wav_bits = fmt_bits;
	s->src_rate = fmt_rate;
	s->src_ch = fmt_ch;
	s->wav_total_frames = data_bytes / (uint64_t)bpf;
	s->total_frames = s->wav_total_frames;
	s->wav_cur_frame = 0;
	s->read_frames = 0;
	return true;
}

static bool ap_pcm_seek(ap_pcm_src_t *s, double seconds) {
	if (!s || !s->open || s->src_rate <= 0) {
		return false;
	}
	if (seconds < 0.0) {
		seconds = 0.0;
	}
	uint64_t target = (uint64_t)(seconds * (double)s->src_rate);
	if (s->total_frames > 0 && target >= s->total_frames) {
		target = s->total_frames - 1;
	}
	s->in_len = 0;
	s->phase = 0.0;
	if (s->is_wav) {
		int bpf = s->src_ch * (s->wav_bits / 8);
		if (fseeko(s->wav_fp, (off_t)s->wav_data_off + (off_t)target * bpf, SEEK_SET) == 0) {
			s->wav_cur_frame = target;
			s->read_frames = target;
			return true;
		}
		return false;
	}
	if (s->dec && decoder_seek_to_frame(s->dec, target)) {
		s->read_frames = target;
		return true;
	}
	return false;
}

static bool ap_pcm_open(ap_pcm_src_t *s, const char *path, double start_pos) {
	ap_pcm_close(s);
	if (!path || !path[0]) {
		return false;
	}
	const char *ext = file_ext(path);
	if (strcasecmp(ext, "wav") == 0) {
		if (!ap_pcm_open_wav(s, path)) {
			return false;
		}
	} else {
		decode_format_t fmt = decode_detect_format(path);
		if (fmt == DECODE_FORMAT_UNKNOWN) {
			return false;
		}
		decoder_t *dec = decoder_open(path, fmt);
		if (!dec) {
			return false;
		}
		if (fmt == DECODE_FORMAT_DSD) {
			decoder_dsd_to_pcm(dec);
		}
		s->open = true;
		s->dec = dec;
		s->src_rate = decoder_sample_rate(dec);
		s->src_ch = decoder_channels(dec);
		s->total_frames = decoder_total_pcm_frames(dec);
		if (s->src_rate <= 0 || s->src_ch <= 0) {
			ap_pcm_close(s);
			return false;
		}
	}
	if (start_pos > 0.25) {
		ap_pcm_seek(s, start_pos);
	}
	return true;
}

static int ap_pcm_read_src_stereo(ap_pcm_src_t *s, int16_t *dst, int max_frames) {
	if (!s || !s->open || max_frames <= 0) {
		return 0;
	}
	if (s->is_wav) {
		if (s->wav_cur_frame >= s->wav_total_frames) {
			return 0;
		}
		uint64_t rem = s->wav_total_frames - s->wav_cur_frame;
		int want = (uint64_t)max_frames > rem ? (int)rem : max_frames;
		int bpf = s->src_ch * (s->wav_bits / 8);
		uint8_t raw[2048 * 6];
		if (want > 2048) {
			want = 2048;
		}
		size_t got = fread(raw, (size_t)bpf, (size_t)want, s->wav_fp);
		for (size_t i = 0; i < got; i++) {
			int16_t l = 0, r = 0;
			const uint8_t *p = raw + i * (size_t)bpf;
			if (s->wav_bits == 16) {
				l = (int16_t)(p[0] | (p[1] << 8));
				r = (s->src_ch >= 2) ? (int16_t)(p[2] | (p[3] << 8)) : l;
			} else {
				l = (int16_t)(p[1] | (p[2] << 8));
				r = (s->src_ch >= 2) ? (int16_t)(p[4] | (p[5] << 8)) : l;
			}
			dst[i * 2] = l;
			dst[i * 2 + 1] = r;
		}
		s->wav_cur_frame += got;
		s->read_frames += got;
		return (int)got;
	}

	short tmp[2048 * 2];
	int want = max_frames > 2048 ? 2048 : max_frames;
	if (s->src_ch > 2) {
		want = max_frames > 512 ? 512 : max_frames;
	}
	uint64_t got = decoder_read_pcm_frames_s16(s->dec, (uint64_t)want, tmp);
	if (got == 0) {
		return 0;
	}
	if (s->src_ch == 2) {
		memcpy(dst, tmp, (size_t)got * 4);
	} else if (s->src_ch == 1) {
		for (uint64_t i = 0; i < got; i++) {
			dst[i * 2] = tmp[i];
			dst[i * 2 + 1] = tmp[i];
		}
	} else {
		for (uint64_t i = 0; i < got; i++) {
			dst[i * 2] = tmp[i * (uint64_t)s->src_ch];
			dst[i * 2 + 1] = tmp[i * (uint64_t)s->src_ch + 1];
		}
	}
	s->read_frames += got;
	return (int)got;
}

static int ap_pcm_read_44k(ap_pcm_src_t *s, int16_t out[352 * 2], bool *eof_out) {
	*eof_out = false;
	if (!s || !s->open) {
		*eof_out = true;
		return 0;
	}
	if (s->src_rate == 44100) {
		int got = 0;
		while (got < 352) {
			int n = ap_pcm_read_src_stereo(s, out + got * 2, 352 - got);
			if (n <= 0) {
				*eof_out = true;
				break;
			}
			got += n;
		}
		return got;
	}

	double step = (double)s->src_rate / 44100.0;
	int out_n = 0;
	while (out_n < 352) {
		int idx = (int)s->phase;
		if (idx + 1 >= s->in_len) {
			if (idx > 0 && idx < s->in_len) {
				int rem = s->in_len - idx;
				memmove(s->in_buf, s->in_buf + idx * 2, (size_t)rem * 4);
				s->in_len = rem;
				s->phase -= (double)idx;
			} else if (idx >= s->in_len) {
				s->in_len = 0;
				s->phase = 0.0;
			}
			int room = 2048 - s->in_len;
			int n = ap_pcm_read_src_stereo(s, s->in_buf + s->in_len * 2, room);
			if (n <= 0) {
				*eof_out = true;
				break;
			}
			s->in_len += n;
			idx = (int)s->phase;
			if (idx + 1 >= s->in_len) {
				*eof_out = true;
				break;
			}
		}
		double frac = s->phase - (double)idx;
		double l = (double)s->in_buf[idx * 2] * (1.0 - frac) + (double)s->in_buf[(idx + 1) * 2] * frac;
		double r = (double)s->in_buf[idx * 2 + 1] * (1.0 - frac) + (double)s->in_buf[(idx + 1) * 2 + 1] * frac;
		if (l > 32767.0) {
			l = 32767.0;
		} else if (l < -32768.0) {
			l = -32768.0;
		}
		if (r > 32767.0) {
			r = 32767.0;
		} else if (r < -32768.0) {
			r = -32768.0;
		}
		out[out_n * 2] = (int16_t)l;
		out[out_n * 2 + 1] = (int16_t)r;
		out_n++;
		s->phase += step;
	}
	return out_n;
}

static int udp_bind_ephemeral(uint16_t *port_out) {
	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0) {
		return -1;
	}
	struct sockaddr_in a;
	memset(&a, 0, sizeof(a));
	a.sin_family = AF_INET;
	a.sin_addr.s_addr = htonl(INADDR_ANY);
	a.sin_port = 0;
	if (bind(fd, (struct sockaddr *)&a, sizeof(a)) != 0) {
		close(fd);
		return -1;
	}
	socklen_t len = sizeof(a);
	if (getsockname(fd, (struct sockaddr *)&a, &len) != 0) {
		close(fd);
		return -1;
	}
	if (port_out) {
		*port_out = ntohs(a.sin_port);
	}
	return fd;
}

static int64_t now_ns(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}

static double volume_pct_to_airplay_db(int pct) {
	if (pct <= 0) {
		return -144.0;
	}
	if (pct >= 100) {
		return 0.0;
	}
	return -30.0 + ((double)pct / 100.0) * 30.0;
}

static void airplay2_send_volume(airplay_conn_t *conn, const char *rtsp_uri, int pct) {
	char body[64];
	int bl = snprintf(body, sizeof(body), "volume: %.6f\r\n", volume_pct_to_airplay_db(pct));
	if (bl > 0) {
		airplay_rtsp_request(conn, "SET_PARAMETER", rtsp_uri, "text/parameters", NULL, (const uint8_t *)body,
							 (size_t)bl, NULL);
	}
}

static void airplay2_send_flush(airplay_conn_t *conn, const char *rtsp_uri, uint16_t seq, uint32_t rtp_ts) {
	char hdr[96];
	snprintf(hdr, sizeof(hdr), "RTP-Info: seq=%u;rtptime=%u\r\n", (unsigned)seq, (unsigned)rtp_ts);
	airplay_rtsp_request(conn, "FLUSH", rtsp_uri, NULL, hdr, NULL, 0, NULL);
}

static void airplay2_send_progress(airplay_conn_t *conn, const char *rtsp_uri, uint32_t rtp_ts, double pos_sec,
								   double dur_sec) {
	if (dur_sec <= 0.1) {
		return;
	}
	if (pos_sec < 0.0) {
		pos_sec = 0.0;
	}
	if (pos_sec > dur_sec) {
		pos_sec = dur_sec;
	}
	uint32_t pos_samples = (uint32_t)(pos_sec * 44100.0);
	uint32_t dur_samples = (uint32_t)(dur_sec * 44100.0);
	uint32_t rtp_start = rtp_ts - pos_samples;
	uint32_t rtp_end = rtp_start + dur_samples;

	char hdr[96], body[96];
	snprintf(hdr, sizeof(hdr), "RTP-Info: rtptime=%u\r\n", (unsigned)rtp_ts);
	int bl = snprintf(body, sizeof(body), "progress: %u/%u/%u\r\n", (unsigned)rtp_start, (unsigned)rtp_ts,
					  (unsigned)rtp_end);
	if (bl > 0) {
		airplay_rtsp_request(conn, "SET_PARAMETER", rtsp_uri, "text/parameters", hdr, (const uint8_t *)body,
							 (size_t)bl, NULL);
	}
}

static void airplay2_send_now_playing(airplay_conn_t *conn, const char *rtsp_uri, const char *filepath,
									  const song_metadata_t *meta, uint32_t rtp_ts, double pos_sec, double dur_sec) {
	char hdr[96];
	snprintf(hdr, sizeof(hdr), "RTP-Info: rtptime=%u\r\n", (unsigned)rtp_ts);

	// Derive a friendly fallback title from the filename if tags are absent.
	char fallback_title[128] = "Track";
	if (filepath && filepath[0]) {
		const char *base = strrchr(filepath, '/');
		base = base ? base + 1 : filepath;
		snprintf(fallback_title, sizeof(fallback_title), "%.*s", (int)sizeof(fallback_title) - 1, base);
		char *dot = strrchr(fallback_title, '.');
		if (dot && dot > fallback_title) {
			*dot = '\0';
		}
	}
	const char *title = (meta && meta->title[0]) ? meta->title : fallback_title;
	const char *artist = (meta && meta->artist[0]) ? meta->artist : "";
	const char *album = (meta && meta->album[0]) ? meta->album : "";
	uint32_t dur_ms = dur_sec > 0.0 ? (uint32_t)(dur_sec * 1000.0) : 0;

	// 1. DMAP metadata (title, artist, album, duration).
	uint8_t dmap[1024];
	size_t dlen = airplay_build_dmap_metadata(title, artist, album, dur_ms, dmap, sizeof(dmap));
	if (dlen > 0) {
		airplay_http_resp_t rm;
		if (airplay_rtsp_request(conn, "SET_PARAMETER", rtsp_uri, "application/x-dmap-tagged", hdr, dmap, dlen, &rm)) {
			fprintf(stderr, "tvcast-ap2: SET_PARAMETER dmap -> %d (%s - %s)\n", rm.status, artist, title);
			airplay_resp_free(&rm);
		}
	}

	// 2. Embedded / folder album artwork (JPEG / PNG, or image/none to clear).
	albumart_t art;
	memset(&art, 0, sizeof(art));
	if (filepath && filepath[0] && albumart_load_for_file(filepath, &art) && art.data && art.size > 0 &&
		art.size <= 1048576) {
		const char *ctype = "image/jpeg";
		if (art.size >= 4 && art.data[0] == 0x89 && art.data[1] == 'P' && art.data[2] == 'N' && art.data[3] == 'G') {
			ctype = "image/png";
		}
		airplay_http_resp_t ra;
		if (airplay_rtsp_request(conn, "SET_PARAMETER", rtsp_uri, ctype, hdr, art.data, art.size, &ra)) {
			fprintf(stderr, "tvcast-ap2: SET_PARAMETER %s (%zu bytes) -> %d\n", ctype, art.size, ra.status);
			airplay_resp_free(&ra);
		}
	} else {
		airplay_rtsp_request(conn, "SET_PARAMETER", rtsp_uri, "image/none", hdr, NULL, 0, NULL);
	}
	albumart_free(&art);

	// 3. Playback timeline / progress bar.
	airplay2_send_progress(conn, rtsp_uri, rtp_ts, pos_sec, dur_sec);
}

// --- Lightweight mDNS DACP responder (iTunes_Ctrl_<DACP-ID>._dacp._tcp.local) ---

static size_t dns_put_labels(uint8_t *dst, size_t cap, size_t pos, const char *name) {
	const char *p = name;
	while (*p) {
		const char *dot = strchr(p, '.');
		size_t len = dot ? (size_t)(dot - p) : strlen(p);
		if (len == 0 || len > 63 || pos + 1 + len >= cap) {
			return 0;
		}
		dst[pos++] = (uint8_t)len;
		memcpy(dst + pos, p, len);
		pos += len;
		p = dot ? dot + 1 : p + len;
	}
	if (pos >= cap) {
		return 0;
	}
	dst[pos++] = 0;
	return pos;
}

static size_t dns_put_rr(uint8_t *dst, size_t cap, size_t pos, const char *name, uint16_t type, uint16_t cls,
						 uint32_t ttl, const uint8_t *rdata, uint16_t rdlen) {
	pos = dns_put_labels(dst, cap, pos, name);
	if (pos == 0 || pos + 10 + rdlen > cap) {
		return 0;
	}
	dst[pos++] = (uint8_t)(type >> 8);
	dst[pos++] = (uint8_t)(type & 0xFF);
	dst[pos++] = (uint8_t)(cls >> 8);
	dst[pos++] = (uint8_t)(cls & 0xFF);
	dst[pos++] = (uint8_t)(ttl >> 24);
	dst[pos++] = (uint8_t)(ttl >> 16);
	dst[pos++] = (uint8_t)(ttl >> 8);
	dst[pos++] = (uint8_t)(ttl & 0xFF);
	dst[pos++] = (uint8_t)(rdlen >> 8);
	dst[pos++] = (uint8_t)(rdlen & 0xFF);
	memcpy(dst + pos, rdata, rdlen);
	return pos + rdlen;
}

static void dacp_mdns_send_announce(int fd, const char *dacp_id, const char *ip_str, uint16_t port) {
	if (fd < 0 || !dacp_id || !dacp_id[0] || !ip_str || !ip_str[0] || port == 0) {
		return;
	}
	struct in_addr ip4;
	if (inet_pton(AF_INET, ip_str, &ip4) != 1) {
		return;
	}
	char inst[96], host[64];
	snprintf(inst, sizeof(inst), "iTunes_Ctrl_%.16s._dacp._tcp.local", dacp_id);
	snprintf(host, sizeof(host), "hiby-%.8s.local", dacp_id);

	uint8_t pkt[512];
	memset(pkt, 0, 12);
	pkt[2] = 0x84; // QR=1, AA=1 (authoritative mDNS response)
	pkt[7] = 4;    // ANCOUNT = 4 (PTR, SRV, TXT, A)
	size_t pos = 12;

	// 1. PTR: _dacp._tcp.local -> iTunes_Ctrl_<DACP-ID>._dacp._tcp.local
	uint8_t ptr_rd[128];
	size_t ptr_len = dns_put_labels(ptr_rd, sizeof(ptr_rd), 0, inst);
	if (ptr_len == 0) {
		return;
	}
	pos = dns_put_rr(pkt, sizeof(pkt), pos, "_dacp._tcp.local", 12, 0x0001, 120, ptr_rd, (uint16_t)ptr_len);
	if (pos == 0) {
		return;
	}

	// 2. SRV: inst -> host:port
	uint8_t srv_rd[128];
	memset(srv_rd, 0, 6);
	srv_rd[4] = (uint8_t)(port >> 8);
	srv_rd[5] = (uint8_t)(port & 0xFF);
	size_t srv_len = dns_put_labels(srv_rd, sizeof(srv_rd), 6, host);
	if (srv_len == 0) {
		return;
	}
	pos = dns_put_rr(pkt, sizeof(pkt), pos, inst, 33, 0x8001, 120, srv_rd, (uint16_t)srv_len);
	if (pos == 0) {
		return;
	}

	// 3. TXT: txtvers=1, Ver=131075, DbId=<DACP-ID>, OSsi=0x1F5
	uint8_t txt_rd[96];
	size_t tpos = 0;
	char dbid[32];
	snprintf(dbid, sizeof(dbid), "DbId=%.16s", dacp_id);
	const char *kvs[] = {"txtvers=1", "Ver=131075", dbid, "OSsi=0x1F5"};
	for (int i = 0; i < 4; i++) {
		size_t l = strlen(kvs[i]);
		if (tpos + 1 + l < sizeof(txt_rd)) {
			txt_rd[tpos++] = (uint8_t)l;
			memcpy(txt_rd + tpos, kvs[i], l);
			tpos += l;
		}
	}
	pos = dns_put_rr(pkt, sizeof(pkt), pos, inst, 16, 0x8001, 120, txt_rd, (uint16_t)tpos);
	if (pos == 0) {
		return;
	}

	// 4. A: host -> ip4
	pos = dns_put_rr(pkt, sizeof(pkt), pos, host, 1, 0x8001, 120, (const uint8_t *)&ip4.s_addr, 4);
	if (pos == 0) {
		return;
	}

	struct sockaddr_in dst;
	memset(&dst, 0, sizeof(dst));
	dst.sin_family = AF_INET;
	dst.sin_port = htons(5353);
	inet_pton(AF_INET, "224.0.0.251", &dst.sin_addr);
	sendto(fd, pkt, pos, 0, (struct sockaddr *)&dst, sizeof(dst));
}

static int dacp_mdns_open(const char *ip_str) {
	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0) {
		return -1;
	}
	int one = 1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#ifdef SO_REUSEPORT
	setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one));
#endif
	struct sockaddr_in bind_addr;
	memset(&bind_addr, 0, sizeof(bind_addr));
	bind_addr.sin_family = AF_INET;
	bind_addr.sin_addr.s_addr = htonl(INADDR_ANY);
	bind_addr.sin_port = htons(5353);
	if (bind(fd, (struct sockaddr *)&bind_addr, sizeof(bind_addr)) == 0) {
		struct ip_mreq mreq;
		memset(&mreq, 0, sizeof(mreq));
		inet_pton(AF_INET, "224.0.0.251", &mreq.imr_multiaddr);
		if (ip_str && ip_str[0]) {
			inet_pton(AF_INET, ip_str, &mreq.imr_interface);
		}
		setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq));
	}
	unsigned char ttl = 255;
	setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));
	if (ip_str && ip_str[0]) {
		struct in_addr iface;
		if (inet_pton(AF_INET, ip_str, &iface) == 1) {
			setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &iface, sizeof(iface));
		}
	}
	int fl = fcntl(fd, F_GETFL, 0);
	if (fl >= 0) {
		fcntl(fd, F_SETFL, fl | O_NONBLOCK);
	}
	return fd;
}

static void airplay2_parse_event_cmd(const uint8_t *body, size_t len) {
	if (!body || len == 0) {
		return;
	}
	if (memmem(body, len, "togglePlayPause", 15) || memmem(body, len, "playpause", 9)) {
		tvcast_post_remote_cmd(TVCAST_REMOTE_PLAYPAUSE);
	} else if (memmem(body, len, "nextTrack", 9) || memmem(body, len, "nextitem", 8)) {
		tvcast_post_remote_cmd(TVCAST_REMOTE_NEXT);
	} else if (memmem(body, len, "previousTrack", 13) || memmem(body, len, "previtem", 8)) {
		tvcast_post_remote_cmd(TVCAST_REMOTE_PREV);
	} else if (memmem(body, len, "pause", 5)) {
		tvcast_post_remote_cmd(TVCAST_REMOTE_PAUSE);
	} else if (memmem(body, len, "play", 4)) {
		tvcast_post_remote_cmd(TVCAST_REMOTE_PLAY);
	} else if (memmem(body, len, "stop", 4)) {
		tvcast_post_remote_cmd(TVCAST_REMOTE_STOP);
	}
}

static void handle_ntp_timing_req(int tfd) {
	uint8_t req[64];
	struct sockaddr_in peer;
	socklen_t plen = sizeof(peer);
	ssize_t n = recvfrom(tfd, req, sizeof(req), 0, (struct sockaddr *)&peer, &plen);
	if (n < 32 || req[1] != 0xD2) {
		return;
	}
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	uint32_t sec = (uint32_t)((uint64_t)ts.tv_sec + 2208988800ULL);
	uint32_t frac = (uint32_t)(((uint64_t)ts.tv_nsec << 32) / 1000000000ULL);

	uint8_t resp[32];
	resp[0] = 0x80;
	resp[1] = 0xD3;
	resp[2] = 0x00;
	resp[3] = 0x07;
	memset(resp + 4, 0, 4);
	memcpy(resp + 8, req + 24, 8); // originate timestamp
	resp[16] = (uint8_t)(sec >> 24);
	resp[17] = (uint8_t)(sec >> 16);
	resp[18] = (uint8_t)(sec >> 8);
	resp[19] = (uint8_t)(sec & 0xFF);
	resp[20] = (uint8_t)(frac >> 24);
	resp[21] = (uint8_t)(frac >> 16);
	resp[22] = (uint8_t)(frac >> 8);
	resp[23] = (uint8_t)(frac & 0xFF);
	memcpy(resp + 24, resp + 16, 8);
	sendto(tfd, resp, sizeof(resp), 0, (struct sockaddr *)&peer, plen);
}

#define AP2_RETX_SLOTS 64
typedef struct {
	uint16_t seq;
	uint8_t data[12 + 1420 + 16 + 8];
	size_t len;
} ap2_retx_pkt_t;

static void run_airplay2_rtsp_audio(airplay_conn_t *conn, const tvcast_device_t *dev, const char *session_id) {
	uint16_t local_ctrl_port = 0, local_timing_port = 0;
	int ctrl_fd = udp_bind_ephemeral(&local_ctrl_port);
	int timing_fd = udp_bind_ephemeral(&local_timing_port);
	int data_fd = socket(AF_INET, SOCK_DGRAM, 0);
	int dacp_mdns_fd = dacp_mdns_open(local_ip);
	airplay_conn_t event_conn;
	memset(&event_conn, 0, sizeof(event_conn));
	event_conn.fd = -1;
	ap2_retx_pkt_t *retx_ring = NULL;
	ap_pcm_src_t pcm;
	memset(&pcm, 0, sizeof(pcm));
	double cur_dur = 0.0;

	if (ctrl_fd < 0 || timing_fd < 0 || data_fd < 0) {
		pthread_mutex_lock(&state_lock);
		snprintf(sess_error, sizeof(sess_error), "%s", tr("connection_failed"));
		pthread_mutex_unlock(&state_lock);
		goto cleanup;
	}

	uint32_t sid_num = (uint32_t)(now_ms() & 0x7FFFFFFF) | 0x10000u;
	char rtsp_uri[128];
	snprintf(rtsp_uri, sizeof(rtsp_uri), "rtsp://%s/%u", local_ip, (unsigned)sid_num);

	// Build a stable deviceID MAC-style string.
	char dev_mac[24] = "AA:BB:CC:DD:EE:FF";
	if (strlen(session_id) >= 12) {
		snprintf(dev_mac, sizeof(dev_mac), "%c%c:%c%c:%c%c:%c%c:%c%c:%c%c", toupper((unsigned char)session_id[0]),
				 toupper((unsigned char)session_id[1]), toupper((unsigned char)session_id[2]),
				 toupper((unsigned char)session_id[3]), toupper((unsigned char)session_id[4]),
				 toupper((unsigned char)session_id[5]), toupper((unsigned char)session_id[6]),
				 toupper((unsigned char)session_id[7]), toupper((unsigned char)session_id[9]),
				 toupper((unsigned char)session_id[10]), toupper((unsigned char)session_id[11]),
				 toupper((unsigned char)session_id[12]));
	}

	// SETUP Phase 1: try timingProtocol="None", fallback to "NTP" if rejected.
	uint8_t sbuf[1024];
	size_t slen = airplay_build_setup1_bplist(dev_mac, session_id, "None", 0, sbuf, sizeof(sbuf));
	airplay_http_resp_t r1;
	memset(&r1, 0, sizeof(r1));
	bool s1_ok = slen > 0 && airplay_rtsp_request(conn, "SETUP", rtsp_uri, "application/x-apple-binary-plist", NULL,
												  sbuf, slen, &r1);
	fprintf(stderr, "tvcast-ap2: SETUP phase 1 (None) -> %d (ok=%d)\n", r1.status, s1_ok ? 1 : 0);
	if (!s1_ok || r1.status < 200 || r1.status >= 300) {
		airplay_resp_free(&r1);
		slen = airplay_build_setup1_bplist(dev_mac, session_id, "NTP", local_timing_port, sbuf, sizeof(sbuf));
		s1_ok = slen > 0 && airplay_rtsp_request(conn, "SETUP", rtsp_uri, "application/x-apple-binary-plist", NULL,
												 sbuf, slen, &r1);
		fprintf(stderr, "tvcast-ap2: SETUP phase 1 (NTP) -> %d (ok=%d)\n", r1.status, s1_ok ? 1 : 0);
	}
	if (!s1_ok || r1.status < 200 || r1.status >= 300) {
		int st = r1.status;
		airplay_resp_free(&r1);
		pthread_mutex_lock(&state_lock);
		if (st > 0) {
			snprintf(sess_error, sizeof(sess_error), "AirPlay SETUP1 %d", st);
		} else {
			snprintf(sess_error, sizeof(sess_error), "%s", tr("connection_failed"));
		}
		pthread_mutex_unlock(&state_lock);
		goto cleanup;
	}
	airplay_setup_ports_t p1;
	memset(&p1, 0, sizeof(p1));
	if (r1.body && r1.body_len > 0) {
		airplay_parse_setup_resp(r1.body, r1.body_len, &p1);
	}
	airplay_resp_free(&r1);
	fprintf(stderr, "tvcast-ap2: phase 1 eventPort=%u timingPort=%u\n", (unsigned)p1.event_port,
			(unsigned)p1.timing_port);

	if (p1.event_port > 0) {
		int efd = tcp_connect_timeout(dev->ip, p1.event_port, 2000);
		if (efd >= 0) {
			struct timeval etv = {.tv_sec = 2, .tv_usec = 0};
			setsockopt(efd, SOL_SOCKET, SO_RCVTIMEO, &etv, sizeof(etv));
			setsockopt(efd, SOL_SOCKET, SO_SNDTIMEO, &etv, sizeof(etv));
			airplay_conn_init(&event_conn, efd, dev->ip, p1.event_port, session_id);
			if (conn->encrypted && conn->shared_secret_len > 0) {
				uint8_t ev_wk[32], ev_rk[32];
				ap_hap_derive_event_keys(conn->shared_secret, conn->shared_secret_len, ev_wk, ev_rk);
				airplay_conn_enable_encryption(&event_conn, ev_wk, ev_rk);
			}
		}
	}

	// Announce our DACP remote server so the TV remote (Play/Pause/Next/Prev) can control HiBy.
	dacp_mdns_send_announce(dacp_mdns_fd, conn->dacp_id, local_ip, http_port);

	// SETUP Phase 2: negotiate realtime ALAC audio stream (type=96, ct=2, audioFormat=0x40000, shk).
	uint8_t shk[32];
	int rfd = open("/dev/urandom", O_RDONLY);
	if (rfd >= 0) {
		ssize_t unused = read(rfd, shk, sizeof(shk));
		(void)unused;
		close(rfd);
	} else {
		for (int i = 0; i < 32; i++) {
			shk[i] = (uint8_t)(i * 43 + 9);
		}
	}

	slen = airplay_build_setup2_bplist(shk, local_ctrl_port, (uint64_t)sid_num, sbuf, sizeof(sbuf));
	airplay_http_resp_t r2;
	memset(&r2, 0, sizeof(r2));
	bool s2_ok = slen > 0 && airplay_rtsp_request(conn, "SETUP", rtsp_uri, "application/x-apple-binary-plist", NULL,
												  sbuf, slen, &r2);
	fprintf(stderr, "tvcast-ap2: SETUP phase 2 -> %d (ok=%d)\n", r2.status, s2_ok ? 1 : 0);
	if (!s2_ok || r2.status < 200 || r2.status >= 300) {
		int st = r2.status;
		airplay_resp_free(&r2);
		pthread_mutex_lock(&state_lock);
		if (st > 0) {
			snprintf(sess_error, sizeof(sess_error), "AirPlay SETUP2 %d", st);
		} else {
			snprintf(sess_error, sizeof(sess_error), "%s", tr("connection_failed"));
		}
		pthread_mutex_unlock(&state_lock);
		goto cleanup;
	}
	airplay_setup_ports_t p2;
	memset(&p2, 0, sizeof(p2));
	if (r2.body && r2.body_len > 0) {
		airplay_parse_setup_resp(r2.body, r2.body_len, &p2);
	}
	airplay_resp_free(&r2);
	fprintf(stderr, "tvcast-ap2: phase 2 dataPort=%u controlPort=%u\n", (unsigned)p2.data_port,
			(unsigned)p2.control_port);
	if (p2.data_port == 0) {
		pthread_mutex_lock(&state_lock);
		snprintf(sess_error, sizeof(sess_error), "AirPlay no dataPort");
		pthread_mutex_unlock(&state_lock);
		goto cleanup;
	}

	// RECORD: tell receiver to begin accepting audio packets.
	airplay_http_resp_t rrec;
	memset(&rrec, 0, sizeof(rrec));
	bool rec_ok = airplay_rtsp_request(conn, "RECORD", rtsp_uri, NULL, NULL, NULL, 0, &rrec);
	fprintf(stderr, "tvcast-ap2: RECORD -> %d (ok=%d)\n", rrec.status, rec_ok ? 1 : 0);
	int rec_st = rrec.status;
	airplay_resp_free(&rrec);
	if (!rec_ok || rec_st < 200 || rec_st >= 300) {
		pthread_mutex_lock(&state_lock);
		if (rec_st > 0) {
			snprintf(sess_error, sizeof(sess_error), "AirPlay RECORD %d", rec_st);
		} else {
			snprintf(sess_error, sizeof(sess_error), "%s", tr("connection_failed"));
		}
		pthread_mutex_unlock(&state_lock);
		goto cleanup;
	}

	int init_vol = 50;
	pthread_mutex_lock(&state_lock);
	init_vol = pb_volume;
	sess_state = TVCAST_STATE_CONNECTED;
	sess_error[0] = '\0';
	pthread_mutex_unlock(&state_lock);
	airplay2_send_volume(conn, rtsp_uri, init_vol);

	struct sockaddr_in data_dst, ctrl_dst;
	memset(&data_dst, 0, sizeof(data_dst));
	data_dst.sin_family = AF_INET;
	data_dst.sin_port = htons(p2.data_port);
	inet_pton(AF_INET, dev->ip, &data_dst.sin_addr);

	memset(&ctrl_dst, 0, sizeof(ctrl_dst));
	ctrl_dst.sin_family = AF_INET;
	ctrl_dst.sin_port = htons(p2.control_port ? p2.control_port : p2.data_port);
	inet_pton(AF_INET, dev->ip, &ctrl_dst.sin_addr);

	retx_ring = calloc(AP2_RETX_SLOTS, sizeof(*retx_ring));

	uint16_t seq = 1;
	uint32_t rtp_ts = 11025;
	uint32_t ssrc = sid_num ^ 0xA1B2C3D4u;
	uint64_t nonce_ctr = 0;
	bool playing = false;
	bool first_pkt = true;
	int pkts_since_sync = 0;
	int64_t next_pkt_ns = 0;
	int64_t last_feedback_ms = now_ms();
	const int64_t PKT_INTERVAL_NS = 7981859LL; // 352 / 44100 seconds

	for (;;) {
		pending_cmds_t c;
		take_pending_cmds(&c);
		if (c.do_disconnect) {
			airplay_rtsp_request(conn, "TEARDOWN", rtsp_uri, NULL, NULL, NULL, 0, NULL);
			break;
		}

		if (c.do_load) {
			if (playing) {
				airplay2_send_flush(conn, rtsp_uri, seq, rtp_ts);
			}
			if (ap_pcm_open(&pcm, c.load_path, c.load_pos)) {
				playing = !c.load_paused;
				first_pkt = true;
				pkts_since_sync = 0;
				next_pkt_ns = now_ns();
				cur_dur = pcm.total_frames > 0 && pcm.src_rate > 0
							  ? (double)pcm.total_frames / (double)pcm.src_rate
							  : 0.0;
				double start_p = c.load_pos > 0 ? c.load_pos : 0.0;
				pthread_mutex_lock(&state_lock);
				sess_error[0] = '\0';
				pb_status = c.load_paused ? AUDIO_STATUS_PAUSED : AUDIO_STATUS_PLAYING;
				pb_pos = start_p;
				pb_dur = cur_dur;
				pb_pos_ts = now_ms();
				pb_completed = false;
				pthread_mutex_unlock(&state_lock);

				// Push title, artist, album, cover art, and timeline bar to the TV screen.
				airplay2_send_now_playing(conn, rtsp_uri, c.load_path, &c.load_meta, rtp_ts, start_p, cur_dur);
				dacp_mdns_send_announce(dacp_mdns_fd, conn->dacp_id, local_ip, http_port);
			} else {
				playing = false;
				cur_dur = 0.0;
				pthread_mutex_lock(&state_lock);
				snprintf(sess_error, sizeof(sess_error), "%s", tr("tvcast_unsupported_format"));
				pb_status = AUDIO_STATUS_STOPPED;
				pthread_mutex_unlock(&state_lock);
			}
		}

		if (c.do_pause) {
			if (playing) {
				airplay2_send_flush(conn, rtsp_uri, seq, rtp_ts);
			}
			playing = false;
		}
		if (c.do_play) {
			if (pcm.open) {
				playing = true;
				first_pkt = true;
				pkts_since_sync = 0;
				next_pkt_ns = now_ns();
				double p = pcm.src_rate > 0 ? (double)pcm.read_frames / (double)pcm.src_rate : 0.0;
				airplay2_send_progress(conn, rtsp_uri, rtp_ts, p, cur_dur);
			}
		}
		if (c.do_stop) {
			if (playing) {
				airplay2_send_flush(conn, rtsp_uri, seq, rtp_ts);
			}
			playing = false;
			cur_dur = 0.0;
			ap_pcm_close(&pcm);
		}
		if (c.do_seek && pcm.open) {
			airplay2_send_flush(conn, rtsp_uri, seq, rtp_ts);
			ap_pcm_seek(&pcm, c.seek_pos);
			first_pkt = true;
			pkts_since_sync = 0;
			next_pkt_ns = now_ns();
			airplay2_send_progress(conn, rtsp_uri, rtp_ts, c.seek_pos, cur_dur);
		}
		if (c.do_vol) {
			airplay2_send_volume(conn, rtsp_uri, c.vol_val);
		}

		// Periodic POST /feedback keepalive (every 2 seconds).
		int64_t t_ms = now_ms();
		if (t_ms - last_feedback_ms >= 2000) {
			last_feedback_ms = t_ms;
			airplay_http_resp_t fb;
			if (!airplay_rtsp_request(conn, "POST", "/feedback", NULL, NULL, NULL, 0, &fb)) {
				fprintf(stderr, "tvcast-ap2: POST /feedback transport error, disconnecting\n");
				break;
			}
			airplay_resp_free(&fb);
		}

		// Send one paced 352-frame ALAC RTP packet when due.
		if (playing && pcm.open) {
			int64_t t_ns = now_ns();
			if (next_pkt_ns == 0 || t_ns - next_pkt_ns > 150000000LL) {
				next_pkt_ns = t_ns; // resync clock after pause or stall
			}
			if (t_ns >= next_pkt_ns) {
				int16_t frame_pcm[352 * 2];
				bool eof = false;
				int got = ap_pcm_read_44k(&pcm, frame_pcm, &eof);
				if (got > 0) {
					if (got < 352) {
						memset(frame_pcm + got * 2, 0, (size_t)(352 - got) * 4);
					}
					if (first_pkt || pkts_since_sync >= 125) {
						uint8_t sync[20];
						airplay_build_rtcp_sync(first_pkt, rtp_ts - 11025u, rtp_ts, sync);
						sendto(ctrl_fd, sync, sizeof(sync), 0, (struct sockaddr *)&ctrl_dst, sizeof(ctrl_dst));
						pkts_since_sync = 0;
					}
					uint8_t alac[1424];
					size_t alen = airplay_pack_alac_verbatim(frame_pcm, 352, alac, sizeof(alac));
					uint8_t rtp[12 + 1424 + 16 + 8];
					size_t rlen = airplay_build_rtp_packet(shk, seq, rtp_ts, ssrc, first_pkt, nonce_ctr++, alac,
														   alen, rtp, sizeof(rtp));
					if (rlen > 0) {
						sendto(data_fd, rtp, rlen, 0, (struct sockaddr *)&data_dst, sizeof(data_dst));
						if (retx_ring && rlen <= sizeof(retx_ring[0].data)) {
							ap2_retx_pkt_t *slot = &retx_ring[seq & (AP2_RETX_SLOTS - 1)];
							slot->seq = seq;
							memcpy(slot->data, rtp, rlen);
							slot->len = rlen;
						}
					}
					seq++;
					rtp_ts += 352;
					first_pkt = false;
					pkts_since_sync++;
					next_pkt_ns += PKT_INTERVAL_NS;

					// Periodically sync progress back to UI state (~4 Hz).
					if ((seq & 31) == 0 && pcm.src_rate > 0) {
						double pos = (double)pcm.read_frames / (double)pcm.src_rate;
						pthread_mutex_lock(&state_lock);
						pb_pos = pos;
						pb_pos_ts = now_ms();
						pthread_mutex_unlock(&state_lock);
					}
				}
				if (eof) {
					playing = false;
					ap_pcm_close(&pcm);
					pthread_mutex_lock(&state_lock);
					pb_status = AUDIO_STATUS_STOPPED;
					pb_completed = true;
					pthread_mutex_unlock(&state_lock);
				}
			}
		}

		// Compute poll timeout: wait until next RTP packet if playing, else 150 ms.
		int wait_ms = 150;
		if (playing && pcm.open) {
			int64_t rem_ns = next_pkt_ns - now_ns();
			if (rem_ns <= 0) {
				wait_ms = 0;
			} else {
				wait_ms = (int)(rem_ns / 1000000LL);
				if (wait_ms > 10) {
					wait_ms = 10;
				}
			}
		}

		struct pollfd pfds[5];
		int nfds = 0;
		pfds[nfds++] = (struct pollfd){.fd = wake_pipe[0], .events = POLLIN};
		int ci = nfds;
		pfds[nfds++] = (struct pollfd){.fd = ctrl_fd, .events = POLLIN};
		int ti = nfds;
		pfds[nfds++] = (struct pollfd){.fd = timing_fd, .events = POLLIN};
		int ei = -1;
		if (event_conn.fd >= 0) {
			ei = nfds;
			pfds[nfds++] = (struct pollfd){.fd = event_conn.fd, .events = POLLIN};
		}
		int mi = -1;
		if (dacp_mdns_fd >= 0) {
			mi = nfds;
			pfds[nfds++] = (struct pollfd){.fd = dacp_mdns_fd, .events = POLLIN};
		}

		if (poll(pfds, (nfds_t)nfds, wait_ms) > 0) {
			if (pfds[0].revents & POLLIN) {
				drain_wake();
			}
			if (pfds[ci].revents & POLLIN) {
				uint8_t cbuf[64];
				struct sockaddr_in peer;
				socklen_t plen = sizeof(peer);
				ssize_t n = recvfrom(ctrl_fd, cbuf, sizeof(cbuf), 0, (struct sockaddr *)&peer, &plen);
				// RTCP retransmit request: 0x80 0xD5 <seq_hi> <seq_lo> <cnt_hi> <cnt_lo>
				if (n >= 8 && cbuf[1] == 0xD5 && retx_ring) {
					uint16_t rseq = (uint16_t)((cbuf[4] << 8) | cbuf[5]);
					uint16_t rcnt = (uint16_t)((cbuf[6] << 8) | cbuf[7]);
					if (rcnt > 16) {
						rcnt = 16;
					}
					for (uint16_t k = 0; k < rcnt; k++) {
						uint16_t want = (uint16_t)(rseq + k);
						ap2_retx_pkt_t *slot = &retx_ring[want & (AP2_RETX_SLOTS - 1)];
						if (slot->len > 0 && slot->seq == want) {
							uint8_t rp[4 + 12 + 1420 + 16 + 8];
							rp[0] = 0x80;
							rp[1] = 0xD6;
							rp[2] = (uint8_t)(want >> 8);
							rp[3] = (uint8_t)(want & 0xFF);
							memcpy(rp + 4, slot->data, slot->len);
							sendto(ctrl_fd, rp, 4 + slot->len, 0, (struct sockaddr *)&peer, plen);
						}
					}
				}
			}
			if (pfds[ti].revents & POLLIN) {
				handle_ntp_timing_req(timing_fd);
			}
			if (ei >= 0 && (pfds[ei].revents & (POLLIN | POLLHUP | POLLERR))) {
				char epath[128] = "";
				uint8_t *ebody = NULL;
				size_t elen = 0;
				if (airplay_handle_incoming_event(&event_conn, epath, sizeof(epath), &ebody, &elen)) {
					fprintf(stderr, "tvcast-ap2: event %s (%zu bytes)\n", epath, elen);
					if (ebody && elen > 0) {
						airplay2_parse_event_cmd(ebody, elen);
					}
					free(ebody);
				} else {
					free(ebody);
					close(event_conn.fd);
					event_conn.fd = -1;
				}
			}
			if (mi >= 0 && (pfds[mi].revents & POLLIN)) {
				uint8_t qbuf[1024];
				ssize_t n = recv(dacp_mdns_fd, qbuf, sizeof(qbuf), 0);
				// If a device queries for _dacp._tcp or our iTunes_Ctrl_<DACP-ID>, reply immediately.
				if (n > 12 && (qbuf[2] & 0x80) == 0 &&
					(memmem(qbuf, (size_t)n, "_dacp", 5) || memmem(qbuf, (size_t)n, "iTunes_Ctrl_", 12))) {
					dacp_mdns_send_announce(dacp_mdns_fd, conn->dacp_id, local_ip, http_port);
				}
			}
		}
	}

cleanup:
	ap_pcm_close(&pcm);
	free(retx_ring);
	if (dacp_mdns_fd >= 0) {
		close(dacp_mdns_fd);
	}
	if (event_conn.fd >= 0) {
		close(event_conn.fd);
	}
	if (ctrl_fd >= 0) {
		close(ctrl_fd);
	}
	if (timing_fd >= 0) {
		close(timing_fd);
	}
	if (data_fd >= 0) {
		close(data_fd);
	}
}

static void run_airplay_session(const tvcast_device_t *dev) {
	static const char *AP_PROTO_HDR = "X-Apple-ProtocolVersion: 1\r\n";

	char session_id[40];
	make_uuid_v4(session_id);

	airplay_conn_t conn;
	memset(&conn, 0, sizeof(conn));
	conn.fd = -1;

	airplay_conn_t rev_conn;
	memset(&rev_conn, 0, sizeof(rev_conn));
	rev_conn.fd = -1;

	if (!airplay_reconnect(&conn, dev, session_id)) {
		pthread_mutex_lock(&state_lock);
		snprintf(sess_error, sizeof(sess_error), "%s", tr("connection_failed"));
		pthread_mutex_unlock(&state_lock);
		return;
	}

	airplay_hap_creds_t creds;
	memset(&creds, 0, sizeof(creds));
	bool used_pair_verify = false;
	bool pin_advertised = (dev->ap_flags & (0x08u | 0x200u)) != 0;

	if (dev->ap_needs_hap || pin_advertised) {
		if (!airplay_authenticate_hap(&conn, dev, session_id, !pin_advertised, &creds, &used_pair_verify)) {
			goto out;
		}
	} else {
		airplay_http_resp_t probe;
		if (!airplay_http_request(&conn, "GET", "/playback-info", NULL, AP_PROTO_HDR, NULL, 0, &probe)) {
			pthread_mutex_lock(&state_lock);
			snprintf(sess_error, sizeof(sess_error), "%s", tr("connection_failed"));
			pthread_mutex_unlock(&state_lock);
			goto out;
		}
		int pst = probe.status;
		airplay_resp_free(&probe);
		if (pst == 403 || pst == 470 || pst == 401) {
			if (!airplay_authenticate_hap(&conn, dev, session_id, true, &creds, &used_pair_verify)) {
				goto out;
			}
		}
	}

	// AirPlay 2 (HAP-encrypted) devices — including Roku TV, Apple TV, HomePod, Sonos,
	// and modern Smart TVs — stream audio via RTSP SETUP + RECORD + encrypted RTP ALAC.
	if (conn.encrypted) {
		run_airplay2_rtsp_audio(&conn, dev, session_id);
		goto out;
	}

	// Open the PTTH/1.0 reverse event channel (keeps AirPlay 2 sessions alive on Roku TV / Apple TV).
	if (airplay_reconnect(&rev_conn, dev, session_id)) {
		bool rev_auth = true;
		int rst = 0;
		uint8_t rtlv = 0;
		if (conn.encrypted) {
			if (used_pair_verify && creds.valid) {
				rev_auth = airplay_hap_pair_verify(&rev_conn, &creds, &rst, &rtlv);
			} else {
				rev_auth = airplay_hap_pair_transient(&rev_conn, "3939", &rst, &rtlv);
			}
		}
		if (!rev_auth || !airplay_start_reverse(&rev_conn, &rst)) {
			fprintf(stderr, "tvcast-ap: reverse channel unavailable (auth=%d http=%d), continuing without\n",
					rev_auth ? 1 : 0, rst);
			close(rev_conn.fd);
			rev_conn.fd = -1;
		} else {
			fprintf(stderr, "tvcast-ap: reverse PTTH/1.0 channel active (http=%d)\n", rst);
		}
	}

	pthread_mutex_lock(&state_lock);
	sess_state = TVCAST_STATE_CONNECTED;
	sess_error[0] = '\0';
	pthread_mutex_unlock(&state_lock);

	int64_t last_poll = 0;
	bool was_playing = false;
	double pending_seek = -1.0;
	int64_t pending_seek_at = 0;

	for (;;) {
		pending_cmds_t c;
		take_pending_cmds(&c);
		if (c.do_disconnect) {
			airplay_http_request(&conn, "POST", "/stop", NULL, AP_PROTO_HDR, NULL, 0, NULL);
			break;
		}

		if (c.do_load) {
			const char *mime = mime_for_path(c.load_path);
			if (!mime) {
				pthread_mutex_lock(&state_lock);
				snprintf(sess_error, sizeof(sess_error), "%s", tr("tvcast_unsupported_format"));
				pb_status = AUDIO_STATUS_STOPPED;
				pthread_mutex_unlock(&state_lock);
			} else {
				uint32_t tok = http_set_media(c.load_path);
				const char *ext = file_ext(c.load_path);
				char media_url[256];
				snprintf(media_url, sizeof(media_url), "http://%s:%u/media/%u.%s", local_ip, (unsigned)http_port, tok,
						 ext[0] ? ext : "mp3");
				char track_uuid[40];
				make_uuid_v4(track_uuid);

				uint8_t bplist[512];
				size_t blen = airplay_build_play_bplist(media_url, 0.0, track_uuid, bplist, sizeof(bplist));
				airplay_http_resp_t r;
				memset(&r, 0, sizeof(r));
				bool ok = false;
				int last_st = 0;

				if (blen > 0 && airplay_http_request(&conn, "POST", "/play", "application/x-apple-binary-plist",
													 AP_PROTO_HDR, bplist, blen, &r)) {
					last_st = r.status;
					fprintf(stderr, "tvcast-ap: POST /play (bplist) -> HTTP %d (%s)\n", r.status, media_url);
					if (r.status >= 200 && r.status < 300) {
						ok = true;
					} else {
						airplay_resp_free(&r);
						char tparams[320];
						int tpl = snprintf(tparams, sizeof(tparams), "Content-Location: %s\r\nStart-Position: 0.0\r\n",
										   media_url);
						if (tpl > 0 && airplay_http_request(&conn, "POST", "/play", "text/parameters", AP_PROTO_HDR,
															(const uint8_t *)tparams, (size_t)tpl, &r)) {
							last_st = r.status;
							fprintf(stderr, "tvcast-ap: POST /play (text/parameters) -> HTTP %d\n", r.status);
							ok = (r.status >= 200 && r.status < 300);
						}
					}
					airplay_resp_free(&r);
				} else {
					fprintf(stderr, "tvcast-ap: POST /play transport error\n");
				}

				if (ok) {
					if (c.load_paused) {
						airplay_http_request(&conn, "POST", "/rate?value=0.000000", NULL, AP_PROTO_HDR, NULL, 0, NULL);
					}
					if (c.load_pos > 1.0) {
						pending_seek = c.load_pos;
						pending_seek_at = now_ms() + 450;
					} else {
						pending_seek = -1.0;
					}
					was_playing = !c.load_paused;
					pthread_mutex_lock(&state_lock);
					sess_error[0] = '\0';
					pb_status = c.load_paused ? AUDIO_STATUS_PAUSED : AUDIO_STATUS_PLAYING;
					pb_pos = c.load_pos > 0 ? c.load_pos : 0.0;
					pb_pos_ts = now_ms();
					pb_completed = false;
					pthread_mutex_unlock(&state_lock);
				} else {
					pthread_mutex_lock(&state_lock);
					if (last_st > 0) {
						snprintf(sess_error, sizeof(sess_error), "AirPlay HTTP %d", last_st);
					} else {
						snprintf(sess_error, sizeof(sess_error), "%s", tr("connection_failed"));
					}
					pb_status = AUDIO_STATUS_STOPPED;
					pthread_mutex_unlock(&state_lock);
				}
			}
		}

		if (c.do_pause) {
			if (!airplay_http_request(&conn, "POST", "/rate?value=0.000000", NULL, AP_PROTO_HDR, NULL, 0, NULL)) {
				break;
			}
			was_playing = false;
		}
		if (c.do_play) {
			if (!airplay_http_request(&conn, "POST", "/rate?value=1.000000", NULL, AP_PROTO_HDR, NULL, 0, NULL)) {
				break;
			}
			was_playing = true;
		}
		if (c.do_stop) {
			airplay_http_request(&conn, "POST", "/stop", NULL, AP_PROTO_HDR, NULL, 0, NULL);
			was_playing = false;
			pending_seek = -1.0;
		}
		if (c.do_seek) {
			char spath[64];
			snprintf(spath, sizeof(spath), "/scrub?position=%.3f", c.seek_pos);
			airplay_http_request(&conn, "POST", spath, NULL, AP_PROTO_HDR, NULL, 0, NULL);
			pending_seek = -1.0;
		}
		if (c.do_vol) {
			char vpath[64];
			snprintf(vpath, sizeof(vpath), "/volume?volume=%.2f", (double)c.vol_val / 100.0);
			airplay_http_request(&conn, "POST", vpath, NULL, AP_PROTO_HDR, NULL, 0, NULL);
		}

		int64_t t = now_ms();
		if (pending_seek > 0.0 && t >= pending_seek_at) {
			char spath[64];
			snprintf(spath, sizeof(spath), "/scrub?position=%.3f", pending_seek);
			airplay_http_request(&conn, "POST", spath, NULL, AP_PROTO_HDR, NULL, 0, NULL);
			pending_seek = -1.0;
		}

		if (t - last_poll >= AIRPLAY_POLL_INTERVAL_MS) {
			last_poll = t;
			airplay_http_resp_t pi_resp;
			if (!airplay_http_request(&conn, "GET", "/playback-info", NULL, AP_PROTO_HDR, NULL, 0, &pi_resp)) {
				fprintf(stderr, "tvcast-ap: GET /playback-info transport error, disconnecting\n");
				break;
			}
			airplay_playback_info_t info;
			bool parsed = (pi_resp.status == 200 && pi_resp.body &&
						   airplay_parse_playback_info(pi_resp.body, pi_resp.body_len, &info));
			airplay_resp_free(&pi_resp);

			if (parsed) {
				if (pending_seek > 0.0 && info.has_ready && info.ready_to_play) {
					char spath[64];
					snprintf(spath, sizeof(spath), "/scrub?position=%.3f", pending_seek);
					airplay_http_request(&conn, "POST", spath, NULL, AP_PROTO_HDR, NULL, 0, NULL);
					pending_seek = -1.0;
				}
				pthread_mutex_lock(&state_lock);
				if (info.has_position && info.position >= 0.0) {
					pb_pos = info.position;
					pb_pos_ts = now_ms();
				}
				if (info.has_duration && info.duration > 0.0) {
					pb_dur = info.duration;
				}
				if (info.has_rate) {
					if (info.rate > 0.01) {
						pb_status = AUDIO_STATUS_PLAYING;
						was_playing = true;
					} else if (was_playing && info.has_duration && info.duration > 1.0 && info.has_position &&
							   info.position >= info.duration - 1.5) {
						pb_status = AUDIO_STATUS_STOPPED;
						was_playing = false;
						pb_completed = true;
					} else if (info.has_ready && !info.ready_to_play && was_playing) {
						pb_status = AUDIO_STATUS_STOPPED;
						was_playing = false;
						pb_completed = true;
					} else if (pb_status == AUDIO_STATUS_PLAYING && info.has_ready && info.ready_to_play) {
						pb_status = AUDIO_STATUS_PAUSED;
						was_playing = false;
					}
				} else if (info.has_ready && !info.ready_to_play && was_playing) {
					pb_status = AUDIO_STATUS_STOPPED;
					was_playing = false;
					pb_completed = true;
				}
				pthread_mutex_unlock(&state_lock);
			}
		}

		struct pollfd pfds[2];
		int nfds = 0;
		pfds[nfds++] = (struct pollfd){.fd = wake_pipe[0], .events = POLLIN};
		int ri = -1;
		if (rev_conn.fd >= 0) {
			ri = nfds;
			pfds[nfds++] = (struct pollfd){.fd = rev_conn.fd, .events = POLLIN};
		}
		if (poll(pfds, (nfds_t)nfds, 250) > 0) {
			if (pfds[0].revents & POLLIN) {
				drain_wake();
			}
			if (ri >= 0 && (pfds[ri].revents & (POLLIN | POLLHUP | POLLERR))) {
				if (!airplay_handle_reverse_event(&rev_conn)) {
					close(rev_conn.fd);
					rev_conn.fd = -1;
				}
			}
		}
	}

out:
	if (rev_conn.fd >= 0) {
		close(rev_conn.fd);
	}
	if (conn.fd >= 0) {
		close(conn.fd);
	}
}

static void *session_main(void *arg) {
	(void)arg;
	thread_be_background("tvcast-sess");

	tvcast_device_t dev;
	pthread_mutex_lock(&state_lock);
	dev = active_dev;
	pthread_mutex_unlock(&state_lock);

	if (!local_ipv4(local_ip, sizeof(local_ip)) || !http_server_start()) {
		pthread_mutex_lock(&state_lock);
		snprintf(sess_error, sizeof(sess_error), "%s", tr("tvcast_wifi_required"));
		sess_state = TVCAST_STATE_IDLE;
		sess_thread_running = false;
		pthread_mutex_unlock(&state_lock);
		return NULL;
	}

	if (dev.proto == TVCAST_PROTO_CAST) {
		run_cast_session(&dev);
	} else if (dev.proto == TVCAST_PROTO_AIRPLAY) {
		run_airplay_session(&dev);
	} else {
		run_dlna_session(&dev);
	}

	http_server_stop();

	pthread_mutex_lock(&state_lock);
	sess_state = TVCAST_STATE_IDLE;
	pb_status = AUDIO_STATUS_STOPPED;
	cmd_disconnect = false;
	sess_thread_running = false;
	pthread_mutex_unlock(&state_lock);
	return NULL;
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

void tvcast_init(void) {
	if (wake_pipe[0] < 0 && pipe(wake_pipe) == 0) {
		fcntl(wake_pipe[0], F_SETFL, O_NONBLOCK);
		fcntl(wake_pipe[1], F_SETFL, O_NONBLOCK);
	}
}

void tvcast_shutdown(void) {
	tvcast_disconnect();
	if (wake_pipe[0] >= 0) {
		close(wake_pipe[0]);
		wake_pipe[0] = -1;
	}
	if (wake_pipe[1] >= 0) {
		close(wake_pipe[1]);
		wake_pipe[1] = -1;
	}
}

bool tvcast_connect(const tvcast_device_t *dev) {
	if (!dev || !dev->ip[0]) {
		return false;
	}
	tvcast_init();
	tvcast_disconnect();

	pthread_mutex_lock(&state_lock);
	active_dev = *dev;
	sess_state = TVCAST_STATE_CONNECTING;
	sess_error[0] = '\0';
	pb_status = AUDIO_STATUS_STOPPED;
	pb_pos = 0;
	pb_dur = 0;
	pb_pos_ts = now_ms();
	pb_completed = false;
	cmd_disconnect = false;
	cmd_load = false;
	cmd_play = false;
	cmd_pause = false;
	cmd_stop = false;
	cmd_seek = false;
	cmd_volume = false;
	cmd_pin_ready = false;
	cmd_pin[0] = '\0';
	sess_thread_running = true;
	pthread_mutex_unlock(&state_lock);

	if (pthread_create(&sess_thread, NULL, session_main, NULL) != 0) {
		pthread_mutex_lock(&state_lock);
		sess_state = TVCAST_STATE_IDLE;
		sess_thread_running = false;
		pthread_mutex_unlock(&state_lock);
		return false;
	}
	return true;
}

void tvcast_disconnect(void) {
	pthread_mutex_lock(&state_lock);
	bool joinable = sess_thread_running;
	if (joinable) {
		cmd_disconnect = true;
		wake_session();
	}
	pthread_mutex_unlock(&state_lock);

	if (joinable) {
		pthread_join(sess_thread, NULL);
	}
	pthread_mutex_lock(&state_lock);
	sess_state = TVCAST_STATE_IDLE;
	memset(&active_dev, 0, sizeof(active_dev));
	pb_completed = false;
	cmd_pin_ready = false;
	cmd_pin[0] = '\0';
	pthread_mutex_unlock(&state_lock);
}

void tvcast_submit_pin(const char *pin) {
	if (!pin || !pin[0]) {
		return;
	}
	pthread_mutex_lock(&state_lock);
	snprintf(cmd_pin, sizeof(cmd_pin), "%.*s", (int)sizeof(cmd_pin) - 1, pin);
	cmd_pin_ready = true;
	wake_session();
	pthread_mutex_unlock(&state_lock);
}

void tvcast_cancel_pin(void) { tvcast_disconnect(); }

bool tvcast_is_active(void) {
	pthread_mutex_lock(&state_lock);
	bool a = sess_state != TVCAST_STATE_IDLE;
	pthread_mutex_unlock(&state_lock);
	return a;
}

bool tvcast_is_connected(void) {
	pthread_mutex_lock(&state_lock);
	bool c = sess_state == TVCAST_STATE_CONNECTED;
	pthread_mutex_unlock(&state_lock);
	return c;
}

tvcast_state_t tvcast_get_state(char *device_name, size_t name_size, char *err, size_t err_size) {
	pthread_mutex_lock(&state_lock);
	tvcast_state_t s = sess_state;
	if (device_name && name_size > 0) {
		snprintf(device_name, name_size, "%s", active_dev.name);
	}
	if (err && err_size > 0) {
		snprintf(err, err_size, "%s", sess_error);
	}
	pthread_mutex_unlock(&state_lock);
	return s;
}

bool tvcast_current_device_id(char *out, size_t size) {
	if (!out || size == 0) {
		return false;
	}
	pthread_mutex_lock(&state_lock);
	bool active = sess_state != TVCAST_STATE_IDLE && active_dev.id[0] != '\0';
	if (active) {
		snprintf(out, size, "%s", active_dev.id);
	} else {
		out[0] = '\0';
	}
	pthread_mutex_unlock(&state_lock);
	return active;
}

bool tvcast_can_cast_file(const char *filepath) {
	if (!filepath || !filepath[0]) {
		return false;
	}
	if (mime_for_path(filepath) != NULL) {
		return true;
	}
	pthread_mutex_lock(&state_lock);
	bool is_ap = (sess_state != TVCAST_STATE_IDLE && active_dev.proto == TVCAST_PROTO_AIRPLAY);
	pthread_mutex_unlock(&state_lock);
	return is_ap && decode_detect_format(filepath) != DECODE_FORMAT_UNKNOWN;
}

void tvcast_load_track(const char *filepath, const song_metadata_t *meta, double position, bool paused) {
	if (!filepath || !filepath[0]) {
		return;
	}
	pthread_mutex_lock(&state_lock);
	snprintf(cmd_load_path, sizeof(cmd_load_path), "%s", filepath);
	if (meta) {
		cmd_load_meta = *meta;
	} else {
		memset(&cmd_load_meta, 0, sizeof(cmd_load_meta));
	}
	cmd_load_pos = position > 0 ? position : 0.0;
	cmd_load_paused = paused;
	cmd_load = true;
	pb_status = paused ? AUDIO_STATUS_PAUSED : AUDIO_STATUS_PLAYING;
	pb_pos = cmd_load_pos;
	pb_dur = 0;
	pb_pos_ts = now_ms();
	pb_completed = false;
	wake_session();
	pthread_mutex_unlock(&state_lock);
}

void tvcast_play(void) {
	pthread_mutex_lock(&state_lock);
	cmd_play = true;
	cmd_pause = false;
	pb_status = AUDIO_STATUS_PLAYING;
	pb_pos_ts = now_ms();
	wake_session();
	pthread_mutex_unlock(&state_lock);
}

void tvcast_pause(void) {
	pthread_mutex_lock(&state_lock);
	if (pb_status == AUDIO_STATUS_PLAYING) {
		double dt = (double)(now_ms() - pb_pos_ts) / 1000.0;
		if (dt > 0) {
			pb_pos += dt;
		}
	}
	cmd_pause = true;
	cmd_play = false;
	pb_status = AUDIO_STATUS_PAUSED;
	pb_pos_ts = now_ms();
	wake_session();
	pthread_mutex_unlock(&state_lock);
}

void tvcast_stop(void) {
	pthread_mutex_lock(&state_lock);
	cmd_stop = true;
	pb_status = AUDIO_STATUS_STOPPED;
	wake_session();
	pthread_mutex_unlock(&state_lock);
}

void tvcast_seek(double seconds) {
	if (seconds < 0) {
		seconds = 0;
	}
	pthread_mutex_lock(&state_lock);
	cmd_seek = true;
	cmd_seek_pos = seconds;
	pb_pos = seconds;
	pb_pos_ts = now_ms();
	wake_session();
	pthread_mutex_unlock(&state_lock);
}

void tvcast_set_volume(int percent) {
	if (percent < 0) {
		percent = 0;
	}
	if (percent > 100) {
		percent = 100;
	}
	pthread_mutex_lock(&state_lock);
	pb_volume = percent;
	cmd_volume = true;
	cmd_volume_val = percent;
	wake_session();
	pthread_mutex_unlock(&state_lock);
}

int tvcast_get_volume(void) {
	pthread_mutex_lock(&state_lock);
	int v = pb_volume;
	pthread_mutex_unlock(&state_lock);
	return v;
}

audio_status_t tvcast_get_playback_status(void) {
	pthread_mutex_lock(&state_lock);
	audio_status_t s = pb_status;
	pthread_mutex_unlock(&state_lock);
	return s;
}

void tvcast_get_progress(double *current_secs, double *total_secs) {
	pthread_mutex_lock(&state_lock);
	double cur = pb_pos;
	if (pb_status == AUDIO_STATUS_PLAYING && pb_pos_ts > 0) {
		double dt = (double)(now_ms() - pb_pos_ts) / 1000.0;
		if (dt > 0 && dt < 15.0) {
			cur += dt;
		}
	}
	if (pb_dur > 0 && cur > pb_dur) {
		cur = pb_dur;
	}
	if (current_secs) {
		*current_secs = cur;
	}
	if (total_secs) {
		*total_secs = pb_dur;
	}
	pthread_mutex_unlock(&state_lock);
}

bool tvcast_take_completion(void) {
	pthread_mutex_lock(&state_lock);
	bool c = pb_completed;
	pb_completed = false;
	pthread_mutex_unlock(&state_lock);
	return c;
}

tvcast_remote_cmd_t tvcast_take_remote_cmd(void) {
	pthread_mutex_lock(&state_lock);
	tvcast_remote_cmd_t c = pending_remote_cmd;
	pending_remote_cmd = TVCAST_REMOTE_NONE;
	pthread_mutex_unlock(&state_lock);
	return c;
}
