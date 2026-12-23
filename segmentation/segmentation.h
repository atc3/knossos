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
#include "hash_list.h"
#include "segmentationsplit.h"

#include <QByteArray>
#include <QColor>
#include <QDebug>
#include <QSet>
#include <QString>
#include <QObject>

#include <array>
#include <atomic>
#include <boost/optional.hpp>
#include <functional>
#include <limits>
#include <random>
#include <tuple>
#include <optional>
#include <unordered_set>
#include <unordered_map>
#include <vector>

enum SegmentationColor {
    Class,
    SubObject,
    Object
};

// what colour a piece split off an object shows
enum class SplitOffColor {
    Distinct,// its own, or a different one if its own would match what it left, so you see what went
    Own,// its own regardless: a whole merge-traced tree is being undone, so it looks as before the trace
    Kept,// that of the object it left, so nothing changes on screen: a node deleted in merge tracing
};

class Segmentation : public QObject {
Q_OBJECT
    friend void connectedComponent(const Coordinate & seed);
    friend void generateMeshesForSubobjectsOfSelectedObjects();
    friend void verticalSplittingPlane(const Coordinate & seed);
    friend auto & objectFromId(const quint64 objId);
    friend void selectMeshesForObjects();
    friend class SegmentationObjectModel;
    friend class TouchedObjectModel;
    friend class CategoryDelegate;
    friend class CategoryModel;
    friend class SegmentationView;
    friend class SegmentationProxy;
    friend class UndoStack;// snapshots and restores the object graph wholesale

    class Object;
    class SubObject {
        friend void connectedComponent(const Coordinate & seed);
        friend void verticalSplittingPlane(const Coordinate & seed);
        friend class SegmentationObjectModel;
        friend class Segmentation;
        friend class UndoStack;// saves and restores the id watermark
        static inline uint64_t highestId{0};
        std::vector<uint64_t> objects;
        std::size_t selectedObjectsCount = 0;
    public:
        const auto & oidxs() const {
            return objects;
        }
        const uint64_t id;
        explicit SubObject(const uint64_t & id) : id(id) {
            highestId = std::max(id, highestId);
            objects.reserve(10);//improves merging performance by a factor of 3
        }
        SubObject(SubObject &&) = delete;
        SubObject(const SubObject &) = delete;
    };

    template<typename T, typename U>
    friend bool operator<(const std::reference_wrapper<T> & lhs, const std::reference_wrapper<U> & rhs) {
        return lhs.get().id < rhs.get().id;
    }
    template<typename T, typename U>
    friend bool operator==(const std::reference_wrapper<T> & lhs, const std::reference_wrapper<U> & rhs) {
        return lhs.get().id == rhs.get().id;
    }

    class Object {
        friend void connectedComponent(const Coordinate & seed);
        friend void verticalSplittingPlane(const Coordinate & seed);
        friend class SegmentationObjectModel;
        friend class TouchedObjectModel;
        friend class SegmentationView;
        friend class SegmentationProxy;
        friend class Segmentation;
        friend class UndoStack;// saves and restores the id watermarks

        static inline std::uint64_t highestId{0};
        static inline std::uint64_t highestIndex{std::numeric_limits<std::uint64_t>::max()};
    public:
        //see http://coliru.stacked-crooked.com/a/aba85777991b4425
        std::vector<std::reference_wrapper<SubObject>> subobjects;
        uint64_t id;
        uint64_t index = ++highestIndex;
        bool todo;
        bool immutable;
        Coordinate location;
        QString category;
        boost::optional<std::tuple<uint8_t, uint8_t, uint8_t>> color;
        QString comment;
        bool selected = false;
        /* The fragment this object is coloured by, kept through merges by the merge origin;
         * see objectcolor.h. Read it through colorKey(), which copes with the fragment
         * having since been split off. */
        std::optional<std::uint64_t> colorSource;
        // keep colorSource even though that fragment has left this object (see objectcolor.h)
        bool colorDetached{false};
        std::uint64_t colorKey() const;
        bool hasSubobject(std::uint64_t subobjectId) const;

        explicit Object(std::vector<std::reference_wrapper<SubObject>> initialVolumes, const Coordinate & location, const uint64_t id = ++highestId, const bool & todo = false, const bool & immutable = false);
        explicit Object(Object & first, Object & second);
        bool operator==(const Object & other) const;
        void addExistingSubObject(SubObject & sub);
        Object & merge(Object & other, bool adjustSelection = false);
    };

    std::unordered_map<uint64_t, SubObject> subobjects;
    std::vector<Object> objects;
    std::unordered_map<uint64_t, uint64_t> objectIdToIndex;
    hash_list<uint64_t> selectedObjectIndices;
    const QSet<QString> prefixed_categories = {"", "cell", "cytoplasm", "ecs", "mito", "myelin", "neuron", "nucleus", "synapse"};
    QSet<QString> categories = prefixed_categories;
    uint64_t backgroundId = 0;
    /* Whether the brush and the fills write the background id — i.e. erase — with nothing
     * held down, which is how "background" is selected as the thing being painted.
     *
     * Distinct from brush.inverse, KNOSSOS's Shift-to-erase, because that flag lives
     * exactly as long as Shift is down (it is cleared on key release and on focus loss)
     * and so cannot express a standing choice. Mutually exclusive with an object
     * selection: arming it clears the selection, and selecting an object clears it. */
    bool paintsBackground{false};
    /* The subobject the user actually pointed at, when that is not the one heading the
     * selected object.
     *
     * Selecting a member of a merged group has to select the *group*, or the voxels draw in
     * a different colour than their merge partners. But painting then has to extend the id
     * that was clicked, not whichever subobject happens to come first in the group: a
     * merged object is several ids that render alike, and collapsing them on the first
     * stroke would quietly rewrite the voxels the user pointed at as something else.
     * Empty when the selection's own first subobject is the right answer. */
    std::optional<std::uint64_t> pickedSubobject;
    // highest subobject id known to exist in the data, including parts never loaded
    std::uint64_t maxId = 0;
    /* Bumped whenever the object graph changes. Undo uses it to skip serialising the
     * mergelist for operations that only moved voxels — which is most of them, and the
     * mergelist is megabytes of text on a large annotation. */
    std::uint64_t graphRevision = 0;
    /* Bumped only by a merge or an unmerge — narrower than graphRevision, which also moves
     * when a click merely creates an object for a fragment it selected. Undo uses it to
     * decide whether an operation that changed no voxels is still worth a step: a merge is,
     * selecting something is not. */
    std::uint64_t mergeRevision = 0;
    uint64_t hovered_subobject_id = 0;
    // Selection via subobjects touches all objects containing the subobject.
    uint64_t touched_subobject_id = 0;
    // For segmentation job mode
    uint64_t lastTodoObject_id = 0;
    bool lockNewObjects{false};
    QString defaultMergeClass;
    // This array holds the table for overlay coloring.
    // The colors should be "maximally different".
    std::vector<std::tuple<uint8_t, uint8_t, uint8_t>> overlayColorMap;
    std::uint64_t paletteSeed{0};

    Object & createObjectFromSubobjectId(const uint64_t initialSubobjectId, const Coordinate & location, uint64_t objectId = ++Object::highestId, const bool todo = false, const bool immutable = false);
    template<typename... Args>
    Object & createObject(Args && ... args);
    void removeObject(Object &);
    void changeCategory(Object & obj, const QString & category);
    void changeColor(Object & obj, const std::tuple<uint8_t, uint8_t, uint8_t> & color);
    void changeComment(Object & obj, const QString & comment);
    void newSubObject(Object & obj, uint64_t subObjID);

    void unmergeObject(Object & object, Object & other, const Coordinate & position, SplitOffColor splitOffColor = SplitOffColor::Distinct);

    Object & objectFromSubobject(Segmentation::SubObject & subobject, const Coordinate & position);
public:
    class Job {
    public:
        bool active = false;
        int id;
        QString campaign;
        QString worker;
        QString path;
        QString submitPath;
    };
    Job job;
    void jobLoad(QIODevice & file);
    void jobSave(QIODevice & file) const;
    void startJobMode();
    void selectNextTodoObject();
    void selectPrevTodoObject();
    void markSelectedObjectForSplitting(const Coordinate & pos);

    bool renderOnlySelectedObjs{false};
    uint8_t alpha;
    brush_subject brush;
    /* What a brush stroke is allowed to write over.
     *
     * Anything is the historical behaviour and stays the default. OnlyExisting is what
     * Mode_OverPaint hardcodes. OnlyBackground is the new one: paint into unlabelled
     * voxels but leave other objects intact. */
    enum class PaintTarget {
        Anything,           // historical behaviour: replace whatever is under the brush
        OnlyBackground,     // leave other objects alone
        BackgroundWithGap,  // …and keep a one-voxel background gap around them
        OnlyExisting,       // what Mode_OverPaint hardcodes
    };
    PaintTarget paintTarget{PaintTarget::Anything};

    bool createPaintObject{true};
    // Off by default: letting a fill pull the loader along moves the view, evicts what
    // the user was looking at, and on a connected region can walk a very long way.
    // 2D fills only — a 3D fill is always confined to the resident blocks.
    bool floodFillMayLoadCubes{false};
    /* Whether a fill is kept out of the dataset's outermost voxel shell.
     *
     * EM volumes routinely carry a one-voxel rind of background at the boundary, left by
     * however the volume was cropped. Because it wraps the whole dataset it connects every
     * unlabelled region to every other one, so a fill that reaches it escapes the object
     * entirely and runs until the safety cap stops it. Nothing worth labelling lives in
     * that shell, so it can be excluded. Off by default: a cropped volume can have real
     * objects running into its boundary, and those should fill out to the edge. */
    bool floodFillAvoidsDatasetEdge{false};
    /* Whether finishing a brush stroke fills anything the plane now encloses.
     *
     * Off by default: it changes what a stroke does, and a stroke that accidentally closes
     * a loop around something you meant to keep separate would fill it. Stored with the
     * annotation, since whether it suits the work depends on what is being traced.
     * See fillEnclosedHoles() in segmentation/floodfill.h. */
    bool fillEnclosedHoles{false};
    // for mode in which edges are online highlighted for objects when selected and being hovered over by mouse
    bool hoverVersion{false};
    uint64_t mouseFocusedObjectId{0};
    bool highlightBorder{true}; //highlight borders in segmentation viewport
    SegmentationColor segmentationColor{SegmentationColor::Class};

    bool enabled{false};
    std::size_t layerId;

    static Segmentation & singleton();

    Segmentation();
    //rendering
    void setRenderOnlySelectedObjs(const bool onlySelected);
    decltype(backgroundId) getBackgroundId() const;
    void setBackgroundId(decltype(backgroundId));
    bool paintingBackground() const { return paintsBackground; }
    void setPaintingBackground(const bool paint);
    void setFillEnclosedHoles(const bool fill);
    void notePainted(std::uint64_t written, const std::unordered_set<std::uint64_t> & replaced);
    decltype(lockNewObjects) getLockNewObjects() const;
    void setLockNewObjects(const decltype(lockNewObjects));
    using color_t = std::tuple<std::uint8_t, std::uint8_t, std::uint8_t, std::uint8_t>;
    color_t subobjectColor(const uint64_t subObjectID) const;
    // the palette colour for a colour key (a subobject id) at the current colour seed
    color_t paletteColor(const std::uint64_t key) const;
    std::uint64_t colorSeed() const { return paletteSeed; }
    // 0 is the original palette order; anything else re-deals every colour (see objectcolor.h)
    void setColorSeed(const std::uint64_t seed);
    /* (object id, colour key) for every object whose key is no longer one of its fragments —
     * the only keys the mergelist cannot carry. Saved beside it in the .k.zip and in each
     * undo snapshot, and put back after the mergelist is loaded. */
    std::vector<std::pair<std::uint64_t, std::uint64_t>> detachedColorKeys() const;
    void restoreDetachedColorKeys(const std::vector<std::pair<std::uint64_t, std::uint64_t>> & keys);
    QByteArray detachedColorKeysJson() const;// empty when there are none
    void importDetachedColorKeysJson(const QByteArray & json);
    color_t colorObjectFromIndex(const uint64_t objectIndex) const;
    color_t colorOfSelectedObject() const;
    color_t colorOfSelectedObject(const SubObject & subobject) const;
    color_t colorObjectFromSubobjectId(const uint64_t subObjectID) const;
    //volume rendering
    bool volume_render_toggle = false;
    std::atomic_bool volume_update_required{false};
    uint volume_tex_id = 0;
    int volume_tex_len = 128;
    int volume_mouse_move_x = 0;
    int volume_mouse_move_y = 0;
    float volume_mouse_zoom = 1.0f;
    uint8_t volume_opacity = 255;
    QColor volume_background_color{Qt::darkGray};
    //data query
    bool hasObjects() const;
    bool hasSegData() const;
    bool subobjectExists(const uint64_t & subobjectId) const;
    uint64_t oid(const uint64_t oidx) const;
    const auto & highestSubobjectId() const {
        return SubObject::highestId;
    }
    //data access
    void createAndSelectObject(const Coordinate & position, const QString & category = "");
    SubObject & subobjectFromId(const uint64_t & subobjectId, const Coordinate & location);
    uint64_t subobjectIdOfFirstSelectedObject(const Coordinate & newLocation);
    /* The id a stroke should write: the subobject that was picked, if it is still part of
     * what is selected, and otherwise the selected object's first. See pickedSubobject. */
    uint64_t paintSubobjectId(const Coordinate & newLocation);
    /* Allocates a subobject id guaranteed to be above everything KNOSSOS knows about.
     *
     * SubObject::highestId only rises when a SubObject is *constructed*, and the loader
     * never touches Segmentation — so on a pre-segmented dataset with no mergelist it is
     * still 0 and the first new object would take id 1, silently aliasing whatever already
     * owns it in the data. maxId is the user's declared floor for exactly that case; it is
     * edited in the Layers panel and stored with the annotation. */
    std::uint64_t nextFreeSubobjectId();
    std::uint64_t getMaxId() const { return maxId; }
    void setMaxId(const std::uint64_t id) { maxId = id; }
    // The subobject id a brush stroke would use right now, without the side effect of
    // moving the object's location the way subobjectIdOfFirstSelectedObject() does.
    // Empty when nothing is selected.
    std::optional<uint64_t> currentPaintSubobjectId() const;
    bool objectOrder(const uint64_t &lhsIndex, const uint64_t &rhsIndex) const;
    /* Select the object a subobject belongs to, preferring the merged one.
     *
     * selectObjectFromSubObject() insists on an object holding this subobject *alone*, and
     * creates one when there is none — so for a subobject that has been merged into a group
     * it quietly adds a second, single-subobject object and selects that. The merge itself
     * survives, but the voxels then draw in the new object's colour rather than the group's,
     * which looks exactly like the group coming apart, and the mergelist gains an object
     * nobody asked for. Clicking a voxel has always resolved to the largest containing
     * object instead; this is that, for the paths that start from an id. */
    void selectMergedObjectFromSubObject(const uint64_t subObjectId, const Coordinate & position);
    uint64_t largestObjectContainingSubobjectId(const uint64_t subObjectId, const Coordinate & location);
    uint64_t largestObjectContainingSubobject(const SubObject & subobject) const;
    uint64_t tryLargestObjectContainingSubobject(const uint64_t subObjectId) const;
    /* The index of the object a known subobject belongs to, or nothing if the id is new.
     *
     * tryLargestObjectContainingSubobject() cannot answer this: it returns 0 for an unknown
     * id, but Object::index counts up from ++highestIndex with highestIndex starting at
     * UINT64_MAX, so the first object's index is 0 too — "unknown" and "the first object"
     * are the same answer. And unlike selectMergedObjectFromSubObject() this creates
     * nothing and moves nothing, which is what a caller holding a long list of ids needs:
     * that one sets the object's location as a side effect, so using it merely to look
     * something up would overwrite wherever the user last painted. */
    std::optional<uint64_t> objectIndexOfSubobject(const uint64_t subObjectId) const;
    // Every subobject id of the object at `objectIndex`; empty for an index out of range.
    std::vector<std::uint64_t> subobjectIdsOfObject(std::uint64_t objectIndex) const;
    /* Every subobject id the selection covers, in a stable order.
     *
     * Paintera's distinction between "active fragments" and "active segments", which is a
     * real one for any operation that reads a mask rather than painting a single id: a
     * merged object is several ids that render alike, so morphology over the fragment alone
     * would treat its own merge partners as foreign tissue and erode the seam between them.
     * The default is therefore every id of every selected object; `fragmentsOnly` narrows it
     * to the one id a brush stroke would write, which is what you want when the merge was a
     * mistake you are about to undo by hand.
     *
     * Creates nothing and moves nothing — unlike subobjectIdOfFirstSelectedObject(), which
     * sets the object's location as a side effect. */
    std::vector<std::uint64_t> selectedSubobjectIds(bool fragmentsOnly = false) const;
    uint64_t smallestImmutableObjectContainingSubobject(const SubObject & subobject) const;
    decltype(defaultMergeClass) getDefaultMergeClass() const;
    void setDefaultMergeClass(const QString & mergeClass);
    //selection query
    bool isSelected(const SubObject & rhs) const;
    bool isSelected(const uint64_t &objectIndex) const;
    bool isSubObjectIdSelected(const uint64_t & subobjectId) const;
    std::size_t selectedObjectsCount() const;
    //selection modification
    void selectObject(const uint64_t & objectIndex, const boost::optional<Coordinate> position = boost::none);
    void selectObject(Object & object);
    void selectObjectFromSubObject(SubObject &subobject, const Coordinate & position);
    void selectObjectFromSubObject(const uint64_t soid, const Coordinate & position);
    void unselectObject(const uint64_t & objectIndex);
    void unselectObject(Object & object);
    void clearObjectSelection();

    void setObjectLocation(const uint64_t, const Coordinate & position);

    void jumpToObject(const uint64_t & objectIndex);
    void jumpToObject(Object & object);
    std::vector<std::reference_wrapper<Segmentation::Object>> todolist();

    void hoverSubObject(const uint64_t subobject_id);
    void touchObjects(const uint64_t subobject_id);
    void untouchObjects();
    std::vector<std::reference_wrapper<Object>> touchedObjects();
    //custom modes
    void cell(bool nuc);
    void plusNuc();
    //files
    void mergelistClear();
    void mergelistSave(QIODevice & file) const;
    void mergelistSave(QTextStream & stream) const;
    void mergelistLoad(QIODevice & file);
    void mergelistLoad(QTextStream & stream);
    // segmentation.json is default.json with its near-white colors replaced; see resources/color_palette/segmentation_palette.py
    void loadOverlayLutFromFile(const QString & filename = ":/resources/color_palette/segmentation.json");
    template<typename Func>
    void bulkOperation(Func func) {
        {
            QSignalBlocker b{this};
            func();
        }
        emit resetData();
    }
signals:
    void colorSeedChanged(quint64 seed);
    void beforeAppendRow();
    void beforeRemoveRow();
    void appendedRow();
    void removedRow();
    void changedRow(int index);
    void changedRowSelection(int index);
    void merged(const quint64 index1, const quint64 index2); // used in plugin dfs_merge
    void unmerged(const quint64 index1, const quint64 index2); // used in plugin dfs_merge
    void selectionChanged();
    void resetData();
    void resetSelection();
    void resetTouchedObjects();
    void renderOnlySelectedObjsChanged(bool onlySelected);
    void backgroundIdChanged(uint64_t backgroundId);
    void paintingBackgroundChanged(bool paintsBackground);
    void fillEnclosedHolesChanged(bool fill);
    /* Which subobject ids a write touched: one painted with, and one for each distinct id
     * it overwrote. Scalars, emitted once per id per operation, so a listener can record
     * that an object has been worked on without anything having to be selected first —
     * removing a false positive with the bucket on background never selects anything. */
    void subobjectPainted(quint64 soid);
    void subobjectOverwritten(quint64 soid);
    void lockNewObjectsChanged(const bool lockNewObjects);
    void categoriesChanged();
    void todosLeftChanged();
    void hoveredSubObjectChanged(const uint64_t subobject_id, const std::vector<uint64_t> & overlapObjects);
    void volumeRenderToggled(const bool render);
    void defaultMergeClassChanged(const QString & mergeClass);
public slots:
    void clear();
    void deleteSelectedObjects();
    void mergeSelectedObjects();
    void unmergeSelectedObjects(const Coordinate & clickPos, SplitOffColor splitOffColor = SplitOffColor::Distinct);
    void jumpToSelectedObject();
    bool placeCommentForSelectedObjects(const QString & comment);
    void setSelectedObjectsMutability(bool immutable);
    void restoreDefaultColorForSelectedObjects();
    void shuffleColors();// the next colour seed
    void toggleVolumeRender(const bool render);
};
