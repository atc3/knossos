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

#include "savetab.h"

#include "annotation/annotation.h"
#include "annotation/file_io.h"
#include "stateInfo.h"
#include "viewer.h"
#include "widgets/GuiConstants.h"
#include "widgets/mainwindow.h"
#include "widgets/datasetloadwidget.h"

#include <QDesktopServices>
#include <QDir>
#include <QFileInfo>
#include <QSettings>

SaveTab::SaveTab(QWidget * parent) : QWidget(parent) {
    autosaveIntervalSpinBox.setMinimum(1);
    autosaveIntervalSpinBox.setSuffix(" min");
    const auto filePath = QFileInfo(annotationFileDefaultPath()).dir().absolutePath();
    autosaveLocationLabel.setOpenExternalLinks(true);
    autosaveLocationLabel.setText(QObject::tr("<a href=\"%1\">%2</a>").arg(QUrl::fromLocalFile(filePath).toString()).arg(filePath));
    autosaveLocationLabel.setTextInteractionFlags(Qt::TextBrowserInteraction);
    autosaveLocationLabel.setWordWrap(true);

    generalLayout.addWidget(&autoincrementFileNameButton);
    keepCopiesSpinBox.setRange(0, 1000);
    keepCopiesSpinBox.setPrefix(tr("Keep the newest "));
    keepCopiesSpinBox.setSuffix(tr(" numbered copies of each annotation"));
    keepCopiesSpinBox.setSpecialValueText(tr("Keep every numbered copy"));
    keepCopiesSpinBox.setToolTip(tr("With auto increment, every save and autosave writes another full copy (name.001.k.zip, name.002.k.zip, …).\n"
                                    "After a save, older numbered copies of the same name in the same folder beyond this many are deleted.\n"
                                    "A file without a number, such as a downloaded starter, is never deleted. 0 keeps every copy."));
    generalLayout.addWidget(&keepCopiesSpinBox);

    locationFormLayout.addRow("Default location: ", &autosaveLocationLabel);
    generalLayout.addLayout(&locationFormLayout);
    generalGroup.setLayout(&generalLayout);

    autosaveGroup.setCheckable(true);
    formLayout.addRow("Saving interval", &autosaveIntervalSpinBox);
    formLayout.setFieldGrowthPolicy(QFormLayout::FieldsStayAtSizeHint);
    autosaveGroup.setLayout(&formLayout);

    plySaveButtonGroup.addButton(&plySaveAsBinRadio, true);
    plySaveButtonGroup.addButton(&plySaveAsTxtRadio, false);
    plyLayout.addWidget(&plySaveAsBinRadio);
    plyLayout.addWidget(&plySaveAsTxtRadio);
    plyLayout.setAlignment(Qt::AlignLeft);
    plyGroupBox.setLayout(&plyLayout);

    customSaveLayout.addWidget(&saveTimeButton);
    customSaveLayout.addWidget(&saveDatasetPathButton);
    customSaveLayout.addWidget(&customSaveButton);
    customSaveLayout.setAlignment(Qt::AlignLeft);
    customSaveGroup.setLayout(&customSaveLayout);

    mainLayout.addWidget(&generalGroup);
    mainLayout.addWidget(&autosaveGroup);
    mainLayout.addWidget(&plyGroupBox);
    mainLayout.addWidget(&customSaveGroup);
    mainLayout.addStretch();
    setLayout(&mainLayout);

    QObject::connect(&autoincrementFileNameButton, &QCheckBox::toggled, [this](const bool on) {
        Annotation::singleton().autoFilenameIncrementBool = on;
        keepCopiesSpinBox.setEnabled(on);// without numbered copies there is nothing to keep
    });
    QObject::connect(&keepCopiesSpinBox, QOverload<int>::of(&QSpinBox::valueChanged), [](const int value) {
        Annotation::singleton().keepNumberedCopies = value;
    });
    QObject::connect(&autosaveIntervalSpinBox, static_cast<void(QSpinBox::*)(int)>(&QSpinBox::valueChanged), [this](const int value) {
        if (autosaveGroup.isChecked()) {
            Annotation::singleton().autoSaveTimer.start(value * 60 * 1000);
        }
    });
    QObject::connect(&autosaveGroup, &QGroupBox::toggled, [this](const bool on) {
        if (on) {
            Annotation::singleton().autoSaveTimer.start(autosaveIntervalSpinBox.value() * 60 * 1000);
        } else {
            Annotation::singleton().autoSaveTimer.stop();
        }
        state->viewer->window->updateTitlebar();
    });
    QObject::connect(&plySaveButtonGroup, &QButtonGroup::idClicked, [](auto id) {
        Annotation::singleton().savePlyAsBinary = static_cast<bool>(id);
    });
    QObject::connect(&customSaveButton, &QPushButton::clicked, [this](const bool) {
        state->viewer->window->saveAsSlot(false, saveTimeButton.isChecked(), saveDatasetPathButton.isChecked());
    });
    QObject::connect(&state->mainWindow->widgetContainer.datasetLoadWidget, &DatasetLoadWidget::datasetChanged, [this]() {
       saveDatasetPathButton.setDisabled(Annotation::singleton().authenticatedByConf);
    });
}

void SaveTab::loadSettings(const QSettings & settings) {
    autoincrementFileNameButton.setChecked(settings.value(AUTOINC_FILENAME, true).toBool());
    emit autoincrementFileNameButton.toggled(autoincrementFileNameButton.isChecked());
    keepCopiesSpinBox.setValue(settings.value(KEEP_NUMBERED_COPIES, 20).toInt());
    Annotation::singleton().keepNumberedCopies = keepCopiesSpinBox.value();
    saveTimeButton.setChecked(settings.value(SAVE_ANNOTATION_TIME, true).toBool());
    saveDatasetPathButton.setChecked(settings.value(SAVE_DATASET_PATH, true).toBool());

    // autosaveGroup.toggled will handle the autosave timer and its time (therefore load the time first)
    autosaveIntervalSpinBox.setValue(settings.value(SAVING_INTERVAL, 5).toInt());
    autosaveGroup.setChecked(settings.value(AUTO_SAVING, true).toBool());

    const auto buttonId = static_cast<int>(settings.value(PLY_SAVE_AS_BIN, true).toBool());
    plySaveButtonGroup.button(buttonId)->setChecked(true);
    plySaveButtonGroup.idClicked(buttonId);
}

void SaveTab::saveSettings(QSettings & settings) {
    settings.setValue(AUTOINC_FILENAME, autoincrementFileNameButton.isChecked());
    settings.setValue(KEEP_NUMBERED_COPIES, keepCopiesSpinBox.value());
    settings.setValue(AUTO_SAVING, autosaveGroup.isChecked());
    settings.setValue(PLY_SAVE_AS_BIN, plySaveAsBinRadio.isChecked());
    settings.setValue(SAVE_ANNOTATION_TIME, saveTimeButton.isChecked());
    settings.setValue(SAVE_DATASET_PATH, saveDatasetPathButton.isChecked());
    settings.setValue(SAVING_INTERVAL, autosaveIntervalSpinBox.value());
}
