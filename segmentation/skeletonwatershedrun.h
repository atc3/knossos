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

/* Splitting objects along their skeletons, inside KNOSSOS: the policy layer over
 * skeletonwatershed.h, as objectmorphology.cpp is over morphology.h.
 *
 * That header decides what the pieces are; this one decides which objects to split, reads
 * them out of the volume, writes the pieces back and keeps the books — tree status,
 * inventory rows and tags, undo.
 *
 * ## Which trees split which object
 *
 * As the offline script (3dem's san/apply_knossos_skeleton_splits.py) does it. A tree's
 * object is the most common non-background id under its nodes; a merged object is one
 * object, all of its ids together. Trees on the same object are split together, one piece
 * each, numbered in the annotation's tree order. Nodes on anything else are dropped, and
 * only edges between kept nodes are drawn. A tree alone on its object changes nothing.
 * Synapse trees are not seeds.
 *
 * The order only matters where two trees' seeds overlap (the later one keeps the voxels) and
 * where two pieces of equal size meet (the later one gives up the cut). The offline script
 * takes its trees from knossos_utils, which holds them in a set, so it has no fixed order
 * there and those two cases can come out either way from one run to the next.
 *
 * ## What it reads
 *
 * Only the label layer (LabelOnlyLoading). The object's extent is not known in advance, so
 * it is found block by block, starting from the blocks the trees' seeds lie in and going
 * on wherever the object touches a block face. A block that will not load stops the
 * object: a mask with a hole in it would be cut wrongly, and quietly. The region is the
 * extent plus one voxel, which is all the arithmetic needs — the offline script's 32-voxel
 * margin changes nothing but memory. An object larger than BIG_BOX_VOXELS is split at half
 * resolution, as offline; eight times that is refused.
 *
 * ## The trees are not touched
 *
 * Nodes stay where they are. What a run records about each tree goes into its properties
 * (`skelws`, `skelws_id`, … — see the .cpp), which the annotation saves as attributes of the
 * tree's <thing> element. */

#include <QString>

#include <cstdint>
#include <unordered_map>
#include <vector>

class QWidget;

struct SkelwsRequest {
    // the trees to split the objects of; the other trees on those objects take part too
    std::vector<std::uint64_t> treeIds;
    // every object with two or more trees, except those already split and not changed since
    bool all{false};
    QString tag{"skelws"};
    int iterations{1};// seed dilation, the offline --marker-iters
};

struct SkelwsReport {
    bool changed{false};
    QString message;
};

SkelwsReport runSkeletonWatershed(const SkelwsRequest & request, QWidget * parent);

namespace skelwsprop {
// tree property keys
inline const QString Status = QStringLiteral("skelws");      // done | single | offobject | failed
inline const QString Object = QStringLiteral("skelws_object");// the id the tree was on
inline const QString Piece = QStringLiteral("skelws_id");     // the id its piece got
inline const QString Run = QStringLiteral("skelws_run");      // when
inline const QString Tag = QStringLiteral("skelws_tag");
inline const QString Nodes = QStringLiteral("skelws_nodes");  // hash of the seed it was split with
inline const QString Note = QStringLiteral("skelws_note");    // why it failed
// a done tree whose piece first came out as a sliver round its seed: moved | sliver (see skelws::reseedIslands)
inline const QString Seed = QStringLiteral("skelws_seed");
inline const QString Prefix = QStringLiteral("skelws");

inline const QString Done = QStringLiteral("done");
inline const QString Single = QStringLiteral("single");
inline const QString OffObject = QStringLiteral("offobject");
inline const QString Failed = QStringLiteral("failed");
inline const QString SeedMoved = QStringLiteral("moved");  // its seed was extended uphill, and the cut moved to the next neck
inline const QString SeedSliver = QStringLiteral("sliver");// no other neck: the sliver is what it got
}

class treeListElement;
/* A hash of a tree's nodes and edges, to tell whether it changed since it was split. Of each
 * node's position and its place in the tree, not its id, because a merge load gives merged
 * nodes new ids: hashed by id, every split tree of a merged file read as changed since. */
QString skelwsSeedHash(const treeListElement & tree);
/* For trees just loaded: a split record (skelws_nodes) written by an older version, a hash of
 * node ids, becomes skelwsSeedHash's where it still matches. `fileIdOf` maps a merged node's
 * new id back to the one in the file, which is what that hash was of. */
void skelwsUpgradeSeedHashes(const std::vector<treeListElement *> & trees, const std::unordered_map<std::uint64_t, std::uint64_t> & fileIdOf);
/* Forgets every tree's split record (the skelws_* properties): the painting they describe
 * has been dropped, as a merge load keeping only the skeleton does. */
void skelwsForgetSplits();
