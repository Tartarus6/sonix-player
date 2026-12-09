#include "listmatch.h"

#include <ctype.h>
#include <stdint.h>
#include <string.h>

// Minimal UTF-8 and fold helpers (mirrors library.c behavior for search)

static uint32_t utf8_next(const char *text, int length, int *pos) {
	if (*pos >= length) {
		return 0;
	}
	unsigned char first = (unsigned char)text[*pos];
	int extra;
	uint32_t code;
	if (first < 0x80) {
		(*pos)++;
		return first;
	} else if ((first & 0xE0) == 0xC0) {
		extra = 1;
		code = first & 0x1F;
	} else if ((first & 0xF0) == 0xE0) {
		extra = 2;
		code = first & 0x0F;
	} else if ((first & 0xF8) == 0xF0) {
		extra = 3;
		code = first & 0x07;
	} else {
		(*pos)++;
		return first;
	}
	if (*pos + extra >= length) {
		(*pos)++;
		return first;
	}
	for (int i = 1; i <= extra; i++) {
		unsigned char continuation = (unsigned char)text[*pos + i];
		if ((continuation & 0xC0) != 0x80) {
			(*pos)++;
			return first;
		}
		code = (code << 6) | (continuation & 0x3F);
	}
	*pos += extra + 1;
	return code;
}

static int utf8_encode(uint32_t code, char *out) {
	if (code < 0x80) {
		out[0] = (char)code;
		return 1;
	}
	if (code < 0x800) {
		out[0] = (char)(0xC0 | (code >> 6));
		out[1] = (char)(0x80 | (code & 0x3F));
		return 2;
	}
	if (code < 0x10000) {
		out[0] = (char)(0xE0 | (code >> 12));
		out[1] = (char)(0x80 | ((code >> 6) & 0x3F));
		out[2] = (char)(0x80 | (code & 0x3F));
		return 3;
	}
	out[0] = (char)(0xF0 | ((code >> 18) & 0x07));
	out[1] = (char)(0x80 | ((code >> 12) & 0x3F));
	out[2] = (char)(0x80 | ((code >> 6) & 0x3F));
	out[3] = (char)(0x80 | (code & 0x3F));
	return 4;
}

static uint32_t fold_latin_accent(uint32_t code) {
	static const char LATIN1[] = "aaaaaaaceeeeiiii"
								 "dnooooo\0ouuuuyps"
								 "aaaaaaaceeeeiiii"
								 "dnooooo\0ouuuuypy";
	if (code >= 0xC0 && code <= 0xFF) {
		char folded = LATIN1[code - 0xC0];
		return folded ? (uint32_t)folded : code;
	}
	if (code >= 0x100 && code <= 0x17F) {
		static const char EXT_A[] = "aaaaaa"
									"cccccccc"
									"dddd"
									"eeeeeeeeee"
									"gggggggg"
									"hhhh"
									"iiiiiiiiiiii"
									"jj"
									"kkk"
									"llllllllll"
									"nnnnnnnnn"
									"oooooooo"
									"rrrrrr"
									"ssssssss"
									"tttttt"
									"uuuuuuuuuuuu"
									"ww"
									"yyy"
									"zzzzzz"
									"s";
		size_t index = code - 0x100;
		if (index < sizeof(EXT_A) - 1) {
			return (uint32_t)EXT_A[index];
		}
	}
	return code;
}

static uint32_t fold_case(uint32_t code) {
	if (code >= 'A' && code <= 'Z') {
		return code + 32;
	}
	if (code >= 0xC0 && code <= 0x17F) {
		return fold_latin_accent(code);
	}
	if (code >= 0x391 && code <= 0x3A9) {
		return code + 32;
	}
	if (code >= 0x410 && code <= 0x42F) {
		return code + 32;
	}
	if (code == 0x401 || code == 0x451) {
		return 0x435;
	}
	if (code >= 0x400 && code <= 0x40F) {
		return code + 80;
	}
	return code;
}

static size_t fold_text(const char *text, char *out, size_t out_size) {
	if (!out || out_size == 0) {
		return 0;
	}
	if (!text) {
		text = "";
	}
	int length = (int)strlen(text);
	int pos = 0;
	size_t at = 0;
	for (;;) {
		uint32_t code = utf8_next(text, length, &pos);
		if (code == 0) {
			break;
		}
		char encoded[4];
		int bytes = utf8_encode(fold_case(code), encoded);
		if (at + (size_t)bytes >= out_size) {
			break;
		}
		memcpy(out + at, encoded, (size_t)bytes);
		at += (size_t)bytes;
	}
	out[at] = '\0';
	return at;
}

bool listmatch_build_step1_like(const char *query, char *out, size_t out_size) {
	char folded[256];
	if (!query || out_size < 3 || fold_text(query, folded, sizeof(folded)) == 0) {
		return false;
	}
	size_t at = 0;
	out[at++] = '%';
	for (size_t i = 0; folded[i] && at + 3 < out_size; i++) {
		if (folded[i] == '%' || folded[i] == '_' || folded[i] == '\\') {
			out[at++] = '\\';
		}
		out[at++] = folded[i];
	}
	out[at++] = '%';
	out[at] = '\0';
	return true;
}
