#!/usr/bin/env python3
"""Build segmentation.json, the segmentation overlay palette, from default.json.

default.json holds 256 colours shared by trees and the segmentation overlay. Some
of them are near-white (creams, pale pinks, light greys, pastel blues). At the
overlay's translucency these are close to invisible on an EM image. This script
copies default.json and replaces each such colour, at the same index, with a
saturated mid-lightness colour, so every other object keeps its colour.

* Near-white means within CIEDE2000 WHITE_DISTANCE of white.
* Replacements are chosen greedily from an sRGB grid of candidates with
  lightness L* in LIGHTNESS and chroma C* in CHROMA. Each pick is the candidate
  farthest from every colour already in the palette, earlier picks included.

Trees keep default.json.

    python3 segmentation_palette.py          # rewrite segmentation.json
    python3 segmentation_palette.py --check  # fail unless segmentation.json is what this produces

Needs numpy.
"""
import json
import pathlib
import sys

import numpy as np

HERE = pathlib.Path(__file__).resolve().parent
SOURCE = HERE / "default.json"
TARGET = HERE / "segmentation.json"

WHITE_DISTANCE = 25.0
LIGHTNESS = (40.0, 70.0)
CHROMA = (60.0, 100.0)
GRID_STEP = 5


def to_lab(rgb):
    """sRGB (0-255) to CIELAB, D65."""
    c = np.asarray(rgb, dtype=float) / 255.0
    linear = np.where(c <= 0.04045, c / 12.92, ((c + 0.055) / 1.055) ** 2.4)
    m = np.array([[0.4124, 0.3576, 0.1805], [0.2126, 0.7152, 0.0722], [0.0193, 0.1192, 0.9505]])
    xyz = linear @ m.T / np.array([0.95047, 1.0, 1.08883])
    f = np.where(xyz > 0.008856, np.cbrt(xyz), 7.787 * xyz + 16 / 116)
    return np.stack([116 * f[..., 1] - 16, 500 * (f[..., 0] - f[..., 1]), 200 * (f[..., 1] - f[..., 2])], -1)


def ciede2000(lab1, lab2):
    """CIEDE2000 colour difference between broadcastable (..., 3) CIELAB arrays."""
    L1, a1, b1 = np.moveaxis(lab1, -1, 0)
    L2, a2, b2 = np.moveaxis(lab2, -1, 0)
    mean_c = (np.hypot(a1, b1) + np.hypot(a2, b2)) / 2
    g = 0.5 * (1 - np.sqrt(mean_c**7 / (mean_c**7 + 25.0**7)))
    a1p, a2p = (1 + g) * a1, (1 + g) * a2
    c1p, c2p = np.hypot(a1p, b1), np.hypot(a2p, b2)
    h1p = np.degrees(np.arctan2(b1, a1p)) % 360
    h2p = np.degrees(np.arctan2(b2, a2p)) % 360
    achromatic = c1p * c2p == 0
    dh = h2p - h1p
    dh = np.where(achromatic, 0, np.where(dh > 180, dh - 360, np.where(dh < -180, dh + 360, dh)))
    d_l, d_c = L2 - L1, c2p - c1p
    d_h = 2 * np.sqrt(c1p * c2p) * np.sin(np.radians(dh / 2))
    mean_l, mean_cp = (L1 + L2) / 2, (c1p + c2p) / 2
    hue_sum = h1p + h2p
    mean_h = np.where(
        achromatic,
        hue_sum,
        np.where(np.abs(h1p - h2p) <= 180, hue_sum / 2, np.where(hue_sum < 360, (hue_sum + 360) / 2, (hue_sum - 360) / 2)),
    )
    t = (
        1
        - 0.17 * np.cos(np.radians(mean_h - 30))
        + 0.24 * np.cos(np.radians(2 * mean_h))
        + 0.32 * np.cos(np.radians(3 * mean_h + 6))
        - 0.20 * np.cos(np.radians(4 * mean_h - 63))
    )
    rotation = -np.sin(np.radians(60 * np.exp(-(((mean_h - 275) / 25) ** 2)))) * 2 * np.sqrt(mean_cp**7 / (mean_cp**7 + 25.0**7))
    s_l = 1 + 0.015 * (mean_l - 50) ** 2 / np.sqrt(20 + (mean_l - 50) ** 2)
    s_c = 1 + 0.045 * mean_cp
    s_h = 1 + 0.015 * mean_cp * t
    return np.sqrt((d_l / s_l) ** 2 + (d_c / s_c) ** 2 + (d_h / s_h) ** 2 + rotation * (d_c / s_c) * (d_h / s_h))


WHITE = to_lab(np.array([255.0, 255.0, 255.0]))


def build(palette):
    """Return (new palette, replaced indices)."""
    palette = np.asarray(palette, dtype=float)
    lab = to_lab(palette)
    pale = ciede2000(lab, WHITE) < WHITE_DISTANCE

    axis = np.arange(0, 256, GRID_STEP, dtype=float)
    candidates = np.stack(np.meshgrid(axis, axis, axis, indexing="ij"), -1).reshape(-1, 3)
    candidate_lab = to_lab(candidates)
    lightness = candidate_lab[:, 0]
    chroma = np.hypot(candidate_lab[:, 1], candidate_lab[:, 2])
    usable = (lightness >= LIGHTNESS[0]) & (lightness <= LIGHTNESS[1]) & (chroma >= CHROMA[0]) & (chroma <= CHROMA[1])
    candidates, candidate_lab = candidates[usable], candidate_lab[usable]

    # each candidate's distance to the nearest colour the palette keeps
    nearest = np.full(len(candidates), np.inf)
    for kept in lab[~pale]:
        nearest = np.minimum(nearest, ciede2000(candidate_lab, kept))

    result = palette.copy()
    replaced = np.flatnonzero(pale)
    for index in replaced:
        pick = int(np.argmax(nearest))
        result[index] = candidates[pick]
        nearest = np.minimum(nearest, ciede2000(candidate_lab, candidate_lab[pick]))
    return result.astype(int), replaced


def dumps(palette):
    """Same layout as default.json: one [r,g,b] per line."""
    return "[" + ",\n".join("[{},{},{}]".format(*rgb) for rgb in palette) + "]"


def main():
    source = json.loads(SOURCE.read_text())
    palette, replaced = build(source)
    text = dumps(palette)

    if "--check" in sys.argv[1:]:
        committed = np.array(json.loads(TARGET.read_text()))
        problems = []
        if committed.shape != (len(source), 3):
            problems.append(f"segmentation.json has shape {committed.shape}, expected ({len(source)}, 3)")
        else:
            to_white = ciede2000(to_lab(committed), WHITE)
            if (to_white < WHITE_DISTANCE).any():
                problems.append(f"colours within {WHITE_DISTANCE} of white at {np.flatnonzero(to_white < WHITE_DISTANCE).tolist()}")
            changed = np.flatnonzero((committed != np.array(source)).any(1))
            if not np.array_equal(changed, replaced):
                problems.append(f"changed indices {changed.tolist()} differ from near-white ones {replaced.tolist()}")
            if not np.array_equal(committed, palette):
                problems.append("segmentation.json differs from what this script produces; rerun it")
        for problem in problems:
            print("FAIL:", problem)
        print("FAILED" if problems else f"OK: {len(replaced)} near-white colours replaced; none left within {WHITE_DISTANCE} of white")
        return 1 if problems else 0

    TARGET.write_text(text)
    for index in replaced:
        print(f"{index:3d}: {source[index]} -> {palette[index].tolist()}")
    print(f"wrote {TARGET.name}: {len(replaced)} of {len(source)} colours replaced")
    return 0


if __name__ == "__main__":
    sys.exit(main())
