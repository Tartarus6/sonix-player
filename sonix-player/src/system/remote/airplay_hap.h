#ifndef AIRPLAY_HAP_H
#define AIRPLAY_HAP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// AirPlay 1 & AirPlay 2 (HAP transient pairing + ChaCha20-Poly1305 encrypted
// HTTP/1.1 control channel) client primitives.
//
// Zero external build dependencies: SHA-512, HMAC/HKDF-SHA-512, ChaCha20-
// Poly1305 AEAD, HAP TLV8, and minimal bplist00 encode/decode are pure C;
// 3072-bit SRP-6a modular exponentiation dynamically binds OpenSSL BN_*
// from libcrypto (1.1 or 3.x) via dlopen, matching tls.c.

#define AIRPLAY_HAP_CHUNK_MAX 1024

// TLV8 tags used in HAP pair-setup.
#define HAP_TLV_METHOD 0x00
#define HAP_TLV_IDENTIFIER 0x01
#define HAP_TLV_SALT 0x02
#define HAP_TLV_PUBLIC_KEY 0x03
#define HAP_TLV_PROOF 0x04
#define HAP_TLV_ENCRYPTED_DATA 0x05
#define HAP_TLV_STATE 0x06
#define HAP_TLV_ERROR 0x07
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

// Derive HAP Control-Write / Control-Read ChaCha20-Poly1305 keys from SRP K.
void ap_hap_derive_control_keys(const uint8_t session_key[64], uint8_t write_key[32], uint8_t read_key[32]);

// Persistent AirPlay HTTP/1.1 connection (plain or HAP-encrypted).
typedef struct {
	int fd;
	bool encrypted;
	uint8_t write_key[32];
	uint8_t read_key[32];
	uint64_t write_ctr;
	uint64_t read_ctr;
	char session_id[40];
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

void airplay_conn_init(airplay_conn_t *c, int fd, const char *session_id);
void airplay_conn_enable_encryption(airplay_conn_t *c, const uint8_t write_key[32], const uint8_t read_key[32]);
void airplay_resp_free(airplay_http_resp_t *r);

bool airplay_http_request(airplay_conn_t *c, const char *method, const char *path, const char *content_type,
						  const char *extra_headers, const uint8_t *body, size_t body_len, airplay_http_resp_t *out);

// Trigger the TV to show its 4-digit AirPlay pairing code on screen.
bool airplay_pair_pin_start(airplay_conn_t *c, int *http_status);

// Perform HAP transient pair-setup (M1..M4) using the given PIN ("3939" for
// passwordless transient pairing, or the 4-digit PIN shown on the TV).
// On success, enables ChaCha20-Poly1305 encryption on `c`.
bool airplay_hap_pair_transient(airplay_conn_t *c, const char *pin, int *http_status, uint8_t *tlv_error);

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
