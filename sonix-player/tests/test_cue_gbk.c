#include "cue.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* GBK/CP936 spelling of the Chinese strings below. */
#define GBK_ALBUM "\xD7\xA8\xBC\xAD"
#define GBK_PERFORMER "\xB8\xE8\xCA\xD6"
#define GBK_GENRE "\xB8\xE8\xC7\xFA"
#define GBK_TRACK_1 "\xB5\xDA\xD2\xBB\xCA\xD7"
#define GBK_TRACK_2 "\xB5\xDA\xB6\xFE\xCA\xD7"

#define UTF8_ALBUM "\xE4\xB8\x93\xE8\xBE\x91"
#define UTF8_PERFORMER "\xE6\xAD\x8C\xE6\x89\x8B"
#define UTF8_GENRE "\xE6\xAD\x8C\xE6\x9B\xB2"
#define UTF8_TRACK_1 "\xE7\xAC\xAC\xE4\xB8\x80\xE9\xA6\x96"
#define UTF8_TRACK_2 "\xE7\xAC\xAC\xE4\xBA\x8C\xE9\xA6\x96"

static const char UTF8_CUE[] = "PERFORMER \"" UTF8_PERFORMER "\"\n"
							   "TITLE \"" UTF8_ALBUM "\"\n"
							   "FILE \"" UTF8_ALBUM ".wav\" WAVE\n"
							   "  TRACK 01 AUDIO\n"
							   "    TITLE \"" UTF8_TRACK_1 "\"\n"
							   "    INDEX 01 00:00:00\n"
							   "  TRACK 02 AUDIO\n"
							   "    TITLE \"" UTF8_TRACK_2 "\"\n"
							   "    INDEX 01 03:00:00\n";

static const char GBK_CUE[] = "REM GENRE \"" GBK_GENRE "\"\n"
							  "PERFORMER \"" GBK_PERFORMER "\"\n"
							  "TITLE \"" GBK_ALBUM "\"\n"
							  "FILE \"" GBK_ALBUM ".wav\" WAVE\n"
							  "  TRACK 01 AUDIO\n"
							  "    TITLE \"" GBK_TRACK_1 "\"\n"
							  "    INDEX 01 00:00:00\n"
							  "  TRACK 02 AUDIO\n"
							  "    TITLE \"" GBK_TRACK_2 "\"\n"
							  "    INDEX 01 03:00:00\n";

#define CHECK(cond, message)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                           \
	do {                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                               \
		if (!(cond)) {                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                 \
			fprintf(stderr, "test_cue_gbk: %s\n", message);                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                            \
			goto fail;                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                 \
		}                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                              \
	} while (0)

int main(void) {
	char dir[] = "/tmp/sonix-cue-gbk-XXXXXX";
	char cue_path[512];
	char wav_path[512];
	cue_sheet_t sheet;

	memset(&sheet, 0, sizeof(sheet));
	CHECK(mkdtemp(dir) != NULL, "mkdtemp failed");
	snprintf(cue_path, sizeof(cue_path), "%s/%s.cue", dir, UTF8_ALBUM);
	snprintf(wav_path, sizeof(wav_path), "%s/%s.wav", dir, UTF8_ALBUM);

	FILE *cue = fopen(cue_path, "wb");
	CHECK(cue != NULL, "cannot create GBK CUE fixture");
	CHECK(fwrite(GBK_CUE, 1, sizeof(GBK_CUE) - 1, cue) == sizeof(GBK_CUE) - 1, "cannot write GBK CUE fixture");
	fclose(cue);

	FILE *wav = fopen(wav_path, "wb");
	CHECK(wav != NULL, "cannot create WAV fixture");
	fclose(wav);

	bool ok = cue_parse(cue_path, &sheet);
	CHECK(ok, "GBK CUE sheet was rejected");
	CHECK(!sheet.split, "GBK CUE sheet was treated as split one-file-per-track");
	CHECK(sheet.track_count == 2, "GBK CUE sheet did not produce two tracks");
	CHECK(strcmp(sheet.album, UTF8_ALBUM) == 0, "album title was not converted to UTF-8");
	CHECK(strcmp(sheet.performer, UTF8_PERFORMER) == 0, "performer was not converted to UTF-8");
	CHECK(strcmp(sheet.genre, UTF8_GENRE) == 0, "REM GENRE was not converted to UTF-8");
	CHECK(strcmp(sheet.audio_path, wav_path) == 0, "FILE name was not converted to UTF-8 before resolving audio");
	CHECK(strcmp(sheet.tracks[0].title, UTF8_TRACK_1) == 0, "track 1 title was not converted to UTF-8");
	CHECK(strcmp(sheet.tracks[1].title, UTF8_TRACK_2) == 0, "track 2 title was not converted to UTF-8");
	CHECK(sheet.tracks[0].begin_ms == 0, "track 1 offset changed");
	CHECK(sheet.tracks[1].begin_ms == 180000, "track 2 offset changed");
	CHECK(sheet.tracks[0].end_ms == 180000, "track 1 end changed");

	unlink(cue_path);

	FILE *mixed = fopen(cue_path, "wb");
	CHECK(mixed != NULL, "cannot create mixed UTF-8 CUE fixture");
	unsigned char mixed_cue[sizeof(UTF8_CUE)];
	memcpy(mixed_cue, UTF8_CUE, sizeof(UTF8_CUE) - 1);
	mixed_cue[sizeof(UTF8_CUE) - 1] = 0x80;
	CHECK(fwrite(mixed_cue, 1, sizeof(mixed_cue), mixed) == sizeof(mixed_cue), "cannot write mixed UTF-8 CUE fixture");
	fclose(mixed);

	memset(&sheet, 0, sizeof(sheet));
	bool mixed_ok = cue_parse(cue_path, &sheet);
	CHECK(mixed_ok, "mixed UTF-8 CUE sheet was rejected");
	CHECK(sheet.track_count == 2, "mixed UTF-8 CUE sheet did not produce two tracks");
	CHECK(strcmp(sheet.album, UTF8_ALBUM) == 0, "valid UTF-8 album was mangled by GBK fallback");
	CHECK(strcmp(sheet.tracks[0].title, UTF8_TRACK_1) == 0, "valid UTF-8 track was mangled by GBK fallback");
	CHECK(strcmp(sheet.tracks[1].title, UTF8_TRACK_2) == 0, "valid UTF-8 track was mangled by GBK fallback");

	unlink(cue_path);
	unlink(wav_path);
	rmdir(dir);
	printf("test_cue_gbk: ok\n");
	return 0;

fail:
	if (dir[0] != '\0') {
		char path[512];
		snprintf(path, sizeof(path), "%s/%s.cue", dir, UTF8_ALBUM);
		unlink(path);
		snprintf(path, sizeof(path), "%s/%s.wav", dir, UTF8_ALBUM);
		unlink(path);
		rmdir(dir);
	}
	return 1;
}
