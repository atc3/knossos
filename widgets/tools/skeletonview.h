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

#include "coordinate.h"
#include "widgets/Spoiler.h"
#include "widgets/UserOrientableSplitter.h"
#include "widgets/flowlayout.h"

#include <QAbstractListModel>
#include <QButtonGroup>
#include <QCheckBox>
#include <QColorDialog>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QGridLayout>
#include <QGroupBox>
#include <QDateTime>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QPushButton>
#include <QSpinBox>
#include <QSortFilterProxyModel>
#include <QElapsedTimer>
#include <QTimer>
#include <QTreeView>
#include <QVBoxLayout>

#include <functional>

template<typename ConcreteModel>
class AbstractSkeletonModel : public QAbstractListModel {
public:
    bool selectionProtection{false};
    bool selectionFromModel{false};
    virtual int columnCount(const QModelIndex & parent = QModelIndex()) const override;
    virtual QVariant headerData(int section, Qt::Orientation orientation, int role = Qt::DisplayRole) const override;
    virtual Qt::ItemFlags flags(const QModelIndex & index) const override;
    virtual int rowCount(const QModelIndex & = QModelIndex{}) const override;
};

class TreeModel : public AbstractSkeletonModel<TreeModel> {
    Q_OBJECT
    friend class AbstractSkeletonModel<TreeModel>;
    // Watershed is last so that no existing column's index moves
    const std::vector<QString> header = {"ID", ""/*color*/, "Show", "#", "Comment", "Properties", "Watershed"};
    const std::vector<Qt::ItemFlags> flagModifier = {Qt::ItemIsDropEnabled, {}, Qt::ItemIsUserCheckable, {}, Qt::ItemIsEditable, {}, {}};
public:
    static constexpr int WatershedColumn = 6;
    std::vector<std::reference_wrapper<class treeListElement>> cache;
    enum SynapseDisplayModes {
        Hide     = 0,
        Show     = 1,
        ShowOnly = 2
    };
    SynapseDisplayModes mode = SynapseDisplayModes::Hide;
    // which trees to list by what the skeleton watershed did with them (skeletonwatershedrun.h)
    enum WatershedFilter {
        AnyStatus    = 0,
        Split        = 1,
        NotSplit     = 2,
        ChangedSince = 3,// split, and its nodes have moved since
    };
    WatershedFilter watershedFilter = WatershedFilter::AnyStatus;
    bool hideEmpty{true};// trees without nodes: an empty new tree, or one whose nodes were all deleted
    virtual QVariant data(const QModelIndex & index, int role = Qt::DisplayRole) const override;
    virtual bool setData(const QModelIndex & index, const QVariant & value, int role = Qt::EditRole) override;
    virtual bool dropMimeData(const QMimeData * data, Qt::DropAction action, int row, int column, const QModelIndex & parent) override;
    void recreate();
signals:
    void moveNodes(const QModelIndex &);
};

class NodeModel : public AbstractSkeletonModel<NodeModel> {
    friend class AbstractSkeletonModel<NodeModel>;
    const std::vector<QString> header = {"ID", "x", "y", "z", "Radius", "Comment", "Properties"};
    const std::vector<Qt::ItemFlags> flagModifier = {Qt::ItemIsDragEnabled, Qt::ItemIsEditable, Qt::ItemIsEditable, Qt::ItemIsEditable, Qt::ItemIsEditable, Qt::ItemIsEditable, {}};
public:
    std::vector<std::reference_wrapper<class nodeListElement>> cache;
    enum FilterMode {
        All = 0,
        InSelectedTree = 1 << 1,
        Selected       = 1 << 2,
        Branch         = 1 << 3,
        Comment        = 1 << 4,
        Synapse        = 1 << 5
    };
    QFlags<FilterMode> mode = FilterMode::InSelectedTree;
    virtual QVariant data(const QModelIndex & index, int role = Qt::DisplayRole) const override;
    virtual bool setData(const QModelIndex & index, const QVariant & value, int role = Qt::EditRole) override;
    void recreate(const bool matchAll);
};

class NodeView : public QTreeView {
    QSortFilterProxyModel & proxy;
    NodeModel & source;
    virtual void mousePressEvent(QMouseEvent * event) override;
public:
    NodeView(QSortFilterProxyModel & proxy, NodeModel & source) : proxy{proxy}, source{source} {}
};

class SkeletonView : public QWidget {
    friend class AnnotationWidget;

    QVBoxLayout mainLayout;

    QColorDialog colorDialog{this};

    UserOrientableSplitter splitter;

    QWidget treeDummyWidget;
    QVBoxLayout treeLayout;
    FlowLayout treeTopLayout;// these two fold onto further lines in a narrow window
    QComboBox treeFilterCombo;
    QComboBox treeWatershedFilterCombo;
    // skeleton watershed: split the objects the trees lie on, one piece per tree
    FlowLayout watershedLayout;
    QPushButton goToButton{tr("Go to")};// the selected tree's first node; Enter in the tree table
    // Go to also selects the tree's object, once the voxel under its first node has loaded
    QTimer goToObjectTimer;
    QElapsedTimer goToObjectWaited;
    std::uint64_t goToTreeId{0};
    Coordinate goToPosition;
    QPushButton watershedButton{tr("Watershed")};
    QPushButton watershedAllButton{tr("Watershed all")};
    QLabel watershedTagLabel{tr("Tag:")};
    QLineEdit watershedTagEdit{"skelws"};
    QLabel watershedDilationLabel{tr("Seed dilation:")};
    QSpinBox watershedDilationSpin;
    QLabel watershedStatusLabel;
    /* The undo step the report under the buttons is about, by when it was made and its name;
     * when it is null there is none. Once that step is undone the report goes. */
    QDateTime watershedReportWhen;
    QString watershedReportStep;
    void clearWatershedReport();
    // tree comment filter
    QHBoxLayout treeCommentLayout;
    QLineEdit treeCommentFilter;
    QCheckBox treeRegex{"Regex"};

    TreeModel treeModel;
    QSortFilterProxyModel treeSortAndCommentFilterProxy;
    int treeSortSectionIndex{-1};
    QTreeView treeView;
    QLabel treeCountLabel;

    QWidget nodeDummyWidget;
    QVBoxLayout nodeLayout;
    // node comment filter
    QHBoxLayout nodeCommentLayout;
    QLineEdit nodeCommentFilter;
    QCheckBox nodeRegex{"Regex"};
    // node filter spoiler
    Spoiler nodeFilterSpoiler{"Filter options"};
    QVBoxLayout nodeFilterSpoilerLayout;
    QGroupBox nodeFilterGroupBox{"Filter"};
    QHBoxLayout nodeGroupBoxLayout;
    QButtonGroup nodeFilterButtonGroup;
    QComboBox nodeFilterModeCombo;
    QCheckBox nodeFfilterInSelectedTreeCheckbox{"In selected tree"};
    QCheckBox nodeFilterSelectedCheckbox{"Selected"};
    QCheckBox nodeFilterBranchCheckbox{"Branch node"};
    QCheckBox nodeFilterCommentCheckbox{"Comment node"};
    QCheckBox nodeFilterSynapseCheckbox{"Synapse node"};

    NodeModel nodeModel;
    QSortFilterProxyModel nodeSortAndCommentFilterProxy;
    int nodeSortSectionIndex{-1};
    NodeView nodeView;
    QLabel nodeCountLabel;

    QMenu treeContextMenu{&treeView};
    QMenu nodeContextMenu{&nodeView};

    // advanced tree actions
    QAction *moveNodesAction;
    QAction *mergeAction;
    QAction *deleteTreesAction{nullptr};
    // advanced node actions
    QAction *swapSynapseDirectionAction;
    QAction *extractComponentAction;
    QAction *linkAction;

    Spoiler commandsBox{"Commands"};
    QGridLayout commandsLayout;
    QLabel defaultRadiusLabel{tr("Default node radius:")};
    QDoubleSpinBox defaultRadiusSpin;

    QLabel lockingLabel{"<strong>Locking</strong>"};
    QLabel lockedNodeLabel{tr("Locked to nothing at the moment.")};
    QLineEdit commentConditionEdit{"seed"};
    QLabel lockingRadiusLabel{tr("Locking radius:")};
    QSpinBox lockingRadiusSpin;
    QCheckBox lockToActiveCheckbox{tr("Lock to active node")};
    QPushButton disableCurrentLockingButton{tr("Disable current locking")};

    void exportSWC(const bool pixelSpace);
    void jumpToSelectedTree();
    void goToTree(treeListElement * tree);
    void selectGoToObject();
    bool eventFilter(QObject * watched, QEvent * event) override;
public:
    /* Skeletons in the slice viewports, on or off — the same switch as Preferences ▸ Trees ▸
     * "In orthogonal viewports" and View ▸ Show Skeletons; MainWindow keeps the three in step.
     * Here so it is at hand while painting, where a node over the voxels is in the way. */
    QCheckBox showSkeletonsCheck{tr("Show skeletons")};
    QCheckBox hideEmptyTreesCheck{tr("Hide empty")};
    explicit SkeletonView(QWidget * const parent = nullptr);
    // the report's message; after a split of the selected trees, the selection is the active tree again
    QString runWatershed(bool all);
    void jumpToNextNode(const bool forward) const;
    void jumpToNextTree(const bool forward);// Z / Shift+Z: Go to on the next / previous row
    void reverseSynapseDirection();
};
