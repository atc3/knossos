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
    testAdjustedAndUndo();
    testCoarseScan();
    testKeptVoxel();
    testUnchangedBlock();
    std::printf("%s\n", failures == 0 ? "all passed" : "FAILURES");
    return failures == 0 ? 0 : 1;
}
