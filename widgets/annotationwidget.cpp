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

#include "annotationwidget.h"

#include "GuiConstants.h"
#include "skeleton/skeletonizer.h"
#include "viewer.h"

#include <QLineEdit>
#include <QCheckBox>
#include <QSettings>

#include <vector>
#include <QHBoxLayout>
#include <QVBoxLayout>
#include <QLabel>
#include <QAbstractItemView>
#include <QApplication>
#include <QSplitter>
#include <QHeaderView>

namespace {
QVariantList columnWidths(const QHeaderView & header) {
    QVariantList widths;
    for (int i = 0; i < header.count(); ++i) {
        widths << header.sectionSize(i);
    }
    return widths;
}
void restoreColumnWidths(QHeaderView & header, const QVariant & saved) {
    const auto widths = saved.toList();
    if (widths.size() != header.count()) {
        return;// a column added or removed since: the defaults fit the table as it is now
    }
    for (int i = 0; i < widths.size(); ++i) {
        if (const auto width = widths[i].toInt(); width > 0 && !header.isSectionHidden(i)) {
            header.resizeSection(i, width);
        }
    }
}
}

AnnotationWidget::AnnotationWidget(QWidget *parent) : DialogVisibilityNotify(ANNOTATION_WIDGET, parent) {
    setWindowIcon(QIcon(":/resources/icons/annotation.png"));
    setWindowTitle("Annotation");

    tabs.addTab(&skeletonTab, "Skeleton");
    tabs.addTab(&segmentationTab, "Segmentation");
    tabs.addTab(&commentsTab, "Comments");
    tabs.addTab(&inventoryTab, "Inventory");

    mainLayout.addWidget(&tabs);
    mainLayout.setContentsMargins({});
    setLayout(&mainLayout);
    keepSelectionVisible();
}

/* The selected row keeps its full highlight while this window is inactive.
 *
 * It is a panel beside the main window: Z, Shift+Z, . and , walk its tables while the focus
 * stays in a viewport, so the window is inactive exactly when its selection is moving. macOS
 * draws an inactive window's selection #dcdcdc on rows of #ffffff and #f4f5f5, which reads as
 * no highlight at all, so the walk looked as if the row never changed.
 *
 * Set on each list and table rather than on this window: the application's style sheet marks
 * every widget WA_StyleSheet, and such a widget takes its palette from the application, never
 * from its parent. Only the two selection roles are set, so every other keeps following the
 * application; event() renews them when the application's palette changes. */
void AnnotationWidget::keepSelectionVisible() {
    const auto roles = {QPalette::Highlight, QPalette::HighlightedText};
    for (auto * view : findChildren<QAbstractItemView *>()) {
        const auto app = QApplication::palette(view);
        const auto current = view->palette();
        bool stale = false;
        for (const auto role : roles) {
            stale = stale || current.color(QPalette::Active, role) != app.color(QPalette::Active, role)
                          || current.color(QPalette::Inactive, role) != app.color(QPalette::Active, role);
        }
        if (!stale) {
            continue;
        }
        QPalette own;// no roles of its own yet
        for (const auto role : roles) {
            own.setColor(QPalette::Active, role, app.color(QPalette::Active, role));
            own.setColor(QPalette::Inactive, role, app.color(QPalette::Active, role));
            own.setColor(QPalette::Disabled, role, app.color(QPalette::Disabled, role));
        }
        view->setPalette(own);
    }
}

bool AnnotationWidget::event(QEvent * const event) {
    const auto handled = DialogVisibilityNotify::event(event);
    if (event->type() == QEvent::ApplicationPaletteChange) {
        keepSelectionVisible();// light / dark mode or the accent color changed
    }
    return handled;
}

void AnnotationWidget::setSegmentationVisibility(const bool visible) {
    const QString tooltip = "Enable the segmentation overlay when loading a dataset";
    // the inventory is a list of segmentation objects, so it is meaningless without the layer
    for (auto * tab : std::vector<QWidget *>{&segmentationTab, &inventoryTab}) {
        const auto index = tabs.indexOf(tab);
        tabs.setTabEnabled(index, visible);
        tabs.setTabToolTip(index, visible ? "" : tooltip);
    }
}

bool AnnotationWidget::showsInventory() const {
    return isVisible() && !isMinimized() && tabs.currentWidget() == &inventoryTab && tabs.isTabEnabled(tabs.currentIndex());
}

void AnnotationWidget::loadSettings() {
    QSettings settings;
    settings.beginGroup(ANNOTATION_WIDGET);
    restoreGeometry(settings.value(GEOMETRY).toByteArray());

    skeletonTab.treeCommentFilter.setText(settings.value(SEARCH_FOR_TREE, "").toString());
    skeletonTab.nodeCommentFilter.setText(settings.value(SEARCH_FOR_NODE, "").toString());
    skeletonTab.hideEmptyTreesCheck.setChecked(settings.value(HIDE_EMPTY_TREES, true).toBool());
    /* The window as it was left: which tab, the tables' column widths, and where the splitters
     * sit and which way they run (double-clicking a handle turns it). Each used to start over at
     * every launch. The Inventory keeps its own columns (ObjectInventoryView::loadSettings). */
    const auto tab = settings.value(ANNOTATION_TAB).toString();
    for (int i = 0; i < tabs.count(); ++i) {
        if (tabs.tabText(i) == tab) {
            tabs.setCurrentIndex(i);
        }
    }
    restoreColumnWidths(*skeletonTab.treeView.header(), settings.value(TREE_COLUMNS));
    restoreColumnWidths(*skeletonTab.nodeView.header(), settings.value(NODE_COLUMNS));
    restoreColumnWidths(*segmentationTab.objectsTable.header(), settings.value(OBJECT_COLUMNS));
    skeletonTab.splitter.restoreState(settings.value(SKELETON_SPLITTER).toByteArray());
    segmentationTab.splitter.restoreState(settings.value(SEGMENTATION_SPLITTER).toByteArray());
    settings.endGroup();

    commentsTab.loadSettings();
    inventoryTab.loadSettings();
}

void AnnotationWidget::saveSettings() {
    QSettings settings;
    settings.beginGroup(ANNOTATION_WIDGET);
    settings.setValue(VISIBLE, isVisible());

    settings.setValue(SEARCH_FOR_TREE, skeletonTab.treeCommentFilter.text());
    settings.setValue(SEARCH_FOR_NODE, skeletonTab.nodeCommentFilter.text());
    settings.setValue(HIDE_EMPTY_TREES, skeletonTab.hideEmptyTreesCheck.isChecked());
    settings.setValue(ANNOTATION_TAB, tabs.tabText(tabs.currentIndex()));
    settings.setValue(TREE_COLUMNS, columnWidths(*skeletonTab.treeView.header()));
    settings.setValue(NODE_COLUMNS, columnWidths(*skeletonTab.nodeView.header()));
    settings.setValue(OBJECT_COLUMNS, columnWidths(*segmentationTab.objectsTable.header()));
    settings.setValue(SKELETON_SPLITTER, skeletonTab.splitter.saveState());
    settings.setValue(SEGMENTATION_SPLITTER, segmentationTab.splitter.saveState());
    settings.endGroup();

    commentsTab.saveSettings();
    inventoryTab.saveSettings();
}
