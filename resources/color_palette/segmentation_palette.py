#!/usr/bin/env python3
"""Build segmentation.json, the segmentation overlay palette, from default.json.

default.json holds 256 colors shared by trees and the segmentation overlay. Used as is
for the overlay it has three problems, which this script fixes:

1. Some colors are near-white (creams, pale pinks, light greys, pastel blues). At the
   overlay's translucency these are close to invisible on an EM image.
2. A few are near-copies of another color, so two unrelated objects can look the same.
3. Neighboring entries can look alike. An id is drawn in entry id mod 256, and a
   watershed or a split numbers the pieces it makes consecutively, so pieces that touch
   could come out in nearly the same color.

Each near-white color and each near-copy is replaced with a saturated mid-lightness
color, and then the colors are reordered so that any two entries within WINDOW of each
other, counting around the end, are far apart.

* Near-white means within CIEDE2000 WHITE_DISTANCE of white.
* A near-copy is within DUPLICATE_DISTANCE of an earlier color that is kept.
* Replacements are chosen greedily from an sRGB grid of candidates with lightness L* in
  LIGHTNESS and chroma C* in CHROMA. Each pick is the candidate farthest from every color
  already in the palette, earlier picks included.
* The order comes from simulated annealing with a fixed seed. Each move swaps two
  entries, scored by how far each pair within WINDOW falls short of SPREAD. Because the
  order is the result of a search, `--check` tests its properties rather than its bytes.

Trees keep default.json.

    python3 segmentation_palette.py          # rewrite segmentation.json (under a minute)
    python3 segmentation_palette.py --check  # fail unless segmentation.json has the properties above

Needs numpy.
"""
import json
import math
import pathlib
import random
import sys

import numpy as np

HERE = pathlib.Path(__file__).resolve().parent
SOURCE = HERE / "default.json"
TARGET = HERE / "segmentation.json"

WHITE_DISTANCE = 25.0
LIGHTNESS = (40.0, 70.0)
CHROMA = (60.0, 100.0)
GRID_STEP = 5
DUPLICATE_DISTANCE = 2.0
WINDOW = 3            # entries this close are told apart: a split into four pieces, numbered in a row
SPREAD = 50.0         # the separation the ordering aims for between entries within WINDOW
MIN_SEPARATION = 30.0  # what --check requires of them
ORDER_SEED = 1
ORDER_ITERATIONS = 2_000_000


def to_lab(rgb):
    """sRGB (0-255) to CIELAB, D65."""
    c = np.asarray(rgb, dtype=float) / 255.0
    linear = np.where(c <= 0.04045, c / 12.92, ((c + 0.055) / 1.055) ** 2.4)
    m = np.array([[0.4124, 0.3576, 0.1805], [0.2126, 0.7152, 0.0722], [0.0193, 0.1192, 0.9505]])
    xyz = linear @ m.T / np.array([0.95047, 1.0, 1.08883])
    f = np.where(xyz > 0.008856, np.cbrt(xyz), 7.787 * xyz + 16 / 116)
    return np.stack([116 * f[..., 1] - 16, 500 * (f[..., 0] - f[..., 1]), 200 * (f[..., 1] - f[..., 2])], -1)


def ciede2000(lab1, lab2):
    """CIEDE2000 color difference between broadcastable (..., 3) CIELAB arrays."""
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
    """Return (new palette, replaced indices), in default.json's order."""
    palette = np.asarray(palette, dtype=float)
    lab = to_lab(palette)
    replace = ciede2000(lab, WHITE) < WHITE_DISTANCE
    for index in range(len(palette)):
        if replace[index]:
            continue
        earlier = np.flatnonzero(~replace[:index])
        if len(earlier) and ciede2000(lab[earlier], lab[index]).min() < DUPLICATE_DISTANCE:
            replace[index] = True

    axis = np.arange(0, 256, GRID_STEP, dtype=float)
    candidates = np.stack(np.meshgrid(axis, axis, axis, indexing="ij"), -1).reshape(-1, 3)
    candidate_lab = to_lab(candidates)
    lightness = candidate_lab[:, 0]
    chroma = np.hypot(candidate_lab[:, 1], candidate_lab[:, 2])
    usable = (lightness >= LIGHTNESS[0]) & (lightness <= LIGHTNESS[1]) & (chroma >= CHROMA[0]) & (chroma <= CHROMA[1])
    candidates, candidate_lab = candidates[usable], candidate_lab[usable]

    # each candidate's distance to the nearest color the palette keeps
    nearest = np.full(len(candidates), np.inf)
    for kept in lab[~replace]:
        nearest = np.minimum(nearest, ciede2000(candidate_lab, kept))

    result = palette.copy()
    replaced = np.flatnonzero(replace)
    for index in replaced:
        pick = int(np.argmax(nearest))
        result[index] = candidates[pick]
        nearest = np.minimum(nearest, ciede2000(candidate_lab, candidate_lab[pick]))
    return result.astype(int), replaced


def distances(palette):
    lab = to_lab(np.asarray(palette, dtype=float))
    return ciede2000(lab[:, None, :], lab[None, :, :])


def separation(palette):
    """The smallest CIEDE2000 between entries d apart, around the end too, for d = 1..WINDOW."""
    d = distances(palette)
    n = len(palette)
    return [float(min(d[i, (i + step) % n] for i in range(n))) for step in range(1, WINDOW + 1)]


def order(palette):
    """The palette reordered so that entries within WINDOW of each other are far apart."""
    d = distances(palette).tolist()
    n = len(d)

    def shortfall(a, b):
        gap = SPREAD - d[a][b]
        return gap * gap if gap > 0 else 0.0

    def pairs(i, j):
        # every (position, step) pair with an end at position i or j, each once
        return {(min(p, (p + s) % n), max(p, (p + s) % n)) for p in (i, j) for step in range(1, WINDOW + 1) for s in (step, -step)}

    def cost(perm, touched):
        return sum(shortfall(perm[a], perm[b]) for a, b in touched)

    rng = random.Random(ORDER_SEED)
    perm = list(range(n))
    hot, cold = 200.0, 0.5
    for iteration in range(ORDER_ITERATIONS):
        temperature = hot * (cold / hot) ** (iteration / ORDER_ITERATIONS)
        i, j = rng.randrange(n), rng.randrange(n)
        if i == j:
            continue
        touched = pairs(i, j)
        before = cost(perm, touched)
        perm[i], perm[j] = perm[j], perm[i]
        delta = cost(perm, touched) - before
        if delta > 0 and rng.random() >= math.exp(-delta / temperature):
            perm[i], perm[j] = perm[j], perm[i]
    return np.asarray(palette)[perm]


def dumps(palette):
    """Same layout as default.json: one [r,g,b] per line."""
    return "[" + ",\n".join("[{},{},{}]".format(*rgb) for rgb in palette) + "]"


def main():
    source = json.loads(SOURCE.read_text())
    palette, replaced = build(source)

    if "--check" in sys.argv[1:]:
        committed = np.array(json.loads(TARGET.read_text()))
        problems = []
        if committed.shape != (len(source), 3):
            problems.append(f"segmentation.json has shape {committed.shape}, expected ({len(source)}, 3)")
        else:
            if not np.array_equal(np.unique(committed, axis=0), np.unique(palette, axis=0)) or len(np.unique(committed, axis=0)) != len(committed):
                problems.append("segmentation.json is not a reordering of the colors this script picks; rerun it")
            to_white = ciede2000(to_lab(committed), WHITE)
            if (to_white < WHITE_DISTANCE).any():
                problems.append(f"colors within {WHITE_DISTANCE} of white at {np.flatnonzero(to_white < WHITE_DISTANCE).tolist()}")
            d = distances(committed)
            close = [(int(a), int(b)) for a, b in zip(*np.triu_indices(len(committed), 1)) if d[a, b] < DUPLICATE_DISTANCE]
            if close:
                problems.append(f"colors within {DUPLICATE_DISTANCE} of each other at {close}")
            apart = separation(committed)
            if min(apart) < MIN_SEPARATION:
                problems.append(f"entries 1..{WINDOW} apart are only {[round(x, 1) for x in apart]} from each other, under {MIN_SEPARATION}")
        for problem in problems:
            print("FAIL:", problem)
        if not problems:
            print(f"OK: {len(replaced)} near-white or near-copy colors replaced; entries 1..{WINDOW} apart differ by at least "
                  f"{[round(x, 1) for x in separation(committed)]}")
        return 1 if problems else 0

    print(f"before: entries 1..{WINDOW} apart differ by at least {[round(x, 1) for x in separation(source)]}")
    for index in replaced:
        print(f"{index:3d}: {source[index]} -> {palette[index].tolist()}")
    ordered = order(palette)
    TARGET.write_text(dumps(ordered))
    print(f"after: entries 1..{WINDOW} apart differ by at least {[round(x, 1) for x in separation(ordered)]}")
    print(f"wrote {TARGET.name}: {len(replaced)} of {len(source)} colors replaced, then reordered")
    return 0


if __name__ == "__main__":
    sys.exit(main())
