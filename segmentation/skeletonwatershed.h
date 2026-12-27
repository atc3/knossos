/*
 *  This file is a part of KNOSSOS.
 *
 *  (C) Copyright 2007-2018
 *  Max-Planck-Gesellschaft zur Foerderung der Wissenschaften e.V.
 *
 *  KNOSSOS is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License version 2 of
 *  the License as published by the Free Software Foundation.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *  You should have received a copy of the GNU General Public License
 *  along with this program.  If not, see <http://www.gnu.org/licenses/>.
 *
 *
 *  For further information, visit https://knossos.app
 *  or contact knossosteam@gmail.com
 */

#pragma once

/* Splitting one object into one piece per skeleton tree: the "neck cut".
 *
 * Each tree is drawn into the object as a seed, the seeds are flooded over the object's own
 * depth (its distance to the nearest background voxel, deepest first), and where two floods
 * meet a one-voxel line is cut. So two trees end up separated at the narrowest neck of the
 * object between them. The image is not read at all.
 *
 * ## A port, not a reimplementation
 *
 * This is `skeleton_watershed()` from the 3dem repository's `san/skeleton_watershed.py`,
 * with the options its `line1neck` variant uses (`landscape="distance"`, `line_width=1`,
 * `line_connectivity=1`, `marker_iters=1`), and each step follows the code it replaces
 * closely enough to give the same voxels:
 *
 *  - seeds: `skimage.draw.line_nd` from each node to each of its edge targets, the target
 *    itself left out (`endpoint=False`), with numpy's own `linspace` arithmetic and
 *    round-half-to-even; a node with no outgoing edge is one voxel. Then `iterations`
 *    26-connected dilations, which may grow from a line voxel outside the object but only
 *    change voxels inside it (`scipy.ndimage.binary_dilation(..., mask=)`). A later tree
 *    overwrites an earlier one where they overlap.
 *  - depth: `scipy.ndimage.distance_transform_edt`, as exact squared distances. Voxels
 *    past the edge of the volume are not background, as in scipy, which is what the `Void`
 *    state is for.
 *  - flood: `skimage.segmentation.watershed(max(depth) − depth, markers, connectivity=3,
 *    mask=)`, down to its binary heap — ordered by (value, age), markers pushed in raveled
 *    order at age 0, neighbours visited in skimage's order (by distance, then raveled), a
 *    voxel labelled when it is pushed, and pushed at no less than the value of the voxel it
 *    was reached from (skimage 0.25 does that; 0.19 did not, and gives different cuts). The
 *    heap is reproduced rather than replaced by std::priority_queue because markers at equal
 *    depth all have age 0, and which of them floods first is decided by the heap's own swaps.
 *    Checked against scikit-image 0.25.2, scipy 1.15.2 and numpy 2.4.
 *  - cut: `one_sided_lines` with 6-connectivity. Where two pieces share a face only the
 *    larger one gives up its voxels next to the other (equal sizes: the higher number),
 *    judged on the pieces as flooded and applied at once.
 *
 * tests/skeletonwatershed_test.cpp checks it voxel for voxel against the Python function.
 *
 * One addition the offline script does not have: a piece that comes out as a sliver round a
 * seed drawn near the edge of its part is rejected, and the object is flooded again with that
 * seed extended uphill, so the cut moves to the next narrowest neck (see reseedIslands()). An
 * object where that does not happen comes out exactly as offline.
 *
 * Deliberately free of Qt and of any KNOSSOS type, like morphology.h and
 * distancetransform.h: segmentation/skeletonwatershedrun.cpp decides what to split and
 * reads and writes the volume. */

#include "segmentation/distancetransform.h"

#include <algorithm>
#include <array>
#include <functional>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace skelws {

// What a voxel of the grid is.
enum State : std::uint8_t {
    Background = 0,
    Object = 1,
    /* Not part of the volume: past the edge of the dataset or of the movement area, or the
     * frame around the grid. Neither object nor background, so the depth is not measured to
     * it — scipy's distance transform has no voxels there either. */
    Void = 2,
};

/* A box of voxels, x fastest. The outermost layer must hold no Object voxel: it is the
 * frame the flood's neighbour offsets rely on, as skimage pads its arrays by one. */
struct Grid {
    int nx{0}, ny{0}, nz{0};
    std::vector<std::uint8_t> state;

    Grid() = default;
    Grid(const int x, const int y, const int z, const std::uint8_t fill = Void)
        : nx{x}, ny{y}, nz{z}, state(static_cast<std::size_t>(x) * y * z, fill) {}
    // from the shape, so it still holds once split() has let go of `state`
    std::size_t voxels() const { return static_cast<std::size_t>(nx) * ny * nz; }
    std::size_t at(const int x, const int y, const int z) const {
        return (static_cast<std::size_t>(z) * ny + y) * nx + x;
    }
    bool inside(const int x, const int y, const int z) const {
        return x >= 0 && y >= 0 && z >= 0 && x < nx && y < ny && z < nz;
    }
    bool framed() const {
        for (int z = 0; z < nz; ++z)
        for (int y = 0; y < ny; ++y)
        for (int x = 0; x < nx; ++x) {
            const bool edge = x == 0 || y == 0 || z == 0 || x == nx - 1 || y == ny - 1 || z == nz - 1;
            if (edge && state[at(x, y, z)] == Object) {
                return false;
            }
        }
        return true;
    }
};

using Voxel = std::array<int, 3>;// x, y, z in the grid

/* One tree, on the grid. Nodes in the order the annotation holds them, and for each the
 * nodes its edges point to — only edges between nodes that are kept, which is how the
 * offline script restricts a tree to the object it splits. */
struct Tree {
    std::vector<Voxel> nodes;
    std::vector<std::vector<int>> targets;// per node, indices into `nodes`
};

// A piece's number in the result; CUT marks the voxels the cut took.
using Label = std::uint16_t;
constexpr Label CUT = std::numeric_limits<Label>::max();
/* While split() runs, its labels stand in for the grid's state, which it lets go of before
 * the depth is allocated: OUTSIDE where the voxel is not part of the object, and, until the
 * depth has been measured from it, BACKGROUND where it is background. OUTSIDE is CUT, which
 * the cut does not use until the end and which oneSidedLines() already passes over. */
constexpr Label OUTSIDE = CUT;
constexpr Label BACKGROUND = CUT - 1;
constexpr std::size_t MAX_TREES = CUT - 2;

/* skimage.draw.line_nd(start, stop, endpoint=False) for integer end points.
 *
 * numpy.linspace(start, stop, num=n, endpoint=False) is y = start + i·(Δ/n), except when
 * any axis has Δ = 0, which switches every axis to start + (i/n)·Δ (numpy's guard against
 * denormal steps). The two round differently, so both are kept. Then round-half-to-even,
 * which is np.round; skimage's _round_safe only switches to floor for a non-integer start. */
inline void lineNd(const Voxel & start, const Voxel & stop, std::vector<Voxel> & out) {
    int n = 0;
    for (int a = 0; a < 3; ++a) {
        n = std::max(n, std::abs(stop[a] - start[a]));
    }
    double delta[3], step[3];
    bool anyZero = false;
    for (int a = 0; a < 3; ++a) {
        delta[a] = static_cast<double>(stop[a]) - static_cast<double>(start[a]);
        step[a] = delta[a] / n;
        anyZero = anyZero || step[a] == 0.0;
    }
    for (int i = 0; i < n; ++i) {
        Voxel v;
        for (int a = 0; a < 3; ++a) {
            const double y = anyZero ? (static_cast<double>(i) / n) * delta[a] : static_cast<double>(i) * step[a];
            v[a] = static_cast<int>(std::nearbyint(y + static_cast<double>(start[a])));
        }
        out.push_back(v);
    }
}

/* The voxels of one tree's skeleton, before dilation, as the offline script draws them.
 *
 * `origin` is where the offline script's box starts, in grid coordinates, and each line is
 * drawn relative to it, as the script draws node − box start. Where a line passes exactly
 * between two voxels, the half-to-even rounding picks the even one, so drawing the same line
 * one voxel further along can pick the other voxel. A seed one voxel off is enough to move
 * the cut in a thin object. */
inline std::vector<Voxel> treeVoxels(const Tree & tree, const Voxel & origin = {0, 0, 0}) {
    std::vector<Voxel> out;
    const auto local = [&](const Voxel & v){ return Voxel{v[0] - origin[0], v[1] - origin[1], v[2] - origin[2]}; };
    for (std::size_t i = 0; i < tree.nodes.size(); ++i) {
        const auto & targets = i < tree.targets.size() ? tree.targets[i] : std::vector<int>{};
        if (targets.empty()) {
            out.push_back(tree.nodes[i]);// a node no edge leaves: drawn on its own
            continue;
        }
        for (const auto t : targets) {
            if (tree.nodes[t] == tree.nodes[i]) {
                out.push_back(tree.nodes[i]);
            } else {
                const auto first = out.size();
                lineNd(local(tree.nodes[i]), local(tree.nodes[t]), out);
                for (auto j = first; j < out.size(); ++j) {
                    for (int a = 0; a < 3; ++a) {
                        out[j][a] += origin[a];
                    }
                }
            }
        }
    }
    return out;
}

/* The seeds: tree k (0-based) labels its dilated skeleton k + 1 in `markers`, later trees
 * overwriting earlier ones, on the voxels `isObject(index)` accepts only (skimage multiplies
 * the markers by the mask).
 *
 * The dilation runs in a box around each tree, grown by `iterations`, rather than over the
 * grid, so a hundred trees cost a hundred small boxes and not a hundred passes over the
 * object. Line voxels outside the grid are dropped first, as the offline script clips them
 * to its box. `markers` is anything indexed by grid index: the labels themselves, or a map
 * that keeps only the seed voxels. */
template <typename IsObject, typename Markers>
void drawSeeds(const Grid & grid, const IsObject & isObject, const std::vector<Tree> & trees, const int iterations, const Voxel & origin, Markers & markers) {
    for (std::size_t k = 0; k < trees.size() && k < MAX_TREES; ++k) {
        auto line = treeVoxels(trees[k], origin);
        line.erase(std::remove_if(std::begin(line), std::end(line), [&](const Voxel & v){
            return !grid.inside(v[0], v[1], v[2]);
        }), std::end(line));
        if (line.empty()) {
            continue;
        }
        const int grow = std::max(0, iterations);
        Voxel lo = line.front(), hi = line.front();
        for (const auto & v : line) {
            for (int a = 0; a < 3; ++a) {
                lo[a] = std::min(lo[a], v[a]);
                hi[a] = std::max(hi[a], v[a]);
            }
        }
        const int dims[3]{grid.nx, grid.ny, grid.nz};
        for (int a = 0; a < 3; ++a) {
            lo[a] = std::max(0, lo[a] - grow);
            hi[a] = std::min(dims[a] - 1, hi[a] + grow);
        }
        const int bx = hi[0] - lo[0] + 1, by = hi[1] - lo[1] + 1, bz = hi[2] - lo[2] + 1;
        const auto local = [&](const int x, const int y, const int z){
            return (static_cast<std::size_t>(z) * by + y) * bx + x;
        };
        std::vector<std::uint8_t> cur(static_cast<std::size_t>(bx) * by * bz, 0);
        for (const auto & v : line) {
            cur[local(v[0] - lo[0], v[1] - lo[1], v[2] - lo[2])] = 1;
        }
        std::vector<std::uint8_t> next;
        for (int it = 0; it < grow; ++it) {
            next = cur;
            for (int z = 0; z < bz; ++z)
            for (int y = 0; y < by; ++y)
            for (int x = 0; x < bx; ++x) {
                if (cur[local(x, y, z)] != 0 || !isObject(grid.at(x + lo[0], y + lo[1], z + lo[2]))) {
                    continue;
                }
                bool hit = false;
                for (int dz = -1; dz <= 1 && !hit; ++dz)
                for (int dy = -1; dy <= 1 && !hit; ++dy)
                for (int dx = -1; dx <= 1 && !hit; ++dx) {
                    const int xx = x + dx, yy = y + dy, zz = z + dz;
                    hit = xx >= 0 && yy >= 0 && zz >= 0 && xx < bx && yy < by && zz < bz && cur[local(xx, yy, zz)] != 0;
                }
                if (hit) {
                    next[local(x, y, z)] = 1;
                }
            }
            cur.swap(next);
        }
        const auto label = static_cast<Label>(k + 1);
        for (int z = 0; z < bz; ++z)
        for (int y = 0; y < by; ++y)
        for (int x = 0; x < bx; ++x) {
            const auto g = grid.at(x + lo[0], y + lo[1], z + lo[2]);
            if (cur[local(x, y, z)] != 0 && isObject(g)) {
                markers[g] = label;
            }
        }
    }
}

// The seeds on a grid, as drawSeeds() draws them: 0 where there is none.
inline std::vector<Label> seeds(const Grid & grid, const std::vector<Tree> & trees, const int iterations, const Voxel & origin = {0, 0, 0}) {
    std::vector<Label> markers(grid.voxels(), 0);
    drawSeeds(grid, [&](const std::size_t i){ return grid.state[i] == Object; }, trees, iterations, origin, markers);
    return markers;
}

/* Squared distance from each voxel to the nearest background voxel, in units of the finest
 * axis's spacing (so exactly the voxel distance when the voxels are cubes, which is what the
 * offline script measures). Only object voxels' values are used.
 *
 * Reads the background from split()'s labels, where it is BACKGROUND, and leaves OUTSIDE
 * there instead: from here on background and void are alike. */
inline std::vector<float> squaredDepth(const Grid & grid, std::vector<Label> & labels, const double spacing[3]) {
    const auto inf = std::numeric_limits<float>::infinity();
    std::vector<float> d2(grid.voxels());
    for (std::size_t i = 0; i < grid.voxels(); ++i) {
        const auto background = labels[i] == BACKGROUND;
        d2[i] = background ? 0.f : inf;
        labels[i] = background ? OUTSIDE : labels[i];
    }
    const auto finest = std::max(1e-12, std::min(spacing[0], std::min(spacing[1], spacing[2])));
    const auto w = [&](const int a){ const auto r = spacing[a] / finest; return r * r; };
    distance_transform::squaredEdt3d(d2, grid.nx, grid.ny, grid.nz, w(0), w(1), w(2));
    return d2;
}

/* The 26 neighbour offsets in skimage's order: _offsets_to_raveled_neighbors takes the
 * footprint's nonzero offsets in C order — (dz, dy, dx) lexicographic — and stable-sorts
 * them by distance, so faces first, then edges, then corners, each group in that order. */
inline std::vector<std::ptrdiff_t> neighbourOffsets(const Grid & grid) {
    std::vector<std::pair<int, std::ptrdiff_t>> all;
    const std::ptrdiff_t sy = grid.nx;
    const std::ptrdiff_t sz = static_cast<std::ptrdiff_t>(grid.nx) * grid.ny;
    for (int dz = -1; dz <= 1; ++dz)
    for (int dy = -1; dy <= 1; ++dy)
    for (int dx = -1; dx <= 1; ++dx) {
        const int d = dx * dx + dy * dy + dz * dz;
        if (d != 0) {
            all.emplace_back(d, dz * sz + dy * sy + dx);
        }
    }
    std::stable_sort(std::begin(all), std::end(all), [](const auto & a, const auto & b){ return a.first < b.first; });
    std::vector<std::ptrdiff_t> out;
    for (const auto & p : all) {
        out.push_back(p.second);
    }
    return out;
}

/* skimage's watershed_raveled() without compactness or watershed lines, heap and all.
 *
 * `labels` comes in holding the markers on the object, 0 on the rest of it and OUTSIDE off
 * it (the mask), and leaves holding the flood. `level` is what is flooded, lowest first —
 * here the negated squared depth, which orders the voxels exactly as max(depth) − depth
 * does, ties included. Returns false if `cancel` was raised, with `labels` part-flooded. */
inline bool flood(const Grid & grid, const std::vector<float> & level, std::vector<Label> & labels, const std::atomic<bool> * cancel = nullptr) {
    struct Item {
        float value;
        std::uint32_t age;
        std::uint32_t index;
    };
    const auto smaller = [](const Item & a, const Item & b){
        return a.value != b.value ? a.value < b.value : a.age < b.age;
    };
    std::vector<Item> heap;
    const auto push = [&](const Item & item){
        heap.push_back(item);
        auto child = heap.size() - 1;
        while (child > 0) {
            const auto parent = (child + 1) / 2 - 1;
            if (!smaller(heap[child], heap[parent])) {
                break;
            }
            std::swap(heap[child], heap[parent]);
            child = parent;
        }
    };
    const auto pop = [&](){
        const auto top = heap.front();
        const auto items = heap.size() - 1;
        std::swap(heap.front(), heap.back());
        heap.pop_back();
        std::size_t i = 0, smallest = 0;
        while (true) {
            const auto l = 2 * i + 1, r = 2 * i + 2;
            if (l >= items) {
                break;
            }
            if (smaller(heap[l], heap[i])) {
                smallest = l;
            }
            if (r < items && smaller(heap[r], heap[smallest])) {
                smallest = r;
            }
            if (smallest == i) {
                break;
            }
            std::swap(heap[i], heap[smallest]);
            i = smallest;
        }
        return top;
    };

    for (std::size_t i = 0; i < grid.voxels(); ++i) {
        if (labels[i] != 0 && labels[i] != OUTSIDE) {
            push({level[i], 0, static_cast<std::uint32_t>(i)});
        }
    }
    const auto offsets = neighbourOffsets(grid);
    std::uint32_t age = 1;
    std::size_t popped = 0;
    while (!heap.empty()) {
        if (cancel != nullptr && (++popped & 0xFFFF) == 0 && cancel->load(std::memory_order_relaxed)) {
            return false;
        }
        const auto item = pop();
        for (const auto offset : offsets) {
            const auto n = static_cast<std::size_t>(static_cast<std::ptrdiff_t>(item.index) + offset);
            if (labels[n] != 0) {
                continue;// off the object (OUTSIDE), or flooded
            }
            ++age;
            labels[n] = labels[item.index];
            // never below the voxel it was reached from, as skimage 0.25 (0.19 pushed level[n] as is)
            push({std::max(level[n], item.value), age, static_cast<std::uint32_t>(n)});
        }
    }
    return true;
}

/* one_sided_lines() with 6-connectivity: the voxels to cut so that no two pieces share a
 * face. A voxel of piece o goes when a face neighbour belongs to a piece j with
 * size(o) > size(j), or the same size and o > j — so a small piece keeps every voxel. Judged
 * on the pieces as flooded, so at a junction of three a voxel may go although the
 * neighbour it touched goes too. */
inline std::vector<std::size_t> oneSidedLines(const Grid & grid, const std::vector<Label> & labels, const std::vector<std::size_t> & sizes) {
    std::vector<std::size_t> cut;
    const std::ptrdiff_t faces[6]{-static_cast<std::ptrdiff_t>(grid.nx) * grid.ny, -grid.nx, -1, 1, grid.nx,
                                  static_cast<std::ptrdiff_t>(grid.nx) * grid.ny};
    for (int z = 0; z < grid.nz; ++z)
    for (int y = 0; y < grid.ny; ++y)
    for (int x = 0; x < grid.nx; ++x) {
        const auto i = grid.at(x, y, z);
        const auto o = labels[i];
        if (o == 0 || o == CUT) {
            continue;
        }
        const bool inner[6]{z > 0, y > 0, x > 0, x < grid.nx - 1, y < grid.ny - 1, z < grid.nz - 1};
        for (int f = 0; f < 6; ++f) {
            if (!inner[f]) {
                continue;
            }
            const auto j = labels[static_cast<std::size_t>(static_cast<std::ptrdiff_t>(i) + faces[f])];
            if (j == 0 || j == CUT || j == o) {
                continue;
            }
            if (sizes[o] > sizes[j] || (sizes[o] == sizes[j] && o > j)) {
                cut.push_back(i);
                break;
            }
        }
    }
    return cut;
}

/* ## Islands: a seed on the slope of its part
 *
 * The flood starts each seed at its own depth. A seed drawn near the edge of the part of the
 * object it stands for, in a corner say, is shallow. Another tree's flood starts deeper,
 * climbs through the neck between the two parts, and takes the middle of this one before
 * this seed floods at all. What is left of its piece is the seed itself, a few voxels across,
 * with the cut wrapped round it: the narrowest "neck" between the two trees was the seed's
 * own shallowness. Placing the node nearer the middle of its part fixes that, and so does
 * this. Such a piece is rejected, its seed is extended uphill, by steepest ascent on the
 * depth, to the top of its part, and the object is flooded again. The cut then lies at the
 * next narrowest neck.
 *
 * A piece is a candidate when it is not much bigger than its seed (at most ISLAND_SEED_FACTOR
 * times it, or ISLAND_MIN_VOXELS) and a voxel next to it, of another piece, is deeper than
 * any of its own: the seed stands on a slope whose top went to another tree. A seed on the
 * top of a small part of its own is not on a slope, and is left alone however small. From
 * that voxel it climbs, if the top it reaches is at least ISLAND_RISE voxels deeper than the
 * piece, and the object is flooded again.
 *
 * Whether it was a sliver is then judged by what the climb won: it is kept only if the piece
 * at least doubles (ISLAND_GROWTH). That is what tells a seed near the surface of a thicker
 * part, which gets the whole part once it stands on its top, from a tree drawn along a thin
 * stretch between two thicker ones, whose piece is narrow because it lies in a narrow place,
 * which is what the cut is for: a climb from there only moves the cut a little way along.
 *
 * A climb is refused where it would only take another tree's part instead: where it runs into
 * another tree's seed, or ends on the top that another tree's seed climbs to, or on a top as
 * deep as that of the tree whose piece it is in (ISLAND_BODY) with no neck between the two
 * (nowhere shallower than ISLAND_NECK of the shallower top). That last is a second top of
 * the same body, as a large irregular object has: a seed on a bump on its side would take
 * half of it, cut along the dip between its tops, which is no neck. Then there is no neck
 * between the two trees for the cut to move to, and the sliver stays. A climb is undone the
 * same way when it turns another tree's piece into a candidate. A sliver left is reported when
 * it is tiny (as small as ISLAND_SEED_FACTOR single-node seeds) and its climb had reached at
 * least twice its depth (ISLAND_SURE, on the squared depth), as from a corner of a cell to its
 * middle: a shallower one, or a bigger piece, can be a narrow piece in a narrow place.
 *
 * Last, a climb is undone when its piece did not at least double (ISLAND_GROWTH), or when the
 * cut it moved to is no neck. A cut across a neck is about as big as the cross-section at its
 * deepest voxel, π·depth². One many times that (ISLAND_CUT) runs along a shallow valley
 * between two lobes of one body instead: the seed was carried past the small part it was drawn
 * in, which has no neck of its own, into a lobe of the body beside it, and the cut is a long
 * fissure through that body. The second-top test above misses such a lobe when the valley
 * dips below ISLAND_NECK. The sliver then stays, and is reported as above.
 *
 * The offline script has none of this. An object where no climb is kept comes out exactly as
 * offline, and Params::rejectIslands = false always gives the offline result. */
constexpr std::size_t ISLAND_SEED_FACTOR = 8;
constexpr std::size_t ISLAND_MIN_VOXELS = 64;
constexpr float ISLAND_RISE = 1;            // voxels of depth: how much deeper the climb's top must be
constexpr float ISLAND_SURE = 4;            // squared depth: twice as deep, so a sliver left is reported
constexpr std::size_t ISLAND_GROWTH = 2;
constexpr double PI = 3.14159265358979323846;
constexpr double ISLAND_CUT = 6;            // a kept climb's cut with each piece it meets: at most this many times π·depth² at its deepest voxel
constexpr float ISLAND_BODY = 0.85f;        // a top this deep relative to the owner's, in depth, may be the owner's body
constexpr float ISLAND_NECK = 0.9f;         // and is, unless a neck below this fraction of the shallower top parts them
constexpr int ISLAND_ROUNDS = 4;            // floods after the first, at most
constexpr std::size_t ISLAND_STARTS = 16;   // uphill neighbours an island's climb may start from
constexpr std::size_t PLATEAU_MAX = 1 << 16;
constexpr std::size_t NO_VOXEL = std::numeric_limits<std::size_t>::max();

// The seed voxels as drawn: grid index → label.
using SeedMap = std::unordered_map<std::size_t, Label>;

/* Steepest ascent on the depth: from `from` to the deepest of its 26 neighbours on the object
 * (the first in neighbourOffsets() order among equals), for as long as that is deeper. Ends on
 * a voxel no neighbour is deeper than. `level` is the negated squared depth, as for flood(). */
inline std::vector<std::size_t> ascend(const std::size_t from, const std::vector<float> & level, const std::vector<Label> & labels,
                                       const std::vector<std::ptrdiff_t> & offsets) {
    std::vector<std::size_t> path{from};
    auto at = from;
    while (true) {
        auto best = at;
        for (const auto offset : offsets) {
            const auto n = static_cast<std::size_t>(static_cast<std::ptrdiff_t>(at) + offset);
            if (labels[n] != OUTSIDE && level[n] < level[best]) {
                best = n;
            }
        }
        if (best == at) {
            return path;
        }
        path.push_back(best);
        at = best;
    }
}

/* Adds to `out` the voxels of the object exactly as deep as `top` and joined to it through
 * such voxels: where two ascents to the same flat top may stop, on different voxels of it. */
inline void plateau(const std::size_t top, const std::vector<float> & level, const std::vector<Label> & labels,
                    const std::vector<std::ptrdiff_t> & offsets, std::unordered_set<std::size_t> & out) {
    if (!out.insert(top).second) {
        return;// already there, and so is the rest of it
    }
    std::vector<std::size_t> todo{top};
    std::size_t added = 1;
    while (!todo.empty() && added < PLATEAU_MAX) {
        const auto at = todo.back();
        todo.pop_back();
        for (const auto offset : offsets) {
            const auto n = static_cast<std::size_t>(static_cast<std::ptrdiff_t>(at) + offset);
            if (labels[n] != OUTSIDE && level[n] == level[top] && out.insert(n).second) {
                todo.push_back(n);
                ++added;
            }
        }
    }
}

/* Whether `to` can be reached from `from` through voxels of the object at least `floor` deep
 * (squared): whether no neck that narrow parts them. `seen` is all zero, and left so. */
inline bool joinedAbove(const std::size_t from, const std::size_t to, const float floor, const std::vector<float> & level,
                        const std::vector<Label> & labels, const std::vector<std::ptrdiff_t> & offsets, std::vector<char> & seen) {
    std::vector<std::size_t> todo{from}, touched{from};
    seen[from] = 1;
    bool found = from == to;
    while (!todo.empty() && !found) {
        const auto at = todo.back();
        todo.pop_back();
        for (const auto offset : offsets) {
            const auto n = static_cast<std::size_t>(static_cast<std::ptrdiff_t>(at) + offset);
            if (seen[n] == 0 && labels[n] != OUTSIDE && -level[n] >= floor) {
                seen[n] = 1;
                touched.push_back(n);
                todo.push_back(n);
                found = found || n == to;
            }
        }
    }
    for (const auto i : touched) {
        seen[i] = 0;
    }
    return found;
}

struct Candidate {
    Label piece;
    float top;                      // the level of its deepest voxel
    std::vector<std::size_t> uphill;// its neighbours in other pieces deeper than all of it, deepest first
};

// The candidate islands among the pieces of a flood; `sizes` and `seedSizes` per label.
inline std::vector<Candidate> findCandidates(const std::vector<float> & level, const std::vector<Label> & labels, const std::vector<std::size_t> & sizes,
                                             const std::vector<std::size_t> & seedSizes, const std::vector<std::ptrdiff_t> & offsets) {
    const auto count = sizes.size() - 1;
    std::vector<char> small(count + 1, 0);
    bool any = false;
    for (std::size_t k = 1; k <= count; ++k) {
        small[k] = seedSizes[k] != 0 && sizes[k] != 0 && sizes[k] <= std::max(ISLAND_SEED_FACTOR * seedSizes[k], ISLAND_MIN_VOXELS);
        any = any || small[k] != 0;
    }
    if (!any) {
        return {};
    }
    std::vector<float> top(count + 1, std::numeric_limits<float>::infinity());
    for (std::size_t i = 0; i < labels.size(); ++i) {
        const auto k = labels[i];
        if (k != 0 && k != OUTSIDE && small[k] != 0) {
            top[k] = std::min(top[k], level[i]);
        }
    }
    std::vector<std::vector<std::size_t>> uphill(count + 1);
    for (std::size_t i = 0; i < labels.size(); ++i) {
        const auto k = labels[i];
        if (k == 0 || k == OUTSIDE || small[k] == 0) {
            continue;
        }
        for (const auto offset : offsets) {
            const auto n = static_cast<std::size_t>(static_cast<std::ptrdiff_t>(i) + offset);
            const auto j = labels[n];
            if (j != 0 && j != OUTSIDE && j != k && level[n] < top[k]) {
                uphill[k].push_back(n);
            }
        }
    }
    std::vector<Candidate> out;
    for (std::size_t k = 1; k <= count; ++k) {
        auto & u = uphill[k];
        if (u.empty()) {
            continue;
        }
        std::sort(std::begin(u), std::end(u), [&](const std::size_t a, const std::size_t b){
            return level[a] != level[b] ? level[a] < level[b] : a < b;
        });
        u.erase(std::unique(std::begin(u), std::end(u)), std::end(u));
        out.push_back({static_cast<Label>(k), top[k], std::move(u)});
    }
    return out;
}

struct IslandClimb {
    std::vector<std::size_t> path;// empty when it does not rise ISLAND_RISE
    bool sure{false};             // rises to ISLAND_SURE times the squared depth
};

// the climb from `c`'s uphill start `s`
inline IslandClimb islandClimb(const Candidate & c, const std::size_t s, const std::vector<float> & level, const std::vector<Label> & labels,
                               const std::vector<std::ptrdiff_t> & offsets) {
    IslandClimb out{ascend(c.uphill[s], level, labels, offsets)};
    const auto end = -level[out.path.back()], top = -c.top;// squared depths
    if (!(std::sqrt(end) >= std::sqrt(top) + ISLAND_RISE)) {
        out.path.clear();
    }
    out.sure = !out.path.empty() && end >= ISLAND_SURE * top;
    return out;
}

struct IslandOutcome {
    std::vector<Label> moved;  // trees whose seeds were extended uphill, and kept so
    std::vector<Label> islands;// slivers left, sure ones only: no other neck to move the cut to
};

/* After the first flood: finds the islands, extends their seeds uphill, floods again, for at
 * most ISLAND_ROUNDS rounds. `labels` holds the flood and is flooded again in place, `sizes`
 * is recounted with it, and `seeds` are the seeds the first flood started from. Returns false
 * if `cancel` was raised. */
inline bool reseedIslands(const Grid & grid, const std::vector<float> & level, std::vector<Label> & labels, const SeedMap & seeds,
                          const int iterations, const double spacing[3], std::vector<std::size_t> & sizes, IslandOutcome & outcome,
                          const std::atomic<bool> * cancel) {
    const auto count = sizes.size() - 1;
    const auto offsets = neighbourOffsets(grid);
    std::vector<std::size_t> seedSizes(count + 1, 0);
    std::vector<std::size_t> deepest(count + 1, NO_VOXEL);// each tree's deepest marker voxel
    for (const auto & [i, k] : seeds) {
        ++seedSizes[k];
        const auto d = deepest[k];
        if (d == NO_VOXEL || level[i] < level[d] || (level[i] == level[d] && i < d)) {
            deepest[k] = i;
        }
    }
    auto found = findCandidates(level, labels, sizes, seedSizes, offsets);
    if (found.empty()) {
        return true;
    }
    const auto firstSizes = sizes;
    SeedMap owner = seeds;                              // every marker voxel: the seeds and the climbs
    std::vector<std::vector<std::size_t>> added(count + 1);// per tree, the voxels its climbs added
    std::vector<char> sure(count + 1, 0);               // has climbed, or would have, to twice its depth
    std::vector<char> seen(labels.size(), 0);           // for joinedAbove()
    std::vector<char> gaveUp(count + 1, 0);
    const auto refloodFromMarkers = [&](){
        for (auto & l : labels) {
            l = l == OUTSIDE ? OUTSIDE : 0;
        }
        for (const auto & [i, k] : owner) {
            labels[i] = k;
        }
        if (!flood(grid, level, labels, cancel)) {
            return false;
        }
        std::fill(std::begin(sizes), std::end(sizes), 0);
        for (const auto l : labels) {
            if (l != 0 && l != OUTSIDE) {
                ++sizes[l];
            }
        }
        return true;
    };
    const auto takeBack = [&](const Label k, const std::size_t from, const std::size_t deepestBefore){
        auto & a = added[k];
        for (auto j = from; j < a.size(); ++j) {
            owner.erase(a[j]);
        }
        a.resize(from);
        deepest[k] = deepestBefore;
        gaveUp[k] = 1;
    };
    const auto originalDeepest = deepest;
    /* Each tree's home: the top its seed climbs to, where its piece in the first flood held it.
     * A climb can carry another tree's home off without making that tree a candidate: the
     * flood never goes deeper than the voxel it came from, so a seed on a basin's flank, a line
     * at Seed dilation 0 say, loses the whole basin to a marker that reaches it through a neck
     * deeper than the seed, and keeps what lies above the seed, which can be just over a
     * sliver. Such a tree is anchored instead: its ascent home becomes markers of its own.
     * Not where another tree's seed climbs to the same top, with a piece of its own: the two
     * contest that basin, and which wins it is the flood's to say, as offline — an anchor would
     * hand it to one outright. */
    std::vector<std::size_t> home(count + 1, NO_VOXEL);
    {
        std::vector<std::size_t> rise(count + 1, NO_VOXEL);
        std::vector<char> sliver(count + 1, 0);
        for (const auto & f : found) {
            sliver[f.piece] = 1;
        }
        for (std::size_t k = 1; k <= count; ++k) {
            if (deepest[k] != NO_VOXEL) {
                rise[k] = ascend(deepest[k], level, labels, offsets).back();
            }
        }
        for (std::size_t k = 1; k <= count; ++k) {
            if (rise[k] == NO_VOXEL || labels[rise[k]] != static_cast<Label>(k)) {
                continue;
            }
            std::unordered_set<std::size_t> top;
            plateau(rise[k], level, labels, offsets, top);
            bool shared = false;// with a tree that has a piece of its own: a sliver contests nothing
            for (std::size_t j = 1; j <= count && !shared; ++j) {
                shared = j != k && rise[j] != NO_VOXEL && sliver[j] == 0 && top.count(rise[j]) != 0;
            }
            home[k] = shared ? NO_VOXEL : rise[k];
        }
    }
    std::vector<Label> anchoredBy(count + 1, 0);              // the tree whose flood took its home
    std::vector<std::vector<std::size_t>> anchor(count + 1);// the markers that anchor it
    std::vector<char> unanchorable(count + 1, 0);           // its anchor overran another tree: never again
    bool tookBackInRound = false;
    const auto dropAnchor = [&](const std::size_t k){
        for (const auto v : anchor[k]) {
            owner.erase(v);
        }
        anchor[k].clear();
        anchoredBy[k] = 0;
    };
    /* Anchors the trees, unmoved, whose home another tree holds now. Where another tree's markers
     * lie on the way home, the holder's climb is blamed instead, if it is one of `climbing`. */
    const auto anchorHomes = [&](const std::function<bool(Label)> & climbing, std::vector<Label> * culprits){
        bool any = false;
        for (std::size_t k = 1; k <= count; ++k) {
            const auto by = home[k] != NO_VOXEL ? labels[home[k]] : static_cast<Label>(k);
            if (by == k || by == 0 || by == OUTSIDE || !added[k].empty() || anchoredBy[k] != 0 || unanchorable[k] != 0) {
                continue;
            }
            const auto path = ascend(originalDeepest[k], level, labels, offsets);
            const bool blocked = std::any_of(std::begin(path), std::end(path), [&](const std::size_t v){
                const auto o = owner.find(v);
                return o != std::end(owner) && o->second != k;
            });
            if (blocked) {
                if (culprits != nullptr && climbing(by)) {
                    culprits->push_back(by);
                }
                continue;
            }
            for (const auto v : path) {
                if (owner.emplace(v, static_cast<Label>(k)).second) {
                    anchor[k].push_back(v);
                }
            }
            anchoredBy[k] = by;
            any = true;
        }
        return any;
    };
    for (int round = 0; round < ISLAND_ROUNDS && !found.empty(); ++round) {
        std::vector<char> candidate(count + 1, 0);
        for (const auto & f : found) {
            candidate[f.piece] = 1;
        }
        // the tops the trees stand on or climb to; the other trees' are not to be taken from them
        std::vector<std::size_t> tops(count + 1, NO_VOXEL);
        std::unordered_set<std::size_t> taken;
        for (std::size_t k = 1; k <= count; ++k) {
            if (deepest[k] != NO_VOXEL) {
                tops[k] = ascend(deepest[k], level, labels, offsets).back();
                if (candidate[k] == 0) {
                    plateau(tops[k], level, labels, offsets, taken);
                }
            }
        }
        // a second top of the body of the tree whose piece it is in
        const auto ownersBody = [&](const std::size_t q, const Label k){
            const auto j = labels[q];
            if (j == 0 || j == OUTSIDE || j == k || tops[j] == NO_VOXEL) {
                return false;
            }
            const auto dq = std::sqrt(-level[q]), dj = std::sqrt(-level[tops[j]]);
            if (dq < ISLAND_BODY * dj) {
                return false;// a smaller part, hanging off the body
            }
            const auto neck = ISLAND_NECK * std::min(dq, dj);
            return joinedAbove(q, tops[j], neck * neck, level, labels, offsets, seen);
        };
        struct Climb {
            Label tree;
            std::size_t addedBefore;
            std::size_t deepestBefore;
        };
        std::vector<Climb> climbs;
        for (const auto & f : found) {
            const auto k = f.piece;
            if (gaveUp[k] != 0) {
                continue;
            }
            bool climbed = false;
            for (std::size_t s = 0; s < f.uphill.size() && s < ISLAND_STARTS && !climbed; ++s) {
                const auto climb = islandClimb(f, s, level, labels, offsets);
                const auto & path = climb.path;
                if (path.empty()) {
                    continue;
                }
                sure[k] = sure[k] != 0 || climb.sure;
                const bool intoAnother = std::any_of(std::begin(path), std::end(path), [&](const std::size_t v){
                    const auto o = owner.find(v);
                    return o != std::end(owner) && o->second != k;
                });
                if (intoAnother || taken.count(path.back()) != 0 || ownersBody(path.back(), k)) {
                    continue;
                }
                plateau(path.back(), level, labels, offsets, taken);
                climbs.push_back({k, added[k].size(), deepest[k]});
                for (const auto v : path) {
                    if (owner.emplace(v, k).second) {
                        added[k].push_back(v);
                    }
                }
                deepest[k] = path.back();// deeper than all of the piece, so than its seed
                climbed = true;
            }
            gaveUp[k] = climbed ? 0 : 1;
        }
        if (climbs.empty()) {
            break;
        }
        if (!refloodFromMarkers()) {
            return false;
        }
        auto next = findCandidates(level, labels, sizes, seedSizes, offsets);
        /* A tree that was no candidate and is now one: the climb that took its part goes back.
         * Checked again after each take-back, until none is left: two climbs can each have
         * overrun the same tree, and taking back only the one blamed first would leave the
         * other with its part — or with the whole object, once the first is gone. A climb
         * taken back is out of the running (gaveUp), so this ends. */
        while (true) {
            std::vector<Label> culprits, overrunBy;
            for (const auto & n : next) {
                if (candidate[n.piece] != 0) {
                    continue;
                }
                bool rises = false;
                for (std::size_t s = 0; s < n.uphill.size() && s < ISLAND_STARTS && !rises; ++s) {
                    rises = !islandClimb(n, s, level, labels, offsets).path.empty();
                }
                if (!rises) {
                    continue;
                }
                const auto culprit = labels[n.uphill.front()];
                if (anchoredBy[culprit] != 0) {
                    overrunBy.push_back(culprit);// an anchor did it, not a climb: the anchor goes
                    continue;
                }
                const bool climbedNow = std::any_of(std::begin(climbs), std::end(climbs), [&](const Climb & c){
                    return c.tree == culprit && gaveUp[c.tree] == 0;
                });
                for (const auto & c : climbs) {
                    if (gaveUp[c.tree] == 0 && (!climbedNow || c.tree == culprit)) {
                        culprits.push_back(c.tree);
                    }
                }
            }
            if (!overrunBy.empty()) {
                for (const auto k : overrunBy) {
                    if (anchoredBy[k] != 0) {
                        dropAnchor(k);
                        unanchorable[k] = 1;
                    }
                }
                if (!refloodFromMarkers()) {
                    return false;
                }
                next = findCandidates(level, labels, sizes, seedSizes, offsets);
                continue;
            }
            if (culprits.empty()) {
                // none overrun into a sliver: anchor the trees whose home a flood carried off
                const auto climbing = [&](const Label t){
                    return std::any_of(std::begin(climbs), std::end(climbs), [&](const Climb & c){ return c.tree == t && gaveUp[t] == 0; });
                };
                if (anchorHomes(climbing, &culprits) && culprits.empty()) {
                    if (!refloodFromMarkers()) {
                        return false;
                    }
                    next = findCandidates(level, labels, sizes, seedSizes, offsets);
                    continue;
                }
                if (culprits.empty()) {
                    break;
                }
            }
            for (const auto & c : climbs) {
                if (gaveUp[c.tree] == 0 && std::find(std::begin(culprits), std::end(culprits), c.tree) != std::end(culprits)) {
                    takeBack(c.tree, c.addedBefore, c.deepestBefore);
                    tookBackInRound = true;
                }
            }
            if (!refloodFromMarkers()) {
                return false;
            }
            next = findCandidates(level, labels, sizes, seedSizes, offsets);
        }
        found = std::move(next);
    }
    /* Undone: a climb that did not at least double its piece, which moved the cut for little,
     * one that rescued only another tree's home (below), and one whose cut is no neck (ISLAND_CUT). Measured on the flood, before the cut lines,
     * for each piece the moved one meets: the area between them against π·depth² at the deepest
     * of the moved piece's voxels on it, both in the finest axis's units. The area is the
     * geometric mean of the faces between the two and the moved piece's voxels on them: whatever
     * a cut's slant, the faces count it up to √3 times too big and the voxels up to √3 times too
     * small, and their geometric mean is within a sixth of it. */
    const auto finest = std::max(1e-12, std::min(spacing[0], std::min(spacing[1], spacing[2])));
    const double faceArea[3]{spacing[1] * spacing[2] / (finest * finest), spacing[0] * spacing[2] / (finest * finest),
                             spacing[0] * spacing[1] / (finest * finest)};
    const std::ptrdiff_t faceStep[3]{1, grid.nx, static_cast<std::ptrdiff_t>(grid.nx) * grid.ny};
    struct Cut {
        double faces{0}, voxels{0}, depth{0};// squared depth
    };
    std::map<std::pair<Label, Label>, Cut> cuts;// (moved piece, a piece it meets)
    for (std::size_t i = 0; i < labels.size(); ++i) {
        const auto k = labels[i];
        if (k == 0 || k == OUTSIDE || added[k].empty()) {
            continue;
        }
        std::array<std::pair<Label, double>, 6> met{};// the pieces this voxel meets, and its biggest face on each
        std::size_t metCount = 0;
        for (int a = 0; a < 3; ++a) {
            for (const auto step : {-faceStep[a], faceStep[a]}) {
                const auto j = labels[static_cast<std::size_t>(static_cast<std::ptrdiff_t>(i) + step)];
                if (j == 0 || j == OUTSIDE || j == k) {
                    continue;
                }
                auto & c = cuts[{k, j}];
                c.faces += faceArea[a];
                c.depth = std::max(c.depth, static_cast<double>(-level[i]));
                const auto m = std::find_if(std::begin(met), std::begin(met) + metCount, [j](const auto & e){ return e.first == j; });
                if (m == std::begin(met) + metCount) {
                    met[metCount++] = {j, faceArea[a]};
                } else {
                    m->second = std::max(m->second, faceArea[a]);
                }
            }
        }
        for (std::size_t m = 0; m < metCount; ++m) {
            cuts[{k, met[m].first}].voxels += met[m].second;
        }
    }
    std::vector<char> fissure(count + 1, 0);
    for (const auto & [pieces, c] : cuts) {
        if (std::sqrt(c.faces * c.voxels) > ISLAND_CUT * PI * c.depth) {
            fissure[pieces.first] = 1;
        }
    }
    /* and one that took another tree's home and, with that anchored back, is left a sliver
     * still: what it rescued was the other tree's */
    const auto stillSliver = [&](const std::size_t k){
        const bool tookHome = std::find(std::begin(anchoredBy), std::end(anchoredBy), static_cast<Label>(k)) != std::end(anchoredBy);
        return tookHome && sizes[k] <= std::max(ISLAND_SEED_FACTOR * seedSizes[k], ISLAND_MIN_VOXELS);
    };
    bool undone = false;
    for (std::size_t k = 1; k <= count; ++k) {
        if (!added[k].empty() && (sizes[k] < ISLAND_GROWTH * firstSizes[k] || fissure[k] != 0 || stillSliver(k))) {
            takeBack(static_cast<Label>(k), 0, originalDeepest[k]);
            undone = true;
        }
    }
    /* Anchors answer moves. With any move taken back, here or in a round, they all go, and the
     * homes are looked at again against the moves that are left. */
    bool anyAnchor = false;
    for (std::size_t k = 1; k <= count; ++k) {
        anyAnchor = anyAnchor || anchoredBy[k] != 0;
    }
    if (anyAnchor && (undone || tookBackInRound)) {
        for (std::size_t k = 1; k <= count; ++k) {
            if (anchoredBy[k] != 0) {
                dropAnchor(k);
            }
        }
        undone = true;
    }
    if (undone) {
        if (!refloodFromMarkers()) {
            return false;
        }
        /* Anchored again where a move that is left took a home; an anchor that leaves a tree
         * a sliver it was not goes again, as in the rounds. */
        while (true) {
            std::vector<char> was(count + 1, 0);
            for (const auto & f : findCandidates(level, labels, sizes, seedSizes, offsets)) {
                was[f.piece] = 1;
            }
            if (!anchorHomes([](Label){ return false; }, nullptr)) {
                break;
            }
            for (bool dropping = true; dropping;) {
                if (!refloodFromMarkers()) {
                    return false;
                }
                dropping = false;
                for (const auto & f : findCandidates(level, labels, sizes, seedSizes, offsets)) {
                    const auto by = labels[f.uphill.front()];
                    if (was[f.piece] == 0 && anchoredBy[by] != 0) {
                        dropAnchor(by);
                        unanchorable[by] = 1;
                        dropping = true;
                    }
                }
            }
        }
    }
    for (std::size_t k = 1; k <= count; ++k) {
        if (!added[k].empty()) {
            outcome.moved.push_back(static_cast<Label>(k));
        }
    }
    // the slivers left, where it is sure they are
    const auto node = static_cast<std::size_t>(2 * std::max(0, iterations) + 1);// a single node's seed is a cube this wide
    const auto tiny = std::max(ISLAND_MIN_VOXELS, ISLAND_SEED_FACTOR * node * node * node);
    for (const auto & f : findCandidates(level, labels, sizes, seedSizes, offsets)) {
        if (sure[f.piece] != 0 && added[f.piece].empty() && sizes[f.piece] <= tiny) {
            outcome.islands.push_back(f.piece);
        }
    }
    return true;
}

struct Params {
    int iterations{1};                  // seed dilation, as --marker-iters
    double spacing[3]{1, 1, 1};         // nanometres per voxel, x y z
    /* Where the offline script's box starts, in grid coordinates (it may lie outside the
     * grid). The skeleton lines are drawn relative to it; see treeVoxels(). */
    Voxel lineOrigin{0, 0, 0};
    // extend the seed of a piece that comes out as an island, and flood again: see reseedIslands()
    bool rejectIslands{true};
};

struct Result {
    /* Per voxel: 0 where nothing changes (outside the object, or a part of it no seed
     * reached — such a part keeps its id, as offline), k for tree k − 1's piece, CUT where
     * the cut took the voxel. */
    std::vector<Label> labels;
    std::vector<std::size_t> sizes;     // per piece, index = label, after the cut
    std::size_t cut{0};
    std::size_t unreached{0};
    std::size_t objectVoxels{0};
    /* Pieces (by label) whose seeds were extended uphill because they came out as slivers,
     * and the slivers left, with no other neck to cut at: see reseedIslands(). */
    std::vector<Label> moved;
    std::vector<Label> islands;
    bool cancelled{false};
};

/* Takes the grid by value and lets go of its state as soon as the labels hold it, so the
 * peak is the labels, the depth and the flood's heap: 6 bytes a voxel and the heap, where
 * keeping the state too would make it 7. A caller with no further use for the grid moves it
 * in. An object with a sliver to check adds a byte a voxel for reseedIslands(), and floods
 * again, a few times at most. */
inline Result split(Grid grid, const std::vector<Tree> & trees, const Params & params, const std::atomic<bool> * cancel = nullptr) {
    Result result;
    auto & labels = result.labels;
    labels.resize(grid.voxels());
    for (std::size_t i = 0; i < grid.voxels(); ++i) {
        const auto s = grid.state[i];
        labels[i] = s == Object ? 0 : s == Background ? BACKGROUND : OUTSIDE;
        result.objectVoxels += s == Object;
    }
    std::vector<std::uint8_t>{}.swap(grid.state);
    const auto isObject = [&](const std::size_t i){ return labels[i] < BACKGROUND; };
    SeedMap seeds;// kept only to flood again from, should there be an island
    if (params.rejectIslands) {
        drawSeeds(grid, isObject, trees, params.iterations, params.lineOrigin, seeds);
        for (const auto & [i, k] : seeds) {
            labels[i] = k;
        }
    } else {
        drawSeeds(grid, isObject, trees, params.iterations, params.lineOrigin, labels);
    }
    const auto count = std::min(trees.size(), MAX_TREES);
    std::vector<std::size_t> sizes(count + 1, 0);
    {
        auto level = squaredDepth(grid, labels, params.spacing);
        for (auto & v : level) {
            v = -v;
        }
        if (!flood(grid, level, labels, cancel)) {
            result.cancelled = true;
            return result;
        }
        for (const auto label : labels) {
            if (label != 0 && label != OUTSIDE) {
                ++sizes[label];
            }
        }
        if (params.rejectIslands) {
            IslandOutcome outcome;
            if (!reseedIslands(grid, level, labels, seeds, params.iterations, params.spacing, sizes, outcome, cancel)) {
                result.cancelled = true;
                return result;
            }
            result.moved = std::move(outcome.moved);
            result.islands = std::move(outcome.islands);
        }
    }
    // a climb only adds markers inside pieces, so the parts no seed reaches are the same
    for (const auto label : labels) {
        result.unreached += label == 0;
    }
    const auto cut = oneSidedLines(grid, labels, sizes);
    for (auto & label : labels) {
        label = label == OUTSIDE ? 0 : label;
    }
    for (const auto i : cut) {
        --sizes[labels[i]];
        labels[i] = CUT;
    }
    result.cut = cut.size();
    result.sizes = std::move(sizes);
    return result;
}

/* The grid at half resolution, as the offline script bins an object too big to split at
 * full size: a voxel is Object where any of its eight is, Void where all eight are, and
 * Background otherwise. Voxel (x, y, z) of the result covers (2x .. 2x+1, …) of `full`. */
inline Grid bin2(const Grid & full) {
    Grid half((full.nx + 1) / 2, (full.ny + 1) / 2, (full.nz + 1) / 2, Void);
    for (int z = 0; z < full.nz; ++z)
    for (int y = 0; y < full.ny; ++y)
    for (int x = 0; x < full.nx; ++x) {
        const auto s = full.state[full.at(x, y, z)];
        auto & h = half.state[half.at(x / 2, y / 2, z / 2)];
        if (s == Object) {
            h = Object;
        } else if (s == Background && h == Void) {
            h = Background;
        }
    }
    return half;
}

}// namespace skelws
