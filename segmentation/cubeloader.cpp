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

#include "cubeloader.h"

#include "annotation/annotation.h"
#include "loader.h"
#include "segmentation.h"
#include "undostack.h"
#include "segcode.h"
#include "segmentationsplit.h"
#include "stateInfo.h"

#include <QMutex>

#include <boost/multi_array.hpp>

#include <chrono>
#include <cstdint>
#include <memory>
#include <limits>

std::pair<bool, void *> getRawCube(const Coordinate & pos, const std::size_t layerIdx = Segmentation::singleton().layerId) {
    QMutexLocker locker(&state->protectCube2Pointer);
    auto * rawcube = cubeQuery(state->cube2Pointer, layerIdx, Dataset::datasets[layerIdx].magIndex, Dataset::datasets[layerIdx].global2cube(pos));
    return std::make_pair(rawcube != nullptr, rawcube);
}

// a segmentation cube holds a 32-bit code per voxel, see segcode.h; an image cube a byte
template<typename T = SegCode>
boost::multi_array_ref<T, 3> getCubeRef(void * const rawcube, const std::size_t layerIdx = Segmentation::singleton().layerId) {
    const auto cubeShape = Dataset::datasets[layerIdx].cubeShape;
    const auto dims = boost::extents[cubeShape.z][cubeShape.y][cubeShape.x];
    return boost::multi_array_ref<T, 3>(reinterpret_cast<T *>(rawcube), dims);
}

// can hold ids as well as raw data
std::optional<std::uint64_t> readLayerVoxel(const Coordinate & pos, const std::size_t layerIdx) {
    auto cubeIt = getRawCube(pos, layerIdx);
    if (!cubeIt.first || (Dataset::datasets[layerIdx].isOverlay() && Annotation::singleton().outsideMovementArea(pos))) {
        return std::nullopt;
    }
    const auto inCube = pos.insideCube(Dataset::datasets[layerIdx].cubeShape, Dataset::datasets[layerIdx].scaleFactor);
    if (Dataset::datasets[layerIdx].isOverlay()) {
        return segcode::decode(getCubeRef<SegCode>(cubeIt.second, layerIdx)[inCube.z][inCube.y][inCube.x]);
    }
    return getCubeRef<std::uint8_t>(cubeIt.second, layerIdx)[inCube.z][inCube.y][inCube.x];
}

std::uint64_t readVoxel(const Coordinate & pos) {
    if (!Segmentation::singleton().enabled) {
        return Segmentation::singleton().getBackgroundId();
    }
    return readLayerVoxel(pos, Segmentation::singleton().layerId).value_or(Segmentation::singleton().getBackgroundId());
}

bool writeVoxel(const Coordinate & pos, const uint64_t value, bool isMarkChanged) {
    auto cubeIt = getRawCube(pos);
    if (Annotation::singleton().outsideMovementArea(pos) || !cubeIt.first) {
        return false;
    }
    UndoStack::singleton().recordCube(Segmentation::singleton().layerId, pos.cube(Dataset::current().cubeShape, Dataset::current().scaleFactor), cubeIt.second);
    const auto inCube = pos.insideCube(Dataset::current().cubeShape, Dataset::current().scaleFactor);
    getCubeRef<SegCode>(cubeIt.second)[inCube.z][inCube.y][inCube.x] = segcode::encode(value);
    if (isMarkChanged) {
        Loader::Controller::singleton().markCubeAsModified(Segmentation::singleton().layerId, pos.cube(Dataset::current().cubeShape, Dataset::current().scaleFactor), Dataset::current().magnification);
    }
    return true;
}

namespace {
/* Which voxels a write is allowed to replace. Resolved once per operation into a plain
 * pair of values so the per-voxel test is two integer compares, not a singleton lookup —
 * writeVoxels() is deliberately written to inline hard and this sits in its inner loop. */
struct PaintGuard {
    Segmentation::PaintTarget target{Segmentation::PaintTarget::Anything};
    std::uint64_t background{0};

    bool allows(const std::uint64_t voxel, const std::uint64_t value) const {
        if (value == background) {
            return true;// an erase is not a paint; protecting labels must not block it
        }
        switch (target) {
        case Segmentation::PaintTarget::OnlyBackground:
        case Segmentation::PaintTarget::BackgroundWithGap:// the gap itself is checked separately
            return voxel == background || voxel == value;
        case Segmentation::PaintTarget::OnlyExisting: return voxel != background;
        case Segmentation::PaintTarget::Anything: break;
        }
        return true;
    }
    bool unrestricted() const { return target == Segmentation::PaintTarget::Anything; }
    // takes the value for the same reason allows() does: an erase is not a paint, so the
    // gap that keeps labels apart must not stop one being rubbed out next to another
    bool needsGap(const std::uint64_t value) const {
        return target == Segmentation::PaintTarget::BackgroundWithGap && value != background;
    }
};

PaintGuard currentPaintGuard() {
    const auto & seg = Segmentation::singleton();
    // Mode_OverPaint has always meant "only over existing segmentation"; keep it winning
    // over the toggle rather than having two settings disagree
    const auto overPaint = Annotation::singleton().annotationMode.testFlag(AnnotationMode::Mode_OverPaint);
    return {overPaint ? Segmentation::PaintTarget::OnlyExisting : seg.paintTarget, seg.getBackgroundId()};
}
}

bool isInsideSphere(const double xi, const double yi, const double zi, const double radius) {
    const auto x = xi * Dataset::current().scales[0].x;
    const auto y = yi * Dataset::current().scales[0].y;
    const auto z = zi * Dataset::current().scales[0].z;
    const auto sqdistance = x*x + y*y + z*z;
    return sqdistance < radius * radius;
}

std::pair<Coordinate, Coordinate> getRegion(const floatCoordinate & centerPos, const brush_t & brush) { // calcs global AABB of local coordinate system's region
    const auto posArb = centerPos.toLocal(brush.v1, brush.v2, brush.n);
    const auto width = brush.radius / Dataset::current().scales[0].componentMul(brush.v1).length();
    const auto height = brush.radius / Dataset::current().scales[0].componentMul(brush.v2).length();
    const auto depth = (brush.mode == brush_t::mode_t::three_dim) ? brush.radius / Dataset::current().scales[0].componentMul(brush.n).length() : 0;
    std::vector<floatCoordinate> localPoints(8);
    for (std::size_t i = 0; i < localPoints.size(); ++i) { // all possible combinations. Ordering like in a truth table (with - and + instead of false and true). I just didn't want to type it all out…
        localPoints[i].x = (i < 4) ? posArb.x - width : posArb.x + width;
        localPoints[i].y = (i % 4 < 2) ? posArb.y - height : posArb.y + height;
        localPoints[i].z = (i % 2 == 0) ? posArb.z - depth : posArb.z + depth;
    }
    auto min = floatCoordinate(1, 1, 1) * std::numeric_limits<float>::max();
    floatCoordinate max{0, 0, 0};
    for (const auto localCoord : localPoints) {
        const auto worldCoord = localCoord.toWorldFrom(brush.v1, brush.v2, brush.n).capped(Annotation::singleton().movementAreaMin, Annotation::singleton().movementAreaMax);
        min = {std::min(worldCoord.x, min.x), std::min(worldCoord.y, min.y), std::min(worldCoord.z, min.z)};
        max = {std::max(worldCoord.x, max.x), std::max(worldCoord.y, max.y), std::max(worldCoord.z, max.z)};
    }
    return std::make_pair(min, max);
}

void coordCubesMarkChanged(const CubeCoordSet & cubeChangeSet) {
    for (auto &cubeCoord : cubeChangeSet) {
        Loader::Controller::singleton().markCubeAsModified(Segmentation::singleton().layerId, cubeCoord, Dataset::current().magnification);
    }
}

auto wholeCubes = [](const Coordinate & globalFirst, const Coordinate & globalLast, const uint64_t value, CubeCoordSet & cubeChangeSet) {
    const auto wholeCubeBegin = Dataset::current().global2cube(globalFirst + Dataset::current().cubeShape - 1);
    const auto wholeCubeEnd = Dataset::current().global2cube(globalLast);

    //fill all whole cubes
    for (int z = wholeCubeBegin.z; z < wholeCubeEnd.z; ++z)
    for (int y = wholeCubeBegin.y; y < wholeCubeEnd.y; ++y)
    for (int x = wholeCubeBegin.x; x < wholeCubeEnd.x; ++x) {
        const auto cubeCoord = CoordOfCube(x, y, z);
        const auto globalCoord = Dataset::current().cube2global(cubeCoord);
        auto rawcube = getRawCube(globalCoord);
        if (rawcube.first) {
            auto cubeRef = getCubeRef(rawcube.second);
            std::fill(cubeRef.data(), cubeRef.data() + cubeRef.num_elements(), segcode::encode(value));
            cubeChangeSet.emplace(cubeCoord);
        } else {
            qCritical() << x << y << z << "cube missing for (complete) writeVoxels";
        }
    }
    //returns the skip function for the region traversal
    return [wholeCubeBegin, wholeCubeEnd](int & x, int y, int z){
        if (x == wholeCubeBegin.x && y >= wholeCubeBegin.y && y < wholeCubeEnd.y && z >= wholeCubeBegin.z && z < wholeCubeEnd.z) {
            x = wholeCubeEnd.x;
        }
    };
};

template<typename Func, typename Skip>
CubeCoordSet processRegion(const Coordinate & globalFirst, const Coordinate &  globalLast, Func func, Skip skip) {
    const auto & cubeShape = Dataset::current().cubeShape;
    const auto cubeBegin = Dataset::current().global2cube(globalFirst);
    const auto cubeEnd = Dataset::current().global2cube(globalLast) + 1;
    CubeCoordSet cubeCoords;

    //traverse all remaining cubes
    for (int z = cubeBegin.z; z < cubeEnd.z; ++z)
    for (int y = cubeBegin.y; y < cubeEnd.y; ++y)
    for (int x = cubeBegin.x; x < cubeEnd.x; ++x) {
        skip(x, y, z);//skip cubes which got processed before
        const auto cubeCoord = CoordOfCube(x, y, z);
        const auto globalCubeBegin = Dataset::current().cube2global(cubeCoord);
        auto rawcube = getRawCube(globalCubeBegin);
        if (rawcube.first) {
            auto cubeRef = getCubeRef(rawcube.second);
            const auto globalCubeEnd = globalCubeBegin + Dataset::current().scaleFactor.componentMul(cubeShape);
            const auto localStart = globalFirst.capped(globalCubeBegin, globalCubeEnd).insideCube(cubeShape, Dataset::current().scaleFactor);
            const auto localEnd = globalLast.capped(globalCubeBegin, globalCubeEnd).insideCube(cubeShape, Dataset::current().scaleFactor);

            /* Everything here keys off whether the visitor *wrote* something, not whether
             * it was shown the cube.
             *
             * Both of the things done per cube are expensive and neither is reversible. The
             * returned set is what callers hand to coordCubesMarkChanged(), and a cube
             * marked modified is copied, compressed and held in the loader's cache for the
             * rest of the session, because that cache *is* the unsaved annotation. The undo
             * snapshot compresses a whole 8 MiB cube. Doing either on arrival meant every
             * operation whose bounding box is mostly empty — an interpolation commit over a
             * long chain, a hole fill, a plain read-back — paid both costs for cubes it
             * never touched, in time and for the whole session in memory.
             *
             * The snapshot has to predate the write, so it is taken at the first voxel that
             * actually changes, before that voxel is stored. The visitor is handed the id
             * rather than the voxel, which holds a code for it (segcode.h), and the code is
             * only written back when the id changed. */
            bool cubeChanged{false};
            for (int z = localStart.z; z <= localEnd.z; ++z)
            for (int y = localStart.y; y <= localEnd.y; ++y)
            for (int x = localStart.x; x <= localEnd.x; ++x) {
                const Coordinate globalFromVoxelCoord{globalCubeBegin + Dataset::current().scaleFactor.componentMul(Coordinate{x, y, z})};
                const auto adjustedGlobalCoord = globalFromVoxelCoord.capped(globalFirst, globalLast + 1);// fit to region boundaries that don’t exactly match mag2+ voxel coords
                auto & code = cubeRef[z][y][x];
                const auto before = segcode::decode(code);
                auto voxel = before;
                func(voxel, adjustedGlobalCoord);
                if (voxel != before) {
                    if (!cubeChanged) {
                        cubeChanged = true;
                        UndoStack::singleton().recordCube(Segmentation::singleton().layerId, cubeCoord, rawcube.second);
                    }
                    code = segcode::encode(voxel);
                }
            }
            if (cubeChanged) {
                cubeCoords.emplace(cubeCoord);
            }
        }
    }
    return cubeCoords;
}

template<typename Func>//wrapper without Skip
CubeCoordSet processRegion(const Coordinate & globalFirst, const Coordinate &  globalLast, Func func) {
    return processRegion(globalFirst, globalLast, func, [](int &, int, int){});
}

void collectFromMovementArea() {
    QElapsedTimer t;
    t.start();
    std::unordered_map<std::uint64_t, Coordinate> ids;
    const auto cubeChangeSet = processRegion(Annotation::singleton().movementAreaMin, Annotation::singleton().movementAreaMax, [&ids](uint64_t & voxel, const Coordinate & pos){
        ids.try_emplace(voxel, pos);
    });
    ids.erase(Segmentation::singleton().getBackgroundId());
    Segmentation::singleton().bulkOperation([&ids](){
        for (const auto & [id, pos] : ids) {
            Segmentation::singleton().selectObjectFromSubObject(id, pos);
        }
    });
    coordCubesMarkChanged(cubeChangeSet);
    qDebug() << "collected ids in" << t.nsecsElapsed()/1e9 << 's';
}

void assignNewIdInMovementArea(const std::uint64_t newId) {
    const UndoScope undoScope(QObject::tr("Assign new id"));
    const auto cubeChangeSet = processRegion(Annotation::singleton().movementAreaMin, Annotation::singleton().movementAreaMax, [newId](uint64_t & voxel, Coordinate){
        if (Segmentation::singleton().isSubObjectIdSelected(voxel)) {
            voxel = newId;
        }
    });
    coordCubesMarkChanged(cubeChangeSet);
}

subobjectRetrievalMap readVoxels(const Coordinate & centerPos, const brush_t &brush) {
    subobjectRetrievalMap subobjects;
    const auto region = getRegion(centerPos, brush);
    processRegion(region.first, region.second, [&subobjects](uint64_t & voxel, Coordinate position){
        if (voxel != 0) {//don’t select the unsegmented area as object
            subobjects.emplace(std::piecewise_construct, std::make_tuple(voxel), std::make_tuple(position));
        }
    });
    return subobjects;
}

namespace {
/* "Is there a label that isn't ours at, or next to, this voxel?" over a whole region.
 *
 * This is what the one-voxel-gap paint mode tests: refusing to paint anywhere within
 * 26-connected reach of a foreign label is the same thing as dilating that label by one
 * and treating the result as off-limits, and it guarantees every object keeps a background
 * boundary. Built by reading the region grown by one voxel on each side, so the neighbours
 * of the edge voxels are covered too. */
class ForeignProximity {
    Coordinate origin, step;
    int sizeX{0}, sizeY{0}, sizeZ{0};
    std::vector<std::uint8_t> foreign;

    std::size_t index(const int x, const int y, const int z) const {
        return (static_cast<std::size_t>(z) * sizeY + y) * sizeX + x;
    }
    bool foreignAt(const int x, const int y, const int z) const {
        if (x < 0 || y < 0 || z < 0 || x >= sizeX || y >= sizeY || z >= sizeZ) {
            return false;// outside what we read; treat as clear rather than guess
        }
        return foreign[index(x, y, z)] != 0;
    }

public:
    ForeignProximity(const Coordinate & first, const Coordinate & last, const std::uint64_t own, const std::uint64_t background) {
        const auto & dataset = Dataset::current();
        step = {std::max(1, static_cast<int>(dataset.scaleFactor.x)),
                std::max(1, static_cast<int>(dataset.scaleFactor.y)),
                std::max(1, static_cast<int>(dataset.scaleFactor.z))};
        origin = first - step;
        const auto grownLast = last + step;
        sizeX = (grownLast.x - origin.x) / step.x + 1;
        sizeY = (grownLast.y - origin.y) / step.y + 1;
        sizeZ = (grownLast.z - origin.z) / step.z + 1;
        foreign.assign(static_cast<std::size_t>(sizeX) * sizeY * sizeZ, 0);
        processRegion(origin, grownLast, [this, own, background](uint64_t & voxel, Coordinate pos){
            if (voxel != background && voxel != own) {
                const auto x = (pos.x - origin.x) / step.x;
                const auto y = (pos.y - origin.y) / step.y;
                const auto z = (pos.z - origin.z) / step.z;
                if (x >= 0 && y >= 0 && z >= 0 && x < sizeX && y < sizeY && z < sizeZ) {
                    foreign[index(x, y, z)] = 1;
                }
            }
        });
    }

    bool blocked(const Coordinate & pos) const {
        const auto x = (pos.x - origin.x) / step.x;
        const auto y = (pos.y - origin.y) / step.y;
        const auto z = (pos.z - origin.z) / step.z;
        for (int dz = -1; dz <= 1; ++dz) {
            for (int dy = -1; dy <= 1; ++dy) {
                for (int dx = -1; dx <= 1; ++dx) {
                    if (foreignAt(x + dx, y + dy, z + dz)) {
                        return true;
                    }
                }
            }
        }
        return false;
    }
};
}

void writeVoxels(const Coordinate & centerPos, const uint64_t value, const brush_t & brush, bool isMarkChanged) {
    //all the different invocations here are listed explicitly so the compiler can inline the fuck out of it
    //the brush differentiations were moved outside the core lambda which is called for every voxel
    CubeCoordSet cubeChangeSet;
    CubeCoordSet cubeChangeSetWholeCube;
    if (Annotation::singleton().annotationMode.testFlag(AnnotationMode::Mode_Paint) || Annotation::singleton().annotationMode.testFlag(AnnotationMode::Mode_OverPaint)) {
        const auto region = getRegion(centerPos, brush);
        const auto guard = currentPaintGuard();
        // only built when the gap rule is on; it costs one read of the grown region
        const std::unique_ptr<const ForeignProximity> gap = guard.needsGap(value)
                ? std::make_unique<const ForeignProximity>(region.first, region.second, value, Segmentation::singleton().getBackgroundId())
                : nullptr;
        const auto permitted = [&guard, gapPtr = gap.get()](const std::uint64_t voxel, const std::uint64_t value_, const Coordinate & pos){
            return guard.allows(voxel, value_) && (gapPtr == nullptr || !gapPtr->blocked(pos));
        };
        if (brush.shape == brush_t::shape_t::angular) {
            if (!brush.inverse || Segmentation::singleton().selectedObjectsCount() == 0) {
                //for rectangular brushes no further range checks are needed
                if (brush.mode == brush_t::mode_t::three_dim && brush.shape == brush_t::shape_t::angular && guard.unrestricted()) {
                    //rarest special case: processes completely exclosed cubes first
                    //(only when nothing is being protected — the whole-cube fill can’t look at what it overwrites)
                    cubeChangeSet = processRegion(region.first, region.second, [value](uint64_t & voxel, Coordinate){
                        voxel = value;
                    }, wholeCubes(region.first, region.second, value, cubeChangeSetWholeCube));
                } else {
                    cubeChangeSet = processRegion(region.first, region.second, [value, &permitted](uint64_t & voxel, Coordinate globalPos){
                        if (permitted(voxel, value, globalPos)) {
                            voxel = value;
                        }
                    });
                }
            } else {//inverse but selected
                cubeChangeSet = processRegion(region.first, region.second, [](uint64_t & voxel, Coordinate){
                    if (Segmentation::singleton().isSubObjectIdSelected(voxel)) {//if there’re selected objects, we only want to erase these
                        voxel = 0;
                    }
                });
            }
        } else {
            if (!brush.inverse || Segmentation::singleton().selectedObjectsCount() == 0) {
                //voxel need to check if they are inside the circle
                cubeChangeSet = processRegion(region.first, region.second, [&brush, centerPos, value, &permitted](uint64_t & voxel, Coordinate globalPos){
                    if (isInsideSphere(globalPos.x - centerPos.x, globalPos.y - centerPos.y, globalPos.z - centerPos.z, brush.radius)
                            && permitted(voxel, value, globalPos)) {
                        voxel = value;
                    }
                });
            } else {//circle, inverse and selected
                cubeChangeSet = processRegion(region.first, region.second, [&brush, centerPos](uint64_t & voxel, Coordinate globalPos){
                    if (isInsideSphere(globalPos.x - centerPos.x, globalPos.y - centerPos.y, globalPos.z - centerPos.z, brush.radius)
                            && Segmentation::singleton().isSubObjectIdSelected(voxel)) {
                        voxel = 0;
                    }
                });
            }
        }
    }
    if (isMarkChanged) {
        for (auto &elem : cubeChangeSetWholeCube) {
            cubeChangeSet.emplace(elem);
        }
        coordCubesMarkChanged(cubeChangeSet);
    }
}

CubeCoordSet processRegionByStridedBuf(const Coordinate & globalFirst, const Coordinate &  globalLast, char * data, const Coordinate & strides, bool isWrite, bool markChanged) {
    CubeCoordSet cubeChangeSet;
    if (isWrite) {
        cubeChangeSet = processRegion(globalFirst, globalLast,
                [globalFirst,data,strides](uint64_t & voxel, Coordinate globalPos){
                voxel = reinterpret_cast<const uint64_t &>(data[(globalPos - globalFirst).componentMul(strides).sum()]);
            });
        if (markChanged) {
            coordCubesMarkChanged(cubeChangeSet);
        }
    }
    else {
        cubeChangeSet = processRegion(globalFirst, globalLast,
                [globalFirst,data,strides](uint64_t & voxel, Coordinate globalPos){
                reinterpret_cast<uint64_t &>(data[(globalPos - globalFirst).componentMul(strides).sum()]) = voxel;
            });
    }
    return cubeChangeSet;
}

void listFill(const Coordinate & centerPos, const brush_t & brush, const uint64_t fillsoid, const std::unordered_set<Coordinate> & voxels) {
    const auto region = getRegion(centerPos, brush);
    auto cubeChangeSet = processRegion(region.first, region.second, [fillsoid, &voxels](uint64_t & voxel, Coordinate globalPos){
        if (voxels.find(globalPos) != std::end(voxels)) {
            voxel = fillsoid;
        }
    });
    coordCubesMarkChanged(cubeChangeSet);
}

CubeCoordSet readRegion(const Coordinate & globalFirst, const Coordinate & globalLast, const VoxelVisitor & visit) {
    return processRegion(globalFirst, globalLast, [&visit](uint64_t & voxel, Coordinate globalPos){
        visit(voxel, globalPos);
    });
}

CubeCoordSet readBrushRegion(const Coordinate & centerPos, const brush_t & brush, const VoxelVisitor & visit) {
    const auto region = getRegion(centerPos, brush);
    return readRegion(region.first, region.second, visit);
}

CubeCoordSet writeVoxelsWhere(const Coordinate & globalFirst, const Coordinate & globalLast, const VoxelPredicate & inside, const std::uint64_t value, const bool markChanged, const bool respectPaintTarget) {
    const auto guard = respectPaintTarget ? currentPaintGuard() : PaintGuard{Segmentation::PaintTarget::Anything, Segmentation::singleton().getBackgroundId()};
    const std::unique_ptr<const ForeignProximity> gap = guard.needsGap(value)
            ? std::make_unique<const ForeignProximity>(globalFirst, globalLast, value, Segmentation::singleton().getBackgroundId())
            : nullptr;
    /* The distinct ids this write replaced, so an object can be recorded as worked on
     * without ever having been selected — which is what happens when a false positive is
     * removed with the bucket set to background. Only distinct ids, so the set stays tiny
     * however many voxels are written. */
    std::unordered_set<std::uint64_t> replaced;
    const auto cubeChangeSet = processRegion(globalFirst, globalLast, [&inside, &replaced, value, guard, gapPtr = gap.get()](uint64_t & voxel, Coordinate globalPos){
        if (guard.allows(voxel, value) && (gapPtr == nullptr || !gapPtr->blocked(globalPos)) && inside(globalPos)) {
            if (voxel != value) {
                replaced.insert(voxel);
            }
            voxel = value;
        }
    });
    if (markChanged) {
        coordCubesMarkChanged(cubeChangeSet);
    }
    if (!cubeChangeSet.empty()) {
        Segmentation::singleton().notePainted(value, replaced);
    }
    return cubeChangeSet;
}

CubeCoordSet writeVoxelsFrom(const Coordinate & globalFirst, const Coordinate & globalLast, const VoxelValuer & value, const bool markChanged, const bool respectPaintTarget) {
    const auto guard = respectPaintTarget ? currentPaintGuard() : PaintGuard{Segmentation::PaintTarget::Anything, Segmentation::singleton().getBackgroundId()};
    const auto background = Segmentation::singleton().getBackgroundId();
    /* One gap map per id actually written, built the first time that id comes up. The map
     * costs a region scan, so the laziness matters: a dilate that turns out to write a
     * single fragment pays for one, and an erase — which never needs a gap — pays for none. */
    std::unordered_map<std::uint64_t, std::unique_ptr<const ForeignProximity>> gaps;
    std::unordered_set<std::uint64_t> replaced;
    std::unordered_set<std::uint64_t> written;
    const auto cubeChangeSet = processRegion(globalFirst, globalLast, [&](uint64_t & voxel, Coordinate globalPos){
        const auto wanted = value(globalPos);
        if (!wanted || *wanted == voxel) {
            return;
        }
        if (!guard.allows(voxel, *wanted)) {
            return;
        }
        if (guard.needsGap(*wanted)) {
            auto it = gaps.find(*wanted);
            if (it == std::end(gaps)) {
                it = gaps.emplace(*wanted, std::make_unique<const ForeignProximity>(globalFirst, globalLast, *wanted, background)).first;
            }
            if (it->second->blocked(globalPos)) {
                return;
            }
        }
        replaced.insert(voxel);
        written.insert(*wanted);
        voxel = *wanted;
    });
    if (markChanged) {
        coordCubesMarkChanged(cubeChangeSet);
    }
    /* notePainted() takes one written id at a time, so a multi-fragment write reports each.
     * The replaced set goes with the first: it is only used to mark the objects that lost
     * voxels as worked on, and which of the written ids took them is not part of that. */
    bool first = true;
    for (const auto id : written) {
        Segmentation::singleton().notePainted(id, first ? replaced : std::unordered_set<std::uint64_t>{});
        first = false;
    }
    return cubeChangeSet;
}

std::size_t processRegionReplacing(const Coordinate & globalFirst, const Coordinate & globalLast, const std::uint64_t from, const std::uint64_t to, const bool markChanged) {
    std::size_t changed{0};
    const auto cubeChangeSet = processRegion(globalFirst, globalLast, [from, to, &changed](uint64_t & voxel, Coordinate){
        if (voxel == from) {
            voxel = to;
            ++changed;
        }
    });
    if (markChanged && changed != 0) {
        coordCubesMarkChanged(cubeChangeSet);
    }
    if (changed != 0) {
        Segmentation::singleton().notePainted(to, {from});
    }
    return changed;
}

void * residentCubePointer(const std::size_t layerId, const CoordOfCube & cubeCoord) {
    QMutexLocker locker(&state->protectCube2Pointer);
    return cubeQuery(state->cube2Pointer, layerId, Dataset::datasets[layerId].magIndex, cubeCoord);
}

std::size_t overlayCubeBytes(const std::size_t layerId) {
    return sizeof(SegCode) * static_cast<std::size_t>(Dataset::datasets[layerId].cubeShape.prod());
}

std::pair<Coordinate, Coordinate> residentBoxAround(const Coordinate & pos) {
    const auto & dataset = Dataset::datasets[Segmentation::singleton().layerId];
    const auto cubeExtent = dataset.scaleFactor.componentMul(dataset.cubeShape);
    const auto centre = dataset.global2cube(pos);
    const auto half = std::max(0, (state->M - 1) / 2);
    const auto first = dataset.cube2global({centre.x - half, centre.y - half, centre.z - half});
    const auto last = dataset.cube2global({centre.x + half, centre.y + half, centre.z + half}) + cubeExtent - 1;
    const auto & areaMin = Annotation::singleton().movementAreaMin;
    const auto & areaMax = Annotation::singleton().movementAreaMax;
    return {first.capped(areaMin, areaMax), last.capped(areaMin, areaMax)};
}

std::pair<CubeCoordSet, CubeCoordSet> regionCubeResidency(const Coordinate & globalFirst, const Coordinate & globalLast) {
    const auto cubeBegin = Dataset::current().global2cube(globalFirst);
    const auto cubeEnd = Dataset::current().global2cube(globalLast) + 1;
    CubeCoordSet resident, missing;
    for (int z = cubeBegin.z; z < cubeEnd.z; ++z)
    for (int y = cubeBegin.y; y < cubeEnd.y; ++y)
    for (int x = cubeBegin.x; x < cubeEnd.x; ++x) {
        const auto cubeCoord = CoordOfCube(x, y, z);
        (getRawCube(Dataset::current().cube2global(cubeCoord)).first ? resident : missing).emplace(cubeCoord);
    }
    return {resident, missing};
}

namespace {
// `seeds` are claimed first; `resumed` are voxels a paused fill already claimed
FloodFillResult floodFillRun(const std::unordered_set<Coordinate> & seeds, std::vector<Coordinate> resumed, const std::uint64_t targetSoid, const std::uint64_t fillsoid,
                             const FloodFillOptions & options, const Coordinate & areaMin, const Coordinate & areaMax) {
    FloodFillResult result;
    if (targetSoid == fillsoid) {
        result.seedAlreadyFilled = true;
        return result;
    }
    const auto layerId = Segmentation::singleton().layerId;
    const auto & dataset = Dataset::datasets[layerId];
    const auto scaleFactor = dataset.scaleFactor;// float, for insideCube()
    // integer voxel step for the walk; scaleFactor is 2^magIndex, so this is exact
    const Coordinate step{std::max(1, static_cast<int>(scaleFactor.x)), std::max(1, static_cast<int>(scaleFactor.y)), std::max(1, static_cast<int>(scaleFactor.z))};
    const auto cubeShape = dataset.cubeShape;

    // Flood fills have strong spatial locality, so caching the cube the last voxel landed
    // in turns one mutex acquisition per voxel into one per cube. Safe only because the
    // caller suspends the loader for the duration — nothing can evict underneath us.
    CoordOfCube cachedCoord{std::numeric_limits<int>::min(), 0, 0};
    void * cachedCube{nullptr};
    bool cacheValid{false};
    const auto cubeAt = [&](const Coordinate & pos) -> void * {
        const auto cubeCoord = dataset.global2cube(pos);
        if (!cacheValid || !(cubeCoord == cachedCoord)) {
            cachedCoord = cubeCoord;
            cachedCube = getRawCube(pos, layerId).second;
            cacheValid = true;
            // a fill is the one operation whose cube set is only known as it runs
            UndoStack::singleton().recordCube(layerId, cubeCoord, cachedCube);
        }
        return cachedCube;
    };
    // compared and written as codes, which are one-to-one with ids (segcode.h)
    const auto targetCode = segcode::encode(targetSoid);
    const auto fillCode = segcode::encode(fillsoid);
    const auto voxelAt = [&](void * const cube, const Coordinate & pos) -> SegCode & {
        const auto inCube = pos.insideCube(cubeShape, scaleFactor);
        return getCubeRef<SegCode>(cube, layerId)[inCube.z][inCube.y][inCube.x];
    };

    /* Scanline fill: each item of `work` is a voxel found fillable and not yet filled from.
     * Popping one fills the whole run of target voxels through it along the scan axis, then
     * queues one voxel per run of target voxels in each neighbouring row.
     *
     * It used to fill one voxel at a time, queueing every filled voxel for its neighbours to
     * be visited. The same voxels are filled, and a neighbour in an unloaded block is still
     * met once from each filled voxel next to it, so the frontier and its count are the same
     * too. What waits in `work` is a voxel per run rather than one per filled voxel: a runaway
     * 3D fill stopped at the 20M-voxel cap used to hold ~190 MB of queued coordinates. Only
     * where a capped fill stops differs, as the cap is checked once per run. */
    std::vector<Coordinate> work = std::move(resumed);
    const auto resuming = !work.empty();
    const auto inArea = [&](const Coordinate & pos){
        return pos.x >= areaMin.x && pos.y >= areaMin.y && pos.z >= areaMin.z
                && pos.x <= areaMax.x && pos.y <= areaMax.y && pos.z <= areaMax.z;
    };
    const auto fillable = [&](const Coordinate & pos){
        if (!inArea(pos)) {
            return false;
        }
        auto * cube = cubeAt(pos);
        if (cube == nullptr) {
            // A cube that is not in memory is a wall, not background. Without this check
            // readVoxel() would report background here and the fill would spill onwards,
            // writing nothing — silently leaving a hole.
            ++result.blockedAtBoundary;
            result.pendingCubes.insert(cachedCoord);
            result.deferred.insert(pos);// a set: the same frontier voxel is reached from several sides
            return false;
        }
        return voxelAt(cube, pos) == targetCode;
    };
    // in 2D only the two axes spanned by the viewport plane are walked; rows run along the first
    std::vector<int> crossAxes;
    if (options.threeDimensional || options.view != brush_t::view_t::zy) {
        crossAxes.push_back(0);
    }
    if (options.threeDimensional || options.view != brush_t::view_t::xz) {
        crossAxes.push_back(1);
    }
    if (options.threeDimensional || options.view != brush_t::view_t::xy) {
        crossAxes.push_back(2);
    }
    const auto scanAxis = crossAxes.front();
    crossAxes.erase(std::begin(crossAxes));
    const auto moved = [&step](Coordinate pos, const int axis, const int steps){
        (axis == 0 ? pos.x : axis == 1 ? pos.y : pos.z) += steps * (axis == 0 ? step.x : axis == 1 ? step.y : step.z);
        return pos;
    };

    for (const auto & seed : seeds) {
        if (fillable(seed)) {
            work.push_back(seed);
        }
    }
    if (!resuming && work.empty() && result.blockedAtBoundary == 0) {
        result.seedNotLoaded = seeds.size() == 1 && cubeAt(*std::begin(seeds)) == nullptr;
        coordCubesMarkChanged(result.cubes);
        return result;
    }

    const auto started = std::chrono::steady_clock::now();
    std::size_t popped{0};
    while (!work.empty()) {
        if (result.voxelsFilled >= options.maxVoxels) {
            result.hitCap = true;
            break;
        }
        if (options.pauseAfterMs > 0 && (++popped & 0xFF) == 0
                && std::chrono::steady_clock::now() - started > std::chrono::milliseconds(options.pauseAfterMs)) {
            result.paused = true;
            result.pendingWork = std::move(work);
            break;
        }
        const auto seed = work.back();
        work.pop_back();
        // a run queued from two rows is filled from the first; and a resumed fill's blocks may be gone
        if (!fillable(seed)) {
            continue;
        }
        auto first = seed, last = seed;
        for (auto next = moved(first, scanAxis, -1); fillable(next); next = moved(next, scanAxis, -1)) {
            first = next;
        }
        for (auto next = moved(last, scanAxis, 1); fillable(next); next = moved(next, scanAxis, 1)) {
            last = next;
        }
        if (result.voxelsFilled == 0) {
            result.filledMin = first;
            result.filledMax = last;
        } else {
            result.filledMin = {std::min(result.filledMin.x, first.x), std::min(result.filledMin.y, first.y), std::min(result.filledMin.z, first.z)};
            result.filledMax = {std::max(result.filledMax.x, last.x), std::max(result.filledMax.y, last.y), std::max(result.filledMax.z, last.z)};
        }
        for (auto pos = first;; pos = moved(pos, scanAxis, 1)) {
            voxelAt(cubeAt(pos), pos) = fillCode;
            result.cubes.insert(cachedCoord);
            ++result.voxelsFilled;
            if (pos == last) {
                break;
            }
        }
        for (const auto axis : crossAxes) {
            for (const int side : {-1, 1}) {
                bool inRun = false;
                for (auto pos = first;; pos = moved(pos, scanAxis, 1)) {
                    const auto next = moved(pos, axis, side);
                    const auto open = fillable(next);
                    if (open && !inRun) {
                        work.push_back(next);
                    }
                    inRun = open;
                    if (pos == last) {
                        break;
                    }
                }
            }
        }
    }

    coordCubesMarkChanged(result.cubes);
    if (!result.cubes.empty()) {
        // the fill knows both ids outright, which is how erasing a false positive with the
        // bucket on background gets recorded against the object it removed
        Segmentation::singleton().notePainted(fillsoid, {targetSoid});
    }
    return result;
}
}

FloodFillResult floodFillFrom(const std::unordered_set<Coordinate> & seeds, const std::uint64_t targetSoid, const std::uint64_t fillsoid,
                              const FloodFillOptions & options, const Coordinate & areaMin, const Coordinate & areaMax) {
    return floodFillRun(seeds, {}, targetSoid, fillsoid, options, areaMin, areaMax);
}

FloodFillResult floodFillContinue(std::vector<Coordinate> work, const std::uint64_t targetSoid, const std::uint64_t fillsoid,
                                  const FloodFillOptions & options, const Coordinate & areaMin, const Coordinate & areaMax) {
    return floodFillRun({}, std::move(work), targetSoid, fillsoid, options, areaMin, areaMax);
}

FloodFillResult floodFill(const Coordinate & seed, const std::uint64_t fillsoid,
                          const FloodFillOptions & options, const Coordinate & areaMin, const Coordinate & areaMax) {
    const auto seedCube = getRawCube(seed, Segmentation::singleton().layerId);
    if (!seedCube.first) {
        FloodFillResult result;
        result.seedNotLoaded = true;
        return result;
    }
    return floodFillFrom({seed}, readVoxel(seed), fillsoid, options, areaMin, areaMax);
}
