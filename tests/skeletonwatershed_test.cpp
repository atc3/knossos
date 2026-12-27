// Standalone test for segmentation/skeletonwatershed.h and squaredEdt3d() in
// segmentation/distancetransform.h. See tests/README.md.
//
//   c++ -std=c++17 -O2 -I .. -o /tmp/skelws_test skeletonwatershed_test.cpp && /tmp/skelws_test [fixtures dir]
//
// With a fixtures directory (written by the generator described in tests/README.md) it also
// checks every case voxel for voxel against the Python function the header ports.

#include "segmentation/skeletonwatershed.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <random>
#include <string>
#include <vector>

namespace {

int failures = 0;

void check(const bool ok, const std::string & what) {
    if (!ok) {
        ++failures;
        std::printf("FAIL: %s\n", what.c_str());
    }
}

// ---- the 3D distance transform against brute force ----

void edtAgainstBruteForce() {
    std::mt19937 rng(7);
    for (int trial = 0; trial < 60; ++trial) {
        const int nx = 3 + rng() % 9, ny = 3 + rng() % 9, nz = 3 + rng() % 9;
        const double spacing[3][3]{{1, 1, 1}, {1, 1, 3}, {2, 1, 1.5}};
        const auto & s = spacing[trial % 3];
        std::vector<std::uint8_t> site(static_cast<std::size_t>(nx) * ny * nz);
        const int density = 2 + rng() % 30;
        bool any = false;
        for (auto & v : site) {
            v = static_cast<int>(rng() % 100) < density ? 1 : 0;
            any = any || v != 0;
        }
        std::vector<float> f(site.size());
        for (std::size_t i = 0; i < site.size(); ++i) {
            f[i] = site[i] != 0 ? 0.f : std::numeric_limits<float>::infinity();
        }
        distance_transform::squaredEdt3d(f, nx, ny, nz, s[0] * s[0], s[1] * s[1], s[2] * s[2]);
        for (int z = 0; z < nz; ++z)
        for (int y = 0; y < ny; ++y)
        for (int x = 0; x < nx; ++x) {
            double best = std::numeric_limits<double>::infinity();
            for (int zz = 0; zz < nz; ++zz)
            for (int yy = 0; yy < ny; ++yy)
            for (int xx = 0; xx < nx; ++xx) {
                if (site[(static_cast<std::size_t>(zz) * ny + yy) * nx + xx] != 0) {
                    const double dx = (x - xx) * s[0], dy = (y - yy) * s[1], dz = (z - zz) * s[2];
                    best = std::min(best, dx * dx + dy * dy + dz * dz);
                }
            }
            const auto got = f[(static_cast<std::size_t>(z) * ny + y) * nx + x];
            const bool ok = !any ? std::isinf(got) : std::abs(got - best) <= 1e-4 * std::max(1.0, best);
            if (!ok) {
                check(false, "edt trial " + std::to_string(trial) + " at " + std::to_string(x) + "," + std::to_string(y) + ","
                      + std::to_string(z) + ": " + std::to_string(got) + " vs " + std::to_string(best));
                return;
            }
            if (s[0] == 1 && s[1] == 1 && s[2] == 1 && any) {
                check(got == static_cast<float>(best), "isotropic values are exact integers");
            }
        }
    }
}

// ---- invariants on random objects ----

skelws::Grid randomObject(std::mt19937 & rng, std::vector<skelws::Tree> & trees) {
    const int nx = 12 + rng() % 20, ny = 12 + rng() % 20, nz = 12 + rng() % 20;
    skelws::Grid g(nx, ny, nz, skelws::Background);
    for (int z = 0; z < nz; ++z)
    for (int y = 0; y < ny; ++y)
    for (int x = 0; x < nx; ++x) {
        if (x == 0 || y == 0 || z == 0 || x == nx - 1 || y == ny - 1 || z == nz - 1) {
            g.state[g.at(x, y, z)] = skelws::Void;
        }
    }
    const int balls = 2 + rng() % 5;
    std::vector<skelws::Voxel> centres;
    for (int b = 0; b < balls; ++b) {
        const skelws::Voxel c{static_cast<int>(2 + rng() % (nx - 4)), static_cast<int>(2 + rng() % (ny - 4)), static_cast<int>(2 + rng() % (nz - 4))};
        const int r = 1 + rng() % 5;
        for (int z = 1; z < nz - 1; ++z)
        for (int y = 1; y < ny - 1; ++y)
        for (int x = 1; x < nx - 1; ++x) {
            const int dx = x - c[0], dy = y - c[1], dz = z - c[2];
            if (dx * dx + dy * dy + dz * dz <= r * r) {
                g.state[g.at(x, y, z)] = skelws::Object;
            }
        }
        centres.push_back(c);
    }
    trees.clear();
    for (const auto & c : centres) {
        if (rng() % 3 == 0) {
            continue;
        }
        skelws::Tree t;
        t.nodes.push_back(c);
        t.targets.emplace_back();
        if (rng() % 2 == 0) {
            const skelws::Voxel d{std::max(1, std::min(nx - 2, c[0] + static_cast<int>(rng() % 7) - 3)),
                                  std::max(1, std::min(ny - 2, c[1] + static_cast<int>(rng() % 7) - 3)),
                                  std::max(1, std::min(nz - 2, c[2] + static_cast<int>(rng() % 7) - 3))};
            t.nodes.push_back(d);
            t.targets.emplace_back();
            t.targets[0].push_back(1);
        }
        trees.push_back(t);
    }
    return g;
}

// What every split must hold, whatever the object and seeds. `markers` as skelws::seeds() draws them.
void checkSplit(const skelws::Grid & g, const std::vector<skelws::Label> & markers, const skelws::Result & r, const std::string & name) {
    {
        // labels only on the object
        bool onObject = true;
        for (std::size_t i = 0; i < g.voxels(); ++i) {
            onObject = onObject && (r.labels[i] == 0 || g.state[i] == skelws::Object);
        }
        check(onObject, name + ": labels only on the object");
        // no two pieces share a face
        bool apart = true;
        for (int z = 0; z < g.nz; ++z)
        for (int y = 0; y < g.ny; ++y)
        for (int x = 0; x + 1 < g.nx; ++x) {
            const auto check2 = [&](const std::size_t a, const std::size_t b){
                const auto la = r.labels[a], lb = r.labels[b];
                if (la != 0 && lb != 0 && la != skelws::CUT && lb != skelws::CUT && la != lb) {
                    apart = false;
                }
            };
            check2(g.at(x, y, z), g.at(x + 1, y, z));
            if (y + 1 < g.ny) check2(g.at(x, y, z), g.at(x, y + 1, z));
            if (z + 1 < g.nz) check2(g.at(x, y, z), g.at(x, y, z + 1));
        }
        check(apart, name + ": no two pieces share a face");
        // a voxel is unreached exactly when its 26-connected part of the object holds no seed
        std::vector<int> comp(g.voxels(), 0);
        int comps = 0;
        std::vector<char> seeded(1, 0);
        for (std::size_t s = 0; s < g.voxels(); ++s) {
            if (g.state[s] != skelws::Object || comp[s] != 0) {
                continue;
            }
            ++comps;
            seeded.push_back(0);
            std::vector<std::size_t> stack{s};
            comp[s] = comps;
            while (!stack.empty()) {
                const auto i = stack.back();
                stack.pop_back();
                seeded[comps] = seeded[comps] || markers[i] != 0;
                const int x = static_cast<int>(i % g.nx), y = static_cast<int>((i / g.nx) % g.ny), z = static_cast<int>(i / (static_cast<std::size_t>(g.nx) * g.ny));
                for (int dz = -1; dz <= 1; ++dz)
                for (int dy = -1; dy <= 1; ++dy)
                for (int dx = -1; dx <= 1; ++dx) {
                    if (!g.inside(x + dx, y + dy, z + dz)) continue;
                    const auto n = g.at(x + dx, y + dy, z + dz);
                    if (g.state[n] == skelws::Object && comp[n] == 0) {
                        comp[n] = comps;
                        stack.push_back(n);
                    }
                }
            }
        }
        bool unreachedRight = true;
        std::size_t unreached = 0;
        for (std::size_t i = 0; i < g.voxels(); ++i) {
            if (g.state[i] == skelws::Object) {
                const bool isUnreached = r.labels[i] == 0;
                unreached += isUnreached ? 1 : 0;
                unreachedRight = unreachedRight && (isUnreached == !seeded[comp[i]]);
            }
        }
        check(unreachedRight && unreached == r.unreached, name + ": unreached parts are exactly the unseeded components");
        // sizes add up
        std::size_t total = r.cut + r.unreached;
        for (std::size_t k = 1; k < r.sizes.size(); ++k) {
            total += r.sizes[k];
        }
        check(total == r.objectVoxels, name + ": pieces + cut + unreached = object");
    }
}

void invariants() {
    std::mt19937 rng(11);
    std::size_t islandsSeen = 0;
    for (int trial = 0; trial < 300; ++trial) {
        std::vector<skelws::Tree> trees;
        const auto g = randomObject(rng, trees);
        skelws::Params p;
        p.iterations = static_cast<int>(rng() % 3);
        const auto markers = skelws::seeds(g, trees, p.iterations);
        const auto r = skelws::split(g, trees, p);
        const auto name = "trial " + std::to_string(trial);
        checkSplit(g, markers, r, name);
        // no seed moved: exactly the offline result
        auto offline = p;
        offline.rejectIslands = false;
        const auto o = skelws::split(g, trees, offline);
        check(!r.moved.empty() || r.labels == o.labels, name + ": no island, so the offline result");
        check(o.moved.empty() && o.islands.empty(), name + ": rejectIslands off reports nothing");
        islandsSeen += r.moved.size() + r.islands.size();
    }
    std::printf("  invariants: %zu island(s) among 300 random objects\n", islandsSeen);
}

// ---- islands: a seed on the slope of its part ----

struct Ball {
    int c[3];
    int r;
    bool has(const int x, const int y, const int z) const {
        const int dx = x - c[0], dy = y - c[1], dz = z - c[2];
        return dx * dx + dy * dy + dz * dz <= r * r;
    }
};

struct Rod {// a cylinder along x, from x0 to x1, through (y, z)
    int x0, x1, y, z;
    double r;
    bool has(const int x, const int yy, const int zz) const {
        const double dy = yy - y, dz = zz - z;
        return x >= x0 && x <= x1 && dy * dy + dz * dz <= r * r;
    }
};

skelws::Grid shape(const int nx, const int ny, const int nz, const std::vector<Ball> & balls, const std::vector<Rod> & rods) {
    skelws::Grid g(nx, ny, nz, skelws::Void);
    for (int z = 1; z < nz - 1; ++z)
    for (int y = 1; y < ny - 1; ++y)
    for (int x = 1; x < nx - 1; ++x) {
        bool in = false;
        for (const auto & b : balls) in = in || b.has(x, y, z);
        for (const auto & r : rods) in = in || r.has(x, y, z);
        g.state[g.at(x, y, z)] = in ? skelws::Object : skelws::Background;
    }
    return g;
}

skelws::Tree nodeAt(const skelws::Voxel & v) {
    skelws::Tree t;
    t.nodes = {v};
    t.targets = {{}};
    return t;
}

skelws::Tree lineFrom(const skelws::Voxel & a, const skelws::Voxel & b) {
    skelws::Tree t;
    t.nodes = {a, b};
    t.targets = {{1}, {}};
    return t;
}

struct Splits {
    skelws::Result island, offline;
};

Splits splitBoth(const skelws::Grid & g, const std::vector<skelws::Tree> & trees, const std::string & name) {
    skelws::Params p;
    Splits out{skelws::split(g, trees, p), {}};
    p.rejectIslands = false;
    out.offline = skelws::split(g, trees, p);
    checkSplit(g, skelws::seeds(g, trees, 1), out.island, name);
    return out;
}

bool sameLabels(const std::vector<skelws::Label> & a, const std::vector<skelws::Label> & b) {
    return a == b;
}

void islands() {
    /* Two cells joined by a neck along x: the big one (radius 14) has tree 1 at its middle,
     * the small one (radius 9) tree 2 wherever the case puts it. Offline, a tree 2 near the
     * small cell's surface keeps only a sliver round its seed. */
    const Ball big{{17, 18, 18}, 14}, small{{49, 18, 18}, 9};
    struct Case {
        const char * name;
        int at[3];
        double neck;
    };
    const Case slivers[] = {
        {"far side, one voxel deep", {58, 18, 18}, 3},
        {"top, one voxel deep", {49, 26, 18}, 3},
        {"corner, one voxel deep", {54, 23, 22}, 3},
        {"far side, two deep, wide neck", {56, 18, 18}, 5},
    };
    for (const auto & c : slivers) {
        const auto g = shape(68, 36, 36, {big, small}, {{big.c[0], small.c[0], 18, 18, c.neck}});
        const std::vector<skelws::Tree> trees{nodeAt({17, 18, 18}), nodeAt({c.at[0], c.at[1], c.at[2]})};
        const auto name = std::string("island: ") + c.name;
        const auto s = splitBoth(g, trees, name);
        std::size_t smallVoxels = 0, wrongSide = 0;
        for (int z = 0; z < g.nz; ++z)
        for (int y = 0; y < g.ny; ++y)
        for (int x = 0; x < g.nx; ++x) {
            smallVoxels += small.has(x, y, z);
            const auto l = s.island.labels[g.at(x, y, z)];
            wrongSide += (l == 2 && big.has(x, y, z)) || (l == 1 && small.has(x, y, z) && x > small.c[0] - small.r + 2);
        }
        check(s.offline.sizes[2] * 10 < smallVoxels, name + ": a sliver offline (" + std::to_string(s.offline.sizes[2]) + " voxels)");
        check(s.island.moved == std::vector<skelws::Label>{2} && s.island.islands.empty(), name + ": tree 2's seed moved, nothing left over");
        check(s.island.sizes[2] * 10 >= smallVoxels * 9, name + ": tree 2 gets the small cell (" + std::to_string(s.island.sizes[2]) + " of "
              + std::to_string(smallVoxels) + ")");
        check(wrongSide == 0, name + ": the cut is at the neck (" + std::to_string(wrongSide) + " voxels on the wrong side)");
    }
    {
        // in the middle of its cell, a seed is no island: offline, untouched
        const auto g = shape(68, 36, 36, {big, small}, {{big.c[0], small.c[0], 18, 18, 3}});
        const auto s = splitBoth(g, {nodeAt({17, 18, 18}), nodeAt({49, 18, 18})}, "island: centred seed");
        check(sameLabels(s.island.labels, s.offline.labels) && s.island.moved.empty() && s.island.islands.empty(), "island: a centred seed is left alone");
    }
    {
        // one ball, no neck: nowhere for the cut to move to, so it stays, reported
        const auto g = shape(40, 40, 40, {{{20, 20, 20}, 14}}, {});
        const auto s = splitBoth(g, {nodeAt({20, 20, 20}), nodeAt({33, 20, 20})}, "island: no neck");
        check(sameLabels(s.island.labels, s.offline.labels), "island: no neck, so the offline cut");
        check(s.island.moved.empty() && s.island.islands == std::vector<skelws::Label>{2}, "island: no neck, reported as an island");
    }
    {
        // two slivers in the same cell: the first climbs to its top, the second may not take it from the first
        const auto g = shape(68, 36, 36, {big, small}, {{big.c[0], small.c[0], 18, 18, 3}});
        const auto s = splitBoth(g, {nodeAt({17, 18, 18}), nodeAt({58, 18, 18}), nodeAt({49, 26, 18})}, "island: two in one cell");
        check(s.island.moved == std::vector<skelws::Label>{2} && s.island.islands == std::vector<skelws::Label>{3},
              "island: two in one cell, one moves and one is reported");
    }
    {
        // three cells, the sliver in the middle one: it moves, and the third cell's piece is its own cell again
        const Ball third{{75, 18, 18}, 8};
        const auto g = shape(90, 36, 36, {big, small, third}, {{17, 75, 18, 18, 3}});
        const auto s = splitBoth(g, {nodeAt({17, 18, 18}), nodeAt({49, 26, 18}), nodeAt({75, 18, 18})}, "island: three cells");
        check(s.island.moved == std::vector<skelws::Label>{2} && s.island.islands.empty(), "island: three cells, the middle seed moves");
        check(s.island.sizes[2] > 10 * s.offline.sizes[2], "island: three cells, the middle tree gets its cell");
    }
    {
        /* A tree drawn along a thin tube between two balls, each with its tree: its piece is
         * small, and next to deeper voxels of the balls' pieces, but it is the narrow place the
         * cut is for. Its climb into a ball ends on that ball's tree's top. */
        const Ball a{{12, 12, 12}, 8}, b{{56, 12, 12}, 8};
        const auto g = shape(70, 24, 24, {a, b}, {{12, 56, 12, 12, 2}});
        const auto s = splitBoth(g, {nodeAt({12, 12, 12}), lineFrom({26, 12, 12}, {42, 12, 12}), nodeAt({56, 12, 12})}, "island: tube");
        check(sameLabels(s.island.labels, s.offline.labels) && s.island.moved.empty() && s.island.islands.empty(), "island: a tree along a tube is no island");
    }
    {
        /* One irregular body with two tops, two overlapping balls, and a seed at the far edge of
         * the second: the climb ends on the body's second top, which only a shallow dip parts
         * from the first. Taking it would cut the body in half along that dip, which is no
         * neck: refused, and the sliver reported. */
        const Ball a{{16, 20, 20}, 12}, b{{24, 20, 20}, 12};
        const auto g = shape(48, 40, 40, {a, b}, {});
        const auto s = splitBoth(g, {nodeAt({16, 20, 20}), nodeAt({35, 20, 20})}, "island: second top of one body");
        check(sameLabels(s.island.labels, s.offline.labels) && s.island.moved.empty(), "island: a second top of the same body is not taken");
        check(s.island.islands == std::vector<skelws::Label>{2}, "island: a second top of the same body, so the sliver is reported");
    }
    {
        /* A bump with no neck of its own, on the far side of a body made of two long rods fused
         * side by side. The rods' waist is shallower than ISLAND_NECK of their depth, so the far
         * rod is no second top of the same body, and the climb from the bump's edge ends on its
         * ridge. Kept, it would cut the body in half lengthwise along the whole waist, a fissure many
         * times the cross-section at its deepest voxel (ISLAND_CUT): undone, and the sliver
         * reported. */
        const Rod a{4, 104, 16, 16, 8}, b{4, 104, 28, 16, 8};
        const Ball mole{{54, 33, 16}, 6};
        const auto g = shape(109, 44, 33, {mole}, {a, b});
        const auto s = splitBoth(g, {nodeAt({54, 16, 16}), nodeAt({54, 39, 16})}, "island: bump on a two-rod body");
        check(sameLabels(s.island.labels, s.offline.labels) && s.island.moved.empty(), "island: a climb that would cut a body lengthwise is undone");
        check(s.island.islands == std::vector<skelws::Label>{2}, "island: a climb that would cut a body lengthwise, so the sliver is reported");
    }
    {
        // the same two balls apart, joined by a thin neck: two cells, so the seed moves
        const Ball a{{15, 16, 16}, 12}, b{{47, 16, 16}, 12};
        const auto g = shape(62, 32, 32, {a, b}, {{15, 47, 16, 16, 3}});
        const auto s = splitBoth(g, {nodeAt({15, 16, 16}), nodeAt({59, 16, 16})}, "island: two equal cells");
        check(s.island.moved == std::vector<skelws::Label>{2} && s.island.sizes[2] * 3 > s.island.sizes[1], "island: two equal cells, the seed moves");
    }
    {
        // a seed on the top of a small bump of its own is not on a slope
        const auto g = shape(50, 40, 40, {{{20, 20, 20}, 14}, {{36, 20, 20}, 4}}, {});
        const auto s = splitBoth(g, {nodeAt({20, 20, 20}), nodeAt({37, 20, 20})}, "island: bump");
        check(sameLabels(s.island.labels, s.offline.labels) && s.island.moved.empty() && s.island.islands.empty(), "island: a seed on its own bump is left alone");
    }
    {
        // binned, as a large object is split: the same sliver, at half resolution
        const auto g = shape(68, 36, 36, {big, small}, {{big.c[0], small.c[0], 18, 18, 3}});
        const auto half = skelws::bin2(g);
        const std::vector<skelws::Tree> trees{nodeAt({17 / 2, 18 / 2, 18 / 2}), nodeAt({58 / 2, 18 / 2, 18 / 2})};
        const auto s = splitBoth(half, trees, "island: binned");
        check(s.island.moved == std::vector<skelws::Label>{2} && s.island.sizes[2] > 10 * s.offline.sizes[2], "island: binned, the seed moves too");
    }
    {
        /* Two climbs in one round that both overrun a third tree. Taking back only the climb
         * blamed first used to leave the other one with the third tree's part: here tree 2,
         * drawn near the surface of ball 2, ended up with the middle of all four balls, and
         * tree 1, drawn in ball 0, was reported as a sliver of 31 voxels. Each take-back is
         * now checked again until no tree is left overrun. Four balls in a row joined by
         * slanted rods, three single-node trees, default parameters. */
        const int nx = 69, ny = 32, nz = 25;
        const Ball balls[]{{{8, 14, 12}, 5}, {{20, 18, 12}, 8}, {{33, 16, 14}, 9}, {{51, 17, 10}, 10}};
        const double rod[]{3.7, 4.0, 4.3};
        skelws::Grid g(nx, ny, nz, skelws::Void);
        for (int z = 1; z < nz - 1; ++z)
        for (int y = 1; y < ny - 1; ++y)
        for (int x = 1; x < nx - 1; ++x) {
            bool in = std::any_of(std::begin(balls), std::end(balls), [&](const Ball & b){ return b.has(x, y, z); });
            for (int b = 0; b < 3 && !in; ++b) {
                const auto & p = balls[b];
                const auto & q = balls[b + 1];
                if (x >= p.c[0] && x <= q.c[0]) {
                    const double t = static_cast<double>(x - p.c[0]) / (q.c[0] - p.c[0]);
                    const double cy = p.c[1] + t * (q.c[1] - p.c[1]), cz = p.c[2] + t * (q.c[2] - p.c[2]);
                    in = (y - cy) * (y - cy) + (z - cz) * (z - cz) <= rod[b] * rod[b];
                }
            }
            g.state[g.at(x, y, z)] = in ? skelws::Object : skelws::Background;
        }
        const std::vector<skelws::Tree> trees{nodeAt({9, 14, 8}), nodeAt({46, 9, 13}), nodeAt({26, 12, 18})};
        const auto s = splitBoth(g, trees, "island: two climbs overrun one tree");
        bool ownBall = true;
        for (const auto & b : balls) {
            ownBall = ownBall && s.island.labels[g.at(b.c[0], b.c[1], b.c[2])] == s.offline.labels[g.at(b.c[0], b.c[1], b.c[2])];
        }
        check(s.island.sizes[1] * 10 >= s.offline.sizes[1] * 9, "island: two climbs overrun one tree, which keeps its part ("
              + std::to_string(s.island.sizes[1]) + " of " + std::to_string(s.offline.sizes[1]) + " voxels)");
        check(ownBall, "island: two climbs overrun one tree, so no ball's middle changes hands");
        check(std::find(std::begin(s.island.islands), std::end(s.island.islands), 1) == std::end(s.island.islands),
              "island: two climbs overrun one tree, which is not reported as a sliver");
    }
    {
        /* A line seed at Seed dilation 0 on the flank of ball 0, shallower than the neck to
         * ball 1. Tree 2, a single node near ball 1's surface, is a sliver and climbs to ball
         * 1's top; the flood from there crossed the neck before the line's own shallow seed got
         * going and took all of ball 0, leaving the line's tree 107 voxels — just over a sliver,
         * so nothing said so. The line's tree is now anchored at the top its seed climbs to, and
         * keeps ball 0, while tree 2 keeps ball 1. Spacing 9 × 9 × 25, as the datasets. */
        const int nx = 58, ny = 32, nz = 27;
        const Ball balls[]{{{14, 17, 13}, 11}, {{32, 15, 15}, 10}, {{45, 14, 15}, 4}};
        const double rod[]{3.2, 3.5};
        skelws::Grid g(nx, ny, nz, skelws::Void);
        for (int z = 1; z < nz - 1; ++z)
        for (int y = 1; y < ny - 1; ++y)
        for (int x = 1; x < nx - 1; ++x) {
            bool in = std::any_of(std::begin(balls), std::end(balls), [&](const Ball & b){ return b.has(x, y, z); });
            for (int b = 0; b < 2 && !in; ++b) {
                const auto & p = balls[b];
                const auto & q = balls[b + 1];
                if (x >= p.c[0] && x <= q.c[0]) {
                    const double t = static_cast<double>(x - p.c[0]) / (q.c[0] - p.c[0]);
                    const double cy = p.c[1] + t * (q.c[1] - p.c[1]), cz = p.c[2] + t * (q.c[2] - p.c[2]);
                    in = (y - cy) * (y - cy) + (z - cz) * (z - cz) <= rod[b] * rod[b];
                }
            }
            g.state[g.at(x, y, z)] = in ? skelws::Object : skelws::Background;
        }
        const std::vector<skelws::Tree> trees{nodeAt({44, 13, 12}), nodeAt({35, 21, 14}), nodeAt({27, 21, 16}), nodeAt({13, 9, 8}),
                                              lineFrom({12, 11, 10}, {26, 8, 17})};
        skelws::Params p;
        p.iterations = 0;
        p.spacing[0] = 9;
        p.spacing[1] = 9;
        p.spacing[2] = 25;
        const auto island = skelws::split(g, trees, p);
        const std::string name = "island: a line seed's home";
        checkSplit(g, skelws::seeds(g, trees, 0), island, name);
        std::size_t ball0 = 0, kept = 0;
        for (int z = 0; z < nz; ++z)
        for (int y = 0; y < ny; ++y)
        for (int x = 0; x < nx; ++x) {
            if (balls[0].has(x, y, z) && g.state[g.at(x, y, z)] == skelws::Object) {
                ++ball0;
                kept += island.labels[g.at(x, y, z)] == 5;
            }
        }
        check(kept * 10 >= ball0 * 9, name + ": the line's tree keeps ball 0 (" + std::to_string(kept) + " of " + std::to_string(ball0) + " voxels)");
        check(std::find(std::begin(island.moved), std::end(island.moved), 2) != std::end(island.moved)
              && island.labels[g.at(32, 15, 15)] == 2, name + ": tree 2's seed still moves, and it keeps ball 1's middle");
    }
    {
        /* Random two-cell objects with tree 2, and sometimes a tree 3, anywhere in the small
         * cell: whatever happens, a split's invariants hold, a split with no seed moved is the
         * offline one, and a moved tree's piece is bigger than it was. */
        std::mt19937 rng(23);
        std::size_t moved = 0, left = 0;
        for (int trial = 0; trial < 120; ++trial) {
            const int r1 = 8 + static_cast<int>(rng() % 7), r2 = 4 + static_cast<int>(rng() % 6);
            const double neck = 1.5 + (rng() % 30) / 10.0;
            const Ball b1{{r1 + 3, r1 + 3, r1 + 3}, r1};
            const Ball b2{{2 * r1 + 6 + r2, r1 + 3 + static_cast<int>(rng() % 5) - 2, r1 + 3}, r2};
            const auto g = shape(2 * r1 + 2 * r2 + 12, 2 * r1 + 6, 2 * r1 + 6, {b1, b2}, {{b1.c[0], b2.c[0], b1.c[1], b1.c[2], neck}});
            std::vector<skelws::Tree> trees{nodeAt({b1.c[0], b1.c[1], b1.c[2]})};
            const int extra = 1 + static_cast<int>(rng() % 2);
            for (int t = 0; t < extra; ++t) {
                skelws::Voxel v;
                do {
                    v = {b2.c[0] + static_cast<int>(rng() % (2 * r2 + 1)) - r2, b2.c[1] + static_cast<int>(rng() % (2 * r2 + 1)) - r2,
                         b2.c[2] + static_cast<int>(rng() % (2 * r2 + 1)) - r2};
                } while (!b2.has(v[0], v[1], v[2]) || !g.inside(v[0], v[1], v[2]));
                trees.push_back(nodeAt(v));
            }
            const auto name = "island trial " + std::to_string(trial);
            const auto s = splitBoth(g, trees, name);
            check(!s.island.moved.empty() || sameLabels(s.island.labels, s.offline.labels), name + ": no seed moved, so the offline result");
            for (const auto k : s.island.moved) {
                check(s.island.sizes[k] > s.offline.sizes[k], name + ": a moved tree's piece is bigger");
            }
            moved += s.island.moved.size();
            left += s.island.islands.size();
        }
        std::printf("  islands: %zu seed(s) moved and %zu island(s) left among 120 random two-cell objects\n", moved, left);
        check(moved != 0, "island trials: some seeds move");
    }
}

// ---- lines are drawn where the offline script draws them ----

/* line_nd rounds half to even, so a line that passes exactly between two voxels lands on
 * one or the other depending on where it is drawn. The offline script draws node − box
 * start; treeVoxels(tree, origin) must equal drawing the tree moved to that frame. */
void lineFrame() {
    // a line with such ties, from a real object: moved one voxel, it picks other voxels
    std::vector<skelws::Voxel> a, b;
    skelws::lineNd({78, 81, 67}, {60, 84, 82}, a);
    skelws::lineNd({79, 82, 68}, {61, 85, 83}, b);
    bool moved = a.size() == b.size();
    bool same = moved;
    for (std::size_t i = 0; moved && i < a.size(); ++i) {
        same = same && b[i] == skelws::Voxel{a[i][0] + 1, a[i][1] + 1, a[i][2] + 1};
    }
    check(moved && !same, "a line with ties is not the same line moved");

    std::mt19937 rng(7);
    std::uniform_int_distribution<int> coord(0, 60), off(-3, 40), count(1, 4);
    int failed = 0;
    for (int trial = 0; trial < 500; ++trial) {
        skelws::Tree tree;
        const int nodes = count(rng);
        for (int i = 0; i < nodes; ++i) {
            tree.nodes.push_back({coord(rng), coord(rng), coord(rng)});
            tree.targets.push_back(i + 1 < nodes ? std::vector<int>{i + 1} : std::vector<int>{});
        }
        const skelws::Voxel o{off(rng), off(rng), off(rng)};
        auto moved = tree;
        for (auto & v : moved.nodes) {
            v = {v[0] + o[0], v[1] + o[1], v[2] + o[2]};
        }
        auto want = skelws::treeVoxels(tree);
        for (auto & v : want) {
            v = {v[0] + o[0], v[1] + o[1], v[2] + o[2]};
        }
        failed += skelws::treeVoxels(moved, o) != want;
    }
    check(failed == 0, "treeVoxels(tree moved by o, o) is the tree's own line moved by o (" + std::to_string(failed) + " of 500 differ)");
}

void binning() {
    // a grid made of 2x2x2 blocks bins to the block grid exactly
    std::mt19937 rng(3);
    for (int trial = 0; trial < 50; ++trial) {
        const int hx = 2 + rng() % 8, hy = 2 + rng() % 8, hz = 2 + rng() % 8;
        skelws::Grid half(hx, hy, hz, skelws::Background);
        for (auto & v : half.state) {
            v = static_cast<std::uint8_t>(rng() % 3);
        }
        skelws::Grid full(2 * hx, 2 * hy, 2 * hz, skelws::Background);
        for (int z = 0; z < full.nz; ++z)
        for (int y = 0; y < full.ny; ++y)
        for (int x = 0; x < full.nx; ++x) {
            full.state[full.at(x, y, z)] = half.state[half.at(x / 2, y / 2, z / 2)];
        }
        check(skelws::bin2(full).state == half.state, "bin2 of a block grid");
    }
    // one object voxel is enough; void only where all eight are
    skelws::Grid g(3, 2, 2, skelws::Void);
    g.state[g.at(1, 1, 1)] = skelws::Object;
    g.state[g.at(2, 0, 0)] = skelws::Background;
    const auto b = skelws::bin2(g);
    check(b.nx == 2 && b.ny == 1 && b.nz == 1, "bin2 rounds odd sizes up");
    check(b.state[0] == skelws::Object && b.state[1] == skelws::Background, "bin2 any-object, all-void");
}

// ---- fixtures from the Python function ----

template<typename T>
bool readValue(std::ifstream & in, T & v) {
    return static_cast<bool>(in.read(reinterpret_cast<char *>(&v), sizeof(T)));
}

void fixture(const std::string & path) {
    std::ifstream in(path, std::ios::binary);
    std::int32_t head[5];
    if (!in.read(reinterpret_cast<char *>(head), sizeof head)) {
        check(false, path + ": unreadable");
        return;
    }
    const int nx = head[0], ny = head[1], nz = head[2], iterations = head[3];
    const bool binned = head[4] != 0;
    const std::size_t n = static_cast<std::size_t>(nx) * ny * nz;
    std::vector<std::uint8_t> mask(n);
    in.read(reinterpret_cast<char *>(mask.data()), static_cast<std::streamsize>(n));
    std::int32_t ntrees = 0;
    readValue(in, ntrees);
    // the frame: 1 voxel, or 2 when binned so the 2x grid stays aligned with the Python one
    const int pad = binned ? 2 : 1;
    std::vector<skelws::Tree> trees(static_cast<std::size_t>(ntrees));
    for (auto & t : trees) {
        std::int32_t nn = 0;
        readValue(in, nn);
        for (int i = 0; i < nn; ++i) {
            std::int32_t p[3];
            in.read(reinterpret_cast<char *>(p), sizeof p);
            t.nodes.push_back({p[0] + pad, p[1] + pad, p[2] + pad});
        }
        t.targets.resize(static_cast<std::size_t>(nn));
        for (int i = 0; i < nn; ++i) {
            std::int32_t nt = 0;
            readValue(in, nt);
            for (int j = 0; j < nt; ++j) {
                std::int32_t target = 0;
                readValue(in, target);
                t.targets[i].push_back(target);
            }
        }
    }
    std::vector<std::uint16_t> expected(n);
    in.read(reinterpret_cast<char *>(expected.data()), static_cast<std::streamsize>(n * 2));
    if (!in) {
        check(false, path + ": truncated");
        return;
    }

    skelws::Grid full(nx + 2 * pad, ny + 2 * pad, nz + 2 * pad, skelws::Void);
    for (int z = 0; z < nz; ++z)
    for (int y = 0; y < ny; ++y)
    for (int x = 0; x < nx; ++x) {
        full.state[full.at(x + pad, y + pad, z + pad)] = mask[(static_cast<std::size_t>(z) * ny + y) * nx + x] != 0 ? skelws::Object : skelws::Background;
    }
    skelws::Params params;
    params.iterations = iterations;
    params.rejectIslands = false;// the Python function has no island step
    // the generator's box is the array, which starts `pad` into the grid (half that binned)
    params.lineOrigin = binned ? skelws::Voxel{pad / 2, pad / 2, pad / 2} : skelws::Voxel{pad, pad, pad};
    std::vector<std::uint16_t> got(n, 0);
    if (!binned) {
        const auto r = skelws::split(full, trees, params);
        for (int z = 0; z < nz; ++z)
        for (int y = 0; y < ny; ++y)
        for (int x = 0; x < nx; ++x) {
            got[(static_cast<std::size_t>(z) * ny + y) * nx + x] = r.labels[full.at(x + pad, y + pad, z + pad)];
        }
    } else {
        const auto half = skelws::bin2(full);
        auto halfTrees = trees;
        for (auto & t : halfTrees) {
            for (auto & v : t.nodes) {
                v = {v[0] / 2, v[1] / 2, v[2] / 2};
            }
        }
        const auto r = skelws::split(half, halfTrees, params);
        for (int z = 0; z < nz; ++z)
        for (int y = 0; y < ny; ++y)
        for (int x = 0; x < nx; ++x) {
            const auto i = (static_cast<std::size_t>(z) * ny + y) * nx + x;
            got[i] = mask[i] != 0 ? r.labels[half.at((x + pad) / 2, (y + pad) / 2, (z + pad) / 2)] : 0;
        }
    }
    std::size_t differ = 0, first = n;
    for (std::size_t i = 0; i < n; ++i) {
        if (got[i] != expected[i]) {
            ++differ;
            first = std::min(first, i);
        }
    }
    if (differ != 0) {
        const auto x = first % nx, y = (first / nx) % ny, z = first / (static_cast<std::size_t>(nx) * ny);
        check(false, path + ": " + std::to_string(differ) + " voxels differ, first at " + std::to_string(x) + "," + std::to_string(y) + ","
              + std::to_string(z) + " (got " + std::to_string(got[first]) + ", expected " + std::to_string(expected[first]) + ")");
    } else {
        std::printf("  %s: identical\n", path.substr(path.find_last_of('/') + 1).c_str());
    }
    // with the island step: the same, unless a seed moved, and then that tree's piece grew
    if (!binned) {
        auto withIslands = params;
        withIslands.rejectIslands = true;
        const auto r = skelws::split(full, trees, withIslands);
        const auto o = skelws::split(full, trees, params);
        check(!r.moved.empty() || r.labels == o.labels, path + ": no seed moved, so the offline result with the island step too");
        for (const auto k : r.moved) {
            check(r.sizes[k] > o.sizes[k], path + ": a moved tree's piece is bigger");
            std::printf("  %s: tree %d's seed moved, its piece %zu -> %zu voxels\n", path.substr(path.find_last_of('/') + 1).c_str(), k, o.sizes[k], r.sizes[k]);
        }
    }
}

void fixtures(const std::string & dir) {
    DIR * d = opendir(dir.c_str());
    if (d == nullptr) {
        check(false, "no fixtures directory " + dir);
        return;
    }
    std::vector<std::string> names;
    while (const auto * e = readdir(d)) {
        const std::string name = e->d_name;
        if (name.size() > 4 && name.substr(name.size() - 4) == ".bin") {
            names.push_back(name);
        }
    }
    closedir(d);
    std::sort(std::begin(names), std::end(names));
    check(!names.empty(), "fixtures directory holds no .bin files");
    for (const auto & name : names) {
        fixture(dir + "/" + name);
    }
}

}// namespace

int main(int argc, char ** argv) {
    edtAgainstBruteForce();
    invariants();
    islands();
    lineFrame();
    binning();
    if (argc > 1) {
        fixtures(argv[1]);
    }
    if (failures != 0) {
        std::printf("%d failure(s)\n", failures);
        return 1;
    }
    std::printf("all ok\n");
    return 0;
}
