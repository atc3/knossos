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

#include "intensityrelabelwidget.h"

#include "segmentation/intensityrelabel.h"
#include "segmentation/segmentation.h"
#include "stateInfo.h"
#include "viewer.h"
#include "widgets/GuiConstants.h"

#include <QRegularExpressionValidator>
#include <QSettings>

namespace {
enum TargetIndex { NewObjectIndex, ExistingIdIndex, BackgroundIndex };
}

IntensityRelabelWidget::IntensityRelabelWidget(QWidget * const parent) : DialogVisibilityNotify(INTENSITY_RELABEL_WIDGET, parent) {
    setWindowTitle(tr("Relabel by Intensity (experimental)"));

    hintLabel.setWordWrap(true);
    hintLabel.setText(tr("Gives the voxels of the selected object that are brighter (or darker) than a threshold in "
                         "the image a different label. Works over a region about the crosshair, like Dilate and "
                         "Erode, and is one undo step."));
    auto hintFont = hintLabel.font();
    hintFont.setItalic(true);
    hintLabel.setFont(hintFont);

    imageCombo.setToolTip(tr("The image layer whose intensity is compared with the threshold."));

    sideCombo.addItem(tr("brighter than the threshold"));
    sideCombo.addItem(tr("darker than the threshold"));
    sideCombo.setToolTip(tr("Which voxels of the object change. Strict: a voxel exactly at the threshold stays."));

    thresholdSlider.setRange(0, 255);
    thresholdSpin.setRange(0, 255);
    thresholdSpin.setToolTip(tr("The raw 8-bit intensity as stored, 0–255 — not as drawn, so the contrast and bias in "
                                "Layers do not change what it means."));
    thresholdSlider.setToolTip(thresholdSpin.toolTip());
    suggestButton.setToolTip(tr("Set the threshold that best splits the object's voxels here into a dark and a bright "
                                "group (Otsu's method). Previews first if needed."));
    thresholdLayout.addWidget(&thresholdSlider, 1);
    thresholdLayout.addWidget(&thresholdSpin);
    thresholdLayout.addWidget(&suggestButton);

    targetCombo.addItem(tr("A new object"));
    targetCombo.addItem(tr("An existing id"));
    targetCombo.addItem(tr("Background (erase)"));
    targetCombo.setToolTip(tr("What the chosen voxels become. A new object appears in the inventory, unselected — the "
                              "original object stays selected so the threshold can be tried again."));
    targetIdEdit.setValidator(new QRegularExpressionValidator(QRegularExpression("[0-9]{1,20}"), &targetIdEdit));
    targetIdEdit.setPlaceholderText(tr("subobject id"));
    targetIdEdit.setToolTip(tr("The subobject id to relabel to. An id not in the mergelist yet gets an object made for it."));

    extentSpin.setRange(8, 1024);
    extentSpin.setSingleStep(32);
    extentSpin.setSuffix(tr(" voxels"));
    extentSpin.setToolTip(tr("The side of the region worked on, about the crosshair, in voxels of the current "
                             "magnification. Reduced automatically above 512, and limited to the blocks in memory."));

    fragmentsCheck.setToolTip(tr("A merged object is several ids that render alike. By default all of them count; with "
                                 "this on only the id you clicked does."));

    form.addRow(tr("Image layer"), &imageCombo);
    form.addRow(tr("Relabel voxels"), &sideCombo);
    form.addRow(tr("Threshold"), &thresholdLayout);
    form.addRow(tr("Relabel to"), &targetCombo);
    form.addRow(tr("Id"), &targetIdEdit);
    form.addRow(tr("Region"), &extentSpin);

    statsLabel.setWordWrap(true);
    statsLabel.setTextInteractionFlags(Qt::TextSelectableByMouse);
    statusLabel.setWordWrap(true);
    statusLabel.setTextInteractionFlags(Qt::TextSelectableByMouse);

    applyButton.setDefault(true);
    buttonLayout.addStretch();
    buttonLayout.addWidget(&previewButton);
    buttonLayout.addWidget(&applyButton);

    mainLayout.addWidget(&hintLabel);
    mainLayout.addLayout(&form);
    mainLayout.addWidget(&fragmentsCheck);
    mainLayout.addWidget(&statsLabel);
    mainLayout.addLayout(&buttonLayout);
    mainLayout.addWidget(&statusLabel);
    setLayout(&mainLayout);

    QSettings settings;
    settings.beginGroup(INTENSITY_RELABEL_WIDGET);
    sideCombo.setCurrentIndex(settings.value(RELABEL_SIDE, 0).toInt());
    thresholdSpin.setValue(settings.value(RELABEL_THRESHOLD, 128).toInt());
    thresholdSlider.setValue(thresholdSpin.value());
    targetCombo.setCurrentIndex(settings.value(RELABEL_TARGET, NewObjectIndex).toInt());
    targetIdEdit.setText(settings.value(RELABEL_TARGET_ID, QString()).toString());
    extentSpin.setValue(settings.value(RELABEL_EXTENT, 256).toInt());
    fragmentsCheck.setChecked(settings.value(RELABEL_FRAGMENTS_ONLY, false).toBool());
    settings.endGroup();
    targetIdEdit.setEnabled(targetCombo.currentIndex() == ExistingIdIndex);

    QObject::connect(&thresholdSlider, &QSlider::valueChanged, &thresholdSpin, &QSpinBox::setValue);
    QObject::connect(&thresholdSpin, QOverload<int>::of(&QSpinBox::valueChanged), [this](const int value){
        thresholdSlider.setValue(value);
        updateStats();
        persist();
    });
    QObject::connect(&sideCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), [this](int){
        updateStats();
        persist();
    });
    QObject::connect(&targetCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), [this](const int index){
        targetIdEdit.setEnabled(index == ExistingIdIndex);
        persist();
    });
    QObject::connect(&imageCombo, QOverload<int>::of(&QComboBox::activated), [this](int){
        lastHistogram.reset();// another image, another distribution
        updateStats();
        persist();
    });
    QObject::connect(&targetIdEdit, &QLineEdit::editingFinished, [this](){ persist(); });
    QObject::connect(&extentSpin, QOverload<int>::of(&QSpinBox::valueChanged), [this](int){
        lastHistogram.reset();
        updateStats();
        persist();
    });
    QObject::connect(&fragmentsCheck, &QCheckBox::toggled, [this](bool){
        lastHistogram.reset();
        updateStats();
        persist();
    });

    /* The histogram describes one region of one selection. Moving either makes the live
     * count a statement about somewhere else, so it is dropped rather than left to mislead. */
    const auto invalidate = [this](){
        if (lastHistogram) {
            lastHistogram.reset();
            updateStats();
        }
    };
    QObject::connect(&Segmentation::singleton(), &Segmentation::selectionChanged, this, invalidate);
    QObject::connect(state->viewer, &Viewer::coordinateChangedSignal, this, invalidate);

    QObject::connect(&previewButton, &QPushButton::clicked, [this](){ run(true); });
    QObject::connect(&applyButton, &QPushButton::clicked, [this](){ run(false); });
    QObject::connect(&suggestButton, &QPushButton::clicked, [this](){
        if (!lastHistogram) {
            run(true);
        }
        if (!lastHistogram) {
            return;// the preview said why
        }
        const auto t = lastHistogram->otsu();
        if (t < 0) {
            statusLabel.setText(tr("Nothing to split: the object is a single grey level here."));
            return;
        }
        // Otsu's t is the top of the dark group, so it is the threshold for either side as is
        thresholdSpin.setValue(t);
        statusLabel.setText(tr("Suggested %1: it splits the object here into %2 voxels at or below it and %3 above.")
                            .arg(t).arg(lastHistogram->total - lastHistogram->selected(t, intensity::Side::Above))
                            .arg(lastHistogram->selected(t, intensity::Side::Above)));
    });

    refreshLayers();
    updateStats();
    loadSettings();// geometry
}

void IntensityRelabelWidget::showEvent(QShowEvent * const event) {
    refreshLayers();// a dataset may have been opened or changed since the panel was made
    updateStats();
    DialogVisibilityNotify::showEvent(event);
}

void IntensityRelabelWidget::refreshLayers() {
    const auto layers = intensityImageLayers();
    const auto wanted = imageCombo.count() != 0
            ? imageCombo.currentData().toULongLong()
            : QSettings{}.value(INTENSITY_RELABEL_WIDGET + '/' + RELABEL_IMAGE_LAYER, 0).toULongLong();
    imageCombo.clear();
    for (const auto & [index, name] : layers) {
        imageCombo.addItem(name, QVariant::fromValue<qulonglong>(index));
        if (index == wanted) {
            imageCombo.setCurrentIndex(imageCombo.count() - 1);
        }
    }
    const auto usable = imageCombo.count() != 0;
    previewButton.setEnabled(usable);
    applyButton.setEnabled(usable);
    suggestButton.setEnabled(usable);
    if (!usable) {
        statusLabel.setText(tr("No image layer is loaded."));
    }
}

void IntensityRelabelWidget::persist() const {
    QSettings settings;
    settings.beginGroup(INTENSITY_RELABEL_WIDGET);
    if (imageCombo.count() != 0) {
        settings.setValue(RELABEL_IMAGE_LAYER, imageCombo.currentData().toULongLong());
    }
    settings.setValue(RELABEL_SIDE, sideCombo.currentIndex());
    settings.setValue(RELABEL_THRESHOLD, thresholdSpin.value());
    settings.setValue(RELABEL_TARGET, targetCombo.currentIndex());
    settings.setValue(RELABEL_TARGET_ID, targetIdEdit.text());
    settings.setValue(RELABEL_EXTENT, extentSpin.value());
    settings.setValue(RELABEL_FRAGMENTS_ONLY, fragmentsCheck.isChecked());
    settings.endGroup();
}

IntensityRelabelRequest IntensityRelabelWidget::request() const {
    IntensityRelabelRequest r;
    r.imageLayer = imageCombo.count() != 0 ? static_cast<std::size_t>(imageCombo.currentData().toULongLong()) : 0;
    r.threshold = thresholdSpin.value();
    r.side = sideCombo.currentIndex() == 1 ? intensity::Side::Below : intensity::Side::Above;
    r.target = targetCombo.currentIndex() == ExistingIdIndex ? IntensityRelabelRequest::Target::ExistingId
             : targetCombo.currentIndex() == BackgroundIndex ? IntensityRelabelRequest::Target::Background
             : IntensityRelabelRequest::Target::NewObject;
    r.targetId = targetIdEdit.text().toULongLong();
    r.fragmentsOnly = fragmentsCheck.isChecked();
    r.extent = extentSpin.value();
    return r;
}

void IntensityRelabelWidget::run(const bool previewOnly) {
    auto r = request();
    r.previewOnly = previewOnly;
    if (!previewOnly && r.target == IntensityRelabelRequest::Target::ExistingId && targetIdEdit.text().isEmpty()) {
        statusLabel.setText(tr("Enter the id to relabel to, or choose another target."));
        return;
    }
    const auto report = runIntensityRelabel(r);
    statusLabel.setText(report.message);
    /* Set after the run, because a run that made a new object or moved nothing still
     * leaves the selection and crosshair where they were. After a write the histogram
     * describes what was there before it, so it is dropped: the next preview shows what is
     * left. */
    lastHistogram.reset();
    if (report.ok && !report.wrote && report.histogram.total != 0) {
        lastHistogram = report.histogram;
    }
    updateStats();
}

void IntensityRelabelWidget::updateStats() {
    if (!lastHistogram) {
        statsLabel.setText(tr("Preview to see the object's intensities here and how many voxels a threshold would take."));
        return;
    }
    const auto & h = *lastHistogram;
    const auto side = sideCombo.currentIndex() == 1 ? intensity::Side::Below : intensity::Side::Above;
    const auto selected = h.selected(thresholdSpin.value(), side);
    statsLabel.setText(tr("Object here: %1 voxels, intensity %2–%3 (5% %4 · median %5 · 95% %6).\n"
                          "At this threshold %7 voxels (%8%) would be relabelled.")
                       .arg(h.total).arg(h.min()).arg(h.max())
                       .arg(h.percentile(0.05)).arg(h.percentile(0.5)).arg(h.percentile(0.95))
                       .arg(selected).arg(100.0 * static_cast<double>(selected) / static_cast<double>(h.total), 0, 'f', 1));
}
