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

#include "skeletonwatershedrun.h"

#include "annotation/annotation.h"
#include "dataset.h"
#include "loader.h"
#include "segmentation/blocktour.h"
#include "segmentation/cubeloader.h"
#include "segmentation/labelonlyloading.h"
#include "segmentation/objectinventory.h"
#include "segmentation/segmentation.h"
#include "segmentation/skeletonwatershed.h"
#include "segmentation/undostack.h"
#include "skeleton/node.h"
#include "skeleton/skeletonizer.h"
#include "skeleton/tree.h"
#include "stateInfo.h"
#include "viewer.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QElapsedTimer>
#include <QMessageBox>
#include <QProgressDialog>
#include <QStringList>
#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace {

/* Above this many voxels in the region, an object is split at half resolution, as the offline
 * script does above its BIG_BOX_VOXELS (3e8 there, sized for a 16 GB cluster job). The split
 * holds 6 bytes a voxel — the labels and the depth — plus the flood's heap, so this is
 * roughly a 400 MB ceiling, which a laptop can spare for a moment. */
constexpr std::size_t BIG_BOX_VOXELS = 60'000'000;
// apply_knossos_skeleton_splits.py's BOX_PAD: its box is the object's grown by this
constexpr int OFFLINE_BOX_PAD = 32;
// Past this even the binned split is refused: the object is most of a dataset.
constexpr std::size_t REFUSE_BOX_VOXELS = 8 * BIG_BOX_VOXELS;
// A safety net on the block search, far above anything the voxel cap allows.
constexpr std::size_t MAX_EXTENT_BLOCKS = 20000;

int floorDiv(const int a, const int b) {
    return blocktour::floorDiv(a, b);
}

struct Box {
    int lo[3]{0, 0, 0}, hi[3]{0, 0, 0};// inclusive, voxels of the working magnification
    bool any{false};
    bool empty() const { return !any; }
    void add(const int x, const int y, const int z) {
        const int v[3]{x, y, z};
        for (int a = 0; a < 3; ++a) {
            lo[a] = any ? std::min(lo[a], v[a]) : v[a];
            hi[a] = any ? std::max(hi[a], v[a]) : v[a];
        }
        any = true;
    }
    std::size_t voxels(const int margin) const {
        std::size_t n = 1;
        for (int a = 0; a < 3; ++a) {
            n *= static_cast<std::size_t>(hi[a] - lo[a] + 1 + 2 * margin);
        }
        return n;
    }
};

/* The volume as this run sees it: the label layer at the magnification being painted at,
 * clipped to the movement area. "Working" coordinates are voxels of that magnification. */
struct Volume {
    std::size_t layerId{0};
    const Dataset * layer{nullptr};
    int step[3]{1, 1, 1};
    Coordinate areaMin, areaMax;// global, inclusive
    std::uint64_t background{0};

    Coordinate toGlobal(const int x, const int y, const int z) const { return {x * step[0], y * step[1], z * step[2]}; }
    void toWorking(const Coordinate & g, int (& w)[3]) const { w[0] = g.x / step[0]; w[1] = g.y / step[1]; w[2] = g.z / step[2]; }
    bool inArea(const Coordinate & g) const {
        return g.x >= areaMin.x && g.y >= areaMin.y && g.z >= areaMin.z && g.x <= areaMax.x && g.y <= areaMax.y && g.z <= areaMax.z;
    }
    Coordinate cubeExtent() const { return layer->scaleFactor.componentMul(layer->cubeShape); }
    // a block's global region, clipped to the area; false when they do not meet
    bool blockRegion(const CoordOfCube & b, Coordinate & first, Coordinate & last) const {
        const auto origin = layer->cube2global(b);
        const auto end = origin + cubeExtent() - 1;
        first = {std::max(origin.x, areaMin.x), std::max(origin.y, areaMin.y), std::max(origin.z, areaMin.z)};
        last = {std::min(end.x, areaMax.x), std::min(end.y, areaMax.y), std::min(end.z, areaMax.z)};
        return first.x <= last.x && first.y <= last.y && first.z <= last.z;
    }
    std::vector<CoordOfCube> blocksOf(const Coordinate & first, const Coordinate & last) const {
        const Coordinate f{std::max(first.x, areaMin.x), std::max(first.y, areaMin.y), std::max(first.z, areaMin.z)};
        const Coordinate l{std::min(last.x, areaMax.x), std::min(last.y, areaMax.y), std::min(last.z, areaMax.z)};
        std::vector<CoordOfCube> out;
        if (f.x > l.x || f.y > l.y || f.z > l.z) {
            return out;
        }
        const auto b0 = layer->global2cube(f);
        const auto b1 = layer->global2cube(l);
        for (int z = b0.z; z <= b1.z; ++z)
        for (int y = b0.y; y <= b1.y; ++y)
        for (int x = b0.x; x <= b1.x; ++x) {
            out.push_back(CoordOfCube{x, y, z});
        }
        return out;
    }
};

/* Events while the run waits on the loader or the split, user input included while the
 * progress dialog is up. It is application modal then, so the only input that reaches
 * anything is the dialog's own: its Cancel button and Esc. Input used to be left out
 * throughout, which held a click on Cancel in the queue until the run was over, so Cancel
 * never cancelled anything.
 *
 * Cancel hides the dialog, and with it the modality, while the run still waits for the split
 * to stop. Input waits from then on: it went to the main window, where ⌘Z undid the run's
 * newest object under it, a second Watershed started inside this one, and . or , moved the
 * loader. */
void pumpEvents(const QProgressDialog & progress, const int ms) {
    QCoreApplication::processEvents(progress.isVisible() ? QEventLoop::AllEvents : QEventLoop::ExcludeUserInputEvents, ms);
}

/* Visits blocks once each is in memory, moving the loader to the ones that are not — the
 * same supercube-at-a-time tour Inventory::eraseObject() makes (blocktour.h). */
struct Tour {
    const Volume & vol;
    QProgressDialog & progress;
    bool cancelled{false};

    bool resident(const CoordOfCube & b) const { return residentCubePointer(vol.layerId, b) != nullptr; }

    bool awaitMove() {
        QElapsedTimer waited;
        waited.start();
        while (!Loader::Controller::singleton().isFinished() && waited.elapsed() < 30000) {
            pumpEvents(progress, 20);
            if (progress.wasCanceled()) {
                return false;
            }
        }
        return true;
    }

    // Returns the blocks that would not load. Sets `cancelled` and stops if asked to.
    std::vector<CoordOfCube> visit(const std::vector<CoordOfCube> & blocks, const std::function<void(const CoordOfCube &)> & fn) {
        std::vector<CoordOfCube> missing;
        std::vector<blocktour::Block> elsewhere;
        for (const auto & b : blocks) {
            if (resident(b)) {
                fn(b);
            } else {
                elsewhere.push_back({b.x, b.y, b.z});
            }
        }
        if (elsewhere.empty()) {
            return missing;
        }
        const auto extent = vol.cubeExtent();
        const int extentA[3]{extent.x, extent.y, extent.z};
        const auto M = std::max(1, ::state->M);
        const auto here = vol.layer->global2cube(::state->viewerState->currentPosition);
        auto tour = blocktour::plan(elsewhere, M, extentA);
        for (auto & window : tour) {
            blocktour::Block nearer;
            if (blocktour::centreNearest(window.blocks, {here.x, here.y, here.z}, M, extentA, nearer)) {
                window.centre = nearer;
            }
        }
        for (const auto & window : tour) {
            pumpEvents(progress, 5);
            if (progress.wasCanceled()) {
                cancelled = true;
                return missing;
            }
            const bool all = std::all_of(std::begin(window.blocks), std::end(window.blocks), [&](const blocktour::Block & b){
                return resident(CoordOfCube{b[0], b[1], b[2]});
            });
            if (!all) {
                auto only = std::make_shared<std::unordered_set<CoordOfCube>>();
                for (const auto & b : window.blocks) {
                    only->insert(CoordOfCube{b[0], b[1], b[2]});
                }
                const auto centre = vol.layer->cube2global(CoordOfCube{window.centre[0], window.centre[1], window.centre[2]}) + extent / 2;
                Loader::Controller::singleton().startLoading(centre, USERMOVE_NEUTRAL, {}, std::move(only));
                if (!awaitMove()) {
                    cancelled = true;
                    return missing;
                }
            }
            for (const auto & b : window.blocks) {
                const CoordOfCube cube{b[0], b[1], b[2]};
                if (resident(cube)) {
                    fn(cube);
                } else {
                    missing.push_back(cube);
                }
            }
        }
        return missing;
    }
};

// One tree, as read from the annotation and the volume.
struct TreeRec {
    std::uint64_t treeId{0};
    std::size_t order{0};                   // in the annotation
    std::vector<Coordinate> pos;            // global, node order
    std::vector<std::vector<int>> targets;  // edges leaving each node
    std::vector<std::optional<std::uint64_t>> labels;// under each node; none where unreadable
    bool read{false};
    bool assigned{false};                   // to a group
    std::uint64_t label{0};                 // most common non-background id; 0 for none
    std::size_t unreadable{0};
    QString hash;
    QVariantHash props;
    bool selected{false};
    bool doneUnchanged() const {
        return props.value(skelwsprop::Status).toString() == skelwsprop::Done && props.value(skelwsprop::Nodes).toString() == hash;
    }
};

// A merged object is one object; an id outside any is its own.
struct ObjectKey {
    bool merged{false};
    std::uint64_t value{0};
    bool operator==(const ObjectKey & o) const { return merged == o.merged && value == o.value; }
    bool operator<(const ObjectKey & o) const { return merged != o.merged ? merged < o.merged : value < o.value; }
};

ObjectKey keyOf(const std::uint64_t label) {
    if (const auto index = Segmentation::singleton().objectIndexOfSubobject(label)) {
        return {true, *index};
    }
    return {false, label};
}

std::unordered_set<std::uint64_t> idsOf(const ObjectKey & key) {
    if (!key.merged) {
        return {key.value};
    }
    const auto ids = Segmentation::singleton().subobjectIdsOfObject(key.value);
    return {std::begin(ids), std::end(ids)};
}

// The id under most of the tree's nodes, from its labels; ties go to the id met first in node order.
void settleLabel(TreeRec & t, const std::uint64_t background) {
    t.read = true;
    t.unreadable = 0;
    std::vector<std::pair<std::uint64_t, std::size_t>> counts;// in order of first appearance
    for (const auto & l : t.labels) {
        if (!l) {
            ++t.unreadable;
            continue;
        }
        if (*l == background) {
            continue;
        }
        auto it = std::find_if(std::begin(counts), std::end(counts), [&](const auto & c){ return c.first == *l; });
        if (it == std::end(counts)) {
            counts.emplace_back(*l, 1);
        } else {
            ++it->second;
        }
    }
    t.label = 0;
    std::size_t best = 0;
    for (const auto & [id, n] : counts) {
        if (n > best) {
            best = n;
            t.label = id;
        }
    }
}

/* Reads the id under every node of `trees`, touring to the blocks that are not in memory,
 * and takes each tree's most common non-background id. Ties go to the id met first in node
 * order (Counter.most_common's answer for the offline script, whose node order is a set's). */
bool readLabels(const std::vector<TreeRec *> & trees, const Volume & vol, Tour & tour) {
    std::map<std::tuple<int, int, int>, std::vector<std::pair<TreeRec *, std::size_t>>> byBlock;
    for (auto * t : trees) {
        t->labels.assign(t->pos.size(), std::nullopt);
        for (std::size_t i = 0; i < t->pos.size(); ++i) {
            if (vol.inArea(t->pos[i])) {
                const auto b = vol.layer->global2cube(t->pos[i]);
                byBlock[{b.x, b.y, b.z}].emplace_back(t, i);
            }
        }
    }
    std::vector<CoordOfCube> blocks;
    for (const auto & [b, nodes] : byBlock) {
        blocks.push_back(CoordOfCube{std::get<0>(b), std::get<1>(b), std::get<2>(b)});
    }
    tour.visit(blocks, [&](const CoordOfCube & b){
        for (const auto & [t, i] : byBlock[{b.x, b.y, b.z}]) {
            t->labels[i] = readLayerVoxel(t->pos[i], vol.layerId);
        }
    });
    if (tour.cancelled) {
        return false;
    }
    for (auto * t : trees) {
        settleLabel(*t, vol.background);
    }
    return true;
}

/* Keeps those of `trees` that are on the object (`ids`), reading as few of their nodes as it
 * takes to tell. Those kept are read in full. False when cancelled.
 *
 * A tree is on an object when one of the object's ids is the most common id under its nodes,
 * ties going to the id met first in node order (settleLabel). The object lies wholly inside
 * `box`, so the nodes inside it give the object's ids their final counts, and a tree with
 * none of them on the object is dropped at once. (A separate piece of the same id that the
 * extent search never reached is not counted: it is outside the region, so no seed can be
 * placed on it.) The rest of the tree is then read in node
 * order, in batches doubling from one node, until another id is seen to beat the object's
 * best (more nodes, or as many met earlier) or there is nothing left to read.
 *
 * Every nearby tree used to be read in full. A tree of one node per vesicle has nodes all over
 * the dataset and one on nearly every vesicle, so a run on any of them toured the loader across
 * the whole volume: 22–24 moves per run on a user's annotation. Its first node, on another
 * vesicle, beats the object's one node by coming first, so now one node is read instead. */
bool keepOnObject(std::vector<TreeRec *> & trees, const Box & box, const std::unordered_set<std::uint64_t> & ids, const Volume & vol, Tour & tour) {
    std::vector<TreeRec *> kept;
    for (auto * t : trees) {
        std::vector<std::optional<std::uint64_t>> labels(t->pos.size());
        std::vector<bool> known(t->pos.size(), false);
        std::vector<std::size_t> inside, outside;// node indices, in node order
        for (std::size_t i = 0; i < t->pos.size(); ++i) {
            if (!vol.inArea(t->pos[i])) {
                continue;// never read: unreadable, as in readLabels
            }
            int w[3];
            vol.toWorking(t->pos[i], w);
            bool in = true;
            for (int a = 0; a < 3; ++a) {
                in = in && w[a] >= box.lo[a] && w[a] <= box.hi[a];
            }
            (in ? inside : outside).push_back(i);
        }
        const auto read = [&](const std::vector<std::size_t>::const_iterator from, const std::vector<std::size_t>::const_iterator to){
            std::map<std::tuple<int, int, int>, std::vector<std::size_t>> byBlock;
            for (auto it = from; it != to; ++it) {
                const auto b = vol.layer->global2cube(t->pos[*it]);
                byBlock[{b.x, b.y, b.z}].push_back(*it);
            }
            std::vector<CoordOfCube> blocks;
            for (const auto & [b, nodes] : byBlock) {
                blocks.push_back(CoordOfCube{std::get<0>(b), std::get<1>(b), std::get<2>(b)});
            }
            tour.visit(blocks, [&](const CoordOfCube & b){
                for (const auto i : byBlock[{b.x, b.y, b.z}]) {
                    labels[i] = readLayerVoxel(t->pos[i], vol.layerId);
                }
            });
            for (auto it = from; it != to; ++it) {
                known[*it] = true;
            }
            return !tour.cancelled;
        };
        // whether an id off the object already beats the object's best; reading more can only help it
        const auto beaten = [&](){
            std::map<std::uint64_t, std::pair<std::size_t, std::size_t>> seen;// id → count, first node
            for (std::size_t i = 0; i < labels.size(); ++i) {
                if (known[i] && labels[i] && *labels[i] != vol.background) {
                    auto & c = seen.try_emplace(*labels[i], 0, i).first->second;
                    ++c.first;
                }
            }
            std::optional<std::pair<std::size_t, std::size_t>> best;// count, first node
            for (const auto & [id, c] : seen) {
                if (ids.count(id) != 0 && (!best || c.first > best->first || (c.first == best->first && c.second < best->second))) {
                    best = c;
                }
            }
            if (!best) {
                return true;// no node on the object at all
            }
            return std::any_of(std::begin(seen), std::end(seen), [&](const auto & e){
                return ids.count(e.first) == 0 && (e.second.first > best->first || (e.second.first == best->first && e.second.second < best->second));
            });
        };
        if (!read(std::cbegin(inside), std::cend(inside))) {
            return false;
        }
        bool lost = beaten();
        for (std::size_t next = 0, batch = 1; !lost && next < outside.size(); batch *= 2) {
            const auto end = std::min(outside.size(), next + batch);
            if (!read(std::cbegin(outside) + next, std::cbegin(outside) + end)) {
                return false;
            }
            next = end;
            lost = beaten();
        }
        if (!lost) {
            t->labels = std::move(labels);
            settleLabel(*t, vol.background);
            kept.push_back(t);
        }
    }
    trees = std::move(kept);
    return true;
}

// The tree in grid form: the nodes on the object and the edges between them.
skelws::Tree gridTree(const TreeRec & t, const std::unordered_set<std::uint64_t> & ids, const Volume & vol,
                      const std::function<skelws::Voxel(const int (&)[3])> & place) {
    skelws::Tree out;
    std::vector<int> index(t.pos.size(), -1);
    for (std::size_t i = 0; i < t.pos.size(); ++i) {
        if (t.labels[i] && ids.count(*t.labels[i]) != 0) {
            int w[3];
            vol.toWorking(t.pos[i], w);
            index[i] = static_cast<int>(out.nodes.size());
            out.nodes.push_back(place(w));
        }
    }
    out.targets.resize(out.nodes.size());
    for (std::size_t i = 0; i < t.pos.size(); ++i) {
        if (index[i] < 0) {
            continue;
        }
        for (const auto j : t.targets[i]) {
            if (index[j] >= 0) {
                out.targets[index[i]].push_back(index[j]);
            }
        }
    }
    return out;
}

/* Where an object is: the bounding box of its voxels, found block by block from the blocks
 * its seeds lie in, going on wherever it touches a block's face, edge or corner. */
struct Extent {
    Box box;
    std::uint64_t highestId{0};
    std::unordered_set<CoordOfCube> visited;
    QString refusal;
};

bool searchExtent(Extent & ext, std::vector<CoordOfCube> frontier, const std::unordered_set<std::uint64_t> & ids, const Volume & vol, Tour & tour) {
    const auto single = ids.size() == 1 ? std::optional<std::uint64_t>{*std::begin(ids)} : std::nullopt;
    const auto isObject = [&](const std::uint64_t v){ return single ? v == *single : ids.count(v) != 0; };
    const auto cubeShape = vol.layer->cubeShape;
    while (!frontier.empty()) {
        std::vector<CoordOfCube> todo;
        for (const auto & b : frontier) {
            if (ext.visited.insert(b).second) {
                todo.push_back(b);
            }
        }
        if (ext.visited.size() > MAX_EXTENT_BLOCKS) {
            ext.refusal = QObject::tr("it spans more than %1 blocks").arg(MAX_EXTENT_BLOCKS);
            return true;
        }
        std::vector<CoordOfCube> next;
        const auto missing = tour.visit(todo, [&](const CoordOfCube & b){
            Coordinate first, last;
            if (!vol.blockRegion(b, first, last)) {
                return;
            }
            int b0[3];
            vol.toWorking(vol.layer->cube2global(b), b0);
            const int b1[3]{b0[0] + cubeShape.x - 1, b0[1] + cubeShape.y - 1, b0[2] + cubeShape.z - 1};
            bool contact[27]{};
            readRegion(first, last, [&](const std::uint64_t voxel, const Coordinate & pos){
                ext.highestId = std::max(ext.highestId, voxel);
                if (!isObject(voxel)) {
                    return;
                }
                int w[3];
                vol.toWorking(pos, w);
                ext.box.add(w[0], w[1], w[2]);
                int side[3];
                bool edge = false;
                for (int a = 0; a < 3; ++a) {
                    side[a] = w[a] == b0[a] ? -1 : w[a] == b1[a] ? 1 : 0;
                    edge = edge || side[a] != 0;
                }
                if (!edge) {
                    return;
                }
                for (int dz = std::min(0, side[2]); dz <= std::max(0, side[2]); ++dz)
                for (int dy = std::min(0, side[1]); dy <= std::max(0, side[1]); ++dy)
                for (int dx = std::min(0, side[0]); dx <= std::max(0, side[0]); ++dx) {
                    contact[(dz + 1) * 9 + (dy + 1) * 3 + (dx + 1)] = true;
                }
            });
            for (int i = 0; i < 27; ++i) {
                if (contact[i] && i != 13) {
                    const CoordOfCube n{b.x + i % 3 - 1, b.y + (i / 3) % 3 - 1, b.z + i / 9 - 1};
                    Coordinate f, l;
                    if (vol.blockRegion(n, f, l)) {
                        next.push_back(n);
                    }
                }
            }
        });
        if (tour.cancelled) {
            return false;
        }
        if (!missing.empty()) {
            ext.refusal = QObject::tr("%n block(s) of it would not load", "", static_cast<int>(missing.size()));
            return true;
        }
        if (!ext.box.empty() && ext.box.voxels(1) > REFUSE_BOX_VOXELS) {
            ext.refusal = QObject::tr("it is too large to split here (a region of over %1 million voxels)").arg(REFUSE_BOX_VOXELS / 1000000);
            return true;
        }
        frontier = std::move(next);
    }
    return true;
}

// the blocks a group's seeds can reach: every line voxel, grown by the dilation
std::vector<CoordOfCube> seedBlocks(const std::vector<skelws::Tree> & trees, const int iterations, const Volume & vol) {
    std::unordered_set<CoordOfCube> blocks;
    const int g = std::max(0, iterations);
    for (const auto & t : trees) {
        for (const auto & v : skelws::treeVoxels(t)) {
            for (int c = 0; c < 8; ++c) {
                const int x = v[0] + ((c & 1) ? g : -g), y = v[1] + ((c & 2) ? g : -g), z = v[2] + ((c & 4) ? g : -g);
                const auto global = vol.toGlobal(std::max(0, x), std::max(0, y), std::max(0, z));
                if (vol.inArea(global)) {
                    blocks.insert(vol.layer->global2cube(global));
                }
            }
        }
    }
    return {std::begin(blocks), std::end(blocks)};
}

/* Merge tracing's record of the fragment a node was placed on: the node's subobjectId, counted
 * per tree in subobjectCount (skeleton/segmentationSkeletonBridge.cpp). Merge tracing reads it to
 * select a node's object, and to merge into it when the tree is extended.
 *
 * A split leaves that record naming the old id, which then has no voxels under the tree. Left so,
 * the next node placed on a split tree would merge its fragment into the old object, and doing that
 * on two trees would merge their pieces back together. So a split moves the record of every node it
 * split to the node's own piece; see the end of runSkeletonWatershed(). */
const QString FragmentKey = QStringLiteral("subobjectId");

std::optional<std::uint64_t> fragmentOf(const nodeListElement & node) {
    const auto it = node.properties.find(FragmentKey);
    return it == node.properties.end() ? std::nullopt : std::optional<std::uint64_t>{it->toULongLong()};
}

// changes the record and the tree's count, and nothing else: no merge or unmerge, as moving a node would do
void setFragment(nodeListElement & node, const std::optional<std::uint64_t> to) {
    const auto from = fragmentOf(node);
    if (from == to) {
        return;
    }
    auto & counts = node.correspondingTree->subobjectCount;
    if (from && --counts[*from] <= 0) {
        counts.remove(*from);
    }
    if (to) {
        node.properties.insert(FragmentKey, static_cast<qulonglong>(*to));
        ++counts[*to];
    } else {
        node.properties.remove(FragmentKey);
    }
    emit Skeletonizer::singleton().nodeChangedSignal(node);
}

/* Tree properties, node fragments, inventory tags and jump targets as they were before a
 * step, for undo. See UndoSide. The inventory's rows go back by themselves: the step's voxels
 * carry them (Inventory::noteStep), and redo brings them back before this side runs.
 *
 * A node is found again by its id only while that id still names the same node — the same
 * tree, at the same place. Node ids are reused: delete a node and the next one placed
 * anywhere takes its id, and putting a fragment back on that one would make merge tracing
 * merge an unrelated object into its tree. Failing that it is looked for by place in its
 * tree, and left alone if it is gone. */
class SkelwsSide : public UndoSide {
public:
    struct NodeRef {
        std::uint64_t nodeId;
        std::uint64_t treeId;
        Coordinate position;
        std::optional<std::uint64_t> fragment;
    };
    std::vector<std::pair<std::uint64_t, QVariantHash>> trees;// skelws* properties only
    std::vector<NodeRef> nodes;
    std::vector<std::pair<std::uint64_t, QString>> tags;
    std::vector<std::pair<std::uint64_t, std::optional<Coordinate>>> jumps;// the pieces' rows' jump targets

    static nodeListElement * find(const NodeRef & ref) {
        auto & skeleton = Skeletonizer::singleton();
        if (auto * node = skeleton.findNodeByNodeID(ref.nodeId);
                node != nullptr && node->correspondingTree != nullptr && node->correspondingTree->treeID == ref.treeId && node->position == ref.position) {
            return node;
        }
        if (auto * tree = skeleton.findTreeByTreeID(ref.treeId)) {
            for (auto & node : tree->nodes) {
                if (node.position == ref.position) {
                    return &node;
                }
            }
        }
        return nullptr;
    }

    static QVariantHash ownProps(const QVariantHash & all) {
        QVariantHash own;
        for (auto it = all.constBegin(); it != all.constEnd(); ++it) {
            if (it.key().startsWith(skelwsprop::Prefix)) {
                own.insert(it.key(), it.value());
            }
        }
        return own;
    }

    void captureTree(const std::uint64_t treeId) {
        if (auto * tree = Skeletonizer::singleton().findTreeByTreeID(treeId)) {
            trees.emplace_back(treeId, ownProps(tree->properties));
        }
    }
    void captureId(const std::uint64_t id) {
        tags.emplace_back(id, objinv::Inventory::singleton().tagFor(id));
    }
    void captureNode(const nodeListElement & node) {
        const auto treeId = node.correspondingTree != nullptr ? node.correspondingTree->treeID : 0;
        nodes.push_back({node.nodeID, treeId, node.position, fragmentOf(node)});
    }
    void captureJump(const std::uint64_t id) {
        jumps.emplace_back(id, objinv::Inventory::singleton().jumpTargetOf(id));
    }

    std::shared_ptr<const UndoSide> current() const override {
        auto now = std::make_shared<SkelwsSide>();
        for (const auto & [treeId, props] : trees) {
            now->captureTree(treeId);
        }
        for (const auto & ref : nodes) {
            if (const auto * node = find(ref)) {
                now->captureNode(*node);
            }
        }
        for (const auto & [id, tag] : tags) {
            now->tags.emplace_back(id, objinv::Inventory::singleton().tagFor(id));
        }
        for (const auto & [id, at] : jumps) {
            now->captureJump(id);
        }
        return now;
    }

    void restore() const override {
        for (const auto & [treeId, props] : trees) {
            auto * tree = Skeletonizer::singleton().findTreeByTreeID(treeId);
            if (tree == nullptr) {
                continue;// deleted since; nothing to put back
            }
            QVariantHash changes;
            for (auto it = tree->properties.constBegin(); it != tree->properties.constEnd(); ++it) {
                if (it.key().startsWith(skelwsprop::Prefix) && !props.contains(it.key())) {
                    changes.insert(it.key(), QVariant{});
                }
            }
            for (auto it = props.constBegin(); it != props.constEnd(); ++it) {
                changes.insert(it.key(), it.value());
            }
            Skeletonizer::singleton().setTreeProperties(*tree, changes);
        }
        for (const auto & ref : nodes) {
            if (auto * node = find(ref)) {
                setFragment(*node, ref.fragment);
            }
        }
        auto & inventory = objinv::Inventory::singleton();
        for (const auto & [id, tag] : tags) {
            if (inventory.tagFor(id) != tag) {
                inventory.setTag(id, tag);
            }
        }
        std::vector<std::pair<std::uint64_t, Coordinate>> targets;
        for (const auto & [id, at] : jumps) {
            if (at) {
                targets.emplace_back(id, *at);
            }
        }
        inventory.setJumpTargets(targets);// a row that is not there (yet) is left alone
    }

    std::size_t bytes() const override {
        return trees.size() * 256 + tags.size() * 64 + nodes.size() * sizeof(NodeRef) + jumps.size() * 32;
    }
};

struct Group {
    ObjectKey key;
    std::unordered_set<std::uint64_t> ids;
    std::vector<TreeRec *> trees;// annotation order
    bool hasSelected{false};
};

struct Tally {
    std::size_t objects{0}, pieces{0}, single{0}, offObject{0}, alreadySplit{0}, failedPieces{0}, seedsMoved{0}, slivers{0};
    std::vector<QString> refused;
    std::uint64_t firstId{0}, lastId{0};
    bool binned{false};
    bool truncated{false};
};

}// namespace

QString skelwsSeedHash(const treeListElement & tree) {
    std::unordered_map<const nodeListElement *, qint64> place;
    qint64 next = 0;
    for (const auto & node : tree.nodes) {
        place.emplace(&node, next++);
    }
    QCryptographicHash hash(QCryptographicHash::Md5);
    hash.addData(QByteArrayLiteral("skelws seeds 2"));// never equal to a hash of the older form
    for (const auto & node : tree.nodes) {
        const qint64 v[3]{node.position.x, node.position.y, node.position.z};
        hash.addData(QByteArrayView{reinterpret_cast<const char *>(v), sizeof v});
        for (const auto & segment : node.segments) {
            if (segment.forward) {
                const auto it = place.find(&segment.target);
                const qint64 t = it != std::end(place) ? it->second : -1;
                hash.addData(QByteArrayView{reinterpret_cast<const char *>(&t), sizeof t});
            }
        }
    }
    return QString::fromLatin1(hash.result().toHex().left(12));
}

namespace {
// what skelwsSeedHash was before it hashed places instead of node ids
QString seedHashOfIds(const treeListElement & tree, const std::unordered_map<std::uint64_t, std::uint64_t> & fileIdOf) {
    const auto idOf = [&fileIdOf](const nodeListElement & node){
        const auto it = fileIdOf.find(node.nodeID);
        return static_cast<qint64>(it != std::end(fileIdOf) ? it->second : node.nodeID);
    };
    QCryptographicHash hash(QCryptographicHash::Md5);
    for (const auto & node : tree.nodes) {
        const qint64 v[4]{idOf(node), node.position.x, node.position.y, node.position.z};
        hash.addData(QByteArrayView{reinterpret_cast<const char *>(v), sizeof v});
        for (const auto & segment : node.segments) {
            if (segment.forward) {
                const qint64 t = idOf(segment.target);
                hash.addData(QByteArrayView{reinterpret_cast<const char *>(&t), sizeof t});
            }
        }
    }
    return QString::fromLatin1(hash.result().toHex().left(12));
}
}

void skelwsUpgradeSeedHashes(const std::vector<treeListElement *> & trees, const std::unordered_map<std::uint64_t, std::uint64_t> & fileIdOf) {
    for (auto * tree : trees) {
        const auto stored = tree->properties.value(skelwsprop::Nodes).toString();
        if (stored.isEmpty()) {
            continue;
        }
        const auto now = skelwsSeedHash(*tree);
        if (stored != now && stored == seedHashOfIds(*tree, fileIdOf)) {
            tree->properties.insert(skelwsprop::Nodes, now);// unchanged since it was split: still says so
        }
    }
}

void skelwsForgetSplits() {
    auto & skeleton = Skeletonizer::singleton();
    for (auto & tree : skeleton.skeletonState.trees) {
        QVariantHash cleared;
        for (auto it = tree.properties.constBegin(); it != tree.properties.constEnd(); ++it) {
            if (it.key().startsWith(skelwsprop::Prefix)) {
                cleared.insert(it.key(), QVariant{});
            }
        }
        if (!cleared.isEmpty()) {
            skeleton.setTreeProperties(tree, cleared);
        }
    }
}

SkelwsReport runSkeletonWatershed(const SkelwsRequest & request, QWidget * const parent) {
    SkelwsReport report;
    /* One run at a time. The buttons are disabled during one, and its dialog is modal, but
     * the shortcuts and Python are not buttons, and a run started inside another wrote over
     * the blocks the outer one had read. */
    static bool running = false;
    if (running) {
        report.message = QObject::tr("Watershed: already running.");
        return report;
    }
    running = true;
    struct Ends { ~Ends() { running = false; } } const ends;
    auto & seg = Segmentation::singleton();
    auto & annotation = Annotation::singleton();
    /* Not hasSegData(), which morphology checks: that says whether the annotation has objects
     * or painted blocks yet, and a session that has only placed skeletons has neither. */
    if (!seg.enabled || seg.layerId >= Dataset::datasets.size()) {
        report.message = QObject::tr("Watershed: there is no segmentation layer to split.");
        return report;
    }
    const auto & layer = Dataset::datasets[seg.layerId];
    if (annotation.magLock && layer.magIndex != annotation.magLock.value()) {
        report.message = QObject::tr("Watershed: painting is locked to another magnification.");
        return report;
    }

    Volume vol;
    vol.layerId = seg.layerId;
    vol.layer = &layer;
    vol.step[0] = std::max(1, static_cast<int>(layer.scaleFactor.x));
    vol.step[1] = std::max(1, static_cast<int>(layer.scaleFactor.y));
    vol.step[2] = std::max(1, static_cast<int>(layer.scaleFactor.z));
    vol.areaMin = {std::max(0, annotation.movementAreaMin.x), std::max(0, annotation.movementAreaMin.y), std::max(0, annotation.movementAreaMin.z)};
    vol.areaMax = {std::min(layer.boundary.x, annotation.movementAreaMax.x) - 1, std::min(layer.boundary.y, annotation.movementAreaMax.y) - 1,
                   std::min(layer.boundary.z, annotation.movementAreaMax.z) - 1};
    vol.background = seg.getBackgroundId();
    floatCoordinate spacing = layer.magIndex < layer.scales.size() ? layer.scales[layer.magIndex]
            : floatCoordinate{layer.scales.at(0).x * layer.scaleFactor.x, layer.scales.at(0).y * layer.scaleFactor.y, layer.scales.at(0).z * layer.scaleFactor.z};

    // the trees, in annotation order
    std::vector<TreeRec> recs;
    {
        std::size_t order = 0;
        const std::unordered_set<std::uint64_t> wanted{std::begin(request.treeIds), std::end(request.treeIds)};
        for (auto & tree : Skeletonizer::singleton().skeletonState.trees) {
            ++order;
            if (tree.isSynapticCleft || tree.nodes.empty()) {
                continue;
            }
            TreeRec r;
            r.treeId = tree.treeID;
            r.order = order;
            r.selected = request.all || wanted.count(tree.treeID) != 0;
            r.props = tree.properties;
            r.hash = skelwsSeedHash(tree);
            std::unordered_map<const nodeListElement *, int> index;
            for (const auto & node : tree.nodes) {
                index.emplace(&node, static_cast<int>(r.pos.size()));
                r.pos.push_back(node.position);
            }
            r.targets.resize(r.pos.size());
            for (const auto & node : tree.nodes) {
                for (const auto & segment : node.segments) {
                    if (segment.forward) {
                        if (const auto it = index.find(&segment.target); it != std::end(index)) {
                            r.targets[index[&node]].push_back(it->second);
                        }
                    }
                }
            }
            recs.push_back(std::move(r));
        }
    }
    std::vector<TreeRec *> initial;
    for (auto & r : recs) {
        if (r.selected) {
            initial.push_back(&r);
        }
    }
    if (initial.empty()) {
        report.message = request.all ? QObject::tr("Watershed: there are no trees to split with.")
                                     : QObject::tr("Watershed: select one or more trees first.");
        return report;
    }

    QProgressDialog progress(QObject::tr("Reading the ids under the nodes…"), QObject::tr("Cancel"), 0, 0, parent);
    progress.setWindowModality(Qt::ApplicationModal);// see pumpEvents()
    /* Up at once, on every run. setMinimumDuration() alone does not do this: Qt arms the
     * dialog's show timer in its constructor at the default 4 s and re-arms it only from
     * setValue(). So the dialog used to appear 4 s into a run, or never in a short one, and
     * in Watershed all it could pop up over the confirmation box. */
    progress.setMinimumDuration(0);
    progress.setValue(0);
    progress.show();
    QCoreApplication::processEvents();// up now: see pumpEvents()
    const LabelOnlyLoading labelOnly;// and on the way out, the one reload around the user
    Tour tour{vol, progress};

    if (!readLabels(initial, vol, tour)) {
        report.message = QObject::tr("Watershed cancelled; nothing was changed.");
        return report;
    }

    // group by object, in the order of each object's first tree
    std::vector<Group> groups;
    std::map<ObjectKey, std::size_t> groupOf;
    std::vector<TreeRec *> offObject;
    for (auto * t : initial) {
        if (t->label == 0) {
            offObject.push_back(t);
            continue;
        }
        const auto key = keyOf(t->label);
        auto it = groupOf.find(key);
        if (it == std::end(groupOf)) {
            Group g;
            g.key = key;
            g.ids = idsOf(key);
            it = groupOf.emplace(key, groups.size()).first;
            groups.push_back(std::move(g));
        }
        groups[it->second].trees.push_back(t);
        groups[it->second].hasSelected = true;
        t->assigned = true;
    }

    Tally tally;
    // in trees: a tree split earlier is alone on its piece now, and still counts as split
    std::size_t toSplit = 0, treesOnThem = 0, singles = 0, already = 0;
    for (const auto & g : groups) {
        const bool allDone = std::all_of(std::begin(g.trees), std::end(g.trees), [](const TreeRec * t){ return t->doneUnchanged(); });
        if (allDone && (g.trees.size() < 2 || request.all)) {
            already += g.trees.size();
        } else if (g.trees.size() < 2) {
            ++singles;
        } else {
            ++toSplit;
            treesOnThem += g.trees.size();
        }
    }
    /* New ids go above every id in the objects' regions and in the inventory. Only a list of
     * every id makes that every id in the dataset: without one, an object elsewhere may
     * already have one of them, and the two would then act as one. A complete coarse list is
     * not one (see listsEveryId), though it used to count as one. */
    const auto & listed = objinv::Inventory::singleton();
    const bool idsSafe = listed.listsEveryId();
    const auto idsWarning = listed.complete() && !listed.records().empty() && listed.scanMag() > 1
            ? QObject::tr("The object inventory's list is a %1× scan, which misses small objects, so the new ids are only known "
                          "to be unused around the objects split and in the list; one may already belong to a small object "
                          "elsewhere. Scan the inventory at 1× first to rule that out.").arg(listed.scanMag())
            : QObject::tr("The object inventory has no complete list of this dataset's objects, so the new ids are only known "
                          "to be unused around the objects split; one may already belong to an object elsewhere. "
                          "Scan the inventory first to rule that out.");
    if (request.all) {
        if (toSplit == 0) {
            report.message = QObject::tr("Watershed all: nothing to split. %1 tree(s) already split and not changed since, %2 alone on their object, %3 not on an object.")
                    .arg(already).arg(singles).arg(offObject.size());
            return report;
        }
        progress.hide();
        const auto answer = QMessageBox::question(parent, QObject::tr("Watershed all skeletons"),
                QObject::tr("Split %n object(s) along the %1 trees on them?", "", static_cast<int>(toSplit)).arg(treesOnThem)
                + QObject::tr("\n\nLeft as they are: %1 tree(s) already split and not changed since, %2 alone on their object, %3 not on any object.")
                  .arg(already).arg(singles).arg(offObject.size())
                + QObject::tr("\n\nThe whole run is one step in the undo history.")
                + (idsSafe ? QString{} : QStringLiteral("\n\n") + idsWarning),
                QMessageBox::Ok | QMessageBox::Cancel, QMessageBox::Ok);
        if (answer != QMessageBox::Ok) {
            report.message = QObject::tr("Watershed all cancelled; nothing was changed.");
            return report;
        }
        progress.show();
    }

    const auto run = QDateTime::currentDateTime().toString(Qt::ISODate);
    auto & undo = UndoStack::singleton();
    auto & inventory = objinv::Inventory::singleton();
    std::uint64_t batch = 0;
    std::vector<std::uint64_t> objectBatches;// per object split, the run step it went into; 0 when it went into none
    struct CloseBatch {
        ~CloseBatch() { UndoStack::singleton().closeBatch(); }
    } closeBatch;// however the run ends
    auto statusSide = std::make_shared<SkelwsSide>();
    const auto setStatus = [&](TreeRec & t, const QVariantHash & changes, SkelwsSide * side){
        if (auto * tree = Skeletonizer::singleton().findTreeByTreeID(t.treeId)) {
            if (side != nullptr) {
                side->captureTree(t.treeId);
            }
            QVariantHash all = changes;
            for (const auto & key : {skelwsprop::Status, skelwsprop::Object, skelwsprop::Piece, skelwsprop::Run, skelwsprop::Tag, skelwsprop::Nodes, skelwsprop::Note, skelwsprop::Seed}) {
                if (!all.contains(key)) {
                    all.insert(key, QVariant{});
                }
            }
            Skeletonizer::singleton().setTreeProperties(*tree, all);
        }
    };
    const auto fail = [&](Group & g, const QString & why){
        tally.refused.push_back(QObject::tr("%1: %2").arg(g.trees.front()->label).arg(why));
        for (auto * t : g.trees) {
            setStatus(*t, {{skelwsprop::Status, skelwsprop::Failed}, {skelwsprop::Object, QString::number(t->label)},
                           {skelwsprop::Run, run}, {skelwsprop::Note, why}}, statusSide.get());
        }
    };

    bool cancelled = false;
    for (std::size_t gi = 0; gi < groups.size() && !cancelled; ++gi) {
        auto & g = groups[gi];
        const bool allDone = std::all_of(std::begin(g.trees), std::end(g.trees), [](const TreeRec * t){ return t->doneUnchanged(); });
        if (request.all && g.trees.size() >= 2 && allDone) {
            continue;
        }
        if (request.all && g.trees.size() < 2) {
            continue;// settled below, with the singles found by explicit runs
        }
        progress.setLabelText(QObject::tr("Finding the extent of object %1 (%2 of %3)…").arg(g.trees.front()->label).arg(gi + 1).arg(groups.size()));

        // the extent, and — for an explicit run — the other trees found to lie on the object
        Extent ext;
        const auto absolute = [](const int (& w)[3]){ return skelws::Voxel{w[0], w[1], w[2]}; };
        std::vector<CoordOfCube> frontier;
        {
            std::vector<skelws::Tree> absTrees;
            for (const auto * t : g.trees) {
                absTrees.push_back(gridTree(*t, g.ids, vol, absolute));
            }
            frontier = seedBlocks(absTrees, request.iterations, vol);
        }
        bool ok = searchExtent(ext, frontier, g.ids, vol, tour);
        while (ok && ext.refusal.isEmpty() && !request.all && !ext.box.empty()) {
            // trees not yet in any group with a node in the box: read, and kept if on this object
            std::vector<TreeRec *> nearby, unread;
            for (auto & r : recs) {
                if (r.assigned) {
                    continue;
                }
                const bool inside = std::any_of(std::begin(r.pos), std::end(r.pos), [&](const Coordinate & p){
                    int w[3];
                    vol.toWorking(p, w);
                    for (int a = 0; a < 3; ++a) {
                        if (w[a] < ext.box.lo[a] || w[a] > ext.box.hi[a]) {
                            return false;
                        }
                    }
                    return true;
                });
                if (inside) {
                    nearby.push_back(&r);
                }
            }
            for (auto * t : nearby) {
                if (!t->read) {
                    unread.push_back(t);
                }
            }
            if (nearby.empty()) {
                break;
            }
            if (!unread.empty() && !keepOnObject(unread, ext.box, g.ids, vol, tour)) {
                ok = false;
                break;
            }
            std::vector<skelws::Tree> added;
            for (auto * t : nearby) {
                if (t->label != 0 && keyOf(t->label) == g.key) {
                    t->assigned = true;
                    g.trees.push_back(t);
                    added.push_back(gridTree(*t, g.ids, vol, absolute));
                }
            }
            if (added.empty()) {
                break;
            }
            std::sort(std::begin(g.trees), std::end(g.trees), [](const TreeRec * a, const TreeRec * b){ return a->order < b->order; });
            ok = searchExtent(ext, seedBlocks(added, request.iterations, vol), g.ids, vol, tour);
        }
        if (!ok) {
            cancelled = true;
            break;
        }
        if (g.trees.size() < 2) {
            continue;// alone after all; settled below
        }
        if (!ext.refusal.isEmpty()) {
            fail(g, ext.refusal);
            continue;
        }
        if (ext.box.empty()) {
            fail(g, QObject::tr("none of it could be read"));
            continue;
        }
        if (g.trees.size() > skelws::MAX_TREES) {
            fail(g, QObject::tr("it has more than %1 trees").arg(skelws::MAX_TREES));
            continue;
        }

        // the region: the extent and a one-voxel frame, at full or half resolution
        const bool binned = ext.box.voxels(1) > BIG_BOX_VOXELS;
        int origin[3], dims[3];// of the grid, in working voxels (binned: in binned voxels)
        for (int a = 0; a < 3; ++a) {
            if (binned) {
                origin[a] = floorDiv(ext.box.lo[a], 2) - 1;
                dims[a] = floorDiv(ext.box.hi[a], 2) + 1 - origin[a] + 1;
            } else {
                origin[a] = ext.box.lo[a] - 1;
                dims[a] = ext.box.hi[a] - ext.box.lo[a] + 3;
            }
        }
        const int scale = binned ? 2 : 1;
        // the full-resolution voxels the grid covers
        const int fullOrigin[3]{origin[0] * scale, origin[1] * scale, origin[2] * scale};
        const int fullDims[3]{dims[0] * scale, dims[1] * scale, dims[2] * scale};
        const Coordinate gatherFirst = vol.toGlobal(fullOrigin[0], fullOrigin[1], fullOrigin[2]);
        const Coordinate gatherLast = vol.toGlobal(fullOrigin[0] + fullDims[0], fullOrigin[1] + fullDims[1], fullOrigin[2] + fullDims[2]) - 1;
        /* Cut short by the movement area, as opposed to the dataset's own edge, past which
         * there is nothing to miss: the object reaches an edge of the area that is not one. */
        bool cutShort = false;
        for (int a = 0; a < 3; ++a) {
            const int areaLo[3]{vol.areaMin.x, vol.areaMin.y, vol.areaMin.z};
            const int areaHi[3]{vol.areaMax.x, vol.areaMax.y, vol.areaMax.z};
            const int bound[3]{layer.boundary.x, layer.boundary.y, layer.boundary.z};
            cutShort = cutShort || (areaLo[a] > 0 && ext.box.lo[a] * vol.step[a] <= areaLo[a])
                    || (areaHi[a] < bound[a] - 1 && (ext.box.hi[a] + 1) * vol.step[a] - 1 >= areaHi[a]);
        }
        tally.truncated = tally.truncated || cutShort;

        progress.setLabelText(QObject::tr("Reading object %1 (%2 of %3)…").arg(g.trees.front()->label).arg(gi + 1).arg(groups.size()));
        skelws::Grid grid(dims[0], dims[1], dims[2], skelws::Void);
        std::vector<bool> fullMask;// binned only: which full-resolution voxels are the object
        if (binned) {
            fullMask.assign(static_cast<std::size_t>(fullDims[0]) * fullDims[1] * fullDims[2], false);
        }
        const auto fullIndex = [&](const int (& f)[3]){
            return (static_cast<std::size_t>(f[2]) * fullDims[1] + f[1]) * fullDims[0] + f[0];
        };
        const auto single = g.ids.size() == 1 ? std::optional<std::uint64_t>{*std::begin(g.ids)} : std::nullopt;
        const auto isObject = [&](const std::uint64_t v){ return single ? v == *single : g.ids.count(v) != 0; };
        std::unordered_set<CoordOfCube> objectBlocks;
        std::uint64_t highestId = ext.highestId;
        const auto gatherBlocks = vol.blocksOf(gatherFirst, gatherLast);
        const auto missing = tour.visit(gatherBlocks, [&](const CoordOfCube & b){
            Coordinate first, last;
            if (!vol.blockRegion(b, first, last)) {
                return;
            }
            first = {std::max(first.x, gatherFirst.x), std::max(first.y, gatherFirst.y), std::max(first.z, gatherFirst.z)};
            last = {std::min(last.x, gatherLast.x), std::min(last.y, gatherLast.y), std::min(last.z, gatherLast.z)};
            if (first.x > last.x || first.y > last.y || first.z > last.z) {
                return;
            }
            bool any = false;
            readRegion(first, last, [&](const std::uint64_t voxel, const Coordinate & pos){
                highestId = std::max(highestId, voxel);
                int w[3];
                vol.toWorking(pos, w);
                const int f[3]{w[0] - fullOrigin[0], w[1] - fullOrigin[1], w[2] - fullOrigin[2]};
                if (f[0] < 0 || f[1] < 0 || f[2] < 0 || f[0] >= fullDims[0] || f[1] >= fullDims[1] || f[2] >= fullDims[2]) {
                    return;
                }
                const bool object = isObject(voxel);
                any = any || object;
                auto & s = grid.state[grid.at(f[0] / scale, f[1] / scale, f[2] / scale)];
                if (object) {
                    s = skelws::Object;
                    if (binned) {
                        fullMask[fullIndex(f)] = true;
                    }
                } else if (s == skelws::Void) {
                    s = skelws::Background;
                }
            });
            if (any) {
                objectBlocks.insert(b);
            }
        });
        if (tour.cancelled) {
            cancelled = true;
            break;
        }
        if (!missing.empty()) {
            fail(g, QObject::tr("%n block(s) of it would not load", "", static_cast<int>(missing.size())));
            continue;
        }
        /* The frame must hold no object voxel; only a separate piece of the same id that the
         * extent search never reached can put one there, and it is no seed's anyway. Its
         * voxels then count as background, which cannot change the depth of any voxel the
         * seeds reach: a part not touching theirs is never nearer than their own background. */
        bool objectInFrame = false;// and so left with its id
        for (int z = 0; z < grid.nz; ++z)
        for (int y = 0; y < grid.ny; ++y)
        for (int x = 0; x < grid.nx; ++x) {
            if ((x == 0 || y == 0 || z == 0 || x == grid.nx - 1 || y == grid.ny - 1 || z == grid.nz - 1) && grid.state[grid.at(x, y, z)] == skelws::Object) {
                grid.state[grid.at(x, y, z)] = skelws::Background;
                objectInFrame = true;
            }
        }

        // the trees on the grid
        const auto place = [&](const int (& w)[3]){
            return skelws::Voxel{floorDiv(w[0], scale) - origin[0], floorDiv(w[1], scale) - origin[1], floorDiv(w[2], scale) - origin[2]};
        };
        std::vector<skelws::Tree> trees;
        for (const auto * t : g.trees) {
            trees.push_back(gridTree(*t, g.ids, vol, place));
        }

        progress.setLabelText(QObject::tr("Splitting object %1 along %2 trees (%3 of %4)…").arg(g.trees.front()->label).arg(g.trees.size()).arg(gi + 1).arg(groups.size()));
        skelws::Params params;
        params.iterations = std::max(0, request.iterations);
        params.spacing[0] = spacing.x;
        params.spacing[1] = spacing.y;
        params.spacing[2] = spacing.z;
        /* The offline script's box starts 32 voxels below the object, clipped at the volume's
         * start, and on an even voxel when it bins. It draws the skeleton lines relative to
         * that start, so this has to as well: see skelws::treeVoxels. */
        for (int a = 0; a < 3; ++a) {
            auto start = std::max(ext.box.lo[a] - OFFLINE_BOX_PAD, 0);
            if (binned) {
                start -= start % 2;
                params.lineOrigin[a] = start / 2 - origin[a];
            } else {
                params.lineOrigin[a] = start - origin[a];
            }
        }
        std::atomic<bool> stop{false};
        skelws::Result result;
        // the split takes the grid over: from here on result.labels, of the same shape, is all there is of it
        const auto cell = [&dims](const int x, const int y, const int z){
            return (static_cast<std::size_t>(z) * dims[1] + y) * dims[0] + x;
        };
        const auto inGrid = [&dims](const skelws::Voxel & v){
            return v[0] >= 0 && v[1] >= 0 && v[2] >= 0 && v[0] < dims[0] && v[1] < dims[1] && v[2] < dims[2];
        };
        auto future = QtConcurrent::run([&result, &grid, &trees, params, &stop](){ result = skelws::split(std::move(grid), trees, params, &stop); });
        while (!future.isFinished()) {
            pumpEvents(progress, 30);
            if (progress.wasCanceled()) {
                stop = true;
            }
        }
        if (result.cancelled || progress.wasCanceled()) {
            cancelled = true;
            break;
        }
        /* A split that threw — out of memory, on a large object — left result as it was, with
         * no labels, and the exception stayed in the future, which was never asked for it.
         * The write below then read labels that were not there. */
        QString splitError;
        try {
            future.waitForFinished();// finished already: this only rethrows
        } catch (const std::bad_alloc &) {
            splitError = QObject::tr("not enough memory to split it");
        } catch (const std::exception & e) {
            splitError = QObject::tr("the split failed: %1").arg(e.what());
        } catch (...) {
            splitError = QObject::tr("the split failed");
        }
        const auto cells = static_cast<std::size_t>(dims[0]) * dims[1] * dims[2];
        if (splitError.isEmpty() && result.labels.size() != cells) {
            splitError = QObject::tr("the split returned no result");
        }
        if (!splitError.isEmpty()) {
            fail(g, splitError);
            continue;
        }

        // ids: above every id in the region and in the inventory, so none is reused
        const auto floor = std::max(highestId, inventory.highestId());
        if (seg.getMaxId() < floor) {
            seg.setMaxId(floor);
        }
        std::vector<std::uint64_t> newId(result.sizes.size(), 0);
        for (std::size_t k = 1; k < result.sizes.size(); ++k) {
            if (result.sizes[k] != 0) {
                newId[k] = seg.nextFreeSubobjectId();
                tally.firstId = tally.firstId == 0 ? newId[k] : tally.firstId;
                tally.lastId = newId[k];
            }
        }

        // write, inside the object only; the inventory's rows follow from what is written (Inventory::noteStep)
        progress.setLabelText(QObject::tr("Writing object %1 (%2 of %3)…").arg(g.trees.front()->label).arg(gi + 1).arg(groups.size()));
        // what the split made of the full-resolution voxel at f: 0 for anything it leaves alone
        const auto labelAt = [&](const int (& f)[3]) -> skelws::Label {
            if (f[0] < 0 || f[1] < 0 || f[2] < 0 || f[0] >= fullDims[0] || f[1] >= fullDims[1] || f[2] >= fullDims[2]) {
                return 0;
            }
            if (binned && !fullMask[fullIndex(f)]) {
                return 0;
            }
            return result.labels[cell(f[0] / scale, f[1] / scale, f[2] / scale)];
        };
        const auto valuer = [&](const Coordinate & pos) -> std::optional<std::uint64_t> {
            int w[3];
            vol.toWorking(pos, w);
            const int f[3]{w[0] - fullOrigin[0], w[1] - fullOrigin[1], w[2] - fullOrigin[2]};
            const auto label = labelAt(f);
            if (label == 0) {
                return std::nullopt;// not the object, or a part no seed reached: it keeps its id
            }
            if (label == skelws::CUT) {
                return vol.background;
            }
            return newId[label];
        };
        const auto pushesBefore = undo.pushCount();
        std::vector<CoordOfCube> unwritten;
        /* Every voxel of the object in the box read becomes a piece or the cut: no seed left a
         * part unreached, none was in the frame, the area did not cut the box short. Then the
         * inventory can tell that a row inside that box has nothing left, which it could
         * otherwise only tell, on a coarse list, by reading every block of the row's box. */
        if (result.unreached == 0 && !objectInFrame && !cutShort) {
            inventory.setLeftNothing({std::begin(g.ids), std::end(g.ids)}, gatherFirst, gatherLast);
        }
        {
            const UndoScope scope(QObject::tr("Skeleton watershed: object %1").arg(g.trees.front()->label));
            // the tour waits for blocks with events running: no autosave of a half-written object
            const QSignalBlocker noAutosave(Annotation::singleton().autoSaveTimer);
            std::vector<CoordOfCube> blocks{std::begin(objectBlocks), std::end(objectBlocks)};
            std::sort(std::begin(blocks), std::end(blocks), [](const CoordOfCube & a, const CoordOfCube & b){
                return std::tie(a.z, a.y, a.x) < std::tie(b.z, b.y, b.x);
            });
            unwritten = tour.visit(blocks, [&](const CoordOfCube & b){
                Coordinate first, last;
                if (!vol.blockRegion(b, first, last)) {
                    return;
                }
                first = {std::max(first.x, gatherFirst.x), std::max(first.y, gatherFirst.y), std::max(first.z, gatherFirst.z)};
                last = {std::min(last.x, gatherLast.x), std::min(last.y, gatherLast.y), std::min(last.z, gatherLast.z)};
                writeVoxelsFrom(first, last, valuer, true, false);
            });
            if (tour.cancelled || !unwritten.empty()) {
                // rolled back below, so kept to roll back with however large: dropped, it left the object half split
                undo.keepNextStepWhateverItsSize();
                inventory.clearLeftNothing();// not all of it was written
            }
        }
        inventory.clearLeftNothing();
        const bool pushed = undo.pushCount() != pushesBefore;
        if (tour.cancelled || !unwritten.empty()) {
            // a part-written object is worse than none: roll this one back on its own
            if (pushed) {
                undo.undoDiscarding(parent);
            }
            if (tour.cancelled) {
                cancelled = true;
                break;
            }
            fail(g, QObject::tr("%n block(s) of it would not load to be written", "", static_cast<int>(unwritten.size())));
            continue;
        }

        // the books: tree status and tags — and the undo step they ride with
        auto side = std::make_shared<SkelwsSide>();
        std::vector<std::uint64_t> pieces;
        std::vector<std::pair<std::uint64_t, Coordinate>> jumpTargets;
        for (std::size_t k = 1; k < newId.size(); ++k) {
            if (newId[k] == 0) {
                continue;
            }
            side->captureId(newId[k]);
            pieces.push_back(newId[k]);
            // a node of the piece's own tree is a better place to jump to than the inventory's pick
            const auto * t = g.trees[k - 1];
            for (std::size_t i = 0; i < t->pos.size(); ++i) {
                if (t->labels[i] && g.ids.count(*t->labels[i]) != 0) {
                    const int w[3]{t->pos[i].x / vol.step[0], t->pos[i].y / vol.step[1], t->pos[i].z / vol.step[2]};
                    const auto v = place(w);
                    if (inGrid(v) && result.labels[cell(v[0], v[1], v[2])] == k) {
                        jumpTargets.emplace_back(newId[k], t->pos[i]);
                        break;
                    }
                }
            }
        }
        for (const auto id : g.ids) {
            side->captureId(id);
        }
        for (auto * t : g.trees) {
            side->captureTree(t->treeId);
        }
        // the nodes this split moves onto their pieces: those merge tracing recorded a fragment for, on the object
        std::vector<std::pair<nodeListElement *, std::uint64_t>> movedNodes;
        for (std::size_t k = 0; k < g.trees.size() && pushed; ++k) {
            const auto & t = *g.trees[k];
            const auto piece = k + 1 < newId.size() ? newId[k + 1] : 0;
            auto * tree = Skeletonizer::singleton().findTreeByTreeID(t.treeId);
            if (piece == 0 || tree == nullptr || tree->nodes.size() != t.labels.size()) {
                continue;
            }
            std::size_t i = 0;
            for (auto & node : tree->nodes) {
                const auto & label = t.labels[i++];
                if (label && g.ids.count(*label) != 0 && fragmentOf(node)) {
                    side->captureNode(node);
                    movedNodes.emplace_back(&node, piece);
                }
            }
        }
        for (const auto & [id, pos] : jumpTargets) {
            side->captureJump(id);// as undo leaves it; current() then keeps the tree's node for redo
        }
        if (pushed) {
            batch = undo.foldIntoBatch(batch, QObject::tr("Skeleton watershed"));
            undo.addSideToBatch(batch, side);
        }
        if (pushed || undo.droppedForSize()) {// a step that came out too large to keep still split it
            objectBatches.push_back(pushed ? batch : 0);
        }
        inventory.setJumpTargets(jumpTargets);
        for (const auto id : pieces) {
            inventory.setTag(id, request.tag);
        }
        for (const auto id : g.ids) {
            inventory.setTag(id, request.tag);// the remainder, and so the object as it was
        }
        for (const auto & [node, piece] : movedNodes) {
            setFragment(*node, piece);
        }
        const auto listed = [](const std::vector<skelws::Label> & labels, const std::size_t k){
            return std::find(std::begin(labels), std::end(labels), static_cast<skelws::Label>(k)) != std::end(labels);
        };
        for (std::size_t k = 0; k < g.trees.size(); ++k) {
            auto & t = *g.trees[k];
            const auto piece = k + 1 < newId.size() ? newId[k + 1] : 0;
            if (piece != 0) {
                QVariantHash status{{skelwsprop::Status, skelwsprop::Done}, {skelwsprop::Object, QString::number(t.label)},
                                    {skelwsprop::Piece, QString::number(piece)}, {skelwsprop::Run, run},
                                    {skelwsprop::Tag, request.tag}, {skelwsprop::Nodes, t.hash}};
                if (listed(result.islands, k + 1)) {
                    status.insert(skelwsprop::Seed, skelwsprop::SeedSliver);
                    ++tally.slivers;
                } else if (listed(result.moved, k + 1)) {
                    status.insert(skelwsprop::Seed, skelwsprop::SeedMoved);
                    ++tally.seedsMoved;
                }
                setStatus(t, status, nullptr);
            } else {
                ++tally.failedPieces;
                setStatus(t, {{skelwsprop::Status, skelwsprop::Failed}, {skelwsprop::Object, QString::number(t.label)},
                              {skelwsprop::Run, run}, {skelwsprop::Tag, request.tag},
                              {skelwsprop::Note, QObject::tr("its seed was covered by another tree's or lost to the cut")}}, nullptr);
            }
        }
        ++tally.objects;
        tally.pieces += pieces.size();
        tally.binned = tally.binned || binned;
        report.changed = true;
    }

    // trees left alone on their object, and those on none
    if (!cancelled) {
        for (auto & g : groups) {
            if (g.trees.size() != 1) {
                continue;
            }
            auto & t = *g.trees.front();
            ++tally.single;
            if (t.props.value(skelwsprop::Status).toString() == skelwsprop::Done && t.props.value(skelwsprop::Piece).toString() == QString::number(t.label)) {
                continue;// alone on its own piece: still split
            }
            setStatus(t, {{skelwsprop::Status, skelwsprop::Single}, {skelwsprop::Object, QString::number(t.label)}, {skelwsprop::Run, run}}, statusSide.get());
        }
        for (auto * t : offObject) {
            ++tally.offObject;
            setStatus(*t, {{skelwsprop::Status, skelwsprop::OffObject}, {skelwsprop::Run, run},
                           {skelwsprop::Note, t->unreadable == t->pos.size() ? QVariant{QObject::tr("its nodes could not be read")} : QVariant{}}}, statusSide.get());
        }
        for (const auto & g : groups) {
            const bool allDone = std::all_of(std::begin(g.trees), std::end(g.trees), [](const TreeRec * t){ return t->doneUnchanged(); });
            tally.alreadySplit += request.all && g.trees.size() >= 2 && allDone ? 1 : 0;
        }
    }
    if (batch != 0 && !statusSide->trees.empty()) {
        undo.addSideToBatch(batch, statusSide);
    }

    // the report
    QStringList parts;
    if (tally.objects != 0) {
        parts << QObject::tr("Split %n object(s)", "", static_cast<int>(tally.objects))
                 + QObject::tr(" into %n piece(s)", "", static_cast<int>(tally.pieces))
                 + (tally.firstId != 0 ? QObject::tr(" (ids %1–%2)").arg(tally.firstId).arg(tally.lastId) : QString{})
                 + QObject::tr(", tagged “%1”.").arg(request.tag);
        if (!idsSafe) {
            parts << idsWarning;
        }
    } else if (!cancelled) {
        parts << QObject::tr("Nothing was split.");
    }
    if (cancelled) {
        parts << (tally.objects != 0 ? QObject::tr("Cancelled; the objects already split are kept.") : QObject::tr("Cancelled; nothing was changed."));
    }
    if (tally.failedPieces != 0) {
        parts << QObject::tr("%n tree(s) got no piece: a later tree's seed covered theirs.", "", static_cast<int>(tally.failedPieces));
    }
    if (tally.seedsMoved != 0) {
        parts << QObject::tr("%n tree(s) at the edge of their part would have got only a sliver round their seed, so their seeds were "
                             "moved to its middle and the cut to the next narrowest neck.", "", static_cast<int>(tally.seedsMoved));
    }
    if (tally.slivers != 0) {
        parts << QObject::tr("%n tree(s) still got only a sliver round their seed, with no neck between them and another tree's part "
                             "to cut at instead; their Watershed column says “only a sliver”.", "", static_cast<int>(tally.slivers));
    }
    if (tally.single != 0) {
        parts << QObject::tr("%n tree(s) alone on their object.", "", static_cast<int>(tally.single));
    }
    if (tally.offObject != 0) {
        parts << QObject::tr("%n tree(s) not on any object.", "", static_cast<int>(tally.offObject));
    }
    if (tally.alreadySplit != 0) {
        parts << QObject::tr("%n object(s) already split and unchanged.", "", static_cast<int>(tally.alreadySplit));
    }
    if (!tally.refused.empty()) {
        QStringList shown;
        for (std::size_t i = 0; i < tally.refused.size() && i < 3; ++i) {
            shown << tally.refused[i];
        }
        parts << QObject::tr("Not split: %1%2.").arg(shown.join(QStringLiteral("; ")))
                 .arg(tally.refused.size() > 3 ? QObject::tr(" and %n more", "", static_cast<int>(tally.refused.size() - 3)) : QString{});
    }
    if (tally.binned) {
        parts << QObject::tr("A large object was split at half resolution, so its cut is two voxels wide.");
    }
    if (tally.truncated) {
        parts << QObject::tr("An object reached past the movement area; only the part inside was split.");
    }
    if (report.changed) {
        /* What undo can still take back, asked of the history rather than assumed: an object's
         * step over the size ceiling clears the history, and a run over a gigabyte goes on in a
         * second step, which pushes the first out. Either way it is the earliest objects that
         * go, so what is left is always the last ones. */
        std::set<std::uint64_t> held;
        std::size_t undoable = 0, inNewest = 0;
        for (const auto b : objectBatches) {
            if (undo.holdsBatch(b)) {
                held.insert(b);
                ++undoable;
                inNewest += b == batch;
            }
        }
        if (undoable == 0) {
            parts << QObject::tr("It was too large to keep in the undo history.");
        } else if (undoable < objectBatches.size()) {
            parts << QObject::tr("Undo takes back only the last %1 of the %n objects split: the others were more than the undo history holds.",
                                 "", static_cast<int>(objectBatches.size())).arg(undoable);
        }
        if (held.size() > 1) {
            parts << QObject::tr("It takes %n undo steps.", "", static_cast<int>(held.size()));
        }
        undo.renameBatch(batch, QObject::tr("Skeleton watershed: %n object(s)", "", static_cast<int>(inNewest)));
    }
    report.message = parts.join(QStringLiteral(" "));
    return report;
}
