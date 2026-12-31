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

#include <optional>

/* Undo for segmentation edits, at cube granularity.
 *
 * Not a command model: nothing has to be expressed as an invertible operation, so a flood
 * fill that escaped through a one-voxel gap and swallowed a whole plane is no harder to
 * undo than a single brush stamp. An operation declares a scope; the first time it touches
 * a cube, that cube's current contents are snappy-compressed into the entry. Undo puts
 * them back.
 *
 * Cubes are the right unit because they are already what KNOSSOS compresses, evicts and
 * saves — and because restoring one does not require it to be resident, which matters when
 * the thing you want to undo is now hundreds of sections behind you.
 *
 * The object graph rides along: voxels alone would leave objects whose voxels are gone
 * still sitting in the segmentation table. */

#include "coordinate.h"
#include "segmentation/shapeinterpolation.h"

#include <QByteArray>
#include <QDateTime>
#include <QObject>
#include <QString>

#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

class QWidget;
struct DeletedSkeleton;// skeleton/skeletonizer.h

/* Something outside the overlay that an operation changed along with its voxels — a tree's
 * properties, an inventory row — and that undo has to put back with them, or the two drift
 * apart: the voxels of a split undone while its trees still say "split".
 *
 * Holds the state it will restore. current() reads the same things as they are now, which
 * is what the opposite stack needs to go the other way. */
class UndoSide {
public:
    virtual ~UndoSide() = default;
    virtual std::shared_ptr<const UndoSide> current() const = 0;
    virtual void restore() const = 0;
    virtual std::size_t bytes() const { return 0; }
};

struct UndoEntry {
    QString description;
    QDateTime when;
    std::size_t layerId{0};
    std::size_t magIndex{0};// the snappy cache is per magnification
    std::unordered_map<CoordOfCube, std::string> cubes;// compressed contents *before* the edit
    QByteArray mergelist;  // empty when the operation left the object graph alone
    std::vector<std::uint64_t> selectedObjectIds;// not part of the mergelist format
    // colour keys the mergelist cannot carry; see Segmentation::detachedColorKeys
    std::vector<std::pair<std::uint64_t, std::uint64_t>> detachedColorKeys;
    std::uint64_t subObjectHighestId{0}, objectHighestId{0}, objectHighestIndex{0};
    // key slices live in memory, not in the overlay, so they roll back with the voxels
    ShapeInterpolation::State shapeInterpolation;
    /* A node placed in merge tracing mode, which undo removes before restoring the graph.
     *
     * Merge tracing merges as a side effect of placing a node: the node records which
     * fragment it sits on, and the tree counts those. Restoring the graph alone would split
     * the objects while the node went on claiming the fragment, so the node goes too. There
     * is no skeleton undo to put it back, so a step like this cannot be redone. */
    std::optional<std::uint64_t> placedNodeId;
    /* Merge tracing nodes deleted in this step, which undo puts back before restoring the graph.
     * The same as a placement the other way round, and like one it cannot be redone. See
     * DeletedSkeleton. */
    std::shared_ptr<const DeletedSkeleton> deletedSkeleton;
    /* Restored after the voxels and the graph, newest first, so where two cover the same
     * thing the oldest — the state before the whole step — is what remains. */
    std::vector<std::shared_ptr<const UndoSide>> sides;
    // nonzero while a run is folding its steps into this one; see foldIntoBatch()
    std::uint64_t batch{0};
    std::size_t ownBytes{0};// cube snapshots, graph and sides: what this step holds alone
    /* What dropping this step frees: ownBytes, plus the key slices of shapeInterpolation
     * that no step dropped after it shares. Kept current by UndoStack::enforceBudget(). */
    std::size_t bytes{0};
};

class UndoStack : public QObject {
    Q_OBJECT
public:
    static UndoStack & singleton() {
        static UndoStack instance;
        return instance;
    }

    bool canUndo() const { return !past.empty(); }
    bool canRedo() const { return !future.empty(); }
    const std::deque<UndoEntry> & undoEntries() const { return past; }
    const std::deque<UndoEntry> & redoEntries() const { return future; }
    std::size_t totalBytes() const;
    bool droppedForSize() const { return droppedBecauseTooLarge; }

    /* How many steps are kept, undo and redo each. Set from the History window and
     * remembered across launches. The step count is the limit you normally meet; under it
     * there is also a ceiling on memory (MAX_TOTAL_BYTES in undostack.cpp), which evicts
     * the oldest steps whatever the count when a few very large ones fill it. Lowering the
     * count drops the oldest steps straight away. */
    static constexpr std::size_t DEFAULT_MAX_STEPS = 30;
    static constexpr std::size_t MAX_STEPS_LIMIT = 500;
    std::size_t maxStepCount() const { return maxSteps; }
    void setMaxSteps(std::size_t steps);

    void undo(QWidget * parent);
    // Undoes the newest step and forgets it, leaving nothing to redo — for an edit
    // abandoned as it happened, which nobody will want back.
    void undoDiscarding(QWidget * parent);
    void redo(QWidget * parent);
    // Rewind or replay until `stepsBack` entries remain undone (0 = newest state).
    void moveTo(int stepsBack, QWidget * parent);
    void clear();

    // called by the recording hooks; no-ops when no scope is open
    void beginScope(const QString & description);
    void endScope();
    bool recordCube(std::size_t layerId, const CoordOfCube &, const void * rawCube);
    bool scopeOpen() const { return depth != 0; }
    /* Attaches to the step the open scope is building, for state its maker goes on filling in
     * as the operation runs; see UndoSide. Nothing happens when no scope is open. */
    void addPendingSide(std::shared_ptr<const UndoSide> side);
    // moves on each time an outermost scope opens, so such a side's maker can tell its step is over
    std::uint64_t scopeSerial() const { return scopes; }
    // marks the open scope as the placement of this merge tracing node; see UndoEntry
    void notePlacedNode(const std::uint64_t nodeId) { if (depth != 0) { pending.placedNodeId = nodeId; } }
    // marks the open scope as the deletion of these merge tracing nodes; see UndoEntry
    void noteDeletedSkeleton(std::shared_ptr<const DeletedSkeleton> deleted) { if (depth != 0) { pending.deletedSkeleton = std::move(deleted); } }

    /* One history step for an operation over many objects, each written in its own scope.
     *
     * Each object gets its own UndoScope so that one whose write fails part-way can be
     * rolled back alone (undoDiscarding()) without losing the ones before it. Once an
     * object's step is in, this folds it into the run's step: cubes the run had already
     * snapshotted keep their older snapshot, which is the state before the run. So the run
     * is one step, and it can never push the user's own history out by itself.
     *
     * A fold that would take the step over the size ceiling (MAX_STEP_BYTES) is not done:
     * a step over it is dropped outright, history and all. The new step starts a second
     * batch instead, and the id returned is that batch's. Pass 0 to start the first. */
    std::uint64_t foldIntoBatch(std::uint64_t batch, const QString & description);
    /* Ends the run foldIntoBatch() was folding into. Until then the run's step is never
     * evicted to make room: the newest object's step lands beside it before the fold, and
     * the two together could pass the memory ceiling, which dropped the run's own step from
     * under it while its report still offered to undo it. */
    void closeBatch() { openBatch = 0; }
    // whether a step of this batch is still in the history, to undo or to redo
    bool holdsBatch(std::uint64_t batch) const;
    /* Keeps the step the outermost scope closes next even if it is over the size ceiling,
     * for a caller about to roll it straight back (undoDiscarding()): dropped, it would leave
     * nothing to roll back with, and the edit half done. Older steps make room as usual. */
    void keepNextStepWhateverItsSize() { keepOversize = true; }
    // how many steps endScope() has pushed, to tell whether a scope left one
    std::uint64_t pushCount() const { return pushes; }
    /* Attach to, or rename, the newest step of a batch (foldIntoBatch()), not whatever step
     * is newest: a run lets events through while it waits, and the newest step was once
     * another one by the time it finished. Nothing happens when no step in the past holds
     * the batch. See UndoSide. */
    void addSideToBatch(std::uint64_t batch, std::shared_ptr<const UndoSide> side);
    void renameBatch(std::uint64_t batch, const QString & description);
    /* Whether a change to voxels now is being recorded: inside a scope, or while undo or redo
     * puts a step back. A change outside both cannot be undone, and stepClosing() never hears
     * of it, so whatever keeps track of voxels from these has to treat it as unknown. */
    bool recording() const { return depth != 0 || applying; }
    /* A step's snapshot of one block, as the block's bytes: what recordCube() took. False for
     * anything that does not decompress to exactly `bytes`. */
    static bool unpackSnapshot(const std::string & packed, void * out, std::size_t bytes);

signals:
    void changed();
    /* An operation that changed voxels is ending: `step` holds each block it changed, as it
     * was before. Emitted while the scope is still open, so a listener can attach sides
     * (addPendingSide) and flags that undo the step along with its voxels. Before the size
     * check, so it is heard even when the step turns out too large to keep. Connect directly:
     * UndoEntry is no type Qt can queue, and the blocks are only as described for now. */
    void stepClosing(const UndoEntry & step);

private:
    UndoStack() = default;
    void applyEntry(UndoEntry & entry, std::deque<UndoEntry> & opposite, QWidget * parent);
    // these reach into Segmentation's internals, so they have to be members —
    // friendship does not extend to free functions
    static std::vector<std::uint64_t> selectedObjectIds();
    static void refreshGraphSnapshot();
    static void restoreGraph(const UndoEntry &);
    // Put the brush back on the id it was on before the undo, if that id still exists.
    static void reinstatePaintTarget(bool background, const std::vector<std::uint64_t> & objectIds);
    // Charge an entry for everything it retains, not only its compressed cubes.
    static void accountForEntry(UndoEntry &);
    void enforceBudget();
    // sets every entry's `bytes`, charging each shared key slice to one entry only
    void chargeSharedSlices();

    std::deque<UndoEntry> past, future;
    UndoEntry pending;
    int depth{0};
    std::size_t maxSteps{DEFAULT_MAX_STEPS};
    std::uint64_t graphRevisionAtScopeStart{0};
    std::uint64_t mergeRevisionAtScopeStart{0};
    bool droppedBecauseTooLarge{false};
    std::uint64_t pushes{0};
    std::uint64_t scopes{0};
    std::uint64_t lastBatch{0};
    std::uint64_t openBatch{0};// see closeBatch()
    bool keepOversize{false};  // see keepNextStepWhateverItsSize()
    bool applying{false};// inside applyEntry()
};

/* RAII scope. Nested scopes collapse into the outermost one, so a helper that opens its
 * own scope inside a larger operation does not split it into two undo steps. */
class UndoScope {
public:
    explicit UndoScope(const QString & description) { UndoStack::singleton().beginScope(description); }
    ~UndoScope() { UndoStack::singleton().endScope(); }
    UndoScope(const UndoScope &) = delete;
    UndoScope & operator=(const UndoScope &) = delete;
};
