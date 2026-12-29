# tests

KNOSSOS has no test harness, and CMake does not compile anything in this directory
(`CMakeLists.txt` globs `annotation/ mesh/ scriptengine/ segmentation/ slicer/ skeleton/
tinyply/ widgets/` only). These are standalone programs for the parts that are pure
computation and worth pinning down.

`ci/run_tests.sh` builds and runs all of them, the way each section below describes, and
fails if any does. CI runs it on every push and pull request
(`.github/workflows/ci.yml`), along with the segmentation palette's `--check`. A new `*_test.cpp` is picked up by its name; one that needs a
library also needs a line in the script's case statement.

```bash
ci/run_tests.sh --toml11 <build>/_deps/toml11-src/single_include [--fixtures /tmp/skelws_fixtures]
```

## distancetransform_test

Exercises `segmentation/distancetransform.h`, the signed Euclidean distance transform and
distance-field blend behind shape interpolation. Checks the sign convention, that
anisotropic voxel spacing is measured in nanometres rather than pixels, that interpolating
between two discs tracks the expected radius, that the key slices reproduce exactly at
t=0 and t=1, and that centroid alignment keeps a laterally drifting shape from pinching or
vanishing. Also that `blendSignedRect`, which the commit uses to blend one supercube's
part of a slice at a time, equals the same crop of the full blend — with and without
centroid alignment, and for rectangles inside, straddling and outside the grid.

```bash
c++ -std=c++17 -O2 -I .. -o /tmp/dt_test distancetransform_test.cpp && /tmp/dt_test
```

Exits non-zero on failure.

## sislice_test

Exercises `segmentation/sislice.h`, the 2D key-slice mask. Mostly index arithmetic: global
coordinate ↔ mask index round-trips at magnification 1 and 4, that growing the bounding box
downward shifts the origin so painted voxels keep reading back at the same global
coordinate, that the origin stays on the magnification lattice, erase accounting, and
`shrinkToFit`, and `siSameSlice`, which undo uses to share unchanged key slices between
steps.

It also covers `siReachedBlocks`, which decides which blocks of the volume a mask actually
reaches into so the write walk can skip the rest. That matters for speed — a block nothing
is written to never enters the loader's cache, so every subsequent slice fetched it again,
which for a wide object was gigabytes of downloads to write nothing — but a block wrongly
cleared means part of the object is silently never written. So it is checked against a
brute-force reference that maps every set voxel to its block, over 400 randomised masks
with magnifications and grid origins that deliberately do not line up, plus an assertion
that it never clears a block holding part of the mask.

```bash
c++ -std=c++17 -O2 -I .. -o /tmp/sislice_test sislice_test.cpp && /tmp/sislice_test
```

## viewportlayout_test

Exercises `widgets/viewportlayoutgeometry.h`, the placement arithmetic behind the named
viewport arrangements. Checks that the reference unit fits an arrangement into the window
(whichever of width and height binds), that nothing escapes the window at any aspect ratio,
that the built-in shapes are what they claim, and that capturing the current arrangement
and re-applying it reproduces it — including preserving empty space the user deliberately
left, which an earlier version stretched away.

```bash
c++ -std=c++17 -O2 -I .. -o /tmp/vplayout_test viewportlayout_test.cpp && /tmp/vplayout_test
```

## undohistory_test

Exercises `widgets/historytimeline.h`, the arithmetic behind the History window and the
undo budget: that a row in the history list maps to the right number of undo/redo steps
(with and without redoable states above the current one), that clicking a row lands on
that row, and that budget eviction respects both the entry-count and total-size caps while
never dropping the last remaining entry. Also `chargeToLastHolder`, which charges a key
slice shared by several undo steps to one of them only, so the sizes add up to what the
steps actually hold. This caught a sign error in the redo mapping that
would have jumped to the wrong state whenever more than one redo was available.

```bash
c++ -std=c++17 -O2 -I .. -o /tmp/undohistory_test undohistory_test.cpp && /tmp/undohistory_test
```

## datasetmaxid_test

Pins the `MaxId` key a `.k.toml` `[[Layer]]` table may declare (`Dataset::maxId`, read in
`dataset.cpp`). Checks that an absent key reads as 0 — the sentinel for "undeclared", which
is what stops a plain image layer from claiming a max id — and that a declared one reads
back exactly, including a value past 32 bits, since subobject ids are 64 bit and truncating
one would silently hand out ids that are already taken.

Needs toml11, which the build fetches; the path below is where CMake's FetchContent puts it.

```bash
c++ -std=c++17 -O2 -I ../../knossos-build/_deps/toml11-src/single_include \
    -o /tmp/datasetmaxid_test datasetmaxid_test.cpp && /tmp/datasetmaxid_test
```

## holefill_test

Exercises `segmentation/holefill.h`, the connectivity behind "close an outline and the
middle fills in". Checks that an open outline encloses nothing and a closed one encloses
exactly its interior, that several holes in one plane are all found, that the region border
counts as the outside (which is why the caller grows its region until the object stops
touching it), and that degenerate input is refused rather than read out of bounds.

The case worth having a test for is the diagonal: a round brush dragged at 45° leaves
voxels touching only at their corners, which the eye reads as a closed wall. The escape
walk is therefore 4-connected — an 8-connected one slips between them and reports a closed
ring as open.

```bash
c++ -std=c++17 -O2 -I .. -o /tmp/holefill_test holefill_test.cpp && /tmp/holefill_test
```

## inventoryaccumulator_test

Exercises `segmentation/inventoryaccumulator.h`, the tally behind the object inventory: the
Z-order sweep, the block-to-magnification-1 coordinate arithmetic, and the choice of which
voxel to remember per object.

Two properties are worth having pinned. The first is that the stored position is a real
voxel of its object: the mean of a bent shape sits outside it, so a centroid would send
"next object" to empty neuropil beside a vessel rather than into it — there is a test with
an L-shaped object asserting that its mean is *not* on it while the stored position is. The
second is that the answer does not depend on the order blocks arrive in, since they arrive
over minutes, out of order, and across restarts; the test shuffles them and requires every
object to come out identical, and separately checks that a scan resumed halfway from the
cache matches one that never stopped.

The block-count checks also pin the real dataset sizes the feature was designed around
(1344 blocks at 8× for the largest volume, 880 at magnification 1 for a crop), because
those numbers are what the scan budget is set against.

Sphericity is checked the same way. Exposed faces are compared with brute force — every
voxel against its six in-block neighbours — per id and per axis over randomised blocks, and a
box split across two blocks must gain no faces at the seam. Sphericity itself is pinned on a
voxelised ball (about 0.67, from the stepped surface) and on a 28×1×1 rod, whose value the
formula gives exactly. A record carried over from an older cache must report it as unknown
rather than as a partial count.

```bash
c++ -std=c++17 -O2 -I .. -o /tmp/invacc_test inventoryaccumulator_test.cpp && /tmp/invacc_test
```

## inventorychange_test

Exercises `segmentation/inventorychange.h`, which keeps the object inventory's rows in step
with edits: it compares a block before and after an edit and turns the difference into what
the edit did to each object's voxel count, coordinate sum and exposed faces.

The property everything rests on is that applying that change to a row gives what a rescan
would. So the central test paints random strokes, fills and erasures into random blocks at
magnification 1 and at a step of 2, and requires the change to equal the scanner's own
`Accumulator` run on the block after minus the block before, per id and per axis, faces
included. It also requires the position offered for a new object to be a voxel the object
gained. The rest covers the edge cases. A nonzero background id is handled. A row made for an
object painted from nothing equals the scan of it. A change and its undo applied to a row
return it exactly. Coarser scans scale the change and never go below zero. The fallback jump
position is a voxel the edit left alone. An unchanged block changes nothing.

`overlayPaintedLevel()` lays a block painted at another level over a scanned one. Over a 16³
volume of overlapping boxes, with its 2× level made by sampling and by majority, painting at
2× changes no 1× voxel under an unpainted coarse voxel, and lays a new object where it was
painted, so objects the strokes missed keep their counts exactly; painting at 1× under a 2×
scan does the same the other way round. With nothing stored the painting is laid whole.
`takeToNone()` takes a coarse row an edit left nothing of to none, and back on undo.

```bash
c++ -std=c++17 -O2 -I .. -o /tmp/invchange_test inventorychange_test.cpp && /tmp/invchange_test
```

## inventoryfilter_test

Exercises `widgets/tools/inventoryfilter.h`, which decides what the Inventory tab shows and
where the next/previous keys go.

The guarantee the feature rests on is that pressing "next" twenty times shows twenty
different objects, once each, while a sweep is still appending to the list underneath. So
the central test is a randomised one: 200 scans built batch by batch must produce exactly
what rebuilding the row list from scratch would, since any divergence means the key silently
skips objects. It also pins that the row list stays strictly increasing, that a batch
contributing nothing reports nothing (so no row-insertion signal is emitted), that raising
the minimum size mid-walk resumes at the next surviving object instead of jumping back to
the top, and that the walk caps at both ends rather than wrapping — at this list length a
silent wrap is indistinguishable from the key having done nothing.

The tag filter is covered too: one tag shows only the ids carrying it, "any tag" every tagged
id and nothing untagged, a tag nobody carries shows nothing, it combines with the size
filter, and appending batch by batch under a tag filter gives what a rebuild gives.

So are the three hide boxes, alone and together. "Hide erased" keeps visited and annotated
objects, is off by default, treats nothing as erased for a caller that passes no erased
predicate, and appending with it on gives what a rebuild gives.

```bash
c++ -std=c++17 -O2 -I .. -o /tmp/invfilter_test inventoryfilter_test.cpp && /tmp/invfilter_test
```

## inventorystate_test

Exercises `segmentation/inventorystate.h`, which reads the Inventory's saved state
(`object_inventory.json` in a `.k.zip`) in one pass instead of through `QJsonDocument`. What
it must keep is what the old reader read, so most of the test is that reader's rules: an id
that is a number rather than a string, is 0 or does not parse skips the row; a sum, rep, min
or max that is not an array of three skips it; numbers and strings in the wrong places read
as `toInt()`, `toDouble()` and `toString()` read them; tags come out in Qt's key order with
a repeated key's last value; flags and the version 1 `visited` list read as before. Escapes,
surrogate pairs, the places Qt was laxer than JSON (an unknown escape, `.5`, `1.`), and text
that is not JSON at all, which reads as nothing, are covered too, as is a nesting depth that
must fail rather than overflow the stack. It also reads 300 000 rows, which takes a fraction
of a second.

It is checked against the Qt reader itself only in the application: the two read the same
from every saved file tried, and from about 60 edge cases.

```bash
c++ -std=c++17 -O2 -I .. -o /tmp/invstate_test inventorystate_test.cpp && /tmp/invstate_test
```

## planarwrite_test

Exercises `segmentation/planarwrite.h`, which works out the blocks one slice of an
interpolation has to be written into and where in each. It is integer arithmetic over three
axes in an order that changes with the viewing plane, a magnification lattice the block grid
need not line up with, and a movement area whose upper bound is exclusive — and a mistake
in it does not crash or warn, it quietly leaves part of the object unwritten.

The central check is an equivalence one. Leaving out blocks the mask does not reach is a
large speed-up, because a block nothing is written to never enters the loader's cache and
so gets fetched again for every later slice. To show that the fast plan writes the same
result as the exhaustive one, the test runs both through a simulated volume — stepping the
lattice the way `processRegion` does, from the block's origin and capped to the region — and
requires the two to come out identical, over 300 randomised cases covering magnifications
1/2/4, block shapes that are not powers of two, mask origins off the block grid, and all
three slice orientations.

Density is what decides whether a mistake here is visible, so the randomised shapes include
blobs (whole blocks fall empty, which is what the skip is for), salt and pepper (a *single*
isolated voxel in a block, which catches any test for "reached" stricter than "at least
one"), and a solid fill as the control where nothing may be skipped. There is also an
explicit lone-voxel case at each magnification.

Worth knowing if you change this: the test was checked by mutation, and the first two
mutations tried — shortening the scan run by one, and requiring two set voxels — were *not*
caught, because the shapes in the original version were too dense to expose them. The sparse
shapes above were added for that reason. Mutations now caught include an off-by-one in the
block index, not examining the last mask row, requiring a run longer than one voxel, and
treating the movement area's maximum as inclusive.

```bash
c++ -std=c++17 -O2 -I .. -o /tmp/planarwrite_test planarwrite_test.cpp && /tmp/planarwrite_test
```

## segcode_test

Exercises `segmentation/segcode.h`, the 32-bit codes that segmentation voxels hold in memory
in place of their 64-bit ids. Ids below `0xF0000000` must be their own code, and ids at or
above it must go through the table: one code per id, stable, decoding exactly. That holds
from the bottom of the escape range to `~0`. A code the table never issued decodes as 0
rather than as heap garbage.

Eight threads then encode 200,000 overlapping big ids in different orders. That crosses
chunk boundaries in the table, and every thread must get the same code for every id, all
of them distinct.

A cube's worth of runs then goes through the conversions at the edges: small ids, escaped
ids and 64-bit ids, at 128³ and at sizes that are not a multiple of snappy's block.
`compressAsIds()` has to produce exactly the bytes `snappy::Compress()` makes of the ids
themselves, because those bytes are what the cache of edited cubes holds and what
`.k.zip` files contain. `uncompressIds()` has to give the codes back, and refuse a cube of
the wrong length rather than write past the end. The 16-bit format's ids are covered too.

```bash
c++ -std=c++17 -O2 -I .. -I /opt/homebrew/include -L /opt/homebrew/lib -lsnappy -o /tmp/segcode_test segcode_test.cpp && /tmp/segcode_test
```

## precomputed_test

Exercises `segmentation/precomputed.h`, which reads a Neuroglancer precomputed
segmentation — the format a dataset declares with `ServerFormat = 'precomputed'`, and which
KNOSSOS previously loaded as an empty layer because every request for a KNOSSOS-style cube
path missed.

Two things in it are worth testing on their own. The `compressed_segmentation` encoding is
bit-packed, and an off-by-one in the packing yields a plausible-looking volume of wrong
labels rather than a failure — so the decoder is checked by round trip against an encoder
written in the test from the spec, over 28 volumes covering every index width the format
allows (including the zero-bit case, where a block of one label costs 8 bytes and no bits
per voxel) and extents that are not multiples of the block size, so blocks get clipped at
the volume's far face. And chunk addressing in a sharded store needs a *compressed* Morton
code, where each axis contributes only as many bits as its grid needs and the others close
up once one is exhausted: a plain three-way interleave is wrong for any grid that is not a
cube, which is every real grid.

The shard filename cases come from a real store rather than from reading the spec: 8 and 5
shard bits were observed to give two lowercase hex digits (`0f.shard`, `01.shard`, and
`10.shard`), 2 and 0 bits to give one (`0.shard`). Shards holding no chunks are simply
absent, so a 404 there is ordinary.

The decoder was also validated against a real sharded dataset — one 121×54×77 chunk at the
coarsest level, 2272 distinct labels, 99.5% background — by decoding it independently in
Python from the spec and requiring the two to agree byte for byte. That data is somebody
else's and is not in the repository, so what is kept here is the synthetic round trip.

The last section exercises `chunkIntoCube()`, the one function both the loader and the
object inventory's sweep call to turn a fetched shard into a cube. It assembles a whole shard
by hand — header, two compressed chunks, minishard index — and checks that a full chunk fills
its cube voxel for voxel, that a chunk clipped at the far face lands in the cube's corner with
the rest background rather than left over from before, and that a chunk the shard does not hold
comes back *absent* while half a chunk comes back *corrupt*. The sweep counts those two
differently, so confusing them would either hide damage or report it where there is none.
The loader's slots hold 32-bit codes rather than ids, so it hands `chunkIntoCube()` a row
writer of its own: one check decodes a chunk into a `uint32` cube through such a writer
and requires every row to go through it, once each.

```bash
c++ -std=c++17 -O2 -I .. -o /tmp/precomputed_test precomputed_test.cpp && /tmp/precomputed_test
```

## morphology_test

Exercises `segmentation/morphology.h`, which dilates, erodes and smooths one object in 3D.
It is a port of Paintera's morph package, so the test's job is partly to pin the decisions
that were carried over and would otherwise be invisible choices.

The separable Voronoi distance transform is the part worth testing hardest: three axis
passes that have to compose into a real 3-D answer, with an argmin threaded through each of
them, and when it is wrong it is wrong by a voxel or two in a way that looks entirely
plausible on screen. So it is checked against brute force — every voxel against every seed —
over randomised blocks with anisotropic spacing, and the reported nearest voxel has to
*achieve* the minimum rather than be the particular one brute force found first, because
ties are legitimate and common. Dilate and erode are then checked the same way, including
that a voxel survives erosion exactly when nothing outside the object is within the radius.

Two properties are worth having pinned for their own sake. The radius is a *length*: there
is a case with one voxel on 10×10×40 nm sampling where a 20 nm radius reaches two voxels
sideways, none at all through the section, and the 14.1 nm diagonal but not the 22.4 nm one.
And a merged object grows as its own fragments — two fragments of one selection must each
claim the voxels nearer to them, rather than the whole group collapsing onto one id, which
is what the argmin is carried through the transform for.

The smoothing tests use a slab with a one-voxel spur on one face and a one-voxel dent bitten
out of the other, and require Both to take the spur *and* fill the dent while leaving the
flat faces and the interior alone — that is the whole difference between a smooth and a
dilate followed by an erode. In/Out are checked to move the boundary one way only.

Worth knowing if you change this: the suite was checked by mutation, and eight of eight
mutations are now caught — a mis-weighted axis pass, a dropped argmin, either radius bound
made exclusive, a skipped axis pass, a Gaussian tap lost off the end, and a shrink pass
reading the wrong mask. The eighth, flipping the smoothing threshold from `>=` to `>`,
survived the first version of the suite: no case put a voxel exactly on the threshold, which
is Paintera's documented boundary. The test that catches it now reads the threshold back off
the very blur the operation will compute, so one chosen voxel lands on it exactly without
depending on float luck.

```bash
c++ -std=c++17 -O2 -I .. -o /tmp/morphology_test morphology_test.cpp && /tmp/morphology_test
```

## morphregion_test

Exercises `segmentation/morphregion.h`, which decides which box a morphology run reads,
which box it writes, and how both sit on the magnification lattice. Split out of
objectmorphology.cpp for the same reason `planarwrite.h` was split out of shape
interpolation: it is integer arithmetic over three axes where a mistake neither crashes nor
warns, it quietly puts voxels one place over.

The central check simulates `processRegion()`'s own traversal — stepping the lattice from
each *block's* origin rather than the region's, capping the reported coordinate to the
region, exactly as segmentation/cubeloader.cpp does — and requires every coordinate it hands
back to land on a distinct, in-range index of the read grid. That is a property, not an
example: it is checked over ~400 randomised plans at magnifications 1, 2, 4 and 8, with
anisotropic steps, small blocks so several are crossed, and region bounds that do not line
up with anything.

It earns its keep. The first version of the driver took the write box straight from the
requested bounds instead of pinning it to the read origin, so at magnification 2 and above
`processRegion` reported the region's first plane at a capped, off-lattice position, the
index truncated onto the neighbouring cell, and that plane was written with the wrong
voxel's answer. At magnification 1 the step is 1, nothing can be off the lattice, and the
entire class of mistake is unreachable — which is why it was found by reading the traversal
rather than by using the feature, and why the test reinstates that exact mutation to confirm
it is caught.

The rest pins the apron: with room on every side it is exactly the requested depth and
reported complete, and against a limit it is reported incomplete rather than silently
truncated, because a zero-extended Gaussian falls to about 0.63 at a face and that is enough
to move a voxel across a 0.5 threshold.

```bash
c++ -std=c++17 -O2 -I .. -o /tmp/morphregion_test morphregion_test.cpp && /tmp/morphregion_test
```

## blocktour_test

Exercises `segmentation/blocktour.h`, which plans where the shape-interpolation commit
moves the loader so each block it needs is made resident once. Checks that the predicted
supercube matches a transcription of `Loader::Worker::DcoiFromPos` for M = 2–7 and
non-cubic blocks; that over 300 randomised full and sparse block sets every needed block
is assigned to exactly one window that really holds it, no window is empty, and a full box
takes ⌈span/M⌉ windows per axis walked one step at a time; and that crop 126's 6 × 4
blocks take one move at M = 7 and four at M = 3.

```bash
c++ -std=c++17 -O2 -I .. -o /tmp/blocktour_test blocktour_test.cpp && /tmp/blocktour_test
```

## inventoryroute_test

Exercises `segmentation/inventoryroute.h`, the order the Inventory tab's Route column
sorts into: from the crosshair, each next object is the one whose supercube adds the fewest
new blocks to the one loaded now, objects sharing a supercube go together, and when nothing
left overlaps the nearest one is next. The bucketed search with its early stop and coarse
grid has to give exactly what the plain rule gives, so 300 randomised lists (M from 2 to 5,
dense and sparse) are checked against a brute-force implementation of it. Also measures
the saving on a list shaped like a real inventory — scanned at 8×, so consecutive scan-order
entries spread over a whole scan chunk, and walked at 1× — and that 300 000 objects order
in well under five seconds, dense or sparse.

It also covers the cache-aware choice the Route column actually uses (`planForCache`):
that the Hilbert curve visits every cell of a grid once, stepping only to neighbours; that
`sweep` returns a permutation; that with a cache too small for the inventory the sweep is
chosen and downloads fewer blocks than the greedy route, while with a cache that holds
everything both download exactly the distinct blocks and the greedy route, with fewer
loads, is chosen; and that choosing for 300 000 objects stays within a few seconds.

```bash
c++ -std=c++17 -O2 -I .. -o /tmp/ir_test inventoryroute_test.cpp && /tmp/ir_test
```

Exits non-zero on failure.

## skeletonwatershed_test

Exercises `segmentation/skeletonwatershed.h`, the skeleton watershed (neck cut), and
`squaredEdt3d` in `segmentation/distancetransform.h`.
- **3D distance transform:** checked against brute force on random volumes, including
  anisotropic spacing. Isotropic values are exact integers.
- **Invariants on 300 random objects:**
  - labels land only on the object;
  - no two pieces share a face;
  - the parts left unchanged are exactly the components no seed reaches;
  - pieces, cut and unreached voxels add up to the object.
- **Islands** (slivers round a seed near the edge of its part, see `reseedIslands`):
  - On two cells joined by a neck, a tree 2 one or two voxels deep in the small cell gets a
    sliver offline. With island rejection its seed moves, it gets the small cell, and the cut
    is at the neck. Two equal cells behave the same.
  - Left exactly as offline: a centred seed, a tree along a thin tube between two balls, and a
    seed on its own bump.
  - Not moved, and reported: one ball with no neck, and a seed at the edge of one irregular
    body whose climb ends on the body's second top. Two slivers in one cell move one and
    report the other.
  - Not moved, and reported: a seed on a bump with no neck of its own, on a body of two long
    rods fused side by side. Its climb ends on the far rod's ridge, and keeping it would cut
    the body in half along the whole waist, a cut no neck is (`ISLAND_CUT`).
  - Two seed moves in one round that both overrun a third tree: four balls in a row, three
    single-node trees. The third tree keeps its part and is not reported as a sliver. Taking
    back only the move blamed first used to leave it 31 of its 9705 voxels.
  - A line seed at Seed dilation 0 on a ball's flank, shallower than the neck to the next
    ball, where another tree's seed moves: the line's tree keeps its ball (anchored at the
    top its seed climbs to), and the other tree still moves and keeps the next ball. Before,
    the moved flood took the whole ball and left the line's tree 105 of its 5575 voxels.
  - Also binned, and on 120 random two-cell objects: the invariants hold, a split with no
    seed moved is the offline one, and a moved tree's piece grows. The 300 random objects
    above check the same.
  - The fixtures below are compared with island rejection off, as the Python function has
    none. With it on, each must come out the same unless a seed moved.
- **Binning:** `bin2` of a block grid; odd sizes round up; a cell is object if any voxel is,
  and void only if all are.
- **Where lines are drawn:** `line_nd` rounds half to even, so a line passing exactly between
  two voxels lands on one or the other depending on where it is drawn. The offline script
  draws each line relative to the start of its box, and `treeVoxels(tree, origin)` must do
  the same:
  - a real line with such ties changes when moved by one voxel;
  - on 500 random trees, a tree moved by `o` and drawn from origin `o` gives its own line
    moved by `o`.
- **Against the Python function:** given a fixtures directory, every case must equal 3dem's
  `skeleton_watershed()` voxel for voxel. There are 31 cases:
  - dumbbells, one of them symmetric so the tie-break decides;
  - an off-center neck between line seeds, a bead chain, and three pieces meeting;
  - a seed line crossing background, and overlapping seeds;
  - a part no seed reaches, and an object touching the box edge;
  - a slab of uniform depth, and branching diagonal lines with a zero-length edge;
  - 0 and 2 dilations;
  - eight random objects;
  - ten thin tubes seeded along their length.

  Seven of the cases also run at half resolution. The thin tubes are there because the
  thick shapes cannot tell where lines are drawn: a seed one voxel off does not move their
  cut. Drawn from the wrong origin, four of the tube cases fail and every other case still
  passes.

The fixtures are generated, not committed. `skeletonwatershed_fixtures.py` runs 3dem's
`san/skeleton_watershed.py` (PR #281 or later) on the synthetic cases. It stubs the heavy
imports that function does not use (pyvista, tensorstore, h5py, fastremap, knossos_utils),
so it needs only numpy, scipy and **scikit-image 0.25**. Older scikit-image floods in a
different order and will not match.

```bash
python -I skeletonwatershed_fixtures.py <3dem>/san/skeleton_watershed.py /tmp/skelws_fixtures
c++ -std=c++17 -O2 -I .. -o /tmp/skelws_test skeletonwatershed_test.cpp && /tmp/skelws_test /tmp/skelws_fixtures
```

Without the directory argument it runs only the checks that need no fixtures. Exits
non-zero on failure.

## slicealign_test

Exercises `segmentation/slicealign.h`, the best-overlap translation that shape interpolation
lines key slices up with.
- **Pure shift:** an irregular shape shifted by (17, −9) is recovered exactly.
- **Branch on one side:** when the body moves (5, 3) and a long arm appears on one side, the
  result follows the body, while the centroid offset is pulled to (38, 5).
- **Large move:** a shape that moved further than its own width is still found.
- **Ties:** shifts that overlap equally well fall back to the centroid offset.
- **Empty masks:** an empty mask finds nothing.
- **Speed:** 512², 1500² and 4096² slices finish well under a second (about 7, 50 and 330 ms).

```bash
c++ -std=c++17 -O2 -I .. -o /tmp/slicealign_test slicealign_test.cpp && /tmp/slicealign_test
```

## intensitywindow_test

Exercises `widgets/intensitywindow.h`, the brightness/contrast window of the Layers panel.
- **Render settings:** a window converts to the renderer's bias and range delta and back
  exactly. Fed to a copy of the renderer's own formula (`datasetAdjustment` in `viewer.cpp`),
  every window, inverted or not, shows its black point black and its white point white,
  clips outside, and is monotonic in between. A zero-width window does not divide by zero.
- **Percentiles:** min–max, 1–99% and 5–95% agree with a sort over 2000 random histograms.
  Empty histograms give nothing, a flat image widens to one value, and the auto buttons keep
  an inverted window inverted.
- **Histogram of the screen:** counting a rectangle of a viewport's raw-value buffer, which is
  laid out in cube-sized blocks like the texture, agrees with counting the same rectangle of
  a plain image. This covers rectangles reaching past the texture, and skips no-data texels.

```bash
c++ -std=c++17 -O2 -I .. -o /tmp/intensitywindow_test intensitywindow_test.cpp && /tmp/intensitywindow_test
```

Exits non-zero on failure.

## objectcolor_test

Exercises `segmentation/objectcolor.h`, which decides the palette color of an object or a bare
fragment.
- **Palette index:** seed 0 is exactly the old `key % palette size`; a seeded index is in range
  and deterministic; one seed step recolors ~99% of ids, separates ~99.8% of the pairs that
  collide at seed 0, and uses the palette evenly. At every seed, consecutive ids take
  consecutive palette entries, except across a run boundary (one pair in 256), so the
  palette's ordering for neighboring entries holds whatever the seed.
- **Color key:** a one-fragment object is keyed on that fragment, so it looks the same as before
  it was selected; the key survives while its fragment is present and falls back to the
  smallest when it is split off; the binary search agrees with a set lookup on random objects.
- **Splitting the key off:** an object keeps a key whose fragment has left it (merge tracing's
  first node deleted), and `distinctKey`, used when the piece taken away should look different
  (a manual unmerge), always gives it a different, deterministic color.
- **Merging:** the merge origin keeps its color when a lower-numbered fragment joins it.
- **Save and reload:** writing the key first and loading the way `mergelistLoad` does gives back
  the same fragments and the same key over 500 random objects; old sorted mergelists load keyed
  on their smallest fragment.

```bash
c++ -std=c++17 -O2 -I .. -o /tmp/objectcolor_test objectcolor_test.cpp && /tmp/objectcolor_test
```

Exits non-zero on failure.

## segmentation palette

Not a C++ test. `resources/color_palette/segmentation.json`, the segmentation overlay
palette, is generated from `default.json` by `resources/color_palette/segmentation_palette.py`.
That script does two things:
- It replaces each color within CIEDE2000 25 of white, and each one within 2 of an earlier
  color, with a saturated mid-lightness color.
- It reorders the colors so that entries 1, 2 or 3 apart, counting around the end, are far
  apart, because a watershed numbers touching pieces consecutively.

The order comes from a seeded search, so `--check` tests properties rather than bytes. It
fails if any of these hold:
- The file is not a reordering of the colors the script picks.
- A color is within 25 of white.
- Two colors are within 2 of each other.
- Two entries 1, 2 or 3 apart are within 30 of each other. The committed file has at least
  35.

```bash
python3 ../resources/color_palette/segmentation_palette.py --check
```

Needs numpy.
