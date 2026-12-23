#pragma once

/* The brightness/contrast window of an 8-bit image layer, and the histogram of what is on
 * screen that it is set from. Qt-free so tests/intensitywindow_test.cpp can check it.
 *
 * A window has a black point and a white point: values at or below the black point show
 * black, values at or above the white point show white, and values in between are spread
 * linearly. A black point above the white point inverts the image.
 *
 * The renderer stores the same thing as Dataset::LayerRenderSettings::bias and rangeDelta
 * (see datasetAdjustment in viewer.cpp): shown = (value - 255·bias) / |rangeDelta|,
 * inverted when rangeDelta < 0. So the black and white points convert to and from those
 * exactly, and the window changes nothing about how images are drawn. */

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>

namespace intensitywindow {

constexpr int MAX_VALUE = 255;
using Histogram = std::array<std::uint64_t, MAX_VALUE + 1>;
/* Marks a texel of a viewport's raw-value buffer that holds no data: its cube was not
 * loaded, or lies outside the dataset. Counting those as 0 would drag the low percentiles
 * down to black wherever the view reaches past the data. */
constexpr std::uint16_t NO_DATA = MAX_VALUE + 1;

struct Window {
    double black{0};
    double white{MAX_VALUE};
    bool inverted() const { return black > white; }
    double low() const { return std::min(black, white); }
    double high() const { return std::max(black, white); }
    bool operator==(const Window & other) const { return black == other.black && white == other.white; }
};

struct RenderSettings {
    double bias;
    double rangeDelta;
};

/* At least one value wide: the renderer divides by the width. */
inline RenderSettings toRenderSettings(const Window & window) {
    const auto width = std::max(window.high() - window.low(), 1.0);
    return {window.low() / MAX_VALUE, (window.inverted() ? -width : width) / MAX_VALUE};
}

inline Window fromRenderSettings(const double bias, const double rangeDelta) {
    const auto low = bias * MAX_VALUE;
    const auto high = low + std::abs(rangeDelta) * MAX_VALUE;
    return rangeDelta < 0 ? Window{high, low} : Window{low, high};
}

inline std::uint64_t total(const Histogram & histogram) {
    std::uint64_t sum{0};
    for (const auto count : histogram) {
        sum += count;
    }
    return sum;
}

/* The values between the `lowFraction` and `highFraction` quantiles: the low end is the
 * smallest value with more than lowFraction of the voxels at or below it, the high end the
 * smallest with at least highFraction at or below it. So (0, 1) is the smallest and largest
 * value present, and (0.01, 0.99) the 1st to 99th percentile. Nothing for an empty
 * histogram. When both ends are the same value (a flat image), the range is widened to one
 * value so it can still be a window. */
inline std::optional<std::pair<int, int>> quantileRange(const Histogram & histogram, const double lowFraction, const double highFraction) {
    const auto sum = total(histogram);
    if (sum == 0) {
        return std::nullopt;
    }
    const auto lowCount = lowFraction * static_cast<double>(sum);
    const auto highCount = highFraction * static_cast<double>(sum);
    std::optional<int> low, high;
    std::uint64_t cumulative{0};
    for (int value{0}; value <= MAX_VALUE; ++value) {
        cumulative += histogram[value];
        if (!low && static_cast<double>(cumulative) > lowCount) {
            low = value;
        }
        if (!high && static_cast<double>(cumulative) >= highCount && cumulative > 0) {
            high = value;
        }
    }
    if (!low || !high) {// unreachable for fractions in [0, 1], but don't trust callers
        return std::nullopt;
    }
    if (*high <= *low) {
        if (*low < MAX_VALUE) {
            high = *low + 1;
        } else {
            low = MAX_VALUE - 1;
            high = MAX_VALUE;
        }
    }
    return std::pair{*low, *high};
}

/* The window over `range`, inverted if `like` is. */
inline Window windowOver(const std::pair<int, int> range, const Window & like) {
    return like.inverted() ? Window{static_cast<double>(range.second), static_cast<double>(range.first)}
                           : Window{static_cast<double>(range.first), static_cast<double>(range.second)};
}

/* Fraction of the voxels at or below each value; all zero for an empty histogram. */
inline std::array<double, MAX_VALUE + 1> cumulativeFractions(const Histogram & histogram) {
    std::array<double, MAX_VALUE + 1> fractions{};
    const auto sum = total(histogram);
    if (sum == 0) {
        return fractions;
    }
    std::uint64_t cumulative{0};
    for (int value{0}; value <= MAX_VALUE; ++value) {
        cumulative += histogram[value];
        fractions[value] = static_cast<double>(cumulative) / static_cast<double>(sum);
    }
    return fractions;
}

/* Counts the texels in columns [x0, x1) and rows [y0, y1) of a viewport texture's raw-value
 * buffer, skipping NO_DATA. The buffer is laid out like the texture's pixel data in
 * Viewer::vpGenerateTexture: one block per cube, block (bx, by) starting at
 * by·rowStride + bx·blockWidth·blockHeight, row-major inside a block. The rectangle is
 * clipped to `blocks` × `blocks` blocks, the part of the texture that is ever filled. */
inline void accumulate(Histogram & histogram, const std::uint16_t * raw, const std::size_t rawSize, const std::size_t rowStride
                       , const int blockWidth, const int blockHeight, const int blocks, int x0, int x1, int y0, int y1) {
    if (raw == nullptr || blockWidth <= 0 || blockHeight <= 0 || blocks <= 0) {
        return;
    }
    x0 = std::max(x0, 0);
    y0 = std::max(y0, 0);
    x1 = std::min(x1, blockWidth * blocks);
    y1 = std::min(y1, blockHeight * blocks);
    const auto blockSize = static_cast<std::size_t>(blockWidth) * static_cast<std::size_t>(blockHeight);
    for (int y{y0}; y < y1; ++y) {
        const auto rowStart = static_cast<std::size_t>(y / blockHeight) * rowStride + static_cast<std::size_t>(y % blockHeight) * blockWidth;
        for (int x{x0}; x < x1; ++x) {
            const auto index = rowStart + static_cast<std::size_t>(x / blockWidth) * blockSize + static_cast<std::size_t>(x % blockWidth);
            if (index >= rawSize) {
                continue;
            }
            const auto value = raw[index];
            if (value != NO_DATA) {
                ++histogram[value];
            }
        }
    }
}

}// namespace intensitywindow
