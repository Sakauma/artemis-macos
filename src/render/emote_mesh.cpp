#include "render/emote_mesh.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <mutex>

namespace artc {
namespace {

std::pair<float, float> Lerp(std::pair<float, float> a, std::pair<float, float> b, float t) {
    return {a.first + (b.first - a.first) * t, a.second + (b.second - a.second) * t};
}

std::array<float, 4> CubicBasis(float value, bool clamp_domain) {
    const float x = clamp_domain ? std::clamp(value, 0.0f, 1.0f) : value;
    const float inv = 1.0f - x;
    return std::array<float, 4>{inv * inv * inv, 3 * inv * inv * x, 3 * inv * x * x, x * x * x};
}

// Shared 4x4 cubic Bernstein evaluation from precomputed 1D basis vectors.
// Kept out-of-line/non-cloned so single-point SampleMeshPatch and grid-sampling
// BuildDeformedGrid / BuildWarpedMesh always execute the exact same FP
// instruction sequence (no divergent FMA contraction or outer-loop vectorization
// rounding differences under GCC/Clang -O3).
#if defined(__GNUC__) && !defined(__clang__)
#if defined(__has_attribute) && __has_attribute(noipa)
__attribute__((noipa))
#else
__attribute__((noinline, noclone))
#endif
#elif defined(__clang__)
__attribute__((noinline))
#elif defined(_MSC_VER)
__declspec(noinline)
#endif
std::pair<float, float> EvalBezierBasis(const float *p, const float *bx, const float *by) {
    float rx = 0, ry = 0;
    for (int y = 0; y < 4; ++y) {
        for (int x = 0; x < 4; ++x) {
            const float w = bx[x] * by[y];
            const size_t index = static_cast<size_t>((y * 4 + x) * 2);
            rx += p[index] * w;
            ry += p[index + 1] * w;
        }
    }
    return {rx, ry};
}

std::pair<float, float> BezierPatch(const std::vector<float> &p, float u, float v,
                                  bool clamp_domain = true) {
    const auto bx = CubicBasis(u, clamp_domain);
    const auto by = CubicBasis(v, clamp_domain);
    return EvalBezierBasis(p.data(), bx.data(), by.data());
}

struct CachedTopology {
    std::vector<uint32_t> indices;
    std::vector<float> uv;
};

void FillGridIndices(int side_out, std::vector<uint32_t> *out_indices) {
    out_indices->clear();
    out_indices->reserve(static_cast<size_t>(side_out - 1) * (side_out - 1) * 6);
    for (int j = 0; j < side_out - 1; ++j) {
        for (int i = 0; i < side_out - 1; ++i) {
            const uint32_t a = static_cast<uint32_t>(j * side_out + i);
            const uint32_t b = a + 1;
            const uint32_t c = a + static_cast<uint32_t>(side_out);
            const uint32_t d = c + 1;
            for (uint32_t v : {a, b, c, b, d, c}) out_indices->push_back(v);
        }
    }
}

const CachedTopology *GetCachedTopology(int side_out) {
    if (side_out < 2 || side_out > kEmoteMeshCachedTopologyMaxSide) return nullptr;
    static std::array<std::once_flag, kEmoteMeshCachedTopologyMaxSide + 1> flags;
    static std::array<CachedTopology, kEmoteMeshCachedTopologyMaxSide + 1> table;
    const size_t slot = static_cast<size_t>(side_out);
    std::call_once(flags[slot], [side_out, slot]() {
        auto &entry = table[slot];
        FillGridIndices(side_out, &entry.indices);
        entry.uv.reserve(static_cast<size_t>(side_out) * side_out * 2);
        for (int j = 0; j < side_out; ++j) {
            const float fv = static_cast<float>(j) / (side_out - 1);
            for (int i = 0; i < side_out; ++i) {
                entry.uv.push_back(static_cast<float>(i) / (side_out - 1));
                entry.uv.push_back(fv);
            }
        }
    });
    return &table[slot];
}

// Assumes `points` and `side` were already validated via ParseMeshPatch and
// `side_out >= 2`. Writes `side_out * side_out * 2` floats into `out_xy`.
void SampleDeformedGridVertices(const std::vector<float> &points, int side, int side_out,
                                float *out_xy, EmoteMeshScratch *scratch) {
    if (side == 4) {
        float stack_basis[kEmoteMeshCachedTopologyMaxSide * 4];
        std::vector<float> local_basis;
        float *basis_ptr = nullptr;
        if (side_out <= kEmoteMeshCachedTopologyMaxSide) {
            basis_ptr = stack_basis;
        } else if (scratch) {
            scratch->basis.resize(static_cast<size_t>(side_out) * 4);
            basis_ptr = scratch->basis.data();
        } else {
            local_basis.resize(static_cast<size_t>(side_out) * 4);
            basis_ptr = local_basis.data();
        }
        for (int k = 0; k < side_out; ++k) {
            const auto b = CubicBasis(static_cast<float>(k) / (side_out - 1), true);
            const size_t off = static_cast<size_t>(k) * 4;
            basis_ptr[off + 0] = b[0];
            basis_ptr[off + 1] = b[1];
            basis_ptr[off + 2] = b[2];
            basis_ptr[off + 3] = b[3];
        }
        const float *p = points.data();
        float *dst = out_xy;
        for (int j = 0; j < side_out; ++j) {
            const float *by = basis_ptr + static_cast<size_t>(j) * 4;
            for (int i = 0; i < side_out; ++i) {
                const float *bx = basis_ptr + static_cast<size_t>(i) * 4;
                const auto r = EvalBezierBasis(p, bx, by);
                *dst++ = r.first;
                *dst++ = r.second;
            }
        }
        return;
    }

    auto axis = [side](float value) {
        const float scaled = std::clamp(value, 0.0f, 1.0f) * static_cast<float>(side - 1);
        const int cell = std::min(static_cast<int>(std::floor(scaled)), side - 2);
        return std::pair<int, float>{cell, scaled - static_cast<float>(cell)};
    };
    auto point = [&](int x, int y) {
        const size_t index = static_cast<size_t>((y * side + x) * 2);
        return std::pair<float, float>{points[index], points[index + 1]};
    };
    float *dst = out_xy;
    for (int j = 0; j < side_out; ++j) {
        const float v = static_cast<float>(j) / (side_out - 1);
        const auto [y, ty] = axis(v);
        for (int i = 0; i < side_out; ++i) {
            const float u = static_cast<float>(i) / (side_out - 1);
            const auto [x, tx] = axis(u);
            const auto top = Lerp(point(x, y), point(x + 1, y), tx);
            const auto bottom = Lerp(point(x, y + 1), point(x + 1, y + 1), tx);
            const auto r = Lerp(top, bottom, ty);
            *dst++ = r.first;
            *dst++ = r.second;
        }
    }
}

} // namespace

const std::vector<uint32_t> &CachedDeformedGridIndices(int side_out) {
    static const std::vector<uint32_t> kEmpty;
    const CachedTopology *topo = GetCachedTopology(side_out);
    return topo ? topo->indices : kEmpty;
}

bool ParseMeshPatch(const std::vector<float> &points, int *side) {
    if (points.empty() || (points.size() % 2) != 0) return false;
    const size_t count = points.size() / 2;
    const int s = static_cast<int>(std::sqrt(static_cast<double>(count)));
    if (s < 2 || static_cast<size_t>(s) * static_cast<size_t>(s) != count) return false;
    if (side) *side = s;
    return true;
}

bool SampleMeshPatch(const std::vector<float> &points, int side, float u, float v,
                     float *out_xy) {
    int parsed = 0;
    if (!ParseMeshPatch(points, &parsed) || side != parsed || side < 2) return false;
    if (side == 4) {
        const auto r = BezierPatch(points, u, v);
        out_xy[0] = r.first;
        out_xy[1] = r.second;
        return true;
    }
    auto axis = [side](float value) {
        const float scaled = std::clamp(value, 0.0f, 1.0f) * static_cast<float>(side - 1);
        const int cell = std::min(static_cast<int>(std::floor(scaled)), side - 2);
        return std::pair<int, float>{cell, scaled - static_cast<float>(cell)};
    };
    auto point = [&](int x, int y) {
        const size_t index = static_cast<size_t>((y * side + x) * 2);
        return std::pair<float, float>{points[index], points[index + 1]};
    };
    const auto [x, tx] = axis(u);
    const auto [y, ty] = axis(v);
    const auto top = Lerp(point(x, y), point(x + 1, y), tx);
    const auto bottom = Lerp(point(x, y + 1), point(x + 1, y + 1), tx);
    const auto r = Lerp(top, bottom, ty);
    out_xy[0] = r.first;
    out_xy[1] = r.second;
    return true;
}

bool BuildDeformedGrid(const std::vector<float> &points, int side, int side_out,
                       std::vector<float> *out_xy, std::vector<uint32_t> *out_indices,
                       EmoteMeshScratch *scratch) {
    if (!out_xy || !out_indices || side_out < 2) return false;
    out_xy->clear();
    out_indices->clear();
    int parsed = 0;
    if (!ParseMeshPatch(points, &parsed) || side != parsed || side < 2) return false;

    const size_t xy_count = static_cast<size_t>(side_out) * static_cast<size_t>(side_out) * 2;
    out_xy->resize(xy_count);
    SampleDeformedGridVertices(points, side, side_out, out_xy->data(), scratch);

    if (const CachedTopology *topo = GetCachedTopology(side_out)) {
        out_indices->assign(topo->indices.begin(), topo->indices.end());
    } else {
        FillGridIndices(side_out, out_indices);
    }
    return true;
}

bool BuildDeformedGrid(const std::vector<float> &points, int side, int side_out,
                       std::vector<float> *out_xy, std::vector<uint32_t> *out_indices) {
    return BuildDeformedGrid(points, side, side_out, out_xy, out_indices, nullptr);
}

bool SampleCubicMeshPatchExtrapolated(const std::vector<float> &points, float u, float v,
                                    float *out_xy) {
    if (!out_xy || points.size() != 32 || !std::isfinite(u) || !std::isfinite(v) ||
        !std::all_of(points.begin(), points.end(), [](float p) { return std::isfinite(p); }))
        return false;
    const auto result = BezierPatch(points, u, v, false);
    if (!std::isfinite(result.first) || !std::isfinite(result.second)) return false;
    out_xy[0] = result.first;
    out_xy[1] = result.second;
    return true;
}

bool BuildWarpedMesh(const std::vector<float> &points, int side, int side_out,
                     std::vector<float> *out_xyuv, EmoteMeshScratch *scratch) {
    if (!out_xyuv || side_out < 2) return false;
    int parsed = 0;
    if (!ParseMeshPatch(points, &parsed) || side != parsed || side < 2) return false;

    const size_t xy_count = static_cast<size_t>(side_out) * static_cast<size_t>(side_out) * 2;
    float stack_xy[kEmoteMeshCachedTopologyMaxSide * kEmoteMeshCachedTopologyMaxSide * 2];
    std::vector<float> local_xy;
    float *xy_ptr = nullptr;
    if (scratch && out_xyuv != &scratch->xy) {
        scratch->xy.resize(xy_count);
        xy_ptr = scratch->xy.data();
    } else if (side_out <= kEmoteMeshCachedTopologyMaxSide) {
        xy_ptr = stack_xy;
    } else {
        local_xy.resize(xy_count);
        xy_ptr = local_xy.data();
    }

    SampleDeformedGridVertices(points, side, side_out, xy_ptr, scratch);

    if (const CachedTopology *topo = GetCachedTopology(side_out)) {
        const size_t num_indices = topo->indices.size();
        out_xyuv->resize(num_indices * 4);
        float *dst = out_xyuv->data();
        const uint32_t *idx_ptr = topo->indices.data();
        const float *uv_ptr = topo->uv.data();
        for (size_t k = 0; k < num_indices; ++k) {
            const size_t vi = static_cast<size_t>(idx_ptr[k]) * 2;
            dst[0] = xy_ptr[vi];
            dst[1] = xy_ptr[vi + 1];
            dst[2] = uv_ptr[vi];
            dst[3] = uv_ptr[vi + 1];
            dst += 4;
        }
        return true;
    }

    std::vector<uint32_t> local_indices;
    std::vector<uint32_t> *indices_ptr = scratch ? &scratch->indices : &local_indices;
    FillGridIndices(side_out, indices_ptr);

    const size_t num_indices = indices_ptr->size();
    out_xyuv->resize(num_indices * 4);
    float *dst = out_xyuv->data();
    for (uint32_t v : *indices_ptr) {
        const int i = static_cast<int>(v % side_out);
        const int j = static_cast<int>(v / side_out);
        const size_t vi = static_cast<size_t>(v) * 2;
        dst[0] = xy_ptr[vi];
        dst[1] = xy_ptr[vi + 1];
        dst[2] = static_cast<float>(i) / (side_out - 1);
        dst[3] = static_cast<float>(j) / (side_out - 1);
        dst += 4;
    }
    return true;
}

bool BuildWarpedMesh(const std::vector<float> &points, int side, int side_out,
                     std::vector<float> *out_xyuv) {
    return BuildWarpedMesh(points, side, side_out, out_xyuv, nullptr);
}

} // namespace artc
