#!/usr/bin/env python3
"""
Builds the Tamil faces (tamil.ttf, tamil-bold.ttf) and the table that goes with
them (src/gui/fonts/tamil_table.h) out of Noto Sans Tamil.

A Tamil letter is a consonant and the sign written on it. Some signs are drawn
before the consonant, some around it, and many join it in a shape of their own.
A font says how in its GSUB and GPOS tables, which LVGL does not read. So every
letter is laid out here, once, by HarfBuzz, and stored as a glyph of its own
under a private-use code. The player only swaps the letter for its code
(src/gui/fonts/tamil.c).

The codes are worked out from two lists, the bases and the signs:

    TAMIL_FIRST_CODE + base * number of signs + sign

and the letters outside that grid follow it. Font and table come out of the
same run, and have to: never replace one without the other.

The generated files are checked into the repo, so building the player does NOT
need Python or any of this. To make them again, with the static (not variable)
NotoSansTamil-Regular.ttf, NotoSansTamil-Bold.ttf and their OFL.txt in a folder:

    pip install fonttools uharfbuzz
    python3 tools/gen_tamil_font.py path/to/folder
"""

import os
import shutil
import sys
import unicodedata

try:
    import uharfbuzz as hb
    from fontTools import subset
    from fontTools.ttLib import TTFont
    from fontTools.ttLib.tables._g_l_y_f import Glyph, GlyphComponent
except ImportError:
    sys.exit("needs fonttools and uharfbuzz: pip install fonttools uharfbuzz")

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PACKER = os.path.join(os.path.dirname(REPO_ROOT), "sonix-packer", "assets")
FONT_DIRS = [
    os.path.join(REPO_ROOT, "assets", "fonts"),
    os.path.join(PACKER, "R1", "usr", "resource", "sonix", "fonts"),
    os.path.join(PACKER, "R3PII", "usr", "resource", "sonix", "fonts"),
]
OUT_H = os.path.join(REPO_ROOT, "src", "gui", "fonts", "tamil_table.h")
LICENCE = "tamil-OFL.txt"
FACES = [("NotoSansTamil-Regular.ttf", "tamil.ttf"), ("NotoSansTamil-Bold.ttf", "tamil-bold.ttf")]

# Private use, and clear of LVGL's own symbols (U+F000 and up).
FIRST_CODE = 0xEB80

KSSA = "க்ஷ"
BASES = list("கஙசஜஞடணதநனபமயரறலளழவஶஷஸஹ") + [KSSA]
SIGNS = list("ாிீுூெேைொோௌ்")
# Letters outside the grid. The conjunct on its own is one: unlike a plain
# consonant it has no code in Unicode.
EXTRAS = [KSSA, "ஸ்ரீ", "ஶ்ரீ"]

# What the face answers for besides: the Tamil block and the two joiners.
KEEP = list(range(0x0B80, 0x0C00)) + [0x200C, 0x200D]


def letters():
    return [base + sign for base in BASES for sign in SIGNS] + EXTRAS


def check_codes():
    ours = set(range(FIRST_CODE, FIRST_CODE + len(letters())))
    for folder in FONT_DIRS:
        for root, _, names in os.walk(folder):
            for name in names:
                if not name.endswith((".ttf", ".otf")) or name.startswith("tamil"):
                    continue
                path = os.path.join(root, name)
                clash = ours & set(TTFont(path, lazy=True).getBestCmap())
                if clash:
                    sys.exit(f"{path} already uses U+{min(clash):04X}")


def build(source, dest):
    font = TTFont(source)
    if "fvar" in font:
        sys.exit(f"{source} is a variable font: the static one is needed")

    # Layout first, while the font still has its tables.
    shaper = hb.Font(hb.Face(hb.Blob.from_file_path(source)))
    order = font.getGlyphOrder()
    layouts = []
    for letter in letters():
        buf = hb.Buffer()
        buf.add_str(letter)
        buf.guess_segment_properties()
        hb.shape(shaper, buf)
        parts, x = [], 0
        for info, pos in zip(buf.glyph_infos, buf.glyph_positions):
            name = order[info.codepoint]
            if name in (".notdef", "dottedcircle", "uni25CC"):
                sys.exit(f"{source} cannot draw {letter}")
            parts.append((name, x + pos.x_offset, pos.y_offset))
            x += pos.x_advance
        layouts.append((parts, x))

    options = subset.Options()
    options.layout_features = []
    options.hinting = False
    options.glyph_names = True
    options.name_IDs = ["*"]
    options.notdef_outline = True
    subsetter = subset.Subsetter(options)
    subsetter.populate(unicodes=KEEP, glyphs={part[0] for parts, _ in layouts for part in parts})
    subsetter.subset(font)

    glyf, hmtx = font["glyf"], font["hmtx"]
    new = {}
    for i, (parts, advance) in enumerate(layouts):
        code = FIRST_CODE + i
        name = f"uni{code:04X}"
        glyph = Glyph()
        glyph.numberOfContours = -1
        glyph.components = []
        for part, x, y in parts:
            component = GlyphComponent()
            component.glyphName = part
            component.x, component.y = x, y
            component.flags = 0x0004  # ROUND_XY_TO_GRID
            glyph.components.append(component)
        glyf[name] = glyph
        glyph.recalcBounds(glyf)
        hmtx[name] = (advance, glyph.xMin)
        new[code] = name
    font.setGlyphOrder(glyf.glyphOrder)
    for table in font["cmap"].tables:
        if table.isUnicode():
            table.cmap.update(new)
    font["post"].formatType = 3.0
    font["head"].modified = font["head"].created  # the same input gives the same file
    font.recalcTimestamp = False
    font.save(dest)

    upem = font["head"].unitsPerEm
    bounds = [(glyf[name].yMin, glyf[name].yMax, code) for code, name in new.items()]
    low, high = min(bounds), max(bounds, key=lambda b: b[1])
    print(f"{os.path.basename(dest)}: {len(new)} letters, {os.path.getsize(dest)} bytes, "
          f"from {low[0] / upem:+.3f} em ({letters()[low[2] - FIRST_CODE]}) "
          f"to {high[1] / upem:+.3f} em ({letters()[high[2] - FIRST_CODE]})")


def write_table():
    def low_byte(char):
        return f"0x{ord(char) - 0x0B00:02X}"

    def entry(char):
        return f"\t{low_byte(char)}, // {unicodedata.name(char).split()[-1]}"

    out = [
        "// Generated by tools/gen_tamil_font.py together with tamil.ttf and",
        "// tamil-bold.ttf. Do not edit: the codes are the ones in those files.",
        "",
        "#ifndef TAMIL_TABLE_H",
        "#define TAMIL_TABLE_H",
        "",
        "#include <stdint.h>",
        "",
        f"#define TAMIL_FIRST_CODE 0x{FIRST_CODE:04X}",
        f"#define TAMIL_BASE_COUNT {len(BASES)}",
        f"#define TAMIL_SIGN_COUNT {len(SIGNS)}",
        "",
        "// The base that is not a single consonant: KA and SSA, joined.",
        f"#define TAMIL_BASE_KSSA {BASES.index(KSSA)}",
        "",
        "// The letters after the grid.",
        "#define TAMIL_CODE_KSSA (TAMIL_FIRST_CODE + TAMIL_BASE_COUNT * TAMIL_SIGN_COUNT)",
        "#define TAMIL_CODE_SRI (TAMIL_CODE_KSSA + 1)",
        "#define TAMIL_CODE_SHRI (TAMIL_CODE_KSSA + 2)",
        "#define TAMIL_LAST_CODE TAMIL_CODE_SHRI",
        "",
        "// Both lists hold the last byte of the code point, U+0Bxx.",
        "static const uint8_t TAMIL_BASES[] = {",
    ]
    out += [entry(b) for b in BASES if b != KSSA]
    out += ["};", "", "static const uint8_t TAMIL_SIGNS[] = {"]
    out += [entry(s) for s in SIGNS]
    out += ["};", "", "#endif // TAMIL_TABLE_H", ""]
    with open(OUT_H, "w", encoding="utf-8") as f:
        f.write("\n".join(out))


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    folder = sys.argv[1]
    check_codes()
    for source, name in FACES:
        first = os.path.join(FONT_DIRS[0], name)
        build(os.path.join(folder, source), first)
        for other in FONT_DIRS[1:]:
            shutil.copyfile(first, os.path.join(other, name))
    for font_dir in FONT_DIRS:
        shutil.copyfile(os.path.join(folder, "OFL.txt"), os.path.join(font_dir, LICENCE))
    write_table()


if __name__ == "__main__":
    main()
