// gles2_headers.h — platform OpenGL / OpenGL ES entry points for the renderer.
//
// - macOS Desktop GL (ARTC_USE_DESKTOP_GL): OpenGL 4.1 Core (<OpenGL/gl3.h> +
//   <OpenGL/gl3ext.h>), exposing standard core entry points (FBOs, VAOs,
//   samplers, UBOs, MRT, R8/RED textures) directly without EXT suffixes.
// - iOS / explicit GLES3 builds: OpenGL ES 3.0 headers.
// - Android / ANGLE GLES2 builds: <GLES2/gl2.h>, with missing Core/ES3 enum
//   constants defined so guarded branches compile cleanly without linking
//   GLES3-only symbols.
#pragma once

#if defined(ARTC_USE_DESKTOP_GL)
#if defined(__APPLE__)
#ifndef GL_SILENCE_DEPRECATION
#define GL_SILENCE_DEPRECATION 1
#endif
#include <OpenGL/gl3.h>
#include <OpenGL/gl3ext.h>
#else
#ifndef GL_GLEXT_PROTOTYPES
#define GL_GLEXT_PROTOTYPES 1
#endif
#include <GL/gl.h>
#include <GL/glext.h>
#endif

#ifndef ARTC_GL_HAS_CORE_FUNCS
#define ARTC_GL_HAS_CORE_FUNCS 1
#endif

// Kept only for runtime fallback branches if an external host binds a legacy
// desktop GL 2.1 context; Core Profile 4.1 selects GL_R8 / GL_RED via GlCaps.
#ifndef GL_LUMINANCE
#define GL_LUMINANCE 0x1909
#endif

#else // OpenGL ES (Android / iOS / ANGLE)

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#if defined(__APPLE__) && TARGET_OS_IPHONE && !defined(__ANDROID__)
#include <OpenGLES/ES3/gl.h>
#ifndef ARTC_GL_HAS_CORE_FUNCS
#define ARTC_GL_HAS_CORE_FUNCS 1
#endif
#elif defined(ARTC_HAS_GLES3)
#include <GLES3/gl3.h>
#ifndef ARTC_GL_HAS_CORE_FUNCS
#define ARTC_GL_HAS_CORE_FUNCS 1
#endif
#else
#include <GLES2/gl2.h>
#ifndef ARTC_GL_HAS_CORE_FUNCS
#define ARTC_GL_HAS_CORE_FUNCS 0
#endif
#endif

#endif // ARTC_USE_DESKTOP_GL

// Ensure Core / ES3 enum constants are always visible for guarded branches.
#ifndef GL_RED
#define GL_RED 0x1903
#endif
#ifndef GL_R8
#define GL_R8 0x8229
#endif
#ifndef GL_UNPACK_ROW_LENGTH
#define GL_UNPACK_ROW_LENGTH 0x0CF2
#endif
#ifndef GL_UNIFORM_BUFFER
#define GL_UNIFORM_BUFFER 0x8A11
#endif
#ifndef GL_INVALID_INDEX
#define GL_INVALID_INDEX 0xFFFFFFFFu
#endif
#ifndef GL_MAX_COLOR_ATTACHMENTS
#define GL_MAX_COLOR_ATTACHMENTS 0x8CDF
#endif
#ifndef GL_COLOR_ATTACHMENT0
#define GL_COLOR_ATTACHMENT0 0x8CE0
#endif
#ifndef GL_COLOR_ATTACHMENT1
#define GL_COLOR_ATTACHMENT1 0x8CE1
#endif
#ifndef GL_COLOR_ATTACHMENT2
#define GL_COLOR_ATTACHMENT2 0x8CE2
#endif
#ifndef GL_COLOR_ATTACHMENT3
#define GL_COLOR_ATTACHMENT3 0x8CE3
#endif
#ifndef GL_CLAMP_TO_BORDER
#define GL_CLAMP_TO_BORDER 0x812D
#endif
#ifndef GL_TEXTURE_BORDER_COLOR
#define GL_TEXTURE_BORDER_COLOR 0x1004
#endif
#ifndef GL_CONTEXT_PROFILE_MASK
#define GL_CONTEXT_PROFILE_MASK 0x9126
#endif
#ifndef GL_CONTEXT_CORE_PROFILE_BIT
#define GL_CONTEXT_CORE_PROFILE_BIT 0x00000001
#endif
