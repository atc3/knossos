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
 * Deliberately free of Qt and of any KNOSSOS type, like morphology.h and
 * distancetransform.h: segmentation/skeletonwatershedrun.cpp decides what to split and
 * reads and writes the volume. */

#include "segmentation/distancetransform.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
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
 * to its box. */
template <typename IsObject>
void drawSeeds(const Grid & grid, const IsObject & isObject, const std::vector<Tree> & trees, const int iterations, const Voxel & origin, std::vector<Label> & markers) {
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

struct Params {
    int iterations{1};                  // seed dilation, as --marker-iters
    double spacing[3]{1, 1, 1};         // nanometres per voxel, x y z
    /* Where the offline script's box starts, in grid coordinates (it may lie outside the
     * grid). The skeleton lines are drawn relative to it; see treeVoxels(). */
    Voxel lineOrigin{0, 0, 0};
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
    bool cancelled{false};
};

/* Takes the grid by value and lets go of its state as soon as the labels hold it, so the
 * peak is the labels, the depth and the flood's heap: 6 bytes a voxel and the heap, where
 * keeping the state too would make it 7. A caller with no further use for the grid moves it
 * in. */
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
    drawSeeds(grid, [&](const std::size_t i){ return labels[i] < BACKGROUND; }, trees, params.iterations, params.lineOrigin, labels);
    {
        auto level = squaredDepth(grid, labels, params.spacing);
        for (auto & v : level) {
            v = -v;
        }
        if (!flood(grid, level, labels, cancel)) {
            result.cancelled = true;
            return result;
        }
    }
    const auto count = std::min(trees.size(), MAX_TREES);
    std::vector<std::size_t> sizes(count + 1, 0);
    for (const auto label : labels) {
        if (label == 0) {
            ++result.unreached;
        } else if (label != OUTSIDE) {
            ++sizes[label];
        }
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
