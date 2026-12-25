#!/usr/bin/env python3
"""
Generates the SonixWeb icons (matching SonixLink's overlapping glassmorphism
style, differentiated with a cool cyan-blue gradient and a white globe glyph):

  assets/icons/sonixweb.png              112x112 (Wireless menu tile)
  assets/icons/sonixweb-icon-page.png    200x200 (SonixWeb settings page)
  src/gui/wireless/sonixweb_icons.c      LVGL ARGB8888 (BGRA) descriptors
"""

import os
from PIL import Image, ImageDraw, ImageFilter

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ICON_DIR = os.path.join(REPO_ROOT, "assets", "icons")
OUT_C = os.path.join(REPO_ROOT, "src", "gui", "wireless", "sonixweb_icons.c")


def make_gradient(w, h, c1, c2):
    img = Image.new("RGBA", (w, h), (0, 0, 0, 0))
    px = img.load()
    for y in range(h):
        for x in range(w):
            t = (x / max(1, w - 1) * 0.65 + y / max(1, h - 1) * 0.35)
            r = int(c1[0] + (c2[0] - c1[0]) * t)
            g = int(c1[1] + (c2[1] - c1[1]) * t)
            b = int(c1[2] + (c2[2] - c1[2]) * t)
            px[x, y] = (r, g, b, 255)
    return img


def render_icon(size: int) -> Image.Image:
    s = 4  # 4x supersampling for silky anti-aliased edges
    W = size * s
    canvas = Image.new("RGBA", (W, W), (0, 0, 0, 0))

    # 1. Back tilted rounded rectangle (cool deep blue -> vibrant cyan-blue)
    bw, bh = int(W * 0.64), int(W * 0.50)
    br = int(W * 0.11)
    back_mask = Image.new("L", (bw, bh), 0)
    ImageDraw.Draw(back_mask).rounded_rectangle((0, 0, bw - 1, bh - 1), radius=br, fill=255)
    back_grad = make_gradient(bw, bh, (24, 119, 242), (0, 200, 255))
    back_card = Image.new("RGBA", (bw, bh), (0, 0, 0, 0))
    back_card.paste(back_grad, (0, 0), back_mask)
    back_rot = back_card.rotate(18, expand=True, resample=Image.BICUBIC)
    canvas.alpha_composite(back_rot, (int(W * 0.04), int(W * 0.07)))

    # 2. Soft drop shadow behind front frosted card
    fx, fy = int(W * 0.38), int(W * 0.34)
    fw, fh = int(W * 0.55), int(W * 0.55)
    fr = int(W * 0.12)
    shadow = Image.new("RGBA", (W, W), (0, 0, 0, 0))
    ImageDraw.Draw(shadow).rounded_rectangle((fx, fy + int(W * 0.015), fx + fw, fy + fh + int(W * 0.015)), radius=fr, fill=(0, 80, 140, 95))
    shadow = shadow.filter(ImageFilter.GaussianBlur(radius=W * 0.025))
    canvas.alpha_composite(shadow)

    # 3. Frosted translucent front rounded square with crisp rim highlight
    front = Image.new("RGBA", (fw, fh), (0, 0, 0, 0))
    fmask = Image.new("L", (fw, fh), 0)
    ImageDraw.Draw(fmask).rounded_rectangle((0, 0, fw - 1, fh - 1), radius=fr, fill=255)
    fgrad = make_gradient(fw, fh, (130, 222, 255), (56, 152, 248))
    fgrad.putalpha(215)
    front.paste(fgrad, (0, 0), fmask)
    # Subtle glass border
    ImageDraw.Draw(front).rounded_rectangle(
        (int(s * 1.0), int(s * 1.0), fw - int(s * 1.0) - 1, fh - int(s * 1.0) - 1),
        radius=max(1, fr - s),
        outline=(255, 255, 255, 165),
        width=max(2, int(W * 0.012)),
    )

    # 4. Crisp white globe glyph centered inside the front card
    gcx, gcy = fw // 2, fh // 2
    gr = int(fw * 0.31)
    lw = max(3, int(W * 0.032))
    gdraw = ImageDraw.Draw(front)
    white = (255, 255, 255, 250)

    # Outer globe circle
    gdraw.ellipse((gcx - gr, gcy - gr, gcx + gr, gcy + gr), outline=white, width=lw)
    # Vertical meridian ellipse
    mx = int(gr * 0.46)
    gdraw.ellipse((gcx - mx, gcy - gr, gcx + mx, gcy + gr), outline=white, width=max(2, int(lw * 0.85)))
    # Equator line
    gdraw.line((gcx - gr + lw // 2, gcy, gcx + gr - lw // 2, gcy), fill=white, width=max(2, int(lw * 0.85)))
    # Subtle upper & lower latitude arcs
    ly = int(gr * 0.46)
    import math
    lx = int(math.sqrt(max(0, gr * gr - ly * ly)))
    gdraw.line((gcx - lx, gcy - ly, gcx + lx, gcy - ly), fill=white, width=max(2, int(lw * 0.72)))
    gdraw.line((gcx - lx, gcy + ly, gcx + lx, gcy + ly), fill=white, width=max(2, int(lw * 0.72)))

    canvas.alpha_composite(front, (fx, fy))
    return canvas.resize((size, size), Image.LANCZOS)


def to_lvgl_c_array(name: str, img: Image.Image) -> str:
    w, h = img.size
    rgba = img.convert("RGBA").tobytes()
    # LV_COLOR_FORMAT_ARGB8888 on little-endian is B, G, R, A
    out = []
    out.append(f"static const uint8_t {name}_data[] = {{")
    row = []
    for i in range(0, len(rgba), 4):
        r, g, b, a = rgba[i], rgba[i + 1], rgba[i + 2], rgba[i + 3]
        row.append(f"0x{b:02x}, 0x{g:02x}, 0x{r:02x}, 0x{a:02x}")
        if len(row) == 4:
            out.append("\t" + ", ".join(row) + ",")
            row = []
    if row:
        out.append("\t" + ", ".join(row) + ",")
    out.append("};")
    out.append("")
    out.append(f"const lv_image_dsc_t {name} = {{")
    out.append("\t.header = {")
    out.append("\t\t.magic = LV_IMAGE_HEADER_MAGIC,")
    out.append("\t\t.cf = LV_COLOR_FORMAT_ARGB8888,")
    out.append(f"\t\t.w = {w},")
    out.append(f"\t\t.h = {h},")
    out.append(f"\t\t.stride = {w * 4},")
    out.append("\t},")
    out.append(f"\t.data_size = sizeof({name}_data),")
    out.append(f"\t.data = {name}_data,")
    out.append("};")
    out.append("")
    return "\n".join(out)


def render_quick_icon(size: int = 46) -> Image.Image:
    import math
    s = 4
    W = size * s
    img = Image.new("RGBA", (W, W), (255, 255, 255, 0))
    d = ImageDraw.Draw(img)
    cx, cy = W // 2, W // 2
    r = int(W * 0.36)
    lw = max(3, int(W * 0.065))
    white = (255, 255, 255, 255)
    d.ellipse((cx - r, cy - r, cx + r, cy + r), outline=white, width=lw)
    mx = int(r * 0.48)
    d.ellipse((cx - mx, cy - r, cx + mx, cy + r), outline=white, width=max(2, int(lw * 0.85)))
    d.line((cx - r + lw // 2, cy, cx + r - lw // 2, cy), fill=white, width=max(2, int(lw * 0.85)))
    ly = int(r * 0.46)
    lx = int(math.sqrt(max(0, r * r - ly * ly)))
    d.line((cx - lx, cy - ly, cx + lx, cy - ly), fill=white, width=max(2, int(lw * 0.72)))
    d.line((cx - lx, cy + ly, cx + lx, cy + ly), fill=white, width=max(2, int(lw * 0.72)))
    return img.resize((size, size), Image.LANCZOS)


def main():
    os.makedirs(ICON_DIR, exist_ok=True)
    menu_img = render_icon(112)
    page_img = render_icon(200)
    quick_img = render_quick_icon(46)
    menu_img.save(os.path.join(ICON_DIR, "sonixweb.png"))
    page_img.save(os.path.join(ICON_DIR, "sonixweb-icon-page.png"))

    with open(OUT_C, "w", encoding="utf-8", newline="\n") as f:
        f.write("// Generated by tools/gen_sonixweb_icons.py -- do not edit.\n")
        f.write('#include "lvgl/lvgl.h"\n\n')
        f.write(to_lvgl_c_array("icon_menu_sonixweb", menu_img))
        f.write(to_lvgl_c_array("icon_sonixweb_page", page_img))
        f.write(to_lvgl_c_array("icon_sonixweb_quick", quick_img))

    print("generated sonixweb icons and", OUT_C)


if __name__ == "__main__":
    main()
