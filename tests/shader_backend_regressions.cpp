#include "render/shader_compat.h"
#include <cstdlib>
#include <iostream>
#include <string>

static void Check(bool ok, const char *why) {
    if (!ok) {
        std::cerr << "FAIL: " << why << '\n';
        std::exit(1);
    }
}

int main() {
    // 1. Default 1-arg ShaderSourceForBackend() backward-compatible contract.
    {
        const std::string source =
            "#version 100\nprecision mediump float;\n"
            "varying highp vec2 uv;\nvoid main(){ gl_FragColor=vec4(1.0); }\n";
        const auto converted = artc::ShaderSourceForBackend(source);
#if defined(ARTC_USE_DESKTOP_GL)
        Check(converted.find("#version 410 core") != std::string::npos,
              "desktop backend upgrades #version 100 to #version 410 core");
        Check(converted.find("precision") == std::string::npos,
              "desktop backend strips precision statement");
        Check(converted.find("highp") == std::string::npos,
              "desktop backend strips precision qualifier");
        Check(converted.find("in vec2 uv;") != std::string::npos,
              "desktop backend converts fragment varying -> in");
        Check(converted.find("layout(location = 0) out vec4 artc_frag_color;") != std::string::npos,
              "desktop backend injects artc_frag_color output");
        Check(converted.find("artc_frag_color=vec4(1.0);") != std::string::npos,
              "desktop backend rewrites gl_FragColor -> artc_frag_color");
#else
        // Apple/Android builds using GLES2 retain GLSL ES 1.00 verbatim.
        Check(converted == source, "GLES2 backend retains GLSL ES 1.00 verbatim");
#endif
    }

    // 2. Explicit Desktop Core 4.1 vertex + fragment upgrade (texture2D/texture2DLod, no #version).
    {
        const auto core = artc::GlCaps::DesktopCore41();
        const std::string vs =
            "attribute vec2 a_pos;\nattribute vec2 a_uv;\nvarying vec2 v_uv;\n"
            "void main(){ gl_Position=vec4(a_pos,0.0,1.0); v_uv=a_uv; }\n";
        const auto vs_out = artc::ShaderSourceForBackend(vs, core, artc::ShaderStage::Vertex);
        Check(vs_out.rfind("#version 410 core\n", 0) == 0, "synthesizes #version 410 core for VS");
        Check(vs_out.find("in vec2 a_pos;") != std::string::npos, "VS attribute -> in");
        Check(vs_out.find("out vec2 v_uv;") != std::string::npos, "VS varying -> out");
        Check(vs_out.find("artc_frag_color") == std::string::npos,
              "VS never injects fragment output");

        const std::string fs =
            "#extension GL_EXT_shader_texture_lod : enable\n"
            "precision highp float;\n"
            "varying vec2 v_uv;\nuniform sampler2D s;\n"
            "void main(){\n"
            "  vec4 a = texture2D(s, v_uv);\n"
            "  vec4 b = texture2DLod(s, v_uv, 1.0);\n"
            "  gl_FragColor = a + b;\n"
            "}\n";
        const auto fs_out = artc::ShaderSourceForBackend(fs, core, artc::ShaderStage::Fragment);
        Check(fs_out.rfind("#version 410 core\n", 0) == 0, "synthesizes #version 410 core for FS");
        Check(fs_out.find("// #extension GL_EXT_shader_texture_lod") != std::string::npos,
              "comments out legacy GLES2 extension under Core 4.1");
        Check(fs_out.find("texture(s, v_uv)") != std::string::npos, "texture2D -> texture");
        Check(fs_out.find("textureLod(s, v_uv, 1.0)") != std::string::npos,
              "texture2DLod -> textureLod");
        Check(fs_out.find("artc_frag_color = a + b;") != std::string::npos,
              "gl_FragColor -> artc_frag_color");
    }

    // 3. Explicit GLES 3.0 upgrade: keeps precision (injects default float precision if missing).
    {
        const auto es3 = artc::GlCaps::Gles3();
        const std::string fs_no_prec =
            "varying vec2 v_uv;\nuniform sampler2D u_tex;\n"
            "void main(){ gl_FragColor = texture2D(u_tex, v_uv); }\n";
        const auto out = artc::ShaderSourceForBackend(fs_no_prec, es3, artc::ShaderStage::Fragment);
        Check(out.rfind("#version 300 es\n", 0) == 0, "ES3 emits #version 300 es");
        Check(out.find("precision highp float;") != std::string::npos,
              "ES3 FS injects default float precision when absent");
        Check(out.find("layout(location = 0) out vec4 artc_frag_color;") != std::string::npos,
              "ES3 FS injects artc_frag_color");
        Check(out.find("in vec2 v_uv;") != std::string::npos, "ES3 FS varying -> in");
        Check(out.find("texture(u_tex, v_uv)") != std::string::npos, "ES3 texture2D -> texture");

        const std::string fs_with_prec =
            "precision mediump float;\nvarying mediump vec2 v_uv;\n"
            "void main(){ gl_FragColor = vec4(v_uv, 0.0, 1.0); }\n";
        const auto out2 =
            artc::ShaderSourceForBackend(fs_with_prec, es3, artc::ShaderStage::Fragment);
        Check(out2.find("precision mediump float;") != std::string::npos,
              "ES3 preserves explicit precision statement");
        Check(out2.find("precision highp float;") == std::string::npos,
              "ES3 does not inject duplicate float precision");
        Check(out2.find("in mediump vec2 v_uv;") != std::string::npos,
              "ES3 preserves precision qualifiers");
    }

    // 4. Pass-through for already-modern GLSL 410 core and GLSL 300 es sources.
    {
        const std::string modern410 =
            "#version 410 core\nlayout(location = 0) out vec4 out_col;\n"
            "void main(){ out_col = vec4(1.0); }\n";
        Check(artc::ShaderSourceForBackend(modern410, artc::GlCaps::DesktopCore41(),
                                           artc::ShaderStage::Fragment) == modern410,
              "GLSL 410 core passes through untouched on Core 4.1");

        const std::string modern300 =
            "#version 300 es\nprecision highp float;\n"
            "layout(location = 0) out vec4 out_col;\n"
            "void main(){ out_col = vec4(1.0); }\n";
        Check(artc::ShaderSourceForBackend(modern300, artc::GlCaps::Gles3(),
                                           artc::ShaderStage::Fragment) == modern300,
              "GLSL 300 es passes through untouched on ES3");
    }

    // 5. Scope-aware scalar-to-vector assignment broadcast:
    //    must NEVER mis-rewrite a same-named scalar variable in another function,
    //    inner block, parameter, or for-loop!
    {
        const auto core = artc::GlCaps::DesktopCore41();
        const std::string scoped = R"(
precision mediump float;
vec4 global_v = 0.0;
struct Box { vec4 x; };
void firstFn() {
    vec4 x = 0.0;
    x = -1.5;
    vec2 a = 0.0, b = 1.0;
    a = 2.0;
}
void secondFn(float global_v) {
    float x = 0.0;
    x = 1.0;
    global_v = 3.0;
}
void main() {
    vec3 v = 0.0;
    {
        float v = 2.0;
        v = 3.0;
    }
    for (int v = 0; v < 2; ++v) v = 1;
    v = 4.0;
    v.x = 5.0;
    Box bx;
    bx.x = vec4(1.0);
    // vec4 comment_var = 0.0; comment_var = 1.0;
    gl_FragColor = vec4(v, 1.0);
}
)";
        const auto out = artc::ShaderSourceForBackend(scoped, core, artc::ShaderStage::Fragment);
        Check(out.find("vec4 global_v = vec4(0.0);") != std::string::npos,
              "global vec4 scalar initializer broadcast");
        Check(out.find("vec4 x = vec4(0.0);") != std::string::npos,
              "firstFn vec4 scalar initializer broadcast");
        Check(out.find("x = vec4(-1.5);") != std::string::npos,
              "firstFn signed scalar assignment broadcast");
        Check(out.find("vec2 a = vec2(0.0), b = vec2(1.0);") != std::string::npos,
              "multi-declarator vec2 scalar initializer broadcast");
        Check(out.find("a = vec2(2.0);") != std::string::npos,
              "firstFn vec2 scalar assignment broadcast");
        Check(out.find("float x = 0.0;\n    x = 1.0;") != std::string::npos,
              "secondFn scalar float x is NOT mis-rewritten from firstFn's vec4 x");
        Check(out.find("global_v = 3.0;") != std::string::npos,
              "function parameter float global_v shadows global vec4 global_v");
        Check(out.find("vec3 v = vec3(0.0);") != std::string::npos,
              "main vec3 v initializer broadcast");
        Check(out.find("float v = 2.0;\n        v = 3.0;") != std::string::npos,
              "inner block float v shadows outer vec3 v");
        Check(out.find("for (int v = 0; v < 2; ++v) v = 1;") != std::string::npos,
              "for-init int v shadows outer vec3 v for single-statement body");
        Check(out.find("v = vec3(4.0);") != std::string::npos,
              "outer vec3 v resumes after inner block and for-loop");
        Check(out.find("v.x = 5.0;") != std::string::npos,
              "swizzle assignment v.x = 5.0 is not wrapped");
        Check(out.find("// vec4 comment_var = 0.0; comment_var = 1.0;") != std::string::npos,
              "comments are preserved verbatim");
    }

    // 6. Wrapped game shader (#define main artc_game_main + #define macro body).
    {
        const auto core = artc::GlCaps::DesktopCore41();
        const std::string wrapped =
            "#define main artc_game_main\n"
            "#define SAMPLE(t,u) texture2D(t,u)\n"
            "precision mediump float;\n"
            "varying vec2 uv;\nuniform sampler2D tex;\n"
            "void main(){ gl_FragColor = SAMPLE(tex, uv); }\n"
            "#undef main\n"
            "uniform lowp float artc_opacity;\n"
            "void main(){ artc_game_main(); gl_FragColor.a *= artc_opacity; }\n";
        const auto out = artc::ShaderSourceForBackend(wrapped, core, artc::ShaderStage::Auto);
        Check(out.rfind("#version 410 core\nlayout(location = 0) out vec4 artc_frag_color;\n#define main artc_game_main\n", 0) == 0,
              "wrapped shader places #version and artc_frag_color before #define main");
        Check(out.find("#define SAMPLE(t,u) texture(t,u)") != std::string::npos,
              "rewrites legacy texture2D inside #define macro body");
        Check(out.find("uniform float artc_opacity;") != std::string::npos,
              "strips lowp on wrapper uniform");
        Check(out.find("artc_frag_color.a *= artc_opacity;") != std::string::npos,
              "rewrites gl_FragColor inside wrapper main");
    }

    std::cout << "shader backend regression passed\n";
}
