// Standalone test for segmentation/intensityhistogram.h — the intensities under an object, the
// threshold comparison and Otsu's suggestion behind Relabel by Intensity. Compile and run:
//   c++ -std=c++17 -O2 -I .. -o /tmp/intensityhistogram_test intensityhistogram_test.cpp && /tmp/intensityhistogram_test
// Exits non-zero on failure.

#include "segmentation/intensityhistogram.h"

#include <cstdio>
#include <random>
#include <string>
#include <vector>

namespace {
int failures = 0;
void check(const bool ok, const std::string & what) {
    std::printf("  %-4s %s\n", ok ? "ok" : "FAIL", what.c_str());
    failures += ok ? 0 : 1;
}
void section(const char * title) { std::printf("%s\n", title); }

using intensity::Histogram;
using intensity::Side;

Histogram from(const std::vector<int> & values) {
    Histogram h;
    for (const auto v : values) {
        h.add(static_cast<std::uint8_t>(v));
    }
    return h;
}
}// namespace

int main() {
    section("the comparison");
    {
        check(!intensity::selects(100, 100, Side::Above), "a voxel at exactly K is not brighter than K");
        check(intensity::selects(101, 100, Side::Above), "K + 1 is brighter than K");
        check(!intensity::selects(100, 100, Side::Below), "a voxel at exactly K is not darker than K");
        check(intensity::selects(99, 100, Side::Below), "K - 1 is darker than K");
        check(!intensity::selects(255, 255, Side::Above), "nothing is brighter than 255");
        check(!intensity::selects(0, 0, Side::Below), "nothing is darker than 0");
    }

    section("selected() agrees with selects(), voxel by voxel");
    {
        std::mt19937 rng(7);
        std::uniform_int_distribution<int> value(0, 255);
        bool agree = true;
        for (int trial = 0; trial < 200 && agree; ++trial) {
            std::vector<int> values(1 + trial * 7);
            for (auto & v : values) {
                v = value(rng);
            }
            const auto h = from(values);
            for (const auto side : {Side::Above, Side::Below}) {
                for (const int k : {0, 1, 63, 127, 128, 200, 254, 255, value(rng)}) {
                    std::uint64_t brute = 0;
                    for (const auto v : values) {
                        brute += intensity::selects(v, k, side) ? 1 : 0;
                    }
                    agree = agree && brute == h.selected(k, side);
                }
            }
        }
        check(agree, "the promised count is the count a voxel-by-voxel write would make, over 200 random objects");
        const auto h = from({10, 20, 30});
        check(h.selected(20, Side::Above) + h.selected(20, Side::Below) + h.counts[20] == h.total,
              "above + below + exactly-K accounts for every voxel");
    }

    section("percentiles");
    {
        const Histogram empty;
        check(empty.percentile(0.5) == -1 && empty.min() == -1 && empty.max() == -1, "an empty histogram has no percentiles");
        check(empty.mean() == 0, "and a mean of zero rather than NaN");
        const auto h = from({5, 1, 3, 2, 4});
        check(h.min() == 1 && h.max() == 5, "min and max");
        check(h.percentile(0.5) == 3, "median of 1..5 is 3");
        check(h.mean() == 3.0, "mean of 1..5 is 3");
        const auto even = from({1, 2, 3, 4});
        check(even.percentile(0.5) == 2, "the median of an even count is the lower middle");
        check(even.percentile(0.25) == 1 && even.percentile(0.75) == 3, "quartiles of 1..4");
        check(even.percentile(-1) == 1 && even.percentile(2) == 4, "out-of-range fractions clamp rather than run off the end");
        std::vector<int> ramp;
        for (int v = 0; v < 100; ++v) {
            ramp.push_back(v);
        }
        const auto r = from(ramp);
        check(r.percentile(0.05) == 4 && r.percentile(0.95) == 94, "5th and 95th percentile of 0..99");
        const auto one = from({77});
        check(one.min() == 77 && one.percentile(0.5) == 77 && one.max() == 77, "a single voxel is every percentile");
    }

    section("Otsu");
    {
        check(Histogram{}.otsu() == -1, "nothing to split in an empty histogram");
        check(from({90, 90, 90}).otsu() == -1, "nothing to split in a single grey level");
        const auto two = from({40, 200});
        const auto t2 = two.otsu();
        check(t2 >= 40 && t2 < 200, "two levels split between them");
        check(two.selected(t2, Side::Above) == 1, "and the threshold puts exactly the bright one above it");
        check(t2 == 119 || t2 == 120, "in the middle of the gap rather than against the dark peak (" + std::to_string(t2) + ")");

        // the use this is for: a mostly dark object with a bright inclusion
        std::mt19937 rng(11);
        std::normal_distribution<double> dark(60, 8), bright(180, 10);
        std::vector<int> values;
        int brightCount = 0;
        for (int i = 0; i < 20000; ++i) {
            const auto isBright = i % 5 == 0;
            const auto v = static_cast<int>(isBright ? bright(rng) : dark(rng));
            values.push_back(v < 0 ? 0 : (v > 255 ? 255 : v));
            brightCount += isBright ? 1 : 0;
        }
        const auto mixed = from(values);
        const auto t = mixed.otsu();
        check(t > 90 && t < 150, "a 4:1 dark/bright mixture splits between the modes (" + std::to_string(t) + ")");
        const auto picked = static_cast<double>(mixed.selected(t, Side::Above));
        check(picked > 0.98 * brightCount && picked < 1.02 * brightCount,
              "and selecting above it picks the bright fifth (" + std::to_string(static_cast<long>(picked)) + " of " + std::to_string(brightCount) + ")");

        const auto edge = from({0, 255});
        const auto te = edge.otsu();
        check(te >= 0 && te < 255 && edge.selected(te, Side::Above) == 1, "levels at the very ends of the range still split");
    }

    std::printf("\n%s\n", failures == 0 ? "all ok" : (std::to_string(failures) + " failed").c_str());
    return failures == 0 ? 0 : 1;
}
