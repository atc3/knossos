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

/* The image intensities under one object, and which side of a threshold a voxel is on.
 *
 * Split out of intensityrelabel.cpp and kept Qt-free so the arithmetic that decides which
 * voxels change can be tested on its own (tests/intensityhistogram_test.cpp). Two things
 * here are easy to get subtly wrong and impossible to notice on screen:
 *
 * - **The comparison is strict.** "Brighter than K" means > K, so a voxel at exactly K
 *   stays. Both the count the panel shows before the run and the write itself go through
 *   selects(), so the number promised is the number written.
 * - **Otsu's threshold is reported as the last value of the dark class.** That is the same
 *   convention selects() uses for Above — everything > t is the bright class — so putting
 *   the suggestion straight into the threshold field splits the object exactly where Otsu
 *   said, rather than one grey level off.
 *
 * Image cubes are 8 bit in memory whatever they were on disk (see readLayerVoxel), so 256
 * bins hold the distribution exactly rather than approximately. */

#include <array>
#include <cstddef>
#include <cstdint>

namespace intensity {

enum class Side { Above, Below };

constexpr bool selects(const int value, const int threshold, const Side side) {
    return side == Side::Above ? value > threshold : value < threshold;
}

struct Histogram {
    std::array<std::uint64_t, 256> counts{};
    std::uint64_t total{0};

    void add(const std::uint8_t value) {
        ++counts[value];
        ++total;
    }

    // how many voxels selects() would pick at this threshold
    std::uint64_t selected(const int threshold, const Side side) const {
        std::uint64_t sum = 0;
        for (int v = 0; v < 256; ++v) {
            sum += selects(v, threshold, side) ? counts[v] : 0;
        }
        return sum;
    }

    /* The smallest value at or below which at least a fraction `p` of the voxels lie; -1 when
     * empty. p = 0.5 is the (lower) median; p = 0 is the minimum and p = 1 the maximum. */
    int percentile(const double p) const {
        if (total == 0) {
            return -1;
        }
        const auto clamped = p < 0 ? 0.0 : (p > 1 ? 1.0 : p);
        auto target = static_cast<std::uint64_t>(clamped * static_cast<double>(total) + 0.999999999);
        target = target == 0 ? 1 : target;// p = 0 still has to land on a voxel
        std::uint64_t cumulative = 0;
        for (int v = 0; v < 256; ++v) {
            cumulative += counts[v];
            if (cumulative >= target) {
                return v;
            }
        }
        return 255;
    }
    int min() const { return percentile(0.0); }
    int max() const { return percentile(1.0); }

    double mean() const {
        if (total == 0) {
            return 0;
        }
        double sum = 0;
        for (int v = 0; v < 256; ++v) {
            sum += static_cast<double>(v) * static_cast<double>(counts[v]);
        }
        return sum / static_cast<double>(total);
    }

    /* Otsu's threshold: the t that best splits the voxels into a dark class (<= t) and a
     * bright class (> t), by maximising the between-class variance. -1 when there are fewer
     * than two distinct values, since then there is nothing to split.
     *
     * Where several t tie — every value between two separated peaks gives the same split —
     * the middle of the tied run is returned rather than its first, so the suggestion lands
     * in the gap and not hard against the dark peak. */
    int otsu() const {
        if (total == 0) {
            return -1;
        }
        int distinct = 0;
        for (int v = 0; v < 256; ++v) {
            distinct += counts[v] != 0 ? 1 : 0;
        }
        if (distinct < 2) {
            return -1;
        }
        const auto n = static_cast<double>(total);
        double sumAll = 0;
        for (int v = 0; v < 256; ++v) {
            sumAll += static_cast<double>(v) * static_cast<double>(counts[v]);
        }
        double weightDark = 0, sumDark = 0;
        double best = -1;
        int bestFirst = -1, bestLast = -1;
        for (int t = 0; t < 255; ++t) {
            weightDark += static_cast<double>(counts[t]);
            sumDark += static_cast<double>(t) * static_cast<double>(counts[t]);
            const auto weightBright = n - weightDark;
            if (weightDark == 0 || weightBright == 0) {
                continue;
            }
            const auto meanDark = sumDark / weightDark;
            const auto meanBright = (sumAll - sumDark) / weightBright;
            const auto between = weightDark * weightBright * (meanDark - meanBright) * (meanDark - meanBright);
            // relative tolerance: the same split computed at two t can differ in the last bits
            if (between > best * (1 + 1e-12)) {
                best = between;
                bestFirst = bestLast = t;
            } else if (between >= best * (1 - 1e-12)) {
                bestLast = t;
            }
        }
        return bestFirst < 0 ? -1 : (bestFirst + bestLast) / 2;
    }
};

}// namespace intensity
