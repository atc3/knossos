#include "mesh_generation.h"

#include "coordinate.h"
#include "dataset.h"
#include "loader.h"
#include "segmentation/segmentation.h"
#include "skeleton/skeletonizer.h"

#include "vtkMarchingCubesTriangleCases.h"

#include <QApplication>
#include <QFuture>
#include <QFutureWatcher>
#include <QProgressDialog>
#include <QObject>
#include <QtConcurrentMap>

#include <snappy.h>

#include <algorithm>
#include <unordered_map>

template<typename T, typename U>
void marchingCubes(std::unordered_map<U, std::unordered_map<floatCoordinate, int>> & obj2points, std::unordered_map<U, std::vector<unsigned int>> & obj2faces, std::unordered_map<std::uint64_t, std::size_t> & obj2idCounter, const std::vector<T> & data, const std::unordered_map<T, U> & soid2oid, const std::array<double, 3> & origin, const std::array<double, 3> & dims, const std::array<double, 3> & spacing, const std::array<double, 6> & extent) {
    const auto triCases = vtkMarchingCubesTriangleCases::GetCases();

    static const std::array<int, 8> CASE_MASK{1,2,4,8,16,32,64,128};
    static const std::array<std::array<int, 2>, 12> edges{{{0,1}, {1,2}, {3,2}, {0,3}, {4,5}, {5,6}, {7,6}, {4,7}, {0,4}, {1,5}, {3,7}, {2,6}}};

    const auto rowSize = dims[0];
    const auto sliceSize = rowSize * dims[1];

    for (std::size_t z = 0; z < (dims[2] - 1); ++z) {
        const auto zOffset = z * sliceSize;
        std::array<std::array<double, 3>, 8> pts;
        pts[0][2] = origin[2] + (z + extent[4]) * spacing[2];
        const auto znext = pts[0][2] + spacing[2];
        for (std::size_t y = 0; y < (dims[1] - 1); ++y) {
            const auto yOffset = y * rowSize;
            pts[0][1] = origin[1] + (y + extent[2]) * spacing[1];
            const auto ynext = pts[0][1] + spacing[1];
            for (std::size_t x = 0; x < (dims[0] - 1); ++x) {
                // get scalar values
                const auto idx = x + yOffset + zOffset;
                std::array<T, 8> cubeVals{};
                cubeVals[0] = data[idx];
                cubeVals[1] = data[idx+1];
                cubeVals[2] = data[idx+1 + dims[0]];
                cubeVals[3] = data[idx + dims[0]];

                cubeVals[4] = data[idx + sliceSize];
                cubeVals[5] = data[idx+1 + sliceSize];
                cubeVals[6] = data[idx+1 + dims[0] + sliceSize];
                cubeVals[7] = data[idx + dims[0] + sliceSize];

                // create voxel points
                pts[0][0] = origin[0] + (x + extent[0]) * spacing[0];
                const auto xnext = pts[0][0] + spacing[0];

                pts[1][0] = xnext;
                pts[1][1] = pts[0][1];
                pts[1][2] = pts[0][2];

                pts[2][0] = xnext;
                pts[2][1] = ynext;
                pts[2][2] = pts[0][2];

                pts[3][0] = pts[0][0];
                pts[3][1] = ynext;
                pts[3][2] = pts[0][2];

                pts[4][0] = pts[0][0];
                pts[4][1] = pts[0][1];
                pts[4][2] = znext;

                pts[5][0] = xnext;
                pts[5][1] = pts[0][1];
                pts[5][2] = znext;

                pts[6][0] = xnext;
                pts[6][1] = ynext;
                pts[6][2] = znext;

                pts[7][0] = pts[0][0];
                pts[7][1] = ynext;
                pts[7][2] = znext;

                std::unordered_map<U, std::uint64_t> obj2index;
                // Build the case table
                for (std::size_t pi = 0; pi < 8; ++pi) {
                    // for discrete marching cubes, we are looking for an
                    // exact match of a scalar at a vertex to a value
                    if (auto it = soid2oid.find(cubeVals[pi]); it != std::end(soid2oid)) {// subobject and object already existed so we can do a non-mutating lookup without synchronization
                        for (auto & oindex : Segmentation::singleton().subobjectFromId(it->first, {}).oidxs()) {
                            obj2index[oindex] |= CASE_MASK[pi];
                        }
                    } else if (soid2oid.empty() && cubeVals[pi] != Segmentation::singleton().getBackgroundId()) {// mesh soids when no objects were selected
                        obj2index[cubeVals[pi]] |= CASE_MASK[pi];
                    }
                }
                for (auto pair : obj2index) {
                    const auto oid = pair.first;
                    auto & points = obj2points[oid];
                    auto & faces = obj2faces[oid];
                    auto & idCounter = obj2idCounter[oid];
                    const auto index = pair.second;
                    if (index != 0 && index != 255) {// no surface
                        const auto & triCase = triCases[index];
                        for (auto edge = triCase.edges; edge[0] > -1; edge += 3) {
                            std::array<std::size_t, 3> ptIds;
                            for (std::size_t vi = 0; vi < 3; vi++) {// insert triangle
                                const auto vert = edges[edge[vi]];
                                // for discrete marching cubes, the interpolation point is always 0.5.
                                const auto t = 0.5;
                                const auto x1 = pts[vert[0]];
                                const auto x2 = pts[vert[1]];
                                std::array<float, 3> vertex;
                                vertex[0] = x1[0] + t * (x2[0] - x1[0]);
                                vertex[1] = x1[1] + t * (x2[1] - x1[1]);
                                vertex[2] = x1[2] + t * (x2[2] - x1[2]);
                                floatCoordinate coord{vertex[0], vertex[1], vertex[2]};
                                if (points.find(coord) == std::end(points)) {
                                    points[coord] = ptIds[vi] = idCounter++;// add point
                                } else {
                                    ptIds[vi] = points[coord];
                                }
                            }
                            if (ptIds[0] != ptIds[1] && ptIds[0] != ptIds[2] && ptIds[1] != ptIds[2] ) {// check for degenerate triangle
                                faces.emplace_back(ptIds[0]);
                                faces.emplace_back(ptIds[1]);
                                faces.emplace_back(ptIds[2]);
                            }
                        }
                    }
                }
            }
        }
    }
}

auto generateMeshForSubobjectID(const std::unordered_map<std::uint64_t, std::uint64_t> & soid2oid, const std::vector<std::uint64_t> & objects, const Loader::Worker::SnappySet & cubes, QProgressDialog & progress) {
    std::vector<std::unordered_map<std::uint64_t, std::unordered_map<floatCoordinate, int>>> obj2totalpoints(cubes.size());
    std::vector<std::unordered_map<std::uint64_t, std::vector<unsigned int>>> obj2totalfaces(cubes.size());
    const auto processCube = [&](const auto & val){
        const auto id = val.first;
        const auto & pair = *val.second;
        auto & obj2points = obj2totalpoints[id];
        auto & obj2faces = obj2totalfaces[id];
        std::unordered_map<std::uint64_t, std::size_t> obj2idCounter;
        const auto cubeShape = Dataset::datasets[Segmentation::singleton().layerId].cubeShape;
        const std::size_t size = cubeShape.prod();

        /* One block decompressed at a time.
         *
         * This used to keep every block a task touched until the task ended: its own and up
         * to 26 neighbours, 16 MiB each at 128³, with a missing neighbour zero-filled to full
         * size as well. That is ~430 MiB a task, times the thread pool: meshing a fully
         * edited 192³ crop took 1.5 GiB more than the session already held. Only the task's
         * own block is needed whole. Of a neighbour, only the voxels on the seams are, and
         * they are copied into the seam slabs straight away. A missing or unreadable block
         * reads as 0, as before. */
        const auto decompress = [&cubes, size](const CoordOfCube & coord, std::vector<std::uint64_t> & out) {
            const auto it = cubes.find(coord);
            if (it == std::end(cubes)) {
                return false;
            }
            std::size_t length{0};
            if (!snappy::GetUncompressedLength(it->second.c_str(), it->second.size(), &length) || length != size * sizeof(std::uint64_t)) {
                qWarning() << "mesh generation: edited block" << coord << "is not a block of this dataset; meshed as empty";
                return false;
            }
            out.resize(size);
            if (!snappy::RawUncompress(it->second.c_str(), it->second.size(), reinterpret_cast<char *>(out.data()))) {
                qWarning() << "mesh generation: edited block" << coord << "did not decompress; meshed as empty";
                return false;
            }
            return true;
        };
        std::vector<std::uint64_t> own;
        if (!decompress(pair.first, own)) {
            own.assign(size, 0);
        }

        const auto scale = Dataset::current().scale;
        const auto inMagCoord = Coordinate{pair.first.x, pair.first.y, pair.first.z}.componentMul(cubeShape);
        const auto cubeCoord = scale.componentMul(inMagCoord);

        const std::array<double, 3> dims{{cubeShape.x * 1.0, cubeShape.y * 1.0, cubeShape.z * 1.0}};
        const std::array<double, 3> origin{{cubeCoord.x, cubeCoord.y, cubeCoord.z}};
        const std::array<double, 3> spacing{{scale.x, scale.y, scale.z}};
        const std::array<double, 6> extent{{0, dims[0], 0, dims[1], 0, dims[2]}};

        if (Dataset::current().boundary.z != 1) {
            marchingCubes(obj2points, obj2faces, obj2idCounter, own, soid2oid, origin, dims, spacing, extent);
        }
        // the six seams: two voxels thick, one in this block and one in the neighbour
        struct Seam {
            std::array<double, 3> dims;
            floatCoordinate unscaledOrigin;
            Coordinate lo, hi;// global mag coordinates the seam covers, inclusive
            std::vector<std::uint64_t> data;
        };
        std::array<Seam, 6> seams;
        for (std::size_t i = 0; i < 6; ++i) {
            auto & seam = seams[i];
            seam.dims = {{i < 2 ? 2.0 : cubeShape.x + 2, i % 4 < 2 ? cubeShape.y + 2 : 2.0, i < 4 ? cubeShape.z + 2 : 2.0}};
            seam.unscaledOrigin = floatCoordinate(inMagCoord + floatCoordinate(i == 1 ? cubeShape.x - 1 : -1, i == 3 ? cubeShape.y - 1 : -1, i == 5 ? cubeShape.z - 1 : -1));
            seam.lo = Coordinate(seam.unscaledOrigin);
            seam.hi = seam.lo + Coordinate(seam.dims[0] - 1, seam.dims[1] - 1, seam.dims[2] - 1);
            seam.data.assign(static_cast<std::size_t>(seam.dims[0] * seam.dims[1] * seam.dims[2]), 0);
        }
        // every block the seams reach into, each read once; nothing at negative coordinates
        std::vector<CoordOfCube> sources;
        for (const auto & seam : seams) {
            for (int z = std::max(0, seam.lo.z) / cubeShape.z; z <= seam.hi.z / cubeShape.z; ++z)
            for (int y = std::max(0, seam.lo.y) / cubeShape.y; y <= seam.hi.y / cubeShape.y; ++y)
            for (int x = std::max(0, seam.lo.x) / cubeShape.x; x <= seam.hi.x / cubeShape.x; ++x) {
                if (std::find(std::begin(sources), std::end(sources), CoordOfCube(x, y, z)) == std::end(sources)) {
                    sources.emplace_back(x, y, z);
                }
            }
        }
        std::vector<std::uint64_t> neighbour;
        for (const auto & source : sources) {
            const std::uint64_t * block = source == pair.first ? own.data() : decompress(source, neighbour) ? neighbour.data() : nullptr;
            if (block == nullptr) {
                continue;// stays 0
            }
            const Coordinate blockLo{source.x * cubeShape.x, source.y * cubeShape.y, source.z * cubeShape.z};
            for (auto & seam : seams) {
                const Coordinate a{std::max({seam.lo.x, blockLo.x, 0}), std::max({seam.lo.y, blockLo.y, 0}), std::max({seam.lo.z, blockLo.z, 0})};
                const Coordinate b{std::min(seam.hi.x, blockLo.x + cubeShape.x - 1), std::min(seam.hi.y, blockLo.y + cubeShape.y - 1), std::min(seam.hi.z, blockLo.z + cubeShape.z - 1)};
                const auto rowSize = static_cast<std::size_t>(seam.dims[0]);
                const auto sliceSize = rowSize * static_cast<std::size_t>(seam.dims[1]);
                for (int z = a.z; z <= b.z; ++z)
                for (int y = a.y; y <= b.y; ++y)
                for (int x = a.x; x <= b.x; ++x) {
                    seam.data[(z - seam.lo.z) * sliceSize + (y - seam.lo.y) * rowSize + (x - seam.lo.x)]
                        = block[(static_cast<std::size_t>(z - blockLo.z) * cubeShape.y + (y - blockLo.y)) * cubeShape.x + (x - blockLo.x)];
                }
            }
        }
        neighbour = {};
        own = {};
        for (const auto & seam : seams) {
            const std::array<double, 6> extent{{0, seam.dims[0], 0, seam.dims[1], 0, seam.dims[2]}};
            const auto scaledOrigin = scale.componentMul(seam.unscaledOrigin);
            marchingCubes(obj2points, obj2faces, obj2idCounter, seam.data, soid2oid, {{scaledOrigin.x, scaledOrigin.y, scaledOrigin.z}}, seam.dims, spacing, extent);
        }
    };
    std::string s;
    std::vector<std::pair<std::size_t, decltype(std::cbegin(cubes))>> threadids;
    std::size_t i = 0;
    for (auto it = std::begin(cubes); it != std::end(cubes); ++it) {
        threadids.emplace_back(i, it);
        ++i;
    }

    QEventLoop pause;
    QFutureWatcher<void> watcher;
    QObject::connect(&watcher, &decltype(watcher)::progressRangeChanged, &progress, &QProgressDialog::setRange);
    QObject::connect(&watcher, &decltype(watcher)::progressValueChanged, &progress, &QProgressDialog::setValue);
    QObject::connect(&watcher, &decltype(watcher)::finished, [&pause](){ pause.exit();} );
    QObject::connect(&progress, &QProgressDialog::canceled, &watcher, &decltype(watcher)::cancel);
    watcher.setFuture(QtConcurrent::map(threadids, processCube));
    pause.exec();

    progress.setLabelText(progress.labelText() + QObject::tr("\nFinalizing …"));
    progress.setRange(0, 1000);
    double value{0};

    std::unordered_map<std::uint64_t, QVector<float>> obj2verts;
    std::unordered_map<std::uint64_t, std::vector<std::size_t>> obj2offsets;
    std::unordered_map<std::uint64_t, std::size_t> obj2offseti;
    std::unordered_map<std::uint64_t, QVector<unsigned int>> obj2faces;

    value = 0;
    for (auto & elempoints : obj2totalpoints) {
        if (progress.wasCanceled()) {
            break;
        }
        for (const auto & pair : elempoints) {
            const auto oid = pair.first;
            auto & verts = obj2verts[oid];
            const auto offset = verts.size();
            obj2offsets[oid].emplace_back(offset / 3);
            verts.resize(offset + 3 * pair.second.size());
            for (const auto & pair : pair.second) {
                verts[offset + 3 * pair.second    ] = pair.first.x;
                verts[offset + 3 * pair.second + 1] = pair.first.y;
                verts[offset + 3 * pair.second + 2] = pair.first.z;
            }
        }
        elempoints.clear();// deallocate bit by bit
        progress.setValue(++value / obj2totalpoints.size() * 333);
    }
    value = 0;
    for (auto & elemfaces : obj2totalfaces) {
        if (progress.wasCanceled()) {
            break;
        }
        for (const auto & pair : elemfaces) {
            const auto oid = pair.first;
            auto & faces = obj2faces[oid];
            auto & offseti = obj2offseti[oid];
            auto & offsets = obj2offsets[oid];
            for (const auto & elem : pair.second) {
                faces.push_back(offsets[offseti] + elem);
            }
            ++offseti;
        }
        elemfaces.clear();// deallocate bit by bit
        progress.setValue(333 + ++value / obj2totalfaces.size() * 333);
    }
    value = 0;
    const auto addMesh = [&](auto & iterable, const auto func){
        QSignalBlocker blockautosave(Annotation::singleton().autoSaveTimer);
        QSignalBlocker blockseg(Segmentation::singleton());
        QSignalBlocker blockskel(Skeletonizer::singleton());
        for (auto && elem : iterable) {
            if (progress.wasCanceled()) {
                break;
            }
            func(elem, QVector<float>{}, QVector<std::uint8_t>{});
            progress.setValue(666 + ++value / iterable.size() * 334);
        }
    };
    if (!objects.empty()) {
        addMesh(objects, [&](auto & oidx, auto normals, auto colors){
            auto & nmcoords = obj2verts[oidx];
            const auto coord = floatCoordinate{nmcoords[0], nmcoords[1], nmcoords[2]} / Dataset::current().scales[0];
            Segmentation::singleton().setObjectLocation(oidx, coord);
            Skeletonizer::singleton().addMeshToTree(Segmentation::singleton().oid(oidx), nmcoords, normals, obj2faces[oidx], colors, GL_TRIANGLES);
        });
    } else {
        addMesh(obj2verts, [&](auto & oidverts, auto normals, auto colors){
            auto & nmcoords = oidverts.second;
            const auto coord = floatCoordinate{nmcoords[0], nmcoords[1], nmcoords[2]} / Dataset::current().scales[0];
            const auto oidx = Segmentation::singleton().largestObjectContainingSubobjectId(oidverts.first, coord);
            Skeletonizer::singleton().addMeshToTree(Segmentation::singleton().oid(oidx), nmcoords, normals, obj2faces[oidverts.first], colors, GL_TRIANGLES);
        });
    }
    Segmentation::singleton().resetData();
    Skeletonizer::singleton().resetData();
}

void generateMeshesForSubobjectsOfSelectedObjects() {
    const auto guard = Loader::Controller::singleton().getAllModifiedCubes(Segmentation::singleton().layerId);
    const auto & cubes = guard.cubes;

    const auto count = Segmentation::singleton().selectedObjectsCount();
    const auto msg = QObject::tr("Generating meshes for %1 objects over %2 cubes").arg(count == 0 ? QObject::tr("all") : QString::number(count)).arg(cubes[Dataset::current().magIndex].size());
    QProgressDialog progress(msg, "Cancel", 0, Segmentation::singleton().selectedObjectsCount() * cubes[0].size(), QApplication::activeWindow());
    progress.setWindowModality(Qt::WindowModal);
    qDebug() << msg.toUtf8().constData();

    std::unordered_map<std::uint64_t, std::uint64_t> soids;
    std::vector<std::uint64_t> oids;
    for (const auto objectIndex : Segmentation::singleton().selectedObjectIndices) {
        for (const auto & elem : Segmentation::singleton().objects[objectIndex].subobjects) {
            soids.emplace(elem.get().id, objectIndex);
        }
        oids.emplace_back(objectIndex);
    }
    generateMeshForSubobjectID(soids, oids, cubes[Dataset::current().magIndex], progress);
}
