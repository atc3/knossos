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

/* Arithmetic behind the History window and the undo budget.
 *
 * Kept free of Qt and of any KNOSSOS type so it can be exercised on its own — see
 * tests/undohistory_test.cpp. Both of these are the sort of off-by-one that only shows up
 * as "the wrong edit got undone", which is not a thing to discover by hand. */

#include <cstddef>
#include <unordered_set>
#include <utility>
#include <vector>

/* The history list runs newest-first: the redo entries (furthest-ahead first), then the
 * current position, then the undo entries (most recent first).
 *
 * Returns the argument for UndoStack::moveTo — positive undoes that many steps, negative
 * redoes that many, zero is already where we are. */
inline int historyRowToSteps(const int row, const int futureCount) {
    return row < futureCount ? -(futureCount - row) : row - futureCount;
}

/* How many entries to drop from the front of the undo stack.
 *
 * Oldest first, until both the count and the total compressed size are within budget —
 * but never the last remaining entry, so a single edit larger than the whole budget is
 * still undoable once. */
inline std::size_t entriesToEvict(const std::vector<std::size_t> & entryBytes, const std::size_t maxEntries, const std::size_t maxBytes) {
    std::size_t evicted{0};
    std::size_t remaining = entryBytes.size();
    std::size_t total{0};
    for (const auto bytes : entryBytes) {
        total += bytes;
    }
    while (remaining > maxEntries) {
        total -= entryBytes[evicted++];
        --remaining;
    }
    while (total > maxBytes && remaining > 1) {
        total -= entryBytes[evicted++];
        --remaining;
    }
    return evicted;
}

/* What dropping each holder frees, when holders share items and are dropped in order.
 *
 * `holdings[i]` lists holder i's items as (identity, bytes); holders are given in the
 * order they are dropped, first dropped first. An item is freed only with the last holder
 * that has it, so that holder is charged for it and the earlier ones are not. The charges
 * add up to the bytes of the distinct items, which is what the holders retain together.
 *
 * Undo steps share their unchanged shape-interpolation key slices this way. Charging each
 * step for every slice it can see counted a slice once per step that shares it. */
template<typename Id>
std::vector<std::size_t> chargeToLastHolder(const std::vector<std::vector<std::pair<Id, std::size_t>>> & holdings) {
    std::vector<std::size_t> charged(holdings.size(), 0);
    std::unordered_set<Id> seen;
    for (std::size_t i = holdings.size(); i-- > 0;) {
        for (const auto & [id, bytes] : holdings[i]) {
            if (seen.insert(id).second) {
                charged[i] += bytes;
            }
        }
    }
    return charged;
}
