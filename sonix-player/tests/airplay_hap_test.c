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

	tag[0] ^= 0x01;
	check(!ap_chacha20_poly1305_decrypt(key, nonce, aad, sizeof(aad), ct, pt_len, tag, dec), "tampered tag rejected");
}

// 3. RFC 7748 Section 6.1 X25519 Diffie-Hellman test vector
static void test_x25519(void) {
	printf("\n[Unit] RFC 7748 X25519 DH vector\n");
	uint8_t a_sk[32], a_pk_exp[32], b_sk[32], b_pk_exp[32], shared_exp[32];
	hex_to_bytes("77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a", a_sk, 32);
	hex_to_bytes("8520f0098930a754748b7ddcb43ef75a0dbf3a0d26381af4eba4a98eaa9b4e6a", a_pk_exp, 32);
	hex_to_bytes("5dab087e624a8a4b79e17f8b83800ee66f3bb1292618b6fd1c2f8b27ff88e0eb", b_sk, 32);
	hex_to_bytes("de9edb7d7b7dc1b4d35b61c2ece435373f8343c85b78674dadfc7e146f882b4f", b_pk_exp, 32);
	hex_to_bytes("4a5d9d5ba4ce2de1728e3bf480350f25e07e21c947d19e3376f09b3c1e161742", shared_exp, 32);

	uint8_t a_pk[32], b_pk[32], s1[32], s2[32];
	ap_x25519_base(a_pk, a_sk);
	ap_x25519_base(b_pk, b_sk);
	ap_x25519(s1, a_sk, b_pk);
	ap_x25519(s2, b_sk, a_pk);

	check(memcmp(a_pk, a_pk_exp, 32) == 0, "Alice X25519 public key matches RFC 7748");
	check(memcmp(b_pk, b_pk_exp, 32) == 0, "Bob X25519 public key matches RFC 7748");
	check(memcmp(s1, shared_exp, 32) == 0, "Alice X25519 shared secret matches RFC 7748");
	check(memcmp(s2, shared_exp, 32) == 0, "Bob X25519 shared secret matches RFC 7748");
}

// 4. RFC 8032 Section 7.1 Ed25519 test vectors (TV1 empty msg, TV3 2-byte msg)
static void test_ed25519(void) {
	printf("\n[Unit] RFC 8032 Ed25519 sign vectors\n");
	// TV1: empty message
	uint8_t seed1[32], pk1_exp[32], sig1_exp[64], pk1[32], sig1[64];
	hex_to_bytes("9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60", seed1, 32);
	hex_to_bytes("d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a", pk1_exp, 32);
	hex_to_bytes("e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e06522490155"
				 "5fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b",
				 sig1_exp, 64);
	ap_ed25519_publickey(pk1, seed1);
	ap_ed25519_sign(sig1, NULL, 0, seed1, pk1);
	check(memcmp(pk1, pk1_exp, 32) == 0, "Ed25519 TV1 public key matches RFC 8032");
	check(memcmp(sig1, sig1_exp, 64) == 0, "Ed25519 TV1 signature matches RFC 8032");

	// TV3: 2-byte message 0xaf82
	uint8_t seed3[32], pk3_exp[32], sig3_exp[64], pk3[32], sig3[64];
	uint8_t msg3[2] = {0xaf, 0x82};
	hex_to_bytes("c5aa8df43f9f837bedb7442f31dcb7b166d38535076f094b85ce3a2e0b4458f7", seed3, 32);
	hex_to_bytes("fc51cd8e6218a1a38da47ed00230f0580816ed13ba3303ac5deb911548908025", pk3_exp, 32);
	hex_to_bytes("6291d657deec24024827e69c3abe01a30ce548a284743a445e3680d7db5ac3ac"
				 "18ff9b538d16f290ae67f760984dc6594a7c15e9716ed28dc027beceea1ec40a",
				 sig3_exp, 64);
	ap_ed25519_publickey(pk3, seed3);
	ap_ed25519_sign(sig3, msg3, sizeof(msg3), seed3, pk3);
	check(memcmp(pk3, pk3_exp, 32) == 0, "Ed25519 TV3 public key matches RFC 8032");
	check(memcmp(sig3, sig3_exp, 64) == 0, "Ed25519 TV3 signature matches RFC 8032");
}

// 5. TLV8 fragmentation (>255 bytes)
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

// 6. HAP SRP-6a 3072-bit client computation + HKDF control keys
static void test_srp_and_hkdf(void) {
	printf("\n[Unit] HAP SRP-6a 3072-bit & HKDF control keys\n");
	uint8_t salt[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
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

	ap_srp_result_t r3;
	check(ap_srp_client_compute("1234", salt, sizeof(salt), server_B, sizeof(server_B), priv_a, &r3),
		  "SRP-6a compute succeeds for 4-digit PIN 1234");
	check(memcmp(r1.proof_M1, r3.proof_M1, 64) != 0, "different PIN yields different proof_M1");

	uint8_t zero_B[1] = {0};
	check(!ap_srp_client_compute("3939", salt, sizeof(salt), zero_B, 1, priv_a, &r3), "B=0 rejected");

	uint8_t wk[32], rk[32];
	ap_hap_derive_control_keys(r1.session_key, 64, wk, rk);
	check(memcmp(wk, rk, 32) != 0, "HKDF write_key and read_key differ");
}

// 7. Binary plist builder + XML & bplist playback-info parser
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

// 8. AirPlay 2 SETUP Phase 1 & 2 bplist, response parser, ALAC verbatim & RTP AEAD
static void test_airplay2_rtsp_and_rtp(void) {
	printf("\n[Unit] AirPlay 2 SETUP bplist, ALAC verbatim, RTP ChaCha20-Poly1305\n");
	uint8_t s1[512], s2[512];
	size_t s1_len = airplay_build_setup1_bplist("AA:BB:CC:DD:EE:FF", "11111111-2222-3333-4444-555555555555", "None", 0,
												s1, sizeof(s1));
	check(s1_len > 100 && memcmp(s1, "bplist00", 8) == 0, "SETUP phase 1 bplist valid header");

	uint8_t shk[32];
	for (int i = 0; i < 32; i++) {
		shk[i] = (uint8_t)(0xA0 + i);
	}
	size_t s2_len = airplay_build_setup2_bplist(shk, 54321, 987654321ULL, s2, sizeof(s2));
	check(s2_len > 120 && memcmp(s2, "bplist00", 8) == 0, "SETUP phase 2 bplist valid header");

	// Parse SETUP2 bplist back with airplay_parse_setup_resp (contains streams[0].controlPort == 54321)
	airplay_setup_ports_t ports;
	check(airplay_parse_setup_resp(s2, s2_len, &ports), "parse_setup_resp parses nested streams[0]");
	check(ports.control_port == 54321, "parsed streams[0].controlPort == 54321");

	// Pack 352 stereo PCM frames into uncompressed ALAC verbatim (exact 1412 bytes)
	int16_t pcm[352 * 2];
	for (int i = 0; i < 352; i++) {
		pcm[i * 2] = (int16_t)(i * 10 - 1700);
		pcm[i * 2 + 1] = (int16_t)(-i * 10 + 1700);
	}
	uint8_t alac[1424];
	size_t alen = airplay_pack_alac_verbatim(pcm, 352, alac, sizeof(alac));
	check(alen == 1412, "352-frame ALAC verbatim length == 1412 bytes");
	check(alac[0] == 0x20 && alac[1] == 0x00 && (alac[2] & 0xFE) == 0x02, "ALAC verbatim 23-bit header matches spec");

	// Encrypt RTP audio packet & verify ChaCha20-Poly1305 AEAD decrypt with AAD = hdr[4..11]
	uint8_t rtp[12 + 1424 + 16 + 8];
	size_t rlen = airplay_build_rtp_packet(shk, 42, 11025, 0x12345678u, true, 7, alac, alen, rtp, sizeof(rtp));
	check(rlen == 12 + alen + 16 + 8, "RTP packet size == 12 + alen + 24");
	check(rtp[0] == 0x80 && rtp[1] == 0xE0 && rtp[2] == 0 && rtp[3] == 42, "RTP header marker + seq ok");

	uint8_t nonce12[12] = {0, 0, 0, 0};
	memcpy(nonce12 + 4, rtp + rlen - 8, 8);
	uint8_t dec[1424];
	check(ap_chacha20_poly1305_decrypt(shk, nonce12, rtp + 4, 8, rtp + 12, alen, rtp + 12 + alen, dec),
		  "RTP AEAD decrypt verifies tag with AAD=hdr[4..11] & trailing 8B nonce");
	check(memcmp(dec, alac, alen) == 0, "decrypted RTP payload matches ALAC frame exactly");

	uint8_t sync[20];
	airplay_build_rtcp_sync(true, 11025, 22050, sync);
	check(sync[0] == 0x90 && sync[1] == 0xD4 && sync[3] == 0x07, "RTCP Sync packet header ok");

	// DMAP mlit metadata builder + Events-Salt key derivation
	uint8_t dmap[256];
	size_t dlen = airplay_build_dmap_metadata("Bohemian Rhapsody", "Queen", "A Night at the Opera", 354000, dmap,
											  sizeof(dmap));
	check(dlen > 40 && memcmp(dmap, "mlit", 4) == 0, "DMAP mlit outer tag valid");
	uint32_t mlit_inner = ((uint32_t)dmap[4] << 24) | ((uint32_t)dmap[5] << 16) | ((uint32_t)dmap[6] << 8) | dmap[7];
	check(mlit_inner == dlen - 8, "DMAP mlit length matches payload");

	uint8_t ewk[32], erk[32];
	ap_hap_derive_event_keys(shk, 32, ewk, erk);
	check(memcmp(ewk, erk, 32) != 0, "Events-Salt write and read keys differ");
}

int main(void) {
	printf("=== airplay_hap unit tests ===\n");
	test_sha512();
	test_chacha20_poly1305();
	test_x25519();
	test_ed25519();
	test_tlv8();
	test_srp_and_hkdf();
	test_plist();
	test_airplay2_rtsp_and_rtp();
	printf("\n=== Results: %d passed, %d failed ===\n", passed, failed);
	return failed ? 1 : 0;
}
