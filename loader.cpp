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

#include "loader.h"

#include "brainmaps.h"
#include "functions.h"
#include "network.h"
#include "segmentation/precomputed.h"
#include "segmentation/segcode.h"
#include "segmentation/segmentation.h"
#include "skeleton/skeletonizer.h"
#include "stateInfo.h"
#include "viewer.h"
#include "widgets/mainwindow.h"

#include <quazip.h>
#include <quazipfile.h>

#include <snappy.h>

#include <QBuffer>
#include <QFile>
#include <QFuture>
#include <QDateTime>
#include <QHostInfo>
#include <QScopeGuard>
#include <QImage>
#include <QMutexLocker>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QTimer>
#include <QtConcurrent>

#include <boost/range/combine.hpp>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <stdexcept>
#include <tuple>
#include <type_traits>

//generalizing this needs polymorphic lambdas or return type deduction
auto currentlyVisibleWrap = [](const Coordinate & center, const Dataset & dataset){
    return [&center, &dataset](const CoordOfCube & coord){
        return currentlyVisible(dataset.cube2global(coord), center, {state->M, state->M, state->M}, dataset.scaleFactor.componentMul(dataset.cubeShape));
    };
};
auto insideCurrentSupercubeWrap = [](const Coordinate & center, const Dataset & dataset){
    return [center, dataset](const CoordOfCube & coord){
        return insideCurrentSupercube(dataset.cube2global(coord), center, {state->M, state->M, state->M}, dataset.scaleFactor.componentMul(dataset.cubeShape));
    };
};
// a block wholly outside the layer: nothing is stored there, so nothing is fetched for it
bool outsideDataset(const Dataset & dataset, const CoordOfCube & cubeCoord) {
    const auto c = dataset.cube2global(cubeCoord);
    const auto b = dataset.boundary;
    return c.x < 0 || c.y < 0 || c.z < 0 || c.x >= b.x || c.y >= b.y || c.z >= b.z;
}

void Loader::Controller::suspendLoader() {
    ++loadingNr;
    workerThread.quit();
    workerThread.wait();
    if (worker) {
        worker->abortDownloadsFinishDecompression();
        worker->handledNr = lastMoveNr.load();// a move it never got to is not coming; the thread is stopped
    }
}

Loader::Controller::Controller() {
    worker = std::make_unique<Loader::Worker>();
    workerThread.setObjectName("Loader");
    worker->moveToThread(&workerThread);
    QObject::connect(worker.get(), &Loader::Worker::progress, this, [this](bool, int count){emit progress(count);});
    QObject::connect(worker.get(), &Loader::Worker::progress, this, &Loader::Controller::refCountChange);
    QObject::connect(worker.get(), &Loader::Worker::blockFailed, this, &Loader::Controller::blockFailed);
    QObject::connect(this, &Loader::Controller::loadSignal, worker.get(), &Loader::Worker::downloadAndLoadCubes, Qt::QueuedConnection);// avoid deadlock via snappyCacheClear
    QObject::connect(this, &Loader::Controller::unloadCurrentMagnificationSignal, worker.get(), static_cast<void(Loader::Worker::*)()>(&Loader::Worker::unloadCurrentMagnification), Qt::BlockingQueuedConnection);
    QObject::connect(this, &Loader::Controller::markCubeAsModifiedSignal, worker.get(), &Loader::Worker::markCubeAsModified, Qt::BlockingQueuedConnection);
    QObject::connect(this, &Loader::Controller::snappyCacheSupplySnappySignal, worker.get(), &Loader::Worker::snappyCacheSupplySnappy, Qt::BlockingQueuedConnection);
    QObject::connect(this, &Loader::Controller::snappyCacheReplaceSignal, worker.get(), &Loader::Worker::snappyCacheReplace, Qt::BlockingQueuedConnection);
    workerThread.start();
}

Loader::Controller::~Controller() {
    suspendLoader();
}

void Loader::Controller::unloadCurrentMagnification() {
    ++loadingNr;
    // blocking queued connections stall when there is no receiver
    // and loader is suspended when updateDatasetMag tries to load a new dataset
    if (workerThread.isRunning()) {
        emit unloadCurrentMagnificationSignal();
    } else if (worker) {
        worker->unloadCurrentMagnification();
    }
}

void Loader::Controller::markCubeAsModified(const std::size_t layerId, const CoordOfCube &cubeCoord, const int magnification) {
    emit markCubeAsModifiedSignal(layerId, cubeCoord, magnification);
    state->viewer->reslice_notify_all(layerId, cubeCoord);
}

/* Whether the last move asked for is done: every cube it wanted is resident or given up on.
 *
 * The worker's own flag says only that nothing is queued, and that is also true for a moment
 * at the start of every move, before the old cubes are unloaded and the new ones queued. A
 * tool that moved the loader and waited for this used to be let go in that moment, then read
 * blocks that were being unloaded under it (2026-12-26: a skeleton watershed across two
 * distant trees found "none of it could be read"). So it also waits for the worker to have
 * handled the newest move. */
bool Loader::Controller::isFinished() {
    return worker->isFinished.load() && worker->handledNr.load() == lastMoveNr.load();
}

void Loader::SlotPool::configure(const std::size_t bytesPerSlot, const std::size_t maxSlots) {
    freeList.clear();
    owned.clear();
    slotBytes = bytesPerSlot;
    capacity = maxSlots;
}

void * Loader::SlotPool::take() {
    if (freeList.empty()) {
        if (owned.size() >= capacity) {// callers ask available() first; allocating beats writing through a null slot
            qCritical() << "cube slot taken beyond the supercube's" << capacity;
        }
        owned.emplace_back(new std::uint8_t[slotBytes]);// not zeroed: every user writes the whole slot
        return owned.back().get();
    }
    auto * slot = freeList.back();
    freeList.pop_back();
    return slot;
}

void Loader::SlotPool::releaseFree() {
    if (freeList.empty()) {
        return;
    }
    std::unordered_set<void *> release(std::begin(freeList), std::end(freeList));
    owned.erase(std::remove_if(std::begin(owned), std::end(owned), [&release](const auto & slot){ return release.count(slot.get()) != 0; }), std::end(owned));
    freeList.clear();
}

std::string Loader::compressCube(const void * const cube, const std::size_t bytes) {
    const std::unique_ptr<char[]> buffer{new char[snappy::MaxCompressedLength(bytes)]};
    std::size_t length{0};
    snappy::RawCompress(reinterpret_cast<const char *>(cube), bytes, buffer.get(), &length);
    return std::string(buffer.get(), length);
}

Loader::Controller::MemoryReport Loader::Controller::memoryReport() {
    MemoryReport report;
    /* Counted on the loader thread, the only one that changes the slot pools and the payload
     * cache. Read from the GUI thread, as this used to be, it raced with the loader: the slot
     * lists were walked while cubes were being taken and returned, under a mutex not every
     * one of those held. */
    const auto collect = [this, &report](){
        for (const auto & pool : worker->slotPool) {
            report.slotsTotal += pool.allocatedCount();
            report.slotsFree += pool.freeCount();
            report.slotBytes += pool.bytes();
        }
        report.slotsCapacity = worker->slotPool.size() * static_cast<std::size_t>(std::pow(state->M, 3));
        report.payloadBlocks = worker->payloadLru.size();
        report.payloadBytes = worker->payloadBytes;
        if (const auto * cache = qobject_cast<QNetworkDiskCache *>(worker->qnam.cache())) {
            report.diskBytes = cache->cacheSize();
            report.diskCapacity = cache->maximumCacheSize();
            report.diskFolder = cache->cacheDirectory();
        }
        report.downloads = worker->fromNetwork + worker->fromPrefetch;
        report.fromDisk = worker->fromDiskCache;
        QMutexLocker lock{&worker->snappyCacheMutex};
        for (const auto & layer : worker->snappyCache) {
            for (const auto & mag : layer) {
                report.snappyCubes += mag.size();
                for (const auto & [cubeCoord, cube] : mag) {
                    (void)cubeCoord;
                    report.snappyBytes += cube.capacity();
                }
            }
        }
    };
    if (workerThread.isRunning() && QThread::currentThread() != &workerThread) {
        QMetaObject::invokeMethod(worker.get(), collect, Qt::BlockingQueuedConnection);
    } else {
        collect();
    }
    return report;
}

bool Loader::Controller::hasSnappyCache() {
    QMutexLocker lock{&worker->snappyCacheMutex};
    for (const auto & layer : worker->snappyCache) {
        for (const auto & mag : layer) {
            if (!mag.empty()) {
                return true;
            }
        }
    }
    return false;
}

void Loader::Worker::CalcLoadOrderMetric(float halfSc, floatCoordinate currentMetricPos, const UserMoveType userMoveType, const floatCoordinate & direction, float *metrics) {
    const auto INNER_MULT_VECTOR = [](const floatCoordinate v) {
        return v.x * v.y * v.z;
    };
    const auto CALC_VECTOR_NORM = [](const floatCoordinate v) {
        return std::sqrt(std::pow(v.x, 2) + std::pow(v.y, 2) + std::pow(v.z, 2));
    };
    const auto CALC_DOT_PRODUCT = [](const floatCoordinate a, const floatCoordinate b){
        return (a.x * b.x) + (a.y * b.y) + (a.z * b.z);
    };
    const auto CALC_POINT_DISTANCE_FROM_PLANE = [CALC_VECTOR_NORM, CALC_DOT_PRODUCT](const floatCoordinate point, const floatCoordinate plane){
        return std::abs(CALC_DOT_PRODUCT(point, plane)) / CALC_VECTOR_NORM(plane);
    };

    float distance_from_plane, distance_from_origin, dot_product;
    int i = 0;

    distance_from_origin = CALC_VECTOR_NORM(currentMetricPos);

    switch (userMoveType) {
    case USERMOVE_HORIZONTAL:
    case USERMOVE_DRILL:
        distance_from_plane = CALC_POINT_DISTANCE_FROM_PLANE(currentMetricPos, direction);
        dot_product = CALC_DOT_PRODUCT(currentMetricPos, direction);

        if (USERMOVE_HORIZONTAL == userMoveType) {
            metrics[i++] = (0 == distance_from_plane ? -1.0 : 1.0);
            metrics[i++] = (0 == INNER_MULT_VECTOR(currentMetricPos) ? -1.0 : 1.0);
        }
        else {
            metrics[i++] = (( (distance_from_plane <= 1) || (distance_from_origin <= halfSc) ) ? -1.0 : 1.0);
            metrics[i++] = (distance_from_plane > 1 ? 1.0 : -1.0);
            metrics[i++] = (dot_product < 0 ?  1.0 : -1.0);
            metrics[i++] = distance_from_plane;
        }
        break;
    case USERMOVE_NEUTRAL:
        // Priorities are XY->ZY->XZ
        metrics[i++] = (0 == currentMetricPos.z ? -1.0 : 1.0);
        metrics[i++] = (0 == currentMetricPos.x ? -1.0 : 1.0);
        metrics[i++] = (0 == currentMetricPos.y ? -1.0 : 1.0);
        break;
    default:
        break;
    }
    metrics[i++] = distance_from_origin;

    currentMaxMetric = std::max(this->currentMaxMetric, i);
}

struct LO_Element {
    CoordOfCube coordinate;
    Coordinate offset;
    float loadOrderMetrics[LL_METRIC_NUM];
};

std::vector<CoordOfCube> Loader::Worker::DcoiFromPos(const Coordinate & cpos, const UserMoveType userMoveType, const floatCoordinate & direction) {
    const auto cubeElemCount = std::pow(state->M, 3);
    const auto centerCube = datasets[0].global2cube(cpos);
    const auto halfFOV = datasets[0].cube2global({1,1,1}) * (state->M - 1) / 2;
    const auto tlCubeOffset = datasets[0].global2cube(cpos - halfFOV) - centerCube;
    const auto brCubeOffset = datasets[0].global2cube(cpos + halfFOV) - centerCube;

    int i = 0;
    currentMaxMetric = 0;
    std::vector<LO_Element> DcArray(cubeElemCount);
    for (int x = tlCubeOffset.x; x <= brCubeOffset.x; ++x) {
        for (int y = tlCubeOffset.y; y <= brCubeOffset.y; ++y) {
            for (int z = tlCubeOffset.z; z <= brCubeOffset.z; ++z) {
                DcArray[i].coordinate = {centerCube.x + x, centerCube.y + y, centerCube.z + z};
                DcArray[i].offset = {x, y, z};
                floatCoordinate currentMetricPos(x, y, z);
                CalcLoadOrderMetric(0.5 * state->M, currentMetricPos, userMoveType, direction, &DcArray[i].loadOrderMetrics[0]);
                ++i;
            }
        }
    }

    std::sort(std::begin(DcArray), std::begin(DcArray) + cubeElemCount, [&](const LO_Element & elem_a, const LO_Element & elem_b){
        for (int metric_index = 0; metric_index < currentMaxMetric; ++metric_index) {
            float m_a = elem_a.loadOrderMetrics[metric_index];
            float m_b = elem_b.loadOrderMetrics[metric_index];
            if (m_a != m_b) {
                return (m_a - m_b) < 0;
            }
            //If equal just continue to next comparison level
        }
        return false;
    });

    std::vector<CoordOfCube> cubes;
    for (int i = 0; i < cubeElemCount; ++i) {
        cubes.emplace_back(DcArray[i].coordinate);
    }

    return cubes;
}

Loader::Worker::Worker() {
    qnam.setRedirectPolicy(QNetworkRequest::NoLessSafeRedirectPolicy);// default is manual redirect
    qnam.setCache(new RevalidatingDiskCache{RevalidatingDiskCache::Use::Blocks});// owned by qnam, so it moves to the loader thread with it
}

Loader::Worker::~Worker() {
    quitting = true;
    abortDownloadsFinishDecompression();

    qDebug() << "solitaryConfinement waiting for" << solitaryConfinement.size();
    QElapsedTimer timer;
    timer.start();
    for (auto & elem : solitaryConfinement) {
        elem->waitForFinished();
    }
    qDebug() << "solitaryConfinement" << timer.nsecsElapsed()/1e6 << "ms";

    if (state->quitSignal) {
        return;//state is dead already
    }

    QMutexLocker locker(&state->protectCube2Pointer);
    for (auto & layer : state->cube2Pointer) {
        for (auto & elem : layer) {
            elem.clear();
        }
    }
}

template<typename CubeHash, typename Slots, typename Keep>
void unloadCubes(CubeHash & loadedCubes, Slots & pool, Keep keep) {
    unloadCubes(loadedCubes, pool, keep, [](const CoordOfCube &, void *){});
}

template<typename CubeHash, typename Slots, typename Keep, typename UnloadHook>
void unloadCubes(CubeHash & loadedCubes, Slots & pool, Keep keep, UnloadHook todo) {
    for (auto it = std::begin(loadedCubes); it != std::end(loadedCubes);) {
        if (!keep(it->first)) {
            todo(CoordOfCube(it->first.x, it->first.y, it->first.z), it->second);
            pool.give(it->second);
            it = loadedCubes.erase(it);
        } else {
            ++it;
        }
    }
}

void Loader::Worker::unloadCurrentMagnification(const std::size_t layerId) {
    abortDownloadsFinishDecompression(layerId, [](const CoordOfCube &){return false;});
    QMutexLocker locker(&state->protectCube2Pointer);
    if (loaderMagnification >= state->cube2Pointer[layerId].size()) {
        return;
    }
    for (auto & elem : state->cube2Pointer[layerId][loaderMagnification]) {
        const auto cubeCoord = elem.first;
        const auto remSlotPtr = elem.second;
        if (modifiedCacheQueue[layerId][loaderMagnification].find(cubeCoord) != std::end(modifiedCacheQueue[layerId][loaderMagnification])) {
            snappyCacheBackupRaw(layerId, cubeCoord, remSlotPtr);
            //remove from work queue
            modifiedCacheQueue[layerId][loaderMagnification].erase(cubeCoord);
        }
        slotPool[layerId].give(remSlotPtr);
        state->viewer->reslice_notify_all(layerId, cubeCoord);
    }
    state->cube2Pointer[layerId][loaderMagnification].clear();
}

void Loader::Worker::unloadCurrentMagnification() {
    for (std::size_t layerId{0}; layerId < datasets.size(); ++layerId) {
        unloadCurrentMagnification(layerId);
        /* Everything is free now; let the memory go. The next magnification takes only what
         * it fills, and a coarse one fills few: a 1000³ dataset at mag 8 is 1–2 blocks. */
        slotPool[layerId].releaseFree();
    }
}

void Loader::Worker::markCubeAsModified(const std::size_t layerId, const CoordOfCube &cubeCoord, const int magnification) {
    modifiedCacheQueue[layerId][static_cast<std::size_t>(std::log2(magnification))].emplace(cubeCoord);
}

void Loader::Worker::snappyCacheSupplySnappy(const std::size_t layerId, const CoordOfCube cubeCoord, const quint64 cubeMagnification, const std::string cube) {
    QMutexLocker lock{&snappyCacheMutex};
    if (cubeMagnification >= snappyCache[layerId].size()) {
        qWarning() << QObject::tr("ignored snappy cube (%1, %2, %3) for higher than available log2(mag) = %4 ≥ %5)")
                      .arg(cubeCoord.x).arg(cubeCoord.y).arg(cubeCoord.z).arg(cubeMagnification).arg(snappyCache[layerId].size());
        return;
    }
    /* Only a cube of exactly this layer's size: everything that reads this cache — the
     * loader restoring it into a slot, mesh generation, the inventory — decompresses it into
     * a buffer of that size. An annotation saved against a dataset with a bigger cube shape
     * would otherwise write past the end of one. */
    std::size_t length{0};
    const std::size_t cubeBytes = datasets[layerId].cubeShape.prod() * OBJID_BYTES;
    if (!snappy::GetUncompressedLength(cube.data(), cube.size(), &length) || length != cubeBytes) {
        qWarning() << QObject::tr("ignored edited cube (%1, %2, %3): %4 bytes, where this dataset's cubes are %5")
                      .arg(cubeCoord.x).arg(cubeCoord.y).arg(cubeCoord.z).arg(length).arg(cubeBytes);
        return;
    }
    snappyCache[layerId][cubeMagnification].emplace(std::piecewise_construct, std::forward_as_tuple(cubeCoord), std::forward_as_tuple(cube));

    if (cubeMagnification == loaderMagnification) {//unload if currently loaded
        auto openIt = slotOpen[layerId].find(cubeCoord);
        if (openIt != std::end(slotOpen[layerId])) {
            openIt->second->cancel();
        }
        cancelDownload(layerId, cubeCoord);
        auto decompressionIt = slotDecompression[layerId].find(cubeCoord);
        if (decompressionIt != std::end(slotDecompression[layerId])) {
            decompressionIt->second->waitForFinished();
        }
        QMutexLocker locker(&state->protectCube2Pointer);
        auto cubePtr = cubeQuery(state->cube2Pointer, layerId, loaderMagnification, cubeCoord);
        if (cubePtr != nullptr) {
            slotPool[layerId].give(cubePtr);
            state->cube2Pointer[layerId][loaderMagnification].erase(cubeCoord);
        }
    }
}

void Loader::Worker::snappyCacheReplace(const std::size_t layerId, const quint64 cubeMagnification, const SnappySet cubes) {
    QMutexLocker lock{&snappyCacheMutex};
    if (cubeMagnification >= snappyCache[layerId].size()) {
        qWarning() << "ignored snappy cube replacement for unavailable log2(mag)" << cubeMagnification;
        return;
    }
    for (const auto & [cubeCoord, cube] : cubes) {
        snappyCache[layerId][cubeMagnification][cubeCoord] = cube;// assign, don’t emplace
        if (cubeMagnification == loaderMagnification) {//unload so it re-hydrates from what we just put there
            if (auto openIt = slotOpen[layerId].find(cubeCoord); openIt != std::end(slotOpen[layerId])) {
                openIt->second->cancel();
            }
            cancelDownload(layerId, cubeCoord);
            if (auto decompressionIt = slotDecompression[layerId].find(cubeCoord); decompressionIt != std::end(slotDecompression[layerId])) {
                decompressionIt->second->waitForFinished();
            }
            QMutexLocker locker(&state->protectCube2Pointer);
            if (auto * cubePtr = cubeQuery(state->cube2Pointer, layerId, loaderMagnification, cubeCoord); cubePtr != nullptr) {
                slotPool[layerId].give(cubePtr);
                state->cube2Pointer[layerId][loaderMagnification].erase(cubeCoord);
            }
        }
    }
}

void Loader::Worker::snappyCacheBackupRaw(const std::size_t layerId, const CoordOfCube & cubeCoord, const void * cube) {
    QMutexLocker lock{&snappyCacheMutex};
    /* As 64-bit ids, which is what everything reading this cache expects and what gets
     * saved (see segmentation/segcode.h). Exact size; move-assigned, so a cube backed up
     * again releases its previous copy. */
    snappyCache[layerId][loaderMagnification][cubeCoord] = segcode::compressAsIds(static_cast<const SegCode *>(cube), static_cast<std::size_t>(datasets[layerId].cubeShape.prod()));
}

void Loader::Worker::snappyCacheClear() {
    QMutexLocker lock{&snappyCacheMutex};
    //unload all modified cubes
    for (std::size_t layerId{0}; layerId < datasets.size(); ++layerId) {
        for (std::size_t mag = 0; mag < state->cube2Pointer[layerId].size(); ++mag) {
            unloadCubes(state->cube2Pointer[layerId][mag], slotPool[layerId], [this, layerId, mag](const CoordOfCube & cubeCoord){
                const bool unflushed = modifiedCacheQueue[layerId][mag].find(cubeCoord) != std::end(modifiedCacheQueue[layerId][mag]);
                const bool flushed = snappyCache[layerId][mag].find(cubeCoord) != std::end(snappyCache[layerId][mag]);
                return !unflushed && !flushed;//only keep cubes which are neither in snappy cache nor in modified queue
            });
            modifiedCacheQueue[layerId][mag].clear();
            snappyCache[layerId][mag].clear();
        }
    }
    state->viewer->loader_notify();//a bit of a detour…
}

void Loader::Worker::flushIntoSnappyCache() {
    QMutexLocker locker(&snappyFlushConditionMutex);
    for (std::size_t layerId{0}; layerId < datasets.size(); ++layerId) {
        for (std::size_t mag = 0; mag < modifiedCacheQueue[layerId].size(); ++mag) {
            for (const auto & cubeCoord : modifiedCacheQueue[layerId][mag]) {
                state->protectCube2Pointer.lock();
                auto cube = cubeQuery(state->cube2Pointer, layerId, mag, {cubeCoord.x, cubeCoord.y, cubeCoord.z});
                state->protectCube2Pointer.unlock();
                if (cube != nullptr) {
                    snappyCacheBackupRaw(layerId, cubeCoord, cube);
                }
            }
            //clear work queue
            modifiedCacheQueue[layerId][mag].clear();
        }
    }

    snappyFlushCondition.wakeAll();
}

void Loader::Worker::moveToThread(QThread *targetThread) {
    qnam.moveToThread(targetThread);
    QObject::moveToThread(targetThread);
}

/* Block downloads over HTTP/2.
 *
 * Over HTTP/2 all blocks from a server share one connection instead of Qt's six, so no download
 * waits for a free connection, and a cancelled one costs a stream reset rather than a closed
 * connection and a new TLS handshake. Only over https, where the server picks the protocol: one
 * without HTTP/2 answers in HTTP/1.1 as before, and is then treated as such (http1Hosts).
 *
 * Resets are what make it fragile, for two reasons:
 * - Qt 6 remembers only the last 100 streams it reset (QHttp2Connection, 6.12). A frame the
 *   server had already sent on an older one counts as the server misbehaving: Qt closes the
 *   connection ("DATA on invalid stream"), and every download on it fails.
 * - Google's servers answer a client that resets streams by the hundred, as in the "rapid reset"
 *   attack, with GOAWAY ENHANCE_YOUR_CALM.
 * A move that leaves most of the supercube behind cancels up to 250 downloads at once. With all
 * of them asked for at the start, as over HTTP/1.1, a few jumps and fast pans on heart_6 reset
 * ~3,000 streams in 90 s; ~1,100 blocks failed, and a pan was left with blocks missing for good.
 *
 * So over HTTP/2:
 * - At most MAX_ON_THE_WIRE blocks are asked for at a time. The rest wait in queuedGets, in the
 *   order the move wants them, and dropping one from there costs nothing.
 * - A download already asked for is cancelled with a reset only while fewer than RESET_BUDGET
 *   were made in the last RESET_WINDOW_MS. Past that it is left to finish, and the disk cache
 *   keeps it; until it does it counts as on the wire, so it cannot crowd out what the move wants.
 * - A block whose download the connection failed under is asked for again, first in line and
 *   over HTTP/1.1, up to MAX_RETRIES times: after an error GOAWAY, Qt fails requests on the old
 *   connection for a while. FALLBACK_AFTER such failures on HTTP/2, at least 2 s apart, put the
 *   rest of the session back on HTTP/1.1.
 * Prefetches stay on HTTP/1.1: up to MAX_IN_FLIGHT of them, all cancelled at every move. So do
 * WebKnossos and Brainmaps, which were not tested over HTTP/2. */
namespace {
constexpr std::size_t MAX_ON_THE_WIRE = 32;
constexpr std::size_t RESET_BUDGET = 40;
constexpr qint64 RESET_WINDOW_MS = 2000;
constexpr int TRANSFER_TIMEOUT_MS = 15000;// no data for this long: the connection is taken for stuck
constexpr int MAX_RETRIES = 2;
constexpr int FALLBACK_AFTER = 3;
const char * const QUEUED_GET = "knossosQueuedGet";// set on a reply startQueuedGets() asked for
const char * const CANCELLED = "knossosCancelled";// set before cancelDownload() aborts one
}

bool Loader::Worker::queueable(const Dataset & dataset) const {
    return http2 && dataset.url.scheme() == "https" && http1Hosts.count(dataset.url.host()) == 0
            && dataset.api != Dataset::API::WebKnossos && dataset.api != Dataset::API::GoogleBrainmaps;
}

void Loader::Worker::enqueueGet(QueuedGet get, const bool first) {
    if (first) {
        queuedGets.push_front(std::move(get));
    } else {
        queuedGets.push_back(std::move(get));
    }
    scheduleQueuedGets();
}

void Loader::Worker::scheduleQueuedGets() {
    // after the caller returns: a move queues all of its blocks before the first is asked for
    if (!startScheduled && !queuedGets.empty() && onTheWire < MAX_ON_THE_WIRE) {
        startScheduled = true;
        QTimer::singleShot(0, this, [this](){ startQueuedGets(); });
    }
}

void Loader::Worker::startQueuedGets() {
    startScheduled = false;
    while (onTheWire < MAX_ON_THE_WIRE && !queuedGets.empty()) {
        auto get = std::move(queuedGets.front());
        queuedGets.pop_front();
        auto request = get.request;
        const bool overHttp2 = http2 && !get.http1;
        request.setAttribute(QNetworkRequest::Http2AllowedAttribute, overHttp2);
        request.setTransferTimeout(TRANSFER_TIMEOUT_MS);
        auto * reply = qnam.get(request);
        reply->setProperty(QUEUED_GET, true);
        ++onTheWire;
        slotDownload[get.layerId][get.cube] = reply;
        QObject::connect(reply, &QNetworkReply::finished, this, [this, reply, overHttp2, get = std::move(get)]() mutable {
            --onTheWire;
            scheduleQueuedGets();
            const auto status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute);
            if (overHttp2 && status.isValid() && !reply->attribute(QNetworkRequest::Http2WasUsedAttribute).toBool()) {
                http1Hosts.insert(reply->url().host());
            }
            const auto error = reply->error();
            /* The connection failed under it; a server refusing the block answers with an error
             * status instead. A GOAWAY fails the streams it cuts off with its own error code:
             * Google's ENHANCE_YOUR_CALM is UnknownServerError. A timeout is OperationCanceledError
             * before Qt 6.12; a cancel of KNOSSOS's own is marked. */
            const bool connectionFailed = !reply->property(CANCELLED).toBool() && !(status.isValid() && status.toInt() >= 400)
                    && (error == QNetworkReply::ProtocolFailure || error == QNetworkReply::ProtocolUnknownError
                        || error == QNetworkReply::RemoteHostClosedError || error == QNetworkReply::TimeoutError
                        || error == QNetworkReply::OperationCanceledError || error == QNetworkReply::UnknownServerError
                        || error == QNetworkReply::InternalServerError || error == QNetworkReply::UnknownNetworkError);
            if (connectionFailed) {
                if (overHttp2) {
                    noteConnectionFailure(reply->errorString());
                }
                if (get.retries < MAX_RETRIES) {
                    slotDownload[get.layerId].erase(get.cube);
                    reply->deleteLater();
                    ++get.retries;
                    get.http1 = true;// an HTTP/2 connection that failed may take a while to go
                    enqueueGet(std::move(get), true);
                    return;
                }
            }
            get.process(*reply, false);
        });
    }
}

bool Loader::Worker::mayReset() {
    if (!resetClock.isValid()) {
        resetClock.start();
    }
    const auto now = resetClock.elapsed();
    while (!recentResets.empty() && now - recentResets.front() >= RESET_WINDOW_MS) {
        recentResets.pop_front();
    }
    if (recentResets.size() >= RESET_BUDGET) {
        return false;
    }
    recentResets.push_back(now);
    return true;
}

void Loader::Worker::noteConnectionFailure(const QString & error) {
    if (!resetClock.isValid()) {
        resetClock.start();
    }
    const auto now = resetClock.elapsed();
    if (lastConnectionFailure >= 0 && now - lastConnectionFailure < 2000) {
        return;// the same failure, as the connection's other downloads see it
    }
    lastConnectionFailure = now;
    ++connectionFailures;
    qWarning() << "block downloads: connection failed, asking again:" << error;
    if (http2 && connectionFailures >= FALLBACK_AFTER) {
        http2 = false;
        qWarning() << "block downloads: back on HTTP/1.1 for this session, after" << connectionFailures << "connection failures";
    }
}

template<typename Func>
void Loader::Worker::dropQueuedGets(const std::size_t layerId, Func keep) {
    queuedGets.erase(std::remove_if(std::begin(queuedGets), std::end(queuedGets), [layerId, &keep](const QueuedGet & get){
        return get.layerId == layerId && !keep(get.cube);
    }), std::end(queuedGets));
}

void Loader::Worker::cancelDownload(const std::size_t layerId, const CoordOfCube & cube) {
    dropQueuedGets(layerId, [&cube](const CoordOfCube & other){ return other != cube; });
    auto & downloads = slotDownload[layerId];
    const auto it = downloads.find(cube);
    if (it == std::end(downloads)) {
        return;
    }
    auto * reply = it->second;
    reply->setProperty(CANCELLED, true);
    const bool streamReset = reply->property(QUEUED_GET).toBool() && !reply->isFinished()
            && reply->request().attribute(QNetworkRequest::Http2AllowedAttribute).toBool()
            && (!reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).isValid() || reply->attribute(QNetworkRequest::Http2WasUsedAttribute).toBool());
    if (quitting || !streamReset || mayReset()) {
        reply->abort();// its finished handler takes it out of downloads
        return;
    }
    // left to finish, see startQueuedGets(): on the wire until it does
    downloads.erase(it);
    QObject::disconnect(reply, nullptr, this, nullptr);
    QObject::connect(reply, &QNetworkReply::finished, this, [this, reply](){
        --onTheWire;
        scheduleQueuedGets();
        reply->deleteLater();
    });
    broadcastProgress();
}

void Loader::Worker::abortDownloadsFinishDecompression() {
    for (std::size_t layerId{0}; layerId < datasets.size(); ++layerId) {
        abortDownloadsFinishDecompression(layerId, [](const CoordOfCube &){return false;});
    }
}

decltype(Loader::Worker::slotDecompression)::value_type::iterator Loader::Worker::finalizeDecompression(QFutureWatcher<DecompressionResult> & watcher, SlotPool & pool, decltype(slotDecompression)::value_type & decompressions, const CoordOfCube & cubeCoord) {
    auto [success, currentSlot, io] = watcher.result();
    if (!success) {//decompression unsuccessful
        pool.give(currentSlot);
    }
    io->deleteLater();
    auto it = decompressions.erase(decompressions.find(cubeCoord));
    broadcastProgress();
    return it;
}

template<typename Func>
void Loader::Worker::abortDownloadsFinishDecompression(std::size_t layerId, Func keep) {
    for (auto & elem : slotOpen[layerId]) {
        elem.second->blockSignals(true);
        elem.second->cancel();
    }
    for (auto & elem : slotOpen[layerId]) {
        solitaryConfinement.emplace_back(std::move(elem.second));
    }
    solitaryConfinement.erase(std::remove_if(std::begin(solitaryConfinement), std::end(solitaryConfinement),
        [](const auto & val){ return val->isFinished(); }), std::end(solitaryConfinement));
    slotOpen[layerId].clear();
    broadcastProgress();
    dropQueuedGets(layerId, keep);// first, so a cancelled download cannot start a queued one that goes next
    std::vector<CoordOfCube> abortQueue;
    for (auto && elem : slotDownload[layerId]) {
        if (!keep(elem.first)) {
            abortQueue.emplace_back(elem.first);
        }
    }
    for (auto && elem : abortQueue) {
        cancelDownload(layerId, elem);
    }
    for (auto it = std::begin(slotDecompression[layerId]); it != std::end(slotDecompression[layerId]);) {
        if (!keep(it->first)) {
            it->second->waitForFinished();
            it = finalizeDecompression(*it->second, slotPool[layerId], slotDecompression[layerId], it->first);
        } else {
            ++it;
        }
    }
}

Loader::DecompressionResult decompressCube(void * currentSlot, QIODevice & reply, const std::size_t layerId, const Dataset dataset, decltype(state->cube2Pointer)::value_type::value_type & cubeHash, const CoordOfCube cubeCoord) {
    if (!reply.isOpen()) {// sanity check, finished replies with no error should be ready for reading (https://bugreports.qt.io/browse/QTBUG-45944)
        qCritical() << layerId << cubeCoord << static_cast<int>(dataset.type) << "decompression failed → no fill";
        return {false, currentSlot, &reply};
    }
    QThread::currentThread()->setPriority(QThread::IdlePriority);
    bool success = false;

    auto data = reply.read(reply.bytesAvailable());//readAll can be very slow – https://bugreports.qt.io/browse/QTBUG-45926
    const auto cubeVxCount = dataset.cubeShape.prod();
    const std::size_t availableSize = data.size();
    if (dataset.type == Dataset::CubeType::RAW_UNCOMPRESSED) {
        const std::size_t expectedSize = cubeVxCount;
        if (availableSize == expectedSize) {
            std::copy(std::begin(data), std::end(data), reinterpret_cast<std::uint8_t *>(currentSlot));
            success = true;
        }
    } else if (dataset.type == Dataset::CubeType::RAW_JPG || dataset.type == Dataset::CubeType::RAW_J2K || dataset.type == Dataset::CubeType::RAW_JP2_6 || dataset.type == Dataset::CubeType::RAW_PNG) {
        const auto image = QImage::fromData(data).convertToFormat(QImage::Format_Grayscale8);
        const qint64 expectedSize = cubeVxCount;
        if (image.sizeInBytes() == expectedSize) {
            std::copy(image.bits(), image.bits() + image.sizeInBytes(), reinterpret_cast<std::uint8_t *>(currentSlot));
            success = true;
        }
    } else if (dataset.type == Dataset::CubeType::SEGMENTATION_UNCOMPRESSED_16) {
        const std::size_t expectedSize = cubeVxCount * sizeof(std::uint16_t);
        if (availableSize == expectedSize) {
            segcode::encodeIds(reinterpret_cast<const std::uint16_t *>(data.constData()), static_cast<SegCode *>(currentSlot), cubeVxCount);
            success = true;
        }
    } else if (dataset.type == Dataset::CubeType::SEGMENTATION_UNCOMPRESSED_64) {
        /* This copied the cube byte by byte into 64-bit voxels, i.e. each byte into a voxel
         * of its own: eight times the slot's size, written past its end. */
        const std::size_t expectedSize = cubeVxCount * OBJID_BYTES;
        if (availableSize == expectedSize) {
            segcode::encodeIds(reinterpret_cast<const std::uint64_t *>(data.constData()), static_cast<SegCode *>(currentSlot), cubeVxCount);
            success = true;
        }
    } else if (dataset.type == Dataset::CubeType::SEGMENTATION_SZ_ZIP) {
        QBuffer buffer(&data);
        QuaZip archive(&buffer);//QuaZip needs a random access QIODevice
        if (archive.open(QuaZip::mdUnzip)) {
            archive.goToFirstFile();
            QuaZipFile file(&archive);
            if (file.open(QIODevice::ReadOnly)) {
                const auto data = file.readAll();
                // only a cube of exactly this many ids; anything else is refused
                success = segcode::uncompressIds(data.constData(), static_cast<std::size_t>(data.size()), static_cast<SegCode *>(currentSlot), cubeVxCount);
            }
            archive.close();
        }
    } else if (dataset.type == Dataset::CubeType::SEGMENTATION_PRECOMPUTED) {
        // one precomputed chunk, found inside its shard where the volume is sharded; see
        // precomputed::chunkIntoCube(), which the object inventory's sweep shares
        const auto & volume = dataset.precomputed;
        if (volume && dataset.magIndex < volume->scales.size()) {
            const std::uint64_t grid[3]{static_cast<std::uint64_t>(cubeCoord.x),
                                        static_cast<std::uint64_t>(cubeCoord.y),
                                        static_cast<std::uint64_t>(cubeCoord.z)};
            const std::int32_t cubeShape[3]{dataset.cubeShape.x, dataset.cubeShape.y, dataset.cubeShape.z};
            const auto outcome = precomputed::chunkIntoCube(volume->scales[dataset.magIndex], volume->numChannels, grid,
                                                            reinterpret_cast<const std::uint8_t *>(data.constData()),
                                                            static_cast<std::size_t>(data.size()), cubeShape,
                                                            static_cast<SegCode *>(currentSlot),
                                                            [](const std::uint64_t * ids, const std::size_t n, SegCode * out){
                segcode::encodeIds(ids, out, n);
            });
            success = outcome != precomputed::ChunkOutcome::Corrupt;// an absent chunk is background
            if (!success) {
                qDebug() << layerId << cubeCoord << "precomputed chunk did not decode";
            }
        }
    } else {
        qDebug() << "unsupported format";
    }

    if (success) {
        state->protectCube2Pointer.lock();
        cubeHash[cubeCoord] = currentSlot;
        state->protectCube2Pointer.unlock();
        state->viewer->reslice_notify_all(layerId, cubeCoord);
    }

    return {success, currentSlot, &reply};
}

void Loader::Worker::unloadCube(const std::size_t layerId, const CoordOfCube & cubeCoord, void * slot) {
    if (datasets[layerId].isOverlay()) {// TODO is it the snappy layer?
        if (modifiedCacheQueue[layerId][loaderMagnification].find(cubeCoord) != std::end(modifiedCacheQueue[layerId][loaderMagnification])) {
            snappyCacheBackupRaw(layerId, cubeCoord, slot);
            //remove from work queue
            modifiedCacheQueue[layerId][loaderMagnification].erase(cubeCoord);
        }
    }
    state->viewer->reslice_notify_all(layerId, cubeCoord);
}

void Loader::Worker::cleanup(const Coordinate center, const Loader::CubeFilter & only) {
    for (std::size_t layerId{0}; layerId < datasets.size(); ++layerId) {
        if (only) {
            /* Only the blocks asked for are wanted: whatever else is in flight would take
             * the slots makeRoom() frees for them. What is resident stays (see CubeFilter). */
            abortDownloadsFinishDecompression(layerId, [&only](const CoordOfCube & cubeCoord){ return only->count(cubeCoord) != 0; });
            continue;
        }
        abortDownloadsFinishDecompression(layerId, currentlyVisibleWrap(center, datasets[layerId]));
        if (loaderMagnification >= state->cube2Pointer[layerId].size()) {
            continue;
        }
        QMutexLocker locker(&state->protectCube2Pointer);
        unloadCubes(state->cube2Pointer[layerId][loaderMagnification], slotPool[layerId], insideCurrentSupercubeWrap(center, datasets[layerId])
                    , [this, layerId](const CoordOfCube & cubeCoord, void * remSlotPtr){
            unloadCube(layerId, cubeCoord, remSlotPtr);
        });
    }
}

void Loader::Worker::makeRoom(const std::vector<std::pair<std::size_t, CoordOfCube>> & wanted, const CubeFilter & only, const Coordinate & center) {
    for (std::size_t layerId{0}; layerId < datasets.size() && layerId < slotPool.size(); ++layerId) {
        if (!datasets[layerId].loadingEnabled || loaderMagnification >= state->cube2Pointer[layerId].size()) {
            continue;// a layer that is not loading needs no room
        }
        const auto needed = static_cast<std::size_t>(std::count_if(std::begin(wanted), std::end(wanted), [layerId](const auto & w){ return w.first == layerId; }));
        auto & pool = slotPool[layerId];
        if (needed <= pool.room()) {
            continue;
        }
        QMutexLocker locker(&state->protectCube2Pointer);
        auto & cubes = state->cube2Pointer[layerId][loaderMagnification];
        const auto atHome = insideCurrentSupercubeWrap(homeCenter, datasets[layerId]);
        const auto c = datasets[layerId].global2cube(center);
        // away from home first, then furthest from this move's centre
        std::vector<std::tuple<bool, std::int64_t, CoordOfCube>> order;
        for (const auto & elem : cubes) {
            const CoordOfCube cubeCoord(elem.first.x, elem.first.y, elem.first.z);
            if (only->count(cubeCoord) != 0) {
                continue;
            }
            const std::int64_t dx = cubeCoord.x - c.x, dy = cubeCoord.y - c.y, dz = cubeCoord.z - c.z;
            order.emplace_back(atHome(cubeCoord), -(dx * dx + dy * dy + dz * dz), cubeCoord);
        }
        std::sort(std::begin(order), std::end(order), [](const auto & a, const auto & b){
            return std::tie(std::get<0>(a), std::get<1>(a)) < std::tie(std::get<0>(b), std::get<1>(b));
        });
        for (std::size_t i = 0; i < order.size() && needed > pool.room(); ++i) {
            const auto & cubeCoord = std::get<2>(order[i]);
            const auto it = cubes.find(cubeCoord);
            unloadCube(layerId, cubeCoord, it->second);
            pool.give(it->second);
            cubes.erase(it);
        }
    }
}

void Loader::Controller::startLoading(const Coordinate & center, const UserMoveType userMoveType, const floatCoordinate & direction, CubeFilter only) {
    if (worker && !Dataset::datasets.empty()) {
        worker->isFinished = false;
        workerThread.start();
        const auto nr = ++loadingNr;
        lastMoveNr = nr;
        emit loadSignal(nr, center, userMoveType, direction, Dataset::datasets, state->M, only);
    }
}

void Loader::Worker::broadcastProgress(bool startup) {
    std::size_t count{0};
    for (const auto & tup : boost::combine(slotOpen, slotDownload, slotDecompression)) {
        count += tup.get<0>().size() + tup.get<1>().size() + tup.get<2>().size();
    }
    count += queuedGets.size();
    isFinished = count == 0;
    emit progress(startup, count);
    if (isFinished && !prefetchCentres.empty()) {
        // after the caller returns: this is also reached at the start of a move, before it queues anything
        QTimer::singleShot(0, this, [this](){
            if (isFinished) {
                startPrefetches();
            }
        });
    }
}

Loader::PayloadSource Loader::PayloadSource::of(const Dataset & layer) {
    return {layer.url.adjusted(QUrl::RemoveQuery), layer.type, layer.cubeShape, Dataset::freshness};
}

bool Loader::PayloadSource::fetches(const Dataset & layer) const {
    return url == layer.url.adjusted(QUrl::RemoveQuery) && type == layer.type && cubeShape == layer.cubeShape;
}

namespace {
/* QIODevice::readAll() leaves the array at its grown capacity, up to twice its size — an
 * 83,611-byte block held 131,047 bytes — and the budget counts only the size. */
void trim(QByteArray & bytes) {
    if (bytes.capacity() > bytes.size()) {
        bytes.squeeze();
    }
}
}

const QByteArray * Loader::Worker::payloadFind(const std::size_t layerId, const CoordOfCube & cube) {
    if (payloadFreshness != Dataset::freshness) {
        // Reload Dataset From Server asked for every block to be fetched again; nothing
        // held from before it counts
        for (std::size_t i = 0; i < datasets.size(); ++i) {
            payloadClear(i);
        }
        prefetchFailed.clear();// the server may hold them now
        prefetchDone.clear();
        payloadFreshness = Dataset::freshness;
    }
    const auto it = payloadIndex.find({layerId, loaderMagnification, cube});
    if (it == std::end(payloadIndex)) {
        return nullptr;
    }
    payloadLru.splice(std::begin(payloadLru), payloadLru, it->second);
    return &it->second->second;
}

std::atomic<std::size_t> Loader::Worker::payloadBudget{std::size_t{1024} * 1024 * 1024};

void Loader::Worker::payloadStore(const std::size_t layerId, const std::size_t mag, const CoordOfCube & cube, QByteArray bytes) {
    const auto budget = payloadBudget.load();
    if (payloadFreshness != Dataset::freshness || static_cast<std::size_t>(bytes.size()) > budget / 16) {
        return;// fetched under another freshness generation, or too big to be worth holding
    }
    trim(bytes);
    const PayloadKey key{layerId, mag, cube};
    const auto existing = payloadIndex.find(key);
    if (existing != std::end(payloadIndex)) {
        payloadBytes -= existing->second->second.size();
        payloadLru.erase(existing->second);
        payloadIndex.erase(existing);
    }
    payloadBytes += bytes.size();
    payloadLru.emplace_front(key, std::move(bytes));
    payloadIndex.emplace(key, std::begin(payloadLru));
    while (payloadBytes > budget && !payloadLru.empty()) {
        payloadBytes -= payloadLru.back().second.size();
        payloadIndex.erase(payloadLru.back().first);
        payloadLru.pop_back();
    }
    payloadMeanBytes = payloadLru.empty() ? 0 : payloadBytes / payloadLru.size();
}

void Loader::Worker::payloadOffer(const PayloadSource & source, const std::size_t layerId, const std::size_t mag, const CoordOfCube & cube, QByteArray bytes) {
    const auto budget = payloadBudget.load();
    const auto size = static_cast<std::size_t>(bytes.size());
    if (payloadFreshness != Dataset::freshness || source.freshness != Dataset::freshness || layerId >= datasets.size()
            || !source.fetches(datasets[layerId]) || size > budget / 16 || payloadBytes + size > budget) {
        return;
    }
    trim(bytes);
    const PayloadKey key{layerId, mag, cube};
    if (payloadIndex.count(key) != 0) {
        return;// the loader's own, which stays where it is in the order
    }
    payloadBytes += size;
    payloadLru.emplace_back(key, std::move(bytes));
    payloadIndex.emplace(key, std::prev(std::end(payloadLru)));
    payloadMeanBytes = payloadBytes / payloadLru.size();
}

void Loader::Worker::payloadClear(const std::size_t layerId) {
    for (auto it = std::begin(payloadLru); it != std::end(payloadLru);) {
        if (it->first.layerId == layerId) {
            payloadBytes -= it->second.size();
            payloadIndex.erase(it->first);
            it = payloadLru.erase(it);
        } else {
            ++it;
        }
    }
}

auto Loader::Worker::dropPrefetch(decltype(prefetches)::iterator it) -> decltype(prefetches)::iterator {
    const auto key = it->first;
    auto * reply = it->second;
    it = prefetches.erase(it);
    reply->disconnect(this);
    if (reply->isFinished() && reply->error() == QNetworkReply::NoError) {
        payloadStore(key.layerId, key.mag, key.cube, reply->read(reply->bytesAvailable()));// arrived, not yet handled
        prefetchDone.insert(key);
        ++fromPrefetch;
        fromDiskCache += reply->attribute(QNetworkRequest::SourceIsFromCacheAttribute).toBool();
    } else if (reply->isFinished() && reply->error() != QNetworkReply::OperationCanceledError) {
        prefetchFailed.insert(key);
    } else {
        reply->abort();// cancelled before it arrived: asked for again on the next pass
    }
    reply->deleteLater();
    return it;
}

void Loader::Worker::abortPrefetches(const std::size_t layerId) {
    for (auto it = std::begin(prefetches); it != std::end(prefetches);) {
        it = it->first.layerId == layerId ? dropPrefetch(it) : std::next(it);
    }
}

void Loader::Worker::abortPrefetches() {
    for (auto it = std::begin(prefetches); it != std::end(prefetches);) {
        it = dropPrefetch(it);
    }
}

QNetworkReply * Loader::Worker::takePrefetch(const std::size_t layerId, const CoordOfCube & cube) {
    const auto it = prefetches.find({layerId, loaderMagnification, cube});
    if (it == std::end(prefetches) || it->second->isFinished()) {
        return nullptr;// a finished one is about to land in the payload cache by itself
    }
    auto * reply = it->second;
    prefetches.erase(it);
    reply->disconnect(this);// the move's own handler takes over
    return reply;
}

/* Fetches ahead of the user, for walks whose next stop is known — the inventory's list.
 *
 * Only the server payloads are fetched and only into the payload cache, which is bounded
 * by its budget, so prefetching cannot grow memory past what the user set. The blocks are
 * the same window a move to each centre makes resident (DcoiFromPos), at the magnification
 * loaded now. Anything resident, held, being loaded or edited is skipped; so are hidden
 * layers, and layers read from disk or through a POST API, whose requests do not fit this
 * path. */
void Loader::Worker::prefetch(const std::vector<Coordinate> centres) {
    prefetchCentres = centres;
    prefetchDone.clear();
    startPrefetches();
}

/* Only while the loader has nothing of its own to fetch. Qt serves Normal- and Low-priority
 * requests from one first-come queue over six connections per host, so a prefetch queued
 * ahead of a move would hold up the blocks the user is looking at; a move therefore cancels
 * every prefetch it does not take over, and they resume from broadcastProgress() once the
 * move's downloads are done. What is no longer wanted at all is dropped straight away, so
 * skipping quickly through the list never leaves stale requests queued.
 *
 * Each block is asked for at most once per call of prefetch(): one that arrived is in
 * prefetchDone, one the server refused in prefetchFailed. A pass that finds nothing left to
 * ask for and nothing on the way forgets the centres, so later moves start nothing. This
 * used to go on for the rest of the session, without the boundary check: on a 192³ crop
 * every move after walking the list sent 128 requests for blocks outside it, all 404s. */
void Loader::Worker::startPrefetches() {
    if (datasets.empty()) {
        return;
    }
    if (payloadFreshness != Dataset::freshness) {
        static_cast<void>(payloadFind(0, {}));// drops everything from before a Reload From Server
    }
    std::unordered_set<PayloadKey, PayloadKeyHash> wanted;
    const auto halfFOV = datasets[0].cube2global({1, 1, 1}) * (state->M - 1) / 2;
    for (const auto & centre : prefetchCentres) {
        const auto lo = datasets[0].global2cube(centre - halfFOV);
        const auto hi = datasets[0].global2cube(centre + halfFOV);
        for (int x = lo.x; x <= hi.x; ++x) {
            for (int y = lo.y; y <= hi.y; ++y) {
                for (int z = lo.z; z <= hi.z; ++z) {
                    for (std::size_t layerId = 0; layerId < datasets.size(); ++layerId) {
                        // a hidden layer is not loaded, so not fetched ahead either
                        if (datasets[layerId].loadingEnabled && !outsideDataset(datasets[layerId], {x, y, z})) {
                            wanted.insert({layerId, loaderMagnification, {x, y, z}});
                        }
                    }
                }
            }
        }
    }
    // what an earlier prefetch was fetching and is no longer on the way is dropped
    for (auto it = std::begin(prefetches); it != std::end(prefetches);) {
        it = wanted.count(it->first) == 0 ? dropPrefetch(it) : std::next(it);
    }
    if (!isFinished) {
        return;// the move under way first; broadcastProgress() comes back here
    }
    constexpr std::size_t MAX_IN_FLIGHT = 128;
    std::size_t started{0};
    for (const auto & key : wanted) {
        if (prefetches.size() >= MAX_IN_FLIGHT) {
            break;
        }
        const auto & dataset = datasets[key.layerId];
        if (dataset.url.scheme() == "file" || dataset.type == Dataset::CubeType::SNAPPY
                || dataset.api == Dataset::API::WebKnossos || dataset.api == Dataset::API::GoogleBrainmaps
                || prefetches.count(key) != 0 || payloadIndex.count(key) != 0
                || prefetchDone.count(key) != 0 || prefetchFailed.count(key) != 0
                || (key.layerId < slotDownload.size() && slotDownload[key.layerId].count(key.cube) != 0)) {
            continue;
        }
        if (dataset.api == Dataset::API::NeuroglancerPrecomputed) {
            bool known = false;
            static_cast<void>(dataset.precomputedRequest(key.cube, known));
            if (!known) {
                continue;// not stored: there is nothing to fetch
            }
        }
        {
            QMutexLocker locker(&state->protectCube2Pointer);
            if (cubeQuery(state->cube2Pointer, key.layerId, key.mag, key.cube) != nullptr) {
                continue;
            }
        }
        {
            QMutexLocker locker(&snappyCacheMutex);
            if (key.layerId < snappyCache.size() && key.mag < snappyCache[key.layerId].size() && snappyCache[key.layerId][key.mag].count(key.cube) != 0) {
                continue;// edited here: the server's copy is not what would be shown
            }
        }
        auto request = dataset.apiSwitch(key.cube);
        request.setPriority(QNetworkRequest::LowPriority);
        request.setAttribute(QNetworkRequest::Http2AllowedAttribute, false);// up to MAX_IN_FLIGHT, each cancelled freely: see startQueuedGets()
        auto * reply = qnam.get(request);
        prefetches.emplace(key, reply);
        ++started;
        QObject::connect(reply, &QNetworkReply::finished, this, [this, key, reply](){
            prefetches.erase(key);
            if (reply->error() == QNetworkReply::NoError) {
                payloadStore(key.layerId, key.mag, key.cube, reply->read(reply->bytesAvailable()));
                prefetchDone.insert(key);
                ++fromPrefetch;
                fromDiskCache += reply->attribute(QNetworkRequest::SourceIsFromCacheAttribute).toBool();
            } else if (reply->error() != QNetworkReply::OperationCanceledError) {
                prefetchFailed.insert(key);// a 404, say: asking again would only get another
            }
            reply->deleteLater();
            if (prefetches.empty()) {
                // the next batch past MAX_IN_FLIGHT, or the pass that finds nothing left and stops
                QTimer::singleShot(0, this, [this](){
                    if (isFinished && !prefetchCentres.empty()) {
                        startPrefetches();
                    }
                });
            }
        });
    }
    if (started == 0 && prefetches.empty()) {
        prefetchCentres.clear();// all of it is held, refused or not fetchable: nothing more to do for these
        prefetchDone.clear();
    }
}

void Loader::Controller::prefetch(const std::vector<Coordinate> & centres) {
    if (worker) {
        auto * w = worker.get();
        QMetaObject::invokeMethod(w, [w, centres](){ w->prefetch(centres); }, Qt::QueuedConnection);
    }
}

void Loader::Controller::offerPayload(const PayloadSource & source, const std::size_t layerId, const std::size_t magIndex, const CoordOfCube & cube, const QByteArray & bytes) {
    if (worker) {
        auto * w = worker.get();
        QMetaObject::invokeMethod(w, [w, source, layerId, magIndex, cube, bytes](){ w->payloadOffer(source, layerId, magIndex, cube, bytes); }, Qt::QueuedConnection);
    }
}

std::size_t Loader::Controller::payloadCapacityBlocks() const {
    constexpr std::size_t TYPICAL = 150 * 1024;// until something has been held to measure
    const auto mean = worker ? worker->payloadMeanBytes.load() : 0;
    return Loader::Worker::payloadBudget.load() / std::max<std::size_t>(1024, mean != 0 ? mean : TYPICAL);
}

void Loader::Worker::downloadAndLoadCubes(const unsigned int loadingNr, const Coordinate center, const UserMoveType userMoveType, const floatCoordinate & direction, Dataset::list_t changedDatasets, const size_t cacheSize, const Loader::CubeFilter only) {
    // on the way out, whichever way that is: everything this move wants is queued by then
    const auto handled = qScopeGuard([this, loadingNr](){ handledNr = loadingNr; });
    cleanup(center, only);
    // a layer that now points somewhere else must not be served the old one's payloads;
    // layers are compared by what they fetch, since their index can be reused
    for (std::size_t layerId{0}; layerId < datasets.size(); ++layerId) {
        if (layerId >= changedDatasets.size() || !PayloadSource::of(datasets[layerId]).fetches(changedDatasets[layerId])) {
            payloadClear(layerId);
            abortPrefetches(layerId);
            for (auto * keys : {&prefetchFailed, &prefetchDone}) {
                for (auto it = std::begin(*keys); it != std::end(*keys);) {
                    it = it->layerId == layerId ? keys->erase(it) : std::next(it);
                }
            }
        }
    }
    // slotPool[] holds the memory each layer's cubes are loaded into; see SlotPool.
    if (changedDatasets.size() != datasets.size()) {
        queuedGets.clear();// they refer to the slots by layer; what is still wanted is queued again below
        if (changedDatasets.size() < datasets.size()) {
            unloadCurrentMagnification();
        }
        slotOpen.resize(changedDatasets.size());
        slotDownload.resize(changedDatasets.size());
        slotDecompression.resize(changedDatasets.size());
        slotPool.resize(changedDatasets.size());
        {
            QMutexLocker locker(&state->protectCube2Pointer);
            state->cube2Pointer.resize(changedDatasets.size());
        }
        {
            QMutexLocker lock{&snappyCacheMutex};
            modifiedCacheQueue.resize(changedDatasets.size());
            snappyCache.resize(changedDatasets.size());
        }
    }
    for (std::size_t layerId{0}; layerId < changedDatasets.size(); ++layerId) {
        const auto magCount = static_cast<std::size_t>(std::log2(changedDatasets[layerId].highestAvailableMag) + 1);
        {
            QMutexLocker locker(&state->protectCube2Pointer);
            state->cube2Pointer[layerId].resize(magCount);
        }
        {
            QMutexLocker lock{&snappyCacheMutex};
            modifiedCacheQueue[layerId].resize(magCount);
            snappyCache[layerId].resize(magCount);
        }
        if (layerId < datasets.size()) {
            if (datasets[layerId].allocationEnabled && changedDatasets[layerId].allocationEnabled
                    && loaderCacheSize == cacheSize
                    && datasets[layerId].type == changedDatasets[layerId].type
                    && datasets[layerId].cubeShape == changedDatasets[layerId].cubeShape) {
                continue;// loader-relevant layer properties didn’t change
            }
            unloadCurrentMagnification(layerId);
            slotPool[layerId].configure(0, 0);
        }
        if (!changedDatasets[layerId].allocationEnabled) {
            continue;
        }
        // a segmentation voxel holds a 32-bit code for its id, see segmentation/segcode.h
        const auto overlayFactor = changedDatasets[layerId].isOverlay() ? sizeof(SegCode) : 1;

        const auto cubeBytes = changedDatasets[layerId].cubeShape.prod() * overlayFactor;
        const auto cubeSetElements = static_cast<std::size_t>(std::pow(state->M, 3));
        qDebug() << layerId << "up to" << cubeSetElements * cubeBytes / 1024. / 1024. << "MiB for cubes, allocated as they load.";
        slotPool[layerId].configure(cubeBytes, cubeSetElements);
    }
    datasets = changedDatasets;
    loaderCacheSize = cacheSize;

    if (loaderMagnification != datasets[0].magIndex) {
        unloadCurrentMagnification();
        loaderMagnification = datasets[0].magIndex;
    }
    const auto Dcoi = DcoiFromPos(center, userMoveType, direction);//datacubes of interest prioritized around the current position
    //split dcoi into slice planes and rest
    std::vector<std::pair<std::size_t, CoordOfCube>> allCubes;
    for (auto && todo : Dcoi) {
        if (only && only->count(todo) == 0) {
            continue;// the caller said which blocks it needs; the rest of the supercube can wait
        }
        QMutexLocker locker(&state->protectCube2Pointer);
        for (std::size_t layerId{0}; layerId < datasets.size(); ++layerId) {
            // only queue downloads which are necessary
            if (cubeQuery(state->cube2Pointer, layerId, loaderMagnification, todo) == nullptr) {
                allCubes.emplace_back(layerId, todo);
            }
        }
    }
    if (only) {
        makeRoom(allCubes, only, center);
    } else {
        homeCenter = center;
    }

    auto startDownload = [this, center, loadingNr](const std::size_t layerId, const Dataset dataset, const CoordOfCube cubeCoord, decltype(slotDownload)::value_type & downloads
            , decltype(slotDecompression)::value_type & decompressions, SlotPool & pool, decltype(state->cube2Pointer)::value_type::value_type & cubeHash){
        auto & opens = slotOpen[layerId];
        if (outsideDataset(dataset, cubeCoord)) {
            return;
        }
        if (dataset.isOverlay()) {
            QMutexLocker lock{&snappyCacheMutex};
            auto snappyIt = snappyCache[layerId][loaderMagnification].find(cubeCoord);
            if (snappyIt != std::end(snappyCache[layerId][loaderMagnification])) {
                if (pool.available()) {
                    cancelDownload(layerId, cubeCoord);
                    auto decompressionIt = decompressions.find(cubeCoord);
                    if (decompressionIt != std::end(decompressions)) {
                        decompressionIt->second->waitForFinished();
                    }
                    state->protectCube2Pointer.lock();
                    const auto currentSlotIt = cubeHash.find(cubeCoord);
                    auto * currentSlot = currentSlotIt != std::end(cubeHash) ? currentSlotIt->second : pool.take();
                    cubeHash.erase(cubeCoord);
                    state->protectCube2Pointer.unlock();
                    // only a cube of exactly the slot's size; see snappyCacheSupplySnappy()
                    std::size_t length{0};
                    snappy::GetUncompressedLength(snappyIt->second.c_str(), snappyIt->second.size(), &length);
                    const std::size_t cubeBytes = dataset.cubeShape.prod() * OBJID_BYTES;
                    // the cache holds 64-bit ids, the slot their codes
                    const auto success = segcode::uncompressIds(snappyIt->second.c_str(), snappyIt->second.size(), static_cast<SegCode *>(currentSlot), static_cast<std::size_t>(dataset.cubeShape.prod()));
                    if (success) {
                        state->protectCube2Pointer.lock();
                        cubeHash[cubeCoord] = currentSlot;
                        state->protectCube2Pointer.unlock();
                        ++fromEdits;

                        state->viewer->reslice_notify_all(layerId, cubeCoord);
                    } else {
                        pool.give(currentSlot);
                        qCritical() << layerId << cubeCoord << "snappy extract failed" << snappyIt->second.size() << "bytes, for" << length << "of" << cubeBytes;
                    }
                } else {
                    qCritical() << layerId << cubeCoord << "no slots for snappy extract" << cubeHash.size() << pool.freeCount();
                }
                return;
            }
        }
        if (const auto queued = std::find_if(std::begin(queuedGets), std::end(queuedGets), [layerId, &cubeCoord](const QueuedGet & get){
                return get.layerId == layerId && get.cube == cubeCoord; }); queued != std::end(queuedGets)) {
            auto get = std::move(*queued);// still wanted: from now on in this move's order
            queuedGets.erase(queued);
            queuedGets.push_back(std::move(get));
            return;
        }
        state->protectCube2Pointer.lock();
        const bool cubeNotAlreadyLoaded = cubeHash.count(cubeCoord) == 0;
        state->protectCube2Pointer.unlock();
        const bool cubeNotDownloading = downloads.count(cubeCoord) == 0 && opens.count(cubeCoord) == 0;
        const bool cubeNotDecompressing = decompressions.count(cubeCoord) == 0;

        if (cubeNotAlreadyLoaded && cubeNotDownloading && cubeNotDecompressing) {
            if (dataset.type == Dataset::CubeType::SNAPPY) {
                if (pool.available()) {
                    auto * currentSlot = pool.take();
                    const std::size_t cubeBytes = dataset.cubeShape.prod() * (dataset.isOverlay() ? sizeof(SegCode) : 1);
                    std::fill(reinterpret_cast<std::uint8_t *>(currentSlot), reinterpret_cast<std::uint8_t *>(currentSlot) + cubeBytes, 0);// id 0 is code 0
                    state->protectCube2Pointer.lock();
                    cubeHash[cubeCoord] = currentSlot;
                    state->protectCube2Pointer.unlock();
                    state->viewer->reslice_notify_all(layerId, cubeCoord);
                } else {
                    qCritical() << layerId << cubeCoord << "no slots for snappy extract" << cubeHash.size() << pool.freeCount();
                }
                return;
            }

            if (dataset.api == Dataset::API::NeuroglancerPrecomputed) {
                /* Most of a segmentation is empty and those chunks are simply not stored,
                 * so "not in the index" is the ordinary case, not a failure. Filled here
                 * rather than by asking for something that is not there, the same way a
                 * SNAPPY layer is filled above. */
                bool known = false;
                static_cast<void>(dataset.precomputedRequest(cubeCoord, known));
                if (!known) {
                    if (pool.available()) {
                        auto * currentSlot = pool.take();
                        auto * slot = static_cast<SegCode *>(currentSlot);
                        std::fill(slot, slot + dataset.cubeShape.prod(), segcode::encode(Segmentation::singleton().getBackgroundId()));
                        state->protectCube2Pointer.lock();
                        cubeHash[cubeCoord] = currentSlot;
                        state->protectCube2Pointer.unlock();
                        state->viewer->reslice_notify_all(layerId, cubeCoord);
                    } else {
                        qCritical() << layerId << cubeCoord << "no slots for an empty precomputed chunk";
                    }
                    return;
                }
            }
            // the bytes the server sent last time, if they are still held: no network at all
            const auto decompressFrom = [this, layerId, dataset, cubeCoord, &decompressions, &pool, &cubeHash](QIODevice & device){
                auto * currentSlot = pool.take();
                auto * watcher = new QFutureWatcher<DecompressionResult>;
                QObject::connect(watcher, &QFutureWatcher<DecompressionResult>::finished, this, [this, watcher, &pool, &decompressions, cubeCoord](){
                    finalizeDecompression(*watcher, pool, decompressions, cubeCoord);
                });
                decompressions[cubeCoord].reset(watcher);
                watcher->setFuture(QtConcurrent::run(&decompressionPool, std::bind(&decompressCube, currentSlot, std::ref(device), layerId, dataset, std::ref(cubeHash), cubeCoord)));
            };
            if (dataset.url.scheme() != "file" && pool.available()) {
                if (const auto * cached = payloadFind(layerId, cubeCoord)) {
                    auto * buffer = new QBuffer;
                    buffer->setData(*cached);
                    buffer->open(QIODevice::ReadOnly);
                    ++fromPayloadCache;
                    decompressFrom(*buffer);
                    broadcastProgress(true);
                    return;
                }
            }

            auto request = dataset.apiSwitch(cubeCoord);

            QByteArray payload;
            if (cubeCoord == dataset.global2cube(center)) {
                //the first download usually finishes last (which is a bug) so we put it alone in the high priority bucket
                request.setPriority(QNetworkRequest::HighPriority);
            }
            auto processDownload = [this, layerId, dataset, cubeCoord, &downloads, &decompressions, &pool, &cubeHash, decompressFrom](QIODevice & io, bool exists = false){
                if (!pool.available()) {
                    qCritical() << layerId << cubeCoord << static_cast<int>(dataset.type) << "no slots for decompression" << cubeHash.size() << pool.freeCount();
                    io.deleteLater();
                    downloads.erase(cubeCoord);
                    broadcastProgress();
                    return;
                }
                auto * maybeReply = dynamic_cast<QNetworkReply*>(&io);
                if (maybeReply != nullptr && maybeReply->error() == QNetworkReply::NoError) {
                    /* Kept as well as decompressed, so this block is not downloaded again
                     * the next time it is needed (see payloadFind). The decompression reads
                     * a copy in a buffer; the reply itself is done with. */
                    auto bytes = io.read(io.bytesAvailable());//readAll can be very slow – https://bugreports.qt.io/browse/QTBUG-45926
                    auto * buffer = new QBuffer;
                    buffer->setData(bytes);
                    buffer->open(QIODevice::ReadOnly);
                    payloadStore(layerId, loaderMagnification, cubeCoord, std::move(bytes));
                    ++fromNetwork;
                    fromDiskCache += maybeReply->attribute(QNetworkRequest::SourceIsFromCacheAttribute).toBool();
                    downloads.erase(cubeCoord);
                    io.deleteLater();
                    decompressFrom(*buffer);
                } else if (maybeReply == nullptr && exists) {
                    io.setParent(nullptr);// reparent, so it doesn’t get destroyed with qnam
                    decompressFrom(io);
                } else {
                    if ((maybeReply != nullptr && maybeReply->error() == QNetworkReply::ContentNotFoundError) || (maybeReply == nullptr && !exists)) {//404 → fill
                        auto * currentSlot = pool.take();
                        const std::size_t cubeBytes = dataset.cubeShape.prod() * (dataset.isOverlay() ? sizeof(SegCode) : 1);
                        std::fill(reinterpret_cast<std::uint8_t *>(currentSlot), reinterpret_cast<std::uint8_t *>(currentSlot) + cubeBytes, 0);// id 0 is code 0
                        state->protectCube2Pointer.lock();
                        cubeHash[cubeCoord] = currentSlot;
                        state->protectCube2Pointer.unlock();
                        state->viewer->reslice_notify_all(layerId, cubeCoord);
                    } else {
                        if(maybeReply != nullptr && maybeReply->error() != QNetworkReply::OperationCanceledError) {
                            qCritical() << layerId << cubeCoord << static_cast<int>(dataset.type) << maybeReply->request().url() << maybeReply->errorString() << maybeReply->readAll();
                            /* Shown, and asked for again (MainWindow::noteBlockFailure()). Before, this
                             * line was all: the block stayed black, nothing on screen said why, and it
                             * was only asked for again once the view moved. */
                            const auto status = maybeReply->attribute(QNetworkRequest::HttpStatusCodeAttribute);
                            emit blockFailed(status.isValid() && status.toInt() >= 400
                                             ? tr("the server answered %1").arg(status.toInt())
                                             : maybeReply->errorString());
                            if (maybeReply->error() == QNetworkReply::HostNotFoundError) {
                                /* DNS diagnostics, asynchronous and at most once a minute.
                                 *
                                 * These used to be QHostInfo::fromName() — a synchronous lookup —
                                 * for every block that failed this way. With the network down
                                 * every block fails this way, and each lookup waits out the
                                 * resolver's timeout, so the loader thread sat in DNS for minutes.
                                 * Painting waits on this thread for every edited block
                                 * (markCubeAsModified is a blocking call), so the whole
                                 * application froze mid-stroke the moment the connection dropped.
                                 * The lookups only ever fed a log line; that line still appears,
                                 * whenever the answer comes, without anything waiting for it. */
                                static qint64 lastDnsProbe{0};
                                const auto now = QDateTime::currentMSecsSinceEpoch();
                                if (now - lastDnsProbe > 60 * 1000) {
                                    lastDnsProbe = now;
                                    for (const auto & host : {maybeReply->request().url().host(), QString{"google.com"}}) {
                                        QHostInfo::lookupHost(host, [](const QHostInfo & info) {
                                            qDebug() << info.hostName() << info.addresses() << (info.error() != QHostInfo::HostInfoError::NoError ? info.errorString() : "");
                                        });
                                    }
                                }
                            }
                            if (dataset.api == Dataset::API::GoogleBrainmaps) {
                                qDebug() << "GoogleBrainmaps error" << maybeReply->error();
                                if (maybeReply->error() == QNetworkReply::ContentAccessDenied || maybeReply->error() == QNetworkReply::AuthenticationRequiredError) {
                                    auto pair = getBrainmapsToken();
                                    if (pair.first) {
                                        Dataset::datasets[layerId].token = datasets[layerId].token = pair.second;
                                    }
                                }
                            }
                        }
                    }
                    io.deleteLater();
                    downloads.erase(cubeCoord);
                    broadcastProgress();
                }
            };
            auto * ahead = dataset.url.scheme() != "file" ? takePrefetch(layerId, cubeCoord) : nullptr;// already on its way: wait for it rather than ask twice
            if (ahead == nullptr && queueable(dataset)) {
                enqueueGet({layerId, cubeCoord, request, processDownload, 0, false});// asked for by startQueuedGets()
                broadcastProgress(true);
                return;
            }
            auto & io = [&]() -> QIODevice & {
                if (dataset.api == Dataset::API::GoogleBrainmaps) {
                    const auto inmagCoord = cubeCoord.componentMul(dataset.cubeShape);
                    request.setRawHeader("Content-Type", "application/octet-stream");
                    const QString json(R"json({"geometry":{"corner":"%1,%2,%3", "size":"%4,%5,%6", "scale":%7}, "subvolume_format":"SINGLE_IMAGE", "image_format_options":{"image_format":"JPEG", "jpeg_quality":70}})json");
                    payload = json.arg(inmagCoord.x).arg(inmagCoord.y).arg(inmagCoord.z).arg(dataset.cubeShape.x).arg(dataset.cubeShape.y).arg(dataset.cubeShape.z).arg(loaderMagnification).toUtf8();
                } else if (dataset.api == Dataset::API::WebKnossos) {
                    const auto globalCoord = dataset.cube2global(cubeCoord);
                    request.setRawHeader("Content-Type", "application/json");
                    payload = QString{R"json([{"position":[%1,%2,%3],"zoomStep":%4,"cubeSize":%5,"fourBit":false}])json"}.arg(globalCoord.x).arg(globalCoord.y).arg(globalCoord.z).arg(static_cast<std::size_t>(std::log2(dataset.magnification))).arg(dataset.cubeShape.x).toUtf8();
                }
                if (dataset.url.scheme() == "file") {
                    return *new QBuffer{};
                }
                if (ahead != nullptr) {
                    return *ahead;
                }
                request.setAttribute(QNetworkRequest::Http2AllowedAttribute, false);// see startQueuedGets()
                if (dataset.api == Dataset::API::WebKnossos || dataset.api == Dataset::API::GoogleBrainmaps) {
                    return *qnam.post(request, payload);
                } else {
                    return *qnam.get(request);
                }
            }();
            if (dataset.url.scheme() != "file") {
                downloads[cubeCoord] = &dynamic_cast<QNetworkReply &>(io);
                QObject::connect(downloads[cubeCoord], &QNetworkReply::finished, this, [processDownload, reply = downloads[cubeCoord]](){
                    processDownload(*reply, false);
                });
            } else if (Annotation::singleton().embeddedDataset) {
                const auto path = QFileInfo{*Annotation::singleton().embeddedDataset}.dir().path() + request.url().toLocalFile();
                const bool exists = Annotation::singleton().extraFiles.contains(path);
                if (exists) {
                    /* a copy (shared, so cheap): Qt 6's QHash moves its values when it grows or erases,
                     * and saving changes extraFiles while this block may still wait to be decompressed */
                    dynamic_cast<QBuffer &>(io).setData(Annotation::singleton().extraFiles.value(path));
                    io.open(QIODevice::ReadOnly | QIODevice::Unbuffered);
                }
                processDownload(io, exists);
            } else {
                opens[cubeCoord] = std::make_unique<OpenWatcher>();
                auto & watcher = *opens[cubeCoord];
                io.setParent(&watcher);// reparent, so it gets destroyed upon cleanup
                const auto path = request.url().toLocalFile();
                QObject::connect(&watcher, &std::remove_reference_t<decltype(watcher)>::finished, this, [this, &watcher, processDownload, &opens, cubeCoord, path, io = &io](){
                    if (!watcher.isCanceled()) {
                        if (auto res = watcher.result()) {// skip loadingNr-aborted open
                            processDownload(*io, res.get() || QFile{path}.exists());
                        }
                    }
                    opens.erase(cubeCoord);
                    broadcastProgress();
                });
                localPool.setMaxThreadCount(1024);
                watcher.setFuture(QtConcurrent::run(&localPool, [loadingNr, &io, path]() -> boost::optional<bool> {
                    // immediately exit unstarted thread from the previous loadSignal
                    if (loadingNr != Loader::Controller::singleton().loadingNr) {
                        return boost::none;
                    }
                    QFile file(path);
                    (void)file.open(QIODevice::ReadOnly | QIODevice::Unbuffered);// if it fails, there is no map: handled below
                    io.open(QIODevice::WriteOnly | QIODevice::Unbuffered);
                    const int size = file.size();
                    auto * fmap = file.map(0, size);
                    if (fmap == nullptr && QFile{path}.exists()) {
                        qWarning() << "mmap not used, but file exists, for" << path << size;
                    }
                    const int chunksize = 32*1024;
                    for (int offset{}; offset < size; offset += chunksize) {
                        if (loadingNr != Loader::Controller::singleton().loadingNr) {
                            return boost::none;
                        }
                        if (fmap != nullptr) {
                            io.write(reinterpret_cast<const char *>(fmap) + offset, std::min(chunksize, size - offset));
                        } else {
                            io.write(file.read(chunksize));
                        }
                        if (loadingNr != Loader::Controller::singleton().loadingNr) {
                            return boost::none;
                        }
                    }
                    io.close();
                    io.open(QIODevice::ReadOnly | QIODevice::Unbuffered);
                    return size != 0;
                }));
            }
            broadcastProgress(true);
        }
    };

    for (auto [layerId, cubeCoord] : allCubes) {
        if (loadingNr == Loader::Controller::singleton().loadingNr) {
            if (datasets[layerId].loadingEnabled) {
                try {
                    startDownload(layerId, datasets[layerId], cubeCoord, slotDownload[layerId], slotDecompression[layerId], slotPool[layerId], state->cube2Pointer.at(layerId).at(loaderMagnification));
                } catch (const std::out_of_range &) {}
            }
        }
    }
    // the move has taken over what it wants; the rest would be queued ahead of it (see startPrefetches)
    abortPrefetches();
}
