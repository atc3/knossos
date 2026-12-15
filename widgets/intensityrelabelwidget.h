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

/* Relabel by Intensity: the panel. See segmentation/intensityrelabel.h for what it does.
 *
 * Non-modal, like Dilate, Erode, Smooth, so the threshold can be nudged and re-run with the
 * view still usable between runs. Preview reads the same voxels a run would and keeps their
 * intensity histogram, so moving the threshold afterwards updates "would relabel N voxels"
 * at once, without reading anything again — the number shown is computed by the same
 * comparison the write uses, so it is the number that will be written, as long as the
 * crosshair and the selection have not moved since.
 *
 * Owned by MainWindow and made on first use rather than living in WidgetContainer: it is
 * experimental, and keeping it out of the shared panel list keeps it easy to take out. */

#include "widgets/DialogVisibilityNotify.h"
#include "segmentation/intensityhistogram.h"

#include <QCheckBox>
#include <QComboBox>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QSlider>
#include <QSpinBox>
#include <QVBoxLayout>

#include <optional>

struct IntensityRelabelRequest;

class IntensityRelabelWidget : public DialogVisibilityNotify {
    Q_OBJECT

    QVBoxLayout mainLayout;
    QLabel hintLabel;
    QFormLayout form;
    QComboBox imageCombo;
    QComboBox sideCombo;
    QHBoxLayout thresholdLayout;
    QSlider thresholdSlider{Qt::Horizontal};
    QSpinBox thresholdSpin;
    QPushButton suggestButton{tr("Suggest")};
    QComboBox targetCombo;
    QLineEdit targetIdEdit;
    QSpinBox extentSpin;
    QCheckBox fragmentsCheck{tr("Only the clicked fragment, not the whole merged object")};
    QLabel statsLabel;
    QHBoxLayout buttonLayout;
    QPushButton previewButton{tr("Preview")};
    QPushButton applyButton{tr("Relabel")};
    QLabel statusLabel;

    std::optional<intensity::Histogram> lastHistogram;// from the last preview or run, for the live count

    IntensityRelabelRequest request() const;
    void run(bool previewOnly);
    void updateStats();
    void persist() const;
    void refreshLayers();

protected:
    virtual void showEvent(QShowEvent * event) override;

public:
    explicit IntensityRelabelWidget(QWidget * parent = nullptr);
};
