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

/* Relabel the part of the selected object whose image intensity is past a threshold.
 *
 * Experimental. For an object whose label is right in outline but mixes two kinds of tissue
 * that the EM tells apart by brightness — split the bright part off as its own label, or
 * rub it out — without repainting it by hand.
 *
 * Same footing as objectmorphology.h, deliberately: a box about the crosshair, clipped to
 * the movement area and to the blocks actually in memory; refused rather than guessed at
 * while any block it needs is still loading; one undo step; **nothing moves the view or
 * asks the loader for anything.** The one addition is the image: its blocks have to be in
 * memory too, and they are checked separately, because an image layer has its own block
 * grid and may be switched off in Layers while the segmentation is not.
 *
 * The intensity is the raw 8-bit value as stored, before the Layers panel's contrast,
 * bias or colour — what the threshold field means does not change with how the image
 * happens to be drawn. A preview run reads the same voxels and reports the distribution
 * without writing, so a threshold can be chosen from numbers rather than by trial and undo.
 */

#include "coordinate.h"
#include "segmentation/intensityhistogram.h"

#include <QString>

#include <cstdint>
#include <utility>
#include <vector>

struct IntensityRelabelRequest {
    enum class Target { NewObject, ExistingId, Background };

    std::size_t imageLayer{0};
    int threshold{128};
    intensity::Side side{intensity::Side::Above};
    Target target{Target::NewObject};
    std::uint64_t targetId{0};// ExistingId only
    // only the clicked fragment rather than every id of a merged object; see selectedSubobjectIds()
    bool fragmentsOnly{false};
    int extent{256};// side of the region, in voxels of the current magnification
    bool previewOnly{false};
};

struct IntensityRelabelReport {
    bool ok{false};
    bool wrote{false};
    intensity::Histogram histogram;// of the object's voxels in the region, before any change
    std::uint64_t relabelled{0};
    std::size_t cubesWritten{0};
    std::uint64_t targetId{0};
    QString message;
};

IntensityRelabelReport runIntensityRelabel(const IntensityRelabelRequest & request);

// The layers that can be thresholded, as (layer index, name): every loaded non-segmentation layer.
std::vector<std::pair<std::size_t, QString>> intensityImageLayers();
