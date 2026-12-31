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

#include "annotation/annotation.h"
#include "cheatsheet.h"
#include "viewports/viewportarb.h"
#include "viewports/viewportbase.h"
#include "viewports/viewportortho.h"
#include "viewports/viewport3d.h"
#include "widgetcontainer.h"
#include "widgets/coordinatespins.h"
#include "widgets/subobjectidedit.h"
#include "widgets/viewportlayouts.h"

#include <QLockFile>
#include <QElapsedTimer>
#include <QTimer>
#include <QComboBox>
#include <QFuture>
#include <QThreadPool>
#include <QDropEvent>
#include <QList>
#include <QMenu>
#include <QMainWindow>
#include <QParallelAnimationGroup>
#include <QProgressBar>
#include <QToolBar>

#include <array>
#include <cstdint>
#include <memory>
#include <optional>

enum class SynapseState {
    Off, SynapticCleft, PostSynapse
};

enum class SegmentState {
    On, Off, Off_Once
};

class WorkModeModel : public QAbstractListModel {
    Q_OBJECT
    std::vector<std::pair<AnnotationMode, QString>> workModes;
public:
    virtual int rowCount(const QModelIndex &) const override {
        return workModes.size();
    }
    virtual QVariant data(const QModelIndex & index, int role) const override {
        if (role == Qt::DisplayRole) {
            return workModes[index.row()].second;
        }
        return QVariant();
    }
    void recreate(const std::map<AnnotationMode, QString> & modes) {
        beginResetModel();
        workModes.clear();
        for (const auto & mode : modes) {
            workModes.emplace_back(mode);
        }
        std::sort(std::begin(workModes), std::end(workModes), [](const std::pair<AnnotationMode, QString> elemA, const std::pair<AnnotationMode, QString> elemB) {
            return elemA.second < elemB.second;
        });
        for (uint i = 1; i <= modes.size(); ++i) {
            workModes[i - 1].second = tr("%1. ").arg(i) + workModes[i -1].second;
        }
        endResetModel();
    }

    std::pair<AnnotationMode, QString> at(const int index) const {
        return workModes[index];
    }

    int indexOf(const AnnotationMode & mode) const {
        for (uint i = 0; i < workModes.size(); ++i) {
            if (workModes[i].first == mode) {
                return i;
            }
        }
        return -1;
    }
};

struct LoadingCursor {
    LoadingCursor();
    LoadingCursor(LoadingCursor&) = delete;
    ~LoadingCursor();
};

class MainWindow : public QMainWindow {
    const bool evilHack;
    Q_OBJECT
    friend class SkeletonProxy;

    QToolBar basicToolbar{"Basic Functionality"};
    QToolBar defaultToolbar{"Tools"};

    std::map<AnnotationMode, QString> workModes{ {AnnotationMode::Mode_MergeTracing, tr("Merge Tracing")},
                                                 {AnnotationMode::Mode_Tracing, tr("Tracing")},
                                                 {AnnotationMode::Mode_TracingAdvanced, tr("Tracing Advanced")},
                                                 {AnnotationMode::Mode_Paint, tr("Segmentation Paint")},
                                                 {AnnotationMode::Mode_ShapeInterpolation, tr("Segmentation Shape Interpolation")},
                                                 {AnnotationMode::Mode_Selection, tr("Review")},
                                               };
    SubobjectIdEdit subobjectIdEdit;
    QAction *subobjectIdAction{};// so the toolbar entry can be hidden outside segmentation modes
    QLabel subobjectIdLabel{tr(" id: ")};
    QAction *subobjectIdLabelAction{};
    class QToolButton *paintTargetButton{};
    QAction *paintTargetAction{};
    QAction *paintBackgroundAction{};// checkable: paint/fill with id 0, i.e. erase
    QAction *fillEdgeGuardAction{};// checkable: keep fills out of the dataset's outer voxel shell
    QAction *fillEnclosedAction{};// checkable: fill what a stroke shut in, on mouse up
    QAction *copySliceAction{}, *pasteSliceAction{};// duplicate one key slice's outline onto another
    class QMenu *paintTargetMenu{};
    void rebuildPaintTargetMenu();
    class QToolButton *viewportLayoutButton{};
    class QMenu *viewportLayoutMenu{};
    QString activeViewportLayout;
    WorkModeModel workModeModel;
    QComboBox modeCombo;
    QAction *cheatsheetAction;
    QAction *clearMergelistAction;
    QAction *clearSkeletonAction;
    QAction *compressionToggleAction;
    QAction *createSynapse;
    static constexpr int FILE_DIALOG_HISTORY_MAX_ENTRIES = 10;
    std::array<QAction*, FILE_DIALOG_HISTORY_MAX_ENTRIES> historyEntryActions;
    QAction *generateLUTAction;// Shuffle Colors
    QAction *resetColorsAction{};
    QAction *jumpToCycle;
    QAction *newTreeAction;
    QAction *popBranchAction;
    QAction *pushBranchAction;
    QAction *swapSynapticNodes;
    QAction *toggleSegmentsAction;

    QAction *newObjectAction;
    QAction *decreaseOpacityAction;
    QAction *increaseOpacityAction;
    QAction *enlargeBrushAction;
    QAction *shrinkBrushAction;
    // convenience mode switch actions for proof reading mode
    QAction *modeSwitchSeparator{nullptr};
    QAction *setMergeModeAction{nullptr};
    QAction *setPaintModeAction{nullptr};
    // flood fill
    QAction *fill2dAction{};
    QAction *fill3dAction{};
    QAction *eraseInventoryObjectAction{};
    QAction *dilateObjectAction{};
    QAction *erodeObjectAction{};
    QAction *fillMayLoadAction{};
    // shape interpolation
    QAction *shapeInterpolationAcceptAction{};
    QAction *shapeInterpolationPreviewAction{};
    QAction *shapeInterpolationAlignAction{};
    QAction *shapeInterpolationDiscardAction{};
    QAction *shapeInterpolationToggleModeAction{};
    QAction *jumpToActiveNodeAction{};// held so its `S` shortcut can yield in paint modes
    QAction *nextNodeInTableAction{};// held so its `N` shortcut can yield in paint modes
    QAction *showSkeletonsAction{};// checkable, kept in step with Preferences ▸ Trees and the Skeletons tab
    /* Held only so their auto-repeat can be turned off. Unlike nextNodeInTableAction these
     * two stay enabled in every work mode on purpose — see the comment at their binding. */
    QAction *nextInventoryObjectAction{}, *prevInventoryObjectAction{};
    /* Z / Shift+Z: the tree table's next / previous tree, or the Inventory's object while the
     * Annotation window shows that tab. Held to retitle them and set their auto-repeat. */
    QAction *nextInTableAction{}, *prevInTableAction{};
    void jumpInTable(bool forward);
    void refreshTableJumpActions();
    QAction *magLockAction{};
    void refreshMagLockAction();
    QAction *undoAction{};
    QAction *redoAction{};

    virtual void resizeEvent(QResizeEvent *event) override;
    virtual void dragEnterEvent(QDragEnterEvent *event) override;
    virtual void dropEvent(QDropEvent *event) override;
    void resizeToFitViewports(int width, int height);

    CoordinateSpins currentPosSpins;
    QMenu fileMenu{"&File"};
    QMenu actionMenu{"&Action"};
    QMenu categoriesMenu{"Cla&ss Shortcuts"};
#ifdef KNOSSOS_PYTHON
    QMenu *scriptingMenu{nullptr};
#endif
    QString openFileDirectory;
    QString saveFileDirectory;
    QList<QString> skeletonFileHistory;

    std::vector<QAction*> commentActions;
    std::vector<QAction*> categoryActions;

    QProgressBar networkProgressBar;
    QPushButton networkProgressAbortButton{"Abort"};

    int loaderLastProgress;
    QLabel *loaderProgress;
    // blocks whose download failed: counted, shown, and asked for again after a growing pause
    int blockFailures{0};// since the last time they were asked for again
    QElapsedTimer lastBlockFailure;
    QTimer blockRetryTimer;
    void noteBlockFailure(const QString & why);
    void resetBlockFailures();

    // segmentation job mode
    QToolBar segJobModeToolbar{"Job Navigation"};
    QLabel todosLeftLabel{"<font color='green'>  0 more left</font>"};
    void updateTodosLeft();

    // status bar
    QLabel annotationTimeLabel;
    QLabel cursorPositionLabel;
    QLabel cubePositionLabel;
    QLabel hoverLabel;
    QLabel GUIModeLabel{""};
    QLabel shapeInterpolationLabel;// persistent chain state: plane, key slices, span
    /* How far the object inventory sweep has got. Permanent, for the same reason the label
     * above is: the sweep runs for minutes while transient messages come and go, and a
     * non-permanent widget would blink out for the length of every one of them. */
    QProgressBar inventoryScanProgressBar;
    QLabel inventoryScanLabel;
    void updateInventoryScanProgress(quint64 done, quint64 total, quint64 objects);
    QString shapeInterpolationWarning;// shown in that label, in place of the summary
    QTimer shapeInterpolationWarningTimer;
    QLabel nodeLockingLabel;
    QLabel segmentStateLabel;
    QLabel synapseStateLabel;
    QLabel unsavedChangesLabel;
    QLabel warningDisabledFeaturesLabel;

    /* The save being written on saveThread, if any.
     *
     * A save copies the annotation on the main thread, then deflates and writes the copy on
     * saveThread, so editing goes on meanwhile. It is finished — the file name taken, the
     * annotation marked saved unless it changed since the copy, an error shown — when the
     * write is done, or sooner by waitForSave(). */
    struct BackgroundSave {
        QString filename;
        std::uint64_t changeCount;// Annotation::changeCount when the copy was taken
        QFuture<QString> written;// the error, empty if none
        std::uint64_t serial;// tells this save from a later one: QFuture has no ==
    };
    std::optional<BackgroundSave> backgroundSave;
    QThreadPool saveThread;// one thread, so saves are written in the order they were made
    // the file name a save goes to, and the extra files it carries; waits for any save first
    QString prepareSave(QString filename, const bool allocIncrement);
    // the inventory marks, color keys and viewport layouts a save carries in extraFiles
    void updateExtraFiles();
    void finishSave(const QString & filename);
    void reportSaveError(const QString & filename, const QString & error);
    /* After a failed merge cleared the annotation: opens the copy of it taken before the
     * merge, under the name it had and as saved or unsaved as it was, then deletes the copy.
     * False, and the copy kept, if it did not open. */
    bool reopenMergeRecovery(const QString & path, const QString & filename, const bool unsaved);

    QTimer activityTimer;
    QParallelAnimationGroup activityAnimation;
    QLabel activityLabel;

    // for creating action, menus and the toolbar
    void createMenus();
    void createToolbars();
    void resetWorkModes();
    void chooseWorkMode(int index);

    bool placeComment(const int index);
    void toggleSegments();

    Cheatsheet cheatsheet;

    /* KNOSSOS holds session.lock while it runs and lets go when it quits. Finding the file left
     * behind by a process that is gone means the last session crashed, was force quit or lost
     * power. A second KNOSSOS running alongside finds the lock held, and records nothing. */
    std::optional<QLockFile> sessionLock;
    bool crashed{false};// the session before this one did not quit
    QString crashedSessionAnnotation;// what it last saved or opened, if anything
    void claimSession();
    // remembers what this session last saved or opened, for the next start if this one crashes
    void recordSessionAnnotation(const QString & path);
public:
    static constexpr auto docUrl = "https://knossos.app/documentation/KNOSSOS_full_doc.html";

    std::unique_ptr<ViewportOrtho> viewportXY;
    std::unique_ptr<ViewportOrtho> viewportXZ;
    std::unique_ptr<ViewportOrtho> viewportZY;
    std::unique_ptr<ViewportArb> viewportArb;
    std::unique_ptr<Viewport3D> viewport3D;

    // contains all widgets
    WidgetContainer widgetContainer;


    void createViewports();
    // for save, load and clear settings
    void saveSettings();
    void loadSettings();
    void clearSettings();

    explicit MainWindow(QWidget *parent = nullptr);
    template<typename Function> void forEachVPDo(Function func) {
        for (auto * vp : { static_cast<ViewportBase *>(viewportXY.get()), static_cast<ViewportBase *>(viewportXZ.get()), static_cast<ViewportBase *>(viewportZY.get()), static_cast<ViewportBase *>(viewportArb.get()), static_cast<ViewportBase *>(viewport3D.get()) }) {
            func(*vp);
        }
    }
    template<typename Function> void forEachOrthoVPDo(Function func) {
        for (auto * vp : { viewportXY.get(), viewportXZ.get(), viewportZY.get(), static_cast<ViewportOrtho *>(viewportArb.get()) }) {
            func(*vp);
        }
    }
    void resetTextureProperties();
    ViewportBase *viewport(const ViewportType vpType);
    ViewportOrtho *viewportOrtho(const ViewportType vpType);
    virtual void closeEvent(QCloseEvent *event) override;
    void updateTitlebar();

    SegmentState segmentState{SegmentState::On};
    void setSegmentState(const SegmentState newState);
    SynapseState synapseState{SynapseState::Off};
    void setSynapseState(const SynapseState newState);
    void toggleSynapseState();

    void loadCustomPreferences(const QString & fileName, bool fromAnnotation = false);// from an annotation: not the Python settings

signals:
    void aboutToSave();
    void datasetDropped(const QUrl &);
    void overlayOpacityChanged();
public slots:
#ifdef KNOSSOS_PYTHON
    void refreshScriptingMenu();
#endif
    void setProofReadingUI(const bool on);
    void setJobModeUI(bool enabled);
    void updateLoaderProgress(int refCount);
    void updateCursorLabel(const Coordinate & position, const ViewportType vpType);
    // for the recent file menu
    bool openFileDispatch(QStringList fileNames, const bool mergeAll = false, const bool silent = false);
    void updateRecentFile(const QString &fileName);

    /* skeleton menu */
    bool newAnnotationSlot();
    /* Before the open annotation is replaced or cleared: if it has changes not saved yet,
     * offers to save them first. `consequence` says what is about to happen to it. False when
     * the user cancelled, or chose Save and the annotation still is not saved (Save As
     * cancelled, or the save failed), so the caller must leave the annotation alone. */
    bool saveChangesFirst(const QString & consequence);
    /* At startup, after a session that did not quit: offers to open the annotation it last
     * saved or opened, an autosave usually. Asks once; later calls do nothing. */
    void offerCrashRecovery();
    void openSlot();
    void openUrlSlot();
    bool openAnnotationUrl(QUrl url);
    void saveSlot();
    void saveAsSlotWrap();
    void saveAsSlot(const bool onlySelectedTrees = false, const bool saveTime = true, const bool saveDatasetPath = true);
    // returns once the file is written; a silent save throws on failure, others show it
    void save(QString filename = Annotation::singleton().annotationFilename, const bool silent = false, const bool allocIncrement = true, const bool onlySelectedTrees = false, const bool saveTime = true, const bool saveDatasetPath = true);
    // returns once the annotation is copied, and writes it on another thread; see BackgroundSave
    void saveInBackground(QString filename, const bool allocIncrement = true, const bool onlySelectedTrees = false, const bool saveTime = true, const bool saveDatasetPath = true);
    // returns once no save is being written, the last one finished
    void waitForSave();
    void exportToNml();
    void updateCommentShortcut(const int index, const QString & comment);

    /* edit skeleton menu*/
    void setWorkMode(AnnotationMode workMode);
    void updateShapeInterpolationLabel();
    void showAnnotationsFolder();
    void warnShapeInterpolation(const QString & message);
    // false when the user declined to discard a running chain
    bool confirmLeavingShapeInterpolation();
    // Offers to write a running interpolation before the annotation goes to disk.
    // Returns false if the user cancelled the save entirely.
    bool settleShapeInterpolationBeforeSaving();
    void clearSkeletonSlot();
    void discardSegmentationEdits();

    /* preferences menu */
    void loadCustomPreferencesSlot();
    void saveCustomPreferencesSlot();
    void defaultPreferencesSlot();

    /* toolbar slots */
    void coordinateEditingFinished();
    void updateCoordinateBar(const Coordinate & pos);
    // viewports
    void defaultViewports();
    void applyViewportLayout(const QString & name);
    ViewportLayout captureViewportLayout(const QString & name);
    bool viewportsMatchLayout(const ViewportLayout & layout);
    void rebuildViewportLayoutMenu();
    void saveCurrentViewportLayout();
    void adjustViewports();

    // from the event handler
    void newTreeSlot();
    void pushBranchNodeSlot();
#ifdef KNOSSOS_PYTHON
    void pythonPropertiesSlot();
    void pythonFileSlot();
    void pythonInterpreterSlot();
    void pythonPluginMgrSlot();
#endif
    // dataset load widget
    void updateCompressionRatioDisplay();
};

inline auto createGlobalAction = [](auto parent, auto key, auto todo){
    auto & action = *new QAction(parent);
    action.setShortcut(key);
    action.setShortcutContext(Qt::ApplicationShortcut);
    QObject::connect(&action, &QAction::triggered, todo);
    parent->addAction(&action);
};
