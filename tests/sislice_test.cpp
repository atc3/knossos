// Exercises segmentation/sislice.h — the 2D key-slice mask behind shape interpolation.
// The interesting part is that growing the bounding box must shift the origin so that a
// global coordinate keeps mapping to the same content.
#include "segmentation/sislice.h"
#include <cstdio>
#include <algorithm>
#include <random>
#include <vector>

static int failures = 0;
static void check(const bool ok, const char * what) {
    std::printf("  %-4s %s\n", ok ? "ok" : "FAIL", what);
    if (!ok) { ++failures; }
}

// paint a global coordinate into the slice
static void paint(SISlice & s, const int gu, const int gv, const std::uint8_t v = 1) {
    s.set(s.uIndexOf(gu), s.vIndexOf(gv), v);
}
static std::uint8_t read(const SISlice & s, const int gu, const int gv) {
    return s.at(s.uIndexOf(gu), s.vIndexOf(gv));
}

int main() {
    std::printf("1. coordinate round-trip at step 1\n");
    {
        SISlice s; s.uMin = 100; s.vMin = 200; s.uStep = 1; s.vStep = 1;
        check(s.uIndexOf(100) == 0 && s.vIndexOf(200) == 0, "origin maps to index 0");
        check(s.uIndexOf(107) == 7, "global 107 -> index 7");
        check(s.uCoordOf(7) == 107, "index 7 -> global 107");
        check(s.uIndexOf(93) == -7, "below the origin gives a negative index");
    }

    std::printf("2. coordinate round-trip at step 4 (mag 4)\n");
    {
        SISlice s; s.uMin = 400; s.vMin = 800; s.uStep = 4; s.vStep = 4;
        check(s.uIndexOf(400) == 0, "origin maps to index 0");
        check(s.uIndexOf(412) == 3, "global 412 -> index 3");
        check(s.uCoordOf(3) == 412, "index 3 -> global 412");
        check(s.uIndexOf(396) == -1, "one voxel below the origin is index -1");
        check(s.uIndexOf(393) == -2, "floor division rounds away from zero below the origin");
    }

    std::printf("3. growing upward preserves content\n");
    {
        SISlice s; s.uMin = 1000; s.vMin = 1000; s.uStep = 1; s.vStep = 1;
        paint(s, 1000, 1000);
        paint(s, 1005, 1003);
        paint(s, 1300, 1200);   // far outside, forces growth
        check(read(s, 1000, 1000) == 1, "original voxel survives the growth");
        check(read(s, 1005, 1003) == 1, "second voxel survives the growth");
        check(read(s, 1300, 1200) == 1, "the new far voxel is set");
        check(read(s, 1001, 1000) == 0, "an unpainted neighbour stays clear");
        check(s.count() == 3, "exactly three voxels are counted");
    }

    std::printf("4. growing downward shifts the origin and preserves content\n");
    {
        SISlice s; s.uMin = 1000; s.vMin = 1000; s.uStep = 1; s.vStep = 1;
        paint(s, 1000, 1000);
        paint(s, 1010, 1010);
        const auto originBefore = s.uMin;
        paint(s, 700, 640);     // well below the origin
        check(s.uMin < originBefore, "the origin moved down");
        check(read(s, 1000, 1000) == 1, "first voxel still reads back at its global coord");
        check(read(s, 1010, 1010) == 1, "second voxel still reads back at its global coord");
        check(read(s, 700, 640) == 1, "the new low voxel is set");
        check(s.count() == 3, "exactly three voxels are counted");
    }

    std::printf("5. growing downward at step 4 keeps the origin on the lattice\n");
    {
        SISlice s; s.uMin = 4000; s.vMin = 4000; s.uStep = 4; s.vStep = 4;
        paint(s, 4000, 4000);
        paint(s, 4040, 4040);
        paint(s, 3000, 3000);
        check(s.uMin % 4 == 0 && s.vMin % 4 == 0, "origin stays a multiple of the step");
        check(read(s, 4000, 4000) == 1, "first voxel survives");
        check(read(s, 4040, 4040) == 1, "second voxel survives");
        check(read(s, 3000, 3000) == 1, "the new low voxel is set");
        check(s.count() == 3, "exactly three voxels are counted");
    }

    std::printf("6. erasing\n");
    {
        SISlice s; s.uMin = 0; s.vMin = 0; s.uStep = 1; s.vStep = 1;
        paint(s, 10, 10); paint(s, 11, 10); paint(s, 12, 10);
        check(s.count() == 3, "three painted");
        paint(s, 11, 10, 0);
        check(s.count() == 2 && read(s, 11, 10) == 0, "erasing clears the voxel and the count");
        paint(s, 11, 10, 0);
        check(s.count() == 2, "erasing twice does not double-count");
        const auto sizeBefore = s.uSize * s.vSize;
        paint(s, -5000, -5000, 0);
        check(s.uSize * s.vSize == sizeBefore, "erasing far outside does not grow the mask");
        check(s.empty() == false, "not empty");
    }

    std::printf("7. shrinkToFit trims the box and keeps global coordinates\n");
    {
        SISlice s; s.uMin = 0; s.vMin = 0; s.uStep = 1; s.vStep = 1;
        paint(s, 500, 400);
        paint(s, 503, 402);
        const auto before = s.uSize * s.vSize;
        s.shrinkToFit();
        check(s.uSize * s.vSize < before, "the box got smaller");
        check(s.uSize == 4 && s.vSize == 3, "tight box is 4x3");
        check(read(s, 500, 400) == 1 && read(s, 503, 402) == 1, "both voxels still at their global coords");
        check(read(s, 501, 400) == 0, "gap stays clear");
        check(s.count() == 2, "count unchanged");
    }

    std::printf("8. adoptMask recounts\n");
    {
        SISlice s; s.uSize = 4; s.vSize = 2;
        s.adoptMask({0,1,1,0, 1,0,0,1});
        check(s.count() == 4, "counted 4 set pixels");
        s.adoptMask(std::vector<std::uint8_t>(8, 0));
        check(s.count() == 0 && s.empty(), "empty after adopting a blank mask");
    }

    std::printf("9. mergeFrom: adding a second disconnected piece to a key slice\n");
    {
        // the two arms of a U, far apart in the plane and captured by separate clicks
        SISlice left; left.uMin = 1000; left.vMin = 1000; left.uStep = 1; left.vStep = 1;
        paint(left, 1000, 1000); paint(left, 1001, 1000);

        SISlice right; right.uMin = 1400; right.vMin = 1000; right.uStep = 1; right.vStep = 1;
        paint(right, 1400, 1000); paint(right, 1401, 1000);

        left.mergeFrom(right);
        check(left.count() == 4, "both arms are present");
        check(read(left, 1000, 1000) && read(left, 1001, 1000), "the first arm survived");
        check(read(left, 1400, 1000) && read(left, 1401, 1000), "the second arm was added");
        check(read(left, 1200, 1000) == 0, "the gap between them stays empty");
    }

    std::printf("10. mergeFrom: incoming piece below the existing origin\n");
    {
        SISlice a; a.uMin = 2000; a.vMin = 2000; a.uStep = 1; a.vStep = 1;
        paint(a, 2000, 2000);
        SISlice b; b.uMin = 1500; b.vMin = 1500; b.uStep = 1; b.vStep = 1;
        paint(b, 1500, 1500);
        a.mergeFrom(b);   // forces the box to grow downward and the origin to shift
        check(a.count() == 2, "both voxels counted");
        check(read(a, 2000, 2000) == 1, "original still at its global coord");
        check(read(a, 1500, 1500) == 1, "merged voxel at its global coord");
    }

    std::printf("11. mergeFrom at step 4, and merging twice\n");
    {
        SISlice a; a.uMin = 4000; a.vMin = 4000; a.uStep = 4; a.vStep = 4;
        paint(a, 4000, 4000);
        SISlice b; b.uMin = 4400; b.vMin = 4000; b.uStep = 4; b.vStep = 4;
        paint(b, 4400, 4000); paint(b, 4404, 4000);
        a.mergeFrom(b);
        check(a.count() == 3, "three voxels after the merge");
        check(read(a, 4400, 4000) && read(a, 4404, 4000), "merged voxels land on the lattice");
        check(a.uMin % 4 == 0, "origin stays on the lattice");
        a.mergeFrom(b);
        check(a.count() == 3, "merging the same piece again changes nothing");
    }

    std::printf("12. bytes() reports retained heap, which the undo budget charges for\n");
    {
        SISlice a; a.uMin = 0; a.vMin = 0; a.uStep = 1; a.vStep = 1;
        check(a.bytes() == 0, "an empty slice holds nothing");
        paint(a, 0, 0);
        const auto small = a.bytes();
        check(small >= static_cast<std::size_t>(a.uSize) * a.vSize, "covers at least the mask");
        paint(a, 500, 500);
        check(a.bytes() > small, "growing the box grows what is retained");
        // the point of the accounting: one slice over a large object is megabytes, and undo
        // keeps a copy of every slice in the chain for every entry
        SISlice big; big.uMin = 0; big.vMin = 0; big.uStep = 1; big.vStep = 1;
        paint(big, 0, 0); paint(big, 2000, 2000);
        check(big.bytes() > 4u * 1000 * 1000, "a 2000² outline retains megabytes");
    }

    std::printf("which blocks a mask reaches into\n");
    {
        /* A block wrongly cleared means the write walk skips it and that part of the object
         * silently never gets written, so this is checked against a brute-force reference
         * over randomised masks, magnifications and origins rather than by inspection. */
        std::mt19937 rng{20260930};
        bool agrees = true, neverUnderReports = true;
        int trials = 0;
        for (int trial = 0; trial < 400 && agrees; ++trial) {
            std::uniform_int_distribution<int> stepPick{0, 3};
            const int uStep = 1 << stepPick(rng);
            const int vStep = 1 << stepPick(rng);
            std::uniform_int_distribution<int> sizePick{1, 40};
            std::uniform_int_distribution<int> originPick{-300, 300};
            std::uniform_int_distribution<int> blockPick{1, 6};
            SISlice m;
            m.uStep = uStep;
            m.vStep = vStep;
            m.uSize = sizePick(rng);
            m.vSize = sizePick(rng);
            // origins are on the magnification lattice, as every real slice's is
            m.uMin = originPick(rng) * uStep;
            m.vMin = originPick(rng) * vStep;
            m.mask.assign(static_cast<std::size_t>(m.uSize) * m.vSize, 0);
            std::uniform_int_distribution<int> fill{0, 6};
            for (auto & cell : m.mask) { cell = fill(rng) == 0 ? 1 : 0; }

            const int cubeExtentU = blockPick(rng) * uStep;
            const int cubeExtentV = blockPick(rng) * vStep;
            // a grid deliberately offset from, and sometimes smaller than, the mask
            const int uCubeLo = siFloorDiv(m.uMin, cubeExtentU) - 1;
            const int vCubeLo = siFloorDiv(m.vMin, cubeExtentV) - 1;
            const int uCubes = (m.uSize * uStep) / cubeExtentU + 3;
            const int vCubes = (m.vSize * vStep) / cubeExtentV + 3;

            std::vector<std::uint8_t> got;
            siReachedBlocks(m, uCubeLo, vCubeLo, uCubes, vCubes, cubeExtentU, cubeExtentV, got);

            // the reference: every set voxel, mapped to the block holding it
            std::vector<std::uint8_t> want(static_cast<std::size_t>(uCubes) * vCubes, 0);
            for (int v = 0; v < m.vSize; ++v) {
                for (int u = 0; u < m.uSize; ++u) {
                    if (m.at(u, v) == 0) { continue; }
                    const auto ui = siFloorDiv(m.uCoordOf(u), cubeExtentU) - uCubeLo;
                    const auto vi = siFloorDiv(m.vCoordOf(v), cubeExtentV) - vCubeLo;
                    if (ui >= 0 && ui < uCubes && vi >= 0 && vi < vCubes) {
                        want[static_cast<std::size_t>(vi) * uCubes + ui] = 1;
                    }
                }
            }
            agrees = agrees && got == want;
            for (std::size_t i = 0; i < want.size(); ++i) {
                neverUnderReports = neverUnderReports && !(want[i] != 0 && got[i] == 0);
            }
            ++trials;
        }
        check(agrees, "400 randomised masks: agrees exactly with mapping every set voxel to its block");
        check(neverUnderReports, "and never clears a block that holds part of the mask");

        // a mask origin that does not line up with a block boundary is the case the run
        // length has to get right
        SISlice m;
        m.uStep = 4; m.vStep = 4; m.uSize = 8; m.vSize = 1;
        m.uMin = 4; m.vMin = 0;// half a 2-index block in
        m.mask.assign(8, 0);
        m.mask[0] = 1;// global u 4
        m.mask[7] = 1;// global u 32
        std::vector<std::uint8_t> got;
        siReachedBlocks(m, 0, 0, 6, 1, 8, 8, got);// blocks of 8 global units
        check(got.size() == 6 && got[0] != 0 && got[4] != 0, "an off-boundary origin maps to the right blocks");
        check(got[1] == 0 && got[2] == 0 && got[3] == 0, "and leaves the blocks between them clear");

        SISlice blank;
        blank.uStep = blank.vStep = 1; blank.uSize = blank.vSize = 4;
        blank.mask.assign(16, 0);
        siReachedBlocks(blank, 0, 0, 2, 2, 2, 2, got);
        check(std::count(std::begin(got), std::end(got), 0) == 4, "an empty mask reaches no block at all");

        SISlice degenerate;
        siReachedBlocks(degenerate, 0, 0, 2, 2, 2, 2, got);
        check(got.size() == 4, "a degenerate mask is refused rather than read");
        siReachedBlocks(blank, 0, 0, 0, 0, 2, 2, got);
        check(got.empty(), "an empty block grid yields an empty answer");
    }

    std::printf("sharing: siSameSlice\n");
    {
        SISlice a; a.depth = 5; a.uMin = 10; a.vMin = 20; a.uStep = 2; a.vStep = 2;
        for (int i = 0; i < 50; ++i) { paint(a, 10 + 2 * i, 20 + 2 * (i % 7)); }
        SISlice b = a;
        check(siSameSlice(a, b), "a copy is the same slice");
        paint(b, 10, 20, 0);
        check(!siSameSlice(a, b), "erasing one voxel makes it differ");
        paint(b, 10, 20, 1);
        check(siSameSlice(a, b), "painting it back makes it the same again");
        SISlice c = a; c.depth = 6;
        check(!siSameSlice(a, c), "the same mask at another depth differs");
        SISlice d = a; d.reserveIndex(-1, -1);
        check(!siSameSlice(a, d), "the same content in a grown box differs: it is laid out differently");
        SISlice e, f;
        check(siSameSlice(e, f), "two empty slices are the same");
    }

    std::printf("\n%s\n", failures == 0 ? "ALL PASSED" : "THERE WERE FAILURES");
    return failures != 0;
}
