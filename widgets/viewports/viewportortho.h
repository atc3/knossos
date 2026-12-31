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
#include "mesh/mesh.h"
#include "skeleton/node.h"
#include "viewportbase.h"

#include <atomic>
#include <cstdint>
#include <memory>

#include <boost/optional/optional.hpp>
#include <vector>
#include <unordered_set>

class ViewportOrtho;
// 2D/3D flood fill seeded at `coord`, bounded by the blocks currently in memory.
void segmentation_flood_fill(const Coordinate & coord, ViewportOrtho & vp, bool threeDimensional);

class ViewportOrtho : public ViewportBase {
    Q_OBJECT
    // the paint helpers in viewportevents.cpp are part of this class in all but name
    friend bool magBlocksPainting(ViewportOrtho &, bool);
    friend void segmentation_brush_work(const class QMouseEvent *, ViewportOrtho &);
    QAction zoomResetAction{tr("Reset zoom"), &menuButton};

    floatCoordinate handleMovement(const QPoint & pos);
    virtual void zoom(const float zoomStep) override;
    virtual float zoomStep() const override { return 0.75; }
    virtual void pinchZoom(const QPointF &, const float magnification) override { zoom(1 / magnification); }

    void renderViewportFast();
    void renderViewportFast(const struct Dataset & dset, class TextureLayer & layer);
    virtual void renderViewport(const RenderOptions &options = RenderOptions()) override;
    virtual void renderSegment(const segmentListElement & segment, const QColor &color, const RenderOptions & options = RenderOptions()) override;
    void renderSegPlaneIntersection(const segmentListElement & segment);
    virtual void renderNode(const nodeListElement & node, const RenderOptions & options = RenderOptions()) override;
    void renderBrush(const Coordinate coord);
    void renderShapeInterpolationPreview();
    // preview texture, created lazily because it needs a current GL context
    std::unique_ptr<QOpenGLTexture> interpolationPreviewTex;
    std::uint64_t interpolationPreviewKey{~0ull};
    std::uint64_t interpolationPreviewGen{0};
    int interpolationPreviewUSize{0}, interpolationPreviewVSize{0};
    std::vector<std::uint8_t> interpolationPreviewRGBA;
    std::int64_t interpolationPreviewPhase{-1};// marching-ants step the texture was built for
    struct AntsEdge { std::uint32_t index; std::int64_t along; bool key; };
    std::vector<AntsEdge> interpolationPreviewEdges;// outline pixels, and where each sits along the crawl
    virtual void renderViewportFrontFace() override;

    floatCoordinate arbNodeDragCache = {};
    class nodeListElement *draggedNode = nullptr;

    virtual void mousePressEvent(QMouseEvent *event) override;
    virtual void mouseReleaseEvent(QMouseEvent *event) override;
    // spans a whole drag, so one stroke is one undo step rather than one per stamp
    std::unique_ptr<class UndoScope> paintUndoScope;
    bool magWarningShownThisStroke{false};// one dialog per drag, not one per stamp
    // last stamped position, so a fast drag can be filled in rather than left as beads
    boost::optional<Coordinate> lastBrushStamp;
    /* What the current stroke has covered, for the fill-enclosed-holes pass on release.
     *
     * Accumulated as stamp centres and widened by the brush at the end, rather than taking
     * each stamp's footprint: the pass only needs a box to start growing from, and it grows
     * anyway wherever the object crosses the edge. */
    boost::optional<std::pair<Coordinate, Coordinate>> strokeBox;
    double strokeRadius{0};
    bool strokeThreeDim{false};// whether the brush actually spanned slices
    std::uint64_t strokeSoid{0};
    void fillHolesClosedByStroke();
    virtual void mouseMoveEvent(QMouseEvent *event) override;

    virtual void handleKeyPress(const QKeyEvent *event) override;
    // returns true when the key was consumed by an active shape-interpolation session
    bool handleShapeInterpolationKey(const QKeyEvent *event);
    virtual void handleMouseHover(const QMouseEvent *event) override;
    virtual void handleMouseButtonLeft(const QMouseEvent *event) override;
    bool shiftLeftPaint(const QMouseEvent *event);
    // returns true when the click was consumed as a shape-interpolation slice adoption
    bool shapeInterpolationAdopt(const QMouseEvent *event, const Coordinate & clickPos, bool replace);
    virtual void handleMouseReleaseLeft(const QMouseEvent *event) override;
    virtual QSet<nodeListElement *> nodeSelection(int x, int y) override;
    virtual void handleMouseMotionLeftHold(const QMouseEvent *event) override;
    virtual void handleMouseButtonRight(const QMouseEvent *event) override;
    virtual void handleMouseMotionRightHold(const QMouseEvent *event) override;
    virtual void handleMouseReleaseRight(const QMouseEvent *event) override;
    virtual void handleMouseButtonMiddle(const QMouseEvent *event) override;
    virtual void handleMouseMotionMiddleHold(const QMouseEvent *event) override;
    virtual void handleMouseReleaseMiddle(const QMouseEvent *event) override;
    virtual void handleWheelEvent(const QWheelEvent *event) override;

protected:
    virtual void initializeGL() override;
    virtual void paintGL() override;

public:
    explicit ViewportOrtho(QWidget *parent, ViewportType viewportType);
    virtual ~ViewportOrtho() override;
    void resetTexture(const std::size_t layerCount);
    void applyTextureFilter();
    void setTextureFilter(std::size_t layerId, const QOpenGLTexture::Filter textureFilter);
    static inline bool showNodeComments{false};

    void sendCursorPosition();
    Coordinate getMouseCoordinate();
    // vp vectors relative to the first cartesian octant
    floatCoordinate v1;// vector in x direction
    floatCoordinate v2;// vector in y direction
    floatCoordinate  n;// faces away from the vp plane towards the camera
    std::vector<std::atomic_bool> resliceNecessary{decltype(resliceNecessary)(2)};// FIXME legacy;
    std::vector<std::unordered_set<CoordOfCube>> resliceNecessaryCubes;
    double displayedIsoPx;
    double screenPxXPerMag1Px;
    double screenPxYPerMag1Px;

    char * viewPortData;
    viewportTexture texture;
    float screenPxXPerDataPxForZoomFactor(const float zoomFactor) const { return edgeLength / (displayedEdgeLenghtXForZoomFactor(zoomFactor) / texture.texUnitsPerDataPx); }
    virtual float displayedEdgeLenghtXForZoomFactor(const float zoomFactor) const;

    void renderArbitrarySlicePane(const RenderOptions & options, float orthoFactor = 1, bool breakFirst = false);

public slots:
    void takeSnapshotDatasetSize(SnapshotOptions o);
    virtual void zoomIn() override { zoom(zoomStep()); }
    virtual void zoomOut() override { zoom(1.f/zoomStep()); }
};
