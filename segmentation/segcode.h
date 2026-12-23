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

/* Segmentation ids are 64-bit. In memory, a voxel of segmentation holds a 32-bit code for one.
 *
 * A 128³ cube of 64-bit voxels is 16 MiB, and the M³ supercube the loader keeps resident is
 * up to 125 of them a layer: 2 GiB of the ~2.9 GB the heart dataset took once everything else
 * had been trimmed (December 2026). Every id below FIRST_ESCAPE, which is every id in every
 * dataset we have, is its own code, so that halves with nothing to look up. An id at or above
 * it is given the next free code from FIRST_ESCAPE up, from one table shared by every layer
 * and kept for the life of the process. A code therefore means the same id everywhere and for
 * good — in a slot, in an undo snapshot, on any thread — and a volume whose ids are all 64-bit
 * (a Neuroglancer volume of a large connectome, say) still loads, at 16 bytes or so of table
 * per distinct id it shows.
 *
 * Codes never leave memory. Files, downloads and the loader's cache of edited cubes hold
 * 64-bit ids, so a saved annotation is byte for byte what it was. The conversions sit at those
 * edges (encodeIds(), compressAsIds(), uncompressIds()). SegCode is its own type rather than a
 * uint32_t so that the compiler, not a reviewer, finds every other place a voxel is read.
 *
 * Codes and ids are one-to-one, so a loop comparing voxels against one id can encode it once
 * and compare codes. */

#include <snappy-sinksource.h>
#include <snappy.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

enum class SegCode : std::uint32_t {};

namespace segcode {

constexpr std::uint32_t FIRST_ESCAPE = 0xF000'0000u;

namespace detail {
constexpr std::uint32_t CHUNK_BITS = 16;
constexpr std::uint32_t CHUNK = 1u << CHUNK_BITS;
constexpr std::uint32_t CHUNKS = static_cast<std::uint32_t>((0x1'0000'0000ull - FIRST_ESCAPE) / CHUNK);

/* The table, in fixed chunks that never move once allocated, so that decode() takes no lock:
 * a thread that holds a code got it from the slot or snapshot it was written into, after the
 * entry was, so the entry is there to read. */
inline std::array<std::atomic<std::uint64_t *>, CHUNKS> chunks{};
inline std::mutex mutex;// for encoding, which is the only thing that adds
inline std::unordered_map<std::uint64_t, std::uint32_t> indices;// escaped id → its index in `chunks`
inline std::atomic<std::uint32_t> count{0};

[[gnu::noinline]] inline SegCode encodeEscaped(const std::uint64_t id) {
    const std::lock_guard<std::mutex> lock{mutex};
    if (const auto it = indices.find(id); it != std::end(indices)) {
        return static_cast<SegCode>(FIRST_ESCAPE + it->second);
    }
    const auto index = count.load(std::memory_order_relaxed);
    if (index == CHUNKS * CHUNK) {
        throw std::length_error("more than 2^28 distinct segmentation ids at or above 0xF0000000");
    }
    auto & slot = chunks[index >> CHUNK_BITS];
    auto * chunk = slot.load(std::memory_order_relaxed);
    if (chunk == nullptr) {
        chunk = new std::uint64_t[CHUNK]();// zeroed: see decode()
    }
    chunk[index & (CHUNK - 1)] = id;
    slot.store(chunk, std::memory_order_release);
    indices.emplace(id, index);
    count.store(index + 1, std::memory_order_release);
    return static_cast<SegCode>(FIRST_ESCAPE + index);
}
}

inline SegCode encode(const std::uint64_t id) {
    return id < FIRST_ESCAPE ? static_cast<SegCode>(id) : detail::encodeEscaped(id);
}

/* A code that was never handed out — which only memory nothing wrote could hold — reads as
 * 0, background, rather than as whatever the heap had there. */
inline std::uint64_t decode(const SegCode code) {
    const auto value = static_cast<std::uint32_t>(code);
    if (value < FIRST_ESCAPE) {
        return value;
    }
    const auto index = value - FIRST_ESCAPE;
    const auto * chunk = detail::chunks[index >> detail::CHUNK_BITS].load(std::memory_order_acquire);
    return chunk != nullptr ? chunk[index & (detail::CHUNK - 1)] : 0;
}

// how many ids have needed the table, and what it holds; for Memory Report
inline std::size_t escapedIds() {
    return detail::count.load(std::memory_order_acquire);
}
inline std::size_t tableBytes() {
    const std::lock_guard<std::mutex> lock{detail::mutex};
    std::size_t chunkCount{0};
    for (const auto & chunk : detail::chunks) {
        chunkCount += chunk.load(std::memory_order_relaxed) != nullptr;
    }
    // the map's nodes and buckets, roughly: libc++ puts each entry in its own node
    return chunkCount * detail::CHUNK * sizeof(std::uint64_t)
            + detail::indices.size() * (sizeof(std::uint64_t) * 2 + sizeof(void *) * 2)
            + detail::indices.bucket_count() * sizeof(void *);
}

// ids, as they come from a file or a download, into a slot
template<typename Id>
void encodeIds(const Id * const ids, SegCode * const out, const std::size_t n) {
    std::uint64_t lastId{0};
    SegCode lastCode{};
    bool haveLast{false};
    for (std::size_t i = 0; i < n; ++i) {
        const std::uint64_t id = ids[i];
        if (id < FIRST_ESCAPE) {
            out[i] = static_cast<SegCode>(id);
        } else {// labels come in runs, so the table is asked once a run, not once a voxel
            if (!haveLast || id != lastId) {
                lastCode = detail::encodeEscaped(id);
                lastId = id;
                haveLast = true;
            }
            out[i] = lastCode;
        }
    }
}

inline void decodeIds(const SegCode * const codes, std::uint64_t * const out, const std::size_t n) {
    for (std::size_t i = 0; i < n; ++i) {
        out[i] = decode(codes[i]);
    }
}

namespace detail {
// Hands snappy the ids for a cube of codes 64 KiB at a time — its block size, so it compresses
// each block straight from here — instead of from a 16 MiB copy of the whole cube.
class IdSource final : public snappy::Source {
public:
    IdSource(const SegCode * const codes, const std::size_t n) : codes{codes}, n{n}, buffer(8192) {}
    std::size_t Available() const override {
        return n * sizeof(std::uint64_t) - position;
    }
    const char * Peek(std::size_t * const length) override {
        const auto first = position / sizeof(std::uint64_t);
        if (first < bufferFirst || first >= bufferFirst + bufferCount) {
            bufferFirst = first;
            bufferCount = std::min(buffer.size(), n - first);
            decodeIds(codes + first, buffer.data(), bufferCount);
        }
        const auto offset = position - bufferFirst * sizeof(std::uint64_t);
        *length = bufferCount * sizeof(std::uint64_t) - offset;
        return reinterpret_cast<const char *>(buffer.data()) + offset;
    }
    void Skip(const std::size_t bytes) override {
        position += bytes;
    }
private:
    const SegCode * codes;
    std::size_t n;
    std::size_t position{0};// in bytes of ids
    std::vector<std::uint64_t> buffer;// on the heap: this runs on threads with small stacks
    std::size_t bufferFirst{0}, bufferCount{0};// in ids
};

class StringSink final : public snappy::Sink {
public:
    explicit StringSink(std::string & out) : out{out} {}
    void Append(const char * const bytes, const std::size_t n) override {
        out.append(bytes, n);
    }
private:
    std::string & out;
};
}

/* A cube of codes as snappy-compressed 64-bit ids: the format of the loader's cache of edited
 * cubes and of .k.zip files. The same bytes snappy::RawCompress() makes of the ids, without
 * either the 16 MiB of ids or the ~19 MB of worst-case output buffer that takes. Exact size. */
inline std::string compressAsIds(const SegCode * const codes, const std::size_t n) {
    std::string out;
    detail::IdSource source{codes, n};
    detail::StringSink sink{out};
    snappy::Compress(&source, &sink);
    out.shrink_to_fit();
    return out;
}

/* The reverse, into a slot. False, leaving `out` unspecified, unless `compressed` is exactly
 * n ids. Snappy may refer back anywhere in what it has already written, so the ids are
 * decompressed whole first: 16 MiB, for as long as this takes. */
inline bool uncompressIds(const char * const compressed, const std::size_t size, SegCode * const out, const std::size_t n) {
    std::size_t length{0};
    if (!snappy::GetUncompressedLength(compressed, size, &length) || length != n * sizeof(std::uint64_t)) {
        return false;
    }
    const std::unique_ptr<std::uint64_t[]> ids{new std::uint64_t[n]};
    if (!snappy::RawUncompress(compressed, size, reinterpret_cast<char *>(ids.get()))) {
        return false;
    }
    encodeIds(ids.get(), out, n);
    return true;
}

}
