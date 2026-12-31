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

#include "annotation/annotation.h"
#include "dataset.h"
#include "widgets/viewports/viewportarb.h"
#include "widgets/viewports/viewportbase.h"
#include "widgets/viewports/viewportortho.h"
#include "widgets/viewports/viewport3d.h"

#include "functions.h"
#include "gui_wrapper.h"
#ifdef KNOSSOS_PYTHON
#include "scriptengine/scripting.h"
#endif
#include "segmentation/cubeloader.h"
#include "segmentation/segmentation.h"
#include "segmentation/segmentationsplit.h"
#include "segmentation/floodfill.h"
#include "segmentation/shapeinterpolation.h"
#include "skeleton/skeletonizer.h"
#include "skeleton/tree.h"
#include "stateInfo.h"
#include "viewer.h"
#include "widgets/preferences/navigationtab.h"
#include "widgets/mainwindow.h"

#include "segmentation/undostack.h"

#include <QApplication>
#include <QMessageBox>
#include <QNativeGestureEvent>
#include <QStatusBar>

#include <optional>

#include <boost/optional.hpp>

#include <cstdlib>
#include <unordered_set>

void merging(const QMouseEvent *event, ViewportOrtho & vp) {
    auto & seg = Segmentation::singleton();
    const auto brushCenter = getCoordinateFromOrthogonalClick(event->pos(), vp);
    const auto subobjectIds = readVoxels(brushCenter, seg.brush.value());
    for (const auto & subobjectPair : subobjectIds) {
        if (seg.selectedObjectsCount() == 1) {
            const auto soid = subobjectPair.first;
            const auto pos = subobjectPair.second;
            auto & subobject = seg.subobjectFromId(soid, pos);
            const auto objectToMergeIdx = seg.smallestImmutableObjectContainingSubobject(subobject);
            // if clicked object is currently selected, an unmerge is requested
            if (seg.isSelected(subobject)) {
                if (event->modifiers().testFlag(Qt::ShiftModifier)) {
                    if (event->modifiers().testFlag(Qt::ControlModifier)) {
                        seg.selectObjectFromSubObject(subobject, pos);
                        seg.unmergeSelectedObjects(pos);
                    } else {
                        if(seg.isSelected(objectToMergeIdx)) { // if no other object to unmerge, just unmerge subobject
                            seg.selectObjectFromSubObject(subobject, pos);
                        }
                        else {
                            seg.selectObject(objectToMergeIdx);
                        }
                        seg.unmergeSelectedObjects(pos);
                    }
                }
            } else { // object is not selected, so user wants to merge
                if (!event->modifiers().testFlag(Qt::ShiftModifier)) {
                    if (event->modifiers().testFlag(Qt::ControlModifier)) {
                        seg.selectObjectFromSubObject(subobject, pos);
                    } else {
                        seg.selectObject(objectToMergeIdx);//select largest object
                    }
                }
                if (seg.selectedObjectsCount() >= 2) {
                    seg.mergeSelectedObjects();
                }
            }
            seg.touchObjects(soid);
        }
    }
}

/* Refuses a paint at the wrong magnification, and offers to fix it.
 *
 * KNOSSOS already refused this — both for the annotation-wide brush lock and for a running
 * interpolation chain — but silently, so the brush simply did nothing and there was no way
 * to tell why. Offering the switch turns it into one click rather than an error. The
 * dialog is shown once per drag; a stroke is dozens of stamps. A fill is one gesture, so
 * it asks every time. */
bool magBlocksPainting(ViewportOrtho & vp, const bool fill) {
    const auto currentMag = Dataset::datasets[Segmentation::singleton().layerId].magIndex;
    auto & si = ShapeInterpolation::singleton();
    std::optional<std::size_t> wanted;
    QString reason;
    if (Annotation::singleton().magLock && currentMag != Annotation::singleton().magLock.value()) {
        wanted = Annotation::singleton().magLock.value();
        reason = QObject::tr("Painting is locked to magnification %1.").arg(magFromIndex(*wanted));
    } else if (si.active() && currentMag != si.magnificationIndex()) {
        wanted = si.magnificationIndex();
        reason = QObject::tr("This interpolation chain was started at magnification %1.").arg(magFromIndex(*wanted));
    }
    if (!wanted) {
        return false;
    }
    if (fill || !vp.magWarningShownThisStroke) {
        vp.magWarningShownThisStroke = vp.magWarningShownThisStroke || !fill;
        state->viewer->mainWindow.warnShapeInterpolation(reason);
        QMessageBox prompt{QApplication::activeWindow()};
        prompt.setIcon(QMessageBox::Warning);
        prompt.setText(reason);
        prompt.setInformativeText((fill ? QObject::tr("You are viewing magnification %1, so nothing was filled.")
                                        : QObject::tr("You are viewing magnification %1, so nothing was painted."))
                                      .arg(magFromIndex(currentMag)));
        auto * confirm = prompt.addButton(QObject::tr("Switch to mag %1").arg(magFromIndex(*wanted)), QMessageBox::AcceptRole);
        prompt.addButton(QObject::tr("Stay here"), QMessageBox::RejectRole);
        state->viewer->suspend([&prompt]{ return prompt.exec(); });
        if (prompt.clickedButton() == confirm) {
            state->viewer->updateDatasetMag(static_cast<int>(magFromIndex(*wanted)));
        }
    }
    return true;
}

void segmentation_brush_work(const QMouseEvent *event, ViewportOrtho & vp) {
    if (magBlocksPainting(vp, false)) {
        return;
    }
    const Coordinate coord = getCoordinateFromOrthogonalClick(event->pos(), vp);
    auto & seg = Segmentation::singleton();

    if (Annotation::singleton().annotationMode.testFlag(AnnotationMode::ObjectMerge)) {
        merging(event, vp);
    } else if (Annotation::singleton().annotationMode.testFlag(AnnotationMode::Mode_Paint)) {//paint and erase
        if (event->modifiers().testFlag(Qt::AltModifier)) {
            merging(event, vp);
        } else {
            /* Background selected as the paint id means the stroke erases, with nothing
             * held down — the standing counterpart to Shift. */
            const bool eraseBackground = seg.paintingBackground();
            if (seg.createPaintObject && !seg.brush.isInverse() && !eraseBackground && seg.selectedObjectsCount() == 0) {
                seg.createAndSelectObject(coord);
            }
            if (eraseBackground || seg.selectedObjectsCount() > 0) {
                uint64_t soid = eraseBackground ? seg.getBackgroundId() : seg.paintSubobjectId(coord);
                auto brush = seg.brush.value();
                if (eraseBackground) {
                    // brush.inverse means "erase only what is selected", and nothing is —
                    // writing background outright is what selecting background asked for
                    brush.inverse = false;
                }
                const bool shapeInterpolation = Annotation::singleton().annotationMode.testFlag(AnnotationMode::Mode_ShapeInterpolation);
                if (shapeInterpolation) {
                    brush.mode = brush_t::mode_t::two_dim;// key slices are strictly planar
                    // Touching a previewed slice bakes it first, so the stroke edits a real
                    // outline instead of being the only thing on an otherwise empty slice.
                    // Must happen before the stroke, or an erase would be undone by the bake.
                    auto & si = ShapeInterpolation::singleton();
                    /* An erase does not bake a previewed slice.
                     *
                     * Baking exists so that touching up an interpolated outline edits a
                     * real one instead of dropping a stroke onto an empty slice. Rubbing
                     * out is the opposite intent: there is nothing of yours there to rub
                     * out yet, and baking first left a key slice — pinning the
                     * interpolation at that depth — as the result of an erase. */
                    const bool erasing = eraseBackground || brush.inverse;
                    if (si.active() && !erasing && si.normalAxisViewport() == static_cast<int>(vp.viewportType)) {
                        QString note;
                        if (si.materializeAt(axisGet(coord, si.normalAxis()), note)) {
                            state->viewer->mainWindow.warnShapeInterpolation(note);
                        }
                    }
                }

                const auto stamp = [&](const Coordinate & at){
                    writeVoxels(at, soid, brush);
                    // what the stroke covered, for the enclosed-hole pass on mouse release
                    if (!eraseBackground && !brush.inverse) {
                        vp.strokeBox = vp.strokeBox
                                ? std::make_pair(Coordinate{std::min(vp.strokeBox->first.x, at.x), std::min(vp.strokeBox->first.y, at.y), std::min(vp.strokeBox->first.z, at.z)},
                                                 Coordinate{std::max(vp.strokeBox->second.x, at.x), std::max(vp.strokeBox->second.y, at.y), std::max(vp.strokeBox->second.z, at.z)})
                                : std::make_pair(at, at);
                        vp.strokeRadius = std::max(vp.strokeRadius, brush.radius);
                        vp.strokeSoid = soid;
                        // the local copy, which shape interpolation forces to two_dim
                        vp.strokeThreeDim = brush.mode == brush_t::mode_t::three_dim;
                    }
                    if (shapeInterpolation) {
                        auto & si = ShapeInterpolation::singleton();
                        // An erase is absorbed against the chain's own id: absorbStamp reads
                        // the overlay back, so rubbed-out voxels fall out of the key slice.
                        // With no chain running there is nothing to absorb into — an erase
                        // must not start one on id 0.
                        if (!eraseBackground || si.active()) {
                            QString reason;
                            if (!si.absorbStamp(at, brush, eraseBackground ? si.subobjectId() : soid, reason)) {
                                state->viewer->mainWindow.warnShapeInterpolation(reason);
                            }
                        }
                    }
                };

                /* Fill in the gap since the last stamp.
                 *
                 * Mouse move events arrive far more slowly than a hand moves, so stamping
                 * only where the cursor was reported leaves a line of separate discs on a
                 * quick stroke. Walking the segment at half a brush radius closes it, and
                 * costs nothing on a slow stroke where consecutive samples are adjacent. */
                if (vp.lastBrushStamp) {
                    const auto from = vp.lastBrushStamp.get();
                    const floatCoordinate delta{static_cast<float>(coord.x - from.x), static_cast<float>(coord.y - from.y), static_cast<float>(coord.z - from.z)};
                    const auto & scale = Dataset::current().scales[0];
                    const auto radiusInVoxels = brush.radius / std::min({scale.x, scale.y, scale.z});
                    const auto stride = std::max(1.0, radiusInVoxels * 0.5);
                    // capped so a jump across the dataset can’t stall the stroke
                    const auto steps = std::min(256, static_cast<int>(std::ceil(delta.length() / stride)));
                    for (int i = 1; i < steps; ++i) {
                        const auto t = static_cast<float>(i) / steps;
                        stamp({from.x + static_cast<int>(std::lround(delta.x * t)),
                               from.y + static_cast<int>(std::lround(delta.y * t)),
                               from.z + static_cast<int>(std::lround(delta.z * t))});
                    }
                }
                stamp(coord);
                vp.lastBrushStamp = coord;
            }
        }
    }
}

/* 2D/3D flood fill, seeded at `coord`.
 *
 * Replaces the old middle-click bucket fill, which was bounded by whatever happened to be
 * on screen and which spilled into unloaded blocks — where every write was silently
 * dropped. This one stops at the edge of the loaded blocks and says so. */
void segmentation_flood_fill(const Coordinate & coord, ViewportOrtho & vp, const bool threeDimensional) {
    auto & seg = Segmentation::singleton();
    if (vp.viewportType != VIEWPORT_XY && vp.viewportType != VIEWPORT_XZ && vp.viewportType != VIEWPORT_ZY) {
        // a 2D fill needs an axis-aligned plane to stay in; the arbitrary viewport has none
        state->viewer->mainWindow.statusBar()->showMessage(QObject::tr("Fill: use one of the xy/xz/zy viewports."), 5000);
        return;
    }
    /* The same check as the brush's, with its explanation and offer to switch. A fill used to
     * return here without a word when painting was locked to another magnification, so G and
     * middle click simply did nothing. It also never checked a running interpolation chain's
     * magnification, so a fill at another one went ahead and was then read into the chain's
     * key slices. */
    if (magBlocksPainting(vp, true)) {
        return;
    }
    /* Filling with the background id is an erase: the connected region the seed lands in
     * is replaced with background rather than with a label, which is how a chunk of a label
     * gets rubbed out in one gesture.
     *
     * Deliberately *not* keyed off brush.inverse. Shift already means "3D" for a fill, and
     * it sets the brush's inverse flag at the same time, so Shift + G was a 3D erase and
     * there was no way to ask for a 3D fill at all. Erasing has its own standing selector
     * now — the background paint id — which leaves Shift free to mean one thing. */
    const bool erasing = seg.paintingBackground();
    if (!erasing) {
        if (seg.createPaintObject && seg.selectedObjectsCount() == 0) {
            seg.createAndSelectObject(coord);
        }
        if (seg.selectedObjectsCount() == 0) {
            return;
        }
    }

    FloodFillRequest request;
    request.seed = coord;
    request.fillsoid = erasing ? seg.getBackgroundId() : seg.paintSubobjectId(coord);
    request.threeDimensional = threeDimensional;
    request.view = static_cast<brush_t::view_t>(vp.viewportType);
    request.mayLoadCubes = Segmentation::singleton().floodFillMayLoadCubes;

    auto report = state->viewer->suspend([&]{ return runFloodFill(request, &state->viewer->mainWindow); });
    if (report.revert) {
        // closed as one step when runFloodFill() returned, so the newest one is the fill
        UndoStack::singleton().undoDiscarding(&state->viewer->mainWindow);
        report.didSomething = false;
    }
    auto message = report.message;

    if (report.didSomething && Annotation::singleton().annotationMode.testFlag(AnnotationMode::Mode_ShapeInterpolation)) {
        auto & si = ShapeInterpolation::singleton();
        if (!si.active()) {
            if (!erasing) {// an erase is a cleanup, not the start of anything
                message += " " + QObject::tr("Paint a stroke first — a fill alone doesn’t start a chain.");
            }
        } else {
            /* absorbRegion() re-reads the overlay, so it takes paint and erase alike as
             * long as it is handed the chain's own id — the erased voxels simply come back
             * as "not the chain's id" and drop out of the key slice.
             *
             * A 3D fill spans depths, and each key slice it crossed has to be re-read or it
             * would keep claiming voxels the fill has already changed. Only depths that
             * actually hold a key slice cost anything. */
            const auto soid = erasing ? si.subobjectId() : request.fillsoid;
            const auto seedDepth = axisGet(coord, si.normalAxis());
            const auto first = axisGet(report.filledMin, si.normalAxis());
            const auto last = axisGet(report.filledMax, si.normalAxis());
            const auto depthStep = std::max(1, axisGet(si.voxelStep(), si.normalAxis()));
            for (auto depth = first; depth <= last; depth += depthStep) {
                if (depth == seedDepth || si.hasSliceAt(depth)) {
                    QString reason;
                    if (!si.absorbRegion(coord, report.filledMin, report.filledMax, depth, soid, reason)) {
                        message += " " + reason;
                        break;// they would all fail the same way
                    }
                }
            }
        }
    }
    state->viewer->mainWindow.statusBar()->showMessage(message, 8000);
    state->viewer->run();
}

void ViewportOrtho::handleMouseHover(const QMouseEvent *event) {
    auto coord = getCoordinateFromOrthogonalClick(event->pos(), *this);
    emit cursorPositionChanged(coord, viewportType);
#ifdef KNOSSOS_PYTHON
    auto subObjectId = readVoxel(coord);// for plugins only
    EmitOnCtorDtor eocd(&SignalRelay::Signal_EventModel_handleMouseHover, state->signalRelay, coord, subObjectId, viewportType, event);
#endif
    update();// brush
    ViewportBase::handleMouseHover(event);
}

void startNodeSelection(const int x, const int y, const ViewportType vpType, const Qt::KeyboardModifiers modifiers) {
    state->viewerState->nodeSelectionSquare.first.x = x;
    state->viewerState->nodeSelectionSquare.first.y = y;

    // reset second point from a possible previous selection square.
    state->viewerState->nodeSelectionSquare.second = state->viewerState->nodeSelectionSquare.first;
    state->viewerState->nodeSelectSquareData = std::make_pair(vpType, modifiers);
}

void ViewportBase::handleLinkToggle(const QMouseEvent & event) {
    auto * activeNode = state->skeletonState->activeNode;
    auto clickedNode = pickNode(event.position().toPoint().x(), event.position().toPoint().y(), 10);
    if (clickedNode && activeNode != nullptr) {
        checkedToggleNodeLink(*activeNode, clickedNode.get());
    }
}

void ViewportBase::handleMouseButtonLeft(const QMouseEvent *event) {
    if (Annotation::singleton().annotationMode.testFlag(AnnotationMode::NodeSelection)) {
        const bool selection = event->modifiers().testFlag(Qt::ShiftModifier) || event->modifiers().testFlag(Qt::ControlModifier);
        if (selection) {
            startNodeSelection(event->pos().x(), event->pos().y(), viewportType, event->modifiers());
            return;
        }
        //Set Connection between Active Node and Clicked Node
        else if (QApplication::keyboardModifiers() == Qt::ALT) {
            handleLinkToggle(*event);
        }
    }
}

void ViewportBase::handleMouseButtonMiddle(const QMouseEvent *event) {
    if (event->modifiers().testFlag(Qt::ShiftModifier) && Annotation::singleton().annotationMode.testFlag(AnnotationMode::NodeEditing)) {
        handleLinkToggle(*event);
    }
}

void ViewportOrtho::handleMouseButtonMiddle(const QMouseEvent *event) {
    if (event->modifiers().testFlag(Qt::NoModifier) && Annotation::singleton().annotationMode.testFlag(AnnotationMode::NodeEditing)) {
        if (auto clickedNode = pickNode(event->position().toPoint().x(), event->position().toPoint().y(), 10)) {
            draggedNode = &clickedNode.get();
        }
    }
    ViewportBase::handleMouseButtonMiddle(event);
}

/* In shape interpolation the right button adopts slices rather than painting.
 *
 * Paintera puts replace on left and add on right, and with Shift+left already painting
 * there is nothing for a plain right drag to do that Shift+left does not. Shift+right is
 * left alone as erase — it is the established gesture and removing it would leave the mode
 * with no way to rub anything out. */
bool rightButtonAdoptsSlices(const QMouseEvent *event) {
    return Annotation::singleton().annotationMode.testFlag(AnnotationMode::Mode_ShapeInterpolation)
            && !event->modifiers().testFlag(Qt::ShiftModifier);
}

void ViewportOrtho::handleMouseButtonRight(const QMouseEvent *event) {
    const auto & annotationMode = Annotation::singleton().annotationMode;
    if (annotationMode.testFlag(AnnotationMode::Brush)) {
        if (rightButtonAdoptsSlices(event)) {
            return;// handled on release, so a drag can still be told from a click
        }
        Segmentation::singleton().brush.setInverse(event->modifiers().testFlag(Qt::ShiftModifier));
        segmentation_brush_work(event, *this);
        return;
    }
    if (!annotationMode.testFlag(AnnotationMode::NodeEditing)) {
        return;
    }
    Coordinate clickedCoordinate = getCoordinateFromOrthogonalClick(event->pos(), *this);
    if (Annotation::singleton().outsideMag1MovementArea(clickedCoordinate)) {
        return;
    }
    /* In merge tracing, placing a node merges its fragment into the tree's object, so the
     * placement is an undo step — undone by removing the node, which takes the merge with it.
     * See UndoEntry::placedNodeId. */
    std::optional<UndoScope> mergeTracingUndo;
    if (annotationMode.testFlag(AnnotationMode::Mode_MergeTracing)) {
        mergeTracingUndo.emplace(QObject::tr("Place node"));
    }
    const quint64 subobjectId = readVoxel(clickedCoordinate);
    const bool background = subobjectId == Segmentation::singleton().getBackgroundId();
    if (annotationMode.testFlag(AnnotationMode::Mode_MergeTracing) && background && !event->modifiers().testFlag(Qt::ControlModifier)) {
        return;
    }

    nodeListElement * oldNode = state->skeletonState->activeNode;
    boost::optional<nodeListElement &> newNode;

    if (annotationMode.testFlag(AnnotationMode::LinkedNodes)) {
        if (oldNode == nullptr || state->skeletonState->activeTree->nodes.empty()) {
            //no node to link with or empty tree
            newNode = Skeletonizer::singleton().UI_addSkeletonNode(clickedCoordinate, viewportType);
        } else if (event->modifiers().testFlag(Qt::ControlModifier)) {
            if (Annotation::singleton().annotationMode.testFlag(AnnotationMode::Mode_MergeTracing)) {
                const auto splitNode = Skeletonizer::singleton().UI_addSkeletonNode(clickedCoordinate, viewportType);
                if (splitNode) {
                    const auto comment = background ? "ecs" : "split";
                    Skeletonizer::singleton().setSubobject(splitNode.get(), subobjectId);
                    Skeletonizer::singleton().setComment(splitNode.get(), comment);
                    Skeletonizer::singleton().setActiveNode(oldNode);
                }
            } else if (auto stumpNode = Skeletonizer::singleton().addSkeletonNodeAndLinkWithActive(clickedCoordinate, viewportType, false)) {
                //Add a "stump", a branch node to which we don't automatically move.
                Skeletonizer::singleton().pushBranchNode(stumpNode.get());
                Skeletonizer::singleton().setActiveNode(oldNode);
            }
        } else {
            const auto lastPos = state->skeletonState->activeNode->position;
            newNode = Skeletonizer::singleton().addSkeletonNodeAndLinkWithActive(clickedCoordinate, viewportType, true);
            if (!newNode) {
                return;
            }
            const auto movement = clickedCoordinate - lastPos;
            //Highlight the viewport with the biggest movement component
            if ((std::abs(movement.x) >= std::abs(movement.y)) && (std::abs(movement.x) >= std::abs(movement.z))) {
                state->viewerState->highlightVp = VIEWPORT_ZY;
            } else if ((std::abs(movement.y) >= std::abs(movement.x)) && (std::abs(movement.y) >= std::abs(movement.z))) {
                state->viewerState->highlightVp = VIEWPORT_XZ;
            } else {
                state->viewerState->highlightVp = VIEWPORT_XY;
            }
            //Determine the directions for the f and d keys based on the signs of the movement components along the three dimensions
            state->viewerState->tracingDirection = movement;

            //Additional move of specified steps along tracing direction
            if (state->viewerState->autoTracingMode == Recentering::AheadOfNode) {
                floatCoordinate walking{movement};
                const auto factor = state->viewerState->autoTracingSteps / walking.length();
                clickedCoordinate += Coordinate(std::lround(movement.x * factor), std::lround(movement.y * factor), std::lround(movement.z * factor));
            }

            clickedCoordinate = clickedCoordinate.capped({0, 0, 0}, Dataset::current().boundary);// Do not allow clicks outside the dataset

            if(state->skeletonState->synapseState == Synapse::State::PostSynapse) {
                //The synapse workflow has been interrupted
                //Reset the synapse
                auto & tempSynapse = state->skeletonState->temporarySynapse;
                if (tempSynapse.getPreSynapse()) { tempSynapse.getPreSynapse()->isSynapticNode = false; }
                Skeletonizer::singleton().delTree(tempSynapse.getCleft()->treeID);
                tempSynapse = Synapse(); //reset temporary class
                state->skeletonState->synapseState = Synapse::State::PreSynapse;
                state->viewer->window->setSynapseState(SynapseState::Off); //reset statusbar entry
            }
        }
    } else { // unlinked
        newNode = Skeletonizer::singleton().UI_addSkeletonNode(clickedCoordinate,viewportType);
    }

    if (newNode) {
        if (Annotation::singleton().annotationMode.testFlag(AnnotationMode::Mode_MergeTracing)) {
            Skeletonizer::singleton().setSubobjectSelectAndMergeWithPrevious(newNode.get(), subobjectId, oldNode);
            UndoStack::singleton().notePlacedNode(newNode.get().nodeID);
        }
        // Move to the new node position
        if (state->viewerState->autoTracingMode != Recentering::Off) {
            if (viewportType == VIEWPORT_ARBITRARY) {
                state->viewer->setPositionWithRecenteringAndRotation(clickedCoordinate);
            } else if (Annotation::singleton().annotationMode.testFlag(AnnotationMode::Mode_MergeTracing)
                       && newNode->correspondingTree != nullptr && newNode->correspondingTree->nodes.size() == 1) {
                /* The first node of a new skeleton: at once, not panned. Remote::process()
                 * animates anything closer than half a supercube at the movement speed, which
                 * is the keyboard's speed too, so the hop to a new object took a second or
                 * more, during which the next click could land on a moving view.
                 *
                 * Only the first: along a skeleton the pan is what keeps you oriented, and
                 * jumping at every node of a long one is jarring. */
                state->viewer->jumpTo(clickedCoordinate);
            } else {
                state->viewer->setPositionWithRecentering(clickedCoordinate);
            }
        }
        auto & mainWin = *state->viewer->window;
        if (mainWin.segmentState == SegmentState::Off_Once) {
            mainWin.setSegmentState(SegmentState::On);
        }
        if(state->skeletonState->synapseState == Synapse::State::PostSynapse && state->skeletonState->activeTree->nodes.size() == 1) {
            auto & tempSynapse = state->skeletonState->temporarySynapse;
            tempSynapse.setPostSynapse(*state->skeletonState->activeNode);
            if (tempSynapse.getCleft() && tempSynapse.getPreSynapse() && tempSynapse.getPostSynapse()) {
                Skeletonizer::singleton().addFinishedSynapse(*tempSynapse.getCleft(), *tempSynapse.getPreSynapse(), *tempSynapse.getPostSynapse()); //move finished synapse to our synapse vector
            }
            state->skeletonState->synapseState = Synapse::State::PreSynapse;
            tempSynapse = Synapse(); //reset temporary class
            state->viewer->window->toggleSynapseState(); //update statusbar
        }
    }
    ViewportBase::handleMouseButtonRight(event);
}

floatCoordinate ViewportOrtho::handleMovement(const QPoint & pos) {
    const QPointF posDelta(xrel(pos.x()), yrel(pos.y()));
    const QPointF arbitraryMouseSlide = {-posDelta.x() / screenPxXPerMag1Px, -posDelta.y() / screenPxYPerMag1Px};
    const auto move = v1 * arbitraryMouseSlide.x() - v2 * arbitraryMouseSlide.y();
    return move;
}

void ViewportBase::handleMouseMotionLeftHold(const QMouseEvent *event) {
    // pull selection square
    if (state->viewerState->nodeSelectSquareData.first != -1) {
        state->viewerState->nodeSelectionSquare.second.x = event->pos().x();
        state->viewerState->nodeSelectionSquare.second.y = event->pos().y();
        update();
    }
}

void Viewport3D::handleMouseMotionLeftHold(const QMouseEvent *event) {
    if (event->modifiers() == Qt::NoModifier) {
        if (Segmentation::singleton().volume_render_toggle) {
            auto & seg = Segmentation::singleton();
            seg.volume_mouse_move_x -= xrel(event->position().toPoint().x());
            seg.volume_mouse_move_y -= yrel(event->position().toPoint().y());
        } else {
            translateX += -xrel(event->position().toPoint().x()) / screenPxXPerDataPx * Dataset::current().scales[0].x;
            translateY += -yrel(event->position().toPoint().y()) / screenPxXPerDataPx * Dataset::current().scales[0].x;
        }
        update();
    }
    ViewportBase::handleMouseMotionLeftHold(event);
}

/* Shift + left is a second paint gesture alongside right drag, for anyone whose hand
 * expects Paintera's left-button painting. It always paints and never erases: Shift is
 * KNOSSOS's erase modifier, so the brush's inverse flag is overridden for these strokes.
 * Erasing stays on Shift + right drag. */
bool ViewportOrtho::shiftLeftPaint(const QMouseEvent *event) {
    if (!Annotation::singleton().annotationMode.testFlag(AnnotationMode::Brush)
            || !event->modifiers().testFlag(Qt::ShiftModifier)
            || event->modifiers().testFlag(Qt::ControlModifier)
            || event->modifiers().testFlag(Qt::AltModifier)) {
        return false;
    }
    auto & brush = Segmentation::singleton().brush;
    const auto wasInverse = brush.isInverse();
    brush.setInverse(false);
    segmentation_brush_work(event, *this);
    brush.setInverse(wasInverse);
    return true;
}

void ViewportOrtho::handleMouseMotionLeftHold(const QMouseEvent *event) {
    if (shiftLeftPaint(event)) {
        return;
    }
    if (event->modifiers() == Qt::NoModifier) {
        state->viewer->userMove(handleMovement(event->pos()), USERMOVE_HORIZONTAL, n);
    }
    ViewportBase::handleMouseMotionLeftHold(event);
}

/* Clicking an already-painted slice pulls it into the chain, so slices drawn before
 * entering the mode — or in a previous session — don't have to be redrawn.
 *
 * Plain click adopts the chain's own object. Ctrl+click on a *different* object relabels
 * that object's voxels in this plane to the chain's id and adopts the result: a
 * voxel-level steal of the outline, which leaves their object intact everywhere else. */
bool ViewportOrtho::shapeInterpolationAdopt(const QMouseEvent *event, const Coordinate & clickPos, const bool replace) {
    if (!Annotation::singleton().annotationMode.testFlag(AnnotationMode::Mode_ShapeInterpolation)
            || Annotation::singleton().outsideMovementArea(clickPos)) {
        return false;
    }
    auto & si = ShapeInterpolation::singleton();
    auto & seg = Segmentation::singleton();
    const auto clicked = readVoxel(clickPos);
    const bool steal = event->modifiers().testFlag(Qt::ControlModifier);
    if (clicked == seg.getBackgroundId()) {
        // Interpolated voxels are not in the overlay until the chain is accepted, so they
        // read as background — but clicking one should still get you back to the object
        // the chain is building, the same as clicking one of its key slices.
        if (!steal && si.active() && si.covers(clickPos)) {
            if (seg.currentPaintSubobjectId().value_or(seg.getBackgroundId()) != si.subobjectId()) {
                seg.clearObjectSelection();
                seg.selectMergedObjectFromSubObject(si.subobjectId(), clickPos);
                state->viewer->mainWindow.warnShapeInterpolation(tr("Back on id %1, the object this chain is building.").arg(si.subobjectId()));
                state->viewer->run();
            }
            return true;
        }
        return false;// clicking empty space still means "deselect", as everywhere else
    }

    /* A chain nothing has been done on yet is not worth holding on to: clicking a different
     * object moves it there, as if the first click had been on this one. Once there is work
     * in the chain, a click elsewhere is only a selection, as below. */
    const auto previous = si.subobjectId();
    const bool switching = si.active() && !steal && clicked != previous && !si.hasWork();
    if (switching) {
        si.reset();
    }
    if (!si.active()) {
        if (steal) {
            return false;// nothing to steal into yet
        }
        // no chain running: adopt the clicked object and start one in this viewport
        seg.clearObjectSelection();
        seg.selectMergedObjectFromSubObject(clicked, clickPos);
        si.beginAt(static_cast<brush_t::view_t>(viewportType), clicked);
        if (switching) {
            state->viewer->mainWindow.warnShapeInterpolation(tr("Now interpolating id %1 instead of %2, which had no work in the chain yet.").arg(clicked).arg(previous));
        }
    } else if (!steal && clicked != si.subobjectId()) {
        return false;// a plain click on someone else's object is still just a selection
    } else if (!steal && seg.currentPaintSubobjectId().value_or(seg.getBackgroundId()) != clicked) {
        // clicking back onto the chain's own object after having selected another one:
        // switch the brush back to it, which is the only way back without typing the id
        seg.clearObjectSelection();
        seg.selectMergedObjectFromSubObject(clicked, clickPos);
        state->viewer->mainWindow.warnShapeInterpolation(tr("Back on id %1, the object this chain is building.").arg(clicked));
        state->viewer->run();
        return true;
    } else if (si.normalAxisViewport() != static_cast<int>(viewportType)) {
        state->viewer->mainWindow.warnShapeInterpolation(tr("This chain runs in the %1 plane.").arg(si.planeName()));
        return true;
    }

    QString note;
    // suspended so the viewports don't churn while the loader is walked across blocks
    const auto adopted = state->viewer->suspend([&]{
        return si.adoptPlaneAt(clickPos, note, replace, steal ? std::optional<std::uint64_t>{clicked} : std::nullopt, &state->viewer->mainWindow);
    });
    state->viewer->mainWindow.warnShapeInterpolation(note);
    if (adopted) {
        state->viewer->run();
    }
    return true;
}

void ViewportOrtho::handleMouseButtonLeft(const QMouseEvent *event) {
    if (shiftLeftPaint(event)) {
        return;
    }
    ViewportBase::handleMouseButtonLeft(event);
}

void Viewport3D::handleMouseMotionRightHold(const QMouseEvent *event) {
    if (event->modifiers() == Qt::NoModifier && state->skeletonState->rotationcounter == 0) {
        state->skeletonState->rotdx += 90.0 * xrel(event->position().toPoint().x()) / width();
        state->skeletonState->rotdy += 90.0 * yrel(event->position().toPoint().y()) / height();
        update();
    }
    ViewportBase::handleMouseMotionRightHold(event);
}

void ViewportOrtho::handleMouseMotionRightHold(const QMouseEvent *event) {
    if (Annotation::singleton().annotationMode.testFlag(AnnotationMode::Brush) && !rightButtonAdoptsSlices(event)) {
        const bool notOrigin = event->pos() != mouseDown;//don’t do redundant work
        if (notOrigin) {
            segmentation_brush_work(event, *this);
        }
    }
    ViewportBase::handleMouseMotionRightHold(event);
}

void ViewportOrtho::handleMouseMotionMiddleHold(const QMouseEvent *event) {
    if (Annotation::singleton().annotationMode.testFlag(AnnotationMode::NodeEditing) && draggedNode != nullptr) {
        const auto moveAccurate = handleMovement(event->pos());
        arbNodeDragCache += moveAccurate;//accumulate subpixel movements
        Coordinate moveTrunc = arbNodeDragCache;//truncate
        arbNodeDragCache -= moveTrunc;//only keep remaining fraction
        const auto newPos = draggedNode->position - moveTrunc;
        Skeletonizer::singleton().setPosition(*draggedNode, newPos);
    }
    ViewportBase::handleMouseMotionMiddleHold(event);
}

void ViewportBase::handleMouseReleaseLeft(const QMouseEvent *event) {
    auto & skeleton = *state->skeletonState;
    if (mouseDown == event->pos()) { // mouse click
        skeleton.meshLastClickInformation = pickMesh(event->pos());
        if (skeleton.meshLastClickInformation) {
            Skeletonizer::singleton().setActiveTreeByID(skeleton.meshLastClickInformation.get().treeId);
        }
        skeleton.jumpToSkeletonNext = !skeleton.meshLastClickInformation;
    }

    if (Annotation::singleton().annotationMode.testFlag(AnnotationMode::NodeSelection)) {
        QSet<nodeListElement*> selectedNodes;
        int diffX = std::abs(state->viewerState->nodeSelectionSquare.first.x - event->pos().x());
        int diffY = std::abs(state->viewerState->nodeSelectionSquare.first.y - event->pos().y());
        const auto boundedX = std::max(0, std::min(width(), event->pos().x()));
        const auto boundedY = std::max(0, std::min(height(), event->pos().y()));
        bool clicked = false;
        bool boxed = false;
        if ((diffX < 5 && diffY < 5) || (event->pos() - mouseDown).manhattanLength() < 5) { // interpreted as click instead of drag
            // mouse released on same spot on which it was pressed down: single node selection
            auto selectedNode = pickNode(boundedX, boundedY, 10);
            if (selectedNode) {
                selectedNodes = {&selectedNode.get()};
                clicked = true;
            }
        } else if (state->viewerState->nodeSelectSquareData.first != -1) {
            selectedNodes = nodeSelection(boundedX, boundedY);
            boxed = true;
        }
        const bool toggle = state->viewerState->nodeSelectSquareData.second == Qt::ControlModifier;
        if (clicked && Annotation::singleton().annotationMode.testFlag(AnnotationMode::Mode_MergeTracing)) {
            Skeletonizer::singleton().clickTree(**std::begin(selectedNodes), toggle);
        } else if (state->viewerState->nodeSelectSquareData.first != -1 || !selectedNodes.empty()) {//only select no nodes if we drew a selection rectangle
            if (toggle) {
                Skeletonizer::singleton().toggleSelection(selectedNodes);
            } else {
                Skeletonizer::singleton().select(selectedNodes);
            }
            // merge tracing works on trees — the watershed splits by the selected ones
            if (boxed && !selectedNodes.empty() && Annotation::singleton().annotationMode.testFlag(AnnotationMode::Mode_MergeTracing)) {
                Skeletonizer::singleton().selectTreesOfBoxedNodes(selectedNodes, toggle);
            }
        }
        state->viewerState->nodeSelectSquareData = std::make_pair(-1, Qt::NoModifier);//disable node selection square
    }
}

void ViewportOrtho::handleMouseReleaseLeft(const QMouseEvent *event) {
    if (shiftLeftPaint(event)) {
        state->viewer->userMoveClear();
        ViewportBase::handleMouseReleaseLeft(event);
        return;
    }
    auto & segmentation = Segmentation::singleton();
    const auto clickPos = getCoordinateFromOrthogonalClick(event->pos(), *this);
    if (event->pos() == mouseDown && shapeInterpolationAdopt(event, clickPos, true)) {// left replaces
        ViewportBase::handleMouseReleaseLeft(event);
        return;
    }
    if (!Annotation::singleton().outsideMovementArea(clickPos) && Annotation::singleton().annotationMode.testFlag(AnnotationMode::ObjectSelection)) { // in task mode the object should not be switched
        if (event->pos() == mouseDown) {// mouse click
            const auto subobjectId = readVoxel(clickPos);
            if (subobjectId == segmentation.getBackgroundId()) {
                /* Clicking unlabelled data selects the background as the thing being
                 * painted, so the brush and the fills erase from here on.
                 *
                 * It is the only way to pick id 0 with the mouse: 0 is not an object, so
                 * the empty space itself is the only thing there is to click. Restricted to
                 * brush modes — with no brush there is no paint id to change and this would
                 * just be a way to lose a selection by missing. Ctrl is the add-to-selection
                 * modifier and is left alone. */
                if (Annotation::singleton().annotationMode.testFlag(AnnotationMode::Brush)
                        && !event->modifiers().testFlag(Qt::ControlModifier)
                        && !segmentation.paintingBackground()) {
                    segmentation.setPaintingBackground(true);
                    state->viewer->mainWindow.statusBar()->showMessage(
                        tr("Painting background — the brush and the fills now erase. Click a label, or type an id, to paint again."), 8000);
                }
            } else {// don’t select the unsegmented area as object
                auto & subobject = segmentation.subobjectFromId(subobjectId, clickPos);
                auto objIndex = segmentation.largestObjectContainingSubobject(subobject);
                Segmentation::singleton().setObjectLocation(objIndex, clickPos);
                if (!event->modifiers().testFlag(Qt::ControlModifier)) {
                    segmentation.clearObjectSelection();
                    segmentation.selectObject(objIndex);
                } else if (segmentation.isSelected(objIndex)) {// unselect if selected
                    segmentation.unselectObject(objIndex);
                } else { // select largest object
                    segmentation.selectObject(objIndex);
                }
                if (segmentation.isSelected(subobject)) {//touch other objects containing this subobject
                    segmentation.touchObjects(subobjectId);
                } else {
                    segmentation.untouchObjects();
                }
            }
        }
    }
    state->viewer->userMoveClear();//finish dataset drag

    ViewportBase::handleMouseReleaseLeft(event);
}

void ViewportOrtho::handleMouseReleaseRight(const QMouseEvent *event) {
    if (rightButtonAdoptsSlices(event)) {
        if (event->pos() == mouseDown) {// a click, not a drag
            shapeInterpolationAdopt(event, getCoordinateFromOrthogonalClick(event->pos(), *this), false);// right adds
        }
        ViewportBase::handleMouseReleaseRight(event);
        return;
    }
    if (Annotation::singleton().annotationMode.testFlag(AnnotationMode::Brush)) {
        if (event->pos() != mouseDown) {//merge took already place on mouse down
            segmentation_brush_work(event, *this);
        }
    }
    ViewportBase::handleMouseReleaseRight(event);
}

void ViewportOrtho::handleMouseReleaseMiddle(const QMouseEvent *event) {
    Coordinate clickedCoordinate = getCoordinateFromOrthogonalClick(event->pos(), *this);
    if (!Annotation::singleton().outsideMovementArea(clickedCoordinate)) {
#ifdef KNOSSOS_PYTHON
        EmitOnCtorDtor eocd(&SignalRelay::Signal_EventModel_handleMouseReleaseMiddle, state->signalRelay, clickedCoordinate, viewportType, event);
#endif
        const auto & mode = Annotation::singleton().annotationMode;
        if (mode.testFlag(AnnotationMode::Mode_Paint)) {
            // Shift picks the 3D fill; plain middle click is the 2D one
            segmentation_flood_fill(clickedCoordinate, *this, event->modifiers().testFlag(Qt::ShiftModifier));
        }
    }
    //finish node drag
    arbNodeDragCache = {};
    draggedNode = nullptr;

    ViewportBase::handleMouseReleaseMiddle(event);
}

bool ViewportBase::event(QEvent *event) {
    if (event->type() == QEvent::NativeGesture) {
        const auto & gesture = static_cast<const QNativeGestureEvent &>(*event);
        if (gesture.gestureType() == Qt::ZoomNativeGesture) {
            // value() is the change since the previous event of the pinch: 0.02 means 2 % larger
            pinchZoom(mapFromGlobal(gesture.globalPosition()), std::clamp(1 + gesture.value(), 0.5, 2.0));
            state->viewer->run();
            event->accept();
            return true;
        }
    }
    return QOpenGLWidget::event(event);
}

namespace {
// The coasting a trackpad adds after the fingers lift. Zooming may coast; stepping through
// slices and resizing the brush or a node must stop where the fingers stopped.
bool isMomentum(const QWheelEvent & event) {
    return event.phase() == Qt::ScrollMomentum;
}
}

void ViewportBase::handleWheelEvent(const QWheelEvent *event) {
    if (QApplication::activeWindow() != nullptr) {//only if active widget belongs to application
        activateWindow();//steal keyboard focus
    }
    setFocus();//get keyboard focus for this widget for viewport specific shortcuts
    // on mac scrolling is rotated with shift
    const auto scroll = std::abs(event->angleDelta().y()) > std::abs(event->angleDelta().x()) ? event->angleDelta().y() : event->angleDelta().x();
    if (isMomentum(*event)) {
        // the radius stops where the fingers stopped; see isMomentum()
    } else if (Annotation::singleton().annotationMode.testFlag(AnnotationMode::NodeEditing)
            && event->modifiers().testFlag(Qt::ShiftModifier)
            && state->skeletonState->activeNode != nullptr)
    {//change node radius
        const float radius = state->skeletonState->activeNode->radius + std::copysign(std::min(std::abs(scroll) / 120., 9.), scroll) * 0.1 * state->skeletonState->activeNode->radius;
        Skeletonizer::singleton().setRadius(*state->skeletonState->activeNode, radius);
    } else if (Annotation::singleton().annotationMode.testFlag(AnnotationMode::Brush) && event->modifiers().testFlag(Qt::ShiftModifier)) {
        auto & seg = Segmentation::singleton();
        auto curRadius = seg.brush.getRadius();
        // brush radius delta factor (float), as a function of current radius
        seg.brush.setRadius(curRadius + scroll / 120. * 0.1 * curRadius);
    }
    state->viewer->run();
}

void ViewportBase::applyZoom(const QWheelEvent *event, float direction) {
    zoom(std::pow(2, event->angleDelta().y() / 8. / 15. * zoomSpeed * direction));
}

void Viewport3D::zoomAround(const QPointF & pos, const float step) {
    const QPointF mouseRel{pos - 0.5 * QPointF(width(), height())};
    const auto oldZoom = zoomFactor;
    zoom(step);
    const auto oldFactor = state->skeletonState->volBoundary() / oldZoom;
    const auto newFactor = state->skeletonState->volBoundary() / zoomFactor;
    translateX += mouseRel.x() * (oldFactor - newFactor) / width();
    translateY += mouseRel.y() * (oldFactor - newFactor) / height();
}

void Viewport3D::pinchZoom(const QPointF & pos, const float magnification) {
    if (Segmentation::singleton().volume_render_toggle) {
        Segmentation::singleton().volume_mouse_zoom *= magnification;
    } else {
        zoomAround(pos, magnification);
    }
}

void Viewport3D::handleWheelEvent(const QWheelEvent *event) {
    if (event->modifiers() == Qt::NoModifier) {
        if(Segmentation::singleton().volume_render_toggle) {
            auto& seg = Segmentation::singleton();
            seg.volume_mouse_zoom *= 1 + 0.1 * event->angleDelta().y() / 120.;
        } else {
            zoomAround(event->position(), std::pow(2, event->angleDelta().y() / 8. / 15. * zoomSpeed));
        }
    }
    ViewportBase::handleWheelEvent(event);
}

void ViewportOrtho::handleWheelEvent(const QWheelEvent *event) {
    if (event->modifiers() == Qt::CTRL) { // Orthogonal VP or outside VP
        applyZoom(event, -1.0f);
    } else if (event->modifiers() == Qt::NoModifier && !isMomentum(*event)) {
        const auto scroll = state->viewerState->dropFrames * event->angleDelta().y() / 120.;
        state->viewer->userMove(Dataset::current().scaleFactor.componentMul(n) * -1 * scroll, USERMOVE_DRILL, n);
    }
    ViewportBase::handleWheelEvent(event);
}

void ViewportBase::handleKeyPress(const QKeyEvent *event) {
    const auto ctrl = event->modifiers().testFlag(Qt::ControlModifier);
    const auto alt = event->modifiers().testFlag(Qt::AltModifier);
    const auto shift = event->modifiers().testFlag(Qt::ShiftModifier);
    if (event->key() == Qt::Key_F11) {
        fullscreenAction.trigger();
    } else if (ctrl && shift && event->key() == Qt::Key_C) {
        if(state->skeletonState->activeNode && state->skeletonState->activeNode->isSynapticNode) {
            state->skeletonState->activeNode->correspondingSynapse->toggleDirection();
        }
    } else if (event->key() == Qt::Key_Shift) {
        if (!event->isAutoRepeat() && state->viewerState->keyRepeat) {// if ctrl was pressed initially don’t apply it again
            state->viewerState->repeatDirection *= 10;// increase movement speed
        }
        Segmentation::singleton().brush.setInverse(true);// enable erase mode on shift down
    } else if(event->key() == Qt::Key_I || event->key() == Qt::Key_O) {
        const float angle = shift ? -1: 1;
        switch(event->key()) {
        case Qt::Key_I:
            state->viewer->addRotation(QQuaternion::fromAxisAndAngle(state->viewer->viewportArb->n, angle));
            break;
        case Qt::Key_O:
            state->viewer->addRotation(QQuaternion::fromAxisAndAngle(state->viewer->viewportArb->v2, angle));
            break;
        }
    } else if(event->key() == Qt::Key_V) {
        if(ctrl) {
            emit pasteCoordinateSignal();
        }
    } else if(event->key() == Qt::Key_Space) {
        state->viewerState->showOnlyRawData = true;
        state->viewer->reslice_notify();
        state->viewer->mainWindow.forEachVPDo([] (ViewportBase & vp) {
            vp.showHideButtons(false);
        });
    } else if(event->key() == Qt::Key_Delete) {
        if (ctrl) {
            /* Cmd+fn+delete on a Mac, one key from Cmd+delete (erase the inventory's object), and
             * in every mode. It asks, as Delete trees in the Skeletons tab does, naming the tree:
             * only a tree whose nodes claim fragments (merge tracing) comes back on undo. */
            if (const auto * tree = state->skeletonState->activeTree; tree != nullptr && !event->isAutoRepeat()) {
                const auto treeID = tree->treeID;
                QMessageBox prompt{QApplication::activeWindow()};
                prompt.setIcon(QMessageBox::Question);
                prompt.setText(tree->getComment().isEmpty() ? tr("Delete tree %1?").arg(treeID)
                                                            : tr("Delete tree %1, “%2”?").arg(treeID).arg(tree->getComment()));
                // a merge tracing tree's deletion is an undo step (Skeletonizer::deleteTreeRecorded())
                const bool undoable = std::any_of(std::begin(tree->nodes), std::end(tree->nodes), [](const auto & node){ return node.properties.contains("subobjectId"); });
                prompt.setInformativeText((tree->nodes.size() == 1 ? tr("It has 1 node.") : tr("It has %1 nodes.").arg(tree->nodes.size()))
                                          + ' ' + (undoable ? tr("Undo puts it back, with its merges.") : tr("Deleting a tree can't be undone.")));
                auto * confirm = prompt.addButton(tr("Delete"), QMessageBox::AcceptRole);
                prompt.addButton(QMessageBox::Cancel);
                prompt.setDefaultButton(confirm);
                prompt.exec();
                if (prompt.clickedButton() == confirm && Skeletonizer::singleton().findTreeByTreeID(treeID) != nullptr) {
                    Skeletonizer::singleton().deleteTreeRecorded(treeID);
                }
            }
        } else if (Annotation::singleton().annotationMode.testFlag(AnnotationMode::NodeEditing) && !state->skeletonState->selectedNodes.empty()) {
            bool deleteNodes = true;
            if (state->skeletonState->selectedNodes.size() > 1) {
                QMessageBox prompt{QApplication::activeWindow()};
                prompt.setIcon(QMessageBox::Question);
                prompt.setText(tr("Delete selected nodes?"));
                QPushButton *confirmButton = prompt.addButton(tr("Delete"), QMessageBox::AcceptRole);
                prompt.addButton(tr("Cancel"), QMessageBox::RejectRole);
                prompt.exec();
                deleteNodes = prompt.clickedButton() == confirmButton;
            }
            if (deleteNodes) {
                Skeletonizer::singleton().deleteSelectedNodes();
            }
        }
    } else if (event->key() == Qt::Key_Backspace) {
        /* Backspace, the Mac's delete key, erases the selected object after asking: the
         * inventory's Erase button without going to its row. Delete (fn+⌫ on a Mac) stays
         * node deletion, above. Not in shape interpolation, where Backspace removes a key
         * slice of the chain (handleShapeInterpolationKey()), and erasing the object being
         * painted would be a nasty surprise.
         * Ctrl/Cmd+Backspace is the shortcut for the inventory's current row. */
        const auto meta = event->modifiers().testFlag(Qt::MetaModifier);
        if (!event->isAutoRepeat() && !ctrl && !alt && !meta
                && !Annotation::singleton().annotationMode.testFlag(AnnotationMode::Mode_ShapeInterpolation)
                && Segmentation::singleton().selectedObjectsCount() > 0) {
            state->viewer->mainWindow.widgetContainer.annotationWidget.inventoryTab.eraseSelectedObjects();
        }
    } else if(event->key() == Qt::Key_Escape) {
        if (state->skeletonState->selectedNodes.size() > 1) {// active node is not allowed to be deselected
            QMessageBox prompt{QApplication::activeWindow()};
            prompt.setIcon(QMessageBox::Question);
            prompt.setText(tr("Clear current node selection?"));
            QPushButton *confirmButton = prompt.addButton(tr("Clear Selection"), QMessageBox::AcceptRole);
            prompt.addButton(tr("Cancel"), QMessageBox::RejectRole);
            prompt.exec();
            if (prompt.clickedButton() == confirmButton) {
                Skeletonizer::singleton().select<nodeListElement>({});
            }
        }
    } else if(event->key() == Qt::Key_F4) {
        if(alt) {
            QApplication::closeAllWindows();
        }
    }
}

/* While a shape-interpolation chain is running, the arrow keys jump between painted key
 * slices instead of panning in-plane, matching Paintera's bindings. D/F/E/R and the mouse
 * wheel keep stepping through slices freely, so nothing is actually lost.
 *
 * In every slice viewport, not only the chain's own: the keys act on the chain, along its
 * axis, wherever the pointer happens to be. They used to work only over the viewport the
 * chain was started in, so with the pointer over a cross-section Esc did not end it,
 * Backspace did not remove the key slice, and ← / → panned that view instead.
 *
 * Held, a key acts once. Only the first press used to come here, and the repeats went on to
 * the ordinary arrow handling, so holding → jumped one key slice and then panned sideways. */
bool ViewportOrtho::handleShapeInterpolationKey(const QKeyEvent *event) {
    auto & si = ShapeInterpolation::singleton();
    if (!si.active()) {
        return false;
    }
    const auto key = event->key();
    if (key != Qt::Key_Left && key != Qt::Key_Right && key != Qt::Key_Delete && key != Qt::Key_Backspace && key != Qt::Key_Escape) {
        return false;
    }
    // Ctrl/Cmd/Alt combinations keep their own meaning, such as Cmd+fn+delete deleting a tree; Shift
    // is part of the chain's keys, and macOS gives the arrow keys the keypad modifier
    if (event->modifiers() & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier)) {
        return false;
    }
    if (event->isAutoRepeat()) {
        return true;
    }
    const auto shift = event->modifiers().testFlag(Qt::ShiftModifier);
    const auto depth = axisGet(state->viewerState->currentPosition, si.normalAxis());
    std::optional<int> target;
    switch (event->key()) {
    case Qt::Key_Left:
        target = shift ? si.firstDepth() : si.prevDepth(depth);
        break;
    case Qt::Key_Right:
        target = shift ? si.lastDepth() : si.nextDepth(depth);
        break;
    case Qt::Key_Delete:
    case Qt::Key_Backspace:
        if (si.removeSliceAt(depth)) {
            state->viewer->mainWindow.warnShapeInterpolation(tr("Removed the key slice at %1. Its painted voxels are still there — erase them if you don’t want them.").arg(depth));
            state->viewer->run();
        }
        return true;
    case Qt::Key_Escape:
        /* Esc is far more often a slip than a deliberate discard, so confirm — but only
         * when there is a chain to lose.
         *
         * An empty one just exits, and so does a single slice that has only ever been
         * clicked into the chain: one slice interpolates nothing, and re-adopting it is the
         * same one click that put it there. The prompt starts earning its place once
         * something has been painted, filled, baked or deleted. */
        if (si.hasWork()) {
            QMessageBox prompt{QApplication::activeWindow()};
            prompt.setIcon(QMessageBox::Question);
            prompt.setText(tr("End this shape interpolation chain?"));
            prompt.setInformativeText(tr("It has %n key slice(s). The painted voxels are kept either way — only the chain and its interpolations are discarded.", "", static_cast<int>(si.sliceCount())));
            auto * confirm = prompt.addButton(tr("End chain"), QMessageBox::AcceptRole);
            prompt.addButton(tr("Keep going"), QMessageBox::RejectRole);
            state->viewer->suspend([&prompt]{ return prompt.exec(); });
            if (prompt.clickedButton() != confirm) {
                return true;
            }
        }
        si.reset();
        state->viewer->mainWindow.warnShapeInterpolation(tr("Chain ended. Painted slices are kept."));
        state->viewer->run();
        return true;
    default:
        return false;
    }
    if (target) {
        auto pos = state->viewerState->currentPosition;
        axisSet(pos, si.normalAxis(), *target);
        state->viewer->setPosition(pos, USERMOVE_DRILL, n);
    }
    return true;// arrows mean slice navigation in this mode, even at the ends of the chain
}

void ViewportOrtho::handleKeyPress(const QKeyEvent *event) {
    if (Annotation::singleton().annotationMode.testFlag(AnnotationMode::Mode_ShapeInterpolation)
            && handleShapeInterpolationKey(event)) {
        return;
    }
    //events
    //↓          #   #   #   #   #   #   #   # ↑  ↓          #  #  #…
    //^ os delay ^       ^---^ os key repeat

    //intended behavior:
    //↓          # # # # # # # # # # # # # # # ↑  ↓          # # # #…
    //^ os delay ^       ^-^ knossos specified interval

    //after a ›#‹ event state->viewerKeyRepeat instructs the viewer to check in each frame if a move should be performed
    const bool keyD = event->key() == Qt::Key_D;
    const bool keyF = event->key() == Qt::Key_F;
    const bool keyLeft = event->key() == Qt::Key_Left;
    const bool keyRight = event->key() == Qt::Key_Right;
    const bool keyUp = event->key() == Qt::Key_Up;
    const bool keyDown = event->key() == Qt::Key_Down;
    const auto singleVoxelKey = keyD || keyF || keyLeft || keyRight || keyUp || keyDown;
    const bool keyE = event->key() == Qt::Key_E;
    // Ctrl/Cmd/Alt combinations belong to shortcuts, not to slice stepping — otherwise a
    // binding like Ctrl+F silently moves a slice as well as (or instead of) firing
    if (event->modifiers().testFlag(Qt::ControlModifier) || event->modifiers().testFlag(Qt::AltModifier) || event->modifiers().testFlag(Qt::MetaModifier)) {
        ViewportBase::handleKeyPress(event);
        return;
    }
    if (!event->isAutoRepeat()) {
        const int shiftMultiplier = event->modifiers().testFlag(Qt::ShiftModifier) ? 10 : 1;
        const auto direction = (n * -1).dot(state->viewerState->tracingDirection) >= 0 ? 1 : -1;// reverse n into the frame
        const float directionSign = (keyLeft || keyUp) ? -1 : (keyRight || keyDown) ? 1 : direction * (keyD || keyE ? -1 : 1);
        if (singleVoxelKey) {
            const auto vector = (keyLeft || keyRight) ? v1 : (keyUp || keyDown) ? (v2 * -1) : (n * -1); // transform v2 and n from 1. to 8. octant
            state->viewerState->repeatDirection = Dataset::current().scaleFactor.componentMul(vector) * directionSign * shiftMultiplier * state->viewerState->dropFrames;
            state->viewer->userMove(state->viewerState->repeatDirection, USERMOVE_HORIZONTAL, n);
        } else if(event->key() == Qt::Key_R || keyE) {
            state->viewer->setPositionWithRecentering(state->viewerState->currentPosition - Dataset::current().scaleFactor.componentMul(n) * directionSign * shiftMultiplier * state->viewerState->walkFrames);
        }
    } else if (singleVoxelKey) {
        state->viewerState->keyRepeat = true;
    }
    ViewportBase::handleKeyPress(event);
}

void ViewportBase::handleKeyRelease(const QKeyEvent *event) {
    if(event->key() == Qt::Key_Space && !event->isAutoRepeat()) {
        state->viewerState->showOnlyRawData = false;
        state->viewer->updateCurrentPosition();
        state->viewer->reslice_notify();
        state->viewer->mainWindow.forEachVPDo([] (ViewportBase & vp) {
            vp.showHideButtons(state->viewerState->showVpDecorations);
        });
    }
}

void Viewport3D::handleKeyPress(const QKeyEvent *event) {
    if (event->key() == Qt::Key_W && !event->isAutoRepeat()) {// real key press
        QMetaObject::invokeMethod(&wiggletimer, qOverload<>(&QTimer::start));
        wiggleButton.setChecked(true);
    }
    ViewportBase::handleKeyPress(event);
}

void Viewport3D::resetWiggle() {
    QMetaObject::invokeMethod(&wiggletimer, &QTimer::stop);
    state->skeletonState->rotdx -= wiggle;
    state->skeletonState->rotdy -= wiggle;
    wiggleDirection = true;
    wiggle = 0;
    wiggleButton.setChecked(false);
    update();
}

void Viewport3D::handleKeyRelease(const QKeyEvent *event) {
    if (event->key() == Qt::Key_W && !event->isAutoRepeat()) {// real key release
        resetWiggle();
    }
    ViewportBase::handleKeyRelease(event);
}

void Viewport3D::focusOutEvent(QFocusEvent * event) {
    if (focusWidget() != &wiggleButton) {
        resetWiggle();
    }
    ViewportBase::focusOutEvent(event);
}

floatCoordinate getFloatCoordinateFromOrthogonalClick(const QPointF pos, ViewportOrtho & vp) {
    const auto leftUpper = floatCoordinate{state->viewerState->currentPosition} - (vp.v1 * vp.edgeLength / vp.screenPxXPerMag1Px - vp.v2 * vp.edgeLength / vp.screenPxYPerMag1Px) * 0.5;
    return leftUpper + vp.v1 * (pos.x() / vp.screenPxXPerMag1Px - 0.5) - vp.v2 * (pos.y() / vp.screenPxYPerMag1Px - 0.5);
}

Coordinate getCoordinateFromOrthogonalClick(const QPointF pos, ViewportOrtho & vp) {
    return getFloatCoordinateFromOrthogonalClick(pos, vp);
}

QSet<nodeListElement*> ViewportBase::nodeSelection(int x, int y) {
    // node selection square
    state->viewerState->nodeSelectionSquare.second.x = x;
    state->viewerState->nodeSelectionSquare.second.y = y;
    Coordinate first = state->viewerState->nodeSelectionSquare.first;
    Coordinate second = state->viewerState->nodeSelectionSquare.second;
    // create square
    int minX, maxX, minY, maxY;
    minX = std::min(first.x, second.x);
    maxX = std::max(first.x, second.x);
    minY = std::min(first.y, second.y);
    maxY = std::max(first.y, second.y);
    const auto width = std::abs(maxX - minX);
    const auto height = std::abs(maxY - minY);
    const auto centerX = minX + width / 2;
    const auto centerY = minY + height / 2;
    const auto selectedNodes = pickNodes(centerX, centerY, width, height);
    QSet<nodeListElement*> selectedSet;
    for (const auto & elem : selectedNodes) {
        selectedSet.insert(elem);
    }
    return selectedSet;
}

std::pair<bool, bool> darkenOrHideTree(treeListElement & currentTree, const ViewportType vpType);// renderer.cpp

/* By position rather than by what the picking pass drew, which is only what lies within the
 * depth cutoff, drawn as small as a node far from the plane is. A node counts when its centre
 * is inside the rectangle in the plane and within ±boxSelectDepth slices of it, counted at
 * the magnification on screen as the depth cutoff is — so a skeleton crossing the plane a few
 * slices away is caught whole. Trees the viewport hides are skipped: what cannot be seen is
 * not selected by sweeping over it. */
QSet<nodeListElement*> ViewportOrtho::nodeSelection(int x, int y) {
    auto & square = state->viewerState->nodeSelectionSquare;
    square.second.x = x;
    square.second.y = y;
    QSet<nodeListElement*> found;
    if (!state->viewerState->skeletonDisplayVPOrtho.testFlag(TreeDisplay::ShowInOrthoVPs)) {
        return found;
    }
    const auto a = getFloatCoordinateFromOrthogonalClick(QPointF(square.first.x, square.first.y), *this);
    const auto b = getFloatCoordinateFromOrthogonalClick(QPointF(square.second.x, square.second.y), *this);
    const auto extent1 = (b - a).dot(v1);
    const auto extent2 = (b - a).dot(v2);
    const std::pair<float, float> span1{std::min(0.f, extent1), std::max(0.f, extent1)};
    const std::pair<float, float> span2{std::min(0.f, extent2), std::max(0.f, extent2)};
    // a slice on screen is this many mag-1 voxels thick along the normal
    const auto & dataset = Dataset::current();
    const auto sliceVoxels = dataset.scale.componentMul(n).length() / dataset.scales[0].componentMul(n).length();
    const auto reach = (state->viewerState->boxSelectDepth + 0.5f) * sliceVoxels;
    const floatCoordinate plane{state->viewerState->currentPosition};
    for (auto & tree : state->skeletonState->trees) {
        if (darkenOrHideTree(tree, viewportType).second) {
            continue;
        }
        for (auto & node : tree.nodes) {
            const floatCoordinate position{node.position};
            const auto along1 = (position - a).dot(v1);
            const auto along2 = (position - a).dot(v2);
            if (along1 >= span1.first && along1 <= span1.second && along2 >= span2.first && along2 <= span2.second
                    && std::abs((position - plane).dot(n)) < reach) {
                found.insert(&node);
            }
        }
    }
    return found;
}

Coordinate ViewportOrtho::getMouseCoordinate() {
    return getCoordinateFromOrthogonalClick(prevMouseMove, *this);
}
