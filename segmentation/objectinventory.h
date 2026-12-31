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

/* A background sweep of the segmentation layer, so existing objects can be found.
 *
 * The problem: refining an annotation means locating it first, and KNOSSOS has no index.
 * The object list holds what was clicked or came out of a mergelist; the loader keeps a few
 * hundred blocks resident and tells Segmentation nothing about them. On a volume of 13948 ×
 * 7211 × 12186 that is 596 448 blocks at magnification 1 — reading them to find out what is
 * in there is not an option.
 *
 * What makes it tractable is that the magnification pyramid of a segmentation layer is
 * downsampled by mode, not by averaging, so the coarse levels carry *real* object ids.
 * Reading one level up shrinks the work eightfold and still names the same objects. The
 * cost is recall: measured on a real dataset, 2× found 2203 objects, 4× found 1352 and 8×
 * found 609, and what drops out is small — a median of 5 to 7 voxels. So the level is a
 * choice, made by cube-count budget and overridable, not a constant.
 *
 * Three rules this file exists to keep:
 *
 *   1. It never touches the loader. `startLoading` bumps the loading number, aborting the
 *      user's in-flight blocks, and evicts everything outside the new supercube. A sweep
 *      driven that way would fight the person using the program for hours. So the sweep
 *      fetches its own blocks, on its own thread, through its own network manager, and
 *      stands aside whenever the loader has work (see `setLoaderBusy`).
 *
 *   2. It never touches Segmentation or Dataset::datasets. The magnification fields are
 *      global and `getRawCube` reads them, so a sweep that switched them would silently
 *      redirect every paint stroke. The worker gets a Dataset *by value* with the fields
 *      overridden. And `subobjectFromId` creates on lookup, so a sweep that "checked" its
 *      ids against Segmentation would materialise a hundred thousand objects.
 *
 *   3. A missing block and an empty one are different things. The loader deliberately
 *      conflates them — a 404 becomes a zero-filled cube, which is right for drawing and
 *      disastrous here, because it would turn "this magnification does not exist" or "the
 *      network dropped" into a confident, empty, wrong answer that then gets cached. */

#include "dataset.h"
#include "http1accessmanager.h"
#include "segmentation/inventoryaccumulator.h"
#include "segmentation/inventorychange.h"

#include <QDateTime>
#include <QElapsedTimer>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QThread>
#include <QTimer>
#include <QVector>

#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct UndoEntry;

namespace objinv {

enum class State {
    Idle,       // nothing running; there may or may not be a list from a previous sweep
    Probing,    // finding out which magnifications actually exist
    Scanning,
    Paused,
    Stalled,    /* the network gave up. Distinct from Idle because the cursor has NOT moved
                 * past the blocks that failed — resuming continues rather than pretending
                 * those blocks were empty. */
    Complete,
    Unsupported,// this layer cannot be swept; see `detail`
    Failed,
};
QString stateName(State);

/* What is known to have been done to an object.
 *
 * Kept by subobject id rather than by position in the list, so it survives a rescan that
 * discovers things in a different order, and stored with the annotation — it is a record of
 * work, not a property of the dataset.
 *
 * Painted and Overwritten are both "you have dealt with this": a false positive removed with
 * the bucket on background never gets selected, so going only by what Segmentation knows
 * about would leave it looking untouched for ever. Neither says whether the object is still
 * there — that is its row's voxel count, which edits keep up to date (see noteStep()). So an
 * object painted over in part is not shown as erased, and one a rescan finds again is not
 * either, whatever was done to it before. */
enum Flag : quint8 {
    Visited     = 1 << 0,// stepped to with the navigation keys
    Painted     = 1 << 1,// voxels written with this id
    Overwritten = 1 << 2,// voxels of this id painted over or erased, background included: some or all of them
    Skeleton    = 1 << 3,// a skeleton node sits on it
};

// What one magnification would cost, and whether anything was found in the blocks sampled.
struct MagOption {
    int mag{1};
    std::size_t magIndex{0};
    quint64 cubes{0};
    quint64 estBytes{0};
    /* A sample block was found at this level.
     *
     * Only ever evidence *for*. A segmentation is usually sparse — the exporter writes a
     * block only where something is labelled — so a sample that comes back missing says
     * nothing about whether the level exists, only that nothing was labelled there. It is
     * therefore not allowed to veto a scan; it orders the choice of default. */
    bool sampled{false};
};

/* The blocks the annotation has painted, as they stood when a scan started: which ones, and
 * each level's step. Coordinates only — the scan copies a block's voxels out of the loader
 * when it reaches it, so it never holds a second copy of the whole annotation. Immutable once
 * made, which is what lets the worker share it. */
struct PaintedBlocks {
    std::size_t layerId{0};
    std::vector<std::unordered_set<CoordOfCube>> byMag;// index: log2 of the magnification
    std::vector<std::array<std::int32_t, 3>> step;     // per level, in magnification-1 voxels
    std::size_t count() const;
};

/* Everything the worker needs, handed over by value. There is deliberately no pointer back
 * to anything on the GUI thread; painted blocks are read from the loader, under its lock. */
struct ScanSpec {
    Dataset layer;            // a private copy, magnification fields already overridden
    std::size_t layerId{0};   // which of Dataset::datasets it is, for the loader's payload cache
    std::size_t magIndex{0};
    int magnification{1};
    std::uint64_t backgroundId{0};// a user setting, so it is read once and carried
    std::uint64_t startCursor{0}; // Z-order index to resume from
    std::size_t idCap{500000};
    int maxInFlight{4};
    QString cachePath;
    /* Read in place of the stored blocks, or over them: what is listed is the segmentation as
     * this annotation has it, unsaved painting included. Null for a dataset-only sweep. */
    std::shared_ptr<const PaintedBlocks> painted;
};

class EditFlagsSide;
class ChangesSide;

/* The added rows, magnification-1 units, in the order added, with a lookup by id.
 *
 * Looking a row up was a search of every row, and it is asked for each object an edit
 * touches, block by block: with the few hundred thousand added rows a starter annotation can
 * carry, that was most of what an edit cost. Any change but an append or an edit in place
 * counts as a reshape, so Inventory::attachExtras() can tell a list it must go through again
 * from one it can bring up to date row by row. Rows' ids are not to be changed in place. */
class AddedRows {
public:
    using iterator = std::vector<Record>::iterator;
    using const_iterator = std::vector<Record>::const_iterator;
    std::size_t size() const { return rows.size(); }
    bool empty() const { return rows.empty(); }
    iterator begin() { return std::begin(rows); }
    iterator end() { return std::end(rows); }
    const_iterator begin() const { return std::begin(rows); }
    const_iterator end() const { return std::end(rows); }
    Record & operator[](const std::size_t i) { return rows[i]; }
    const Record & operator[](const std::size_t i) const { return rows[i]; }
    void reserve(const std::size_t n) { rows.reserve(n); }
    void push_back(const Record & r) {
        if (indexed) {
            at.emplace(r.id, rows.size());// keeps the first of an id, as find() promises
        }
        rows.push_back(r);
    }
    void append(std::vector<Record> && more) {
        if (rows.empty()) {
            rows = std::move(more);
        } else {
            rows.insert(std::end(rows), std::begin(more), std::end(more));
        }
        reshaped();
    }
    void clear() {
        rows.clear();
        reshaped();
    }
    template<typename Pred>
    void eraseIf(Pred && pred) {
        const auto before = rows.size();
        rows.erase(std::remove_if(std::begin(rows), std::end(rows), std::forward<Pred>(pred)), std::end(rows));
        if (rows.size() != before) {
            reshaped();
        }
    }
    // the first row with this id
    std::optional<std::size_t> find(const std::uint64_t id) const {
        if (!indexed) {
            at.clear();
            at.reserve(rows.size() * 2);
            for (std::size_t i = 0; i < rows.size(); ++i) {
                at.emplace(rows[i].id, i);
            }
            indexed = true;
        }
        const auto it = at.find(id);
        return it == std::end(at) ? std::nullopt : std::optional<std::size_t>{it->second};
    }
    std::uint64_t reshapes() const { return reshapeCount; }
private:
    void reshaped() {
        indexed = false;
        at.clear();
        ++reshapeCount;
    }
    std::vector<Record> rows;
    mutable std::unordered_map<std::uint64_t, std::size_t> at;// built on the first find()
    mutable bool indexed{false};
    std::uint64_t reshapeCount{0};
};

class Scanner : public QObject {
    Q_OBJECT
public:
    Scanner();
    ~Scanner() override;
    void moveToThread(QThread * target);// reimplemented to carry qnam across, as the loader does

public slots:
    void probeMags(Dataset layer, int lowestMag, int highestMag, Coordinate nearby);
    void startScan(objinv::ScanSpec spec);
    void setPaused(bool);
    void cancel();
    /* The brake. Any movement of the crosshair makes the loader emit progress, so this one
     * existing signal covers browsing, magnification changes and annotation loads without
     * new plumbing. While it is true nothing new is requested; what is already in flight
     * finishes, so there is no torn block to clean up. */
    void setLoaderBusy(bool);

signals:
    void magsProbed(QVector<objinv::MagOption> options);
    void progress(quint64 cubesDone, quint64 cubesTotal, quint64 objects);
    /* quint64, not std::size_t.
     *
     * moc records a parameter by the spelling in the declaration, and Qt has no metatype
     * under the name "std::size_t" — so a queued connection carrying one is refused at emit
     * time and the call is dropped. The scan then ran, reported its progress, and delivered
     * none of what it found. Use names Qt knows for anything crossing the thread. */
    void appended(quint64 firstIndex, std::vector<objinv::Record> records);
    void revised(std::vector<std::uint32_t> indices, std::vector<objinv::Record> records);
    void finished(objinv::State outcome, QString detail);
    /* Just before finished(Complete): whether the list names every object in the blocks it
     * read, with none unreadable and the id ceiling not reached. */
    void completeness(bool everyObject);
    void warning(QString);

private:
    void step();
    void issue();
    /* Why a block produced nothing. Kept apart on purpose: "there is no file here" is
     * ordinary for a sparse volume, while "the file is unreadable" is a fault, and the
     * wrong-magnification guard reads the difference. */
    enum class Fetch { Decoded, Absent, Corrupt };
    Fetch readLocal(const CoordOfCube &, std::vector<std::uint64_t> & out);
    void requestRemote(const CoordOfCube &, std::uint64_t code);
    void completeCube(std::uint64_t code, bool decoded);
    void abortInFlight();
    Fetch decode(const CoordOfCube & cube, const QByteArray & payload, std::vector<std::uint64_t> & out) const;
    void ingest(const CoordOfCube &, const std::vector<std::uint64_t> &);
    /* The annotation's paint, which wins over what the dataset stores.
     *
     * readPainted: the block as painted at the scan's own level, read instead of fetching the
     * stored one, which it replaces whole. overlayPainted: blocks painted at other levels,
     * laid over the stored voxels where the painting changed them (overlayPaintedLevel()) — or whole
     * over background, where nothing is stored; true when any covers this block. deliver:
     * counts what the stored block read as, lays the paint over it and folds in whatever
     * there is. */
    bool readPainted(const CoordOfCube &, std::vector<std::uint64_t> & out);
    bool overlayPainted(const CoordOfCube &, std::vector<std::uint64_t> & voxels, bool stored);
    void deliver(const CoordOfCube &, Fetch fetched);
    bool decodePainted(std::size_t magIndex, const CoordOfCube &, std::vector<std::uint64_t> & out) const;
    void flushDeltas(bool force);
    /* Tells the GUI how far the sweep has got: only when something moved, and at most every
     * PROGRESS_INTERVAL_MS unless forced. Every report costs the GUI thread a status line. */
    void reportProgress(bool force);
    void maybeCheckpoint(bool force);
    void writeCache(bool complete);
    void stop(State outcome, const QString & detail);
    CoordOfCube cubeAt(std::uint64_t code) const;
    bool inGrid(std::uint64_t code) const;
    /* The walk runs over a grid padded to a power of two; the dataset is not one, so most
     * indices are padding. This is what tells the cursor which are real. */
    auto covers() const { return [this](const std::uint64_t code) { return inGrid(code); }; }

    Http1AccessManager qnam;
    Accumulator acc;
    ScanSpec spec;
    /* One buffer for all of them. Several replies can be outstanding, but each is decoded
     * and folded in inside its own finished handler, and handlers on one thread run to
     * completion in turn, so they never overlap. 16 MiB once per sweep instead of per
     * request, and given back when the sweep ends (releaseDecodeBuffer). */
    std::vector<std::uint64_t> decodeBuffer;
    std::vector<std::uint64_t> paintBuffer;// a block painted at another level; only made when one is
    void releaseDecodeBuffer();

    SweepCursor sweep;            // how far the walk has got, in a form a resume can trust
    std::uint32_t grid[3]{1, 1, 1};
    quint64 cubesTotal{0}, cubesDone{0}, cubesAbsent{0}, cubesEmpty{0}, cubesCorrupt{0}, cubesPainted{0};
    bool readPainting{false};     // the records include painting, this run's or the cache's
    std::unordered_map<std::uint64_t, QNetworkReply *> inFlight;
    std::unordered_map<std::uint64_t, int> attempts;
    bool warnedAllAbsent{false};
    int scheduledRetries{0};      // blocks waiting out a backoff, so the walk is not yet done
    std::uint64_t scanGeneration{0};// tags retry timers with their scan; see requestRemote()
    bool running{false}, paused{false}, loaderBusy{false}, stepQueued{false};

    std::size_t emitted{0};
    std::unordered_set<std::uint32_t> dirty;// already-emitted records that changed
    qint64 lastFlushMs{0}, lastCheckpointMs{0}, lastCheckpointCost{0}, lastProgressMs{0};
    quint64 cubesAtCheckpoint{0}, reportedDone{0};
    std::size_t reportedRecords{0};
};

class Inventory : public QObject {
    Q_OBJECT
    QThread workerThread;
    std::unique_ptr<Scanner> worker;
    Inventory();
public:
    /* Leaked on purpose, for the same reason Loader::Controller is: a static destructor
     * must not race a running thread. Shut down explicitly from MainWindow::closeEvent. */
    static Inventory & singleton() {
        static Inventory & inv = *new Inventory;
        return inv;
    }
    void suspend();

    State state() const { return currentState; }
    QString detail() const { return currentDetail; }
    /* The magnification the list's counts and boxes are in. Before any scan (mag 0) the list
     * holds only what the annotation painted, which is in magnification-1 voxels: 1, so the
     * table hides "≈ Voxels at 1×" there too and nothing reads "0×". */
    int scanMag() const { return std::max(1, mag); }
    const std::vector<Record> & records() const { return recs; }
    std::optional<std::size_t> indexOfId(std::uint64_t) const;
    std::optional<Coordinate> jumpTargetOf(std::uint64_t id) const;// its row's, if it has one
    const QVector<MagOption> & magOptions() const { return mags; }
    QDateTime scannedAt() const { return timestamp; }
    bool complete() const { return currentState == State::Complete; }
    /* The annotation's painting is gone but the rest of it stays: a merge load keeping only
     * the skeleton, which clears the segmentation without clearedAnnotation. */
    void segmentationDropped();
    /* Whether the list names every id the segmentation holds, so that an id above all of
     * them is unused: a complete list at 1×, or one made from the annotation alone. A coarser
     * scan misses small objects by design (2203 found at 1× against 1352 at 4×, on one crop),
     * and the dataset's highest id may well be one of them. */
    bool listsEveryId() const { return complete() && !recs.empty() && (mag == 1 || fromAnnotation); }
    quint64 cubesDone() const { return done; }
    quint64 cubesTotal() const { return total; }
    int percentDone() const { return total == 0 ? 0 : static_cast<int>(100 * done / total); }
    /* Seconds still to go, or nothing when there is not enough to go on yet.
     *
     * From the rate achieved so far over the blocks still to do. It is a rough figure by
     * nature — the sweep stands aside whenever the loader is busy, so it speeds up and
     * slows down with whatever else is happening — but "about four minutes" is the thing
     * worth knowing, and a progress bar alone does not say it. */
    std::optional<int> etaSeconds() const;
    QString progressLine() const;
    // Whether the annotation was painted, or another one opened, since the scan read it.
    bool mayBeStale() const;
    // Whether the scan button continues a scan rather than starting one: paused, stalled, or
    // left partway by an earlier session.
    bool resumable() const;
    quint8 flagsFor(std::uint64_t soid) const;
    void setFlag(std::uint64_t soid, Flag, bool on);
    // puts Painted and Overwritten back as an undo step saved them; the other bits stay as they are
    void restoreEditFlags(const std::vector<std::pair<std::uint64_t, quint8>> & saved);
    // no voxel of it is left: erased, by whatever means, since the list read it
    static bool gone(const Record & r) { return r.voxels == 0; }
    std::size_t countWith(Flag) const;
    /* Re-reads which objects carry a skeleton node.
     *
     * A tree already counts the subobject ids its nodes sit on, so this is a walk over the
     * trees rather than over the volume. It only knows about nodes whose subobject was
     * recorded when they were placed, which is what happens in the segmentation-aware
     * tracing modes — a node dropped with no segmentation loaded leaves no trace to find.
     * Run shortly after any change to nodes or trees (skeletonTimer), so the list never waits
     * on the tab being repainted. */
    void refreshSkeletonFlags();
    /* Everything the annotation carries for the inventory: the flags, the tags and the added
     * rows. Version 3; a version-2 file (flags only) still loads. */
    QByteArray stateJson() const;
    // `merge` adds a merged file's state to the open annotation's instead of replacing it
    void importStateJson(const QByteArray &, bool merge = false);

    /* A short label per id, set by whatever made the object — the skeleton watershed tags the
     * pieces it cuts — so that a batch of new objects can be listed on its own and walked.
     * Kept by id like the flags, so a rescan keeps them, and saved with the annotation.
     *
     * Interned to small integers for the filter (see inventoryfilter.h); the numbering lasts
     * for the session and is never written down, only the names are. */
    QString tagFor(std::uint64_t id) const;
    std::uint32_t tagIdFor(std::uint64_t id) const;// 0 for none
    std::uint32_t tagIdOf(const QString & tag) const;// 0 if no id has ever carried it
    void setTag(std::uint64_t id, const QString & tag);// empty removes it
    // the tags some id carries now, sorted, for the filter combo
    QStringList tagsInUse() const;

    /* Rows for objects that the dataset scan cannot know about, because they were made in
     * this annotation: anything an edit gave voxels to that the list did not have, such as
     * the skeleton watershed's pieces or a new object painted. Made by noteStep(), kept in
     * magnification-1 units and shown converted to the scan's.
     *
     * Kept apart from the scan's own rows on purpose. The worker owns the numbering of those
     * (`appended` carries an index it expects to land at), so rows slipped in among them
     * would make it drop every batch that followed. These sit after the scan's rows, and only
     * while no scan is feeding the list; a scan that starts takes them off and they come back
     * when it stops. An id the scan itself found is shown from the scan, not from here.
     * Saved with the annotation, so they survive a reload without a rescan. */
    std::size_t addedCount() const { return extras.size(); }
    /* Where to jump to for objects an edit just made, when its maker knows a better place
     * than noteStep() would pick — the watershed knows the node of each piece's tree. Only
     * for an object with a row; a position that is not on it is the caller's mistake. All
     * at once, so the extras they move are attached once rather than once each: every attach
     * goes through all the extras. With scanRows false, only extras are moved. */
    void setJumpTargets(const std::vector<std::pair<std::uint64_t, Coordinate>> & targets, bool scanRows = true);
    /* From an edit that knows it left nothing of these ids between `first` and `last`
     * (magnification-1 coordinates, inclusive): the watershed, which read that whole box and
     * relabelled every voxel of the object in it, and Erase, which walked every block of its
     * box. Said before the edit's undo step closes, for that step; the edit clears it once its
     * scope is closed. Kept per id, so each object of a step can say its own box. On a coarse
     * list a row then reads erased when its box lies inside, as noteStep() could otherwise only
     * tell by reading every block of the box — at most 64, and only from memory, so a large
     * object cut up whole was left showing a few voxels, and an erased one away from the view
     * too, when a block it had not changed was evicted before the step closed. */
    void setLeftNothing(std::vector<std::uint64_t> ids, const Coordinate & first, const Coordinate & last);
    void clearLeftNothing() { leftNothing.clear(); }
    std::size_t scanRecordCount() const { return scanCount; }
    // the largest id listed, scan rows and added rows alike, attached or not; 0 when none
    std::uint64_t highestId() const;
    QString statusLine() const;
    /* Finds out which magnifications exist, if that has not been done for this dataset yet.
     * Called when the Inventory tab is first shown rather than on every dataset load: it is
     * network work, and a dataset is opened far more often than the list is wanted. */
    void ensureProbed();
    /* Whether a dataset scan is possible at all: a volume can have no stored segmentation,
     * with every label living in the annotation instead. */
    bool datasetHasSegmentation() const;

    /* The finest magnification whose block count fits the budget, among those that were
     * found to exist. Falls back to the coarsest present one, and says so. */
    int autoMag() const;
    std::size_t cubeBudget() const;

public slots:
    /* Lists every object in the segmentation as this annotation has it, from scratch.
     *
     * One sweep over the dataset's blocks at `mag` (0: the budget picks), in the background,
     * in which every block the annotation has painted is read from the annotation instead —
     * so unsaved painting counts, a watershed's pieces are found, and what was painted over is
     * gone. Where the dataset stores no segmentation, or cannot be swept, the annotation is
     * all there is, and only its painted blocks are read. Any earlier list is thrown away. */
    void scan(int mag = 0, QWidget * parent = nullptr);
    /* Sets every voxel of one object to background.
     *
     * For removing a false positive outright rather than painting over it. Walks the
     * object's own bounding box, which the scan already recorded, making each block
     * resident first — the same discipline the interpolation commit uses, because a write
     * to a block that is not loaded is dropped without a word. Undoable as one step. */
    bool eraseObject(quint64 soid, QWidget * parent = nullptr);
    /* Several labels as one undo step: those of a merged object, or of every object
     * selected. Each walks its own box, as above; Cancel stops the rest. */
    bool eraseObjects(const std::vector<quint64> & soids, QWidget * parent = nullptr);
    /* Gives every voxel of these labels the id `to` instead, as one undo step: Erase's walk
     * with another id than background, for a piece that belongs to another object. A label
     * that is `to` already is left as it is. */
    bool reassignObjects(const std::vector<quint64> & soids, quint64 to, QWidget * parent = nullptr);
    void pause();
    // a paused, stalled or partial scan, from where it stopped, unless the painting changed since
    void resume();
    void cancel();
    void onDatasetChanged();
    void onLoaderProgress(int count);

signals:
    void stateChanged(objinv::State);
    void flagsChanged();
    void tagsChanged();
    void progressChanged(quint64 done, quint64 total, quint64 objects);
    /* quint64 rather than std::size_t here too. These are delivered directly, both ends
     * being on the GUI thread, so the name would not matter today — but it would the moment
     * anything moved, and silently. Names Qt knows, on every signal. */
    void recordsAppended(quint64 first, quint64 count);
    void recordsRevised(quint64 first, quint64 last);
    void magOptionsChanged();
    void warning(QString);
    void staleChanged();

private:
    struct Erased {
        std::size_t voxels{0};
        std::size_t missing{0};// blocks that would not load
        bool cancelled{false};
        bool ran{false};
    };
    // one object's walk, its voxels set to `to`, for replaceObjects(), which reports the outcome
    Erased replaceOne(quint64 soid, quint64 to, QWidget * parent);
    // eraseObjects() with `to` background, reassignObjects() with another id
    bool replaceObjects(const std::vector<quint64> & soids, quint64 to, QWidget * parent);
    // starts the sweep, or continues it from the cache when one is there; see scan()
    void startScan(int mag);
    /* Tallies only the annotation's painted blocks, for a dataset with nothing to sweep. Runs
     * on this thread against the loader's cache of modified cubes: bounded by what has been
     * painted, no network, and no magnification to choose, since those cubes are held at
     * whatever magnification they were painted at. */
    void scanAnnotation(QWidget * parent, const QString & why);// why there is nothing to sweep
    // the annotation's painted blocks as of now; see PaintedBlocks
    std::shared_ptr<const PaintedBlocks> paintedBlocks();
    void setState(State, const QString & detail = {});
    /* Keeps the rows right as the annotation is edited.
     *
     * Heard as each undo step closes (UndoStack::stepClosing), which every edit of voxels
     * goes through, whatever the tool: each block the step changed is compared with how it
     * was before (inventorychange.h), and each object's row takes the difference — its voxel
     * count, centre, box and faces, its jump target when the edit took that away, and a new
     * row for an object the list did not have. Its Painted and Overwritten flags are set to
     * match. The step carries the change (ChangesSide), so undo and redo take it back out and
     * put it back in.
     *
     * While a scan is feeding the list its rows are the worker's, and an edit cannot be
     * added to them: it marks the list out of date instead, as it used to always. */
    void noteStep(const UndoEntry & step);
    /* Adds the change to every row of each id, or with `sign` -1 takes it out; see noteStep().
     * An id with no row gets one, where `mayCreate` allows, from what the change gives it.
     * With `scanRows` false only the added rows are touched: the scan's rows are not the ones
     * the change was made to (ChangesSide). */
    void applyChanges(const Changes & changes, int sign, const std::function<bool(std::uint64_t)> & mayCreate,
                      std::vector<std::uint64_t> * created, bool scanRows = true);
    /* What ChangesSide restores. `restored` are the rows an undo made, for objects it brought
     * back that had none; the redo after it removes them again. */
    void replayChanges(const Changes & changes, const std::vector<std::uint64_t> & created, std::vector<std::uint64_t> & restored,
                       int sign, bool scanRows);
    void restoreBoxes(const std::unordered_map<std::uint64_t, std::pair<std::array<std::int32_t, 6>, std::array<std::int32_t, 6>>> & boxes, int sign,
                      bool scanRows);
    void restoreTargets(const std::unordered_map<std::uint64_t, std::pair<std::array<std::int32_t, 3>, std::array<std::int32_t, 3>>> & moved, int sign,
                        bool scanRows);
    friend class ChangesSide;
    // whether the worker owns the scan's rows, so edits cannot be added to them
    bool scanOwnsRows() const { return currentState == State::Scanning || currentState == State::Paused; }
    // whether there is a list to keep: a scan's, even an empty or partial one
    bool haveList() const;
    // a row of this id, the scan's or an added one: index into recs or extras, or nothing
    std::optional<std::size_t> scanRowOf(std::uint64_t id) const;
    std::optional<std::size_t> extraOf(std::uint64_t id) const;
    // how many magnification-1 voxels, and faces along each axis, one of the scan's covers
    void scanUnits(double & voxelRatio, double (& faceRatio)[3]) const;
    // whether nothing of `id` is left in the blocks of its row's box; see noteStep()
    std::unordered_set<std::uint64_t> noneLeftNear(const std::vector<std::pair<std::uint64_t, const Record *>> & candidates,
                                                   const Dataset & level, const UndoEntry & step) const;
    // whether the edit said it left nothing of `id` anywhere its row's box reaches; see setLeftNothing()
    bool saidLeftNothing(std::uint64_t id, const Record & row) const;
    struct LeftNothing {
        Coordinate first, last;
    };
    std::unordered_map<std::uint64_t, LeftNothing> leftNothing;
    // the painting changed after the list read it; see mayBeStale()
    void markStale();
    // the scan's rows back to what it read, without what edits since changed in them
    void revertEditedRows();
    bool layerUsable(QString & why) const;
    void loadCache();
    QString cachePathFor(int mag) const;
    void probe();
    /* The magnification list, without asking the network anything.
     *
     * Block counts come from the dataset's own declared extent and voxel sizes, so the
     * choice of level needs no round trip. Sampling only adds the note about whether
     * anything was found at a few blocks, which is why a scan no longer waits for it. */
    void buildMagOptions();

    std::vector<Record> recs;// the scan's rows, [0, scanCount), then the added ones attached
    std::size_t scanCount{0};
    /* What edits have done to a scan row since the scan read it: recs holds `base` with
     * `since` added (inventorychange.h's adjusted()). Kept as a running total rather than
     * folded into the row, so that at a coarse scan level, where one of the scan's voxels is
     * several edited ones, rounding never accumulates. Emptied whenever the scan's rows are
     * replaced, since a scan reads the voxels as edited. */
    struct Adjusted {
        Record base;
        Change since;
        bool jumpSet{false};
        std::int32_t jump[3]{};
        // an edit left some of it in the blocks it changed; see noteStep()
        bool keptSome{false};
        /* Its box as undo or redo last put it back (ChangesSide); grown by edits since. A
         * change taken back out cannot shrink a union of boxes, so the box from before the
         * step is restored instead. */
        bool boxSet{false};
        std::int32_t boxMin[3]{};
        std::int32_t boxMax[3]{};
    };
    std::unordered_map<std::uint64_t, Adjusted> adjusted;
    Record presented(const Adjusted &) const;
    QTimer skeletonTimer;// coalesces node and tree changes into one refreshSkeletonFlags()
    std::unordered_map<std::uint64_t, std::size_t> index;
    std::unordered_map<std::uint64_t, quint8> flags;
    // Painted and Erased as they were before the open undo step changed them; see setFlag()
    std::shared_ptr<EditFlagsSide> undoFlags;
    std::uint64_t undoFlagsScope{0};
    std::unordered_map<std::uint64_t, std::uint32_t> tags;// id -> interned tag
    std::vector<QString> tagNames;// interned tag k is tagNames[k - 1]
    AddedRows extras;
    /* Where the last attachExtras() left the added rows on recs: while none of this has moved,
     * an edit that changed added rows in place or appended to them is brought across row by
     * row rather than by going through every added row. */
    struct ExtrasSync {
        bool valid{false};
        std::uint64_t reshapes{0};
        std::size_t extras{0}, scanCount{0}, recs{0};
        int mag{0};
    } extrasSync;
    // whether added rows may sit in recs now: not while a scan is still appending to it
    bool canAttach() const { return currentState != State::Scanning && currentState != State::Paused; }
    // take the added rows off the end of recs, or put them back (reporting the change)
    void detachExtras();
    void attachExtras(bool forceReset = false);
    // the same, for an edit that changed `revised` in place and may have appended rows
    void attachExtras(const std::vector<std::uint64_t> & revised);
    // the scan's rows were replaced wholesale: they are all the scan's, nothing attached
    void adoptScanRecords();
    std::uint32_t internTag(const QString &);
    QVector<MagOption> mags;
    State currentState{State::Idle};
    QString currentDetail;
    int mag{0};// the scan's; 0 before any scan, see scanMag()
    quint64 done{0}, total{0};
    QDateTime timestamp;
    bool probedThisDataset{false};
    bool fromAnnotation{false};// the list came from the annotation alone: the dataset stores none
    bool partial{false};       // the list is a scan an earlier session left partway
    bool paintedSince{false};  // painted, or another annotation opened, after the scan read it
    bool liveEdited{false};    // edits changed the rows since the scan that made them (noteStep)
    std::uint64_t rowsEpoch{0};// moves when the rows are replaced by ones edits did not reach; see ChangesSide
    /* The oldest epoch whose undo steps the rows still follow: rowsEpoch once a cache was
     * reloaded, 0 again once a scan read the voxels as they are. Before, a rescan after F4
     * or a layer switch never took the older steps back: undoing one of them left the rows
     * as they were, and the list did not say it was out of date. */
    std::uint64_t acceptFrom{0};
    /* Which dataset the undo steps were made on. A dataset opened with the annotation kept
     * keeps the undo history, whose steps must not apply to the new dataset's rows. */
    std::uint64_t datasetSerial{0};
    QString datasetIdentity;
    bool probeInFlight{false};// a probe was sent and has not come back
    bool scanFoundAll{false};  // the scan just finished read every block and listed every object it met (Scanner::completeness)
    bool listPainted{false};   // the list includes an annotation's painting
    QString annotationOnlyWhy; // why the list is the annotation alone, when it is
    bool warnedTruncated{false};
    /* A scan asked for before the magnifications were known. Probing has to happen first —
     * it is what decides which levels exist — so the request waits here for it. -1 is no
     * request pending, 0 means "whatever the budget picks". */
    int pendingScanMag{-1};
    qint64 loaderIdleSince{0};
    QElapsedTimer scanClock;
    quint64 doneAtStart{0};// a resumed scan must not count the blocks it inherited
};

}

Q_DECLARE_METATYPE(objinv::State)
Q_DECLARE_METATYPE(objinv::ScanSpec)
Q_DECLARE_METATYPE(objinv::MagOption)
Q_DECLARE_METATYPE(QVector<objinv::MagOption>)
Q_DECLARE_METATYPE(objinv::Record)
Q_DECLARE_METATYPE(std::vector<objinv::Record>)
