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

#include "undostack.h"

#include "skeleton/skeletonizer.h"

#include "annotation/annotation.h"
#include "dataset.h"
#include "loader.h"
#include "segmentation/cubeloader.h"
#include "segmentation/segcode.h"
#include "segmentation/segmentation.h"
#include "segmentation/shapeinterpolation.h"
#include "stateInfo.h"
#include "widgets/historytimeline.h"
#include "viewer.h"

#include <QApplication>
#include <QBuffer>
#include <QSignalBlocker>
#include <QTextStream>

#include <snappy.h>

#include <algorithm>
#include <utility>

namespace {
/* Ceiling on a single step: one over it drops the whole history (see endScope()).
 *
 * Until December 2026 this was also the ceiling on everything the stack retained. Was
 * 2 GiB, on the reasoning that label data is mostly runs of one id so a 16 MiB cube
 * compresses to well under 1 MiB and 2 GiB is therefore an enormous amount of history.
 * Both halves of that were true and the conclusion still wrong: the figure being compared
 * against only counted the compressed cubes, so the real retention was larger by however
 * much the key-slice masks came to, and 2 GiB of genuinely-accounted history sits on top
 * of a supercube that is already gigabytes.
 *
 * Then measurement said the stack was holding 15-51 MiB in real sessions while the process
 * was at several gigabytes, i.e. the history was never the problem. So the ceiling is back
 * up: its only remaining job is to bound a pathological single operation, and being tight
 * about it costs something real — an entry over the ceiling drops the whole history, and
 * the operation most likely to be that large is accepting a long interpolation chain, which
 * is exactly when undo is worth having. */
constexpr std::size_t MAX_STEP_BYTES = 1024ull * 1024 * 1024;

/* Ceiling on everything the stack retains, past and future together. Going over it evicts
 * the oldest steps, never the newest, so it shortens history rather than dropping it.
 *
 * Separate from the single-step ceiling since snapshots are compressed twice (see pack())
 * and key slices are shared between steps: a session that held 15-51 MiB of history now
 * holds a few, and a gigabyte of retained history is no longer something a run of ordinary
 * steps can reach. Only a run of very large ones meets this. */
constexpr std::size_t MAX_TOTAL_BYTES = 256ull * 1024 * 1024;

/* Undo's snapshot of a cube: snappy, compressed again with snappy.
 *
 * Snappy alone cannot go below about 1/21 of its input (one copy op covers at most 64
 * bytes), so a 16 MiB cube was never under ~770 KiB, even one holding a single id, and an
 * edited cube is rarely far above that. On label data snappy's output is itself long runs
 * of identical copy ops, which a second pass shrinks another 10-20x for ~0.2 ms a cube
 * (measured on three datasets, December 2026). The loader's cache of edited cubes keeps
 * plain snappy, so the evicted path converts where the two meet. */
std::string pack(const std::string & snappyCube) {
    return Loader::compressCube(snappyCube.data(), snappyCube.size());
}

bool unpack(const std::string & packed, std::string & snappyCube) {
    return snappy::Uncompress(packed.data(), packed.size(), &snappyCube);
}

/* A snapshot holds the slot's bytes, a 32-bit code per voxel (segcode.h). The loader's cache
 * of edited cubes, which the evicted path hands blocks to and reads them back from, holds
 * 64-bit ids. These convert, snappy to snappy; nullopt for anything not exactly `voxels`. */
std::optional<std::string> idsFromCodes(const std::string & snappyCodes, const std::size_t voxels) {
    std::size_t length{0};
    if (!snappy::GetUncompressedLength(snappyCodes.data(), snappyCodes.size(), &length) || length != voxels * sizeof(SegCode)) {
        return std::nullopt;
    }
    const std::unique_ptr<SegCode[]> codes{new SegCode[voxels]};
    if (!snappy::RawUncompress(snappyCodes.data(), snappyCodes.size(), reinterpret_cast<char *>(codes.get()))) {
        return std::nullopt;
    }
    return segcode::compressAsIds(codes.get(), voxels);
}

std::optional<std::string> codesFromIds(const std::string & snappyIds, const std::size_t voxels) {
    const std::unique_ptr<SegCode[]> codes{new SegCode[voxels]};
    if (!segcode::uncompressIds(snappyIds.data(), snappyIds.size(), codes.get(), voxels)) {
        return std::nullopt;
    }
    return Loader::compressCube(codes.get(), voxels * sizeof(SegCode));
}

// what one step would hold were nothing shared with its neighbours, for MAX_STEP_BYTES
std::size_t stepBytes(const UndoEntry & entry) {
    return entry.ownBytes + entry.shapeInterpolation.bytes();
}

QByteArray serializeMergelist() {
    QByteArray out;
    QTextStream stream(&out, QIODevice::WriteOnly);
    Segmentation::singleton().mergelistSave(stream);
    stream.flush();
    return out;
}

// The mergelist is megabytes of text on a large annotation and most operations only move
// voxels, so it is re-serialised only when the object graph has actually changed since
// last time. QByteArray is implicitly shared, so entries taken between two graph changes
// all reference one buffer.
QByteArray cachedMergelist;
std::vector<std::uint64_t> cachedSelection;
std::vector<std::pair<std::uint64_t, std::uint64_t>> cachedDetachedColorKeys;
std::uint64_t cachedRevision = std::numeric_limits<std::uint64_t>::max();

}

std::vector<std::uint64_t> UndoStack::selectedObjectIds() {
    std::vector<std::uint64_t> ids;
    const auto & seg = Segmentation::singleton();
    for (const auto index : seg.selectedObjectIndices) {
        ids.push_back(seg.objects[index].id);
    }
    return ids;
}

void UndoStack::refreshGraphSnapshot() {
    const auto revision = Segmentation::singleton().graphRevision;
    if (revision != cachedRevision) {
        cachedMergelist = serializeMergelist();
        cachedSelection = selectedObjectIds();
        cachedDetachedColorKeys = Segmentation::singleton().detachedColorKeys();
        cachedRevision = revision;
    }
}

/* Replaces the object graph wholesale. mergelistLoad appends rather than replacing, and
 * createObjectFromSubobjectId silently renumbers an object whose id already exists, so
 * clearing first is not optional. Selection is not part of the mergelist format at all and
 * has to be re-applied by id — indices are not stable across object removal. */
void UndoStack::restoreGraph(const UndoEntry & entry) {
    auto & seg = Segmentation::singleton();
    seg.bulkOperation([&entry, &seg](){
        seg.mergelistClear();
        QByteArray copy = entry.mergelist;
        QTextStream stream(&copy, QIODevice::ReadOnly);
        seg.mergelistLoad(stream);
        seg.restoreDetachedColorKeys(entry.detachedColorKeys);
        for (const auto id : entry.selectedObjectIds) {
            if (const auto it = seg.objectIdToIndex.find(id); it != std::end(seg.objectIdToIndex)) {
                seg.selectObject(it->second);
            }
        }
    });
    // restore the id watermarks too, so redo hands out the same ids the original did
    Segmentation::SubObject::highestId = entry.subObjectHighestId;
    Segmentation::Object::highestId = entry.objectHighestId;
    Segmentation::Object::highestIndex = entry.objectHighestIndex;
}

/* Undo rolls back voxels; it must not also move the brush.
 *
 * restoreGraph() re-selects whatever was selected when the edit was *made*, which is right
 * for the object graph — objects have to come back selected as they were — but wrong for
 * the brush: whichever id the user was painting with when they pressed Ctrl+Z is still the
 * one they mean to paint with, and jumping them onto some earlier object means the next
 * stroke lands on the wrong label without any of that being visible.
 *
 * The one case where the earlier selection has to stand is an undo that removed the very
 * object the brush was pointing at — there is nothing to go back to then. */
void UndoStack::reinstatePaintTarget(const bool background, const std::vector<std::uint64_t> & objectIds) {
    auto & seg = Segmentation::singleton();
    if (background) {
        seg.setPaintingBackground(true);
        return;
    }
    std::vector<std::uint64_t> indices;
    for (const auto id : objectIds) {
        if (const auto it = seg.objectIdToIndex.find(id); it != std::end(seg.objectIdToIndex)) {
            indices.push_back(it->second);
        }
    }
    if (indices.empty()) {
        return;// the object the brush was on is gone; leave the entry's own selection
    }
    seg.bulkOperation([&seg, &indices](){
        seg.clearObjectSelection();
        for (const auto index : indices) {
            seg.selectObject(index);
        }
    });
}

std::size_t UndoStack::totalBytes() const {
    std::size_t bytes{0};
    for (const auto * stack : {&past, &future}) {
        for (const auto & entry : *stack) {
            bytes += entry.bytes;
        }
    }
    return bytes;
}

void UndoStack::setMaxSteps(const std::size_t steps) {
    const auto clamped = std::clamp<std::size_t>(steps, 1, MAX_STEPS_LIMIT);
    if (clamped == maxSteps) {
        return;
    }
    maxSteps = clamped;
    enforceBudget();// a lower limit takes effect at once, oldest steps first
    emit changed();
}

void UndoStack::beginScope(const QString & description) {
    if (depth++ != 0) {
        return;// nested scopes collapse into the outermost operation
    }
    ++scopes;
    const auto & seg = Segmentation::singleton();
    pending = UndoEntry{};
    pending.description = description;
    pending.when = QDateTime::currentDateTime();
    pending.layerId = seg.layerId;
    pending.magIndex = Dataset::datasets[seg.layerId].magIndex;
    refreshGraphSnapshot();
    pending.mergelist = cachedMergelist;
    pending.selectedObjectIds = cachedSelection;
    pending.detachedColorKeys = cachedDetachedColorKeys;
    pending.subObjectHighestId = seg.highestSubobjectId();
    pending.objectHighestId = Segmentation::Object::highestId;
    pending.objectHighestIndex = Segmentation::Object::highestIndex;
    pending.shapeInterpolation = ShapeInterpolation::singleton().saveState();
    graphRevisionAtScopeStart = seg.graphRevision;
    mergeRevisionAtScopeStart = seg.mergeRevision;
}

/* Returns whether this call is the one that took the snapshot, so a caller that turns out
 * not to have written anything can hand it back — see discardCube(). */
bool UndoStack::recordCube(const std::size_t layerId, const CoordOfCube & cubeCoord, const void * const rawCube) {
    if (depth == 0 || rawCube == nullptr || layerId != pending.layerId) {
        return false;
    }
    if (pending.cubes.find(cubeCoord) != std::end(pending.cubes)) {
        return false;// already have this cube's "before" state for this operation
    }
    /* Exact size (see Loader::compressCube). Compressing straight into the entry's string
     * left each snapshot holding snappy's worst-case buffer, ~19.6 MB for a 16 MiB cube,
     * while the budget below counted only the compressed length. */
    auto & compressed = pending.cubes[cubeCoord];
    compressed = pack(Loader::compressCube(rawCube, overlayCubeBytes(layerId)));
    pending.ownBytes += compressed.capacity();// what it really holds, not just its length
    return true;
}


/* Everything an entry retains, not just the part that was easy to measure.
 *
 * `ownBytes` accumulates compressed cube snapshots as they are recorded, which for a long
 * time was taken to be the whole cost. It is not: an entry also carries the shape-
 * interpolation key slices and, when the object graph moved, the serialised mergelist. On
 * a long chain over a large object the masks alone run to tens of megabytes per entry, so
 * the stack could sit several times over its own ceiling while every number the budget
 * looked at said it was well inside.
 *
 * The key slices are not added here: steps share the ones they have in common, so they are
 * charged across the whole stack at once, by chargeSharedSlices(). */
void UndoStack::accountForEntry(UndoEntry & entry) {
    // implicitly shared between entries taken between two graph changes, so this
    // over-counts a run of them — deliberately, since the budget should err high
    entry.ownBytes += static_cast<std::size_t>(entry.mergelist.size());
    entry.ownBytes += entry.selectedObjectIds.capacity() * sizeof(std::uint64_t);
    for (const auto & side : entry.sides) {
        entry.ownBytes += side->bytes();
    }
    entry.bytes = entry.ownBytes;// until chargeSharedSlices() adds its key slices
}

std::uint64_t UndoStack::foldIntoBatch(const std::uint64_t batch, const QString & description) {
    if (past.empty()) {
        return batch;
    }
    auto & newest = past.back();
    if (batch != 0 && newest.batch == batch) {
        return batch;// no new step since the last fold
    }
    const auto startBatch = [&](){
        newest.batch = ++lastBatch;
        newest.description = description;
        openBatch = newest.batch;
        emit changed();
        return newest.batch;
    };
    if (batch == 0 || past.size() < 2 || past[past.size() - 2].batch != batch || newest.batch != 0) {
        return startBatch();
    }
    auto & into = past[past.size() - 2];
    std::size_t added = 0;
    for (const auto & [cube, before] : newest.cubes) {
        if (into.cubes.find(cube) == std::end(into.cubes)) {
            added += before.capacity();
        }
    }
    for (const auto & side : newest.sides) {
        added += side->bytes();
    }
    if (stepBytes(into) + added > MAX_STEP_BYTES) {
        return startBatch();
    }
    for (auto & [cube, before] : newest.cubes) {
        into.cubes.emplace(cube, std::move(before));// keeps the older snapshot where both have one
    }
    for (auto & side : newest.sides) {
        into.sides.push_back(std::move(side));
    }
    into.ownBytes += added;
    into.description = description;
    past.pop_back();
    openBatch = batch;
    enforceBudget();
    emit changed();
    return batch;
}

bool UndoStack::holdsBatch(const std::uint64_t batch) const {
    const auto of = [batch](const UndoEntry & entry){ return entry.batch == batch; };
    return batch != 0 && (std::any_of(std::begin(past), std::end(past), of) || std::any_of(std::begin(future), std::end(future), of));
}

namespace {
template<typename Entries>
auto newestOfBatch(Entries & entries, const std::uint64_t batch) {
    return batch == 0 ? std::rend(entries)
                      : std::find_if(std::rbegin(entries), std::rend(entries), [batch](const UndoEntry & entry){ return entry.batch == batch; });
}
}

void UndoStack::addSideToBatch(const std::uint64_t batch, std::shared_ptr<const UndoSide> side) {
    const auto it = newestOfBatch(past, batch);
    if (it == std::rend(past) || !side) {
        return;
    }
    it->ownBytes += side->bytes();
    it->bytes += side->bytes();
    it->sides.push_back(std::move(side));
    emit changed();
}

void UndoStack::addPendingSide(std::shared_ptr<const UndoSide> side) {
    if (depth != 0 && side) {
        pending.sides.push_back(std::move(side));// its bytes are counted when the step is pushed
    }
}

void UndoStack::renameBatch(const std::uint64_t batch, const QString & description) {
    if (const auto it = newestOfBatch(past, batch); it != std::rend(past)) {
        it->description = description;
        emit changed();
    }
}

void UndoStack::endScope() {
    if (depth == 1 && !pending.cubes.empty()) {
        emit stepClosing(pending);
    }
    if (--depth != 0) {
        return;
    }
    const bool keepWhateverSize = std::exchange(keepOversize, false);
    /* An operation that changed no voxels used to be dropped outright, which made merges
     * impossible to undo: a merge is purely a change to the object graph, and the graph is
     * already captured at scope start and restored by applyEntry(). So a voxel-less scope is
     * kept when it merged or unmerged something — and only then, since a click that merely
     * selected a fragment (creating an object for it) is not something to step back through.
     * A merge tracing placement is kept whether or not it merged: those steps undo by
     * removing nodes, and they must come off in the order they went on, or an older node
     * would be cut out of the middle of a tree. */
    if (pending.cubes.empty() && !pending.placedNodeId && !pending.deletedSkeleton && Segmentation::singleton().mergeRevision == mergeRevisionAtScopeStart) {
        return;
    }
    accountForEntry(pending);
    if (stepBytes(pending) > MAX_STEP_BYTES && !keepWhateverSize) {
        // Being honest beats pretending: one operation too big to hold means the history
        // is gone, and the History window says so rather than showing stale entries.
        past.clear();
        future.clear();
        droppedBecauseTooLarge = true;
        pending = UndoEntry{};
        emit changed();
        return;
    }
    droppedBecauseTooLarge = false;
    past.push_back(std::move(pending));
    ++pushes;
    pending = UndoEntry{};
    future.clear();// a fresh edit truncates the redo tail
    enforceBudget();
    emit changed();
}

/* The ceiling covers the whole stack, redo included.
 *
 * endScope() clears `future` before calling this, so historically it only ever saw an
 * empty redo tail and measuring `past` alone was equivalent. That stopped being true once
 * undo() and redo() started calling it: a run of undos moves entries into `future`, where
 * nothing but the step-count limit applied to them. Charging them against the same
 * allowance keeps the total bounded however the entries are distributed between the two.
 *
 * Shared key slices are charged once, to the entry dropped last of those holding one (see
 * chargeSharedSlices()), so what eviction frees is what the budget expects it to free.
 * Dropping the oldest past entries frees exactly what they were charged and changes no
 * other entry's charge, which is why charging once before eviction is enough. */
void UndoStack::enforceBudget() {
    while (future.size() > maxSteps) {
        future.pop_front();
    }
    chargeSharedSlices();
    std::size_t futureBytes{0};
    for (const auto & entry : future) {
        futureBytes += entry.bytes;
    }
    std::vector<std::size_t> sizes;
    sizes.reserve(past.size());
    for (const auto & entry : past) {
        sizes.push_back(entry.bytes);
    }
    const auto allowance = futureBytes < MAX_TOTAL_BYTES ? MAX_TOTAL_BYTES - futureBytes : 0;
    auto evict = entriesToEvict(sizes, maxSteps, allowance);
    // nor a run's step while it is being built, nor anything after it (closeBatch())
    for (std::size_t i = 0; openBatch != 0 && i < evict; ++i) {
        if (past[i].batch == openBatch) {
            evict = i;
        }
    }
    for (; evict != 0; --evict) {
        past.pop_front();
    }
}

/* Each entry pays for its own snapshots and for the key slices it is the last to hold.
 *
 * Entries are taken in the order they are dropped: past oldest first, then future from
 * the step furthest ahead. A slice shared by a past and a future entry is charged to the
 * future one, which is what keeps it alive while past entries are evicted. */
void UndoStack::chargeSharedSlices() {
    std::vector<std::vector<std::pair<const SISlice *, std::size_t>>> holdings;
    holdings.reserve(past.size() + future.size());
    for (const auto * stack : {&past, &future}) {
        for (const auto & entry : *stack) {
            auto & held = holdings.emplace_back();
            for (const auto & [depth, slice] : entry.shapeInterpolation.slices) {
                held.emplace_back(slice.get(), slice->bytes() + sizeof(SISlice));
            }
        }
    }
    const auto charged = chargeToLastHolder(holdings);
    std::size_t i{0};
    for (auto * stack : {&past, &future}) {
        for (auto & entry : *stack) {
            entry.bytes = entry.ownBytes + charged[i++];
        }
    }
}

/* Restores `entry`, and fills `opposite` with what was there just before — so undo and
 * redo are the same operation pointed in different directions. */
bool UndoStack::unpackSnapshot(const std::string & packed, void * const out, const std::size_t bytes) {
    std::string snappyCube;
    std::size_t length{0};
    return unpack(packed, snappyCube) && snappy::GetUncompressedLength(snappyCube.data(), snappyCube.size(), &length)
            && length == bytes && snappy::RawUncompress(snappyCube.data(), snappyCube.size(), static_cast<char *>(out));
}

void UndoStack::applyEntry(UndoEntry & entry, std::deque<UndoEntry> & opposite, QWidget * const) {
    applying = true;
    const struct Done { bool & flag; ~Done() { flag = false; } } done{applying};
    const auto & seg = Segmentation::singleton();
    const auto layerId = entry.layerId;
    const auto cubeBytes = overlayCubeBytes(layerId);

    UndoEntry inverse;
    inverse.description = entry.description;
    inverse.when = QDateTime::currentDateTime();
    inverse.layerId = layerId;
    inverse.magIndex = entry.magIndex;
    refreshGraphSnapshot();
    inverse.mergelist = cachedMergelist;
    inverse.selectedObjectIds = cachedSelection;
    inverse.detachedColorKeys = cachedDetachedColorKeys;
    inverse.subObjectHighestId = seg.highestSubobjectId();
    inverse.objectHighestId = Segmentation::Object::highestId;
    inverse.objectHighestIndex = Segmentation::Object::highestIndex;
    inverse.shapeInterpolation = ShapeInterpolation::singleton().saveState();
    /* What the brush is pointing at right now, to be put back after the graph is restored.
     *
     * Read live rather than from cachedSelection: that only refreshes when graphRevision
     * moves, and adding to a selection with Ctrl + click emits changedRowSelection, which
     * does not move it. */
    const bool paintingBackground = seg.paintingBackground();
    const auto paintSelection = selectedObjectIds();
    /* Reversed: restore() below runs a list newest first, which is right for an undo, and
     * the inverse of an undo is a redo, which must run oldest first. A side added after
     * another can depend on it — the watershed's tags and jump targets need the inventory
     * rows the step's ChangesSide brings back. */
    for (auto it = entry.sides.rbegin(); it != entry.sides.rend(); ++it) {
        inverse.sides.push_back((*it)->current());
    }

    // Cubes that are still in memory are restored in place, which is instant and covers
    // the common case of undoing what you are looking at. Everything else goes through the
    // snappy cache, from which it re-hydrates — that path is why undo still works after
    // you have scrolled far enough away for the cubes to be evicted.
    Loader::Worker::SnappySet evicted;
    CubeCoordSet restoredResident;
    /* Only at the magnification the entry was painted at. residentCubePointer() looks blocks
     * up at the current one, where the same coordinates are other data: undoing a mag-1
     * stroke after zooming out to mag 2 wrote the mag-1 blocks over mag-2 ones, and kept
     * mag-2 data as the redo, which a redo then wrote into the mag-1 blocks. At any other
     * magnification every block goes through the snappy cache of its own. */
    const bool atEntryMag = entry.magIndex == Dataset::datasets[layerId].magIndex;
    const auto voxels = cubeBytes / sizeof(SegCode);
    for (const auto & [cubeCoord, packed] : entry.cubes) {
        std::string before;
        std::size_t length{0};
        if (!unpack(packed, before) || !snappy::GetUncompressedLength(before.data(), before.size(), &length) || length != cubeBytes) {
            qWarning() << "undo: the snapshot of block" << cubeCoord << "did not decompress; the block is left as it is";
            continue;
        }
        auto * slot = atEntryMag ? residentCubePointer(layerId, cubeCoord) : nullptr;
        if (slot != nullptr) {
            auto & now = inverse.cubes[cubeCoord];
            now = pack(Loader::compressCube(slot, cubeBytes));
            inverse.ownBytes += now.size();
            snappy::RawUncompress(before.c_str(), before.size(), reinterpret_cast<char *>(slot));
            restoredResident.insert(cubeCoord);
        } else if (auto ids = idsFromCodes(before, voxels)) {
            evicted[cubeCoord] = std::move(*ids);
        } else {
            qWarning() << "undo: the snapshot of block" << cubeCoord << "did not decompress; the block is left as it is";
        }
    }

    if (!evicted.empty()) {
        // read the current contents of the evicted cubes back out of the snappy cache so
        // the inverse entry is complete; the flush inside makes sure it is up to date
        const auto guard = Loader::Controller::singleton().getAllModifiedCubes(layerId);
        if (entry.magIndex < guard.cubes.size()) {
            const auto & cached = guard.cubes[entry.magIndex];
            for (const auto & [cubeCoord, before] : evicted) {
                if (const auto it = cached.find(cubeCoord); it != std::end(cached)) {
                    if (const auto codes = codesFromIds(it->second, voxels)) {
                        auto & now = inverse.cubes[cubeCoord];
                        now = pack(*codes);
                        inverse.ownBytes += now.size();
                    }
                }
            }
        }
    }

    {
        QSignalBlocker blockAutosave(Annotation::singleton().autoSaveTimer);
        if (!evicted.empty()) {
            Loader::Controller::singleton().snappyCacheReplace(layerId, static_cast<quint64>(entry.magIndex), evicted);
        }
        if (!restoredResident.empty()) {
            coordCubesMarkChanged(restoredResident);
        }
        /* The node first: deleting it runs merge tracing's own bookkeeping, which unmerges
         * its fragment once no other node in the tree claims it. The graph is then set to
         * exactly what it was before the placement, whatever that bookkeeping decided. A node
         * already deleted by hand is simply not there to remove. */
        if (entry.placedNodeId) {
            if (auto * node = Skeletonizer::singleton().findNodeByNodeID(*entry.placedNodeId)) {
                Skeletonizer::singleton().delNode(0, node);
            }
        }
        // and deleted ones come back, counting their fragments again; the graph below then merges them exactly as before
        if (entry.deletedSkeleton) {
            Skeletonizer::singleton().restoreDeleted(*entry.deletedSkeleton);
        }
        // the object graph rides along, otherwise objects whose voxels just vanished stay
        // in the segmentation table
        restoreGraph(entry);
        reinstatePaintTarget(paintingBackground, paintSelection);
        ShapeInterpolation::singleton().restoreState(entry.shapeInterpolation);
        cachedRevision = std::numeric_limits<std::uint64_t>::max();// force a re-snapshot
        for (auto it = entry.sides.rbegin(); it != entry.sides.rend(); ++it) {
            (*it)->restore();
        }
    }

    // snappyCacheReplace notifies nobody, and a bulkOperation signal blocker suppresses the
    // dirty flag — both have to be done by hand
    state->viewer->loader_notify();
    state->viewer->reslice_notify();
    Annotation::singleton().setUnsavedChanges(true);

    if (entry.placedNodeId || entry.deletedSkeleton) {
        /* Nothing to redo with: the node is gone and there is no skeleton undo to bring it
         * back. Clearing the redo tail too, since replaying an older step past a placement
         * that cannot be replayed would put the history out of order. A deletion undone is
         * a placement the other way round, and is not redone either. */
        opposite.clear();
        return;
    }
    accountForEntry(inverse);
    opposite.push_back(std::move(inverse));
    while (opposite.size() > maxSteps) {
        opposite.pop_front();
    }
}

/* Not while an edit is open: its step's snapshots would be of blocks this then changes, and
 * the history would no longer match the voxels. A tool waiting on blocks lets events through,
 * so a ⌘Z can arrive then; it does nothing, and works again once the edit is over. */
void UndoStack::undo(QWidget * const parent) {
    if (past.empty() || scopeOpen()) {
        return;
    }
    auto entry = std::move(past.back());
    past.pop_back();
    state->viewer->suspend([&]{ applyEntry(entry, future, parent); return 0; });
    enforceBudget();// the entry just moved between the stacks; the ceiling covers both
    emit changed();
    state->viewer->run();
}

void UndoStack::undoDiscarding(QWidget * const parent) {
    if (past.empty() || scopeOpen()) {
        return;// and must not drop the newest redo step for an undo that did not happen
    }
    undo(parent);
    if (!future.empty()) {
        future.pop_back();
        chargeSharedSlices();// the slices it was charged for may be held by others
        emit changed();
    }
}

void UndoStack::redo(QWidget * const parent) {
    if (future.empty() || scopeOpen()) {
        return;// see undo()
    }
    auto entry = std::move(future.back());
    future.pop_back();
    state->viewer->suspend([&]{ applyEntry(entry, past, parent); return 0; });
    enforceBudget();// the entry just moved between the stacks; the ceiling covers both
    emit changed();
    state->viewer->run();
}

void UndoStack::moveTo(const int stepsBack, QWidget * const parent) {
    for (int i = 0; i < stepsBack && canUndo(); ++i) {
        undo(parent);
    }
    for (int i = 0; i < -stepsBack && canRedo(); ++i) {
        redo(parent);
    }
}

void UndoStack::clear() {
    past.clear();
    future.clear();
    droppedBecauseTooLarge = false;
    emit changed();
}
