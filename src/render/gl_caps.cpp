#include "render/gl_caps.h"

#if defined(__ANDROID__) && !defined(ARTC_HAS_GLES) && !defined(ARTC_HEADLESS)
#define ARTC_HAS_GLES 1
#endif

#if defined(ARTC_HAS_GLES)
#include "render/gles2_headers.h"
#include <algorithm>
#include <cctype>
#include <cstring>
#endif

namespace artc {

#if defined(ARTC_HAS_GLES)
namespace {

bool ParseMajorMinor(const char *str, int &major, int &minor) {
    if (!str) return false;
    const char *p = str;
    while (*p && !std::isdigit(static_cast<unsigned char>(*p))) ++p;
    if (!*p) return false;
    int maj = 0;
    while (*p && std::isdigit(static_cast<unsigned char>(*p))) {
        maj = maj * 10 + (*p - '0');
        ++p;
    }
    int min = 0;
    if (*p == '.') {
        ++p;
        while (*p && std::isdigit(static_cast<unsigned char>(*p))) {
            min = min * 10 + (*p - '0');
            ++p;
        }
    }
    major = maj;
    minor = min;
    return true;
}

int ParseGlslVersionNumber(const char *str) {
    int maj = 0, min = 0;
    if (!ParseMajorMinor(str, maj, min)) return 0;
    if (min < 10) min *= 10;
    return maj * 100 + min;
}

} // namespace

GlCaps GlCaps::Detect() {
    GlCaps caps = Gles2();
    const char *ver_str = reinterpret_cast<const char *>(glGetString(GL_VERSION));
    if (!ver_str || !*ver_str) return caps;

    const char *es_pos = std::strstr(ver_str, "OpenGL ES");
    const bool is_es = (es_pos != nullptr);
    int major = 0, minor = 0;
    ParseMajorMinor(is_es ? (es_pos + 9) : ver_str, major, minor);

    GLint max_units = 0;
    glGetIntegerv(GL_MAX_TEXTURE_IMAGE_UNITS, &max_units);
    if (glGetError() == GL_NO_ERROR && max_units > 0) {
        caps.max_texture_units = max_units;
    }

    if (!is_es) {
        if (major > 3 || (major == 3 && minor >= 2)) {
            GLint profile_mask = 0;
            glGetIntegerv(GL_CONTEXT_PROFILE_MASK, &profile_mask);
            const GLenum prof_err = glGetError();
            caps.is_core_profile =
                (prof_err != GL_NO_ERROR) ? true
                                          : ((profile_mask & GL_CONTEXT_CORE_PROFILE_BIT) != 0 ||
                                             major >= 3);
            caps.is_es3 = false;
            caps.has_ubo = true;
            caps.has_mrt = true;
            caps.has_texture_lod_fs = true;
            caps.has_texel_fetch = true;
            caps.has_sampler_objects = (major > 3 || (major == 3 && minor >= 3));

            const char *sl_str =
                reinterpret_cast<const char *>(glGetString(GL_SHADING_LANGUAGE_VERSION));
            int sl_ver = ParseGlslVersionNumber(sl_str);
            if (sl_ver <= 0) {
                if (major > 4 || (major == 4 && minor >= 1)) sl_ver = 410;
                else if (major == 4) sl_ver = 400;
                else if (major == 3 && minor >= 3) sl_ver = 330;
                else sl_ver = 150;
            }
            if (sl_ver > 410) sl_ver = 410;
            caps.glsl_version = sl_ver;

            GLint max_ca = 1;
            glGetIntegerv(GL_MAX_COLOR_ATTACHMENTS, &max_ca);
            if (glGetError() == GL_NO_ERROR && max_ca > 0) {
                caps.max_color_attachments = max_ca;
            }
        } else {
            // Legacy desktop OpenGL (e.g. 2.1 compatibility context).
            caps.is_core_profile = false;
            caps.is_es3 = false;
            caps.glsl_version = 120;
            caps.max_color_attachments = 1;
        }
    } else if (major >= 3) {
#if ARTC_GL_HAS_CORE_FUNCS
        caps.is_core_profile = false;
        caps.is_es3 = true;
        caps.has_sampler_objects = true;
        caps.has_ubo = true;
        caps.has_mrt = true;
        caps.has_texture_lod_fs = true;
        caps.has_texel_fetch = true;
        caps.glsl_version = 300;

        GLint max_ca = 1;
        glGetIntegerv(GL_MAX_COLOR_ATTACHMENTS, &max_ca);
        if (glGetError() == GL_NO_ERROR && max_ca > 0) {
            caps.max_color_attachments = max_ca;
        }
#else
        // Built against GLES2-only headers/libs (no ES3 entry points linked):
        // stay on the GLES 2.0 / GLSL 100 path.
        caps.is_core_profile = false;
        caps.is_es3 = false;
        caps.glsl_version = 100;
        caps.max_color_attachments = 1;
#endif
    } else {
        caps.is_core_profile = false;
        caps.is_es3 = false;
        caps.glsl_version = 100;
        caps.max_color_attachments = 1;
    }

    return caps;
}

#else

GlCaps GlCaps::Detect() {
    return Gles2();
}

#endif

GlCaps QueryGlCaps() {
    return GlCaps::Detect();
}

} // namespace artc
