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

#include "segmentation/objectinventory.h"

#include "annotation/annotation.h"
#include "loader.h"
#include "segmentation/blocktour.h"
#include "segmentation/cubeloader.h"
#include "segmentation/inventorystate.h"
#include "segmentation/labelonlyloading.h"
#include "segmentation/precomputed.h"
#include "segmentation/segcode.h"
#include "segmentation/segmentation.h"
#include "segmentation/undostack.h"
#include "skeleton/skeletonizer.h"
#include "stateInfo.h"
#include "viewer.h"

#include <QProgressDialog>

#include <quazip.h>
#include <quazipfile.h>

#include <snappy.h>

#include <QBuffer>
#include <QCryptographicHash>
#include <QDataStream>
#include <QDebug>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QCoreApplication>
#include <QLockFile>
#include <QProgressDialog>
#include <QMetaMethod>
#include <QSaveFile>
#include <QScopeGuard>
#include <QSettings>
#include <QSignalBlocker>
#include <QStandardPaths>
#include <QTimer>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <map>
#include <tuple>

namespace objinv {

QString stateName(const State s) {
    switch (s) {
    case State::Idle: return QObject::tr("idle");
    case State::Probing: return QObject::tr("checking magnifications");
    case State::Scanning: return QObject::tr("scanning");
    case State::Paused: return QObject::tr("paused");
    case State::Stalled: return QObject::tr("stalled");
    case State::Complete: return QObject::tr("complete");
    case State::Unsupported: return QObject::tr("unsupported");
    case State::Failed: return QObject::tr("failed");
    }
    return {};
}

namespace {

constexpr auto CACHE_MAGIC = "KNOSINV";
/* 2 adds the blocks completed ahead of the cursor, after the records; see SweepCursor::
 * completedAhead(). 3 grows Record from 80 to 112 bytes for the face counts behind
 * sphericity. Older files are still read: their records are widened with the measure marked
 * unknown (see Record::measures), so existing scans survive both changes. */
constexpr quint32 CACHE_VERSION = 3;
constexpr quint32 LEGACY_RECORD_SIZE = 80;// versions 1 and 2
constexpr int CACHE_HEADER_BYTES = 128;
constexpr quint64 BYTES_PER_CUBE_GUESS = 150 * 1024;// what a compressed overlay block runs to
constexpr int GIVE_UP_AFTER = 3;                    // retries per block
constexpr qint64 FLUSH_INTERVAL_MS = 250;
constexpr qint64 PROGRESS_INTERVAL_MS = 100;
constexpr qint64 CHECKPOINT_MIN_MS = 30000;
constexpr quint64 CHECKPOINT_MIN_CUBES = 256;
constexpr quint64 ALL_ABSENT_WARN = 256;            // a wrong magnification, suspected late

/* KNOSSOS can only sweep a layer whose blocks it can name and decode one at a time.
 *
 * WebKnossos and Brainmaps answer whole subvolumes from a POST body, which is a different
 * request shape entirely. A SNAPPY layer has no backing storage at all — the loader
 * zero-fills it and the only content is the unsaved annotation. And `knossosCubeUrl`
 * throws for types that have no file extension in the type map, so even asking is unsafe. */
bool sweepable(const Dataset & layer, QString & why) {
    if (!layer.isOverlay()) {
        why = QObject::tr("that layer is image data, not a segmentation");
        return false;
    }
    if (layer.type == Dataset::CubeType::SNAPPY) {
        why = QObject::tr("this segmentation has no stored data — it exists only as unsaved annotation");
        return false;
    }
    if (layer.type == Dataset::CubeType::SEGMENTATION_PRECOMPUTED) {
        /* A Neuroglancer precomputed volume: apiSwitch() names the shard for a block by
         * arithmetic alone, and precomputed::chunkIntoCube() cuts the block out of it —
         * the same two steps the loader takes, so a sweep reads exactly what is drawn. */
        if (layer.api != Dataset::API::NeuroglancerPrecomputed || !layer.precomputed) {
            why = QObject::tr("this precomputed layer's info was not read, so its blocks cannot be found");
            return false;
        }
        return true;
    }
    if (layer.type != Dataset::CubeType::SEGMENTATION_SZ_ZIP
            && layer.type != Dataset::CubeType::SEGMENTATION_UNCOMPRESSED_64) {
        why = QObject::tr("segmentation blocks in this format cannot be read on their own yet");
        return false;
    }
    if (layer.api != Dataset::API::Heidelbrain && layer.api != Dataset::API::PyKnossos) {
        why = QObject::tr("this dataset serves whole subvolumes rather than blocks, which the sweep cannot request yet");
        return false;
    }
    return true;
}

// A copy of the layer that reads a different magnification, leaving the real one alone.
Dataset atMag(Dataset layer, const std::size_t magIndex) {
    layer.magIndex = magIndex;
    layer.magnification = 1 << magIndex;
    if (layer.scales.size() > magIndex) {
        layer.scale = layer.scales[magIndex];
        layer.scaleFactor = layer.scale / layer.scales[0];
    }
    return layer;
}

std::int32_t stepAlong(const Dataset & layer, const int axis) {
    const float f = axis == 0 ? layer.scaleFactor.x : axis == 1 ? layer.scaleFactor.y : layer.scaleFactor.z;
    return std::max(1, static_cast<std::int32_t>(std::lround(f)));
}

std::int64_t extentAlong(const Dataset & layer, const int axis) {
    return axis == 0 ? layer.boundary.x : axis == 1 ? layer.boundary.y : layer.boundary.z;
}

quint64 cubesFor(const Dataset & layer, const std::size_t magIndex) {
    const auto probe = atMag(layer, magIndex);
    quint64 n = 1;
    for (int a = 0; a < 3; ++a) {
        n *= blocksAlong(extentAlong(probe, a), a == 0 ? probe.cubeShape.x : a == 1 ? probe.cubeShape.y : probe.cubeShape.z,
                         stepAlong(probe, a));
    }
    return n;
}

/* The cache is keyed on what the layer *is*, not on where it currently sits in the layer
 * list — `Segmentation::layerId` is an index the user can reassign from the Layers panel.
 * The query string is stripped because a .k.toml may carry a rotating access token in it,
 * and hashing that would mean a fresh, empty cache every session. */
QString cacheKeyFor(const Dataset & layer, const int mag) {
    auto bare = layer.url;
    bare.setQuery(QString{});
    QString key = bare.toString(QUrl::FullyEncoded) + QChar{'\0'}
            + layer.experimentname + QChar{'\0'}
            + QString::number(static_cast<int>(layer.type)) + QChar{'\0'}
            + QString("%1,%2,%3").arg(layer.cubeShape.x).arg(layer.cubeShape.y).arg(layer.cubeShape.z) + QChar{'\0'}
            + QString("%1,%2,%3").arg(layer.boundary.x).arg(layer.boundary.y).arg(layer.boundary.z) + QChar{'\0'}
            + QString::number(mag);
    return key;
}

QString cacheDir() {
    const auto base = QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
    return base + "/objectinventory";
}

struct CacheContents {
    std::vector<Record> records;
    std::vector<std::uint64_t> completedAhead;
    quint64 cursor{0};
    quint64 cubesDone{0}, cubesAbsent{0}, cubesEmpty{0}, cubesCorrupt{0};
    qint64 scannedAt{0};
    bool complete{false}, truncated{false};
    /* The records include an annotation's painting, read in place of the stored blocks.
     * A spare header byte, so older files read 0 here — right for them, since no cache
     * before this flag ever read painting. */
    bool painted{false};
    bool valid{false};
};

CacheContents readCache(const QString & path, const Dataset & layer, const int mag) {
    CacheContents out;
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly) || file.size() < CACHE_HEADER_BYTES) {
        return out;
    }
    const auto header = file.read(CACHE_HEADER_BYTES);
    QDataStream in(header);
    in.setByteOrder(QDataStream::LittleEndian);
    char magic[8]{};
    in.readRawData(magic, 8);
    if (QByteArray(magic, 7) != QByteArray(CACHE_MAGIC)) {
        return out;
    }
    quint32 version{0}, recordSize{0};
    in >> version >> recordSize;
    const bool current = version == CACHE_VERSION && recordSize == sizeof(Record);
    const bool legacy = (version == 1 || version == 2) && recordSize == LEGACY_RECORD_SIZE;
    if (!current && !legacy) {
        return out;// a newer or older layout; rescanning is cheaper than translating
    }
    char keyHash[20]{};
    in.readRawData(keyHash, 20);
    const auto wanted = QCryptographicHash::hash(cacheKeyFor(layer, mag).toUtf8(), QCryptographicHash::Sha1);
    if (QByteArray(keyHash, 20) != wanted) {
        return out;
    }
    quint32 storedMag{0};
    qint32 boundary[3]{}, cubeShape[3]{};
    in >> storedMag;
    for (int a = 0; a < 3; ++a) { in >> boundary[a]; }
    for (int a = 0; a < 3; ++a) { in >> cubeShape[a]; }
    // belt and braces behind the key hash, in case the dataset was re-exported in place
    if (boundary[0] != layer.boundary.x || boundary[1] != layer.boundary.y || boundary[2] != layer.boundary.z
            || cubeShape[0] != layer.cubeShape.x || cubeShape[1] != layer.cubeShape.y || cubeShape[2] != layer.cubeShape.z) {
        return out;
    }
    quint64 recordCount{0};
    quint8 complete{0}, truncated{0}, painted{0};
    in >> out.cursor >> out.cubesDone >> out.cubesAbsent >> out.cubesEmpty >> out.cubesCorrupt
       >> recordCount >> out.scannedAt >> complete >> truncated >> painted;

    const auto expected = static_cast<qint64>(recordCount) * static_cast<qint64>(recordSize);
    const auto blob = file.read(expected);
    if (blob.size() != expected) {
        return out;
    }
    QByteArray aheadBlob;
    if (version >= 2) {
        quint64 aheadCount{0};
        QDataStream countIn(file.read(sizeof(quint64)));
        countIn.setByteOrder(QDataStream::LittleEndian);
        countIn >> aheadCount;
        if (aheadCount > 1u << 20) {
            return out;// far more than could ever be in flight; the file is damaged
        }
        aheadBlob = file.read(static_cast<qint64>(aheadCount * sizeof(quint64)));
        if (aheadBlob.size() != static_cast<int>(aheadCount * sizeof(quint64))) {
            return out;
        }
        out.completedAhead.resize(aheadCount);
        if (aheadCount != 0) {
            std::memcpy(out.completedAhead.data(), aheadBlob.constData(), static_cast<std::size_t>(aheadBlob.size()));
        }
    }
    if (file.size() != file.pos() + static_cast<qint64>(sizeof(quint32))) {
        return out;
    }
    quint32 storedCrc{0};
    QDataStream crcIn(file.read(sizeof(quint32)));
    crcIn.setByteOrder(QDataStream::LittleEndian);
    crcIn >> storedCrc;
    const auto checked = blob + aheadBlob;// version 1 has no ahead blob, so this is unchanged for it
    if (storedCrc != qChecksum(QByteArrayView{checked})) {
        return out;
    }
    out.records.resize(recordCount);
    if (recordCount != 0 && current) {
        std::memcpy(out.records.data(), blob.constData(), static_cast<std::size_t>(expected));
    } else if (recordCount != 0) {
        /* An older, narrower record: its fields are a prefix of today's, so each is copied
         * over a default Record — whose measures are 0, i.e. unknown. They stay unknown
         * however many more blocks a resumed scan adds, because the blocks already folded in
         * were never counted. */
        for (quint64 i = 0; i < recordCount; ++i) {
            Record r;
            std::memcpy(&r, blob.constData() + i * recordSize, recordSize);
            r.measures = 0;
            out.records[i] = r;
        }
    }
    out.complete = complete != 0;
    out.truncated = truncated != 0;
    out.painted = painted != 0;
    out.valid = true;
    return out;
}

bool writeCacheFile(const QString & path, const Dataset & layer, const int mag, const CacheContents & c) {
    QDir{}.mkpath(QFileInfo(path).absolutePath());
    QSaveFile file(path);// atomic replace: a half-written cache is never read back
    if (!file.open(QIODevice::WriteOnly)) {
        return false;
    }
    QByteArray header(CACHE_HEADER_BYTES, '\0');
    {
        QDataStream out(&header, QIODevice::WriteOnly);
        out.setByteOrder(QDataStream::LittleEndian);
        out.writeRawData(CACHE_MAGIC, 8);
        out << CACHE_VERSION << static_cast<quint32>(sizeof(Record));
        const auto hash = QCryptographicHash::hash(cacheKeyFor(layer, mag).toUtf8(), QCryptographicHash::Sha1);
        out.writeRawData(hash.constData(), 20);
        out << static_cast<quint32>(mag);
        out << static_cast<qint32>(layer.boundary.x) << static_cast<qint32>(layer.boundary.y) << static_cast<qint32>(layer.boundary.z);
        out << static_cast<qint32>(layer.cubeShape.x) << static_cast<qint32>(layer.cubeShape.y) << static_cast<qint32>(layer.cubeShape.z);
        out << c.cursor << c.cubesDone << c.cubesAbsent << c.cubesEmpty << c.cubesCorrupt
            << static_cast<quint64>(c.records.size()) << c.scannedAt
            << static_cast<quint8>(c.complete ? 1 : 0) << static_cast<quint8>(c.truncated ? 1 : 0)
            << static_cast<quint8>(c.painted ? 1 : 0);
    }
    file.write(header);
    const auto bytes = static_cast<qint64>(c.records.size() * sizeof(Record));
    QByteArray checked(reinterpret_cast<const char *>(c.records.data()), static_cast<int>(bytes));
    QByteArray count;
    {
        QDataStream out(&count, QIODevice::WriteOnly);
        out.setByteOrder(QDataStream::LittleEndian);
        out << static_cast<quint64>(c.completedAhead.size());
    }
    const QByteArray ahead(reinterpret_cast<const char *>(c.completedAhead.data()),
                           static_cast<int>(c.completedAhead.size() * sizeof(std::uint64_t)));
    file.write(checked);
    file.write(count);
    file.write(ahead);
    checked += ahead;
    QByteArray crc;
    {
        QDataStream out(&crc, QIODevice::WriteOnly);
        out.setByteOrder(QDataStream::LittleEndian);
        out << static_cast<quint32>(qChecksum(QByteArrayView{checked}));
    }
    file.write(crc);
    return file.commit();
}

/* Keeps the cache directory from growing without bound. Nothing here is precious — it is
 * all re-derivable — so age and then total size are enough. */
void pruneCache() {
    QDir dir(cacheDir());
    if (!dir.exists()) {
        return;
    }
    auto files = dir.entryInfoList({"*.knoinv"}, QDir::Files, QDir::Time | QDir::Reversed);
    const auto cutoff = QDateTime::currentDateTime().addDays(-90);
    qint64 total = 0;
    for (auto it = files.begin(); it != files.end(); ) {
        if (it->lastModified() < cutoff) {
            QFile::remove(it->absoluteFilePath());
            it = files.erase(it);
        } else {
            total += it->size();
            ++it;
        }
    }
    constexpr qint64 CAP = 512ll * 1024 * 1024;
    for (auto it = files.begin(); it != files.end() && total > CAP; ++it) {
        total -= it->size();
        QFile::remove(it->absoluteFilePath());
    }
}

}

// ---------------------------------------------------------------------------- Scanner

Scanner::Scanner() {
    qnam.setRedirectPolicy(QNetworkRequest::NoLessSafeRedirectPolicy);// a CDN that redirects is not "absent"
}

Scanner::~Scanner() = default;

void Scanner::moveToThread(QThread * target) {
    qnam.moveToThread(target);
    QObject::moveToThread(target);
}

CoordOfCube Scanner::cubeAt(const std::uint64_t code) const {
    std::uint32_t x{0}, y{0}, z{0};
    mortonDecode3(code, x, y, z);
    return CoordOfCube(static_cast<int>(x), static_cast<int>(y), static_cast<int>(z));
}

bool Scanner::inGrid(const std::uint64_t code) const {
    std::uint32_t x{0}, y{0}, z{0};
    mortonDecode3(code, x, y, z);
    return x < grid[0] && y < grid[1] && z < grid[2];
}

/* Which magnifications are really there.
 *
 * `highestAvailableMag` cannot be trusted: for a .k.toml it is derived from the length of
 * the declared VoxelSize_nm list, and it is then copied onto every layer from the image
 * layer. A real dataset checked during development declares six levels and serves four.
 * Asking for a level that is not there yields 404s, which — because the loader turns those
 * into zero-filled blocks — would read as "this volume contains no objects".
 *
 * Three probes per level rather than one, because a sparse volume may legitimately not have
 * a block at its centre. Runs inside a local event loop: this thread has nothing else to do
 * while probing, and cancel() still arrives, being a queued slot. */
void Scanner::probeMags(Dataset layer, const int lowestMag, const int highestMag, const Coordinate nearby) {
    QVector<MagOption> options;
    QString why;
    if (!sweepable(layer, why)) {
        emit magsProbed(options);
        emit finished(State::Unsupported, why);
        return;
    }
    struct Pending { MagOption option; std::vector<QNetworkReply *> replies; };
    std::vector<Pending> pending;
    QEventLoop loop;
    int outstanding = 0;

    for (int mag = std::max(1, lowestMag); mag <= std::max(1, highestMag); mag *= 2) {
        const auto magIndex = static_cast<std::size_t>(std::lround(std::log2(mag)));
        if (layer.scales.size() <= magIndex) {
            continue;// no scale for this level, so its coordinates would be meaningless
        }
        const auto probe = atMag(layer, magIndex);
        MagOption option;
        option.mag = mag;
        option.magIndex = magIndex;
        option.cubes = cubesFor(layer, magIndex);
        option.estBytes = option.cubes * BYTES_PER_CUBE_GUESS;
        if (layer.api == Dataset::API::NeuroglancerPrecomputed) {
            /* Nothing to probe: a precomputed volume's info lists its levels, and the load
             * kept only the ones that fit KNOSSOS's magnifications — `scales` is that list,
             * and the guard above has already skipped anything past it. */
            option.sampled = layer.precomputed && magIndex < layer.precomputed->scales.size();
            pending.push_back(Pending{option, {}});
            continue;
        }

        /* Where to look.
         *
         * The crosshair first, because the user is looking at their data and the block
         * under it is the likeliest in the volume to hold something. Then a spread through
         * the volume. Three points on one axis — what this used to do — is hopeless against
         * a sparse segmentation: on a real dataset all three landed in empty regions, the
         * level was written off as absent, and the scan refused to run on a volume that
         * was full of objects. */
        std::vector<Coordinate> spots;
        const Coordinate b = probe.boundary;
        if (nearby.x >= 0 && nearby.y >= 0 && nearby.z >= 0
                && nearby.x < b.x && nearby.y < b.y && nearby.z < b.z) {
            spots.push_back(nearby);
        }
        // seven more, spread through the volume. Enough to usually find sparse data, few
        // enough that the whole sampling pass is one round trip's worth of latency.
        spots.push_back({b.x / 2, b.y / 2, b.z / 2});
        for (const auto f : {1, 3}) {
            spots.push_back({b.x * f / 4, b.y / 2, b.z / 2});
            spots.push_back({b.x / 2, b.y * f / 4, b.z / 2});
            spots.push_back({b.x / 2, b.y / 2, b.z * f / 4});
        }

        Pending p;
        p.option = option;
        // once per block: on a small crop most of the spots fall in the same one or two
        std::unordered_set<CoordOfCube> asked;
        for (const auto & spot : spots) {
            const auto cube = probe.global2cube(spot);
            if (!asked.insert(cube).second) {
                continue;
            }
            QNetworkRequest request;
            try {
                request = blockRequest(QNetworkRequest{probe.knossosCubeUrl(cube)});
            } catch (const std::exception &) {
                break;// no file extension for this type; sweepable() should have caught it
            }
            if (probe.url.scheme() == "file") {
                p.option.sampled = p.option.sampled || QFileInfo::exists(request.url().toLocalFile());
                continue;
            }
            request.setAttribute(QNetworkRequest::CacheLoadControlAttribute, QNetworkRequest::AlwaysNetwork);
            request.setPriority(QNetworkRequest::LowPriority);
            auto * reply = qnam.head(request);
            ++outstanding;
            p.replies.push_back(reply);
            QObject::connect(reply, &QNetworkReply::finished, &loop, [&outstanding, &loop]() {
                if (--outstanding == 0) { loop.quit(); }
            });
        }
        pending.push_back(std::move(p));
    }
    if (outstanding != 0) {
        QTimer::singleShot(20000, &loop, &QEventLoop::quit);// never hang on a dead host
        loop.exec();
    }
    for (auto & p : pending) {
        for (auto * reply : p.replies) {
            const auto code = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            p.option.sampled = p.option.sampled || (reply->error() == QNetworkReply::NoError && code == 200);
            reply->deleteLater();
        }
        options.push_back(p.option);
    }
    emit magsProbed(options);
}

void Scanner::startScan(ScanSpec s) {
    QThread::currentThread()->setPriority(QThread::IdlePriority);
    cancel();
    spec = std::move(s);
    QString why;
    if (!sweepable(spec.layer, why)) {
        emit finished(State::Unsupported, why);
        return;
    }
    for (int a = 0; a < 3; ++a) {
        grid[a] = blocksAlong(extentAlong(spec.layer, a),
                              a == 0 ? spec.layer.cubeShape.x : a == 1 ? spec.layer.cubeShape.y : spec.layer.cubeShape.z,
                              stepAlong(spec.layer, a));
    }
    const auto span = mortonSpan(grid[0], grid[1], grid[2]);
    cubesTotal = static_cast<quint64>(grid[0]) * grid[1] * grid[2];
    decodeBuffer.assign(static_cast<std::size_t>(spec.layer.cubeShape.prod()), 0);

    acc.clear();
    acc.setIdCap(spec.idCap);
    cubesDone = cubesAbsent = cubesEmpty = cubesCorrupt = cubesPainted = 0;
    emitted = 0;
    dirty.clear();
    attempts.clear();
    scheduledRetries = 0;
    ++scanGeneration;// retries scheduled by an earlier scan must not count against this one
    warnedAllAbsent = false;

    // pick up where a previous run left off, if the cache is still valid
    const auto cached = readCache(spec.cachePath, spec.layer, spec.magnification);
    readPainting = spec.painted != nullptr || (cached.valid && cached.painted);
    if (cached.valid) {
        auto records = cached.records;
        cubesDone = cached.cubesDone;
        cubesAbsent = cached.cubesAbsent;
        cubesEmpty = cached.cubesEmpty;
        cubesCorrupt = cached.cubesCorrupt;
        acc.adopt(std::move(records));
        sweep.init(cached.cursor, span, covers());
        // the records already hold these blocks; walking them again would count them twice
        sweep.restoreCompleted(cached.completedAhead, covers());
    } else {
        sweep.init(spec.startCursor, span, covers());
    }
    running = true;
    paused = false;
    lastFlushMs = lastCheckpointMs = QDateTime::currentMSecsSinceEpoch();
    cubesAtCheckpoint = cubesDone;

    if (!acc.records().empty()) {
        // hand the GUI what came out of the cache before doing any new work
        emit appended(0, acc.records());
        emitted = acc.records().size();
    }
    // always, even with nothing done: the GUI takes the resumed count and the total from it
    lastProgressMs = QDateTime::currentMSecsSinceEpoch();
    reportedDone = cubesDone;
    reportedRecords = acc.records().size();
    emit progress(cubesDone, cubesTotal, reportedRecords);
    step();
}

void Scanner::setPaused(const bool on) {
    if (!running || paused == on) {
        return;
    }
    paused = on;
    if (paused) {
        flushDeltas(true);
        reportProgress(true);
        maybeCheckpoint(true);
    } else {
        step();
    }
}

void Scanner::setLoaderBusy(const bool busy) {
    const auto was = loaderBusy;
    loaderBusy = busy;
    if (was && !busy) {
        step();
    }
}

/* Drops every outstanding request.
 *
 * The disconnect has to come first. abort() can emit finished() synchronously, and that
 * handler erases the reply from `inFlight` — so aborting while iterating that map pulls the
 * iterator out from under the loop. Severing the connections means the handlers never run,
 * which also stops a cancelled request from calling step() back into a scan that is over.
 * The map is moved out before any of it, so even a handler that did run finds nothing. */
void Scanner::abortInFlight() {
    auto outstanding = std::move(inFlight);
    inFlight.clear();// moved-from is valid but unspecified; say what it is
    for (auto & pair : outstanding) {
        QObject::disconnect(pair.second, nullptr, this, nullptr);
        pair.second->abort();
        pair.second->deleteLater();
    }
}

void Scanner::cancel() {
    if (!running) {
        return;
    }
    running = false;
    abortInFlight();
    flushDeltas(true);
    reportProgress(true);
    maybeCheckpoint(true);
    releaseDecodeBuffer();
}

void Scanner::releaseDecodeBuffer() {// startScan() makes it again
    std::vector<std::uint64_t>{}.swap(decodeBuffer);
    std::vector<std::uint64_t>{}.swap(paintBuffer);
}

void Scanner::stop(const State outcome, const QString & detail) {
    running = false;
    abortInFlight();
    flushDeltas(true);
    reportProgress(true);
    writeCache(outcome == State::Complete);
    releaseDecodeBuffer();
    if (outcome == State::Complete) {
        emit completeness(!acc.truncated() && acc.records().size() < acc.idCap_() && cubesCorrupt == 0);
    }
    emit finished(outcome, detail);
}

/* One block per turn of the event loop.
 *
 * Self-posting rather than looping means pause, cancel and the loader brake arrive as
 * ordinary queued slots with at most one block of latency, so none of this needs atomics
 * or a mutex, and the thread is never wedged inside a loop that has to be interrupted. */
void Scanner::step() {
    if (!running || paused || stepQueued) {
        return;
    }
    issue();
    flushDeltas(false);
    reportProgress(false);
    maybeCheckpoint(false);

    if (sweep.finished() && inFlight.empty() && scheduledRetries == 0) {
        stop(State::Complete, {});
        return;
    }
    /* Reposted only when the next turn can start a block. Everything else that moves the
     * sweep calls back in by itself: a reply arriving, a retry's timer, the loader going
     * idle, a resume. Reposting while every request slot was taken, or while the loader
     * was busy, spun this thread through empty turns until a reply came back — and each
     * turn reported progress. On a remote volume that was hundreds of thousands of queued
     * events a second, each one rebuilding the status line on the GUI thread: the window
     * answered every half minute or so and the queue grew past 2 GB. */
    const auto slotFree = static_cast<int>(inFlight.size()) < std::max(1, spec.maxInFlight);
    if (slotFree && !loaderBusy && !sweep.exhausted()) {
        stepQueued = true;
        QMetaObject::invokeMethod(this, [this]() {
            stepQueued = false;
            step();
        }, Qt::QueuedConnection);
    }
}

void Scanner::issue() {
    const auto local = spec.layer.url.scheme() == "file";
    std::uint64_t code = 0;
    while (running && !paused && !loaderBusy
           && static_cast<int>(inFlight.size()) < std::max(1, spec.maxInFlight)
           && sweep.next(code, covers())) {
        const auto cube = cubeAt(code);
        if (readPainted(cube, decodeBuffer)) {
            // painted whole at this level: what the server stores there is not wanted at all
            ++cubesPainted;
            ingest(cube, decodeBuffer);
            completeCube(code, true);
            return;// one block per turn, as below
        }
        if (local) {
            deliver(cube, readLocal(cube, decodeBuffer));
            completeCube(code, true);
            return;// one block per turn, so a local sweep stays as polite as a remote one
        }
        requestRemote(cube, code);
    }
}

Scanner::Fetch Scanner::readLocal(const CoordOfCube & cube, std::vector<std::uint64_t> & out) {
    QString path;
    try {
        // a precomputed block lives in a shard named by apiSwitch(), not at a cube path
        path = (spec.layer.api == Dataset::API::NeuroglancerPrecomputed ? spec.layer.apiSwitch(cube).url()
                                                                         : spec.layer.knossosCubeUrl(cube)).toLocalFile();
    } catch (const std::exception & e) {
        qDebug() << "object inventory: cannot address block" << cube << e.what();
        return Fetch::Corrupt;
    }
    QFile file(path);
    if (path.isEmpty() || !file.open(QIODevice::ReadOnly)) {
        return Fetch::Absent;
    }
    return decode(cube, file.readAll(), out);
}

void Scanner::requestRemote(const CoordOfCube & cube, const std::uint64_t code) {
    QNetworkRequest request;
    try {
        request = spec.layer.apiSwitch(cube);
    } catch (const std::exception & e) {
        qDebug() << "object inventory: cannot address block" << cube << e.what();
        deliver(cube, Fetch::Corrupt);
        completeCube(code, false);
        return;
    }
    if (request.url().isEmpty()) {
        /* Outside the volume's own chunk grid. KNOSSOS rounds its block grid from the
         * declared extent and a precomputed level rounds its own, so at the far face the
         * two can differ by a block; there is nothing there to fetch. Sending the empty
         * request would fail as a network error and be retried, and enough of those in a
         * row stall the sweep. */
        deliver(cube, Fetch::Absent);
        completeCube(code, false);
        return;
    }
    request.setAttribute(QNetworkRequest::CacheLoadControlAttribute, QNetworkRequest::PreferNetwork);
    request.setPriority(QNetworkRequest::LowPriority);// yield to the loader inside Qt too
    // what the bytes will be fetched from, for the loader's payload cache: see Worker::payloadOffer
    auto source = Loader::PayloadSource::of(spec.layer);
    auto * reply = qnam.get(request);
    inFlight[code] = reply;
    QObject::connect(reply, &QNetworkReply::finished, this, [this, reply, code, cube, source]() {
        const auto it = inFlight.find(code);
        if (it == std::end(inFlight) || it->second != reply) {
            reply->deleteLater();
            return;// cancelled, or superseded by a rescan
        }
        inFlight.erase(it);
        const auto error = reply->error();
        const auto status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const auto payload = reply->read(reply->bytesAvailable());// exact: readAll() leaves up to twice the size allocated
        reply->deleteLater();

        if (error == QNetworkReply::ContentNotFoundError || status == 404) {
            // absent is normal: a sparse volume simply has no file there
            deliver(cube, Fetch::Absent);
            completeCube(code, false);
        } else if (error == QNetworkReply::NoError) {
            // Absent here is a shard that does not hold this chunk: the precomputed form of a 404
            const auto fetched = decode(cube, payload, decodeBuffer);
            /* The loader fetches a block with the very same request (apiSwitch), so these
             * bytes are what it would download for this block. Offered to its payload cache:
             * walking the list after a scan used to download every block it went to again. */
            if (fetched == Fetch::Decoded && spec.layer.api != Dataset::API::WebKnossos && spec.layer.api != Dataset::API::GoogleBrainmaps) {
                Loader::Controller::singleton().offerPayload(source, spec.layerId, spec.magIndex, cube, payload);
            }
            deliver(cube, fetched);
            completeCube(code, fetched == Fetch::Decoded);
        } else {
            /* Transient. Retried with backoff, and if it keeps failing the sweep stalls
             * rather than recording those blocks as empty — a cached "no objects here" from
             * a dropped connection would be indistinguishable from the truth. */
            const auto tries = ++attempts[code];
            if (tries <= GIVE_UP_AFTER) {
                const int delay = 1000 * (1 << (2 * (tries - 1)));// 1s, 4s, 16s
                ++scheduledRetries;
                /* Tagged with the scan that scheduled it. A timer outlives cancel() and stop(),
                 * and startScan() zeroes the counter, so without the tag an old retry would
                 * drive it to -1 — the completion test wants exactly 0, so the sweep would sit
                 * at 100% for good — and fetch a block from the previous scan into this one. */
                QTimer::singleShot(delay, this, [this, cube, code, generation = scanGeneration]() {
                    if (generation != scanGeneration) {
                        return;
                    }
                    --scheduledRetries;
                    if (running && inFlight.count(code) == 0) {
                        requestRemote(cube, code);
                    }
                    step();
                });
                return;
            }
            /* Given up on: the sweep stalls here, with the block not done, so resuming fetches
             * it again. It used to be recorded as empty unless two more failed straight after —
             * so when the network dropped with several blocks in flight, the first two were
             * saved as having no objects, the list later said Complete without them, and a
             * resume never read them again. */
            attempts.erase(code);
            stop(State::Stalled, QObject::tr("block %1, %2, %3 would not load: the network stopped answering — resuming tries it again")
                 .arg(cube.x).arg(cube.y).arg(cube.z));
            return;
        }
        step();
    });
}

Scanner::Fetch Scanner::decode(const CoordOfCube & cube, const QByteArray & payload, std::vector<std::uint64_t> & out) const {
    const auto voxels = static_cast<std::size_t>(spec.layer.cubeShape.prod());
    const auto expected = voxels * sizeof(std::uint64_t);
    if (out.size() != voxels) {
        out.assign(voxels, 0);
    }
    if (spec.layer.type == Dataset::CubeType::SEGMENTATION_PRECOMPUTED) {
        const auto & volume = spec.layer.precomputed;
        if (!volume || spec.layer.magIndex >= volume->scales.size()) {
            return Fetch::Corrupt;
        }
        const std::uint64_t grid[3]{static_cast<std::uint64_t>(cube.x), static_cast<std::uint64_t>(cube.y),
                                    static_cast<std::uint64_t>(cube.z)};
        const std::int32_t cubeShape[3]{spec.layer.cubeShape.x, spec.layer.cubeShape.y, spec.layer.cubeShape.z};
        switch (precomputed::chunkIntoCube(volume->scales[spec.layer.magIndex], volume->numChannels, grid,
                                           reinterpret_cast<const std::uint8_t *>(payload.constData()),
                                           static_cast<std::size_t>(payload.size()), cubeShape, out.data())) {
        case precomputed::ChunkOutcome::Decoded: return Fetch::Decoded;
        case precomputed::ChunkOutcome::Absent: return Fetch::Absent;
        case precomputed::ChunkOutcome::Corrupt: break;
        }
        return Fetch::Corrupt;
    }
    if (spec.layer.type == Dataset::CubeType::SEGMENTATION_UNCOMPRESSED_64) {
        if (static_cast<std::size_t>(payload.size()) != expected) {
            return Fetch::Corrupt;
        }
        std::memcpy(out.data(), payload.constData(), expected);
        return Fetch::Decoded;
    }
    // SEGMENTATION_SZ_ZIP: a zip holding one snappy stream. Same as the loader does, minus
    // the residency bookkeeping and the reslice notification, which would be wrong here.
    auto data = payload;
    QBuffer buffer(&data);
    QuaZip archive(&buffer);// QuaZip needs random access, hence the buffer
    if (!archive.open(QuaZip::mdUnzip)) {
        return Fetch::Corrupt;
    }
    bool ok = false;
    archive.goToFirstFile();
    QuaZipFile file(&archive);
    if (file.open(QIODevice::ReadOnly)) {
        const auto inner = file.readAll();
        std::size_t uncompressed{0};
        if (snappy::GetUncompressedLength(inner.constData(), inner.size(), &uncompressed) && uncompressed == expected) {
            ok = snappy::RawUncompress(inner.constData(), inner.size(), reinterpret_cast<char *>(out.data()));
        }
    }
    archive.close();
    return ok ? Fetch::Decoded : Fetch::Corrupt;
}

std::size_t PaintedBlocks::count() const {
    std::size_t n = 0;
    for (const auto & level : byMag) {
        n += level.size();
    }
    return n;
}

bool Scanner::decodePainted(const std::size_t magIndex, const CoordOfCube & cube, std::vector<std::uint64_t> & out) const {
    if (!spec.painted || magIndex >= spec.painted->byMag.size() || spec.painted->byMag[magIndex].count(cube) == 0) {
        return false;
    }
    // copied out under the loader's lock, then decoded without holding it
    const auto compressed = Loader::Controller::singleton().paintedCube(spec.painted->layerId, magIndex, cube);
    const auto voxels = static_cast<std::size_t>(spec.layer.cubeShape.prod());
    std::size_t uncompressed{0};
    if (compressed.empty() || !snappy::GetUncompressedLength(compressed.data(), compressed.size(), &uncompressed)
            || uncompressed != voxels * sizeof(std::uint64_t)) {
        return false;// gone since the scan started (a new annotation), or not a block of this shape
    }
    if (out.size() != voxels) {
        out.assign(voxels, 0);
    }
    return snappy::RawUncompress(compressed.data(), compressed.size(), reinterpret_cast<char *>(out.data()));
}

bool Scanner::readPainted(const CoordOfCube & cube, std::vector<std::uint64_t> & out) {
    return decodePainted(spec.magIndex, cube, out);
}

bool Scanner::overlayPainted(const CoordOfCube & cube, std::vector<std::uint64_t> & voxels, const bool stored) {
    if (!spec.painted) {
        return false;
    }
    const auto & painted = *spec.painted;
    const std::int32_t shape[3]{spec.layer.cubeShape.x, spec.layer.cubeShape.y, spec.layer.cubeShape.z};
    std::int32_t step[3], first[3], last[3];// this block, in magnification-1 voxels
    const auto origin = spec.layer.cube2global(cube);
    const std::int32_t o[3]{origin.x, origin.y, origin.z};
    for (int a = 0; a < 3; ++a) {
        step[a] = stepAlong(spec.layer, a);
        first[a] = o[a];
        last[a] = o[a] + shape[a] * step[a] - 1;
    }
    bool any = false;
    /* Coarsest level first, so that where two levels were both painted the finer one is laid
     * last and shows. The scan's own level is not here: painted, it replaced the block whole
     * before anything was fetched (readPainted). */
    for (std::size_t level = painted.byMag.size(); level-- > 0;) {
        if (level == spec.magIndex || painted.byMag[level].empty() || level >= painted.step.size()) {
            continue;
        }
        const auto & s = painted.step[level];
        std::int32_t span[3], lo[3], hi[3];// that level's blocks covering this one
        for (int a = 0; a < 3; ++a) {
            span[a] = shape[a] * std::max(1, s[a]);
            lo[a] = first[a] / span[a];
            hi[a] = last[a] / span[a];
        }
        for (std::int32_t cz = lo[2]; cz <= hi[2]; ++cz)
        for (std::int32_t cy = lo[1]; cy <= hi[1]; ++cy)
        for (std::int32_t cx = lo[0]; cx <= hi[0]; ++cx) {
            const CoordOfCube other{cx, cy, cz};
            if (!decodePainted(level, other, paintBuffer)) {
                continue;
            }
            if (!any && !stored) {
                std::fill(std::begin(voxels), std::end(voxels), 0);// nothing stored here: background
            }
            any = true;
            const std::int32_t base[3]{cx * span[0], cy * span[1], cz * span[2]};
            std::int32_t from[3], to[3];// this block's voxels it covers
            for (int a = 0; a < 3; ++a) {
                from[a] = std::max(0, (base[a] - o[a] + step[a] - 1) / step[a]);
                to[a] = std::min(shape[a] - 1, (base[a] + span[a] - 1 - o[a]) / step[a]);
            }
            const std::int32_t levelStep[3]{s[0], s[1], s[2]};
            overlayPaintedLevel(voxels, paintBuffer, shape, o, step, base, levelStep, from, to, stored);
        }
    }
    return any;
}

void Scanner::deliver(const CoordOfCube & cube, const Fetch fetched) {
    switch (fetched) {
    case Fetch::Decoded: break;
    case Fetch::Absent: ++cubesAbsent; break;
    case Fetch::Corrupt:
        ++cubesCorrupt;
        if (cubesCorrupt % 100 == 1) {
            qDebug() << "object inventory: block" << cube << "did not decode";
        }
        break;
    }
    const auto stored = fetched == Fetch::Decoded;
    if (overlayPainted(cube, decodeBuffer, stored)) {
        ++cubesPainted;
        ingest(cube, decodeBuffer);
    } else if (stored) {
        ingest(cube, decodeBuffer);
    }
}

void Scanner::ingest(const CoordOfCube & cube, const std::vector<std::uint64_t> & voxels) {
    CubeGeometry geom;
    const auto origin = spec.layer.cube2global(cube);
    geom.origin[0] = origin.x;
    geom.origin[1] = origin.y;
    geom.origin[2] = origin.z;
    geom.shape[0] = spec.layer.cubeShape.x;
    geom.shape[1] = spec.layer.cubeShape.y;
    geom.shape[2] = spec.layer.cubeShape.z;
    for (int a = 0; a < 3; ++a) {
        geom.step[a] = stepAlong(spec.layer, a);
    }
    // physical spacing at the scan magnification, so "nearest the middle" means in tissue
    geom.nmPerVoxel[0] = spec.layer.scale.x;
    geom.nmPerVoxel[1] = spec.layer.scale.y;
    geom.nmPerVoxel[2] = spec.layer.scale.z;

    const auto before = acc.records().size();
    acc.ingestCube(voxels.data(), geom, spec.backgroundId);
    if (acc.records().size() == before && acc.touched().empty()) {
        ++cubesEmpty;
    }
    for (const auto idx : acc.touched()) {
        if (idx < emitted) {
            dirty.insert(static_cast<std::uint32_t>(idx));
        }
    }
}

void Scanner::completeCube(const std::uint64_t code, bool) {
    ++cubesDone;
    attempts.erase(code);
    sweep.complete(code, covers());
    /* A long opening run of missing blocks usually means the magnification is not really
     * there. Usually, not certainly: the walk starts at the volume corner, and a
     * segmentation exported without empty blocks can legitimately have nothing there. So
     * this says so once and carries on, rather than failing the scan — deciding whether the
     * level exists is the probe's job, and it looks at three places spread through the
     * volume instead of one corner. */
    if (!warnedAllAbsent && cubesDone >= ALL_ABSENT_WARN && cubesAbsent == cubesDone) {
        warnedAllAbsent = true;
        emit warning(QObject::tr("The first %1 blocks at %2× are all missing — if the whole scan comes back "
                                 "empty, that magnification probably has no segmentation.")
                     .arg(cubesDone).arg(spec.magnification));
    }
}

void Scanner::reportProgress(const bool force) {
    const auto records = acc.records().size();
    if (cubesDone == reportedDone && records == reportedRecords) {
        return;
    }
    const auto now = QDateTime::currentMSecsSinceEpoch();
    if (!force && now - lastProgressMs < PROGRESS_INTERVAL_MS) {
        return;
    }
    lastProgressMs = now;
    reportedDone = cubesDone;
    reportedRecords = records;
    emit progress(cubesDone, cubesTotal, records);
}

void Scanner::flushDeltas(const bool force) {
    const auto now = QDateTime::currentMSecsSinceEpoch();
    if (!force && now - lastFlushMs < FLUSH_INTERVAL_MS) {
        return;
    }
    lastFlushMs = now;
    const auto & records = acc.records();
    if (!dirty.empty()) {
        std::vector<std::uint32_t> indices(std::begin(dirty), std::end(dirty));
        std::sort(std::begin(indices), std::end(indices));
        std::vector<Record> revisedRecords;
        revisedRecords.reserve(indices.size());
        for (const auto i : indices) {
            revisedRecords.push_back(records[i]);
        }
        dirty.clear();
        emit revised(std::move(indices), std::move(revisedRecords));
    }
    if (records.size() > emitted) {
        std::vector<Record> tail(std::begin(records) + static_cast<std::ptrdiff_t>(emitted), std::end(records));
        const auto first = emitted;
        emitted = records.size();
        emit appended(first, std::move(tail));
    }
}

/* Checkpointing is time-budgeted rather than counted, because the whole file is rewritten
 * every time: a record's position never changes but its contents keep changing, so there is
 * nothing to append. Small files checkpoint often, large ones back off, and the write never
 * takes more than a couple of per cent of the sweep. */
void Scanner::maybeCheckpoint(const bool force) {
    const auto now = QDateTime::currentMSecsSinceEpoch();
    if (!force) {
        if (cubesDone - cubesAtCheckpoint < CHECKPOINT_MIN_CUBES) {
            return;
        }
        if (now - lastCheckpointMs < std::max(CHECKPOINT_MIN_MS, 50 * lastCheckpointCost)) {
            return;
        }
    }
    if (cubesDone == cubesAtCheckpoint && !force) {
        return;
    }
    QElapsedTimer timer;
    timer.start();
    writeCache(false);
    lastCheckpointCost = timer.elapsed();
    lastCheckpointMs = QDateTime::currentMSecsSinceEpoch();
    cubesAtCheckpoint = cubesDone;
}

void Scanner::writeCache(const bool complete) {
    if (spec.cachePath.isEmpty()) {
        return;
    }
    CacheContents c;
    c.records = acc.records();
    c.cursor = sweep.position();
    c.completedAhead = sweep.completedAhead();
    c.cubesDone = cubesDone;
    c.cubesAbsent = cubesAbsent;
    c.cubesEmpty = cubesEmpty;
    c.cubesCorrupt = cubesCorrupt;
    c.scannedAt = QDateTime::currentSecsSinceEpoch();
    c.complete = complete;
    c.truncated = acc.truncated();
    c.painted = readPainting;
    writeCacheFile(spec.cachePath, spec.layer, spec.magnification, c);
}

// -------------------------------------------------------------------------- Inventory

Inventory::Inventory() {
    worker = std::make_unique<Scanner>();
    workerThread.setObjectName("ObjectInventory");
    worker->moveToThread(&workerThread);

    QObject::connect(worker.get(), &Scanner::magsProbed, this, [this](QVector<MagOption> options) {
        // only the sampled flags are taken; the counts were worked out locally
        for (const auto & probed : options) {
            for (auto & known : mags) {
                if (known.mag == probed.mag) {
                    known.sampled = probed.sampled;
                }
            }
        }
        probedThisDataset = true;
        probeInFlight = false;
        if (currentState == State::Probing) {
            setState(State::Idle);
        }
        emit magOptionsChanged();
    });
    QObject::connect(worker.get(), &Scanner::progress, this, [this](quint64 d, quint64 t, quint64 objects) {
        if (doneAtStart == 0 && done == 0) {
            doneAtStart = d;// whatever the cache already had; the rate must not include it
        }
        done = d;
        total = t;
        emit progressChanged(d, t, objects);
    });
    QObject::connect(worker.get(), &Scanner::appended, this, [this](const quint64 first, std::vector<Record> batch) {
        if (first == 0) {
            recs.clear();
            index.clear();
            extrasSync.valid = false;
            scanCount = 0;
            adjusted.clear();// the scan reads the voxels as edited
            liveEdited = false;
        }
        if (first != scanCount) {
            return;// out of step with the worker; the next full start will resynchronise
        }
        /* Added rows are normally off the list while the worker feeds it, but a cancel stops
         * the state at once and the worker's last batch still arrives afterwards — by then
         * they are back. Take them off, append, and put them back after. */
        const bool hadAttached = recs.size() > scanCount;
        detachExtras();
        const auto count = batch.size();
        recs.reserve(recs.size() + count);
        for (auto & r : batch) {
            index.emplace(r.id, recs.size());
            recs.push_back(r);
        }
        scanCount = recs.size();
        if (hadAttached) {
            attachExtras(true);
        } else if (count != 0) {
            emit recordsAppended(first, count);
        }
    });
    QObject::connect(worker.get(), &Scanner::revised, this, [this](std::vector<std::uint32_t> indices, std::vector<Record> updated) {
        if (indices.size() != updated.size() || indices.empty()) {
            return;
        }
        for (std::size_t k = 0; k < indices.size(); ++k) {
            if (indices[k] < scanCount) {// never an added row: the worker does not know of those
                recs[indices[k]] = updated[k];
            }
        }
        emit recordsRevised(indices.front(), indices.back());
    });
    QObject::connect(worker.get(), &Scanner::warning, this, &Inventory::warning);
    /* Recorded whoever did the writing and whatever was selected at the time, which is the
     * point: a false positive removed with the bucket on background never selects anything. */
    // tags and added rows belong to an annotation; a new or reopened one starts without them
    /* Edits keep the rows right as they happen (noteStep()). Every change to painted voxels
     * passes through one of these signals as well: a stroke, fill or erase marks its blocks
     * modified, undo puts evicted blocks back, and opening an annotation supplies its blocks.
     * What an undo step records is accounted for; anything else — an annotation opened, a
     * plugin writing voxels — leaves a list that read the painting before it out of date. */
    auto & loader = Loader::Controller::singleton();
    const auto painting = [this](const std::size_t layerId) {
        if (layerId == Segmentation::singleton().layerId && !UndoStack::singleton().recording()) {
            markStale();
        }
    };
    QObject::connect(&loader, &Loader::Controller::markCubeAsModifiedSignal, this, painting);
    QObject::connect(&loader, &Loader::Controller::snappyCacheSupplySnappySignal, this, painting);
    QObject::connect(&loader, &Loader::Controller::snappyCacheReplaceSignal, this, painting);
    QObject::connect(&UndoStack::singleton(), &UndoStack::stepClosing, this, &Inventory::noteStep, Qt::DirectConnection);
    QObject::connect(&Annotation::singleton(), &Annotation::clearedAnnotation, this, [this](){
        if (listPainted) {
            markStale();// the painting the list read has just gone
        }
        /* The edits went with the annotation, so the rows go back to what the scan read.
         * Kept, an object the last annotation erased went on reading erased, hidden by "hide
         * erased", and the next annotation's edits were added on top. */
        revertEditedRows();
        const bool had = !tags.empty() || !extras.empty();
        tags.clear();
        extras.clear();
        attachExtras();
        if (had) {
            emit tagsChanged();
        }
        /* Visited, painted, erased and skeleton marks are the annotation's too. Kept, they
         * carried over into the next one — keyed by id, so on another crop "hide visited"
         * hid objects nobody had looked at, and saving wrote them into it. An annotation
         * being opened puts its own back (importStateJson) after this. */
        if (!flags.empty()) {
            flags.clear();
            emit flagsChanged();
        }
        skeletonTimer.start();// whatever skeleton the next annotation brings
    });
    /* Which objects carry a node changes with every node placed, moved onto another object
     * or deleted, and every tree deleted or merged: refreshed shortly after any of them. */
    skeletonTimer.setSingleShot(true);
    skeletonTimer.setInterval(300);
    QObject::connect(&skeletonTimer, &QTimer::timeout, this, &Inventory::refreshSkeletonFlags);
    auto & skeleton = Skeletonizer::singleton();
    const auto skeletonChanged = [this](){ skeletonTimer.start(); };
    QObject::connect(&skeleton, &Skeletonizer::nodeAddedSignal, this, skeletonChanged);
    QObject::connect(&skeleton, &Skeletonizer::nodeChangedSignal, this, skeletonChanged);
    QObject::connect(&skeleton, &Skeletonizer::nodeRemovedSignal, this, skeletonChanged);
    QObject::connect(&skeleton, &Skeletonizer::treeChangedSignal, this, skeletonChanged);
    QObject::connect(&skeleton, &Skeletonizer::treeRemovedSignal, this, skeletonChanged);
    QObject::connect(&skeleton, &Skeletonizer::resetData, this, skeletonChanged);
    QObject::connect(worker.get(), &Scanner::completeness, this, [this](const bool everyObject) { scanFoundAll = everyObject; });
    QObject::connect(worker.get(), &Scanner::finished, this, [this](State outcome, QString detail) {
        if (outcome == State::Complete) {
            timestamp = QDateTime::currentDateTime();
            /* Added rows for objects a scan has just shown are gone. An edit that empties
             * one leaves it at none, which is right until a scan; an undo after the scan
             * that took it away left it as it was (ChangesSide). Kept, they were saved into
             * the annotation and the walk stopped on empty space. Only a scan at 1× that read
             * the painting as it is now and every block, so that one it did not find has no
             * voxel left: a coarser one misses small objects by design. */
            if (scanFoundAll && mag == 1 && !fromAnnotation && !paintedSince && !extras.empty()) {
                extras.eraseIf([this](const Record & e){ return !scanRowOf(e.id); });
            }
        }
        scanFoundAll = false;
        setState(outcome, detail);
        attachExtras();// the worker is done appending, so the added rows can go back on
        if (!detail.isEmpty()) {
            emit warning(detail);
        }
    });

    /* Every argument of a signal that crosses to the worker thread has to be a type Qt can
     * queue, and it goes by the *name* moc recorded, not the type behind it — "std::size_t"
     * is not a name Qt knows even though it is an unsigned long. Getting that wrong drops
     * the call at emit time with a warning that is easy to miss, which is how the scan came
     * to run, report its progress, and hand over none of what it found. Checked here so the
     * next one says so at startup. */
    for (const auto * mop : {&Scanner::staticMetaObject, &Inventory::staticMetaObject}) {
    const auto & mo = *mop;
    for (int i = mo.methodOffset(); i < mo.methodCount(); ++i) {
        const auto method = mo.method(i);
        if (method.methodType() != QMetaMethod::Signal && method.methodType() != QMetaMethod::Slot) {
            continue;
        }
        for (int a = 0; a < method.parameterCount(); ++a) {
            if (method.parameterType(a) == QMetaType::UnknownType) {
                const auto types = method.parameterTypes();
                qWarning() << "object inventory:" << method.methodSignature() << "argument"
                           << (a < types.size() ? types.at(a) : QByteArray{"?"})
                           << "has no metatype and cannot cross threads";
            }
        }
    }
    }

    workerThread.start();
}

void Inventory::suspend() {
    if (!workerThread.isRunning()) {
        return;// a blocking call into a thread with no event loop would never come back
    }
    QMetaObject::invokeMethod(worker.get(), "cancel", Qt::BlockingQueuedConnection);
    workerThread.quit();
    workerThread.wait();
}

void Inventory::setState(const State s, const QString & detail) {
    currentDetail = detail;
    if (currentState == s) {
        return;
    }
    currentState = s;
    emit stateChanged(s);
}

std::optional<std::size_t> Inventory::indexOfId(const std::uint64_t id) const {
    const auto it = index.find(id);
    return it == std::end(index) ? std::nullopt : std::optional<std::size_t>{it->second};
}

std::optional<Coordinate> Inventory::jumpTargetOf(const std::uint64_t id) const {
    if (const auto i = indexOfId(id); i && *i < recs.size()) {
        return Coordinate{recs[*i].rep[0], recs[*i].rep[1], recs[*i].rep[2]};
    }
    return std::nullopt;
}

bool Inventory::layerUsable(QString & why) const {
    const auto layerId = Segmentation::singleton().layerId;
    if (layerId >= Dataset::datasets.size()) {
        why = tr("no segmentation layer is loaded");
        return false;
    }
    return sweepable(Dataset::datasets[layerId], why);
}

std::size_t Inventory::cubeBudget() const {
    const auto layerId = Segmentation::singleton().layerId;
    const auto local = layerId < Dataset::datasets.size() && Dataset::datasets[layerId].url.scheme() == "file";
    QSettings settings;
    /* Remote blocks cost bandwidth, local ones cost only disk, so the local budget buys a
     * whole magnification level of recall for nothing anyone is waiting on. */
    return settings.value(local ? "objectInventoryLocalCubeBudget" : "objectInventoryCubeBudget",
                          local ? 96000 : 12000).toULongLong();
}

int Inventory::autoMag() const {
    const auto budget = cubeBudget();
    auto sorted = mags;
    // finest first, so the answer is the most detail the budget allows
    std::sort(std::begin(sorted), std::end(sorted), [](const MagOption & a, const MagOption & b) { return a.mag < b.mag; });
    /* A level where a sample was found is preferred, but one where none was is still
     * offered: a sparse segmentation can easily have nothing at any of the sampled blocks
     * while being full of objects elsewhere, and refusing on that evidence is how a scan
     * came to do nothing at all on a volume that had plenty to find. */
    for (const auto requireSample : {true, false}) {
        for (const auto & option : sorted) {
            if ((option.sampled || !requireSample) && option.cubes <= budget) {
                return option.mag;
            }
        }
    }
    int coarsest = 0;// nothing fits the budget; the coarsest is the least bad, and it is reported
    for (const auto & option : mags) {
        coarsest = std::max(coarsest, option.mag);
    }
    return coarsest;
}

QString Inventory::cachePathFor(const int magnification) const {
    const auto layerId = Segmentation::singleton().layerId;
    if (layerId >= Dataset::datasets.size()) {
        return {};
    }
    const auto key = cacheKeyFor(Dataset::datasets[layerId], magnification);
    const auto hash = QCryptographicHash::hash(key.toUtf8(), QCryptographicHash::Sha1).toHex();
    return cacheDir() + "/" + QString::fromLatin1(hash) + ".knoinv";
}

void Inventory::buildMagOptions() {
    mags.clear();
    const auto layerId = Segmentation::singleton().layerId;
    if (layerId >= Dataset::datasets.size()) {
        return;
    }
    const auto & layer = Dataset::datasets[layerId];
    for (int mag = std::max(1, layer.lowestAvailableMag); mag <= std::max(1, layer.highestAvailableMag); mag *= 2) {
        const auto magIndex = static_cast<std::size_t>(std::lround(std::log2(mag)));
        if (layer.scales.size() <= magIndex) {
            continue;// no voxel size declared for this level, so its coordinates are meaningless
        }
        MagOption option;
        option.mag = mag;
        option.magIndex = magIndex;
        option.cubes = cubesFor(layer, magIndex);
        option.estBytes = option.cubes * BYTES_PER_CUBE_GUESS;
        mags.push_back(option);
    }
}

void Inventory::probe() {
    QString why;
    if (!layerUsable(why)) {
        setState(State::Unsupported, why);
        return;
    }
    if (probeInFlight) {
        return;// already asked
    }
    const auto & layer = Dataset::datasets[Segmentation::singleton().layerId];
    probeInFlight = true;
    /* Over a list, its state stays: probing ended in Idle, so a complete list reloaded from
     * the cache read as unfinished once the tab was shown. The watershed then warned that its
     * new ids might clash, and undo stopped giving erased objects their rows back. */
    if (recs.empty()) {
        setState(State::Probing);
    }
    // the block under the crosshair is the likeliest in the volume to hold something
    const auto nearby = ::state->viewerState != nullptr ? ::state->viewerState->currentPosition : Coordinate{-1, -1, -1};
    QMetaObject::invokeMethod(worker.get(), "probeMags", Qt::QueuedConnection,
                              Q_ARG(Dataset, layer), Q_ARG(int, layer.lowestAvailableMag),
                              Q_ARG(int, layer.highestAvailableMag), Q_ARG(Coordinate, nearby));
}

void Inventory::startScan(const int requested) {
    QString why;
    if (!layerUsable(why)) {
        setState(State::Unsupported, why);
        emit warning(why);
        return;
    }
    if (mags.empty()) {
        buildMagOptions();// needs no network, so the scan never waits on one
        emit magOptionsChanged();
    }
    pendingScanMag = -1;
    const auto chosen = requested != 0 ? requested : autoMag();
    if (chosen == 0) {
        /* Not necessarily an error: a dataset can have no stored segmentation at all, with
         * every label living in the annotation instead. Say which, because the two call for
         * completely different things from the reader. */
        const auto message = tr("this dataset declares no magnifications to scan.");
        setState(State::Failed, message);
        emit warning(message);
        return;
    }
    const auto found = std::find_if(std::begin(mags), std::end(mags),
                                    [chosen](const MagOption & o) { return o.mag == chosen; });
    if (found == std::end(mags)) {
        const auto message = tr("This dataset does not declare magnification %1.").arg(chosen);
        setState(State::Failed, message);
        emit warning(message);
        return;
    }
    if (!found->sampled) {
        // worth saying, but not worth refusing over — see autoMag()
        emit warning(tr("Nothing was found in the blocks sampled at %1×, which is normal for a sparse "
                        "segmentation. Scanning anyway.").arg(chosen));
    }
    // by value: what follows emits, and an iterator into a QVector is not worth trusting across that
    const MagOption option = *found;
    if (option.cubes > cubeBudget()) {
        emit warning(tr("Scanning at %1× means %2 blocks, past the %3 the budget allows — this will take a while.")
                     .arg(chosen).arg(option.cubes).arg(cubeBudget()));
    }

    /* Announced first. Everything below — pruning the cache directory, clearing the list,
     * reading settings — happens on this thread, and until the state changed the button
     * still said "Scan", so a click looked like it had been ignored. */
    setState(State::Scanning);
    pruneCache();
    mag = chosen;
    fromAnnotation = false;
    partial = false;
    paintedSince = false;
    recs.clear();
    index.clear();
    extrasSync.valid = false;
    scanCount = 0;// the added rows wait for the scan to stop; see attachExtras()
    warnedTruncated = false;
    done = total = 0;
    /* Said now rather than when the worker's first batch arrives: until then the table would
     * still be indexing rows of a list that has just been emptied. */
    emit recordsAppended(0, 0);

    QSettings settings;
    ScanSpec spec;
    spec.layer = atMag(Dataset::datasets[Segmentation::singleton().layerId], option.magIndex);
    spec.layerId = Segmentation::singleton().layerId;
    spec.magIndex = option.magIndex;
    spec.magnification = chosen;
    spec.backgroundId = Segmentation::singleton().getBackgroundId();
    spec.idCap = settings.value("objectInventoryIdCap", 500000).toULongLong();
    spec.maxInFlight = settings.value("objectInventoryMaxInFlight", 4).toInt();
    spec.cachePath = cachePathFor(chosen);
    spec.painted = paintedBlocks();
    listPainted = spec.painted != nullptr;

    scanClock.start();
    doneAtStart = 0;// set from the first progress report, which carries the resumed count
    QMetaObject::invokeMethod(worker.get(), "startScan", Qt::QueuedConnection, Q_ARG(objinv::ScanSpec, spec));
}

void Inventory::pause() {
    if (currentState != State::Scanning) {
        return;
    }
    setState(State::Paused);
    QMetaObject::invokeMethod(worker.get(), "setPaused", Qt::QueuedConnection, Q_ARG(bool, true));
}

void Inventory::resume() {
    if (!resumable()) {
        return;// the blocks already read would disagree with the painting now; scan() instead
    }
    if (currentState == State::Paused) {
        setState(State::Scanning);
        QMetaObject::invokeMethod(worker.get(), "setPaused", Qt::QueuedConnection, Q_ARG(bool, false));
    } else if (currentState == State::Stalled || (partial && currentState == State::Idle)) {
        startScan(mag);// the cache still holds the cursor, so this continues rather than restarts
    }
}

bool Inventory::resumable() const {
    return !paintedSince
            && (currentState == State::Paused || currentState == State::Stalled || (partial && currentState == State::Idle));
}

/* What came from the painting goes with it: the rows added for objects it made (a split's
 * pieces), the watershed's tags, the painted and erased marks, and the rows edits adjusted,
 * which go back to what the scan read. A list that read the painting is out of date. Visited
 * marks are the user's review rather than the painting's, and stay, as do skeleton marks,
 * which follow the skeleton. Before, all of it stayed: the pieces were listed, saved and
 * walked to though nothing of them was left. */
void Inventory::segmentationDropped() {
    if (listPainted) {
        markStale();
    }
    revertEditedRows();
    const bool hadTags = !tags.empty();
    tags.clear();
    extras.clear();
    attachExtras();
    if (hadTags) {
        emit tagsChanged();
    }
    bool flagsDropped = false;
    for (auto it = std::begin(flags); it != std::end(flags);) {
        const auto kept = static_cast<quint8>(it->second & ~(Flag::Painted | Flag::Overwritten));
        flagsDropped = flagsDropped || kept != it->second;
        if (kept == 0) {
            it = flags.erase(it);
        } else {
            it->second = kept;
            ++it;
        }
    }
    if (flagsDropped) {
        emit flagsChanged();
    }
}

void Inventory::revertEditedRows() {
    std::size_t lo = recs.size(), hi = 0;
    if (!scanOwnsRows()) {
        for (const auto & [id, a] : adjusted) {
            if (const auto row = scanRowOf(id)) {
                recs[*row] = a.base;
                lo = std::min(lo, *row);
                hi = std::max(hi, *row);
            }
        }
        adjusted.clear();
        liveEdited = false;
    }
    if (lo <= hi) {
        emit recordsRevised(lo, hi);
    }
}

void Inventory::markStale() {
    if (!paintedSince) {
        paintedSince = true;
        emit staleChanged();
    }
}

void Inventory::cancel() {
    if (currentState != State::Scanning && currentState != State::Paused) {
        return;
    }
    QMetaObject::invokeMethod(worker.get(), "cancel", Qt::QueuedConnection);
    setState(State::Idle);
    attachExtras();
}

void Inventory::scan(const int requested, QWidget * const parent) {
    QString why;
    if (!layerUsable(why)) {
        scanAnnotation(parent, why);// nothing to sweep: the annotation is all there is
        return;
    }
    if (mags.empty()) {
        buildMagOptions();
        emit magOptionsChanged();
    }
    const auto chosen = requested != 0 ? requested : autoMag();
    if (chosen == 0) {
        scanAnnotation(parent, tr("this dataset declares no magnifications to scan"));
        return;
    }
    // from scratch: left in place, the cache would hand back the last list instead
    QMetaObject::invokeMethod(worker.get(), "cancel", Qt::BlockingQueuedConnection);
    if (const auto path = cachePathFor(chosen); !path.isEmpty()) {
        QFile::remove(path);
    }
    acceptFrom = 0;// it reads the voxels as every step in the history left them
    startScan(chosen);
}

std::shared_ptr<const PaintedBlocks> Inventory::paintedBlocks() {
    const auto layerId = Segmentation::singleton().layerId;
    if (layerId >= Dataset::datasets.size()) {
        return nullptr;
    }
    auto painted = std::make_shared<PaintedBlocks>();
    painted->layerId = layerId;
    {
        // flushes the blocks painted while resident into the cache first, so they count too
        const auto guard = Loader::Controller::singleton().getAllModifiedCubes(layerId);
        painted->byMag.resize(guard.cubes.size());
        for (std::size_t level = 0; level < guard.cubes.size(); ++level) {
            for (const auto & entry : guard.cubes[level]) {
                painted->byMag[level].insert(entry.first);
            }
        }
    }
    if (painted->count() == 0) {
        return nullptr;
    }
    const auto & layer = Dataset::datasets[layerId];
    for (std::size_t level = 0; level < painted->byMag.size(); ++level) {
        const auto at = atMag(layer, level);
        painted->step.push_back({stepAlong(at, 0), stepAlong(at, 1), stepAlong(at, 2)});
    }
    return painted;
}

void Inventory::onDatasetChanged() {
    /* Cancelled and waited for, then its last batches taken in, before the list is cleared:
     * queued, they used to arrive after the new layer's list was loaded and were written into
     * it — another layer's records under this one's ids. */
    if (workerThread.isRunning()) {// after suspend() there is no event loop to wait on
        QMetaObject::invokeMethod(worker.get(), "cancel", Qt::BlockingQueuedConnection);
        QCoreApplication::sendPostedEvents(this, QEvent::MetaCall);
    }
    /* Edits since the scan live only in these rows; the cache below was written before them.
     * The list it loads is then out of date, and the undo history's changes no longer apply
     * to it (rowsEpoch, ChangesSide). */
    const bool hadEdits = liveEdited && !recs.empty();
    ++rowsEpoch;
    acceptFrom = rowsEpoch;
    if (const auto layerId = Segmentation::singleton().layerId; layerId < Dataset::datasets.size()) {
        const auto & layer = Dataset::datasets[layerId];
        const auto identity = QString("%1 %2 %3").arg(layerId).arg(layer.url.toString(), layer.experimentname);
        if (identity != datasetIdentity) {
            datasetIdentity = identity;
            ++datasetSerial;
        }
    }
    liveEdited = false;
    recs.clear();
    index.clear();
    extrasSync.valid = false;
    scanCount = 0;
    adjusted.clear();
    mags.clear();
    probedThisDataset = false;
    probeInFlight = false;
    pendingScanMag = -1;
    fromAnnotation = false;
    partial = false;
    paintedSince = false;
    listPainted = false;
    mag = 0;
    done = total = 0;
    timestamp = {};
    setState(State::Idle);
    emit magOptionsChanged();
    emit recordsAppended(0, 0);
    QString why;
    if (layerUsable(why)) {
        buildMagOptions();
        emit magOptionsChanged();
        loadCache();// local, cheap, and tells the user a list already exists
        if (hadEdits && !recs.empty()) {
            liveEdited = true;
            listPainted = true;
            markStale();
        }
    } else {
        setState(State::Unsupported, why);
    }
    attachExtras();
}

bool Inventory::datasetHasSegmentation() const {
    return std::any_of(std::begin(mags), std::end(mags), [](const MagOption & o){ return o.sampled; });
}

void Inventory::scanAnnotation(QWidget * const parent, const QString & why) {
    const auto layerId = Segmentation::singleton().layerId;
    if (layerId >= Dataset::datasets.size() || !Dataset::datasets[layerId].isOverlay()) {
        emit warning(tr("No segmentation layer is loaded."));
        return;
    }
    const auto & layer = Dataset::datasets[layerId];
    const auto voxels = static_cast<std::size_t>(layer.cubeShape.prod());
    const auto expected = voxels * sizeof(std::uint64_t);

    /* Holds the loader's cache for the duration, which stalls block loading — so it runs
     * behind a modal dialog, where nothing is browsing anyway, the way mesh generation
     * does the same walk. */
    const auto guard = Loader::Controller::singleton().getAllModifiedCubes(layerId);
    const auto & byMag = guard.cubes;
    std::size_t total = 0;
    for (const auto & set : byMag) {
        total += set.size();
    }
    if (total == 0) {
        const auto message = tr("Nothing to list: %1, and this annotation has painted nothing yet.").arg(why);
        setState(State::Failed, message);
        emit warning(message);
        return;
    }
    partial = false;
    paintedSince = false;
    listPainted = true;
    annotationOnlyWhy = why;

    QSettings settings;
    Accumulator acc;
    acc.setIdCap(settings.value("objectInventoryIdCap", 500000).toULongLong());
    const auto background = Segmentation::singleton().getBackgroundId();
    std::vector<std::uint64_t> buffer(voxels, 0);

    /* The guard holds the painted cache's lock while the dialog below pumps events, and an
     * autosave fired from in there asks the loader to flush into that same cache, which waits
     * for the lock this thread holds: a hang. The autosave is skipped instead and comes round
     * again at its next interval. */
    const QSignalBlocker noAutosave(Annotation::singleton().autoSaveTimer);
    QProgressDialog progress(tr("Reading the annotation…"), tr("Cancel"), 0, static_cast<int>(total), parent);
    progress.setWindowModality(Qt::ApplicationModal);
    progress.setMinimumDuration(400);
    int donePieces = 0;
    bool cancelled = false;

    for (std::size_t magIndex = 0; magIndex < byMag.size() && !cancelled; ++magIndex) {
        const auto atThisMag = atMag(layer, magIndex);
        CubeGeometry geom;
        geom.shape[0] = layer.cubeShape.x;
        geom.shape[1] = layer.cubeShape.y;
        geom.shape[2] = layer.cubeShape.z;
        for (int a = 0; a < 3; ++a) {
            geom.step[a] = stepAlong(atThisMag, a);
        }
        geom.nmPerVoxel[0] = atThisMag.scale.x;
        geom.nmPerVoxel[1] = atThisMag.scale.y;
        geom.nmPerVoxel[2] = atThisMag.scale.z;

        for (const auto & entry : byMag[magIndex]) {
            progress.setValue(donePieces++);
            QCoreApplication::processEvents(QEventLoop::AllEvents, 5);// the dialog is modal: only Cancel can be clicked
            if (progress.wasCanceled()) {
                cancelled = true;
                break;
            }
            std::size_t uncompressed{0};
            if (!snappy::GetUncompressedLength(entry.second.data(), entry.second.size(), &uncompressed)
                    || uncompressed != expected
                    || !snappy::RawUncompress(entry.second.data(), entry.second.size(),
                                              reinterpret_cast<char *>(buffer.data()))) {
                continue;// a block that will not decode tells us nothing; skip it
            }
            const auto origin = atThisMag.cube2global(entry.first);
            geom.origin[0] = origin.x;
            geom.origin[1] = origin.y;
            geom.origin[2] = origin.z;
            acc.ingestCube(buffer.data(), geom, background);
        }
    }
    progress.setValue(static_cast<int>(total));

    recs = acc.records();

    extrasSync.valid = false;
    adoptScanRecords();
    mag = 1;// annotation cubes carry their own magnification; the list is in mag-1 coordinates
    done = total;
    this->total = total;
    timestamp = QDateTime::currentDateTime();
    fromAnnotation = true;
    acceptFrom = 0;// read from the voxels as every step in the history left them
    setState(cancelled ? State::Idle : State::Complete, {});
    emit recordsAppended(0, recs.size());
    attachExtras();// after: an id the annotation scan found is shown from the scan
    emit progressChanged(done, this->total, recs.size());
    if (acc.truncated()) {
        emit warning(tr("Stopped at %1 objects — raise the ceiling to list more.").arg(recs.size()));
    }
}

Inventory::Erased Inventory::replaceOne(const quint64 soid, const quint64 to, QWidget * const parent) {
    const auto at = indexOfId(soid);
    if (!at) {
        emit warning(tr("That object is not in the list."));
        return {};
    }
    const auto layerId = Segmentation::singleton().layerId;
    if (layerId >= Dataset::datasets.size()) {
        return {};
    }
    const auto & layer = Dataset::datasets[layerId];
    const auto background = Segmentation::singleton().getBackgroundId();
    const bool erasing = to == background;
    if (soid == background) {
        emit warning(erasing ? tr("That is the background id; there is nothing to erase.")
                             : tr("That is the background id; there is nothing to reassign."));
        return {};
    }
    const auto record = recs[*at];// by value: the walk below moves the crosshair and loads blocks
    /* The stored box is in coarse voxels at the scan magnification: bboxMax is the *origin*
     * of the last one, so the object runs up to step - 1 voxels past it on each high face.
     * And downsampling can drop a thin rim entirely, so one more coarse voxel on every side.
     * Only voxels carrying this id are touched, so a box a little too big costs a few reads
     * and nothing else, where one too small leaves a slab of the object behind. */
    const auto step = std::max(1, mag);
    const auto & bound = layer.boundary;
    const Coordinate first{std::max(0, record.bboxMin[0] - step), std::max(0, record.bboxMin[1] - step),
                           std::max(0, record.bboxMin[2] - step)};
    const Coordinate last{std::min(bound.x - 1, record.bboxMax[0] + 2 * step - 1),
                          std::min(bound.y - 1, record.bboxMax[1] + 2 * step - 1),
                          std::min(bound.z - 1, record.bboxMax[2] + 2 * step - 1)};

    const auto cubeExtent = layer.scaleFactor.componentMul(layer.cubeShape);
    const auto cubeBegin = layer.global2cube(first);
    const auto cubeEnd = layer.global2cube(last) + 1;
    const auto blocks = static_cast<int>(std::max(1, (cubeEnd.x - cubeBegin.x))
                                       * std::max(1, (cubeEnd.y - cubeBegin.y))
                                       * std::max(1, (cubeEnd.z - cubeBegin.z)));

    const UndoScope undoScope(erasing ? tr("Erase object %1").arg(soid) : tr("Reassign object %1 to %2").arg(soid).arg(to));
    // an autosave would save the object half erased, so it waits
    const QSignalBlocker noAutosave(Annotation::singleton().autoSaveTimer);
    QProgressDialog progress(erasing ? tr("Erasing object %1…").arg(soid) : tr("Reassigning object %1 to %2…").arg(soid).arg(to),
                             tr("Cancel"), 0, blocks, parent);
    progress.setWindowModality(Qt::ApplicationModal);
    progress.setMinimumDuration(400);
    const LabelOnlyLoading labelOnly;// the image data is irrelevant here

    /* The blocks the box touches, visited a supercube at a time (blocktour.h), each move
     * fetching only those blocks (Loader::CubeFilter). Moving to each block in turn, as this
     * used to, made the loader fill the whole M³ supercube around every one: an object
     * lying across a block seam, two blocks per axis, cost hundreds of blocks of which it
     * needed eight. The crosshair never moves; only the loader does, and it is sent back at the end. */
    const int extentA[3]{static_cast<int>(cubeExtent.x), static_cast<int>(cubeExtent.y), static_cast<int>(cubeExtent.z)};
    std::vector<blocktour::Block> needed;
    for (int cz = cubeBegin.z; cz < cubeEnd.z; ++cz)
    for (int cy = cubeBegin.y; cy < cubeEnd.y; ++cy)
    for (int cx = cubeBegin.x; cx < cubeEnd.x; ++cx) {
        needed.push_back({cx, cy, cz});
    }
    const auto regionOf = [&](const blocktour::Block & b){
        const auto cubeFirst = layer.cube2global(CoordOfCube{b[0], b[1], b[2]});
        const auto cubeLast = cubeFirst + cubeExtent - 1;
        return std::make_pair(Coordinate{std::max(first.x, cubeFirst.x), std::max(first.y, cubeFirst.y), std::max(first.z, cubeFirst.z)},
                              Coordinate{std::min(last.x, cubeLast.x), std::min(last.y, cubeLast.y), std::min(last.z, cubeLast.z)});
    };
    const auto resident = [&](const blocktour::Block & b){
        const auto region = regionOf(b);
        return regionCubeResidency(region.first, region.second).second.empty();
    };
    /* Input is let through once the dialog is up, so that Cancel can be clicked — excluded
     * throughout, the click waited until the erase was over. The dialog is application modal
     * then, so Cancel is all that input can reach. Before it shows — 400 ms, or longer — input
     * waits: it went to the main window, where ⌘Z undid a step in the middle of this one,
     * and . or , moved the loader off the blocks being erased. */
    const auto pump = [&progress](const int ms){
        QCoreApplication::processEvents(progress.isVisible() ? QEventLoop::AllEvents : QEventLoop::ExcludeUserInputEvents, ms);
    };
    const auto awaitMove = [&](){
        // the loader needs a moment; asked again afterwards rather than assumed
        QElapsedTimer waited;
        waited.start();
        while (!Loader::Controller::singleton().isFinished() && waited.elapsed() < 30000) {
            pump(20);
            if (progress.wasCanceled()) {
                return false;
            }
        }
        return true;
    };

    std::size_t erased = 0, missing = 0;
    int visited = 0;
    /* A move still under way — a pan just before, or the last object's tour — may be evicting
     * blocks that look resident now, and a write into one of those is lost with it. */
    bool cancelled = !awaitMove();
    // what is in memory already — usually all of it, since the list brings you to the object
    std::vector<blocktour::Block> elsewhere;
    for (const auto & b : needed) {
        if (cancelled) {
            break;
        }
        if (resident(b)) {
            ++visited;
            const auto region = regionOf(b);
            erased += processRegionReplacing(region.first, region.second, soid, to);
        } else {
            elsewhere.push_back(b);
        }
    }
    /* The rest, a supercube at a time, each window slid as close to the view as it can go
     * while still holding its blocks, so that as little of the view as possible is evicted
     * and fetched again when the loader is sent back. */
    const auto M = std::max(1, ::state->M);
    const auto here = layer.global2cube(::state->viewerState->currentPosition);
    auto tour = blocktour::plan(elsewhere, M, extentA);
    for (auto & window : tour) {
        blocktour::Block nearer;
        if (blocktour::centreNearest(window.blocks, {here.x, here.y, here.z}, M, extentA, nearer)) {
            window.centre = nearer;
        }
    }
    for (const auto & window : tour) {
        if (cancelled) {
            break;
        }
        progress.setValue(visited);
        pump(5);
        if (progress.wasCanceled()) {
            cancelled = true;
            break;
        }
        if (!std::all_of(std::begin(window.blocks), std::end(window.blocks), resident)) {
            auto only = std::make_shared<std::unordered_set<CoordOfCube>>();
            for (const auto & b : window.blocks) {
                only->insert(CoordOfCube{b[0], b[1], b[2]});
            }
            const auto centre = layer.cube2global(CoordOfCube{window.centre[0], window.centre[1], window.centre[2]}) + cubeExtent / 2;
            Loader::Controller::singleton().startLoading(centre, USERMOVE_NEUTRAL, {}, std::move(only));
            if (!awaitMove()) {
                cancelled = true;
                break;
            }
        }
        for (const auto & b : window.blocks) {
            ++visited;
            if (!resident(b)) {
                ++missing;
                continue;
            }
            const auto region = regionOf(b);
            erased += processRegionReplacing(region.first, region.second, soid, to);
        }
    }
    progress.setValue(blocks);
    /* Every block of the box was walked and every voxel of the object in it erased. Said so
     * the step can take the row to none without reading the box again when it closes: by then
     * the loader is on its way back, and a block of the box the erase did not change may be
     * gone from memory. The row then kept a few voxels on a coarse list, instead of "erased". */
    if (!cancelled && missing == 0) {
        setLeftNothing({soid}, first, last);
    }
    // labelOnly sends the loader back around the user on the way out, if it moved

    return {erased, missing, cancelled, true};
}

bool Inventory::eraseObject(const quint64 soid, QWidget * const parent) {
    return eraseObjects({soid}, parent);
}

bool Inventory::eraseObjects(const std::vector<quint64> & soids, QWidget * const parent) {
    return replaceObjects(soids, Segmentation::singleton().getBackgroundId(), parent);
}

bool Inventory::reassignObjects(const std::vector<quint64> & soids, const quint64 to, QWidget * const parent) {
    std::vector<quint64> others;// a label that is `to` already has nothing to change
    std::copy_if(std::begin(soids), std::end(soids), std::back_inserter(others), [to](const quint64 id){ return id != to; });
    if (others.empty()) {
        emit warning(tr("Object %1 has that id already.").arg(to));
        return false;
    }
    return replaceObjects(others, to, parent);
}

bool Inventory::replaceObjects(const std::vector<quint64> & soids, const quint64 to, QWidget * const parent) {
    if (soids.empty()) {
        return false;
    }
    const bool erasing = to == Segmentation::singleton().getBackgroundId();
    /* The step each walk opens collapses into this one (UndoScope nests), and the autosave
     * is held between walks as well as during them: a save then would keep half the set.
     * What the walks say they left nothing of is for this step: cleared once it has closed. */
    const auto forThisStep = qScopeGuard([this](){ clearLeftNothing(); });
    const auto n = static_cast<int>(soids.size());
    const UndoScope undoScope(erasing ? (n == 1 ? tr("Erase object %1").arg(soids.front()) : tr("Erase %n labels", "", n))
                                      : (n == 1 ? tr("Reassign object %1 to %2").arg(soids.front()).arg(to)
                                                : tr("Reassign %n labels to %1", "", n).arg(to)));
    const QSignalBlocker noAutosave(Annotation::singleton().autoSaveTimer);
    // one for the whole set, so the view is reloaded once, after the last label (LabelOnlyLoading)
    const LabelOnlyLoading labelOnly;
    Erased total;
    std::size_t walked = 0;
    for (const auto soid : soids) {
        const auto one = replaceOne(soid, to, parent);
        total.voxels += one.voxels;
        total.missing += one.missing;
        total.ran |= one.ran;
        walked += one.ran ? 1 : 0;
        if (one.cancelled) {
            total.cancelled = true;
            break;
        }
    }
    if (!total.ran) {
        return false;// replaceOne() said why
    }
    const auto what = n == 1 ? tr("object %1").arg(soids.front()) : tr("%n labels", "", n);
    if (erasing) {
        if (total.missing != 0) {
            // never silently: a skipped block means part of the object is still there
            emit warning(tr("Erased %1 voxels of %2, but %3 block(s) would not load and were skipped — "
                            "some of it may remain.").arg(total.voxels).arg(what).arg(total.missing));
        } else if (total.cancelled) {
            emit warning(n == 1
                         ? tr("Cancelled after erasing %1 voxels of %2. What was erased is kept.").arg(total.voxels).arg(what)
                         : tr("Cancelled during label %1 of %2, after erasing %3 voxels. What was erased is kept.")
                           .arg(walked).arg(n).arg(total.voxels));
        } else {
            emit warning(tr("Erased %1 voxels of %2.").arg(total.voxels).arg(what));
        }
    } else if (total.missing != 0) {
        emit warning(tr("Reassigned %1 voxels of %2 to %3, but %4 block(s) would not load and were skipped — "
                        "some of it may still have its old id.").arg(total.voxels).arg(what).arg(to).arg(total.missing));
    } else if (total.cancelled) {
        emit warning(n == 1
                     ? tr("Cancelled after reassigning %1 voxels of %2 to %3. What was reassigned is kept.").arg(total.voxels).arg(what).arg(to)
                     : tr("Cancelled during label %1 of %2, after reassigning %3 voxels to %4. What was reassigned is kept.")
                       .arg(walked).arg(n).arg(total.voxels).arg(to));
    } else {
        emit warning(tr("Reassigned %1 voxels of %2 to %3.").arg(total.voxels).arg(what).arg(to));
    }
    return total.voxels != 0;
}

void Inventory::ensureProbed() {
    /* Not over a scan that exists, running or not: probing ends in Idle, which took a paused
     * scan's Resume away, and a stalled one's, and left the worker paused for good. */
    if (probedThisDataset || probeInFlight || currentState == State::Probing || currentState == State::Scanning
            || currentState == State::Paused || currentState == State::Stalled) {
        return;
    }
    probe();
}

/* Whatever a previous session left behind, without doing any network work. Tries the
 * levels that could plausibly have been used, finest first, and takes the first hit. */
void Inventory::loadCache() {
    const auto layerId = Segmentation::singleton().layerId;
    if (layerId >= Dataset::datasets.size()) {
        return;
    }
    const auto & layer = Dataset::datasets[layerId];
    for (int candidate = 1; candidate <= std::max(1, layer.highestAvailableMag); candidate *= 2) {
        const auto cached = readCache(cachePathFor(candidate), layer, candidate);
        if (!cached.valid || cached.records.empty()) {
            continue;
        }
        recs = cached.records;
        extrasSync.valid = false;
        adoptScanRecords();
        mag = candidate;
        timestamp = QDateTime::fromSecsSinceEpoch(cached.scannedAt);
        done = cached.cubesDone;
        total = cubesFor(layer, static_cast<std::size_t>(std::lround(std::log2(candidate))));
        partial = !cached.complete;
        /* Which annotation's painting an earlier session read cannot be told, so a list that
         * read any is out of date until scanned again. Painting supplied after this, by an
         * annotation opened now, marks it as it arrives. */
        listPainted = cached.painted;
        paintedSince = cached.painted;
        setState(cached.complete ? State::Complete : State::Idle,
                 cached.complete ? QString{}
                 : cached.painted ? tr("a previous scan stopped partway, over painting that may have changed — Scan starts it over")
                                  : tr("a previous scan stopped partway — resume to finish it"));
        emit recordsAppended(0, recs.size());
        attachExtras();
        return;
    }
}

void Inventory::onLoaderProgress(const int count) {
    /* Hysteresis: without it a single scroll would produce a stutter of stop and start. The
     * sweep resumes only once the loader has been quiet for a moment. */
    const auto now = QDateTime::currentMSecsSinceEpoch();
    if (count > 0) {
        loaderIdleSince = 0;
        QMetaObject::invokeMethod(worker.get(), "setLoaderBusy", Qt::QueuedConnection, Q_ARG(bool, true));
        return;
    }
    if (loaderIdleSince == 0) {
        loaderIdleSince = now;
        QTimer::singleShot(800, this, [this]() {
            if (loaderIdleSince != 0 && QDateTime::currentMSecsSinceEpoch() - loaderIdleSince >= 750) {
                QMetaObject::invokeMethod(worker.get(), "setLoaderBusy", Qt::QueuedConnection, Q_ARG(bool, false));
            }
        });
    }
}

quint8 Inventory::flagsFor(const std::uint64_t soid) const {
    const auto it = flags.find(soid);
    return it == std::end(flags) ? 0 : it->second;
}

constexpr quint8 EDIT_FLAGS = Flag::Painted | Flag::Overwritten;

/* Painted and Overwritten as they were before an undo step, for the ids the step changed.
 *
 * They say what was done to an object's voxels, so they go back and forth with the voxels:
 * an erase undone used to leave its row saying "erased", and a watershed undone left the
 * object it split marked as painted over. Visited and Skeleton are not about the voxels and
 * stay as they are. Filled in while the step's scope is open (Inventory::setFlag), and
 * restored after the voxels (UndoStack::applyEntry). */
class EditFlagsSide : public UndoSide {
public:
    std::vector<std::pair<std::uint64_t, quint8>> bits;
    std::unordered_set<std::uint64_t> noted;

    // the first state seen in the step is the one before it
    void note(const std::uint64_t soid, const quint8 before) {
        if (noted.insert(soid).second) {
            bits.emplace_back(soid, static_cast<quint8>(before & EDIT_FLAGS));
        }
    }
    std::shared_ptr<const UndoSide> current() const override {
        auto now = std::make_shared<EditFlagsSide>();
        for (const auto & pair : bits) {
            now->note(pair.first, Inventory::singleton().flagsFor(pair.first));
        }
        return now;
    }
    void restore() const override {
        Inventory::singleton().restoreEditFlags(bits);
    }
    std::size_t bytes() const override {
        return bits.capacity() * sizeof(bits.front()) + noted.size() * 4 * sizeof(std::uint64_t);
    }
};

void Inventory::setFlag(const std::uint64_t soid, const Flag flag, const bool on) {
    auto & bits = flags[soid];
    const auto before = bits;
    const auto after = on ? static_cast<quint8>(bits | flag) : static_cast<quint8>(bits & ~flag);
    if ((flag & EDIT_FLAGS) != 0 && after != before) {
        auto & undo = UndoStack::singleton();
        if (undo.scopeOpen()) {
            if (!undoFlags || undoFlagsScope != undo.scopeSerial()) {
                undoFlags = std::make_shared<EditFlagsSide>();
                undoFlagsScope = undo.scopeSerial();
                undo.addPendingSide(undoFlags);
            }
            undoFlags->note(soid, before);
        }
    }
    bits = after;
    if (after == 0) {
        flags.erase(soid);// `bits` refers into the map, so it is not read after this
    }
    if (after != before) {
        if (flag == Flag::Visited) {
            Annotation::singleton().setUnsavedChanges(true);// saved with the annotation, so worth a prompt and an autosave
        }
        emit flagsChanged();
    }
}

void Inventory::restoreEditFlags(const std::vector<std::pair<std::uint64_t, quint8>> & saved) {
    bool changed = false;
    for (const auto & [soid, savedBits] : saved) {
        const auto it = flags.find(soid);
        const quint8 now = it == std::end(flags) ? 0 : it->second;
        const auto restored = static_cast<quint8>((now & ~EDIT_FLAGS) | (savedBits & EDIT_FLAGS));
        if (restored == now) {
            continue;
        }
        changed = true;
        if (restored == 0) {
            flags.erase(soid);
        } else {
            flags[soid] = restored;
        }
    }
    if (changed) {
        emit flagsChanged();
    }
}

std::size_t Inventory::countWith(const Flag flag) const {
    return static_cast<std::size_t>(std::count_if(std::begin(flags), std::end(flags),
                                                  [flag](const auto & pair){ return (pair.second & flag) != 0; }));
}

void Inventory::refreshSkeletonFlags() {
    bool changed = false;
    std::unordered_set<std::uint64_t> withNodes;
    for (const auto & tree : Skeletonizer::singleton().skeletonState.trees) {
        for (auto it = std::begin(tree.subobjectCount); it != std::end(tree.subobjectCount); ++it) {
            if (it.value() > 0) {
                withNodes.insert(it.key());
            }
        }
    }
    /* Every id with a node, listed or not: a row a later scan or edit adds should not wait
     * for the next change to the skeleton to say so. */
    for (const auto soid : withNodes) {
        if ((flagsFor(soid) & Flag::Skeleton) == 0) {
            flags[soid] |= Flag::Skeleton;
            changed = true;
        }
    }
    // a tree being deleted takes the mark with it, so this is a refresh rather than a union
    for (auto it = std::begin(flags); it != std::end(flags); ) {
        if ((it->second & Flag::Skeleton) != 0 && withNodes.count(it->first) == 0) {
            it->second = static_cast<quint8>(it->second & ~Flag::Skeleton);
            changed = true;
        }
        it = it->second == 0 ? flags.erase(it) : std::next(it);
    }
    if (changed) {
        emit flagsChanged();
    }
}

/* Travels with the annotation, keyed by id.
 *
 * It is a record of what has been done, not a property of the dataset, so it belongs to the
 * annotation rather than to the per-dataset cache — and keying on the id means a rescan that
 * finds things in a different order keeps all of it.
 *
 * Version 3 adds the tags and the added rows. Ids and the large sums are strings, because a
 * JSON number is a double and stops being exact above 2^53. */
namespace {
/* A JSON string, UTF-8: quote and backslash escaped, and control characters as six-character escapes. */
void appendJsonString(QByteArray & out, const QString & text) {
    out += '"';
    for (const char c : text.toUtf8()) {
        const auto u = static_cast<unsigned char>(c);
        if (c == '"' || c == '\\') {
            out += '\\';
            out += c;
        } else if (u < 0x20) {
            static const char hex[] = "0123456789abcdef";
            out += "\\u00";
            out += hex[u >> 4];
            out += hex[u & 0xf];
        } else {
            out += c;
        }
    }
    out += '"';
}
}

/* Written out as text. Built as a QJsonObject it took 2.4 s for a list of 278 679 added rows,
 * 3.6 s with 50 000 flags too, on the main thread at every save and autosave: Qt made an
 * object of every row, and an object keeps its keys sorted, so each flag inserted moved
 * every one after it. The content is what it was, and importStateJson() still reads it with
 * QJsonDocument. */
QByteArray Inventory::stateJson() const {
    if (flags.empty() && tags.empty() && extras.empty()) {
        return {};
    }
    QByteArray out;
    out.reserve(static_cast<int>(std::min<std::size_t>(64 + 16 * flags.size() + 48 * tags.size() + 200 * extras.size(), 1u << 30)));
    char digits[24];
    const auto number = [&out, &digits](const auto value) {
        const auto end = std::to_chars(std::begin(digits), std::end(digits), value).ptr;
        out.append(digits, static_cast<int>(end - digits));
    };
    // ids and large counts as strings: a JSON number is a double, exact only up to 2^53
    const auto quoted = [&out, &number](const auto value) {
        out += '"';
        number(value);
        out += '"';
    };
    const auto triple = [&out](const auto (& v)[3], const auto & write) {
        out += '[';
        write(v[0]);
        out += ',';
        write(v[1]);
        out += ',';
        write(v[2]);
        out += ']';
    };
    out += "{\"version\":3,\"mag\":";
    number(mag);
    out += ",\"flags\":{";
    bool first = true;
    for (const auto & [soid, value] : flags) {
        if (value == 0) {
            continue;
        }
        if (!first) {
            out += ',';
        }
        first = false;
        quoted(soid);
        out += ':';
        number(static_cast<int>(value));
    }
    out += '}';
    if (!tags.empty()) {
        out += ",\"tags\":{";
        first = true;
        for (const auto & [soid, tag] : tags) {
            if (!first) {
                out += ',';
            }
            first = false;
            quoted(soid);
            out += ':';
            appendJsonString(out, tagNames[tag - 1]);
        }
        out += '}';
    }
    if (!extras.empty()) {
        out += ",\"added\":[";
        first = true;
        for (const auto & r : extras) {
            if (!first) {
                out += ',';
            }
            first = false;
            out += "{\"id\":";
            quoted(r.id);
            out += ",\"voxels\":";
            quoted(r.voxels);
            out += ",\"sum\":";
            triple(r.sum, quoted);
            out += ",\"rep\":";
            triple(r.rep, number);
            out += ",\"min\":";
            triple(r.bboxMin, number);
            out += ",\"max\":";
            triple(r.bboxMax, number);
            out += ",\"faces\":";
            triple(r.faces, quoted);
            out += ",\"best\":";
            number(static_cast<std::int64_t>(r.bestCubeVoxels));
            out += ",\"measures\":";
            number(static_cast<std::int64_t>(r.measures));
            out += '}';
        }
        out += ']';
    }
    out += '}';
    return out;
}

/* `merge`: a file merged into the open annotation, with one of the Keep choices. What it
 * records is added to what is here. Replacing it, as a plain open does, threw away every
 * mark made in the open annotation — the unsaved ones since its last save, and the saved
 * ones too — for the file's. Flags are a record of work, so either side's count; a tag or an
 * added row the open annotation already has for an id stays as it is. */
void Inventory::importStateJson(const QByteArray & json, const bool merge) {
    /* In one pass over the text (inventorystate.h). Read through QJsonDocument it took 14
     * times the file's size in memory at the peak: 3.9 GB for 1.1 million added rows. */
    auto read = invstate::read(json.constData(), json.constData() + json.size());
    if (!read) {
        return;
    }
    if (!merge) {
        flags.clear();
        tags.clear();
        extras.clear();
    }
    for (const auto & [soid, number] : read->flags) {
        const auto value = static_cast<quint8>(number);
        if (value != 0) {
            flags[soid] |= value;
        }
    }
    // version 1 stored only the visited ids, as a list
    for (const auto soid : read->visited) {
        flags[soid] |= Flag::Visited;
    }
    // version 3: tags and added rows; absent before, which reads as none
    for (const auto & [soid, name] : read->tags) {
        const auto tag = QString::fromStdString(name);
        if (!tag.isEmpty() && tags.count(soid) == 0) {
            tags[soid] = internTag(tag);
        }
    }
    /* By a set of the ids already added. It was a search of every added row for each one
     * read, so a file with 278 679 added rows took over a minute to open, with the
     * application frozen throughout. */
    auto & added = read->added;
    std::unordered_set<std::uint64_t> have;
    have.reserve(2 * (extras.size() + added.size()));
    for (const auto & e : extras) {
        have.insert(e.id);
    }
    added.erase(std::remove_if(std::begin(added), std::end(added), [&have](const Record & r) { return !have.insert(r.id).second; }), std::end(added));
    extras.append(std::move(added));
    read.reset();
    attachExtras(true);
    emit flagsChanged();
    emit tagsChanged();
}

// ---------------------------------------------------------------------------------- tags

std::uint32_t Inventory::internTag(const QString & tag) {
    const auto it = std::find(std::begin(tagNames), std::end(tagNames), tag);
    if (it != std::end(tagNames)) {
        return static_cast<std::uint32_t>(it - std::begin(tagNames)) + 1;
    }
    tagNames.push_back(tag);
    return static_cast<std::uint32_t>(tagNames.size());
}

QString Inventory::tagFor(const std::uint64_t id) const {
    const auto tag = tagIdFor(id);
    return tag == 0 ? QString{} : tagNames[tag - 1];
}

std::uint32_t Inventory::tagIdFor(const std::uint64_t id) const {
    const auto it = tags.find(id);
    return it == std::end(tags) ? 0 : it->second;
}

std::uint32_t Inventory::tagIdOf(const QString & tag) const {
    const auto it = std::find(std::begin(tagNames), std::end(tagNames), tag);
    return it == std::end(tagNames) ? 0 : static_cast<std::uint32_t>(it - std::begin(tagNames)) + 1;
}

void Inventory::setTag(const std::uint64_t id, const QString & tag) {
    const auto trimmed = tag.trimmed();
    if (trimmed.isEmpty()) {
        if (tags.erase(id) != 0) {
            emit tagsChanged();
        }
        return;
    }
    const auto interned = internTag(trimmed);
    auto & slot = tags[id];
    if (slot != interned) {
        slot = interned;
        emit tagsChanged();
    }
}

QStringList Inventory::tagsInUse() const {
    std::vector<bool> used(tagNames.size(), false);
    for (const auto & entry : tags) {
        used[entry.second - 1] = true;
    }
    QStringList names;
    for (std::size_t k = 0; k < tagNames.size(); ++k) {
        if (used[k]) {
            names << tagNames[k];
        }
    }
    names.sort(Qt::CaseInsensitive);
    return names;
}

// ---------------------------------------------------------------------------- added rows

namespace {
/* How many magnification-1 voxels one voxel of a scan at `scanMag` covers, and faces along
 * each axis likewise. From the declared scales, so an anisotropic pyramid comes out right;
 * 1 for magnification 1, or when nothing usable is declared. */
void unitsAt(const int scanMag, double & voxelRatio, double (& faceRatio)[3]) {
    voxelRatio = 1;
    faceRatio[0] = faceRatio[1] = faceRatio[2] = 1;
    const auto layerId = Segmentation::singleton().layerId;
    if (scanMag <= 1 || layerId >= Dataset::datasets.size() || Dataset::datasets[layerId].scales.empty()) {
        return;
    }
    const auto & scales = Dataset::datasets[layerId].scales;
    const auto magIndex = static_cast<std::size_t>(std::lround(std::log2(scanMag)));
    const auto & fine = scales.front();
    const auto & coarse = scales[std::min(magIndex, scales.size() - 1)];
    const double f[3]{fine.x, fine.y, fine.z}, c[3]{coarse.x, coarse.y, coarse.z};
    if (f[0] * f[1] * f[2] <= 0 || c[0] * c[1] * c[2] <= 0) {
        return;
    }
    voxelRatio = (c[0] * c[1] * c[2]) / (f[0] * f[1] * f[2]);
    for (int a = 0; a < 3; ++a) {
        const int b = (a + 1) % 3, d = (a + 2) % 3;
        faceRatio[a] = (c[b] * c[d]) / (f[b] * f[d]);
    }
}

/* An added row as the scan would have counted it. Added rows are kept in magnification-1
 * units, because the scan's magnification can change under them; the table shows the
 * scan's, so voxel counts, face counts and the running coordinate sums are rescaled by the
 * ratio of voxel sizes. Positions and boxes are magnification-1 coordinates either way. */
Record inScanUnits(Record r, const int scanMag) {
    double volumeRatio, faceRatio[3];
    unitsAt(scanMag, volumeRatio, faceRatio);
    if (volumeRatio == 1) {
        return r;
    }
    const auto before = r.voxels;
    r.voxels = before == 0 ? 0 : std::max<std::uint64_t>(1, static_cast<std::uint64_t>(std::llround(before / volumeRatio)));
    for (int a = 0; a < 3; ++a) {
        r.faces[a] = static_cast<std::uint64_t>(std::llround(r.faces[a] / faceRatio[a]));
        r.sum[a] = before == 0 ? 0 : static_cast<std::int64_t>(std::llround(static_cast<double>(r.sum[a]) * r.voxels / before));
    }
    return r;
}

bool sameRecord(const Record & a, const Record & b) {
    return a.id == b.id && a.voxels == b.voxels && std::equal(std::begin(a.sum), std::end(a.sum), std::begin(b.sum))
            && std::equal(std::begin(a.rep), std::end(a.rep), std::begin(b.rep))
            && std::equal(std::begin(a.bboxMin), std::end(a.bboxMin), std::begin(b.bboxMin))
            && std::equal(std::begin(a.bboxMax), std::end(a.bboxMax), std::begin(b.bboxMax))
            && std::equal(std::begin(a.faces), std::end(a.faces), std::begin(b.faces)) && a.measures == b.measures;
}
}

void Inventory::adoptScanRecords() {
    scanCount = recs.size();
    adjusted.clear();// rows read now include every edit so far
    liveEdited = false;
    index.clear();
    extrasSync.valid = false;
    for (std::size_t i = 0; i < recs.size(); ++i) {
        index.emplace(recs[i].id, i);
    }
}

void Inventory::detachExtras() {
    for (std::size_t i = scanCount; i < recs.size(); ++i) {
        const auto it = index.find(recs[i].id);
        if (it != std::end(index) && it->second == i) {
            index.erase(it);
        }
    }
    recs.resize(scanCount);
    extrasSync.valid = false;
}

/* Brings the added rows on the end of recs in line with `extras`.
 *
 * The common case is new pieces after the ones already shown, which is a plain append and is
 * reported as one, so the table appends rows rather than rebuilding under a walk. Anything
 * else — a row removed by an undo, one replaced, the scan magnification changed — rebuilds
 * the tail and asks the table to rebuild too. */
void Inventory::attachExtras(const bool forceReset) {
    if (!canAttach()) {
        extrasSync.valid = false;
        return;
    }
    const auto synced = qScopeGuard([this]() {
        extrasSync = {true, extras.reshapes(), extras.size(), scanCount, recs.size(), mag};
    });
    std::vector<Record> want;
    want.reserve(extras.size());
    std::unordered_set<std::uint64_t> wanted;// was a search of `want` for each extra
    wanted.reserve(extras.size() * 2);
    for (const auto & extra : extras) {
        const auto it = index.find(extra.id);
        if (it != std::end(index) && it->second < scanCount) {
            continue;// the scan has it, and the scan's count is the measured one
        }
        if (!wanted.insert(extra.id).second) {
            continue;
        }
        want.push_back(inScanUnits(extra, std::max(1, mag)));
    }
    const auto attached = recs.size() - scanCount;
    bool prefix = !forceReset && attached <= want.size();
    for (std::size_t i = 0; prefix && i < attached; ++i) {
        prefix = recs[scanCount + i].id == want[i].id;
    }
    if (prefix) {
        // the same rows, some changed by an edit: in place, so the table keeps its place
        std::size_t lo = recs.size(), hi = 0;
        for (std::size_t i = 0; i < attached; ++i) {
            if (!sameRecord(recs[scanCount + i], want[i])) {
                recs[scanCount + i] = want[i];
                lo = std::min(lo, scanCount + i);
                hi = std::max(hi, scanCount + i);
            }
        }
        if (lo <= hi) {
            emit recordsRevised(lo, hi);
        }
        if (want.size() == attached) {
            return;
        }
        const auto first = recs.size();
        for (std::size_t i = attached; i < want.size(); ++i) {
            index[want[i].id] = recs.size();
            recs.push_back(want[i]);
        }
        emit recordsAppended(first, want.size() - attached);
        return;
    }
    detachExtras();
    for (const auto & r : want) {
        index[r.id] = recs.size();
        recs.push_back(r);
    }
    emit recordsAppended(0, recs.size());
}

/* An edit that changed the added rows `revised` in place, and may have appended more: while
 * recs holds the added rows as the last attach left them, only those rows are brought
 * across. It was a pass over every added row at each edit: 50 ms a brush stroke with
 * 278 679 of them, 160 ms with 1.1 million. Anything else goes the long way. */
void Inventory::attachExtras(const std::vector<std::uint64_t> & revised) {
    const auto & sync = extrasSync;
    if (!canAttach() || !sync.valid || sync.reshapes != extras.reshapes() || sync.extras > extras.size() || sync.scanCount != scanCount
            || sync.recs != recs.size() || sync.mag != mag) {
        attachExtras();
        return;
    }
    const auto scanMag = std::max(1, mag);
    std::size_t lo = recs.size(), hi = 0;
    for (const auto id : revised) {
        const auto e = extras.find(id);
        if (!e || *e >= sync.extras) {
            continue;// appended since the last attach: below
        }
        const auto it = index.find(id);
        if (it == std::end(index)) {
            attachExtras();// an added row with no place on recs is not where the last attach left it
            return;
        }
        if (it->second < scanCount) {
            continue;// the scan has it, and the scan's count is the measured one
        }
        const auto r = inScanUnits(extras[*e], scanMag);
        if (!sameRecord(recs[it->second], r)) {
            recs[it->second] = r;
            lo = std::min(lo, it->second);
            hi = std::max(hi, it->second);
        }
    }
    const auto first = recs.size();
    for (std::size_t k = sync.extras; k < extras.size(); ++k) {
        const auto & extra = extras[k];
        if (index.count(extra.id) != 0) {
            continue;// the scan's, or added already
        }
        index[extra.id] = recs.size();
        recs.push_back(inScanUnits(extra, scanMag));
    }
    extrasSync = {true, extras.reshapes(), extras.size(), scanCount, recs.size(), mag};
    if (lo <= hi) {
        emit recordsRevised(lo, hi);
    }
    if (recs.size() > first) {
        emit recordsAppended(first, recs.size() - first);
    }
}

std::optional<std::size_t> Inventory::scanRowOf(const std::uint64_t id) const {
    const auto it = index.find(id);
    return it != std::end(index) && it->second < scanCount ? std::optional<std::size_t>{it->second} : std::nullopt;
}

std::optional<std::size_t> Inventory::extraOf(const std::uint64_t id) const {
    return extras.find(id);
}

bool Inventory::haveList() const {
    return scanCount != 0 || currentState == State::Scanning || currentState == State::Paused || currentState == State::Complete;
}

void Inventory::scanUnits(double & voxelRatio, double (& faceRatio)[3]) const {
    unitsAt(std::max(1, mag), voxelRatio, faceRatio);
}

Record Inventory::presented(const Adjusted & a) const {
    double voxelRatio, faceRatio[3];
    scanUnits(voxelRatio, faceRatio);
    auto r = objinv::adjusted(a.base, a.since, voxelRatio, faceRatio);
    if (a.jumpSet) {
        std::copy(a.jump, a.jump + 3, r.rep);
    }
    if (a.boxSet) {
        std::copy(a.boxMin, a.boxMin + 3, r.bboxMin);
        std::copy(a.boxMax, a.boxMax + 3, r.bboxMax);
    }
    /* At a coarse scan level the counts are estimates — a scan voxel stands for several
     * edited ones, and the scan's own count came from downsampled data — so an object partly
     * erased can come out at none. When the edit saw some of it left, it is not shown as gone. */
    if (r.voxels == 0 && a.keptSome && voxelRatio != 1) {
        r.voxels = 1;
    }
    return r;
}

void Inventory::setJumpTargets(const std::vector<std::pair<std::uint64_t, Coordinate>> & targets, const bool scanRows) {
    std::vector<std::uint64_t> extrasMoved;
    for (const auto & [id, pos] : targets) {
        const std::int32_t at[3]{pos.x, pos.y, pos.z};
        if (const auto e = extraOf(id)) {
            std::copy(at, at + 3, extras[*e].rep);
            extrasMoved.push_back(id);
        }
        if (!scanRows) {
            continue;
        }
        if (const auto row = scanRowOf(id); row && !scanOwnsRows()) {
            auto & a = adjusted.try_emplace(id, Adjusted{recs[*row], {}, false, {}, false}).first->second;
            a.jumpSet = true;
            std::copy(at, at + 3, a.jump);
            recs[*row] = presented(a);
            emit recordsRevised(*row, *row);
        }
    }
    if (!extrasMoved.empty()) {
        attachExtras(extrasMoved);
    }
}

/* Carried by each undo step that changed voxels: what the step did to each object, so undo
 * takes it back out and redo puts it back in. A change rather than the rows as they were, so
 * that a scan in between, which read the edited voxels, is not undone along with the edit.
 * `created` are the rows the step added, which undo removes rather than leaving at none.
 * `moved` are the jump targets the step replaced, before and after: undo and redo bring back
 * exactly the voxels each was chosen in, so the one that goes with them is still on the
 * object, where a target chosen since may not be.
 *
 * A scan in between can also have dropped a row: an object the step erased, or cut into
 * pieces, is not there to be found. Undo brings its voxels back, so it gets a row again,
 * made from what the step took (reversed()); `restored` lists those, and is shared with the
 * redo side made from this one, which removes them again. */
class ChangesSide : public UndoSide {
public:
    using Target = std::array<std::int32_t, 3>;
    Changes changes;
    std::vector<std::uint64_t> created;
    using Box = std::array<std::int32_t, 6>;// min x y z, max x y z
    std::unordered_map<std::uint64_t, std::pair<Target, Target>> moved;
    std::unordered_map<std::uint64_t, std::pair<Box, Box>> boxes;// rows' boxes before and after, where the step grew them
    /* Which rows the change was made to. A change is only right for rows that went on from
     * the ones it was applied to — a rescan qualifies, since it read the edited voxels, but
     * not rows reloaded from a cache made before the edit, nor another layer's. */
    std::uint64_t epoch{0};
    std::size_t layerId{0};
    std::uint64_t serial{0};// Inventory::datasetSerial
    int sign{-1};// what restore() does with the change: -1 is undo
    std::shared_ptr<std::vector<std::uint64_t>> restored = std::make_shared<std::vector<std::uint64_t>>();
    std::shared_ptr<const UndoSide> current() const override {
        auto opposite = std::make_shared<ChangesSide>(*this);// shares `restored`
        opposite->sign = -sign;
        return opposite;
    }
    void restore() const override {
        auto & inventory = Inventory::singleton();
        /* The scan's rows only when they are the ones the change was made to. When they are
         * not — another layer's, or reloaded from a cache — the list says it is out of date
         * (onDatasetChanged). The added rows are the annotation's, and went on from the ones
         * the change was made to whatever happened to the scan's: left alone, a watershed's
         * pieces kept their rows after the undo that took them away. */
        const bool sameLayer = layerId == Segmentation::singleton().layerId && serial == inventory.datasetSerial;
        const bool scanRows = sameLayer && epoch >= inventory.acceptFrom;
        if (sameLayer && !scanRows && !changes.empty()) {
            inventory.markStale();// the voxels change under rows that will not follow
        }
        inventory.replayChanges(changes, created, *restored, sign, scanRows);
        inventory.restoreTargets(moved, sign, scanRows);
        inventory.restoreBoxes(boxes, sign, scanRows);
    }
    std::size_t bytes() const override {
        return changes.size() * (sizeof(Change) + 4 * sizeof(std::uint64_t)) + created.capacity() * sizeof(std::uint64_t)
                + restored->capacity() * sizeof(std::uint64_t)
                + moved.size() * (sizeof(std::uint64_t) + 2 * sizeof(Target) + 2 * sizeof(void *))
                + boxes.size() * (sizeof(std::uint64_t) + 2 * sizeof(Box) + 2 * sizeof(void *));
    }
};

void Inventory::restoreTargets(const std::unordered_map<std::uint64_t, std::pair<std::array<std::int32_t, 3>, std::array<std::int32_t, 3>>> & moved,
                               const int sign, const bool scanRows) {
    std::vector<std::pair<std::uint64_t, Coordinate>> targets;
    targets.reserve(moved.size());
    for (const auto & [id, both] : moved) {
        const auto & at = sign < 0 ? both.first : both.second;
        targets.emplace_back(id, Coordinate{at[0], at[1], at[2]});
    }
    setJumpTargets(targets, scanRows);
}

void Inventory::restoreBoxes(const std::unordered_map<std::uint64_t, std::pair<std::array<std::int32_t, 6>, std::array<std::int32_t, 6>>> & boxes, const int sign,
                             const bool scanRows) {
    std::size_t lo = recs.size(), hi = 0;
    std::vector<std::uint64_t> extrasChanged;
    for (const auto & [id, both] : boxes) {
        const auto & box = sign < 0 ? both.first : both.second;
        if (const auto row = scanRowOf(id); scanRows && row && !scanOwnsRows()) {
            auto & a = adjusted.try_emplace(id, Adjusted{recs[*row], {}, false, {}, false}).first->second;
            a.boxSet = true;
            std::copy(std::begin(box), std::begin(box) + 3, a.boxMin);
            std::copy(std::begin(box) + 3, std::end(box), a.boxMax);
            recs[*row] = presented(a);
            lo = std::min(lo, *row);
            hi = std::max(hi, *row);
        }
        if (const auto e = extraOf(id)) {
            std::copy(std::begin(box), std::begin(box) + 3, extras[*e].bboxMin);
            std::copy(std::begin(box) + 3, std::end(box), extras[*e].bboxMax);
            extrasChanged.push_back(id);
        }
    }
    if (lo <= hi) {
        emit recordsRevised(lo, hi);
    }
    if (!extrasChanged.empty()) {
        attachExtras(extrasChanged);
    }
}

void Inventory::applyChanges(const Changes & changes, const int sign, const std::function<bool(std::uint64_t)> & mayCreate,
                             std::vector<std::uint64_t> * const created, const bool scanRows) {
    const bool workerRows = scanOwnsRows();
    if (scanRows && (workerRows || currentState == State::Stalled || partial)) {
        /* A scan that will go on: its rows are the worker's, or will be once it resumes, and
         * it reads a block as it stands when it gets there. An edit cannot be added to that,
         * so the list is out of date, and the next Scan starts over. */
        markStale();
    }
    std::size_t lo = recs.size(), hi = 0;
    std::vector<std::uint64_t> extrasChanged;
    for (const auto & [id, change] : changes) {
        const auto row = scanRowOf(id);
        if (row && !workerRows && scanRows) {
            auto & a = adjusted.try_emplace(id, Adjusted{recs[*row], {}, false, {}, false}).first->second;
            a.since.add(change, sign);
            if (a.boxSet && sign > 0 && change.gained) {
                for (int axis = 0; axis < 3; ++axis) {
                    a.boxMin[axis] = std::min(a.boxMin[axis], change.gainMin[axis]);
                    a.boxMax[axis] = std::max(a.boxMax[axis], change.gainMax[axis]);
                }
            }
            recs[*row] = presented(a);
            lo = std::min(lo, *row);
            hi = std::max(hi, *row);
        }
        if (const auto e = extraOf(id)) {
            applyTo(extras[*e], change, sign);
            extrasChanged.push_back(id);
        } else if (!row) {
            // what the change gives it: what it gained, or for an undo what the edit took from it
            const auto gives = sign > 0 ? change : reversed(change);
            if (gives.gained && gives.voxels > 0 && mayCreate(id)) {
                extras.push_back(recordFrom(id, gives));
                if (created != nullptr) {
                    created->push_back(id);
                }
                extrasChanged.push_back(id);
            }
        }
    }
    if (lo <= hi) {
        emit recordsRevised(lo, hi);
    }
    if (!extrasChanged.empty()) {
        attachExtras(extrasChanged);
    }
    if (scanRows) {
        listPainted = true;// the rows include painting now, so clearing it leaves them out of date
        liveEdited = true;
    }
}

void Inventory::replayChanges(const Changes & changes, const std::vector<std::uint64_t> & created, std::vector<std::uint64_t> & restored,
                              const int sign, const bool scanRows) {
    const std::unordered_set<std::uint64_t> made{std::begin(created), std::end(created)};
    const auto removeRows = [this](const std::unordered_set<std::uint64_t> & ids) {
        if (!ids.empty()) {
            extras.eraseIf([&](const Record & e){ return ids.count(e.id) != 0; });
            attachExtras();
        }
    };
    if (sign < 0) {
        /* An object the undo brings back with no row to come back to: a scan since the step
         * did not find it, because the step had erased it or cut it up. Only with a finished
         * list, where anything not in it is new to it — a scan still going, or left partway,
         * may just not have got there yet — and only where the scan's rows are the ones the
         * change was made to. */
        restored.clear();
        const bool listed = scanRows && complete();
        applyChanges(changes, sign, [&](const std::uint64_t id){ return listed && made.count(id) == 0; }, &restored, scanRows);
        removeRows(made);
    } else {
        removeRows({std::begin(restored), std::end(restored)});
        restored.clear();
        applyChanges(changes, sign, [&made](const std::uint64_t id){ return made.count(id) != 0; }, nullptr, scanRows);
    }
}

void Inventory::noteStep(const UndoEntry & step) {
    const auto layerId = Segmentation::singleton().layerId;
    if (step.layerId != layerId || layerId >= Dataset::datasets.size() || !Dataset::datasets[layerId].isOverlay()) {
        return;
    }
    QElapsedTimer clock;
    clock.start();
    const auto & level = atMag(Dataset::datasets[layerId], step.magIndex);
    const auto voxels = static_cast<std::size_t>(level.cubeShape.prod());
    const auto bytes = overlayCubeBytes(layerId);
    std::vector<SegCode> before(voxels), after(voxels);
    std::vector<std::uint32_t> scratch;
    const auto background = segcode::encode(Segmentation::singleton().getBackgroundId());
    const auto decode = [](const SegCode code){ return segcode::decode(code); };
    double voxelRatio, faceRatio[3];
    scanUnits(voxelRatio, faceRatio);
    const bool exact = voxelRatio == 1 && step.magIndex == 0;
    const bool listed = haveList();

    Changes changes;
    std::unordered_map<std::uint64_t, std::array<std::int32_t, 3>> jumpTo;// replacement jump targets
    std::unordered_set<std::uint64_t> jumpLost;  // whose jump target the edit took, with none kept nearby
    std::unordered_set<std::uint64_t> wasThere;  // found in a changed block before the edit
    std::unordered_map<std::uint64_t, bool> kept;// lost some: whether any was left in the blocks changed
    const auto geometryOf = [&level](const CoordOfCube & cube) {
        CubeGeometry geom;
        const auto origin = level.cube2global(cube);
        geom.origin[0] = origin.x;
        geom.origin[1] = origin.y;
        geom.origin[2] = origin.z;
        geom.shape[0] = level.cubeShape.x;
        geom.shape[1] = level.cubeShape.y;
        geom.shape[2] = level.cubeShape.z;
        for (int a = 0; a < 3; ++a) {
            geom.step[a] = stepAlong(level, a);
        }
        geom.nmPerVoxel[0] = level.scale.x;
        geom.nmPerVoxel[1] = level.scale.y;
        geom.nmPerVoxel[2] = level.scale.z;
        return geom;
    };
    // a block as the edit found it into `before`, and as it is now into `after`
    const auto readBlock = [&](const CoordOfCube & cube, const std::string & packed) {
        if (!UndoStack::unpackSnapshot(packed, before.data(), bytes)) {
            return false;
        }
        /* As it is now: resident, or else in the loader's cache of edited blocks, which is
         * where an edited block goes when it is evicted. */
        if (!copyResidentCube(layerId, step.magIndex, cube, after.data(), bytes)) {
            const auto ids = Loader::Controller::singleton().paintedCube(layerId, step.magIndex, cube);
            if (ids.empty() || !segcode::uncompressIds(ids.data(), ids.size(), after.data(), voxels)) {
                return false;
            }
        }
        return true;
    };
    std::size_t unreadable{0};
    for (const auto & [cube, packed] : step.cubes) {
        if (!readBlock(cube, packed)) {
            ++unreadable;
            continue;
        }
        const auto geom = geometryOf(cube);
        Changes here;
        diffBlock(before.data(), after.data(), geom, background, decode, here, scratch);
        for (const auto & [id, change] : here) {
            const auto code = segcode::encode(id);
            if (change.lost) {
                // its jump target, if this block held it and the edit took it
                std::optional<std::array<std::int32_t, 3>> rep;
                if (const auto row = scanRowOf(id)) {
                    rep = std::array<std::int32_t, 3>{recs[*row].rep[0], recs[*row].rep[1], recs[*row].rep[2]};
                } else if (const auto e = extraOf(id)) {
                    rep = std::array<std::int32_t, 3>{extras[*e].rep[0], extras[*e].rep[1], extras[*e].rep[2]};
                }
                if (rep && jumpTo.count(id) == 0) {
                    int at[3];
                    bool inside = true;
                    for (int a = 0; a < 3; ++a) {
                        at[a] = ((*rep)[a] - geom.origin[a]) / geom.step[a];
                        inside = inside && (*rep)[a] >= geom.origin[a] && at[a] < geom.shape[a];
                    }
                    if (inside && after[(static_cast<std::size_t>(at[2]) * geom.shape[1] + at[1]) * geom.shape[0] + at[0]] != code) {
                        const std::int32_t near[3]{(*rep)[0], (*rep)[1], (*rep)[2]};
                        std::int32_t found[3];
                        if (keptVoxelNear(before.data(), after.data(), geom, code, near, found)) {
                            jumpTo[id] = {found[0], found[1], found[2]};
                            jumpLost.erase(id);
                        } else {
                            jumpLost.insert(id);
                        }
                    }
                }
                if (!exact) {
                    kept[id] = kept[id] || holds(after.data(), voxels, code);
                }
            }
            if (change.gained && !listed && wasThere.count(id) == 0 && holds(before.data(), voxels, code)) {
                wasThere.insert(id);
            }
            changes[id].add(change);
        }
    }
    if (unreadable != 0) {
        qWarning() << "object inventory:" << unreadable << "block(s) of" << step.description << "could not be compared; their rows may be off";
        markStale();// rather than rows that quietly disagree with the voxels
    }
    if (changes.empty()) {
        return;
    }
    /* A row for an object the list does not have: with a list, anything not in it is new to
     * it. With none, only what this edit made from nothing — an object the dataset already
     * has would otherwise be listed with only the part that was painted. */
    std::vector<std::uint64_t> created;
    // the boxes this step grows, before and after, for undo and redo to put back exactly
    std::unordered_map<std::uint64_t, std::pair<ChangesSide::Box, ChangesSide::Box>> boxes;
    const auto boxOf = [this](const std::uint64_t id) -> std::optional<ChangesSide::Box> {
        const auto i = indexOfId(id);
        if (!i || *i >= recs.size() || scanOwnsRows()) {
            return std::nullopt;
        }
        const auto & r = recs[*i];
        return ChangesSide::Box{r.bboxMin[0], r.bboxMin[1], r.bboxMin[2], r.bboxMax[0], r.bboxMax[1], r.bboxMax[2]};
    };
    for (const auto & [id, change] : changes) {
        if (change.gained) {
            if (const auto box = boxOf(id)) {
                boxes[id].first = *box;
            }
        }
    }
    /* An object an edit left none of. At a coarse scan level a row counts the scan's voxels,
     * which the edited ones convert into only roughly — the scan's count came from the
     * downsampled data — so an object erased whole could go on showing a few, never
     * "erased". When the blocks the edit changed hold none of it any more, and so do the
     * others its box covers, read where they are in memory, the change takes the row to none
     * exactly; undo takes the same change back out. Not for an edit at a coarser level than
     * the scan's: a coarse voxel that is not the object says little about the finer ones. */
    const auto scanLevel = static_cast<std::size_t>(std::lround(std::log2(std::max(1, mag))));
    if (!exact && listed && !scanOwnsRows() && step.magIndex <= scanLevel) {
        std::unordered_set<std::uint64_t> goneWhole;
        std::vector<std::pair<std::uint64_t, const Record *>> toRead;
        for (const auto & [id, change] : changes) {
            const auto keptIt = kept.find(id);
            const auto row = scanRowOf(id);
            if (!change.lost || keptIt == std::end(kept) || keptIt->second || !row) {
                continue;
            }
            if (saidLeftNothing(id, recs[*row])) {
                goneWhole.insert(id);
            } else {
                toRead.emplace_back(id, &recs[*row]);
            }
        }
        for (const auto id : noneLeftNear(toRead, level, step)) {
            goneWhole.insert(id);
        }
        for (auto & [id, change] : changes) {
            if (goneWhole.count(id) == 0) {
                continue;
            }
            const auto row = scanRowOf(id);
            const auto a = adjusted.find(id);
            const auto & base = a != std::end(adjusted) ? a->second.base : recs[*row];
            takeToNone(change, base, a != std::end(adjusted) ? a->second.since : Change{}, voxelRatio, faceRatio);
        }
    }
    applyChanges(changes, 1, [&](const std::uint64_t id){ return listed || wasThere.count(id) == 0; }, &created);
    for (auto it = std::begin(boxes); it != std::end(boxes);) {
        if (const auto box = boxOf(it->first)) {
            it->second.second = *box;
            ++it;
        } else {
            it = boxes.erase(it);
        }
    }

    /* Jump targets the edit took, where the block that held one kept none of the object —
     * a whole block painted over, say. In order: the nearest voxel the edit left alone in
     * the other blocks it changed, a voxel it gained, a voxel in a resident block it did not
     * change. An object with nothing left keeps its old one; its row says it is erased. */
    std::unordered_map<std::uint64_t, std::array<std::int32_t, 3>> stillLost;
    for (const auto id : jumpLost) {
        if (jumpTo.count(id) != 0) {
            continue;
        }
        if (const auto row = scanRowOf(id); row && recs[*row].voxels != 0) {
            stillLost[id] = {recs[*row].rep[0], recs[*row].rep[1], recs[*row].rep[2]};
        } else if (const auto e = extraOf(id); e && extras[*e].voxels != 0) {
            stillLost[id] = {extras[*e].rep[0], extras[*e].rep[1], extras[*e].rep[2]};
        }
    }
    const auto nmDistance2 = [geom = geometryOf({0, 0, 0})](const std::int32_t (& p)[3], const std::array<std::int32_t, 3> & q) {
        double d2 = 0;
        for (int a = 0; a < 3; ++a) {
            const auto d = static_cast<double>(p[a] - q[a]) * geom.nmPerVoxel[a] / std::max(1, geom.step[a]);
            d2 += d * d;
        }
        return d2;
    };
    if (!stillLost.empty() && step.cubes.size() > 1) {
        std::unordered_map<std::uint64_t, double> best;
        for (const auto & [cube, packed] : step.cubes) {
            if (!readBlock(cube, packed)) {
                continue;
            }
            const auto geom = geometryOf(cube);
            for (const auto & [id, rep] : stillLost) {
                const std::int32_t near[3]{rep[0], rep[1], rep[2]};
                std::int32_t found[3];
                if (keptVoxelNear(before.data(), after.data(), geom, segcode::encode(id), near, found)) {
                    const auto d2 = nmDistance2(found, rep);
                    if (const auto b = best.find(id); b == std::end(best) || d2 < b->second) {
                        best[id] = d2;
                        jumpTo[id] = {found[0], found[1], found[2]};
                    }
                }
            }
        }
    }
    for (auto it = std::begin(stillLost); it != std::end(stillLost);) {
        const auto id = it->first;
        if (jumpTo.count(id) == 0 && changes[id].gained) {
            jumpTo[id] = {changes[id].gainRep[0], changes[id].gainRep[1], changes[id].gainRep[2]};
        }
        it = jumpTo.count(id) != 0 ? stillLost.erase(it) : std::next(it);
    }
    for (const auto & [id, rep] : stillLost) {
        // resident blocks in its box the edit did not change, the nearest first
        const auto row = scanRowOf(id);
        const auto & r = row ? recs[*row] : extras[*extraOf(id)];
        const auto first = level.global2cube({r.bboxMin[0], r.bboxMin[1], r.bboxMin[2]});
        const auto last = level.global2cube({r.bboxMax[0], r.bboxMax[1], r.bboxMax[2]});
        const auto from = level.global2cube({rep[0], rep[1], rep[2]});
        std::vector<std::pair<std::int64_t, CoordOfCube>> candidates;
        for (int z = first.z; z <= last.z && candidates.size() < 4096; ++z)
        for (int y = first.y; y <= last.y && candidates.size() < 4096; ++y)
        for (int x = first.x; x <= last.x && candidates.size() < 4096; ++x) {
            const CoordOfCube cube{x, y, z};
            if (step.cubes.count(cube) == 0) {
                const std::int64_t dx = x - from.x, dy = y - from.y, dz = z - from.z;
                candidates.emplace_back(dx * dx + dy * dy + dz * dz, cube);
            }
        }
        std::stable_sort(std::begin(candidates), std::end(candidates), [](const auto & l, const auto & r){ return l.first < r.first; });
        for (const auto & [distance, cube] : candidates) {
            static_cast<void>(distance);
            if (!copyResidentCube(layerId, step.magIndex, cube, after.data(), bytes)) {
                continue;
            }
            const std::int32_t near[3]{rep[0], rep[1], rep[2]};
            std::int32_t found[3];
            if (keptVoxelNear(after.data(), after.data(), geometryOf(cube), segcode::encode(id), near, found)) {
                jumpTo[id] = {found[0], found[1], found[2]};
                break;
            }
        }
    }
    std::size_t lo = recs.size(), hi = 0;
    for (const auto & [id, keptAny] : kept) {
        if (const auto row = scanRowOf(id); row && !scanOwnsRows()) {
            auto & a = adjusted.at(id);
            a.keptSome = keptAny;
            recs[*row] = presented(a);
            lo = std::min(lo, *row);
            hi = std::max(hi, *row);
        }
    }
    std::unordered_map<std::uint64_t, std::pair<ChangesSide::Target, ChangesSide::Target>> moved;
    std::vector<std::uint64_t> extrasMoved;
    for (const auto & [id, at] : jumpTo) {
        if (const auto row = scanRowOf(id)) {
            moved[id] = {{recs[*row].rep[0], recs[*row].rep[1], recs[*row].rep[2]}, at};
        } else if (const auto e = extraOf(id)) {
            moved[id] = {{extras[*e].rep[0], extras[*e].rep[1], extras[*e].rep[2]}, at};
        }
        if (const auto row = scanRowOf(id); row && !scanOwnsRows()) {
            auto & a = adjusted.at(id);
            a.jumpSet = true;
            std::copy(std::begin(at), std::end(at), a.jump);
            recs[*row] = presented(a);
            lo = std::min(lo, *row);
            hi = std::max(hi, *row);
        }
        if (const auto e = extraOf(id)) {
            std::copy(std::begin(at), std::end(at), extras[*e].rep);
            extrasMoved.push_back(id);
        }
    }
    if (lo <= hi) {
        emit recordsRevised(lo, hi);
    }
    if (!extrasMoved.empty()) {
        attachExtras(extrasMoved);
    }

    auto side = std::make_shared<ChangesSide>();
    side->changes = std::move(changes);
    side->created = std::move(created);
    side->moved = std::move(moved);
    side->boxes = std::move(boxes);
    side->epoch = rowsEpoch;
    side->layerId = layerId;
    side->serial = datasetSerial;
    for (const auto & [id, change] : side->changes) {
        if (change.gained) {
            setFlag(id, Flag::Painted, true);
        }
        if (change.lost) {
            setFlag(id, Flag::Overwritten, true);
        }
    }
    UndoStack::singleton().addPendingSide(side);
    if (clock.elapsed() > 50) {
        qDebug() << "object inventory:" << step.description << "—" << step.cubes.size() << "block(s) compared in" << clock.elapsed() << "ms";
    }
}

void Inventory::setLeftNothing(std::vector<std::uint64_t> ids, const Coordinate & first, const Coordinate & last) {
    for (const auto id : ids) {
        leftNothing[id] = LeftNothing{first, last};
    }
}

/* The row's box as the scan's own voxels cover it: a coarse scan's box is made of their
 * corners, and the object reaches mag - 1 voxels past the last. Not a scan voxel further, as
 * noneLeftNear() reads: the watershed's box reaches only a voxel or two past the object, so a
 * row padded that far never fitted inside it. Whatever of the object the scan saw lies in
 * this box. A piece too small for it to see could lie just outside, as such pieces can
 * anywhere: a coarse scan misses them. */
bool Inventory::saidLeftNothing(const std::uint64_t id, const Record & r) const {
    const auto said = leftNothing.find(id);
    if (said == std::end(leftNothing)) {
        return false;
    }
    const auto reach = std::max(1, mag) - 1;
    const int first[3]{said->second.first.x, said->second.first.y, said->second.first.z};
    const int last[3]{said->second.last.x, said->second.last.y, said->second.last.z};
    for (int a = 0; a < 3; ++a) {
        if (r.bboxMin[a] < first[a] || r.bboxMax[a] + reach > last[a]) {
            return false;
        }
    }
    return true;
}

/* Which of `candidates` the blocks their row's box covers at `level` hold none of, as they
 * are now: every one read, resident or from the loader's cache of edited blocks, or the answer
 * for that id is no. The box gets a scan voxel more on every side, as Erase walks it
 * (eraseObject()). At most 64 blocks an id: this runs while an edit closes, and a box that
 * large is not worth the reads.
 *
 * All the ids together, so that a block several boxes cover — the labels of a merged object
 * erased at once — is read once, into the one buffer. Each id used to read its blocks into a
 * buffer of its own. */
std::unordered_set<std::uint64_t> Inventory::noneLeftNear(const std::vector<std::pair<std::uint64_t, const Record *>> & candidates,
                                                          const Dataset & level, const UndoEntry & step) const {
    const auto layerId = step.layerId;
    const auto pad = std::max(1, mag);
    const auto & bound = level.boundary;
    std::vector<bool> possible(candidates.size(), false);
    std::map<std::tuple<int, int, int>, std::vector<std::size_t>> users;// block (z, y, x) → the candidates whose box covers it
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        const auto & r = *candidates[i].second;
        const Coordinate first{std::max(0, r.bboxMin[0] - pad), std::max(0, r.bboxMin[1] - pad), std::max(0, r.bboxMin[2] - pad)};
        const Coordinate last{std::min(bound.x - 1, r.bboxMax[0] + 2 * pad - 1), std::min(bound.y - 1, r.bboxMax[1] + 2 * pad - 1),
                              std::min(bound.z - 1, r.bboxMax[2] + 2 * pad - 1)};
        const auto c0 = level.global2cube(first);
        const auto c1 = level.global2cube(last);
        if (static_cast<std::int64_t>(c1.x - c0.x + 1) * (c1.y - c0.y + 1) * (c1.z - c0.z + 1) > 64) {
            continue;
        }
        possible[i] = true;
        for (int z = c0.z; z <= c1.z; ++z)
        for (int y = c0.y; y <= c1.y; ++y)
        for (int x = c0.x; x <= c1.x; ++x) {
            users[{z, y, x}].push_back(i);
        }
    }
    const auto voxels = static_cast<std::size_t>(level.cubeShape.prod());
    std::vector<SegCode> block;// allocated at the first read
    for (const auto & [zyx, those] : users) {
        if (std::none_of(std::begin(those), std::end(those), [&possible](const std::size_t i){ return possible[i]; })) {
            continue;// already ruled out, every one of them
        }
        if (block.empty()) {
            block.resize(voxels);
        }
        const CoordOfCube cube{std::get<2>(zyx), std::get<1>(zyx), std::get<0>(zyx)};
        if (!copyResidentCube(layerId, step.magIndex, cube, block.data(), overlayCubeBytes(layerId))) {
            const auto ids = Loader::Controller::singleton().paintedCube(layerId, step.magIndex, cube);
            if (ids.empty() || !segcode::uncompressIds(ids.data(), ids.size(), block.data(), voxels)) {
                for (const auto i : those) {
                    possible[i] = false;// not in memory: it may still be there
                }
                continue;
            }
        }
        for (const auto i : those) {
            if (possible[i] && holds(block.data(), voxels, segcode::encode(candidates[i].first))) {
                possible[i] = false;
            }
        }
    }
    std::unordered_set<std::uint64_t> none;
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        if (possible[i]) {
            none.insert(candidates[i].first);
        }
    }
    return none;
}

std::uint64_t Inventory::highestId() const {
    std::uint64_t highest{0};
    for (const auto & r : recs) {
        highest = std::max(highest, r.id);
    }
    for (const auto & r : extras) {
        highest = std::max(highest, r.id);
    }
    return highest;
}

bool Inventory::mayBeStale() const {
    return !recs.empty() && paintedSince;
}

std::optional<int> Inventory::etaSeconds() const {
    if (currentState != State::Scanning || total == 0 || done <= doneAtStart || !scanClock.isValid()) {
        return std::nullopt;
    }
    const auto elapsed = scanClock.elapsed();
    if (elapsed < 2000) {
        return std::nullopt;// too early for the rate to mean anything
    }
    const auto didThisRun = done - doneAtStart;
    const auto left = total > done ? total - done : 0;
    if (left == 0) {
        return 0;
    }
    const auto perBlockMs = static_cast<double>(elapsed) / static_cast<double>(didThisRun);
    return static_cast<int>(perBlockMs * static_cast<double>(left) / 1000.0);
}

QString Inventory::progressLine() const {
    if (total == 0) {
        return {};
    }
    auto line = tr("%1% — %2 of %3 blocks").arg(percentDone()).arg(done).arg(total);
    if (const auto eta = etaSeconds()) {
        const auto secs = *eta;
        const auto pretty = secs < 60 ? tr("under a minute")
                          : secs < 3600 ? tr("about %n minute(s)", "", (secs + 30) / 60)
                                        : tr("about %1 h %2 m").arg(secs / 3600).arg((secs % 3600) / 60);
        line += tr(" · %1 left").arg(pretty);
    }
    return line;
}

QString Inventory::statusLine() const {
    if (currentState == State::Unsupported && recs.empty()) {
        return tr("The dataset's segmentation cannot be swept (%1) — Scan lists what this annotation painted").arg(currentDetail);
    }
    if (currentState == State::Failed && recs.empty()) {
        /* A refusal has to stay on screen. This used to be an eight-second message in the
         * status bar while the tab went on saying "press Scan to build one", so pressing
         * Scan on a dataset with no stored segmentation looked like a dead button. */
        return tr("Nothing to scan: %1").arg(currentDetail);
    }
    if (recs.empty()) {
        return currentState == State::Scanning
                ? tr("Scanning at %1× — %2, nothing found yet").arg(mag).arg(progressLine())
                : tr("No object inventory yet — press Scan to build one");
    }
    QString line = tr("%n object(s)", "", static_cast<int>(recs.size()));
    line += fromAnnotation ? tr(" · from the annotation") : tr(" · %1×").arg(mag);
    if (currentState == State::Scanning) {
        line += tr(" · scanning, %1").arg(progressLine());
    } else if (timestamp.isValid()) {
        line += tr(" · scanned %1").arg(timestamp.toString(Qt::ISODate));
    }
    if (currentState == State::Stalled || currentState == State::Paused) {
        line += tr(" · %1").arg(stateName(currentState));
    }
    /* Said out loud rather than left to be discovered: what the list cannot have seen. A
     * sweep reads the annotation's painted blocks in place of the stored ones, so painting
     * up to the moment it started is in; what it cannot see is detail below its level, or,
     * with nothing to sweep, anything the dataset itself stores. */
    if (fromAnnotation) {
        line += tr(" · only what this annotation painted: %1").arg(annotationOnlyWhy);
    } else if (mag > 1) {
        line += tr(" · misses objects under about %1 voxels").arg(mag * mag * mag);
    }
    if (mayBeStale()) {
        line += tr(" · the annotation changed since: scan again to update");
    }
    return line;
}

}
