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

#include "segmentationsplit.h"

#include "annotation/annotation.h"
#include "coordinate.h"
#include "cubeloader.h"
#include "dataset.h"
#include "loader.h"
#include "segmentation.h"

#include <vector>

void brush_subject::setRadius(const radius_t newRadius) {
    const auto scale = Dataset::current().scales[0];
    const auto boundary = Dataset::current().scales[0].componentMul(Dataset::current().boundary);
    radius = std::max(0.5 * std::min({scale.x, scale.y, scale.z}), std::min(1.0 * std::max({boundary.x, boundary.y, boundary.z}), newRadius));
    emit radiusChanged(radius);
}

void subobjectBucketFill(const Coordinate & seed, const uint64_t fillsoid, const brush_t & brush, const Coordinate & areaMin, const Coordinate & areaMax) {
    std::vector<Coordinate> work = {seed};
    CubeCoordSet cubeCoords;

    const auto clickedsoid = readVoxel(seed);
    if (clickedsoid == fillsoid || (Annotation::singleton().annotationMode.testFlag(AnnotationMode::Mode_OverPaint) && clickedsoid == Segmentation::singleton().getBackgroundId())) {
        return;
    }

    const auto voxelSpacing = Dataset::datasets[Segmentation::singleton().layerId].scaleFactor;

    while (!work.empty()) {
        const auto pos = work.back();
        work.pop_back();

        const auto posDec = (pos - voxelSpacing).capped(areaMin, areaMax);
        const auto posInc = (pos + voxelSpacing).capped(areaMin, areaMax);

        const auto walk = [&work, &cubeCoords, clickedsoid, fillsoid, &brush](const Coordinate coord){
            const auto adjacent = brush.mode == brush_t::mode_t::adjacent && (readVoxel(coord + brush.n) == fillsoid || readVoxel(coord - brush.n) == fillsoid) && readVoxel(coord) != fillsoid;
            const bool activateAdjacent = false;
            if ((adjacent && activateAdjacent) || (brush.mode != brush_t::mode_t::adjacent || !activateAdjacent) && readVoxel(coord) == clickedsoid) {
                writeVoxel(coord, fillsoid, false);
                work.emplace_back(coord);
                cubeCoords.insert(Dataset::datasets[Segmentation::singleton().layerId].global2cube(coord));
            }
        };

        if (brush.view != brush_t::view_t::xy || brush.mode == brush_t::mode_t::three_dim) {
            walk({pos.x, pos.y, posInc.z});
            walk({pos.x, pos.y, posDec.z});
        }
        if (brush.view != brush_t::view_t::xz || brush.mode == brush_t::mode_t::three_dim) {
            walk({pos.x, posInc.y, pos.z});
            walk({pos.x, posDec.y, pos.z});
        }
        if (brush.view != brush_t::view_t::zy || brush.mode == brush_t::mode_t::three_dim) {
            walk({posInc.x, pos.y, pos.z});
            walk({posDec.x, pos.y, pos.z});
        }
    }

    coordCubesMarkChanged(cubeCoords);
}
