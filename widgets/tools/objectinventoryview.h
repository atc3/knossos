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

/* The Inventory tab: what the background sweep found, and the keys that walk it.
 *
 * This is a separate table from the Segmentation tab's on purpose. That model indexes
 * Segmentation::objects directly, row by object index, and its selection machinery is built
 * on that identity; a sweep produces hundreds of thousands of *subobject* ids, most of which
 * have no object at all, and materialising one each would be catastrophic — looking an id up
 * in Segmentation creates it. So nothing here resolves an id except the jump itself, one id
 * per keypress, which is exactly what clicking that voxel would have done.
 *
 * The selection flow is one-way, inventory row to Segmentation, and this widget subscribes
 * to none of Segmentation's selection signals. The Segmentation tab guards its own
 * two-way sync with re-entrancy flags; not joining that conversation is simpler and also
 * more honest, since several inventory rows can belong to one merged object. */

#include "segmentation/objectinventory.h"
#include "widgets/flowlayout.h"
#include "widgets/tools/inventoryfilter.h"

#include <QAbstractTableModel>
#include <QCheckBox>
#include <QComboBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QProgressBar>
#include <QPushButton>
#include <QSpinBox>
#include <QTimer>
#include <QTreeView>
#include <QVBoxLayout>
#include <QShowEvent>
#include <QWidget>

#include <cstdint>
#include <optional>
#include <unordered_map>
#include <vector>

class ObjectInventoryView;

class ObjectInventoryModel : public QAbstractTableModel {
    Q_OBJECT
    friend class ObjectInventoryView;
public:
    enum Column { Ordinal, Id, Voxels, Mag1Voxels, Sphericity, Distance, Route, Position, Tag, StateCol, ColumnCount };

    explicit ObjectInventoryModel(QObject * parent = nullptr);
    int rowCount(const QModelIndex & = {}) const override;
    int columnCount(const QModelIndex & = {}) const override;
    QVariant headerData(int section, Qt::Orientation, int role) const override;
    QVariant data(const QModelIndex &, int role = Qt::DisplayRole) const override;

    const objinv::Record * recordAt(int row) const;
    std::size_t recordIndexAt(int row) const;
    int rowOfRecord(std::size_t recordIndex) const;// -1 if the filter hides it
    /* Where a walk that was on a record the filter now hides goes on from: the first row
     * after it, in scan order (rows.size() if none is). -1 in any other order, which has no
     * "after" for a row it does not show, so the walk starts that order from the top. */
    int resumeRowAfter(std::size_t recordIndex) const;
    bool visitedAt(int row) const;
    void markVisited(std::size_t recordIndex, bool);

    void setFilter(const objinv::Filter &, bool keepOrder = false);
    const objinv::Filter & filter() const { return activeFilter; }
    /* Sorts by a column, from a click on its header. A one-off: rows found afterwards are
     * appended at the end rather than slotted in, because re-sorting on every batch would
     * renumber the list under a walk in progress — the one thing the navigation keys cannot
     * tolerate. Clicking the header again re-sorts, taking them in. */
    void sort(int column, Qt::SortOrder order) override;
    std::size_t shownCount() const { return rows.size(); }
    std::size_t visitedCount() const;
    bool orderIsStale() const { return staleUnderOrder; }

    /* With keepOrder, a rebuild the data asked for (a row taken away by undo, say) keeps
     * rows in the order they had, with any new ones after them, as appending does: re-sorting
     * would renumber the list under a walk, and under Route plan it again from wherever the
     * view is. */
    void rebuild(bool keepOrder = false);
    /* Re-plans the route over the rows the filter shows now, from where the view is now,
     * re-filtering first so objects marked visited since the last rebuild drop out. */
    void reroute();
    // repaint a row range, for values that go stale without the row set changing
    void repaintRows(int first, int last);
    void onAppended(std::size_t first, std::size_t count);
    void onRevised(std::size_t first, std::size_t last);
    /* With "hide erased" on: the rows, ascending, of records in [first, last] an edit has left
     * none of. onRevised() does not take them out itself: the view first moves the walk off them. */
    std::vector<int> erasedRowsIn(std::size_t first, std::size_t last) const;
    // takes those rows out, remembering where each one was, for restoreDropped()
    void dropRows(const std::vector<int> & ascending);
    /* Puts back, where they were, rows dropRows() took out whose records in [first, last] the
     * filter passes again: an undo gave the object its voxels back. Whether any came back. */
    bool restoreDropped(std::size_t first, std::size_t last);

private:
    bool accepts(std::size_t recordIndex) const;
    void sortRows();
    // scan order, ascending: the order the sweep appends in, so new rows never fall out of it
    bool natural() const { return sortColumn == Ordinal && sortOrder == Qt::AscendingOrder; }
    double distanceOf(const objinv::Record &) const;
    void sortByRoute();

    std::vector<std::uint32_t> rows;// view row -> record index; strictly increasing in natural order
    std::vector<bool> visited;
    std::vector<std::uint64_t> previousIds;// record index -> id as of the last rebuild or append, for rebuild(true)
    void rememberIds();
    objinv::Filter activeFilter;
    int sortColumn{Ordinal};
    Qt::SortOrder sortOrder{Qt::AscendingOrder};
    Coordinate distanceFrom;// the crosshair when the list was last sorted; see the Distance column
    QString routeNote;// what the last route sort chose, and what it expects to cost
    /* id -> 1-based stop on the last route; absent for none. By id, not record index: a
     * rebuild that keeps the order (an undo) can put records at other indexes, and rows then
     * showed another object's stop. */
    std::unordered_map<std::uint64_t, std::uint32_t> routeStep;
    /* record index -> row, outside scan order, where rowOfRecord() used to search every row:
     * marking a selection visited cost rows selected × rows shown. Checked on each use and
     * rebuilt when it is out of date, so no change to the rows needs to remember it. */
    mutable std::vector<int> rowIndex;
    /* id -> the id of the row shown just before it when dropRows() took it out, none for the
     * top. Cleared by a rebuild, which applies the filter to every record anyway. */
    std::unordered_map<std::uint64_t, std::optional<std::uint64_t>> droppedAfter;
    bool staleUnderOrder{false};
};

class ObjectInventoryView : public QWidget {
    Q_OBJECT
    QVBoxLayout layout;
    // fold onto further lines in a narrow window (FlowLayout), instead of setting its width
    FlowLayout controlLayout, filterLayout;
    QHBoxLayout bottomLayout;

    QPushButton scanButton{tr("Scan")};// and Pause, and Resume
    QPushButton reassignButton{tr("Reassign…")};
    QPushButton deleteButton{tr("Erase object")};
    QComboBox magCombo;
    QLabel magLabel{tr("detail")};
    QProgressBar progressBar;

    QLabel minVoxelsLabel{tr("min voxels")};
    QSpinBox minVoxelsSpin;
    QCheckBox hideKnownCheck{tr("hide annotated")};
    QCheckBox hideVisitedCheck{tr("hide visited")};
    QCheckBox hideErasedCheck{tr("hide erased")};
    QLabel idRangeLabel{tr("ids")};
    QLineEdit minIdEdit, maxIdEdit;
    QLabel idRangeDash{tr("–")};
    QLabel tagLabel{tr("tag")};
    QComboBox tagCombo;// no tag filter, any tag, or one tag; see refreshTagCombo()
    QTimer tagRefreshTimer;// coalesces a batch of tag changes into one refresh
    QTimer minVoxelsTimer;// coalesces arrow and wheel steps of the minimum size into one rebuild
    QPushButton rerouteButton{tr("Re-route")};
    QPair<QString, QString> appliedIdRange;// what the id filter was last applied with

    QTreeView table;
    bool sawScanning{false};// was the inventory scanning at the last state change
    ObjectInventoryModel model;
    QLabel statusLabel;
    QMenu contextMenu;
    QAction * jumpAction{nullptr};
    QAction * markVisitedAction{nullptr};
    QAction * unmarkVisitedAction{nullptr};
    QAction * markAboveAction{nullptr};
    QAction * copyIdsAction{nullptr};
    QAction * reassignAction{nullptr};
    QAction * eraseAction{nullptr};
    QTimer repaintTimer;// coalesces the State column refresh, never a full-table repaint

public:
    explicit ObjectInventoryView(QWidget * parent = nullptr);
    /* Next / previous object. Walks the rows the filter leaves visible, in the order the
     * table shows them — which, because sorting here is one-shot, is a fixed order that only
     * ever grows at the end. Caps at both ends rather than wrapping. */
    void jumpToNextEntry(bool forward);
    // erase the current row's object, after asking — the Erase button and ⌘⌫ both land here
    void eraseCurrentEntry();
    /* Give the current row's object, or every selected row's, another id: the Reassign button.
     * Asks for the id; the same walk as Erase, one undo step. */
    void reassignCurrentEntry();
    /* Erase what is selected in the segmentation, after asking: Backspace in a viewport.
     * Every label of every selected object, as one undo step; see the definition. */
    void eraseSelectedObjects();
    void jumpToRow(int row);

    void loadSettings();
    void saveSettings();
    // The visited set travels with the annotation, keyed by id so a rescan does not lose it.
    // what has been done to each object; travels with the annotation
    QByteArray stateJson() const;
    void importStateJson(const QByteArray &, bool merge = false);

signals:
    void message(const QString &);

protected:
    void showEvent(QShowEvent *) override;
    // Space in the list: goes to the highlighted object
    bool eventFilter(QObject * watched, QEvent * event) override;

private:
    void applyFilterFromControls(bool keepOrder = false);
    void rerouteShown();
    void refreshControls();
    /* Whether the scan button continues the scan there is — paused, stalled, or left partway
     * by an earlier session — rather than starting one. Only at the level that scan reads:
     * picking another detail level is how a stopped scan is started over. */
    bool continuesScan() const;
    void refreshTagCombo();
    void refreshStatus();
    // hides "≈ Voxels at 1×" while the list is at 1×, where it repeats Voxels
    void refreshMag1Column();
    void refreshVisibleRows();
    void rebuildMagCombo();
    void showContextMenu(const QPoint &);
    // the ids Erase and Reassign act on: the selected rows, else the current one
    std::vector<quint64> idsToActOn() const;
    void copyIds();
    /* Asks, then erases `ids` as one undo step. `notListed`: labels asked for that have no
     * row, so no box to walk; named in the question so that nothing is left out silently. */
    void confirmAndErase(const std::vector<quint64> & ids, const std::vector<quint64> & notListed = {});
    int currentRow() const;
    // the ids of the selected rows, in row order; see eraseCurrentEntry()
    std::vector<quint64> selectedRowIds() const;
    std::size_t selectedRowCount() const;
    /* Puts the walk back on a record after the rows were rebuilt: its row if it is shown,
     * else no current row and `resumeRow` where . and , go on from (resumeRowAfter). */
    struct Anchor {
        std::size_t record;
        bool on;// the walk was on it, rather than about to go on from it (resumeRow)
    };
    std::optional<Anchor> anchor() const;
    void anchorOn(const std::optional<Anchor> &, QAbstractItemView::ScrollHint hint);
    void selectOnly(int row);
    int resumeRow{-1};
    // the current row's and resumeRow's object, as (id, record index) when last set: read after the records changed
    std::optional<std::pair<std::uint64_t, std::size_t>> currentId, resumeId;
    /* With "hide erased" on, rows of objects an edit leaves none of drop out as the edit lands,
     * and come back when an undo gives the objects their voxels back. */
    void followErased(std::size_t first, std::size_t last);
    /* The object the walk was on when its row dropped out, and the walk's next object then: an
     * undo that brings the row back puts the walk back on it, if the walk has not moved since. */
    struct DroppedWalk {
        std::uint64_t id;
        std::optional<std::pair<std::uint64_t, std::size_t>> next;
    };
    std::optional<DroppedWalk> droppedWalk;
    void prefetchAfter(int row);
    static constexpr int PREFETCH_AHEAD = 2;
    bool walkingForward{true};
};
