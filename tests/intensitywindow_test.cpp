// Standalone test for widgets/intensitywindow.h.
//   c++ -std=c++17 -O2 -I .. -o /tmp/intensitywindow_test intensitywindow_test.cpp && /tmp/intensitywindow_test
#include "widgets/intensitywindow.h"

#include <algorithm>
#include <cstdio>
#include <limits>
#include <random>
#include <vector>

using namespace intensitywindow;

static int failures = 0;
#define CHECK(cond, ...) do { if (!(cond)) { ++failures; std::printf("FAIL %s:%d: ", __FILE__, __LINE__); std::printf(__VA_ARGS__); std::printf("\n"); } } while (0)

// datasetAdjustment in viewer.cpp, verbatim but for the color table branch
static int shown(const RenderSettings & settings, const int index) {
    const auto MAX_COLORVAL{std::numeric_limits<uint8_t>::max()};
    auto bias = settings.bias;
    const auto range = settings.rangeDelta;
    const bool invert = range < 0;
    int dynIndex = std::lround((index - bias * 255) / std::abs(range));
    dynIndex = invert ? 255 - dynIndex : dynIndex;
    std::uint8_t val = std::min(static_cast<int>(MAX_COLORVAL), std::max(0, dynIndex));
    return val;
}

static void renderSettings() {
    // the defaults are the identity, and the old sliders' default (bias 0, range delta 255/255) is the full window
    const auto identity = toRenderSettings(Window{});
    CHECK(identity.bias == 0 && identity.rangeDelta == 1, "full window should be bias 0, range 1, got %g %g", identity.bias, identity.rangeDelta);
    CHECK(fromRenderSettings(0, 1) == Window{}, "bias 0 range 1 should be the full window");

    for (int low = 0; low <= 255; low += 5) {
        for (int high = low + 1; high <= 255; high += 7) {
            for (const bool invert : {false, true}) {
                const Window window = invert ? Window{double(high), double(low)} : Window{double(low), double(high)};
                const auto settings = toRenderSettings(window);
                const auto back = fromRenderSettings(settings.bias, settings.rangeDelta);
                CHECK(std::abs(back.black - window.black) < 1e-9 && std::abs(back.white - window.white) < 1e-9,
                      "round trip %g..%g came back %g..%g", window.black, window.white, back.black, back.white);
                // what the renderer makes of it: black point black, white point white, clipped outside, monotonic inside
                CHECK(shown(settings, int(window.black)) == 0, "black point %g shows %d", window.black, shown(settings, int(window.black)));
                CHECK(shown(settings, int(window.white)) == 255, "white point %g shows %d", window.white, shown(settings, int(window.white)));
                int previous = shown(settings, 0);
                for (int value = 0; value <= 255; ++value) {
                    const auto out = shown(settings, value);
                    if (value <= low) {
                        CHECK(out == (invert ? 255 : 0), "%d below the window shows %d", value, out);
                    }
                    if (value >= high) {
                        CHECK(out == (invert ? 0 : 255), "%d above the window shows %d", value, out);
                    }
                    CHECK(invert ? out <= previous : out >= previous, "not monotonic at %d", value);
                    previous = out;
                }
            }
        }
    }
    // a zero-width window must not divide by zero
    const auto flat = toRenderSettings(Window{100, 100});
    CHECK(flat.rangeDelta != 0, "zero-width window gave range delta 0");
    CHECK(shown(flat, 99) == 0 && shown(flat, 101) == 255, "zero-width window should threshold at 100");
}

// smallest v with more than p·n at or below it, and smallest with at least q·n: sorted[floor(p·n)], sorted[ceil(q·n) - 1]
static std::pair<int, int> bruteQuantiles(const Histogram & histogram, const double p, const double q) {
    std::vector<int> values;
    for (int v = 0; v <= 255; ++v) {
        values.insert(values.end(), histogram[v], v);
    }
    const auto n = double(values.size());
    const auto lowIndex = std::min(std::size_t(std::floor(p * n)), values.size() - 1);
    const auto highIndex = std::size_t(std::max(std::ceil(q * n), 1.0)) - 1;
    int low = values[lowIndex], high = values[highIndex];
    if (high <= low) {
        if (low < 255) { high = low + 1; } else { low = 254; high = 255; }
    }
    return {low, high};
}

static void quantiles() {
    Histogram empty{};
    CHECK(!quantileRange(empty, 0, 1), "empty histogram should give nothing");

    Histogram uniform;
    uniform.fill(100);
    CHECK(quantileRange(uniform, 0, 1) == std::pair(0, 255), "uniform min-max");
    CHECK(quantileRange(uniform, 0.01, 0.99) == std::pair(2, 253), "uniform 1-99: got %d %d", quantileRange(uniform, 0.01, 0.99)->first, quantileRange(uniform, 0.01, 0.99)->second);

    Histogram sparse{};
    sparse[40] = 3; sparse[200] = 5;
    CHECK(quantileRange(sparse, 0, 1) == std::pair(40, 200), "min-max skips empty bins");

    Histogram flat{};
    flat[77] = 1000;
    CHECK(quantileRange(flat, 0.05, 0.95) == std::pair(77, 78), "flat image widens to one value");
    Histogram white{};
    white[255] = 10;
    CHECK(quantileRange(white, 0, 1) == std::pair(254, 255), "all-white image widens downwards");

    std::mt19937 rng(7);
    for (int trial = 0; trial < 2000; ++trial) {
        Histogram histogram{};
        const int bins = 1 + rng() % 40;
        for (int i = 0; i < bins; ++i) {
            histogram[rng() % 256] += 1 + rng() % (trial % 3 == 0 ? 3 : 5000);
        }
        for (const auto & [p, q] : {std::pair(0.0, 1.0), std::pair(0.01, 0.99), std::pair(0.05, 0.95)}) {
            const auto got = quantileRange(histogram, p, q);
            const auto want = bruteQuantiles(histogram, p, q);
            CHECK(got && *got == want, "trial %d %g-%g: got %d..%d want %d..%d", trial, p, q, got ? got->first : -1, got ? got->second : -1, want.first, want.second);
        }
    }

    const auto inverted = windowOver({10, 90}, Window{200, 20});
    CHECK(inverted.black == 90 && inverted.white == 10, "auto window should keep an inverted window inverted");
    const auto upright = windowOver({10, 90}, Window{});
    CHECK(upright.black == 10 && upright.white == 90, "auto window upright");

    const auto fractions = cumulativeFractions(sparse);
    CHECK(fractions[39] == 0 && std::abs(fractions[40] - 3.0 / 8) < 1e-12 && fractions[255] == 1, "cumulative fractions");
}

static void accumulation() {
    std::mt19937 rng(11);
    for (int trial = 0; trial < 300; ++trial) {
        const int blockWidth = 1 + rng() % 9, blockHeight = blockWidth;// cubes are cubic
        const int blocks = 1 + rng() % 4;
        const int texEdge = blocks * blockHeight + rng() % 5;// a power of two at least M·cube edge in the viewer
        const std::size_t rowStride = std::size_t(texEdge) * blockWidth;
        const int width = blocks * blockWidth, height = blocks * blockHeight;
        std::vector<std::uint16_t> image(width * height);
        for (auto & v : image) {
            v = rng() % 7 == 0 ? NO_DATA : rng() % 256;
        }
        // lay it out the way vpGenerateTexture does
        std::vector<std::uint16_t> raw(rowStride * blocks, NO_DATA);
        for (int y = 0; y < height; ++y) {
            for (int x = 0; x < width; ++x) {
                raw[(y / blockHeight) * rowStride + (x / blockWidth) * blockWidth * blockHeight + (y % blockHeight) * blockWidth + x % blockWidth] = image[y * width + x];
            }
        }
        for (int rect = 0; rect < 20; ++rect) {
            const int x0 = int(rng() % (width + 6)) - 3, y0 = int(rng() % (height + 6)) - 3;
            const int x1 = x0 + int(rng() % (width + 4)), y1 = y0 + int(rng() % (height + 4));
            Histogram got{}, want{};
            accumulate(got, raw.data(), raw.size(), rowStride, blockWidth, blockHeight, blocks, x0, x1, y0, y1);
            for (int y = std::max(y0, 0); y < std::min(y1, height); ++y) {
                for (int x = std::max(x0, 0); x < std::min(x1, width); ++x) {
                    if (image[y * width + x] != NO_DATA) {
                        ++want[image[y * width + x]];
                    }
                }
            }
            CHECK(got == want, "trial %d rect %d,%d-%d,%d: histogram differs from the image's", trial, x0, y0, x1, y1);
        }
    }
    Histogram none{};
    accumulate(none, nullptr, 0, 0, 4, 4, 1, 0, 4, 0, 4);
    CHECK(total(none) == 0, "no buffer counts nothing");
}

int main() {
    renderSettings();
    quantiles();
    accumulation();
    std::printf(failures == 0 ? "ALL PASSED\n" : "%d FAILURES\n", failures);
    return failures != 0;
}
