// Tests of src/gui/fonts/tamil.c. `make test` builds and runs them.
//
// With `--shape` it is a filter instead, one line in and one line out, which
// is how tests/compare_tamil.py puts it beside HarfBuzz.

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "src/gui/fonts/tamil.h"
#include "src/gui/fonts/tamil_table.h"

static int failures;

static void check(bool ok, const char *what, const char *text) {
	if (!ok) {
		printf("FAIL %s: %s\n", what, text);
		failures++;
	}
}

// Shapes `text` in buffers of exactly the size promised, so that the address
// sanitizer sees a byte read or written past them. The caller frees.
static char *shape(const char *text) {
	size_t size = strlen(text) + 1;
	char *in = malloc(size);
	char *out = malloc(size);
	memcpy(in, text, size);
	size_t len = tamil_shape(in, out);
	check(len == strlen(out) && len < size, "length", text);

	check(tamil_shape(in, in) == len && strcmp(in, out) == 0, "in place", text);
	tamil_shape(out, in);
	check(strcmp(in, out) == 0, "twice", text);
	free(in);
	return out;
}

static void expect(const char *text, const uint32_t *codes, int count) {
	char want[64];
	char *w = want;
	for (int i = 0; i < count; i++) {
		*w++ = (char)(0xE0 | (codes[i] >> 12));
		*w++ = (char)(0x80 | ((codes[i] >> 6) & 0x3F));
		*w++ = (char)(0x80 | (codes[i] & 0x3F));
	}
	*w = '\0';
	char *got = shape(text);
	check(strcmp(got, want) == 0, "codes", text);
	free(got);
}

#define EXPECT(text, ...) expect(text, (const uint32_t[]){__VA_ARGS__}, sizeof((const uint32_t[]){__VA_ARGS__}) / sizeof(uint32_t))

static void expect_same(const char *a, const char *b) {
	char *one = shape(a);
	char *two = shape(b);
	check(strcmp(one, two) == 0, "same letter", a);
	free(one);
	free(two);
}

static void expect_unchanged(const char *text) {
	char *got = shape(text);
	check(strcmp(got, text) == 0, "unchanged", text);
	free(got);
}

// The code of base `b` with sign `s`, by their place in the table.
#define GRID(b, s) (TAMIL_FIRST_CODE + (b) * TAMIL_SIGN_COUNT + (s))
enum { AA, I, II, U, UU, E, EE, AI, O, OO, AU, PULLI };

static int filter(void) {
	char line[4096];
	while (fgets(line, sizeof(line), stdin)) {
		tamil_shape(line, line);
		fputs(line, stdout);
	}
	return 0;
}

int main(int argc, char **argv) {
	if (argc > 1 && strcmp(argv[1], "--shape") == 0) {
		return filter();
	}

	EXPECT("கெ", GRID(0, E));
	EXPECT("கே", GRID(0, EE));
	EXPECT("கை", GRID(0, AI));
	EXPECT("கொ", GRID(0, O));
	EXPECT("கோ", GRID(0, OO));
	EXPECT("கௌ", GRID(0, AU));
	EXPECT("கு", GRID(0, U));
	EXPECT("கூ", GRID(0, UU));
	EXPECT("டி", GRID(5, I));
	EXPECT("டீ", GRID(5, II));
	EXPECT("க்ஷ", TAMIL_CODE_KSSA);
	EXPECT("க்ஷே", GRID(TAMIL_BASE_KSSA, EE));
	EXPECT("க்ஷ்", GRID(TAMIL_BASE_KSSA, PULLI));
	EXPECT("ஸ்ரீ", TAMIL_CODE_SRI);
	EXPECT("ஶ்ரீ", TAMIL_CODE_SHRI);
	EXPECT("தமிழ்", 0x0BA4, GRID(11, I), GRID(17, PULLI));
	EXPECT("இசை", 0x0B87, GRID(2, AI));
	EXPECT("பாடல்கள்", GRID(10, AA), 0x0B9F, GRID(15, PULLI), 0x0B95, GRID(16, PULLI));
	EXPECT("காதல்", GRID(0, AA), 0x0BA4, GRID(15, PULLI));
	EXPECT("ரோஜாவே", GRID(13, OO), GRID(3, AA), GRID(18, EE));

	// Not the conjuncts, though they start like them.
	EXPECT("க்க", GRID(0, PULLI), 0x0B95);
	EXPECT("ஸ்ரி", GRID(21, PULLI), GRID(13, I));
	EXPECT("ஸ்ர", GRID(21, PULLI), 0x0BB0);

	// A sign belongs to the letter before it, whatever comes next.
	EXPECT("ககெ", 0x0B95, GRID(0, E));
	EXPECT("கெக", GRID(0, E), 0x0B95);

	// The two-part signs, whole and in halves.
	expect_same("கொ", "க\u0BC6\u0BBE");
	expect_same("கோ", "க\u0BC7\u0BBE");
	expect_same("கௌ", "க\u0BC6\u0BD7");
	expect_same("க்ஷொ", "க்ஷ\u0BC6\u0BBE");
	expect_same("ஔ", "\u0B92\u0BD7");

	// No consonant to stand on, or nothing after it.
	expect_unchanged("");
	expect_unchanged("க");
	expect_unchanged("\u0BC6");
	expect_unchanged("\u0BC6\u0BBE");
	expect_unchanged("அ\u0BC6");
	expect_unchanged("௧௨௩ ஃ");

	// Everything else, letter for letter. The last ones are not valid UTF-8:
	// a tag cut in the middle of a letter, and bytes that only start like one.
	expect_unchanged("Hello, World 123");
	expect_unchanged("مرحبا بالعالم");
	expect_unchanged("שלום עולם");
	expect_unchanged("สวัสดี ที่นี่");
	expect_unchanged("こんにちは世界 音楽");
	expect_unchanged("한국어 Ελληνικά Русский 🎵");
	expect_unchanged("हिन्दी తెలుగు മലയാളം");
	expect_unchanged("\xE0");
	expect_unchanged("\xE0\xAE");
	expect_unchanged("க\xE0\xAF");
	expect_unchanged("\xE0\xAE\x41\xFF\x80");

	// Every letter of the grid gets the code of its place in it.
	for (int b = 0; b < TAMIL_BASE_COUNT; b++) {
		for (int s = 0; s < TAMIL_SIGN_COUNT; s++) {
			char base[16];
			if (b == TAMIL_BASE_KSSA) {
				snprintf(base, sizeof(base), "க்ஷ");
			} else {
				snprintf(base, sizeof(base), "\xE0\xAE%c", TAMIL_BASES[b]);
			}
			char text[32];
			snprintf(text, sizeof(text), "%s\xE0%c%c", base, TAMIL_SIGNS[s] < 0xC0 ? 0xAE : 0xAF, 0x80 | (TAMIL_SIGNS[s] & 0x3F));
			EXPECT(text, GRID(b, s));
		}
	}

	if (failures) {
		printf("test_tamil: %d failed\n", failures);
		return 1;
	}
	printf("test_tamil: all passed\n");
	return 0;
}
