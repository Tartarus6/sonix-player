#ifndef AIRPLAY_HAP_H
#define AIRPLAY_HAP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// AirPlay 1 & AirPlay 2 (HAP pair-setup M1..M6 + pair-verify M1..M4 +
// transient pairing + ChaCha20-Poly1305 encrypted HTTP/1.1 control channel
// + PTTH/1.0 reverse event channel).
//
// Zero external build dependencies: SHA-512, HMAC/HKDF-SHA-512, ChaCha20-
// Poly1305 AEAD, X25519, Ed25519, HAP TLV8, and minimal bplist00 encode/
// decode are pure C; 3072-bit SRP-6a modular exponentiation dynamically
// binds OpenSSL BN_* from libcrypto (1.1 or 3.x) via dlopen, matching tls.c.

#define AIRPLAY_HAP_CHUNK_MAX 1024

// TLV8 tags used in HAP pair-setup & pair-verify.
#define HAP_TLV_METHOD 0x00
#define HAP_TLV_IDENTIFIER 0x01
#define HAP_TLV_SALT 0x02
#define HAP_TLV_PUBLIC_KEY 0x03
#define HAP_TLV_PROOF 0x04
#define HAP_TLV_ENCRYPTED_DATA 0x05
#define HAP_TLV_STATE 0x06
#define HAP_TLV_ERROR 0x07
#define HAP_TLV_SIGNATURE 0x0A
#define HAP_TLV_FLAGS 0x13

#define HAP_FLAG_TRANSIENT 0x00000010u

// Cryptographic primitives (exposed for standalone unit tests).
void ap_sha512(const uint8_t *data, size_t len, uint8_t out[64]);
void ap_hmac_sha512(const uint8_t *key, size_t key_len, const uint8_t *data, size_t data_len, uint8_t out[64]);
bool ap_hkdf_sha512(const uint8_t *ikm, size_t ikm_len, const uint8_t *salt, size_t salt_len, const uint8_t *info,
					size_t info_len, uint8_t *out, size_t out_len);

bool ap_chacha20_poly1305_encrypt(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *aad, size_t aad_len,
								  const uint8_t *pt, size_t len, uint8_t *ct, uint8_t tag[16]);
bool ap_chacha20_poly1305_decrypt(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *aad, size_t aad_len,
								  const uint8_t *ct, size_t len, const uint8_t tag[16], uint8_t *pt);

// Curve25519 (RFC 7748 X25519) & Ed25519 (RFC 8032).
void ap_x25519(uint8_t out[32], const uint8_t scalar[32], const uint8_t point[32]);
void ap_x25519_base(uint8_t pk[32], const uint8_t sk[32]);
void ap_ed25519_publickey(uint8_t pk[32], const uint8_t seed[32]);
void ap_ed25519_sign(uint8_t sig[64], const uint8_t *msg, size_t msg_len, const uint8_t seed[32],
					 const uint8_t pk[32]);

// HAP TLV8 helpers (automatically splits/joins values > 255 bytes).
bool ap_tlv_append(uint8_t *buf, size_t cap, size_t *pos, uint8_t tag, const uint8_t *val, size_t len);
bool ap_tlv_find(const uint8_t *tlv, size_t tlv_len, uint8_t tag, uint8_t *out, size_t out_cap, size_t *out_len);

// HAP SRP-6a (RFC 5054 3072-bit, g=5, SHA-512, username="Pair-Setup").
typedef struct {
	uint8_t pub_A[384];
	size_t pub_A_len;
	uint8_t proof_M1[64];
	uint8_t expect_M2[64];
	uint8_t session_key[64]; // K = SHA-512(S)
} ap_srp_result_t;

// If priv_a_32 is NULL, 32 random bytes are drawn from /dev/urandom.
bool ap_srp_client_compute(const char *pin, const uint8_t *salt, size_t salt_len, const uint8_t *server_B,
						   size_t server_B_len, const uint8_t *priv_a_32, ap_srp_result_t *res);

// Derive HAP Control-Write / Control-Read ChaCha20-Poly1305 keys from shared secret
// (64-byte SRP K for transient pairing, or 32-byte X25519 shared secret for pair-verify).
void ap_hap_derive_control_keys(const uint8_t *secret, size_t secret_len, uint8_t write_key[32], uint8_t read_key[32]);

// Derive HAP Events-Write / Events-Read ChaCha20-Poly1305 keys for AirPlay 2 eventPort.
void ap_hap_derive_event_keys(const uint8_t *secret, size_t secret_len, uint8_t write_key[32], uint8_t read_key[32]);

// Persistent HAP pairing credentials for a paired AirPlay 2 TV.
typedef struct {
	char client_id[40];       // UUID string identifying this HiBy client
	uint8_t client_seed[32];  // Ed25519 private seed
	uint8_t client_pk[32];    // Ed25519 public key
	uint8_t server_pk[32];    // TV's Ed25519 public key (from M6)
	bool valid;
} airplay_hap_creds_t;

void airplay_creds_generate(airplay_hap_creds_t *creds);

// Persistent AirPlay HTTP/1.1 & RTSP/1.0 connection (plain or HAP-encrypted).
typedef struct {
	int fd;
	bool encrypted;
	uint8_t write_key[32];
	uint8_t read_key[32];
	uint64_t write_ctr;
	uint64_t read_ctr;
	uint8_t shared_secret[64];
	size_t shared_secret_len;
	char host[64]; // "<ip>:<port>" for HTTP/1.1 Host header
	char session_id[40];
	uint32_t rtsp_cseq;
	char dacp_id[20];
	uint32_t active_remote;
	uint8_t rx_buf[4096];
	size_t rx_head;
	size_t rx_tail;
} airplay_conn_t;

typedef struct {
	int status;
	char content_type[64];
	uint8_t *body; // heap-allocated, NUL-terminated; caller frees
	size_t body_len;
} airplay_http_resp_t;

void airplay_conn_init(airplay_conn_t *c, int fd, const char *ip, uint16_t port, const char *session_id);
void airplay_conn_enable_encryption(airplay_conn_t *c, const uint8_t write_key[32], const uint8_t read_key[32]);
void airplay_resp_free(airplay_http_resp_t *r);

bool airplay_http_request(airplay_conn_t *c, const char *method, const char *path, const char *content_type,
						  const char *extra_headers, const uint8_t *body, size_t body_len, airplay_http_resp_t *out);

bool airplay_rtsp_request(airplay_conn_t *c, const char *method, const char *uri, const char *content_type,
						  const char *extra_headers, const uint8_t *body, size_t body_len, airplay_http_resp_t *out);

// AirPlay 2 Real-Time Audio RTSP SETUP Phase 1 & Phase 2 binary plist builders/parsers.
size_t airplay_build_setup1_bplist(const char *device_id, const char *session_uuid, const char *timing_proto,
								   uint16_t timing_port, uint8_t *out, size_t cap);
size_t airplay_build_setup2_bplist(const uint8_t shk[32], uint16_t local_ctrl_port, uint64_t stream_conn_id,
								   uint8_t *out, size_t cap);

typedef struct {
	uint16_t event_port;
	uint16_t timing_port;
	uint16_t data_port;
	uint16_t control_port;
} airplay_setup_ports_t;

bool airplay_parse_setup_resp(const uint8_t *body, size_t len, airplay_setup_ports_t *ports);

// AirPlay 2 audio framing: pack `nframes` (1..352) interleaved stereo S16 PCM samples
// into an uncompressed ALAC verbatim frame (1412 bytes for 352 frames).
size_t airplay_pack_alac_verbatim(const int16_t *pcm_stereo, int nframes, uint8_t *out, size_t cap);

// Build a complete AirPlay 2 ChaCha20-Poly1305 encrypted RTP audio UDP packet:
// [12B RTP hdr] [ciphertext] [16B Poly1305 tag] [8B LE nonce]
size_t airplay_build_rtp_packet(const uint8_t shk[32], uint16_t seq, uint32_t rtp_ts, uint32_t ssrc, bool marker,
								uint64_t nonce_ctr, const uint8_t *payload, size_t payload_len, uint8_t *out,
								size_t cap);

// Build a 20-byte AirPlay/RAOP RTCP Sync UDP packet.
void airplay_build_rtcp_sync(bool first, uint32_t rtp_now_minus_lat, uint32_t rtp_next, uint8_t out[20]);

// Build DAAP/DMAP `mlit` binary metadata payload for SET_PARAMETER application/x-dmap-tagged.
size_t airplay_build_dmap_metadata(const char *title, const char *artist, const char *album, uint32_t duration_ms,
								   uint8_t *out, size_t cap);

// Read an incoming server-initiated HTTP/RTSP request on an encrypted/plain event channel
// and reply with 200 OK. Caller frees *body_out if non-NULL.
bool airplay_handle_incoming_event(airplay_conn_t *c, char *path_out, size_t path_cap, uint8_t **body_out,
								   size_t *body_len_out);

// Upgrade a connection into a PTTH/1.0 reverse event channel (POST /reverse -> 101),
// and drain/ACK any event POST pushed by the TV on it.
bool airplay_start_reverse(airplay_conn_t *c, int *http_status);
bool airplay_handle_reverse_event(airplay_conn_t *c);

// Trigger the TV to show its 4-digit AirPlay pairing code on screen.
bool airplay_pair_pin_start(airplay_conn_t *c, int *http_status);

// Passwordless HAP transient pair-setup (M1..M4, Flags=0x10, PIN="3939").
// On success, enables ChaCha20-Poly1305 encryption on `c`.
bool airplay_hap_pair_transient(airplay_conn_t *c, const char *pin, int *http_status, uint8_t *tlv_error);

// Full HAP PIN pair-setup (M1..M6 with Ed25519 identity exchange).
// Populates `creds` on success (caller should then call airplay_hap_pair_verify).
bool airplay_hap_pair_setup_full(airplay_conn_t *c, const char *pin, airplay_hap_creds_t *creds, int *http_status,
								 uint8_t *tlv_error);

// HAP pair-verify (M1..M4 with X25519 + Ed25519) using previously paired `creds`.
// On success, enables ChaCha20-Poly1305 encryption on `c`.
bool airplay_hap_pair_verify(airplay_conn_t *c, const airplay_hap_creds_t *creds, int *http_status, uint8_t *tlv_error);

// Binary plist writer for POST /play (Content-Location, Start-Position, uuid).
size_t airplay_build_play_bplist(const char *content_location, double start_position, const char *uuid, uint8_t *out,
								 size_t cap);

// Playback-info parser (supports both XML plist and binary plist `bplist00`).
typedef struct {
	bool has_position;
	bool has_duration;
	bool has_rate;
	bool has_ready;
	double position;
	double duration;
	double rate;
	bool ready_to_play;
} airplay_playback_info_t;

bool airplay_parse_playback_info(const uint8_t *body, size_t len, airplay_playback_info_t *info);

#endif /* AIRPLAY_HAP_H */
