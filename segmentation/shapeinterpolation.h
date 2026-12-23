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

#include "coordinate.h"
#include "segmentation/segmentationsplit.h"
#include "segmentation/planarwrite.h"
#include "segmentation/sislice.h"

#include <QElapsedTimer>
#include <QObject>
#include <QString>
#include <QTimer>

class QProgressDialog;

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <unordered_set>
#include <vector>

class QWidget;

/* Shape interpolation: paint an object on a few slices, let KNOSSOS fill in the rest.
 *
 * Each painted slice is kept here as its own 2D mask, independent of the cube cache. That
 * is deliberate: KNOSSOS only keeps an M³ supercube around the current position resident
 * (loader.cpp), so a slice the user painted 500 sections ago is long evicted by the time
 * they paint the next one. Interpolation therefore never reads a cube — it is pure
 * computation on two 2D masks — and memory stays O(slice area) rather than O(span × area).
 *
 * The masks are indexed in *current-mag voxel* units: index = (global - origin) / step,
 * where step is Dataset::scaleFactor captured when the session started. The mag is pinned
 * for the lifetime of a session so this mapping cannot shift underneath us.
 */

class ShapeInterpolation : public QObject {
    Q_OBJECT
public:
    enum class Axis { X = 0, Y = 1, Z = 2 };

    static ShapeInterpolation & singleton() {
        static ShapeInterpolation instance;
        return instance;
    }

    bool active() const { return started; }
    std::size_t sliceCount() const { return slices.size(); }
    // heap held by the key slices, and by the distance maps and cross-sections derived from them
    std::size_t sliceBytes() const;
    std::size_t cacheBytes() const;
    /* Whether anything has been done to the chain beyond picking up slices that were
     * already painted. Adopting an existing outline is free to undo — click it again — so
     * a chain that has only ever adopted has nothing to confirm before it is discarded. */
    bool edited() const { return wasEdited; }
    /* Whether ending the chain would lose any work: false while it has no key slice, or
     * only one that was clicked in and never changed. The same test Esc uses to decide
     * whether to ask, and what lets picking another object simply move the chain onto it. */
    bool hasWork() const { return slices.size() > 1 || (slices.size() == 1 && wasEdited); }
    const std::map<int, SISlice> & sliceMap() const { return slices; }
    int normalAxis() const { return axis; }
    // ViewportType the session is pinned to; VIEWPORT_XY/XZ/ZY map onto brush_t::view_t
    int normalAxisViewport() const { return static_cast<int>(view); }
    int uAxis() const { return uAxisIdx; }
    int vAxis() const { return vAxisIdx; }
    Coordinate voxelStep() const { return step; }
    std::uint64_t subobjectId() const { return soid; }
    // magnification index the chain was started at; painting elsewhere is refused
    std::size_t magnificationIndex() const { return magIndex; }

    // Absorb a brush stamp that has just been applied to the overlay. Reads the affected
    // voxels back out of the cubes rather than re-rasterising the brush, so the mask can
    // never drift from what was actually painted (erase included). Returns false, with a
    // reason, if the stamp does not belong to the running session.
    bool absorbStamp(const Coordinate & centerPos, const brush_t &, const std::uint64_t soid, QString & reason);

    // Start a chain without painting first, so an existing slice can simply be clicked.
    void beginAt(brush_t::view_t view, std::uint64_t soid);

    /* Same idea for a flood fill, which covers a region rather than a brush footprint.
     *
     * Only the plane at `depth` is absorbed: a key slice is by definition planar, so a 3D
     * fill contributes just its intersection with the current slice. `seed` is the voxel
     * the fill started from, and a depth with no key slice yet is seeded from the whole
     * plane through it — a fill has to add the same outline a right click would, not just
     * the box the fill happened to cover. */
    bool absorbRegion(const Coordinate & seed, const Coordinate & first, const Coordinate & last, int depth, std::uint64_t soid, QString & reason);

    // Turn the interpolated preview at `depth` into a real painted key slice: write its
    // voxels into the overlay and add it to the chain. Called the moment the user starts
    // painting on a previewed slice, so correcting a few pixels doesn't mean redrawing the
    // whole outline. Returns false if there was no preview there to bake.
    bool materializeAt(int depth, QString & note);

    /* Adopt whatever is already painted in the plane through `seed` as a key slice.
     *
     * This is also what a fresh slice does when you simply paint on it: capturing only the
     * brush footprint would make a stamp dropped onto an existing outline *become* the key
     * slice, which is the "square in the middle of the blob" bug. Returns false when the
     * plane holds nothing of the chain's object.
     *
     * `relabelFrom`, when set, first rewrites that object's voxels in this plane to the
     * chain's id — a voxel-level steal of someone else's outline, leaving their object
     * untouched everywhere else. */
    bool adoptPlaneAt(const Coordinate & seed, QString & note, bool replace, std::optional<std::uint64_t> relabelFrom = std::nullopt, QWidget * parent = nullptr);

    // depth navigation over the painted slices
    int depthOf(const Coordinate & pos) const;
    std::optional<int> firstDepth() const;
    std::optional<int> lastDepth() const;
    std::optional<int> prevDepth(int depth) const;
    std::optional<int> nextDepth(int depth) const;
    bool hasSliceAt(int depth) const { return slices.find(depth) != std::end(slices); }

    /* Does the chain cover this position — as a key slice or as interpolation?
     *
     * Interpolated voxels do not exist in the overlay until the chain is accepted, so a
     * click there reads as background. This is what lets one be recognised anyway. */
    bool covers(const Coordinate & pos);

    // Interpolated mask at `depth`, or nullptr when `depth` is not strictly between two
    // painted slices, when preview is off, or when the region exceeds the budget (see
    // lastError()). The result is owned by the controller and invalidated by the next call.
    const SISlice * previewAt(int depth);

    /* An axis-aligned rectangle of mask, ready to be drawn as one textured quad.
     *
     * For the viewport the chain lives in this is just the key slice or its interpolation.
     * For the other two ortho viewports it is a cross-section cut through the whole
     * interpolated volume, which is what makes the chain visible from the side while you
     * are building it. */
    struct PlanarMask {
        int fixedAxis{2}, fixedCoord{0};// plane normal, and where along it the plane sits
        int uAxis{0}, vAxis{1};         // dataset axes mapped onto mask u and v (uAxis < vAxis)
        int uMin{0}, vMin{0}, uStep{1}, vStep{1}, uSize{0}, vSize{0};
        const std::vector<std::uint8_t> * mask{nullptr};
        // whole plane is a painted key slice. In a cross-section the two are mixed, and
        // there a mask value of 2 marks key-slice voxels and 1 interpolated ones.
        bool keySlice{false};
    };
    // `viewportType` is a ViewportType; VIEWPORT_XY/XZ/ZY only.
    bool planarMaskFor(int viewportType, const Coordinate & pos, PlanarMask & out);
    bool previewEnabled() const { return preview; }
    void setPreviewEnabled(bool enabled);
    // true once the chain has been still long enough for the interpolation to be worth
    // computing; see the timer in the constructor
    bool previewSettled() const { return !previewDeferred; }
    // bumped whenever the slice set changes, so callers can cache derived data
    std::uint64_t generation() const { return gen; }
    QString lastError() const { return error; }
    // one-line summary for the status bar: plane, key slices, span
    QString summary() const;
    // human name of the plane the chain is pinned to ("xy" / "xz" / "zy")
    QString planeName() const;
    QString magName() const;

    /* How the two key slices of a pair are lined up before blending.
     *
     * When two key slices don't overlap, a plain distance-transform blend collapses to
     * nothing — and it visibly pinches the shape well before that. Shifting the two signed
     * distance fields into line before blending removes both artefacts, which matters
     * because a structure drifting laterally between slices is the normal case in EM.
     * None is bit-for-bit Paintera behaviour. Centroids lines up the centres of mass, which
     * an irregular shape — a branch appearing on one side — pulls off the body. Overlap
     * searches for the translation that makes the two masks overlap most (slicealign.h):
     * translation only, never rotation or warping. */
    enum class Alignment { None = 0, Centroids = 1, Overlap = 2 };
    Alignment alignment() const { return alignMode; }
    void setAlignment(Alignment mode);
    bool removeSliceAt(int depth);

    struct WriteResult {
        bool ok{false};
        bool cancelled{false};
        std::size_t depthsWritten{0};
        std::size_t cubesWritten{0};
        std::size_t cubesMissing{0};// cubes we could not make resident, i.e. dropped voxels
        std::size_t depthsSkipped{0};// depths that yielded no mask — see writeAll
        QString message;
    };
    // Writes the whole chain — painted slices and every interpolated slice between them.
    WriteResult commit(QWidget * parent);

    /* Copy one slice's outline and stamp it onto another.
     *
     * The case this exists for: you draw the second-to-last slice of a run, then find the
     * last one still needs an outline that is very nearly the same. Redrawing it by hand is
     * the only alternative, and the two differ by a few voxels.
     *
     * Copies whatever is at that depth, interpolated slices included — the interpolation
     * between two key slices is often exactly the starting point you want a few slices
     * further on. Pasting writes the voxels and keys the result, so it becomes a real slice
     * you can then adjust with the brush. */
    bool copySliceAt(int depth, QString & note);
    bool hasCopiedSlice() const { return clipboard.count() != 0; }
    std::size_t copiedSliceVoxels() const { return clipboard.count(); }
    WriteResult pasteSliceAt(int depth, QWidget * parent);
    // Destructive rollback: erases the painted key slices back to background.
    WriteResult eraseSlices(QWidget * parent);

    /* The whole chain, for undo to carry alongside the voxels.
     *
     * Key slices are in-memory masks, not overlay data, so rolling back the voxels without
     * them leaves the preview drawing an object that is no longer there. */
    struct State {
        bool started{false};
        bool wasEdited{false};
        brush_t::view_t view{brush_t::view_t::xy};
        int axis{2}, uAxisIdx{0}, vAxisIdx{1};
        Coordinate step{1, 1, 1};
        std::size_t magIndex{0}, layerId{0};
        std::uint64_t soid{0};
        /* Shared, read only. Undo keeps one State per step, and a step usually changes one
         * key slice at most, so a slice that is the same as in the previous save is that
         * save's slice rather than another copy. On a long chain over a large object each
         * copy was megabytes, kept once per step. */
        std::map<int, std::shared_ptr<const SISlice>> slices;
        /* Heap the slices hold, as if none were shared: what this state would cost alone.
         * The undo budget counts shared slices once; see UndoStack::enforceBudget(). */
        std::size_t bytes() const {
            std::size_t total{0};
            for (const auto & [depth, slice] : slices) {
                total += slice->bytes() + sizeof(SISlice);
            }
            return total;
        }
    };
    State saveState() const;
    void restoreState(const State &);

    void reset();

signals:
    void changed();
    /* A problem worth telling the user about, e.g. a chain too large to preview. Raised
     * from the preview path, which runs while painting, so connect it queued; repeats of the
     * same message are held back for a few seconds. */
    void errorRaised(const QString & message);
    void alignmentChanged(ShapeInterpolation::Alignment mode);

private:
    ShapeInterpolation();
    /* Painting bumps the generation on every stamp, and recomputing two signed distance
     * transforms per stamp is most of what a stroke costs. Nothing about the interpolation
     * is worth looking at mid-stroke, so it is held off until the brush has been still. */
    void deferPreview();
    QTimer previewTimer;
    bool previewDeferred{false};
    void begin(const brush_t &, std::uint64_t soid);

    bool started{false};
    bool wasEdited{false};          // painted, filled, baked or deleted — see edited()
    brush_t::view_t view{brush_t::view_t::xy};
    int axis{2};                    // index of the slice normal: 0=x, 1=y, 2=z
    int uAxisIdx{0}, vAxisIdx{1};   // the two in-plane axes, in increasing index order
    Coordinate step{1, 1, 1};       // Dataset::scaleFactor pinned at session start
    std::size_t magIndex{0};
    std::size_t layerId{0};
    std::uint64_t soid{0};
    std::map<int, SISlice> slices;
    /* The slices the last saveState() or restoreState() handed out, to be shared again by
     * the next save where the live slice has not changed. Weak, so that a slice is kept by
     * the undo steps holding it and by nothing here. */
    mutable std::map<int, std::weak_ptr<const SISlice>> savedSlices;

    // Cached signed distance transforms for one adjacent slice pair, on a common padded
    // grid. Recomputing these is the expensive part; stepping through depths is not.
    struct Interpolant {
        int z1{0}, z2{0};
        int uMin{0}, vMin{0}, uStep{1}, vStep{1}, uSize{0}, vSize{0};
        std::vector<float> d1, d2;
        float c1u{0}, c1v{0}, c2u{0}, c2v{0};// mask-index centroids of the two slices
        int au{0}, av{0};// best-overlap offset of slice 2 from slice 1, under Alignment::Overlap
    };
    // the offset of slice 2 from slice 1 that the active alignment blends with
    void offsetOf(const Interpolant &, float & du, float & dv) const;
    /* Cached per adjacent slice pair, keyed by the lower depth. Computing a signed distance
     * transform is the expensive part of all this; sampling one is not. A cross-section
     * walks every pair at once, so keeping only the most recent one would recompute the
     * whole chain on every crosshair move. */
    std::map<int, Interpolant> interpolants;
    std::uint64_t interpolantsGen{0};
    const Interpolant * interpolantFor(int z1, int z2);
    // true if the interpolated shape covers grid index (uIdx, vIdx) at `depth`
    bool sampleInterpolant(const Interpolant &, int depth, int uIdx, int vIdx) const;
    // fills `out` (uSize*vSize) with the interpolated mask at `depth`
    void blendInto(const Interpolant &, int depth, std::vector<std::uint8_t> & out) const;

    /* Cross-sections through the whole chain, cached per (plane, position, generation) —
     * one slot per fixed axis.
     *
     * This was a single slot, and the two viewports perpendicular to the chain fix different
     * axes (xz fixes y, zy fixes x), so painting either one evicted the other's. Every
     * repaint therefore rebuilt a cross-section, which walks every slice pair in the chain;
     * on a large interpolation that is seconds per frame, the repaints queue faster than
     * they finish, and the application stops responding. */
    struct CrossSectionSlot {
        SISlice slice;
        int coord{0};
        std::uint64_t gen{0};
        bool valid{false};
    };
    CrossSectionSlot crossSections[3];
    void invalidateCrossSections() {
        for (auto & slot : crossSections) {
            slot.valid = false;
        }
    }
    bool buildCrossSection(int fixedAxis, int fixedCoord);
    // mask at `depth`, painted or interpolated, ignoring the preview toggle
    const SISlice * maskAtDepth(int depth);
    /* Fills `slice` from the overlay across its plane.
     *
     * With `mayLoad`, walks outward block by block wherever the object runs off the edge of
     * one, pulling those blocks in — so adopting a slice picks up the whole outline, not
     * just the part on screen. The loader takes a centre of its own, so this never moves
     * the crosshair. Without it, only what is already in memory is read, which is what a
     * brush stroke wants: painting must not start loading things. */
    struct PlaneScan {
        std::size_t blocks{0};      // blocks actually read
        std::size_t unreachable{0}; // blocks that would not load
        bool hitLimit{false};       // stopped at the block budget or was cancelled
        bool complete() const { return unreachable == 0 && !hitLimit; }
    };
    bool seedSliceFromPlane(SISlice & slice, const Coordinate & seed, PlaneScan & scan, bool mayLoad, QWidget * parent = nullptr);
    WriteResult writeAll(bool wholeChain, std::uint64_t value, const QString & title, QWidget * parent);
    /* State carried across the cube-by-cube walk that both the commit and the paste do.
     *
     * Dirty-marking is batched rather than done per write: coordCubesMarkChanged() is a
     * blocking round trip to the loader thread plus a reslice notification per viewport, so
     * marking once per (depth, cube) dominates a long chain. Batching is only safe while
     * the set is flushed before the position moves — eviction preserves a cube's edits only
     * if it is already queued as modified — which is what flushMarks() is for. */
    struct WriteCtx {
        std::unordered_set<CoordOfCube> unmarked, written;
        std::size_t cubesMissing{0};
        std::vector<CoordOfCube> missing;// for the log; a silent hole is the bug to avoid
        bool cancelled{false};
        std::size_t moves{0};// loader moves made, for the log line
    };
    void flushMarks(WriteCtx &);
    /* The blocks one plane touches, and the work to do there. See walkPlanes(). */
    struct PlaneJob {
        int depth{0};
        std::vector<planarwrite::Block> blocks;
    };
    planarwrite::Plan planFor(const SISlice & mask, int depth, bool skipUnreached) const;
    using PlaneVisitor = std::function<void(std::size_t job, const std::vector<const planarwrite::Block *> & blocks)>;
    void walkPlanes(const std::vector<PlaneJob> & jobs, const PlaneVisitor & visit, QProgressDialog & progress, WriteCtx &);
    bool moveLoaderOnto(const Coordinate & centre, const std::vector<CoordOfCube> & cubes, QProgressDialog & progress, WriteCtx &);
    void writeBlocks(const SISlice & mask, const std::vector<const planarwrite::Block *> & blocks, std::uint64_t value, WriteCtx &);
    void writeMaskAt(const SISlice & mask, int depth, std::uint64_t value, QProgressDialog & progress, WriteCtx &);
    // the interpolated mask at `depth` over grid indices [u0, u1) × [v0, v1) of `in` only
    void blendRect(const Interpolant & in, int depth, int u0, int v0, int u1, int v1, SISlice & out) const;

    Alignment alignMode{Alignment::Overlap};

    SISlice clipboard;// see copySliceAt(); outlives the chain it was taken from
    SISlice previewSlice;
    std::uint64_t previewGen{0};
    bool previewValid{false};
    bool preview{true};
    std::uint64_t gen{1};
    QString error;
    QString lastRaised;
    QElapsedTimer raisedClock;
    void reportError(const QString & message);
};

/* Magnification index to the number KNOSSOS shows. PyKnossos datasets number their mags
 * 1,2,3…; everywhere else they are powers of two. Mirrors what saveXmlSkeleton writes for
 * the existing brush_lock. */
std::size_t magFromIndex(std::size_t magIndex);

// Component access by axis index, since Coordinate has no operator[]. Templated so that
// floatCoordinate (the voxel scales) keeps its precision instead of being rounded to int.
template<typename C>
inline auto axisGet(const C & c, const int i) { return i == 0 ? c.x : i == 1 ? c.y : c.z; }
template<typename C, typename T>
inline void axisSet(C & c, const int i, const T v) { (i == 0 ? c.x : i == 1 ? c.y : c.z) = v; }
