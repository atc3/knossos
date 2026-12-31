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

#include <QByteArray>
#include <QHash>
#include <QString>
#include <QStringList>
#include <QVector>

#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

/* An annotation's own dataset would not load. Opened anyway, on whatever dataset happens to be
 * loaded, its nodes and painting would land in the wrong volume and the next save would write
 * that dataset's path into it, so the open fails instead, with this as the reason. */
struct DatasetUnavailable : std::runtime_error {
    using std::runtime_error::runtime_error;
};

QString annotationFileDefaultName();
QString annotationFileDefaultPath();
void loadDatasetFromAnnotation(class QIODevice & file, bool needOverlay, bool merge);
/* A Python script found in a .k.zip. Loading never runs one: an annotation can come from anyone,
 * so MainWindow::openFileDispatch() asks first. */
struct EmbeddedScript {
    QString name;
    QByteArray source;
};
std::vector<EmbeddedScript> annotationFileLoad(const QString & filename, bool mergeSkeleton, const QString & treeCmtOnMultiLoad = "");
/* What a .k.zip holds, copied out of the annotation so that it can be written on another thread.
 *
 * Deflating and writing are most of a save of a large annotation, and they need nothing that
 * editing can change. So annotationSnapshot() runs on the main thread and takes what
 * editing can change: the skeleton, mergelist and job as text, meshes read back from the
 * GPU, and the edited cubes. annotationWrite() then deflates and writes the copy on any
 * thread. */
struct AnnotationSnapshot {
    QString filename;
    QHash<QString, QByteArray> extraFiles;
    QByteArray xml;
    std::optional<QByteArray> mergelist, job;
    struct Mesh {
        std::uint64_t treeID;
        bool withColors;
        bool binary;
        QVector<float> vertexComponents;
        QVector<std::uint8_t> colors;
        QVector<std::uint32_t> indices;
    };
    std::vector<Mesh> meshes;
    std::vector<std::pair<QString, std::string>> cubes;// entry name, snappy-compressed cube
};
AnnotationSnapshot annotationSnapshot(const QString & filename, const bool onlySelectedTrees = false, const bool saveTime = true, const bool saveDatasetPath = true);
/* Writes to a temporary file beside the target and renames it over the target only after
 * every entry is written, so a failed or interrupted save leaves the previous file whole.
 * Throws std::runtime_error. Touches no annotation state. */
void annotationWrite(AnnotationSnapshot & snapshot);
// both of the above, on the calling thread; then marks the annotation saved
void annotationFileSave(const QString & filename, const bool onlySelectedTrees = false, const bool saveTime = true, const bool saveDatasetPath = true);
void nmlExport(const QString & filename);
QString updatedFileName(QString fileName);
QStringList pruneNumberedCopies(const QString & savedFile, int keep);
std::vector<std::tuple<uint8_t, uint8_t, uint8_t>> loadLookupTable(const QString & path);
