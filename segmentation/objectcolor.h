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

/* Which palette colour an object or a bare fragment is drawn in.
 *
 * ## Why an object is coloured by a fragment, not by its own id
 *
 * A fragment nobody has touched is drawn by its subobject id. Selecting it makes an Object
 * for it, and that Object's id comes from a separate counter — so colouring objects by
 * object id meant every fragment changed colour the moment it was first clicked, to
 * whatever its new object id happened to land on. Nothing about the fragment had changed;
 * only the bookkeeping had. So an object is coloured by one of its own fragments, its
 * *colour key*, and a one-fragment object — which is every object until a merge — looks
 * exactly as its fragment did before.
 *
 * ## Which fragment
 *
 * The one it was created from, carried through merges: the merge origin absorbs the other
 * object and keeps its own key, so the object being traced keeps its colour and the piece
 * joining it takes that colour on. Keying on the smallest fragment id instead would be
 * simpler and needs no state, but then a whole traced object would change colour whenever
 * a lower-numbered fragment joined it, which is the same jarring change in a new place.
 * If the key fragment is later split off — in merge tracing, deleting the node that started
 * the skeleton does exactly that — the object keeps the key anyway ("detached": no longer
 * one of its fragments), and the piece taken away is given a different key instead, since
 * it would otherwise be drawn in the very colour of the object it just left. Without that,
 * deleting the first node recoloured the whole traced object.
 *
 * The key survives a save by being written as the *first* subobject of the object's
 * mergelist line (the rest stay sorted). Order within that list carries no meaning to any
 * reader — KNOSSOS sorts on load, and so far as anything else reads mergelists it treats
 * the list as a set — while the loader already builds each object from its first listed
 * fragment, so no format change is needed and old files, which are sorted, load keyed on
 * their smallest fragment. A detached key cannot be written that way, so the few objects
 * holding one are listed in a separate .k.zip entry and in each undo snapshot.
 *
 * ## Neighbouring ids, and the seed
 *
 * A watershed or a split numbers the pieces it makes consecutively, and those pieces touch,
 * so ids a few apart must not look alike. The overlay palette is ordered for that: entries
 * up to three apart, counting around the end, are far apart in colour (see
 * resources/color_palette/segmentation_palette.py). So every mapping here keeps consecutive
 * ids on consecutive entries.
 *
 * Seed 0 is key mod palette size. Any other seed splits the ids into runs of palette size
 * — 0–255, 256–511, … — and rotates each run by its own hashed offset. Stepping the seed
 * then re-deals every colour at once, including which pairs of ids collide on the same
 * colour (ids a palette size apart lie in different runs), which one rotation of the whole
 * palette would leave alone. Within a run, neighbours stay neighbours; only the pair either
 * side of a run boundary, one in palette size, lands on two unrelated entries.
 */

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <cstdint>
#include <optional>
#include <vector>

namespace objectcolor {

// splitmix64's finaliser: cheap, and every input bit reaches every output bit
constexpr std::uint64_t mix(std::uint64_t z) {
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

constexpr std::size_t paletteIndex(const std::uint64_t key, const std::uint64_t seed, const std::size_t paletteSize) {
    if (paletteSize == 0) {
        return 0;
    }
    const auto entry = static_cast<std::size_t>(key % paletteSize);
    if (seed == 0) {
        return entry;
    }
    const auto offset = static_cast<std::size_t>(mix(key / paletteSize + seed * 0x9E3779B97F4A7C15ull) % paletteSize);
    return (entry + offset) % paletteSize;
}

/* The colour key of an object whose fragments are `sorted` (ascending by id, as Object keeps
 * them): `preferred` while it is still one of them — or regardless, when `detached` — else
 * the smallest; `fallback` for an object with none. `idOf` reads an id out of an element,
 * so this runs on Object's own subobject list without copying it — it is asked once per
 * colour lookup. */
template<typename Sorted, typename IdOf>
std::uint64_t colorKey(const Sorted & sorted, const std::optional<std::uint64_t> preferred, const std::uint64_t fallback, IdOf idOf, const bool detached = false) {
    if (preferred && detached) {
        return *preferred;
    }
    if (std::begin(sorted) == std::end(sorted)) {
        return fallback;
    }
    if (preferred) {
        const auto it = std::lower_bound(std::begin(sorted), std::end(sorted), *preferred, [&idOf](const auto & element, const std::uint64_t id){
            return idOf(element) < id;
        });
        if (it != std::end(sorted) && idOf(*it) == *preferred) {
            return *preferred;
        }
    }
    return idOf(*std::begin(sorted));
}
inline std::uint64_t colorKey(const std::vector<std::uint64_t> & sortedIds, const std::optional<std::uint64_t> preferred, const std::uint64_t fallback, const bool detached = false) {
    return colorKey(sortedIds, preferred, fallback, [](const std::uint64_t id){ return id; }, detached);
}

/* A key for the piece split off an object along with that object's key fragment: one whose
 * colour differs from `key`'s at this seed, so the two are told apart. Deterministic, so the
 * same split always gives the same colour. Not a fragment id — it is stored as a detached key. */
constexpr std::uint64_t distinctKey(const std::uint64_t key, const std::uint64_t seed, const std::size_t paletteSize) {
    std::uint64_t candidate = key;
    for (std::uint64_t step = 1; step < 64; ++step) {
        candidate = mix(key + step * 0x9E3779B97F4A7C15ull);
        if (paletteSize < 2 || paletteIndex(candidate, seed, paletteSize) != paletteIndex(key, seed, paletteSize)) {
            return candidate;
        }
    }
    return candidate;
}

// The order to write an object's fragments in: its key first, the rest ascending.
inline std::vector<std::uint64_t> saveOrder(const std::vector<std::uint64_t> & sortedIds, const std::uint64_t key) {
    std::vector<std::uint64_t> order;
    order.reserve(sortedIds.size());
    bool present = false;
    for (const auto id : sortedIds) {
        present = present || id == key;
    }
    if (present) {
        order.push_back(key);
    }
    for (const auto id : sortedIds) {
        if (!present || id != key) {
            order.push_back(id);
        }
    }
    return order;
}

}// namespace objectcolor
