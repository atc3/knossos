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

#include "viewportortho.h"

#include "dataset.h"
#include "segmentation/floodfill.h"
#include "segmentation/undostack.h"
#include "segmentation/segmentation.h"
#include "annotation/annotation.h"
#include "stateInfo.h"
#include "viewer.h"
#include "widgets/mainwindow.h"

#include <QStatusBar>

ViewportOrtho::ViewportOrtho(QWidget *parent, ViewportType viewportType) : ViewportBase(parent, viewportType) {
    // v2 is negative because it goes from top to bottom on screen
    // n is positive if we want to look towards 0 and negative to look towards infinity
    switch(viewportType) {
    case VIEWPORT_XZ:
        v1 = {1, 0,  0};
        v2 = {0, 0, -1};
        n  = {0, 1,  0};
        break;
    case VIEWPORT_ZY:
        v1 = {0,  0, 1};
        v2 = {0, -1, 0};
        n  = {1,  0, 0};
        break;
    case VIEWPORT_XY:
    case VIEWPORT_ARBITRARY:
        v1 = {1,  0,  0};
        v2 = {0, -1,  0};
        n  = {0,  0, -1};
        break;
    default:
        throw std::runtime_error("ViewportOrtho::ViewportOrtho unknown vp");
    }

    zoomResetAction.setShortcut(QKeySequence("Ctrl+0"));
    zoomResetAction.setShortcutContext(Qt::WidgetShortcut);
    QObject::connect(&zoomResetAction, &QAction::triggered, state->viewer, &Viewer::zoomReset);
    menuButton.menu()->insertAction(zoomEndSeparator, &zoomResetAction);
    addAction(&zoomResetAction);
}

ViewportOrtho::~ViewportOrtho() {
    makeCurrent();
    for (auto & elem : texture.texHandle) {
        elem.destroy();
    }
}

void ViewportOrtho::initializeGL() {
    ViewportBase::initializeGL();
    resetTexture(Dataset::datasets.size());
}

void ViewportOrtho::paintGL() {
    glClearColor(0, 0, 0, 1);
    glClear(GL_DEPTH_BUFFER_BIT | GL_COLOR_BUFFER_BIT);
    glClearColor(0, 0, 0, 0);
    glEnable(GL_BLEND);
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    if (state->gpuSlicer && state->viewer->gpuRendering) {
        renderViewportFast();
    } else {
        renderViewport();
    }
    renderViewportFrontFace();
}

void ViewportOrtho::mouseMoveEvent(QMouseEvent *event) {
    ViewportBase::mouseMoveEvent(event);
    Segmentation::singleton().brush.setView(static_cast<brush_t::view_t>(viewportType), v1, v2, n);
}

void ViewportOrtho::mousePressEvent(QMouseEvent *event) {
    Segmentation::singleton().brush.setView(static_cast<brush_t::view_t>(viewportType), v1, v2, n);
    // One scope for the whole drag: a stroke is dozens of stamps, and undoing them one at
    // a time would be useless.
    magWarningShownThisStroke = false;
    lastBrushStamp = boost::none;// a fresh stroke starts with a single stamp
    strokeBox = boost::none;
    strokeRadius = 0;
    strokeSoid = 0;
    strokeThreeDim = false;
    if (Annotation::singleton().annotationMode.testFlag(AnnotationMode::Brush)) {
        /* Merge mode clicks, and Alt + click in paint mode, merge rather than paint — see
         * merging() — with Shift meaning unmerge. They share this scope, so the History
         * window names the step for what it does. */
        const auto mode = Annotation::singleton().annotationMode;
        const bool merges = mode.testFlag(AnnotationMode::ObjectMerge) || event->modifiers().testFlag(Qt::AltModifier);
        paintUndoScope = std::make_unique<UndoScope>(
                    merges ? (event->modifiers().testFlag(Qt::ShiftModifier) ? tr("Unmerge") : tr("Merge"))
                    : Segmentation::singleton().brush.isInverse() || Segmentation::singleton().paintingBackground() ? tr("Erase") : tr("Brush stroke"));
    }
    ViewportBase::mousePressEvent(event);
}

void ViewportOrtho::mouseReleaseEvent(QMouseEvent *event) {
    ViewportBase::mouseReleaseEvent(event);
    lastBrushStamp = boost::none;
    // before the scope closes, so a stroke and the interior it enclosed undo together
    fillHolesClosedByStroke();
    paintUndoScope.reset();// closes the stroke, committing it as one undo entry
}

/* Run the enclosed-hole pass for the stroke that just ended.
 *
 * On release rather than per stamp: mid-stroke the outline is open by definition, and
 * filling on the way round would swallow the very gap the hand is still closing. */
void ViewportOrtho::fillHolesClosedByStroke() {
    auto & seg = Segmentation::singleton();
    if (!seg.fillEnclosedHoles || !strokeBox || strokeSoid == seg.getBackgroundId()) {
        return;
    }
    if (viewportType != VIEWPORT_XY && viewportType != VIEWPORT_XZ && viewportType != VIEWPORT_ZY) {
        return;// an arbitrary plane has no axis-aligned slice to enclose anything in
    }
    /* The stamp centres widened by the brush — but only across the plane it drew in.
     *
     * A 2D brush covers a disc in one slice and nothing on either side of it, so widening
     * along the slice normal invented planes the stroke never touched. With a 120 nm brush
     * on 30 nm sections that was eleven planes instead of one, and each one the fill found
     * anything enclosed in became a key slice the user never drew. Only a brush that really
     * does span slices gets widened along the normal. */
    const auto & scale = Dataset::current().scales[0];
    const auto normalAxis = (viewportType == VIEWPORT_XY) ? 2 : (viewportType == VIEWPORT_XZ) ? 1 : 0;
    Coordinate reach{static_cast<int>(strokeRadius / scale.x) + 1,
                     static_cast<int>(strokeRadius / scale.y) + 1,
                     static_cast<int>(strokeRadius / scale.z) + 1};
    if (!strokeThreeDim) {
        axisSet(reach, normalAxis, 0);
    }
    HoleFillRequest request;
    request.strokeMin = strokeBox->first - reach;
    request.strokeMax = strokeBox->second + reach;
    request.soid = strokeSoid;
    request.view = static_cast<brush_t::view_t>(viewportType);

    const auto report = state->viewer->suspend([&request]{ return fillEnclosedHoles(request); });
    if (report.voxelsFilled != 0) {
        state->viewer->mainWindow.statusBar()->showMessage(report.message, 6000);
        state->viewer->run();
    }
    strokeBox = boost::none;
}

void ViewportOrtho::resetTexture(const std::size_t layerCount) {
    resliceNecessary = decltype(resliceNecessary)(layerCount);
    resliceNecessaryCubes = decltype(resliceNecessaryCubes)(layerCount);
    for (auto && elem : resliceNecessary) {
        elem = true;// can’t use vector init ctor for atomics
    }
    const bool changedLayerCount{layerCount != texture.texHandle.size()};
    const bool changedTextureSize{!texture.texHandle.empty() && texture.size != texture.texHandle.front().width()};
    makeCurrent();
    // Qt 6 keeps a context() whose creation failed (no OpenGL, as offscreen); no texture can be made in it
    if (context() != nullptr && context()->isValid() && (changedLayerCount || changedTextureSize)) {
        constexpr const QColor borderColor{0, 0, 255, 51};
        QImage image(texture.size, texture.size, QImage::Format_RGBA8888);
        image.fill(borderColor);
        texture.texHandle = decltype(texture.texHandle)(layerCount);
        texture.rawData = decltype(texture.rawData)(layerCount);
        for (std::size_t i{0}; i < layerCount; ++i) {
            auto & elem = texture.texHandle[i];
            elem.destroy();
            elem.setWrapMode(QOpenGLTexture::ClampToBorder);
            elem.setBorderColor(borderColor);
            elem.setData(image, QOpenGLTexture::DontGenerateMipMaps);// the filters are Nearest or Linear, which never read the other levels
            elem.release();
        }
        if (state->gpuSlicer && viewportType == ViewportType::VIEWPORT_XY) {
            state->viewer->layers.clear();
            for (const auto & dset : Dataset::datasets) {
                state->viewer->layers.emplace_back(*context());
                state->viewer->layers.back().isOverlayData = dset.isOverlay();
                state->viewer->layers.back().createBogusCube(dset.cubeShape, dset.gpuCubeShape);
            }
            makeCurrent();// reset the surface
        }
        applyTextureFilter();
    }
}

void ViewportOrtho::applyTextureFilter() {
    for (std::size_t layerId{0}; layerId < texture.texHandle.size(); ++layerId) {
        setTextureFilter(layerId, Dataset::datasets[layerId].renderSettings.textureFilter);
    }
}

void ViewportOrtho::setTextureFilter(std::size_t layerId, const QOpenGLTexture::Filter textureFilter) {
    auto & elem = texture.texHandle[layerId];
    if (elem.isCreated()) {
        elem.setMinMagFilters(textureFilter, textureFilter);
    }
}

void ViewportOrtho::sendCursorPosition() {
    if (hasCursor) {
        emit cursorPositionChanged(getCoordinateFromOrthogonalClick(mapFromGlobal(QCursor::pos()), *this), viewportType);
    }
}

float ViewportOrtho::displayedEdgeLenghtXForZoomFactor(const float zoomFactor) const {
    float FOVinDCs = ((float)state->M) - 1.f;
    float result = FOVinDCs * Dataset::current().cubeShape.x / static_cast<float>(texture.size);// FIXME
    return (std::floor((result * zoomFactor) / 2. / texture.texUnitsPerDataPx) * texture.texUnitsPerDataPx)*2;
}

void ViewportOrtho::zoom(const float step) {
    state->viewer->zoom(step);
}

void ViewportOrtho::takeSnapshotDatasetSize(SnapshotOptions o) {
    o.size = width() / screenPxXPerDataPx / Dataset::current().scaleFactor.componentMul(v1).length();
    takeSnapshot(o);
}
