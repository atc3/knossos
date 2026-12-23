// Exercises segmentation/segcode.h: 32-bit codes for 64-bit segmentation ids.
//   c++ -std=c++17 -O2 -I .. -I /opt/homebrew/include -L /opt/homebrew/lib -lsnappy -o /tmp/segcode_test segcode_test.cpp && /tmp/segcode_test
#include "segmentation/segcode.h"

#include <cstdio>
#include <random>
#include <set>
#include <thread>
#include <vector>

static int failures = 0;
#define CHECK(cond) do { if (!(cond)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++failures; } } while (0)

using namespace segcode;

int main() {
    // ids below the escape range are their own code, with no table
    for (const std::uint64_t id : {0ull, 1ull, 42ull, 0xFFFFull, 0x1234'5678ull, 0xEFFF'FFFFull}) {
        CHECK(static_cast<std::uint32_t>(encode(id)) == id);
        CHECK(decode(encode(id)) == id);
    }
    CHECK(escapedIds() == 0);

    // the escape range and everything above it go through the table, one code per id
    const std::vector<std::uint64_t> big{0xF000'0000ull, 0xFFFF'FFFFull, 0x1'0000'0000ull, 864691135562315538ull, ~0ull};
    std::set<std::uint32_t> codes;
    for (const auto id : big) {
        const auto code = encode(id);
        CHECK(static_cast<std::uint32_t>(code) >= FIRST_ESCAPE);
        CHECK(decode(code) == id);
        CHECK(encode(id) == code);// stable
        codes.insert(static_cast<std::uint32_t>(code));
    }
    CHECK(codes.size() == big.size());
    CHECK(escapedIds() == big.size());
    // a code never handed out reads as background
    CHECK(decode(static_cast<SegCode>(FIRST_ESCAPE + 1'000'000)) == 0);
    CHECK(decode(static_cast<SegCode>(0xFFFF'FFFFu)) == 0);

    // many threads encoding overlapping ids agree on every code, across chunk boundaries
    {
        std::vector<std::uint64_t> ids;
        for (std::uint64_t i = 0; i < 200'000; ++i) {
            ids.push_back((1ull << 40) + i * 7919);
        }
        std::vector<std::vector<SegCode>> got(8, std::vector<SegCode>(ids.size()));
        std::vector<std::thread> threads;
        for (std::size_t t = 0; t < got.size(); ++t) {
            threads.emplace_back([&, t](){
                std::mt19937 rng(static_cast<unsigned>(t));
                std::vector<std::size_t> order(ids.size());
                for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
                std::shuffle(order.begin(), order.end(), rng);
                for (const auto i : order) {
                    got[t][i] = encode(ids[i]);
                    if (decode(got[t][i]) != ids[i]) { std::printf("FAIL concurrent decode\n"); ++failures; }
                }
            });
        }
        for (auto & thread : threads) thread.join();
        for (std::size_t t = 1; t < got.size(); ++t) {
            CHECK(got[t] == got[0]);
        }
        std::set<SegCode> distinct(got[0].begin(), got[0].end());
        CHECK(distinct.size() == ids.size());
        CHECK(escapedIds() == big.size() + ids.size());
    }

    // a cube's worth: runs of small ids, a few big ones, and the conversions to and from
    // snappy-compressed ids match what snappy makes of the ids themselves
    for (const std::size_t n : {std::size_t{128} * 128 * 128, std::size_t{100'003}, std::size_t{8192}, std::size_t{1}, std::size_t{0}}) {
        std::vector<std::uint64_t> ids(n);
        std::mt19937_64 rng(n);
        std::uint64_t current = 0;
        for (std::size_t i = 0; i < n; ++i) {
            if (rng() % 97 == 0) {
                const auto r = rng() % 10;
                current = r < 6 ? rng() % 5000 : r < 8 ? 0xF000'0000ull + rng() % 64 : (rng() | (1ull << 63));
            }
            ids[i] = current;
        }
        std::vector<SegCode> slot(n);
        encodeIds(ids.data(), slot.data(), n);
        std::vector<std::uint64_t> back(n);
        decodeIds(slot.data(), back.data(), n);
        CHECK(back == ids);

        std::string reference;
        snappy::Compress(reinterpret_cast<const char *>(ids.data()), n * sizeof(std::uint64_t), &reference);
        const auto compressed = compressAsIds(slot.data(), n);
        CHECK(compressed == reference);
        CHECK(compressed.capacity() <= compressed.size() + 32);

        std::vector<SegCode> restored(n, static_cast<SegCode>(12345));
        CHECK(uncompressIds(compressed.data(), compressed.size(), restored.data(), n));
        CHECK(restored == slot);
        if (n > 1) {// the wrong length is refused, not written past the end
            std::vector<SegCode> small(n - 1);
            CHECK(!uncompressIds(compressed.data(), compressed.size(), small.data(), n - 1));
        }
    }
    // the 16-bit format's ids
    {
        const std::vector<std::uint16_t> ids{0, 1, 65535, 7, 7, 7};
        std::vector<SegCode> slot(ids.size());
        encodeIds(ids.data(), slot.data(), ids.size());
        for (std::size_t i = 0; i < ids.size(); ++i) {
            CHECK(decode(slot[i]) == ids[i]);
        }
    }
    std::printf("%s (%zu ids in the table, %.1f MiB)\n", failures == 0 ? "PASS" : "FAILED", escapedIds(), tableBytes() / 1048576.0);
    return failures == 0 ? 0 : 1;
}
