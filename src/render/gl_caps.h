// gl_caps.h — runtime OpenGL / OpenGL ES capability profile (GL-header-free).
#pragma once

namespace artc {

struct GlCaps {
    bool is_core_profile = false;
    bool is_es3 = false;
    bool has_sampler_objects = false;
    bool has_ubo = false;
    bool has_mrt = false;
    bool has_texture_lod_fs = false;
    bool has_texel_fetch = false;
    int max_color_attachments = 1;
    int max_texture_units = 8;
    int glsl_version = 100; // 410 (GL 4.1 Core), 300 (GLES 3.0), 120 (legacy GL 2.1), 100 (GLES 2.0)

    bool UsesModernGlsl() const {
        return is_core_profile || is_es3 || glsl_version >= 300;
    }
    bool UsesRedSingleChannel() const {
        return is_core_profile || is_es3;
    }
    bool RequiresVao() const {
        return is_core_profile;
    }
    bool SupportsVao() const {
        return is_core_profile || is_es3;
    }

    static GlCaps DesktopCore41() {
        GlCaps c;
        c.is_core_profile = true;
        c.is_es3 = false;
        c.has_sampler_objects = true;
        c.has_ubo = true;
        c.has_mrt = true;
        c.has_texture_lod_fs = true;
        c.has_texel_fetch = true;
        c.max_color_attachments = 8;
        c.max_texture_units = 16;
        c.glsl_version = 410;
        return c;
    }

    static GlCaps Gles3() {
        GlCaps c;
        c.is_core_profile = false;
        c.is_es3 = true;
        c.has_sampler_objects = true;
        c.has_ubo = true;
        c.has_mrt = true;
        c.has_texture_lod_fs = true;
        c.has_texel_fetch = true;
        c.max_color_attachments = 4;
        c.max_texture_units = 16;
        c.glsl_version = 300;
        return c;
    }

    static GlCaps Gles2() {
        GlCaps c;
        c.is_core_profile = false;
        c.is_es3 = false;
        c.has_sampler_objects = false;
        c.has_ubo = false;
        c.has_mrt = false;
        c.has_texture_lod_fs = false;
        c.has_texel_fetch = false;
        c.max_color_attachments = 1;
        c.max_texture_units = 8;
        c.glsl_version = 100;
        return c;
    }

    static GlCaps DefaultForBuild() {
#if defined(ARTC_USE_DESKTOP_GL)
        return DesktopCore41();
#else
        return Gles2();
#endif
    }

    // Query capabilities from the currently bound GL/GLES context.
    // Returns Gles2() in headless builds or when no context is current.
    static GlCaps Detect();
    static GlCaps QueryCurrent() { return Detect(); }
};

// Standalone helper for callers that operate without a Compositor instance.
GlCaps QueryGlCaps();

} // namespace artc
