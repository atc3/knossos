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

/* Exact 2D Euclidean distance transform, used by shape interpolation.
 *
 * Deliberately free of Qt and of any KNOSSOS type, so the numerics can be exercised on
 * their own. Sample spacing is passed in nanometres, which is how anisotropic voxels are
 * handled — the transform measures physical distance, not pixel counts. */

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

namespace distance_transform {

constexpr float SI_INF = 1e20f;

/* Felzenszwalb & Huttenlocher's O(n) squared distance transform of a sampled function.
 * `sq` is the squared sample spacing, which is how anisotropic voxels are handled: the
 * transform is computed in nanometres rather than in pixels. */
inline void dt1d(const float * f, float * d, int * v, float * z, const int n, const float sq) {
    int k = 0;
    v[0] = 0;
    z[0] = -SI_INF;
    z[1] = SI_INF;
    for (int q = 1; q < n; ++q) {
        auto s = ((f[q] + sq * q * q) - (f[v[k]] + sq * v[k] * v[k])) / (2 * sq * q - 2 * sq * v[k]);
        while (s <= z[k]) {
            --k;
            s = ((f[q] + sq * q * q) - (f[v[k]] + sq * v[k] * v[k])) / (2 * sq * q - 2 * sq * v[k]);
        }
        ++k;
        v[k] = q;
        z[k] = s;
        z[k + 1] = SI_INF;
    }
    k = 0;
    for (int q = 0; q < n; ++q) {
        while (z[k + 1] < q) {
            ++k;
        }
        d[q] = sq * (q - v[k]) * (q - v[k]) + f[v[k]];
    }
}

inline void edt2d(std::vector<float> & f, const int w, const int h, const float su, const float sv) {
    const auto maxDim = std::max(w, h);
    std::vector<float> in(maxDim), out(maxDim), z(maxDim + 1);
    std::vector<int> v(maxDim);
    for (int y = 0; y < h; ++y) {
        auto * row = f.data() + static_cast<std::size_t>(y) * w;
        std::copy(row, row + w, in.data());
        dt1d(in.data(), out.data(), v.data(), z.data(), w, su * su);
        std::copy(out.data(), out.data() + w, row);
    }
    for (int x = 0; x < w; ++x) {
        for (int y = 0; y < h; ++y) {
            in[y] = f[static_cast<std::size_t>(y) * w + x];
        }
        dt1d(in.data(), out.data(), v.data(), z.data(), h, sv * sv);
        for (int y = 0; y < h; ++y) {
            f[static_cast<std::size_t>(y) * w + x] = out[y];
        }
    }
}

/* Signed distance: negative inside the shape, positive outside. Matches Paintera's
 * sqrt(distance to foreground) − sqrt(distance to background). */
inline void signedEdt(const std::vector<std::uint8_t> & bin, std::vector<float> & result, const int w, const int h, const float su, const float sv) {
    std::vector<float> outside(bin.size()), inside(bin.size());
    for (std::size_t i = 0; i < bin.size(); ++i) {
        outside[i] = bin[i] != 0 ? 0.f : SI_INF;// distance to the nearest foreground pixel
        inside[i] = bin[i] != 0 ? SI_INF : 0.f; // distance to the nearest background pixel
    }
    edt2d(outside, w, h, su, sv);
    edt2d(inside, w, h, su, sv);
    result.resize(bin.size());
    for (std::size_t i = 0; i < bin.size(); ++i) {
        result[i] = std::sqrt(outside[i]) - std::sqrt(inside[i]);
    }
}


/* Mix two signed distance fields into a binary mask at parameter t ∈ [0,1].
 *
 * (du, dv) is the centroid offset of field 2 relative to field 1, in pixels; pass (0,0)
 * for a plain blend. Shifting both fields onto the interpolated centroid before mixing
 * is what keeps a laterally drifting shape from pinching — and, once the two shapes stop
 * overlapping at all, from vanishing entirely. The shifts vanish at t=0 and t=1, so the
 * key slices always reproduce exactly. */
inline void blendSigned(const std::vector<float> & d1, const std::vector<float> & d2, const int w, const int h,
                        const float t, const float du, const float dv, std::vector<std::uint8_t> & out) {
    out.assign(static_cast<std::size_t>(w) * h, 0);
    const auto shift1u = static_cast<int>(std::lround(-t * du));
    const auto shift1v = static_cast<int>(std::lround(-t * dv));
    const auto shift2u = static_cast<int>(std::lround((1.f - t) * du));
    const auto shift2v = static_cast<int>(std::lround((1.f - t) * dv));

    // sampling outside the grid means "far outside the shape", which is what the padding
    // around the union bounding box already represents
    constexpr float FAR = 1e20f;
    const auto sample = [&](const std::vector<float> & d, const int u, const int v){
        return (u < 0 || v < 0 || u >= w || v >= h) ? FAR : d[static_cast<std::size_t>(v) * w + u];
    };
    for (int v = 0; v < h; ++v) {
        for (int u = 0; u < w; ++u) {
            const auto a = sample(d1, u + shift1u, v + shift1v);
            const auto b = sample(d2, u + shift2u, v + shift2v);
            out[static_cast<std::size_t>(v) * w + u] = ((1.f - t) * a + t * b) <= 0.f ? 1 : 0;
        }
    }
}

/* blendSigned() over the rectangle [u0, u1) × [v0, v1) of the grid only, into a mask of
 * (u1 − u0) × (v1 − v0). Pixel for pixel the same as cropping a full blendSigned(), which
 * tests/distancetransform_test.cpp checks. For writing one supercube's worth of a slice at
 * a time without blending the whole slice once per supercube. The rectangle is clamped to
 * the grid; `out` is left empty when nothing of it is inside. */
inline void blendSignedRect(const std::vector<float> & d1, const std::vector<float> & d2, const int w, const int h,
                            const float t, const float du, const float dv,
                            int u0, int v0, int u1, int v1, std::vector<std::uint8_t> & out) {
    u0 = std::max(0, u0); v0 = std::max(0, v0);
    u1 = std::min(w, u1); v1 = std::min(h, v1);
    out.clear();
    if (u1 <= u0 || v1 <= v0) {
        return;
    }
    const auto rw = u1 - u0;
    out.assign(static_cast<std::size_t>(rw) * (v1 - v0), 0);
    const auto shift1u = static_cast<int>(std::lround(-t * du));
    const auto shift1v = static_cast<int>(std::lround(-t * dv));
    const auto shift2u = static_cast<int>(std::lround((1.f - t) * du));
    const auto shift2v = static_cast<int>(std::lround((1.f - t) * dv));
    constexpr float FAR = 1e20f;
    const auto sample = [&](const std::vector<float> & d, const int u, const int v){
        return (u < 0 || v < 0 || u >= w || v >= h) ? FAR : d[static_cast<std::size_t>(v) * w + u];
    };
    for (int v = v0; v < v1; ++v) {
        for (int u = u0; u < u1; ++u) {
            const auto a = sample(d1, u + shift1u, v + shift1v);
            const auto b = sample(d2, u + shift2u, v + shift2v);
            out[static_cast<std::size_t>(v - v0) * rw + (u - u0)] = ((1.f - t) * a + t * b) <= 0.f ? 1 : 0;
        }
    }
}

/* The exact squared distance from each voxel to the nearest site, in 3D.
 *
 * For the neck cut (skeletonwatershed.h), whose flood order is the order of these values,
 * so they have to be exact rather than close: a value off by a rounding error reorders
 * voxels that should tie, and the cut moves.
 *
 * `f` holds 0 at a site and +infinity elsewhere, x fastest, and gets the squared distances
 * back. `wx`, `wy`, `wz` are the squared spacings; with all three 1 every value is an exact
 * integer, as long as it stays under 2^24 — a depth of 4096 voxels, far more than any
 * object reaches.
 *
 * Unlike dt1d() above, a sample that is not a site is skipped instead of entering the
 * envelope as a huge finite number: a line with no site at all stays at infinity, and no
 * INF − INF ever reaches the arithmetic. The lines are computed in double precision. */
inline void dt1dSites(const double * f, double * d, int * v, double * z, const int n, const double w) {
    int k = -1;
    for (int q = 0; q < n; ++q) {
        if (!std::isfinite(f[q])) {
            continue;
        }
        if (k < 0) {
            k = 0;
            v[0] = q;
            z[0] = -std::numeric_limits<double>::infinity();
            z[1] = std::numeric_limits<double>::infinity();
            continue;
        }
        const auto meet = [&](const int p){
            return ((f[q] + w * q * q) - (f[p] + w * p * p)) / (2.0 * w * (q - p));
        };
        auto s = meet(v[k]);
        while (s <= z[k]) {
            --k;
            s = meet(v[k]);
        }
        ++k;
        v[k] = q;
        z[k] = s;
        z[k + 1] = std::numeric_limits<double>::infinity();
    }
    if (k < 0) {
        std::fill(d, d + n, std::numeric_limits<double>::infinity());
        return;
    }
    k = 0;
    for (int q = 0; q < n; ++q) {
        while (z[k + 1] < q) {
            ++k;
        }
        const double t = q - v[k];
        d[q] = w * t * t + f[v[k]];
    }
}

inline void squaredEdt3d(std::vector<float> & f, const int nx, const int ny, const int nz,
                         const double wx, const double wy, const double wz) {
    const auto maxDim = std::max(nx, std::max(ny, nz));
    std::vector<double> in(maxDim), out(maxDim), z(maxDim + 1);
    std::vector<int> v(maxDim);
    const std::size_t sy = static_cast<std::size_t>(nx);
    const std::size_t sz = sy * static_cast<std::size_t>(ny);
    const auto pass = [&](const int n, const std::size_t stride, const double w, const std::size_t start){
        for (int i = 0; i < n; ++i) {
            in[i] = f[start + i * stride];
        }
        dt1dSites(in.data(), out.data(), v.data(), z.data(), n, w);
        for (int i = 0; i < n; ++i) {
            f[start + i * stride] = static_cast<float>(out[i]);
        }
    };
    for (int zz = 0; zz < nz; ++zz) {
        for (int yy = 0; yy < ny; ++yy) {
            pass(nx, 1, wx, zz * sz + yy * sy);
        }
    }
    for (int zz = 0; zz < nz; ++zz) {
        for (int xx = 0; xx < nx; ++xx) {
            pass(ny, sy, wy, zz * sz + xx);
        }
    }
    for (int yy = 0; yy < ny; ++yy) {
        for (int xx = 0; xx < nx; ++xx) {
            pass(nz, sz, wz, yy * sy + xx);
        }
    }
}

/* Centroid of a binary mask, in pixel coordinates. Returns false for an empty mask. */
inline bool maskCentroid(const std::vector<std::uint8_t> & bin, const int w, float & cu, float & cv) {
    double su{0}, sv{0};
    std::size_t n{0};
    for (std::size_t i = 0; i < bin.size(); ++i) {
        if (bin[i] != 0) {
            su += static_cast<double>(i % w);
            sv += static_cast<double>(i / w);
            ++n;
        }
    }
    cu = n != 0 ? static_cast<float>(su / n) : 0.f;
    cv = n != 0 ? static_cast<float>(sv / n) : 0.f;
    return n != 0;
}
}
