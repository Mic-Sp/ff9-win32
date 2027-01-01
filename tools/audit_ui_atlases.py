#!/usr/bin/env python3
"""Read the local Unity UIAtlas records and verify offline exports with Pillow."""

import argparse
import mmap
import re
import struct
from pathlib import Path

from PIL import Image, ImageChops

ATLASES = {"Face Atlas", "Icon Atlas", "General Atlas"}
REPO = Path(__file__).resolve().parents[1]


def read_string(data, pos):
    length, = struct.unpack_from("<I", data, pos)
    end = pos + 4 + length
    assert end <= len(data)
    return data[pos + 4:end].decode(), (end + 3) & ~3


def read_atlases(path):
    materials, textures, behaviours = {}, {}, []
    with path.open("rb") as file, mmap.mmap(file.fileno(), 0, access=mmap.ACCESS_READ) as data:
        _, _, version, base = struct.unpack_from(">4I", data)
        assert version == 15 and data[16] == 0
        pos = data.find(b"\0", 20) + 5
        has_tree, type_count = struct.unpack_from("<BI", data, pos)
        pos += 5
        for _ in range(type_count):
            kind, = struct.unpack_from("<i", data, pos)
            pos += 36 if kind < 0 else 20
            if has_tree:
                nodes, strings = struct.unpack_from("<II", data, pos)
                pos += 8 + 24 * nodes + strings
        count, = struct.unpack_from("<I", data, pos)
        pos += 4
        for _ in range(count):
            pos = (pos + 3) & ~3
            pid, offset, size, _, kind = struct.unpack_from("<qIIIh", data, pos)
            pos += 25
            start = base + offset
            if kind in (21, 28):
                name, _ = read_string(data[start:start + min(size, 64)], 0)
                if name not in ATLASES:
                    continue
                obj = data[start:start + size]
                if kind == 21:
                    materials[pid] = name
                else:
                    _, offset = read_string(obj, 0)
                    w, h, length, fmt = struct.unpack_from("<4I", obj, offset)
                    assert fmt == 5 and length == w * h * 4
                    assert struct.unpack_from("<I", obj, offset + 56)[0] == length
                    textures[name] = Image.frombytes("RGBA", (w, h), obj[offset + 60:offset + 60 + length],
                                                     "raw", "ARGB", 0, -1)
            elif kind == 114 and 48 <= size <= 65536:
                behaviours.append(data[start:start + size])
    rects = {}
    for obj in behaviours:
        # Local material PPtr follows the MonoBehaviour header and m_Name.
        _, pos = read_string(obj, 28)
        if pos + 16 > len(obj):
            continue
        external, material, count = struct.unpack_from("<IqI", obj, pos)
        if external or material not in materials or not 0 < count <= (len(obj) - pos - 16) // 52:
            continue
        pos += 16
        entries = {}
        for _ in range(count):
            sprite, pos = read_string(obj, pos)
            entries[sprite] = struct.unpack_from("<12I", obj, pos)
            pos += 48
        rects[materials[material]] = entries
    return textures, rects


def allowed_icons(memoria, icon_rects):
    data = memoria / "Assembly-CSharp/Assets/Sources/Scripts/UI/Common/FF9UIDataTool.cs"
    mapping = {int(id_): name for id_, name in re.findall(r'\{\s*(\d+),\s*"([^"]+)"\s*\}', data.read_text("utf-8-sig"))}
    icons = {mapping[id_] for id_ in [1, *range(131, 155), *range(625, 630)]}
    native_table = (REPO / "asm/us/main/data/56DE0.data.s").read_text()
    native = native_table.split("dlabel g_itemTable\n")[1].split("enddlabel")[0]
    native = bytes(int(hex_, 16) for hex_ in re.findall(r"\.byte 0x([0-9A-F]{2})", native))
    items = memoria / "Memoria.Patcher/StreamingAssets/Data/Items/Items.csv"
    for line in items.read_text("utf-8-sig").splitlines():
        if not line or line.startswith("#"):
            continue
        row = line.split(";")
        item, shape, color = (int(row[i]) for i in (0, 6, 7))
        name = f"item{shape:02}_{color:02}"
        if item < 256 and native[item * 18 + 8:item * 18 + 10] == bytes((shape, color)) and name in icon_rects:
            icons.add(name)
    icons.update(f"item{shape:02}_15" for shape in range(36) if f"item{shape:02}_15" in icon_rects)
    return icons


def crop(image, rect):
    x, y, w, h = rect[:4]
    assert 0 <= x < x + w <= image.width and 0 <= y < y + h <= image.height
    return image.crop((x, y, x + w, y + h))


def rgb_distance(first, second):
    return sum(sum(i * count for i, count in enumerate(channel.histogram()))
               for channel in ImageChops.difference(first.convert("RGB"), second.convert("RGB")).split())


def check_pngs(pack, folder, sheet, entries, names):
    output = pack / "ui" / folder
    assert {p.stem for p in output.glob("*.png")} == set(names)
    for name in sorted(names):
        rect = entries[name]
        left, right, top, bottom = rect[8:]
        tile = crop(sheet, rect)
        expected = Image.new("RGBA", (tile.width + left + right, tile.height + top + bottom))
        expected.paste(tile, (left, top))
        with Image.open(output / f"{name}.png") as png:
            assert png.mode == "RGBA" and png.size == expected.size, name
            assert png.getchannel("A").tobytes() == expected.getchannel("A").tobytes(), name
            for result, source in zip(png.getdata(), expected.getdata()):
                assert source[3] == 0 or source == result, name


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("game", type=Path)
    parser.add_argument("memoria", type=Path)
    parser.add_argument("--steam-export", type=Path)
    parser.add_argument("--moguri-export", type=Path)
    parser.add_argument("--rects", action="store_true")
    args = parser.parse_args()

    textures, rects = {}, {}
    for file in ("resources.assets", "sharedassets2.assets"):
        images, entries = read_atlases(args.game / "x64/FF9_Data" / file)
        print(file, {name: len(sprites) for name, sprites in entries.items()})
        textures.update(images)
        rects.update(entries)
    faces, icons = (rects[name] for name in ("Face Atlas", "Icon Atlas"))
    face_names = {f"face{id_:02}" for id_ in range(13)}
    assert set(faces) == face_names
    icon_names = allowed_icons(args.memoria, icons)
    assert icon_names <= icons.keys()
    print(f"{len(faces)} portraits, {len(icon_names) - 1} allowlisted icons and one hand.")
    elements = {name for atlas in ("Icon Atlas", "General Atlas") for name in rects[atlas]
                if re.search(r"(?:^|_)(?:elem(?:ent)?|fire|ice|thunder|water|wind|earth|holy|shadow)(?:_|$)", name)}
    print(f"Element sprite candidates by atlas name: {sorted(elements)}")

    path = args.game / "MoguriMain/FF9_Data/EmbeddedAsset/ui/atlas"
    face = textures["Face Atlas"]
    moguri_face = Image.open(path / "face atlas.png").convert("RGBA")
    assert moguri_face.size == face.size == (1024, 512)
    changed = []
    for name, rect in sorted(faces.items()):
        a, b = crop(face, rect), crop(moguri_face, rect)
        assert b.getbbox()
        assert a.getchannel("A").tobytes() == b.getchannel("A").tobytes(), name
        assert rgb_distance(a, b) < rgb_distance(a.transpose(Image.Transpose.FLIP_TOP_BOTTOM), b), name
        changed.append(sum(p != q for p, q in zip(a.getdata(), b.getdata())))
    diff_channels = ImageChops.difference(face, moguri_face).split()
    print(f"Moguri face atlas differs in {sum(changed)} portrait pixels. "
          f"Whole-sheet differing pixels by RGBA channel: {[face.width * face.height - c.histogram()[0] for c in diff_channels]}.")

    for name in ("General Atlas", "Screen Button Atlas"):
        image = Image.open(path / f"{name}.png")
        rows = (path / f"{name}.png.tpsheet").read_text("utf-8-sig").splitlines()
        sheet_names = {line.split(";")[0] for line in rows if line and not line.startswith((":", "#"))}
        assert not icon_names & sheet_names
        print(f"Moguri {name} {image.size}, {len(sheet_names)} entries, zero allowlisted overrides.")
    if args.rects:
        for atlas, names in (("Face Atlas", face_names), ("Icon Atlas", icon_names),
                             ("General Atlas", {"cursor_hand_choice"})):
            for name in sorted(names):
                r = rects[atlas][name]
                print(atlas, name, r[:4], r[8:])
    if args.steam_export:
        check_pngs(args.steam_export, "portraits", face, faces, face_names)
        check_pngs(args.steam_export, "icons", textures["Icon Atlas"], icons, icon_names)
        print("Steam export matches atlas dimensions, orientation, alpha and visible RGB.")
    if args.moguri_export:
        directory = args.moguri_export / "ui/portraits"
        assert (directory / "face_atlas.png").read_bytes() == (path / "face atlas.png").read_bytes()
        assert {p.stem for p in directory.glob("*.rect")} == face_names
        for name in face_names:
            values = tuple(map(int, (directory / f"{name}.rect").read_text().split()))
            assert values == faces[name][:4] + faces[name][8:], name
        assert not list((args.moguri_export / "ui/icons").glob("*"))
        print("Moguri export matches loose PNG bytes and all rects and padding.")


if __name__ == "__main__":
    main()
