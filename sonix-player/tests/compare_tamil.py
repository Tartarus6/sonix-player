#!/usr/bin/env python3
"""
Puts what the player draws for Tamil beside what HarfBuzz draws.

Each text goes two ways: through tamil_shape() and the generated face, one
glyph after another as LVGL does it, and through HarfBuzz with the Noto Sans
Tamil the face was made from. The outlines have to come out the same.

A single letter has to match HarfBuzz to the unit. For words HarfBuzz is told to
leave out the font's kerning (its "dist" feature), which moves some letters
closer to the next by up to a pixel or so at 24 px: the player draws every
script without kerning.

    pip install fonttools uharfbuzz
    make test
    python3 tests/compare_tamil.py path/to/the/noto/folder
"""

import os
import subprocess
import sys

import uharfbuzz as hb
from fontTools.pens.recordingPen import DecomposingRecordingPen
from fontTools.pens.transformPen import TransformPen
from fontTools.ttLib import TTFont

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))
from gen_tamil_font import FACES, letters  # noqa: E402

WORDS = ("கெ கே கை கொ கோ கௌ கு கூ டி டீ க்ஷ க்ஷே ஸ்ரீ தமிழ் இசை பாடல்கள் காதல் ரோஜாவே "
         "ககெ கெக ஔவையார் ஃபோட்டோ மௌனம் லக்ஷ்மி ஸ்ரீராம் ஜூலை ௧௨௩ "
         "நெஞ்சுக்குள்ளே முன்பே வா என் அன்பே வா கண்ணே கலைமானே").split()


def outline(font, glyphs):
    """The contours of `glyphs`, (name, x, y) each, as one sorted list."""
    names = font.getGlyphSet()
    contours, current = [], []
    for name, x, y in glyphs:
        pen = DecomposingRecordingPen(names)
        names[name].draw(TransformPen(pen, (1, 0, 0, 1, x, y)))
        for step in pen.value:
            current.append(step)
            if step[0] in ("closePath", "endPath"):
                contours.append(repr(current))
                current = []
    return sorted(contours)


def by_harfbuzz(font, shaper, text, kerning):
    buf = hb.Buffer()
    buf.add_str(text)
    buf.guess_segment_properties()
    hb.shape(shaper, buf, {"dist": kerning})
    order, glyphs, x = font.getGlyphOrder(), [], 0
    for info, pos in zip(buf.glyph_infos, buf.glyph_positions):
        glyphs.append((order[info.codepoint], x + pos.x_offset, pos.y_offset))
        x += pos.x_advance
    return outline(font, glyphs), x


def by_player(font, shaped):
    cmap, glyphs, x = font.getBestCmap(), [], 0
    for char in shaped:
        name = cmap[ord(char)]
        glyphs.append((name, x, 0))
        x += font["hmtx"][name][0]
    return outline(font, glyphs), x


def main():
    single = letters()
    texts = single + WORDS
    shaped = subprocess.run([os.path.join(ROOT, "build_host", "test_tamil"), "--shape"],
                            input="\n".join(texts) + "\n", capture_output=True, text=True, check=True).stdout.split("\n")
    bad = 0
    for source, name in FACES:
        path = os.path.join(sys.argv[1], source)
        noto, ours = TTFont(path), TTFont(os.path.join(ROOT, "assets", "fonts", name))
        shaper = hb.Font(hb.Face(hb.Blob.from_file_path(path)))
        for text, codes in zip(texts, shaped):
            if by_harfbuzz(noto, shaper, text, text in single) != by_player(ours, codes):
                print(f"{name}: {text} differs")
                bad += 1
    print(f"compare_tamil: {len(texts)} texts in {len(FACES)} faces, {bad} differ")
    sys.exit(bool(bad))


if __name__ == "__main__":
    main()
