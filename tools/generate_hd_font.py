#!/usr/bin/env python3
"""Generate 4x HD font atlas + metrics for ff9-win32 from PS1 DB_FONT and Steam TBUDGoStd-Bold.

Reads:
  - PS1 NTSC-U DB_FONT (0xD0000) and glyph sheet TIM (0x40000) from disks/us/FF9.IMG
  - Steam Unity resources.assets -> p_fa.mpc (pid 3340, 1024-byte tail swap -> LZMA ->
    CAB -> TBUDGoStd-Bold OpenType/TrueType font, 3.64 MB)

Outputs (default under mods/steam_imported/ui/font/):
  - font_atlas.png   : 1024x512 RGBA PNG, R=fill alpha, G=outline alpha, B=0, A=max(R, G)
  - font_metrics.tsv : TSV mapping all 0xB2 (178) glyphs from (ps1_u, ps1_v, ps1_clut_row)
                       to (atlas_u, atlas_v, atlas_w, atlas_h, ps1_w, ps1_dx, ps1_advance)
  - Refreshes mods/steam_imported/.ff9_manifest using native Python os.walk.
"""
import argparse
import io
import lzma
import os
import struct
import sys
from PIL import Image, ImageChops, ImageDraw, ImageFilter, ImageFont

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from encounter_catalog import Img, db_find, db_items, find_image, u16, u32
from ff9text import CHARMAP

DEFAULT_STEAM_ASSETS = (
    "/mnt/c/Program Files (x86)/Steam/steamapps/common/"
    "FINAL FANTASY IX/x64/FF9_Data/resources.assets"
)
DEFAULT_MOD_ROOT = os.path.join(ROOT, "mods", "steam_imported")
DEFAULT_OUT_DIR = os.path.join(DEFAULT_MOD_ROOT, "ui", "font")

PS1_GLYPH_H = 13
SCALE = 4
ATLAS_W = 1024
ATLAS_H = 512
GRID_COLS = 20
GRID_ROWS = 9
CELL_W = 50   # max glyph width 10*4=40, leaving >=5px horizontal padding each side
CELL_H = 56   # glyph height 13*4=52, leaving 2px vertical padding top & bottom
PAD_X = 5
PAD_Y = 2

# Verified overrides / additions to tools/ff9text.py CHARMAP against PS1 NTSC-U TIM bitmap:
# - 0x7E/0x7F/0xAC match the actual PS1 quote slant
# - 0x87/0x8E/0xA7/0xA8/0xAE are present in TBUDGoStd-Bold
# - 0xA9 (smiley face) is not in TBUDGoStd-Bold and uses smooth PS1 bitmap upscaling
EXTRA_CHARMAP = {
    0x7E: "\u2019",  # ’ (right single quote / apostrophe)
    0x7F: "\u201d",  # ” (right double quote)
    0x87: "\u2208",  # ∈
    0x8E: "\u220b",  # ∋
    0xA7: "\u2642",  # ♂
    0xA8: "\u2640",  # ♀
    0xAC: "\u2018",  # ‘ (left single quote)
    0xAE: "\u203b",  # ※
}


def load_ps1_font():
    """Load PS1 DB_FONT glyph table (0x00..0xB1) and 4bpp glyph sheet from FF9.IMG."""
    img = Img(find_image(1))
    d = img.file(1, 0x271A)
    f = db_find(d, 0xD0000)
    count = u16(d, f + 8)

    o = db_find(d, 0x40000)
    flags = u32(d, o + 4)
    p = o + 8
    if flags & 8:
        p += u32(d, p)
    px_w = u16(d, p + 8)
    px_h = u16(d, p + 10)
    pix = d[p + 12 : p + u32(d, p)]

    glyphs = []
    for c in range(count):
        g = u32(d, f + 12 + 4 * c)
        glyphs.append({
            "code": c,
            "u": g & 0xFF,
            "v": (g >> 8) & 0xFF,
            "w": (g >> 16) & 0xF,
            "dx": (g >> 20) & 3,
            "clut_row": (g >> 22) & 1,
            "advance": (g >> 28) & 0xF,
        })

    return glyphs, pix, px_w, px_h, d


UI_SHEET_X = 0x3C0
UI_SHEET_Y = 0x100
UI_ATLAS_W = 1024
UI_ATLAS_H = 512
UI_PACK_PAD = 4

# Exact first 16 bytes of g_uiSprites in NTSC-U SLUS_012.51 (0x58ED0)
G_UI_SPRITES_SIG = bytes([
    0x00, 0x00, 0x24, 0x38, 0x00, 0x00, 0x1F, 0x00,
    0xE3, 0x15, 0x24, 0x3B, 0x17, 0x0D, 0x1F, 0x00,
])

# text_buildSmall codes in 0x01..0x3F that are NOT literal ASCII (bar, solid block, arrow)
SMALL_FONT_NON_ASCII = {0x20, 0x3C, 0x3E}


def load_ui_vram_from_db(db_data):
    """Unpack all TIM blocks in DB 0x271A into a 1024x512 16-bit virtual VRAM buffer."""
    vram = bytearray(1024 * 512 * 2)
    for key, off in db_items(db_data):
        if (key >> 16) != 4:
            continue
        flags = u32(db_data, off + 4)
        p = off + 8
        if flags & 8:
            cb = u32(db_data, p)
            cx, cy, cw, ch = u16(db_data, p + 4), u16(db_data, p + 6), u16(db_data, p + 8), u16(db_data, p + 10)
            for y in range(ch):
                src = p + 12 + y * cw * 2
                dst = ((cy + y) * 1024 + cx) * 2
                vram[dst : dst + cw * 2] = db_data[src : src + cw * 2]
            p += cb
        px, py, pw, ph = u16(db_data, p + 4), u16(db_data, p + 6), u16(db_data, p + 8), u16(db_data, p + 10)
        for y in range(ph):
            src = p + 12 + y * pw * 2
            dst = ((py + y) * 1024 + px) * 2
            vram[dst : dst + pw * 2] = db_data[src : src + pw * 2]
    return vram


def vram_ui_4bpp(vram, u, v):
    word = struct.unpack_from("<H", vram, ((UI_SHEET_Y + v) * 1024 + UI_SHEET_X + (u >> 2)) * 2)[0]
    return (word >> ((u & 3) * 4)) & 0xF


def load_ui_sprites_table():
    """Load g_uiSprites SpriteDef array from disks/us/SLUS_012.51."""
    exe_path = os.path.join(ROOT, "disks", "us", "SLUS_012.51")
    with open(exe_path, "rb") as f:
        exe = f.read()
    base = exe.find(G_UI_SPRITES_SIG)
    if base < 0:
        raise RuntimeError(f"Could not locate g_uiSprites signature in {exe_path}")

    def get(idx):
        return struct.unpack_from("<BBHBBBB", exe, base + idx * 8)

    return get


def build_ui_outline_from_fill(fill_img, scale=SCALE):
    """Build crisp rim + subtle drop-shadow outline alpha suited to compact UI sprites."""
    w, h = fill_img.size
    # Compact 1 HD px + slight blur rim keeps small 6x7..8x10 glyphs sharp and legible
    rim_radius = 3 if scale <= 2 else 5
    rim = fill_img.filter(ImageFilter.MaxFilter(rim_radius))

    shadow = Image.new("L", (w, h), 0)
    shadow_steps = max(1, scale - 1)
    for step in range(1, shadow_steps + 1):
        shifted = ImageChops.offset(fill_img, step, step)
        dr = ImageDraw.Draw(shifted)
        dr.rectangle([0, 0, w - 1, step - 1], fill=0)
        dr.rectangle([0, 0, step - 1, h - 1], fill=0)
        shadow = ImageChops.lighter(shadow, shifted)

    outline = ImageChops.lighter(rim, shadow)
    outline = ImageChops.lighter(outline, fill_img)
    return outline


def render_ui_ps1_fallback_fill(vram, u, v, w, h, clut_row, ps1_fill_indices, scale=SCALE):
    """Smooth 4x upscaling of a VRAM_UI_SHEET 4bpp sprite fill mask."""
    src = Image.new("L", (w, h), 0)
    sp = src.load()
    for yy in range(h):
        for xx in range(w):
            raw = vram_ui_4bpp(vram, u + xx, v + yy)
            if clut_row in (0, 1):
                val = (raw >> 2) & 3 if clut_row else (raw & 3)
                if val == 1:
                    sp[xx, yy] = 255
                elif val == 2:
                    sp[xx, yy] = 160
            else:
                if raw == ps1_fill_indices[0]:
                    sp[xx, yy] = 255
                elif raw in ps1_fill_indices[1:]:
                    sp[xx, yy] = 180

    ss = 2
    hi = src.resize((w * scale * ss, h * scale * ss), Image.Resampling.LANCZOS)
    hi = hi.point(lambda x: 0 if x < 70 else (255 if x > 185 else int((x - 70) * 255 / 115)))
    return hi.resize((w * scale, h * scale), Image.Resampling.LANCZOS)


def render_ui_ttf_fill(sfnt_bytes, text, vram, u, v, w, h, clut_row, ps1_fill_indices,
                       target_cap_px, scale=SCALE, font_cache=None):
    """Render single glyph or short label word from TBUDGoStd-Bold into (w*scale, h*scale) L mask."""
    ss = 2
    tw = w * scale
    th = h * scale
    cw = tw * ss
    ch_h = th * ss

    # Compute PS1 fill bounds to match optical placement
    ps1_xs, ps1_ys = [], []
    for yy in range(h):
        for xx in range(w):
            raw = vram_ui_4bpp(vram, u + xx, v + yy)
            if clut_row in (0, 1):
                val = (raw >> 2) & 3 if clut_row else (raw & 3)
                hit = val in ps1_fill_indices
            else:
                hit = raw in ps1_fill_indices
            if hit:
                ps1_xs.append(xx)
                ps1_ys.append(yy)

    # Calibrate font for target cap height (in 2x supersampled pixels)
    target_cap_ss = target_cap_px * scale * ss
    if font_cache is not None and target_cap_ss in font_cache:
        font_ss = font_cache[target_cap_ss]
    else:
        best_err = 1e9
        font_ss = None
        for sz in range(max(8, int(target_cap_ss * 0.95)), int(target_cap_ss * 1.7) + 2):
            f = ImageFont.truetype(io.BytesIO(sfnt_bytes), sz)
            bb = f.getbbox("H", anchor="ls")
            cap_h = -bb[1]
            err = abs(cap_h - target_cap_ss)
            if err < best_err:
                best_err = err
                font_ss = f
        if font_cache is not None:
            font_cache[target_cap_ss] = font_ss

    pad = 128
    scratch = Image.new("L", (pad * 4, pad * 3), 0)
    dr = ImageDraw.Draw(scratch)
    dr.text((pad, pad), text, fill=255, font=font_ss, anchor="ls")
    bbox = scratch.getbbox()
    if bbox is None:
        return Image.new("L", (tw, th), 0)

    crop = scratch.crop(bbox)
    bw, bh = crop.size

    # Leave crisp rim/outline padding inside the cell so outlines never clip at cell edge
    rim_x = max(2, int(round(scale * ss * 0.75)))
    rim_y_top = max(2, int(round(scale * ss * 0.5)))
    rim_y_bot = max(2, int(round(scale * ss * 0.75)))
    avail_w = max(4 * ss, cw - rim_x * 2)
    avail_h = max(4 * ss, ch_h - rim_y_top - rim_y_bot)

    new_w, new_h = bw, bh
    if new_w > avail_w:
        new_w = avail_w
    if new_h > avail_h:
        ratio = avail_h / float(new_h)
        new_h = avail_h
        new_w = max(2, min(new_w, int(round(bw * ratio))))
    if (new_w, new_h) != (bw, bh):
        crop = crop.resize((new_w, new_h), Image.Resampling.LANCZOS)

    # Center optically inside the PS1 fill bbox (clamped to rim margins)
    if ps1_xs and ps1_ys:
        cx = ((min(ps1_xs) + max(ps1_xs) + 1) * 0.5) * scale * ss
        cy = ((min(ps1_ys) + max(ps1_ys) + 1) * 0.5) * scale * ss
        x_left = int(round(cx - new_w * 0.5))
        y_top = int(round(cy - new_h * 0.5))
    else:
        x_left = rim_x + (avail_w - new_w) // 2
        y_top = rim_y_top + (avail_h - new_h) // 2

    x_left = max(rim_x, min(x_left, cw - rim_x - new_w))
    y_top = max(rim_y_top, min(y_top, ch_h - rim_y_bot - new_h))

    canvas = Image.new("L", (cw, ch_h), 0)
    canvas.paste(crop, (x_left, y_top))
    return canvas.resize((tw, th), Image.Resampling.LANCZOS)


def collect_ui_sheet_sprites(vram, get_sprite):
    """Collect all target VRAM_UI_SHEET (0x3C0, 0x100) digit, label, and small-font sprites."""
    entries = []

    # 1. text_buildDigits (8x10, v=0x40, clut_row=2, fill=1, outline=4)
    #    Note: ':' (0x3A * 8 - 0x1E8 = 0xE8) shares u=0xE8 with '/'.
    for ch in "0123456789/":
        u = 0xE8 if ch == "/" else ((ord(ch) * 8 - 0x1E8) & 0xFF)
        entries.append((f"digit_{ch}", u, 0x40, 8, 10, 2, 1, 4, ch, (1, 2, 3), 7.5))

    # 2. Status tag sprites sharing 0x3EE4 (clut_row=2, fill=1, outline=4)
    #    Includes UI_SPRITE_TIME (0xB1) clock icon (indices 0..4 only: face/AA/hand/outline).
    for name, idx, txt, cap in [
        ("tag_HP", 0xAF, "HP", 6.0),
        ("tag_MP", 0xB0, "MP", 6.0),
        ("tag_G", 0xB2, "G", 6.5),
        ("tag_Lv", 0xB4, "Lv", 6.5),
    ]:
        u, v, _clut, w, h, _b6, _b7 = get_sprite(idx)
        entries.append((name, u, v, w, h, 2, 1, 4, txt, (1, 2, 3), cap))
    u, v, _clut, w, h, _b6, _b7 = get_sprite(0xB1)
    entries.append(("icon_TIME", u, v, w, h, 2, 1, 4, None, (1, 2, 3), 0.0))

    # 3. HELP tag (g_uiSprites[0xB7], 0x3EA4, fill=10, outline=5)
    u, v, _clut, w, h, _b6, _b7 = get_sprite(0xB7)
    entries.append(("tag_HELP", u, v, w, h, 2, 10, 5, "HELP", (10, 11), 5.5))

    # 4. ui_buildDigits (g_uiSprites[0x22..0x2D], 0x3924, fill=8, outline=6)
    for i, ch in enumerate("0123456789%/"):
        u, v, _clut, w, h, _b6, _b7 = get_sprite(0x22 + i)
        entries.append((f"sdigit_{ch}", u, v, w, h, 2, 8, 6, ch, (8, 1, 2, 3), 5.0))

    # 5. ui_buildLabel (0x38A4 / 0x38E4, fill=1, outline=9)
    label_items = [(str(i), 0x2E + i) for i in range(10)]
    label_items += [("&", 0x38)]
    label_items += [(chr(ord("A") + i), 0x39 + i) for i in range(26)]
    label_items += [(".", 0xC2), ("_", 0xDF)]
    for ch, idx in label_items:
        u, v, _clut, w, h, _b6, _b7 = get_sprite(idx)
        entries.append((f"label_{ch}", u, v, w, h, 2, 1, 9, ch, (1, 2, 3), 5.0))

    # 6. text_buildSmall (SPRT_8, 8x8, v=0x80, 0x88, 0x90, clut_row=0 and 1)
    for clut_row in (0, 1):
        fill_idx = 4 if clut_row else 1
        outline_idx = 12 if clut_row else 3
        for row_idx in range(3):
            v = 0x80 + row_idx * 8
            for col in range(32):
                u = col * 8
                non_empty = False
                for yy in range(8):
                    for xx in range(8):
                        raw = vram_ui_4bpp(vram, u + xx, v + yy)
                        val = (raw >> 2) & 3 if clut_row else (raw & 3)
                        if val != 0:
                            non_empty = True
                            break
                    if non_empty:
                        break
                if not non_empty:
                    continue
                code = row_idx * 32 + col
                txt = None
                if clut_row == 0 and 0x01 <= code <= 0x3F and code not in SMALL_FONT_NON_ASCII:
                    txt = chr(0x20 + code)
                name = f"small_{clut_row}_{u:02X}_{v:02X}"
                entries.append((name, u, v, 8, 8, clut_row, fill_idx, outline_idx, txt, (1, 2), 6.0))

    # Guarantee no duplicate (ps1_u, ps1_v, clut_row) keys
    seen = set()
    for e in entries:
        key = (e[1], e[2], e[5])
        if key in seen:
            raise RuntimeError(f"Duplicate UI sprite key {key} for {e[0]}")
        seen.add(key)

    return entries


def generate_ui_digits_atlas(db_data, sfnt_bytes, supported_cps, out_dir, scale=SCALE):
    """Render and shelf-pack VRAM_UI_SHEET digits/labels into ui_digits_atlas.png + metrics TSV."""
    vram = load_ui_vram_from_db(db_data)
    get_sprite = load_ui_sprites_table()
    entries = collect_ui_sheet_sprites(vram, get_sprite)

    atlas_r = Image.new("L", (UI_ATLAS_W, UI_ATLAS_H), 0)
    atlas_g = Image.new("L", (UI_ATLAS_W, UI_ATLAS_H), 0)
    atlas_b = Image.new("L", (UI_ATLAS_W, UI_ATLAS_H), 0)
    atlas_a = Image.new("L", (UI_ATLAS_W, UI_ATLAS_H), 0)

    font_cache = {}
    cur_x = UI_PACK_PAD
    cur_y = UI_PACK_PAD
    shelf_h = 0
    rows = []
    ttf_count = 0
    fallback_count = 0

    for name, u, v, w, h, clut_row, fill_idx, outline_idx, txt, ps1_fill_idx, cap_px in entries:
        aw = w * scale
        ah = h * scale
        if cur_x + aw + UI_PACK_PAD > UI_ATLAS_W:
            cur_x = UI_PACK_PAD
            cur_y += shelf_h + UI_PACK_PAD
            shelf_h = 0
        if cur_y + ah + UI_PACK_PAD > UI_ATLAS_H:
            raise RuntimeError(f"ui_digits_atlas ({UI_ATLAS_W}x{UI_ATLAS_H}) overflowed at {name}")

        use_ttf = (
            sfnt_bytes is not None
            and txt is not None
            and all(ord(c) in supported_cps for c in txt)
        )
        if use_ttf:
            fill_img = render_ui_ttf_fill(
                sfnt_bytes, txt, vram, u, v, w, h, clut_row, ps1_fill_idx,
                cap_px, scale=scale, font_cache=font_cache,
            )
            ttf_count += 1
        else:
            fill_img = render_ui_ps1_fallback_fill(
                vram, u, v, w, h, clut_row, ps1_fill_idx, scale=scale,
            )
            fallback_count += 1

        outline_img = build_ui_outline_from_fill(fill_img, scale=scale)
        alpha_img = ImageChops.lighter(fill_img, outline_img)

        atlas_r.paste(fill_img, (cur_x, cur_y))
        atlas_g.paste(outline_img, (cur_x, cur_y))
        atlas_a.paste(alpha_img, (cur_x, cur_y))

        rows.append((name, u, v, w, h, clut_row, fill_idx, outline_idx, cur_x, cur_y, aw, ah))
        cur_x += aw + UI_PACK_PAD
        if ah > shelf_h:
            shelf_h = ah

    os.makedirs(out_dir, exist_ok=True)
    atlas_path = os.path.join(out_dir, "ui_digits_atlas.png")
    metrics_path = os.path.join(out_dir, "ui_digits_metrics.tsv")

    atlas_rgba = Image.merge("RGBA", (atlas_r, atlas_g, atlas_b, atlas_a))
    atlas_rgba.save(atlas_path, optimize=True)

    with open(metrics_path, "w", encoding="utf-8", newline="\n") as f:
        f.write(f"# ff9_ui_digits_metrics v1 atlas_w={UI_ATLAS_W} atlas_h={UI_ATLAS_H} scale={scale}\n")
        f.write("name\tps1_u\tps1_v\tps1_w\tps1_h\tclut_row\tfill_idx\toutline_idx\tatlas_u\tatlas_v\tatlas_w\tatlas_h\n")
        for r in rows:
            f.write("\t".join(str(x) for x in r) + "\n")

    print(
        f"Generated {atlas_path} ({UI_ATLAS_W}x{UI_ATLAS_H}, {os.path.getsize(atlas_path)} bytes) "
        f"and {metrics_path} ({len(rows)} sprites: {ttf_count} TTF, {fallback_count} PS1-upscaled, "
        f"used_y={cur_y + shelf_h + UI_PACK_PAD}/{UI_ATLAS_H})"
    )


def ps1_pixel(pix, px_w, u, v, clut_row):
    b = pix[v * px_w * 2 + (u >> 1)]
    nibble = (b >> 4) if (u & 1) else (b & 0xF)
    return (nibble >> 2) & 3 if clut_row else (nibble & 3)


def extract_steam_font_bytes(resources_assets_path):
    """Extract TBUDGoStd-Bold SFNT bytes from Steam's resources.assets -> p_fa.mpc (pid 3340)."""
    with open(resources_assets_path, "rb") as f:
        meta_size, _file_size, _version, data_offset, _endian = struct.unpack(
            ">IIIIB", f.read(17)
        )
        f.seek(20)
        b = f.read(meta_size)

    pos = b.index(b"\x00") + 1 + 5
    type_count, = struct.unpack_from("<I", b, pos)
    pos += 4
    for _ in range(type_count):
        cid, = struct.unpack_from("<i", b, pos)
        pos += 4 + (32 if cid < 0 else 16)
    obj_count, = struct.unpack_from("<I", b, pos)
    pos += 4
    if (20 + pos) % 4:
        pos += 4 - ((20 + pos) % 4)

    target = None
    for i in range(obj_count):
        pid, bstart, bsize, _tid, cid = struct.unpack_from("<QIIIH", b, pos + i * 28)
        if pid == 3340 and cid == 49:
            target = (data_offset + bstart, bsize)
            break

    if target is None:
        raise RuntimeError("Could not locate p_fa.mpc (pid 3340, TextAsset) in resources.assets")

    with open(resources_assets_path, "rb") as f:
        f.seek(target[0])
        raw = f.read(target[1])

    nlen, = struct.unpack_from("<I", raw, 0)
    name = raw[4 : 4 + nlen].decode("utf-8", "replace")
    if name != "p_fa.mpc":
        raise RuntimeError(f"Expected TextAsset 'p_fa.mpc' at pid 3340, found {name!r}")
    p = (4 + nlen + 3) & ~3
    dlen, = struct.unpack_from("<I", raw, p)
    data = raw[p + 4 : p + 4 + dlen]

    # 1024-byte tail swap decrypts the UnityWeb v3 AssetBundle
    dec = bytearray(data)
    dec[:1024], dec[-1024:] = data[-1024:], data[:1024]
    if not dec.startswith(b"UnityWeb\x00"):
        raise RuntimeError("Decrypted p_fa.mpc does not start with UnityWeb header")

    idx = dec.index(0) + 1 + 4
    idx = dec.index(0, idx) + 1
    idx = dec.index(0, idx) + 1
    _min_size, hdr_size = struct.unpack_from(">II", dec, idx)
    uncomp = lzma.decompress(bytes(dec[hdr_size:]))

    # First file in bundle directory (CAB-*)
    fname_end = uncomp.index(0, 4)
    foff, fsize = struct.unpack_from(">II", uncomp, fname_end + 1)
    cab = uncomp[foff : foff + fsize]

    # Locate m_FontData (u32 byte length + SFNT signature) after TBUDGoStd-Bold header
    tb_off = cab.find(b"TBUDGoStd-Bold")
    if tb_off < 0:
        raise RuntimeError("TBUDGoStd-Bold not found in decompressed p_fa.mpc CAB")
    scan_start = (tb_off + 3) & ~3
    for off in range(scan_start, min(len(cab) - 8, scan_start + 65536), 4):
        val, = struct.unpack_from("<I", cab, off)
        if 100000 < val <= len(cab) - off - 4:
            sig = cab[off + 4 : off + 8]
            if sig in (b"\x00\x01\x00\x00", b"OTTO", b"true"):
                return cab[off + 4 : off + 4 + val]

    raise RuntimeError("SFNT font payload not found inside TBUDGoStd-Bold object")


def parse_sfnt_cmap(sfnt_bytes):
    """Return set of supported Unicode codepoints in an SFNT font."""
    num_tables, = struct.unpack_from(">H", sfnt_bytes, 4)
    cmap_off = None
    for i in range(num_tables):
        tag = sfnt_bytes[12 + i * 16 : 16 + i * 16]
        off, _length = struct.unpack_from(">II", sfnt_bytes, 12 + i * 16 + 8)
        if tag == b"cmap":
            cmap_off = off
            break
    if cmap_off is None:
        return set()

    n_sub, = struct.unpack_from(">H", sfnt_bytes, cmap_off + 2)
    supported = set()
    for i in range(n_sub):
        _plat, _enc, sub_off = struct.unpack_from(">HHI", sfnt_bytes, cmap_off + 4 + i * 8)
        so = cmap_off + sub_off
        fmt, = struct.unpack_from(">H", sfnt_bytes, so)
        if fmt == 4:
            sc = struct.unpack_from(">H", sfnt_bytes, so + 6)[0] // 2
            ends = struct.unpack_from(f">{sc}H", sfnt_bytes, so + 14)
            starts = struct.unpack_from(f">{sc}H", sfnt_bytes, so + 14 + sc * 2 + 2)
            for s, e in zip(starts, ends):
                if s != 0xFFFF:
                    supported.update(range(s, e + 1))
        elif fmt == 12:
            ng, = struct.unpack_from(">I", sfnt_bytes, so + 12)
            for g in range(ng):
                s, e, _gid = struct.unpack_from(">III", sfnt_bytes, so + 16 + g * 12)
                supported.update(range(s, e + 1))
    return supported


def build_outline_from_fill(fill_img, scale=SCALE):
    """Build crisp FF9-style drop-shadow + subtle dark rim outline alpha from fill alpha."""
    w, h = fill_img.size
    # Subtle 1px dark rim around fill (keeps fill edges crisp on light backgrounds)
    rim = fill_img.filter(ImageFilter.MaxFilter(3))

    # PS1 FF9 signature drop-shadow: +1 PS1 px (+scale HD px) right & down
    # Build stepped shadow from (+1,+1) to (+scale, +scale) for solid, gap-free shadow
    shadow = Image.new("L", (w, h), 0)
    for step in range(1, scale + 1):
        shifted = ImageChops.offset(fill_img, step, step)
        # Clear wrapped top/left edges from ImageChops.offset
        dr = ImageDraw.Draw(shifted)
        dr.rectangle([0, 0, w - 1, step - 1], fill=0)
        dr.rectangle([0, 0, step - 1, h - 1], fill=0)
        shadow = ImageChops.lighter(shadow, shifted)

    # Combine rim + shadow + fill so G covers both the outline/shadow and AA border seamlessly
    outline = ImageChops.lighter(rim, shadow)
    outline = ImageChops.lighter(outline, fill_img)
    return outline


def render_ps1_fallback_fill(pix, px_w, glyph, scale=SCALE):
    """Smooth vector-like 4x upscaling of a PS1 glyph's fill mask for special symbols."""
    gw = glyph["w"]
    gh = PS1_GLYPH_H
    u, v, cr = glyph["u"], glyph["v"], glyph["clut_row"]
    # Extract fill mask (PS1 value 1 = primary fill, value 2 = AA/mid fill, value 3 = shadow)
    src = Image.new("L", (gw, gh), 0)
    sp = src.load()
    for yy in range(gh):
        for xx in range(gw):
            val = ps1_pixel(pix, px_w, u + xx, v + yy, cr)
            if val == 1:
                sp[xx, yy] = 255
            elif val == 2:
                sp[xx, yy] = 160

    # Upscale 2x beyond target with Lanczos, apply crisp smoothstep, then downsample 2x
    ss = 2
    hi = src.resize((gw * scale * ss, gh * scale * ss), Image.Resampling.LANCZOS)
    hi = hi.point(lambda x: 0 if x < 70 else (255 if x > 185 else int((x - 70) * 255 / 115)))
    fill = hi.resize((gw * scale, gh * scale), Image.Resampling.LANCZOS)
    return fill


def calibrate_font(sfnt_bytes, scale=SCALE):
    """Pick font size at 2x supersampling so 'H' cap height matches PS1 7px * scale."""
    ss = 2
    target_cap = 7 * scale * ss  # 56 px at 2x supersampling (28 px final)
    best_size = int(target_cap * 1.35)
    best_err = 1e9
    best_metrics = None
    for sz in range(int(target_cap * 1.1), int(target_cap * 1.6) + 1):
        f = ImageFont.truetype(io.BytesIO(sfnt_bytes), sz)
        bbox = f.getbbox("H", anchor="ls")  # baseline at y=0
        cap_h = -bbox[1]
        err = abs(cap_h - target_cap)
        if err < best_err:
            best_err = err
            best_size = sz
            best_metrics = (f, cap_h)
    return best_metrics[0], best_size


def render_ttf_fill(font_ss, ch, glyph, pix, px_w, scale=SCALE):
    """Render a character from TBUDGoStd-Bold into (ps1_w * scale, 13 * scale) L image."""
    ss = 2
    gw = glyph["w"]
    gh = PS1_GLYPH_H
    tw = gw * scale
    th = gh * scale
    cw = tw * ss
    ch_h = th * ss

    # Baseline in PS1 is y=11 (caps occupy y=4..10, descenders y=11..12, shadow down to +1)
    baseline_y = 11 * scale * ss

    # Measure PS1 fill horizontal/vertical bounds to match optical alignment for punctuation/symbols
    u, v, cr = glyph["u"], glyph["v"], glyph["clut_row"]
    ps1_xs = [xx for yy in range(gh) for xx in range(gw) if ps1_pixel(pix, px_w, u + xx, v + yy, cr) in (1, 2)]
    ps1_ys = [yy for yy in range(gh) for xx in range(gw) if ps1_pixel(pix, px_w, u + xx, v + yy, cr) in (1, 2)]

    # Render character onto a generous scratch canvas at baseline y=128
    pad = 128
    scratch = Image.new("L", (pad * 3, pad * 3), 0)
    dr = ImageDraw.Draw(scratch)
    dr.text((pad, pad), ch, fill=255, font=font_ss, anchor="ls")
    bbox = scratch.getbbox()
    if bbox is None:
        return Image.new("L", (tw, th), 0)

    bx0, by0, bx1, by1 = bbox
    crop = scratch.crop(bbox)
    bw, bh = crop.size

    # Available width leaves room for +scale drop-shadow on the right (and 1px rim on left)
    shadow_margin_x = scale * ss
    left_margin = 1 * ss
    avail_w = max(4 * ss, cw - shadow_margin_x - left_margin)

    # Vertical positioning relative to baseline (pad is baseline y in scratch)
    # y_top in destination canvas:
    y_top = baseline_y + (by0 - pad)

    # Special symbols / quotes that don't sit on Latin baseline: align vertically to PS1 fill center
    is_punct_or_sym = (not ch.isalnum()) and (ch not in "(),.;:!?-_`'\"’”‘“")
    if is_punct_or_sym and ps1_ys:
        ps1_cy = ((min(ps1_ys) + max(ps1_ys) + 1) * 0.5) * scale * ss
        y_top = int(round(ps1_cy - bh * 0.5))

    # Scale horizontally if wider than available box (never clip strokes!)
    new_w, new_h = bw, bh
    if new_w > avail_w:
        new_w = avail_w
    # Scale vertically only if taller than canvas minus bottom shadow margin
    avail_h = ch_h - scale * ss
    if new_h > avail_h:
        ratio = avail_h / float(new_h)
        new_h = avail_h
        new_w = max(2, min(new_w, int(round(bw * ratio))))
        y_top = 0

    if (new_w, new_h) != (bw, bh):
        crop = crop.resize((new_w, new_h), Image.Resampling.LANCZOS)

    # Clamp y_top into [0, ch_h - new_h - max_bottom_pad]
    max_y = max(0, ch_h - new_h - int(scale * ss * 0.5))
    y_top = max(0, min(y_top, max_y))

    # Horizontal alignment: center within PS1 fill span (or available width)
    if ps1_xs:
        ps1_cx = ((min(ps1_xs) + max(ps1_xs) + 1) * 0.5) * scale * ss
        x_left = int(round(ps1_cx - new_w * 0.5))
    else:
        x_left = left_margin + (avail_w - new_w) // 2
    x_left = max(left_margin, min(x_left, cw - shadow_margin_x - new_w))

    canvas = Image.new("L", (cw, ch_h), 0)
    canvas.paste(crop, (x_left, y_top))
    return canvas.resize((tw, th), Image.Resampling.LANCZOS)


def unix_ns_to_filetime(mtime_ns):
    """Convert Unix nanoseconds to Windows 64-bit FILETIME (100ns ticks since 1601-01-01)."""
    return (mtime_ns // 100) + 116444736000000000


def refresh_manifest_python(mod_root):
    """Refresh <mod_root>/.ff9_manifest using native Python os.walk (ff9_manifest v1)."""
    entries = []

    def add_file(full_path, rel_path):
        st = os.stat(full_path)
        ft = unix_ns_to_filetime(st.st_mtime_ns)
        entries.append((rel_path, ft, st.st_size))

    def walk_sub(sub_rel, mode):
        base = os.path.join(mod_root, *sub_rel.split("/"))
        if not os.path.isdir(base):
            return
        if mode == "shallow_glb":
            for name in os.listdir(base):
                fp = os.path.join(base, name)
                if os.path.isfile(fp) and name.lower().endswith(".glb"):
                    add_file(fp, f"{sub_rel}/{name}")
            return
        if mode == "shallow_json":
            for name in os.listdir(base):
                fp = os.path.join(base, name)
                if os.path.isfile(fp) and name.lower().endswith(".json"):
                    add_file(fp, f"{sub_rel}/{name}")
            return
        if mode == "shallow_png":
            for name in os.listdir(base):
                fp = os.path.join(base, name)
                if os.path.isfile(fp) and name.lower().endswith(".png"):
                    add_file(fp, f"{sub_rel}/{name}")
            return
        if mode == "shallow_patch":
            fp = os.path.join(base, "patch.bin")
            if os.path.isfile(fp):
                add_file(fp, f"{sub_rel}/patch.bin")
            return

        for dirpath, dirnames, filenames in os.walk(base, followlinks=False):
            # Skip symlinks/reparse points
            dirnames[:] = [d for d in dirnames if not os.path.islink(os.path.join(dirpath, d))]
            rel_dir = os.path.relpath(dirpath, mod_root).replace("\\", "/")
            for name in filenames:
                fp = os.path.join(dirpath, name)
                rel = f"{rel_dir}/{name}"
                low = name.lower()
                if mode == "png_tree":
                    if low.endswith(".png"):
                        add_file(fp, rel)
                elif mode == "ui":
                    if low.endswith((".png", ".rect", ".tsv", ".json")):
                        add_file(fp, rel)
                elif mode == "audio":
                    if low.endswith(".ogg") or low.endswith(".loop.json"):
                        add_file(fp, rel)
                elif mode == "recursive":
                    add_file(fp, rel)

    walk_sub("models", "shallow_glb")
    walk_sub("models", "shallow_json")
    walk_sub("models", "png_tree")
    walk_sub("battlemap/battlemodel/6", "png_tree")
    walk_sub("battlebg", "png_tree")
    walk_sub("worldmap", "png_tree")
    walk_sub("ui", "ui")
    walk_sub("textures", "shallow_png")
    walk_sub("backgrounds", "recursive")
    walk_sub("audio", "audio")
    walk_sub("sounds", "audio")
    for disc in range(1, 5):
        walk_sub(f"disc{disc}", "shallow_patch")

    # Sort case-insensitively like manifest_cmp (_stricmp, then strcmp) and deduplicate
    entries.sort(key=lambda e: (e[0].lower(), e[0]))
    deduped = []
    prev_low = None
    for rel, ft, sz in entries:
        low = rel.lower()
        if low == prev_low:
            continue
        prev_low = low
        deduped.append((rel, ft, sz))

    dst = os.path.join(mod_root, ".ff9_manifest")
    tmp = dst + ".tmp"
    with open(tmp, "wb") as f:
        f.write(b"# ff9_manifest v1\n")
        for rel, ft, sz in deduped:
            line = f"{ft:016x}\t{sz:016x}\t{rel}\n"
            f.write(line.encode("utf-8"))
    os.replace(tmp, dst)
    return len(deduped)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--steam-assets", default=DEFAULT_STEAM_ASSETS, help="Path to Steam x64/FF9_Data/resources.assets")
    ap.add_argument("--font-file", default=None, help="Optional direct OTF/TTF file (overrides --steam-assets)")
    ap.add_argument("--out-dir", default=DEFAULT_OUT_DIR, help="Output directory for font_atlas.png & font_metrics.tsv")
    ap.add_argument("--mod-root", default=DEFAULT_MOD_ROOT, help="Mod root whose .ff9_manifest should be refreshed")
    ap.add_argument("--no-manifest", action="store_true", help="Skip refreshing .ff9_manifest")
    args = ap.parse_args()

    glyphs, pix, px_w, _px_h, db_data = load_ps1_font()
    if len(glyphs) != 0xB2:
        raise RuntimeError(f"Expected 0xB2 (178) PS1 glyphs, got {len(glyphs)}")

    # Load HD font (TBUDGoStd-Bold from Steam p_fa.mpc or explicit --font-file)
    sfnt_bytes = None
    if args.font_file:
        with open(args.font_file, "rb") as f:
            sfnt_bytes = f.read()
        font_source = args.font_file
    elif os.path.exists(args.steam_assets):
        sfnt_bytes = extract_steam_font_bytes(args.steam_assets)
        font_source = f"{args.steam_assets} (p_fa.mpc -> TBUDGoStd-Bold)"
    else:
        font_source = "PS1 bitmap fallback only (no Steam resources.assets found)"

    font_ss = None
    supported_cps = set()
    if sfnt_bytes is not None:
        font_ss, chosen_sz = calibrate_font(sfnt_bytes, scale=SCALE)
        supported_cps = parse_sfnt_cmap(sfnt_bytes)
        print(f"Loaded HD font {font_ss.getname()} (2x size={chosen_sz}px) from {font_source}")
    else:
        print(f"WARNING: {font_source}")

    cmap = dict(CHARMAP)
    cmap.update(EXTRA_CHARMAP)

    atlas_r = Image.new("L", (ATLAS_W, ATLAS_H), 0)
    atlas_g = Image.new("L", (ATLAS_W, ATLAS_H), 0)
    atlas_b = Image.new("L", (ATLAS_W, ATLAS_H), 0)
    atlas_a = Image.new("L", (ATLAS_W, ATLAS_H), 0)

    metrics_rows = []
    ttf_rendered = 0
    fallback_rendered = 0
    empty_glyphs = 0

    for idx, g in enumerate(glyphs):
        col = idx % GRID_COLS
        row = idx // GRID_COLS
        if row >= GRID_ROWS:
            raise RuntimeError(f"Atlas grid {GRID_COLS}x{GRID_ROWS} too small for {len(glyphs)} glyphs")
        au = col * CELL_W + PAD_X
        av = row * CELL_H + PAD_Y
        aw = g["w"] * SCALE
        ah = PS1_GLYPH_H * SCALE

        if g["w"] == 0:
            empty_glyphs += 1
        else:
            ch = cmap.get(g["code"])
            if font_ss is not None and ch is not None and ch != " " and ord(ch) in supported_cps:
                fill_img = render_ttf_fill(font_ss, ch, g, pix, px_w, scale=SCALE)
                ttf_rendered += 1
            else:
                fill_img = render_ps1_fallback_fill(pix, px_w, g, scale=SCALE)
                fallback_rendered += 1

            outline_img = build_outline_from_fill(fill_img, scale=SCALE)
            alpha_img = ImageChops.lighter(fill_img, outline_img)

            atlas_r.paste(fill_img, (au, av))
            atlas_g.paste(outline_img, (au, av))
            atlas_a.paste(alpha_img, (au, av))

        metrics_rows.append((
            g["code"], g["u"], g["v"], g["clut_row"],
            au, av, aw, ah,
            g["w"], g["dx"], g["advance"],
        ))

    os.makedirs(args.out_dir, exist_ok=True)
    atlas_path = os.path.join(args.out_dir, "font_atlas.png")
    metrics_path = os.path.join(args.out_dir, "font_metrics.tsv")

    atlas_rgba = Image.merge("RGBA", (atlas_r, atlas_g, atlas_b, atlas_a))
    atlas_rgba.save(atlas_path, optimize=True)

    with open(metrics_path, "w", encoding="utf-8", newline="\n") as f:
        f.write(f"# ff9_font_metrics v1 atlas_w={ATLAS_W} atlas_h={ATLAS_H} scale={SCALE} glyph_h={PS1_GLYPH_H}\n")
        f.write("code\tps1_u\tps1_v\tps1_clut_row\tatlas_u\tatlas_v\tatlas_w\tatlas_h\tps1_w\tps1_dx\tps1_advance\n")
        for r in metrics_rows:
            f.write(
                f"0x{r[0]:02X}\t{r[1]}\t{r[2]}\t{r[3]}\t"
                f"{r[4]}\t{r[5]}\t{r[6]}\t{r[7]}\t"
                f"{r[8]}\t{r[9]}\t{r[10]}\n"
            )

    print(
        f"Generated {atlas_path} ({ATLAS_W}x{ATLAS_H}, {os.path.getsize(atlas_path)} bytes) "
        f"and {metrics_path} ({len(metrics_rows)} glyphs: {ttf_rendered} TTF, "
        f"{fallback_rendered} PS1-upscaled, {empty_glyphs} empty)"
    )

    generate_ui_digits_atlas(db_data, sfnt_bytes, supported_cps, args.out_dir, scale=SCALE)

    if not args.no_manifest:
        n = refresh_manifest_python(args.mod_root)
        print(f"Refreshed {os.path.join(args.mod_root, '.ff9_manifest')} ({n} entries)")


if __name__ == "__main__":
    main()
