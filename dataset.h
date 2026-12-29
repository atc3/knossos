/*
 *  (C) Copyright 2007-2018
 *  Max-Planck-Gesellschaft zur Foerderung der Wissenschaften e.V.
 *
 *  This file is a part of KNOSSOS.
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

#include <atomic>

#include "coordinate.h"

#include <QOpenGLTexture>

#include <QColor>
#include <QNetworkRequest>
#include <QString>
#include <QUrl>

#include "segmentation/precomputed.h"

#include <boost/container/small_vector.hpp>

#include <memory>
#include <unordered_map>

struct Dataset {
    using list_t = boost::container::small_vector<Dataset, 2>;
    enum class API {
        Heidelbrain, WebKnossos, GoogleBrainmaps, PyKnossos, OpenConnectome, NeuroglancerPrecomputed
    };
    enum class CubeType {
        RAW_UNCOMPRESSED, RAW_JPG, RAW_J2K, RAW_JP2_6, RAW_PNG, SEGMENTATION_UNCOMPRESSED_16, SEGMENTATION_UNCOMPRESSED_64, SEGMENTATION_SZ_ZIP, SNAPPY, SEGMENTATION_PRECOMPUTED
    };

    /* What a Neuroglancer precomputed volume is, read from its info once at load.
     *
     * Behind a shared pointer because a Dataset is copied by value all over, not least to
     * the loader thread on every move. Read-only once built, so sharing it is safe. */
    struct Precomputed {
        std::vector<precomputed::Scale> scales;
        int numChannels{1};
        QString note;// what the volume turned out to be, for the log
    };
    std::shared_ptr<const Precomputed> precomputed;
    /* The shard file holding this cube's chunk.
     *
     * Which shard a chunk is in is pure arithmetic — a compressed Morton code and some bit
     * shifts — so forming this needs nothing from the network. Finding the chunk *within*
     * the shard needs the shard's own two index levels, which come down with it: a shard
     * holds about one chunk on the volume this was built against, so fetching the whole
     * thing costs barely more than the chunk and keeps one cube to one request, which is
     * the shape the loader already has. Resolving the indices in advance instead was
     * measured at over five minutes for one volume, for no gain. */
    QNetworkRequest precomputedRequest(const CoordOfCube cubeCoord, bool & inVolume) const;
    QString compressionString() const;
    QString apiString() const;

    static bool isGoogleBrainmaps(const QUrl & url);
    static bool isHeidelbrain(const QUrl & url);
    static bool isNeuroDataStore(const QUrl & url);
    static bool isPyKnossos(const QUrl & url);
    static bool isToml(const QUrl & url);
    static bool isWebKnossos(const QUrl & url);
    /* Whether asking this host for an access token could mean anything.
     *
     * KNOSSOS datasets behind a CDN hand out per-path tokens from /auth, and both the
     * config parser and the downloader ask for one. Public object storage has no such
     * endpoint — a request for /auth on storage.googleapis.com addresses a bucket called
     * "auth" and is answered NoSuchBucket — so for those hosts it is a blocking round trip
     * that can only fail, and it leaves a 404 in the log that reads like the reason the
     * dataset would not load when it is nothing of the kind.
     *
     * A named list rather than a guess, so the CDN path is left exactly as it was. Other
     * public object stores belong here too if datasets are ever served from them. */
    static bool mayUseCdnAuth(const QUrl & url);

    /* `fetchAuth` false parses for a preview only: it skips the per-layer CDN token request,
     * which is a blocking round trip of up to a second each on data.ariadne.ai. The dataset
     * dialog parses on every click just to fill in its info panel, and the token from that
     * parse was thrown away — loading parses again and fetches its own. */
    /* Non-zero while cube requests to Google Cloud Storage should bypass its edge cache.
     *
     * GCS serves public objects with Cache-Control: public, max-age=3600, so for up to an
     * hour after a file is overwritten Google's edge may keep handing out the old one — no
     * local cache involved, so nothing local to clear. A query string the edge has not seen
     * is fetched from the bucket itself, so while this is set every such request carries
     * knossos_fresh=<this value>. Atomic because the loader thread builds requests while
     * the GUI thread sets it. See MainWindow's "Reload Dataset From Server". */
    static std::atomic<std::uint64_t> freshness;
    static list_t parse(const QUrl & url, const QString &data, bool add_snappy, bool fetchAuth = true);
    static list_t parseGoogleJson(const QUrl & infoUrl, const QString & json_raw);
    static list_t parseNeuroDataStoreJson(const QUrl & infoUrl, const QString & json_raw);
    static list_t parsePyKnossosConf(const QUrl & configUrl, QString config);
    static list_t parseToml(const QUrl & configUrl, QString config, bool fetchAuth = true);
    static list_t parseWebKnossosJson(const QUrl &infoUrl, const QString & json_raw);
    static list_t fromLegacyConf(const QUrl & url, QString config);
    void checkMagnifications();
    Dataset createCorrespondingOverlayLayer();

    QNetworkRequest apiSwitch(const CoordOfCube cubeCoord) const;
    QNetworkRequest apiRequest(const CoordOfCube cubeCoord) const;
    QUrl knossosCubeUrl(const CoordOfCube cubeCoord) const;
    QUrl openConnectomeCubeUrl(CoordOfCube coord) const;

    bool isOverlay() const;

    CoordOfCube global2cube(const Coordinate & globalCoord) const {
        return globalCoord.cube(cubeShape, scaleFactor);
    }
    Coordinate cube2global(const CoordOfCube & cubeCoord) const {
        return cubeCoord.cube2Global(cubeShape, scaleFactor);
    }

    API api{API::Heidelbrain};
    CubeType type{CubeType::RAW_UNCOMPRESSED};
    // Edge length of the current data set in data pixels.
    Coordinate boundary{1000, 1000, 1000};
    /* Highest subobject id already present in this layer's data, declared by the dataset
     * rather than discovered.
     *
     * Only meaningful on a segmentation layer, and only as a floor: SubObject::highestId
     * climbs only when KNOSSOS *constructs* a subobject, and the loader never tells
     * Segmentation anything, so on a pre-segmented volume with no mergelist it stays 0 and
     * the first new object takes id 1 — aliasing whatever already owns it in the data.
     * 0 means undeclared. `MaxId` in a .k.toml [[Layer]] table. */
    std::uint64_t maxId{0};
    // pixel-to-nanometer scale
    floatCoordinate scale{1.f, 1.f, 1.f};
    boost::container::small_vector<floatCoordinate, 4> scales;
    // stores the currently active magnification;
    // it is set by magnification = 2^MAGx
    // Dataset::current().magnification should only be used by the viewer,
    // but its value is copied over to loaderMagnification.
    // This is locked for thread safety.
    // do not change to uint, it causes bugs in the display of higher mag datasets
    std::size_t magIndex{0};
    int magnification{1};
    int lowestAvailableMag{1};
    int highestAvailableMag{1};
    floatCoordinate scaleFactor{1,1,1};
    // The edge length of a datacube is 2^N, which makes the size of a
    // datacube in bytes 2^3N which has to be <= 2^32 - 1 (unsigned int).
    // So N cannot be larger than 10.
    // Edge length of one cube in pixels: 2^N
    Coordinate cubeShape{128, 128, 128};
    Coordinate gpuCubeShape{128, 128, 128};
    /* A ServerFormat the parser does not understand, or empty.
     *
     * parseToml() maps "knossos" to Heidelbrain, "1" to OpenConnectome and *anything else*
     * to PyKnossos, which means a layer in some other store is read as KNOSSOS cubes: the
     * requests go to mag<N>/x…/y…/z…/<name>_mag<N>_…, nothing is there, and the layer comes
     * up empty with no explanation. Recorded so the load can say so. */
    QString unsupportedFormat;
    QString description;
    // Current dataset identifier string
    QString experimentname;
    QString fileextension;
    QUrl url;
    QString token;
    bool allocationEnabled{true};
    bool loadingEnabled{true};

    struct LayerRenderSettings {
        bool visibleSetExplicitly{false};
        bool visible{true};
        double opacity{1.0};
        double rangeDelta{1.};
        double bias{0.};
        bool combineSlicesEnabled{false};
        bool combineSlicesXyOnly{true};
        enum : int {
            min, max
        } combineSlicesType{};
        int combineSlices{4};
        QOpenGLTexture::Filter textureFilter{QOpenGLTexture::Nearest};
        QColor color{Qt::white};
    } renderSettings;

    static Dataset::list_t datasets;
    static auto & current() {
        if (!datasets.empty()) {
            return datasets.front();
        } else {
            static Dataset dummy;
            dummy.scales = {dummy.scale};
            return dummy;
        }
    }
};

// a request for a block: no limit on how far Qt 6 may inflate a compressed transfer of it
QNetworkRequest blockRequest(QNetworkRequest request);
