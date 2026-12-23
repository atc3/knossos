// Standalone test for segmentation/objectcolor.h — which palette colour an object or fragment is
// drawn in, and how an object's colour key survives a save. Compile and run:
//   c++ -std=c++17 -O2 -I .. -o /tmp/objectcolor_test objectcolor_test.cpp && /tmp/objectcolor_test
// Exits non-zero on failure.

#include "segmentation/objectcolor.h"

#include <algorithm>
#include <cstdio>
#include <random>
#include <set>
#include <string>
#include <vector>

namespace {
int failures = 0;
void check(const bool ok, const std::string & what) {
    std::printf("  %-4s %s\n", ok ? "ok" : "FAIL", what.c_str());
    failures += ok ? 0 : 1;
}
void section(const char * title) { std::printf("%s\n", title); }

using objectcolor::colorKey;
using objectcolor::paletteIndex;
using objectcolor::saveOrder;

/* What mergelistLoad does with a saved line: the first listed fragment becomes the object's
 * initial subobject (its colour key), then the list is sorted. */
std::pair<std::vector<std::uint64_t>, std::uint64_t> reload(const std::vector<std::uint64_t> & written) {
    auto sorted = written;
    std::sort(std::begin(sorted), std::end(sorted));
    return {sorted, written.front()};
}
}// namespace

int main() {
    section("palette index");
    {
        bool legacy = true;
        for (std::uint64_t key = 0; key < 5000; ++key) {
            legacy = legacy && paletteIndex(key, 0, 256) == key % 256;
        }
        check(legacy, "seed 0 is the old mapping, key mod palette size");
        check(paletteIndex(12345, 0, 0) == 0 && paletteIndex(12345, 3, 0) == 0, "an empty palette does not divide by zero");

        bool inRange = true, deterministic = true;
        for (std::uint64_t seed = 1; seed < 20; ++seed) {
            for (std::uint64_t key = 0; key < 2000; ++key) {
                const auto i = paletteIndex(key, seed, 256);
                inRange = inRange && i < 256;
                deterministic = deterministic && i == paletteIndex(key, seed, 256);
            }
        }
        check(inRange, "every seeded index lands in the palette");
        check(deterministic, "the same key and seed always give the same colour");

        // each step of the seed should re-deal most colours, not a handful
        std::size_t changed = 0;
        const std::size_t keys = 10000;
        for (std::uint64_t key = 0; key < keys; ++key) {
            changed += paletteIndex(key, 4, 256) != paletteIndex(key, 5, 256) ? 1 : 0;
        }
        check(changed > keys * 95 / 100, "stepping the seed recolours almost every id (" + std::to_string(changed) + " of " + std::to_string(keys) + ")");

        // and it should break up colour collisions rather than preserve them: under seed 0,
        // ids 256 apart always share a colour; a reseed should part most of those pairs
        std::size_t parted = 0;
        for (std::uint64_t key = 0; key < 1000; ++key) {
            parted += paletteIndex(key, 1, 256) != paletteIndex(key + 256, 1, 256) ? 1 : 0;
        }
        check(parted > 950, "ids that collide at seed 0 mostly stop colliding after a shuffle (" + std::to_string(parted) + " of 1000)");

        /* The palette is ordered so that neighbouring entries look different, which helps only
         * while neighbouring ids land on neighbouring entries: a watershed numbers its pieces
         * consecutively. Every seed keeps that, except across a run boundary (one pair in 256). */
        bool consecutive = true, rotation = true;
        std::size_t boundaries = 0;
        for (const std::uint64_t seed : {0ull, 1ull, 4ull, 9ull}) {
            for (std::uint64_t key = 100000; key < 110000; ++key) {
                const bool boundary = seed != 0 && (key + 1) % 256 == 0;
                boundaries += boundary ? 1 : 0;
                consecutive = consecutive && (boundary || paletteIndex(key + 1, seed, 256) == (paletteIndex(key, seed, 256) + 1) % 256);
            }
            std::vector<bool> used(256, false);
            for (std::uint64_t key = 256 * 400; key < 256 * 401; ++key) {
                used[paletteIndex(key, seed, 256)] = true;
            }
            rotation = rotation && std::all_of(std::begin(used), std::end(used), [](const bool u){ return u; });
        }
        check(consecutive, "consecutive ids take consecutive palette entries at every seed, except across the "
              + std::to_string(boundaries) + " run boundaries");
        check(rotation, "a run of 256 consecutive ids uses every palette entry once, at every seed");

        // roughly uniform use of the palette, so a shuffle does not crowd into a few colours
        std::vector<int> counts(256, 0);
        for (std::uint64_t key = 0; key < 256 * 200; ++key) {
            ++counts[paletteIndex(key * 7919 + 3, 9, 256)];
        }
        const auto [lo, hi] = std::minmax_element(std::begin(counts), std::end(counts));
        check(*lo > 140 && *hi < 260, "a shuffled palette is used evenly (each colour " + std::to_string(*lo) + "-" + std::to_string(*hi) + " of 200 expected)");
    }

    section("colour key");
    {
        check(colorKey({}, std::nullopt, 42) == 42, "an object with no fragments falls back to the given id");
        check(colorKey({5, 9, 30}, std::nullopt, 1) == 5, "no preference: the smallest fragment");
        check(colorKey({5, 9, 30}, 30, 1) == 30, "the preferred fragment while it is still there");
        check(colorKey({5, 9, 30}, 7, 1) == 5, "a preferred fragment that has been split off falls back to the smallest");
        check(colorKey({5}, 5, 1) == 5, "a one-fragment object is keyed on that fragment — the colour it had before it was selected");

        std::mt19937 rng(3);
        bool agree = true;
        for (int trial = 0; trial < 500 && agree; ++trial) {
            std::set<std::uint64_t> ids;
            const auto n = 1 + rng() % 40;
            while (ids.size() < n) {
                ids.insert(rng() % 1000);
            }
            const std::vector<std::uint64_t> sorted(std::begin(ids), std::end(ids));
            const std::uint64_t preferred = rng() % 1000;
            const auto expected = ids.count(preferred) ? preferred : sorted.front();
            agree = agree && colorKey(sorted, preferred, 0) == expected;
        }
        check(agree, "the binary search agrees with a set lookup over 500 random objects");
    }

    section("splitting the key fragment off");
    {
        // merge tracing: deleting the skeleton's first node unmerges the fragment the object was keyed on
        check(colorKey({9, 30}, 5, 1, true) == 5, "a detached key is kept though its fragment has gone");
        check(colorKey({}, 5, 1, true) == 5, "even when nothing is left");
        check(colorKey({9, 30}, std::nullopt, 1, true) == 9, "detached with no key still falls back to the smallest");
        bool distinct = true, stable = true;
        for (std::uint64_t key = 0; key < 3000; ++key) {
            for (const std::uint64_t seed : {0ull, 1ull, 7ull}) {
                const auto other = objectcolor::distinctKey(key, seed, 256);
                distinct = distinct && paletteIndex(other, seed, 256) != paletteIndex(key, seed, 256);
                stable = stable && other == objectcolor::distinctKey(key, seed, 256);
            }
        }
        check(distinct, "the piece taken away is always drawn in a different colour from the object it left");
        check(stable, "and the same split always gives it the same colour");
    }

    section("merging");
    {
        // the merge origin {40} absorbs {12}: the origin's key stays, the newcomer adopts it
        const std::vector<std::uint64_t> merged{12, 40};
        check(colorKey(merged, 40, 0) == 40, "the traced object keeps its colour when a lower-numbered fragment joins");
        check(colorKey(merged, 40, 0) != colorKey(merged, std::nullopt, 0),
              "which a smallest-fragment rule would not have done");
    }

    section("save and reload");
    {
        check((saveOrder({5, 9, 30}, 30) == std::vector<std::uint64_t>{30, 5, 9}), "the key is written first, the rest ascending");
        check((saveOrder({5, 9, 30}, 5) == std::vector<std::uint64_t>{5, 9, 30}), "a key that is already smallest leaves the line as it always was");
        check((saveOrder({5, 9, 30}, 99) == std::vector<std::uint64_t>{5, 9, 30}), "a key that is not a fragment writes the plain sorted list");
        check(saveOrder({}, 3).empty(), "an empty object writes nothing");

        std::mt19937 rng(5);
        bool roundTrips = true, sameSet = true;
        for (int trial = 0; trial < 500; ++trial) {
            std::set<std::uint64_t> ids;
            const auto n = 1 + rng() % 30;
            while (ids.size() < n) {
                ids.insert(1 + rng() % 5000);
            }
            const std::vector<std::uint64_t> sorted(std::begin(ids), std::end(ids));
            const auto key = sorted[rng() % sorted.size()];
            const auto written = saveOrder(sorted, key);
            const auto [loadedIds, loadedPreferred] = reload(written);
            sameSet = sameSet && loadedIds == sorted;
            roundTrips = roundTrips && colorKey(loadedIds, loadedPreferred, 0) == key;
        }
        check(sameSet, "a saved and reloaded object has exactly the same fragments");
        check(roundTrips, "and the same colour key, over 500 random objects");
        const auto [legacyIds, legacyPreferred] = reload({3, 8, 21});
        check(colorKey(legacyIds, legacyPreferred, 0) == 3, "an old, sorted mergelist loads keyed on its smallest fragment");
    }

    std::printf("\n%s\n", failures == 0 ? "all ok" : (std::to_string(failures) + " failed").c_str());
    return failures == 0 ? 0 : 1;
}
