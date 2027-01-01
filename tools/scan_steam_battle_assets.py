#!/usr/bin/env python3
"""Read Unity object tables and report battle arenas and party asset paths."""

import argparse
from collections import Counter
import mmap
from pathlib import Path
import re
from struct import unpack_from


PARTY_IDS = (5414, 285, 5415, 281, 283, 288, 287, 655, 286, 289, 284, 291, 290, 444,
             39, 45, 42, 608, 358, 581, 580, 584, 583, 602, 582, 601, 606, 607,
             645, 644, 585, 648)
STEAM_ALIAS_IDS = (185, 192, 273, 443, 509, 658, 668, 5489)
PARTY = re.compile(r"geo_main_b[01]_|dbfile\d+_zidane_dagger|/models/2/(?:"
                   + "|".join(map(str, PARTY_IDS + STEAM_ALIAS_IDS)) + r")/", re.I)
ARENA = re.compile(r"bbg_b(\d+)|inb_b(\d+)", re.I)


def serialized_files(data):
    if data[:9] != b"UnityRaw\0":
        yield 0
        return
    pos = 13
    for _ in range(2):
        pos = data.find(b"\0", pos) + 1
    header, = unpack_from(">I", data, pos + 4)
    count, = unpack_from(">I", data, header)
    pos = header + 4
    for _ in range(count):
        pos = data.find(b"\0", pos) + 1
        offset, _ = unpack_from(">II", data, pos)
        yield header + offset
        pos += 8


def scan(data, base):
    _, _, version, offset, endian = unpack_from(">IIIIB", data, base)
    if version != 15:
        return version, {}, []
    order = ">" if endian else "<"

    def read(fmt, pos):
        return unpack_from(order + fmt, data, pos)

    def align(pos, origin):
        return origin + ((pos - origin + 3) & ~3)

    def string(pos, origin):
        length, = read("I", pos)
        return data[pos + 4:pos + 4 + length].decode("utf-8", "replace"), align(pos + 4 + length, origin)

    pos = data.find(b"\0", base + 20) + 5
    trees, count = read("BI", pos)
    pos += 5
    for _ in range(count):
        class_id, = read("i", pos)
        pos += 36 if class_id < 0 else 20
        if trees:
            nodes, strings = read("II", pos)
            pos += 8 + 24 * nodes + strings
    count, = read("I", pos)
    pos += 4
    objects = {}
    for _ in range(count):
        pos = align(pos, base)
        path_id, start, size, _, class_id = read("qIIIH", pos)
        objects[path_id] = (class_id, base + offset + start, size)
        pos += 25

    paths = {}
    for class_id, start, _ in objects.values():
        pos = start
        if class_id == 142:
            _, pos = string(pos, start)
            preload, = read("I", pos)
            pos += 4 + preload * 12
        elif class_id != 147:
            continue
        count, = read("I", pos)
        pos += 4
        for _ in range(count):
            path, pos = string(pos, start)
            if class_id == 142:
                pos += 8
            file_id, path_id = read("iq", pos)
            pos += 12
            if file_id == 0:
                paths.setdefault(path_id, []).append(path)

    rows = []
    for path_id, (class_id, start, size) in objects.items():
        names = paths.get(path_id, [])
        name = ""
        if class_id in (28, 43, 49, 21, 74):
            length, = read("I", start)
            if 0 < length <= min(size - 4, 1024):
                name, _ = string(start, start)
        if names or name:
            rows.append((class_id, path_id, start, size, name, names))
    return version, objects, rows


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("game", type=Path)
    parser.add_argument("--arena", action="append", type=int, default=[])
    args = parser.parse_args()
    game = args.game
    files = list((game / "StreamingAssets").glob("p0data*.bin"))
    for directory in (game, game / "x86", game / "x64"):
        data = directory / "FF9_Data"
        files.extend(data.glob("resources.assets"))
        files.extend(data.glob("sharedassets*.assets"))
    for path in sorted(files):
        with path.open("rb") as stream, mmap.mmap(stream.fileno(), 0, access=mmap.ACCESS_READ) as data:
            for base in serialized_files(data):
                version, objects, rows = scan(data, base)
                arena_counts = Counter()
                arena_rows, party = [], []
                for class_id, path_id, start, size, name, paths in rows:
                    for asset in paths or [name]:
                        if match := ARENA.search(asset):
                            arena = int(match[1] or match[2])
                            pos = start + 4 + ((len(name) + 3) & ~3)
                            if class_id == 28:
                                arena_counts[arena] += 1
                                if arena in args.arena:
                                    w, h, _, fmt = unpack_from("<4I", data, pos)
                                    arena_rows.append((asset, f"{w}x{h}, format {fmt}"))
                            elif class_id == 49 and arena in args.arena and match[2] and size >= pos - start + 20:
                                header = unpack_from("<6h4B", data, pos + 4)
                                arena_rows.append((asset, f"INB header {header}"))
                        if class_id in (28, 49) and PARTY.search(asset + "/" + name):
                            party.append(f"  class {class_id:3} {path_id:>20} {asset} ({name})")
                if party or arena_counts or path.name == "resources.assets" or version != 15:
                    print(f"{path.relative_to(game)}: v{version}, {len(objects)} objects, "
                          f"{len(arena_counts)} arenas, {len(party)} party matches")
                    for asset, summary in sorted(arena_rows):
                        print(f"  {asset} ({summary})")
                    if party:
                        print("\n".join(party))


if __name__ == "__main__":
    main()
