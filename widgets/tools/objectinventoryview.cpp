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

#include "widgets/tools/objectinventoryview.h"

#include "dataset.h"
#include "loader.h"
#include "segmentation/inventoryroute.h"
#include "segmentation/segmentation.h"
#include "stateInfo.h"
#include "viewer.h"
#include "widgets/GuiConstants.h"

#include <QBrush>
#include <QDialog>
#include <QDialogButtonBox>
#include <QVBoxLayout>
#include <QKeyEvent>
#include <QHeaderView>
#include <QRegularExpressionValidator>
#include <QSignalBlocker>
#include <QKeySequence>
#include <QClipboard>
#include <QGuiApplication>
#include <QShortcut>
#include <QMessageBox>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocale>
#include <QHash>
#include <QStringList>
#include <QSettings>

#include <algorithm>
#include <iterator>
#include <limits>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <cmath>

namespace {
// "12, 34, 56" for a question or a status line; past ten ids, the first ten and a count
QString idList(const std::vector<quint64> & ids) {
    constexpr std::size_t shown = 10;
    QStringList parts;
    for (std::size_t i = 0; i < std::min(ids.size(), shown); ++i) {
        parts << QString::number(ids[i]);
    }
    auto list = parts.join(", ");
    if (ids.size() > shown) {
        list += ObjectInventoryView::tr(" and %n more", "", static_cast<int>(ids.size() - shown));
    }
    return list;
}

/* Nanometres per voxel at the magnification the inventory was scanned at — the voxels its
 * counts are in, so the size sphericity has to be computed in. */
void scanVoxelNm(double (& nm)[3]) {
    nm[0] = nm[1] = nm[2] = 1;
    const auto layerId = Segmentation::singleton().layerId;
    if (layerId >= Dataset::datasets.size()) {
        return;
    }
    const auto & layer = Dataset::datasets[layerId];
    const auto magIndex = static_cast<std::size_t>(std::lround(std::log2(objinv::Inventory::singleton().scanMag())));
    if (layer.scales.empty()) {
        return;
    }
    const auto & s = layer.scales[std::min(magIndex, layer.scales.size() - 1)];
    nm[0] = s.x; nm[1] = s.y; nm[2] = s.z;
}

/* How many magnification-1 voxels one voxel of the scanned magnification stands for: the
 * ratio of their volumes. 8 per halving for an isotropic pyramid, but taken from the
 * declared voxel sizes, so a pyramid that does not downsample z gets 4 rather than 8. */
double mag1VoxelsPerScanVoxel() {
    const auto layerId = Segmentation::singleton().layerId;
    if (layerId >= Dataset::datasets.size()) {
        return 1;
    }
    const auto & layer = Dataset::datasets[layerId];
    if (layer.scales.empty()) {
        return 1;
    }
    double nm[3];
    scanVoxelNm(nm);
    const auto & s = layer.scales.front();
    const auto mag1Volume = static_cast<double>(s.x) * s.y * s.z;
    return mag1Volume > 0 ? nm[0] * nm[1] * nm[2] / mag1Volume : 1;
}

Coordinate positionOf(const objinv::Record & r) {
    return Coordinate(r.rep[0], r.rep[1], r.rep[2]);
}
}

// ------------------------------------------------------------------------------- model

ObjectInventoryModel::ObjectInventoryModel(QObject * parent) : QAbstractTableModel(parent) {}

int ObjectInventoryModel::rowCount(const QModelIndex &) const { return static_cast<int>(rows.size()); }
int ObjectInventoryModel::columnCount(const QModelIndex &) const { return ColumnCount; }

QVariant ObjectInventoryModel::headerData(const int section, const Qt::Orientation orientation, const int role) const {
    if (orientation != Qt::Horizontal) {
        return {};
    }
    if (role == Qt::ToolTipRole) {
        switch (section) {
        case Ordinal: return tr("Scan order. Sorted ascending, newly found objects join at the end in place.");
        case Tag: return tr("A label given by whatever made the object: the skeleton watershed tags the pieces it\n"
                            "cuts with the name in its tag field. Pick a tag in the filter to list only those.\n"
                            "Saved with the annotation.");
        case Sphericity: return tr("How compact the object is: 1 for a perfect ball, lower for flat, thin or ragged shapes.\n"
                                   "From its voxel faces, so a voxelized ball scores about 0.66 — compare objects with each\n"
                                   "other rather than with 1. Blank for objects scanned, or cut by the skeleton watershed, before\n"
                                   "KNOSSOS measured this: rescan.");
        case Mag1Voxels: return tr("Approximate size at magnification 1: the scanned voxel count times how many\n"
                                   "magnification-1 voxels one scanned voxel covers (8 per halving). An estimate —\n"
                                   "nothing at magnification 1 is read. Hidden while the list is a 1× scan, where it would repeat Voxels.");
        case Route: return tr("An order that keeps block loads down: from where the crosshair is, each next object is\n"
                              "the one whose surrounding blocks are mostly already loaded, and objects sharing\n"
                              "the same blocks come together. Sort by it to walk the list with . and , while\n"
                              "loading as little as possible. Worked out for the magnification you are viewing\n"
                              "at when you sort, from the crosshair then; sort again after changing either.");
        case Distance: return tr("Distance from where the crosshair was when the list was last sorted.\n"
                                 "Sort by it to list what is nearest; sort again after moving to update it.");
        default: return tr("Click to sort by this column; click again to reverse.");
        }
    }
    if (role != Qt::DisplayRole) {
        return {};
    }
    switch (section) {
    case Ordinal: return tr("#");
    case Id: return tr("Subobject ID");
    case Voxels: return tr("Voxels");
    case Mag1Voxels: return tr("≈ Voxels at 1×");
    case Sphericity: return tr("Sphericity");
    case Distance: return tr("Distance");
    case Route: return tr("Route");
    case Position: return tr("Position");
    case Tag: return tr("Tag");
    case StateCol: return tr("State");
    }
    return {};
}

bool ObjectInventoryModel::accepts(const std::size_t recordIndex) const {
    const auto & records = objinv::Inventory::singleton().records();
    if (recordIndex >= records.size()) {
        return false;
    }
    return objinv::accepts(records[recordIndex], recordIndex, activeFilter,
                           [&records](const std::size_t i) {
                               /* Dealt with, by any route. subobjectExists() alone misses a
                                * false positive removed with the bucket on background, which
                                * never selects anything — hence the flags too. Read-only:
                                * subobjectExists() is a plain find and creates nothing. */
                               const auto bits = objinv::Inventory::singleton().flagsFor(records[i].id);
                               return (bits & (objinv::Flag::Painted | objinv::Flag::Overwritten)) != 0
                                       || Segmentation::singleton().subobjectExists(records[i].id);
                           },
                           [](const std::size_t i) {
                               const auto & recs = objinv::Inventory::singleton().records();
                               return i < recs.size()
                                       && (objinv::Inventory::singleton().flagsFor(recs[i].id) & objinv::Flag::Visited) != 0;
                           },
                           [&records](const std::size_t i) { return objinv::Inventory::singleton().tagIdFor(records[i].id); },
                           [&records](const std::size_t i) { return objinv::Inventory::gone(records[i]); });
}

void ObjectInventoryModel::rebuild(const bool keepOrder) {
    const auto & records = objinv::Inventory::singleton().records();
    droppedAfter.clear();// the filter is applied to every record below
    // the order the rows had, by id: record indexes can shift in a rebuild
    std::unordered_map<std::uint64_t, std::size_t> placeOf;
    const auto placeCount = rows.size();
    if (keepOrder && !natural()) {
        placeOf.reserve(rows.size() * 2);
        for (std::size_t k = 0; k < rows.size(); ++k) {
            if (rows[k] < previousIds.size()) {
                placeOf.emplace(previousIds[rows[k]], k);
            }
        }
    }
    beginResetModel();
    rows = objinv::buildRows(records, activeFilter,
                             [&records](const std::size_t i) {
                                 const auto bits = objinv::Inventory::singleton().flagsFor(records[i].id);
                                 return (bits & (objinv::Flag::Painted | objinv::Flag::Overwritten)) != 0
                                         || Segmentation::singleton().subobjectExists(records[i].id);
                             },
                             [](const std::size_t i) {
                                 const auto & r = objinv::Inventory::singleton().records();
                                 return i < r.size()
                                         && (objinv::Inventory::singleton().flagsFor(r[i].id) & objinv::Flag::Visited) != 0;
                             },
                             [&records](const std::size_t i) { return objinv::Inventory::singleton().tagIdFor(records[i].id); },
                             [&records](const std::size_t i) { return objinv::Inventory::gone(records[i]); });
    if (placeOf.empty()) {
        sortRows();
        staleUnderOrder = false;
    } else {
        /* Each row back into the place it had, looked up once. A sort that looked up both rows
         * at every comparison took 2 s for a million rows, at each undo that took a row away. */
        constexpr auto none = std::numeric_limits<std::uint32_t>::max();
        std::vector<std::uint32_t> slot(placeCount, none), added;
        bool shared = false;// two records of one id, which should not happen; sorted then
        for (const auto i : rows) {
            const auto it = placeOf.find(records[i].id);
            if (it == std::end(placeOf)) {
                added.push_back(i);
            } else {
                shared |= slot[it->second] != none;
                slot[it->second] = i;
            }
        }
        std::vector<std::uint32_t> kept;
        kept.reserve(rows.size());
        if (shared) {
            std::vector<std::pair<std::size_t, std::uint32_t>> placed;
            for (const auto i : rows) {
                if (const auto it = placeOf.find(records[i].id); it != std::end(placeOf)) {
                    placed.emplace_back(it->second, i);
                }
            }
            std::stable_sort(std::begin(placed), std::end(placed), [](const auto & a, const auto & b){ return a.first < b.first; });
            for (const auto & p : placed) {
                kept.push_back(p.second);
            }
        } else {
            std::copy_if(std::begin(slot), std::end(slot), std::back_inserter(kept), [](const std::uint32_t i){ return i != none; });
        }
        kept.insert(std::end(kept), std::begin(added), std::end(added));
        rows = std::move(kept);
        if (!added.empty()) {
            staleUnderOrder = true;// as rows appended under this order are
        }
    }
    rememberIds();
    endResetModel();
}

void ObjectInventoryModel::rememberIds() {
    const auto & records = objinv::Inventory::singleton().records();
    previousIds.resize(records.size());
    for (std::size_t i = 0; i < records.size(); ++i) {
        previousIds[i] = records[i].id;
    }
}

void ObjectInventoryModel::onAppended(const std::size_t first, const std::size_t count) {
    const auto & records = objinv::Inventory::singleton().records();
    if (first == 0 || count == 0 || first + count != records.size()) {
        rebuild(true);
        return;
    }
    // appended: the rows before keep their ids
    previousIds.resize(records.size());
    for (std::size_t i = first; i < records.size(); ++i) {
        previousIds[i] = records[i].id;
    }
    std::vector<std::uint32_t> passing;
    for (std::size_t i = first; i < records.size(); ++i) {
        if (accepts(i)) {
            passing.push_back(static_cast<std::uint32_t>(i));
        }
    }
    if (passing.empty()) {
        return;// no signal at all: a view does layout work on every insertion it is told about
    }
    /* Appended at the tail whatever order is active, so the rows a walk has already passed
     * never renumber. When an order other than scan order is active that leaves the new ones
     * out of place until the header is clicked again, which the status line admits to. */
    beginInsertRows({}, static_cast<int>(rows.size()), static_cast<int>(rows.size() + passing.size()) - 1);
    rows.insert(std::end(rows), std::begin(passing), std::end(passing));
    endInsertRows();
    if (!natural()) {
        staleUnderOrder = true;
    }
}

void ObjectInventoryModel::onRevised(const std::size_t first, const std::size_t last) {
    if (rows.empty()) {
        return;
    }
    /* The sweep keeps refining objects it found earlier, so their voxel counts and positions
     * go stale. Repainting the whole table for that would be tens of millions of cells; the
     * view asks for what it can see, so a blanket dataChanged over the row range it might
     * touch is enough and costs nothing for rows that are scrolled away. */
    if (!natural()) {
        // rows are not in record order under any other one, so there is no range to narrow to
        emit dataChanged(index(0, Voxels), index(static_cast<int>(rows.size()) - 1, StateCol));
        return;
    }
    const auto lo = std::lower_bound(std::begin(rows), std::end(rows), static_cast<std::uint32_t>(first));
    const auto hi = std::upper_bound(std::begin(rows), std::end(rows), static_cast<std::uint32_t>(last));
    if (lo == std::end(rows) || lo == hi) {
        return;
    }
    const auto from = static_cast<int>(lo - std::begin(rows));
    const auto to = static_cast<int>(hi - std::begin(rows)) - 1;
    emit dataChanged(index(from, Voxels), index(std::max(from, to), StateCol));
}

std::vector<int> ObjectInventoryModel::erasedRowsIn(const std::size_t first, const std::size_t last) const {
    std::vector<int> erased;
    if (!activeFilter.hideErased || rows.empty() || first > last) {
        return erased;
    }
    const auto & records = objinv::Inventory::singleton().records();
    const auto check = [&](const std::size_t k){
        const auto i = rows[k];
        if (i >= first && i <= last && i < records.size() && objinv::Inventory::gone(records[i])) {
            erased.push_back(static_cast<int>(k));
        }
    };
    if (natural()) {
        const auto lo = std::lower_bound(std::begin(rows), std::end(rows), static_cast<std::uint32_t>(first));
        const auto hi = std::upper_bound(lo, std::end(rows), static_cast<std::uint32_t>(std::min<std::size_t>(last, UINT32_MAX)));
        for (auto it = lo; it != hi; ++it) {
            check(static_cast<std::size_t>(it - std::begin(rows)));
        }
    } else {
        for (std::size_t k = 0; k < rows.size(); ++k) {
            check(k);
        }
    }
    return erased;
}

void ObjectInventoryModel::dropRows(const std::vector<int> & ascending) {
    const auto & records = objinv::Inventory::singleton().records();
    const auto idAt = [&](const int row) -> std::optional<std::uint64_t> {
        if (row < 0 || row >= static_cast<int>(rows.size()) || rows[row] >= records.size()) {
            return std::nullopt;
        }
        return records[rows[row]].id;
    };
    for (const auto row : ascending) {
        if (const auto id = idAt(row)) {
            droppedAfter[*id] = idAt(row - 1);
        }
    }
    // a run of neighbors at a time, from the bottom up, so the rows above keep their numbers
    for (auto end = ascending.size(); end > 0;) {
        auto begin = end - 1;
        while (begin > 0 && ascending[begin - 1] == ascending[begin] - 1) {
            --begin;
        }
        const auto from = ascending[begin], to = ascending[end - 1];
        beginRemoveRows({}, from, to);
        rows.erase(std::begin(rows) + from, std::begin(rows) + to + 1);
        endRemoveRows();
        end = begin;
    }
}

bool ObjectInventoryModel::restoreDropped(const std::size_t first, const std::size_t last) {
    if (droppedAfter.empty()) {
        return false;
    }
    const auto & inv = objinv::Inventory::singleton();
    std::vector<std::pair<std::uint64_t, std::uint32_t>> back;// id, record index
    for (auto it = std::begin(droppedAfter); it != std::end(droppedAfter);) {
        const auto at = inv.indexOfId(it->first);
        if (!at) {
            it = droppedAfter.erase(it);// no record any more: a rebuild will not bring it back either
            continue;
        }
        if (*at >= first && *at <= last && accepts(*at)) {
            if (rowOfRecord(*at) >= 0) {
                it = droppedAfter.erase(it);// shown already
                continue;
            }
            back.emplace_back(it->first, static_cast<std::uint32_t>(*at));
        }
        ++it;
    }
    if (back.empty()) {
        return false;
    }
    const auto insertAt = [this](const int row, const std::uint32_t recordIndex){
        beginInsertRows({}, row, row);
        rows.insert(std::begin(rows) + row, recordIndex);
        endInsertRows();
    };
    if (natural()) {
        for (const auto & [id, at] : back) {
            insertAt(static_cast<int>(std::lower_bound(std::begin(rows), std::end(rows), at) - std::begin(rows)), at);
            droppedAfter.erase(id);
        }
        return true;
    }
    /* Any other order: right after the row it followed, once that one is shown — itself put
     * back first, when an undo restores a run of neighbors. Otherwise at the end, as rows
     * found after a sort are, and the status line says the order is out of date. */
    for (bool placed = true; placed && !back.empty();) {
        placed = false;
        for (auto it = std::begin(back); it != std::end(back);) {
            const auto & after = droppedAfter.at(it->first);
            int row = after ? -1 : 0;
            if (after) {
                if (const auto a = inv.indexOfId(*after)) {
                    if (const auto r = rowOfRecord(*a); r >= 0) {
                        row = r + 1;
                    }
                }
            }
            if (row < 0) {
                ++it;
                continue;
            }
            insertAt(row, it->second);
            droppedAfter.erase(it->first);
            it = back.erase(it);
            placed = true;
        }
    }
    for (const auto & [id, at] : back) {
        insertAt(static_cast<int>(rows.size()), at);
        droppedAfter.erase(id);
        staleUnderOrder = true;
    }
    return true;
}

void ObjectInventoryModel::repaintRows(const int first, const int last) {
    if (first < 0 || last < first || last >= static_cast<int>(rows.size())) {
        return;
    }
    emit dataChanged(index(first, Ordinal), index(last, StateCol));
}

void ObjectInventoryModel::reroute() {
    sortColumn = Route;
    sortOrder = Qt::AscendingOrder;
    rebuild();
}

void ObjectInventoryModel::setFilter(const objinv::Filter & f, const bool keepOrder) {
    activeFilter = f;
    rebuild(keepOrder);
}

double ObjectInventoryModel::distanceOf(const objinv::Record & r) const {
    const auto scale = Dataset::current().scales.empty() ? floatCoordinate{1, 1, 1} : Dataset::current().scales.front();
    const double dx = (r.rep[0] - distanceFrom.x) * scale.x;
    const double dy = (r.rep[1] - distanceFrom.y) * scale.y;
    const double dz = (r.rep[2] - distanceFrom.z) * scale.z;
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

/* Orders `rows` by the active column.
 *
 * Keys are worked out once per row rather than inside the comparison — sphericity is a cube
 * root and a power, and at a few hundred thousand rows a comparator recomputing it would do
 * that tens of millions of times. Objects whose value is unknown (sphericity from a scan made
 * before it was measured) go last in both directions, so "lowest first" is
 * not a screenful of blanks. Ties fall back to scan order, so the same list always sorts the
 * same way. */
void ObjectInventoryModel::sortRows() {
    distanceFrom = state->viewerState->currentPosition;
    if (natural()) {
        routeStep.clear();
        std::sort(std::begin(rows), std::end(rows));
        return;
    }
    if (sortColumn == Route) {
        sortByRoute();
        return;
    }
    routeStep.clear();// the numbers only mean anything while the rows are in that order
    const auto & records = objinv::Inventory::singleton().records();
    double nm[3];
    scanVoxelNm(nm);
    const auto mag1Factor = mag1VoxelsPerScanVoxel();
    QHash<QString, int> tagRank;
    if (sortColumn == Tag) {
        const auto names = objinv::Inventory::singleton().tagsInUse();
        for (int k = 0; k < names.size(); ++k) {
            tagRank.insert(names[k], k);
        }
    }
    struct Key { double value; bool known; std::uint32_t row; };
    std::vector<Key> keys;
    keys.reserve(rows.size());
    for (const auto i : rows) {
        const auto & r = records[i];
        double value = 0;
        bool known = true;
        switch (sortColumn) {
        case Ordinal: value = i; break;
        case Id: value = static_cast<double>(r.id); break;
        case Voxels: value = static_cast<double>(r.voxels); break;
        case Mag1Voxels: value = static_cast<double>(r.voxels) * mag1Factor; break;
        case Sphericity: value = objinv::sphericity(r, nm); known = value >= 0; break;
        case Distance: value = distanceOf(r); break;
        case Position: {
            const auto p = positionOf(r);
            value = (static_cast<double>(p.z) * 1048576.0 + p.y) * 1048576.0 + p.x;
            break;
        }
        case Tag: {
            // by name; the rank among the tags in use, so the sort stays numeric
            const auto tag = objinv::Inventory::singleton().tagFor(r.id);
            known = !tag.isEmpty();
            value = known ? tagRank.value(tag) : 0;
            break;
        }
        case StateCol: {
            const auto bits = objinv::Inventory::singleton().flagsFor(r.id);
            const auto worked = (bits & (objinv::Flag::Painted | objinv::Flag::Overwritten | objinv::Flag::Skeleton)) != 0
                    || Segmentation::singleton().subobjectExists(r.id);
            value = (worked ? 2 : 0) + ((bits & objinv::Flag::Visited) != 0 ? 1 : 0);
            break;
        }
        default: break;
        }
        keys.push_back({value, known, i});
    }
    const bool descending = sortOrder == Qt::DescendingOrder;
    std::sort(std::begin(keys), std::end(keys), [descending](const Key & a, const Key & b) {
        if (a.known != b.known) { return a.known; }// unknown last, whichever way
        if (a.value != b.value) { return descending ? a.value > b.value : a.value < b.value; }
        return a.row < b.row;
    });
    for (std::size_t k = 0; k < keys.size(); ++k) {
        rows[k] = keys[k].row;
    }
}

/* Orders `rows` along a route that loads few blocks — see segmentation/inventoryroute.h.
 *
 * Each object's window is the supercube of blocks the loader makes resident when the
 * crosshair jumps to it, worked out the way Loader::Worker::DcoiFromPos does, at the
 * magnification being viewed now: that, not the one the inventory was scanned at, is what
 * walking the list loads. Descending walks the same route backwards. */
void ObjectInventoryModel::sortByRoute() {
    const auto & records = objinv::Inventory::singleton().records();
    routeStep.clear();
    if (Dataset::datasets.empty() || rows.empty()) {
        return;
    }
    const auto & dataset = Dataset::datasets.front();
    const auto halfFOV = dataset.cube2global({1, 1, 1}) * (state->M - 1) / 2;
    const auto windowAround = [&dataset, &halfFOV](const Coordinate & position) {
        const auto lo = dataset.global2cube(position - halfFOV);
        const auto hi = dataset.global2cube(position + halfFOV);
        return invroute::Window{{lo.x, lo.y, lo.z}, {hi.x, hi.y, hi.z}};
    };
    std::vector<invroute::Window> windows;
    windows.reserve(rows.size());
    for (const auto i : rows) {
        windows.push_back(windowAround(positionOf(records[i])));
    }
    /* Greedy route or Hilbert sweep, whichever costs less for the payload cache as it is:
     * its budget over the size payloads have been running at, shared by every layer, since
     * each block position is fetched once per layer. */
    const auto cacheBlocks = std::max<std::size_t>(1, Loader::Controller::singleton().payloadCapacityBlocks() / std::max<std::size_t>(1, Dataset::datasets.size()));
    const auto choice = invroute::planForCache(windows, windowAround(state->viewerState->currentPosition), state->M, cacheBlocks);
    const auto & order = choice.order;
    routeNote = tr("Route: %1, about %2 block downloads and %3 loads from memory over %n stop(s) (cache ≈ %4 blocks).", "", static_cast<int>(choice.cost.moves))
            .arg(choice.swept ? tr("a sweep along a space-filling curve, since the cache cannot hold all of it")
                              : tr("nearest-first, since the cache holds what it passes"))
            .arg(QLocale{}.toString(static_cast<qlonglong>(choice.cost.downloads)))
            .arg(QLocale{}.toString(static_cast<qlonglong>(choice.cost.loads - choice.cost.downloads)))
            .arg(QLocale{}.toString(static_cast<qulonglong>(cacheBlocks)));
    qDebug().noquote() << routeNote;
    std::vector<std::uint32_t> routed;
    routed.reserve(rows.size());
    for (const auto k : order) {
        routed.push_back(rows[k]);
    }
    if (sortOrder == Qt::DescendingOrder) {
        std::reverse(std::begin(routed), std::end(routed));
    }
    rows = std::move(routed);
    routeStep.reserve(order.size());
    for (std::size_t k = 0; k < order.size(); ++k) {
        routeStep[records[rows[sortOrder == Qt::DescendingOrder ? order.size() - 1 - k : k]].id] = static_cast<std::uint32_t>(k + 1);
    }
}

/* A header click. Done as a layout change with the persistent indexes moved along with
 * their rows, so the current row stays on the same object and . and , carry on from it. */
void ObjectInventoryModel::sort(const int column, const Qt::SortOrder order) {
    if (column < 0 || column >= ColumnCount) {
        return;
    }
    sortColumn = column;
    sortOrder = order;
    emit layoutAboutToBeChanged({}, QAbstractItemModel::VerticalSortHint);
    const auto before = rows;
    sortRows();
    std::unordered_map<std::uint32_t, int> newRowOf;
    newRowOf.reserve(rows.size() * 2);
    for (int k = 0; k < static_cast<int>(rows.size()); ++k) {
        newRowOf.emplace(rows[k], k);
    }
    const auto persistent = persistentIndexList();
    QModelIndexList moved;
    moved.reserve(persistent.size());
    for (const auto & old : persistent) {
        const auto it = old.row() >= 0 && old.row() < static_cast<int>(before.size()) ? newRowOf.find(before[old.row()]) : newRowOf.end();
        moved.append(it == newRowOf.end() ? QModelIndex{} : index(it->second, old.column()));
    }
    changePersistentIndexList(persistent, moved);
    staleUnderOrder = false;
    emit layoutChanged({}, QAbstractItemModel::VerticalSortHint);
}

const objinv::Record * ObjectInventoryModel::recordAt(const int row) const {
    const auto & records = objinv::Inventory::singleton().records();
    if (row < 0 || row >= static_cast<int>(rows.size()) || rows[row] >= records.size()) {
        return nullptr;
    }
    return &records[rows[row]];
}

std::size_t ObjectInventoryModel::recordIndexAt(const int row) const {
    if (row < 0 || row >= static_cast<int>(rows.size())) {
        return objinv::Accumulator::npos;
    }
    return rows[row];
}

int ObjectInventoryModel::rowOfRecord(const std::size_t recordIndex) const {
    if (natural()) {
        // rows is strictly increasing in scan order
        const auto it = std::lower_bound(std::begin(rows), std::end(rows), static_cast<std::uint32_t>(recordIndex));
        return it != std::end(rows) && *it == recordIndex ? static_cast<int>(it - std::begin(rows)) : -1;
    }
    const auto valid = [this, recordIndex](){
        const auto row = recordIndex < rowIndex.size() ? rowIndex[recordIndex] : -1;
        return row >= 0 && row < static_cast<int>(rows.size()) && rows[row] == recordIndex ? row : -1;
    };
    if (const auto row = valid(); row >= 0) {
        return row;
    }
    // out of date, or the record is not shown: one pass sets every row
    rowIndex.assign(objinv::Inventory::singleton().records().size(), -1);
    for (int k = 0; k < static_cast<int>(rows.size()); ++k) {
        if (rows[k] < rowIndex.size()) {
            rowIndex[rows[k]] = k;
        }
    }
    return valid();
}

int ObjectInventoryModel::resumeRowAfter(const std::size_t recordIndex) const {
    if (!natural()) {
        return -1;
    }
    const auto it = std::lower_bound(std::begin(rows), std::end(rows), static_cast<std::uint32_t>(recordIndex));
    return static_cast<int>(it - std::begin(rows));
}

bool ObjectInventoryModel::visitedAt(const int row) const {
    const auto * r = recordAt(row);
    return r != nullptr && (objinv::Inventory::singleton().flagsFor(r->id) & objinv::Flag::Visited) != 0;
}

void ObjectInventoryModel::markVisited(const std::size_t recordIndex, const bool on) {
    const auto & recs = objinv::Inventory::singleton().records();
    if (recordIndex >= recs.size()) {
        return;
    }
    objinv::Inventory::singleton().setFlag(recs[recordIndex].id, objinv::Flag::Visited, on);
    const auto row = rowOfRecord(recordIndex);
    if (row >= 0 && row < static_cast<int>(rows.size()) && rows[row] == recordIndex) {
        emit dataChanged(index(row, StateCol), index(row, StateCol));
    }
}

std::size_t ObjectInventoryModel::visitedCount() const {
    return objinv::Inventory::singleton().countWith(objinv::Flag::Visited);
}

QVariant ObjectInventoryModel::data(const QModelIndex & modelIndex, const int role) const {
    const auto * r = recordAt(modelIndex.row());
    if (r == nullptr) {
        return {};
    }
    const auto bitsNow = objinv::Inventory::singleton().flagsFor(r->id);
    const auto annotated = Segmentation::singleton().subobjectExists(r->id)
            || (bitsNow & (objinv::Flag::Painted | objinv::Flag::Overwritten)) != 0;
    const auto seen = visitedAt(modelIndex.row());

    if (role == Qt::TextAlignmentRole) {
        return modelIndex.column() == Position || modelIndex.column() == Tag || modelIndex.column() == StateCol
                ? QVariant{} : QVariant{static_cast<int>(Qt::AlignRight | Qt::AlignVCenter)};
    }
    if (role == Qt::ForegroundRole && annotated) {
        return QBrush(Qt::darkGray);// already has an object, so it is not the thing to go and draw
    }
    if (role == Qt::ToolTipRole) {
        return tr("%1 voxels at %2× · bounding box %3,%4,%5 to %6,%7,%8")
                .arg(r->voxels).arg(objinv::Inventory::singleton().scanMag())
                .arg(r->bboxMin[0]).arg(r->bboxMin[1]).arg(r->bboxMin[2])
                .arg(r->bboxMax[0]).arg(r->bboxMax[1]).arg(r->bboxMax[2]);
    }
    if (role != Qt::DisplayRole && role != Qt::UserRole) {
        return {};
    }
    // Qt::UserRole is what the shared copy action reads; without it copying yields blank rows
    switch (modelIndex.column()) {
    case Ordinal: return static_cast<qulonglong>(recordIndexAt(modelIndex.row()) + 1);
    case Id: return static_cast<qulonglong>(r->id);
    case Voxels: return role == Qt::UserRole ? QVariant{static_cast<qulonglong>(r->voxels)}
                                             : QVariant{QLocale{}.toString(static_cast<qulonglong>(r->voxels))};
    case Mag1Voxels: {
        const auto estimate = static_cast<qulonglong>(std::llround(static_cast<double>(r->voxels) * mag1VoxelsPerScanVoxel()));
        return role == Qt::UserRole ? QVariant{estimate} : QVariant{QLocale{}.toString(estimate)};
    }
    case Sphericity: {
        double nm[3];
        scanVoxelNm(nm);
        const auto psi = objinv::sphericity(*r, nm);
        return psi < 0 ? QVariant{QStringLiteral("—")} : QVariant{QString::number(psi, 'f', 2)};
    }
    case Route: {
        const auto it = routeStep.find(r->id);
        const auto step = it != std::end(routeStep) ? it->second : 0;
        if (step == 0) {// not on the last route: never sorted by it, or found since
            return role == Qt::UserRole ? QVariant{} : QVariant{QStringLiteral("—")};
        }
        return static_cast<qulonglong>(step);
    }
    case Distance: {
        const auto nm = distanceOf(*r);
        return nm >= 1000 ? tr("%1 µm").arg(nm / 1000, 0, 'f', 1) : tr("%1 nm").arg(nm, 0, 'f', 0);
    }
    case Position: {
        const auto p = positionOf(*r);
        return QString("%1, %2, %3").arg(p.x).arg(p.y).arg(p.z);
    }
    case Tag: return objinv::Inventory::singleton().tagFor(r->id);
    case StateCol: {
        /* What is known to have happened to it, in the order it is useful to scan: whether
         * it has been worked on at all, then whether it has merely been looked at. Erased is
         * whether any of it is left, which edits keep current; partly erased, that some of it
         * was painted over or erased and some is left. */
        const auto bits = objinv::Inventory::singleton().flagsFor(r->id);
        QStringList what;
        if ((bits & objinv::Flag::Painted) != 0) { what << tr("painted"); }
        if (objinv::Inventory::gone(*r)) {
            what << tr("erased");
        } else if ((bits & objinv::Flag::Overwritten) != 0) {
            what << tr("partly erased");
        }
        if ((bits & objinv::Flag::Skeleton) != 0) { what << tr("skeleton"); }
        if (annotated && what.isEmpty()) { what << tr("annotated"); }
        if (seen) { what << tr("visited"); }
        return what.join(" · ");
    }
    }
    return {};
}

// -------------------------------------------------------------------------------- view

ObjectInventoryView::ObjectInventoryView(QWidget * parent) : QWidget(parent) {
    auto & inv = objinv::Inventory::singleton();

    scanButton.setToolTip(tr("List every object in the segmentation as this annotation has it, from scratch.\n"
                             "Reads the dataset's blocks in the background, and the ones this annotation\n"
                             "has painted from the annotation instead, unsaved painting included. Where the\n"
                             "dataset stores no segmentation, lists what the annotation painted.\n"
                             "While a scan runs this pauses it, and then resumes it — unless the annotation\n"
                             "changed in between, which would leave the blocks already read out of date,\n"
                             "so it starts over instead. To start an unchanged stopped scan over, pick\n"
                             "another detail level."));
    deleteButton.setToolTip(tr("Set every voxel of the selected object to background, for removing a\n"
                               "false positive outright. Walks the object's own bounding box and is\n"
                               "one undo step. Select several rows (Shift- or %2-click) to erase them all\n"
                               "in that one step. Delete or Backspace does it while this list has focus, and\n"
                               "%1 from anywhere, on the object . and , last moved to.\n"
                               "Backspace in a viewport erases the object selected there instead, every\n"
                               "label of it, whether or not the list is on it.").arg(QKeySequence(Qt::CTRL | Qt::Key_Backspace).toString(QKeySequence::NativeText))
                                                                                .arg(QKeySequence(Qt::CTRL).toString(QKeySequence::NativeText).remove('+')));
    reassignButton.setToolTip(tr("Give every voxel of the selected object another id, for a piece that belongs\n"
                                 "to another object. Asks for the id; if an object is selected in a viewport,\n"
                                 "its id is filled in. Walks the object's bounding box as Erase does and is one\n"
                                 "undo step. With several rows selected, all of them get the id."));
    magCombo.setToolTip(tr("How much detail to read. Coarser is much faster but misses small objects."));
    minVoxelsSpin.setRange(0, 1000000000);
    minVoxelsSpin.setSingleStep(50);
    minVoxelsSpin.setToolTip(tr("Hide anything smaller than this, so the walk is not mostly specks."));
    /* Each change rebuilds the list, and under the Route order re-plans the route: about 0.15 s
     * on 279k rows. So a typed size applies on Return or on leaving the box, not per keystroke
     * (typing 5000 was four rebuilds), and arrow or wheel steps apply once they pause. */
    minVoxelsSpin.setKeyboardTracking(false);
    minVoxelsTimer.setSingleShot(true);
    minVoxelsTimer.setInterval(250);
    hideKnownCheck.setToolTip(tr("Hide objects the annotation already has, so the list drains as you work."));
    hideVisitedCheck.setToolTip(tr("Hide objects you have already stepped to."));
    hideErasedCheck.setToolTip(tr("Hide objects whose State says erased: none of it is left, however it was removed.\n"
                                  "One only partly erased stays listed. An object erased while this is ticked drops out\n"
                                  "as it is erased; . and , go on from the object after it, and undo brings the row back."));
    for (auto * edit : {&minIdEdit, &maxIdEdit}) {
        // ids are 64-bit, past what a spin box holds; empty means no bound on that side
        edit->setValidator(new QRegularExpressionValidator(QRegularExpression("\\d{0,20}"), edit));
        edit->setPlaceholderText(tr("any"));
        edit->setMaximumWidth(110);
        edit->setClearButtonEnabled(true);
    }
    minIdEdit.setToolTip(tr("Show only ids from this one up, inclusive. Empty for no lower bound."));
    maxIdEdit.setToolTip(tr("Show only ids up to this one, inclusive. Empty for no upper bound."));
    rerouteButton.setToolTip(tr("Plan the Route again over the objects shown now, starting from where you are.\n"
                                "Objects visited since the list was last rebuilt drop out first when\n"
                                "“hide visited” is on, so this picks up where you left off."));
    progressBar.setTextVisible(false);
    progressBar.setMaximumWidth(140);
    progressBar.hide();
    statusLabel.setWordWrap(true);

    controlLayout.addWidget(&scanButton);
    controlLayout.addWidget(&reassignButton);
    controlLayout.addWidget(&deleteButton);
    controlLayout.addWidget(&magLabel);
    controlLayout.addWidget(&magCombo);
    controlLayout.addStretch();
    controlLayout.addWidget(&progressBar);

    filterLayout.addWidget(&minVoxelsLabel);
    filterLayout.addWidget(&minVoxelsSpin);
    filterLayout.addWidget(&hideKnownCheck);
    filterLayout.addWidget(&hideVisitedCheck);
    filterLayout.addWidget(&hideErasedCheck);
    filterLayout.addWidget(&idRangeLabel);
    filterLayout.addWidget(&minIdEdit);
    filterLayout.addWidget(&idRangeDash);
    filterLayout.addWidget(&maxIdEdit);
    filterLayout.addWidget(&tagLabel);
    filterLayout.addWidget(&tagCombo);
    filterLayout.addStretch();
    filterLayout.addWidget(&rerouteButton);

    table.setModel(&model);
    table.setAllColumnsShowFocus(true);
    table.setContextMenuPolicy(Qt::CustomContextMenu);
    table.setUniformRowHeights(true);// perf hint from the doc, and it matters at this row count
    table.setRootIsDecorated(false);
    /* Several rows can be selected, to erase them together (eraseCurrentEntry). Shift-click
     * and Select All make one range however many rows it spans, and the selected ids are
     * read range by range (selectedRowIds), never as one index per row; resolving them
     * creates no objects. The walk keys move the current row and select only it. */
    table.setSelectionMode(QAbstractItemView::ExtendedSelection);
    table.setSelectionBehavior(QAbstractItemView::SelectRows);
    /* Click a header to sort by it, click again to reverse; the caret says which. Each click
     * sorts once (see ObjectInventoryModel::sort) — rows found afterwards join at the end —
     * which is what lets the keys walk the visible order without it shifting under them.
     * Scan order ascending is the starting point, and the only order new rows never break. */
    table.header()->setSortIndicator(ObjectInventoryModel::Ordinal, Qt::AscendingOrder);
    table.header()->setSortIndicatorShown(true);
    table.header()->setSectionsClickable(true);
    table.setSortingEnabled(true);
    table.setColumnWidth(ObjectInventoryModel::Ordinal, 70);
    table.setColumnWidth(ObjectInventoryModel::Id, 110);
    table.setColumnWidth(ObjectInventoryModel::Voxels, 90);
    table.setColumnWidth(ObjectInventoryModel::Mag1Voxels, 110);
    table.setColumnWidth(ObjectInventoryModel::Sphericity, 80);
    table.setColumnWidth(ObjectInventoryModel::Distance, 80);
    table.setColumnWidth(ObjectInventoryModel::Route, 70);
    table.setColumnWidth(ObjectInventoryModel::Position, 150);

    layout.addLayout(&controlLayout);
    layout.addLayout(&filterLayout);
    layout.addWidget(&table);
    bottomLayout.addWidget(&statusLabel);
    layout.addLayout(&bottomLayout);
    setLayout(&layout);

    jumpAction = contextMenu.addAction(tr("Jump to object"));
    contextMenu.addSeparator();
    markVisitedAction = contextMenu.addAction(tr("Mark as visited"));
    unmarkVisitedAction = contextMenu.addAction(tr("Mark as not visited"));
    markAboveAction = contextMenu.addAction(tr("Mark everything above as visited"));
    contextMenu.addSeparator();
    copyIdsAction = contextMenu.addAction(tr("Copy ID"));
    contextMenu.addSeparator();
    // the buttons' actions, for a right-click that is already on the object
    reassignAction = contextMenu.addAction(tr("Reassign…"));
    eraseAction = contextMenu.addAction(tr("Erase object"));
    contextMenu.setDefaultAction(jumpAction);
    QObject::connect(copyIdsAction, &QAction::triggered, this, &ObjectInventoryView::copyIds);
    QObject::connect(reassignAction, &QAction::triggered, this, &ObjectInventoryView::reassignCurrentEntry);
    QObject::connect(eraseAction, &QAction::triggered, this, &ObjectInventoryView::eraseCurrentEntry);

    QObject::connect(&table, &QTreeView::customContextMenuRequested, this, &ObjectInventoryView::showContextMenu);
    QObject::connect(&table, &QTreeView::doubleClicked, this, [this](const QModelIndex & i) { jumpToRow(i.row()); });
    QObject::connect(table.selectionModel(), &QItemSelectionModel::currentRowChanged, this, [this](const QModelIndex & current) {
        // the object the walk is on, by id and record, for after a rebuild (recordsAppended)
        const auto record = model.recordIndexAt(current.isValid() ? current.row() : -1);
        if (record != objinv::Accumulator::npos) {
            currentId = std::make_pair(model.recordAt(current.row())->id, record);
            resumeRow = -1;
            resumeId.reset();
            droppedWalk.reset();// the walk has moved on
        } else {
            currentId.reset();
        }
        refreshControls();
    });
    // the Erase button counts the rows it would erase
    QObject::connect(table.selectionModel(), &QItemSelectionModel::selectionChanged, this, [this]() { refreshControls(); });
    QObject::connect(&model, &QAbstractItemModel::modelReset, this, [this]() { resumeRow = -1; });// row numbers changed; anchorOn sets it again
    /* A header sort moves every row, the current one with its object, but resumeRow is a bare
     * number: . went to whatever object the sort put there. It follows its object instead,
     * and with none to follow, . starts the new order from the top, as anchorOn does. */
    QObject::connect(&model, &QAbstractItemModel::layoutChanged, this, [this]() {
        if (resumeRow < 0) {
            return;
        }
        resumeRow = resumeId ? model.rowOfRecord(resumeId->second) : -1;
        if (resumeRow < 0) {
            resumeId.reset();
        }
    });
    QObject::connect(&inv, &objinv::Inventory::flagsChanged, this, [this]() { repaintTimer.start(); });
    // Resume turns into Scan, and the status line says the list is out of date
    QObject::connect(&inv, &objinv::Inventory::staleChanged, this, [this]() {
        refreshControls();
        refreshStatus();
    });
    tagCombo.setToolTip(tr("List only objects carrying a tag — the skeleton watershed tags the pieces it cuts — "
                           "or any tag at all. The walk keys then step through just those."));
    tagCombo.setSizeAdjustPolicy(QComboBox::AdjustToContents);
    refreshTagCombo();
    QObject::connect(&tagCombo, static_cast<void(QComboBox::*)(int)>(&QComboBox::currentIndexChanged), this, [this]() { applyFilterFromControls(); });
    tagRefreshTimer.setSingleShot(true);
    tagRefreshTimer.setInterval(0);
    QObject::connect(&inv, &objinv::Inventory::tagsChanged, &tagRefreshTimer, static_cast<void(QTimer::*)()>(&QTimer::start));
    QObject::connect(&tagRefreshTimer, &QTimer::timeout, this, [this]() {
        refreshTagCombo();
        if (model.filter().tag != objinv::Filter::NO_TAG_FILTER) {
            /* which ids pass has changed; keeps the walk's place, and the order: re-sorted
             * (re-planned, under Route) on each undo of a watershed, and each object a
             * Watershed all split, while the walk was going through it */
            applyFilterFromControls(true);
        } else {
            model.repaintRows(0, static_cast<int>(model.shownCount()) - 1);
        }
    });
    QObject::connect(jumpAction, &QAction::triggered, this, [this]() { jumpToRow(currentRow()); });
    // every selected row, or the current one when none is
    const auto markSelected = [this](const bool on) {
        if (selectedRowCount() > 0) {
            for (const auto & range : table.selectionModel()->selection()) {
                for (int row = range.top(); row <= range.bottom(); ++row) {
                    model.markVisited(model.recordIndexAt(row), on);
                }
            }
        } else {
            model.markVisited(model.recordIndexAt(currentRow()), on);
        }
        refreshStatus();
    };
    QObject::connect(markVisitedAction, &QAction::triggered, this, [markSelected]() { markSelected(true); });
    QObject::connect(unmarkVisitedAction, &QAction::triggered, this, [markSelected]() { markSelected(false); });
    QObject::connect(markAboveAction, &QAction::triggered, this, [this]() {
        const auto row = currentRow();
        for (int r = 0; r <= row; ++r) {
            model.markVisited(model.recordIndexAt(r), true);
        }
        emit message(tr("Marked %n object(s) as visited.", "", row + 1));
        refreshStatus();
    });

    QObject::connect(&scanButton, &QPushButton::clicked, this, [this, &inv]() {
        if (inv.state() == objinv::State::Scanning) {
            inv.pause();
        } else if (continuesScan()) {
            inv.resume();
        } else {
            inv.scan(magCombo.currentData().toInt(), this);
        }
    });
    QObject::connect(&reassignButton, &QPushButton::clicked, this, &ObjectInventoryView::reassignCurrentEntry);
    QObject::connect(&deleteButton, &QPushButton::clicked, this, &ObjectInventoryView::eraseCurrentEntry);
    /* Delete and Backspace erase the highlighted object while the list has focus.
     *
     * Scoped to the list rather than the whole pane or the application: in the pane they
     * would take Backspace away from the minimum-size box, and in the viewports Delete
     * already deletes the active node and Backspace a key slice. Cmd+Backspace is the
     * application-wide form, for when focus is in a viewport after pressing . and ,. */
    for (const auto key : {Qt::Key_Delete, Qt::Key_Backspace}) {
        auto * shortcut = new QShortcut(QKeySequence(key), &table, nullptr, nullptr, Qt::WidgetWithChildrenShortcut);
        shortcut->setAutoRepeat(false);
        QObject::connect(shortcut, &QShortcut::activated, this, &ObjectInventoryView::eraseCurrentEntry);
    }
    // Space goes to the highlighted object; see eventFilter()
    table.installEventFilter(this);
    QObject::connect(&magCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() {
        refreshControls();// Resume becomes Scan at another level
        refreshStatus();
    });

    QObject::connect(&minVoxelsSpin, QOverload<int>::of(&QSpinBox::valueChanged), this, [this]() {
        if (minVoxelsSpin.hasFocus()) {
            minVoxelsTimer.start();// a step: wait for the next one
        } else {
            applyFilterFromControls();// set from code or the settings: at once
        }
    });
    QObject::connect(&minVoxelsTimer, &QTimer::timeout, this, [this]() { applyFilterFromControls(); });
    QObject::connect(&minVoxelsSpin, &QSpinBox::editingFinished, this, [this]() {
        if (minVoxelsTimer.isActive()) {// Return or leaving the box: no need to wait
            minVoxelsTimer.stop();
            applyFilterFromControls();
        }
    });
    QObject::connect(&hideKnownCheck, &QCheckBox::toggled, this, [this]() { applyFilterFromControls(); });
    QObject::connect(&hideVisitedCheck, &QCheckBox::toggled, this, [this]() { applyFilterFromControls(); });
    QObject::connect(&hideErasedCheck, &QCheckBox::toggled, this, [this]() { applyFilterFromControls(); });
    QObject::connect(table.header(), &QHeaderView::sortIndicatorChanged, this, [this](const int column) {
        refreshStatus();
        if (column == ObjectInventoryModel::Route && !model.routeNote.isEmpty()) {
            emit message(model.routeNote);
        }
    });
    /* editingFinished also fires on merely leaving the box, and the clear button empties it
     * without finishing an edit at all; both apply only what actually changed, since a
     * rebuild under the Route order re-plans the whole route. */
    const auto idRangeEdited = [this]() {
        if (qMakePair(minIdEdit.text(), maxIdEdit.text()) != appliedIdRange) {
            applyFilterFromControls();
        }
    };
    QObject::connect(&minIdEdit, &QLineEdit::editingFinished, this, idRangeEdited);
    QObject::connect(&maxIdEdit, &QLineEdit::editingFinished, this, idRangeEdited);
    QObject::connect(&minIdEdit, &QLineEdit::textChanged, this, [idRangeEdited](const QString & t) { if (t.isEmpty()) { idRangeEdited(); } });
    QObject::connect(&maxIdEdit, &QLineEdit::textChanged, this, [idRangeEdited](const QString & t) { if (t.isEmpty()) { idRangeEdited(); } });
    QObject::connect(&rerouteButton, &QPushButton::clicked, this, &ObjectInventoryView::rerouteShown);

    QObject::connect(&inv, &objinv::Inventory::recordsAppended, this, [this, &inv](const quint64 first, const quint64 count) {
        /* A rebuild — an undo taking a row away, a scan starting over — would leave the walk
         * at the top. It goes on from the object it was on, wherever that row is now. */
        if (first != 0) {
            model.onAppended(first, count);// at the tail: no row before them moves
            refreshStatus();
            return;
        }
        /* By id, from when the walk last moved: the records have already changed, so the rows
         * would read another object at the old index. */
        std::optional<Anchor> walk;
        if (currentId) {
            const auto now = inv.indexOfId(currentId->first);
            walk = Anchor{now ? *now : currentId->second, now.has_value()};
        } else if (resumeId) {
            const auto now = inv.indexOfId(resumeId->first);
            walk = Anchor{now ? *now : resumeId->second, false};
        }
        model.onAppended(first, count);
        anchorOn(walk, QAbstractItemView::EnsureVisible);
        refreshStatus();
    });
    QObject::connect(&inv, &objinv::Inventory::recordsRevised, this, [this](const quint64 first, const quint64 last) {
        model.onRevised(first, last);
        followErased(first, last);
    });
    QObject::connect(&inv, &objinv::Inventory::stateChanged, this, [this, &inv]() {
        /* Rows are filtered as records arrive, and a record's voxel count keeps growing as
         * later blocks find more of it — so an object first met as a 20-voxel sliver stays
         * filtered out by a 500-voxel minimum even once it has grown to 50 000. Re-filtering
         * on every revision would reshuffle the list under the walk; doing it when a scan
         * stops (finished, paused, stalled) catches every such object, and the rebuild keeps
         * the current row, so . and , carry on from where they were. */
        const auto scanningNow = inv.state() == objinv::State::Scanning;
        if (sawScanning && !scanningNow && minVoxelsSpin.value() > 0) {
            applyFilterFromControls();
        }
        sawScanning = scanningNow;
        refreshControls();
        refreshStatus();
    });
    QObject::connect(&inv, &objinv::Inventory::progressChanged, this, [this](quint64 done, quint64 total, quint64) {
        if (total == 0) {
            progressBar.hide();
            return;
        }
        const auto percent = static_cast<int>(100 * done / total);
        if (percent != progressBar.value()) {
            progressBar.setRange(0, 100);
            progressBar.setValue(percent);
        }
        progressBar.setVisible(objinv::Inventory::singleton().state() == objinv::State::Scanning);
        refreshStatus();
    });
    QObject::connect(&inv, &objinv::Inventory::magOptionsChanged, this, [this]() {
        rebuildMagCombo();
        refreshControls();
        refreshStatus();
    });
    /* The "annotated" marks come from Segmentation, which changes as the user works. Painted
     * over a coalescing timer and only over what is on screen — a blanket repaint here would
     * be the one thing that makes a large table feel slow. */
    QObject::connect(&Segmentation::singleton(), &Segmentation::appendedRow, this, [this]() { repaintTimer.start(); });
    QObject::connect(&Segmentation::singleton(), &Segmentation::removedRow, this, [this]() { repaintTimer.start(); });
    QObject::connect(&Segmentation::singleton(), &Segmentation::resetData, this, [this]() { repaintTimer.start(); });
    repaintTimer.setSingleShot(true);
    repaintTimer.setInterval(400);
    // the skeleton marks are the Inventory's to keep (refreshSkeletonFlags), and arrive as flagsChanged
    QObject::connect(&repaintTimer, &QTimer::timeout, this, [this]() { refreshVisibleRows(); });

    rebuildMagCombo();
    refreshControls();
    refreshStatus();
}

void ObjectInventoryView::showEvent(QShowEvent * event) {
    QWidget::showEvent(event);
    // the magnification choices need probing, which is network work — so it waits until the
    // tab is actually looked at rather than happening on every dataset load
    objinv::Inventory::singleton().ensureProbed();
}

/* Space in the list goes to the highlighted object, as a double-click does: the arrow keys
 * pick a row and Space looks at it, without the mouse. Caught before the list sees it, which
 * would take Space to select the current row. Bare Space only, and not its auto-repeat. */
bool ObjectInventoryView::eventFilter(QObject * watched, QEvent * event) {
    if (watched == &table && event->type() == QEvent::KeyPress) {
        const auto * key = static_cast<QKeyEvent *>(event);
        if (key->key() == Qt::Key_Space && key->modifiers() == Qt::NoModifier) {
            if (!key->isAutoRepeat()) {
                if (model.recordAt(currentRow()) != nullptr) {
                    jumpToRow(currentRow());
                } else {
                    emit message(tr("Go to: highlight an object in the inventory first."));
                }
            }
            return true;
        }
    }
    return QWidget::eventFilter(watched, event);
}

int ObjectInventoryView::currentRow() const {
    return table.currentIndex().isValid() ? table.currentIndex().row() : -1;
}

/* Where the walk is: on the current row's record, or about to go on from resumeRow's. */
std::optional<ObjectInventoryView::Anchor> ObjectInventoryView::anchor() const {
    if (const auto at = model.recordIndexAt(currentRow()); at != objinv::Accumulator::npos) {
        return Anchor{at, true};
    }
    if (const auto next = model.recordIndexAt(resumeRow); next != objinv::Accumulator::npos) {
        return Anchor{next, false};
    }
    return std::nullopt;
}

/* The walk's row: current, and the only row selected. QTreeView::setCurrentIndex() chooses how
 * to select from the keys held at that moment, so Shift+Z could extend the selection and Cmd
 * toggle the row; the selection is put right after it. It is still the call that makes the
 * row current: the view also remembers it there as where Shift+arrow extends from. */
void ObjectInventoryView::selectOnly(const int row) {
    const auto index = model.index(row, ObjectInventoryModel::Id);
    table.setCurrentIndex(index);
    if (selectedRowCount() != 1 || !table.selectionModel()->isRowSelected(row, {})) {
        table.selectionModel()->select(index, QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
    }
}

/* After the rows were rebuilt. On the record's row if the walk was on it and it is shown.
 * Otherwise no row is current, and the next . goes to the first row after where the record
 * was in scan order, and , to the one before — not one past it, which skipped an object you
 * had never been to whenever a filter hid the one you were on. In any other order there is
 * no "after" for a row it does not show, so . starts that order from the top. */
void ObjectInventoryView::anchorOn(const std::optional<Anchor> & at, const QAbstractItemView::ScrollHint hint) {
    resumeRow = -1;
    resumeId.reset();
    droppedWalk.reset();
    /* No current row from here on. The model reset cleared the selection and the current row
     * without a signal, and setCurrentIndex({}) on an invalid one sends none either, so the
     * Erase button went on counting rows no longer selected, and currentId re-anchored the
     * next rebuild on the old object instead of resumeId. */
    const auto noCurrentRow = [this](){
        table.setCurrentIndex({});
        currentId.reset();
        refreshControls();
    };
    if (!at) {
        noCurrentRow();
        return;
    }
    if (const auto row = model.rowOfRecord(at->record); row >= 0 && at->on) {
        selectOnly(row);
        table.scrollTo(model.index(row, 0), hint);
        return;
    }
    noCurrentRow();
    resumeRow = model.resumeRowAfter(at->record);
    if (const auto * next = model.recordAt(resumeRow)) {
        resumeId = std::make_pair(next->id, model.recordIndexAt(resumeRow));
    }
    if (resumeRow >= 0 && resumeRow < model.rowCount()) {
        table.scrollTo(model.index(resumeRow, 0), hint);
    } else if (resumeRow < 0) {
        table.scrollToTop();
    }
}

/* "hide erased" hides an object an edit leaves none of as the edit lands. It used to wait for
 * the next filter change or Re-route, so erased rows stayed listed after an erase. Only their
 * rows go, not the whole list: the other rows keep their place, selection and scroll. When the
 * walk was on one, no row is current and . goes on from the row that came after it, in any
 * order — a rebuild knows that only for scan order. An undo that gives the object its voxels
 * back brings its row back where it was, and the walk back onto it if it was there and has not
 * moved since, so erase and undo leave the list as it was. */
void ObjectInventoryView::followErased(const std::size_t first, const std::size_t last) {
    if (!model.filter().hideErased) {
        return;
    }
    if (const auto erased = model.erasedRowsIn(first, last); !erased.empty()) {
        const auto dropping = [&erased](const int row){ return std::binary_search(std::begin(erased), std::end(erased), row); };
        const auto cur = currentRow();
        const bool onErased = cur >= 0 && dropping(cur);
        const bool between = cur < 0 && resumeRow >= 0;// no row current: . goes to resumeRow
        auto next = resumeId;// none with resumeRow past the last row
        if (onErased || (between && dropping(resumeRow))) {
            // the first row after it that stays
            int row = onErased ? cur + 1 : resumeRow;
            while (row < model.rowCount() && dropping(row)) {
                ++row;
            }
            next.reset();
            if (const auto * r = model.recordAt(row)) {
                next = std::make_pair(r->id, model.recordIndexAt(row));
            }
        }
        std::optional<std::uint64_t> wasOn;
        if (const auto * r = onErased ? model.recordAt(cur) : nullptr) {
            wasOn = r->id;
        }
        // removing the current row makes a neighbor current (QItemSelectionModel), which moves the walk: put right below
        model.dropRows(erased);
        if (onErased || between) {
            if (onErased) {
                table.selectionModel()->setCurrentIndex({}, QItemSelectionModel::NoUpdate);// other selected rows stay selected
                currentId.reset();
            }
            resumeId = next;
            resumeRow = next ? model.rowOfRecord(next->second) : model.rowCount();
            if (resumeRow < 0) {
                resumeRow = model.rowCount();
                resumeId.reset();
            }
            if (wasOn) {
                droppedWalk = DroppedWalk{*wasOn, resumeId};
            }
        }
        refreshControls();
        refreshStatus();
    }
    if (model.restoreDropped(first, last)) {
        if (currentRow() < 0 && resumeRow >= 0) {
            if (droppedWalk && droppedWalk->next == resumeId) {
                if (const auto at = objinv::Inventory::singleton().indexOfId(droppedWalk->id)) {
                    if (const auto row = model.rowOfRecord(*at); row >= 0) {
                        selectOnly(row);// clears resumeRow and droppedWalk (currentRowChanged)
                        refreshStatus();
                        return;
                    }
                }
            }
            resumeRow = resumeId ? model.rowOfRecord(resumeId->second) : model.rowCount();
            if (resumeRow < 0) {
                resumeRow = model.rowCount();
                resumeId.reset();
            }
        }
        refreshControls();
        refreshStatus();
    }
}

void ObjectInventoryView::applyFilterFromControls(const bool keepOrder) {
    // hold on to where the walk was, so raising the minimum does not send it back to the top
    const auto walk = anchor();
    objinv::Filter f;
    f.minVoxels = static_cast<std::uint64_t>(minVoxelsSpin.value());
    f.hideKnown = hideKnownCheck.isChecked();
    f.hideVisited = hideVisitedCheck.isChecked();
    f.hideErased = hideErasedCheck.isChecked();
    bool ok = false;
    if (const auto lo = minIdEdit.text().toULongLong(&ok); ok) {
        f.minId = lo;
    }
    if (const auto hi = maxIdEdit.text().toULongLong(&ok); ok) {
        f.maxId = hi;
    }
    appliedIdRange = {minIdEdit.text(), maxIdEdit.text()};
    const auto tagChoice = tagCombo.currentData();
    if (tagChoice.typeId() == QMetaType::QString) {
        // a tag nobody carries interns to 0, which would mean "no filter": show nothing instead
        const auto id = objinv::Inventory::singleton().tagIdOf(tagChoice.toString());
        f.tag = id != 0 ? id : objinv::Filter::ANY_TAG - 1;
    } else if (tagChoice.toInt() == 1) {
        f.tag = objinv::Filter::ANY_TAG;
    }
    model.setFilter(f, keepOrder);
    anchorOn(walk, QAbstractItemView::PositionAtCenter);
    refreshStatus();
}

/* The tag filter's choices: none, any tag, then each tag some id carries now. Rebuilt when
 * tags change, keeping the choice by name; a tag nobody carries any more stays listed while
 * it is the one chosen, rather than the filter jumping somewhere on its own. */
void ObjectInventoryView::refreshTagCombo() {
    const auto previous = tagCombo.currentData();
    auto names = objinv::Inventory::singleton().tagsInUse();
    if (previous.typeId() == QMetaType::QString && !names.contains(previous.toString())) {
        names << previous.toString();
    }
    const QSignalBlocker blocker(tagCombo);
    tagCombo.clear();
    tagCombo.addItem(tr("all objects"), 0);
    tagCombo.addItem(tr("any tag"), 1);
    for (const auto & name : names) {
        tagCombo.addItem(name, name);
    }
    const auto at = tagCombo.findData(previous);
    tagCombo.setCurrentIndex(at >= 0 ? at : 0);
    tagCombo.setEnabled(tagCombo.count() > 2 || tagCombo.currentIndex() != 0);
}

void ObjectInventoryView::refreshMag1Column() {
    const bool hide = objinv::Inventory::singleton().scanMag() == 1;
    if (table.isColumnHidden(ObjectInventoryModel::Mag1Voxels) == hide) {
        return;
    }
    table.setColumnHidden(ObjectInventoryModel::Mag1Voxels, hide);
    if (hide && table.header()->sortIndicatorSection() == ObjectInventoryModel::Mag1Voxels) {
        // the same order at 1×, so only the arrow moves; the rows are not sorted again
        const QSignalBlocker blocker(table.header());
        table.header()->setSortIndicator(ObjectInventoryModel::Voxels, table.header()->sortIndicatorOrder());
    }
}

void ObjectInventoryView::rerouteShown() {
    const auto walk = anchor();
    {
        // the model sorts below; letting the header ask too would plan the route twice
        const QSignalBlocker blocker(table.header());
        table.header()->setSortIndicator(ObjectInventoryModel::Route, Qt::AscendingOrder);
    }
    table.header()->viewport()->update();
    model.reroute();
    // stay on the object you are on if it is still listed; otherwise . starts the new route
    anchorOn(walk, QAbstractItemView::PositionAtCenter);
    refreshStatus();
    if (!model.routeNote.isEmpty()) {
        emit message(model.routeNote);
    }
}

void ObjectInventoryView::rebuildMagCombo() {
    const auto & inv = objinv::Inventory::singleton();
    const auto previous = magCombo.currentData().toInt();
    QSignalBlocker blocker{magCombo};
    magCombo.clear();
    magCombo.addItem(tr("auto"), 0);
    auto options = inv.magOptions();
    std::sort(std::begin(options), std::end(options),
              [](const objinv::MagOption & a, const objinv::MagOption & b) { return a.mag < b.mag; });
    for (const auto & option : options) {
        // every declared level is offered. A sparse segmentation can have nothing at any
        // sampled block and still be full of objects, so "not sampled" is a note, not a bar.
        const auto label = option.sampled
                ? tr("%1× — %2 blocks, about %3 MB")
                  .arg(option.mag).arg(option.cubes).arg(option.estBytes / (1024 * 1024))
                : tr("%1× — %2 blocks, about %3 MB (nothing at the sampled blocks)")
                  .arg(option.mag).arg(option.cubes).arg(option.estBytes / (1024 * 1024));
        magCombo.addItem(label, option.mag);
    }
    const auto restore = magCombo.findData(previous);
    magCombo.setCurrentIndex(restore >= 0 ? restore : 0);
    /* Its items are long ("2× — 1520 blocks, about 380 MB"), and sized to them the combo
     * alone held the Annotation window at over 380 pixels. Sized to a few characters it can
     * shrink, takes whatever its line has to spare (FlowLayout gives the slack to an
     * expanding item), and the list it drops down is still wide enough to read. */
    magCombo.setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    magCombo.setMinimumContentsLength(6);
    magCombo.setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    magCombo.view()->setMinimumWidth(magCombo.view()->sizeHintForColumn(0) + 2 * magCombo.view()->frameWidth() + 8);
}

bool ObjectInventoryView::continuesScan() const {
    const auto & inv = objinv::Inventory::singleton();
    if (!inv.resumable()) {
        return false;
    }
    const auto wanted = magCombo.currentData().toInt();
    return (wanted != 0 ? wanted : inv.autoMag()) == inv.scanMag();
}

void ObjectInventoryView::refreshControls() {
    const auto & inv = objinv::Inventory::singleton();
    const auto scanning = inv.state() == objinv::State::Scanning;
    const auto probing = inv.state() == objinv::State::Probing;
    const auto usable = inv.state() != objinv::State::Unsupported;
    // unsweepable is no reason to disable it: Scan then lists what the annotation painted
    scanButton.setText(scanning ? tr("Pause") : probing ? tr("Checking…") : continuesScan() ? tr("Resume") : tr("Scan"));
    scanButton.setEnabled(!probing);
    const auto selected = selectedRowCount();
    deleteButton.setText(selected > 1 ? tr("Erase %n objects", "", static_cast<int>(selected)) : tr("Erase object"));
    deleteButton.setEnabled(!scanning && (table.currentIndex().isValid() || selected != 0));
    reassignButton.setEnabled(deleteButton.isEnabled());
    magCombo.setEnabled(usable && !scanning);
    progressBar.setVisible(scanning);
    if (scanning && progressBar.maximum() == 0) {
        progressBar.setRange(0, 100);
        progressBar.setValue(0);
    }
}

void ObjectInventoryView::refreshStatus() {
    /* Here because every change to the list ends here: one loaded, started over or scanned at
     * another level, and the header state restored from the last session (loadSettings). */
    refreshMag1Column();
    auto line = objinv::Inventory::singleton().statusLine();
    const auto shown = model.shownCount();
    const auto held = objinv::Inventory::singleton().records().size();
    if (shown != held) {
        line += tr(" · %1 shown").arg(shown);
    }
    const auto seen = model.visitedCount();
    if (seen != 0) {
        line += tr(" · %1 visited").arg(seen);
    }
    if (model.orderIsStale()) {
        line += tr(" · newly found objects are at the end; click the column header to re-sort");
    }
    statusLabel.setText(line);
}

void ObjectInventoryView::refreshVisibleRows() {
    if (model.rowCount() == 0) {
        return;
    }
    const auto top = table.indexAt(table.viewport()->rect().topLeft());
    const auto bottom = table.indexAt(table.viewport()->rect().bottomLeft());
    const auto first = top.isValid() ? top.row() : 0;
    const auto last = bottom.isValid() ? bottom.row() : std::min(model.rowCount() - 1, first + 60);
    if (last >= first) {
        model.repaintRows(first, last);
    }
    refreshStatus();
}

std::size_t ObjectInventoryView::selectedRowCount() const {
    std::size_t rows = 0;
    for (const auto & range : table.selectionModel()->selection()) {
        rows += static_cast<std::size_t>(range.bottom() - range.top() + 1);
    }
    return rows;
}

std::vector<quint64> ObjectInventoryView::selectedRowIds() const {
    std::vector<std::pair<int, quint64>> rows;
    for (const auto & range : table.selectionModel()->selection()) {
        for (int row = range.top(); row <= range.bottom(); ++row) {
            if (const auto * record = model.recordAt(row)) {
                rows.emplace_back(row, record->id);
            }
        }
    }
    std::sort(std::begin(rows), std::end(rows));// ranges come in the order they were selected
    std::vector<quint64> ids;
    ids.reserve(rows.size());
    std::unordered_set<quint64> seen;
    for (const auto & row : rows) {
        if (seen.insert(row.second).second) {
            ids.push_back(row.second);
        }
    }
    return ids;
}

void ObjectInventoryView::showContextMenu(const QPoint & pos) {
    const auto row = currentRow();
    const auto have = row >= 0 && model.recordAt(row) != nullptr;
    const auto selected = selectedRowCount();
    // what the mark actions act on when they act on one row: the selected one, else the current one
    const auto markRow = selected == 1 ? table.selectionModel()->selection().first().top() : row;
    const auto markHave = markRow >= 0 && model.recordAt(markRow) != nullptr;
    // enabled by pointer, not by position in the menu, so inserting an item cannot break this
    jumpAction->setEnabled(have);
    markVisitedAction->setEnabled(selected > 1 || (markHave && !model.visitedAt(markRow)));
    unmarkVisitedAction->setEnabled(selected > 1 || (markHave && model.visitedAt(markRow)));
    markAboveAction->setEnabled(have);
    const auto ids = idsToActOn();
    copyIdsAction->setText(ids.size() > 1 ? tr("Copy %n IDs", "", static_cast<int>(ids.size())) : tr("Copy ID"));
    copyIdsAction->setEnabled(!ids.empty());
    refreshControls();// the Erase button's text and state, which the menu's entries follow
    reassignAction->setEnabled(reassignButton.isEnabled());
    // shown with the key that does the same in the list; text after a tab is only a label, not a shortcut
    eraseAction->setText(deleteButton.text() + '\t' + QKeySequence(Qt::Key_Backspace).toString(QKeySequence::NativeText));
    eraseAction->setEnabled(deleteButton.isEnabled());
    contextMenu.exec(table.viewport()->mapToGlobal(pos));
}

std::vector<quint64> ObjectInventoryView::idsToActOn() const {
    auto ids = selectedRowCount() > 0 ? selectedRowIds() : std::vector<quint64>{};
    if (ids.empty()) {
        if (const auto * record = model.recordAt(currentRow())) {
            ids = {record->id};
        }
    }
    return ids;
}

// one id per line, in list order, to paste into a note, a script or the Reassign… box
void ObjectInventoryView::copyIds() {
    QStringList lines;
    for (const auto id : idsToActOn()) {
        lines << QString::number(id);
    }
    if (!lines.isEmpty()) {
        QGuiApplication::clipboard()->setText(lines.join('\n'));
        emit message(tr("Copied %n ID(s).", "", static_cast<int>(lines.size())));
    }
}

/* Erase the object on the current row.
 *
 * Reached from the button and from an application-wide shortcut, so that the false-positive
 * loop — press . to go to the next object, look, erase it if it is not real — never needs the
 * mouse. Focus is in a viewport for that whole loop, which is why the key is not scoped to
 * this list: it acts on the row the list is on, which is the row . and , moved to.
 *
 * Still asks first, with Erase as the default button, so the keyboard path is the shortcut
 * then Return. It is a chord rather than a bare key, it is confirmed, and it is one undo
 * step — three separate chances to stop a stray keypress taking an object with it. */
void ObjectInventoryView::eraseCurrentEntry() {
    /* The selected rows, however many: all of them, in one step. Several only come from the
     * list's own Delete, Backspace and button in practice — the walk keys leave a single row
     * selected — and several still default to Cancel (confirmAndErase), so a stray Select All
     * and Delete then Return takes nothing.
     *
     * One selected row is that row, not the current one: after ⌘-clicking rows out of a
     * selection the current row is the last one clicked, which is no longer selected. Only
     * with nothing selected does the current row stand in. */
    if (selectedRowCount() > 0) {
        const auto ids = selectedRowIds();
        if (!ids.empty()) {
            confirmAndErase(ids);
            return;
        }
    }
    const auto * record = model.recordAt(currentRow());
    if (record == nullptr) {
        emit message(tr("Erase: select an object in the inventory first, or move to one with . and ,"));
        return;
    }
    confirmAndErase({record->id});
}

/* Erase what is selected in the segmentation: Backspace in a viewport.
 *
 * The selection rather than the current row, because an object picked by clicking it in a
 * viewport never moves the list, so ⌘⌫ would erase whatever row the list was last on. When
 * the selection came from the list (. and , or z), the two are the same object anyway.
 *
 * Every label of every selected object: a merged object draws as one, and erasing only the
 * label a stroke would write would leave the rest of it on screen. The labels need rows,
 * because a row's box is what the erase walks; the question names any that have none.
 *
 * A bare key, unlike ⌘⌫, so the question matters more: it names the labels and counts the
 * voxels, and Return erases. Delete (fn+⌫ on a Mac) is still node deletion in the viewports. */
void ObjectInventoryView::eraseSelectedObjects() {
    auto & inv = objinv::Inventory::singleton();
    const auto selected = Segmentation::singleton().selectedSubobjectIds();
    const auto background = Segmentation::singleton().getBackgroundId();
    std::vector<quint64> listed, notListed;
    for (const auto id : selected) {
        if (id == background) {
            continue;
        }
        (inv.indexOfId(id) ? listed : notListed).push_back(id);
    }
    if (listed.empty() && notListed.empty()) {
        emit message(tr("Erase: nothing is selected."));
        return;
    }
    if (listed.empty()) {
        const auto ids = idList(notListed);
        emit message(inv.records().empty() ? tr("Erase: scan in Annotation ▸ Inventory first — its list gives the extent to erase.")
                     : !inv.complete()     ? tr("Erase: %1 is not in the inventory list yet — let the scan finish.").arg(ids)
                     : inv.scanMag() > 1   ? tr("Erase: %1 is not in the inventory list, so its extent is not known. A finer scan may list it.").arg(ids)
                                           : tr("Erase: %1 is not in the inventory list; the scan found none of its voxels.").arg(ids));
        return;
    }
    confirmAndErase(listed, notListed);
}

void ObjectInventoryView::confirmAndErase(const std::vector<quint64> & ids, const std::vector<quint64> & notListed) {
    auto & inv = objinv::Inventory::singleton();
    if (inv.state() == objinv::State::Scanning) {
        emit message(tr("Erase: pause the inventory scan first."));
        return;
    }
    std::uint64_t voxels = 0;
    for (const auto id : ids) {
        if (const auto at = inv.indexOfId(id)) {
            voxels += inv.records()[*at].voxels;
        }
    }
    QMessageBox ask{QMessageBox::Question, tr("Erase object"),
                    ids.size() == 1 ? tr("Set every voxel of object %1 to background?").arg(ids.front())
                                    : tr("Set every voxel of these %n labels to background?", "", static_cast<int>(ids.size())),
                    QMessageBox::Cancel, this};
    QStringList detail;
    if (ids.size() > 1) {
        detail << idList(ids) + ".";
    }
    detail << tr("About %1 voxels at the scanned magnification. This is one undo step.").arg(voxels);
    if (!notListed.empty()) {
        detail << tr("Not in the inventory list, so left as they are: %1.").arg(idList(notListed));
    }
    ask.setInformativeText(detail.join("\n\n"));
    auto * erase = ask.addButton(tr("Erase"), QMessageBox::DestructiveRole);
    /* Return erases one label, so the false-positive loop stays a key and Return. Several
     * are a merged object, which in Merge Tracing can be a whole traced cell, reached by
     * Backspace from a habit of deleting nodes with it: Return keeps them. So does one
     * listed label when others of the object are not listed, because Erase would then leave
     * part of what is selected. */
    if (ids.size() == 1 && notListed.empty()) {
        ask.setDefaultButton(erase);
    } else {
        ask.setDefaultButton(QMessageBox::Cancel);
    }
    ask.setEscapeButton(QMessageBox::Cancel);
    ask.exec();
    if (ask.clickedButton() == erase) {
        inv.eraseObjects(ids, this);
        refreshVisibleRows();
    }
}

/* Reassign: Erase's walk, writing another id instead of background.
 *
 * For a piece of one object that the segmentation gave an id of its own: go to it with . and
 * , (or select its row), click the object it belongs to in a viewport, then Reassign and
 * Return. The id clicked is filled in, because jumping to a row selects that row's object, so
 * any other selected object was picked on purpose. With nothing else selected the box starts
 * empty. The dialog says what the id is: an object in the list and its size, or one the list
 * does not have. Background is refused, since Erase does that. */
void ObjectInventoryView::reassignCurrentEntry() {
    std::vector<quint64> ids;
    if (selectedRowCount() > 0) {
        ids = selectedRowIds();
    }
    if (ids.empty()) {
        if (const auto * record = model.recordAt(currentRow())) {
            ids = {record->id};
        }
    }
    if (ids.empty()) {
        emit message(tr("Reassign: select an object in the inventory first, or move to one with . and ,"));
        return;
    }
    auto & inv = objinv::Inventory::singleton();
    if (inv.state() == objinv::State::Scanning) {
        emit message(tr("Reassign: pause the inventory scan first."));
        return;
    }
    std::uint64_t voxels = 0;
    for (const auto id : ids) {
        if (const auto at = inv.indexOfId(id)) {
            voxels += inv.records()[*at].voxels;
        }
    }
    const auto background = Segmentation::singleton().getBackgroundId();
    const auto own = [&ids](const quint64 id){ return std::find(std::begin(ids), std::end(ids), id) != std::end(ids); };
    std::vector<std::uint64_t> picked;// selected in the segmentation, other than these rows and background
    for (const auto id : Segmentation::singleton().selectedSubobjectIds()) {
        if (id != background && !own(id)) {
            picked.push_back(id);
        }
    }

    QDialog dialog(this);
    dialog.setWindowTitle(tr("Reassign object"));
    QVBoxLayout box(&dialog);
    QLabel prompt(ids.size() == 1 ? tr("Give every voxel of object %1 the id:").arg(ids.front())
                                  : tr("Give every voxel of these %n labels the id:", "", static_cast<int>(ids.size())));
    QLineEdit idEdit;
    idEdit.setValidator(new QRegularExpressionValidator(QRegularExpression("\\d{0,20}"), &idEdit));
    idEdit.setPlaceholderText(tr("object id"));
    if (picked.size() == 1) {
        idEdit.setText(QString::number(picked.front()));
        idEdit.selectAll();
    }
    QLabel about;
    about.setWordWrap(true);
    QStringList detail;
    if (ids.size() > 1) {
        detail << idList(ids) + ".";
    }
    detail << tr("About %1 voxels at the scanned magnification. This is one undo step.").arg(voxels);
    QLabel note(detail.join("\n\n"));
    note.setWordWrap(true);
    QDialogButtonBox buttons;
    auto * reassign = buttons.addButton(tr("Reassign"), QDialogButtonBox::AcceptRole);
    buttons.addButton(QDialogButtonBox::Cancel);
    reassign->setDefault(true);
    box.addWidget(&prompt);
    box.addWidget(&idEdit);
    box.addWidget(&about);
    box.addWidget(&note);
    box.addWidget(&buttons);
    QObject::connect(&buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    QObject::connect(&buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    quint64 to = 0;
    const auto check = [&](){
        bool ok = false;
        to = idEdit.text().toULongLong(&ok);
        QString text;
        if (idEdit.text().isEmpty()) {
            ok = false;
        } else if (!ok) {
            text = tr("Not an id: past the largest a label can have.");
        } else if (to == background) {
            ok = false;
            text = tr("That is the background. Use Erase to clear the object instead.");
        } else if (ids.size() == 1 && to == ids.front()) {
            ok = false;
            text = tr("That is this object's own id.");
        } else {
            const auto at = inv.indexOfId(to);
            text = at ? tr("It joins object %1, listed at about %2 voxels.").arg(to).arg(inv.records()[*at].voxels)
                      : tr("No object %1 in the inventory list: the voxels make it.").arg(to);
            if (own(to)) {
                text += " " + tr("%1 is one of the selected labels, so it stays as it is and the others join it.").arg(to);
            }
        }
        about.setText(text);
        reassign->setEnabled(ok);
    };
    QObject::connect(&idEdit, &QLineEdit::textChanged, &dialog, check);
    check();
    idEdit.setFocus();
    if (dialog.exec() != QDialog::Accepted || !reassign->isEnabled()) {
        return;
    }
    inv.reassignObjects(ids, to, this);
    refreshVisibleRows();
}

void ObjectInventoryView::jumpToNextEntry(const bool forward) {
    auto & inv = objinv::Inventory::singleton();
    if (inv.state() == objinv::State::Unsupported) {
        emit message(tr("No object inventory here: %1").arg(inv.detail()));
        return;
    }
    if (inv.records().empty()) {
        emit message(inv.state() == objinv::State::Scanning
                     ? tr("Scanning at %1× — %2 of %3 blocks, nothing found yet")
                       .arg(inv.scanMag()).arg(inv.cubesDone()).arg(inv.cubesTotal())
                     : tr("No object inventory yet — build one in Annotation ▸ Inventory"));
        return;
    }
    if (model.rowCount() == 0) {
        emit message(tr("All %n object(s) are filtered out — lower the minimum size or clear a filter.",
                        "", static_cast<int>(inv.records().size())));
        return;
    }
    auto from = currentRow();
    if (from < 0 && resumeRow >= 0) {
        // between rows (anchorOn): . goes to resumeRow itself, , to the one before it
        if (forward ? resumeRow >= model.rowCount() : resumeRow == 0) {
            emit message(forward ? tr("End of the inventory — %1 shown of %2.").arg(model.shownCount()).arg(inv.records().size())
                                 : tr("Start of the inventory — %1 shown of %2.").arg(model.shownCount()).arg(inv.records().size()));
            return;
        }
        jumpToRow(forward ? resumeRow : std::min(resumeRow, model.rowCount()) - 1);
        return;
    }
    const auto to = objinv::step(from, model.rowCount(), forward);
    if (to < 0) {
        return;
    }
    if (to == from && (forward ? from == model.rowCount() - 1 : from == 0)) {
        emit message(forward
                     ? tr("End of the inventory — %1 shown of %2. Lower the minimum size for more.")
                       .arg(model.shownCount()).arg(inv.records().size())
                     : tr("Start of the inventory — %1 shown of %2.")
                       .arg(model.shownCount()).arg(inv.records().size()));
        return;
    }
    jumpToRow(to);
}

/* Starts downloading the blocks of the next stops while the user looks at this one, so
 * the next . or , lands on data that is already in memory. Two ahead, in the direction the
 * list is being walked: one is what the next keypress needs, the second covers a quick
 * double press. Bounded by the payload cache's budget like everything else it holds. */
void ObjectInventoryView::prefetchAfter(const int row) {
    std::vector<Coordinate> ahead;
    for (int k = 1; k <= PREFETCH_AHEAD; ++k) {
        const auto * next = model.recordAt(walkingForward ? row + k : row - k);
        if (next == nullptr) {
            break;
        }
        ahead.push_back(Coordinate(next->rep[0], next->rep[1], next->rep[2]));
    }
    Loader::Controller::singleton().prefetch(ahead);
}

void ObjectInventoryView::jumpToRow(const int row) {
    const auto * found = model.recordAt(row);
    if (found == nullptr) {
        return;
    }
    // the way the list is being walked, for fetching ahead (see prefetchAfter)
    const auto previous = currentRow();
    if (previous >= 0 && previous != row) {
        walkingForward = row > previous;
    }
    /* Taken by value. The sweep appends to that vector from the event loop, and what
     * follows moves the crosshair and loads blocks — holding a pointer into a container
     * that can reallocate underneath is the one mistake worth pre-empting here. */
    const auto record = *found;
    const auto position = positionOf(record);
    auto & seg = Segmentation::singleton();
    seg.clearObjectSelection();
    /* Selected before moving, so the object is already coloured as the new blocks arrive.
     *
     * The branch matters: selectMergedObjectFromSubObject() sets the object's location as a
     * side effect, which for an object the user has already been painting would replace the
     * spot they last worked at with this sweep's coarse estimate. For an id that has no
     * object yet there is nothing to lose and one gets created — the same thing clicking
     * that voxel would have done, and the only place in this feature that creates anything. */
    if (const auto objectIndex = seg.objectIndexOfSubobject(record.id)) {
        seg.selectObject(*objectIndex);
    } else {
        seg.selectMergedObjectFromSubObject(record.id, position);
    }
    /* Instant, not animated.
     *
     * setPositionWithRecentering() hands over to Remote::process(), which only teleports
     * past roughly half a supercube — 448 voxels at magnification 1 — and animates anything
     * closer. Stepping through a list is the one case where that is pure delay: you already
     * know where you are going, and neighbouring entries in scan order are usually near
     * each other, which is exactly the range that animates. This is what jumpToNode() does. */
    state->viewer->setPosition(position, USERMOVE_NEUTRAL);

    /* Marked, but the row is not re-filtered away underneath the cursor even when "hide
     * visited" is on — it disappears at the next rebuild instead. Having the row you are
     * looking at vanish as you arrive at it would be disorienting. */
    prefetchAfter(row);
    model.markVisited(model.recordIndexAt(row), true);
    if (row != currentRow()) {// Space and Jump on the current row leave a selection of several alone
        selectOnly(row);
    }
    table.scrollTo(model.index(row, 0), QAbstractItemView::PositionAtCenter);
    emit message(tr("Object %1 — %2 voxels — %3 of %4 shown")
                 .arg(record.id).arg(record.voxels).arg(row + 1).arg(model.shownCount()));
    refreshStatus();
}

void ObjectInventoryView::loadSettings() {
    QSettings settings;
    settings.beginGroup(OBJECT_INVENTORY_TAB);
    minVoxelsSpin.setValue(settings.value(INVENTORY_MIN_VOXELS, 0).toInt());
    hideKnownCheck.setChecked(settings.value(INVENTORY_HIDE_KNOWN, false).toBool());
    hideVisitedCheck.setChecked(settings.value(INVENTORY_HIDE_VISITED, false).toBool());
    hideErasedCheck.setChecked(settings.value(INVENTORY_HIDE_ERASED, false).toBool());
    // the header state carries the sort column and direction; keyed afresh whenever a column
    // is added, since a saved state describes the table as it was
    const auto header = settings.value(INVENTORY_HEADER_V5).toByteArray();
    if (!header.isEmpty()) {
        table.header()->restoreState(header);
    }
    settings.endGroup();
    applyFilterFromControls();
}

void ObjectInventoryView::saveSettings() {
    QSettings settings;
    settings.beginGroup(OBJECT_INVENTORY_TAB);
    settings.setValue(INVENTORY_MIN_VOXELS, minVoxelsSpin.value());
    settings.setValue(INVENTORY_HIDE_KNOWN, hideKnownCheck.isChecked());
    settings.setValue(INVENTORY_HIDE_VISITED, hideVisitedCheck.isChecked());
    settings.setValue(INVENTORY_HIDE_ERASED, hideErasedCheck.isChecked());
    settings.setValue(INVENTORY_HEADER_V5, table.header()->saveState());
    settings.endGroup();
}

QByteArray ObjectInventoryView::stateJson() const {
    return objinv::Inventory::singleton().stateJson();
}

void ObjectInventoryView::importStateJson(const QByteArray & json, const bool merge) {
    objinv::Inventory::singleton().importStateJson(json, merge);
    refreshStatus();
}
