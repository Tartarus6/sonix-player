#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "src/system/remote/airplay_hap.h"

static int passed, failed;

static void check(int cond, const char *msg) {
	if (cond) {
		printf("  PASS  %s\n", msg);
		passed++;
	} else {
		printf("  FAIL  %s\n", msg);
		failed++;
	}
}

static void hex_to_bytes(const char *hex, uint8_t *out, size_t len) {
	for (size_t i = 0; i < len; i++) {
		unsigned int v = 0;
		sscanf(hex + i * 2, "%2x", &v);
		out[i] = (uint8_t)v;
	}
}

// 1. SHA-512 NIST test vector for "abc"
static void test_sha512(void) {
	printf("\n[Unit] SHA-512 NIST vector\n");
	uint8_t digest[64], expect[64];
	ap_sha512((const uint8_t *)"abc", 3, digest);
	hex_to_bytes("ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a"
				 "2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f",
				 expect, 64);
	check(memcmp(digest, expect, 64) == 0, "SHA-512(\"abc\") matches NIST");
}

// 2. RFC 7539 Section 2.8.2 ChaCha20-Poly1305 AEAD test vector
static void test_chacha20_poly1305(void) {
	printf("\n[Unit] RFC 7539 ChaCha20-Poly1305 AEAD vector\n");
	uint8_t key[32], nonce[12], aad[12], expect_ct[114], expect_tag[16];
	hex_to_bytes("808182838485868788898a8b8c8d8e8f909192939495969798999a9b9c9d9e9f", key, 32);
	hex_to_bytes("070000004041424344454647", nonce, 12);
	hex_to_bytes("50515253c0c1c2c3c4c5c6c7", aad, 12);
	const char *pt = "Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the future, "
					 "sunscreen would be it.";
	size_t pt_len = strlen(pt);
	check(pt_len == 114, "plaintext length == 114");

	hex_to_bytes("d31a8d34648e60db7b86afbc53ef7ec2a4aded51296e08fea9e2b5a736ee62d6"
				 "3dbea45e8ca9671282fafb69da92728b1a71de0a9e060b2905d6a5b67ecd3b36"
				 "92ddbd7f2d778b8c9803aee328091b58fab324e4fad675945585808b4831d7bc"
				 "3ff4def08e4b7a9de576d26586cec64b6116",
				 expect_ct, 114);
	hex_to_bytes("1ae10b594f09e26a7e902ecbd0600691", expect_tag, 16);

	uint8_t ct[114], tag[16], dec[114];
	check(ap_chacha20_poly1305_encrypt(key, nonce, aad, sizeof(aad), (const uint8_t *)pt, pt_len, ct, tag),
		  "encrypt returns true");
	check(memcmp(ct, expect_ct, pt_len) == 0, "ciphertext matches RFC 7539");
	check(memcmp(tag, expect_tag, 16) == 0, "Poly1305 tag matches RFC 7539");
	check(ap_chacha20_poly1305_decrypt(key, nonce, aad, sizeof(aad), ct, pt_len, tag, dec), "decrypt returns true");
	check(memcmp(dec, pt, pt_len) == 0, "decrypted plaintext matches");

	// Tamper tag -> must fail
	tag[0] ^= 0x01;
	check(!ap_chacha20_poly1305_decrypt(key, nonce, aad, sizeof(aad), ct, pt_len, tag, dec),
		  "tampered tag rejected");
}

// 3. TLV8 fragmentation (>255 bytes)
static void test_tlv8(void) {
	printf("\n[Unit] HAP TLV8 multi-fragment encode/decode\n");
	uint8_t big[384];
	for (int i = 0; i < 384; i++) {
		big[i] = (uint8_t)(i & 0xFF);
	}
	uint8_t buf[512];
	size_t pos = 0;
	uint8_t state = 3;
	check(ap_tlv_append(buf, sizeof(buf), &pos, HAP_TLV_STATE, &state, 1), "append state");
	check(ap_tlv_append(buf, sizeof(buf), &pos, HAP_TLV_PUBLIC_KEY, big, sizeof(big)), "append 384-byte key");
	check(pos == 2 + 1 + 2 + 255 + 2 + 129, "encoded size includes 2 fragments");

	uint8_t out[384];
	size_t out_len = 0;
	check(ap_tlv_find(buf, pos, HAP_TLV_PUBLIC_KEY, out, sizeof(out), &out_len), "find 384-byte key");
	check(out_len == 384 && memcmp(out, big, 384) == 0, "reassembled 384-byte key exact match");
}

// 4. HAP SRP-6a 3072-bit client computation + HKDF control keys
static void test_srp_and_hkdf(void) {
	printf("\n[Unit] HAP SRP-6a 3072-bit & HKDF control keys\n");
	uint8_t salt[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
	// Non-zero server B (g^1 mod N = 5 is valid non-zero mod N for sanity test)
	uint8_t server_B[1] = {5};
	uint8_t priv_a[32];
	memset(priv_a, 0x42, sizeof(priv_a));

	ap_srp_result_t r1, r2;
	check(ap_srp_client_compute("3939", salt, sizeof(salt), server_B, sizeof(server_B), priv_a, &r1),
		  "SRP-6a compute succeeds for transient PIN 3939");
	check(r1.pub_A_len > 350 && r1.pub_A_len <= 384, "pub_A is ~384 bytes");
	check(ap_srp_client_compute("3939", salt, sizeof(salt), server_B, sizeof(server_B), priv_a, &r2),
		  "SRP-6a deterministic repeat succeeds");
	check(memcmp(r1.proof_M1, r2.proof_M1, 64) == 0 && memcmp(r1.session_key, r2.session_key, 64) == 0,
		  "SRP-6a output is deterministic");

	// Different PIN must yield different M1 and session_key
	ap_srp_result_t r3;
	check(ap_srp_client_compute("1234", salt, sizeof(salt), server_B, sizeof(server_B), priv_a, &r3),
		  "SRP-6a compute succeeds for 4-digit PIN 1234");
	check(memcmp(r1.proof_M1, r3.proof_M1, 64) != 0, "different PIN yields different proof_M1");

	// B == 0 must be rejected
	uint8_t zero_B[1] = {0};
	check(!ap_srp_client_compute("3939", salt, sizeof(salt), zero_B, 1, priv_a, &r3), "B=0 rejected");

	uint8_t wk[32], rk[32];
	ap_hap_derive_control_keys(r1.session_key, wk, rk);
	check(memcmp(wk, rk, 32) != 0, "HKDF write_key and read_key differ");
}

// 5. Binary plist builder + XML & bplist playback-info parser
static void test_plist(void) {
	printf("\n[Unit] AirPlay bplist00 & XML playback-info\n");
	uint8_t bp[512];
	size_t blen = airplay_build_play_bplist("http://192.168.1.50:43210/media/1.flac", 0.0,
											"11111111-2222-3333-4444-555555555555", bp, sizeof(bp));
	check(blen > 64 && memcmp(bp, "bplist00", 8) == 0, "build_play_bplist emits valid bplist00 header");

	const char *xml =
		"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
		"<plist version=\"1.0\"><dict>\n"
		"<key>duration</key><real>245.5</real>\n"
		"<key>position</key><real>42.25</real>\n"
		"<key>rate</key><real>1.0</real>\n"
		"<key>readyToPlay</key><true/>\n"
		"</dict></plist>\n";
	airplay_playback_info_t pi;
	check(airplay_parse_playback_info((const uint8_t *)xml, strlen(xml), &pi), "XML playback-info parses");
	check(pi.has_duration && fabs(pi.duration - 245.5) < 0.001, "XML duration == 245.5");
	check(pi.has_position && fabs(pi.position - 42.25) < 0.001, "XML position == 42.25");
	check(pi.has_rate && fabs(pi.rate - 1.0) < 0.001, "XML rate == 1.0");
	check(pi.has_ready && pi.ready_to_play, "XML readyToPlay == true");
}

int main(void) {
	printf("=== airplay_hap unit tests ===\n");
	test_sha512();
	test_chacha20_poly1305();
	test_tlv8();
	test_srp_and_hkdf();
	test_plist();
	printf("\n=== Results: %d passed, %d failed ===\n", passed, failed);
	return failed ? 1 : 0;
}
