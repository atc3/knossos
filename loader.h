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
#include "dataset.h"
#include "segmentation/segmentation.h"
#include "usermove.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFutureSynchronizer>
#include <QFutureWatcher>
#include <QMutex>
#include <QNetworkReply>
#include <QNetworkAccessManager>
#include <QNetworkRequest>
#include <QObject>
#include <QSemaphore>
#include <QThread>
#include <QThreadPool>
#include <QtGlobal>
#include <QTimer>
#include <QWaitCondition>

#include <boost/multi_array.hpp>
#include <boost/optional/optional.hpp>

#include <atomic>
#include <deque>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

/* Calculate movement trajectory for loading based on how many last single movements */
#define LL_CURRENT_DIRECTIONS_SIZE (20)
/* Max number of metrics allowed for sorting loading order */
#define LL_METRIC_NUM (20)

#define LM_LOCAL    0
#define LM_FTP      1

namespace Loader{
class Controller;
class Worker;

/* What a block's payload was fetched from. Its bytes are only good for a layer that still
 * fetches from there (url without its query, cube type and shape), and only under the
 * Dataset::freshness it was fetched in: Reload Dataset From Server asks for every block again. */
struct PayloadSource {
    QUrl url;
    Dataset::CubeType type{Dataset::CubeType::RAW_UNCOMPRESSED};
    Coordinate cubeShape;
    std::uint64_t freshness{0};
    static PayloadSource of(const Dataset & layer);// at the current freshness
    bool fetches(const Dataset & layer) const;// the same blocks, freshness aside
};
}

namespace Loader {
/* A cube, snappy-compressed into a string of exactly the compressed size.
 *
 * snappy::Compress(…, std::string *) sizes its string to MaxCompressedLength (19.6 MB for
 * a 16 MiB overlay cube), zero-filling it, then shortens the length but not the capacity.
 * Stored directly, every compressed cube held 19.6 MB; kept as a reusable scratch instead,
 * it was 19.6 MB per thread for the rest of the session and an 18 MB memset per cube.
 * Compressing into a transient buffer that is not zeroed touches only the pages the
 * output occupies, and the result holds only its bytes. */
std::string compressCube(const void * cube, std::size_t bytes);

using DecompressionResult = std::tuple<bool, void*, QIODevice*>;
/* The blocks a load is limited to, or null for the whole supercube.
 *
 * A move normally makes the M³ supercube around its centre the resident set: it fetches
 * all of it and evicts every block outside it. A caller that knows which blocks it needs —
 * the label tools' block tours (blocktour.h) — passes them here. The rest of that
 * supercube is then not fetched, and nothing is evicted beyond the room those blocks need:
 * blocks away from the last unfiltered move's supercube go first, then the ones furthest
 * from this move's centre. So the blocks round the crosshair, image layers included,
 * survive a tour that needs a few blocks elsewhere. The caller's own unfiltered move back
 * evicts what the tour left behind. */
using CubeFilter = std::shared_ptr<const std::unordered_set<CoordOfCube>>;
/* The memory one layer's cubes are loaded into.
 *
 * Slots are allocated as cubes arrive, up to `capacity` (the M³ supercube), and recycled
 * from then on. They used to be allocated, and zero-filled, all at once whenever a dataset
 * was loaded: at the default M = 5, 125 × 16 MiB for a segmentation layer and 125 × 2 MiB
 * for an image, resident from the first second. A 192³ crop has 8 cubes per layer, so 234
 * of those 250 slots never held anything.
 *
 * Not zeroed, because nothing reads a slot before writing all of it: decompressCube()
 * accepts only a complete cube, and the snappy restore and the empty-block fills write
 * every byte. Most recently returned slots are handed out first, since they are the ones
 * still in cache.
 *
 * A slot is either here (free) or in cube2Pointer, or being decompressed into; the pool
 * owns them all. Worker thread only. */
class SlotPool {
    std::vector<std::unique_ptr<std::uint8_t[]>> owned;
    std::vector<void *> freeList;
    std::size_t slotBytes{0};
    std::size_t capacity{0};
public:
    void configure(std::size_t bytesPerSlot, std::size_t maxSlots);// drops every slot
    bool available() const { return !freeList.empty() || owned.size() < capacity; }
    // how many slots take() can still hand out
    std::size_t room() const { return freeList.size() + (capacity > owned.size() ? capacity - owned.size() : 0); }
    void * take();// a free slot, or a new one; its contents are undefined. available() first.
    void give(void * slot) { freeList.emplace_back(slot); }
    // gives back the memory of every free slot; called once everything has been unloaded
    void releaseFree();
    std::size_t allocatedCount() const { return owned.size(); }
    std::size_t freeCount() const { return freeList.size(); }
    std::size_t bytes() const { return owned.size() * slotBytes; }
};
class Worker : public QObject {
    Q_OBJECT
    friend class Loader::Controller;
    friend boost::multi_array_ref<uint64_t, 3> getCube(const Coordinate & pos);
    friend void Segmentation::clear();
private:
    QThreadPool decompressionPool;//let pool be alive just after ~Worker
    QFutureSynchronizer<void> sync;
    QThreadPool localPool;
    QNetworkAccessManager qnam;

    template<typename T>
    using ptr = std::unique_ptr<T>;
    using DecompressionOperationPtr = ptr<QFutureWatcher<DecompressionResult>>;
    using OpenWatcher = QFutureWatcher<boost::optional<bool>>;
    std::vector<std::unordered_map<CoordOfCube, ptr<OpenWatcher>>> slotOpen;
    std::vector<ptr<OpenWatcher>> solitaryConfinement;// disconnected worker threads that wait for IO
    std::vector<std::unordered_map<CoordOfCube, QNetworkReply*>> slotDownload;
    std::vector<std::unordered_map<CoordOfCube, DecompressionOperationPtr>> slotDecompression;
    std::vector<SlotPool> slotPool;// per layer
    int currentMaxMetric;

    std::atomic_bool isFinished{false};
    /* The loadingNr of the last move this worker has finished queueing. isFinished alone is
     * not "the move is done": cleanup() at the start of every move empties the queues and
     * reports that, before the old supercube is unloaded and before the new one is queued. */
    std::atomic_uint handledNr{0};
    std::size_t loaderMagnification{0};
    std::size_t loaderCacheSize{0};
    // the centre of the last move without a CubeFilter: where the user is, as the loader knows it
    Coordinate homeCenter;
    // drops one resident cube, keeping its edits; protectCube2Pointer must be held
    void unloadCube(std::size_t layerId, const CoordOfCube &, void * slot);
    // frees slots for a filtered move's blocks; see CubeFilter
    void makeRoom(const std::vector<std::pair<std::size_t, CoordOfCube>> & wanted, const CubeFilter & only, const Coordinate & center);
    void CalcLoadOrderMetric(float halfSc, floatCoordinate currentMetricPos, const UserMoveType userMoveType, const floatCoordinate & direction, float *metrics);
    floatCoordinate find_close_xyz(floatCoordinate direction);
    std::vector<CoordOfCube> DcoiFromPos(const Coordinate &currentOrigin, const UserMoveType userMoveType, const floatCoordinate & direction);
    uint loadCubes();
    void snappyCacheBackupRaw(const std::size_t layerId, const CoordOfCube &, const void * cube);
    void snappyCacheClear();

    decltype(slotDecompression)::value_type::iterator finalizeDecompression(QFutureWatcher<DecompressionResult> & watcher, SlotPool & pool, decltype(slotDecompression)::value_type & decompressions, const CoordOfCube & cubeCoord);
    void abortDownloadsFinishDecompression();
    template<typename Func>
    void abortDownloadsFinishDecompression(std::size_t, Func);

    /* Block downloads over HTTP/2: at most MAX_ON_THE_WIRE asked for at a time, the rest
     * waiting here in the order the move wants them, and few streams reset. See
     * startQueuedGets() in loader.cpp for why. */
    using ProcessDownload = std::function<void(QIODevice &, bool)>;
    struct QueuedGet {
        std::size_t layerId;
        CoordOfCube cube;
        QNetworkRequest request;
        ProcessDownload process;
        int retries;// connection failures this block has been asked for again after
        bool http1;// asked for again: over HTTP/1.1, away from the connection that failed
    };
    std::deque<QueuedGet> queuedGets;
    std::size_t onTheWire{0};// queued gets asked for and not finished, left-behind ones included
    bool startScheduled{false};
    std::deque<qint64> recentResets;// msecs on resetClock, oldest first
    QElapsedTimer resetClock;
    qint64 lastConnectionFailure{-1};
    int connectionFailures{0};// on HTTP/2, counted once per 2 s
    bool http2{true};// off for the rest of the session after repeated connection failures
    std::unordered_set<QString> http1Hosts;// answered over HTTP/1.1: nothing to be careful about there
    bool quitting{false};// in ~Worker: cancel everything outright
    bool queueable(const Dataset & dataset) const;
    void enqueueGet(QueuedGet get, bool first = false);
    void scheduleQueuedGets();
    void startQueuedGets();
    bool mayReset();// counts the reset if it may be made
    void noteConnectionFailure(const QString & error);
    // cancels a block's download, queued or under way, without resetting too many HTTP/2 streams
    void cancelDownload(std::size_t layerId, const CoordOfCube & cube);
    template<typename Func>
    void dropQueuedGets(std::size_t layerId, Func keep);

    decltype(Dataset::datasets) datasets;

    /* Server payloads, as downloaded, of recently loaded blocks — see payloadFind().
     *
     * A block that was never edited is simply dropped when it leaves the supercube, and the
     * next time it is needed it is downloaded again. Panning back and forth, adopting a wide
     * slice and then accepting over it, or any walk that has to move the supercube more than
     * once all fetched the same blocks repeatedly. The payload is the compressed bytes the
     * server sent, ~50–200 KB a block, so a modest budget covers thousands of blocks and
     * a hit costs a decompression and no network. Edited blocks never come from here:
     * snappyCache is consulted first and always wins. */
    struct PayloadKey {
        std::size_t layerId;
        std::size_t mag;
        CoordOfCube cube;
        bool operator==(const PayloadKey & other) const { return layerId == other.layerId && mag == other.mag && cube == other.cube; }
    };
    struct PayloadKeyHash {
        std::size_t operator()(const PayloadKey & key) const {
            return std::hash<CoordOfCube>{}(key.cube) ^ (key.layerId * 0x9E3779B97F4A7C15ull) ^ (key.mag << 48);
        }
    };
    using PayloadList = std::list<std::pair<PayloadKey, QByteArray>>;
    PayloadList payloadLru;// most recently used first
    std::unordered_map<PayloadKey, PayloadList::iterator, PayloadKeyHash> payloadIndex;
    std::size_t payloadBytes{0};
    std::uint64_t payloadFreshness{0};// Dataset::freshness the cached payloads were fetched under
    const QByteArray * payloadFind(std::size_t layerId, const CoordOfCube & cube);
    void payloadStore(std::size_t layerId, std::size_t mag, const CoordOfCube & cube, QByteArray bytes);
    /* A payload downloaded elsewhere — by the inventory's scan — for a block this loader may
     * want later. Held only where there is room left: as the least recently used, so it is
     * the first to go, and never by dropping one of the loader's own. Refused unless the
     * layer still fetches from where it came, under the same freshness: the scan's replies
     * arrive queued, and one sent before a dataset switch or a reload from the server used
     * to be stored for the layer as it was after. */
    void payloadOffer(const PayloadSource & source, std::size_t layerId, std::size_t mag, const CoordOfCube & cube, QByteArray bytes);
    void payloadClear(std::size_t layerId);

    /* Downloads made ahead of need — see prefetch(). Their bytes only ever go into the
     * payload cache; nothing is decompressed or made resident until a move asks for it. */
    std::unordered_map<PayloadKey, QNetworkReply *, PayloadKeyHash> prefetches;
    /* Where the last prefetch() asked to fetch for. Kept while there is something left to
     * fetch: a move cancels what is in flight (see downloadAndLoadCubes), and the rest is
     * asked for again once that move's own blocks are in. Cleared once nothing is: kept
     * for good, every later move of the session restarted it (see startPrefetches). */
    std::vector<Coordinate> prefetchCentres;
    // fetched ahead for these centres, so not fetched again even if the payload cache has dropped it
    std::unordered_set<PayloadKey, PayloadKeyHash> prefetchDone;
    // refused by the server (not cancelled): not asked for ahead again until the layer or its freshness changes
    std::unordered_set<PayloadKey, PayloadKeyHash> prefetchFailed;
    void startPrefetches();
    // cancels one, keeping its bytes if it had already arrived
    decltype(prefetches)::iterator dropPrefetch(decltype(prefetches)::iterator it);
    void abortPrefetches(std::size_t layerId);
    void abortPrefetches();
    // a prefetch already under way for a block a move now wants, handed over to that move
    QNetworkReply * takePrefetch(std::size_t layerId, const CoordOfCube & cube);
public://matsch
    /* Bytes of payload kept; set from the dataset dialog (DATASET_PAYLOAD_MIB). Read on the
     * loader thread, written from the GUI one. */
    static std::atomic<std::size_t> payloadBudget;
    // mean payload size of what is held, for estimating how many blocks the budget covers
    std::atomic<std::size_t> payloadMeanBytes{0};
    /* Starts downloading the blocks the supercubes around `centres` would need, into the
     * payload cache only, so that moving there later costs a decompression rather than a
     * round trip. Supersedes any earlier prefetch that is no longer wanted. */
    void prefetch(const std::vector<Coordinate> centres);
    /* Where blocks came from, for the shape-interpolation commit's log line: one count per
     * block made resident, by source. Only ever read as a difference across an operation. */
    std::atomic<std::uint64_t> fromNetwork{0}, fromPayloadCache{0}, fromEdits{0}, fromPrefetch{0};
    // of the replies counted in fromNetwork and fromPrefetch, those the server said were unchanged, read from disk
    std::atomic<std::uint64_t> fromDiskCache{0};
    using CacheQueue = std::unordered_set<CoordOfCube>;
    std::vector<std::vector<CacheQueue>> modifiedCacheQueue;
    using SnappySet = std::unordered_map<CoordOfCube, std::string>;
    std::vector<std::vector<SnappySet>> snappyCache;
    QMutex snappyCacheMutex;
    QMutex snappyFlushConditionMutex;
    QWaitCondition snappyFlushCondition;

    void moveToThread(QThread * targetThread);//reimplement to move qnam

    void unloadCurrentMagnification(const std::size_t);
    void unloadCurrentMagnification();
    void markCubeAsModified(const std::size_t layerId, const CoordOfCube &cubeCoord, const int magnification);
    void snappyCacheSupplySnappy(const std::size_t layerId, const CoordOfCube, const quint64 cubeMagnification, const std::string cube);
    /* Overwriting counterpart to snappyCacheSupplySnappy, for undo.
     *
     * That one emplace()s, which is a no-op when the coord already has an entry — and an
     * edited cube always does, since being edited is what put it there. It is also one
     * blocking round trip per cube. This assigns, and takes the whole set at once. */
    void snappyCacheReplace(const std::size_t layerId, const quint64 cubeMagnification, const SnappySet cubes);
    void flushIntoSnappyCache();
    void broadcastProgress(bool startup = false);
    Worker();
    virtual ~Worker() override;
signals:
    void progress(bool incremented, int count);
    // a block the server refused or the connection failed to deliver, after any retries; why, briefly
    void blockFailed(const QString & why);
public slots:
    void cleanup(const Coordinate center, const Loader::CubeFilter & only);
    void downloadAndLoadCubes(const unsigned int loadingNr, const Coordinate center, const UserMoveType userMoveType, const floatCoordinate & direction, Dataset::list_t changedDatasets, const size_t cacheSize, const Loader::CubeFilter only);
};

class Controller : public QObject {
    Q_OBJECT
    friend class Loader::Worker;
    QThread workerThread;
public:
    std::unique_ptr<Loader::Worker> worker;
    std::atomic_uint loadingNr{0};
    // the loadingNr startLoading() last sent; suspending and unloading bump loadingNr too
    std::atomic_uint lastMoveNr{0};
    static Controller & singleton(){
        static Loader::Controller & loader = *new Loader::Controller;
        return loader;
    }
    void suspendLoader();
    Controller();
    virtual ~Controller() override;
    void unloadCurrentMagnification();

    void startLoading(const Coordinate & center, const UserMoveType userMoveType, const floatCoordinate &direction, CubeFilter only = {});
    // see Worker::prefetch; queued onto the loader thread
    void prefetch(const std::vector<Coordinate> & centres);
    // see Worker::payloadOffer; queued onto the loader thread, so callable from any thread
    void offerPayload(const PayloadSource & source, std::size_t layerId, std::size_t magIndex, const CoordOfCube & cube, const QByteArray & bytes);
    // how many blocks the payload cache holds at the payloads' current mean size
    std::size_t payloadCapacityBlocks() const;
    template<typename... Args>
    void snappyCacheSupplySnappy(Args&&... args) {
        emit snappyCacheSupplySnappySignal(std::forward<Args>(args)...);
    }
    template<typename... Args>
    void snappyCacheReplace(Args&&... args) {
        emit snappyCacheReplaceSignal(std::forward<Args>(args)...);
    }
    void markCubeAsModified(const std::size_t layerId, const CoordOfCube &cubeCoord, const int magnification);

    struct LockedSnappy {
        std::unique_lock<QMutex> locker;
        decltype(Loader::Worker::snappyCache[0]) & cubes;
        explicit LockedSnappy(QMutex & mutex, decltype(cubes) & cache) : locker(mutex), cubes(cache) {}
    };
    /* One painted block's 64-bit ids, snappy-compressed, copied out under the cache's lock;
     * empty when that block is not painted. Safe from any thread: the cache is only ever
     * resized under the same lock. Unlike getAllModifiedCubes() it does not flush the blocks
     * that are resident and painted since into the cache first, so it reads what the last
     * flush left there. */
    std::string paintedCube(const std::size_t layerId, const std::size_t magIndex, const CoordOfCube & cube) {
        QMutexLocker lock(&worker->snappyCacheMutex);
        if (layerId >= worker->snappyCache.size() || magIndex >= worker->snappyCache[layerId].size()) {
            return {};
        }
        const auto & painted = worker->snappyCache[layerId][magIndex];
        const auto it = painted.find(cube);
        return it != std::end(painted) ? it->second : std::string{};
    }
    auto getAllModifiedCubes(const std::size_t layerId) {
        QMutexLocker lock(&worker->snappyFlushConditionMutex);
        //signal to run in loader thread
        QTimer::singleShot(0, worker.get(), &Worker::flushIntoSnappyCache);
        worker->snappyFlushCondition.wait(&worker->snappyFlushConditionMutex);
        return LockedSnappy{worker->snappyCacheMutex, worker->snappyCache[layerId]};
    }
    /* What the loader is holding, so "where did the memory go" is answerable rather than
     * guessable. The snappy cache is the interesting number: it is the unsaved annotation,
     * it grows with every distinct cube ever modified, and nothing shrinks it short of
     * clearing the annotation — saving writes the cubes out but keeps them, because this is
     * also what an evicted cube is re-hydrated from. */
    struct MemoryReport {
        std::size_t slotsTotal{0}, slotsFree{0}, slotBytes{0}, slotsCapacity{0};
        std::size_t snappyCubes{0}, snappyBytes{0};
        std::size_t payloadBlocks{0}, payloadBytes{0};
        qint64 diskBytes{0}, diskCapacity{0};// RevalidatingDiskCache
        QString diskFolder;
        std::uint64_t downloads{0}, fromDisk{0};
    };
    MemoryReport memoryReport();

public slots:
    bool isFinished();
    bool hasSnappyCache();
signals:
    void progress(int count);
    void blockFailed(const QString & why);
    void refCountChange(bool isIncrement, int refCount);
    void unloadCurrentMagnificationSignal();
    void loadSignal(const unsigned int loadingNr, const Coordinate center, const UserMoveType userMoveType, const floatCoordinate & direction, const Dataset::list_t & changedDatasets, const quint64 cacheSize, const Loader::CubeFilter & only);
    void markCubeAsModifiedSignal(const std::size_t layerId, const CoordOfCube &cubeCoord, const int magnification);
    void snappyCacheSupplySnappySignal(const std::size_t layerId, const CoordOfCube, const quint64 cubeMagnification, const std::string cube);
    void snappyCacheReplaceSignal(const std::size_t layerId, const quint64 cubeMagnification, const Loader::Worker::SnappySet cubes);
};
}//namespace Loader

Q_DECLARE_METATYPE(Loader::Worker::SnappySet)
Q_DECLARE_METATYPE(Loader::CubeFilter)
