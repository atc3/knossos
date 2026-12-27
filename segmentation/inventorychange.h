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

/* What one edit did to each object, worked out from the blocks it changed.
 *
 * The inventory lists objects as a scan found them, and edits change them afterwards: a
 * stroke grows one object and eats into another, a fill or an erase removes one, a watershed
 * cuts one into pieces, an undo puts any of it back. Keeping the list right by having each
 * tool report what it did is how it drifted out of step: the brush never reported anything,
 * so a row painted over kept its old size, and no tool reported a new object at all. What
 * every edit does have to do is record each block before it first changes it, or it could
 * not be undone (undostack.h). So the list is kept right from those records instead: when an
 * undo step closes, each block it recorded is compared with that block as it is now, and the
 * difference is what the edit did, whichever tool did it.
 *
 * This header is that comparison, free of Qt and of the loader so it can be tested on its
 * own (tests/inventorychange_test.cpp). Applying it to the list is objectinventory.cpp's.
 *
 * Everything is measured the way the scan measures it (inventoryaccumulator.h), so a row a
 * scan found plus what edits did to it adds up to what a rescan would find: voxels, the sum
 * of their coordinates, and faces between unlike voxels inside a block, never across one.
 * In magnification-1 units, as integers: a voxel of a coarser level counts as the
 * magnification-1 voxels it covers, a face as the magnification-1 faces. */

#include "segmentation/inventoryaccumulator.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <unordered_map>
#include <vector>

namespace objinv {

struct Change {
    std::int64_t voxels{0};  // gained minus lost
    std::int64_t sum[3]{};   // of magnification-1 coordinates, gained minus lost
    std::int64_t faces[3]{}; // exposed faces inside blocks, by the axis they face along
    bool gained{false};      // some voxel became this id
    bool lost{false};        // some voxel of this id became something else
    // the box of what was gained, in magnification-1 coordinates; empty unless gained
    std::int32_t gainMin[3]{std::numeric_limits<std::int32_t>::max(), std::numeric_limits<std::int32_t>::max(), std::numeric_limits<std::int32_t>::max()};
    std::int32_t gainMax[3]{std::numeric_limits<std::int32_t>::min(), std::numeric_limits<std::int32_t>::min(), std::numeric_limits<std::int32_t>::min()};
    /* A gained voxel to jump to, chosen as the scan chooses one: nearest the middle of what
     * was gained in the block that gained the most. gainRepVoxels is that block's count. */
    std::int32_t gainRep[3]{};
    std::uint64_t gainRepVoxels{0};
    /* The same for what was lost: its box, and a lost voxel chosen the same way. An undo
     * gives back what the edit took (reversed()), and an object that comes back that way may
     * have no row to come back to — a rescan in between did not find it — so these are what
     * a new one is made from. */
    std::int32_t lostMin[3]{std::numeric_limits<std::int32_t>::max(), std::numeric_limits<std::int32_t>::max(), std::numeric_limits<std::int32_t>::max()};
    std::int32_t lostMax[3]{std::numeric_limits<std::int32_t>::min(), std::numeric_limits<std::int32_t>::min(), std::numeric_limits<std::int32_t>::min()};
    std::int32_t lostRep[3]{};
    std::uint64_t lostRepVoxels{0};

    // Adds another change in: `sign` -1 takes it back out. Only an addition widens the boxes
    // or offers jump targets; taking a change out leaves them, as they stay true enough.
    void add(const Change & other, const int sign = 1) {
        voxels += sign * other.voxels;
        for (int a = 0; a < 3; ++a) {
            sum[a] += sign * other.sum[a];
            faces[a] += sign * other.faces[a];
        }
        if (sign > 0) {
            gained = gained || other.gained;
            lost = lost || other.lost;
            for (int a = 0; a < 3; ++a) {
                gainMin[a] = std::min(gainMin[a], other.gainMin[a]);
                gainMax[a] = std::max(gainMax[a], other.gainMax[a]);
                lostMin[a] = std::min(lostMin[a], other.lostMin[a]);
                lostMax[a] = std::max(lostMax[a], other.lostMax[a]);
            }
            offerRep(other.gainRep, other.gainRepVoxels);
            offerLostRep(other.lostRep, other.lostRepVoxels);
        }
    }
    void offerRep(const std::int32_t (& candidate)[3], const std::uint64_t blockVoxels) {
        offer(gainRep, gainRepVoxels, candidate, blockVoxels);
    }
    void offerLostRep(const std::int32_t (& candidate)[3], const std::uint64_t blockVoxels) {
        offer(lostRep, lostRepVoxels, candidate, blockVoxels);
    }
private:
    static void offer(std::int32_t (& rep)[3], std::uint64_t & repVoxels, const std::int32_t (& candidate)[3], const std::uint64_t blockVoxels) {
        if (blockVoxels == 0) {
            return;
        }
        if (blockVoxels > repVoxels || (blockVoxels == repVoxels && std::lexicographical_compare(candidate, candidate + 3, rep, rep + 3))) {
            repVoxels = blockVoxels;
            std::copy(candidate, candidate + 3, rep);
        }
    }
};

/* A change taken back out, as a change of its own: what an undo does. What was lost is
 * gained and the other way round, boxes and jump targets included. */
inline Change reversed(const Change & c) {
    Change r;
    r.voxels = -c.voxels;
    for (int a = 0; a < 3; ++a) {
        r.sum[a] = -c.sum[a];
        r.faces[a] = -c.faces[a];
        r.gainMin[a] = c.lostMin[a];
        r.gainMax[a] = c.lostMax[a];
        r.lostMin[a] = c.gainMin[a];
        r.lostMax[a] = c.gainMax[a];
        r.gainRep[a] = c.lostRep[a];
        r.lostRep[a] = c.gainRep[a];
    }
    r.gained = c.lost;
    r.lost = c.gained;
    r.gainRepVoxels = c.lostRepVoxels;
    r.lostRepVoxels = c.gainRepVoxels;
    return r;
}
using Changes = std::unordered_map<std::uint64_t, Change>;

namespace detail {
struct BlockStats {
    std::int64_t gained{0}, lost{0};
    std::int64_t gainSum[3]{}, lostSum[3]{};// of in-block voxel indices
    std::int64_t faces[3]{};                // in voxel faces at this level
    int lo[3]{std::numeric_limits<int>::max(), std::numeric_limits<int>::max(), std::numeric_limits<int>::max()};
    int hi[3]{std::numeric_limits<int>::min(), std::numeric_limits<int>::min(), std::numeric_limits<int>::min()};
    int best[3]{};
    double bestDist2{std::numeric_limits<double>::max()};
    // the same for the voxels lost
    int lostLo[3]{std::numeric_limits<int>::max(), std::numeric_limits<int>::max(), std::numeric_limits<int>::max()};
    int lostHi[3]{std::numeric_limits<int>::min(), std::numeric_limits<int>::min(), std::numeric_limits<int>::min()};
    int lostBest[3]{};
    double lostBestDist2{std::numeric_limits<double>::max()};
};

/* The few ids a block's changes involve, by voxel value. A changed voxel touches up to a
 * dozen pairs of neighbours, nearly always among the same two or three ids, so the last few
 * looked up are kept to hand; the map's nodes never move, so the pointers stay good. */
class StatsByValue {
public:
    BlockStats & operator[](const std::uint64_t key) {
        for (auto & slot : recent) {
            if (slot.stats != nullptr && slot.key == key) {
                return *slot.stats;
            }
        }
        auto & stats = map[key];
        recent[next] = {key, &stats};
        next = (next + 1) % recent.size();
        return stats;
    }
    std::unordered_map<std::uint64_t, BlockStats> map;
private:
    struct Slot { std::uint64_t key{0}; BlockStats * stats{nullptr}; };
    std::array<Slot, 4> recent{};
    std::size_t next{0};
};

template<typename V>
std::uint64_t keyOf(const V v) { return static_cast<std::uint64_t>(v); }
}

/* Folds what changed in one block into `out`, by id.
 *
 * `before` and `after` are the block's voxels, [z][y][x], in whatever form the block holds
 * them — `decode` turns one into its id, and `background` is the background as a voxel, so
 * that nothing but the final tally needs decoding. `changed` is scratch, kept by the caller
 * so its storage carries over from block to block.
 *
 * Faces: one counts wherever a voxel of an object meets a voxel of anything else inside the
 * block, as the scan counts them. Only pairs with a changed voxel at one end or both can have
 * changed, so only those are visited, each ordered pair once: from its changed end, or from
 * the first end when both changed. */
template<typename V, typename Decode>
void diffBlock(const V * const before, const V * const after, const CubeGeometry & geom, const V background,
               const Decode & decode, Changes & out, std::vector<std::uint32_t> & changed) {
    if (before == nullptr || after == nullptr || !geom.sane()) {
        return;
    }
    const auto n = geom.voxelCount();
    changed.clear();
    for (std::size_t i = 0; i < n; ++i) {
        if (before[i] != after[i]) {
            changed.push_back(static_cast<std::uint32_t>(i));
        }
    }
    if (changed.empty()) {
        return;
    }
    const int sx = geom.shape[0], sy = geom.shape[1], sz = geom.shape[2];
    const std::size_t stride[3]{1, static_cast<std::size_t>(sx), static_cast<std::size_t>(sx) * static_cast<std::size_t>(sy)};
    const int extent[3]{sx, sy, sz};
    detail::StatsByValue stats;
    const auto face = [&](const V fromBefore, const V toBefore, const V fromAfter, const V toAfter, const int axis) {
        if (fromBefore != background && fromBefore != toBefore) {
            --stats[detail::keyOf(fromBefore)].faces[axis];
        }
        if (fromAfter != background && fromAfter != toAfter) {
            ++stats[detail::keyOf(fromAfter)].faces[axis];
        }
    };
    for (const auto i : changed) {
        const int at[3]{static_cast<int>(i % stride[1]), static_cast<int>((i / stride[1]) % static_cast<std::size_t>(sy)), static_cast<int>(i / stride[2])};
        const auto was = before[i], now = after[i];
        if (was != background) {
            auto & s = stats[detail::keyOf(was)];
            ++s.lost;
            for (int a = 0; a < 3; ++a) {
                s.lostSum[a] += at[a];
                s.lostLo[a] = std::min(s.lostLo[a], at[a]);
                s.lostHi[a] = std::max(s.lostHi[a], at[a]);
            }
        }
        if (now != background) {
            auto & s = stats[detail::keyOf(now)];
            ++s.gained;
            for (int a = 0; a < 3; ++a) {
                s.gainSum[a] += at[a];
                s.lo[a] = std::min(s.lo[a], at[a]);
                s.hi[a] = std::max(s.hi[a], at[a]);
            }
        }
        for (int a = 0; a < 3; ++a) {
            for (const int dir : {-1, 1}) {
                const int to = at[a] + dir;
                if (to < 0 || to >= extent[a]) {
                    continue;// across the block's edge: the scan does not count it either
                }
                const auto j = dir < 0 ? i - stride[a] : i + stride[a];
                const bool neighbourChanged = before[j] != after[j];
                face(was, before[j], now, after[j], a);// this voxel's side of the pair
                if (!neighbourChanged) {
                    face(before[j], was, after[j], now, a);// the neighbour's side, which nothing else visits
                }
            }
        }
    }
    /* The jump target, per id: the gained voxel nearest the middle of what it gained here.
     * And the lost voxel nearest the middle of what it lost, for an undo to jump to. */
    const auto nearer = [&geom](const int (& at)[3], const std::int64_t (& sum)[3], const std::int64_t count, int (& best)[3], double & bestDist2) {
        double d2 = 0;
        for (int a = 0; a < 3; ++a) {
            const auto d = (at[a] - static_cast<double>(sum[a]) / static_cast<double>(count)) * geom.nmPerVoxel[a];
            d2 += d * d;
        }
        if (d2 < bestDist2 || (d2 == bestDist2 && std::lexicographical_compare(at, at + 3, best, best + 3))) {
            bestDist2 = d2;
            std::copy(at, at + 3, best);
        }
    };
    for (const auto i : changed) {
        const auto was = before[i], now = after[i];
        const int at[3]{static_cast<int>(i % stride[1]), static_cast<int>((i / stride[1]) % static_cast<std::size_t>(sy)), static_cast<int>(i / stride[2])};
        if (now != background) {
            auto & s = stats[detail::keyOf(now)];
            nearer(at, s.gainSum, s.gained, s.best, s.bestDist2);
        }
        if (was != background) {
            auto & s = stats[detail::keyOf(was)];
            nearer(at, s.lostSum, s.lost, s.lostBest, s.lostBestDist2);
        }
    }
    const std::int64_t weight = static_cast<std::int64_t>(geom.step[0]) * geom.step[1] * geom.step[2];
    for (const auto & [key, s] : stats.map) {
        auto & c = out[decode(static_cast<V>(key))];
        c.voxels += weight * (s.gained - s.lost);
        for (int a = 0; a < 3; ++a) {
            const std::int64_t patch = static_cast<std::int64_t>(geom.step[(a + 1) % 3]) * geom.step[(a + 2) % 3];
            c.sum[a] += weight * ((s.gained - s.lost) * geom.origin[a] + geom.step[a] * (s.gainSum[a] - s.lostSum[a]));
            c.faces[a] += patch * s.faces[a];
        }
        c.lost = c.lost || s.lost != 0;
        if (s.lost != 0) {
            std::int32_t rep[3];
            for (int a = 0; a < 3; ++a) {
                c.lostMin[a] = std::min(c.lostMin[a], geom.origin[a] + geom.step[a] * s.lostLo[a]);
                c.lostMax[a] = std::max(c.lostMax[a], geom.origin[a] + geom.step[a] * s.lostHi[a]);
                rep[a] = geom.origin[a] + geom.step[a] * s.lostBest[a];
            }
            c.offerLostRep(rep, static_cast<std::uint64_t>(s.lost));
        }
        if (s.gained != 0) {
            c.gained = true;
            std::int32_t rep[3];
            for (int a = 0; a < 3; ++a) {
                c.gainMin[a] = std::min(c.gainMin[a], geom.origin[a] + geom.step[a] * s.lo[a]);
                c.gainMax[a] = std::max(c.gainMax[a], geom.origin[a] + geom.step[a] * s.hi[a]);
                rep[a] = geom.origin[a] + geom.step[a] * s.best[a];
            }
            c.offerRep(rep, static_cast<std::uint64_t>(s.gained));
        }
    }
}

// Whether any voxel of the block holds `want`.
template<typename V>
bool holds(const V * const voxels, const std::size_t n, const V want) {
    return voxels != nullptr && std::find(voxels, voxels + n, want) != voxels + n;
}

/* The voxel of `want` nearest `near` (magnification-1 coordinates) that the edit left alone:
 * `want` both before and after. For a row whose jump target the edit took away — one that
 * was there before the edit stays there if the edit is undone, where a voxel the edit added
 * would not. */
template<typename V>
bool keptVoxelNear(const V * const before, const V * const after, const CubeGeometry & geom, const V want,
                   const std::int32_t (& near)[3], std::int32_t (& found)[3]) {
    if (before == nullptr || after == nullptr || !geom.sane()) {
        return false;
    }
    double best = std::numeric_limits<double>::max();
    std::size_t i = 0;
    for (int z = 0; z < geom.shape[2]; ++z)
    for (int y = 0; y < geom.shape[1]; ++y)
    for (int x = 0; x < geom.shape[0]; ++x, ++i) {
        if (after[i] != want || before[i] != want) {
            continue;
        }
        const int at[3]{x, y, z};
        double d2 = 0;
        std::int32_t g[3];
        for (int a = 0; a < 3; ++a) {
            g[a] = geom.origin[a] + geom.step[a] * at[a];
            const auto d = static_cast<double>(g[a] - near[a]) * geom.nmPerVoxel[a] / std::max(1, geom.step[a]);
            d2 += d * d;
        }
        if (d2 < best) {
            best = d2;
            std::copy(g, g + 3, found);
        }
    }
    return best != std::numeric_limits<double>::max();
}

/* A row the scan found, with what edits since have done to it. `voxelRatio` is how many
 * magnification-1 voxels one voxel of the scan's level covers, `faceRatio[a]` the same for a
 * face along axis a — 1 for a scan at magnification 1, where this is exact. */
inline Record adjusted(const Record & base, const Change & since, const double voxelRatio, const double (& faceRatio)[3]) {
    auto r = base;
    const auto voxels = static_cast<double>(base.voxels) + static_cast<double>(since.voxels) / voxelRatio;
    r.voxels = voxels <= 0 ? 0 : static_cast<std::uint64_t>(std::llround(voxels));
    for (int a = 0; a < 3; ++a) {
        r.sum[a] = r.voxels == 0 ? 0 : base.sum[a] + static_cast<std::int64_t>(std::llround(static_cast<double>(since.sum[a]) / voxelRatio));
        const auto faces = static_cast<double>(base.faces[a]) + static_cast<double>(since.faces[a]) / faceRatio[a];
        r.faces[a] = faces <= 0 ? 0 : static_cast<std::uint64_t>(std::llround(faces));
        if (since.gained) {
            r.bboxMin[a] = std::min(r.bboxMin[a], since.gainMin[a]);
            r.bboxMax[a] = std::max(r.bboxMax[a], since.gainMax[a]);
        }
    }
    return r;
}

// A row for an object the list did not have, made from what it gained: magnification-1 units.
inline Record recordFrom(const std::uint64_t id, const Change & c) {
    Record r;
    r.id = id;
    r.voxels = c.voxels <= 0 ? 0 : static_cast<std::uint64_t>(c.voxels);
    r.measures = Measure::Faces;// every voxel of it was gained, so every face of it is counted
    for (int a = 0; a < 3; ++a) {
        r.sum[a] = c.sum[a];
        r.faces[a] = c.faces[a] <= 0 ? 0 : static_cast<std::uint64_t>(c.faces[a]);
        r.bboxMin[a] = c.gainMin[a];
        r.bboxMax[a] = c.gainMax[a];
        r.rep[a] = c.gainRep[a];
    }
    r.bestCubeVoxels = static_cast<std::uint32_t>(std::min<std::uint64_t>(c.gainRepVoxels, std::numeric_limits<std::uint32_t>::max()));
    return r;
}

// Adds a change to, or with `sign` -1 takes one from, a row kept in magnification-1 units.
inline void applyTo(Record & r, const Change & c, const int sign) {
    const auto clampAdd = [](const std::uint64_t base, const std::int64_t delta) {
        const auto v = static_cast<std::int64_t>(base) + delta;
        return v <= 0 ? std::uint64_t{0} : static_cast<std::uint64_t>(v);
    };
    r.voxels = clampAdd(r.voxels, sign * c.voxels);
    for (int a = 0; a < 3; ++a) {
        r.sum[a] = r.voxels == 0 ? 0 : r.sum[a] + sign * c.sum[a];
        r.faces[a] = clampAdd(r.faces[a], sign * c.faces[a]);
        if (sign > 0 && c.gained) {
            r.bboxMin[a] = std::min(r.bboxMin[a], c.gainMin[a]);
            r.bboxMax[a] = std::max(r.bboxMax[a], c.gainMax[a]);
        }
    }
}

/* Makes `change` take a row scanned at a coarse level to no voxels and no faces: `base` as
 * the scan tallied it, `since` the edits already added (adjusted()). Only ever adds loss, so a
 * change that already reaches none is left as it is, and taking it back out with add(…, -1)
 * restores the row exactly. */
inline void takeToNone(Change & change, const Record & base, const Change & since, const double voxelRatio, const double (& faceRatio)[3]) {
    const auto toNone = [](const std::uint64_t scanUnits, const double ratio, const std::int64_t sinceUnits) {
        return -static_cast<std::int64_t>(std::ceil(static_cast<double>(scanUnits) * ratio)) - sinceUnits;
    };
    change.voxels = std::min(change.voxels, toNone(base.voxels, voxelRatio, since.voxels));
    for (int a = 0; a < 3; ++a) {
        change.faces[a] = std::min(change.faces[a], toNone(base.faces[a], faceRatio[a], since.faces[a]));
    }
}

/* Lays a block painted at another level over a block being scanned, where the painting
 * changed it. `voxels` is the scanned block (shape `shape`, origin `o`, voxel step `step`, in
 * magnification-1 units); `painted` the other level's block, the same shape, at origin `base`
 * with voxel step `s`; `from`–`to` the scanned block's voxels it covers.
 *
 * The painted block holds the whole block at its level: the strokes and everything the
 * strokes did not touch. Laid over whole, as it used to be, the untouched part replaced
 * this level's voxels with the other level's, so one stroke at 2× moved the count of every
 * object in a 256³ region of a 1× list, and the same at a coarse level for painting at 1×.
 *
 * Which of its voxels were painted is not recorded, but where the painting left a voxel as
 * it was, its value is still among the finer voxels it stands for: a magnification is made
 * by sampling or by majority, and either picks one of them. So a stored voxel is kept where
 * the voxels covering it at the other level still include its value, and takes the painted
 * one where they do not. Exact away from the strokes; along their edges a voxel painted
 * the colour of a neighbour can be missed. With nothing stored, the painting is all there
 * is, and is laid whole. */
template<typename V>
void overlayPaintedLevel(std::vector<V> & voxels, const std::vector<V> & painted,
                         const std::int32_t (& shape)[3], const std::int32_t (& o)[3], const std::int32_t (& step)[3],
                         const std::int32_t (& base)[3], const std::int32_t (& s)[3],
                         const std::int32_t (& from)[3], const std::int32_t (& to)[3], const bool stored) {
    const auto here = [&](const std::int32_t x, const std::int32_t y, const std::int32_t z) -> V & {
        return voxels[(static_cast<std::size_t>(z) * shape[1] + y) * shape[0] + x];
    };
    const auto there = [&](const std::int32_t x, const std::int32_t y, const std::int32_t z) {
        return painted[(static_cast<std::size_t>(z) * shape[1] + y) * shape[0] + x];
    };
    const bool coarser = s[0] >= step[0] && s[1] >= step[1] && s[2] >= step[2];
    if (coarser) {
        // each painted voxel stands for a box of this block's voxels; it replaces them all, or none
        std::int32_t pFrom[3], pTo[3];
        for (int a = 0; a < 3; ++a) {
            pFrom[a] = (o[a] + from[a] * step[a] - base[a]) / s[a];
            pTo[a] = (o[a] + to[a] * step[a] - base[a]) / s[a];
        }
        for (std::int32_t pz = pFrom[2]; pz <= pTo[2]; ++pz)
        for (std::int32_t py = pFrom[1]; py <= pTo[1]; ++py)
        for (std::int32_t px = pFrom[0]; px <= pTo[0]; ++px) {
            const std::int32_t p[3]{px, py, pz};
            std::int32_t lo[3], hi[3];// this block's voxels inside that painted one
            for (int a = 0; a < 3; ++a) {
                lo[a] = std::max(from[a], (base[a] + p[a] * s[a] - o[a] + step[a] - 1) / step[a]);
                hi[a] = std::min(to[a], (base[a] + (p[a] + 1) * s[a] - 1 - o[a]) / step[a]);
            }
            const auto value = there(px, py, pz);
            bool keep = false;
            for (std::int32_t z = lo[2]; stored && !keep && z <= hi[2]; ++z)
            for (std::int32_t y = lo[1]; !keep && y <= hi[1]; ++y)
            for (std::int32_t x = lo[0]; !keep && x <= hi[0]; ++x) {
                keep = here(x, y, z) == value;
            }
            if (keep) {
                continue;
            }
            for (std::int32_t z = lo[2]; z <= hi[2]; ++z)
            for (std::int32_t y = lo[1]; y <= hi[1]; ++y)
            for (std::int32_t x = lo[0]; x <= hi[0]; ++x) {
                here(x, y, z) = value;
            }
        }
        return;
    }
    // finer: each of this block's voxels stands for a box of painted ones
    std::int32_t q[3];
    for (int a = 0; a < 3; ++a) {
        q[a] = std::max(1, step[a] / std::max(1, s[a]));
    }
    for (std::int32_t z = from[2]; z <= to[2]; ++z)
    for (std::int32_t y = from[1]; y <= to[1]; ++y)
    for (std::int32_t x = from[0]; x <= to[0]; ++x) {
        const std::int32_t g[3]{o[0] + x * step[0], o[1] + y * step[1], o[2] + z * step[2]};
        std::int32_t p[3], pEnd[3];
        for (int a = 0; a < 3; ++a) {
            p[a] = (g[a] - base[a]) / s[a];
            pEnd[a] = std::min(shape[a], p[a] + q[a]);
        }
        auto & voxel = here(x, y, z);
        bool keep = false;
        for (std::int32_t pz = p[2]; stored && !keep && pz < pEnd[2]; ++pz)
        for (std::int32_t py = p[1]; !keep && py < pEnd[1]; ++py)
        for (std::int32_t px = p[0]; !keep && px < pEnd[0]; ++px) {
            keep = there(px, py, pz) == voxel;
        }
        if (!keep) {
            voxel = there(p[0], p[1], p[2]);// the painted voxel at the same place, as a sample would take
        }
    }
}

}
