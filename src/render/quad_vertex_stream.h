// quad_vertex_stream.h — streaming VAO + dynamic VBO helper (GL-header-free).
//
// Satisfies OpenGL 4.1 Core Profile's mandatory VAO + VBO requirement (zero
// client-side vertex pointers) while preserving zero-regression GLES2 / legacy
// compatibility. Shared by Compositor and LayerShaders.
#pragma once
#include "render/gl_caps.h"
#include <cstddef>
#include <cstdint>

namespace artc {

class QuadVertexStream {
public:
    QuadVertexStream() = default;
    ~QuadVertexStream() = default; // Owner must call ReleaseGl() while GL context is current.

    QuadVertexStream(const QuadVertexStream &) = delete;
    QuadVertexStream &operator=(const QuadVertexStream &) = delete;

    // Create the streaming VBO (and VAO when caps.SupportsVao()).
    bool Init(const GlCaps &caps);
    void ReleaseGl();

    bool Ready() const { return vbo_ != 0; }
    uint32_t Vao() const { return vao_; }
    uint32_t Vbo() const { return vbo_; }

    // Upload `vertex_count * 4` interleaved floats (x, y, u, v) and issue
    // glDrawArrays(mode, 0, vertex_count). If `a_opacity >= 0`, disables the
    // opacity attribute array inside the bound VAO and sets constant 1.0f.
    void DrawPosUv(uint32_t mode, const float *xyuv, size_t vertex_count,
                   int a_pos, int a_uv, int a_opacity = -1);

    // Upload `vertex_count * 5` interleaved floats (x, y, u, v, opacity) and
    // issue glDrawArrays(mode, 0, vertex_count).
    void DrawPosUvOpacity(uint32_t mode, const float *xyuvo, size_t vertex_count,
                          int a_pos, int a_uv, int a_opacity);

    // Convenience for a 4-vertex GL_TRIANGLE_STRIP quad (16 floats: x,y,u,v).
    void DrawQuad(const float xyuv[16], int a_pos, int a_uv, int a_opacity = -1);

    // Convenience for a fullscreen NDC quad ([-1,1]x[-1,1], UV [0,1]x[0,1]).
    void DrawFullscreenQuad(int a_pos = 0, int a_uv = 1, int a_opacity = 2);

private:
    void Upload(const float *data, size_t byte_size);
    void BindVao() const;
    void UnbindVao() const;

    uint32_t vao_ = 0;
    uint32_t vbo_ = 0;
    bool use_vao_ = false;
};

} // namespace artc
