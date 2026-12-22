"""Fixtures for tests/skeletonwatershed_test.cpp: run 3dem PR #281's skeleton_watershed()
(line1neck: landscape=distance, line_width=1, line_connectivity=1) on synthetic objects and
write inputs + expected labels.

usage: python skeletonwatershed_fixtures.py <skeleton_watershed.py> <out dir>

<skeleton_watershed.py> is 3dem's san/skeleton_watershed.py (PR #281, 06841604 or later).
Needs numpy, scipy and scikit-image 0.25: older scikit-image floods in a different order
(0.25 pushes a neighbour at no less than the level it was reached from), and the fixtures
would not match. See tests/README.md.

File format (little endian), one file per case:
  int32 nx ny nz, int32 iterations, int32 binned (0/1)
  uint8 state[nz*ny*nx]  (C order of the (z,y,x) array, i.e. x fastest; 0 bg, 1 object)
  int32 ntrees; per tree: int32 nnodes, nnodes*(int32 x y z), then per node int32 ntargets, targets
  uint16 expected[nz*ny*nx]: 0 unchanged, k piece of tree k-1, 65535 cut
"""

import importlib.abc
import importlib.machinery
import importlib.util
import struct
import sys
import types
from pathlib import Path

import numpy as np
from scipy import ndimage

STUB_ROOTS = {"fastremap", "h5py", "pyvista", "tensorstore", "knossos_utils", "san", "matplotlib"}


class _Stub(types.ModuleType):
    def __getattr__(self, name):
        if name.startswith("__"):
            raise AttributeError(name)
        return type(name, (), {})


class _Finder(importlib.abc.MetaPathFinder, importlib.abc.Loader):
    def find_spec(self, fullname, path, target=None):
        if fullname.split(".")[0] in STUB_ROOTS:
            return importlib.machinery.ModuleSpec(fullname, self, is_package=True)
        return None

    def create_module(self, spec):
        m = _Stub(spec.name)
        m.__path__ = []
        return m

    def exec_module(self, module):
        pass


sys.meta_path.insert(0, _Finder())


class Node:
    def __init__(self, xyz):
        self.xyz = list(xyz)

    def getCoordinate(self):
        return list(self.xyz)


class Tree:
    """What skeleton_watershed reads of a knossos_utils tree: .edges, node -> set of targets."""

    def __init__(self, nodes, edges):
        self.nodes = [Node(p) for p in nodes]
        self.edges = {n: set() for n in self.nodes}
        for a, b in edges:
            self.edges[self.nodes[a]].add(self.nodes[b])
        self.raw = (nodes, edges)


def ball(shape, c, r):
    z, y, x = np.ogrid[: shape[0], : shape[1], : shape[2]]
    return (x - c[0]) ** 2 + (y - c[1]) ** 2 + (z - c[2]) ** 2 <= r * r


def capsule(shape, a, b, r):
    z, y, x = np.mgrid[: shape[0], : shape[1], : shape[2]]
    p = np.stack([x, y, z], -1).astype(float)
    a = np.array(a, float)
    b = np.array(b, float)
    ab = b - a
    t = np.clip(((p - a) @ ab) / max(ab @ ab, 1e-9), 0, 1)
    d = p - (a + t[..., None] * ab)
    return (d**2).sum(-1) <= r * r


def path(pts):
    return Tree(pts, [(i, i + 1) for i in range(len(pts) - 1)])


def point(p):
    return Tree([p], [])


def cases(rng):
    S = (40, 40, 64)  # z, y, x
    # 1 dumbbell, two point seeds
    m = ball(S, (16, 20, 20), 10) | ball(S, (46, 20, 20), 10) | capsule(S, (16, 20, 20), (46, 20, 20), 4)
    yield "dumbbell", m, [point((14, 20, 20)), point((48, 20, 20))], 1
    # 2 symmetric dumbbell: equal pieces, tie-break by number
    m = ball(S, (17, 20, 20), 9) | ball(S, (47, 20, 20), 9) | capsule(S, (17, 20, 20), (47, 20, 20), 3)
    yield "symmetric", m, [point((17, 20, 20)), point((47, 20, 20))], 1
    # 3 neck off-center, line seeds
    m = capsule(S, (6, 20, 20), (58, 20, 20), 8) & ~(
        ball(S, (40, 20, 31), 6) | ball(S, (40, 20, 9), 6)
    )
    yield "offneck", m, [path([(8, 20, 20), (20, 22, 20), (30, 18, 21)]), path([(56, 20, 20), (48, 19, 20)])], 1
    # 4 bead chain, four trees
    m = np.zeros(S, bool)
    cs = [(8, 12, 12), (22, 18, 20), (36, 24, 26), (52, 28, 20)]
    for c in cs:
        m |= ball(S, c, 7)
    for a, b in zip(cs, cs[1:]):
        m |= capsule(S, a, b, 3)
    yield "beads", m, [point(c) for c in cs], 1
    # 5 three pieces meeting (Y)
    hub = (32, 20, 20)
    arms = [(8, 6, 20), (56, 6, 20), (32, 36, 20)]
    m = ball(S, hub, 6)
    for a in arms:
        m |= capsule(S, hub, a, 5) | ball(S, a, 8)
    yield "tripod", m, [path([a, ((a[0] + hub[0]) // 2, (a[1] + hub[1]) // 2, 20)]) for a in arms], 1
    # 6 seed line leaving the mask: a C shape, one tree whose edge crosses background
    m = capsule(S, (10, 8, 20), (54, 8, 20), 5) | capsule(S, (10, 8, 20), (10, 32, 20), 5) | capsule(
        S, (10, 32, 20), (54, 32, 20), 5
    )
    yield "leaving", m, [path([(54, 8, 20), (54, 32, 20)]), point((10, 20, 20))], 1
    # 7 overlapping seeds: later tree wins
    m = capsule(S, (8, 20, 20), (56, 20, 20), 9)
    yield "overlap", m, [path([(10, 20, 20), (33, 20, 20)]), path([(54, 20, 20), (31, 20, 20)])], 1
    # 8 a component no seed reaches keeps its id
    m = ball(S, (14, 20, 20), 8) | ball(S, (34, 20, 20), 8) | capsule(S, (14, 20, 20), (34, 20, 20), 3) | ball(
        S, (54, 20, 20), 6
    )
    yield "unreached", m, [point((12, 20, 20)), point((36, 20, 20))], 1
    # 9 touching the box edge (voxels beyond are not background)
    m = capsule(S, (0, 20, 20), (63, 20, 20), 10) | ball(S, (32, 39, 20), 12)
    yield "edge", m, [point((2, 20, 20)), point((61, 20, 20)), point((32, 36, 20))], 1
    # 10 a slab: uniform depth, ties everywhere
    m = np.zeros(S, bool)
    m[17:23, 5:35, 5:59] = True
    yield "slab", m, [point((10, 10, 20)), point((50, 30, 20)), point((30, 20, 19))], 1
    # 11 iterations 0 and 2
    m = ball(S, (16, 20, 20), 10) | ball(S, (46, 20, 20), 10) | capsule(S, (16, 20, 20), (46, 20, 20), 4)
    yield "iters0", m, [point((14, 20, 20)), path([(44, 20, 20), (50, 22, 21)])], 0
    yield "iters2", m, [point((14, 20, 20)), path([(44, 20, 20), (50, 22, 21)])], 2
    # 12 diagonal lines, several targets per node, zero-length edge
    m = ball(S, (20, 20, 20), 13) | ball(S, (44, 20, 20), 13)
    t = Tree([(12, 14, 15), (25, 27, 22), (14, 28, 26), (14, 28, 26)], [(0, 1), (0, 2), (2, 3)])
    yield "branching", m, [t, path([(40, 10, 13), (51, 29, 27), (44, 20, 20)])], 1
    # 13.. random blobs
    for r in range(8):
        m = np.zeros(S, bool)
        centres = []
        for _ in range(rng.integers(3, 7)):
            c = (int(rng.integers(8, 56)), int(rng.integers(8, 32)), int(rng.integers(8, 32)))
            m |= ball(S, c, int(rng.integers(4, 9)))
            if centres:
                m |= capsule(S, centres[-1], c, int(rng.integers(2, 5)))
            centres.append(c)
        trees = []
        for c in centres[: int(rng.integers(2, len(centres) + 1))]:
            pts = [c]
            for _ in range(int(rng.integers(0, 3))):
                q = tuple(int(v) for v in np.array(c) + rng.integers(-4, 5, 3))
                q = tuple(int(np.clip(q[i], 0, (S[2], S[1], S[0])[i] - 1)) for i in range(3))
                if m[q[2], q[1], q[0]]:
                    pts.append(q)
            trees.append(path(pts))
        yield f"random{r}", m, trees, int(rng.integers(0, 3))
    # 21.. thin tubes seeded along their length. Where a line passes exactly between two
    # voxels, line_nd's half-to-even rounding depends on where the box starts; in a tube this
    # thin, a seed voxel off by one moves the cut, which the thick shapes above never show.
    for r in range(10):
        m = np.zeros(S, bool)
        pts = [(int(rng.integers(4, 60)), int(rng.integers(4, 36)), int(rng.integers(4, 36))) for _ in range(int(rng.integers(5, 9)))]
        for a, b in zip(pts, pts[1:]):
            m |= capsule(S, a, b, float(rng.choice([1.0, 1.5, 2.0])))
        trees = []
        for a, b in zip(pts, pts[1:]):
            if rng.random() < 0.9:
                t = rng.uniform(0.2, 0.45)
                u = rng.uniform(0.55, 0.8)
                p0 = tuple(int(round(a[i] + t * (b[i] - a[i]))) for i in range(3))
                p1 = tuple(int(round(a[i] + u * (b[i] - a[i]))) for i in range(3))
                trees.append(path([p0, p1]))
        if len(trees) < 2:
            trees = [path([pts[0], pts[1]]), path([pts[-2], pts[-1]])]
        yield f"thin{r}", m, trees, int(rng.integers(0, 2))


def expected_from(mask, ws):
    """The apply script's reading of a result: pieces, cut (zeroed inside a reached
    component), unchanged (a component no tree reached)."""
    s26 = np.ones((3, 3, 3), bool)
    comp, n = ndimage.label(mask, s26)
    reached = set(np.unique(comp[ws > 0]).tolist()) - {0}
    unr = np.isin(comp, [c for c in range(1, n + 1) if c not in reached])
    out = np.zeros(mask.shape, np.uint16)
    out[mask & (ws == 0)] = 65535
    out[unr] = 0
    out[mask & (ws > 0)] = ws[mask & (ws > 0)]
    return out


def write(path_, mask, trees, iters, binned, expected):
    nz, ny, nx = mask.shape
    with open(path_, "wb") as f:
        f.write(struct.pack("<5i", nx, ny, nz, iters, binned))
        f.write(mask.astype(np.uint8).tobytes(order="C"))
        f.write(struct.pack("<i", len(trees)))
        for t in trees:
            nodes, edges = t.raw
            f.write(struct.pack("<i", len(nodes)))
            for p in nodes:
                f.write(struct.pack("<3i", *p))
            for i in range(len(nodes)):
                tg = [b for a, b in edges if a == i]
                f.write(struct.pack("<i", len(tg)))
                f.write(struct.pack(f"<{len(tg)}i", *tg))
        f.write(expected.astype("<u2").tobytes(order="C"))


def main():
    ref, out = Path(sys.argv[1]), Path(sys.argv[2])
    out.mkdir(parents=True, exist_ok=True)
    spec = importlib.util.spec_from_file_location("skelws_ref", ref)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    rng = np.random.default_rng(20261222)
    n = 0
    for name, mask, trees, iters in cases(rng):
        nz, ny, nx = mask.shape
        bbox = [0, nz - 1, 0, ny - 1, 0, nx - 1]
        img = np.zeros(mask.shape, np.uint8)
        opts = dict(
            landscape="distance",
            line_width=1,
            line_connectivity=1,
            marker_iters=iters,
            denoise_method="none",
            transpose_annotations=True,
        )
        ws, _, _ = mod.skeleton_watershed(1, mask.astype(np.uint8), bbox, img, trees, **opts)
        exp = expected_from(mask, np.where(mask, ws, 0))
        write(out / f"{name}.bin", mask, trees, iters, 0, exp)
        n += 1
        # the same object at 2x binning, as apply_knossos_skeleton_splits.py does it
        if name in ("dumbbell", "beads", "tripod", "random0", "random3", "thin2", "thin6"):
            pad = [(0, s % 2) for s in mask.shape]
            sz, sy, sx = (s // 2 for s in np.pad(mask, pad).shape)
            mb = np.pad(mask, pad).reshape(sz, 2, sy, 2, sx, 2).any(axis=(1, 3, 5))
            bb = [0, sz - 1, 0, sy - 1, 0, sx - 1]
            wsb, _, _ = mod.skeleton_watershed(
                1, mb.astype(np.uint8), bb, np.zeros(mb.shape, np.uint8), trees, annotation_zoom_factor=0.5, **opts
            )
            ws = wsb.repeat(2, 0).repeat(2, 1).repeat(2, 2)[: mask.shape[0], : mask.shape[1], : mask.shape[2]]
            exp = expected_from(mask, np.where(mask, ws, 0))
            write(out / f"{name}_binned.bin", mask, trees, iters, 1, exp)
            n += 1
        pieces = len(np.unique(exp)) - 1
        print(f"{name}: {int(mask.sum())} voxels, {len(trees)} trees, iters {iters}, labels {pieces}")
    print(f"{n} fixtures in {out}")


if __name__ == "__main__":
    main()
