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

#include "file_io.h"

#include "annotation/annotation.h"
#include "loader.h"
#include "widgets/mainwindow.h"
#include "segmentation/segmentation.h"
#include "skeleton/skeletonizer.h"
#include "stateInfo.h"
#include "viewer.h"

#include <quazipfile.h>

#include <QBuffer>
#include <QByteArray>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QException>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSaveFile>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QtConcurrentMap>
#include <QTemporaryFile>


#include <algorithm>
#include <ctime>
#include <type_traits>

/* The default file name: the dataset's name, then "annotation-" and the date and time.
 *
 * Prefixed with the dataset so a folder of annotations says what each one is of without
 * opening it — every Save, Save As, autosave and skeleton export starts from this. Falls back
 * to the plain name with no dataset loaded.
 *
 * The name is made filename-safe, and dots go too: several callers recover a stem with
 * QFileInfo::baseName(), which stops at the *first* dot, so "heart_6.5" would export its
 * skeleton as "heart_6.nml". The date is ISO 8601 basic format, since Windows does not allow
 * the colons of the extended one. */
QString annotationFileDefaultName() {
    auto prefix = Dataset::current().experimentname.trimmed();
    prefix.replace(QRegularExpression(R"([\\/:*?"<>|.\s]+)"), "_");
    prefix.remove(QRegularExpression("^_+|_+$"));
    const auto stamp = QDateTime::currentDateTime().toString("'annotation-'yyyyMMddTHHmm'.000.k.zip'");
    return prefix.isEmpty() ? stamp : prefix + '_' + stamp;
}

QString annotationFileDefaultPath() {
    return QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation) + "/annotationFiles/" + annotationFileDefaultName();
}

void loadDatasetFromAnnotation(QIODevice & file, bool needOverlay, bool merge = false){
    if(!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        throw std::runtime_error("loadDatasetFromAnnotation open failed");
    }
    QString experimentName, path;
    bool overlay{needOverlay || Segmentation::singleton().enabled};
    bool embedded{false};
    Coordinate movementAreaMin;//0
    Coordinate movementAreaMax = Dataset::current().boundary;

    QXmlStreamReader xml(&file);
    xml.readNextStartElement();// <things>
    while (xml.readNextStartElement()) {
        if (xml.name() == u"parameters") {
            while (xml.readNextStartElement()) {
                QXmlStreamAttributes attributes = xml.attributes();
                if (xml.name() == u"experiment") {
                    experimentName = attributes.value("name").toString();
                } else if(xml.name() == u"dataset") {
                    embedded = attributes.hasAttribute("embedded");
                    path = attributes.value(embedded ? "embedded" : "path").toString();
                    if (attributes.hasAttribute("overlay")) {
                        overlay = static_cast<bool>(attributes.value("overlay").toInt());
                    }
                } else if (xml.name() == u"guiMode") {
                    if (attributes.value("mode").toString() == "proof reading") {
                        Annotation::singleton().guiMode = GUIMode::ProofReading;
                    }
                } else if(xml.name() == u"MovementArea") {
                    std::unordered_map<QString, int> attrs;
                    for (const auto & a : attributes) {
                        attrs[a.name().toString()] = a.value().toInt();
                    }
                    movementAreaMin = {attrs["min.x"], attrs["min.y"], attrs["min.z"]};
                    if (attrs.count("size.x") && attrs.count("size.y") && attrs.count("size.z")) {
                        Coordinate movementAreaSize{attrs["size.x"], attrs["size.y"], attrs["size.z"]};
                        movementAreaMax = movementAreaMin + movementAreaSize;
                    } else { // old max-inclusive movement area
                        // The movement area will appear smaller by 1 compared to before. But the data is still contained in the kzip.
                        // If we instead incremented it by 1 to keep appearance consistent to before,
                        // the newly saved kzip would have a different movement area than before which might break client code.
                        movementAreaMax = {attrs["max.x"], attrs["max.y"], attrs["max.z"]};
                    }
                }
                xml.skipCurrentElement();
            }
        }
        xml.skipCurrentElement();
    }
    if (embedded) {
        Annotation::singleton().embeddedDataset = path;
    } else if (experimentName != Dataset::current().experimentname || (overlay && !Segmentation::singleton().enabled)) {
        auto & loader = state->viewer->window->widgetContainer.datasetLoadWidget;
        /* loadDataset is silent here and says nothing when it fails, e.g. offline or with the
         * .k.toml moved. Going on would open the annotation on the dataset already loaded, so
         * fail the open with the reason (see DatasetUnavailable). An annotation that names no
         * dataset path still opens on the current dataset, as before. */
        if (!loader.loadDataset(overlay, path, true) && !path.isEmpty()) {
            const auto name = experimentName.isEmpty() ? QObject::tr("its dataset") : QObject::tr("its dataset, %1,").arg(experimentName);
            throw DatasetUnavailable(QObject::tr("The annotation could not be opened: %1 did not load. %2")
                                     .arg(name).arg(loader.lastLoadError.isEmpty() ? path : loader.lastLoadError).toStdString());
        }
    }
    if (!merge) {
        Annotation::singleton().updateMovementArea(movementAreaMin, movementAreaMax);//range checked
    }
    file.close();
}

std::vector<EmbeddedScript> annotationFileLoad(const QString & filename, bool mergeSkeleton, const QString & treeCmtOnMultiLoad) {
    QElapsedTimer time;
    time.start();
    std::vector<EmbeddedScript> scripts;
    QSet<QString> nonExtraFiles;
    QRegularExpression cubeRegEx(R"regex(.*mag(?P<mag>[0-9]+)x(?P<x>[0-9]+)y(?P<y>[0-9]+)z(?P<z>[0-9]+)(\.seg\.sz|\.segmentation\.snappy))regex");
    QFile f(filename);
    (void)f.open(QIODevice::ReadOnly);// if it fails, there is no map, and QuaZip reports it below
    auto * fmap = f.map(0, f.size());
    auto data = QByteArray::fromRawData(reinterpret_cast<const char *>(fmap), f.size());
    QBuffer buffer = fmap ? &data : QBuffer{};
    QuaZip archive = fmap ? QuaZip(&buffer) : QuaZip(filename);
    if (!fmap) {
        qDebug() << "loading file without memory map (because it failed)";
    }
    if (archive.open(QuaZip::mdUnzip)) {
        const auto getSpecificFile = [&archive, &nonExtraFiles](const QString & filename, auto func, bool remember = true){
            if (archive.setCurrentFile(filename)) {
                if (remember) {
                    nonExtraFiles.insert(archive.getCurrentFileName());
                }
                QuaZipFile file(&archive);
                func(file);
            }
        };
        getSpecificFile("annotation.xml", [&archive, &cubeRegEx, mergeSkeleton](auto & file){
            const auto files = archive.getFileNameList();
            const auto hasSnappyCubes = std::find_if(std::cbegin(files), std::cend(files), [&cubeRegEx](const auto & elem){
                return cubeRegEx.match(elem).hasMatch();
            }) != std::cend(files);
            loadDatasetFromAnnotation(file, hasSnappyCubes, mergeSkeleton);
        });
        const auto loadSettings = [&getSpecificFile, &archive](){
            getSpecificFile("settings.ini", [&archive](auto & file){
                QTemporaryFile tempFile;
                if (file.open(QIODevice::ReadOnly | QIODevice::Text) && tempFile.open()) {
                    tempFile.write(Annotation::singleton().extraFiles[archive.getCurrentFileName()] = file.readAll());
                    tempFile.close();// QSettings wants to reopen it
                    state->mainWindow->loadCustomPreferences(tempFile.fileName(), true);
                } else {
                    throw std::runtime_error("couldn’t store custom settings.ini from annotation file to a temporary file");
                }
            });
        };
        loadSettings();// load custom settings before and after loading a dataset
        if (Annotation::singleton().embeddedDataset) {
            const auto path = Annotation::singleton().embeddedDataset.value();
            getSpecificFile(path, [&path](auto & file){
                file.open(QIODevice::ReadOnly);
                state->viewer->window->widgetContainer.datasetLoadWidget.loadDataset(file.readAll(), true, path, true);
            }, false);
        }
        for (auto valid = archive.goToFirstFile(); valid; valid = archive.goToNextFile()) {
            const auto match = cubeRegEx.match(archive.getCurrentFileName());
            if (match.hasMatch()) {
                if (!Segmentation::singleton().enabled) {
                    state->viewer->window->widgetContainer.datasetLoadWidget.loadDataset(true);// enable overlay
                }
                nonExtraFiles.insert(archive.getCurrentFileName());
                QuaZipFile file(&archive);
                file.open(QIODevice::ReadOnly);
                const auto cubeCoord = CoordOfCube(match.captured("x").toInt(), match.captured("y").toInt(), match.captured("z").toInt());
                const auto anisoMags = Dataset::current().api == Dataset::API::PyKnossos;
                const auto cubeMagnification = anisoMags ? match.captured("mag").toInt() - 1 : static_cast<int>(std::log2(match.captured("mag").toInt()));
                Loader::Controller::singleton().snappyCacheSupplySnappy(Segmentation::singleton().layerId, cubeCoord, cubeMagnification, file.readAll().toStdString());
            }
        }
        loadSettings();
        getSpecificFile("mergelist.txt", [](auto & file){
            Segmentation::singleton().mergelistLoad(file);
        });
        getSpecificFile("microworker.txt", [](auto & file){
            Segmentation::singleton().jobLoad(file);
        });
        //load skeleton after mergelist as it may depend on a loaded segmentation
        std::unordered_map<decltype(treeListElement::treeID), std::reference_wrapper<treeListElement>> treeMap;
        getSpecificFile("annotation.xml", [&treeMap, mergeSkeleton, treeCmtOnMultiLoad](auto & file){
            treeMap = Skeletonizer::singleton().loadXmlSkeleton(file, mergeSkeleton, treeCmtOnMultiLoad);
        });
        for (auto valid = archive.goToFirstFile(); valid; valid = archive.goToNextFile()) { // after annotation.xml, because loading .xml clears skeleton
            const QRegularExpression meshRegEx(R"regex([0-9]*\.ply)regex");
            const QRegularExpression nmlRegEx(R"regex(.*\.nml)regex");
            auto fileName = archive.getCurrentFileName();
            if (meshRegEx.match(fileName).hasMatch()) {
                nonExtraFiles.insert(fileName);
                QuaZipFile file(&archive);
                auto nameWithoutExtension = fileName;
                nameWithoutExtension.chop(4);
                bool validId = false;
                auto treeId = boost::make_optional<std::uint64_t>(nameWithoutExtension.toULongLong(&validId));
                if (!validId) {
                    qDebug() << "Filename not of the form <tree id>.ply, so loading as new tree:" << fileName;
                    treeId = boost::none;
                } else if (mergeSkeleton) {
                    const auto iter = treeMap.find(treeId.get());
                    if (iter != std::end(treeMap)) {
                        treeId = iter->second.get().treeID;
                    } else {
                        if (!Skeletonizer::singleton().findTreeByTreeID(treeId.get())) {
                            qDebug() << "Tree not found for this mesh, loading as new tree:" << fileName;
                            treeId = boost::none;
                        }
                    }
                }
                Skeletonizer::singleton().loadMesh(file, treeId, fileName);
            }
            if (nmlRegEx.match(fileName).hasMatch()) {// PyK *.nml inside an *.nmx
                nonExtraFiles.insert(fileName);
                QuaZipFile file(&archive);
                Skeletonizer::singleton().loadXmlSkeleton(file, mergeSkeleton, fileName);
                mergeSkeleton = true;// support loading multiple files
            }
        }
        state->viewer->loader_notify();
        for (auto valid = archive.goToFirstFile(); valid; valid = archive.goToNextFile()) {
            if (!nonExtraFiles.contains(archive.getCurrentFileName())) {
                QuaZipFile file(&archive);
                file.open(QIODevice::ReadOnly);
                const auto & bytes = Annotation::singleton().extraFiles[archive.getCurrentFileName()] = file.readAll();
                if (archive.getCurrentFileName().endsWith(".py")) {// kept either way, so that it is saved again
                    scripts.push_back({archive.getCurrentFileName(), bytes});
                }
            }
        }
    } else {
        throw std::runtime_error(QObject::tr("opening %1 for reading failed").arg(filename).toStdString());
    }
    if (Annotation::singleton().embeddedDataset) {
        state->viewer->updateDatasetMag();// restart loader after all extra files are available
    }
    qDebug() << "annotationFileLoad took" << time.nsecsElapsed() / 1e9 << "s";
    return scripts;
}

AnnotationSnapshot annotationSnapshot(const QString & filename, const bool onlySelectedTrees, const bool saveTime, const bool saveDatasetPath) {
    static_assert(std::is_same_v<GLfloat, float> && std::is_same_v<GLuint, std::uint32_t>, "AnnotationSnapshot::Mesh holds getMesh()'s arrays");
    QElapsedTimer time;
    time.start();
    AnnotationSnapshot snapshot;
    snapshot.filename = filename;
    snapshot.extraFiles = Annotation::singleton().extraFiles;
    const auto written = [](auto && save){
        QByteArray bytes;
        QBuffer buffer(&bytes);
        buffer.open(QIODevice::WriteOnly);
        save(buffer);
        buffer.close();
        return bytes;
    };
    snapshot.xml = written([&](QIODevice & out){ Skeletonizer::singleton().saveXmlSkeleton(out, onlySelectedTrees, saveTime, saveDatasetPath); });
    if (Segmentation::singleton().hasObjects() && !onlySelectedTrees) {
        snapshot.mergelist = written([](QIODevice & out){ Segmentation::singleton().mergelistSave(out); });
    }
    if (Segmentation::singleton().job.id != 0) {
        snapshot.job = written([](QIODevice & out){ Segmentation::singleton().jobSave(out); });
    }
    for (const auto & tree : state->skeletonState->trees) {
        if ((!onlySelectedTrees || tree.selected) && tree.mesh != nullptr) {
            auto [vertexComponents, colors, indices] = Skeletonizer::singleton().getMesh(tree);// GL, so here
            snapshot.meshes.push_back({tree.treeID, !tree.mesh->useTreeColor, Annotation::singleton().savePlyAsBinary, std::move(vertexComponents), std::move(colors), std::move(indices)});
        }
    }
    if (!onlySelectedTrees && Segmentation::singleton().enabled) {
        const auto guard = Loader::Controller::singleton().getAllModifiedCubes(Segmentation::singleton().layerId);
        const auto & cubes = guard.cubes;
        for (std::size_t i = 0; i < cubes.size(); ++i) {
            const auto mag = Dataset::current().api == Dataset::API::PyKnossos ? i + 1 : std::pow(2, i);
            const auto nameTemplate = QString("%1_mag%2x%3y%4z%5.seg.sz").arg(Dataset::current().experimentname).arg(QString::number(mag));
            for (const auto & pair : cubes[i]) {
                const auto cubeCoord = pair.first;
                snapshot.cubes.emplace_back(nameTemplate.arg(cubeCoord.x).arg(cubeCoord.y).arg(cubeCoord.z), pair.second);
            }
        }
    }
    qDebug() << "annotation copied for saving" << time.nsecsElapsed() / 1e9 << "s";
    return snapshot;
}

namespace {
/* Deflating is most of a large save's work, and one deflate stream runs on one core. So each
 * entry is cut into pieces that are deflated on every core and laid end to end, as pigz does.
 * Each piece is primed with the 32 KiB before it, so it compresses almost as well as one stream
 * would. Each ends on a byte boundary (Z_SYNC_FLUSH), the last on Z_FINISH. Together they are
 * one ordinary deflate stream, which the entry carries raw with the CRC combined from the
 * pieces'. */
constexpr std::size_t deflatePieceBytes = 1 << 20;
constexpr std::size_t deflateWindowBytes = 32 * 1024;

struct DeflatePiece {
    std::size_t entry;
    const char * begin;
    std::size_t length;
    std::size_t primer;// bytes before begin that prime the dictionary
    bool last;
    QByteArray deflated;
    uLong crc{0};
};

void deflatePiece(DeflatePiece & piece) {
    piece.crc = crc32(crc32(0L, Z_NULL, 0), reinterpret_cast<const Bytef *>(piece.begin), static_cast<uInt>(piece.length));
    z_stream stream{};
    if (deflateInit2(&stream, Z_BEST_SPEED, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
        throw std::runtime_error("deflate could not start");
    }
    const auto end = qScopeGuard([&stream]{ deflateEnd(&stream); });
    if (piece.primer != 0 && deflateSetDictionary(&stream, reinterpret_cast<const Bytef *>(piece.begin - piece.primer), static_cast<uInt>(piece.primer)) != Z_OK) {
        throw std::runtime_error("deflate could not be primed");
    }
    const int flush = piece.last ? Z_FINISH : Z_SYNC_FLUSH;
    std::size_t done = 0;
    piece.deflated.resize(static_cast<int>(deflateBound(&stream, piece.length) + 64));// + the sync flush's empty block
    stream.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(piece.begin));
    stream.avail_in = static_cast<uInt>(piece.length);
    for (;;) {
        stream.next_out = reinterpret_cast<Bytef *>(piece.deflated.data()) + done;
        stream.avail_out = static_cast<uInt>(piece.deflated.size() - done);
        const auto ret = deflate(&stream, flush);
        done = piece.deflated.size() - stream.avail_out;
        if (ret == Z_STREAM_ERROR) {
            throw std::runtime_error("deflate failed");
        }
        // a sync flush is complete once deflate returns with output space left over
        if (piece.last ? ret == Z_STREAM_END : stream.avail_out != 0) {
            break;
        }
        piece.deflated.resize(piece.deflated.size() * 2);
    }
    piece.deflated.resize(static_cast<int>(done));
}
}// namespace

void annotationWrite(AnnotationSnapshot & snapshot) {
    QElapsedTimer time;
    time.start();
    const auto & filename = snapshot.filename;
    QSaveFile file(filename);
    file.setDirectWriteFallback(true);// where no file can be made beside it, write in place as before
    if (!file.open(QIODevice::WriteOnly)) {
        throw std::runtime_error(QObject::tr("opening %1 for writing failed: %2").arg(filename).arg(file.errorString()).toStdString());
    }
    QuaZip archive_write(&file);
    archive_write.setAutoClose(false);// committed below, once every entry is in
    if (!archive_write.open(QuaZip::mdCreate)) {
        throw std::runtime_error(QObject::tr("opening %1 for writing failed").arg(filename).toStdString());
    }
    std::vector<QByteArray> plys(snapshot.meshes.size());
    try {
        std::vector<std::size_t> ids(snapshot.meshes.size());
        std::iota(std::begin(ids), std::end(ids), 0);
        QtConcurrent::blockingMap(ids, [&snapshot, &plys](const auto id){
            QBuffer buffer(&plys[id]);
            buffer.open(QIODevice::WriteOnly);
            auto & mesh = snapshot.meshes[id];
            Skeletonizer::writePly(buffer, mesh.treeID, mesh.withColors, mesh.binary, mesh.vertexComponents, mesh.colors, mesh.indices);
        });
    } catch (QException & e) {// any exception gets rethrown as Q(Unhandled)Exception but we only handle std::exception upwards
        throw std::runtime_error("couldn’t generate ply");
    }
    struct Entry {
        QString name;
        const char * data;
        std::size_t size;
        QString what;// for an error
    };
    std::vector<Entry> entries;// in the order they are written
    for (auto it = std::cbegin(snapshot.extraFiles); it != std::cend(snapshot.extraFiles); ++it) {
        entries.push_back({it.key(), it.value().constData(), static_cast<std::size_t>(it.value().size()), QString("extra file %1").arg(it.key())});
    }
    entries.push_back({"annotation.xml", snapshot.xml.constData(), static_cast<std::size_t>(snapshot.xml.size()), "skeleton"});
    if (snapshot.mergelist) {
        entries.push_back({"mergelist.txt", snapshot.mergelist->constData(), static_cast<std::size_t>(snapshot.mergelist->size()), "mergelist"});
    }
    if (snapshot.job) {
        entries.push_back({"microworker.txt", snapshot.job->constData(), static_cast<std::size_t>(snapshot.job->size()), "segmentation job"});
    }
    for (std::size_t i = 0; i < plys.size(); ++i) {
        const auto name = QString::number(snapshot.meshes[i].treeID) + ".ply";
        entries.push_back({name, plys[i].constData(), static_cast<std::size_t>(plys[i].size()), name});
    }
    for (const auto & [name, cube] : snapshot.cubes) {
        entries.push_back({name, cube.data(), cube.size(), "snappy cube"});
    }
    QElapsedTimer deflateTime;
    deflateTime.start();
    std::vector<DeflatePiece> pieces;// each entry's pieces in a row
    for (std::size_t i = 0; i < entries.size(); ++i) {
        for (std::size_t offset = 0;; offset += deflatePieceBytes) {
            const auto length = std::min(deflatePieceBytes, entries[i].size - offset);
            const bool last = offset + length == entries[i].size;
            pieces.push_back({i, entries[i].data + offset, length, std::min(deflateWindowBytes, offset), last, {}});
            if (last) {
                break;
            }
        }
    }
    try {
        QtConcurrent::blockingMap(pieces, deflatePiece);
    } catch (QException & e) {
        throw std::runtime_error((filename + ": deflating failed").toStdString());
    }
    qDebug() << "deflating" << pieces.size() << "pieces of" << entries.size() << "entries" << deflateTime.nsecsElapsed() / 1e9 << "s";
    for (auto piece = std::cbegin(pieces); piece != std::cend(pieces);) {
        const auto & entry = entries[piece->entry];
        const auto first = piece;
        uLong crc = piece->crc;
        while (!(piece++)->last) {
            crc = crc32_combine(crc, piece->crc, static_cast<z_off_t>(piece->length));
        }
        auto fileinfo = QuaZipNewInfo(entry.name);
        //without permissions set, some archive utilities will not grant any on extract
        fileinfo.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ReadGroup | QFileDevice::ReadOther);
        fileinfo.uncompressedSize = entry.size;
        QuaZipFile file_write(&archive_write);
        bool ok = file_write.open(QIODevice::WriteOnly, fileinfo, nullptr, crc, Z_DEFLATED, Z_BEST_SPEED, true);
        for (auto part = first; ok && part != piece; ++part) {
            ok = file_write.write(part->deflated) == part->deflated.size();
        }
        if (!ok) {
            throw std::runtime_error(QString("%1: saving %2 failed").arg(filename, entry.what).toStdString());
        }
    }
    archive_write.close();
    if (archive_write.getZipError() != ZIP_OK) {
        throw std::runtime_error(QObject::tr("finishing %1 failed").arg(filename).toStdString());
    }
    if (!file.commit()) {
        throw std::runtime_error(QObject::tr("writing %1 failed: %2").arg(filename).arg(file.errorString()).toStdString());
    }
    qDebug() << "annotation written" << time.nsecsElapsed() / 1e9 << "s";
}

void annotationFileSave(const QString & filename, const bool onlySelectedTrees, const bool saveTime, const bool saveDatasetPath) {
    auto snapshot = annotationSnapshot(filename, onlySelectedTrees, saveTime, saveDatasetPath);
    annotationWrite(snapshot);
    Annotation::singleton().setUnsavedChanges(false);
}

void nmlExport(const QString & filename) {
    QFile file(filename);
    (void)file.open(QIODevice::WriteOnly);// as before, a file that cannot be written gets nothing
    Skeletonizer::singleton().saveXmlSkeleton(file);
    file.close();
}

/** This is a replacement for the old updateFileName
    It decides if a skeleton file has a revision(case 1) or not(case2).
    if case1 the revision substring is extracted, incremented and will be replaced.
    if case2 an initial revision will be inserted.
    This method is actually only needed for the save or save as slots, if incrementFileName is selected
*/
/* With auto increment every save, and so every autosave, writes another full copy: on a
 * 279k-row project that is 16 to 34 MB every five minutes, and nothing ever removed them. This
 * keeps the newest `keep` numbered copies of the file just written, the file itself among them,
 * and removes older ones. Only siblings in the same folder named <stem>.<number>.k.zip, with the
 * same stem and a lower number, count: an unnumbered file (a downloaded starter), another
 * annotation, and copies numbered higher (after reopening an older one) are never touched.
 * Returns the names removed. */
QStringList pruneNumberedCopies(const QString & savedFile, const int keep) {
    static const QRegularExpression numbered{R"(^(.+)\.([0-9]+)\.k\.zip$)"};
    QStringList removed;
    const QFileInfo saved{savedFile};
    const auto match = numbered.match(saved.fileName());
    if (keep <= 0 || !match.hasMatch()) {
        return removed;
    }
    const auto stem = match.captured(1);
    const auto number = match.captured(2).toULongLong();
    std::vector<std::pair<qulonglong, QString>> older;
    const auto dir = saved.dir();
    for (const auto & name : dir.entryList({"*.k.zip"}, QDir::Files)) {
        const auto sibling = numbered.match(name);
        if (sibling.hasMatch() && sibling.captured(1) == stem && sibling.captured(2).toULongLong() < number) {
            older.emplace_back(sibling.captured(2).toULongLong(), name);
        }
    }
    std::sort(std::begin(older), std::end(older), [](const auto & lhs, const auto & rhs){ return lhs.first > rhs.first; });
    for (std::size_t i = static_cast<std::size_t>(keep) - 1; i < older.size(); ++i) {// keep - 1 older ones stay
        if (QFile::remove(dir.filePath(older[i].second))) {
            removed << older[i].second;
        }
    }
    return removed;
}

QString updatedFileName(QString fileName) {
    QRegularExpression versionRegEx{R"regex((\.)(?P<version>[0-9]+)(\.k.zip))regex"};
    const auto match = versionRegEx.match(fileName);
    if (match.hasMatch()) {
        const auto incrementedVersion = match.capturedView(u"version").toInt() + 1;
        return fileName.replace(match.capturedStart("version"), match.capturedLength("version"), QString("%1").arg(incrementedVersion, 3, 10, QChar('0')));// replace version chars, pad with zeroes to minimum length of 3
    } else {
        QFileInfo info(fileName);
        return info.dir().absolutePath() + "/" + info.baseName() + ".001." + info.completeSuffix();
    }
}

std::vector<std::tuple<uint8_t, uint8_t, uint8_t>> loadLookupTable(const QString & path) {
    auto kill = [&path](){
        const auto msg = QObject::tr("Failed to open LUT file: »%1«").arg(path);
        qWarning() << msg;
        throw std::runtime_error(msg.toUtf8());
    };

    const std::size_t expectedBinaryLutSize = 256 * 3;//RGB
    std::vector<std::tuple<uint8_t, uint8_t, uint8_t>> table;
    QFile overlayLutFile(path);
    if (overlayLutFile.open(QIODevice::ReadOnly)) {
        if (overlayLutFile.size() == expectedBinaryLutSize) {//imageJ binary LUT
            const auto buffer = overlayLutFile.readAll();
            table.resize(256);
            for (int i = 0; i < 256; ++i) {
                table[i] = std::make_tuple(static_cast<uint8_t>(buffer[i]), static_cast<uint8_t>(buffer[256 + i]), static_cast<uint8_t>(buffer[512 + i]));
            }
        } else {//json
            QJsonDocument json_conf = QJsonDocument::fromJson(overlayLutFile.readAll());
            const auto jarray = json_conf.array();
            if (!json_conf.isArray() || jarray.size() != 256) {//dataset adjustment currently requires 256 values
                kill();
            }
            table.resize(jarray.size());
            for (int i = 0; i < jarray.size(); ++i) {
                table[i] = std::make_tuple(jarray[i][0].toInt(), jarray[i][1].toInt(), (jarray[i][2].toInt()));
            }
        }
    } else {
        kill();
    }
    return table;
}
