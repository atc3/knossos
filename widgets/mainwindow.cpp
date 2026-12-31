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
#include "annotation/file_io.h"
#include "buildinfo.h"
#include "GuiConstants.h"
#include "gui_wrapper.h"
#include "htmlmacros.h"
#include "layerdialog.h"
#include "loader.h"
#include "mainwindow.h"
#include "network.h"
#ifdef KNOSSOS_PYTHON
#include "scriptengine/scripting.h"
#endif
#include "segmentation/cubeloader.h"
#include "segmentation/floodfill.h"
#include "segmentation/objectinventory.h"
#include "segmentation/skeletonwatershedrun.h"
#include "segmentation/objectmorphology.h"
#include "segmentation/segcode.h"
#include "segmentation/shapeinterpolation.h"
#include "segmentation/undostack.h"
#include "skeleton/swc.h"
#include "skeleton/node.h"
#include "skeleton/skeleton_dfs.h"
#include "skeleton/skeletonizer.h"
#include "stateInfo.h"
#include "viewer.h"
#include "viewports/viewportbase.h"
#include "widgetcontainer.h"
#include "widgets/coordinateimportwidget.h"

#include <QAction>
#include <QActionGroup>
#include <QAbstractSpinBox>
#include <QApplication>
#include <QDateTime>
#include <QCheckBox>
#include <QClipboard>
#include <QColor>
#include <QBuffer>
#include <QCoreApplication>
#include <QCursor>
#include <QDebug>
#include <QDesktopServices>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QEvent>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QGridLayout>
#include <QKeySequence>
#include <QLabel>
#include <QLayout>
#include <QLocale>
#include <QInputDialog>
#include <QKeyEvent>
#include <QFutureWatcher>
#include <QSaveFile>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QMimeData>
#include <QNetworkReply>
#include <QPlainTextEdit>
#include <QPointer>
#include <QProgressDialog>
#include <QTextEdit>
#include <QAbstractItemView>
#include <QPropertyAnimation>
#include <QRegularExpression>
#include <QSettings>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStandardPaths>
#include <QStatusBar>
#include <QStringList>
#include <QToolButton>
#include <QUrl>
#include <QVBoxLayout>
#include <QtMath>
#include <QtConcurrentRun>

#include <boost/optional.hpp>

#include <utility>

LoadingCursor::LoadingCursor() {
    QApplication::setOverrideCursor(QCursor(Qt::WaitCursor));
}

LoadingCursor::~LoadingCursor() {
    QApplication::restoreOverrideCursor();
}

template<typename Menu, typename Receiver, typename Slot>
QAction & addApplicationShortcut(Menu & menu, const QIcon & icon, const QString & caption, const Receiver * receiver, const Slot slot, const QKeySequence & keySequence) {
    auto & action = *menu.addAction(icon, caption);
    action.setShortcut(keySequence);
    action.setShortcutContext(Qt::ApplicationShortcut);
    QObject::connect(&action, &QAction::triggered, receiver, slot);
    return action;
}

namespace {
constexpr int BLOCK_RETRY_FIRST_MS = 5000;// see noteBlockFailure()
constexpr int BLOCK_RETRY_MAX_MS = 60000;

/* Return in a text field, spin box or table goes to that widget, not to an application shortcut.
 *
 * Accept Interpolated Shape is an application shortcut on Return, and Qt offers a key to a
 * matching shortcut before the focused widget sees it. A QLineEdit claims only printable and
 * editing keys in its ShortcutOverride, not Return. So in Shape Interpolation, Return did nothing
 * in the coordinate boxes, the paint-id field, the inventory's id boxes or a table's cell editor:
 * the action's own check for a field returned, but only after the key was used up. Claiming the
 * override hands the key to the widget instead. A viewport has the focus while painting, and
 * there Return still accepts. */
bool takesReturn(const QWidget * widget) {
    for (auto * w = widget; w != nullptr; w = w->parentWidget()) {
        if (qobject_cast<const QLineEdit *>(w) != nullptr || qobject_cast<const QAbstractSpinBox *>(w) != nullptr
                || qobject_cast<const QPlainTextEdit *>(w) != nullptr || qobject_cast<const QTextEdit *>(w) != nullptr
                || qobject_cast<const QAbstractItemView *>(w) != nullptr) {// a table, or an editor open in one
            return true;
        }
        if (w->isWindow()) {
            break;
        }
    }
    return false;
}

class ReturnToFields : public QObject {
public:
    using QObject::QObject;
    bool eventFilter(QObject * watched, QEvent * event) override {
        if (event->type() == QEvent::ShortcutOverride && watched == QApplication::focusWidget()) {
            const auto & key = static_cast<const QKeyEvent &>(*event);
            if ((key.key() == Qt::Key_Return || key.key() == Qt::Key_Enter) && (key.modifiers() & ~Qt::KeypadModifier) == Qt::NoModifier
                    && takesReturn(QApplication::focusWidget())) {
                event->accept();
                return true;
            }
        }
        return false;
    }
};
}

MainWindow::MainWindow(QWidget * parent) : QMainWindow{parent}, evilHack{[this](){ state->mainWindow = this; return true; }()}, widgetContainer{this} {// make state->mainWindow available to widgets
    updateTitlebar();
    this->setWindowIcon(QIcon(":/resources/icons/logo.ico"));

    skeletonFileHistory.reserve(FILE_DIALOG_HISTORY_MAX_ENTRIES);
    claimSession();
    qApp->installEventFilter(new ReturnToFields(this));

    QObject::connect(state->viewer, &Viewer::coordinateChangedSignal, this, &MainWindow::updateCoordinateBar);
    static auto updatePositionLabel = [this]{
        if (viewport3D->hasCursor) {
            updateCursorLabel(Coordinate(), VIEWPORT_SKELETON);
        } else {
            forEachOrthoVPDo([](ViewportOrtho & orthoVP){
                orthoVP.sendCursorPosition();
            });
        }
    };
    QObject::connect(state->viewer, &Viewer::coordinateChangedSignal, updatePositionLabel);
    QObject::connect(state->viewer, &Viewer::zoomChanged, updatePositionLabel);

    QObject::connect(&Skeletonizer::singleton(), &Skeletonizer::resetData, [this]() { setSynapseState(SynapseState::Off); });
    QObject::connect(&Skeletonizer::singleton(), &Skeletonizer::guiModeLoaded, [this]() { setProofReadingUI(Annotation::singleton().guiMode == GUIMode::ProofReading); });
    QObject::connect(&Skeletonizer::singleton(), &Skeletonizer::lockedToNode, [this](const std::uint64_t nodeID) {
        nodeLockingLabel.setText(tr("Locked to node %1").arg(nodeID));
        nodeLockingLabel.show();
    });
    QObject::connect(&Skeletonizer::singleton(), &Skeletonizer::unlockedNode, [this]() { nodeLockingLabel.hide(); });
    QObject::connect(&widgetContainer.datasetLoadWidget, &DatasetLoadWidget::datasetChanged, [this]() {
        resetBlockFailures();// the old dataset's
        resetWorkModes();
        adjustViewports();// apply 2d/3d default
        widgetContainer.annotationWidget.setSegmentationVisibility(Segmentation::singleton().enabled);
        /* The inventory belongs to a dataset and a layer, so a change invalidates it. This
         * also covers a layer switch, because the Layers panel re-emits datasetChanged. */
        objinv::Inventory::singleton().onDatasetChanged();

        const auto scale = Dataset::current().scales[0];
        const auto boundary = Dataset::current().scales[0].componentMul(Dataset::current().boundary);
        widgetContainer.annotationWidget.segmentationTab.updateBrushEditRange(0.5 * std::min({scale.x, scale.y, scale.z}), std::max({boundary.x, boundary.y, boundary.z}));
        // Pick up the brush size from last time rather than resetting it on every dataset
        // load, which is what used to discard it. An annotation carrying its own radius
        // overrides this, since loadXmlSkeleton runs after the dataset is in place.
        const auto remembered = QSettings{}.value(SEGMENTATION_BRUSH_RADIUS, 0.0).toDouble();
        Segmentation::singleton().brush.setRadius(remembered > 0 ? remembered : scale.x * 10);
        updateTitlebar();
    });
    QObject::connect(&widgetContainer.datasetLoadWidget, &DatasetLoadWidget::updateDatasetCompression,  this, &MainWindow::updateCompressionRatioDisplay);
    QObject::connect(&widgetContainer.snapshotWidget, &SnapshotWidget::snapshotVpSizeRequest, [this](SnapshotOptions & o) { viewport(o.vp)->takeSnapshotVpSize(o); });
    QObject::connect(&widgetContainer.snapshotWidget, &SnapshotWidget::snapshotDatasetSizeRequest, [this](SnapshotOptions & o) { dynamic_cast<ViewportOrtho &>(*viewport(o.vp)).takeSnapshotDatasetSize(o); });
    QObject::connect(&widgetContainer.snapshotWidget, &SnapshotWidget::snapshotRequest, [this](const SnapshotOptions & o) { viewport(o.vp)->takeSnapshot(o); });

    saveThread.setMaxThreadCount(1);
    // a save still being written may be what names the file, so wait before reading the name
    QObject::connect(&Annotation::singleton(), &Annotation::autoSaveSignal, [this](){
        waitForSave();
        saveInBackground(Annotation::singleton().annotationFilename);
    });
    QObject::connect(qApp, &QCoreApplication::aboutToQuit, this, &MainWindow::waitForSave);
    // a different annotation is a different history
    QObject::connect(&Annotation::singleton(), &Annotation::clearedAnnotation, [](){ UndoStack::singleton().clear(); });
    QObject::connect(&Annotation::singleton(), &Annotation::clearedAnnotation, this, &MainWindow::refreshMagLockAction);

    createToolbars();
    createMenus();
    setCentralWidget(new QWidget(this));

    createViewports();
    setAcceptDrops(true);

    statusBar()->setSizeGripEnabled(false);
    GUIModeLabel.setVisible(false);
    statusBar()->addWidget(&GUIModeLabel);
    // Permanent readout of the interpolation chain, so the active plane and how many key
    // slices are in it are never something you have to remember. addPermanentWidget, not
    // addWidget: showMessage() hides every non-permanent widget for the length of the
    // message, and this feature fires transient messages on every brush stroke — the two
    // were fighting over the same strip. segmentStateLabel below is the same shape.
    shapeInterpolationLabel.setVisible(false);
    shapeInterpolationLabel.setMaximumWidth(520);// the permanent zone is shared, don’t crowd it out
    statusBar()->addPermanentWidget(&shapeInterpolationLabel);
    shapeInterpolationWarningTimer.setSingleShot(true);
    QObject::connect(&shapeInterpolationWarningTimer, &QTimer::timeout, this, [this](){
        shapeInterpolationWarning.clear();
        updateShapeInterpolationLabel();
    });
    QObject::connect(&ShapeInterpolation::singleton(), &ShapeInterpolation::changed, this, &MainWindow::updateShapeInterpolationLabel);
    inventoryScanProgressBar.setVisible(false);
    inventoryScanProgressBar.setTextVisible(false);// same reason as networkProgressBar below
    inventoryScanProgressBar.setToolTip(tr("Object inventory scan"));
    statusBar()->addPermanentWidget(&inventoryScanProgressBar);
    inventoryScanProgressBar.setMaximumWidth(inventoryScanProgressBar.sizeHint().width());
    inventoryScanLabel.setVisible(false);
    inventoryScanLabel.setMaximumWidth(320);// the permanent zone is shared
    statusBar()->addPermanentWidget(&inventoryScanLabel);
    QObject::connect(&objinv::Inventory::singleton(), &objinv::Inventory::progressChanged,
                     this, &MainWindow::updateInventoryScanProgress);
    QObject::connect(&objinv::Inventory::singleton(), &objinv::Inventory::stateChanged, this, [this](objinv::State state) {
        const auto scanning = state == objinv::State::Scanning;
        inventoryScanProgressBar.setVisible(scanning);
        if (!scanning) {
            // the label stays behind as a compact readout, so the list's existence is visible
            inventoryScanLabel.setVisible(!objinv::Inventory::singleton().records().empty());
            inventoryScanLabel.setText(tr("Inventory: %1 objects (%2×)")
                                       .arg(objinv::Inventory::singleton().records().size())
                                       .arg(objinv::Inventory::singleton().scanMag()));
        }
        if (state == objinv::State::Complete) {
            statusBar()->showMessage(objinv::Inventory::singleton().statusLine(), 10000);
        }
    });
    QObject::connect(&objinv::Inventory::singleton(), &objinv::Inventory::warning, this, [this](const QString & text) {
        statusBar()->showMessage(text, 8000);
    });
    /* The brake. Any crosshair movement makes the loader report a non-zero backlog, so this
     * one signal is enough to make the sweep stand aside for browsing and painting. */
    QObject::connect(&Loader::Controller::singleton(), &Loader::Controller::progress,
                     &objinv::Inventory::singleton(), &objinv::Inventory::onLoaderProgress);
    networkProgressBar.setVisible(false);
    networkProgressBar.setToolTip("Network progress");
    networkProgressBar.setTextVisible(false); // under windows percentage is shown next to progress bar (instead of on top of it) and is not visible on the dark status bar.
    networkProgressAbortButton.setVisible(false);
    networkProgressAbortButton.setToolTip("Abort network operation");
    cursorPositionLabel.setVisible(false);
    cubePositionLabel.setVisible(false);
    hoverLabel.setVisible(false);
    QObject::connect(&Network::singleton(), &Network::startedNetworkRequest, [this](QNetworkReply &
                 #ifndef Q_OS_UNIX
                     reply
                 #endif
                     ) {
        networkProgressBar.setVisible(true);
    #ifndef Q_OS_UNIX // On Unix QNetworkReply::abort() crashes…
        networkProgressAbortButton.setVisible(true);
        QObject::connect(&networkProgressAbortButton, &QPushButton::clicked, &reply, &QNetworkReply::abort);
    #endif
    });
    QObject::connect(&Network::singleton(), &Network::finishedNetworkRequest, [this]() {
        networkProgressBar.setValue(0);// prevent (visible) resets when a new max is set
        networkProgressBar.setHidden(true);
        networkProgressAbortButton.setHidden(true);
    });
    QObject::connect(&Network::singleton(), &Network::progressChanged, [this](int bytesFinished, int bytesTotal) {
        networkProgressBar.setMaximum(bytesTotal);
        networkProgressBar.setValue(bytesFinished);
    });
    statusBar()->addWidget(&networkProgressBar);
    networkProgressBar.setMaximumWidth(networkProgressBar.sizeHint().width());
    statusBar()->addWidget(&networkProgressAbortButton);
    statusBar()->addWidget(&cursorPositionLabel);
    statusBar()->addWidget(&cubePositionLabel);
    statusBar()->addWidget(&hoverLabel);

    activityAnimation.addAnimation(new QPropertyAnimation(&activityLabel, "minimumHeight"));
    activityAnimation.addAnimation(new QPropertyAnimation(&activityLabel, "maximumHeight"));
    for (int i = 0; i < activityAnimation.animationCount(); ++i) {
        QPropertyAnimation * animation = static_cast<QPropertyAnimation *>(activityAnimation.animationAt(i));
        animation->setDuration(500);
        animation->setStartValue(0);
        animation->setEndValue(activityLabel.sizeHint().height());
    }

    QObject::connect(&activityTimer, &QTimer::timeout, [this]() { activityAnimation.start(); });
    QObject::connect(&activityAnimation, &QParallelAnimationGroup::finished, [this]() {
        if (activityAnimation.direction() == QAbstractAnimation::Forward) {
            activityAnimation.setDirection(QAbstractAnimation::Backward);
            activityTimer.setSingleShot(true);
            activityTimer.start(1000);
        } else {
            activityLabel.setVisible(false);
        }
    });
    activityLabel.setVisible(false);
    statusBar()->addWidget(&activityLabel);

    nodeLockingLabel.setVisible(false);
    statusBar()->addPermanentWidget(&nodeLockingLabel);
    synapseStateLabel.setVisible(false);
    statusBar()->addPermanentWidget(&synapseStateLabel);
    segmentStateLabel.setToolTip("Press [a] once: Next placed node will not be connected to the previous one.\n"
                                 "Press [a] twice: Segments are disabled entirely.\n"
                                 "Press [a] thrice: Segments are turned back on.");
    statusBar()->addPermanentWidget(&segmentStateLabel);
    statusBar()->addPermanentWidget(&unsavedChangesLabel);
    statusBar()->addPermanentWidget(&annotationTimeLabel);

    QObject::connect(&Annotation::singleton(), &Annotation::annotationTimeChanged, &annotationTimeLabel, &QLabel::setText);
    QObject::connect(&Annotation::singleton(), &Annotation::unsavedChangesChanged, this, &MainWindow::updateTitlebar);

    createGlobalAction(state->mainWindow, Qt::Key_F7, [](){
        state->viewer->gpuRendering = !state->viewer->gpuRendering;
    });

    createGlobalAction(state->mainWindow, Qt::Key_F8, [](){
        const auto cpos = Dataset::datasets[Segmentation::singleton().layerId].global2cube(state->viewerState->currentPosition) - state->M/2;
        for (int z = cpos.z; z < cpos.z + state->M; ++z)
        for (int y = cpos.y; y < cpos.y + state->M; ++y)
        for (int x = cpos.x; x < cpos.x + state->M; ++x) {
            Loader::Controller::singleton().markCubeAsModified(Segmentation::singleton().layerId, {x, y, z}, Dataset::current().magnification);
        }
    });

    addDockWidget(Qt::RightDockWidgetArea, &cheatsheet);
    QObject::connect(&cheatsheet, &Cheatsheet::anchorClicked, [this](const QUrl & link) {
        auto anchor = link.toString();
        auto & annoWidget = widgetContainer.annotationWidget;
        auto & prefWidget = widgetContainer.preferencesWidget;
        if(anchor.endsWith(ANNOTATION_SEG)) {
            annoWidget.tabs.setCurrentIndex(1); annoWidget.show(); annoWidget.raise();
        } else if (anchor.endsWith(ANNOTATION_INVENTORY)) {
            annoWidget.tabs.setCurrentIndex(3); annoWidget.show(); annoWidget.raise();
        } else if (anchor.endsWith(ANNOTATION_SKEL)) {
            annoWidget.tabs.setCurrentIndex(0); annoWidget.show(); annoWidget.raise();
        } else if(anchor.endsWith(PREF_NODE)) {
            prefWidget.tabs.setCurrentIndex(1); prefWidget.show(); prefWidget.raise();
        } else if(anchor.endsWith(PREF_SEG)) {
            prefWidget.tabs.setCurrentIndex(3); prefWidget.show(); prefWidget.raise();
        } else if(anchor.endsWith(PREF_TREE)) {
            prefWidget.tabs.setCurrentIndex(0); prefWidget.show(); prefWidget.raise();
        } else if(anchor.endsWith(NAVIGATION)) {
            prefWidget.tabs.setCurrentIndex(6); prefWidget.show(); prefWidget.raise();
        }
    });

    QObject::connect(&Segmentation::singleton(), &Segmentation::changedRowSelection, &selectMeshesForObjects);
    QObject::connect(&Segmentation::singleton(), &Segmentation::categoriesChanged, [this]() {
        for (int idx = 1; idx < 10; ++idx) {
            const auto category = widgetContainer.annotationWidget.segmentationTab.getCategory(idx);
            categoryActions[idx-1]->setText(category);
            categoryActions[idx-1]->setDisabled(category.isEmpty());
        }
    });
    emit Segmentation::singleton().categoriesChanged();
}

void MainWindow::updateCursorLabel(const Coordinate & position, const ViewportType vpType) {
    cursorPositionLabel.setHidden(vpType == VIEWPORT_SKELETON || vpType == VIEWPORT_UNDEFINED);
    cubePositionLabel.setHidden(vpType == VIEWPORT_SKELETON || vpType == VIEWPORT_UNDEFINED);
    const auto inc{state->skeletonState->displayMatlabCoordinates};
    cursorPositionLabel.setText(QString("%1 %2 %3").arg(position.x + inc).arg(position.y + inc).arg(position.z + inc));
    auto cubePos = Dataset::current().global2cube(position);
    cubePositionLabel.setText(QString("cube %4 %5 %6 (mag%7)").arg(cubePos.x).arg(cubePos.y).arg(cubePos.z).arg(Dataset::current().magnification));
}

void MainWindow::resetTextureProperties() {
    //reset viewerState texture properties
    forEachOrthoVPDo([](ViewportOrtho & orthoVP) {
        orthoVP.texture.size = state->viewerState->texEdgeLength;
        orthoVP.texture.texUnitsPerDataPx = (1.0 / orthoVP.texture.size) / Dataset::current().magnification;
        orthoVP.texture.FOV = 1;
        orthoVP.texture.usedSizeInCubePixels = (state->M - 1) * Dataset::current().cubeShape.componentMul(orthoVP.v1).length();
        if (orthoVP.viewportType == VIEWPORT_ARBITRARY) {
            orthoVP.texture.usedSizeInCubePixels /= std::sqrt(2);
        }
    });
}

void MainWindow::createViewports() {
    QSurfaceFormat format{QSurfaceFormat::defaultFormat()};
    if (format.samples() != state->viewerState->sampleBuffers) {
        format.setSamples(state->viewerState->sampleBuffers);
        QSurfaceFormat::setDefaultFormat(format);
    }

    viewportXY = std::unique_ptr<ViewportOrtho>(new ViewportOrtho(centralWidget(), VIEWPORT_XY));
    viewportXZ = std::unique_ptr<ViewportOrtho>(new ViewportOrtho(centralWidget(), VIEWPORT_XZ));
    viewportZY = std::unique_ptr<ViewportOrtho>(new ViewportOrtho(centralWidget(), VIEWPORT_ZY));
    viewportArb = std::unique_ptr<ViewportArb>(new ViewportArb(centralWidget(), VIEWPORT_ARBITRARY));
    viewport3D = std::unique_ptr<Viewport3D>(new Viewport3D(centralWidget(), VIEWPORT_SKELETON));
    state->viewer->viewportXY = viewportXY.get();
    state->viewer->viewportXZ = viewportXZ.get();
    state->viewer->viewportZY = viewportZY.get();
    state->viewer->viewportArb = viewportArb.get();
    resetTextureProperties();
    forEachVPDo([this](ViewportBase & vp) {
        QObject::connect(&vp, &ViewportBase::cursorPositionChanged, this, &MainWindow::updateCursorLabel);
        QObject::connect(&vp, &ViewportBase::cursorPositionChanged, this, [this](const Coordinate & coord, const ViewportType vpType){
            hoverLabel.setHidden(vpType == VIEWPORT_SKELETON || vpType == VIEWPORT_UNDEFINED || Dataset::datasets.empty());
            QString hoverText = "Hovered ";
            for (const auto layerIdx : state->viewerState->layerOrder) {
                // NOTE range check only required because of potentially outdated layerOrder
                if (layerIdx >= Dataset::datasets.size() || !Dataset::datasets[layerIdx].renderSettings.visible) {
                    hoverText += QString("off | ");
                } else {
                    const auto voxel = readLayerVoxel(coord, layerIdx);
                    hoverText += voxel ? QString("%1 | ").arg(voxel.value()) : "n/a | ";
                }
            }
            hoverLabel.setText(hoverText.chopped(3));
            if (Segmentation::singleton().enabled) {
                Segmentation::singleton().hoverSubObject(readVoxel(coord));
            }
        });
        QObject::connect(&vp, &ViewportBase::pasteCoordinateSignal, [this]() { currentPosSpins.pasteButton.click(); });
        QObject::connect(&vp, &ViewportBase::updateZoomWidget, &widgetContainer.zoomWidget, &ZoomWidget::update);
        QObject::connect(&vp, &ViewportBase::snapshotTriggered, &widgetContainer.snapshotWidget, &SnapshotWidget::openForVP);
        QObject::connect(&vp, &ViewportBase::snapshotFinished, &widgetContainer.snapshotWidget, &SnapshotWidget::showViewer);
    });
}

ViewportBase * MainWindow::viewport(const ViewportType vpType) {
    return (viewportXY->viewportType == vpType)? static_cast<ViewportBase *>(viewportXY.get()) :
           (viewportXZ->viewportType == vpType)? static_cast<ViewportBase *>(viewportXZ.get()) :
           (viewportZY->viewportType == vpType)? static_cast<ViewportBase *>(viewportZY.get()) :
           (viewportArb->viewportType == vpType)? static_cast<ViewportBase *>(viewportArb.get()) :
           static_cast<ViewportBase *>(viewport3D.get());
}

ViewportOrtho * MainWindow::viewportOrtho(const ViewportType vpType) {
    return (viewportXY->viewportType == vpType)? viewportXY.get() :
           (viewportXZ->viewportType == vpType)? viewportXZ.get() :
           (viewportZY->viewportType == vpType)? viewportZY.get() :
           viewportArb.get();
}

void MainWindow::createToolbars() {
    basicToolbar.setObjectName(basicToolbar.windowTitle()); // unique name for QMainWindow::saveState()/restoreState()
    defaultToolbar.setObjectName(defaultToolbar.windowTitle()); // unique name for QMainWindow::saveState()/restoreState()

    basicToolbar.setMovable(false);
    basicToolbar.setFloatable(false);
    basicToolbar.setIconSize(QSize(24, 24));

    basicToolbar.addAction(QIcon(":/resources/icons/open-annotation.png"), "Open Annotation", this, &MainWindow::openSlot);
    basicToolbar.addAction(QIcon(":/resources/icons/save-annotation.png"), "Save Annotation", this, &MainWindow::saveSlot);
    basicToolbar.addSeparator();
    workModeModel.recreate(workModes);
    modeCombo.setModel(&workModeModel);
    modeCombo.setCurrentIndex(static_cast<int>(AnnotationMode::Mode_Tracing));
    basicToolbar.addWidget(&modeCombo);
    QObject::connect(&modeCombo, static_cast<void (QComboBox::*)(int)>(&QComboBox::activated), this, &MainWindow::chooseWorkMode);
    modeCombo.setToolTip("<b>Select a work mode:</b><br/>"
                         "<b>" + workModes[AnnotationMode::Mode_MergeTracing] + ":</b> Merge segmentation objects by tracing<br/>"
                         "<b>" + workModes[AnnotationMode::Mode_Selection] + ":</b> Skeleton manipulation and segmentation selection<br/>"
                         "<b>" + workModes[AnnotationMode::Mode_Paint] + ":</b> Segmentation by painting<br/>"
                         "<b>" + workModes[AnnotationMode::Mode_ShapeInterpolation] + ":</b> Paint a few slices and interpolate the shape between them<br/>"
                         "<b>" + workModes[AnnotationMode::Mode_Tracing] + ":</b> Skeletonization on one tree<br/>"
                         "<b>" + workModes[AnnotationMode::Mode_TracingAdvanced] + ":</b> Unrestricted skeletonization<br/>");
    basicToolbar.addSeparator();
    basicToolbar.addWidget(&currentPosSpins.copyButton);
    basicToolbar.addWidget(&currentPosSpins.pasteButton);
    QObject::connect(&currentPosSpins, &CoordinateSpins::coordinatesChanged, this, &MainWindow::coordinateEditingFinished);
    basicToolbar.addSeparator();
    subobjectIdLabelAction = basicToolbar.addWidget(&subobjectIdLabel);
    subobjectIdAction = basicToolbar.addWidget(&subobjectIdEdit);
    paintTargetButton = new QToolButton(this);
    paintTargetButton->setPopupMode(QToolButton::InstantPopup);
    paintTargetButton->setToolTip(tr("<b>What the brush may write over.</b><br/>Erasing is unaffected by any of these."));
    paintTargetMenu = new QMenu(paintTargetButton);
    paintTargetButton->setMenu(paintTargetMenu);
    rebuildPaintTargetMenu();
    paintTargetAction = basicToolbar.addWidget(paintTargetButton);

    basicToolbar.addWidget(&currentPosSpins.xSpin);
    basicToolbar.addWidget(&currentPosSpins.ySpin);
    basicToolbar.addWidget(&currentPosSpins.zSpin);

    defaultToolbar.setIconSize(QSize(24, 24));

    addToolBar(&basicToolbar);
    addToolBar(&defaultToolbar);

    auto createToolToggleButton = [&](auto && widget, const QString & icon, const QString & tooltip){
        auto button = new QToolButton();
        button->setIcon(QIcon(icon));
        button->setToolTip(tooltip);
        button->setCheckable(true);
        defaultToolbar.addWidget(button);
        QObject::connect(button, &QToolButton::clicked, &widget, &std::remove_reference<decltype(widget)>::type::setVisible);// button → visibility
        QObject::connect(&widget, &std::remove_reference<decltype(widget)>::type::visibilityChanged, button, &QToolButton::setChecked);// visibility → button
        return button;
    };
    createToolToggleButton(widgetContainer.preferencesWidget, ":/resources/icons/preferences.png", "Preferences");
    defaultToolbar.addSeparator();
    createToolToggleButton(widgetContainer.layerDialogWidget, ":/resources/icons/layers.png", "Layers");
    createToolToggleButton(widgetContainer.annotationWidget, ":/resources/icons/annotation.png", "Annotation");
    createToolToggleButton(widgetContainer.historyWidget, ":/resources/icons/history.png", "History");
    createToolToggleButton(widgetContainer.zoomWidget, ":/resources/icons/zoom.png", "Zoom");
    createToolToggleButton(widgetContainer.snapshotWidget, ":/resources/icons/snapshot.png", "Snapshot");
#ifdef KNOSSOS_PYTHON
    defaultToolbar.addSeparator();
    createToolToggleButton(widgetContainer.pythonInterpreterWidget, ":/resources/icons/python.png", "Python Interpreter");
#endif

    defaultToolbar.addSeparator();

    // queued: raised from the preview, which runs mid-paint
    QObject::connect(&ShapeInterpolation::singleton(), &ShapeInterpolation::errorRaised, this, &MainWindow::warnShapeInterpolation, Qt::QueuedConnection);

    viewportLayoutButton = new QToolButton(this);
    viewportLayoutButton->setIcon(QIcon(":/resources/icons/viewportlayout.png"));
    viewportLayoutButton->setToolTip(tr("Viewport arrangement — pick a preset, or save the current one"));
    viewportLayoutButton->setPopupMode(QToolButton::InstantPopup);
    viewportLayoutMenu = new QMenu(viewportLayoutButton);
    viewportLayoutButton->setMenu(viewportLayoutMenu);
    defaultToolbar.addWidget(viewportLayoutButton);
    QObject::connect(&ViewportLayouts::singleton(), &ViewportLayouts::changed, this, &MainWindow::rebuildViewportLayoutMenu);
    rebuildViewportLayoutMenu();

    defaultToolbar.addWidget(new QLabel(" Loader pending: "));
    loaderProgress = new QLabel();
    defaultToolbar.addWidget(loaderProgress);
    loaderLastProgress = 0;
    loaderProgress->setFixedWidth(25);
    loaderProgress->setAlignment(Qt::AlignCenter);
    QObject::connect(&Loader::Controller::singleton(), &Loader::Controller::progress, this, &MainWindow::updateLoaderProgress);
    QObject::connect(&Loader::Controller::singleton(), &Loader::Controller::blockFailed, this, &MainWindow::noteBlockFailure);
    blockRetryTimer.setSingleShot(true);
    blockRetryTimer.setInterval(BLOCK_RETRY_FIRST_MS);
    QObject::connect(&blockRetryTimer, &QTimer::timeout, this, [this]() {
        blockFailures = 0;
        loaderProgress->setToolTip({});
        updateLoaderProgress(loaderLastProgress);
        blockRetryTimer.setInterval(std::min(blockRetryTimer.interval() * 2, BLOCK_RETRY_MAX_MS));
        state->viewer->loader_notify();// asks for every block of the view not yet in memory
    });

    // segmentation task mode toolbar
    auto prevBtn = new QPushButton("< Last");
    auto nextBtn = new QPushButton("(N)ext >");
    auto splitBtn = new QPushButton("Split required >");
    prevBtn->setToolTip("Go back to last task.");
    nextBtn->setToolTip("Mark current task as finished and go to next one.");
    nextBtn->setShortcut(QKeySequence(Qt::Key_N));
    QObject::connect(prevBtn, &QPushButton::clicked, [](bool) { Segmentation::singleton().selectPrevTodoObject(); });
    QObject::connect(nextBtn, &QPushButton::clicked, [](bool) { Segmentation::singleton().selectNextTodoObject(); });
    QObject::connect(splitBtn, &QPushButton::clicked, [](bool) { Segmentation::singleton().markSelectedObjectForSplitting(state->viewerState->currentPosition); });

    segJobModeToolbar.addWidget(prevBtn);
    segJobModeToolbar.addWidget(nextBtn);
    segJobModeToolbar.addWidget(splitBtn);
    segJobModeToolbar.addSeparator();
    segJobModeToolbar.addWidget(&todosLeftLabel);
}

/* A mode picked by the user, from the dropdown or a number key, as opposed to one set by
 * the program: leaving shape interpolation with uncommitted work asks first. */
void MainWindow::chooseWorkMode(const int index) {
    const auto target = workModeModel.at(index).first;
    if (target != AnnotationMode::Mode_ShapeInterpolation && !confirmLeavingShapeInterpolation()) {
        modeCombo.setCurrentIndex(workModeModel.indexOf(static_cast<AnnotationMode>(static_cast<int>(Annotation::singleton().annotationMode))));// put it back
        return;
    }
    setWorkMode(target);
}

void MainWindow::resetWorkModes() {
    const auto currentMode = workModeModel.at(modeCombo.currentIndex()).first;
    std::map<AnnotationMode, QString> rawModes = workModes;
    AnnotationMode defaultMode = AnnotationMode::Mode_Tracing;
    if (!Segmentation::singleton().enabled) {
        rawModes = {{AnnotationMode::Mode_Tracing, workModes[AnnotationMode::Mode_Tracing]}, {AnnotationMode::Mode_TracingAdvanced, workModes[AnnotationMode::Mode_TracingAdvanced]}};
    } else if (Annotation::singleton().guiMode == GUIMode::ProofReading) {
        // merging by clicking objects was Segmentation Merge, retired; merge tracing does it now
        rawModes = {{AnnotationMode::Mode_MergeTracing, workModes[AnnotationMode::Mode_MergeTracing]}, {AnnotationMode::Mode_Paint, workModes[AnnotationMode::Mode_Paint]}};
        defaultMode = AnnotationMode::Mode_MergeTracing;
    }
    workModeModel.recreate(rawModes);
    setWorkMode((rawModes.find(currentMode) != std::end(rawModes))? currentMode : defaultMode);
}

/* A block the loader could not download.
 *
 * It used to stay black with nothing to say why, short of the terminal, and was asked for again
 * only when the view moved: with the network back, a view left alone stayed incomplete. Now the
 * status bar says how many and why, and the view's missing blocks are asked for again after 5 s,
 * then after 10, 20, 40 and every 60 s while they keep failing. The message runs out shortly
 * after each retry, so it is gone once one succeeds; one that fails puts it back. */
void MainWindow::noteBlockFailure(const QString & why) {
    if (!lastBlockFailure.isValid() || lastBlockFailure.elapsed() > 2 * BLOCK_RETRY_MAX_MS) {
        blockRetryTimer.setInterval(BLOCK_RETRY_FIRST_MS);// a new outage, not the last one going on
    }
    lastBlockFailure.start();
    ++blockFailures;
    if (!blockRetryTimer.isActive()) {
        blockRetryTimer.start();
    }
    const auto seconds = std::max(1, (blockRetryTimer.remainingTime() + 500) / 1000);
    const auto text = tr("%n block(s) could not be loaded: %1. Asking again in %2 s.", "", blockFailures).arg(why).arg(seconds);
    statusBar()->showMessage(text, (seconds + 2) * 1000);
    loaderProgress->setToolTip(text);
    updateLoaderProgress(loaderLastProgress);// it used to stay a green 0 with blocks missing
}

void MainWindow::resetBlockFailures() {
    blockFailures = 0;
    lastBlockFailure.invalidate();
    blockRetryTimer.stop();
    loaderProgress->setToolTip({});
    updateLoaderProgress(loaderLastProgress);
}

void MainWindow::updateLoaderProgress(int refCount) {
    if ((refCount % 5 > 0) && (loaderLastProgress > 0)) {
        return;
    }
    loaderLastProgress = refCount;
    QPalette pal;
    pal.setColor(QPalette::WindowText, Qt::black);
    // orange: nothing pending, but blocks failed and are about to be asked for again (noteBlockFailure())
    pal.setColor(loaderProgress->backgroundRole(), (refCount > 0 ? QColor{Qt::red} : blockFailures > 0 ? QColor{255, 165, 0} : QColor{Qt::green}).lighter());
    loaderProgress->setAutoFillBackground(true);
    loaderProgress->setPalette(pal);
    loaderProgress->setText(QString::number(refCount));
}

/* Throttled the way updateLoaderProgress is: the sweep reports after every block, and at a
 * few blocks a second that is a status bar repaint nobody asked for. */
void MainWindow::updateInventoryScanProgress(const quint64 done, const quint64 total, const quint64 objects) {
    const auto percent = total == 0 ? 0 : static_cast<int>(100 * done / total);
    const auto scanning = objinv::Inventory::singleton().state() == objinv::State::Scanning;
    if (percent == inventoryScanProgressBar.value() && done != total) {
        return;
    }
    inventoryScanProgressBar.setRange(0, 100);
    inventoryScanProgressBar.setValue(percent);
    inventoryScanProgressBar.setFormat(QString("%1%").arg(percent));
    inventoryScanProgressBar.setTextVisible(true);
    inventoryScanProgressBar.setVisible(scanning);
    inventoryScanLabel.setVisible(scanning || objects != 0);
    const auto & inv = objinv::Inventory::singleton();
    inventoryScanLabel.setText(scanning
            ? tr("Inventory %1×: %2 · %3 objects").arg(inv.scanMag()).arg(inv.progressLine()).arg(objects)
            : tr("Inventory: %1 objects (%2×)").arg(objects).arg(inv.scanMag()));
}

void MainWindow::setProofReadingUI(const bool on) {
    if (modeSwitchSeparator->isVisible() == on) {// leave settings untouched
        return;
    }
    resetWorkModes();
    if (on) {
        state->viewer->saveSettings();
        defaultViewports();
    } else {
        state->viewer->loadSettings();
    }

    modeSwitchSeparator->setVisible(on);
    setMergeModeAction->setVisible(on);
    setPaintModeAction->setVisible(on);
    GUIModeLabel.setText(on ? "Proof Reading Mode" : "");
    GUIModeLabel.setVisible(on);
}

void MainWindow::setJobModeUI(bool enabled) {
    if(enabled) {
        setWorkMode(AnnotationMode::Mode_MergeSimple);
        menuBar()->hide();
        widgetContainer.hideAll();
        removeToolBar(&defaultToolbar);
        addToolBar(&segJobModeToolbar);
        segJobModeToolbar.show(); // toolbar is hidden by removeToolBar
        forEachVPDo([] (ViewportBase & vp) { vp.hide(); });
        viewportXY->resize(centralWidget()->height() - DEFAULT_VP_MARGIN, centralWidget()->height() - DEFAULT_VP_MARGIN);
        QObject::connect(&Segmentation::singleton(), &Segmentation::todosLeftChanged, this, &MainWindow::updateTodosLeft);
        QObject::connect(&Segmentation::singleton(), &Segmentation::resetData, this, &MainWindow::updateTodosLeft);
    } else {
        menuBar()->show();
        removeToolBar(&segJobModeToolbar);
        addToolBar(&defaultToolbar);
        defaultToolbar.show();
        defaultViewports();
        QObject::disconnect(&Segmentation::singleton(), &Segmentation::todosLeftChanged, this, &MainWindow::updateTodosLeft);
        QObject::disconnect(&Segmentation::singleton(), &Segmentation::resetData, this, &MainWindow::updateTodosLeft);
    }
}

void MainWindow::updateTodosLeft() {
    int todosLeft = Segmentation::singleton().todolist().size();
    auto & job = Segmentation::singleton().job;

    if(todosLeft > 0) {
        todosLeftLabel.setText(QString("<font color='#FF573E'>  %1 more left</font>").arg(todosLeft));
    }
    else if(Annotation::singleton().annotationMode.testFlag(AnnotationMode::Mode_MergeSimple)) {
        todosLeftLabel.setText(QString("<font color='#00D36F'>  %1 more left</font>").arg(todosLeft));
        // submit work
        QRegularExpression regex(R"regex(\b[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,4}\b)regex");
        if (regex.match(job.submitPath).hasMatch()) { // submission by email
            QMessageBox msgBox{QApplication::activeWindow()};
            msgBox.setIcon(QMessageBox::Information);
            msgBox.setText(tr("Good Job, you're done!"));
            msgBox.setInformativeText(tr("Please save your work and send it to:\n%0").arg(job.submitPath));
            msgBox.exec();
            return;
        }
        // submission by upload
        QMessageBox msgBox{QApplication::activeWindow()};
        msgBox.setIcon(QMessageBox::Question);
        msgBox.setText(tr("Good Job, you're done!", "Submit your work now to receive a verification?"));
        auto * submit = msgBox.addButton(tr("Submit"), QMessageBox::AcceptRole);
        msgBox.addButton(QObject::tr("Cancel"), QMessageBox::RejectRole);
        msgBox.exec();
        if (msgBox.clickedButton() == submit) {
            auto jobFilename = "final_" + QFileInfo(Annotation::singleton().annotationFilename).fileName();
            auto finishedJobPath = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation) + "/segmentationJobs/" + jobFilename;
            annotationFileSave(finishedJobPath);
        }
    }
}

void MainWindow::updateTitlebar() {
    const auto & session = Annotation::singleton();
    const QString branch = QString::fromUtf8(KBRANCH);
    QString title = QString("%1 %2%3 • ").arg(qApp->applicationDisplayName()).arg(KREVISION)
                        .arg(branch.isEmpty() ? QString{} : QString(" [%1]").arg(branch));
    title.append(QString("%1 • ").arg(Dataset::current().experimentname));
    if (!session.annotationFilename.isEmpty()) {
        title.append(Annotation::singleton().annotationFilename);
    } else {
        title.append("no annotation file");
    }
    unsavedChangesLabel.setToolTip("");
    title.append("[*]");// setWindowModified needs this
    setWindowModified(session.unsavedChanges);
    if (session.unsavedChanges) {
        auto autosave = tr("<font color='#FF573E'>(autosave: off)</font>");
        if (session.autoSaveTimer.isActive()) {
            autosave = tr("<font color='#00D36F'>(autosave: on)</font>");
            const auto minutes = session.autoSaveTimer.remainingTime() / 1000 / 60;
            const auto seconds = session.autoSaveTimer.remainingTime() / 1000 % 60;
            unsavedChangesLabel.setToolTip(tr("Next autosave in %1:%2 min").arg(minutes).arg(seconds, 2, 10, QChar('0')));
        }
        unsavedChangesLabel.setText(tr("unsaved changes ") + autosave);
    } else {
        unsavedChangesLabel.setText("saved");
    }
    if (backgroundSave) {
        unsavedChangesLabel.setText(tr("saving …"));
    }
    //don’t display if there are no changes and no file is loaded
    if (session.unsavedChanges == false && session.annotationFilename.isEmpty()) {
        unsavedChangesLabel.hide();
        annotationTimeLabel.hide();
    } else {
        unsavedChangesLabel.show();
        annotationTimeLabel.show();
    }

    if (session.autoSaveTimer.isActive() == false) {
        title.append(" • Autosave: OFF");
    }

    setWindowTitle(title);
}

void MainWindow::updateRecentFile(const QString & fileName) {
    int pos = skeletonFileHistory.indexOf(fileName);
    if (pos != -1) {//move to front if already existing
        skeletonFileHistory.move(pos, 0);
    } else {
        if (skeletonFileHistory.size() == FILE_DIALOG_HISTORY_MAX_ENTRIES) {//shrink if necessary
           skeletonFileHistory.pop_back();
        }
        skeletonFileHistory.push_front(fileName);
    }
    //update the menu
    int i = 0;
    for (const auto & path : skeletonFileHistory) {
        historyEntryActions[i]->setText(path);
        historyEntryActions[i]->setVisible(!path.isEmpty());
        ++i;
    }
}

void MainWindow::createMenus() {
    menuBar()->addMenu(&fileMenu);
    fileMenu.addAction(QIcon(":/resources/icons/menubar/choose-dataset.png"), tr("Choose Dataset …"), &widgetContainer.datasetLoadWidget, &DatasetLoadWidget::show);
    /* Re-read every block from where it is served, for when the files changed underneath.
     *
     * Two things can keep old data on screen, and neither is a cache KNOSSOS keeps on disk —
     * it installs no HTTP disk cache. One is the blocks already in memory, which stay until
     * you move away from them; those are dropped here, the way a magnification change drops
     * them, and loaded again. The other is Google's edge: GCS serves public objects with
     * max-age=3600, so for up to an hour after an overwrite the edge may hand out the old
     * file. Requests to GCS therefore carry a cache-busting parameter from now on (see
     * Dataset::freshness) — for an hour, across restarts, since that is as long as the edge
     * can be stale; after that plain requests are safe again and get the edge's speed back.
     *
     * Blocks painted in this annotation are not re-read: the edited copy is the unsaved
     * annotation, it deliberately wins over the server, and dropping it would lose work. */
    fileMenu.addAction(tr("Reload Dataset From Server"), this, [this]() {
        const auto now = QDateTime::currentMSecsSinceEpoch();
        Dataset::freshness = static_cast<std::uint64_t>(now);
        QSettings{}.setValue(DATASET_WIDGET + '/' + DATASET_FRESH_SINCE, now);
        state->viewer->updateDatasetMag(0);// unloads every block and loads them again
        statusBar()->showMessage(tr("Reloading the dataset from the server. Blocks you painted keep your edits; "
                                    "scan the object inventory again if objects changed."), 10000);
    })->setToolTip(tr("Drop the blocks in memory and fetch them again, bypassing Google Cloud Storage's edge cache. "
                      "For when the files on the server changed. Painted blocks keep your edits."));
    {
        // still inside the hour an earlier reload asked for? keep bypassing the edge
        const auto since = QSettings{}.value(DATASET_WIDGET + '/' + DATASET_FRESH_SINCE, 0).toLongLong();
        if (since > 0 && QDateTime::currentMSecsSinceEpoch() - since < 3600 * 1000) {
            Dataset::freshness = static_cast<std::uint64_t>(since);
        }
    }
    fileMenu.addSeparator();
    addApplicationShortcut(fileMenu, QIcon(":/resources/icons/menubar/create-annotation.png"), tr("Create New Annotation"), this, &MainWindow::newAnnotationSlot, QKeySequence::New);
    addApplicationShortcut(fileMenu, QIcon(":/resources/icons/menubar/open-annotation.png"), tr("Open Annotation …"), this, &MainWindow::openSlot, QKeySequence::Open);
    addApplicationShortcut(fileMenu, QIcon(":/resources/icons/menubar/open-annotation.png"), tr("Open Annotation From URL …"), this, &MainWindow::openUrlSlot, QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_O))
            .setToolTip(tr("Download a .k.zip or .nml from the web (https:// or gs://) into the annotations folder and open it."));
    auto & recentfileMenu = *fileMenu.addMenu(QIcon(":/resources/icons/menubar/open-recent.png"), tr("Recent Annotation File(s)"));
    int i = 0;
    for (auto & elem : historyEntryActions) {
        elem = recentfileMenu.addAction(QIcon(":/resources/icons/menubar/open-recent.png"), "");
        elem->setVisible(false);
        QObject::connect(elem, &QAction::triggered, [this, i](){
            openFileDispatch({skeletonFileHistory.at(i)});
        });
        ++i;
    }
    addApplicationShortcut(fileMenu, QIcon(":/resources/icons/menubar/save-annotation.png"), tr("Save Annotation"), this, &MainWindow::saveSlot, QKeySequence::Save);
    addApplicationShortcut(fileMenu, QIcon(":/resources/icons/menubar/save-annotation-as.png"), tr("Save Annotation as …"), this, &MainWindow::saveAsSlotWrap, QKeySequence::SaveAs);
    fileMenu.addAction(tr("Go To Annotations Folder"), this, &MainWindow::showAnnotationsFolder);
    fileMenu.addSeparator();
    fileMenu.addAction(QIcon(":/resources/icons/open-annotation.png"), "Import Coordinates", [this] {
        const auto filenames = QFileDialog::getOpenFileNames(this, tr("Import coordinate list"), QDir::homePath(), tr("Text files (*.txt *.csv *.tsv)"));
        if (!filenames.isEmpty()) {
            CoordinateImportWidget{filenames, this}.exec();
        }
    });
    fileMenu.addSeparator();
    fileMenu.addAction(tr("Export to nml..."), this, &MainWindow::exportToNml);
    fileMenu.addSeparator();
    addApplicationShortcut(fileMenu, QIcon(":/resources/icons/menubar/quit.png"), tr("Quit"), this, &MainWindow::close, QKeySequence::Quit);

    compressionToggleAction = &addApplicationShortcut(actionMenu, QIcon(), tr("Toggle Dataset Compression: None"), this, [this]() {
        if (Dataset::datasets.size() > 1 && !Dataset::datasets[1].allocationEnabled && !Dataset::datasets[1].isOverlay()) {// TODO multi layer
            std::swap(Dataset::datasets[0], Dataset::datasets[1]);
            std::swap(Dataset::datasets[0].renderSettings.visible, Dataset::datasets[1].renderSettings.visible);
            std::swap(Dataset::datasets[0].allocationEnabled, Dataset::datasets[1].allocationEnabled);
            std::swap(Dataset::datasets[0].loadingEnabled, Dataset::datasets[1].loadingEnabled);
            state->viewer->layerRenderSettingsChanged();
            emit widgetContainer.datasetLoadWidget.datasetChanged();
            state->viewer->updateDatasetMag();
            updateCompressionRatioDisplay();
        }
    }, Qt::Key_F4);
    actionMenu.addSeparator();
    //advanced skeleton
    const QString segStateString = segmentState == SegmentState::On ? tr("On") : tr("Off");
    toggleSegmentsAction = &addApplicationShortcut(actionMenu, QIcon(), tr("Segments: ") + segStateString, this, &MainWindow::toggleSegments, Qt::Key_A);
    newTreeAction = &addApplicationShortcut(actionMenu, QIcon(), tr("New Tree"), this, &MainWindow::newTreeSlot, Qt::Key_C);
    // the Skeletons tab's Watershed, from anywhere; its report goes to the status bar as well
    addApplicationShortcut(actionMenu, QIcon(), tr("Watershed Selected Trees"), this, [this]() {
        const auto message = widgetContainer.annotationWidget.skeletonTab.runWatershed(false);
        if (!message.isEmpty()) {
            statusBar()->showMessage(message, 10000);
        }
    }, Qt::SHIFT | Qt::Key_W);
    //skeleton
    pushBranchAction = &addApplicationShortcut(actionMenu, QIcon(), tr("Push Branch Node"), this, &MainWindow::pushBranchNodeSlot, Qt::Key_B);
    popBranchAction = &addApplicationShortcut(actionMenu, QIcon(), tr("Pop Branch Node"), this, &checkedPopBranchNode, Qt::Key_J);
    actionMenu.addSeparator();

    createSynapse = &addApplicationShortcut(actionMenu, QIcon(), tr("Create Synapse"), this, []() {
        if(state->skeletonState->selectedNodes.size() < 2) {
            if (state->skeletonState->activeNode != nullptr) {
                state->viewer->window->toggleSynapseState(); //update statusbar
                Skeletonizer::singleton().continueSynapse();
            }
        } else if(state->skeletonState->selectedNodes.size() == 2) {
            Skeletonizer::singleton().addSynapseFromNodes(state->skeletonState->selectedNodes);
        }
    }, Qt::ShiftModifier | Qt::Key_C);

    swapSynapticNodes = &addApplicationShortcut(actionMenu, QIcon(), tr("Reverse Synapse Direction")
                                                , &widgetContainer.annotationWidget.skeletonTab, &SkeletonView::reverseSynapseDirection
                                                , Qt::ShiftModifier | Qt::ControlModifier | Qt::Key_C);
    jumpToCycle = &addApplicationShortcut(actionMenu, QIcon(), tr("Jump to Cycle"), this, [this]() {
        auto cycle = Skeletonizer::singleton().findCycle();
        if (!cycle.isEmpty()) {
            Skeletonizer::singleton().select(cycle);
            Skeletonizer::singleton().jumpToNode(**(cycle.begin()));
        } else {
            QMessageBox box{this};
            box.setIcon(QMessageBox::Information);
            box.setText(tr("There are no cycles."));
            box.exec();
        }
    }, Qt::Key_L);
    actionMenu.addSeparator();
    clearSkeletonAction = actionMenu.addAction(QIcon(":/resources/icons/menubar/trash.png"), "Clear Skeleton", this, &MainWindow::clearSkeletonSlot);
    actionMenu.addSeparator();
    //segmentation
    newObjectAction = &addApplicationShortcut(actionMenu, QIcon(), tr("New segmentation object"), this, [this]() {
        widgetContainer.annotationWidget.segmentationTab.userCreateObject();
    }, Qt::Key_C);
    // N as well as C, matching merge tracing. The id comes from nextFreeSubobjectId(),
    // so it clears the user's declared max id rather than just what happens to be loaded.
    newObjectAction->setShortcuts({QKeySequence{Qt::Key_C}, QKeySequence{Qt::Key_N}});
    actionMenu.addSeparator();
    auto changeOverlayOpacity = [](int value) {
        Segmentation::singleton().alpha = static_cast<uint8_t>(std::max(0, std::min(255, static_cast<int>(Segmentation::singleton().alpha) + value)));
    };
    /* Colours are dealt from the palette by a seed (see segmentation/objectcolor.h): Shift+L
     * steps it, which recolours everything at once while keeping the palette's distinct
     * colours, and Reset goes back to seed 0, the original assignment. A custom colour set on
     * an object is left alone by both. Remembered across launches, so a shuffle that happened
     * to separate two neighbours is still there tomorrow. */
    Segmentation::singleton().setColorSeed(QSettings{}.value(SEGMENTATION_COLOR_SEED, 0).toULongLong());
    QObject::connect(&Segmentation::singleton(), &Segmentation::colorSeedChanged, this, [this](const quint64 seed){
        QSettings{}.setValue(SEGMENTATION_COLOR_SEED, seed);
        resetColorsAction->setEnabled(seed != 0);
        statusBar()->showMessage(seed == 0 ? tr("Colors: original palette.")
                                           : tr("Colors: shuffle %1 (Action ▸ Reset Colors goes back to the original).").arg(seed), 4000);
    });
    generateLUTAction = &addApplicationShortcut(actionMenu, QIcon(), tr("Shuffle Colors"), &Segmentation::singleton(), &Segmentation::shuffleColors, Qt::SHIFT | Qt::Key_L);
    generateLUTAction->setToolTip(tr("Re-deal every object's color from the palette. Objects you gave a custom color keep it."));
    resetColorsAction = actionMenu.addAction(tr("Reset Colors"), [](){ Segmentation::singleton().setColorSeed(0); });
    resetColorsAction->setToolTip(tr("Back to the original color for every object."));
    resetColorsAction->setEnabled(Segmentation::singleton().colorSeed() != 0);
    increaseOpacityAction = &addApplicationShortcut(actionMenu, QIcon(), tr("Increase Overlay Opacity"), this, [&]() { changeOverlayOpacity(10); emit overlayOpacityChanged(); }, Qt::Key_Plus);
    decreaseOpacityAction = &addApplicationShortcut(actionMenu, QIcon(), tr("Decrease Overlay Opacity"), this, [&]() { changeOverlayOpacity(-10); emit overlayOpacityChanged(); }, Qt::Key_Minus);
    enlargeBrushAction = &addApplicationShortcut(actionMenu, QIcon(), tr("Increase Brush Size (Shift + Scroll)"), &Segmentation::singleton(),
        []() { Segmentation::singleton().brush.setRadius(Segmentation::singleton().brush.getRadius() + 0.5 * Dataset::current().scales[0].x); }, Qt::SHIFT | Qt::Key_Plus);
    shrinkBrushAction = &addApplicationShortcut(actionMenu, QIcon(), tr("Decrease Brush Size (Shift + Scroll)"), &Segmentation::singleton(),
        []() { Segmentation::singleton().brush.setRadius(Segmentation::singleton().brush.getRadius() - 0.5 * Dataset::current().scales[0].x); }, Qt::SHIFT | Qt::Key_Minus);
    /* On a US layout Shift+= arrives as Shift+= or +, never Shift++, so the brush could not be
     * enlarged from the keyboard there (Shift+= raised the opacity instead). ] and [ work on any
     * layout that has them unshifted; = raises the opacity as - lowers it. Shift+= stays the
     * opacity's: giving it to the brush too would match two actions, and Qt then runs neither. */
    enlargeBrushAction->setShortcuts({QKeySequence{Qt::Key_BracketRight}, QKeySequence{Qt::SHIFT | Qt::Key_Plus}});
    shrinkBrushAction->setShortcuts({QKeySequence{Qt::Key_BracketLeft}, QKeySequence{Qt::SHIFT | Qt::Key_Minus}});
    increaseOpacityAction->setShortcuts({QKeySequence{Qt::Key_Plus}, QKeySequence{Qt::Key_Equal}});

    actionMenu.addSeparator();
    undoAction = &addApplicationShortcut(actionMenu, QIcon(), tr("Undo segmentation edit"), this, [this]() {
        UndoStack::singleton().undo(this);
    }, QKeySequence::Undo);
    redoAction = &addApplicationShortcut(actionMenu, QIcon(), tr("Redo segmentation edit"), this, [this]() {
        UndoStack::singleton().redo(this);
    }, QKeySequence::Redo);
    QObject::connect(&UndoStack::singleton(), &UndoStack::changed, this, [this]() {
        undoAction->setEnabled(UndoStack::singleton().canUndo());
        redoAction->setEnabled(UndoStack::singleton().canRedo());
    });
    undoAction->setEnabled(false);
    redoAction->setEnabled(false);

    actionMenu.addSeparator();
    /* Surfaces Annotation::magLock, which the brush and the fills have always honoured but
     * which could previously only be set by hand-editing an annotation file — so painting
     * at the wrong magnification just silently did nothing. */
    magLockAction = actionMenu.addAction(tr("Lock Painting to Magnification"), [this]() {
        auto & lock = Annotation::singleton().magLock;
        if (magLockAction->isChecked()) {
            lock = Dataset::datasets[Segmentation::singleton().layerId].magIndex;
        } else {
            lock.reset();
        }
        refreshMagLockAction();
        statusBar()->showMessage(lock ? tr("Painting locked to magnification %1.").arg(magFromIndex(*lock))
                                      : tr("Painting is no longer locked to a magnification."), 6000);
    });
    magLockAction->setCheckable(true);
    refreshMagLockAction();

    actionMenu.addSeparator();
    // flood fill. Paintera uses F / Shift+F, but F steps a slice in KNOSSOS, so this sits
    // on the neighbouring G. Not Ctrl+F: Qt maps Qt::CTRL to Command on macOS, so that
    // binding would be Cmd+F there and a literal Ctrl+F would fall through to the viewport.
    // The mouse gesture is middle click / Shift + middle click.
    /*
     * Aimed with the pointer, like the middle-click gesture it shares its code with.
     *
     * The crosshair is fixed at the centre of the viewport, so filling there meant moving
     * the view onto the region first — one navigation per fill, for an operation whose
     * whole point is picking out a particular blob. The pointer is already where the user
     * is looking.
     *
     * Falls back to the crosshair when the pointer is over no orthogonal viewport at all —
     * the 3D viewport, another window, off screen — since there is nothing to aim at then.
     * Pointing at the arbitrary viewport is *not* a fallback: it is turned away with the
     * usual "use one of the xy/xz/zy viewports", because quietly filling at the crosshair
     * of some other viewport would put voxels somewhere nobody was looking. */
    const auto fillUnderPointer = [this](const bool threeDimensional){
        const auto globalPos = QCursor::pos();
        /* widgetAt() first, because it respects stacking and viewports can be dragged on
         * top of one another — a geometry scan would then answer with whichever one it
         * happened to test first, not the one being looked at. The scan is the backup for
         * when widgetAt() comes back with nothing useful, as it does over another
         * application's window. */
        ViewportOrtho * hovered{nullptr};
        for (auto * w = QApplication::widgetAt(globalPos); w != nullptr && hovered == nullptr; w = w->parentWidget()) {
            hovered = dynamic_cast<ViewportOrtho *>(w);
        }
        if (hovered == nullptr) {
            forEachOrthoVPDo([&hovered, &globalPos](ViewportOrtho & orthoVP){
                if (hovered == nullptr && orthoVP.isVisible() && orthoVP.rect().contains(orthoVP.mapFromGlobal(globalPos))) {
                    hovered = &orthoVP;
                }
            });
        }
        if (hovered != nullptr) {
            segmentation_flood_fill(getCoordinateFromOrthogonalClick(hovered->mapFromGlobal(globalPos), *hovered), *hovered, threeDimensional);
            return;
        }
        auto * vp = state->viewer->window->viewportXY.get();
        forEachOrthoVPDo([&vp](ViewportOrtho & orthoVP){
            if (orthoVP.hasFocus()) {
                vp = &orthoVP;
            }
        });
        segmentation_flood_fill(state->viewerState->currentPosition, *vp, threeDimensional);
    };
    fill2dAction = &addApplicationShortcut(actionMenu, QIcon(), tr("2D Fill at Pointer"), this, [fillUnderPointer]() { fillUnderPointer(false); }, Qt::Key_G);
    fill3dAction = &addApplicationShortcut(actionMenu, QIcon(), tr("3D Fill at Pointer"), this, [fillUnderPointer]() { fillUnderPointer(true); }, Qt::SHIFT | Qt::Key_G);
    for (auto * action : {fill2dAction, fill3dAction}) {
        action->setToolTip(tr("Fills where the mouse is pointing, the same spot a middle click would. "
                              "With the pointer outside the xy/xz/zy viewports it falls back to the crosshair."));
    }
    fillMayLoadAction = actionMenu.addAction(tr("Fill May Load More Blocks"), [this]() {
        Segmentation::singleton().floodFillMayLoadCubes = fillMayLoadAction->isChecked();
    });
    fillMayLoadAction->setCheckable(true);
    fillMayLoadAction->setChecked(Segmentation::singleton().floodFillMayLoadCubes);
    fillMayLoadAction->setToolTip(tr("A fill normally stops at the edge of the blocks already in memory. With this on, a 2D fill "
                                     "will pull the loader along and carry on — which moves the view and evicts what you were "
                                     "looking at. 3D fills always stop at the boundary regardless."));
    fillEdgeGuardAction = actionMenu.addAction(tr("Keep Fills Off the Dataset Edge"), [this]() {
        Segmentation::singleton().floodFillAvoidsDatasetEdge = fillEdgeGuardAction->isChecked();
    });
    fillEdgeGuardAction->setCheckable(true);
    fillEdgeGuardAction->setChecked(Segmentation::singleton().floodFillAvoidsDatasetEdge);
    fillEdgeGuardAction->setToolTip(tr("Datasets often carry a one-voxel rind of background at their boundary, and because it "
                                       "wraps the whole volume a fill that reaches it escapes the object and runs to the safety "
                                       "limit. With this on the outermost voxel is excluded, unless you seed the fill there "
                                       "yourself."));

    /* Fill whatever a stroke shut in, the moment the mouse comes up.
     *
     * Off by default and stored with the annotation: it changes what every stroke does, and
     * whether that suits the work depends on what is being traced — an outline you close on
     * purpose wants it, a long process you happen to loop back over does not. */
    /* `H` for hole-filling, and it says which way it just went.
     *
     * A toggle on a hotkey needs to report itself: the menu tick is the only other
     * indication, and nobody opens a menu to find out what the key they just pressed did.
     * This one changes what every subsequent stroke does, so guessing wrong is a stroke
     * that fills something it should not have. */
    fillEnclosedAction = &addApplicationShortcut(actionMenu, QIcon(), tr("Fill Enclosed Areas After Each Stroke"), this, [this]() {
        auto & seg = Segmentation::singleton();
        seg.setFillEnclosedHoles(fillEnclosedAction->isChecked());
        statusBar()->showMessage(seg.fillEnclosedHoles
            ? tr("Filling enclosed areas: close an outline and its inside joins the object when you let go.")
            : tr("No longer filling enclosed areas — a closed outline stays hollow."), 6000);
    }, Qt::Key_H);
    fillEnclosedAction->setCheckable(true);
    fillEnclosedAction->setChecked(Segmentation::singleton().fillEnclosedHoles);
    fillEnclosedAction->setToolTip(tr("Draw a closed outline and its inside becomes part of the object when you let go. "
                                      "Every area the stroke shut in is filled, not just one, and an area closed against "
                                      "paint that was already there counts — draw a C onto an existing edge and the space "
                                      "between them fills. A stroke that closed nothing changes nothing. The inside is "
                                      "taken whatever is in it, including other labels, since it is interior to the object."));
    QObject::connect(&Segmentation::singleton(), &Segmentation::fillEnclosedHolesChanged,
                     fillEnclosedAction, &QAction::setChecked);

    /* Selecting the background as the paint id, so the brush and the fills erase.
     *
     * Background is not an object and so cannot be selected the way a label is, which left
     * erasing reachable only by holding Shift — no use for "fill this chunk away", where
     * the gesture is a keystroke rather than a drag. `0` sits with the other paint ids and
     * mirrors typing 0 into the toolbar field. */
    paintBackgroundAction = &addApplicationShortcut(actionMenu, QIcon(), tr("Paint Background (Erase)"), this, [this]() {
        auto & seg = Segmentation::singleton();
        seg.setPaintingBackground(paintBackgroundAction->isChecked());
        statusBar()->showMessage(seg.paintingBackground()
            ? tr("Painting background — the brush and the fills now erase. Click a label, or type an id, to paint again.")
            : tr("Painting labels again."), 8000);
        state->viewer->run();
    }, Qt::Key_0);
    paintBackgroundAction->setCheckable(true);
    paintBackgroundAction->setToolTip(tr("Paint and fill with id 0 instead of a label, rubbing out whatever is touched. "
                                         "Same as typing 0 into the id box, or clicking unlabelled data."));
    QObject::connect(&Segmentation::singleton(), &Segmentation::paintingBackgroundChanged, this, [this](const bool on) {
        paintBackgroundAction->setChecked(on);// it is also set by the id field and by clicking
    });

    /* Where the memory went, rather than where it might have gone.
     *
     * Worth a menu entry because the interesting number is deeply unobvious: the loader's
     * snappy cache holds a compressed copy of every cube ever modified, for the life of the
     * session. Saving writes those cubes out but cannot drop them — an evicted cube is
     * re-hydrated from exactly this cache, so clearing it would make edits vanish from the
     * screen. So the footprint of a long session tracks how much of the volume has been
     * painted, and shape interpolation reaches a lot of it in one accept. */
    actionMenu.addAction(tr("Object Inventory…"), [this]() {
        widgetContainer.annotationWidget.setVisible(true);
        widgetContainer.annotationWidget.tabs.setCurrentIndex(3);
        widgetContainer.annotationWidget.raise();
    })->setToolTip(tr("List every object in the segmentation layer, so an existing one can be found and refined."));
    /* ⌘⌫ — the platform's "delete this item" — rather than Delete or Backspace alone, which
     * already delete the active node in the viewports and a key slice in shape interpolation.
     * Application-wide because the object it acts on is chosen with . and , from the viewport,
     * where focus stays; see ObjectInventoryView::eraseCurrentEntry() for the safeguards. */
    eraseInventoryObjectAction = &addApplicationShortcut(actionMenu, QIcon(), tr("Erase Current Inventory Object"), this,
        [this](){ widgetContainer.annotationWidget.inventoryTab.eraseCurrentEntry(); }, Qt::CTRL | Qt::Key_Backspace);
    eraseInventoryObjectAction->setAutoRepeat(false);
    eraseInventoryObjectAction->setToolTip(tr("Set every voxel of the object the inventory is on to background, after asking."));
    actionMenu.addAction(tr("Memory Report"), [this]() {
        const auto loader = Loader::Controller::singleton().memoryReport();
        const auto & si = ShapeInterpolation::singleton();
        const auto size = [](const std::size_t bytes){ return QLocale::system().formattedDataSize(static_cast<qint64>(bytes)); };
        QMessageBox box{this};
        box.setIcon(QMessageBox::Information);
        box.setText(tr("Memory held by KNOSSOS"));
        auto details = tr(
            "<b>Cube cache:</b> %1 in %2 slots, %3 of them free.<br/>"
            "Taken as blocks load, up to %4 slots (the field of view), and given back when "
            "the magnification changes.<br/><br/>"
            "<b>Downloaded blocks, compressed:</b> %5 for %6 blocks.<br/>"
            "What the server sent, so that going back to a block costs a decompression "
            "rather than a download. Capped in the dataset dialog.<br/><br/>"
            "<b>Modified cubes (unsaved annotation):</b> %7 in %8 cubes, %9 each.<br/>"
            "One compressed copy of every cube touched since the annotation was opened. "
            "This is the number that grows all session. Saving writes them out but keeps "
            "them, because an evicted cube is restored from here — only opening or clearing "
            "an annotation releases them.<br/><br/>"
            "<b>Undo history:</b> %10 across %11 step(s).<br/>"
            "<b>Interpolation chain:</b> %12 across %13 key slice(s), and %14 of distance maps "
            "and cross-sections computed from them.")
            .arg(size(loader.slotBytes)).arg(loader.slotsTotal).arg(loader.slotsFree).arg(loader.slotsCapacity)
            .arg(size(loader.payloadBytes)).arg(loader.payloadBlocks)
            .arg(size(loader.snappyBytes)).arg(loader.snappyCubes)
            // per-cube average: a cube is 16 MiB raw, so this says at a glance whether the
            // data is compressing well or barely at all, which is the difference between
            // this number being a nuisance and being the whole problem
            .arg(size(loader.snappyCubes != 0 ? loader.snappyBytes / loader.snappyCubes : 0))
            .arg(size(UndoStack::singleton().totalBytes()))
            .arg(UndoStack::singleton().undoEntries().size() + UndoStack::singleton().redoEntries().size())
            .arg(size(si.sliceBytes())).arg(si.sliceCount()).arg(size(si.cacheBytes()));
        const auto * files = qobject_cast<QNetworkDiskCache *>(Network::singleton().manager.cache());// lives on this thread
        details += tr("<br/><br/><b>Downloads kept on disk:</b> %1 of blocks and %2 of annotations and dataset files, "
                      "of %3 in all, kept between sessions.<br/>"
                      "%4 of the %5 blocks downloaded this session were unchanged on the server and read from disk "
                      "instead (every one is checked with the server first). When it is full, what has gone unread "
                      "the longest is removed first. Not memory: shown because it is a cache too. Public Google Cloud "
                      "Storage only; set in the dataset dialog.<br/>%6")
            .arg(size(static_cast<std::size_t>(loader.diskBytes)))
            .arg(size(static_cast<std::size_t>(files != nullptr ? files->cacheSize() : 0)))
            .arg(size(static_cast<std::size_t>(RevalidatingDiskCache::budgetMib.load()) * 1024 * 1024))
            .arg(loader.fromDisk).arg(loader.downloads).arg(QDir::cleanPath(loader.diskFolder + "/..").toHtmlEscaped());
        if (const auto escaped = segcode::escapedIds(); escaped != 0) {
            details += tr("<br/><br/><b>Segmentation ids of 0xF0000000 and up:</b> %1, in a table of %2.<br/>"
                          "A segmentation voxel holds 32 bits in memory, and larger ids are numbered in "
                          "this table, which is kept until KNOSSOS quits.").arg(escaped).arg(size(segcode::tableBytes()));
        }
        box.setInformativeText(details);
        box.exec();
    });

    actionMenu.addSeparator();
    /* Morphology on the selected object.
     *
     * Dilate and erode get plain entries that act at once, because at a fixed step they
     * are something you press two or three times in a row and watch — putting them behind a
     * dialog would make the common case the slow one. Everything they read lives in the
     * panel the third entry opens, which is also where smoothing is driven from, since that
     * has a direction, an infill and a threshold to decide and no sensible single default.
     *
     * No shortcuts. Every letter near the painting keys is taken and these are not worth
     * displacing one; they are also the only operations here that can change a few thousand
     * voxels from a single keystroke, which is a poor fit for a key pressed by accident. */
    const auto applyMorph = [this](const morphology::Operation op){
        statusBar()->showMessage(widgetContainer.morphologyWidget.apply(op), 8000);
    };
    dilateObjectAction = actionMenu.addAction(tr("Dilate Object"), [applyMorph](){ applyMorph(morphology::Operation::Dilate); });
    dilateObjectAction->setToolTip(tr("Grow the selected object by one voxel along each axis, over a region about the "
                                      "crosshair. Dilate, Erode, Smooth… can set it to grow by the radius instead, a "
                                      "distance, which on anisotropic data reaches further in plane than through it."));
    erodeObjectAction = actionMenu.addAction(tr("Erode Object"), [applyMorph](){ applyMorph(morphology::Operation::Erode); });
    erodeObjectAction->setToolTip(tr("Shrink the selected object the same way, over the same region."));
    actionMenu.addAction(tr("Dilate, Erode, Smooth…"), [this]() {
        widgetContainer.morphologyWidget.setVisible(true);
        widgetContainer.morphologyWidget.raise();
    })->setToolTip(tr("Radius, direction, what eroded voxels become, and the smoothing threshold."));

    actionMenu.addSeparator();
    // shape interpolation. Bindings mirror Paintera's so the muscle memory carries over;
    // `S` collides with Jump to Active Node, which is a skeleton action and is therefore
    // yielded while a painting mode is active (see setWorkMode).
    shapeInterpolationToggleModeAction = &addApplicationShortcut(actionMenu, QIcon(), tr("Toggle Shape Interpolation"), this, [this]() {
        if (Annotation::singleton().annotationMode.testFlag(AnnotationMode::Mode_ShapeInterpolation)) {
            if (confirmLeavingShapeInterpolation()) {
                setWorkMode(AnnotationMode::Mode_Paint);
            }
        } else {
            setWorkMode(AnnotationMode::Mode_ShapeInterpolation);
        }
    }, Qt::Key_S);
    shapeInterpolationAcceptAction = &addApplicationShortcut(actionMenu, QIcon(), tr("Accept Interpolated Shape"), this, [this]() {
        if (ShapeInterpolation::singleton().sliceCount() < 2) {
            return;// nothing to accept; stay quiet rather than nagging on a stray Return
        }
        // never with a field in focus: ReturnToFields gives those the key before this runs
        if (qobject_cast<QAbstractSpinBox *>(QApplication::focusWidget()) != nullptr
                || qobject_cast<QLineEdit *>(QApplication::focusWidget()) != nullptr) {
            return;
        }
        const auto result = state->viewer->suspend([this]{ return ShapeInterpolation::singleton().commit(this); });
        statusBar()->showMessage(result.message, 8000);
        if (!result.cancelled) {
            // also on a partial write: the voxels are committed either way, so leaving the
            // preview up would show a stale overlay on top of real segmentation
            ShapeInterpolation::singleton().reset();
        }
        state->viewer->run();
    }, Qt::Key_Return);
    shapeInterpolationPreviewAction = &addApplicationShortcut(actionMenu, QIcon(), tr("Toggle Interpolation Preview"), this, [this]() {
        auto & si = ShapeInterpolation::singleton();
        si.setPreviewEnabled(!si.previewEnabled());
        shapeInterpolationPreviewAction->setChecked(si.previewEnabled());
        state->viewer->run();
    }, Qt::CTRL | Qt::Key_P);
    shapeInterpolationPreviewAction->setCheckable(true);
    shapeInterpolationPreviewAction->setChecked(true);
    /* How key slices are lined up before blending — see ShapeInterpolation::Alignment. A
     * submenu whose own action is what the mode switch shows and hides. */
    auto * alignMenu = actionMenu.addMenu(tr("Align Slices"));
    shapeInterpolationAlignAction = alignMenu->menuAction();
    auto * alignGroup = new QActionGroup(alignMenu);
    const std::array<std::pair<ShapeInterpolation::Alignment, QString>, 3> alignModes{{
        {ShapeInterpolation::Alignment::Overlap, tr("By Best Overlap")},
        {ShapeInterpolation::Alignment::Centroids, tr("On Their Centroids")},
        {ShapeInterpolation::Alignment::None, tr("Don't Align")},
    }};
    for (const auto & [mode, name] : alignModes) {
        auto * action = alignMenu->addAction(name, [mode = mode]() {
            ShapeInterpolation::singleton().setAlignment(mode);
            state->viewer->run();
        });
        action->setCheckable(true);
        action->setData(static_cast<int>(mode));
        alignGroup->addAction(action);
    }
    alignMenu->setToolTipsVisible(true);
    alignGroup->actions()[0]->setToolTip(tr("Shift the second key slice by whatever translation makes the two outlines overlap the most. "
                                            "Follows the bulk of an irregular shape, where a branch on one side would pull its centroid off."));
    alignGroup->actions()[1]->setToolTip(tr("Shift the two key slices onto a common centre of mass before interpolating."));
    alignGroup->actions()[2]->setToolTip(tr("Blend the slices where they are. A structure that drifts sideways between slices pinches, "
                                            "and disappears entirely once the two outlines no longer overlap."));
    Segmentation::singleton().setFillEnclosedHoles(
        QSettings{}.value(SEGMENTATION_FILL_ENCLOSED, false).toBool());
    const auto showAlignment = [alignGroup](const ShapeInterpolation::Alignment mode) {
        for (auto * action : alignGroup->actions()) {
            action->setChecked(action->data().toInt() == static_cast<int>(mode));
        }
    };
    /* Last session's choice; an annotation carrying its own value overrides it on load.
     * Before there were three modes this was a yes/no for centroids, and a yes there is
     * taken as wanting alignment at all — which is now best overlap. */
    {
        QSettings settings;
        auto mode = ShapeInterpolation::Alignment::Overlap;
        if (settings.contains(SEGMENTATION_ALIGNMENT)) {
            mode = static_cast<ShapeInterpolation::Alignment>(std::clamp(settings.value(SEGMENTATION_ALIGNMENT).toInt(), 0, 2));
        } else if (settings.contains(SEGMENTATION_ALIGN_CENTROIDS) && !settings.value(SEGMENTATION_ALIGN_CENTROIDS).toBool()) {
            mode = ShapeInterpolation::Alignment::None;
        }
        ShapeInterpolation::singleton().setAlignment(mode);
    }
    showAlignment(ShapeInterpolation::singleton().alignment());
    // the setting is stored per annotation, so loading one moves the tick without going
    // through these actions
    QObject::connect(&ShapeInterpolation::singleton(), &ShapeInterpolation::alignmentChanged, alignMenu, showAlignment);
    /* Duplicate one slice's outline onto another.
     *
     * For the case where the run needs one more slice that is very nearly the same as the
     * one before it — the alternative is redrawing it by hand for the sake of a few voxels.
     * Interpolated slices can be copied too, since the shape halfway between two key slices
     * is often the right starting point a few slices further along.
     *
     * Ctrl+Shift+C/V rather than plain Ctrl+C/V: Ctrl+V is paste-coordinate in the
     * viewports, and these are only visible in shape interpolation anyway. */
    copySliceAction = &addApplicationShortcut(actionMenu, QIcon(), tr("Copy Key Slice"), this, [this]() {
        QString note;
        ShapeInterpolation::singleton().copySliceAt(
            axisGet(state->viewerState->currentPosition, ShapeInterpolation::singleton().normalAxis()), note);
        warnShapeInterpolation(note);
    }, Qt::CTRL | Qt::SHIFT | Qt::Key_C);
    pasteSliceAction = &addApplicationShortcut(actionMenu, QIcon(), tr("Paste Key Slice Here"), this, [this]() {
        auto & si = ShapeInterpolation::singleton();
        const auto depth = axisGet(state->viewerState->currentPosition, si.normalAxis());
        const auto result = state->viewer->suspend([this, &si, depth]{ return si.pasteSliceAt(depth, this); });
        statusBar()->showMessage(result.message, 8000);
        state->viewer->run();
    }, Qt::CTRL | Qt::SHIFT | Qt::Key_V);
    copySliceAction->setToolTip(tr("Copy the outline at this slice — painted or interpolated — so it can be stamped onto another."));
    pasteSliceAction->setToolTip(tr("Write the copied outline at this slice and make it a key slice, ready to adjust with the brush."));

    shapeInterpolationDiscardAction = actionMenu.addAction(QIcon(":/resources/icons/menubar/trash.png"), tr("Discard Painted Slices"), [this]() {
        auto & si = ShapeInterpolation::singleton();
        if (si.sliceCount() == 0) {
            return;
        }
        QMessageBox prompt{this};
        prompt.setIcon(QMessageBox::Question);
        prompt.setText(tr("Erase the %n painted key slice(s) of this chain?", "", static_cast<int>(si.sliceCount())));
        // it is one step in History (writeAll opens an UndoScope), which brings the chain back too
        prompt.setInformativeText(tr("Undo (%1) brings them back.").arg(QKeySequence(QKeySequence::Undo).toString(QKeySequence::NativeText)));
        auto * confirm = prompt.addButton(tr("Erase"), QMessageBox::AcceptRole);
        prompt.setDefaultButton(prompt.addButton(tr("Cancel"), QMessageBox::RejectRole));
        prompt.exec();
        if (prompt.clickedButton() == confirm) {
            const auto result = state->viewer->suspend([this]{ return ShapeInterpolation::singleton().eraseSlices(this); });
            statusBar()->showMessage(result.message, 8000);
            ShapeInterpolation::singleton().reset();
            state->viewer->run();
        }
    });

    actionMenu.addSeparator();
    clearMergelistAction = actionMenu.addAction(QIcon(":/resources/icons/menubar/trash.png"), tr("Discard All Segmentation Edits…"), this, &MainWindow::discardSegmentationEdits);
    //proof reading mode
    modeSwitchSeparator = actionMenu.addSeparator();
    /* No shortcuts on these two: 1 and 2 now switch to whatever the mode list's first and
     * second entries are, and in proof reading that list is exactly these two modes. Two
     * visible actions sharing a shortcut means neither fires. */
    setMergeModeAction = actionMenu.addAction(tr("Switch to Merge Tracing Mode"), this, [this]() { setWorkMode(AnnotationMode::Mode_MergeTracing); });
    setPaintModeAction = actionMenu.addAction(tr("Switch to Paint Mode"), this, [this]() { setWorkMode(AnnotationMode::Mode_Paint); });
    modeSwitchSeparator->setVisible(false);
    setMergeModeAction->setVisible(false);
    setPaintModeAction->setVisible(false);

    /* 1 to 9 switch to that entry of the mode list.
     *
     * By position in the list rather than by a table of modes, because the list already
     * shows those numbers — WorkModeModel::recreate() sorts the modes by name and prefixes
     * each with its index — and because the list changes: with no segmentation layer it is
     * just the two tracing modes, and in proof reading just merge and paint. Driving the
     * combo box means the key and what the dropdown reads can never disagree.
     *
     * No menu entries: nine of them would swamp the Action menu, and the numbers are
     * already visible where it matters, in the dropdown itself. */
    for (int slot = 1; slot <= 9; ++slot) {
        createGlobalAction(this, Qt::Key_0 + slot, [this, slot]() {
            if (slot <= modeCombo.count()) {
                chooseWorkMode(slot - 1);// setCurrentIndex alone would only relabel the combo: activated() fires for clicks, not for programmatic changes
            } else {
                statusBar()->showMessage(tr("There are only %n mode(s) for this dataset.", "", modeCombo.count()), 4000);
            }
        });
    }

    menuBar()->addMenu(&actionMenu);

    auto viewMenu = menuBar()->addMenu("&Navigation");

    auto & jumpToActiveNode = addApplicationShortcut(*viewMenu, QIcon(), tr("Jump to Active Node"), &Skeletonizer::singleton(), [this]() {
        boost::optional<floatCoordinate> pos;
        auto meshPriority = !state->skeletonState->jumpToSkeletonNext;
        const auto * const activeTree = Skeletonizer::singleton().skeletonState.activeTree;
        if (meshPriority) {
            if (state->skeletonState->meshLastClickInformation && activeTree && state->skeletonState->meshLastClickInformation.get().treeId == activeTree->treeID) {
                pos = state->skeletonState->meshLastClickInformation.get().coord;
            } else if (activeTree && activeTree->mesh && activeTree->mesh->position_buf.bind() && (activeTree->mesh->position_buf.size() > static_cast<int>(3 * sizeof(float)))) {
                pos = floatCoordinate{};
                activeTree->mesh->position_buf.read(0, &pos.get(), 3 * sizeof(float));
                activeTree->mesh->position_buf.release();
                pos.get() /= Dataset::current().scales[0];
            }
        }
        if (pos) {
            state->viewer->setPosition(pos.get());
            state->skeletonState->jumpToSkeletonNext = state->skeletonState->activeNode != nullptr;
        } else {
            if (state->skeletonState->activeNode && state->skeletonState->activeNode->correspondingTree == activeTree) {
                Skeletonizer::singleton().jumpToNode(*state->skeletonState->activeNode);
            }
            state->skeletonState->jumpToSkeletonNext = false;
        }
        viewport3D->refocus();
    }, Qt::Key_S);
    jumpToActiveNodeAction = &jumpToActiveNode;
    addApplicationShortcut(*viewMenu, QIcon(), tr("Forward-traverse Tree"), &Skeletonizer::singleton(), []() { Skeletonizer::singleton().goToNode(NodeGenerator::Direction::Forward); }, Qt::Key_X);
    addApplicationShortcut(*viewMenu, QIcon(), tr("Backward-traverse Tree"), &Skeletonizer::singleton(), []() { Skeletonizer::singleton().goToNode(NodeGenerator::Direction::Backward); }, Qt::SHIFT | Qt::Key_X);
    nextNodeInTableAction = &addApplicationShortcut(*viewMenu, QIcon(), tr("Next Node in Table"), this, [this](){widgetContainer.annotationWidget.skeletonTab.jumpToNextNode(true);}, Qt::Key_N);
    addApplicationShortcut(*viewMenu, QIcon(), tr("Previous Node in Table"), this, [this](){widgetContainer.annotationWidget.skeletonTab.jumpToNextNode(false);}, Qt::Key_P);
    nextInTableAction = &addApplicationShortcut(*viewMenu, QIcon(), tr("Go to Next Tree in Table"), this, [this](){ jumpInTable(true); }, Qt::Key_Z);
    prevInTableAction = &addApplicationShortcut(*viewMenu, QIcon(), tr("Go to Previous Tree in Table"), this, [this](){ jumpInTable(false); }, Qt::SHIFT | Qt::Key_Z);
    QObject::connect(&widgetContainer.annotationWidget.tabs, &QTabWidget::currentChanged, this, &MainWindow::refreshTableJumpActions);
    QObject::connect(&widgetContainer.annotationWidget, &DialogVisibilityNotify::visibilityChanged, this, &MainWindow::refreshTableJumpActions);
    /* Skeletons in the slice viewports, on or off. Preferences ▸ Trees owns the setting (and
     * saves it); this entry, its shortcut and the Skeletons tab's checkbox all drive it and
     * follow it, so whichever is used the other two agree. A hidden skeleton is not drawn in
     * the picking pass either, so clicks while painting go to the voxels underneath. */
    auto * treesTab = &widgetContainer.preferencesWidget.treesTab;
    auto * showSkeletonsCheck = &widgetContainer.annotationWidget.skeletonTab.showSkeletonsCheck;
    showSkeletonsAction = &addApplicationShortcut(*viewMenu, QIcon(), tr("Show Skeletons"), this, [this, treesTab](){
        treesTab->setShowInOrtho(showSkeletonsAction->isChecked());
    }, Qt::CTRL | Qt::SHIFT | Qt::Key_T);
    showSkeletonsAction->setCheckable(true);
    showSkeletonsAction->setChecked(treesTab->showsInOrtho());
    showSkeletonsCheck->setChecked(treesTab->showsInOrtho());
    QObject::connect(treesTab, &TreesTab::orthoVisibilityChanged, this, [this, showSkeletonsCheck](const bool shown){
        showSkeletonsAction->setChecked(shown);
        showSkeletonsCheck->setChecked(shown);
    });
    QObject::connect(showSkeletonsCheck, &QCheckBox::toggled, treesTab, &TreesTab::setShowInOrtho);
    /* Next / previous object in the scanned inventory. Deliberately absent from every list
     * in setWorkMode(): finding an existing object to refine is wanted in all of them, and
     * unlike N and P above these two are not contended, so nothing has to yield. Comma and
     * period read as < and > on the keycap and are bound nowhere else. */
    nextInventoryObjectAction = &addApplicationShortcut(*viewMenu, QIcon(), tr("Next Object in Inventory"), this,
        [this](){widgetContainer.annotationWidget.inventoryTab.jumpToNextEntry(true);}, Qt::Key_Period);
    prevInventoryObjectAction = &addApplicationShortcut(*viewMenu, QIcon(), tr("Previous Object in Inventory"), this,
        [this](){widgetContainer.annotationWidget.inventoryTab.jumpToNextEntry(false);}, Qt::Key_Comma);
    for (auto * action : {nextInventoryObjectAction, prevInventoryObjectAction}) {
        // a held shortcut otherwise repeats at the OS key rate, and every repeat is a
        // recentering plus a fresh supercube
        action->setAutoRepeat(false);
    }
    refreshTableJumpActions();
    QObject::connect(&widgetContainer.annotationWidget.inventoryTab, &ObjectInventoryView::message,
                     this, [this](const QString & text){ statusBar()->showMessage(text, 6000); });

    viewMenu->addSeparator();

    viewMenu->addAction(QIcon(":/resources/icons/menubar/preferences.png"), "Navigation Settings", [this](){
        widgetContainer.preferencesWidget.setVisible(true);
        widgetContainer.preferencesWidget.tabs.setCurrentIndex(5);

    });

    auto * commentsMenu = menuBar()->addMenu("&Comment Shortcuts");
    menuBar()->addMenu(&categoriesMenu);
    auto addCommentShortcut = [&, this](auto * menu, const int number, const QKeySequence key){
        bool comment = menu == commentsMenu;
        auto & action = addApplicationShortcut(*menu, QIcon(), "", this, [comment, number, this](){
            const auto placed = comment ? placeComment(number-1) : widgetContainer.annotationWidget.segmentationTab.addObjectWithCategory(number - 1);
            if (placed) {
                activityLabel.setText(comment ? tr("Added comment: ") + CommentSetting::comments[number - 1].text : tr("Added object: %1").arg(widgetContainer.annotationWidget.segmentationTab.getCategory(number - 1)));
                activityLabel.setVisible(true);
                activityAnimation.setDirection(QAbstractAnimation::Forward);
                activityAnimation.start();
            }
        }, key);
        (comment? commentActions : categoryActions).push_back(&action);
        action.setEnabled(false);
    };

    for (int number = 1; number < 11; ++number) {
        addCommentShortcut(commentsMenu, number, QKeySequence(QString("Ctrl+%1").arg(number%10)));
        if (number > 1) { addCommentShortcut(&categoriesMenu, number, QKeySequence(QString("Alt+%1").arg((number-1)%10))); }
    }

    commentsMenu->addSeparator();
    commentsMenu->addAction(QIcon(":/resources/icons/menubar/preferences.png"), "Comment Settings", [this](){
        widgetContainer.annotationWidget.setVisible(true);
        widgetContainer.annotationWidget.tabs.setCurrentIndex(2);
    });

    auto preferenceMenu = menuBar()->addMenu("&Preferences");
    preferenceMenu->addAction(tr("Load Custom Preferences"), this, &MainWindow::loadCustomPreferencesSlot);
    preferenceMenu->addAction(tr("Save Custom Preferences"), this, &MainWindow::saveCustomPreferencesSlot);
    preferenceMenu->addAction(tr("Reset to Default Preferences"), this, &MainWindow::defaultPreferencesSlot);
    preferenceMenu->addSeparator();
    preferenceMenu->addAction(QIcon(":/resources/icons/menubar/preferences.png"), "Preferences", &widgetContainer.preferencesWidget, &PreferencesWidget::show);

    auto windowMenu = menuBar()->addMenu("&Windows");
    windowMenu->addAction(QIcon{}, tr("Dataset Browser"), &widgetContainer.datasetBrowser, &DatasetBrowser::show);
    windowMenu->addAction(QIcon(":/resources/icons/layers.png"), tr("Layers"), &widgetContainer.layerDialogWidget, &LayerDialogWidget::show);
    windowMenu->addAction(QIcon(":/resources/icons/menubar/annotation.png"), tr("Annotation"), &widgetContainer.annotationWidget, &AnnotationWidget::show);
    windowMenu->addAction(QIcon(":/resources/icons/menubar/zoom.png"), tr("Zoom"), &widgetContainer.zoomWidget, &ZoomWidget::show);
    windowMenu->addAction(QIcon(":/resources/icons/menubar/snapshot.png"), tr("Take a Snapshot"), &widgetContainer.snapshotWidget, &SnapshotWidget::show);

#ifdef KNOSSOS_PYTHON
    scriptingMenu = menuBar()->addMenu("&Scripting");
#endif

    auto & helpMenu = *menuBar()->addMenu("&Help");

    cheatsheetAction = helpMenu.addAction(QIcon(), tr("Cheatsheet"));
    cheatsheetAction->setCheckable(true);
    QObject::connect(cheatsheetAction, &QAction::triggered, [this](const bool checked) { cheatsheet.setVisible(checked); } );
    QObject::connect(&cheatsheet, &QDockWidget::visibilityChanged, [this](const bool visible) { cheatsheetAction->setChecked(visible); });

    addApplicationShortcut(helpMenu, QIcon(), tr("Documentation … "), this, []() { QDesktopServices::openUrl({MainWindow::docUrl}); }, Qt::Key_F1);
    helpMenu.addSeparator();
    helpMenu.addAction("Copy Log to Clipboard", this, []() {
        auto *  mimeData = new QMimeData;
        mimeData->setUrls({QUrl::fromLocalFile(QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation) + "/log.txt")});
        QApplication::clipboard()->setMimeData(mimeData);
    });
    helpMenu.addSeparator();
    helpMenu.addAction(QIcon(":/resources/icons/menubar/about.png"), "About", &widgetContainer.aboutDialog, &AboutDialog::show);
}

void MainWindow::closeEvent(QCloseEvent *event) {
    if (!saveChangesFirst(tr("Quitting closes it."))) {
        event->ignore();
        return;//we changed our mind – we dont want to quit anymore
    }
#ifdef KNOSSOS_PYTHON
    EmitOnCtorDtor eocd(&SignalRelay::Signal_MainWindow_closeEvent, state->signalRelay, event);
#endif
    state->quitSignal = true;
    QApplication::processEvents();//ensure everything’s done
    Loader::Controller::singleton().suspendLoader();
    objinv::Inventory::singleton().suspend();// checkpoints the sweep, then joins its thread
    saveSettings();
    // event loop will stop after this
    QApplication::closeAllWindows();// generates – otherwise missing – hideEvents for saveGeometry
    event->accept();
}

/* A .k.zip can carry Python scripts, and opening one used to run them at once: whoever made the
 * file could run anything on the computer of whoever opened it. So show what would run and ask.
 * A load that a script asks for (silent) has nobody to ask, so it runs none. */
static void runEmbeddedScripts(const std::vector<EmbeddedScript> & scripts, const QStringList & files, const bool silent, QStatusBar & statusBar) {
    if (scripts.empty()) {
        return;
    }
    QStringList names;
    for (const auto & script : scripts) {
        names << script.name;
    }
#ifndef KNOSSOS_PYTHON
    (void)silent;
    qWarning() << "not running the Python scripts" << names.join(", ") << "in" << files.join(", ") << "– this KNOSSOS is built without Python";
    statusBar.showMessage(QObject::tr("Not run, as this KNOSSOS has no Python: %1. Kept in the annotation.").arg(names.join(", ")), 10000);
#else
    if (state->scripting == nullptr) {
        return;
    }
    if (silent) {
        qWarning() << "not running the Python scripts" << names.join(", ") << "in" << files.join(", ") << "– open the file from the File menu to be asked";
        return;
    }
    const auto pluginDir = state->scripting->getPluginDir();
    QStringList replaced;
    QString sources;
    for (const auto & script : scripts) {
        const auto pluginName = QFileInfo{script.name}.fileName();// what runFile() installs it as
        if (QFileInfo::exists(pluginDir + '/' + pluginName)) {
            replaced << pluginName;
        }
        sources += QString("# ── %1 ──\n%2\n\n").arg(script.name, QString::fromUtf8(script.source));
    }
    const int maxShown{100'000};
    if (sources.size() > maxShown) {
        sources = sources.left(maxShown) + QObject::tr("\n… (cut short)");
    }
    const bool one = scripts.size() == 1;
    QMessageBox prompt{QApplication::activeWindow()};
    prompt.setIcon(QMessageBox::Warning);
    prompt.setText(one ? QObject::tr("Run the Python script in this annotation?") : QObject::tr("Run the %1 Python scripts in this annotation?").arg(scripts.size()));
    prompt.setInformativeText(QObject::tr("%1 contains %2.\n\n"
                                          "A script can do anything you can do on this computer: read, change or delete your files, and send them over the internet. "
                                          "Run it only if you trust whoever made the file. Show Details to read it.\n\n"
                                          "KNOSSOS also adds a script it runs to your plugins in %3%4. "
                                          "Whether run or not, the scripts stay in the annotation and are saved with it.")
                              .arg(files.join(", "), names.join(", "), pluginDir
                                   , replaced.isEmpty() ? QString{} : QObject::tr(", replacing your own %1").arg(replaced.join(", "))));
    prompt.setDetailedText(sources);
    const auto * run = prompt.addButton(QObject::tr("Run"), QMessageBox::AcceptRole);
    auto * dontRun = prompt.addButton(QObject::tr("Don’t Run"), QMessageBox::RejectRole);
    prompt.setDefaultButton(dontRun);
    prompt.setEscapeButton(dontRun);
    prompt.exec();
    if (prompt.clickedButton() != run) {
        statusBar.showMessage(QObject::tr("Not run: %1. Kept in the annotation.").arg(names.join(", ")), 10000);
        return;
    }
    for (const auto & script : scripts) {
        QBuffer buffer;
        buffer.setData(script.source);
        try {
            state->scripting->runFile(buffer, script.name, true);
        } catch (const std::runtime_error & error) {
            qWarning() << "running" << script.name << "failed:" << error.what();
        }
    }
#endif
}

//file menu functionality
bool MainWindow::openFileDispatch(QStringList fileNames, const bool mergeAll, const bool silent) {
    if (fileNames.empty()) {
        return false;
    }
    waitForSave();
    bool mergeSegmentation = mergeAll;
    bool mergeSkeleton = mergeAll;
    bool dropped{false};// part of what was open, cleared to make room
    {
    const bool existingSegmentation = Segmentation::singleton().hasSegData();
    const bool existingSkeleton = !state->skeletonState->trees.empty();
    const bool existingExtraFiles = !Annotation::singleton().extraFiles.isEmpty();
    const int existingCount = existingSegmentation + existingSkeleton + existingExtraFiles;
    if (!mergeAll && existingCount > 0) {
        QMessageBox prompt{QApplication::activeWindow()};
        prompt.setIcon(QMessageBox::Question);
        prompt.setText(QObject::tr("Which action would you like to choose?"));
        QString text = tr("There is existing: <ul>")
            + (existingSegmentation ? tr("<li>Segmentation data</li>") : tr(""))
            + (existingSkeleton ? tr("<li>Skeleton data</li>") : tr(""))
            + (existingExtraFiles ? tr("<li>Extra files</li>") : tr(""))
            + tr("</ul>")
            + (existingSegmentation || existingSkeleton ? tr("which can be merged or overwritten.") : tr(""));
        prompt.setInformativeText(text);
        const bool multiple = existingCount > 1;
        const auto * overrideAllButton = prompt.addButton(QObject::tr("&Overwrite%1").arg(multiple ? " All" : ""), QMessageBox::AcceptRole);
        const auto * keepAllButton = multiple ? prompt.addButton(QObject::tr("&Keep All"), QMessageBox::AcceptRole) : nullptr;
        const auto * segmentationKeepButton = existingSegmentation ? prompt.addButton(QObject::tr("Keep%1 Seg&mentation").arg(multiple ? " only" : ""), QMessageBox::AcceptRole) : nullptr;
        const auto * skeletonKeepButton = existingSkeleton ? prompt.addButton(QObject::tr("Keep%1 &Skeleton").arg(multiple ? " only" : ""), QMessageBox::AcceptRole) : nullptr;
        const auto * cancelButton = prompt.addButton(QMessageBox::Cancel);
        prompt.exec();
        if (prompt.clickedButton() == cancelButton) {
            return false;
        }
        mergeSegmentation = prompt.clickedButton() == keepAllButton || prompt.clickedButton() == segmentationKeepButton;
        mergeSkeleton = prompt.clickedButton() == keepAllButton || prompt.clickedButton() == skeletonKeepButton;
        /* Overwriting used to drop changes not saved yet without a word: this prompt says
         * what exists, not what is unsaved, so "Overwrite" read as harmless. */
        const bool overwrite = prompt.clickedButton() == overrideAllButton;
        const auto opening = fileNames.size() == 1 ? tr("Opening “%1”").arg(QFileInfo{fileNames.front()}.fileName()) : tr("Opening %n files", "", fileNames.size());
        const auto consequence = overwrite ? tr("%1 replaces it.").arg(opening)
                               : existingSegmentation && !mergeSegmentation ? tr("%1 replaces its segmentation.").arg(opening)
                               : existingSkeleton && !mergeSkeleton ? tr("%1 replaces its skeleton.").arg(opening)
                               : QString{};// all of it kept: merged into, nothing lost
        if (!consequence.isEmpty() && !saveChangesFirst(consequence)) {
            return false;
        }
        dropped = !consequence.isEmpty();
        if (overwrite) {
            Annotation::singleton().clearAnnotation();
            updateTitlebar();
        } else {
            if (!mergeSegmentation) {
                Segmentation::singleton().clear();
                if (mergeSkeleton) {
                    /* The trees stay but the painting their splits made is gone, and the
                     * annotation is not cleared, so nothing else says so: Watershed all
                     * skipped them as already split, and the inventory kept the pieces' rows. */
                    skelwsForgetSplits();
                    objinv::Inventory::singleton().segmentationDropped();
                }
            }
            if (!mergeSkeleton) {
                Skeletonizer::singleton().clearSkeleton();
            }
        }
    }
    }
    /* A merge loads into the open annotation, and a file that fails partway leaves it holding
     * part of that file, so a failure clears everything below. That used to take what was
     * open with it, saved or not, when merging was chosen precisely to keep it. So a copy is
     * taken first, in memory as for a save, and written and reopened only if a file fails. */
    const bool intoOpen = (mergeSegmentation || mergeSkeleton) && (Segmentation::singleton().hasSegData() || !state->skeletonState->trees.empty());
    const auto openFilename = Annotation::singleton().annotationFilename;
    const bool openUnsaved = Annotation::singleton().unsavedChanges || dropped;// differs from its file then
    std::optional<AnnotationSnapshot> recovery;
    if (intoOpen) {
        try {
            updateExtraFiles();
            const auto folder = QFileInfo{annotationFileDefaultPath()}.absolutePath();
            QDir{}.mkpath(folder);
            recovery = annotationSnapshot(folder + QDateTime::currentDateTime().toString("'/before-merge-'yyyyMMdd'T'HHmmss'.k.zip'"));
        } catch (std::exception & error) {
            qWarning() << "no copy of the annotation before the merge:" << error.what();
        }
    }

    bool multipleFiles = fileNames.size() > 1;
    Annotation::singleton().guiMode = GUIMode::None; // always reset to default gui
    auto nmlEndIt = std::stable_partition(std::begin(fileNames), std::end(fileNames), [](const QString & elem){
        return QFileInfo(elem).suffix().toLower() == "nml";
    });
    auto plyEndIt = std::stable_partition(nmlEndIt, std::end(fileNames), [](const QString & elem){
        return QFileInfo(elem).suffix().toLower() == "ply";
    });
    auto swcEndIt = std::stable_partition(plyEndIt, std::end(fileNames), [](const QString & elem){
        return QFileInfo(elem).suffix().toLower() == "swc";
    });

    auto nmls = std::vector<QString>(std::begin(fileNames), nmlEndIt);
    auto plys = std::vector<QString>(nmlEndIt, plyEndIt);
    auto swcs = std::vector<QString>(plyEndIt, swcEndIt);
    auto zips = std::vector<QString>(swcEndIt, std::end(fileNames));

    /* The inventory's marks as each .k.zip opened carries them, in order. The open
     * annotation's own entry is dropped first: it is from its last save (saving writes a fresh
     * one from the live marks), and merging in a file that had none imported it back over
     * them, undoing every mark made since. */
    Annotation::singleton().extraFiles.remove(OBJECT_INVENTORY_FILE);
    QList<QByteArray> inventoryStates;
    std::vector<EmbeddedScript> scripts;
    QStringList scriptFiles;
    try {
        LoadingCursor loadingcursor;
        QSignalBlocker blocker{Skeletonizer::singleton()};
        for (const auto & filename : nmls) {
            const QString treeCmtOnMultiLoad = multipleFiles ? QFileInfo(filename).fileName() : "";
            QFile file(filename);
            Skeletonizer::singleton().loadXmlSkeleton(file, mergeSkeleton, treeCmtOnMultiLoad);
            updateRecentFile(filename);
            mergeSkeleton |= multipleFiles;// multiple files have to be merged
        }
        for (const auto & filename : plys) {
            QFile file(filename);
            Skeletonizer::singleton().loadMesh(file, boost::none, filename);
            updateRecentFile(filename);
        }
        for (const auto & filename : swcs) {
            parseSWC(QFile{filename});
            updateRecentFile(filename);
        }
        for (const auto & filename : zips) {
            const QString treeCmtOnMultiLoad = multipleFiles ? QFileInfo(filename).fileName() : "";
            auto found = annotationFileLoad(filename, mergeSkeleton, treeCmtOnMultiLoad);
            if (!found.empty()) {
                scriptFiles << QFileInfo{filename}.fileName();
                std::move(std::begin(found), std::end(found), std::back_inserter(scripts));
            }
            if (Annotation::singleton().extraFiles.contains(OBJECT_INVENTORY_FILE)) {
                inventoryStates << Annotation::singleton().extraFiles.take(OBJECT_INVENTORY_FILE);
            }
            updateRecentFile(filename);
            mergeSkeleton |= multipleFiles;// multiple files have to be merged
        }
    } catch (std::runtime_error & error) {
        Annotation::singleton().unsavedChanges = false;// meh, don’t ask
        newAnnotationSlot();
        QString keptAt;// where the copy is if it was written but did not reopen
        bool restored{false};
        if (recovery) {
            try {
                annotationWrite(*recovery);
                keptAt = recovery->filename;
                restored = reopenMergeRecovery(keptAt, openFilename, openUnsaved);
            } catch (std::exception & writeError) {
                qWarning() << "writing the annotation from before the merge failed:" << writeError.what();
            }
            recovery.reset();
        }
        if (!silent) {
            QMessageBox fileErrorBox{QApplication::activeWindow()};
            fileErrorBox.setIcon(QMessageBox::Warning);
            fileErrorBox.setText(tr("Loading failed."));
            // the reason in plain view when it is one a user can act on (offline, a moved file)
            auto informative = dynamic_cast<const DatasetUnavailable *>(&error) != nullptr ? QString::fromStdString(error.what())
                                                                                           : tr("One of the files could not be loaded successfully.");
            if (restored) {
                informative += ' ' + tr("The annotation is back as it was before the merge.");
            } else if (!keptAt.isEmpty()) {
                informative += ' ' + tr("What was open before the merge is in %1.").arg(QDir::toNativeSeparators(keptAt));
            } else if (intoOpen) {
                informative += ' ' + tr("What was open before the merge could not be kept.");
            }
            fileErrorBox.setInformativeText(informative);
            fileErrorBox.setDetailedText(error.what());
            fileErrorBox.exec();
        }
        if (silent) {
            throw;
        }
        return false;
    }
    recovery.reset();// loaded: not needed
    Skeletonizer::singleton().resetData();
    refreshMagLockAction();// annotation.xml may carry a brush_lock

    if (Annotation::singleton().extraFiles.contains(VIEWPORT_LAYOUTS_FILE)) {
        QStringList skipped;
        const auto added = ViewportLayouts::singleton().importJson(Annotation::singleton().extraFiles[VIEWPORT_LAYOUTS_FILE], skipped);
        if (added != 0 || !skipped.isEmpty()) {
            QStringList parts;
            if (added != 0) {
                parts << tr("%n viewport layout(s) imported from the annotation", "", added);
            }
            if (!skipped.isEmpty()) {// never redefine an arrangement the user already has
                parts << tr("kept your own: %1").arg(skipped.join(", "));
            }
            statusBar()->showMessage(parts.join(" · "), 8000);
        }
    }

    /* Which objects have already been walked: a record of work, so it rides with the
     * annotation. Added to the open annotation's marks when merging into it, and each
     * further file's to the ones before; only a plain open replaces them. */
    for (int i = 0; i < inventoryStates.size(); ++i) {
        widgetContainer.annotationWidget.inventoryTab.importStateJson(inventoryStates[i], i > 0 || mergeSegmentation || mergeSkeleton);
    }
    // keyed by object id, which a merge into an open annotation can renumber, so only on a plain load
    if (!mergeSegmentation && Annotation::singleton().extraFiles.contains(OBJECT_COLOR_KEYS_FILE)) {
        Segmentation::singleton().importDetachedColorKeysJson(Annotation::singleton().extraFiles[OBJECT_COLOR_KEYS_FILE]);
    }

    Annotation::singleton().setUnsavedChanges(multipleFiles || mergeSkeleton || mergeSegmentation);// merge implies changes
    if (!mergeSkeleton && !mergeSegmentation) { // if an annotation was already open don't change its filename, otherwise…
        // if multiple files are loaded, let KNOSSOS generate a new filename. Otherwise either an .nml or a .k.zip was loaded
        Annotation::singleton().annotationFilename = multipleFiles ? "" : !nmls.empty() ? nmls.front() : !plys.empty() ? plys.front() : !swcs.empty() ? swcs.front() : zips.front();
    }
    updateTitlebar();
    if (!silent) {// a script’s loads are its own business
        recordSessionAnnotation(Annotation::singleton().annotationFilename);
    }

    if (Segmentation::singleton().job.id != 0) { // we need to apply job mode here to ensure that all necessary parts are loaded by now.
        setJobModeUI(true);
        Segmentation::singleton().startJobMode();
    }

    state->viewer->window->widgetContainer.zoomWidget.update();
    runEmbeddedScripts(scripts, scriptFiles, silent, *statusBar());// once all of it is loaded, as a script expects

    return true;
}

bool MainWindow::newAnnotationSlot() {
    if (!saveChangesFirst(tr("Starting a new annotation clears it."))) {
        return false;
    }
    Annotation::singleton().clearAnnotation();
    updateTitlebar();
    return true;
}

bool MainWindow::saveChangesFirst(const QString & consequence) {
    waitForSave();
    if (!Annotation::singleton().unsavedChanges) {
        return true;
    }
    const auto & filename = Annotation::singleton().annotationFilename;
    QMessageBox question{QApplication::activeWindow()};
    question.setIcon(QMessageBox::Warning);
    question.setText(filename.isEmpty() ? tr("Save the changes to the open annotation first?")
                                        : tr("Save the changes to “%1” first?").arg(QFileInfo{filename}.fileName()));
    question.setInformativeText(consequence + ' ' + tr("Changes that are not saved are lost."));
    question.setStandardButtons(QMessageBox::Save | QMessageBox::Discard | QMessageBox::Cancel);// Discard reads “Don’t Save” on macOS
    question.setDefaultButton(QMessageBox::Save);
    const auto choice = question.exec();
    if (choice == QMessageBox::Discard) {
        return true;
    }
    if (choice != QMessageBox::Save) {
        return false;
    }
    saveSlot();// as File ▸ Save: may ask about an interpolation, or for a name
    waitForSave();// written before anything replaces it
    return !Annotation::singleton().unsavedChanges;
}

void MainWindow::offerCrashRecovery() {
    if (!std::exchange(crashed, false)) {
        return;
    }
    const auto path = std::exchange(crashedSessionAnnotation, QString{});
    const QFileInfo info{path};
    if (path.isEmpty() || !info.exists()) {
        statusBar()->showMessage(tr("KNOSSOS did not quit normally last time, and left no annotation file to reopen."), 15000);
        return;
    }
    QMessageBox box{this};
    box.setIcon(QMessageBox::Warning);
    box.setText(tr("KNOSSOS did not quit normally last time."));
    box.setInformativeText(tr("The last annotation it saved or opened is “%1”, saved %2. Open it? Anything changed after that save is not in it.")
                           .arg(info.fileName(), QLocale{}.toString(info.lastModified(), QLocale::ShortFormat)));
    box.setDetailedText(QDir::toNativeSeparators(path));
    auto * open = box.addButton(tr("Open"), QMessageBox::AcceptRole);
    box.addButton(tr("Not Now"), QMessageBox::RejectRole);
    box.setDefaultButton(open);
    box.exec();
    if (box.clickedButton() == open) {
        openFileDispatch({path});
    }
}

/**
  * opens the file dialog and receives a skeleton file name path. If the file dialog is not cancelled
  * the skeletonFileHistory queue is updated with the file name entry. The history entries are compared to the
  * selected file names. If the file is already loaded it will not be put into the queue
  *
  */
void MainWindow::openSlot() {
    const auto choices = tr("KNOSSOS annotation file(s) "
        "(*"
#ifndef Q_OS_MACOS
        ".k"
#endif
        ".zip *.nml *.nmx *.ply *.swc)");
    const QStringList fileNames = state->viewer->suspend([this, &choices]{
        return QFileDialog::getOpenFileNames(this, "Open annotation file(s)", openFileDirectory, choices);
    });
    if (fileNames.empty() == false) {
        openFileDirectory = QFileInfo(fileNames.front()).absolutePath();
        openFileDispatch(fileNames);
    }
}

namespace {
/* A field for one URL that wraps, so a long one can be read whole rather than scrolled
 * through, but otherwise behaves like a line edit: Enter presses the dialog's default
 * button instead of starting a new line, Tab moves the focus, and line breaks in pasted
 * text are dropped, joining a URL that was broken across lines where it was copied from. */
class UrlEdit : public QPlainTextEdit {
    void keyPressEvent(QKeyEvent * event) override {
        if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
            event->ignore();// passed on to the dialog
            return;
        }
        QPlainTextEdit::keyPressEvent(event);
    }
    void insertFromMimeData(const QMimeData * source) override {
        if (source->hasText()) {// as the base, which leaves the field alone for anything else
            QMimeData oneLine;
            oneLine.setText(source->text().remove(u'\r').remove(u'\n'));
            QPlainTextEdit::insertFromMimeData(&oneLine);
        }
    }
public:
    UrlEdit() {
        setTabChangesFocus(true);
    }
    QSize sizeHint() const override {
        return sizeFor(80, 3);
    }
    QSize minimumSizeHint() const override {// a scroll area's own leaves room for both scroll bars: 6 lines
        return sizeFor(20, 1);
    }
private:
    QSize sizeFor(const int characters, const int lines) const {
        const auto margin = 2 * (frameWidth() + qCeil(document()->documentMargin()));
        // a laid-out line is the line spacing rounded up, and the scroll range counts
        // the last line hidden unless a pixel is left below it
        return {characters * fontMetrics().averageCharWidth() + margin, lines * qCeil(QFontMetricsF{font()}.lineSpacing()) + margin + 1};
    }
};
}

namespace {
enum class DownloadStop { None, Cancelled, Stalled };
constexpr int URL_STALL_MS = 30000;

/* Open Annotation From URL's download.
 *
 * A starter .k.zip runs to tens of MB, and this used to be a status bar line and nothing else: no
 * progress to speak of, no Cancel, and no limit, so a connection that stopped sending kept
 * KNOSSOS waiting for good. Now a progress dialog with Cancel comes up after half a second (a
 * copy from the disk cache opens without one), and the download gives up once no data has
 * arrived for 30 s. */
QPair<bool, QByteArray> downloadAnnotation(QWidget * parent, const QUrl & url, const QString & name, DownloadStop & stop) {
    QProgressDialog progress{QObject::tr("Downloading %1 …").arg(name), QObject::tr("Cancel"), 0, 0, parent};
    progress.setWindowTitle(QObject::tr("Open Annotation From URL"));
    progress.setWindowModality(Qt::WindowModal);
    progress.setMinimumDuration(500);
    progress.setAutoClose(false);
    progress.setAutoReset(false);
    QPointer<QNetworkReply> reply;
    auto error = QNetworkReply::NoError;
    bool cancelled = false;
    auto & network = Network::singleton();
    const auto showProgress = [&progress, &name](const qint64 received, const qint64 total){
        progress.setMaximum(total > 0 ? static_cast<int>(total / 1024) : 0);// KiB, which an int holds; 0 is a busy bar
        progress.setValue(static_cast<int>(received / 1024));
        progress.setLabelText(total > 0 ? QObject::tr("Downloading %1 … %2 of %3 MB").arg(name).arg(received / 1e6, 0, 'f', 1).arg(total / 1e6, 0, 'f', 1)
                                        : QObject::tr("Downloading %1 … %2 MB").arg(name).arg(received / 1e6, 0, 'f', 1));
    };
    /* From the reply itself: Network::progressChanged comes only from Google hosts. Elsewhere
     * the first reply is watched for an auth refusal instead, and its progress never reported. */
    const auto started = QObject::connect(&network, &Network::startedNetworkRequest, &progress, [&reply, &error, &progress, showProgress](QNetworkReply & r){
        reply = &r;
        QObject::connect(&r, &QNetworkReply::errorOccurred, &progress, [&error](const QNetworkReply::NetworkError code){ error = code; });
        QObject::connect(&r, &QNetworkReply::downloadProgress, &progress, showProgress);
    });
    QObject::connect(&progress, &QProgressDialog::canceled, &progress, [&cancelled, &reply](){
        cancelled = true;
        if (reply) {
            reply->abort();
        }
    });
    progress.setValue(0);// starts the clock for the half second
    const auto result = network.refresh(url, URL_STALL_MS);
    QObject::disconnect(started);
    stop = cancelled ? DownloadStop::Cancelled
         : !result.first && (error == QNetworkReply::TimeoutError || error == QNetworkReply::OperationCanceledError) ? DownloadStop::Stalled// the latter before Qt 6.12
         : DownloadStop::None;
    return result;
}
}

void MainWindow::openUrlSlot() {
    QSettings settings;
    QDialog dialog{this};
    dialog.setWindowTitle(tr("Open Annotation From URL"));
    QLabel label{tr("URL of a .k.zip or .nml file (https:// or gs://):")};
    UrlEdit edit;
    edit.setPlainText(settings.value(ANNOTATION_LAST_URL).toString());
    edit.selectAll();// typing or pasting replaces the last URL
    QDialogButtonBox buttons{QDialogButtonBox::Ok | QDialogButtonBox::Cancel};
    QObject::connect(&buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    QObject::connect(&buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    QVBoxLayout layout{&dialog};
    layout.addWidget(&label);
    layout.addWidget(&edit, 1);// a bigger window gets a bigger field
    layout.addWidget(&buttons);
    const bool ok = state->viewer->suspend([&dialog]{ return dialog.exec(); }) == QDialog::Accepted;
    const auto text = edit.toPlainText().trimmed();// pasted URLs often carry a stray space or newline, as in the dataset dialog
    if (!ok || text.isEmpty()) {
        return;
    }
    settings.setValue(ANNOTATION_LAST_URL, text);
    openAnnotationUrl(QUrl{text});
}

/* Downloads an annotation and opens the copy.
 *
 * The file is kept, in annotationFiles/downloaded/ under its own name, rather than read
 * from a temporary: everything downstream — the recent-files list, Save writing back to
 * where the annotation came from, autosave next to it — works on a path, and Save should
 * land somewhere the user can find again rather than in a temp directory that is cleaned
 * away. An existing file of that name is never overwritten, since it may hold edits made
 * after an earlier download; the new copy gets a numbered name instead. */
bool MainWindow::openAnnotationUrl(QUrl url) {
    const auto fail = [this](const QString & why){
        QMessageBox box{this};
        box.setIcon(QMessageBox::Warning);
        box.setText(tr("Could not open the annotation from that URL."));
        box.setInformativeText(why);
        state->viewer->suspend([&box]{ return box.exec(); });
        return false;
    };
    if (url.scheme() == "gs") {// gs://bucket/path is the same object as storage.googleapis.com/bucket/path
        url = QUrl{QString{"https://storage.googleapis.com/%1%2"}.arg(url.host(), url.path())};
    }
    if (!url.isValid() || (url.scheme() != "https" && url.scheme() != "http")) {
        return fail(tr("Only http://, https:// and gs:// URLs can be opened this way. For a file on this computer use Open Annotation …"));
    }
    auto name = url.fileName();
    const QStringList accepted{".k.zip", ".zip", ".nml", ".nmx"};
    if (std::none_of(std::begin(accepted), std::end(accepted), [&name](const QString & ext){ return name.endsWith(ext, Qt::CaseInsensitive); })) {
        return fail(tr("“%1” does not look like an annotation file. The URL has to end in .k.zip, .zip, .nml or .nmx.").arg(name));
    }

    statusBar()->showMessage(tr("Downloading %1 …").arg(name));
    DownloadStop stop{DownloadStop::None};
    const auto download = state->viewer->suspend([this, &url, &name, &stop]{ return downloadAnnotation(this, url, name, stop); });
    statusBar()->clearMessage();
    if (stop == DownloadStop::Cancelled) {
        statusBar()->showMessage(tr("Download of %1 cancelled.").arg(name), 5000);
        return false;
    }
    if (stop == DownloadStop::Stalled) {
        return fail(tr("The download stalled: no data arrived for %1 s.").arg(URL_STALL_MS / 1000));
    }
    if (!download.first) {
        /* The reason, such as the status the server answered. The body of its error page used to be
         * all there was to go on, and was often empty, or an XML document repeating the status. */
        const auto why = Network::lastError();
        return fail(why.isEmpty() ? tr("The download failed: %1").arg(QString::fromUtf8(download.second.left(300)))
                                  : tr("The download failed. %1").arg(why));
    }
    const auto & bytes = download.second;
    if (name.endsWith(".zip", Qt::CaseInsensitive) && !bytes.startsWith("PK")) {
        // a login page or an error document served with 200, not the archive
        return fail(tr("The server answered, but not with a zip archive (%1 bytes). Check that the URL is public and points at the file itself.").arg(bytes.size()));
    }

    const auto folder = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation) + "/annotationFiles/downloaded";
    if (!QDir{}.mkpath(folder)) {
        return fail(tr("Could not create %1.").arg(folder));
    }
    // keep the full extension (.k.zip is two suffixes) when numbering a duplicate
    const auto extension = std::find_if(std::begin(accepted), std::end(accepted), [&name](const QString & ext){ return name.endsWith(ext, Qt::CaseInsensitive); });
    const auto stem = name.left(name.size() - extension->size());
    auto path = folder + '/' + name;
    for (int n = 2; QFileInfo::exists(path); ++n) {
        path = folder + '/' + QString{"%1 (%2)%3"}.arg(stem).arg(n).arg(name.right(extension->size()));
    }
    QSaveFile file{path};
    if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.commit()) {
        return fail(tr("Could not save the download to %1: %2").arg(path, file.errorString()));
    }
    qDebug() << "downloaded annotation" << url.toString(QUrl::RemoveQuery) << "to" << path;
    return openFileDispatch({path});
}

void MainWindow::saveSlot() {
    if (!settleShapeInterpolationBeforeSaving()) {
        return;
    }
    waitForSave();// it may be what names the file
    auto annotationFilename = Annotation::singleton().annotationFilename;
    if (annotationFilename.isEmpty()) {
        saveAsSlot();
    } else {
        saveInBackground(annotationFilename);
    }
}

void MainWindow::saveAsSlotWrap() {
    if (!settleShapeInterpolationBeforeSaving()) {
        return;
    }
    saveAsSlot(false);
}

/* An interpolation in progress is not in the annotation.
 *
 * Key slices are painted voxels and go to disk with everything else, but the volume
 * *between* them exists only as a preview until the chain is accepted — so a save taken
 * mid-chain writes an annotation with the ends of an object and nothing in the middle, and
 * looks complete when it is reopened. Offer to write it first.
 *
 * Deliberately hung off the explicit save paths rather than the save itself: autosave
 * saves too, and a modal question arriving on a timer, while the user is painting, is
 * worse than the problem it solves. Autosaves keep writing key slices only, and the next
 * manual save asks. */
bool MainWindow::settleShapeInterpolationBeforeSaving() {
    auto & si = ShapeInterpolation::singleton();
    if (!Annotation::singleton().annotationMode.testFlag(AnnotationMode::Mode_ShapeInterpolation) || si.sliceCount() < 2) {
        return true;// nothing interpolated, so nothing the save would miss
    }
    QMessageBox prompt{this};
    prompt.setIcon(QMessageBox::Question);
    prompt.setText(tr("Accept the interpolated shape before saving?"));
    prompt.setInformativeText(tr("The chain has %n key slice(s). The slices themselves are saved either way, but the "
                                 "interpolated volume between them is only a preview until it is accepted — save without "
                                 "accepting and the annotation holds the key slices alone.",
                                 "", static_cast<int>(si.sliceCount())));
    auto * accept = prompt.addButton(tr("Accept, then save"), QMessageBox::AcceptRole);
    auto * plain = prompt.addButton(tr("Save without accepting"), QMessageBox::DestructiveRole);
    prompt.addButton(tr("Cancel"), QMessageBox::RejectRole);
    prompt.setDefaultButton(accept);
    state->viewer->suspend([&prompt]{ return prompt.exec(); });
    if (prompt.clickedButton() == plain) {
        return true;
    }
    if (prompt.clickedButton() != accept) {
        return false;
    }
    const auto result = state->viewer->suspend([this]{ return ShapeInterpolation::singleton().commit(this); });
    statusBar()->showMessage(result.message, 8000);
    if (result.cancelled) {
        return false;// they backed out of the write; don't then save behind their back
    }
    si.reset();
    state->viewer->run();
    return true;
}

void MainWindow::saveAsSlot(const bool onlySelectedTrees, const bool saveTime, const bool saveDatasetPath) {
    const auto & suggestedFile = saveFileDirectory.isEmpty() ? annotationFileDefaultPath() : saveFileDirectory + '/' + annotationFileDefaultName();

    QString fileName = state->viewer->suspend([this, suggestedFile]{
        return QFileDialog::getSaveFileName(this, tr("Save the KNOSSOS annotation file"), suggestedFile
#ifndef Q_OS_MACOS
                                            , tr("KNOSSOS annotation file (*.k.zip)")
#endif
                                            );
    });

    if (!fileName.isEmpty()) {
        const auto chosen = fileName;
        // Only a trailing .k.zip, .zip or .k comes off: "cortex.k3" keeps its ".k".
        static const QRegularExpression kzipSuffix{R"regex((\.k)?(\.zip)?$)regex"};
        fileName.remove(kzipSuffix);
        const auto target = fileName + ".k.zip";
        /* The dialog asked about replacing `chosen`, not `target`. On macOS it has no filter to
         * add the extension for it, so typing "cell_12" there checked for a file called
         * cell_12 and then saved over cell_12.k.zip without a word. */
        if (target != chosen && QFileInfo::exists(target)) {
            QMessageBox box{this};
            box.setIcon(QMessageBox::Warning);
            box.setText(tr("“%1” already exists. Do you want to replace it?").arg(QFileInfo(target).fileName()));
            box.setInformativeText(tr("Annotations are saved with the .k.zip extension, so “%1” would be saved as “%2”, "
                                      "replacing the file that is there now.").arg(QFileInfo(chosen).fileName(), QFileInfo(target).fileName()));
            auto * replace = box.addButton(tr("Replace"), QMessageBox::DestructiveRole);
            box.addButton(QMessageBox::Cancel);
            box.setDefaultButton(QMessageBox::Cancel);
            state->viewer->suspend([&box]{ return box.exec(); });
            if (box.clickedButton() != replace) {
                return;
            }
        } else if (fileName != chosen && target != chosen) {
            QMessageBox box{QApplication::activeWindow()};
            box.setIcon(QMessageBox::Information);
            box.setText(tr("Fixed filename"));
            box.setInformativeText(tr("The supplied filename has been changed: \n%1 to\n%2").arg(chosen, target));
            box.exec();
        }
        saveFileDirectory = QFileInfo(fileName).absolutePath();
        saveInBackground(fileName + ".k.zip", false, onlySelectedTrees, saveTime, saveDatasetPath);
    }
}

QString MainWindow::prepareSave(QString filename, const bool allocIncrement) {
    waitForSave();
    if (filename.isEmpty()) {
        filename = annotationFileDefaultPath();
    } else {// to prevent update of the initial default path
        if (filename.endsWith(".nml") || filename.endsWith(".nmx")) {
            filename.chop(4);
            filename += ".k.zip";
        }
        if (allocIncrement && Annotation::singleton().autoFilenameIncrementBool) {
            int index = skeletonFileHistory.indexOf(filename);
            filename = updatedFileName(filename);
            if (index != -1) {//replace old filename with updated one
                skeletonFileHistory.replace(index, filename);
                historyEntryActions[index]->setText(filename);
            }
        }
    }
    emit aboutToSave();
    updateExtraFiles();
    return filename;
}

void MainWindow::updateExtraFiles() {
    // Ride along in the .k.zip via extraFiles, which round trips unrecognised entries
    // verbatim — so saved arrangements travel with the annotation.
    const auto layoutsJson = ViewportLayouts::singleton().userLayoutsJson();
    if (ViewportLayouts::singleton().userLayouts().empty()) {
        Annotation::singleton().extraFiles.remove(VIEWPORT_LAYOUTS_FILE);
    } else {
        Annotation::singleton().extraFiles[VIEWPORT_LAYOUTS_FILE] = layoutsJson;
    }
    const auto visitedJson = widgetContainer.annotationWidget.inventoryTab.stateJson();
    if (visitedJson.isEmpty()) {
        Annotation::singleton().extraFiles.remove(OBJECT_INVENTORY_FILE);
    } else {
        Annotation::singleton().extraFiles[OBJECT_INVENTORY_FILE] = visitedJson;
    }
    const auto colorKeysJson = Segmentation::singleton().detachedColorKeysJson();
    if (colorKeysJson.isEmpty()) {
        Annotation::singleton().extraFiles.remove(OBJECT_COLOR_KEYS_FILE);
    } else {
        Annotation::singleton().extraFiles[OBJECT_COLOR_KEYS_FILE] = colorKeysJson;
    }
}

bool MainWindow::reopenMergeRecovery(const QString & path, const QString & filename, const bool unsaved) {
    const auto history = skeletonFileHistory;// the copy is no file of the user’s, so keep it off File ▸ Recent
    try {
        openFileDispatch({path}, false, true);// silent: no prompt, and no embedded script runs again
    } catch (std::exception & error) {
        qWarning() << "reopening the annotation from before the merge failed:" << error.what();
        return false;
    }
    skeletonFileHistory = history;
    for (std::size_t i = 0; i < historyEntryActions.size(); ++i) {
        const auto entry = static_cast<int>(i) < skeletonFileHistory.size() ? skeletonFileHistory[static_cast<int>(i)] : QString{};
        historyEntryActions[i]->setText(entry);
        historyEntryActions[i]->setVisible(!entry.isEmpty());
    }
    Annotation::singleton().annotationFilename = filename;
    Annotation::singleton().setUnsavedChanges(unsaved);
    updateTitlebar();
    QFile::remove(path);
    return true;
}

void MainWindow::finishSave(const QString & filename) {
    if (Annotation::singleton().autoFilenameIncrementBool && Annotation::singleton().keepNumberedCopies > 0) {
        if (const auto removed = pruneNumberedCopies(filename, Annotation::singleton().keepNumberedCopies); !removed.isEmpty()) {
            qDebug() << "removed older numbered copies:" << removed;
        }
    }
    Annotation::singleton().annotationFilename = filename;
    updateRecentFile(filename);
    updateTitlebar();
    recordSessionAnnotation(filename);
}

void MainWindow::claimSession() {
    const auto folder = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
    QDir{}.mkpath(folder);
    const auto path = folder + "/session.lock";
    const bool leftBehind = QFileInfo::exists(path);
    sessionLock.emplace(path);
    sessionLock->setStaleLockTime(0);// stale only once its process is gone, however long that one ran
    if (!sessionLock->tryLock(0)) {
        sessionLock.reset();// another KNOSSOS is running, and it keeps the record
        return;
    }
    QSettings settings;
    crashed = leftBehind;
    if (crashed) {
        crashedSessionAnnotation = settings.value(SESSION_ANNOTATION).toString();
    }
    settings.remove(SESSION_ANNOTATION);// this session’s own from here on
}

void MainWindow::recordSessionAnnotation(const QString & path) {
    if (!sessionLock || path.isEmpty()) {
        return;
    }
    QSettings settings;
    settings.setValue(SESSION_ANNOTATION, path);
    settings.sync();// now: a crash is when it is needed
}

// shown without a nested event loop, which could start another save inside waitForSave()
void MainWindow::reportSaveError(const QString & filename, const QString & error) {
    auto * errorBox = new QMessageBox(QApplication::activeWindow());
    errorBox->setAttribute(Qt::WA_DeleteOnClose);
    errorBox->setIcon(QMessageBox::Critical);
    errorBox->setText(tr("File save failed"));
    errorBox->setInformativeText(filename);
    errorBox->setDetailedText(error);
    errorBox->open();
}

void MainWindow::save(QString filename, const bool silent, const bool allocIncrement, const bool onlySelectedTrees, const bool saveTime, const bool saveDatasetPath)
try {
    LoadingCursor loadingcursor;
    filename = prepareSave(filename, allocIncrement);
    annotationFileSave(filename, onlySelectedTrees, saveTime, saveDatasetPath);
    finishSave(filename);
} catch (std::exception & error) {
    if (silent) {
        throw;
    } else {
        reportSaveError(filename, error.what());
    }
}

/* Save, autosave and Save As: what takes a large annotation's save long — deflating the
 * inventory and the edited cubes, and writing — goes to saveThread, and the main thread
 * only copies what editing could change. The annotation reads as saved once the file is
 * written, and only if nothing changed after the copy was taken. */
void MainWindow::saveInBackground(QString filename, const bool allocIncrement, const bool onlySelectedTrees, const bool saveTime, const bool saveDatasetPath) {
    std::shared_ptr<AnnotationSnapshot> snapshot;
    try {
        LoadingCursor loadingcursor;
        filename = prepareSave(filename, allocIncrement);
        snapshot = std::make_shared<AnnotationSnapshot>(annotationSnapshot(filename, onlySelectedTrees, saveTime, saveDatasetPath));
    } catch (std::exception & error) {
        reportSaveError(filename, error.what());
        return;
    }
    const auto written = QtConcurrent::run(&saveThread, [snapshot](){
        try {
            annotationWrite(*snapshot);
            return QString{};
        } catch (std::exception & error) {
            return QString::fromUtf8(error.what());
        }
    });
    static std::uint64_t saves{0};
    const auto serial = ++saves;
    backgroundSave = BackgroundSave{filename, Annotation::singleton().changeCount, written, serial};
    auto * watcher = new QFutureWatcher<QString>(this);
    QObject::connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, serial](){
        watcher->deleteLater();
        if (backgroundSave && backgroundSave->serial == serial) {
            waitForSave();
        }// else waitForSave() came first
    });
    watcher->setFuture(written);
    updateTitlebar();
}

void MainWindow::waitForSave() {
    if (!backgroundSave) {
        return;
    }
    const auto job = std::move(*backgroundSave);
    backgroundSave.reset();
    const auto error = job.written.result();// waits
    if (!error.isEmpty()) {
        updateTitlebar();
        reportSaveError(job.filename, error);
        return;
    }
    if (Annotation::singleton().changeCount == job.changeCount) {
        Annotation::singleton().setUnsavedChanges(false);
    }
    finishSave(job.filename);
}

void MainWindow::exportToNml() {
    if (state->skeletonState->trees.empty()) {
        QMessageBox box{QApplication::activeWindow()};
        box.setIcon(QMessageBox::Information);
        box.setText(tr("No Save"));
        box.setInformativeText(tr("No skeleton was found. Not saving!"));
        box.exec();
        return;
    }
    auto info = QFileInfo(Annotation::singleton().annotationFilename);
    auto defaultpath = annotationFileDefaultPath();
    defaultpath.chop(6);
    defaultpath += ".nml";
    const auto & suggestedFilepath = Annotation::singleton().annotationFilename.isEmpty() ? defaultpath : info.absoluteDir().path() + "/" + info.baseName() + ".nml";
    auto filename = state->viewer->suspend([this, &suggestedFilepath]{
        return QFileDialog::getSaveFileName(this, "Export to skeleton file", suggestedFilepath, "KNOSSOS skeleton file (*.nml)");
    });
    if(filename.isEmpty() == false) {
        if(filename.endsWith(".nml") == false) {
            filename += ".nml";
        }
        nmlExport(filename);
    }
}

/* Z / Shift+Z step through the table in front of you: the Inventory's objects while the
 * Annotation window shows that tab, the same as . and , from anywhere, else the tree table. */
void MainWindow::jumpInTable(const bool forward) {
    auto & annotation = widgetContainer.annotationWidget;
    if (annotation.showsInventory()) {
        annotation.inventoryTab.jumpToNextEntry(forward);
    } else {
        annotation.skeletonTab.jumpToNextTree(forward);
    }
}

void MainWindow::refreshTableJumpActions() {
    const bool inventory = widgetContainer.annotationWidget.showsInventory();
    nextInTableAction->setText(inventory ? tr("Go to Next Object in Inventory") : tr("Go to Next Tree in Table"));
    prevInTableAction->setText(inventory ? tr("Go to Previous Object in Inventory") : tr("Go to Previous Tree in Table"));
    for (auto * action : {nextInTableAction, prevInTableAction}) {
        action->setAutoRepeat(!inventory);// as for . and ,: each object is a recentering and a fresh supercube
    }
}

void MainWindow::setWorkMode(AnnotationMode workMode) {
    if (workModes.find(workMode) == std::end(workModes)) {
        workMode = AnnotationMode::Mode_Tracing;
    }
    modeCombo.setCurrentIndex(workModeModel.indexOf(workMode));
    auto & mode = Annotation::singleton().annotationMode;
    mode = workMode;
    const bool trees = mode.testFlag(AnnotationMode::Mode_TracingAdvanced) || mode.testFlag(AnnotationMode::Mode_MergeTracing);
    const bool skeleton = mode.testFlag(AnnotationMode::Mode_Tracing) || mode.testFlag(AnnotationMode::Mode_TracingAdvanced) || mode.testFlag(AnnotationMode::Mode_MergeTracing);
    const bool segmentation = mode.testFlag(AnnotationMode::Mode_Paint) || mode.testFlag(AnnotationMode::Mode_MergeSimple) || mode.testFlag(AnnotationMode::Mode_MergeTracing) || mode.testFlag(AnnotationMode::Mode_Selection);
    toggleSegmentsAction->setVisible(mode.testFlag(AnnotationMode::Mode_TracingAdvanced));
    segmentStateLabel.setVisible(mode.testFlag(AnnotationMode::Mode_TracingAdvanced));
    if (mode.testFlag(AnnotationMode::Mode_TracingAdvanced)) {
        setSegmentState(segmentState);
    } else if (mode.testFlag(AnnotationMode::Mode_Tracing)) {
        setSegmentState(SegmentState::On);
    }
    newTreeAction->setVisible(trees);
    const bool painting = mode.testFlag(AnnotationMode::Mode_Paint);
    newObjectAction->setVisible(painting);
    // `N` is "new object" while painting; everywhere else it stays Next Node in Table
    /* The inventory's next/previous pair is deliberately NOT in this function. Locating an
     * existing object to refine is wanted in every mode, and unlike N here its keys collide
     * with nothing, so there is no reason to yield them. Please do not "fix" that by adding
     * them to one of these lists. */
    nextNodeInTableAction->setEnabled(!painting);
    pushBranchAction->setVisible(mode.testFlag(AnnotationMode::NodeEditing));
    popBranchAction->setVisible(mode.testFlag(AnnotationMode::NodeEditing));
    createSynapse->setVisible(mode.testFlag(AnnotationMode::Mode_TracingAdvanced));
    swapSynapticNodes->setVisible((mode.testFlag(AnnotationMode::Mode_TracingAdvanced)));
    clearSkeletonAction->setVisible(skeleton && !mode.testFlag(AnnotationMode::Mode_MergeTracing));
    generateLUTAction->setVisible(segmentation);
    resetColorsAction->setVisible(segmentation);
    for (auto * action : {subobjectIdLabelAction, subobjectIdAction, paintTargetAction}) {
        action->setVisible(segmentation);
    }
    for (auto * action : {fillEnclosedAction}) {// only a brush can close anything
        action->setVisible(mode.testFlag(AnnotationMode::Brush));
        action->setEnabled(mode.testFlag(AnnotationMode::Brush));
    }
    // no brush, no paint id to point at the background
    paintBackgroundAction->setVisible(mode.testFlag(AnnotationMode::Brush));
    paintBackgroundAction->setEnabled(mode.testFlag(AnnotationMode::Brush));
    paintBackgroundAction->setChecked(Segmentation::singleton().paintingBackground());
    subobjectIdEdit.refresh();
    increaseOpacityAction->setVisible(segmentation);
    decreaseOpacityAction->setVisible(segmentation);
    enlargeBrushAction->setVisible(mode.testFlag(AnnotationMode::Brush));
    shrinkBrushAction->setVisible(mode.testFlag(AnnotationMode::Brush));
    const bool shapeInterpolation = mode.testFlag(AnnotationMode::Mode_ShapeInterpolation);
    const bool fills = mode.testFlag(AnnotationMode::Mode_Paint);
    for (auto * action : {fill2dAction, fill3dAction, fillMayLoadAction}) {
        action->setVisible(fills);
        action->setEnabled(fills);
    }
    for (auto * action : {shapeInterpolationAcceptAction, shapeInterpolationPreviewAction, shapeInterpolationAlignAction,
                         shapeInterpolationDiscardAction, copySliceAction, pasteSliceAction}) {
        action->setVisible(shapeInterpolation);
        action->setEnabled(shapeInterpolation);// Return/Ctrl+P must not fire in other modes
    }
    updateShapeInterpolationLabel();
    // `S` toggles shape interpolation only from the two painting modes it switches between;
    // everywhere else it stays Jump to Active Node
    const bool paintish = shapeInterpolation || mode == AnnotationMode::Mode_Paint;
    shapeInterpolationToggleModeAction->setVisible(paintish);
    shapeInterpolationToggleModeAction->setEnabled(paintish);
    jumpToActiveNodeAction->setEnabled(!paintish);

    /* A mode switch can change what is under a pointer that never moved — the shape
     * interpolation panel is hidden on the way out, a confirmation dialog opens and closes
     * over a viewport — and neither produces the enter/leave crossing that hasCursor is
     * maintained by. Without this the brush cursor stays missing until the pointer is
     * dragged into another viewport. */
    forEachVPDo([](ViewportBase & vp){ vp.syncCursorInside(); });
    clearMergelistAction->setVisible(segmentation && !mode.testFlag(AnnotationMode::Mode_MergeTracing));
    categoriesMenu.setEnabled(segmentation && !mode.testFlag(AnnotationMode::Mode_Selection));
    for (auto * action : categoriesMenu.actions()) {
        action->setEnabled(categoriesMenu.isEnabled());
    }
    if (mode.testFlag(AnnotationMode::Mode_MergeTracing) && state->skeletonState->activeNode != nullptr) {// sync subobject and node selection
        Skeletonizer::singleton().selectObjectForNode(*state->skeletonState->activeNode);
    }

    if (!mode.testFlag(AnnotationMode::Mode_ShapeInterpolation)) {
        ShapeInterpolation::singleton().reset();// leaving the mode drops any in-progress slice chain
    }
    cheatsheet.load(workMode);
}

void MainWindow::setSegmentState(const SegmentState newState) {
    segmentState = newState;
    QString stateName = "";
    QString nextState = "";
    switch(segmentState) {
    case SegmentState::On:
        stateName = tr("<font color='#00D36F'>On</font>");
        nextState = tr("off once");
        Annotation::singleton().annotationMode |= AnnotationMode::LinkedNodes;
        break;
    case SegmentState::Off_Once:
        stateName = tr("<font color='darkGoldenRod'>Off once</font>");
        nextState = tr("off");
        Annotation::singleton().annotationMode &= ~QFlags<AnnotationMode>(AnnotationMode::LinkedNodes);
        break;
    case SegmentState::Off:
        stateName = tr("<font color='#34A4FF'>Off</font>");
        nextState = tr("on");
        Annotation::singleton().annotationMode &= ~QFlags<AnnotationMode>(AnnotationMode::LinkedNodes);
        break;
    }
    toggleSegmentsAction->setText(tr("Turn segments %1").arg(nextState));
    segmentStateLabel.setText(tr("Segments (toggle with a): ") + stateName);
}

void MainWindow::toggleSegments() {
    switch(segmentState) {
    case SegmentState::On:
        setSegmentState(SegmentState::Off_Once);
        break;
    case SegmentState::Off_Once:
        setSegmentState(SegmentState::Off);
        break;
    case SegmentState::Off:
        setSegmentState(SegmentState::On);
        break;
    }
}

void MainWindow::setSynapseState(const SynapseState newState) {
    synapseState = newState;
    switch(synapseState) {
    case SynapseState::Off:
        synapseStateLabel.setText(tr(""));
        break;
    case SynapseState::SynapticCleft:
        synapseStateLabel.setText(tr("Synapse mode: <font color='#00D36F'>trace cleft</font>"));
        break;
    case SynapseState::PostSynapse:
        synapseStateLabel.setText(tr("Synapse mode: <font color='#34A4FF'>set post synapse</font>"));
        break;
    }
    newTreeAction->setText((synapseState == SynapseState::SynapticCleft) ? "New Tree / Finish Synapse" : "New Tree");
    createSynapse->setEnabled(synapseState == SynapseState::Off); // Only allow new synapse if there is none active atm.
    synapseStateLabel.setHidden(synapseStateLabel.text().isEmpty());
}

void MainWindow::toggleSynapseState() {
    switch(synapseState) {
    case SynapseState::Off:
        setSynapseState(SynapseState::SynapticCleft);
        break;
    case SynapseState::SynapticCleft:
        setSynapseState(SynapseState::PostSynapse);
        break;
    case SynapseState::PostSynapse:
        setSynapseState(SynapseState::Off);
        break;
    }
}

void MainWindow::clearSkeletonSlot() {
    if (Annotation::singleton().unsavedChanges && !state->skeletonState->trees.empty()) {
        // unsaved work goes with the trees: offer to save it first, as quitting does
        if (saveChangesFirst(tr("Clearing the skeleton removes every tree and node, and can't be undone."))) {
            Skeletonizer::singleton().clearSkeleton();
        }
        return;
    }
    if (Annotation::singleton().unsavedChanges || !state->skeletonState->trees.empty()) {
        QMessageBox question{QApplication::activeWindow()};
        question.setIcon(QMessageBox::Question);
        question.setText(tr("Do you really want to clear the skeleton?"));
        question.setInformativeText(tr("This erases all trees and their nodes and cannot be undone."));
        QPushButton const * const ok = question.addButton(tr("Clear skeleton"), QMessageBox::AcceptRole);
        question.addButton(QMessageBox::Cancel);
        question.exec();
        if (question.clickedButton() == ok) {
            Skeletonizer::singleton().clearSkeleton();
        }
    }
}

/* Action ▸ Discard All Segmentation Edits. It was called Clear Merge List and did this in one
 * click without a word: every painted voxel goes (the loader drops its edited cubes), every
 * merge, and the undo history, which can't step back over it. So unsaved work is offered a
 * save first; with nothing unsaved it still asks. Afterwards it forgets what was split and the
 * inventory's piece rows, as a merge load that drops the segmentation does. */
void MainWindow::discardSegmentationEdits() {
    waitForSave();
    const auto consequence = tr("Discarding removes every painted voxel and merge, and the undo history.");
    if (Annotation::singleton().unsavedChanges) {
        if (!saveChangesFirst(consequence)) {
            return;
        }
    } else {
        const auto & filename = Annotation::singleton().annotationFilename;
        QMessageBox prompt{QApplication::activeWindow()};
        prompt.setIcon(QMessageBox::Warning);
        prompt.setText(tr("Discard all segmentation edits?"));
        prompt.setInformativeText(consequence + ' ' + (filename.isEmpty() ? tr("This can't be undone.")
                                                                           : tr("The saved file, “%1”, keeps them.").arg(QFileInfo{filename}.fileName())));
        const auto * discard = prompt.addButton(tr("Discard"), QMessageBox::DestructiveRole);
        prompt.setDefaultButton(prompt.addButton(QMessageBox::Cancel));
        prompt.exec();
        if (prompt.clickedButton() != discard) {
            return;
        }
    }
    Segmentation::singleton().clear();
    skelwsForgetSplits();
    objinv::Inventory::singleton().segmentationDropped();
    Annotation::singleton().setUnsavedChanges(true);// it no longer matches its file
}

void MainWindow::loadCustomPreferences(const QString & fileName, const bool fromAnnotation) {
    saveSettings();
    QSettings globalSettings;
    QSettings settingsToLoad(fileName, QSettings::IniFormat);
    QStringList kept;
    for (auto && key : settingsToLoad.allKeys()) {
        /* An annotation can come from anyone, and the Python settings choose the folders Python
         * imports from and installs plugins into, and its working directory. So only the user's own
         * preference files set them; a shared annotation can't. */
        const auto python = key.startsWith(PYTHON_PROPERTY_WIDGET + '/', Qt::CaseInsensitive)
                || key.startsWith(PYTHON_TERMINAL_WIDGET + '/', Qt::CaseInsensitive)
                || key.startsWith(PLUGIN_SETTINGS_PREFIX, Qt::CaseInsensitive);
        if (fromAnnotation && python) {
            kept << key;
            continue;
        }
        globalSettings.setValue(key, settingsToLoad.value(key));
    }
    if (!kept.isEmpty()) {
        qWarning() << "kept your own Python settings, not the annotation’s:" << kept.join(", ");
    }
    loadSettings();
}

/* preference menu functionality */
void MainWindow::loadCustomPreferencesSlot() {
    const QString fileName = state->viewer->suspend([this]{
        return QFileDialog::getOpenFileName(this, "Open custom preferences file", QDir::homePath(), "KNOSSOS GUI preferences file (*.ini)");
    });
    if (!fileName.isNull()) {
        loadCustomPreferences(fileName);
    }
}

void MainWindow::saveCustomPreferencesSlot() {
    saveSettings();
    QSettings settings;
    QString originSettings = settings.fileName();

    const QString fileName = state->viewer->suspend([this]{
        return QFileDialog::getSaveFileName(this, "Save custom preferences file as", QDir::homePath(), "KNOSSOS GUI preferences file (*.ini)");
    });
    if(!fileName.isEmpty()) {
        QFile file;
        file.setFileName(originSettings);
        file.copy(fileName);
    }
}

void MainWindow::defaultPreferencesSlot() {
    QMessageBox question{QApplication::activeWindow()};
    question.setIcon(QMessageBox::Question);
    question.setText(tr("Do you really want to reset to the default preferences?"));
    question.setInformativeText(tr("Your current preferences will be replaced."));
    QPushButton *reset = question.addButton("Reset", QMessageBox::AcceptRole);
    question.addButton(QMessageBox::Cancel);
    question.exec();

    if (question.clickedButton() == reset) {
        setWindowState(Qt::WindowNoState);
        clearSettings();
        loadSettings();
        state->viewer->loadTreeLUT();
        state->viewer->defaultDatasetLUT();
    }
}

/* toolbar slots */

void MainWindow::coordinateEditingFinished() {
    floatCoordinate inputCoord{currentPosSpins.get() - 1.0f * state->skeletonState->displayMatlabCoordinates};
    state->viewer->userMove(inputCoord - state->viewerState->currentPosition, USERMOVE_NEUTRAL);
}

void MainWindow::saveSettings() {
    QSettings settings;
    settings.beginGroup(MAIN_WINDOW);
    settings.setValue(GEOMETRY, saveGeometry());
    settings.setValue(STATE, saveState());

    state->viewer->saveSettings();

    settings.setValue(ANNOTATION_MODE, static_cast<int>(workModeModel.at(modeCombo.currentIndex()).first));

    int i = 0;
    for (const auto & path : skeletonFileHistory) {
        settings.setValue(QString("loaded_file%1").arg(i+1), path);
        ++i;
    }

    settings.setValue(OPEN_FILE_DIALOG_DIRECTORY, openFileDirectory);
    settings.setValue(SAVE_FILE_DIALOG_DIRECTORY, saveFileDirectory);

    settings.setValue(GUI_MODE, static_cast<int>(Annotation::singleton().guiMode));

    settings.endGroup();

    widgetContainer.annotationWidget.saveSettings();
    widgetContainer.datasetBrowser.saveSettings();
    widgetContainer.datasetLoadWidget.saveSettings();
    widgetContainer.layerDialogWidget.saveSettings();
    widgetContainer.preferencesWidget.saveSettings();
#ifdef KNOSSOS_PYTHON
    widgetContainer.pythonInterpreterWidget.saveSettings();
    widgetContainer.pythonPropertyWidget.saveSettings();
#endif
    widgetContainer.snapshotWidget.saveSettings();
    ViewportLayouts::singleton().saveSettings();
    settings.setValue(SEGMENTATION_BRUSH_RADIUS, Segmentation::singleton().brush.getRadius());
    settings.setValue(SEGMENTATION_ALIGNMENT, static_cast<int>(ShapeInterpolation::singleton().alignment()));
    settings.setValue(SEGMENTATION_FILL_ENCLOSED, Segmentation::singleton().fillEnclosedHoles);
    settings.setValue(VIEWPORT_LAYOUTS + '/' + "active", activeViewportLayout);
    widgetContainer.zoomWidget.saveSettings();
}

void MainWindow::loadSettings() {
    QSettings settings;
    settings.beginGroup(MAIN_WINDOW);
    if (!restoreGeometry(settings.value(GEOMETRY).toByteArray())) {
        resize(1024, 768);// initial default size
    }
    restoreState(settings.value(STATE).toByteArray());
    cheatsheetAction->setChecked(cheatsheet.isVisibleTo(this));

    auto autosaveLocation = QFileInfo(annotationFileDefaultPath()).dir().absolutePath();
    QDir().mkpath(autosaveLocation);

    openFileDirectory = settings.value(OPEN_FILE_DIALOG_DIRECTORY, autosaveLocation).toString();

    saveFileDirectory = settings.value(SAVE_FILE_DIALOG_DIRECTORY, autosaveLocation).toString();

    auto savedMode = settings.value(ANNOTATION_MODE, static_cast<int>(AnnotationMode::Mode_Tracing)).toInt();
    // retired modes, saved by value (see AnnotationMode): the two painting ones become Paint,
    // and merging by clicking objects becomes merge tracing, which is how merging is done now
    constexpr int overPaint = (1 << 10) | AnnotationMode::Brush | AnnotationMode::ObjectSelection;
    constexpr int merge = (1 << 11) | AnnotationMode::Brush | AnnotationMode::ObjectSelection | AnnotationMode::ObjectMerge;
    constexpr int cellPainting = (1 << 15) | AnnotationMode::Mode_Paint;
    if (savedMode == overPaint || savedMode == cellPainting) {
        savedMode = AnnotationMode::Mode_Paint;
    } else if (savedMode == merge) {
        savedMode = AnnotationMode::Mode_MergeTracing;
    }
    setWorkMode(static_cast<AnnotationMode>(savedMode));

    for (int no = 10; no != 0; --no) {//reverse, because new ones are added in front
        updateRecentFile(settings.value(QString("loaded_file%1").arg(no), "").toString());
    }

    setSegmentState(static_cast<SegmentState>(settings.value(SEGMENT_STATE, static_cast<int>(SegmentState::On)).toInt()));

    Annotation::singleton().guiMode = static_cast<GUIMode>(settings.value(GUI_MODE, static_cast<int>(GUIMode::None)).toInt());

    settings.endGroup();

    widgetContainer.annotationWidget.loadSettings();
    widgetContainer.datasetBrowser.loadSettings();
    widgetContainer.datasetLoadWidget.loadSettings();
    widgetContainer.layerDialogWidget.loadSettings();
    widgetContainer.preferencesWidget.loadSettings();
    widgetContainer.morphologyWidget.loadSettings();
#ifdef KNOSSOS_PYTHON
    widgetContainer.pythonInterpreterWidget.loadSettings();
    widgetContainer.pythonPropertyWidget.loadSettings();
    refreshScriptingMenu();
#endif
    widgetContainer.snapshotWidget.loadSettings();
    widgetContainer.zoomWidget.loadSettings();

    // `knossos exit` is the headless smoke test — it starts up and quits. Don't steal
    // focus for it: it gets run repeatedly during development, and each run yanking the
    // window in front of whatever you were typing into is its own small disaster.
    const bool smokeTest = qApp->arguments().contains("exit");
    if (smokeTest) {
        setAttribute(Qt::WA_ShowWithoutActivating);
    }
    show();
    if (!smokeTest) {
        activateWindow();// prevent mainwin in background in gnome when other widgets are also visible
    }
    state->viewer->loadSettings();// size vps after show() for proper maximized space
    ViewportLayouts::singleton().loadSettings();
    // applied after show(), so the central widget already has its final size
    const auto restoredLayout = settings.value(VIEWPORT_LAYOUTS + '/' + "active").toString();
    if (!restoredLayout.isEmpty() && ViewportLayouts::singleton().find(restoredLayout) != nullptr) {
        applyViewportLayout(restoredLayout);
    }
    if (Annotation::singleton().guiMode == GUIMode::ProofReading) {
        setProofReadingUI(true);// this breaks restoring segmentation work modes
    }
    forEachVPDo([](ViewportBase & vp) { // show undocked vps after mainwindow
        if (vp.isDocked == false) {
            vp.setDock(false);
        }
    });
    widgetContainer.applyVisibility();

    if (state->viewerState->MeshPickingEnabled == false) {
        // through QImage: QPixmap(file) would keep the 512 px original in the pixmap cache
        warningDisabledFeaturesLabel.setPixmap(QPixmap::fromImage(QImage(":/resources/icons/warning_disabled_features.png").scaled(24, 24)));
        warningDisabledFeaturesLabel.setToolTip(tr("Mesh selection is disabled. \nIt requires an OpenGL version ≥ 3.0 Compatibility (not Core). \nYour version: %1").arg(reinterpret_cast<const char*>(::glGetString(GL_VERSION))));
        statusBar()->addPermanentWidget(&warningDisabledFeaturesLabel);
        if (widgetContainer.preferencesWidget.meshesTab.warnDisabledPickingCheck.isChecked()) {
            QMessageBox msgBox{QApplication::activeWindow()};
            msgBox.setCheckBox(new QCheckBox(tr("Don’t show this message again."), &msgBox));
            QObject::connect(msgBox.checkBox(), &QCheckBox::clicked, [this](const bool checked) { widgetContainer.preferencesWidget.meshesTab.warnDisabledPickingCheck.setChecked(!checked); });
            msgBox.setIcon(QMessageBox::Warning);
            msgBox.setText(warningDisabledFeaturesLabel.toolTip());
            if (!qApp->arguments().contains("exit")) {
                msgBox.exec();
            }
        }
    }
}

void MainWindow::clearSettings() {
    QSettings settings;

    skeletonFileHistory.clear();

    for(int i = 0; i < FILE_DIALOG_HISTORY_MAX_ENTRIES; i++) {
        historyEntryActions[i]->setVisible(false);
    }

    for(auto a : settings.allKeys()) {
        settings.remove(a);
    }
}

void MainWindow::updateCoordinateBar(const Coordinate & pos) {
    currentPosSpins.set(pos + state->skeletonState->displayMatlabCoordinates);
}

void MainWindow::resizeEvent(QResizeEvent *) {
    if(state->viewerState->defaultVPSizeAndPos) {
        // don't resize viewports when user positioned and resized them manually
        adjustViewports();
        return;
    }
    if (!activeViewportLayout.isEmpty()) {
        const auto * layout = ViewportLayouts::singleton().find(activeViewportLayout);
        // Re-apply so the arrangement keeps its proportions — but only while it still
        // matches, so that dragging a viewport by hand quietly drops out of the preset
        // instead of having the next window resize undo the change.
        if (layout != nullptr && !layout->stockArrangement && viewportsMatchLayout(*layout)) {
            applyViewportLayout(activeViewportLayout);
            return;
        }
        activeViewportLayout.clear();
        rebuildViewportLayoutMenu();
    }
    forEachVPDo([](ViewportBase & vp) {//ensure viewports fit the window
        vp.posAdapt();
        vp.sizeAdapt();
    });
}

void MainWindow::dropEvent(QDropEvent *event) {
    QStringList files;
    QList<QUrl> remote;
    for (auto && url : event->mimeData()->urls()) {
        if (url.scheme() == "http" || url.scheme() == "https" || url.scheme() == "gs") {
            remote.append(url);// a link dragged from a browser: download it, then open the copy
            continue;
        }
        const auto localPath = url.toLocalFile();
        if (localPath.endsWith(".conf") || localPath.endsWith(".k.toml")) {
            emit datasetDropped(url);
        } else {
            files.append(localPath);
        }
    }
    QTimer::singleShot(0, [this, files, remote](){
        openFileDispatch(files);
        for (const auto & url : remote) {
            openAnnotationUrl(url);
        }
    });
    event->accept();
}

void MainWindow::dragEnterEvent(QDragEnterEvent * event) {
    const std::vector<QString> validExtensions = {".k.zip", ".nml", ".nmx", ".ply", ".swc", ".k.conf", "knossos.conf", "ariadne.conf", ".pyknossos.conf", ".pyk.conf", ".pyk.auth.conf", ".k.toml"};
    if(event->mimeData()->hasUrls()) {
        QList<QUrl> urls = event->mimeData()->urls();
        for (auto && url : urls) {
            qDebug() << url;//in case its no working
            if (url.scheme() == "http" || url.scheme() == "https" || url.scheme() == "gs") {
                // an annotation linked on a web page, opened via openAnnotationUrl()
                for (const auto & extension : {".k.zip", ".zip", ".nml", ".nmx"}) {
                    if (url.fileName().endsWith(extension)) {
                        event->accept();
                    }
                }
            }
            if (url.isLocalFile()) {
                const auto fileName(url.toLocalFile());
                for (const auto & extension : validExtensions) {
                    if (fileName.endsWith(extension)) {
                        event->accept();
                    }
                }
            }
        }
    }
}

void MainWindow::defaultViewports() {
    state->viewerState->defaultVPSizeAndPos = true;
    adjustViewports();
}

void MainWindow::applyViewportLayout(const QString & name) {
    const auto * layout = ViewportLayouts::singleton().find(name);
    if (layout == nullptr) {
        return;
    }
    activeViewportLayout = name;
    if (layout->stockArrangement) {
        defaultViewports();
        rebuildViewportLayoutMenu();
        return;
    }
    const auto unit = layoutUnit(layout->placements, layout->canvas, centralWidget()->width(), centralWidget()->height(), DEFAULT_VP_MARGIN);
    if (unit <= 0) {
        return;
    }
    state->viewerState->defaultVPSizeAndPos = false;
    state->viewer->setDefaultVPSizeAndPos(false);
    forEachVPDo([layout, unit](ViewportBase & vp) {
        const auto placement = layout->placements.find(vp.viewportType);
        const bool shown = placement != std::end(layout->placements)
                && (vp.viewportType != VIEWPORT_ARBITRARY || state->viewerState->enableArbVP);
        if (!shown) {
            vp.setHidden(true);
            return;
        }
        if (!vp.isDocked) {
            vp.setDock(true);
        }
        const auto box = placementGeometry(placement->second, unit, DEFAULT_VP_MARGIN);
        vp.setGeometry(box.x, box.y, box.side, box.side);
        vp.show();
    });
    rebuildViewportLayoutMenu();
}

bool MainWindow::viewportsMatchLayout(const ViewportLayout & layout) {
    const auto unit = layoutUnit(layout.placements, layout.canvas, centralWidget()->width(), centralWidget()->height(), DEFAULT_VP_MARGIN);
    if (unit <= 0) {
        return false;
    }
    bool matches{true};
    forEachVPDo([&layout, unit, &matches](ViewportBase & vp) {
        const auto placement = layout.placements.find(vp.viewportType);
        const bool shouldShow = placement != std::end(layout.placements)
                && (vp.viewportType != VIEWPORT_ARBITRARY || state->viewerState->enableArbVP);
        if (!shouldShow) {
            matches = matches && vp.isHidden();
            return;
        }
        const auto expected = placementGeometry(placement->second, unit, DEFAULT_VP_MARGIN);
        constexpr int SLACK = 2;// rounding, not user intent
        matches = matches && !vp.isHidden() && vp.isDocked
                && std::abs(vp.x() - expected.x) <= SLACK && std::abs(vp.y() - expected.y) <= SLACK
                && std::abs(vp.width() - expected.side) <= SLACK;
    });
    return matches;
}

ViewportLayout MainWindow::captureViewportLayout(const QString & name) {
    ViewportLayout layout;
    layout.name = name;
    // normalise against the height, matching how layoutUnit() reads them back
    const auto unit = std::max(1, centralWidget()->height() - 2 * DEFAULT_VP_MARGIN);
    layout.canvas = captureCanvas(centralWidget()->width(), centralWidget()->height(), DEFAULT_VP_MARGIN);
    forEachVPDo([&layout, unit](ViewportBase & vp) {
        if (vp.isHidden() || !vp.isDocked) {
            return;// floating and hidden viewports are not part of an arrangement
        }
        layout.placements[vp.viewportType] = capturePlacement(vp.x(), vp.y(), vp.width(), unit, DEFAULT_VP_MARGIN);
    });
    return layout;
}

void MainWindow::saveCurrentViewportLayout() {
    auto & layouts = ViewportLayouts::singleton();
    bool ok{false};
    const auto name = QInputDialog::getText(this, tr("Save viewport layout"), tr("Name:"), QLineEdit::Normal, QString{}, &ok).trimmed();
    if (!ok || name.isEmpty()) {
        return;
    }
    const auto * existing = layouts.find(name);
    if (existing != nullptr && existing->builtin) {
        QMessageBox::warning(this, tr("Save viewport layout"), tr("“%1” is a built-in layout. Pick another name.").arg(name));
        return;
    }
    if (existing != nullptr && QMessageBox::question(this, tr("Save viewport layout"), tr("Replace the existing layout “%1”?").arg(name)) != QMessageBox::Yes) {
        return;
    }
    const auto layout = captureViewportLayout(name);
    if (layout.placements.empty()) {
        QMessageBox::warning(this, tr("Save viewport layout"), tr("No docked viewports to save."));
        return;
    }
    layouts.addOrReplaceUser(layout);
    activeViewportLayout = name;
    rebuildViewportLayoutMenu();
}

void MainWindow::rebuildViewportLayoutMenu() {
    if (viewportLayoutMenu == nullptr) {
        return;
    }
    viewportLayoutMenu->clear();
    auto & layouts = ViewportLayouts::singleton();
    const auto addEntry = [this](QMenu & menu, const ViewportLayout & layout){
        auto * action = menu.addAction(layout.name, [this, name = layout.name](){ applyViewportLayout(name); });
        action->setCheckable(true);
        action->setChecked(layout.name == activeViewportLayout);
    };
    for (const auto & layout : layouts.builtinLayouts()) {
        addEntry(*viewportLayoutMenu, layout);
    }
    if (!layouts.userLayouts().empty()) {
        viewportLayoutMenu->addSeparator();
        for (const auto & layout : layouts.userLayouts()) {
            addEntry(*viewportLayoutMenu, layout);
        }
    }
    viewportLayoutMenu->addSeparator();
    viewportLayoutMenu->addAction(tr("Save current layout…"), this, &MainWindow::saveCurrentViewportLayout);
    if (!layouts.userLayouts().empty()) {
        auto * removeMenu = viewportLayoutMenu->addMenu(tr("Delete saved layout"));
        for (const auto & layout : layouts.userLayouts()) {
            removeMenu->addAction(layout.name, [this, name = layout.name](){
                if (QMessageBox::question(this, tr("Delete viewport layout"), tr("Delete “%1”?").arg(name)) == QMessageBox::Yes) {
                    ViewportLayouts::singleton().removeUser(name);
                    if (activeViewportLayout == name) {
                        activeViewportLayout.clear();
                    }
                }
            });
        }
    }
}

void MainWindow::adjustViewports() {
    if (Annotation::singleton().guiMode == GUIMode::ProofReading || Dataset::current().boundary.z == 1) {
        if (state->viewerState->defaultVPSizeAndPos) {
            viewportXY->setDock(true);
        }
        viewportXY->show();
        viewportXZ->setHidden(true);
        viewportZY->setHidden(true);
        viewportArb->setHidden(true);
        viewport3D->setHidden(Annotation::singleton().guiMode == GUIMode::ProofReading);
    } else {
        forEachVPDo([](ViewportBase & vp) {
            if (state->viewerState->defaultVPSizeAndPos) {
                vp.setDock(true);
            }
            vp.setVisible(state->viewerState->enableArbVP || vp.viewportType != VIEWPORT_ARBITRARY);
        });
    }
    if (state->viewerState->defaultVPSizeAndPos) {
        resizeToFitViewports(centralWidget()->width(), centralWidget()->height());
        state->viewer->setDefaultVPSizeAndPos(true);
    }
}

void MainWindow::newTreeSlot() {
    if(state->skeletonState->synapseState == Synapse::State::Cleft) {
        Skeletonizer::singleton().continueSynapse(); //finish synaptic cleft
        state->viewer->window->toggleSynapseState(); //update statusbar
    }
    auto * previous = state->skeletonState->activeTree;
    auto & tree = Skeletonizer::singleton().addTree();
    /* In merge tracing the tree before stays selected along with the new one, so the
     * watershed can split the object between them straight away (Shift+W). Running it, or
     * clicking a node, selects one tree again. */
    if (Annotation::singleton().annotationMode.testFlag(AnnotationMode::Mode_MergeTracing) && previous != nullptr && previous != &tree) {
        Skeletonizer::singleton().select(QSet<treeListElement*>{previous, &tree});
    }
}

void MainWindow::pushBranchNodeSlot() {
    if(state->skeletonState->activeNode) {
        Skeletonizer::singleton().pushBranchNode(*state->skeletonState->activeNode);
    }
}

void MainWindow::updateCommentShortcut(const int index, const QString & comment) {
    commentActions[index]->setText(comment);
    commentActions[index]->setDisabled(comment.isEmpty());
}

bool MainWindow::placeComment(const int index) {
    if (Annotation::singleton().annotationMode.testFlag(AnnotationMode::NodeEditing)) {
        for (auto & node : state->skeletonState->selectedNodes) {
            CommentSetting comment = CommentSetting::comments[index];
            if (!comment.text.isEmpty()) {
                if (comment.appendComment) {
                    auto prevNodeComment = node->getComment();
                    if (!prevNodeComment.isEmpty()) {
                        prevNodeComment.append(' ');
                        comment.text.prepend(prevNodeComment);
                    }
                }
                Skeletonizer::singleton().setComment(*node, comment.text);
            }
        }
        return !state->skeletonState->selectedNodes.empty();
    } else {
        return Segmentation::singleton().placeCommentForSelectedObjects(CommentSetting::comments[index].text);
    }
}

void MainWindow::resizeToFitViewports(int width, int height) {
    width = (width - DEFAULT_VP_MARGIN);
    height = (height - DEFAULT_VP_MARGIN);
    int mindim = std::min(width, height);
    if (Annotation::singleton().guiMode == GUIMode::ProofReading || Dataset::current().boundary.z == 1) {
        viewportXY->setGeometry(DEFAULT_VP_MARGIN, DEFAULT_VP_MARGIN, mindim - DEFAULT_VP_MARGIN, mindim - DEFAULT_VP_MARGIN);
        viewport3D->move(mindim + DEFAULT_VP_MARGIN, DEFAULT_VP_MARGIN);
        viewport3D->sizeAdapt({mindim, mindim});
    } else {
        mindim /= 2;
        viewportXY->move(DEFAULT_VP_MARGIN, DEFAULT_VP_MARGIN);
        viewportXZ->move(DEFAULT_VP_MARGIN, DEFAULT_VP_MARGIN + mindim);
        viewportZY->move(DEFAULT_VP_MARGIN + mindim, DEFAULT_VP_MARGIN);
        viewportArb->move(DEFAULT_VP_MARGIN + 2 * mindim, DEFAULT_VP_MARGIN);
        viewport3D->move(DEFAULT_VP_MARGIN + mindim, DEFAULT_VP_MARGIN + mindim);

        forEachVPDo([&mindim](ViewportBase & vp) { vp.resize(mindim - DEFAULT_VP_MARGIN, mindim - DEFAULT_VP_MARGIN); });
    }
}

#ifdef KNOSSOS_PYTHON
void MainWindow::pythonPropertiesSlot() {
    widgetContainer.pythonPropertyWidget.show();
}

void MainWindow::pythonFileSlot() {
    const QString pyFilepath = state->viewer->suspend([this]{
        return QFileDialog::getOpenFileName(this, "Select python file", QDir::homePath(), "*.py");
    });
    state->scripting->runFile(pyFilepath, true);
}

void MainWindow::refreshScriptingMenu() {
    if (state->scripting == nullptr) {
        scriptingMenu->setEnabled(false);
        return;
    }
    scriptingMenu->clear();
    scriptingMenu->addAction("Properties", this, &MainWindow::pythonPropertiesSlot);
    scriptingMenu->addAction("Run File", this, &MainWindow::pythonFileSlot);
    scriptingMenu->addAction("Plugin Manager", this, &MainWindow::pythonPluginMgrSlot);
    scriptingMenu->addAction(QIcon(":/resources/icons/menubar/python.png"), "Interpreter", this, &MainWindow::pythonInterpreterSlot);

    QObject::connect(scriptingMenu->addAction("Open Plugins Directory"),
                     &QAction::triggered,
                     [](){QDesktopServices::openUrl(QUrl::fromLocalFile(state->scripting->getPluginDir()));});

    scriptingMenu->addSeparator();
    const auto & pluginNames = state->scripting->getPluginNames();
    for (auto pluginName : pluginNames) {
        if (pluginName.isEmpty()) {
            continue;
        }
        if (pluginName.endsWith(".py")) {
            QObject::connect(scriptingMenu->addAction(pluginName), &QAction::triggered, [pluginName](bool) {
                const auto & pluginPath = state->scripting->getPluginDir() + "/" + pluginName;
                if (QFileInfo{pluginPath}.exists()) {
                    state->scripting->runFile(pluginPath);
                } else {
                    QMessageBox warning(QApplication::activeWindow());
                    warning.setIcon(QMessageBox::Warning);
                    warning.setText(tr("The plugin does not exist anymore:"));
                    warning.setInformativeText(pluginPath);
                    warning.exec();
                }
            });
        } else { // legacy plugins
            auto pluginSubMenu = scriptingMenu->addMenu(pluginName);
            QObject::connect(pluginSubMenu->addAction("Open"), &QAction::triggered,
                             [pluginName](){state->scripting->openPlugin(pluginName,true);});
            QObject::connect(pluginSubMenu->addAction("Close"), &QAction::triggered,
                             [pluginName](){state->scripting->closePlugin(pluginName,false);});
            QObject::connect(pluginSubMenu->addAction("Show"), &QAction::triggered,
                             [pluginName](){state->scripting->showPlugin(pluginName,true);});
            QObject::connect(pluginSubMenu->addAction("Hide"), &QAction::triggered,
                             [pluginName](){state->scripting->hidePlugin(pluginName,false);});
            QObject::connect(pluginSubMenu->addAction("Reload"), &QAction::triggered,
                             [pluginName](){state->scripting->reloadPlugin(pluginName,false);});
            QObject::connect(pluginSubMenu->addAction("Instantiate"), &QAction::triggered,
                             [pluginName](){state->scripting->instantiatePlugin(pluginName,false);});
            QObject::connect(pluginSubMenu->addAction("Remove instance"), &QAction::triggered,
                             [pluginName](){state->scripting->removePluginInstance(pluginName,false);});
            QObject::connect(pluginSubMenu->addAction("Import"), &QAction::triggered,
                             [pluginName](){state->scripting->importPlugin(pluginName,false);});
            QObject::connect(pluginSubMenu->addAction("Remove import"), &QAction::triggered,
                             [pluginName](){state->scripting->removePluginImport(pluginName,false);});
        }
    }
}

void MainWindow::pythonInterpreterSlot() {
    widgetContainer.pythonInterpreterWidget.show();
    widgetContainer.pythonInterpreterWidget.activateWindow();
}

void MainWindow::pythonPluginMgrSlot() {
    auto showError = [](const QString &errorStr) {
        QMessageBox errorBox{QApplication::activeWindow()};
        errorBox.setIcon(QMessageBox::Warning);
        errorBox.setText(tr("Python Plugin Manager: Error"));
        errorBox.setInformativeText(errorStr);
        errorBox.exec();
        return;
    };
    auto pluginDir = state->scripting->getPluginDir();
    auto pluginMgrFn = PLUGIN_MGR_NAME + ".py";
    auto pluginMgrPath = QString("%1/%2").arg(pluginDir).arg(pluginMgrFn);
    auto existed = QFile(pluginMgrPath).exists();
    if (!existed && !QFile::copy(QString(":/resources/plugins/%1").arg(pluginMgrFn), pluginMgrPath)) {
        return showError(tr("Cannot temporarily place default Plugin Manager in plugin directory:\n%1").arg(pluginMgrPath));
    }
    state->scripting->importPlugin(PLUGIN_MGR_NAME, false);
    if (!existed) {
        QFile pluginMgrFile(pluginMgrPath);
        if (!pluginMgrFile.setPermissions(QFile::WriteOther)) {
            return showError(tr("Cannot set write permissions for temporarily placed Plugin Manager in plugin directory:\n%1").arg(pluginMgrPath));
        }
        if (!pluginMgrFile.remove()) {
            return showError(tr("Cannot remove temporarily placed Plugin Manager from plugin directory:\n%1").arg(pluginMgrPath));
        }
    }
    state->scripting->openPlugin(PLUGIN_MGR_NAME, false);
}
#endif

void MainWindow::updateCompressionRatioDisplay() {
    compressionToggleAction->setText(tr("Toggle dataset compression: %1 ").arg(Dataset::current().compressionString()));
}

void MainWindow::updateShapeInterpolationLabel() {
    const bool show = Annotation::singleton().annotationMode.testFlag(AnnotationMode::Mode_ShapeInterpolation);
    shapeInterpolationLabel.setVisible(show);
    if (!show) {
        return;
    }
    const auto summary = ShapeInterpolation::singleton().summary();
    const auto warning = !shapeInterpolationWarning.isEmpty();
    const auto & text = warning ? shapeInterpolationWarning : summary;
    shapeInterpolationLabel.setStyleSheet(warning
        ? QStringLiteral("QLabel { color: palette(bright-text); background: #b03030; padding: 0 4px; }")
        : QString{});
    // the label is width-capped so it can share the permanent zone; elide rather than
    // letting Qt clip mid-word, and keep the whole thing on the tooltip
    const auto available = shapeInterpolationLabel.maximumWidth() - 12;
    shapeInterpolationLabel.setText(shapeInterpolationLabel.fontMetrics().elidedText(text, Qt::ElideRight, available));
    shapeInterpolationLabel.setToolTip(warning ? text + "\n" + summary : QString{});
}

/* Interpolation warnings go into the chain label rather than through showMessage(), which
 * would be hidden behind the very readout it is trying to talk about. */
void MainWindow::warnShapeInterpolation(const QString & message) {
    shapeInterpolationWarning = message;
    updateShapeInterpolationLabel();
    shapeInterpolationWarningTimer.start(6000);
}

/* Leaving the mode throws the chain away, and both routes out of it — the work-mode combo
 * and the S shortcut — are easy to hit by accident. Confirm only when there is something
 * to lose; the painted voxels survive regardless, it is the chain that does not.
 *
 * A single adopted slice is nothing to lose. There is no interpolation with one slice, and
 * a slice that has only ever been clicked into the chain is one click away from being
 * clicked back in — so asking about it is a prompt whose only honest answer is "yes". Once
 * anything has been painted, filled, baked or deleted, the chain has state that a click
 * will not reproduce, and the prompt earns its place. */
bool MainWindow::confirmLeavingShapeInterpolation() {
    auto & si = ShapeInterpolation::singleton();
    if (!Annotation::singleton().annotationMode.testFlag(AnnotationMode::Mode_ShapeInterpolation) || si.sliceCount() == 0) {
        return true;
    }
    if (si.sliceCount() == 1 && !si.edited()) {
        return true;
    }
    QMessageBox prompt{this};
    prompt.setIcon(QMessageBox::Question);
    prompt.setText(tr("Leave shape interpolation?"));
    prompt.setInformativeText(tr("The chain has %n key slice(s) and will be discarded. The painted voxels are kept — only the chain and its interpolations go. Accept it first (Enter) if you want the interpolated volume written.", "", static_cast<int>(si.sliceCount())));
    auto * confirm = prompt.addButton(tr("Discard chain"), QMessageBox::AcceptRole);
    prompt.addButton(tr("Stay"), QMessageBox::RejectRole);
    state->viewer->suspend([&prompt]{ return prompt.exec(); });
    return prompt.clickedButton() == confirm;
}

void MainWindow::rebuildPaintTargetMenu() {
    using Target = Segmentation::PaintTarget;
    struct Named { Target target; QString label; QString hint; QString icon; };
    // the icon differs per mode, so which one is active is still visible on an icon-only
    // button: the brush covering the label, stopping at it, or stopping a voxel short
    const std::array<Named, 3> options{{
        {Target::Anything, tr("overwrite"), tr("Replace whatever is under the brush."),
         QStringLiteral(":/resources/icons/painttarget-overwrite.png")},
        {Target::OnlyBackground, tr("no overwrite"), tr("Paint only into unlabelled voxels; other objects are left intact."),
         QStringLiteral(":/resources/icons/painttarget-nooverwrite.png")},
        {Target::BackgroundWithGap, tr("no overwrite + 1 voxel boundary"),
         tr("As above, and refuse any voxel touching another label — including diagonally. "
            "Every object keeps a one-voxel background boundary."),
         QStringLiteral(":/resources/icons/painttarget-gap.png")},
    }};

    paintTargetMenu->clear();
    const auto current = Segmentation::singleton().paintTarget;
    for (const auto & option : options) {
        auto * action = paintTargetMenu->addAction(QIcon(option.icon), option.label, [this, target = option.target](){
            Segmentation::singleton().paintTarget = target;
            rebuildPaintTargetMenu();
        });
        action->setCheckable(true);
        action->setChecked(option.target == current);
        action->setToolTip(option.hint);
        if (option.target == current) {
            paintTargetButton->setIcon(QIcon(option.icon));
            paintTargetButton->setToolTip(tr("<b>What the brush may write over: %1.</b><br/>%2<br/>Erasing is unaffected.")
                                              .arg(option.label).arg(option.hint));
        }
    }
}

/* Opens the folder the current annotation lives in, or the default one autosave writes to
 * when nothing has been saved yet — which is buried under the platform's data location and
 * is not somewhere anyone would find by hand. Creates it if autosave has not run yet, so
 * the entry does nothing surprising on a fresh install. */
void MainWindow::showAnnotationsFolder() {
    const auto & filename = Annotation::singleton().annotationFilename;
    const auto folder = filename.isEmpty() ? QFileInfo(annotationFileDefaultPath()).absolutePath()
                                           : QFileInfo(filename).absolutePath();
    QDir{}.mkpath(folder);
    if (!QDesktopServices::openUrl(QUrl::fromLocalFile(folder))) {
        QMessageBox::warning(this, tr("Go To Annotations Folder"), tr("Could not open %1.").arg(folder));
    }
}

void MainWindow::refreshMagLockAction() {
    const auto & lock = Annotation::singleton().magLock;
    magLockAction->setChecked(lock.has_value());
    magLockAction->setText(lock ? tr("Painting Locked to Magnification %1").arg(magFromIndex(*lock))
                                : tr("Lock Painting to Magnification"));
    magLockAction->setToolTip(tr("Refuse brush strokes and fills at any other magnification. "
                                 "Stored with the annotation, so it survives a reload."));
}
