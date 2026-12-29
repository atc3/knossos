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

#include "aboutdialog.h"
#include "annotationwidget.h"
#include "datasetbrowser.h"
#include "datasetloadwidget.h"
#include "GuiConstants.h"
#include "preferenceswidget.h"
#ifdef KNOSSOS_PYTHON
#include "pythoninterpreterwidget.h"
#include "pythonpropertywidget.h"
#endif
#include "historywidget.h"
#include "morphologywidget.h"
#include "snapshotwidget.h"
#include "zoomwidget.h"
#include "layerdialog.h"

#include <QSettings>

struct WidgetContainer {
    WidgetContainer(QWidget * parent)
        : aboutDialog(parent), annotationWidget(parent), datasetBrowser(parent), datasetLoadWidget(parent), layerDialogWidget(parent)
        , preferencesWidget(parent)
#ifdef KNOSSOS_PYTHON
        , pythonInterpreterWidget(parent), pythonPropertyWidget(parent)
#endif
        , historyWidget(parent), morphologyWidget(parent), snapshotWidget(parent), zoomWidget(parent, &datasetLoadWidget)
    {
        QObject::connect(&datasetLoadWidget, &DatasetLoadWidget::datasetSwitchZoomDefaults, &zoomWidget, &ZoomWidget::zoomDefaultsClicked);
        QObject::connect(&preferencesWidget.viewportTab.addArbVPCheckBox, &QCheckBox::toggled, &snapshotWidget.vpArbRadio, &QRadioButton::setVisible);
    }

    AboutDialog aboutDialog;
    AnnotationWidget annotationWidget;
    DatasetBrowser datasetBrowser;
    DatasetLoadWidget datasetLoadWidget;
    LayerDialogWidget layerDialogWidget;
    PreferencesWidget preferencesWidget;
#ifdef KNOSSOS_PYTHON
    PythonInterpreterWidget pythonInterpreterWidget;
    PythonPropertyWidget pythonPropertyWidget;
#endif
    HistoryWidget historyWidget;
    MorphologyWidget morphologyWidget;
    SnapshotWidget snapshotWidget;
    ZoomWidget zoomWidget;

    void applyVisibility() {
        QSettings settings;
        annotationWidget.setVisible(settings.value(ANNOTATION_WIDGET + '/' + VISIBLE, false).toBool());
        datasetBrowser.setVisible(settings.value(DATASET_BROWSER + '/' + VISIBLE, false).toBool());
        layerDialogWidget.setVisible(settings.value(LAYER_DIALOG_WIDGET + '/' + VISIBLE, false).toBool());
        preferencesWidget.setVisible(settings.value(PREFERENCES_WIDGET + '/' + VISIBLE, false).toBool());
#ifdef KNOSSOS_PYTHON
        pythonInterpreterWidget.setVisible(settings.value(PYTHON_TERMINAL_WIDGET + '/' + VISIBLE, false).toBool());
        pythonPropertyWidget.setVisible(settings.value(PYTHON_PROPERTY_WIDGET + '/' + VISIBLE, false).toBool());
#endif
        historyWidget.setVisible(settings.value(HISTORY_WIDGET + '/' + VISIBLE, false).toBool());
        morphologyWidget.setVisible(settings.value(MORPHOLOGY_WIDGET + '/' + VISIBLE, false).toBool());
        snapshotWidget.setVisible(settings.value(SNAPSHOT_WIDGET + '/' + VISIBLE, false).toBool());
        zoomWidget.setVisible(settings.value(ZOOM_WIDGET + '/' + VISIBLE, false).toBool());
    }

    void hideAll() {
        for (QWidget * widget : QVector<QWidget*>{&aboutDialog, &annotationWidget, &datasetBrowser, &layerDialogWidget, &preferencesWidget, &historyWidget, &morphologyWidget, &snapshotWidget, &zoomWidget}) {
            widget->hide();
        }
#ifdef KNOSSOS_PYTHON
        pythonPropertyWidget.hide();
        pythonInterpreterWidget.hide();
#endif
    }
};
