"""Summarize screenshot coverage, animation diffs and reload comparisons."""
import argparse
from pathlib import Path
import re

from PIL import Image, ImageChops


def rgb(path):
    with Image.open(path) as image:
        return image.convert("RGB")


def any_channel(image):
    red, green, blue = image.split()
    return ImageChops.lighter(ImageChops.lighter(red, green), blue)


def changed(first, second, threshold=8):
    delta = any_channel(ImageChops.difference(first, second))
    return sum(delta.histogram()[threshold + 1:]) / (delta.width * delta.height)


def region_metrics(image):
    lit = any_channel(image).point(lambda value: 255 if value > 8 else 0)
    box = lit.getbbox()
    if not box:
        return "black"
    row_projection = lit.getprojection()[1]
    inset = image.width // 8
    y0, y1 = box[1], box[3]
    wings = [lit.crop((x, y0, x + inset, y1)) for x in (0, image.width - inset)]
    coverage = [round(100 * wing.histogram()[255] / (wing.width * wing.height)) for wing in wings]
    return f"bbox={box} rows={sum(row_projection)} wings={coverage}%"


def atlas_footprints():
    stage = Path(__file__).resolve().parent
    header = stage.parents[2] / "port/win32/world_texture_layout.h"
    table = header.read_text().split("world_atlas_tiles[] = {", 1)[1].split("};", 1)[0]
    entries = re.findall(r"\{(0x[0-9a-f]+(?:,\s*\d+){9})\}", table)
    assert entries, "atlas layout table is empty"
    with Image.open(stage / "worldmap/atlases/terrain.png") as atlas:
        assert atlas.size == (1024, 1024), atlas.size
        for entry in entries:
            _, _, _, _, width, height, x, y, scale_x, _ = (
                int(value.strip(), 0) for value in entry.split(",")
            )
            axes = ((x, width, scale_x, atlas.width), (y, height, 1, atlas.height))
            for origin, extent, scale, limit in axes:
                low = origin + scale * 0.5
                high = origin + scale * (extent - 0.5)
                assert origin <= low - 0.5 <= high + 0.5 <= origin + scale * extent <= limit, entry
    print(f"Atlas bilinear footprints inside all {len(entries)} mapped regions")


def analyze(run):
    for path in sorted(run.glob("*-?x-*.png")):
        frame = rgb(path)
        print(f"{path.name:37} {frame.width}x{frame.height} {region_metrics(frame)}")
    for scale in (2, 4):
        pairs = {
            "terrain": [("hd", "rotated")],
            "water": [("normal-1", "normal-2"), ("normal-2", "normal-3"),
                      ("tab-1", "tab-2"), ("tab-2", "tab-3")],
            "transition": [("hd", "f11-native"), ("hd", "f3-softgpu"),
                           ("hd", "authentic"), ("authentic-restored", "swirl")],
            "dataset4": [("hd", "swapped"), ("swapped", "restored"), ("hd", "restored")],
        }
        for phase, comparisons in pairs.items():
            for left, right in comparisons:
                paths = [run / f"{phase}-{scale}x-{suffix}.png" for suffix in (left, right)]
                if not all(path.is_file() for path in paths):
                    continue
                first, second = map(rgb, paths)
                if first.size != second.size:
                    print(f"{phase}-{scale}x {left} to {right} size changed")
                    continue
                wing = first.width // 8
                left_wing = (0, 0, wing, first.height)
                right_wing = (first.width - wing, 0, first.width, first.height)
                metrics = [changed(first, second)] + [
                    changed(first.crop(box), second.crop(box)) for box in (left_wing, right_wing)
                ]
                print(f"{phase}-{scale}x {left} to {right} changed "
                      f"{metrics[0]:.1%} overall, {metrics[1]:.1%}/{metrics[2]:.1%} wings")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run", type=Path)
    atlas_footprints()
    analyze(parser.parse_args().run)
