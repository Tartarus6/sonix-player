#include "tamil.h"

#include <stdint.h>

#include "tamil_table.h"

// The Tamil block, U+0B80 to U+0BFF, is E0 AE xx and E0 AF xx in UTF-8: three
// bytes a character. The codes in the face are three bytes as well, and stand
// for two characters or more, which is why the text can only get shorter.
#define TAMIL_BYTES 3

// Last bytes of the code points the rules below name, U+0Bxx.
#define LETTER_O 0x92
#define LETTER_AU 0x94
#define LETTER_RA 0xB0
#define LETTER_SHA 0xB6
#define LETTER_SSA 0xB7
#define LETTER_SA 0xB8
#define LETTER_KA 0x95
#define SIGN_AA 0xBE
#define SIGN_II 0xC0
#define SIGN_E 0xC6
#define SIGN_EE 0xC7
#define SIGN_O 0xCA
#define SIGN_OO 0xCB
#define SIGN_AU 0xCC
#define PULLI 0xCD
#define AU_LENGTH 0xD7 // the right half of the sign AU

// The last byte of the Tamil character at `p`, or 0 when there is none. Stops
// at a NUL, so it can look ahead freely.
static uint8_t tamil_at(const unsigned char *p) {
	if (p[0] != 0xE0 || (p[1] != 0xAE && p[1] != 0xAF) || (p[2] & 0xC0) != 0x80) {
		return 0;
	}
	return (uint8_t)(((p[1] & 0x03) << 6) | (p[2] & 0x3F));
}

static int index_of(const uint8_t *list, int count, uint8_t value) {
	for (int i = 0; i < count; i++) {
		if (list[i] == value) {
			return i;
		}
	}
	return -1;
}

static unsigned char *put(unsigned char *w, uint32_t code) {
	*w++ = (unsigned char)(0xE0 | (code >> 12));
	*w++ = (unsigned char)(0x80 | ((code >> 6) & 0x3F));
	*w++ = (unsigned char)(0x80 | (code & 0x3F));
	return w;
}

// The sign at `*r`, stepping over it, or 0. The two-part signs may come
// written as their halves, which mean the same.
static uint8_t take_sign(const unsigned char **r) {
	uint8_t sign = tamil_at(*r);
	if (index_of(TAMIL_SIGNS, TAMIL_SIGN_COUNT, sign) < 0) {
		return 0;
	}
	*r += TAMIL_BYTES;

	uint8_t half = sign == SIGN_E || sign == SIGN_EE ? tamil_at(*r) : 0;
	uint8_t whole = 0;
	if (half == SIGN_AA) {
		whole = sign == SIGN_E ? SIGN_O : SIGN_OO;
	} else if (half == AU_LENGTH && sign == SIGN_E) {
		whole = SIGN_AU;
	}
	if (whole) {
		*r += TAMIL_BYTES;
		return whole;
	}
	return sign;
}

size_t tamil_shape(const char *text, char *out) {
	const unsigned char *r = (const unsigned char *)text;
	unsigned char *w = (unsigned char *)out;

	while (*r) {
		uint8_t letter = tamil_at(r);
		if (!letter) {
			*w++ = *r++;
			continue;
		}
		const unsigned char *next = r + TAMIL_BYTES;
		uint8_t second = tamil_at(next);

		// The letter AU written as its halves.
		if (letter == LETTER_O && second == AU_LENGTH) {
			w = put(w, 0x0B00 + LETTER_AU);
			r = next + TAMIL_BYTES;
			continue;
		}

		int base = index_of(TAMIL_BASES, TAMIL_BASE_COUNT - 1, letter);
		if (second == PULLI) {
			const unsigned char *third = next + TAMIL_BYTES;
			uint8_t joined = tamil_at(third);
			if (letter == LETTER_KA && joined == LETTER_SSA) {
				base = TAMIL_BASE_KSSA;
				next = third + TAMIL_BYTES;
			} else if ((letter == LETTER_SA || letter == LETTER_SHA) && joined == LETTER_RA && tamil_at(third + TAMIL_BYTES) == SIGN_II) {
				w = put(w, letter == LETTER_SA ? TAMIL_CODE_SRI : TAMIL_CODE_SHRI);
				r = third + 2 * TAMIL_BYTES;
				continue;
			}
		}

		uint8_t sign = base >= 0 ? take_sign(&next) : 0;
		if (sign) {
			w = put(w, TAMIL_FIRST_CODE + (uint32_t)(base * TAMIL_SIGN_COUNT + index_of(TAMIL_SIGNS, TAMIL_SIGN_COUNT, sign)));
		} else if (base == TAMIL_BASE_KSSA) {
			w = put(w, TAMIL_CODE_KSSA);
		} else {
			// A vowel, a digit, a bare consonant, a stray sign: as it is.
			w = put(w, 0x0B00 + (uint32_t)letter);
		}
		r = next;
	}
	*w = '\0';
	return (size_t)(w - (unsigned char *)out);
}
