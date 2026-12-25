#include "render/quad_vertex_stream.h"

#if defined(__ANDROID__) && !defined(ARTC_HAS_GLES) && !defined(ARTC_HEADLESS)
#define ARTC_HAS_GLES 1
#endif

#if defined(ARTC_HAS_GLES)
#include "render/gles2_headers.h"
#endif

namespace artc {

#if defined(ARTC_HAS_GLES)

bool QuadVertexStream::Init(const GlCaps &caps) {
    if (vbo_) {
#if ARTC_GL_HAS_CORE_FUNCS
        if (caps.SupportsVao() && !vao_) {
            glGenVertexArrays(1, &vao_);
            use_vao_ = (vao_ != 0);
        }
#endif
        return true;
    }

#if ARTC_GL_HAS_CORE_FUNCS
    use_vao_ = caps.SupportsVao();
    if (use_vao_) {
        glGenVertexArrays(1, &vao_);
        if (!vao_) {
            use_vao_ = false;
            return false;
        }
    }
#else
    (void)caps;
    use_vao_ = false;
#endif

    glGenBuffers(1, &vbo_);
    if (!vbo_) {
        ReleaseGl();
        return false;
    }
    return true;
}

void QuadVertexStream::ReleaseGl() {
    if (vbo_) {
        glDeleteBuffers(1, &vbo_);
        vbo_ = 0;
    }
#if ARTC_GL_HAS_CORE_FUNCS
    if (vao_) {
        glDeleteVertexArrays(1, &vao_);
        vao_ = 0;
    }
#else
    vao_ = 0;
#endif
    use_vao_ = false;
}

void QuadVertexStream::BindVao() const {
#if ARTC_GL_HAS_CORE_FUNCS
    if (use_vao_ && vao_) {
        glBindVertexArray(vao_);
    }
#endif
}

void QuadVertexStream::UnbindVao() const {
#if ARTC_GL_HAS_CORE_FUNCS
    if (use_vao_ && vao_) {
        glBindVertexArray(0);
    }
#endif
}

void QuadVertexStream::Upload(const float *data, size_t byte_size) {
    glBindBuffer(GL_ARRAY_BUFFER, vbo_);
    // Re-specify with GL_STREAM_DRAW (buffer orphaning) to avoid GPU stalls on
    // consecutive streaming draws while keeping allocation tightly bounded.
    glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(byte_size), data, GL_STREAM_DRAW);
}

void QuadVertexStream::DrawPosUv(uint32_t mode, const float *xyuv, size_t vertex_count,
                                 int a_pos, int a_uv, int a_opacity) {
    if (!xyuv || vertex_count == 0 || a_pos < 0 || a_uv < 0) return;
    if (!vbo_ && !Init(QueryGlCaps())) return;

    BindVao();
    Upload(xyuv, vertex_count * 4u * sizeof(float));

    if (a_opacity >= 0) {
        glDisableVertexAttribArray(static_cast<GLuint>(a_opacity));
        glVertexAttrib1f(static_cast<GLuint>(a_opacity), 1.0f);
    }
    glEnableVertexAttribArray(static_cast<GLuint>(a_pos));
    glVertexAttribPointer(static_cast<GLuint>(a_pos), 2, GL_FLOAT, GL_FALSE,
                          static_cast<GLsizei>(4u * sizeof(float)),
                          reinterpret_cast<const void *>(0));
    glEnableVertexAttribArray(static_cast<GLuint>(a_uv));
    glVertexAttribPointer(static_cast<GLuint>(a_uv), 2, GL_FLOAT, GL_FALSE,
                          static_cast<GLsizei>(4u * sizeof(float)),
                          reinterpret_cast<const void *>(2u * sizeof(float)));

    glDrawArrays(static_cast<GLenum>(mode), 0, static_cast<GLsizei>(vertex_count));

    glDisableVertexAttribArray(static_cast<GLuint>(a_pos));
    glDisableVertexAttribArray(static_cast<GLuint>(a_uv));
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    UnbindVao();
}

void QuadVertexStream::DrawPosUvOpacity(uint32_t mode, const float *xyuvo, size_t vertex_count,
                                        int a_pos, int a_uv, int a_opacity) {
    if (!xyuvo || vertex_count == 0 || a_pos < 0 || a_uv < 0) return;
    if (!vbo_ && !Init(QueryGlCaps())) return;

    BindVao();
    Upload(xyuvo, vertex_count * 5u * sizeof(float));

    glEnableVertexAttribArray(static_cast<GLuint>(a_pos));
    glVertexAttribPointer(static_cast<GLuint>(a_pos), 2, GL_FLOAT, GL_FALSE,
                          static_cast<GLsizei>(5u * sizeof(float)),
                          reinterpret_cast<const void *>(0));
    glEnableVertexAttribArray(static_cast<GLuint>(a_uv));
    glVertexAttribPointer(static_cast<GLuint>(a_uv), 2, GL_FLOAT, GL_FALSE,
                          static_cast<GLsizei>(5u * sizeof(float)),
                          reinterpret_cast<const void *>(2u * sizeof(float)));
    if (a_opacity >= 0) {
        glEnableVertexAttribArray(static_cast<GLuint>(a_opacity));
        glVertexAttribPointer(static_cast<GLuint>(a_opacity), 1, GL_FLOAT, GL_FALSE,
                              static_cast<GLsizei>(5u * sizeof(float)),
                              reinterpret_cast<const void *>(4u * sizeof(float)));
    }

    glDrawArrays(static_cast<GLenum>(mode), 0, static_cast<GLsizei>(vertex_count));

    glDisableVertexAttribArray(static_cast<GLuint>(a_pos));
    glDisableVertexAttribArray(static_cast<GLuint>(a_uv));
    if (a_opacity >= 0) {
        glDisableVertexAttribArray(static_cast<GLuint>(a_opacity));
        glVertexAttrib1f(static_cast<GLuint>(a_opacity), 1.0f);
    }
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    UnbindVao();
}

void QuadVertexStream::DrawQuad(const float xyuv[16], int a_pos, int a_uv, int a_opacity) {
    DrawPosUv(GL_TRIANGLE_STRIP, xyuv, 4, a_pos, a_uv, a_opacity);
}

void QuadVertexStream::DrawFullscreenQuad(int a_pos, int a_uv, int a_opacity) {
    static constexpr float kQuad[16] = {
        -1.0f, -1.0f, 0.0f, 0.0f,
         1.0f, -1.0f, 1.0f, 0.0f,
        -1.0f,  1.0f, 0.0f, 1.0f,
         1.0f,  1.0f, 1.0f, 1.0f,
    };
    DrawPosUv(GL_TRIANGLE_STRIP, kQuad, 4, a_pos, a_uv, a_opacity);
}

#else

bool QuadVertexStream::Init(const GlCaps &) { return false; }
void QuadVertexStream::ReleaseGl() { vao_ = 0; vbo_ = 0; use_vao_ = false; }
void QuadVertexStream::Upload(const float *, size_t) {}
void QuadVertexStream::BindVao() const {}
void QuadVertexStream::UnbindVao() const {}
void QuadVertexStream::DrawPosUv(uint32_t, const float *, size_t, int, int, int) {}
void QuadVertexStream::DrawPosUvOpacity(uint32_t, const float *, size_t, int, int, int) {}
void QuadVertexStream::DrawQuad(const float[16], int, int, int) {}
void QuadVertexStream::DrawFullscreenQuad(int, int, int) {}

#endif

} // namespace artc
