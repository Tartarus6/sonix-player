#ifndef TVCAST_H
#define TVCAST_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "src/system/audio/audio.h"
#include "src/system/library/metadata.h"

// Universal TV audio casting (sender):
//
//   * Google Cast V2 (mDNS _googlecast._tcp + TLS :8009) for Android TV,
//     Google TV, Chromecast, and Cast-enabled TVs/speakers.
//   * AirPlay 1 & AirPlay 2 (mDNS _airplay._tcp + HAP transient/PIN pairing
//     over HTTP :7000) for Roku TV, Apple TV, and AirPlay 2 TVs/speakers.
//   * UPnP / DLNA Control Point (SSDP MediaRenderer:1 + SOAP) for Samsung,
//     LG, soundbars, and AV receivers. Completely independent of the existing
//     DLNA receiver (dlna.h / dmrd), which is left untouched.
//
// Audio files and embedded/folder cover art are served directly over an
// ephemeral local HTTP server without re-encoding, keeping X1600E CPU usage
// minimal.

#define TVCAST_MAX_DEVICES 16
#define TVCAST_NAME_MAX 96
#define TVCAST_URL_MAX 512

typedef enum {
	TVCAST_PROTO_CAST = 0,    // Google Cast (Android TV / Chromecast)
	TVCAST_PROTO_DLNA = 1,    // UPnP / DLNA MediaRenderer
	TVCAST_PROTO_AIRPLAY = 2, // AirPlay 1 / AirPlay 2 (Roku TV / Apple TV / Smart TV)
} tvcast_proto_t;

typedef struct {
	tvcast_proto_t proto;
	char id[96];
	char name[TVCAST_NAME_MAX];
	char ip[40];
	uint16_t port;
	char control_url[TVCAST_URL_MAX]; // UPnP AVTransport control URL
	char rc_url[TVCAST_URL_MAX];      // UPnP RenderingControl control URL
	uint32_t ap_flags;                // AirPlay mDNS flags bitmask
	bool ap_needs_hap;                // AirPlay 2 HAP pairing advertised
} tvcast_device_t;

typedef enum {
	TVCAST_STATE_IDLE = 0,
	TVCAST_STATE_CONNECTING,
	TVCAST_STATE_PIN_REQUIRED, // AirPlay TV is displaying a 4-digit pairing code
	TVCAST_STATE_CONNECTED,
} tvcast_state_t;

void tvcast_init(void);
void tvcast_shutdown(void);

// Discovery (non-blocking; runs on a short-lived background thread).
void tvcast_scan_start(void);
bool tvcast_scan_running(void);
uint32_t tvcast_devices_serial(void);
int tvcast_get_devices(tvcast_device_t *out, int max);

// Session lifecycle.
bool tvcast_connect(const tvcast_device_t *dev);
void tvcast_disconnect(void);
void tvcast_submit_pin(const char *pin);
void tvcast_cancel_pin(void);

// State queries (non-blocking, thread-safe).
bool tvcast_is_active(void);
bool tvcast_is_connected(void);
tvcast_state_t tvcast_get_state(char *device_name, size_t name_size, char *err, size_t err_size);
bool tvcast_current_device_id(char *out, size_t size);

// Playback control while a TV session is active.
bool tvcast_can_cast_file(const char *filepath);
void tvcast_load_track(const char *filepath, const song_metadata_t *meta, double position, bool paused);
void tvcast_play(void);
void tvcast_pause(void);
void tvcast_stop(void);
void tvcast_seek(double seconds);

// Volume (0..100).
void tvcast_set_volume(int percent);
int tvcast_get_volume(void);

// Playback status & progress for device_state.c.
audio_status_t tvcast_get_playback_status(void);
void tvcast_get_progress(double *current_secs, double *total_secs);
bool tvcast_take_completion(void);

// Remote-control commands received back from the TV (e.g., Roku/Apple TV remote via DACP/AirPlay).
typedef enum {
	TVCAST_REMOTE_NONE = 0,
	TVCAST_REMOTE_PLAYPAUSE,
	TVCAST_REMOTE_PLAY,
	TVCAST_REMOTE_PAUSE,
	TVCAST_REMOTE_STOP,
	TVCAST_REMOTE_NEXT,
	TVCAST_REMOTE_PREV,
	TVCAST_REMOTE_VOL_UP,
	TVCAST_REMOTE_VOL_DOWN,
} tvcast_remote_cmd_t;

tvcast_remote_cmd_t tvcast_take_remote_cmd(void);

#endif /* TVCAST_H */
