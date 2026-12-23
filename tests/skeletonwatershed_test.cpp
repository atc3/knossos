// Standalone test for segmentation/skeletonwatershed.h and squaredEdt3d() in
// segmentation/distancetransform.h. See tests/README.md.
//
//   c++ -std=c++17 -O2 -I .. -o /tmp/skelws_test skeletonwatershed_test.cpp && /tmp/skelws_test [fixtures dir]
//
// With a fixtures directory (written by the generator described in tests/README.md) it also
// checks every case voxel for voxel against the Python function the header ports.

#include "segmentation/skeletonwatershed.h"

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

void invariants() {
    std::mt19937 rng(11);
    for (int trial = 0; trial < 300; ++trial) {
        std::vector<skelws::Tree> trees;
        const auto g = randomObject(rng, trees);
        skelws::Params p;
        p.iterations = static_cast<int>(rng() % 3);
        const auto markers = skelws::seeds(g, trees, p.iterations);
        const auto r = skelws::split(g, trees, p);
        const auto name = "trial " + std::to_string(trial);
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
