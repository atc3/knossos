// Standalone test for segmentation/inventorychange.h — what an edit did to each object, from
// the blocks it changed. The check throughout: a row as the scan tallied it before an edit,
// plus the change, is what the scan tallies after it. Compile and run:
//   c++ -std=c++17 -O2 -I .. -o /tmp/invchange_test inventorychange_test.cpp && /tmp/invchange_test
#include "segmentation/inventorychange.h"

#include <cstdio>
#include <map>
#include <random>
#include <string>
#include <vector>

namespace {
int failures = 0;
void check(const bool ok, const std::string & what) {
    std::printf("  %-4s %s\n", ok ? "ok" : "FAIL", what.c_str());
    failures += ok ? 0 : 1;
}

using objinv::Accumulator;
using objinv::Change;
using objinv::Changes;
using objinv::CubeGeometry;
using objinv::Record;

struct Block {
    CubeGeometry geom;
    std::vector<std::uint64_t> before, after;
    std::size_t at(const int x, const int y, const int z) const {
        return (static_cast<std::size_t>(z) * geom.shape[1] + y) * geom.shape[0] + x;
    }
};

Block makeBlock(const int side, const std::int32_t (& origin)[3], const int step) {
    Block b;
    for (int a = 0; a < 3; ++a) {
        b.geom.origin[a] = origin[a];
        b.geom.step[a] = step;
        b.geom.shape[a] = side;
        b.geom.nmPerVoxel[a] = step;
    }
    b.before.assign(b.geom.voxelCount(), 0);
    return b;
}

// blobs of a few ids, so faces and runs look like a segmentation rather than noise
void paintBlobs(std::vector<std::uint64_t> & voxels, const Block & b, std::mt19937 & rng, const int count, const std::uint64_t firstId, const int ids) {
    std::uniform_int_distribution<int> pos(0, b.geom.shape[0] - 1), radius(1, b.geom.shape[0] / 3), id(0, ids - 1);
    for (int k = 0; k < count; ++k) {
        const int c[3]{pos(rng), pos(rng), pos(rng)};
        const int r = radius(rng);
        const auto value = firstId + static_cast<std::uint64_t>(id(rng));
        for (int z = 0; z < b.geom.shape[2]; ++z)
        for (int y = 0; y < b.geom.shape[1]; ++y)
        for (int x = 0; x < b.geom.shape[0]; ++x) {
            if ((x - c[0]) * (x - c[0]) + (y - c[1]) * (y - c[1]) + (z - c[2]) * (z - c[2]) <= r * r) {
                voxels[b.at(x, y, z)] = value;
            }
        }
    }
}

std::map<std::uint64_t, Record> tally(const std::vector<Block> & blocks, const bool after, const std::uint64_t background) {
    Accumulator acc;
    for (const auto & b : blocks) {
        acc.ingestCube((after ? b.after : b.before).data(), b.geom, background);
    }
    std::map<std::uint64_t, Record> out;
    for (const auto & r : acc.records()) {
        out[r.id] = r;
    }
    return out;
}

Changes diff(const std::vector<Block> & blocks, const std::uint64_t background) {
    Changes out;
    std::vector<std::uint32_t> scratch;
    for (const auto & b : blocks) {
        objinv::diffBlock(b.before.data(), b.after.data(), b.geom, background, [](const std::uint64_t v){ return v; }, out, scratch);
    }
    return out;
}

/* For every id in either tally: after - before, in scan units times the level's weight, is
 * the change. Ids that appear in neither tally must not appear in the change either, except
 * with nothing in it. */
bool addsUp(const std::vector<Block> & blocks, const std::uint64_t background, std::string & why) {
    const auto before = tally(blocks, false, background), after = tally(blocks, true, background);
    const auto changes = diff(blocks, background);
    const auto step = blocks.front().geom.step[0];
    const std::int64_t weight = static_cast<std::int64_t>(step) * step * step, patch = static_cast<std::int64_t>(step) * step;
    std::map<std::uint64_t, int> ids;
    for (const auto * t : {&before, &after}) {
        for (const auto & [id, r] : *t) {
            ids[id] = 0;
        }
    }
    for (const auto & [id, c] : changes) {
        ids[id] = 0;
    }
    for (const auto & entry : ids) {
        const auto id = entry.first;
        Record b{}, a{};
        if (const auto it = before.find(id); it != std::end(before)) { b = it->second; }
        if (const auto it = after.find(id); it != std::end(after)) { a = it->second; }
        Change c;
        if (const auto it = changes.find(id); it != std::end(changes)) { c = it->second; }
        const auto dv = static_cast<std::int64_t>(a.voxels) - static_cast<std::int64_t>(b.voxels);
        if (c.voxels != weight * dv) {
            why = "id " + std::to_string(id) + " voxels " + std::to_string(c.voxels) + " vs " + std::to_string(weight * dv);
            return false;
        }
        for (int ax = 0; ax < 3; ++ax) {
            if (c.sum[ax] != weight * (a.sum[ax] - b.sum[ax])) {
                why = "id " + std::to_string(id) + " sum axis " + std::to_string(ax);
                return false;
            }
            const auto df = static_cast<std::int64_t>(a.faces[ax]) - static_cast<std::int64_t>(b.faces[ax]);
            if (c.faces[ax] != patch * df) {
                why = "id " + std::to_string(id) + " faces axis " + std::to_string(ax) + ": " + std::to_string(c.faces[ax]) + " vs " + std::to_string(patch * df);
                return false;
            }
        }
        if (c.gained) {
            // the jump target is a voxel the object holds after the edit, inside its gains
            bool found = false;
            for (const auto & blk : blocks) {
                for (int ax = 0; ax < 3; ++ax) {
                    if (c.gainRep[ax] < blk.geom.origin[ax] || c.gainRep[ax] >= blk.geom.origin[ax] + blk.geom.shape[ax] * step) {
                        goto next;
                    }
                }
                {
                    const int x = (c.gainRep[0] - blk.geom.origin[0]) / step, y = (c.gainRep[1] - blk.geom.origin[1]) / step,
                              z = (c.gainRep[2] - blk.geom.origin[2]) / step;
                    found = blk.after[blk.at(x, y, z)] == id && blk.before[blk.at(x, y, z)] != id;
                }
                next:;
            }
            if (!found) {
                why = "id " + std::to_string(id) + "'s jump target is not a voxel it gained";
                return false;
            }
        }
        if (c.lost) {
            // and the one for an undo is a voxel it lost, inside the box of what it lost
            bool found = false, boxed = true;
            for (const auto & blk : blocks) {
                for (int z = 0; z < blk.geom.shape[2]; ++z)
                for (int y = 0; y < blk.geom.shape[1]; ++y)
                for (int x = 0; x < blk.geom.shape[0]; ++x) {
                    if (blk.before[blk.at(x, y, z)] != id || blk.after[blk.at(x, y, z)] == id) {
                        continue;
                    }
                    const std::int32_t g[3]{blk.geom.origin[0] + x * step, blk.geom.origin[1] + y * step, blk.geom.origin[2] + z * step};
                    found = found || (g[0] == c.lostRep[0] && g[1] == c.lostRep[1] && g[2] == c.lostRep[2]);
                    for (int ax = 0; ax < 3; ++ax) {
                        boxed = boxed && g[ax] >= c.lostMin[ax] && g[ax] <= c.lostMax[ax];
                    }
                }
            }
            if (!found || !boxed) {
                why = "id " + std::to_string(id) + (found ? "'s lost box misses a voxel it lost" : "'s undo jump target is not a voxel it lost");
                return false;
            }
        }
    }
    return true;
}

void testRandomEdits() {
    std::puts("random edits add up to a rescan");
    std::mt19937 rng(20261226);
    for (const int step : {1, 2}) {
        int ok = 0, trials = 40;
        std::string why;
        for (int t = 0; t < trials; ++t) {
            std::vector<Block> blocks;
            for (int k = 0; k < 3; ++k) {
                const std::int32_t origin[3]{k * 16 * step, 32 * step, 0};
                auto b = makeBlock(16, origin, step);
                paintBlobs(b.before, b, rng, 6, 1, 5);
                b.after = b.before;
                // the edit: a few blobs of old and new ids and some background, as strokes and erases would leave
                paintBlobs(b.after, b, rng, 2, 3, 6);
                paintBlobs(b.after, b, rng, 1, 0, 1);
                blocks.push_back(std::move(b));
            }
            ok += addsUp(blocks, 0, why) ? 1 : 0;
        }
        check(ok == trials, "step " + std::to_string(step) + ": " + std::to_string(ok) + "/" + std::to_string(trials) + (why.empty() ? "" : " — " + why));
    }
}

void testNonzeroBackground() {
    std::puts("the background is whatever it is set to");
    std::mt19937 rng(7);
    std::vector<Block> blocks;
    const std::int32_t origin[3]{0, 0, 0};
    auto b = makeBlock(12, origin, 1);
    std::fill(std::begin(b.before), std::end(b.before), 9);
    paintBlobs(b.before, b, rng, 4, 1, 3);
    b.after = b.before;
    paintBlobs(b.after, b, rng, 2, 9, 1);// erase to background 9
    paintBlobs(b.after, b, rng, 1, 4, 1);
    blocks.push_back(b);
    std::string why;
    check(addsUp(blocks, 9, why), "background 9" + (why.empty() ? "" : " — " + why));
    check(diff(blocks, 9).count(9) == 0, "the background itself gets no change");
}

void testNewObject() {
    std::puts("a new object's row is what a scan would make of it");
    std::vector<Block> blocks;
    for (int k = 0; k < 2; ++k) {
        const std::int32_t origin[3]{k * 10, 0, 0};
        auto b = makeBlock(10, origin, 1);
        b.after = b.before;
        // a slab across the seam between the two blocks
        for (int z = 2; z < 6; ++z)
        for (int y = 3; y < 8; ++y)
        for (int x = 0; x < 10; ++x) {
            if (k * 10 + x >= 6 && k * 10 + x < 15) {
                b.after[b.at(x, y, z)] = 77;
            }
        }
        blocks.push_back(std::move(b));
    }
    const auto changes = diff(blocks, 0);
    const auto made = objinv::recordFrom(77, changes.at(77));
    const auto scanned = tally(blocks, true, 0).at(77);
    bool same = made.voxels == scanned.voxels;
    for (int a = 0; a < 3; ++a) {
        same = same && made.sum[a] == scanned.sum[a] && made.faces[a] == scanned.faces[a]
                && made.bboxMin[a] == scanned.bboxMin[a] && made.bboxMax[a] == scanned.bboxMax[a];
    }
    check(same, "voxels, sums, faces and box match the scan's");
    check(made.measures == objinv::Measure::Faces, "its faces count as measured");
    check(changes.at(77).gained && !changes.at(77).lost, "gained, nothing lost");
}

void testUndoneObject() {
    std::puts("an object an edit took away, given back by undo, gets the row a scan would make of it");
    std::vector<Block> blocks;
    for (int k = 0; k < 2; ++k) {
        const std::int32_t origin[3]{k * 10, 0, 0};
        auto b = makeBlock(10, origin, 1);
        // a slab across the seam, next to another object
        for (int z = 2; z < 6; ++z)
        for (int y = 3; y < 9; ++y)
        for (int x = 0; x < 10; ++x) {
            if (y < 8 && k * 10 + x >= 6 && k * 10 + x < 15) {
                b.before[b.at(x, y, z)] = 55;
            }
            if (y == 8) {
                b.before[b.at(x, y, z)] = 3;
            }
        }
        // the edit: cut into two pieces, as a watershed does, and part of it erased
        b.after = b.before;
        for (std::size_t i = 0; i < b.after.size(); ++i) {
            if (b.after[i] == 55) {
                const int x = static_cast<int>(i % 10);
                b.after[i] = k * 10 + x < 9 ? 61 : k * 10 + x < 13 ? 62 : 0;
            }
        }
        blocks.push_back(std::move(b));
    }
    const auto changes = diff(blocks, 0);
    const auto & c = changes.at(55);
    check(c.lost && !c.gained && c.voxels < 0, "lost, nothing gained");
    const auto back = objinv::reversed(c);
    check(back.gained && !back.lost && back.voxels == -c.voxels, "reversed: gained what was lost");
    const auto made = objinv::recordFrom(55, back);
    const auto scanned = tally(blocks, false, 0).at(55);
    bool same = made.voxels == scanned.voxels;
    for (int a = 0; a < 3; ++a) {
        same = same && made.sum[a] == scanned.sum[a] && made.faces[a] == scanned.faces[a]
                && made.bboxMin[a] == scanned.bboxMin[a] && made.bboxMax[a] == scanned.bboxMax[a];
    }
    check(same, "voxels, sums, faces and box match the scan before the edit");
    bool on = false;
    for (const auto & b : blocks) {
        for (int a = 0; a < 3; ++a) {
            if (made.rep[a] < b.geom.origin[a] || made.rep[a] >= b.geom.origin[a] + b.geom.shape[a]) {
                goto next;
            }
        }
        on = on || b.before[b.at(made.rep[0] - b.geom.origin[0], made.rep[1] - b.geom.origin[1], made.rep[2] - b.geom.origin[2])] == 55;
        next:;
    }
    check(on, "its jump target is one of its voxels");
    const auto twice = objinv::reversed(back);
    bool same2 = twice.voxels == c.voxels && twice.lost == c.lost && twice.gained == c.gained && twice.lostRepVoxels == c.lostRepVoxels;
    for (int a = 0; a < 3; ++a) {
        same2 = same2 && twice.sum[a] == c.sum[a] && twice.faces[a] == c.faces[a] && twice.lostMin[a] == c.lostMin[a]
                && twice.lostMax[a] == c.lostMax[a] && twice.lostRep[a] == c.lostRep[a] && twice.gainMin[a] == c.gainMin[a];
    }
    check(same2, "reversed twice is the change again");
    // the pieces go the other way: an undo takes them back to none
    check(!objinv::reversed(changes.at(61)).gained && objinv::reversed(changes.at(61)).voxels < 0, "a piece's reversed change only loses");
}

void testAdjustedAndUndo() {
    std::puts("a scan row plus the change is the rescan; taking the change back restores it");
    std::mt19937 rng(42);
    std::vector<Block> blocks;
    const std::int32_t origin[3]{0, 0, 0};
    auto b = makeBlock(16, origin, 1);
    paintBlobs(b.before, b, rng, 8, 1, 3);
    b.after = b.before;
    paintBlobs(b.after, b, rng, 2, 1, 4);
    blocks.push_back(b);
    const auto before = tally(blocks, false, 0), after = tally(blocks, true, 0);
    const auto changes = diff(blocks, 0);
    const double unit[3]{1, 1, 1};
    bool exact = true, back = true;
    for (const auto & [id, r] : before) {
        const auto it = changes.find(id);
        const auto now = it == std::end(changes) ? r : objinv::adjusted(r, it->second, 1, unit);
        const auto expected = after.count(id) != 0 ? after.at(id) : Record{};
        exact = exact && now.voxels == expected.voxels && now.faces[0] == expected.faces[0]
                && now.faces[1] == expected.faces[1] && now.faces[2] == expected.faces[2]
                && (now.voxels == 0 || (now.sum[0] == expected.sum[0] && now.sum[1] == expected.sum[1] && now.sum[2] == expected.sum[2]));
        if (it != std::end(changes)) {
            auto total = it->second;
            total.add(it->second, -1);
            const auto undone = objinv::adjusted(r, total, 1, unit);
            back = back && undone.voxels == r.voxels && undone.faces[0] == r.faces[0] && undone.sum[2] == r.sum[2];
        }
    }
    check(exact, "adjusted() at magnification 1 is exact");
    check(back, "add(change, -1) takes it back out");

    // a row kept in magnification-1 units goes both ways too
    auto row = objinv::recordFrom(5, Change{});
    Change grow;
    grow.voxels = 10;
    grow.sum[0] = 100;
    grow.faces[1] = 6;
    grow.gained = true;
    objinv::applyTo(row, grow, 1);
    const bool grew = row.voxels == 10 && row.sum[0] == 100 && row.faces[1] == 6;
    objinv::applyTo(row, grow, -1);
    check(grew && row.voxels == 0 && row.sum[0] == 0 && row.faces[1] == 0, "applyTo() adds and takes back");
}

void testCoarseScan() {
    std::puts("a scan at a coarser level gets the change scaled");
    Record base;
    base.id = 3;
    base.voxels = 100;// at 2×, so 800 magnification-1 voxels
    base.faces[0] = 40;
    Change c;
    c.voxels = -400;// half of it erased at magnification 1
    c.faces[0] = -80;
    const double faceRatio[3]{4, 4, 4};
    const auto r = objinv::adjusted(base, c, 8, faceRatio);
    check(r.voxels == 50 && r.faces[0] == 20, "800 - 400 mag-1 voxels is 50 at 2×");
    c.voxels = -900;
    check(objinv::adjusted(base, c, 8, faceRatio).voxels == 0, "never below zero");
}

void testKeptVoxel() {
    std::puts("a jump target the edit took is replaced by a voxel the edit left alone");
    const std::int32_t origin[3]{100, 0, 0};
    auto b = makeBlock(8, origin, 1);
    for (int x = 0; x < 8; ++x) {
        b.before[b.at(x, 4, 4)] = 6;
    }
    b.after = b.before;
    b.after[b.at(3, 4, 4)] = 0;  // the old jump target, erased
    b.after[b.at(4, 4, 4)] = 0;
    b.after[b.at(3, 5, 4)] = 6;  // gained next to it: not kept, so not chosen
    std::int32_t found[3]{};
    const std::int32_t near[3]{103, 4, 4};
    const bool ok = objinv::keptVoxelNear(b.before.data(), b.after.data(), b.geom, std::uint64_t{6}, near, found);
    check(ok && found[0] == 102 && found[1] == 4 && found[2] == 4, "the nearest kept voxel, in magnification-1 coordinates");
    check(objinv::holds(b.after.data(), b.after.size(), std::uint64_t{6}) && !objinv::holds(b.after.data(), b.after.size(), std::uint64_t{7}),
          "holds() finds what is there and only that");
}

// A 16³ magnification-1 volume of a few overlapping boxes, and its 8³ magnification-2 block.
std::vector<std::uint64_t> fineVolume() {
    std::vector<std::uint64_t> f(16 * 16 * 16, 0);
    const auto put = [&](int x0, int y0, int z0, int x1, int y1, int z1, std::uint64_t id) {
        for (int z = z0; z <= z1; ++z) for (int y = y0; y <= y1; ++y) for (int x = x0; x <= x1; ++x) f[(z * 16 + y) * 16 + x] = id;
    };
    put(1, 1, 1, 10, 9, 12, 1);// odd edges, so a coarse voxel straddles them
    put(7, 3, 2, 14, 14, 9, 2);
    put(3, 11, 5, 9, 15, 15, 3);
    put(12, 0, 11, 15, 6, 15, 4);
    return f;
}
std::uint64_t at16(const std::vector<std::uint64_t> & f, int x, int y, int z) { return f[(z * 16 + y) * 16 + x]; }
std::vector<std::uint64_t> downsample(const std::vector<std::uint64_t> & f, const bool majority) {
    std::vector<std::uint64_t> c(8 * 8 * 8);
    for (int z = 0; z < 8; ++z) for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) {
        if (!majority) {
            c[(z * 8 + y) * 8 + x] = at16(f, 2 * x, 2 * y, 2 * z);
            continue;
        }
        std::map<std::uint64_t, int> votes;
        for (int dz = 0; dz < 2; ++dz) for (int dy = 0; dy < 2; ++dy) for (int dx = 0; dx < 2; ++dx) ++votes[at16(f, 2 * x + dx, 2 * y + dy, 2 * z + dz)];
        c[(z * 8 + y) * 8 + x] = std::max_element(votes.begin(), votes.end(), [](auto & l, auto & r){ return l.second < r.second; })->first;
    }
    return c;
}
// the 8³ magnification-1 block of a 16³ volume at (ox, oy, oz)
std::vector<std::uint64_t> subBlock(const std::vector<std::uint64_t> & f, int ox, int oy, int oz) {
    std::vector<std::uint64_t> b(512);
    for (int z = 0; z < 8; ++z) for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) b[(z * 8 + y) * 8 + x] = at16(f, ox + x, oy + y, oz + z);
    return b;
}

void testOverlayCoarserPaint() {
    for (const bool majority : {false, true}) {
        std::printf("painting at 2× over a 1× scan (%s pyramid)\n", majority ? "majority" : "sampled");
        const auto fine = fineVolume();
        const auto stored = downsample(fine, majority);
        auto painted = stored;
        for (int z = 1; z <= 2; ++z) for (int y = 1; y <= 2; ++y) for (int x = 1; x <= 2; ++x) painted[(z * 8 + y) * 8 + x] = 99;// a new object inside 1
        for (int z = 2; z <= 3; ++z) for (int y = 3; y <= 5; ++y) painted[(z * 8 + y) * 8 + 5] = 0;// part of 2 erased
        std::size_t untouchedChanged = 0, oldChanged = 0, paintedInside = 0, paintedLaid = 0;
        std::map<std::uint64_t, long> countNew, countOld, countBefore;
        const std::int32_t shape[3]{8, 8, 8}, step[3]{1, 1, 1}, base[3]{0, 0, 0}, s[3]{2, 2, 2}, from[3]{0, 0, 0}, to[3]{7, 7, 7};
        for (int oz = 0; oz < 16; oz += 8) for (int oy = 0; oy < 16; oy += 8) for (int ox = 0; ox < 16; ox += 8) {
            auto block = subBlock(fine, ox, oy, oz);
            const auto original = block;
            const std::int32_t o[3]{ox, oy, oz};
            objinv::overlayPaintedLevel(block, painted, shape, o, step, base, s, from, to, true);
            for (int z = 0; z < 8; ++z) for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) {
                const auto i = (z * 8 + y) * 8 + x;
                const auto c = ((oz + z) / 2 * 8 + (oy + y) / 2) * 8 + (ox + x) / 2;
                ++countBefore[original[i]];
                ++countNew[block[i]];
                ++countOld[painted[c]];// laid whole, as before
                oldChanged += painted[c] != original[i];
                if (painted[c] == stored[c]) {
                    untouchedChanged += block[i] != original[i];
                } else if (painted[c] == 99) {
                    ++paintedInside;
                    paintedLaid += block[i] == 99;
                }
            }
        }
        check(untouchedChanged == 0, "no voxel under an unpainted coarse voxel changes (" + std::to_string(untouchedChanged)
              + "; laid whole, " + std::to_string(oldChanged) + " voxels changed)");
        check(paintedLaid == paintedInside && paintedInside == 64, "the new object is laid where painted: " + std::to_string(paintedLaid) + " of " + std::to_string(paintedInside));
        check(countNew[3] == countBefore[3] && countNew[4] == countBefore[4], "objects the painting missed keep their counts ("
              + std::to_string(countNew[3]) + "/" + std::to_string(countBefore[3]) + ", " + std::to_string(countNew[4]) + "/" + std::to_string(countBefore[4])
              + "; laid whole " + std::to_string(countOld[3]) + ", " + std::to_string(countOld[4]) + ")");
        check(countNew[2] < countBefore[2], "the erased part of 2 is gone (" + std::to_string(countNew[2]) + " of " + std::to_string(countBefore[2]) + ")");
    }
}

void testOverlayFinerPaint() {
    for (const bool majority : {false, true}) {
        std::printf("painting at 1× over a 2× scan (%s pyramid)\n", majority ? "majority" : "sampled");
        const auto fine = fineVolume();
        auto edited = fine;
        for (int z = 2; z <= 5; ++z) for (int y = 2; y <= 5; ++y) for (int x = 2; x <= 5; ++x) edited[(z * 16 + y) * 16 + x] = 99;
        auto block = downsample(fine, majority);
        const auto stored = block;
        const std::int32_t shape[3]{8, 8, 8}, o[3]{0, 0, 0}, step[3]{2, 2, 2}, s[3]{1, 1, 1};
        // only the 1× block at the origin was painted: it covers coarse voxels 0–3 on each axis
        const auto painted = subBlock(edited, 0, 0, 0);
        const std::int32_t base[3]{0, 0, 0}, from[3]{0, 0, 0}, to[3]{3, 3, 3};
        objinv::overlayPaintedLevel(block, painted, shape, o, step, base, s, from, to, true);
        std::size_t untouchedChanged = 0, inside = 0, laid = 0;
        for (int z = 0; z < 8; ++z) for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) {
            const auto i = (z * 8 + y) * 8 + x;
            bool touched = false;
            for (int dz = 0; dz < 2; ++dz) for (int dy = 0; dy < 2; ++dy) for (int dx = 0; dx < 2; ++dx) {
                touched = touched || edited[((2 * z + dz) * 16 + 2 * y + dy) * 16 + 2 * x + dx] != fine[((2 * z + dz) * 16 + 2 * y + dy) * 16 + 2 * x + dx];
            }
            if (!touched) {
                untouchedChanged += block[i] != stored[i];
            } else if (x >= 1 && x <= 2 && y >= 1 && y <= 2 && z >= 1 && z <= 2) {
                ++inside;
                laid += block[i] == 99;
            }
        }
        check(untouchedChanged == 0, "no coarse voxel over unpainted ones changes (" + std::to_string(untouchedChanged) + ")");
        check(laid == inside && inside == 8, "the coarse voxels painted through take the paint: " + std::to_string(laid) + " of " + std::to_string(inside));
    }
}

void testOverlayNothingStored() {
    std::puts("over a block with nothing stored, the painting is laid whole");
    const auto fine = fineVolume();
    const auto painted = downsample(fine, false);
    std::vector<std::uint64_t> block(512, 0);
    const std::int32_t shape[3]{8, 8, 8}, o[3]{8, 0, 8}, step[3]{1, 1, 1}, base[3]{0, 0, 0}, s[3]{2, 2, 2}, from[3]{0, 0, 0}, to[3]{7, 7, 7};
    objinv::overlayPaintedLevel(block, painted, shape, o, step, base, s, from, to, false);
    bool all = true;
    for (int z = 0; z < 8; ++z) for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) {
        all = all && block[(z * 8 + y) * 8 + x] == painted[((8 + z) / 2 * 8 + y / 2) * 8 + (8 + x) / 2];
    }
    check(all, "every voxel takes the painted one at its place");
}

void testTakeToNone() {
    std::puts("an object erased whole at a coarse scan level reads none, and undo puts it back");
    const double faceRatio[3]{4, 4, 4};
    Record base;
    base.voxels = 50;// at 2×: about 400 magnification-1 voxels by the scan's count
    base.faces[0] = 20;
    Change since;
    since.voxels = -300;// edits so far
    since.faces[0] = -40;
    Change last;
    last.voxels = -50;// the edit that took the rest: only 350 there were, by this level's voxels
    last.faces[0] = -20;
    last.lost = true;
    auto total = since;
    total.add(last);
    const auto roughly = objinv::adjusted(base, total, 8, faceRatio);
    check(roughly.voxels == 6, "without: " + std::to_string(roughly.voxels) + " voxels left, never \"erased\"");
    objinv::takeToNone(last, base, since, 8, faceRatio);
    total = since;
    total.add(last);
    const auto none = objinv::adjusted(base, total, 8, faceRatio);
    check(none.voxels == 0 && none.faces[0] == 0, "with: none (" + std::to_string(none.voxels) + " voxels, " + std::to_string(none.faces[0]) + " faces)");
    total.add(last, -1);
    const auto back = objinv::adjusted(base, total, 8, faceRatio);
    const auto before = objinv::adjusted(base, since, 8, faceRatio);
    check(back.voxels == before.voxels && back.faces[0] == before.faces[0], "undo: " + std::to_string(back.voxels) + " again");
    Change already;
    already.voxels = -900;
    objinv::takeToNone(already, base, since, 8, faceRatio);
    check(already.voxels == -900, "a change that already reaches none is left as it is");
}

void testUnchangedBlock() {
    std::puts("an unchanged block contributes nothing");
    const std::int32_t origin[3]{0, 0, 0};
    auto b = makeBlock(8, origin, 1);
    b.before[b.at(1, 1, 1)] = 4;
    b.after = b.before;
    check(diff({b}, 0).empty(), "no entries");
}
}

int main() {
    testRandomEdits();
    testNonzeroBackground();
    testNewObject();
    testUndoneObject();
    testAdjustedAndUndo();
    testCoarseScan();
    testKeptVoxel();
    testUnchangedBlock();
    testOverlayCoarserPaint();
    testOverlayFinerPaint();
    testOverlayNothingStored();
    testTakeToNone();
    std::printf("%s\n", failures == 0 ? "all passed" : "FAILURES");
    return failures == 0 ? 0 : 1;
}
