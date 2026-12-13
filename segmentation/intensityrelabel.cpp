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

#include "intensityrelabel.h"

#include "segmentation/morphregion.h"

#include "annotation/annotation.h"
#include "dataset.h"
#include "segmentation/cubeloader.h"
#include "segmentation/segmentation.h"
#include "segmentation/undostack.h"
#include "stateInfo.h"
#include "viewer.h"

#include <QApplication>
#include <QObject>

#include <algorithm>
#include <optional>
#include <unordered_set>

namespace {

/* How much of the volume one run may touch.
 *
 * Unlike a morphology run this holds nothing per voxel — two passes over the cubes in
 * place — so the cap is about time rather than memory: 512³ is two passes over 134 M
 * voxels, about a second. The supercube resident around the crosshair is an 896-voxel box
 * at magnification 1, so this is what limits a large request, not residency. */
constexpr std::size_t MAX_REGION_VOXELS = 512u * 512u * 512u;

Coordinate componentMin(const Coordinate & a, const Coordinate & b) {
    return {std::min(a.x, b.x), std::min(a.y, b.y), std::min(a.z, b.z)};
}
Coordinate componentMax(const Coordinate & a, const Coordinate & b) {
    return {std::max(a.x, b.x), std::max(a.y, b.y), std::max(a.z, b.z)};
}

QString layerName(const std::size_t layer) {
    const auto & dataset = Dataset::datasets[layer];
    const auto name = !dataset.description.isEmpty() ? dataset.description : dataset.experimentname;
    return name.isEmpty() ? QObject::tr("Layer %1").arg(layer) : name;
}

/* The image intensity at a global coordinate, or nothing where its block is not in memory.
 *
 * Remembers the block it last looked in, because both passes walk the region block by
 * block and so ask about the same image block for long runs; going through
 * readLayerVoxel() instead would take the cube-table mutex once per voxel. The image
 * layer's own block shape and magnification are used throughout — they need not match the
 * segmentation's, and where the image is coarser one image voxel simply decides several
 * label voxels. */
class ImageSampler {
    const std::size_t layer;
    const Coordinate cubeShape;
    const floatCoordinate scaleFactor;
    CoordOfCube lastCube;
    bool haveLast{false};
    const std::uint8_t * cube{nullptr};

public:
    explicit ImageSampler(const std::size_t layer)
        : layer{layer}, cubeShape{Dataset::datasets[layer].cubeShape}, scaleFactor{Dataset::datasets[layer].scaleFactor} {}

    std::optional<std::uint8_t> operator()(const Coordinate & pos) {
        const auto cubeCoord = pos.cube(cubeShape, scaleFactor);
        if (!haveLast || cubeCoord != lastCube) {
            lastCube = cubeCoord;
            haveLast = true;
            cube = static_cast<const std::uint8_t *>(residentCubePointer(layer, cubeCoord));
        }
        if (cube == nullptr) {
            return std::nullopt;
        }
        const auto in = pos.insideCube(cubeShape, scaleFactor);
        return cube[(static_cast<std::size_t>(in.z) * cubeShape.y + in.y) * cubeShape.x + in.x];
    }
};

/* Whether an id is part of the object being relabelled, remembering the last answer: a
 * region is mostly long runs of one id, and a merged object can have many. */
class Membership {
    const std::unordered_set<std::uint64_t> ids;
    std::uint64_t last{0};
    bool lastIn{false};
    bool haveLast{false};

public:
    explicit Membership(const std::vector<std::uint64_t> & selected) : ids{std::begin(selected), std::end(selected)} {}
    bool operator()(const std::uint64_t id) {
        if (!haveLast || id != last) {
            last = id;
            lastIn = ids.count(id) != 0;
            haveLast = true;
        }
        return lastIn;
    }
    bool contains(const std::uint64_t id) const { return ids.count(id) != 0; }
};

QString sideWord(const intensity::Side side) {
    return side == intensity::Side::Above ? QObject::tr("brighter") : QObject::tr("darker");
}

QString distribution(const intensity::Histogram & histogram) {
    return QObject::tr("intensity 5% %1 · median %2 · 95% %3")
            .arg(histogram.percentile(0.05)).arg(histogram.percentile(0.5)).arg(histogram.percentile(0.95));
}

IntensityRelabelReport run(const IntensityRelabelRequest & request) {
    IntensityRelabelReport report;
    auto & seg = Segmentation::singleton();
    const auto what = QObject::tr("Relabel by intensity");

    if (!seg.enabled || !seg.hasSegData()) {
        report.message = QObject::tr("%1: there is no segmentation layer to work on.").arg(what);
        return report;
    }
    if (request.imageLayer >= Dataset::datasets.size() || Dataset::datasets[request.imageLayer].isOverlay()) {
        report.message = QObject::tr("%1: choose an image layer to threshold.").arg(what);
        return report;
    }
    const auto & image = Dataset::datasets[request.imageLayer];
    if (!image.loadingEnabled) {
        report.message = QObject::tr("%1: the image layer “%2” is switched off in Layers, so none of it is loaded.")
                .arg(what).arg(layerName(request.imageLayer));
        return report;
    }
    if (Annotation::singleton().magLock && Dataset::datasets[seg.layerId].magIndex != Annotation::singleton().magLock.value()) {
        report.message = QObject::tr("%1: painting is locked to another magnification.").arg(what);
        return report;
    }
    const auto ids = seg.selectedSubobjectIds(request.fragmentsOnly);
    if (ids.empty()) {
        report.message = QObject::tr("%1: select an object first.").arg(what);
        return report;
    }
    Membership inObject{ids};
    if (request.target == IntensityRelabelRequest::Target::ExistingId && inObject.contains(request.targetId)) {
        report.message = QObject::tr("%1: id %2 is part of the selected object, so relabelling to it would change nothing.")
                .arg(what).arg(request.targetId);
        return report;
    }

    const auto & segData = Dataset::datasets[seg.layerId];
    const Coordinate step{std::max(1, static_cast<int>(segData.scaleFactor.x)),
                          std::max(1, static_cast<int>(segData.scaleFactor.y)),
                          std::max(1, static_cast<int>(segData.scaleFactor.z))};
    const auto areaMin = Annotation::singleton().movementAreaMin;
    const auto areaMax = Annotation::singleton().movementAreaMax - 1;// exclusive, as everywhere
    const auto resident = residentBoxAround(state->viewerState->currentPosition);
    const auto limitMin = componentMax(areaMin, resident.first);
    const auto limitMax = componentMin(areaMax, resident.second);

    auto extent = std::max(1, request.extent);
    bool extentReduced = false;
    while (true) {
        const auto side = static_cast<std::size_t>(extent);
        if (side * side * side <= MAX_REGION_VOXELS || extent <= 1) {
            break;
        }
        extent = extent * 3 / 4;
        extentReduced = true;
    }

    const auto centre = state->viewerState->currentPosition;
    const int centreArr[3]{centre.x, centre.y, centre.z};
    const int stepArr[3]{step.x, step.y, step.z};
    const int noPad[3]{0, 0, 0};// nothing here looks past the voxel it decides
    const int limitMinArr[3]{limitMin.x, limitMin.y, limitMin.z};
    const int limitMaxArr[3]{limitMax.x, limitMax.y, limitMax.z};
    const auto region = morphregion::plan(centreArr, extent, stepArr, noPad, limitMinArr, limitMaxArr);
    if (region.empty) {
        report.message = QObject::tr("%1: there is nothing to work on at the crosshair.").arg(what);
        return report;
    }
    const Coordinate first{region.write.first[0], region.write.first[1], region.write.first[2]};
    const Coordinate last{region.write.last[0], region.write.last[1], region.write.last[2]};

    /* Both layers' blocks have to be present. A missing segmentation block reads as
     * background, so the object would just be absent there; a missing image block has no
     * value to compare at all. Either way the honest answer is to wait, not to do part of
     * the region and say nothing. */
    const auto residency = regionCubeResidency(first, last);
    if (!residency.second.empty()) {
        report.message = QObject::tr("%1: %n segmentation block(s) in the region are still loading — try again in a moment.", "",
                                     static_cast<int>(residency.second.size())).arg(what);
        return report;
    }
    {
        const auto cubeBegin = image.global2cube(first);
        const auto cubeEnd = image.global2cube(last) + 1;
        int missing = 0;
        for (int z = cubeBegin.z; z < cubeEnd.z; ++z)
        for (int y = cubeBegin.y; y < cubeEnd.y; ++y)
        for (int x = cubeBegin.x; x < cubeEnd.x; ++x) {
            missing += residentCubePointer(request.imageLayer, CoordOfCube(x, y, z)) == nullptr ? 1 : 0;
        }
        if (missing != 0) {
            report.message = QObject::tr("%1: %n image block(s) in the region are still loading — try again in a moment.", "", missing).arg(what);
            return report;
        }
    }

    // pass one: what the object looks like here, and how much of it is past the threshold
    ImageSampler sample{request.imageLayer};
    std::optional<Coordinate> firstHit;// where a new object is said to be, for jumping to it later
    readRegion(first, last, [&](const std::uint64_t voxel, const Coordinate & pos){
        if (!inObject(voxel)) {
            return;
        }
        if (const auto value = sample(pos)) {
            report.histogram.add(*value);
            if (!firstHit && intensity::selects(*value, request.threshold, request.side)) {
                firstHit = pos;
            }
        }
    });

    const auto & histogram = report.histogram;
    report.ok = true;
    if (histogram.total == 0) {
        report.message = QObject::tr("%1: none of the selected object is in this region — move the crosshair onto it.").arg(what);
        return report;
    }
    const auto selected = histogram.selected(request.threshold, request.side);
    const auto percent = 100.0 * static_cast<double>(selected) / static_cast<double>(histogram.total);
    const auto where = QObject::tr("over a %1-voxel region about the crosshair").arg(extent);
    QString notes;
    if (extentReduced) {
        notes += QObject::tr(" The region was reduced to keep the run short.");
    }
    const Coordinate wantMin{centre.x - (extent / 2) * step.x, centre.y - (extent / 2) * step.y, centre.z - (extent / 2) * step.z};
    const Coordinate wantMax{centre.x + (extent / 2) * step.x, centre.y + (extent / 2) * step.y, centre.z + (extent / 2) * step.z};
    if (componentMax(wantMin, limitMin) != wantMin || componentMin(wantMax, limitMax) != wantMax) {
        notes += QObject::tr(" It was cut short by the movement area or the loaded blocks.");
    }
    if (image.scaleFactor.x > segData.scaleFactor.x || image.scaleFactor.y > segData.scaleFactor.y || image.scaleFactor.z > segData.scaleFactor.z) {
        notes += QObject::tr(" The image is at a coarser magnification than the segmentation, so each image voxel decides several label voxels.");
    }

    if (request.previewOnly) {
        report.message = QObject::tr("Preview: the object has %1 voxels %2 (%3). %4 of them (%5%) are %6 than %7.")
                .arg(histogram.total).arg(where).arg(distribution(histogram))
                .arg(selected).arg(percent, 0, 'f', 1).arg(sideWord(request.side)).arg(request.threshold) + notes;
        return report;
    }
    if (selected == 0) {
        report.message = QObject::tr("%1: none of the object's %2 voxels here is %3 than %4 (%5).")
                .arg(what).arg(histogram.total).arg(sideWord(request.side)).arg(request.threshold).arg(distribution(histogram)) + notes;
        return report;
    }

    // pass two: the write, as one undo step that also takes back any object made for it
    const UndoScope undoScope(QObject::tr("Relabel by intensity"));
    std::uint64_t target = seg.getBackgroundId();
    QString targetName = QObject::tr("the background");
    if (request.target == IntensityRelabelRequest::Target::NewObject) {
        target = seg.nextFreeSubobjectId();
        seg.createObjectForSubobject(target, firstHit.value_or(centre));
        targetName = QObject::tr("new id %1").arg(target);
    } else if (request.target == IntensityRelabelRequest::Target::ExistingId) {
        target = request.targetId;
        if (target != seg.getBackgroundId() && !seg.subobjectExists(target)) {
            seg.createObjectForSubobject(target, firstHit.value_or(centre));// so it shows in the inventory
        }
        targetName = target == seg.getBackgroundId() ? targetName : QObject::tr("id %1").arg(target);
    }
    report.targetId = target;

    ImageSampler writeSample{request.imageLayer};
    std::uint64_t relabelled = 0;
    const auto cubes = rewriteVoxels(first, last, [&](const std::uint64_t current, const Coordinate & pos) -> std::optional<std::uint64_t> {
        if (!inObject(current)) {
            return std::nullopt;
        }
        const auto value = writeSample(pos);
        if (!value || !intensity::selects(*value, request.threshold, request.side)) {
            return std::nullopt;
        }
        ++relabelled;
        return target;
    });
    report.relabelled = relabelled;
    report.cubesWritten = cubes.size();
    report.wrote = relabelled != 0;

    report.message = QObject::tr("%1: %2 of the object's %3 voxels (%4%) were %5 than %6 and are now %7, in %n block(s), %8.", "",
                                 static_cast<int>(report.cubesWritten))
            .arg(what).arg(relabelled).arg(histogram.total).arg(percent, 0, 'f', 1)
            .arg(sideWord(request.side)).arg(request.threshold).arg(targetName).arg(where) + notes;
    return report;
}

}// namespace

std::vector<std::pair<std::size_t, QString>> intensityImageLayers() {
    std::vector<std::pair<std::size_t, QString>> layers;
    for (std::size_t i = 0; i < Dataset::datasets.size(); ++i) {
        if (!Dataset::datasets[i].isOverlay()) {
            layers.emplace_back(i, layerName(i));
        }
    }
    return layers;
}

IntensityRelabelReport runIntensityRelabel(const IntensityRelabelRequest & request) {
    /* Suspended as morphology and the flood fill are: two synchronous passes over the
     * overlay, and a repaint between them would draw a half-relabelled object. Nothing in
     * here returns to the event loop or moves the view, so no load starts and nothing is
     * evicted from under either pass. */
    QApplication::setOverrideCursor(Qt::WaitCursor);
    auto report = state->viewer->suspend([&request]{ return run(request); });
    QApplication::restoreOverrideCursor();
    if (report.wrote) {
        state->viewer->run();
    }
    return report;
}
