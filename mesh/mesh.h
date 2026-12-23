#pragma once

#include <QObject>
#include <QOpenGLBuffer>
#include <QVector>

#include <boost/optional.hpp>
#include <unordered_map>

class QOpenGLWidget;
class treeListElement;
struct BufferSelection;
class Mesh {
public:
    /* The widget whose GL context holds every mesh's buffers: the 3D viewport, set while it exists.
     * The trees that own meshes live in the Skeletonizer singleton, which outlives the viewport and
     * everything reachable through state, so a Mesh must not reach the viewport through them. */
    static inline QOpenGLWidget * glWidget{nullptr};

    boost::optional<BufferSelection> pointCloudTriangleIDtoInformation(const uint32_t triangleID) const;

    explicit Mesh(treeListElement * tree, bool useTreeColor = true, GLenum render_mode = GL_POINTS);
    ~Mesh();

    treeListElement * correspondingTree{nullptr};

    bool useTreeColor{true};

    std::size_t vertex_count{0};
    std::size_t index_count{0};
    QOpenGLBuffer position_buf{QOpenGLBuffer::VertexBuffer};
    QOpenGLBuffer normal_buf{QOpenGLBuffer::VertexBuffer};
    QOpenGLBuffer color_buf{QOpenGLBuffer::VertexBuffer};
    QOpenGLBuffer index_buf{QOpenGLBuffer::IndexBuffer};
    GLenum render_mode{GL_POINTS};

    std::size_t pickingIdOffset;
    QOpenGLBuffer picking_color_buf{QOpenGLBuffer::VertexBuffer};
};
