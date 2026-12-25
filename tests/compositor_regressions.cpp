#include "render/compositor.h"
#include "render/layer_shader.h"
#include "render/emote_scene.h"
#include "stb/stb_image.h"
#include "emote_scene_fixture.h"
#include "pack/pack_manager.h"
#include "script/lua_engine.h"
#include "render/video_player.h"
#include "audio/audio.h"
#if defined(ARTC_TEST_CGL)
#include <OpenGL/OpenGL.h>
#include "render/gles2_headers.h"
#else
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#endif
#include <array>
#include <cstdlib>
#include <iostream>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <chrono>
#include <algorithm>
#include <new>

// Scope allocation counting to the warmed CPU ordering path, not GL drivers,
// text transforms, diagnostic formatting, or fixture construction.
static thread_local bool g_count_order_allocations=false;
static thread_local size_t g_order_allocations=0;
void* operator new(std::size_t size) {
    if(g_count_order_allocations)++g_order_allocations;
    if(void* p=std::malloc(size?size:1))return p;
    throw std::bad_alloc();
}
void* operator new[](std::size_t size) {return ::operator new(size);}
void operator delete(void* p) noexcept {std::free(p);}
void operator delete[](void* p) noexcept {std::free(p);}

static void Check(bool ok, const char* why) {
    if (!ok) { std::cerr << why << " GL=" << glGetError() << '\n'; std::exit(1); }
}
namespace artc {
struct CompositorOrderRegression {
    static void AllocationFree(const Compositor& c) {
        std::vector<const Layer*> sorted;
        Compositor::DrawOrderScratch scratch;
        c.BuildDrawList(sorted,scratch);
        for(const auto& a:scratch.entries) {
            Check(!Compositor::DrawOrderLess(a,a),"draw comparator is irreflexive");
            for(const auto& b:scratch.entries) {
                if(a.id!=b.id)Check(Compositor::DrawOrderLess(a,b)!=Compositor::DrawOrderLess(b,a),
                    "distinct draw keys are totally ordered");
                for(const auto& d:scratch.entries)
                    if(Compositor::DrawOrderLess(a,b) && Compositor::DrawOrderLess(b,d))
                        Check(Compositor::DrawOrderLess(a,d),"draw comparator is transitive for mixed owner/effect members");
            }
        }
        g_order_allocations=0;g_count_order_allocations=true;
        for(int i=0;i<20;++i)c.BuildDrawList(sorted,scratch);
        g_count_order_allocations=false;
        Check(g_order_allocations==0,"warmed ordering, including every comparison, allocates no owning strings or scratch storage");
    }
};
}
#if defined(ARTC_TEST_CGL)
// A drawable-less CGL context has no valid default framebuffer, so "screen"
// draws go to an offscreen FBO instead (the EGL pbuffer equivalent).
static GLuint g_default_fbo = 0;
#define ARTC_DEFAULT_FBO g_default_fbo
#else
#define ARTC_DEFAULT_FBO 0
#endif
static std::array<unsigned char, 4> Pixel() {
    std::array<unsigned char, 4> p{};
    glReadPixels(16, 16, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, p.data());
    return p;
}
static std::array<unsigned char,4> At(int x, int y) {
    std::array<unsigned char,4> p{};
    glReadPixels(x,31-y,1,1,GL_RGBA,GL_UNSIGNED_BYTE,p.data());
    return p;
}
int main() {
#if defined(ARTC_TEST_CGL)
    // macOS-native offscreen OpenGL 4.1 Core context (no ANGLE, no window).
    CGLPixelFormatObj pix = nullptr; GLint npix = 0;
    CGLPixelFormatAttribute attrs[] = {
        kCGLPFAOpenGLProfile, (CGLPixelFormatAttribute)kCGLOGLPVersion_GL4_Core,
        kCGLPFAAccelerated, kCGLPFAColorSize, (CGLPixelFormatAttribute)24,
        kCGLPFAAlphaSize, (CGLPixelFormatAttribute)8, (CGLPixelFormatAttribute)0};
    Check(!CGLChoosePixelFormat(attrs, &pix, &npix) && pix, "choose CGL pixel format");
    CGLContextObj ctx = nullptr;
    Check(!CGLCreateContext(pix, nullptr, &ctx) && ctx, "create CGL context");
    CGLReleasePixelFormat(pix);
    Check(CGLSetCurrentContext(ctx) == kCGLNoError, "make CGL context current");
    {
        const auto caps = artc::QueryGlCaps();
        Check(caps.is_core_profile && caps.glsl_version == 410 &&
              caps.has_ubo && caps.has_sampler_objects && caps.has_mrt &&
              caps.has_texture_lod_fs && caps.has_texel_fetch &&
              caps.max_color_attachments >= 4 && caps.max_texture_units >= 16,
              "CGL context reports OpenGL 4.1 Core GlCaps");
    }
    {
        GLuint tex = 0;
        glGenTextures(1, &tex);
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 256, 256, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glGenFramebuffers(1, &g_default_fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, g_default_fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
        Check(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE,
              "screen FBO complete");
    }
#else
    EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    Check(eglInitialize(d, nullptr, nullptr), "initialize EGL");
    EGLint attrs[] = {EGL_SURFACE_TYPE,EGL_PBUFFER_BIT,EGL_RENDERABLE_TYPE,EGL_OPENGL_ES2_BIT,
                      EGL_RED_SIZE,8,EGL_GREEN_SIZE,8,EGL_BLUE_SIZE,8,EGL_ALPHA_SIZE,8,EGL_NONE};
    EGLConfig cfg; EGLint count;
    Check(eglChooseConfig(d, attrs, &cfg, 1, &count) && count, "choose config");
    EGLint pb[] = {EGL_WIDTH,32,EGL_HEIGHT,32,EGL_NONE};
    EGLSurface surface = eglCreatePbufferSurface(d,cfg,pb);
    EGLint ca[] = {EGL_CONTEXT_CLIENT_VERSION,2,EGL_NONE};
    EGLContext ctx = eglCreateContext(d,cfg,EGL_NO_CONTEXT,ca);
    Check(eglMakeCurrent(d,surface,surface,ctx), "make current");
#endif
    {
        artc::LayerShaders shaders;
        const std::string shader=R"(
            precision mediump float;
            varying vec2 resultCoord1;
            uniform sampler2D textureFore;
            uniform float red;
            uniform float weights[2];
            void main(){ vec4 c=texture2D(textureFore,resultCoord1);
                gl_FragColor=vec4(c.r*red+weights[0],weights[1],c.b,c.a); }
        )";
        Check(shaders.Load("custom",shader),"compile mobile GLSL interface");
        Check(!shaders.Load("custom","invalid shader"),"failed replacement keeps the previous shader");
        artc::LayerEffect effect;effect.Set({{"shader","custom"},{"red","0.5"},{"weights","0.25,0.125"}});
        glBindFramebuffer(GL_FRAMEBUFFER,ARTC_DEFAULT_FBO);glViewport(0,0,32,32);
        glClearColor(0,0,1,1);glClear(GL_COLOR_BUFFER_BIT);
        Check(shaders.Begin(0,32,32,ARTC_DEFAULT_FBO,false)!=0,"allocate intermediate layer");
        glClearColor(0.5,0,0,0.5);glClear(GL_COLOR_BUFFER_BIT); // premultiplied red
        Check(shaders.End(0,effect,ARTC_DEFAULT_FBO,false,1,{}),"apply native GLSL uniforms");
        auto pixel=Pixel();
        Check(abs(pixel[0]-96)<=2 && abs(pixel[1]-16)<=2 && abs(pixel[2]-128)<=2,
              "unpremultiply before custom shader, then composite once");
        // Parameter state belongs to the layer, even when two layers share a program.
        effect.parameters.clear();
        glBindFramebuffer(GL_FRAMEBUFFER,ARTC_DEFAULT_FBO);glClearColor(0,0,0,1);glClear(GL_COLOR_BUFFER_BIT);
        shaders.Begin(0,32,32,ARTC_DEFAULT_FBO,false);glClearColor(1,0,0,1);glClear(GL_COLOR_BUFFER_BIT);
        shaders.End(0,effect,ARTC_DEFAULT_FBO,false,1,{});pixel=Pixel();
        Check(pixel[0]==0 && pixel[1]==0,"shader parameters never leak between layers");
        // CPU shader sources survive context/resource recreation, as on native load.
        shaders.ReleaseGl();
        glBindFramebuffer(GL_FRAMEBUFFER,ARTC_DEFAULT_FBO);glClearColor(0,0,0,1);glClear(GL_COLOR_BUFFER_BIT);
        shaders.Begin(0,32,32,ARTC_DEFAULT_FBO,false);glClearColor(1,0,0,1);glClear(GL_COLOR_BUFFER_BIT);
        effect.Set({{"red","1"}});shaders.End(0,effect,ARTC_DEFAULT_FBO,false,1,{});
        Check(Pixel()[0]==255,"recompile retained shader after GL release");
        Check(shaders.Load("integers",R"(
            precision mediump float; uniform ivec3 tint; uniform bvec3 mask; uniform mat3 basis;
            uniform sampler2D images[2]; varying vec2 resultCoord1;
            void main(){vec3 c=vec3(tint)/255.0*vec3(mask);
                gl_FragColor=vec4(basis*c*texture2D(images[0],resultCoord1).rgb*texture2D(images[1],resultCoord1).rgb,1.0);}
        )"),"compile integer/boolean vectors and sampler array");
        effect.Set({{"shader","integers"},{"tint","128,64,255"},{"mask","-2,0,1"},{"basis","1,0,0,0,1,0,0,0,1"}});
        shaders.Begin(0,32,32,ARTC_DEFAULT_FBO,false);glClearColor(0,0,0,0);glClear(GL_COLOR_BUFFER_BIT);
        Check(shaders.End(0,effect,ARTC_DEFAULT_FBO,false,1,{}),"bind all reflected GLSL uniform types");
        pixel=Pixel();Check(abs(pixel[0]-128)<=1 && pixel[1]==0 && pixel[2]==255 && glGetError()==GL_NO_ERROR,
            "integer vectors and bool normalization reach shader without stale texture-array units");
        GLuint inputs[2];glGenTextures(2,inputs);
        const uint8_t colors[2][4]={{255,128,255,255},{128,255,255,255}};
        for(int n=0;n<2;++n) {
            glBindTexture(GL_TEXTURE_2D,inputs[n]);glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA,1,1,0,GL_RGBA,GL_UNSIGNED_BYTE,colors[n]);
            glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_NEAREST);glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_NEAREST);
        }
        effect.Set({{"images[0]","first"},{"images[1]","second"}});
        shaders.Begin(0,32,32,ARTC_DEFAULT_FBO,false);glClearColor(0,0,0,0);glClear(GL_COLOR_BUFFER_BIT);
        shaders.End(0,effect,ARTC_DEFAULT_FBO,false,1,{{"first",inputs[0]},{"second",inputs[1]}});
        pixel=Pixel();Check(abs(pixel[0]-64)<=1 && pixel[1]==0 && pixel[2]==255,"sampler array elements use distinct texture units");
        glDeleteTextures(2,inputs);
        shaders.ReleaseGl();
    }
    artc::Compositor c; c.Init(32,32);
    // Synthetic pixels only: no game assets in this regression suite.
    GLuint tex; glGenTextures(1,&tex); glBindTexture(GL_TEXTURE_2D,tex);
    const unsigned char red[4] = {255,0,0,255};
    glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA,1,1,0,GL_RGBA,GL_UNSIGNED_BYTE,red);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_NEAREST);
    c.SetProps("1", {{"w","32"},{"h","32"}});
    auto& layer = const_cast<artc::Layer&>(c.Layers().front());
    layer.texture=tex; layer.tex_w=layer.tex_h=1;
    glViewport(0,0,32,32); c.Draw();
    Check(Pixel()[0] == 255, "initial red scene");
    // Simulate a native window handing out a discarded/different back buffer.
    glClearColor(0,1,0,1); glClear(GL_COLOR_BUFFER_BIT);
    Check(c.BeginTransition(0,1000,{},0,0,0), "capture retained scene");
    Check(c.PendingBlockingAnimationMs(0)==1000 &&
          c.PendingBlockingAnimationMs(500)==500,
          "finite transition remains a blocking script barrier");
    const unsigned char blue[4] = {0,0,255,255};
    glBindTexture(GL_TEXTURE_2D,tex);
    glTexSubImage2D(GL_TEXTURE_2D,0,0,0,1,1,GL_RGBA,GL_UNSIGNED_BYTE,blue);
    c.Update(500); c.Draw();
    auto p=Pixel();
    Check(p[0]>=125 && p[0]<=130 && p[1]==0 && p[2]>=125 && p[2]<=130,
          "transition must blend retained red and new blue, never discarded green");
    c.Update(1000); c.Draw();
    p=Pixel(); Check(p[0]==0 && p[2]==255, "completed transition shows new scene");
    c.SetProps("1",{{"alpha","1"}});
    c.Draw(); p=Pixel();
    Check(p[2]<=2 && p[3]==255, "alpha=1 means 1/255 opacity, with an opaque composed frame");
    c.SetProps("1",{{"alpha","255"}});
    c.AddTween("1",{{"param","alpha"},{"from","255"},{"to","0"},{"time","1000"}},1000);
    c.Update(1998); c.Draw();p=Pixel();
    Check(p[2]<=2,"last tween fraction must not flash to full opacity");
    c.SetProps("1",{{"xscale","0"}});
    float x,y,w,h,a;bool visible;
    c.EffectiveRect(c.Layers().front(),&x,&y,&w,&h,&a,&visible);
    Check(w==0,"zero scale must collapse a layer");
    c.SetProps("1",{{"xscale","100"},{"alpha","255"}});
    std::ifstream font(std::string(ARTC_TEST_DATA)+"/rectangle.ttf",std::ios::binary);
    Check(bool(font),"open synthetic font");
    std::vector<unsigned char> font_data{std::istreambuf_iterator<char>(font),{}};
    // Synthetic uncompressed TGA surfaces with different bounding boxes.
    auto solid = [](int w, int h) {
        std::vector<unsigned char> tga(18, 0);
        tga[2]=2; tga[12]=w; tga[14]=h; tga[16]=32; tga[17]=0x28;
        for (int i=0;i<w*h;++i) tga.insert(tga.end(), {0,0,255,255});
        return tga;
    };
    const std::string name="font.ttf";
    std::vector<std::pair<std::string,std::vector<unsigned char>>> files = {
        {name,font_data}, {"font2.ttf",font_data}, {"small.tga",solid(4,2)}, {"large.tga",solid(8,6)}};
    auto mask=solid(8,8);
    for(int y=0;y<8;++y)for(int x=0;x<8;++x) {
        const size_t at=18+(y*8+x)*4;
        mask[at]=mask[at+1]=mask[at+2]=x<4?255:0;
        mask[at+3]=y<4?255:128;
    }
    files.push_back({"mask.tga",mask});
#if defined(ARTC_TEST_MOVIE)
    std::ifstream movie_file(ARTC_TEST_MOVIE,std::ios::binary);
    auto movie=std::make_shared<std::vector<uint8_t>>(std::istreambuf_iterator<char>(movie_file),std::istreambuf_iterator<char>());
    files.push_back({"movie.mp4",*movie});
    files.push_back({"masked.mp4",*movie});
    files.push_back({"masked_m.mp4",*movie});
#endif
    const std::string native_shader=R"(
        precision highp float;
        varying vec2 resultCoord0; varying vec2 resultCoord1;
        uniform sampler2D textureFore; uniform sampler2D textureUser;
        uniform float red; uniform float green; uniform float blue; uniform float userMix;
        void main(){vec4 c=texture2D(textureFore,resultCoord1);
            c.rgb*=vec3(red,green,blue);
            gl_FragColor=mix(c,texture2D(textureUser,resultCoord1),userMix);}
    )";
    const std::string uv_shader=R"(
        precision highp float; varying vec2 resultCoord0; varying vec2 resultCoord1;
        void main(){gl_FragColor=vec4(resultCoord0.x,resultCoord1.y,0.0,1.0);}
    )";
    const std::string clamp_shader=R"(
        precision highp float;
        void main(){gl_FragColor=vec4(2.5,-0.5,0.5,1.0);}
    )";
    const std::string nan_shader=R"(
        precision highp float;
        uniform float zero_val;
        void main(){float z=zero_val/zero_val; gl_FragColor=vec4(z,z,z,0.0);}
    )";
    files.push_back({"filter.glsl",{native_shader.begin(),native_shader.end()}});
    files.push_back({"uv.glsl",{uv_shader.begin(),uv_shader.end()}});
    files.push_back({"clamp.glsl",{clamp_shader.begin(),clamp_shader.end()}});
    files.push_back({"nan.glsl",{nan_shader.begin(),nan_shader.end()}});
    // A pf8 fixture keeps the production pack/font/image loading path.
    std::vector<unsigned char> pack{'p','f','8'};
    auto u32=[&](uint32_t n){for(int i=0;i<4;++i)pack.push_back((n>>(8*i))&255);};
    uint32_t index_size=4;
    for(const auto& f:files) index_size+=16+f.first.size();
    u32(index_size);u32(files.size());
    uint32_t offset=7+index_size;
    for(const auto& f:files) {
        u32(f.first.size());pack.insert(pack.end(),f.first.begin(),f.first.end());
        u32(0);u32(offset);u32(f.second.size());offset+=f.second.size();
    }
    for(const auto& f:files) pack.insert(pack.end(),f.second.begin(),f.second.end());
    auto path=std::filesystem::temp_directory_path()/
        ("artemis-font-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())+".pfs");
    {std::ofstream out(path,std::ios::binary);out.write((char*)pack.data(),pack.size());}
    artc::PackManager packs;Check(packs.OpenChain(path.string(),{0}),"open font pack");
    c.SetPackManager(&packs);Check(c.LoadFont(name),"load synthetic font");
    Check(c.SetText("2","AA\nAA",10,0xffffff,30,
        {{"align","center"},{"outline","1"},{"outlinecolor","0x000000"}}),"rasterize aligned outlined multiline text");
    c.SetProps("2",{{"left","0"},{"top","0"}});c.Draw();
    auto left=At(2,4);
    Check(left[0]==0 && left[2]==255,"center alignment retains left margin");
    // Sample from the laid-out glyph rather than fixed coordinates: the
    // effect (outline) padding is part of the advance and the cell since the
    // text metrics were aligned with the original, so the glyph sits a couple
    // of pixels left of where this check was first written.
    const auto& outlined=c.Layers().back().glyphs;
    Check(outlined.size()==4,"outlined multiline text lays out four glyphs");
    const int ox=int(outlined[0].x), oy=int(outlined[0].y);
    const int ow=int(outlined[0].w), oh=int(outlined[0].h);
    auto edge=At(ox, oy+oh/2);
    auto fill=At(ox+ow/2, oy+oh/2);
    auto second=At(ox+ow/2, int(outlined[2].y)+oh/2);
    auto outline_gap=At(ox+ow/2, oy+oh+1);
    Check(edge[0]==0 && edge[2]==0,"outline darkens the border");
    Check(fill[0]==255 && fill[2]==255,"glyph uses em-sized fill");
    Check(second[0]==255 && second[2]==255,"explicit newline places a second line");
    Check(outline_gap[0]==0 && outline_gap[2]==255,
          "outlined row height reserves effect padding between lines");
    Check(c.SetText("2","A\nA",10,0xffffff,30,
        {{"rubysize","6"},{"spacemiddle","-3"},{"spacebottom","-1"},
         {"left","2"},{"top","1"}}), "reserve ruby row before line spacing");
    c.SetProps("2",{{"left","3"},{"top","1"}});c.Draw();
    auto upper=At(7,7), gap=At(7,14), lower=At(7,19);
    Check(upper[0]==255 && lower[0]==255 && gap[0]==0 && gap[2]==255,
          "ruby spacing leaves a gap and text origin composes with layer translation");
    Check(c.SetText("2","",10,0xffffff,30), "clear empty message");c.Draw();
    Check(At(7,7)[0]==0 && At(7,7)[2]==255, "empty print removes previous glyph pixels");
    artc::Audio message_audio;
    message_audio.Init(&packs);
    artc::LuaEngine messages;
    artc::Ini ini;
    Check(messages.Init(&packs,ini,"android",32,32,&c,&message_audio), "message engine init");
    Check(messages.DoString("e:tag{'chgmsg',id='2'}; e:tag{'font',face='font.ttf',size=10,width=30}; "
        "e:tag{'print',data='A'}; e:tag{'/chgmsg'}; e:tag{'chgmsg',id='4'}; "
        "e:tag{'font',face='font.ttf',size=10,width=30}; e:tag{'print',data='A'}; "
        "e:tag{'chgmsg',id='2'}; e:tag{'print',data='A'}; e:tag{'/chgmsg'}; e:tag{'lydel',id='4'}",
        "append pages"), "selecting a message layer preserves its page");
    c.SetProps("2",{{"left","0"},{"top","0"}}); c.Draw();
    Check(At(9,4)[0]==255, "appended second glyph survives switching message layers");
    // [print] overflow: a message layer shorter than the laid-out text sets
    // s.overflowed and, with overflow=0, pages via @ (click) / rp (clear) /
    // the remaining text (HENPRI.exe 0x1400cc75f).
    {
        Check(messages.DoString(
                  "e:tag{'chgmsg',id='ov'};"
                  "e:tag{'font',face='font.ttf',size=10,width=30,height=40,left=0,top=0,overflow='0'};"
                  "e:tag{'print',data='AAAAAAAAAAAAAAAAAAAA'}", "overflow print"),
              "print overflows a short message layer");
        Check(messages.DoString(
                  "assert(e:var('s.overflowed')=='1','ov='..tostring(e:var('s.overflowed')))",
                  "check-overflowed"),
              "s.overflowed is set on overflow");
        Check(messages.QueuedTagName()=="@", "overflow queues a click wait first");
        std::string qname; std::vector<std::pair<std::string,std::string>> qattrs;
        Check(messages.PopQueuedTag(&qname,&qattrs) && qname=="@", "pop the click wait");
        Check(messages.PopQueuedTag(&qname,&qattrs) && qname=="rp", "then the clear");
        Check(messages.PopQueuedTag(&qname,&qattrs) && qname=="print",
              "then the remaining print");
        std::string rest;
        for (const auto& kv : qattrs) if (kv.first == "data") rest = kv.second;
        Check(!rest.empty(), "the remaining text is not empty");
        while (messages.PopQueuedTag(&qname,&qattrs)) {}
        messages.DoString("e:tag{'rp'}; e:tag{'lydel',id='ov'}", "cleanup overflow");
    }

    Check(messages.DoString("e:tag{'chgmsg',id='2'}; e:tag{'rp'}; e:tag{'print',data='A'}", "clear page"),
          "rp clears the selected page"); c.Draw();
    Check(At(9,4)[0]==0 && At(3,4)[0]==255, "rp replaces the old page instead of appending");
    Check(messages.DoString("e:tag{'lydel',id='2'}; e:tag{'chgmsg',id='2'}; e:tag{'print',data='A'}",
        "recreate message"), "delete message layer"); c.Draw();
    Check(At(9,4)[0]==0, "deleting a layer clears its saved page");
    c.DeleteLayer("2");
    {
        artc::LuaEngine nested_messages;
        Check(nested_messages.Init(&packs,ini,"android",32,32,&c), "nested messages init");
        Check(nested_messages.DoString(R"(
            e:tag{'chgmsg',id='0.dialogue',layered=0}
            e:tag{'font',face='font.ttf',size=10,width=30}
            e:tag{'print',data='A'}
            e:tag{'chgmsg',id='0.icon',layered=1}
            e:tag{'font',size=10,width=30,left=20}
            e:tag{'print',data='A'}
            e:tag{'/chgmsg'}
            assert(e:var('s.current_message_layer')=='0.dialogue')
            e:tag{'print',data='A'}
        )", "nested message pixels"), "nested icon restores the scenario message and its font");
        c.Draw();
        Check(At(3,4)[0]==255 && At(9,4)[0]==255 && At(23,4)[0]==0,
              "non-layered message renders above the scene; layered icon retains ID order");
        Check(nested_messages.DoString("e:tag{'chgmsg',id='0.dialogue',layered=1}; e:tag{'/chgmsg'}",
                                      "change message layering"), "change existing message layering");
        c.Draw();
        Check(At(3,4)[0]==0 && At(9,4)[0]==0, "layered message returns to scene ID order");
        c.DeleteLayer("0.dialogue"); c.DeleteLayer("0.icon");
    }
    c.DeleteTweens("1"); c.SetProps("1",{{"alpha","255"}});
    c.Update(3000);
    c.SetTextTween("2",{{"mode","init"},{"type","in"}});
    c.SetTextTween("2",{{"mode","add"},{"type","in"},{"param","alpha"},
                         {"delay","100"},{"time","100"},{"diff","-255"}});
    Check(c.SetText("2","AA",10,0xffffff,30),"rasterize animated text"); c.Draw();
    Check(At(3,4)[0]==0 && At(9,4)[0]==0,"character fade starts transparent");
    c.Update(3050); c.Draw();
    Check(At(3,4)[0]>=125 && At(3,4)[0]<=130 && At(9,4)[0]==0,
          "first glyph fades while the next glyph waits");
    c.Update(3100); c.Draw();
    Check(At(3,4)[0]==255 && At(9,4)[0]==0,"glyph delay uses characters, independent of layout");
    Check(c.PendingTextMs(3100)==100 && c.FinishText(3100),"finish remaining character animation");
    c.Draw(); Check(At(9,4)[0]==255 && c.PendingTextMs(3100)==0,"finish reveals the complete page");
    Check(c.SetText("2","AAA",10,0xffffff,30),"append to animated page"); c.Draw();
    Check(At(3,4)[0]==255 && At(9,4)[0]==255 && At(15,4)[0]==0,
          "appending preserves revealed glyphs and animates only new text");
    c.Update(3200); c.Draw();
    Check(At(15,4)[0]==255,"appended character completes");
    c.SetProps("2",{{"visible","0"}});
    Check(c.PendingTextMs(3100)==0,"hidden text does not block a visible page");
    c.DeleteLayer("2");
    c.Update(messages.NowMs());
    Check(messages.DoString("e:tag{'chgmsg',id='2'}; e:tag{'rp'}; "
        "e:tag{'scetween',type='in',mode='init'}; "
        "e:tag{'scetween',type='in',mode='add',param='alpha',delay=10000,time=10000,diff=-255}; "
        "e:tag{'print',data='AA'}; e:tag{'@'}; assert(e:getScriptWaitReason().textTween)",
        "typewriter wait"), "script observes pending character animation");
    messages.ClickAt(31,31); messages.RunEnterFrame();
    Check(messages.IsWaiting() && c.PendingTextMs(messages.NowMs())==0,
          "first click completes text and preserves the page wait");
    messages.ClickAt(31,31); messages.RunEnterFrame();
    Check(!messages.IsWaiting(),"second click advances the completed page");
    Check(messages.DoString("e:tag{'rp'}; e:tag{'print',data='AA'}; "
        "e:tag{'automode',allow=1}; e:tag{'exec',command='automode',mode=1}; "
        "e:tag{'var',name='s.automodewait',data=0}; e:tag{'@'}", "auto text wait"),
        "start auto while text is revealing");
    Check(messages.IsWaiting(),"auto waits for text even with zero reading interval");
    c.FinishText(messages.NowMs());
    Check(!messages.IsWaiting(),"auto continues after the complete page is visible");
    c.DeleteLayer("2");
    Check(c.SetText("2","AAAAA",10,0xffffff,30,{{"rubysize","6"}},{{3,2,"AAAA"}}),
          "layout longer ruby as an unbreakable block"); c.Draw();
    const auto& ruby_layer=c.Layers().back();
    Check(ruby_layer.glyphs.size()==9,"ruby adds glyphs without replacing its base");
    const auto& rg=ruby_layer.glyphs;
    Check(rg[3].y>rg[2].y && rg[4].y==rg[3].y,
          "base text and its longer reading wrap together");
    Check(rg[5].y<rg[3].y && rg[5].start_ms==rg[3].start_ms,
          "ruby is placed above the base and shares its character timing");
    int ruby_coverage=0;
    for(int yy=int(rg[5].y);yy<rg[5].y+rg[5].h;++yy)
        for(int xx=int(rg[5].x);xx<rg[5].x+rg[5].w;++xx)
            ruby_coverage=std::max(ruby_coverage,int(At(xx,yy)[0]));
    Check(ruby_coverage>128,"ruby actually produces visible pixels");
    c.DeleteLayer("2");
    Check(c.SetText("2",u8"Aé",10,0xffffff,30,{{"rubysize","6"}},{{1,2,"A"}}),
          "ruby range uses UTF-8 byte boundaries");
    Check(c.Layers().back().glyphs.size()==3,"multibyte base character occupies one glyph");
    c.DeleteLayer("2");
    Check(messages.DoString("e:tag{'chgmsg',id='2'}; e:tag{'rp'}; e:tag{'font',rubysize=6}; "
        "e:tag{'ruby',text='AAAA'}; e:tag{'print',data='AA'}; e:tag{'/ruby'}",
        "ruby tags"), "ruby tags collect base text and render at close");
    Check(c.Layers().back().glyphs.size()==6,"ruby tags retain both the base and annotation");
    Check(messages.DoString("e:tag{'rp'}; e:tag{'print',data='A'}", "clear ruby"), "clear ruby page");
    Check(c.Layers().back().glyphs.size()==1,"rp also clears ruby ranges");
    c.DeleteLayer("2");
    Check(c.SetText("2","AA",10,0xffffff,100),"measure line-break fixture");
    const auto advance=c.Layers().back().glyphs[1].x-c.Layers().back().glyphs[0].x;
    c.DeleteLayer("2");
    Check(c.SetText("2",u8"AAAA。A",10,0xffffff,4*advance,{{"prohibit","0"}}),
          "layout without line-break restrictions");
    Check(c.Layers().back().glyphs[4].y>c.Layers().back().glyphs[3].y,
          "disabled prohibition retains character wrapping");
    c.DeleteLayer("2");
    Check(c.SetText("2",u8"AAAA。A",10,0xffffff,4*advance,{{"prohibit","1"}}),
          "layout prohibited line-start punctuation");
    const auto closing=c.Layers().back().glyphs;
    Check(closing[3].y>closing[2].y && closing[4].y==closing[3].y,
          "closing punctuation carries its preceding character to the next line");
    // Text rules are per message layer: a custom head-prohibit list replaced
    // on one slot must not leak into another (HENPRI.exe stores them on the
    // layer object, not globally).
    c.DeleteLayer("2");
    c.DeleteLayer("3");
    c.SetProhibitRules("2", u8"。", "");
    c.SetProhibitRules("3", u8"、", "");
    Check(c.SetText("2",u8"AAAA。A",10,0xffffff,4*advance,{{"prohibit","1"}}),
          "layout with layer-2 rules");
    const auto layer2=c.Layers().back().glyphs;
    Check(c.SetText("3",u8"AAAA。A",10,0xffffff,4*advance,{{"prohibit","1"}}),
          "same text with layer-3 rules");
    const auto layer3=c.Layers().back().glyphs;
    Check(layer2.size()==6 && layer3.size()==6, "both layouts place all glyphs");
    // Layer 2 prohibits "。" at line start: the preceding A moves down with it.
    Check(layer2[3].y>layer2[2].y && layer2[4].y==layer2[3].y,
          "layer-2 rule carries the preceding character down");
    // Layer 3 only prohibits "、", so "。" may start the next line.
    Check(layer3[3].y==layer3[2].y && layer3[4].y>layer3[3].y,
          "layer-3 rule lets the period start the next line");
    c.DeleteLayer("2");
    c.DeleteLayer("3");
    Check(c.SetText("2",u8"AAAA。A",10,0xffffff,4*advance,{{"prohibit","1"},{"hung","1"}}),
          "layout hanging punctuation");
    const auto hanging=c.Layers().back().glyphs;
    Check(hanging[4].y==hanging[3].y && hanging[4].x>=4*advance && hanging[5].y>hanging[4].y,
          "hanging full stop stays on the filled line without pulling the next letter along");
    c.DeleteLayer("2");
    Check(c.SetText("2",u8"AAA（AA",10,0xffffff,4*advance,{{"prohibit","1"}}),
          "layout prohibited line-end bracket");
    const auto opening=c.Layers().back().glyphs;
    Check(opening[3].y>opening[2].y && opening[4].y==opening[3].y,
          "opening bracket wraps with the next character");
    c.DeleteLayer("2");
    Check(c.SetText("2",u8"A\n。",10,0xffffff,4*advance,{{"prohibit","1"},{"hung","1"}}),
          "layout explicit newline before punctuation");
    Check(c.Layers().back().glyphs[1].y>c.Layers().back().glyphs[0].y,
          "explicit newline overrides automatic line-break rules");
    c.DeleteLayer("2");
    // [glyph homing=1] — the click-wait glyph layer parks at the end-of-text
    // pen and follows it onto the last line as the page grows.
    const auto find_layer=[&](const std::string& id)->const artc::Layer* {
        for (const auto& l : c.Layers()) if (l.id==id) return &l;
        return nullptr;
    };
    Check(c.SetText("2","AAAA",10,0xffffff,100),"layout glyph-homing fixture");
    Check(c.HomeLayerToTextPen("2","1.90"),"home glyph layer to the text end");
    Check(find_layer("1.90") && find_layer("1.90")->x==4*advance && find_layer("1.90")->y==0,
          "homing places the glyph at the end of the single line");
    Check(c.SetText("2","AA\nAA",10,0xffffff,100),"grow the homing fixture page");
    Check(c.HomeLayerToTextPen("2","1.90"),"rehome after the page grows");
    Check(find_layer("1.90")->x==2*advance &&
          find_layer("1.90")->y==find_layer("2")->glyphs[2].y-find_layer("2")->glyphs[0].y,
          "homing follows the pen onto the last line");
    Check(!c.HomeLayerToTextPen("missing","1.90"),"homing needs the text layer");
    c.DeleteLayer("2"); c.DeleteLayer("1.90");
    Check(messages.DoString(R"(
        e:tag{'chgmsg',id='adv'}
        e:tag{'font',face='font.ttf',size=10,width=100}
        e:tag{'glyph'}
        e:tag{'glyph',layer='1.90',homing='1'}
        e:tag{'print',data='AAAA'}
        e:tag{'/chgmsg'}
    )", "glyph homing script"), "glyph tag homes through the script path");
    Check(find_layer("1.90") && find_layer("1.90")->x==4*advance && find_layer("1.90")->y==0,
          "printing homes the glyph layer to the scenario text end");
    Check(messages.DoString("e:tag{'chgmsg',id='adv'}; e:tag{'rp'}; e:tag{'/chgmsg'}",
        "clear scripted page"), "rp rehomes the glyph to the text origin");
    Check(find_layer("1.90")->x==0 && find_layer("1.90")->y==0,
          "cleared page returns the glyph to the pen origin");
    Check(messages.DoString("e:tag{'chgmsg',id='adv'}; e:tag{'glyph',layer='1.91',homing='0'}; "
        "e:tag{'print',data='AAAA'}; e:tag{'/chgmsg'}", "fixed glyph"),
        "homing=0 keeps the scripted glyph position");
    Check(!find_layer("1.91"), "homing=0 never materializes or moves the glyph layer");
    c.DeleteLayer("adv"); c.DeleteLayer("1.90");
    c.SetProps("3",{{"left","4"},{"top","3"},{"xscale","200"},{"yscale","200"}});
    Check(c.LoadImage("3.1","small.tga"),"load first expression");
    c.SetProps("3.1",{{"left","5"},{"top","4"}});
    Check(c.LoadImage("3.1","large.tga"),"replace expression with larger bounding box");
    c.SetProps("3.1",{{"left","3"},{"top","2"}});c.Draw();
    Check(At(24,15)[0]==255 && At(27,20)[2]==255,
          "replacement adopts new natural size and composes its offset with parent scale");
    c.SetProps("3.1",{{"clip","2,1,3,2"}});
    Check(c.LoadImage("3.1","small.tga"),"replace cropped expression");c.Draw();
    const auto info=c.GetLayerInfo("3.1");
    Check(info.width==4 && info.height==2,"new surface discards old crop dimensions");
    const auto& face=c.Layers().back();
    Check(face.u0==0 && face.v0==0 && face.u1==1 && face.v1==1,
          "new surface discards old crop UVs");
    Check(At(16,9)[0]==255 && At(18,9)[2]==255,
          "smaller replacement retains layer position and parent transform");
    Check(!c.LoadImage("3.1","missing.png"),"missing replacement fails");
    Check(c.GetLayerInfo("3.1").width==4,"failed replacement keeps existing surface");
    c.DeleteLayer("3");
    Check(c.LoadImage("9.1","small.tga"),"load transform fixture");
    c.SetProps("9",{{"left","16"},{"top","10"},{"rotate","90"},
                    {"xscale","200"},{"yscale","100"}});
    c.SetProps("9.1",{{"left","2"},{"top","1"}}); c.Draw();
    Check(At(14,18)[0]==255 && At(20,12)[2]==255,
          "rotated and scaled parent moves the child pixels");
    Check(c.HitLayer(14,18)=="9.1" && c.HitLayer(20,12)!="9.1",
          "hit testing follows the same rotated child as rendering");
    c.SetProps("9",{{"left","16"},{"top","16"},{"rotate","45"},
                    {"zoom","100"}});
    c.SetProps("9.1",{{"left","0"},{"top","0"},{"w","8"},{"h","8"}});
    Check(c.HitLayer(16,20)=="9.1" && c.HitLayer(11,17)!="9.1",
          "a point in the rotated bounding box but outside the quad does not hit");
    const auto corner_hits=c.HitLayers(11,17);
    Check(std::find(corner_hits.begin(),corner_hits.end(),"9.1")==corner_hits.end(),
          "layer-event hit lists also use the inverse transform");
    c.DeleteLayer("9");
    const uint8_t stripes[]={255,0,0,255, 0,255,0,255};
    Check(c.SetPixels("9.1",stripes,2,1),"load asymmetric mirror fixture");
    c.SetProps("9",{{"left","10"},{"top","10"},{"anchorx","4"},
                    {"anchory","2"},{"reversex","1"}});
    c.SetProps("9.1",{{"w","8"},{"h","4"}}); c.Draw();
    Check(At(11,11)[1]>220 && At(16,11)[0]>220,
          "reversex mirrors child pixels around the parent anchor");
    Check(c.HitLayer(11,11)=="9.1","mirrored content remains clickable");
    c.SetProps("9",{{"reversex","0"},{"reversey","1"},{"rotate","90"}}); c.Draw();
    Check(At(13,9)[0]>220 && At(13,15)[1]>220,
          "vertical reversal composes with anchored clockwise rotation");
    c.SetProps("9",{{"zoom","150"},{"xscale","200"}});
    const auto& group=c.Layers().back();
    Check(group.id=="9" && group.sx==2 && group.sy==1.5,
          "explicit axis scale takes precedence over uniform zoom");
    c.SetProps("9",{{"xscale","0"}});
    Check(c.HitLayer(14,12)!="9.1","collapsed transforms cannot intercept input");
    c.DeleteLayer("9");
    Check(c.SetText("9.1","A",10,0xffffff,10),"load rotated text fixture");
    c.SetProps("9.1",{{"left","0"},{"top","0"}});
    c.SetProps("9",{{"left","20"},{"top","10"},{"rotate","90"}}); c.Draw();
    Check(At(16,13)[0]==255 && At(23,14)[2]==255,
          "glyph batches use the same parent rotation as image quads");
    c.DeleteLayer("9");
    Check(c.LoadImage("9.1","small.tga"),"load rotational tween fixture");
    c.SetProps("9",{{"left","16"},{"top","16"},{"rotate","0"}});
    c.SetProps("9.1",{{"left","4"}});
    c.AddTween("9",{{"rotate","0,180"},{"time","100"},{"yoyo","1"}},4000);
    c.Update(4050); c.Draw();
    Check(At(15,22)[0]==255 && c.HitLayer(15,22)=="9.1",
          "rotation tween draws and hits its clockwise midpoint");
    c.Update(4100); c.Draw();
    Check(At(10,15)[0]==255,"rotation tween reaches its half-turn");
    c.Update(4200); c.Draw();
    Check(At(22,17)[0]==255 && c.PendingAnimationMs(4200)==0,
          "yoyo returns the whole child tree to its original pose");
    c.BeginTweenSet();
    c.AddTween("9",{{"param","rotate"},{"to","90"},{"time","100"}},4300);
    c.AddTween("9",{{"param","rotate"},{"to","180"},{"time","100"}},4300);
    c.EndTweenSet(4300); c.Update(4500); c.Draw();
    Check(At(10,15)[0]==255,"sequential rotations retain their implicit starting angles");
    c.DeleteLayer("9");
    Check(c.LoadImage("9.1","small.tga"),"load transformed draggable fixture");
    c.SetProps("9",{{"left","16"},{"top","10"},{"rotate","90"},
                    {"xscale","200"},{"yscale","100"}});
    c.SetProps("9.1",{{"left","2"},{"top","1"},{"draggable","1"},
                      {"dragarea","0,0,4,3"}});
    messages.BeginDrag(14,18);
    Check(messages.DragActive(),"grab a draggable child in its rotated position");
    messages.DragMove(13,20);
    Check(c.GetLayerInfo("9.1").left==3 && c.GetLayerInfo("9.1").top==2,
          "drag displacement is inverse-rotated and inverse-scaled into parent coordinates");
    messages.DragMove(0,40);
    Check(c.GetLayerInfo("9.1").left==4 && c.GetLayerInfo("9.1").top==3,
          "transformed drag bounds remain local to the parent");
    c.SetProps("9",{{"xscale","0"}}); messages.DragMove(10,10);
    Check(c.GetLayerInfo("9.1").left==4,"collapsed parent ignores subsequent drag motion");
    messages.EndDrag(); c.DeleteLayer("9");
#if defined(ARTC_TEST_MOVIE)
    c.DeleteLayer("3");
    // Deterministic silent Audio stub so movie timeline tests do not depend on
    // host audio device latency or CoreAudio hardware availability.
    struct SilentMovieAudio : artc::Audio {
        bool PlayStream(const std::string&,std::unique_ptr<artc::PcmStream>,int) override { return false; }
        bool IsPlaying(const std::string&) const override { return false; }
    } movie_audio;
    movie_audio.Init(&packs);
    artc::VideoPlayer player(c,movie_audio);
    Check(player.Start(movie,"9",false,true,1000,1000),"start fullscreen movie"); c.Draw();
    Check(Pixel()[0]>220 && Pixel()[2]<30,"movie frame renders above the scene");
    player.Update(1600); c.Draw();
    Check(!player.Active() && Pixel()[2]==255,"movie end restores the underlying scene");
    Check(player.Start(movie,"8",true,false,1000,2000),"start looping layer movie");
    player.Update(2600); player.Update(2800);
    Check(player.Active(),"layer movie loops without ending the player"); player.Stop();
    struct ShortMovieAudio : artc::Audio {
        double position=0;
        bool playing=true;
        bool PlayStream(const std::string&,std::unique_ptr<artc::PcmStream>,int) override { return true; }
        double PlaybackMs(const std::string&) const override { return position; }
        bool IsPlaying(const std::string&) const override { return playing; }
    } short_audio;
    artc::VideoPlayer short_track(c,short_audio);
    Check(short_track.Start(movie,"9",false,true,1000,3000),"start movie with a shorter audio track");
    short_audio.position=200; short_track.Update(3500);
    Check(short_track.Active(),"speaker position controls video despite startup latency");
    short_audio.playing=false; short_track.Update(3600);
    Check(short_track.Active(),"audio drain continues from presented position without a jump");
    short_track.Update(4000); c.Draw();
    Check(!short_track.Active() && Pixel()[2]==255,
          "a stopped audio clock cannot strand the remaining video or its script wait");
    Check(messages.DoString("e:tag{'video',file='movie.mp4',skip=0}; assert(e:getScriptWaitReason().video)",
        "video wait"),"video tag establishes a script wait");
    messages.ClickAt(31,31); messages.RunEnterFrame();
    Check(messages.IsWaiting(),"unskippable movie consumes taps without advancing the scenario");
    Check(messages.DoString("e:tag{'video',file='movie.mp4',skip=2}; e:tag{'keyconfig',role=1,keys='27'}",
        "movie cancel role"),"configure movie cancel key");
    messages.ClickAt(31,31); messages.RunEnterFrame();
    Check(messages.IsWaiting(),"cancel role excludes ordinary pointer taps");
    messages.PushKeyDown(27); messages.RunEnterFrame(); messages.EndFrame();
    Check(!messages.IsWaiting(),"configured cancel key stops the movie and releases the wait");
    Check(messages.DoString("e:tag{'video',file='movie.mp4',skip=1}; e:overrideKey{key=1,status=0}",
        "movie key override"),"start a skippable movie with pointer input suppressed");
    messages.ClickAt(31,31); messages.RunEnterFrame(); messages.EndFrame();
    Check(messages.IsWaiting(),"suppressed pointer input does not cancel a skippable movie");
    Check(messages.DoString("e:overrideKey{key=1,status=-1}","restore movie input"),"restore physical pointer input");
    messages.ClickAt(31,31); messages.RunEnterFrame(); messages.EndFrame();
    Check(!messages.IsWaiting(),"restored pointer input can cancel the movie");
    // End-to-end [video] companion *_m alpha-mask probe:
    // movie.mp4 is pure red (BT.601 Y ~= 81 -> ~32% alpha when reused as *_m).
    // Over the solid blue background ("1", z=1), an unmasked layer video ("8", z=8)
    // hides blue (B < 30), while masked.mp4 automatically pairs masked_m.mp4 so
    // blue blends through.
    Check(messages.DoString("e:tag{'video',id='8',file='movie.mp4',loop=1}",
                            "unmasked layer video"),"start unmasked layer video via tag");
    c.Draw();
    const auto plain_px=At(16,16);
    Check(plain_px[0]>220 && plain_px[2]<30,
          "unmasked layer video renders opaque red over blue background");
    Check(messages.DoString("e:tag{'video',id='8',file=''}; e:tag{'lydel',id='8'}",
                            "stop unmasked layer video"),"remove unmasked layer video");
    Check(messages.DoString("e:tag{'video',id='8',file='masked.mp4',loop=1}",
                            "masked layer video"),"start companion-masked layer video via tag");
    c.Draw();
    const auto masked_px=At(16,16);
    Check(masked_px[0]>30 && masked_px[2]>100,
          "TagVideo probes *_m companion and composites Y-luma alpha over background");
    Check(messages.DoString("e:tag{'video',id='8',file=''}; e:tag{'lydel',id='8'}",
                            "stop masked layer video"),"remove masked layer video");
#endif
    c.ReleaseGl();c.Init(32,32);
    Check(c.SetPixels("1",blue,1,1),"shader background");c.SetProps("1",{{"w","32"},{"h","32"}});
    const uint8_t green[4]={0,255,0,255};
    Check(c.SetPixels("9.1",red,1,1) && c.SetPixels("9.2",green,1,1),"shader foreground parts");
    c.SetProps("9.1",{{"w","32"},{"h","32"}});
    c.SetProps("9.2",{{"left","8"},{"top","8"},{"w","16"},{"h","16"}});
    c.SetProps("9",{{"intermediate_render","2"},{"alpha","128"}});c.Draw();
    p=Pixel();Check(abs(p[1]-128)<=1 && abs(p[2]-127)<=1 && p[0]==0,
        "group opacity applies once after overlapping body/face parts");
    p=At(2,2);Check(abs(p[0]-128)<=1 && p[1]==0,"group preserves uncovered body pixels");
    c.SetProps("9",{{"negative","1"}});c.Draw();p=Pixel();
    Check(abs(p[0]-128)<=1 && p[1]==0 && p[2]==255,"negative filter applies to the composed group");
    c.SetProps("9",{{"negative","0"},{"grayscale","1"},{"alpha","255"}});c.Draw();p=Pixel();
    Check(abs(p[0]-150)<=1 && p[0]==p[1] && p[1]==p[2],"native grayscale luminance");
    // E4: fractional grayscale blends toward the native luma, and MODULATE2X
    // colours arrive as straight multiply factors (0x80 neutral).
    c.SetProps("9",{{"grayscale","0.5"}});c.Draw();p=Pixel();
    Check(abs(p[0]-75)<=2 && abs(p[1]-202)<=2 && abs(p[2]-75)<=2,
        "fractional grayscale blends toward the native luma");
    c.SetProps("9",{{"grayscale","0"},{"colormultiply","0x808080"}});c.Draw();p=Pixel();
    Check(p[0]==0 && abs(p[1]-128)<=1 && p[2]==0,
        "colormultiply applies the straight half-intensity factor");
    c.SetProps("9",{{"colormultiply","0xFFFFFF"}});c.Draw();
    // E9: native E-mote blend modes (bm). Multiply keeps the destination
    // alpha; reverse-subtract computes dst - premultiplied src.
    {
        const uint8_t half[4]={128,128,128,255};
        Check(c.SetPixels("31",half,1,1),"blend part");
        c.SetProps("31",{{"w","32"},{"h","32"},{"layermode","multiply"}});c.Draw();
        p=At(2,2);Check(abs(p[0]-128)<=1 && p[1]==0 && p[2]==0 && p[3]==255,
            "multiply blend scales the red body and keeps its alpha");
        const uint8_t white[4]={255,255,255,255};
        Check(c.SetPixels("31",white,1,1),"subtract part");
        c.SetProps("31",{{"layermode","subtract"}});c.Draw();
        p=At(2,2);Check(p[0]==0 && p[1]==0 && p[2]==0,"subtract blend clamps dst minus src");
        c.DeleteLayer("31");c.Draw();
    }
    // General affine is a local opt-in, shared by pixels, inverse rectangle
    // queries and ordinary (not mesh-deformed) stage-mask sources.
    {
        artc::Compositor affine;affine.Init(32,32);
        const uint8_t asymmetric[]={255,0,0,255, 0,255,0,255,
                                    0,0,255,255, 255,255,0,255};
        Check(affine.SetPixels("a",asymmetric,2,2),"upload asymmetric affine quad");
        glBindTexture(GL_TEXTURE_2D,affine.Layers().front().texture);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_NEAREST);
        Check(affine.SetLayerAffine("a",8,0,4,8,2,2),"set sheared quad affine");
        affine.Draw();
        Check(At(7,5)[0]>240 && At(7,5)[1]<10 && At(7,5)[2]<10 &&
              At(15,5)[1]>240 && At(15,5)[0]<10 &&
              At(11,13)[2]>240 && At(11,13)[0]<10 &&
              At(19,13)[0]>240 && At(19,13)[1]>240 && At(19,13)[2]<10,
              "affine quad preserves asymmetric UV pixels and top-down direction");
        Check(affine.HitLayers(8,6)==std::vector<std::string>{"a"} &&
              affine.HitLayers(3,16).empty(),"HitLayers inverts the same sheared quad as GL drawing");
        Check(affine.SetLayerAffine("a",-8,0,4,8,18,2),"set negative determinant affine");
        affine.Draw();
        Check(At(15,5)[0]>240 && At(15,5)[1]<10 && At(7,5)[1]>240 &&
              affine.HitLayer(16,6)=="a","reflected affine keeps UV direction and inverse hits");
        Check(affine.SetLayerAffine("a",0,0,4,8,2,2),"accept singular affine for GL");
        affine.Draw();
        Check(At(7,5)[0]==0 && affine.HitLayers(4,6).empty(),
              "zero first column produces no area, not a spurious fallback quad");
        affine.DeleteLayer("a");
        const uint8_t alpha_source[]={255,255,255,255, 255,255,255,255,
                                     255,255,255,0, 255,255,255,0};
        Check(affine.SetPixels("mask",alpha_source,2,2),"upload asymmetric affine mask source");
        glBindTexture(GL_TEXTURE_2D,affine.Layers().front().texture);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_NEAREST);
        Check(affine.SetLayerAffine("mask",8,0,4,8,2,2),"set mask source affine");
        const auto mask=affine.RenderStageMask(303,{"mask"});
        Check(mask!=0,"render ordinary affine stage-mask source");affine.DeleteLayer("mask");
        Check(affine.SetPixels("paint",red,1,1),"upload affine mask consumer");
        affine.SetProps("paint",{{"w","32"},{"h","32"}});
        affine.SetLayerStageMask("paint",mask);affine.Draw();
        Check(At(7,5)[0]>240 && At(15,5)[0]>240 && At(11,13)[0]==0 &&
              At(3,5)[0]==0 && At(25,5)[0]==0,
              "ordinary affine mask source shares geometry and asymmetric top-down alpha direction");
        affine.SetProps("paint",{{"intermediate_render","2"}});affine.Draw();
        Check(At(7,5)[0]>240 && At(11,13)[0]==0,
              "affine source stage mask stays top-down through an intermediate consumer");
        affine.ReleaseGl();
    }
    {
        using namespace emote_fixture;
        artc::Compositor affine;affine.Init(32,32);
        auto doc=Scene();
        auto& icon=doc.root.object["source"].object["images"].object["icon"].object["face"];
        const auto offset=doc.resources[icon.object["pixel"].resource].first;
        const uint8_t asymmetric[]={255,0,0,255, 0,255,0,255, 0,0,255,255, 255,255,0,255};
        std::copy(std::begin(asymmetric),std::end(asymmetric),doc.bytes.begin()+offset);
        auto& layers=doc.root.object["object"].object["actor"].object["motion"].object["idle"].object["layer"];
        layers=A({Node(0,"affine art",A({Key(0,2,O({{"src",S("src/images/face")},
            {"angle",N(45)},{"zx",N(.5)}}))}))});
        auto model=std::make_shared<artc::EmoteModel>();std::string error;
        Check(model->Load(doc,error),error.c_str());artc::EmoteScene scene;
        Check(scene.Load(model,error),error.c_str());
        affine.SetProps("scene",{{"left","16"},{"top","16"},{"zoom","800"}});
        Check(scene.Render(affine,"scene",0,{},error),error.c_str());
        for(const auto& l:affine.Layers())if(l.texture) {
            glBindTexture(GL_TEXTURE_2D,l.texture);
            glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_NEAREST);
        }
        affine.Draw();
        Check(At(16,10)[0]>240 && At(16,10)[1]<10 && At(18,16)[1]>240 && At(18,16)[0]<10 &&
              At(13,16)[2]>240 && At(13,16)[0]<10 && At(16,21)[0]>240 && At(16,21)[1]>240,
              "E-mote installs full 45-degree nonuniform affine with asymmetric pixel UVs");
        Check(affine.HitLayer(18,16)=="scene.000001.000000" && scene.HitTest(affine,"scene","affine art",18,16),
              "E-mote geometric hits and compositor inverse hits agree with GL affine art");
        scene.Remove(affine,"scene");affine.DeleteLayer("scene");
        layers=A({Node(1,"shape",A({Key(0,2,O({{"src",S("shape/rect")},
            {"coord",A({N(20),N(20)})},{"opa",N(128)}}))}),A({
            Node(0,"shape child",A({Key(0,2,O({{"src",S("src/images/face")},
                {"coord",A({N(-1),N(-1)})}}))}))}))});
        model=std::make_shared<artc::EmoteModel>();Check(model->Load(doc,error),error.c_str());
        Check(scene.Load(model,error),error.c_str());Check(scene.Render(affine,"scene",0,{},error),error.c_str());
        affine.Draw();
        const auto child=At(18,18);
        Check(child[0]+child[1]+child[2]>110 && child[0]+child[1]+child[2]<200 &&
              affine.HitLayer(18.5,18.5)=="scene.000001.000001.000000" &&
              scene.HitTest(affine,"scene","shape",20,20),
              "shape geometry leaf leaves child absolute placement and opacity applied exactly once in GL");
        affine.ReleaseGl();
    }
    // E9: stencil composite stage mask — the mask layer's alpha clips the
    // masked part (RenderStageMask + SetLayerStageMask).
    {
        const uint8_t mask_white[4]={255,255,255,255};
        Check(c.SetPixels("51",mask_white,1,1),"mask source part");
        c.SetProps("51",{{"left","4"},{"top","4"},{"w","8"},{"h","8"}});c.Draw();
        const uint32_t stage_mask=c.RenderStageMask(1,{"51"});
        Check(stage_mask!=0,"render stage mask");
        Check(c.SetPixels("52",red,1,1),"masked part");
        c.SetProps("52",{{"w","32"},{"h","32"}});
        c.SetLayerStageMask("52",stage_mask);
        c.Draw();
        Check(At(6,6)[0]>200 && At(20,20)[0]==0,
            "stage mask keeps the part inside the mask only");
        c.SetLayerStageMask("52",0);
        c.DeleteLayer("51");c.DeleteLayer("52");c.Draw();
    }
    {
        artc::Compositor masks;
        const uint8_t white[4]={255,255,255,255};
        for(int cycle=0;cycle<2;++cycle) {
            masks.Init(32,32);
            // Reuse the keys after ReleaseGl, but move both coverage regions
            // so stale mask contents cannot accidentally satisfy the checks.
            const int ax=cycle?20:4, bx=cycle?4:20;
            Check(masks.SetPixels("51",white,1,1),"independent mask A source");
            masks.SetProps("51",{{"left",std::to_string(ax)},{"top","4"},{"w","8"},{"h","24"}});
            const uint32_t mask_a=masks.RenderStageMask(101,{"51"});
            Check(mask_a!=0,"render independent mask A");
            masks.DeleteLayer("51");
            Check(masks.SetPixels("61",red,1,1),"independent mask A consumer");
            masks.SetProps("61",{{"w","32"},{"h","32"}});
            masks.SetLayerStageMask("61",mask_a);masks.Draw();
            Check(At(ax+2,6)[0]==255 && At(bx+2,22)[0]==0,
                "mask A initially covers only its own region");

            Check(masks.SetPixels("52",white,1,1),"independent mask B source");
            masks.SetProps("52",{{"left",std::to_string(bx)},{"top","4"},{"w","8"},{"h","24"}});
            const uint32_t mask_b=masks.RenderStageMask(202,{"52"});
            Check(mask_b!=0 && mask_b!=mask_a,"different mask keys own distinct textures");
            masks.DeleteLayer("52");
            Check(masks.SetPixels("62",green,1,1),"independent mask B consumer");
            masks.SetProps("62",{{"w","32"},{"h","32"}});
            masks.SetLayerStageMask("62",mask_b);masks.Draw();
            const auto a=At(ax+2,6), b=At(bx+2,22), gap=At(16,16);
            Check(a[0]==255 && a[1]==0 && b[0]==0 && b[1]==255 &&
                  gap[0]==0 && gap[1]==0,
                "creating mask B preserves mask A coverage for distinct same-frame consumers");
            Check(At(ax+2,22)[0]==255 && At(ax+2,22)[1]==0 &&
                  At(bx+2,6)[0]==0 && At(bx+2,6)[1]==255,
                "rebuilt masks never retain coverage from before GL release");
            masks.ReleaseGl();
            Check(!glIsTexture(mask_a) && !glIsTexture(mask_b),
                "GL release deletes both independently keyed mask textures");
        }
        // Unlike the symmetric coverage above, this catches stage-space Y
        // inversion without an already-red background hiding the error.
        masks.Init(32,32);
        Check(masks.SetPixels("51",white,1,1),"asymmetric stage mask source");
        masks.SetProps("51",{{"left","4"},{"top","4"},{"w","8"},{"h","8"}});
        const uint32_t top_mask=masks.RenderStageMask(101,{"51"});
        Check(top_mask!=0,"render asymmetric stage mask");masks.DeleteLayer("51");
        Check(masks.SetPixels("61",red,1,1),"asymmetric stage mask consumer");
        masks.SetProps("61",{{"w","32"},{"h","32"}});
        masks.SetLayerStageMask("61",top_mask);masks.Draw();
        const auto top=At(6,6), bottom=At(6,25);
        if(top[0]!=255 || bottom[0]!=0)
            std::cerr << "stage mask top red=" << int(top[0]) << " bottom red=" << int(bottom[0]) << '\n';
        Check(top[0]==255 && bottom[0]==0,"stage mask coverage keeps top-down stage coordinates");
        masks.SetProps("61",{{"intermediate_render","2"}});masks.Draw();
        Check(At(6,6)[0]==255 && At(6,25)[0]==0,
            "explicit intermediate stage mask keeps top-down stage coordinates");
        // Nest the masked layer so End composites into a top-down parent FBO,
        // rather than directly into the ordinary scene FBO.
        masks.RenameLayer("61","60.1");
        masks.SetProps("60",{{"intermediate_render","2"}});masks.Draw();
        Check(At(6,6)[0]==255 && At(6,25)[0]==0 && At(20,6)[0]==0,
            "nested intermediate stage mask keeps top-down stage coordinates");
        masks.ReleaseGl();
    }
    // Warped E9 mask sources use the same triangle positions and explicit UVs
    // as the ordinary leaf pass, not the layer's rectangular texture bounds.
    {
        artc::Compositor warped;warped.Init(32,32);
        const uint8_t alpha_uv[]={255,255,255,0, 255,255,255,255,
                                  255,255,255,255, 255,255,255,128};
        const std::vector<float> triangle={0,0,1,0, 24,0,0,0, 0,24,1,1};
        Check(warped.SetPixels("shape",alpha_uv,2,2),"upload warped mask asymmetric alpha");
        warped.SetProps("shape",{{"left","4"},{"top","4"},{"w","24"},{"h","24"}});
        warped.SetLayerMesh("shape",triangle);
        glBindTexture(GL_TEXTURE_2D,warped.Layers().front().texture);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_NEAREST);
        warped.Draw();
        Check(At(7,7)[0]==255 && At(21,7)[0]==0 && abs(At(7,21)[0]-128)<=1 && At(23,23)[0]==0,
            "synthetic mesh leaf establishes nonrectangular geometry and asymmetric UV alpha");
        // Keep the existing source-alpha policy: positive layer opacity gates
        // eligibility but is not multiplied into the sampled texture alpha.
        warped.SetProps("shape",{{"alpha","64"},{"intermediate_render","2"},{"clip","0,0,1,1"}});
        const auto mask=warped.RenderStageMask(401,{"shape"});
        Check(mask!=0,"render warped triangle stage mask");
        // The source's own mask/effect must not be recursively evaluated, even
        // when it names the very target being rebuilt (texture feedback).
        warped.SetLayerStageMask("shape",mask);
        Check(warped.RenderStageMask(401,{"shape"})==mask,"rebuild warped mask without source-effect feedback");
        warped.DeleteLayer("shape");
        Check(warped.SetPixels("paint",red,1,1),"upload warped mask consumer");
        warped.SetProps("paint",{{"w","32"},{"h","32"}});
        warped.SetLayerStageMask("paint",mask);warped.Draw();
        auto check_warped=[&]() {
            Check(At(7,7)[0]==255 && At(21,7)[0]==0 && abs(At(7,21)[0]-128)<=1 &&
                  At(23,23)[0]==0 && At(7,28)[0]==0,
                "warped stage-mask consumer matches triangle geometry, explicit UV alpha and top-down stage Y");
        };
        check_warped();
        warped.SetProps("paint",{{"intermediate_render","2"}});warped.Draw();check_warped();
        warped.RenameLayer("paint","group.paint");
        warped.SetProps("group",{{"intermediate_render","2"}});warped.Draw();check_warped();
        warped.ReleaseGl();
        Check(!glIsTexture(mask),"release warped mask GL target");
    }
    {
        artc::Compositor warped;warped.Init(32,32);
        const uint8_t alpha_uv[]={255,255,255,0, 255,255,255,255,
                                  255,255,255,255, 255,255,255,128};
        Check(warped.SetPixels("parent.shape",alpha_uv,2,2),"upload full-affine warped mask source");
        warped.SetProps("parent.shape",{{"w","24"},{"h","24"}});
        warped.SetLayerMesh("parent.shape",{0,0,1,0, 24,0,0,0, 0,24,1,1});
        Check(warped.SetLayerAffine("parent.shape",1,.25f,.5f,.75f,2,2),"install warped mask full affine");
        warped.SetProps("parent",{{"alpha","128"}});
        Check(warped.SetLayerAffine("parent",1,.25f,0,1,1,1),"install warped mask ancestor affine");
        for(const auto& layer:warped.Layers())if(layer.texture) {
            glBindTexture(GL_TEXTURE_2D,layer.texture);
            glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_NEAREST);
        }
        const auto mask=warped.RenderStageMask(402,{"parent.shape"});
        Check(mask!=0,"render full-affine warped mask");
        warped.DeleteLayer("parent.shape");warped.DeleteLayer("parent");
        Check(warped.SetPixels("paint",red,1,1),"upload full-affine warped mask consumer");
        warped.SetProps("paint",{{"w","32"},{"h","32"}});
        warped.SetLayerStageMask("paint",mask);warped.Draw();
        Check(At(8,8)[0]==255 && At(22,15)[0]==0 && abs(At(15,20)[0]-128)<=1 && At(30,28)[0]==0,
            "warped mask composes full local and ancestor affine without reducing to a quad or TRS");
        warped.ReleaseGl();
    }
    {
        artc::Compositor warped;
        const uint8_t white[4]={255,255,255,255};
        for(int cycle=0;cycle<2;++cycle) {
            warped.Init(32,32);
            const int y=cycle?20:2;
            uint32_t targets[2]={};
            for(int i=0;i<2;++i) {
                const int x=i?20:2;
                Check(warped.SetPixels("shape",white,1,1),"upload independently keyed warped mask source");
                warped.SetProps("shape",{{"left",std::to_string(x)},{"top",std::to_string(y)},{"w","8"},{"h","8"}});
                warped.SetLayerMesh("shape",{0,0,0,0, 8,0,1,0, 0,8,0,1});
                targets[i]=warped.RenderStageMask(410+i,{"shape"});
                Check(targets[i]!=0 && (!i || targets[i]!=targets[0]),"warped mask keys have independent targets");
                warped.DeleteLayer("shape");
                const std::string id=i?"paintB":"paintA";
                Check(warped.SetPixels(id,i?green:red,1,1),"upload independently keyed warped mask consumer");
                warped.SetProps(id,{{"w","32"},{"h","32"}});
                warped.SetLayerStageMask(id,targets[i]);
            }
            warped.Draw();
            Check(At(3,y+1)[0]==255 && At(3,y+1)[1]==0 && At(21,y+1)[1]==255 && At(21,y+1)[0]==0 &&
                  At(8,y+6)[0]==0 && At(26,y+6)[1]==0 && At(3,cycle?3:21)[0]==0,
                "independent warped mask consumers preserve triangle coverage across key creation and GL rebuild");
            warped.ReleaseGl();
            Check(!glIsTexture(targets[0]) && !glIsTexture(targets[1]),"release every independently keyed warped mask");
        }
    }
    {
        artc::Compositor bounds;bounds.Init(32,32);
        const uint8_t white[4]={255,255,255,255};
        Check(bounds.SetPixels("shape",white,1,1),"upload mask mesh boundary source");
        bounds.SetProps("shape",{{"left","4"},{"top","4"},{"w","8"},{"h","8"}});
        Check(bounds.SetPixels("paint",red,1,1),"upload mask mesh boundary consumer");
        bounds.SetProps("paint",{{"w","32"},{"h","32"}});
        const auto target=bounds.RenderStageMask(420,{"shape"});
        Check(target!=0,"create boundary mask target");
        bounds.SetLayerStageMask("paint",target);
        auto check_mesh=[&](const std::vector<float>& mesh,bool rendered,int inside,int corner,const char* why) {
            bounds.SetProps("shape",{{"visible","1"}});
            bounds.SetLayerMesh("shape",mesh);
            Check(bounds.RenderStageMask(420,{"shape"})==(rendered?target:0),why);
            // Hide only after capturing alpha so the raw source never paints
            // over the consumer, and invalid vertices never enter Draw().
            bounds.SetProps("shape",{{"visible","0"}});bounds.Draw();
            Check(At(5,5)[0]==inside && At(10,10)[0]==corner,why);
        };
        check_mesh({0,0,0,0, 8,0,1,0, 0,8,0,1},true,255,0,"boundary mesh triangle clips its far corner");
        check_mesh({},true,255,255,"empty SetLayerMesh restores the quad mask");
        check_mesh({0,0,0},true,255,255,"misaligned mesh size follows the leaf quad fallback");
        check_mesh({0,0,0,0},true,0,0,"incomplete triangle list draws no accidental quad");
        check_mesh({0,0,0,0, 8,0,1,0, 0,8,0,1, 8,8,1,1},true,255,0,
            "complete xyuv vertices with an incomplete trailing triangle match GL_TRIANGLES");
        check_mesh({0,0,0,0, INFINITY,0,1,0, 0,8,0,1},false,0,0,
            "nonfinite mask mesh coordinates safely leave cleared coverage");
        check_mesh({0,0,NAN,0, 8,0,1,0, 0,8,0,1},false,0,0,
            "nonfinite mask mesh UVs safely leave cleared coverage");
        bounds.ReleaseGl();
    }
    c.SetProps("9",{{"grayscale","0"}});
    Check(messages.DoString("e:tag{'lyshader',id='tint',file='filter.glsl'};e:tag{'lyshader',id='uv',file='uv.glsl'}",
        "load game shader"),"lyshader loads source through the resource resolver");
    c.SetProps("9",{{"shader","tint"},{"shaderconstant","red,green,blue"},{"red","1"},{"green","0.5"},{"blue","1"}});
    c.Draw();p=Pixel();Check(abs(p[1]-128)<=1,"custom GLSL executes on the actual layer subtree");
    // Invisible layers can supply a custom sampler without entering the scene.
    Check(c.SetPixels("99",blue,1,1),"custom shader auxiliary texture");c.SetProps("99",{{"visible","0"}});
    c.SetProps("9",{{"shadertexture","textureUser"},{"textureUser","99"},{"userMix","1"}});c.Draw();
    Check(Pixel()[2]==255 && Pixel()[1]==0,"shadertexture resolves an invisible layer");
    c.SetProps("9",{{"shader","uv"}});c.Draw();
    Check(At(2,2)[1]<30 && At(2,29)[1]>220,"native shader coordinates are top-down after offscreen composition");
    c.SetProps("9",{{"shader",""},{"negative","1"}});
    c.SetProps("9.2",{{"intermediate_render","2"},{"negative","1"}});c.Draw();
    p=Pixel();Check(p[1]==255 && p[0]==0 && p[2]==0,"nested shader passes apply child then parent effects");
    // Half-transparent screen blending must attenuate the destination by the
    // premultiplied source, rather than its full straight-alpha color.
    c.DeleteLayer("9.2");c.SetProps("9",{{"negative","0"},{"layermode","screen"},{"alpha","128"}});
    const uint8_t grey[4]={128,128,128,255};c.SetPixels("1",grey,1,1);c.SetProps("1",{{"w","32"},{"h","32"}});
    c.Draw();p=Pixel();Check(abs(p[0]-192)<=1 && p[1]==128 && p[2]==128,"screen respects group opacity");
    c.SetProps("9",{{"layermode","add"}});c.Draw();p=Pixel();
    Check(p[0]==255 && p[1]==128 && p[2]==128,"additive group composition");
    c.SetProps("9",{{"alpha","0"}});c.Draw();p=Pixel();
    Check(p[0]==128 && p[1]==128 && p[2]==128,"zero-opacity shader group produces no pixels");
    c.DeleteLayer("9");c.SetPixels("1",blue,1,1);c.SetProps("1",{{"w","32"},{"h","32"}});
    c.SetPixels("9.1",red,1,1);c.SetProps("9.1",{{"w","16"},{"h","16"}});
    c.SetProps("9",{{"left","8"},{"top","8"},{"intermediate_render","1"},
        {"intermediate_render_mask","mask.tga"},{"alpha","128"}});c.Draw();
    Check(abs(At(9,9)[0]-128)<=1 && abs(At(9,13)[0]-64)<=2 && At(14,9)[0]==0 && At(18,9)[0]==0,
        "local grayscale mask multiplies alpha once and never extends its border pixels");
    c.SetProps("9",{{"clip","0,0,8,4"}});c.Draw();
    Check(abs(At(9,9)[0]-128)<=1 && At(9,13)[0]==0,"intermediate clip intersects the mask");
    c.SetProps("9",{{"left","16"},{"rotate","90"}});c.Draw();
    Check(abs(At(15,9)[0]-128)<=1 && At(15,14)[0]==0 && At(11,9)[0]==0,
        "mask and clip follow the effect group's rotated local coordinates");
    c.SetProps("9",{{"intermediate_render_mask",""},{"clip","0,0,0,0"}});c.Draw();
    Check(At(15,9)[0]==0,"zero-sized group clip renders no content");
    c.SetProps("9",{{"intermediate_render","0"},{"alpha","255"}});c.Draw();
    Check(At(15,9)[0]==255,"disabling the intermediate clip restores its children");
    c.ReleaseGl();c.Init(32,32);
    c.SetPixels("9.1",red,1,1);c.SetProps("9.1",{{"w","16"},{"h","16"}});
    c.SetProps("9",{{"intermediate_render","2"},{"intermediate_render_mask","mask.tga"}});c.Draw();
    Check(At(1,1)[0]==255 && At(6,1)[0]==0,"mask textures reload after GL resource release");
    Check(messages.DoString("e:setMagicPath{'coverage','mask.tga'};e:tag{'lyprop',id='9',intermediate_render_mask=':coverage'}",
        "mask path alias"),"mask tag resolves the same resource aliases as image loading");c.Draw();
    Check(At(1,1)[0]==255 && At(6,1)[0]==0 && c.Layers().back().effect.mask=="mask.tga","resolved mask retains its clipping result");
    c.ReleaseGl();c.Init(32,32);
    {
        artc::Compositor order;order.Init(32,32);order.SetPackManager(&packs);
        auto fill=[&](const std::string& id,const uint8_t* color) {
            Check(order.SetPixels(id,color,1,1),"synthetic ordering texture");
            order.SetProps(id,{{"w","32"},{"h","32"}});
        };
        const std::array<std::string,3> ids={"30.000001.000000",
            "30.000001.000001.000000","30.000001.000000.5"};
        // The previous pairwise comparator formed A<X, X<B, B<A for these
        // mixed flagged/unflagged layers. Every insertion permutation must now
        // have the same deterministic result (including the ordinary member).
        std::array<int,3> permutation={0,1,2};std::string expected;
        do {
            order.DeleteLayer("30");
            for(int i:permutation) {
                fill(ids[size_t(i)],i==0?red:(i==1?green:blue));
                if(i<2) {
                    order.SetLayerEmoteTree(ids[size_t(i)],true);
                    order.SetLayerEmoteOrder(ids[size_t(i)],"30",-1);
                }
            }
            const auto description=order.DescribeDrawList(20);
            if(expected.empty())expected=description;
            Check(description==expected,"mixed E-mote/ordinary ordering is insertion-independent across all six permutations");
            const auto a=description.find(ids[0]+"["),b=description.find(ids[1]+"["),x=description.find(ids[2]+"[");
            Check(x<b && b<a,"virtual postorder keys replace the mixed-layer comparison cycle");
            order.Draw();Check(Pixel()[0]==255 && Pixel()[1]==0,
                "same-node child components are behind the node's own art");
        } while(std::next_permutation(permutation.begin(),permutation.end()));
        artc::CompositorOrderRegression::AllocationFree(order);
        // Runtime Z is the primary local channel; explicit paint is retained
        // only as a same-Z extension. Finite keys keep strict ordering valid.
        const auto before_invalid=order.DescribeDrawList(20);const auto invalid_rev=order.Revision();
        Check(!order.SetLayerEmoteOrder(ids[0],"30",0,INFINITY) &&
              !order.SetLayerEmoteOrder(ids[0],"30",0,std::nan("")) &&
              order.Revision()==invalid_rev && order.DescribeDrawList(20)==before_invalid,
              "non-finite effective Z rejects atomically without invalidating total-order keys");
        order.SetLayerEmoteOrder(ids[0],"30",0,-5);order.SetLayerPaint(ids[0],100);
        order.SetLayerEmoteOrder(ids[1],"30",1,5);order.SetLayerPaint(ids[1],-100);
        auto z_description=order.DescribeDrawList(20);
        Check(z_description.find(ids[0]+"[")<z_description.find(ids[1]+"["),
              "effective Z precedes explicit paint and compatibility rank within a boundary");
        const auto changed_rev=order.Revision();
        order.SetLayerEmoteOrder(ids[0],"30",0,-5);
        Check(order.Revision()==changed_rev,"publishing identical effective Z does not bump revision");
        order.SetLayerEmoteOrder(ids[0],"30",0,8);
        Check(order.Revision()>changed_rev,"a Z-only change bumps redraw revision");
        artc::CompositorOrderRegression::AllocationFree(order);
        order.DeleteLayer("30");
        fill("1",blue);
        for(const std::string owner:{"30","40"}) {
            fill(owner+".000001.000000",red);
            fill(owner+".000002.000000",green);
            order.SetLayerEmoteOrder(owner+".000001.000000",owner,0);
            order.SetLayerEmoteOrder(owner+".000002.000000",owner,1);
            order.SetLayerPaint(owner+".000002.000000",-3);
        }
        auto description=order.DescribeDrawList(20);
        Check(description.find(" 1[")<description.find(" 30.000002.000000[") &&
              description.find(" 30.000002.000000[")<description.find(" 30.000001.000000[") &&
              description.find(" 30.000001.000000[")<description.find(" 40.000002.000000[") &&
              description.find(" 40.000002.000000[")<description.find(" 40.000001.000000["),
              "background then two owner blocks, with local paint but no cross-owner interleaving");
        // Use an uncovered negative-paint part: it must not disappear behind
        // the background or escape its owner/ancestor effects.
        order.DeleteLayer("40");order.DeleteLayer("30.000001.000000");
        order.SetProps("30",{{"grayscale","1"}});order.Draw();
        Check(abs(Pixel()[0]-150)<=1 && Pixel()[0]==Pixel()[1] && Pixel()[1]==Pixel()[2],
            "negative-paint content remains above background and inside parent grayscale");
        Check(order.LoadShader("tint","filter.glsl"),"load owner sorting shader fixture");
        order.SetProps("30",{{"shader","tint"},{"red","1"},{"green","0.5"},{"blue","1"}});order.Draw();
        Check(Pixel()[0]==0 && abs(Pixel()[1]-128)<=1 && Pixel()[2]==0,
            "negative-paint content remains inside the parent custom shader");
        order.SetProps("30",{{"shader",""}});
        order.SetProps("30",{{"intermediate_render","2"},{"alpha","128"},{"clip","0,0,16,16"}});order.Draw();
        Check(abs(At(4,4)[0]-75)<=2 && abs(At(4,4)[2]-202)<=2 && At(24,24)[2]==255 && At(24,24)[0]==0,
            "negative-paint content retains parent intermediate opacity and local clip coverage");
        // A nested real effect is an indivisible boundary, even if one child
        // asks to paint before both its group and its sibling group.
        order.SetProps("30",{{"grayscale","0"},{"alpha","255"},{"clip","0,0,32,32"}});
        order.DeleteLayer("30.000002.000000");
        order.SetProps("30.1",{{"grayscale","1"}});
        fill("30.1.1",green);order.SetLayerEmoteOrder("30.1.1","30",2);order.SetLayerPaint("30.1.1",-9);
        fill("30.2",red);order.SetLayerEmoteOrder("30.2","30",3);order.Draw();
        description=order.DescribeDrawList(20);
        Check(description.find(" 30.2[")<description.find(" 30.1.1[") && abs(Pixel()[0]-150)<=1 && Pixel()[0]==Pixel()[1],
            "nested effect descendants stay with their group instead of sorting out through negative paint");
        artc::CompositorOrderRegression::AllocationFree(order);
        // Repeat the owner/effect invariants with actual Z instead of paint.
        order.DeleteLayer("30");order.DeleteLayer("40");
        fill("30.1",green);order.SetLayerEmoteOrder("30.1","30",0,-100);
        fill("40.1",red);order.SetLayerEmoteOrder("40.1","40",0,-1000);
        order.Draw();description=order.DescribeDrawList(20);
        Check(Pixel()[0]==255 && description.find(" 30.1[")<description.find(" 40.1["),
              "two owner-local Z domains remain external-ID blocks instead of globally interleaving");
        order.DeleteLayer("40");order.SetProps("30",{{"grayscale","1"}});order.Draw();
        Check(abs(Pixel()[0]-150)<=1 && Pixel()[0]==Pixel()[1] && Pixel()[1]==Pixel()[2],
              "negative Z stays above ordinary background and inside owner grayscale");
        order.SetProps("30",{{"shader","tint"},{"red","1"},{"green","0.5"},{"blue","1"}});order.Draw();
        Check(Pixel()[0]==0 && abs(Pixel()[1]-128)<=1 && Pixel()[2]==0,
              "negative Z remains in owner custom shader");
        order.SetProps("30",{{"shader",""},{"intermediate_render","2"},{"alpha","128"},{"clip","0,0,16,16"}});order.Draw();
        Check(abs(At(4,4)[0]-75)<=2 && abs(At(4,4)[2]-202)<=2 && At(24,24)[2]==255 && At(24,24)[0]==0,
              "negative Z retains owner intermediate opacity and local clip");
        order.DeleteLayer("30");
        order.SetProps("30.1",{{"grayscale","1"}});
        fill("30.1.1",green);order.SetLayerEmoteOrder("30.1.1","30",0,-100);
        fill("30.2",red);order.SetLayerEmoteOrder("30.2","30",1,-5);
        order.Draw();description=order.DescribeDrawList(20);
        Check(description.find(" 30.2[")<description.find(" 30.1.1[") && abs(Pixel()[0]-150)<=1,
              "negative descendant Z cannot leave the enclosing indivisible nested effect group");
        artc::CompositorOrderRegression::AllocationFree(order);
        // An effect may also live above the scene owner. Both owner blocks and
        // ordinary siblings must still be enclosed by that pre-existing group.
        order.DeleteLayer("30");
        order.SetProps("30",{{"grayscale","1"},{"intermediate_render","2"}});
        fill("30.10.1",green);order.SetLayerEmoteOrder("30.10.1","30.10",0);order.SetLayerPaint("30.10.1",-9);
        fill("30.20.1",red);order.SetLayerEmoteOrder("30.20.1","30.20",0);order.SetLayerPaint("30.20.1",-2);
        order.Draw();Check(abs(Pixel()[0]-76)<=1 && Pixel()[0]==Pixel()[1] && Pixel()[1]==Pixel()[2],
            "common ancestor effect encloses both external owner blocks with negative paint");
        order.SetLayerEmoteOrder("30.10.1","30.10",0,1000);
        order.SetLayerEmoteOrder("30.20.1","30.20",0,-1000);
        order.Draw();Check(abs(Pixel()[0]-76)<=1 && Pixel()[0]==Pixel()[1] && Pixel()[1]==Pixel()[2],
            "common ancestor effect still encloses both owner blocks with opposite runtime Z");
        artc::CompositorOrderRegression::AllocationFree(order);
        // Ordinary UI keeps ID ordering and message_overlay takes precedence;
        // stale/local paint metadata cannot reorder layers outside an owner.
        order.DeleteLayer("30");order.DeleteLayer("1");
        fill("500.d.1",red);fill("500.0",green);fill("1.80",blue);
        order.SetLayerPaint("500.0",-9);order.SetLayerPaint("1.80",9);
        description=order.DescribeDrawList(20);
        Check(description.find(" 1.80[")<description.find(" 500.0[") &&
              description.find(" 500.0[")<description.find(" 500.d.1["),"ordinary UI preserves its original ID order");
        order.SetMessageLayered("1.80",false);order.Draw();
        Check(Pixel()[2]==255,"message overlay remains above numeric UI regardless of paint");
        order.ReleaseGl();
    }
    {
        artc::Compositor order;order.Init(32,32);
        auto fill=[&](const std::string& id,const uint8_t* color) {
            Check(order.SetPixels(id,color,1,1),"owner lifecycle synthetic texture");
            order.SetProps(id,{{"w","32"},{"h","32"}});
        };
        auto layer=[&](const std::string& id)->const artc::Layer& {
            for(const auto& l:order.Layers())if(l.id==id)return l;
            Check(false,"owner lifecycle resident layer exists");std::abort();
        };
        fill("30.1",red);fill("30.2",green);
        Check(order.SetLayerEmoteOrder("30.1","30",1) && order.SetLayerEmoteOrder("30.2","30",0),
            "register disjoint owner members");
        order.SetLayerEmoteOrder("30.1","30",1,8);
        order.SetLayerEmoteOrder("30.2","30",0,-8);
        Check(order.RenameLayer("30","40"),"rename complete owner subtree");
        Check(layer("40.1").effect.emote_owner=="40" && layer("40.2").effect.emote_owner=="40" &&
              layer("40.1").effect.emote_order==1 && layer("40.2").effect.emote_order==0 &&
              layer("40.1").effect.emote_z==8 && layer("40.2").effect.emote_z==-8,
            "whole-owner rename maps owner metadata while retaining local ranks");
        order.Draw();Check(Pixel()[0]==255 && order.HitLayer(8,8)=="40.1" && order.HitLayers(8,8).front()=="40.1",
            "renamed owner preserves pixels and both hit-query priority orders");
        fill("30.1",blue);fill("30.2",green);order.SetLayerPaint("30.1",9);
        auto description=order.DescribeDrawList(20);
        Check(description.find(" 30.1[")<description.find(" 30.2["),"old owner ID reuse has no ghost registration affecting ordinary layers");
        Check(order.SetLayerEmoteOrder("30.1","30.1",0),"old owner ID can be reused by a nested disjoint owner");
        order.DeleteLayer("30");
        Check(order.RenameLayer("40.1","50.1"),"move a member out of its owner");
        Check(layer("50.1").effect.emote_owner.empty() && layer("50.1").effect.emote_order==-1 &&
               !layer("50.1").effect.emote_tree && layer("50.1").effect.emote_z==0,
               "moved-out member is unregistered and loses foreign Z");
        order.SetLayerPaint("40.2",-9);
        Check(order.RenameLayer("40.2","50.2"),"move last member out of its owner");
        Check(layer("50.2").effect.emote_owner.empty() && layer("50.2").effect.emote_order==-1 &&
               layer("50.2").effect.paint==0 && layer("50.2").effect.emote_z==0,
               "move out clears source owner paint, rank and Z");
        fill("40.1",green);Check(order.SetLayerEmoteOrder("40.1","40.1",0),
            "moving final member removes source owner registration");
        order.DeleteLayer("40");
        fill("60.1",green);Check(order.SetLayerEmoteOrder("60.1","60",0),"register destination owner");
        Check(order.SetLayerEmoteOrder("50.1","50",7),"register reparent source");order.SetLayerPaint("50.1",-9);
        Check(order.RenameLayer("50.1","60.2"),"reparent single member into different owner");
        Check(layer("60.2").effect.emote_owner.empty() && layer("60.2").effect.emote_order==-1 &&
              layer("60.2").effect.paint==0,"destination must not inherit foreign owner rank or paint");
        Check(order.SetLayerEmoteOrder("60.2","60",-1),"reparented member can explicitly register destination fallback rank");
        order.Draw();Check(Pixel()[0]==255 && order.HitLayer(8,8)=="60.2","unranked reparent uses destination fallback order");
        Check(order.RenameLayer("60","40.1") && layer("40.1.1").effect.emote_owner=="40.1" &&
              layer("40.1.2").effect.emote_owner=="40.1",
            "owner can move into an unregistered destination subtree");
        // Reset for atomic owner-conflict rejection, including equal-owner merge.
        order.DeleteLayer("40");order.DeleteLayer("60");order.DeleteLayer("50");
        fill("30.1",red);fill("40.1",green);
        Check(order.SetLayerEmoteOrder("30.1","30",0) && order.SetLayerEmoteOrder("40.1","40",0),"two lifecycle owners");
        const auto before=order.DescribeDrawList(20);const auto rev=order.Revision();
        Check(!order.RenameLayer("30","40.2") && !order.RenameLayer("30","40") &&
              order.DescribeDrawList(20)==before && order.Revision()==rev,
            "whole-owner rename rejects nested-owner and equal-owner merges atomically");
        order.DeleteLayer("30");order.DeleteLayer("40");
        fill("30.9",red);fill("30.1.a",green);fill("30.1.b",blue);
        Check(order.SetLayerEmoteOrder("30.9","30",1),"register outer owner");
        const auto outer_revision=order.Revision();
        Check(!order.SetLayerEmoteOrder("30.1.a","30.1",0) &&
              !order.SetLayerEmoteOrder("30.1.b","30.1",2) && order.Revision()==outer_revision &&
              layer("30.1.a").effect.emote_owner.empty() && layer("30.1.b").effect.emote_owner.empty(),
            "nested owner registrations are rejected without mutation, not merged across local ranks");
        Check(order.SetLayerEmoteOrder("30.9","",99),"explicit unregister outer owner");
        Check(order.SetLayerEmoteOrder("30.1.a","30.1",0) && order.SetLayerEmoteOrder("30.1.b","30.1",2),
            "nested owner may register after outer owner is unregistered");
        const auto nested_revision=order.Revision();
        Check(!order.SetLayerEmoteOrder("30.9","30",1) && order.Revision()==nested_revision,
            "overlap is rejected in reverse registration order too");
        description=order.DescribeDrawList(20);
        Check(description.find(" 30.1.a[")<description.find(" 30.1.b[") &&
              description.find(" 30.1.b[")<description.find(" 30.9["),"accepted nested scene stays contiguous beside ordinary outer sibling");
        order.DeleteLayer("30.1");
        Check(order.SetLayerEmoteOrder("30.9","30",1),"deleting last nested registration releases overlapping owner namespace");
        order.DeleteLayer("30");fill("30.1",red);fill("30.2",green);order.SetLayerPaint("30.1",9);
        description=order.DescribeDrawList(20);
        Check(description.find(" 30.1[")<description.find(" 30.2["),"delete then ordinary ID reuse has no ghost owner");
        Check(!order.SetLayerEmoteOrder("missing.1","missing",0) &&
              !order.SetLayerEmoteOrder("30.1","40",0),"absent and nonmember registration rejected");
        order.DeleteLayer("30");
        fill("30.1",red);fill("40.1",green);fill("30.2",blue);
        Check(order.SetLayerEmoteOrder("30.1","30",0) && order.SetLayerEmoteOrder("40.1","40",0),
            "ordinary attachment migration source and destination owners");
        order.SetLayerPaint("30.2",-9);order.SetLayerEmoteTree("30.2",true);
        Check(order.RenameLayer("30.2","40.2") && layer("40.2").effect.emote_owner.empty() &&
              layer("40.2").effect.paint==0 && layer("40.2").effect.emote_order==-1 &&
              !layer("40.2").effect.emote_tree,
            "ordinary cross-owner attachment clears source-local hint, rank and marker");
        order.Draw();Check(Pixel()[2]==255 && order.HitLayer(8,8)=="40.2",
            "ordinary cross-owner attachment does not bring negative paint into destination");
        order.SetLayerPaint("40.2",-9);order.SetLayerEmoteTree("40.2",true);
        Check(order.RenameLayer("40.2","50.2") && layer("50.2").effect.paint==0 &&
              layer("50.2").effect.emote_order==-1 && !layer("50.2").effect.emote_tree,
            "ordinary attachment moved out of all owners clears source-local metadata");
        Check(order.RenameLayer("50.2","40.2"),"return ordinary attachment to destination owner");
        order.SetLayerPaint("40.2",-9);
        Check(order.RenameLayer("40.2","40.3") && layer("40.3").effect.paint==-9,
            "ordinary attachment rename within one owner retains its local hint");
        order.Draw();Check(Pixel()[1]==255 && order.HitLayer(8,8)=="40.1",
            "same-owner ordinary attachment keeps negative paint behind registered art");
        Check(order.RenameLayer("40","60") && layer("60.3").effect.emote_owner.empty() &&
              layer("60.3").effect.paint==-9 && layer("60.1").effect.emote_owner=="60",
            "whole-owner rename preserves ordinary attachment hints alongside mapped registrations");
        order.Draw();Check(Pixel()[1]==255 && order.HitLayer(8,8)=="60.1",
            "whole-owner move preserves ordinary attachment relative paint order");
        order.DeleteLayer("60");order.DeleteLayer("30");
        fill("30.1",red);fill("30.2",green);order.SetLayerPaint("30.1",9);
        // Defensive source filtering: malformed legacy/stale metadata outside
        // its declared subtree must not establish a phantom owner or rank.
        fill("70.1",blue);
        auto& stale=const_cast<artc::Layer&>(layer("70.1"));
        stale.effect.emote_owner="30";stale.effect.emote_order=0;
        description=order.DescribeDrawList(20);
        Check(description.find(" 30.1[")<description.find(" 30.2[") &&
              order.SetLayerEmoteOrder("30.1","30.1",0),
            "only valid resident registrations may supply owner roots");
        order.DeleteLayer("30");order.DeleteLayer("70");
        fill("20.30.1",red);fill("20.30.2",green);
        Check(order.SetLayerEmoteOrder("20.30.1","20.30",1) &&
              order.SetLayerEmoteOrder("20.30.2","20.30",0) && order.RenameLayer("20","50") &&
              layer("50.30.1").effect.emote_owner=="50.30" &&
              layer("50.30.2").effect.emote_owner=="50.30",
            "renaming an owner's ancestor maps owner metadata as well as layer IDs");
        order.Draw();Check(Pixel()[0]==255 && order.HitLayer(8,8)=="50.30.1",
            "ancestor rename preserves owner-local paint and hit order");
        artc::CompositorOrderRegression::AllocationFree(order);
        order.ReleaseGl();
    }
    {
        using namespace emote_fixture;
        auto doc=Scene();
        auto& motion=doc.root.object["object"].object["actor"].object["motion"].object["idle"];
        motion.object["layer"]=A({
            Node(0,"body",A({Key(0,2,O({{"src",S("src/images/body")},{"coord",A({N(8),N(8),N(0)})}}))})),
            Node(0,"face",A({Key(0,2,O({{"src",S("src/images/face")},{"coord",A({N(8),N(8),N(0)})}}))}))});
        motion.object["priority"]=A({O({{"time",N(0)},{"content",A({N(0),N(1)})}}),
            O({{"time",N(5)},{"content",A({N(1),N(0)})}})});
        auto model=std::make_shared<artc::EmoteModel>();std::string error;
        Check(model->Load(doc,error),error.c_str());artc::EmoteScene scene;
        Check(scene.Load(model,error),error.c_str());
        Check(scene.Render(c,"30",0,{},error),error.c_str());c.Draw();
        Check(At(8,8)[0]==255 && At(8,8)[1]==0,"motion.priority controls actual rendered order, not only Evaluate vector order");
        Check(c.HitLayer(8,8)=="30.000001.000000" && c.HitLayers(8,8).front()=="30.000001.000000",
            "both hit queries follow first priority keyframe's visible top part");
        const auto first=c.DescribeDrawList(20);
        Check(scene.Render(c,"30",5,{},error),error.c_str());c.Draw();
        Check(At(8,8)[0]==0 && At(8,8)[1]==255 && c.DescribeDrawList(20)!=first,
            "priority keyframe changes compositor order without changing original-index layer IDs");
        Check(c.HitLayer(8,8)=="30.000002.000000" && c.HitLayers(8,8).front()=="30.000002.000000",
            "both hit queries follow changed motion.priority instead of original-index ID order");
        Check(c.GetLayerInfo("30.000001.000000").found && c.GetLayerInfo("30.000002.000000").found,
            "priority preserves layer identity across frames");
        c.ReleaseGl();c.Init(32,32);
    }
    {
        using namespace emote_fixture;
        // Stencil masks are resolved per masked part and per owner. Two mask
        // sources share one label (left/right), and one model is installed by
        // two owners with the same label list: each masked part is clipped to
        // ITS nearest source, never to a mask built for a sibling or another
        // owner. Synthetic art only; red body clipped by green face masks.
        auto doc=Scene();
        auto picture=[](const char* label,const char* src,double x,double z,double scale) {
            return Node(0,label,A({Key(0,2,O({{"src",S(src)},{"coord",A({N(x),N(0),N(z)})},
                {"zx",N(scale)},{"zy",N(scale)}}))}));
        };
        auto group=Node(12,"group",A({Key(0,2,O({{"src",S("layout")}})),Key(11,0)}),
            A({picture("left part","src/images/body",-8,5,3),picture("right part","src/images/body",8,5,3)}));
        group.object["stencilType"]=N(4);
        group.object["stencilCompositeMaskLayerList"]=A({S("source")});
        doc.root.object["object"].object["actor"].object["motion"].object["idle"].object["layer"]=
            A({picture("source","src/images/face",-8,0,4),picture("source","src/images/face",8,0,4),group});
        auto model=std::make_shared<artc::EmoteModel>();std::string error;
        Check(model->Load(doc,error),error.c_str());
        artc::EmoteScene upper,lower;
        Check(upper.Load(model,error),error.c_str());Check(lower.Load(model,error),error.c_str());
        c.SetProps("30",{{"left","16"},{"top","9"}});c.SetProps("31",{{"left","16"},{"top","24"}});
        Check(upper.Render(c,"30",0,{},error),error.c_str());
        Check(lower.Render(c,"31",0,{},error),error.c_str());c.Draw();
        const auto red=[&](int x,int y){const auto p=At(x,y);return p[0]>200 && p[1]<40;};
        for(const int cy:{9,24}) {
            Check(red(8,cy) && red(24,cy),
                "each masked part keeps the coverage of its own nearest mask source for every owner");
            // Parts span stage x 2..14 and 18..30; their masks only 4..12 and 20..28.
            Check(!red(2,cy) && !red(13,cy) && !red(19,cy) && !red(29,cy),
                "masked parts are clipped outside their own mask coverage");
        }
        upper.Remove(c,"30");lower.Remove(c,"31");c.DeleteLayer("30");c.DeleteLayer("31");
        c.ReleaseGl();c.Init(32,32);
    }
    {
        using namespace emote_fixture;
        // Entirely synthetic overlapping red/green icons; no asset labels or
        // atlas metadata may stand in for the sampled runtime coord[2].
        auto picture=[](const char* label,const char* src,double z) {
            return Node(0,label,A({Key(0,2,O({{"src",S(src)},
                {"coord",A({N(0),N(0),N(z)})}}))}));
        };
        auto run=[&](artc::PsbValue nodes,bool green_top,const char* message) {
            auto doc=Scene();auto& motion=doc.root.object["object"].object["actor"].object["motion"].object["idle"];
            motion.object["layer"]=std::move(nodes);
            doc.root.object["object"].object["actor"].object["motion"].object["inner"]=O({
                {"layer",A({picture("nested green","src/images/face",-2)})},
                {"lastTime",N(20)},{"loopTime",N(-1)}});
            auto model=std::make_shared<artc::EmoteModel>();std::string error;
            Check(model->Load(doc,error),error.c_str());artc::EmoteScene scene;
            Check(scene.Load(model,error),error.c_str());
            c.SetProps("30",{{"left","8"},{"top","8"}});
            Check(scene.Render(c,"30",0,{},error),error.c_str());c.Draw();
            Check(At(8,8)[green_top?1:0]==255 && At(8,8)[green_top?0:1]==0,message);
            artc::CompositorOrderRegression::AllocationFree(c);
            c.ReleaseGl();c.Init(32,32);
        };
        run(A({picture("green","src/images/face",5),picture("red","src/images/body",-2)}),true,
            "sampled positive/negative Z overrides sibling source-index order on GPU");
        for(double z:{-3.0,3.0,0.0}) {
            auto parent=picture("parent art","src/images/body",4);
            parent.object["children"]=A({picture("child art","src/images/face",z)});
            run(A({parent}),z>0,"same-node parent art and child +/-Z sort by accumulated Z, same Z retains compatibility tie");
        }
        auto high=Node(2,"positive parent",A({Key(0,2,O({{"src",S("layout")},
            {"coord",A({N(0),N(0),N(10)})}}))}),A({picture("green","src/images/face",-1)}));
        auto low=Node(2,"negative parent",A({Key(0,2,O({{"src",S("layout")},
            {"coord",A({N(0),N(0),N(-10)})}}))}),A({picture("red","src/images/body",1)}));
        run(A({high,low}),true,"parent Z accumulation wins across unrelated child branches");
        for(bool split:{false,true}) {
            auto entry=Node(3,"nested entry",A({Key(0,2,O({
                {"src",S(split?"actor":"motion/actor/inner")},{"icon",S("inner")},
                {"coord",A({N(0),N(0),N(6)})}}))}));
            auto parent=Node(2,"outer",A({Key(0,2,O({{"src",S("layout")},
                {"coord",A({N(0),N(0),N(10)})}}))}),A({entry}));
            run(A({parent,picture("red","src/images/body",12)}),true,
                "nested motion GPU order includes both ancestor and attachment Z (10+6-2 > 12)");
        }
        // The label spellings used by the removed hacks are ordinary strings.
        run(A({picture("neutral","src/images/body",0),picture("後髪","src/images/face",0)}),true,
            "authored hair labels do not synthesize paint hints at equal Z");
        run(A({picture("neutral","src/images/body",0),picture("■首","src/images/face",0)}),true,
            "authored neck labels do not synthesize paint hints at equal Z");
        auto hair_group=Node(2,"髪",A({Key(0,2,O({{"src",S("layout")}}))}),
            A({picture("追加パーツ","src/images/face",0)}));
        run(A({picture("neutral","src/images/body",0),hair_group}),true,
            "additional-part labels under hair scopes do not synthesize paint hints");
        // Icon changes must not fetch an atlas zorder, and a HOLD in the middle
        // of playback keeps the last live Z rather than falling back to zero.
        auto doc=Scene();auto& motion=doc.root.object["object"].object["actor"].object["motion"].object["idle"];
        auto animated=Node(0,"animated",A({
            Key(0,3,O({{"src",S("src/images/face")},{"coord",A({N(0),N(0),N(4)})}})),
            Key(4,2,O({{"src",S("src/images/wide")},{"coord",A({N(0),N(0),N(-4)})}})),
            Key(6,0),Key(9,2,O({{"src",S("src/images/face")},{"coord",A({N(0),N(0),N(4)})}}))}));
        motion.object["layer"]=A({animated,picture("red","src/images/body",0)});
        motion.object["lastTime"]=N(20);motion.object["loopTime"]=N(-1);
        auto& icons=doc.root.object["source"].object["images"].object["icon"];
        icons.object["face"].object["metadata"]=O({{"zorder",N(-100)}});
        icons.object["wide"].object["metadata"]=O({{"zorder",N(100)}});
        auto model=std::make_shared<artc::EmoteModel>();std::string error;
        Check(model->Load(doc,error),error.c_str());artc::EmoteScene scene;
        Check(scene.Load(model,error),error.c_str());c.SetProps("30",{{"left","8"},{"top","8"}});
        for(double frame:{0.0,1.0,3.0,4.0,5.0,6.0,8.0,9.0,25.0}) {
            Check(scene.Render(c,"30",frame,{},error),error.c_str());c.Draw();
            const bool green_top=frame<2 || frame>=9;
            Check(At(8,8)[green_top?1:0]==255 && At(8,8)[green_top?0:1]==0,
                "interpolated runtime Z, icon switch and HOLD drive actual pixels without atlas overrides");
            const auto expected=green_top?"30.000001.000000":"30.000002.000000";
            Check(c.HitLayer(8,8)==expected && c.HitLayers(8,8).front()==expected,
                "both production rectangle hit queries track current Z draw order");
            artc::CompositorOrderRegression::AllocationFree(c);
        }
        c.ReleaseGl();c.Init(32,32);
    }
    auto emote=std::make_shared<artc::EmoteModel>();std::string emote_error;
    Check(emote->Load(emote_fixture::Scene(),emote_error),emote_error.c_str());
    artc::EmoteScene emote_scene;Check(emote_scene.Load(emote,emote_error),emote_error.c_str());
    Check(emote_scene.Render(c,"30",0,{},emote_error),emote_error.c_str());c.Draw();
    Check(At(6,8)[0]==255 && At(7,6)[1]==255 && At(10,8)[0]==0,
        "E-mote picture origins align body and child-motion face on the GPU");
    Check(emote_scene.Render(c,"30",5,{},emote_error),emote_error.c_str());c.Draw();
    Check(At(11,8)[0]==255 && At(12,6)[1]==255 && At(7,6)[1]==0,
        "E-mote keyframe advancement moves face and body together");
    Check(emote_scene.Render(c,"30",5,{{"expression",10}},emote_error),emote_error.c_str());c.Draw();
    Check(At(11,6)[1]==255 && At(14,6)[1]==255 && At(15,6)[1]==0,
        "E-mote expression replacement keeps the new image origin and dimensions");
    c.ReleaseGl();c.Init(32,32);
    Check(emote_scene.Render(c,"30",5,{{"expression",10}},emote_error),emote_error.c_str());c.Draw();
    Check(At(11,6)[1]==255,"E-mote scene reuploads textures after GL context resources are discarded");
    artc::SnapshotImage snapshot;
    Check(c.Snapshot(snapshot) && snapshot.width==32 && snapshot.rgba[(6*32+11)*4+1]==255,
        "retained scene capture has top-down image coordinates");
    const auto retained=snapshot.rgba;c.DeleteLayer("30");c.Draw();
    Check(snapshot.rgba==retained,"captured save image does not change when menus replace the scene");
    std::vector<uint8_t> png;Check(snapshot.EncodePng(16,16,png),"encode sized PNG snapshot");
    int png_width=0,png_height=0,channels=0;
    auto* decoded=stbi_load_from_memory(png.data(),int(png.size()),&png_width,&png_height,&channels,4);
    Check(decoded && png_width==16 && png_height==16 && decoded[(3*16+6)*4+1]>200,"PNG round-trip preserves the upper scene and size");
    stbi_image_free(decoded);const auto valid_png=png;
    Check(!snapshot.EncodePng(0,16,png) && !snapshot.EncodePng(8193,1,png) && png==valid_png,"invalid snapshot dimensions preserve output");
    artc::SnapshotImage transparent;transparent.width=2;transparent.height=1;
    transparent.rgba={255,0,0,255,0,0,255,0};Check(transparent.EncodePng(1,1,png),"resize transparent image");
    decoded=stbi_load_from_memory(png.data(),int(png.size()),&png_width,&png_height,&channels,4);
    Check(decoded && decoded[0]==255 && decoded[2]==0 && decoded[3]==128,"thumbnail interpolation cannot leak colors from transparent pixels");
    stbi_image_free(decoded);
    const auto save_directory=path.string()+"-saves";std::filesystem::create_directory(save_directory);
    messages.SetSaveDir(save_directory);
    Check(emote_scene.Render(c,"30",5,{{"expression",10}},emote_error),emote_error.c_str());c.Draw();
    Check(messages.DoString("e:tag{'takess'}","capture save point"),"capture through script tag");
    c.DeleteLayer("30");c.SetPixels("1",blue,1,1);c.SetProps("1",{{"w","32"},{"h","32"}});c.Draw();
    Check(messages.DoString(R"(
        e:tag{'savess',file='scene',width=16,height=16}
        local file=e:var('s.savepath')..'/scene.png'
        assert(e:isFileExists(file) and e:file(file):sub(1,4)=='\137PNG')
        e:tag{'lyc',id='40',file=e:var('s.savepath')..'/scene'}
    )","save thumbnail"),"write the retained scene after the menu changes");
    c.Draw();
    Check(c.GetLayerInfo("40").width==16 && At(6,3)[1]>200,"save page displays the captured scene, not the later blue menu");
    std::ifstream thumbnail(save_directory+"/scene.png",std::ios::binary);
    const std::vector<uint8_t> before((std::istreambuf_iterator<char>(thumbnail)),{});
    Check(messages.DoString("e:tag{'savess',file='scene',width=0,height=16}","reject invalid save size"),"invalid size is handled");
    std::ifstream unchanged(save_directory+"/scene.png",std::ios::binary);
    Check(std::vector<uint8_t>((std::istreambuf_iterator<char>(unchanged)),{})==before,"invalid thumbnail request preserves the previous file");
    Check(messages.DoString("assert(e:file('scene.png'):sub(1,4)=='\\137PNG')","read saved PNG"),"script file reads include authorized saved images");
    {
        // Mac save-load scene shape: 783 layers, ids up to 20 segments deep.
        // Ancestor/owner/id work per Draw must be linear in the layer count,
        // not O(layers*depth) matrix compositions or O(layers^2) id scans.
        c.ReleaseGl();c.Init(32,32);
        const uint8_t px[4]={255,0,0,255};
        size_t layers=0;
        auto build=[&](bool owners) {
            for(int k=0;k<39;++k) {
                std::string id=std::to_string(100+k);const std::string owner=id;
                for(int d=1;d<=20;++d) {
                    if(!owners) {
                        c.SetProps(id,{{"left","1"},{"top","1"}});
                        if(d%5==0){Check(c.SetPixels(id,px,1,1),"perf texture");c.SetProps(id,{{"w","8"},{"h","8"}});}
                        ++layers;
                    } else Check(c.SetLayerEmoteOrder(id,owner,d),"perf owner registration");
                    id+=".1";
                }
            }
        };
        build(false);
        for(int k=0;k<3;++k){c.SetProps(std::to_string(900+k),{});++layers;}
        Check(layers==783 && c.Layers().size()==783,"synthetic 783-layer scene");
        auto cheapest_draw=[&] {
            uint64_t best=~0ull;
            // The 300-frame diagnostic walks every layer once; the cheapest of
            // three consecutive draws excludes it.
            for(int i=0;i<3;++i) {
                const auto before=c.Counters();c.Draw();
                best=std::min(best,c.Counters().transform_applies-before.transform_applies);
            }
            return best;
        };
        c.Draw();
        Check(cheapest_draw()<=layers,"Draw composes each layer's world transform at most once");
        build(true);
        c.Draw();
        const auto before_owned=c.Counters();
        Check(cheapest_draw()<=layers,"Draw with E-mote owners composes each layer at most once");
        const auto after_owned=c.Counters();
        Check(after_owned.index_rebuilds==before_owned.index_rebuilds &&
              after_owned.owner_rebuilds==before_owned.owner_rebuilds &&
              after_owned.index_lookups-before_owned.index_lookups<=3*layers*21,
              "steady-state Draw reuses the id index and owner list");
        c.ReleaseGl();c.Init(32,32);
    }
    {
        artc::Compositor scene;
        scene.Init(32,32);
        scene.SetPackManager(&packs);
        Check(scene.LoadFont(name),"checkpoint scene font");
        Check(scene.LoadImage("bg","small.tga"),"checkpoint scene image");
        scene.SetProps("bg",{{"left","12"},{"top","34"},{"alpha","128"},{"visible","1"}});
        scene.SetMessageLayered("bg",false);
        Check(scene.SetText("adv","restored text",25,0xffffff,720,
                            {{"align","left"},{"outline","1"}}),"checkpoint scene text");
        std::vector<artc::SavedCommand> commands;
        std::string error;
        Check(scene.CaptureScene(commands,error),"capture semantic scene");
        Check(!commands.empty(),"scene emits semantic commands");
        scene.DeleteLayer("bg");
        scene.DeleteLayer("adv");
        Check(scene.RestoreScene(commands,error),"restore semantic scene");
        Check(scene.Layers().size()==2,"restored layer count");
        const auto& bg=scene.Layers().at(0);
        Check(bg.source_file=="small.tga" && bg.x==12 && bg.y==34 &&
              bg.alpha>0.49f && bg.alpha<0.51f && bg.visible && bg.message_overlay,
              "restore image semantics");
        const auto& adv=scene.Layers().at(1);
        Check(adv.text=="restored text" && adv.text_size==25 &&
              adv.text_wrap_width==720 && adv.text_style.at("align")=="left",
              "restore text semantics");

        const auto before=scene.Layers();
        scene.SetLayerMesh("bg",{0,0,0,0, 1,0,1,0, 0,1,1,1});
        Check(!scene.CaptureScene(commands,error),"mesh checkpoint is explicitly unsupported");
        Check(scene.Layers().size()==before.size(),"unsupported capture preserves layers");
        scene.SetLayerMesh("bg",{});
        scene.AddTween("bg",{{"param","left"},{"from","12"},{"to","60"},
                            {"time","1000"},{"delay","100"},{"loop","0"},{"yoyo","-1"}},1000);
        scene.SetAnimeFrame("cursor","init","small.tga",0,-1,{{"clip","0,0,4,4"}},1000);
        scene.SetAnimeFrame("cursor","add","small.tga",500,-1,{{"clip","4,0,4,4"}},1000);
        scene.SetAnimeFrame("cursor","add","small.tga",1000,-1,{{"clip","8,0,4,4"}},1000);
        scene.SetAnimeFrame("cursor","end","",1000,-1,{},1000);
        scene.Update(1250);
        Check(scene.CaptureScene(commands,error),"capture active tween and anime");
        const auto tween=std::find_if(commands.begin(),commands.end(),[](const auto& command) {
            return command.name=="lytween";
        });
        Check(tween!=commands.end() && tween->attrs.at("param")=="left" &&
              std::stod(tween->attrs.at("elapsed"))==250 &&
              tween->attrs.at("repeat")=="-1" && tween->attrs.at("yoyo")=="1",
              "capture tween loop and signed phase");
        const auto anime_end=std::find_if(commands.begin(),commands.end(),[](const auto& command) {
            return command.name=="anime" && command.attrs.at("mode")=="end";
        });
        Check(anime_end!=commands.end() && anime_end->attrs.at("loop")=="-1" &&
              std::stod(anime_end->attrs.at("elapsed"))==250,
              "capture anime loop and phase");
        scene.BeginTweenSet();
        scene.AddTween("bg",{{"param","top"},{"from","34"},{"to","80"},
                            {"time","200"},{"delay","100"}},1250);
        scene.AddTween("bg",{{"param","top"},{"to","20"},{"time","200"}},1250);
        scene.EndTweenSet(1250);
        Check(scene.CaptureScene(commands,error),"capture ordered tween set");
        const auto future=std::find_if(commands.begin(),commands.end(),[](const auto& command) {
            return command.name=="lytween" && command.attrs.at("param")=="top" &&
                   command.attrs.at("to")=="20.000000";
        });
        Check(future!=commands.end() && std::stod(future->attrs.at("elapsed"))==-300,
              "future tween-set segment retains a negative phase");
        scene.BeginTweenSet();
        Check(!scene.CaptureScene(commands,error),"uncommitted tween set is unsupported");
        scene.EndTweenSet(1250);
        scene.DeleteLayer("bg");
        scene.DeleteLayer("cursor");
        Check(scene.RestoreScene(commands,error),"restore animated scene");
        scene.Update(2100);
        const auto& bg_restored=scene.Layers().at(0);
        Check(bg_restored.x>59.9f && bg_restored.x<60.1f,
              "infinite yoyo resumes at the original cycle endpoint");
        scene.Update(1750);
        // Decoded images attach at Draw (parallel decode is the default), so
        // inspect the layer after a frame, as the game does.
        scene.Draw();
        const auto cursor_it=std::find_if(scene.Layers().begin(),scene.Layers().end(),
                                          [](const auto& layer){return layer.id=="cursor";});
        Check(cursor_it!=scene.Layers().end(),"restored cursor exists");
        const auto& cursor=*cursor_it;
        Check(cursor.source_file=="small.tga" && cursor.tex_w>0 &&
              std::abs(cursor.u0-4.0f/cursor.tex_w)<0.0001f,
              "looping anime advances from the restored phase");
        auto before_animation=scene.Layers();
        auto bad_animation=commands;
        for(auto& command:bad_animation)
            if(command.name=="lytween") command.attrs["elapsed"]="nan";
        Check(!scene.RestoreScene(bad_animation,error),"non-finite tween phase rejected");
        Check(scene.Layers().size()==before_animation.size(),"invalid animation preserves scene");
        bad_animation=commands;
        for(auto& command:bad_animation)
            if(command.name=="anime" && command.attrs.at("mode")=="add")
                command.attrs["file"]="missing.png";
        Check(!scene.RestoreScene(bad_animation,error),"missing anime frame rejected before mutation");
        Check(scene.Layers().size()==before_animation.size(),"missing anime frame preserves scene");
        scene.SetAnimeFrame("finished","init","small.tga",0,0,{{"clip","0,0,4,4"}},2000);
        scene.SetAnimeFrame("finished","add","small.tga",500,0,{{"clip","8,0,4,4"}},2000);
        scene.SetAnimeFrame("finished","end","",500,0,{},2000);
        scene.Update(2500);
        scene.Draw();
        Check(scene.CaptureScene(commands,error),"capture completed finite anime");
        Check(scene.RestoreScene(commands,error),"restore completed finite anime");
        const auto finished_it=std::find_if(scene.Layers().begin(),scene.Layers().end(),
                                            [](const auto& layer){return layer.id=="finished";});
        Check(finished_it!=scene.Layers().end() && finished_it->u0>0,
              "completed finite anime holds its last frame");
        scene.DeleteTweens("bg");
        scene.Draw();
        Check(scene.BeginTransition(0,100,{},0,0,0),"start transition");
        Check(scene.CaptureScene(commands,error),"capture final scene during transition");
        Check(scene.RestoreScene(commands,error),"restore final transition scene");
        Check(!scene.TransitionActive(),"old-frame overlay is not restored");
        const auto before_invalid=scene.Layers();
        auto bad=commands;
        bad.push_back({"lyc",{{"id","missing"},{"file","missing.png"}}});
        Check(!scene.RestoreScene(bad,error),"missing scene resource rejected before mutation");
        Check(scene.Layers().size()==before_invalid.size(),"invalid restore preserves current layers");
        const std::vector<artc::SavedCommand> malformed = {
            {"font",{{"face","font.ttf"},{"size","25"},{"color","0"}}},
            {"font",{{"id","adv"},{"face","font.ttf"},{"size","25"}}},
            {"print",{{"id","adv"},{"data","missing width"}}},
            {"print",{{"id","no-font"},{"data","missing font"},{"width","720"}}},
            {"chgmsg",{{"id","adv"}}},
            {"font",{{"id","adv"},{"face","font.ttf"},{"size","1e39"},{"color","0"}}},
            {"font",{{"id","adv"},{"face","font.ttf"},{"size","25"},
                      {"color","18446744073709551616"}}},
            {"lytween",{{"id","bg"},{"param","left"},{"from","1e39"},{"to","60"},
                        {"time","100"},{"delay","0"},{"ease","0"},{"repeat","1"},
                        {"yoyo","0"},{"elapsed","0"},{"started","1"},{"from_current","0"}}},
        };
        for(const auto& command:malformed) {
            auto invalid=commands;
            invalid.push_back(command);
            Check(!scene.RestoreScene(invalid,error),
                  ("malformed scene command rejected without throwing: "+command.name).c_str());
            Check(scene.Layers().size()==before_invalid.size(),
                  "malformed command preserves the current scene");
        }
        scene.ReleaseGl();
    }
    std::filesystem::remove_all(save_directory);
    std::filesystem::remove(path);
    // [lyprop clickablethreshold] — hit testing samples the image alpha: the
    // fixture mask.tga is opaque in one half and 50% in the other, so a
    // threshold of 200 must separate them.
    {
        artc::Compositor hit;
        hit.Init(32,32);
        hit.SetPackManager(&packs);
        Check(hit.LoadImage("clk","mask.tga"),"load clickable threshold layer");
        hit.FlushPendingDecodes();
        hit.SetProps("clk",{{"left","0"},{"top","0"},{"clickablethreshold","200"}});
        hit.Draw();
        const bool top=hit.HitLayer(2,2)=="clk";
        const bool bottom=hit.HitLayer(2,6)=="clk";
        Check(top!=bottom,"threshold rejects the semi-transparent half");
        hit.SetProps("clk",{{"clickablethreshold","0"}});
        Check(hit.HitLayer(2,2)=="clk" && hit.HitLayer(2,6)=="clk",
              "threshold 0 keeps the plain rectangle hit test");
        hit.Shutdown();
    }
    // [lysave] — the layer's own surface (its texture) is readable back.
    {
        artc::Compositor snap;
        snap.Init(32,32);
        snap.SetPackManager(&packs);
        Check(snap.LoadImage("snapme","small.tga"),"load a layer for lysave");
        snap.FlushPendingDecodes();
        snap.Draw();
        artc::SnapshotImage img;
        Check(snap.SnapshotLayer("snapme",img),"read the layer surface back");
        Check(img.width==4 && img.height==2,"the surface keeps the image size");
        Check(!img.rgba.empty() && img.rgba[3]==255,"the surface carries the image pixels");
        artc::SnapshotImage missing;
        Check(snap.SnapshotLayer("nope",missing)==false,"a missing layer has no surface");
        snap.Shutdown();
    }

    // [lyc mask=…] — the mask alpha multiplies the image alpha. mask.tga is
    // opaque in one half and 50% in the other, so the effective alpha shows
    // through the hit test exactly like the unmasked case above.
    {
        artc::Compositor masked;
        masked.Init(32,32);
        masked.SetPackManager(&packs);
        Check(masked.LoadImageMasked("mk","small.tga","mask.tga"),
              "load a masked image");
        masked.FlushPendingDecodes();
        masked.SetProps("mk",{{"left","0"},{"top","0"},{"clickablethreshold","200"}});
        masked.Draw();
        const bool a=masked.HitLayer(1,0)=="mk";
        const bool b=masked.HitLayer(1,1)=="mk";
        Check(a!=b,"mask alpha reaches the hit test");
        Check(masked.LoadImageMasked("mk2","small.tga","missing-mask.tga")==false,
              "a missing mask fails the load");
        Check(masked.GetLayerInfo("mk2").found==false,"no layer is created without its mask");
        masked.Shutdown();
    }

    // ---- Retina supersampling (SetDisplayScale=2.0): nested effects,
    // LayerShaders::End dims, CaptureFrame transitions, and crisp text layout ----
    {
        artc::Compositor hi;
        hi.Init(32, 32);
        hi.SetPackManager(&packs);
        hi.SetDisplayScale(2.0f);
        glBindFramebuffer(GL_FRAMEBUFFER, ARTC_DEFAULT_FBO);
        glViewport(0, 0, 32, 32);

        // Nested effect groups (depth >= 1) under 2x supersampling must fill
        // the full supersampled FBO (not shrink to the bottom-left quarter!).
        const uint8_t green_px[4] = {0, 255, 0, 255};
        const uint8_t black_px[4] = {0, 0, 0, 255};
        Check(hi.SetPixels("1", black_px, 1, 1), "supersample bg");
        hi.SetProps("1", {{"w", "32"}, {"h", "32"}});
        Check(hi.SetPixels("9.2.1", green_px, 1, 1), "supersample nested effect child");
        hi.SetProps("9.2.1", {{"w", "32"}, {"h", "32"}});
        hi.SetProps("9", {{"intermediate_render", "1"}, {"negative", "1"}});
        hi.SetProps("9.2", {{"intermediate_render", "2"}, {"negative", "1"}});
        hi.Draw();
        // Double-negative of green = green across ALL four quadrants (including top-right!).
        const auto tr = At(28, 4);
        const auto bl = At(4, 28);
        Check(tr[0] == 0 && tr[1] == 255 && tr[2] == 0 &&
              bl[0] == 0 && bl[1] == 255 && bl[2] == 0,
              "nested effect groups fill entire supersampled Retina FBO");
        artc::SnapshotImage snap;
        Check(hi.Snapshot(snap) && snap.width == 64 && snap.height == 64,
              "Snapshot captures full 2x supersampled scene FBO");

        // CaptureFrame / BeginTransition under 2x supersampling must capture
        // the full scene_fbo_w_ x scene_fbo_h_ (not bottom-left stage_w_ x stage_h_).
        hi.DeleteLayer("9");
        const uint8_t red_px[4] = {255, 0, 0, 255};
        const uint8_t blue_px[4] = {0, 0, 255, 255};
        Check(hi.SetPixels("1", red_px, 1, 1), "trans left half red");
        hi.SetProps("1", {{"left", "0"}, {"top", "0"}, {"w", "16"}, {"h", "32"}});
        Check(hi.SetPixels("2", blue_px, 1, 1), "trans right half blue");
        hi.SetProps("2", {{"left", "16"}, {"top", "0"}, {"w", "16"}, {"h", "32"}});
        hi.Draw();
        Check(hi.BeginTransition(1000.0, 500, {}, 0, 0, 0), "start supersampled transition");
        // Replace underlying scene with solid green; at t=0.0 old frame dominates 100%.
        Check(hi.SetPixels("1", green_px, 1, 1), "new scene green");
        hi.SetProps("1", {{"left", "0"}, {"top", "0"}, {"w", "32"}, {"h", "32"}});
        hi.DeleteLayer("2");
        hi.Update(1000.0);
        hi.Draw();
        const auto t_left = At(4, 16);
        const auto t_right = At(28, 4);
        Check(t_left[0] > 240 && t_left[1] < 15 && t_left[2] < 15 &&
              t_right[2] > 240 && t_right[0] < 15 && t_right[1] < 15,
              "CaptureFrame captures full supersampled scene without quarter-screen zoom");
        // Finish transition and immediately draw normal scene to verify no
        // dangling vertex attrib pointer from DrawTransitionOverlay.
        hi.Update(1600.0);
        hi.Draw();
        const auto post_trans = At(16, 16);
        Check(post_trans[1] > 240 && post_trans[0] < 15 && glGetError() == GL_NO_ERROR,
              "normal Draw after DrawTransitionOverlay has no UAF or GL error");

        // Linear rule transition ramp (matching HENPRI.exe, not cubic smoothstep):
        // With vague=255 (u_vague=1.0), rule=0.5 everywhere, u_t=0.25:
        //   edge = mix(-1, 2, 0.25) = -0.25
        //   linear a = clamp((0.5 - (-1.25)) / 2.0, 0, 1) = 0.875
        //   smoothstep would give 3*0.875^2 - 2*0.875^3 = 0.95703125!
        // Red old frame (255,0,0) over blue new frame (0,0,255):
        //   linear red ~= 223, smoothstep red ~= 244 (21-unit separation!).
        hi.SetDisplayScale(1.0f);
        Check(hi.SetPixels("1", red_px, 1, 1), "rule old red");
        hi.SetProps("1", {{"left", "0"}, {"top", "0"}, {"w", "32"}, {"h", "32"}});
        hi.Draw();
        std::vector<uint8_t> mid_rule(32 * 32, 128);
        Check(hi.BeginTransition(2000.0, 1000, mid_rule, 32, 32, 255), "start linear rule transition");
        Check(hi.SetPixels("1", blue_px, 1, 1), "rule new blue");
        hi.Update(2250.0); // t = 0.25
        hi.Draw();
        const auto rule_px = At(16, 16);
        Check(std::abs(int(rule_px[0]) - 223) <= 4,
              "rule transition uses linear ramp rather than cubic smoothstep");
        hi.DiscardTransitionFrame();
        hi.Update(3500.0);

        // Shader wrapper: D3D9 UNORM8 output clamp + NaN sanitization + add preserves dst alpha.
        Check(hi.LoadShader("clamp", "clamp.glsl"), "load clamp test shader");
        Check(hi.LoadShader("nan", "nan.glsl"), "load nan test shader");
        hi.DeleteLayer("1");
        Check(hi.SetPixels("5", red_px, 1, 1), "shader clamp base");
        hi.SetProps("5", {{"w", "32"}, {"h", "32"}, {"shader", "clamp"}});
        hi.Draw();
        const auto clamped = At(16, 16);
        Check(clamped[0] == 255 && clamped[1] == 0 && std::abs(int(clamped[2]) - 128) <= 2 && clamped[3] == 255,
              "shader wrapper clamps out-of-range RGB to [0,1] before premultiply");
        Check(hi.SetPixels("1", red_px, 1, 1), "nan guard bg");
        hi.SetProps("1", {{"w", "32"}, {"h", "32"}});
        hi.SetProps("5", {{"shader", "nan"}, {"zero_val", "0"}});
        hi.Draw();
        const auto nan_px = At(16, 16);
        Check(nan_px[0] == 255 && nan_px[1] == 0 && nan_px[2] == 0 && nan_px[3] == 255,
              "shader wrapper sanitizes 0/0 NaN with alpha==0 without corrupting destination");
        // layermode="add" preserves destination alpha inside an intermediate group:
        // draw group 10 (50%-alpha blue + 50%-alpha red additive) over opaque green bg.
        // Preserving group alpha at 128 lets ~50% green (127) show through; polluting
        // group alpha via GL_ONE_MINUS_SRC_ALPHA would raise alpha to 192 and cut green to 64.
        hi.DeleteLayer("1");
        hi.DeleteLayer("5");
        Check(hi.SetPixels("1", green_px, 1, 1), "add group green backdrop");
        hi.SetProps("1", {{"w", "32"}, {"h", "32"}});
        const uint8_t half_blue[4] = {0, 0, 255, 128};
        const uint8_t mid_red[4] = {128, 0, 0, 255};
        Check(hi.SetPixels("10.1", half_blue, 1, 1), "add group translucent dst");
        hi.SetProps("10.1", {{"w", "32"}, {"h", "32"}});
        Check(hi.SetPixels("10.2", mid_red, 1, 1), "add group additive src");
        hi.SetProps("10.2", {{"w", "32"}, {"h", "32"}, {"alpha", "128"}, {"layermode", "add"}});
        hi.SetProps("10", {{"intermediate_render", "1"}});
        hi.Draw();
        const auto add_px = At(16, 16);
        Check(std::abs(int(add_px[0]) - 64) <= 3 && std::abs(int(add_px[1]) - 127) <= 3 &&
              std::abs(int(add_px[2]) - 128) <= 3,
              "layermode=add preserves destination alpha (HENPRI D3D11 parity)");
        hi.DeleteLayer("1");

        // Exact-key ReleaseStageMask: releasing "e\nS1\n" must NOT destroy live "e\nS1\nS2\n".
        hi.DeleteLayer("10");
        Check(hi.SetPixels("ms1", red_px, 1, 1), "mask src 1");
        hi.SetProps("ms1", {{"w", "16"}, {"h", "32"}});
        Check(hi.SetPixels("ms2", blue_px, 1, 1), "mask src 2");
        hi.SetProps("ms2", {{"left", "16"}, {"w", "16"}, {"h", "32"}});
        const uint32_t m1 = hi.RenderStageMask("e\nS1\n", {"ms1"});
        const uint32_t m2 = hi.RenderStageMask("e\nS1\nS2\n", {"ms1", "ms2"});
        Check(m1 != 0 && m2 != 0 && m1 != m2, "distinct stage masks allocated");
        hi.ReleaseStageMask("e\nS1\n");
        Check(!glIsTexture(m1) && glIsTexture(m2),
              "ReleaseStageMask frees exact key without destroying prefix-sharing live mask");
        hi.ReleaseStageMask("e\nS1\nS2\n");
        Check(!glIsTexture(m2), "ReleaseStageMask frees second exact key");

        // End-to-end EmoteScene expired-mask test: frame 0 has part A masked by
        // [S1] (key "em\n...S1\n") and part B masked by [S1, S2] (key "em\n...S1\n...S2\n").
        // Frame 5 hides part A so [S1] expires while [S1, S2] remains live.
        {
            auto em_doc = emote_fixture::Scene();
            auto &idle = em_doc.root.object["object"].object["actor"].object["motion"].object["idle"];
            auto s1 = emote_fixture::Node(0, "S1", emote_fixture::A({
                emote_fixture::Key(0, 2, emote_fixture::O({{"src", emote_fixture::S("src/images/body")}})),
                emote_fixture::Key(11, 0)}));
            auto s2 = emote_fixture::Node(0, "S2", emote_fixture::A({
                emote_fixture::Key(0, 2, emote_fixture::O({{"src", emote_fixture::S("src/images/face")}})),
                emote_fixture::Key(11, 0)}));
            // part_a is visible only for frames [0, 5), masked by [S1].
            auto part_a = emote_fixture::Node(0, "part_a", emote_fixture::A({
                emote_fixture::Key(0, 2, emote_fixture::O({{"src", emote_fixture::S("src/images/face")}})),
                emote_fixture::Key(5, 0)}));
            part_a.object["stencilType"] = emote_fixture::N(4);
            part_a.object["stencilCompositeMaskLayerList"] = emote_fixture::A({emote_fixture::S("S1")});
            // part_b is visible for frames [0, 11), masked by [S1, S2].
            auto part_b = emote_fixture::Node(0, "part_b", emote_fixture::A({
                emote_fixture::Key(0, 2, emote_fixture::O({{"src", emote_fixture::S("src/images/body")}})),
                emote_fixture::Key(11, 0)}));
            part_b.object["stencilType"] = emote_fixture::N(4);
            part_b.object["stencilCompositeMaskLayerList"] =
                emote_fixture::A({emote_fixture::S("S1"), emote_fixture::S("S2")});
            idle.object["layer"] = emote_fixture::A({s1, s2, part_a, part_b});
            auto em_model = std::make_shared<artc::EmoteModel>();
            std::string em_err;
            Check(em_model->Load(em_doc, em_err), "load emote mask-expiry model");
            artc::EmoteScene em_scene;
            Check(em_scene.Load(em_model, em_err), "load emote mask-expiry scene");
            Check(em_scene.Render(hi, "em", 0, {}, em_err), "render emote frame 0 with both masks");
            const auto *pb0 = hi.FindLayerById("em.000004.000000");
            Check(pb0 && pb0->effect.stage_mask != 0 && glIsTexture(pb0->effect.stage_mask),
                  "frame 0 attaches live GL mask texture to part_b");
            Check(em_scene.Render(hi, "em", 6, {}, em_err), "render emote frame 6 after [S1] expires");
            const auto *pb1 = hi.FindLayerById("em.000004.000000");
            Check(pb1 && pb1->effect.stage_mask != 0 && glIsTexture(pb1->effect.stage_mask),
                  "expiring [S1] mask in EmoteScene::Render preserves live [S1, S2] GL texture");
            em_scene.Remove(hi, "em");
        }

        // Multi-face font cache, Retina text layout invariance, TextSpan inline
        // overrides, rubyoutline, negative spacebottom, and default-ON text shadow.
        hi.DeleteLayer("ms1");
        hi.DeleteLayer("ms2");
        Check(hi.LoadFont("font.ttf"), "load font 1");
        Check(hi.SetText("t1", "AA", 10, 0xffffff, 32), "baseline 1x text");
        const auto info_1x = hi.GetLayerInfo("t1");
        const auto glyphs_1x = hi.FindLayerById("t1")->glyphs;
        hi.SetDisplayScale(2.0f);
        Check(hi.SetText("t2", "AA", 10, 0xffffff, 32), "supersampled 2x text");
        const auto info_2x = hi.GetLayerInfo("t2");
        const auto glyphs_2x = hi.FindLayerById("t2")->glyphs;
        Check(info_1x.width == info_2x.width && info_1x.height == info_2x.height &&
              glyphs_1x.size() == glyphs_2x.size() &&
              std::abs(glyphs_1x[0].x - glyphs_2x[0].x) < 0.01f &&
              std::abs(glyphs_1x[1].x - glyphs_2x[1].x) < 0.01f,
              "2x Retina glyph supersampling preserves exact stage-unit text layout");
        hi.SetDisplayScale(1.0f);

        // Multi-face switch preserves cached cells across font.ttf <-> font2.ttf.
        Check(hi.LoadFont("font2.ttf"), "load second cached font face");
        Check(hi.LoadFont("font.ttf"), "switch back to first cached font face");
        // Inline TextSpan: char 0 white size 10, char 1 green size 16 on font2.ttf.
        artc::Compositor::TextSpan span;
        span.start = 1;
        span.length = 1;
        span.face = "font2.ttf";
        span.size = 16.0f;
        span.has_color = true;
        span.color = 0x00FF00;
        Check(hi.SetText("span", "AA", 10, 0xFFFFFF, 32, {}, {}, {span}),
              "SetText with inline TextSpan succeeds");
        const auto *span_layer = hi.FindLayerById("span");
        Check(span_layer && span_layer->glyphs.size() == 2 &&
              span_layer->glyphs[1].h > span_layer->glyphs[0].h,
              "TextSpan size override enlarges spanned glyph independently");
        hi.DeleteLayer("t1");
        hi.DeleteLayer("t2");
        hi.SetProps("span", {{"left", "0"}, {"top", "0"}});
        hi.Draw();
        span_layer = hi.FindLayerById("span");
        Check(span_layer && span_layer->glyphs.size() == 2, "span layer survives unrelated deletes");
        const auto &sg0 = span_layer->glyphs[0];
        const auto &sg1 = span_layer->glyphs[1];
        const auto sp0 = At(int(sg0.x + sg0.w * 0.5f), int(sg0.y + sg0.h * 0.5f));
        const auto sp1 = At(int(sg1.x + sg1.w * 0.5f), int(sg1.y + sg1.h * 0.5f));
        Check(sp0[0] > 200 && sp0[1] > 200 && sp0[2] > 200 &&
              sp1[0] < 30 && sp1[1] > 200 && sp1[2] < 30,
              "TextSpan renders base white char and green spanned char together");
        hi.DeleteLayer("span");

        // rubyoutline overrides main outline on ruby glyphs without shrinking body outline.
        Check(hi.SetText("ro", "A", 12, 0xffffff, 32,
                         {{"outline", "2"}, {"rubyoutline", "0"}, {"rubysize", "6"},
                          {"rubyface", "font2.ttf"}},
                         {{0, 1, "A"}}),
              "SetText with rubyoutline and rubyface");
        Check(hi.SetText("ro_def", "A", 12, 0xffffff, 32,
                         {{"outline", "2"}, {"rubysize", "6"}},
                         {{0, 1, "A"}}),
              "SetText with default ruby outline");
        const auto *ro_l = hi.FindLayerById("ro");
        const auto *ro_d = hi.FindLayerById("ro_def");
        Check(ro_l && ro_d && ro_l->glyphs.size() == 2 && ro_d->glyphs.size() == 2 &&
              ro_l->glyphs[1].w < ro_d->glyphs[1].w,
              "rubyoutline=0 produces narrower ruby cell than default outline=2");
        hi.DeleteLayer("ro");
        hi.DeleteLayer("ro_def");

        // Negative spacebottom tightens multiline spacing without clipping single-line height.
        Check(hi.SetText("sb1", "A", 20, 0xffffff, 32, {{"spacebottom", "-5"}}),
              "single-line negative spacebottom");
        Check(hi.GetLayerInfo("sb1").height >= 20,
              "single-line negative spacebottom does not clip below requested size");
        Check(hi.SetText("sb2", "A\nA", 10, 0xffffff, 32, {{"spacebottom", "-2"}}),
              "multiline negative spacebottom");
        const auto *sb2_l = hi.FindLayerById("sb2");
        Check(sb2_l && sb2_l->glyphs.size() == 2 &&
              std::abs((sb2_l->glyphs[1].y - sb2_l->glyphs[0].y) - 8.0f) < 0.01f,
              "multiline negative spacebottom tightens inter-line advance");
        hi.DeleteLayer("sb1");
        hi.DeleteLayer("sb2");

        // Default-ON text shadow: shadow=1 enlarges glyph cell by 1px vs shadow=0.
        Check(hi.SetText("sh0", "A", 12, 0xffffff, 32, {{"shadow", "0"}}), "shadow=0");
        Check(hi.SetText("sh1", "A", 12, 0xffffff, 32,
                         {{"shadow", "2"}, {"shadowcolor", "0x00FF00"}}), "shadow=2");
        const auto *sh0 = hi.FindLayerById("sh0");
        const auto *sh1 = hi.FindLayerById("sh1");
        Check(sh0 && sh1 && sh0->glyphs.size() == 1 && sh1->glyphs.size() == 1 &&
              sh1->glyphs[0].w == sh0->glyphs[0].w + 2 &&
              sh1->glyphs[0].h == sh0->glyphs[0].h + 2,
              "text shadow renders by default (ARTC_TEXT_SHADOW defaults ON)");
        hi.DeleteLayer("sh0");
        hi.DeleteLayer("sh1");

        // CaptureScene / RestoreScene: single font+print (no duplicate) and video preserved.
        Check(hi.SetText("cap_txt", "HI", 10, 0xffffff, 32), "capture text layer");
        hi.SetProps("cap_vid", {{"left", "0"}, {"top", "0"}});
        hi.SetVideoSource("cap_vid", "small.tga", true);
        std::vector<artc::SavedCommand> cap_scene;
        std::string cap_err;
        Check(hi.CaptureScene(cap_scene, cap_err), "CaptureScene text+video");
        int cap_fonts = 0, cap_prints = 0, cap_videos = 0;
        for (const auto &cmd : cap_scene) {
            if (cmd.name == "font") ++cap_fonts;
            if (cmd.name == "print") ++cap_prints;
            if (cmd.name == "video") ++cap_videos;
        }
        Check(cap_fonts == 1 && cap_prints == 1 && cap_videos == 1,
              "CaptureScene emits single font+print and preserves video command");
        artc::Compositor restored;
        restored.Init(32, 32);
        restored.SetPackManager(&packs);
        Check(restored.RestoreScene(cap_scene, cap_err), "RestoreScene preserves video and text");
        const auto *rv = restored.FindLayerById("cap_vid");
        Check(rv && rv->video_file == "small.tga" && rv->video_loop,
              "RestoreScene restores video layer metadata");
        restored.Shutdown();
        hi.Shutdown();
    }

    // ---- End-to-end inline [font]/[/font] TextSpan integration ------------
    {
        artc::Compositor sc;
        sc.Init(64, 32);
        sc.SetPackManager(&packs);
        const uint8_t black[4] = {0, 0, 0, 255};
        Check(sc.SetPixels("bg", black, 1, 1), "inline span black background");
        sc.SetProps("bg", {{"left", "0"}, {"top", "0"}, {"w", "64"}, {"h", "32"}, {"z", "-1"}});
        artc::LuaEngine sl;
        Check(sl.Init(&packs, artc::Ini{}, "windows", 64, 32, &sc),
              "lua init for inline font TextSpan integration");
        Check(sl.DoString(
                  "e:tag{'chgmsg', id='msg'}\n"
                  "e:tag{'font', face='font.ttf', size='12', color='ffffff', width='60', outline='0', shadow='0'}\n"
                  "e:tag{'print', data='A'}\n"
                  "e:tag{'font', color='ff0000'}\n"
                  "e:tag{'print', data='A'}\n"
                  "e:tag{'/font'}\n"
                  "e:tag{'print', data='A'}\n"
                  "e:tag{'/chgmsg'}",
                  "inline-font-spans"),
              "dispatch inline [font] color span between plain prints");
        sc.SetProps("msg", {{"left", "0"}, {"top", "0"}});
        glViewport(0, 0, 64, 32);
        sc.Draw();
        const auto *ml = sc.FindLayerById("msg");
        Check(ml && ml->glyphs.size() == 3, "inline font integration laid out 3 glyphs");
        auto sample_sc = [&](int x, int y) {
            uint8_t px[4]{};
            glReadPixels(x, 32 - 1 - y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
            return std::array<uint8_t, 4>{px[0], px[1], px[2], px[3]};
        };
        if (ml && ml->glyphs.size() == 3) {
            auto center_of = [&](size_t idx) {
                const auto &g = ml->glyphs[idx];
                return sample_sc(static_cast<int>(g.x + g.w * 0.5f),
                                 static_cast<int>(g.y + g.h * 0.5f));
            };
            const auto p0 = center_of(0);
            const auto p1 = center_of(1);
            const auto p2 = center_of(2);
            Check(p0[0] > 200 && p0[1] > 200 && p0[2] > 200,
                  "inline TextSpan glyph 0 stays white");
            Check(p1[0] > 200 && p1[1] < 40 && p1[2] < 40,
                  "inline TextSpan glyph 1 renders red inside [font color=ff0000]");
            Check(p2[0] > 200 && p2[1] > 200 && p2[2] > 200,
                  "inline TextSpan glyph 2 restores white after [/font]");
        }
        sc.Shutdown();
    }

    // ---- Load transition parity: Windows layer ID order (HENPRI.exe 0x140183b20),
    // zero-duration trans commit, ResetScene scene_fbo_ retention, and same-id
    // parallel decode reload ----
    {
        artc::Compositor load_c;
        load_c.Init(32, 32);
        load_c.SetPackManager(&packs);
        const uint8_t black[4] = {0, 0, 0, 255};
        const uint8_t red_px[4] = {255, 0, 0, 255};
        const uint8_t green_px[4] = {0, 255, 0, 255};
        const uint8_t blue_px[4] = {0, 0, 255, 255};
        const uint8_t cyan_px[4] = {0, 255, 255, 255};
        auto put = [&](const std::string &id, const uint8_t *rgba) {
            Check(load_c.SetPixels(id, rgba, 1, 1), "load parity pixel layer");
            load_c.SetProps(id, {{"left", "0"}, {"top", "0"}, {"w", "32"}, {"h", "32"}});
        };

        // 1. Exact Windows CLayerSet ordering: signed numeric IDs sort numerically
        //    below letter-prefixed overlays (zzamask/zzlogn/znotify/startmask),
        //    and DrawOrderLess stays strictly transitive + allocation-free even
        //    on mixed numeric/alphanumeric IDs.
        put("-273", black);
        put("1.0.-1", black);
        put("1.0.bx", red_px);
        put("500.0", green_px);
        put("500.z.bt.3.bg.2", green_px);
        put("500.z.bt.3.bg.10.0", green_px);
        put("600", blue_px);
        put("20", red_px);
        put("100", red_px);
        put("1hoge", red_px);
        put("20hoge", red_px);
        put("zzamask", black);
        put("zzlogn", cyan_px);
        artc::CompositorOrderRegression::AllocationFree(load_c);
        const auto desc = load_c.DescribeDrawList(32);
        Check(desc.find(" -273[") < desc.find(" 1.0.-1[") &&
              desc.find(" 1.0.-1[") < desc.find(" 1.0.bx[") &&
              desc.find(" 1.0.bx[") < desc.find(" 20[") &&
              desc.find(" 20[") < desc.find(" 100[") &&
              desc.find(" 100[") < desc.find(" 500.0[") &&
              desc.find(" 500.0[") < desc.find(" 500.z.bt.3.bg.2[") &&
              desc.find(" 500.z.bt.3.bg.2[") < desc.find(" 500.z.bt.3.bg.10.0[") &&
              desc.find(" 500.z.bt.3.bg.10.0[") < desc.find(" 600[") &&
              desc.find(" 600[") < desc.find(" zzamask[") &&
              desc.find(" zzamask[") < desc.find(" zzlogn["),
              "Windows layer ID stacking places negative/numeric layers below letter overlays");
        glBindFramebuffer(GL_FRAMEBUFFER, ARTC_DEFAULT_FBO);
        glViewport(0, 0, 32, 32);
        load_c.Draw();
        Check(Pixel()[0] == 0 && Pixel()[1] == 255 && Pixel()[2] == 255,
              "zzlogn renders above zzamask and numeric UI");
        load_c.DeleteLayer("zzlogn");
        load_c.Draw();
        Check(Pixel()[0] == 0 && Pixel()[1] == 0 && Pixel()[2] == 0,
              "zzamask covers numeric scene/UI/dialog layers");
        Check(load_c.HitLayer(16, 16) == "zzamask",
              "zzamask sits topmost for hit testing as well");

        // 2. Full HENPRI Load sequence: click YES -> dialog closes via trans time=0 ->
        //    *load fades Load UI (500.0) to black (zzamask) -> [load] ResetScene ->
        //    restore() puts zzamask + flip() -> quickjumpui trans -> main_blj fades
        //    from black into target scene with ZERO background flash frames.
        load_c.ResetScene();
        put("1.0", red_px);     // current scene background
        put("500.0", green_px); // Load UI
        put("600", blue_px);    // Confirm dialog
        load_c.Draw();
        Check(Pixel()[2] == 255 && Pixel()[1] == 0, "confirm dialog covers Load UI");

        // Click YES (init.dlg_fade == 0 -> trans type=1 time=0 commits dialog hide
        // before *load's uitrans time=1000 captures the Load UI).
        load_c.SetProps("600", {{"visible", "0"}});
        load_c.DiscardTransitionFrame();
        load_c.CommitScene();
        load_c.DeleteLayer("600");
        put("zzamask", black);
        Check(load_c.BeginTransition(1000.0, 1000, {}, 0, 0, 0),
              "start *load fade-to-black transition");
        load_c.Update(1000.0);
        load_c.Draw();
        auto p0 = Pixel();
        Check(p0[1] > 240 && p0[0] < 10 && p0[2] < 10,
              "t=0 of *load fade starts cleanly from Load UI (confirm dialog committed away)");
        load_c.Update(1500.0);
        load_c.Draw();
        auto pmid = Pixel();
        Check(pmid[1] >= 120 && pmid[1] <= 136 && pmid[0] == 0 && pmid[2] == 0,
              "midpoint of *load fade blends Load UI to black without flashing background");
        load_c.Update(2000.0);
        load_c.Draw();
        auto pend = Pixel();
        Check(pend[0] == 0 && pend[1] == 0 && pend[2] == 0,
              "end of *load fade reaches solid black");

        // Simulate [load] -> ResetScene() + saved layers + restore() zzamask + flip().
        load_c.ResetScene();
        put("1.0", red_px);     // saved scene background
        put("500.0", green_px); // saved Save UI
        // restore(): save_reset deletes 500, uimask_on creates zzamask, notification_clear calls flip()
        load_c.DeleteLayer("500");
        put("zzamask", black);
        load_c.Draw();
        auto pflip = Pixel();
        Check(pflip[0] == 0 && pflip[1] == 0 && pflip[2] == 0,
              "flip() after [load] stays solid black with zzamask above 1.0 (zero bg flash)");

        // Also verify conf.notify==0 path: ResetScene() retains scene_fbo_ (black)
        // so BeginTransition() immediately after ResetScene() without a flip() still succeeds.
        load_c.ResetScene();
        put("1.0", cyan_px); // target scene after quickjump + main_blj lydel zzamask
        Check(load_c.BeginTransition(3000.0, 1000, {}, 0, 0, 0),
              "BeginTransition succeeds right after ResetScene without an intervening flip()");
        load_c.Update(3500.0);
        load_c.Draw();
        auto pfadein = Pixel();
        Check(pfadein[0] == 0 && pfadein[1] >= 120 && pfadein[1] <= 136 &&
              pfadein[2] >= 120 && pfadein[2] <= 136,
              "fade-in after ResetScene smoothly blends from retained black frame to target scene");
        load_c.Update(4000.0);
        load_c.Draw();
        auto pdone = Pixel();
        Check(pdone[0] == 0 && pdone[1] == 255 && pdone[2] == 255,
              "loaded target scene reaches full brightness");

        // 3. Same-layer-ID parallel decode waiter reload (LoadSnapshot + anime_reload):
        //    loading the same uncached image onto the same layer ID twice in one
        //    frame before Draw() must still attach the texture instead of dropping it.
        load_c.ResetScene();
        Check(load_c.LoadImage("1.0.fg", "small.tga"), "first parallel lyc of 1.0.fg");
        load_c.DeleteLayerExact("1.0.fg");
        Check(load_c.LoadImage("1.0.fg", "small.tga"), "same-frame reload of 1.0.fg");
        load_c.SetProps("1.0.fg", {{"left", "0"}, {"top", "0"}, {"w", "32"}, {"h", "32"}});
        load_c.Draw();
        const auto *fg_layer = load_c.FindLayerById("1.0.fg");
        Check(fg_layer && fg_layer->texture != 0,
              "same-id same-file parallel decode reload attaches its texture");
        auto pfg = Pixel();
        Check(pfg[0] > 0 || pfg[1] > 0 || pfg[2] > 0,
              "same-id parallel decode reload renders visible pixels");

        load_c.Shutdown();
    }

    // ---- ARTC_ASYNC_DECODE=1 + ReleaseGl() counter underflow / wait safety ----
    {
        setenv("ARTC_ASYNC_DECODE", "1", 1);
        for (int round = 0; round < 3; ++round) {
            artc::Compositor async_c;
            async_c.Init(32, 32);
            async_c.SetPackManager(&packs);
            Check(async_c.LoadImage("a1", "small.tga"), "async load 1");
            Check(async_c.LoadImage("a2", "large.tga"), "async load 2");
            // Immediately release GL while async worker may still be decoding.
            async_c.ReleaseGl();
            async_c.Shutdown();
        }
        unsetenv("ARTC_ASYNC_DECODE");
    }

    // ---- Phase 2 Task #6A: image_cache_ CPU/GPU dedup & texture lifetime stress ----
    {
        auto make_textured_tga = [](int w, int h, uint8_t r_base, uint8_t g_base, uint8_t b_base) {
            std::vector<uint8_t> tga(18, 0);
            tga[2] = 2;
            tga[12] = static_cast<uint8_t>(w & 0xFF);
            tga[13] = static_cast<uint8_t>((w >> 8) & 0xFF);
            tga[14] = static_cast<uint8_t>(h & 0xFF);
            tga[15] = static_cast<uint8_t>((h >> 8) & 0xFF);
            tga[16] = 32;
            tga[17] = 0x28; // top-down, 8-bit alpha
            tga.reserve(18 + static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);
            for (int y = 0; y < h; ++y) {
                for (int x = 0; x < w; ++x) {
                    const uint8_t r = static_cast<uint8_t>((r_base + x * 2) & 0xFF);
                    const uint8_t g = static_cast<uint8_t>((g_base + y * 2) & 0xFF);
                    const uint8_t b = b_base;
                    // Top half opaque (255), bottom half semi-transparent (96) for AlphaGrid hit-test.
                    const uint8_t a = (y < h / 2) ? 255 : 96;
                    tga.push_back(b); // BGRA in TGA
                    tga.push_back(g);
                    tga.push_back(r);
                    tga.push_back(a);
                }
            }
            return tga;
        };
        std::vector<std::pair<std::string, std::vector<uint8_t>>> cache_files;
        for (int i = 0; i < 6; ++i) {
            cache_files.emplace_back(
                "img" + std::to_string(i) + ".tga",
                make_textured_tga(64, 64, static_cast<uint8_t>(40 + i * 35),
                                  static_cast<uint8_t>(220 - i * 30),
                                  static_cast<uint8_t>(30 + i * 40)));
        }
        std::vector<uint8_t> cpack{'p', 'f', '8'};
        auto put32 = [&](uint32_t n) {
            for (int i = 0; i < 4; ++i) cpack.push_back(static_cast<uint8_t>((n >> (8 * i)) & 0xFF));
        };
        uint32_t idx_sz = 4;
        for (const auto &f : cache_files) idx_sz += 16u + static_cast<uint32_t>(f.first.size());
        put32(idx_sz);
        put32(static_cast<uint32_t>(cache_files.size()));
        uint32_t off = 7u + idx_sz;
        for (const auto &f : cache_files) {
            put32(static_cast<uint32_t>(f.first.size()));
            cpack.insert(cpack.end(), f.first.begin(), f.first.end());
            put32(0);
            put32(off);
            put32(static_cast<uint32_t>(f.second.size()));
            off += static_cast<uint32_t>(f.second.size());
        }
        for (const auto &f : cache_files) cpack.insert(cpack.end(), f.second.begin(), f.second.end());
        auto cpack_path = std::filesystem::temp_directory_path() /
            ("artemis-cache-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".pfs");
        { std::ofstream out(cpack_path, std::ios::binary); out.write((char *)cpack.data(), cpack.size()); }
        artc::PackManager cpacks;
        Check(cpacks.OpenChain(cpack_path.string(), {0}), "open synthetic image_cache pack");

        for (int parallel_mode : {0, 1}) {
            setenv("ARTC_PARALLEL_DECODE", parallel_mode ? "1" : "0", 1);
            artc::Compositor cc;
            cc.Init(64, 64);
            cc.SetPackManager(&cpacks);
            glBindFramebuffer(GL_FRAMEBUFFER, ARTC_DEFAULT_FBO);
            glViewport(0, 0, 64, 64);

            // Load 4 distinct 64x64 RGBA images (16 KB GPU each = 64 KB total).
            for (int i = 0; i < 4; ++i) {
                Check(cc.LoadImage("l" + std::to_string(i), "img" + std::to_string(i) + ".tga"),
                      "load cached test image");
            }
            cc.FlushPendingDecodes();
            Check(cc.ImageCacheTextureCount() == 4, "all 4 images cached as GPU textures");
            Check(cc.ImageCacheGpuBytes() == 4u * 64u * 64u * 4u,
                  "GPU cache accounts exact 4 * 64x64 RGBA bytes");
            // CPU cache keeps ONLY compact 32x32 AlphaGrid (1024 B/image), zero full RGBA!
            Check(cc.ImageCacheCpuBytes() == 4u * 1024u &&
                  cc.ImageCacheCpuBytes() < cc.ImageCacheGpuBytes() / 10u,
                  "image_cache_ drops full CPU RGBA residency (keeps compact AlphaGrid only)");

            // Cache hit reuses the exact same shared GL texture without creating another.
            const uint32_t tex0 = cc.FindLayerById("l0")->texture;
            const size_t shared_before_hit = cc.SharedTextureCount();
            Check(tex0 != 0 && glIsTexture(tex0), "cached texture 0 is live GL texture");
            Check(cc.LoadImage("l0_copy", "img0.tga"), "cache-hit load onto second layer");
            cc.FlushPendingDecodes();
            Check(cc.FindLayerById("l0_copy")->texture == tex0,
                  "cache hit shares GPU texture handle across layers");
            Check(cc.SharedTextureCount() == shared_before_hit,
                  "cache hit does not allocate an extra GL texture");

            // AlphaGrid clickablethreshold hit-test equivalence between original and cache-hit layer.
            cc.SetProps("l0", {{"left", "0"}, {"top", "0"}, {"clickablethreshold", "200"}});
            cc.SetProps("l0_copy", {{"left", "0"}, {"top", "0"}, {"clickablethreshold", "200"}});
            for (int i = 1; i < 4; ++i) cc.SetProps("l" + std::to_string(i), {{"visible", "0"}});
            cc.SetProps("l0", {{"visible", "1"}});
            cc.SetProps("l0_copy", {{"visible", "0"}});
            Check(cc.HitLayer(16, 10) == "l0" && cc.HitLayer(16, 50).empty(),
                  "first-load layer uses AlphaGrid for clickablethreshold");
            cc.Draw();
            artc::SnapshotImage snap_orig;
            Check(cc.Snapshot(snap_orig), "snapshot first-load layer");

            cc.SetProps("l0", {{"visible", "0"}});
            cc.SetProps("l0_copy", {{"visible", "1"}});
            Check(cc.HitLayer(16, 10) == "l0_copy" && cc.HitLayer(16, 50).empty(),
                  "cache-hit layer preserves exact AlphaGrid hit-testing");
            cc.Draw();
            artc::SnapshotImage snap_hit;
            Check(cc.Snapshot(snap_hit) && snap_hit.rgba == snap_orig.rgba,
                  "cache-hit layer Snapshot() matches first-load layer pixel-for-pixel");

            // SetPixels on a layer holding a shared cached texture (same 64x64 dims) must NOT
            // mutate the shared texture in place!
            std::vector<uint8_t> white64(64u * 64u * 4u, 255);
            Check(cc.SetPixels("l0", white64.data(), 64, 64), "SetPixels over shared cached layer");
            Check(cc.FindLayerById("l0")->texture != tex0,
                  "SetPixels allocates a private texture instead of mutating shared cached texture");
            cc.SetProps("l0", {{"visible", "0"}});
            cc.Draw();
            artc::SnapshotImage snap_after_setpixels;
            Check(cc.Snapshot(snap_after_setpixels) && snap_after_setpixels.rgba == snap_orig.rgba,
                  "SetPixels on sibling layer leaves shared cached texture pixels untouched");

            // LRU eviction while live layers still reference evicted textures:
            // Set budget to 2 textures (32 KB), forcing eviction of oldest entries (img1, img2).
            const uint32_t tex1 = cc.FindLayerById("l1")->texture;
            const uint32_t tex2 = cc.FindLayerById("l2")->texture;
            Check(glIsTexture(tex1) && glIsTexture(tex2), "l1/l2 textures live before eviction");
            cc.SetImageCacheBudgetBytes(2u * 64u * 64u * 4u);
            Check(cc.ImageCacheTextureCount() == 2, "budget shrink evicts down to 2 cached textures");
            // Evicted textures MUST stay alive because l1 and l2 still hold references!
            Check(glIsTexture(tex1) && glIsTexture(tex2),
                  "LRU-evicted textures remain live while referenced by layers");
            cc.SetProps("l0_copy", {{"visible", "0"}});
            cc.SetProps("l1", {{"visible", "1"}});
            cc.Draw();
            Check(glGetError() == GL_NO_ERROR, "drawing evicted-from-cache live layer has no GL error");
            // Deleting l1 drops the last reference to tex1 -> immediate glDeleteTextures!
            cc.DeleteLayer("l1");
            Check(!glIsTexture(tex1) && glIsTexture(tex2),
                  "deleting last layer holding evicted texture frees GL texture immediately");
            // LoadSolidImage replacing l2 frees tex2!
            Check(cc.LoadSolidImage("l2", 8, 8, 0xFF112233u), "LoadSolidImage replaces evicted layer");
            Check(!glIsTexture(tex2), "LoadSolidImage releases previous evicted shared texture");

            // Stress loop: load/replace/evict/delete/ResetScene.
            for (int r = 0; r < 12; ++r) {
                const std::string f = "img" + std::to_string(r % 6) + ".tga";
                Check(cc.LoadImage("s0", f) && cc.LoadImage("s1", f), "stress shared reload");
                cc.FlushPendingDecodes();
                cc.Draw();
                if (r % 3 == 0) cc.DeleteLayerExact("s0");
                if (r % 4 == 0) cc.ResetScene();
            }
            Check(glGetError() == GL_NO_ERROR, "image_cache_ stress loop produces GL_NO_ERROR");
            // ResetScene retains image_cache_ textures!
            cc.ResetScene();
            Check(cc.ImageCacheTextureCount() > 0 && cc.SharedTextureCount() == cc.ImageCacheTextureCount(),
                  "ResetScene frees scene layers while keeping image_cache_ GPU textures alive");
            std::vector<uint32_t> cached_handles;
            for (const auto &kv : cc.image_cache_) cached_handles.push_back(kv.second.texture);
            // ReleaseGl deletes ALL cached & shared textures cleanly.
            cc.ReleaseGl();
            Check(cc.ImageCacheCpuBytes() == 0 && cc.ImageCacheGpuBytes() == 0 &&
                  cc.ImageCacheTextureCount() == 0 && cc.SharedTextureCount() == 0,
                  "ReleaseGl clears image_cache_ and shared texture ref table");
            for (uint32_t h : cached_handles)
                Check(!glIsTexture(h), "ReleaseGl deletes every cached GL texture");
            // Recreate context state and verify clean reload after ReleaseGl().
            cc.Init(64, 64);
            Check(cc.LoadImage("reborn", "img0.tga"), "reload image cleanly after ReleaseGl+Init");
            cc.FlushPendingDecodes();
            cc.Draw();
            artc::SnapshotImage snap_reborn;
            Check(cc.Snapshot(snap_reborn) && snap_reborn.rgba == snap_orig.rgba &&
                  glGetError() == GL_NO_ERROR,
                  "reloaded image after ReleaseGl renders identical Snapshot pixels");
            cc.Shutdown();
        }
        unsetenv("ARTC_PARALLEL_DECODE");
        std::filesystem::remove(cpack_path);
    }

    // ---- Phase 2 Task #6B: GPU YUV420P (+ alpha mask) video shader fast path ----
    {
        auto render_cpu_yuv_ref = [](const artc::VideoDecoder::Yuv420pFrameView &f,
                                     const std::vector<uint8_t> &bg_rgba) {
            std::vector<uint8_t> out(static_cast<size_t>(f.width) * static_cast<size_t>(f.height) * 4u, 255);
            const bool full = (f.color_range == artc::VideoDecoder::YuvColorRange::Full);
            const bool bt709 = (f.color_space == artc::VideoDecoder::YuvColorSpace::Bt709);
            const double ys = full ? 1.0 : (255.0 / 219.0);
            const double cs = full ? 1.0 : (255.0 / 224.0);
            const double y_off = full ? 0.0 : (16.0 / 255.0);
            const double c_off = 128.0 / 255.0;
            const double rv = (bt709 ? 1.5748 : 1.4020) * cs;
            const double gu = (bt709 ? -0.18732427 : -0.34413629) * cs;
            const double gv = (bt709 ? -0.46812427 : -0.71413629) * cs;
            const double bu = (bt709 ? 1.8556 : 1.7720) * cs;
            const int cw = f.chroma_width, ch = f.chroma_height;
            auto sample_bilinear = [](const uint8_t *plane, int pw, int ph, int stride,
                                      double u, double v) {
                const double fx = std::clamp(u * pw - 0.5, 0.0, static_cast<double>(pw - 1));
                const double fy = std::clamp(v * ph - 0.5, 0.0, static_cast<double>(ph - 1));
                const int x0 = static_cast<int>(std::floor(fx));
                const int y0 = static_cast<int>(std::floor(fy));
                const int x1 = std::min(pw - 1, x0 + 1);
                const int y1 = std::min(ph - 1, y0 + 1);
                const double tx = fx - x0, ty = fy - y0;
                const double c00 = plane[y0 * stride + x0] / 255.0;
                const double c10 = plane[y0 * stride + x1] / 255.0;
                const double c01 = plane[y1 * stride + x0] / 255.0;
                const double c11 = plane[y1 * stride + x1] / 255.0;
                return (c00 * (1.0 - tx) + c10 * tx) * (1.0 - ty) +
                       (c01 * (1.0 - tx) + c11 * tx) * ty;
            };
            const double uv_sx = static_cast<double>(f.width) / static_cast<double>(cw * 2);
            const double uv_sy = static_cast<double>(f.height) / static_cast<double>(ch * 2);
            for (int y = 0; y < f.height; ++y) {
                const double v_coord = (y + 0.5) / static_cast<double>(f.height);
                for (int x = 0; x < f.width; ++x) {
                    const double u_coord = (x + 0.5) / static_cast<double>(f.width);
                    const double y_val = f.y[y * f.y_stride + x] / 255.0;
                    const double u_val = sample_bilinear(f.u, cw, ch, f.u_stride,
                                                         u_coord * uv_sx, v_coord * uv_sy);
                    const double v_val = sample_bilinear(f.v, cw, ch, f.v_stride,
                                                         u_coord * uv_sx, v_coord * uv_sy);
                    const double yy = y_val - y_off;
                    const double uu = u_val - c_off;
                    const double vv = v_val - c_off;
                    double r = std::clamp(ys * yy + rv * vv, 0.0, 1.0);
                    double g = std::clamp(ys * yy + gu * uu + gv * vv, 0.0, 1.0);
                    double b = std::clamp(ys * yy + bu * uu, 0.0, 1.0);
                    double a = 1.0;
                    if (f.has_mask && f.mask_y) {
                        a = sample_bilinear(f.mask_y, f.mask_width, f.mask_height,
                                            f.mask_stride, u_coord, v_coord);
                    }
                    const size_t idx = (static_cast<size_t>(y) * static_cast<size_t>(f.width) +
                                        static_cast<size_t>(x)) * 4u;
                    const double br = bg_rgba[idx + 0] / 255.0;
                    const double bg = bg_rgba[idx + 1] / 255.0;
                    const double bb = bg_rgba[idx + 2] / 255.0;
                    out[idx + 0] = static_cast<uint8_t>(std::lround((r * a + br * (1.0 - a)) * 255.0));
                    out[idx + 1] = static_cast<uint8_t>(std::lround((g * a + bg * (1.0 - a)) * 255.0));
                    out[idx + 2] = static_cast<uint8_t>(std::lround((b * a + bb * (1.0 - a)) * 255.0));
                    out[idx + 3] = 255;
                }
            }
            return out;
        };

        auto measure_quality = [](const std::vector<uint8_t> &a, const std::vector<uint8_t> &b,
                                  int w, int h, double &out_psnr, double &out_mean_err) {
            double mse_sum = 0.0;
            double abs_sum = 0.0;
            const size_t n_rgb = static_cast<size_t>(w) * static_cast<size_t>(h) * 3u;
            for (size_t px = 0; px < static_cast<size_t>(w) * static_cast<size_t>(h); ++px) {
                for (int ch = 0; ch < 3; ++ch) {
                    const double d = std::abs(double(a[px * 4 + ch]) - double(b[px * 4 + ch]));
                    mse_sum += d * d;
                    abs_sum += d;
                }
            }
            const double mse = mse_sum / static_cast<double>(n_rgb);
            out_mean_err = abs_sum / static_cast<double>(n_rgb);
            out_psnr = (mse <= 1e-12) ? 99.0 : (10.0 * std::log10((255.0 * 255.0) / mse));
        };

        struct YuvCase {
            const char *name;
            int w, h;
            int y_stride, u_stride, v_stride, mask_stride;
            artc::VideoDecoder::YuvColorSpace cs;
            artc::VideoDecoder::YuvColorRange range;
            bool with_mask;
        };
        const YuvCase cases[] = {
            {"BT.601 Limited no-mask", 64, 48, 64, 32, 32, 0,
             artc::VideoDecoder::YuvColorSpace::Bt601, artc::VideoDecoder::YuvColorRange::Limited, false},
            {"BT.601 Full no-mask", 64, 48, 64, 32, 32, 0,
             artc::VideoDecoder::YuvColorSpace::Bt601, artc::VideoDecoder::YuvColorRange::Full, false},
            {"BT.709 Limited no-mask", 64, 48, 64, 32, 32, 0,
             artc::VideoDecoder::YuvColorSpace::Bt709, artc::VideoDecoder::YuvColorRange::Limited, false},
            {"BT.709 Full no-mask", 64, 48, 64, 32, 32, 0,
             artc::VideoDecoder::YuvColorSpace::Bt709, artc::VideoDecoder::YuvColorRange::Full, false},
            {"BT.601 Limited + alpha mask", 64, 48, 64, 32, 32, 64,
             artc::VideoDecoder::YuvColorSpace::Bt601, artc::VideoDecoder::YuvColorRange::Limited, true},
            {"Padded stride + odd dims + mask", 37, 25, 64, 32, 32, 48,
             artc::VideoDecoder::YuvColorSpace::Bt709, artc::VideoDecoder::YuvColorRange::Limited, true},
        };

        std::vector<uint8_t> snap_bt601_lim, snap_bt601_full, snap_bt709_lim;
        for (const auto &tc : cases) {
            const int cw = (tc.w + 1) >> 1;
            const int ch = (tc.h + 1) >> 1;
            // Fill padding bytes with canary values (0xDE / 0x00 / 0xFF) so any stride bug fails loudly.
            std::vector<uint8_t> y_buf(static_cast<size_t>(tc.y_stride) * tc.h, 0xFF);
            std::vector<uint8_t> u_buf(static_cast<size_t>(tc.u_stride) * ch, 0x00);
            std::vector<uint8_t> v_buf(static_cast<size_t>(tc.v_stride) * ch, 0xFF);
            std::vector<uint8_t> m_buf;
            if (tc.with_mask) m_buf.assign(static_cast<size_t>(tc.mask_stride) * tc.h, 0xDE);

            const bool full = (tc.range == artc::VideoDecoder::YuvColorRange::Full);
            for (int y = 0; y < tc.h; ++y) {
                for (int x = 0; x < tc.w; ++x) {
                    const double t = static_cast<double>(x) / std::max(1, tc.w - 1);
                    const double y_val = full ? (t * 255.0) : (16.0 + t * 219.0);
                    y_buf[y * tc.y_stride + x] = static_cast<uint8_t>(std::lround(y_val));
                    if (tc.with_mask) {
                        uint8_t mv = 128;
                        if (x < tc.w / 3) mv = 0;
                        else if (x >= (tc.w * 2) / 3) mv = 255;
                        else mv = static_cast<uint8_t>((y * 255) / std::max(1, tc.h - 1));
                        m_buf[y * tc.mask_stride + x] = mv;
                    }
                }
            }
            for (int y = 0; y < ch; ++y) {
                for (int x = 0; x < cw; ++x) {
                    // Rich multi-hue pattern (quadrants with strong Cb/Cr excursions).
                    const bool right = x >= cw / 2;
                    const bool bottom = y >= ch / 2;
                    const uint8_t u_val = full ? (right ? 40 : 215) : (right ? 48 : 208);
                    const uint8_t v_val = full ? (bottom ? 225 : 35) : (bottom ? 216 : 44);
                    u_buf[y * tc.u_stride + x] = u_val;
                    v_buf[y * tc.v_stride + x] = v_val;
                }
            }

            std::vector<uint8_t> bg(static_cast<size_t>(tc.w) * tc.h * 4u, 255);
            for (int y = 0; y < tc.h; ++y) {
                for (int x = 0; x < tc.w; ++x) {
                    const size_t idx = (static_cast<size_t>(y) * tc.w + x) * 4u;
                    const bool checker = ((x / 4) + (y / 4)) % 2 == 0;
                    bg[idx + 0] = checker ? 20 : 230;
                    bg[idx + 1] = checker ? 60 : 210;
                    bg[idx + 2] = checker ? 220 : 30;
                    bg[idx + 3] = 255;
                }
            }

            artc::VideoDecoder::Yuv420pFrameView view;
            view.width = tc.w;
            view.height = tc.h;
            view.chroma_width = cw;
            view.chroma_height = ch;
            view.y = y_buf.data();
            view.u = u_buf.data();
            view.v = v_buf.data();
            view.y_stride = tc.y_stride;
            view.u_stride = tc.u_stride;
            view.v_stride = tc.v_stride;
            view.color_space = tc.cs;
            view.color_range = tc.range;
            if (tc.with_mask) {
                view.has_mask = true;
                view.mask_y = m_buf.data();
                view.mask_width = tc.w;
                view.mask_height = tc.h;
                view.mask_stride = tc.mask_stride;
                view.mask_range = artc::VideoDecoder::YuvColorRange::Full;
            }

            artc::Compositor yc;
            yc.Init(tc.w, tc.h);
            Check(yc.SupportsYuvUpload(), "GL compositor supports GPU YUV420P upload");
            Check(yc.SetPixels("1", bg.data(), tc.w, tc.h), "install YUV test background");
            const uint64_t rev_before = yc.Revision();
            Check(yc.SetYuvPixels("2", view), tc.name);
            Check(yc.Revision() == rev_before + 1, "SetYuvPixels bumps Revision() by 1");
            glBindFramebuffer(GL_FRAMEBUFFER, ARTC_DEFAULT_FBO);
            glViewport(0, 0, tc.w, tc.h);
            yc.Draw();
            artc::SnapshotImage gpu_snap;
            Check(yc.Snapshot(gpu_snap) && gpu_snap.width == tc.w && gpu_snap.height == tc.h,
                  "Snapshot GPU YUV420P frame");
            const auto cpu_ref = render_cpu_yuv_ref(view, bg);
            double psnr = 0.0, mean_err = 0.0;
            measure_quality(gpu_snap.rgba, cpu_ref, tc.w, tc.h, psnr, mean_err);
            if (psnr < 42.0 || mean_err > 1.5) {
                std::cerr << "YUV case failed (" << tc.name << "): PSNR=" << psnr
                          << " dB mean_err=" << mean_err << " LSB\n";
            }
            Check(psnr >= 42.0 && mean_err <= 1.5, tc.name);

            if (tc.with_mask) {
                // Verify mask alignment: left third (mask=0) shows pure background!
                const size_t left_idx = (static_cast<size_t>(tc.h / 2) * tc.w + 2u) * 4u;
                Check(std::abs(int(gpu_snap.rgba[left_idx + 0]) - int(bg[left_idx + 0])) <= 1 &&
                      std::abs(int(gpu_snap.rgba[left_idx + 1]) - int(bg[left_idx + 1])) <= 1 &&
                      std::abs(int(gpu_snap.rgba[left_idx + 2]) - int(bg[left_idx + 2])) <= 1,
                      "alpha mask=0 exposes exact underlying background");
                // SnapshotLayer on masked YUV layer preserves alpha channel!
                artc::SnapshotImage lsnap;
                Check(yc.SnapshotLayer("2", lsnap) && lsnap.width == tc.w && lsnap.height == tc.h,
                      "SnapshotLayer succeeds on YUV video layer");
                const size_t right_idx = (static_cast<size_t>(tc.h / 2) * tc.w + (tc.w - 2u)) * 4u;
                Check(lsnap.rgba[left_idx + 3] <= 2 && lsnap.rgba[right_idx + 3] >= 253,
                      "SnapshotLayer on masked YUV layer preserves aligned alpha mask");
            }
            if (std::string(tc.name) == "BT.601 Limited no-mask") snap_bt601_lim = gpu_snap.rgba;
            if (std::string(tc.name) == "BT.601 Full no-mask") snap_bt601_full = gpu_snap.rgba;
            if (std::string(tc.name) == "BT.709 Limited no-mask") snap_bt709_lim = gpu_snap.rgba;
            Check(glGetError() == GL_NO_ERROR, "YUV shader draw has GL_NO_ERROR");
            yc.Shutdown();
        }
        // Confirm color-space and color-range uniforms actually produce distinct outputs.
        Check(snap_bt601_lim != snap_bt709_lim, "BT.601 and BT.709 shader matrices differ");
        Check(snap_bt601_lim != snap_bt601_full, "Limited and Full range parameters differ");

        // YUV layer texture reuse, resize, mask toggle, transform/tint/opacity/clip, and lifetime cleanup.
        {
            artc::Compositor yl;
            yl.Init(32, 32);
            std::vector<uint8_t> y32(32 * 32, 180), u16(16 * 16, 80), v16(16 * 16, 200), m32(32 * 32, 200);
            artc::VideoDecoder::Yuv420pFrameView vf;
            vf.width = 32; vf.height = 32; vf.chroma_width = 16; vf.chroma_height = 16;
            vf.y = y32.data(); vf.u = u16.data(); vf.v = v16.data();
            vf.y_stride = 32; vf.u_stride = 16; vf.v_stride = 16;
            vf.has_mask = true; vf.mask_y = m32.data(); vf.mask_width = 32; vf.mask_height = 32; vf.mask_stride = 32;
            Check(yl.SetYuvPixels("vid", vf), "upload initial masked YUV layer");
            const auto *vl = yl.FindLayerById("vid");
            Check(vl && vl->yuv_active && glIsTexture(vl->yuv_tex_y) && glIsTexture(vl->yuv_tex_u) &&
                  glIsTexture(vl->yuv_tex_v) && glIsTexture(vl->yuv_tex_mask),
                  "all 4 YUV+Mask GL textures allocated");
            const uint32_t ty = vl->yuv_tex_y, tu = vl->yuv_tex_u, tv = vl->yuv_tex_v, tm = vl->yuv_tex_mask;
            // Same-size frame update reuses all 4 textures in place!
            Check(yl.SetYuvPixels("vid", vf), "in-place same-size YUV frame update");
            vl = yl.FindLayerById("vid");
            Check(vl->yuv_tex_y == ty && vl->yuv_tex_u == tu && vl->yuv_tex_v == tv && vl->yuv_tex_mask == tm,
                  "same-size YUV update reuses GL textures via glTexSubImage2D");
            // Toggle mask off -> mask texture freed cleanly.
            vf.has_mask = false; vf.mask_y = nullptr;
            Check(yl.SetYuvPixels("vid", vf), "toggle YUV mask off");
            Check(!glIsTexture(tm) && yl.FindLayerById("vid")->yuv_tex_mask == 0,
                  "disabling mask frees mask GL texture");
            // Transform + opacity + tint + clip on YUV video layer.
            const uint8_t black_px[4] = {0, 0, 0, 255};
            Check(yl.SetPixels("0", black_px, 1, 1), "black bg for YUV effects");
            yl.SetProps("0", {{"w", "32"}, {"h", "32"}});
            yl.SetProps("vid", {{"left", "4"}, {"top", "4"}, {"w", "16"}, {"h", "16"},
                                {"alpha", "128"}, {"colormultiply", "0x80FF80"}});
            glBindFramebuffer(GL_FRAMEBUFFER, ARTC_DEFAULT_FBO);
            glViewport(0, 0, 32, 32);
            yl.Draw();
            artc::SnapshotImage eff_snap;
            Check(yl.Snapshot(eff_snap), "snapshot YUV layer with opacity+tint+placement");
            // Inside (10,10) has tinted video pixels; outside (28,28) stays black.
            const size_t in_idx = (10u * 32u + 10u) * 4u;
            const size_t out_idx = (28u * 32u + 28u) * 4u;
            Check((eff_snap.rgba[in_idx + 0] > 20 || eff_snap.rgba[in_idx + 1] > 20) &&
                  eff_snap.rgba[out_idx + 0] == 0 && eff_snap.rgba[out_idx + 1] == 0,
                  "YUV layer preserves transform, opacity, and tint semantics");
            // Normal YUV playback (not cross-sampled as a custom shader uniform) must
            // allocate zero auxiliary RGBA resolve texture/FBO.
            Check(yl.FindLayerById("vid")->yuv_rgba_tex == 0 &&
                  yl.FindLayerById("vid")->yuv_rgba_fbo == 0,
                  "unreferenced YUV layer keeps zero auxiliary RGBA resolve FBO");
            // Custom HLSL/GLSL shader cross-sampling a playing YUV layer (e.g. textureUser)
            // lazily resolves full RGB+Alpha instead of sampling raw grayscale Y-luma!
            yl.SetPackManager(&packs);
            Check(yl.LoadShader("sample_user_yuv", "filter.glsl"),
                  "compile custom shader cross-sampling textureUser");
            // Strong chroma (Cb=40, Cr=240 -> vivid red-magenta, R >> B and R >> G)
            // with left-half transparent mask (0) and right-half opaque mask (255).
            std::vector<uint8_t> cy(32 * 32, 128), cu(16 * 16, 40), cv(16 * 16, 240), cm(32 * 32, 255);
            for (int r = 0; r < 32; ++r)
                for (int col = 0; col < 16; ++col)
                    cm[r * 32 + col] = 0;
            vf.y = cy.data(); vf.u = cu.data(); vf.v = cv.data();
            vf.has_mask = true; vf.mask_y = cm.data();
            Check(yl.SetYuvPixels("vid", vf), "upload vivid-chroma masked YUV source");
            yl.SetProps("vid", {{"visible", "0"}}); // hidden source layer still usable as textureUser
            const uint8_t white_px[4] = {255, 255, 255, 255};
            Check(yl.SetPixels("fx", white_px, 1, 1), "create custom-shader receiver layer");
            yl.SetProps("fx", {{"left", "0"}, {"top", "0"}, {"w", "32"}, {"h", "32"},
                               {"shader", "sample_user_yuv"}, {"textureUser", "vid"},
                               {"userMix", "1"}});
            glBindFramebuffer(GL_FRAMEBUFFER, ARTC_DEFAULT_FBO);
            glViewport(0, 0, 32, 32);
            yl.Draw();
            const uint32_t resolved_tex = yl.FindLayerById("vid")->yuv_rgba_tex;
            const uint32_t resolved_fbo = yl.FindLayerById("vid")->yuv_rgba_fbo;
            Check(resolved_tex != 0 && glIsTexture(resolved_tex) && resolved_fbo != 0,
                  "cross-sampled YUV layer lazily allocates RGBA resolve texture");
            artc::SnapshotImage xsnap;
            Check(yl.Snapshot(xsnap), "snapshot custom shader cross-sampling YUV textureUser");
            const size_t x_left = (16u * 32u + 4u) * 4u;   // mask=0 -> black background (0,0,0)
            const size_t x_right = (16u * 32u + 24u) * 4u; // mask=255 -> vivid red (R > 200, G < 90, B < 60)
            Check(xsnap.rgba[x_left + 0] <= 2 && xsnap.rgba[x_left + 1] <= 2 && xsnap.rgba[x_left + 2] <= 2,
                  "cross-sampled YUV textureUser preserves alpha mask=0");
            Check(xsnap.rgba[x_right + 0] > 200 && xsnap.rgba[x_right + 1] < 90 && xsnap.rgba[x_right + 2] < 60,
                  "cross-sampled YUV textureUser resolves full RGB chroma (not grayscale Y)");
            yl.DeleteLayer("fx");
            // Format switch YUV -> SetPixels RGBA frees all Y/U/V + resolved RGBA textures/FBO!
            // (glGenTextures may immediately reuse one freed handle for the new RGBA texture.)
            Check(yl.SetPixels("vid", black_px, 1, 1), "switch YUV layer back to RGBA SetPixels");
            const uint32_t rgba_tex = yl.FindLayerById("vid")->texture;
            Check(!yl.FindLayerById("vid")->yuv_active && rgba_tex != 0 &&
                  yl.FindLayerById("vid")->yuv_rgba_tex == 0 &&
                  yl.FindLayerById("vid")->yuv_rgba_fbo == 0 &&
                  (resolved_tex == rgba_tex || !glIsTexture(resolved_tex)) &&
                  (ty == rgba_tex || !glIsTexture(ty)) &&
                  (tu == rgba_tex || !glIsTexture(tu)) &&
                  (tv == rgba_tex || !glIsTexture(tv)),
                  "switching YUV layer to SetPixels deletes all Y/U/V and resolved RGBA GL objects");
            // Re-attach YUV and verify ReleaseGl frees all 4 textures!
            vf.has_mask = true; vf.mask_y = m32.data();
            Check(yl.SetYuvPixels("vid", vf), "re-upload masked YUV layer before ReleaseGl");
            vl = yl.FindLayerById("vid");
            const uint32_t ty2 = vl->yuv_tex_y, tu2 = vl->yuv_tex_u, tv2 = vl->yuv_tex_v, tm2 = vl->yuv_tex_mask;
            yl.ReleaseGl();
            Check(!glIsTexture(ty2) && !glIsTexture(tu2) && !glIsTexture(tv2) && !glIsTexture(tm2) &&
                  glGetError() == GL_NO_ERROR,
                  "ReleaseGl frees all Y/U/V/Mask GL textures without error");
            yl.Shutdown();
        }

#if defined(ARTC_TEST_MOVIE)
        // End-to-end real VideoDecoder GPU YUV420P vs CPU ConvertStaged reference (unmasked & masked).
        for (bool use_mask : {false, true}) {
            artc::VideoDecoder dec;
            Check(dec.Open(movie, use_mask ? movie : artc::VideoDecoder::Bytes{}),
                  "open real synthetic movie for GPU vs CPU parity");
            double pts = 0, dur = 0;
            Check(dec.Advance(pts, dur) && dec.StageLookahead(), "stage movie frame 0");
            artc::VideoDecoder::Yuv420pFrameView yv;
            artc::VideoDecoder::Frame cf;
            Check(dec.ExportStagedYuv420p(yv) && dec.ConvertStaged(cf),
                  "export YUV420P and ConvertStaged reference on same staged frame");

            artc::Compositor gc, rc;
            gc.Init(cf.width, cf.height);
            rc.Init(cf.width, cf.height);
            const uint8_t bg_px[4] = {20, 80, 210, 255};
            Check(gc.SetPixels("1", bg_px, 1, 1) && rc.SetPixels("1", bg_px, 1, 1), "parity bg");
            gc.SetProps("1", {{"w", std::to_string(cf.width)}, {"h", std::to_string(cf.height)}});
            rc.SetProps("1", {{"w", std::to_string(cf.width)}, {"h", std::to_string(cf.height)}});
            Check(gc.SetYuvPixels("2", yv), "upload real staged YUV420P frame");
            Check(rc.SetPixels("2", cf.rgba.data(), cf.width, cf.height), "upload ConvertStaged RGBA frame");
            glBindFramebuffer(GL_FRAMEBUFFER, ARTC_DEFAULT_FBO);
            glViewport(0, 0, cf.width, cf.height);
            gc.Draw();
            artc::SnapshotImage gsnap, rsnap;
            Check(gc.Snapshot(gsnap), "snapshot GPU YUV movie");
            rc.Draw();
            Check(rc.Snapshot(rsnap), "snapshot CPU ConvertStaged movie");
            double psnr = 0.0, mean_err = 0.0;
            measure_quality(gsnap.rgba, rsnap.rgba, cf.width, cf.height, psnr, mean_err);
            Check(psnr >= 42.0 && mean_err <= 1.5 && glGetError() == GL_NO_ERROR,
                  use_mask ? "real masked movie GPU YUV matches ConvertStaged CPU reference"
                           : "real unmasked movie GPU YUV matches ConvertStaged CPU reference");
            gc.Shutdown();
            rc.Shutdown();
        }
#endif
    }

    // ---- Phase 2 Task #4: Compositor + GlyphAtlas safe single-page LRU integration ----
    {
        artc::Compositor ga;
        ga.Init(256, 256);
        ga.SetPackManager(&packs);
        Check(ga.LoadFont("font.ttf"), "load font for GlyphAtlas LRU integration");
        glBindFramebuffer(GL_FRAMEBUFFER, ARTC_DEFAULT_FBO);
        glViewport(0, 0, 256, 256);

        // Pin page 0 with a red glyph on layer "pinned_msg".
        // Use size=256 + outline=8 + shadow=120 so each cell is ~300x340px (~6 cells/page),
        // filling all 16 pages cleanly in ~100 glyphs.
        const std::map<std::string, std::string> big_style = {
            {"outline", "8"}, {"outlinecolor", "0x000000"}, {"shadow", "120"}};
        Check(ga.SetText("pinned_msg", "A", 256, 0xFF0000, 400, big_style),
              "place pinned glyph on page 0");
        const auto *pinned_layer = ga.FindLayerById("pinned_msg");
        Check(pinned_layer && pinned_layer->glyphs.size() == 1, "pinned layer has 1 glyph");
        const size_t pinned_page = pinned_layer->glyphs[0].page;
        const uint32_t pinned_tex = ga.GlyphPageTextureHandle(pinned_page);
        Check(pinned_tex != 0 && glIsTexture(pinned_tex), "pinned page has live GL texture");
        ga.SetProps("pinned_msg", {{"left", "0"}, {"top", "0"}});

        // Fill all kMaxPages (16) and overflow into single-page LRU evictions using a
        // separate layer "scroll_msg" with distinct fill colors.
        // Record pinned_page's generation once page 0 has filled and packing moved to page 1.
        uint32_t color_id = 1;
        uint64_t pinned_gen_stable = 0;
        bool pinned_gen_captured = false;
        while (ga.Atlas().PageEvictions() < 2 && color_id < 1000) {
            Check(ga.SetText("scroll_msg", "A", 256, 0x000100u + color_id, 400, big_style),
                  "fill atlas pages to trigger cold LRU eviction");
            if (!pinned_gen_captured && ga.Atlas().Pages().size() > pinned_page + 1) {
                pinned_gen_stable = ga.Atlas().Pages()[pinned_page].generation;
                pinned_gen_captured = true;
            }
            ++color_id;
        }
        Check(pinned_gen_captured && ga.Atlas().PageEvictions() >= 2 && ga.Atlas().FullResets() == 0,
              "overflow triggers single-page LRU eviction without full atlas reset");
        // Verify pinned page was NEVER evicted or re-uploaded once filled, and its GL handle survived!
        Check(ga.GlyphPageTextureHandle(pinned_page) == pinned_tex &&
              ga.Atlas().Pages()[pinned_page].generation == pinned_gen_stable &&
              glIsTexture(pinned_tex),
              "pinned page keeps identical GL texture and generation across LRU evictions");
        // The single SetText call that triggers a cold-page eviction must re-upload
        // ONLY the single recycled victim page (delta == 1, NOT all 16 pages!).
        const size_t evicts_before = ga.Atlas().PageEvictions();
        uint64_t eviction_upload_delta = 0;
        while (ga.Atlas().PageEvictions() == evicts_before && color_id < 2000) {
            const uint64_t up_before = ga.GlyphPageUploadCount();
            Check(ga.SetText("scroll_msg", "A", 256, 0x000100u + color_id, 400, big_style),
                  "advance to next single-page LRU eviction");
            if (ga.Atlas().PageEvictions() > evicts_before)
                eviction_upload_delta = ga.GlyphPageUploadCount() - up_before;
            ++color_id;
        }
        Check(ga.Atlas().PageEvictions() == evicts_before + 1 &&
              eviction_upload_delta == 1,
              "single-page eviction re-uploads ONLY the single recycled page (delta == 1)");
        // Draw pinned_msg alone and confirm its red pixels are still 100% intact!
        ga.SetProps("scroll_msg", {{"visible", "0"}});
        ga.Draw();
        artc::SnapshotImage pin_snap;
        Check(ga.Snapshot(pin_snap), "snapshot pinned text after LRU evictions");
        int red_pixels = 0;
        for (size_t i = 0; i + 3 < pin_snap.rgba.size(); i += 4)
            if (pin_snap.rgba[i] > 200 && pin_snap.rgba[i + 1] < 20 && pin_snap.rgba[i + 2] < 20)
                ++red_pixels;
        Check(red_pixels > 100, "pinned layer renders intact red pixels after cold page evictions");

        // All-pinned fallback: pin every page across live layers, then overflow -> WasReset() full rebuild.
        ga.DeleteLayer("scroll_msg");
        std::set<size_t> pinned_set = {pinned_page};
        int pin_layer_idx = 0;
        while (pinned_set.size() < ga.Atlas().MaxPages() && color_id < 4000) {
            const std::string lid = "pin_" + std::to_string(pin_layer_idx);
            Check(ga.SetText(lid, "A", 256, 0x010000u + color_id, 400, big_style),
                  "populate layer to pin each atlas page");
            const auto *pl = ga.FindLayerById(lid);
            Check(pl && !pl->glyphs.empty(), "pinned layer has glyph");
            const size_t pg = pl->glyphs[0].page;
            if (pinned_set.insert(pg).second) {
                ++pin_layer_idx; // keep this layer alive so `pg` remains pinned
            } else {
                ga.DeleteLayer(lid);
            }
            ++color_id;
        }
        Check(pinned_set.size() == ga.Atlas().MaxPages(), "all 16 atlas pages pinned by live layers");
        const size_t resets_before = ga.Atlas().FullResets();
        while (ga.Atlas().FullResets() == resets_before && color_id < 6000) {
            Check(ga.SetText("overflow_msg", "A", 256, 0x020000u + color_id, 400, big_style),
                  "all-pinned overflow falls back to full reset cleanly");
            ++color_id;
        }
        Check(ga.Atlas().FullResets() == resets_before + 1 && !ga.Atlas().WasReset() &&
              glGetError() == GL_NO_ERROR,
              "all-pinned overflow triggers WasReset() full rebuild cleanly with GL_NO_ERROR");
        ga.Shutdown();
    }

    // ---- Phase 2: DX11 SM4/5 Runtime ABI & 8 GPU Pixel Verification Tests ----
    {
        const auto caps = artc::QueryGlCaps();
#if defined(ARTC_TEST_CGL)
        Check(caps.is_core_profile && caps.has_ubo && caps.has_sampler_objects &&
              caps.has_texel_fetch && caps.has_mrt,
              "Phase 2 DX11 GPU tests require OpenGL 4.1 Core capabilities");
#endif
        // Build a synthetic PF8 pack containing 100% synthetic DX11 HLSL shaders,
        // an included header, a synthetic DXBC blob, and a synthetic auxiliary TGA.
        auto make_solid_tga = [](int tw, int th, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
            std::vector<unsigned char> tga(18, 0);
            tga[2] = 2;
            tga[12] = static_cast<unsigned char>(tw & 255);
            tga[13] = static_cast<unsigned char>((tw >> 8) & 255);
            tga[14] = static_cast<unsigned char>(th & 255);
            tga[15] = static_cast<unsigned char>((th >> 8) & 255);
            tga[16] = 32;
            tga[17] = 0x28; // top-left origin, 8-bit alpha
            for (int i = 0; i < tw * th; ++i) {
                tga.insert(tga.end(), {b, g, r, a});
            }
            return tga;
        };

        const std::string inc_common = R"(
#define ARTC_SYNTH_BIAS_SCALE 1.0
float3 apply_bias(float3 c, float b) {
    return saturate(c + b * ARTC_SYNTH_BIAS_SCALE);
}
)";
        // Test 1: DX11 cbuffer dynamic params + Texture2D.Sample + #include
        const std::string sh_cbuffer = R"(
#include "common.hlsl"
cbuffer Params : register(b0) {
    float4 tint;
    float bias;
};
Texture2D textureFore : register(t0);
SamplerState sFore : register(s0) {
    Filter = MIN_MAG_MIP_POINT;
    AddressU = CLAMP;
    AddressV = CLAMP;
};
struct PS_IN {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};
float4 ps(PS_IN input) : SV_Target {
    float4 c = textureFore.Sample(sFore, input.uv);
    return float4(apply_bias(c.rgb * tint.rgb, bias), c.a * tint.a);
}
)";
        // Test 2A: POINT + WRAP sampler state
        const std::string sh_point_wrap = R"(
Texture2D srcTex : register(t1);
SamplerState sPointWrap : register(s0) {
    Filter = MIN_MAG_MIP_POINT;
    AddressU = WRAP;
    AddressV = WRAP;
};
struct PS_IN { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
float4 ps(PS_IN input) : SV_Target {
    return srcTex.Sample(sPointWrap, input.uv * 2.0);
}
)";
        // Test 2B: LINEAR + CLAMP sampler state (sampling the exact same texture)
        const std::string sh_linear_clamp = R"(
Texture2D srcTex : register(t1);
SamplerState sLinearClamp : register(s0) {
    Filter = MIN_MAG_MIP_LINEAR;
    AddressU = CLAMP;
    AddressV = CLAMP;
};
struct PS_IN { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
float4 ps(PS_IN input) : SV_Target {
    return srcTex.Sample(sLinearClamp, input.uv * 2.0);
}
)";
        // Test 3: Texture2D.Load(int3(x,y,0)) + GetDimensions(w,h)
        const std::string sh_load_dims = R"(
Texture2D srcTex : register(t1);
struct PS_IN { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
float4 ps(PS_IN input) : SV_Target {
    uint w, h;
    srcTex.GetDimensions(w, h);
    int tx = clamp(int(floor(input.uv.x * float(w))), 0, int(w) - 1);
    int ty = clamp(int(floor(input.uv.y * float(h))), 0, int(h) - 1);
    float4 texel = srcTex.Load(int3(tx, ty, 0));
    float ok = (w == 4u && h == 4u) ? 1.0 : 0.0;
    return float4(texel.rgb * ok, 1.0);
}
)";
        // Test 4: SV_Position top-left stage coordinate alignment (1.0x & 1.8x)
        const std::string sh_sv_pos = R"(
struct PS_IN { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
float4 ps(PS_IN input) : SV_Target {
    int cx = int(floor(input.pos.x / 4.0));
    int cy = int(floor(input.pos.y / 4.0));
    float checker = (((cx + cy) & 1) == 0) ? 1.0 : 0.0;
    float topHalf = (input.pos.y < 16.0) ? 1.0 : 0.0;
    float leftHalf = (input.pos.x < 16.0) ? 1.0 : 0.0;
    return float4(checker, topHalf, leftHalf, 1.0);
}
)";
        // Test 5: mul(v, M) (left half) and mul(M, v) (right half) with asymmetric matrix
        const std::string sh_mul_mat = R"(
cbuffer MatParams : register(b0) {
    float4x4 colorMat;
};
Texture2D textureFore : register(t0);
SamplerState sFore : register(s0) {
    Filter = MIN_MAG_MIP_POINT;
    AddressU = CLAMP;
    AddressV = CLAMP;
};
struct PS_IN { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
float4 ps(PS_IN input) : SV_Target {
    float4 c = textureFore.Sample(sFore, input.uv);
    float4 v = float4(c.rgb, 1.0);
    float4 outv = (input.uv.x < 0.5) ? mul(v, colorMat) : mul(colorMat, v);
    return float4(saturate(outv.rgb), 1.0);
}
)";
        // Test 6: clip() discard + ddx/ddy screen-space gradient
        const std::string sh_clip_deriv = R"(
struct PS_IN { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
float4 ps(PS_IN input) : SV_Target {
    clip(input.uv.x - 0.5);
    float gx = abs(ddx(input.uv.x * 16.0));
    float gy = abs(ddy(input.uv.y * 8.0));
    return float4(gx, 0.0, gy, 1.0);
}
)";
        // Test 7: 2-pass technique11 horizontal + vertical ping-pong blur
        const std::string sh_blur_2pass = R"(
Texture2D textureFore : register(t0);
SamplerState sLin : register(s0) {
    Filter = MIN_MAG_MIP_POINT;
    AddressU = CLAMP;
    AddressV = CLAMP;
};
struct PS_IN { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
float4 ps_horiz(PS_IN input) : SV_Target {
    float dx = 2.0 / 32.0;
    float4 c0 = textureFore.Sample(sLin, input.uv + float2(-dx, 0.0));
    float4 c1 = textureFore.Sample(sLin, input.uv);
    float4 c2 = textureFore.Sample(sLin, input.uv + float2(dx, 0.0));
    return float4((c0.rgb + c1.rgb + c2.rgb) / 3.0, 1.0);
}
float4 ps_vert(PS_IN input) : SV_Target {
    float dy = 2.0 / 32.0;
    float4 c0 = textureFore.Sample(sLin, input.uv + float2(0.0, -dy));
    float4 c1 = textureFore.Sample(sLin, input.uv);
    float4 c2 = textureFore.Sample(sLin, input.uv + float2(0.0, dy));
    return float4((c0.rgb + c1.rgb + c2.rgb) / 3.0, 1.0);
}
technique11 Blur2D {
    pass P0 {
        SetPixelShader(CompileShader(ps_5_0, ps_horiz()));
    }
    pass P1 {
        SetPixelShader(CompileShader(ps_5_0, ps_vert()));
    }
}
)";
        // Test 8: uses_back == false vs uses_back == true
        const std::string sh_no_back = R"(
Texture2D textureFore : register(t0);
SamplerState s0 : register(s0);
struct PS_IN { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
float4 ps(PS_IN input) : SV_Target {
    float4 c = textureFore.Sample(s0, input.uv);
    return float4(c.r * 0.5, c.g, c.b, c.a);
}
)";
        const std::string sh_uses_back = R"(
Texture2D textureFore : register(t0);
Texture2D textureBack : register(t1);
SamplerState s0 : register(s0);
struct PS_IN { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
float4 ps(PS_IN input) : SV_Target {
    float4 f = textureFore.Sample(s0, input.uv);
    float4 b = textureBack.Sample(s0, input.uv);
    return float4(lerp(f.rgb, b.rgb, 0.5), 1.0);
}
)";
        // Bonus: aux static texture + dx11/ smart probe + DXBC override probe
        const std::string sh_aux_tex = R"(
Texture2D auxLut : register(t1);
SamplerState s0 : register(s0) {
    Filter = MIN_MAG_MIP_POINT;
    AddressU = CLAMP;
    AddressV = CLAMP;
};
struct PS_IN { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
float4 ps(PS_IN input) : SV_Target {
    return auxLut.Sample(s0, input.uv);
}
)";
        const std::vector<unsigned char> fake_dxbc = {'D', 'X', 'B', 'C', 0, 0, 0, 0, 1, 0, 0, 0};

        std::vector<std::pair<std::string, std::vector<unsigned char>>> dx11_files;
        auto add_text = [&](const std::string &k, const std::string &v) {
            dx11_files.push_back({k, {v.begin(), v.end()}});
        };
        add_text("shader/common.hlsl", inc_common);
        add_text("shader/cbuffer_test.hlsl", sh_cbuffer);
        add_text("shader/point_wrap.hlsl", sh_point_wrap);
        add_text("shader/linear_clamp.hlsl", sh_linear_clamp);
        add_text("shader/load_dims.hlsl", sh_load_dims);
        add_text("shader/sv_pos.hlsl", sh_sv_pos);
        add_text("shader/mul_mat.hlsl", sh_mul_mat);
        add_text("shader/clip_deriv.hlsl", sh_clip_deriv);
        add_text("shader/blur_2pass.hlsl", sh_blur_2pass);
        add_text("shader/no_back.hlsl", sh_no_back);
        add_text("shader/uses_back.hlsl", sh_uses_back);
        add_text("shader/dx11/probed_aux.hlsl", sh_aux_tex);
        dx11_files.push_back({"shader/only_dxbc.cso", fake_dxbc});
        dx11_files.push_back({"lut/cyan.tga", make_solid_tga(2, 2, 0, 220, 180, 255)});

        std::vector<unsigned char> dx11_pack{'p', 'f', '8'};
        auto put_u32 = [&](uint32_t v) {
            for (int i = 0; i < 4; ++i) dx11_pack.push_back(static_cast<unsigned char>((v >> (8 * i)) & 255));
        };
        uint32_t idx_sz = 4;
        for (const auto &f : dx11_files) idx_sz += 16u + static_cast<uint32_t>(f.first.size());
        put_u32(idx_sz);
        put_u32(static_cast<uint32_t>(dx11_files.size()));
        uint32_t data_off = 7u + idx_sz;
        for (const auto &f : dx11_files) {
            put_u32(static_cast<uint32_t>(f.first.size()));
            dx11_pack.insert(dx11_pack.end(), f.first.begin(), f.first.end());
            put_u32(0);
            put_u32(data_off);
            put_u32(static_cast<uint32_t>(f.second.size()));
            data_off += static_cast<uint32_t>(f.second.size());
        }
        for (const auto &f : dx11_files) {
            dx11_pack.insert(dx11_pack.end(), f.second.begin(), f.second.end());
        }
        const auto dx11_pack_path = std::filesystem::temp_directory_path() /
            ("artemis-dx11-tests-" +
             std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".pfs");
        {
            std::ofstream out(dx11_pack_path, std::ios::binary);
            out.write(reinterpret_cast<const char *>(dx11_pack.data()),
                      static_cast<std::streamsize>(dx11_pack.size()));
        }
        artc::PackManager dx11_packs;
        Check(dx11_packs.OpenChain(dx11_pack_path.string(), {0}), "open synthetic DX11 shader pack");

        // 1) DX11 cbuffer dynamic params + Texture2D.Sample + #include
        {
            artc::Compositor d1;
            d1.Init(32, 32);
            d1.SetPackManager(&dx11_packs);
            Check(d1.LoadShader("cb_sample", "shader/cbuffer_test.hlsl"),
                  "DX11 test 1: compile cbuffer + Texture2D.Sample + #include");
            const uint8_t quad2x2[] = {
                200, 100,  50, 255,   50, 200, 100, 255,
                100,  50, 200, 255,  120, 120, 120, 255,
            };
            Check(d1.SetPixels("1", quad2x2, 2, 2), "DX11 test 1: upload 2x2 synthetic texture");
            d1.SetProps("1", {{"w", "32"}, {"h", "32"}, {"shader", "cb_sample"},
                              {"Params.tint", "0.5, 1.0, 0.5, 1.0"}, {"bias", "0.1"}});
            glBindFramebuffer(GL_FRAMEBUFFER, ARTC_DEFAULT_FBO);
            glViewport(0, 0, 32, 32);
            d1.Draw();
            auto tl = At(4, 4);
            auto tr = At(24, 4);
            Check(abs(tl[0] - 126) <= 3 && abs(tl[1] - 126) <= 3 && abs(tl[2] - 51) <= 3 &&
                  abs(tr[0] - 51) <= 3 && abs(tr[1] - 226) <= 3 && abs(tr[2] - 76) <= 3,
                  "DX11 test 1: cbuffer Params.tint + bias + Texture2D.Sample per-pixel match");

            // Dynamic parameter update without reloading shader:
            d1.SetProps("1", {{"Params.tint", "1.0, 0.25, 0.0, 1.0"}, {"bias", "0.0"}});
            d1.Draw();
            tl = At(4, 4);
            Check(abs(tl[0] - 200) <= 3 && abs(tl[1] - 25) <= 3 && tl[2] <= 2,
                  "DX11 test 1: dynamic cbuffer UBO update changes rendered pixels immediately");

            // Layer parameter isolation (no UBO state leakage):
            d1.SetProps("1", {{"visible", "0"}});
            Check(d1.SetPixels("2", quad2x2, 2, 2), "DX11 test 1: second layer");
            d1.SetProps("2", {{"w", "32"}, {"h", "32"}, {"shader", "cb_sample"}});
            d1.Draw();
            tl = At(4, 4);
            Check(tl[0] == 0 && tl[1] == 0 && tl[2] == 0 && glGetError() == GL_NO_ERROR,
                  "DX11 test 1: zero-initialized cbuffer does not leak previous layer state");
            d1.Shutdown();
        }

        // 2) Same texture with POINT+WRAP vs LINEAR+CLAMP SamplerState objects
        if (caps.has_sampler_objects) {
            artc::Compositor d2;
            d2.Init(32, 32);
            d2.SetPackManager(&dx11_packs);
            Check(d2.LoadShader("pw", "shader/point_wrap.hlsl") &&
                  d2.LoadShader("lc", "shader/linear_clamp.hlsl"),
                  "DX11 test 2: compile POINT+WRAP and LINEAR+CLAMP shaders");
            const uint8_t rb2x1[] = {255, 0, 0, 255, 0, 0, 255, 255};
            Check(d2.SetPixels("src", rb2x1, 2, 1), "DX11 test 2: upload 2x1 red/blue texture");
            const auto *src_layer = d2.FindLayerById("src");
            Check(src_layer && src_layer->texture != 0, "DX11 test 2: src texture handle");
            const GLuint src_tex = src_layer->texture;
            // Explicitly pin the underlying texture's own params to LINEAR + CLAMP_TO_EDGE.
            glBindTexture(GL_TEXTURE_2D, src_tex);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            d2.SetProps("src", {{"visible", "0"}});

            const uint8_t dummy[4] = {255, 255, 255, 255};
            Check(d2.SetPixels("canvas", dummy, 1, 1), "DX11 test 2: canvas layer");
            glBindFramebuffer(GL_FRAMEBUFFER, ARTC_DEFAULT_FBO);
            glViewport(0, 0, 32, 32);

            // Draw with POINT + WRAP: at x=20 (uv.x=0.64 -> u=1.28 -> wraps to 0.28 -> red),
            // at x=28 (uv.x=0.89 -> u=1.78 -> wraps to 0.78 -> blue).
            d2.SetProps("canvas", {{"w", "32"}, {"h", "32"}, {"shader", "pw"}, {"srcTex", "src"}});
            d2.Draw();
            const auto pw_wrap_red = At(20, 16);
            const auto pw_wrap_blue = At(28, 16);
            const auto pw_mid = At(8, 16);
            Check(pw_wrap_red[0] > 240 && pw_wrap_red[2] < 15 &&
                  pw_wrap_blue[0] < 15 && pw_wrap_blue[2] > 240 &&
                  ((pw_mid[0] > 240 && pw_mid[2] < 15) || (pw_mid[0] < 15 && pw_mid[2] > 240)),
                  "DX11 test 2: POINT+WRAP wraps UV>1 and produces crisp nearest texels");

            // Draw exact same texture with LINEAR + CLAMP: at x=8 (uv.x=0.265 -> u=0.53 -> blended
            // purple between red & blue), at x=20 (u=1.28 -> clamps to 1.0 -> pure blue!).
            d2.SetProps("canvas", {{"shader", "lc"}, {"srcTex", "src"}});
            d2.Draw();
            const auto lc_clamped = At(20, 16);
            const auto lc_mid = At(8, 16);
            Check(lc_clamped[0] < 15 && lc_clamped[2] > 240 &&
                  lc_mid[0] > 80 && lc_mid[0] < 175 && lc_mid[2] > 80 && lc_mid[2] < 175,
                  "DX11 test 2: LINEAR+CLAMP clamps UV>1 and blends linearly at midpoint");
            Check(abs(int(pw_wrap_red[0]) - int(lc_clamped[0])) > 200,
                  "DX11 test 2: same texture renders distinct pixels under POINT+WRAP vs LINEAR+CLAMP");

            // Verify underlying texture object's own GL parameters were NOT mutated!
            GLint min_f = 0, wrap_s = 0;
            glBindTexture(GL_TEXTURE_2D, src_tex);
            glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, &min_f);
            glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, &wrap_s);
            Check(min_f == GL_LINEAR && wrap_s == GL_CLAMP_TO_EDGE && glGetError() == GL_NO_ERROR,
                  "DX11 test 2: SamplerState pool via glBindSampler never mutates texture parameters");
            d2.Shutdown();
        }

        // 3) Texture2D.Load(int3(x,y,0)) + GetDimensions(w,h) exact texel fetch
        if (caps.has_texel_fetch) {
            artc::Compositor d3;
            d3.Init(32, 32);
            d3.SetPackManager(&dx11_packs);
            Check(d3.LoadShader("load_dims", "shader/load_dims.hlsl"),
                  "DX11 test 3: compile Load + GetDimensions shader");
            std::vector<uint8_t> grid4x4(4 * 4 * 4);
            for (int ty = 0; ty < 4; ++ty) {
                for (int tx = 0; tx < 4; ++tx) {
                    const size_t idx = static_cast<size_t>((ty * 4 + tx) * 4);
                    grid4x4[idx + 0] = static_cast<uint8_t>(tx * 60 + 20);
                    grid4x4[idx + 1] = static_cast<uint8_t>(ty * 60 + 20);
                    grid4x4[idx + 2] = static_cast<uint8_t>((tx + ty) * 30 + 10);
                    grid4x4[idx + 3] = 255;
                }
            }
            Check(d3.SetPixels("grid", grid4x4.data(), 4, 4), "DX11 test 3: upload 4x4 texel grid");
            d3.SetProps("grid", {{"visible", "0"}});
            const uint8_t dummy[4] = {255, 255, 255, 255};
            Check(d3.SetPixels("canvas", dummy, 1, 1), "DX11 test 3: canvas");
            d3.SetProps("canvas", {{"w", "32"}, {"h", "32"}, {"shader", "load_dims"}, {"srcTex", "grid"}});
            glBindFramebuffer(GL_FRAMEBUFFER, ARTC_DEFAULT_FBO);
            glViewport(0, 0, 32, 32);
            d3.Draw();
            const auto p00 = At(4, 4);
            const auto p30 = At(28, 4);
            const auto p03 = At(4, 28);
            const auto p33 = At(28, 28);
            Check(abs(p00[0] - 20) <= 1 && abs(p00[1] - 20) <= 1 && abs(p00[2] - 10) <= 1 &&
                  abs(p30[0] - 200) <= 1 && abs(p30[1] - 20) <= 1 && abs(p30[2] - 100) <= 1 &&
                  abs(p03[0] - 20) <= 1 && abs(p03[1] - 200) <= 1 && abs(p03[2] - 100) <= 1 &&
                  abs(p33[0] - 200) <= 1 && abs(p33[1] - 200) <= 1 && abs(p33[2] - 190) <= 1 &&
                  glGetError() == GL_NO_ERROR,
                  "DX11 test 3: Texture2D.Load + GetDimensions fetches exact 4x4 texels");
            d3.Shutdown();
        }

        // 4) SV_Position top-left checkerboard alignment at 1.0x and 1.8x supersampling
        {
            auto verify_sv_pos = [&](float scale, bool with_coverage) {
                artc::Compositor d4;
                d4.SetDisplayScale(scale);
                d4.Init(32, 32);
                d4.SetPackManager(&dx11_packs);
                Check(d4.LoadShader("sv_pos", "shader/sv_pos.hlsl"),
                      "DX11 test 4: compile SV_Position checkerboard shader");
                const uint8_t dummy[4] = {255, 255, 255, 255};
                Check(d4.SetPixels("1", dummy, 1, 1), "DX11 test 4: quad layer");
                std::map<std::string, std::string> props = {
                    {"w", "32"}, {"h", "32"}, {"shader", "sv_pos"}};
                if (with_coverage) {
                    props["intermediate_render"] = "1";
                    props["clip"] = "0,0,32,32";
                }
                d4.SetProps("1", props);
                glBindFramebuffer(GL_FRAMEBUFFER, ARTC_DEFAULT_FBO);
                glViewport(0, 0, 32, 32);
                d4.Draw();

                artc::SnapshotImage snap;
                Check(d4.Snapshot(snap), "DX11 test 4: snapshot rendered scene");
                if (scale > 1.5f) {
                    Check(snap.width >= 56 && snap.height >= 56,
                          "DX11 test 4: 1.8x supersampling allocates supersampled scene FBO");
                }
                auto check_logical = [&](int lx, int ly, int er, int eg, int eb, const char *label) {
                    const auto px = At(lx, ly);
                    Check(abs(int(px[0]) - er) <= 8 && abs(int(px[1]) - eg) <= 8 &&
                          abs(int(px[2]) - eb) <= 8, label);
                    const int sx = std::clamp(int((lx + 0.5f) * snap.width / 32.0f), 0, snap.width - 1);
                    const int sy = std::clamp(int((ly + 0.5f) * snap.height / 32.0f), 0, snap.height - 1);
                    const size_t off = static_cast<size_t>((sy * snap.width + sx) * 4);
                    Check(abs(int(snap.rgba[off + 0]) - er) <= 8 &&
                          abs(int(snap.rgba[off + 1]) - eg) <= 8 &&
                          abs(int(snap.rgba[off + 2]) - eb) <= 8, label);
                };
                check_logical(2, 2, 255, 255, 255, "DX11 test 4: SV_Position cell (0,0) top-left");
                check_logical(6, 2, 0, 255, 255, "DX11 test 4: SV_Position cell (1,0) top-left");
                check_logical(2, 6, 0, 255, 255, "DX11 test 4: SV_Position cell (0,1) top-left");
                check_logical(6, 6, 255, 255, 255, "DX11 test 4: SV_Position cell (1,1) top-left");
                check_logical(26, 2, 255, 255, 0, "DX11 test 4: SV_Position top-right quadrant");
                check_logical(2, 26, 255, 0, 255, "DX11 test 4: SV_Position bottom-left quadrant");
                check_logical(26, 26, 255, 0, 0, "DX11 test 4: SV_Position bottom-right quadrant");
                Check(glGetError() == GL_NO_ERROR, "DX11 test 4: GL_NO_ERROR");
                d4.Shutdown();
            };
            verify_sv_pos(1.0f, false);
            verify_sv_pos(1.8f, false);
            verify_sv_pos(1.8f, true); // also verifies top_down FBO path at 1.8x
        }

        // 5) mul(v, M) and mul(M, v) asymmetric 4x4 color transform matrix check
        {
            artc::Compositor d5;
            d5.Init(32, 32);
            d5.SetPackManager(&dx11_packs);
            Check(d5.LoadShader("mul_mat", "shader/mul_mat.hlsl"),
                  "DX11 test 5: compile mul(v,M)/mul(M,v) shader");
            const uint8_t src_col[4] = {200, 100, 40, 255};
            Check(d5.SetPixels("1", src_col, 1, 1), "DX11 test 5: upload color layer");
            // Row-major M:
            //   row 0 = (0, 1, 0, 0)
            //   row 1 = (0, 0, 1, 0)
            //   row 2 = (0.5, 0, 0, 0)
            //   row 3 = (0.1, 0.2, 0, 1)
            // mul(v, M) -> (0.5*B+0.1, R+0.2, G) = (46, 251, 100)
            // mul(M, v) -> (G, B, 0.5*R)         = (100, 40, 100)
            d5.SetProps("1", {{"w", "32"}, {"h", "32"}, {"shader", "mul_mat"},
                              {"MatParams.colorMat",
                               "0,1,0,0, 0,0,1,0, 0.5,0,0,0, 0.1,0.2,0,1"}});
            glBindFramebuffer(GL_FRAMEBUFFER, ARTC_DEFAULT_FBO);
            glViewport(0, 0, 32, 32);
            d5.Draw();
            const auto left_vm = At(8, 16);
            const auto right_mv = At(24, 16);
            Check(abs(int(left_vm[0]) - 46) <= 3 && abs(int(left_vm[1]) - 251) <= 3 &&
                  abs(int(left_vm[2]) - 100) <= 3,
                  "DX11 test 5: mul(v, M) matches row-vector matrix product");
            Check(abs(int(right_mv[0]) - 100) <= 3 && abs(int(right_mv[1]) - 40) <= 3 &&
                  abs(int(right_mv[2]) - 100) <= 3 && glGetError() == GL_NO_ERROR,
                  "DX11 test 5: mul(M, v) matches column-vector matrix product");
            d5.Shutdown();
        }

        // 6) clip() pixel discard and ddx/ddy gradient output check
        {
            artc::Compositor d6;
            d6.Init(32, 32);
            d6.SetPackManager(&dx11_packs);
            Check(d6.LoadShader("clip_deriv", "shader/clip_deriv.hlsl"),
                  "DX11 test 6: compile clip + ddx/ddy shader");
            Check(d6.SetPixels("1", green, 1, 1), "DX11 test 6: green background");
            d6.SetProps("1", {{"w", "32"}, {"h", "32"}});
            const uint8_t white_px[4] = {255, 255, 255, 255};
            Check(d6.SetPixels("2", white_px, 1, 1), "DX11 test 6: foreground");
            d6.SetProps("2", {{"w", "32"}, {"h", "32"}, {"shader", "clip_deriv"}});
            glBindFramebuffer(GL_FRAMEBUFFER, ARTC_DEFAULT_FBO);
            glViewport(0, 0, 32, 32);
            d6.Draw();
            const auto clipped = At(8, 16);
            const auto grad = At(24, 16);
            Check(clipped[0] < 5 && clipped[1] > 250 && clipped[2] < 5,
                  "DX11 test 6: clip() discards left half revealing green background");
            Check(abs(int(grad[0]) - 128) <= 4 && grad[1] < 5 &&
                  abs(int(grad[2]) - 64) <= 4 && glGetError() == GL_NO_ERROR,
                  "DX11 test 6: ddx/ddy screen-space derivatives render expected gradient");
            d6.Shutdown();
        }

        // 7) 2-pass technique11 horizontal + vertical ping-pong blur check
        {
            artc::Compositor d7;
            d7.Init(32, 32);
            d7.SetPackManager(&dx11_packs);
            Check(d7.LoadShader("blur2", "shader/blur_2pass.hlsl"),
                  "DX11 test 7: compile 2-pass technique11 blur shader");
            std::vector<uint8_t> dot_img(32 * 32 * 4, 0);
            for (int yy = 0; yy < 32; ++yy) {
                for (int xx = 0; xx < 32; ++xx) {
                    const size_t off = static_cast<size_t>((yy * 32 + xx) * 4);
                    // 6x6 white square [13..18]x[13..18] so +/-2px taps at (16,16) hit 3/3,
                    // (11,16) & (16,11) hit 1/3 (~85), and diagonal (11,11) hits 1/9 (~28).
                    const bool in_sq = (xx >= 13 && xx < 19 && yy >= 13 && yy < 19);
                    dot_img[off + 0] = in_sq ? 255 : 0;
                    dot_img[off + 1] = in_sq ? 255 : 0;
                    dot_img[off + 2] = in_sq ? 255 : 0;
                    dot_img[off + 3] = 255;
                }
            }
            Check(d7.SetPixels("1", dot_img.data(), 32, 32), "DX11 test 7: upload 32x32 center square");
            d7.SetProps("1", {{"w", "32"}, {"h", "32"}, {"shader", "blur2"}});
            glBindFramebuffer(GL_FRAMEBUFFER, ARTC_DEFAULT_FBO);
            glViewport(0, 0, 32, 32);
            d7.Draw();
            const auto center = At(16, 16);
            const auto horiz = At(11, 16);
            const auto vert = At(16, 11);
            const auto diag = At(11, 11);
            const auto far_bg = At(2, 2);
            Check(center[0] > 230 &&
                  horiz[0] >= 65 && horiz[0] <= 110 &&
                  vert[0] >= 65 && vert[0] <= 110 &&
                  diag[0] >= 18 && diag[0] <= 42 &&
                  far_bg[0] <= 3 && glGetError() == GL_NO_ERROR,
                  "DX11 test 7: 2-pass technique11 ping-pong blurs both horizontally and vertically (including diagonal)");
            d7.Shutdown();
        }

        // 8) Explicit regression assertion: uses_back == false effects skip back FBO allocation & copy
        {
            artc::Compositor d8;
            d8.Init(32, 32);
            d8.SetPackManager(&dx11_packs);
            Check(d8.LoadShader("no_back", "shader/no_back.hlsl") &&
                  d8.LoadShader("uses_back", "shader/uses_back.hlsl"),
                  "DX11 test 8: load uses_back=false and uses_back=true shaders");
            Check(d8.SetPixels("1", blue, 1, 1) && d8.SetPixels("2", red, 1, 1),
                  "DX11 test 8: background + foreground layers");
            d8.SetProps("1", {{"w", "32"}, {"h", "32"}});
            d8.SetProps("2", {{"w", "32"}, {"h", "32"}});
            glBindFramebuffer(GL_FRAMEBUFFER, ARTC_DEFAULT_FBO);
            glViewport(0, 0, 32, 32);

            d8.ResetShaderStats();
            // Built-in filters: negative, grayscale, colormultiply -> ZERO back allocation/copy.
            d8.SetProps("2", {{"negative", "1"}});
            d8.Draw();
            d8.SetProps("2", {{"negative", "0"}, {"grayscale", "1"}});
            d8.Draw();
            d8.SetProps("2", {{"grayscale", "0"}, {"colormultiply", "0x808080"}});
            d8.Draw();
            Check(d8.Shaders().Stats().begin_calls == 3 &&
                  d8.Shaders().Stats().back_allocations == 0 &&
                  d8.Shaders().Stats().back_captures == 0 &&
                  !d8.Shaders().HasBackSurfaceAllocated(0),
                  "DX11 test 8: built-in negative/grayscale/colormultiply never allocate or copy back FBO");

            // Custom DX11 shader with uses_back == false -> still ZERO back allocation/copy.
            d8.SetProps("2", {{"colormultiply", "0xffffff"}, {"shader", "no_back"}});
            const auto *l2 = d8.FindLayerById("2");
            Check(l2 && !d8.Shaders().EffectUsesBack(l2->effect),
                  "DX11 test 8: no_back shader reports uses_back == false");
            d8.Draw();
            const auto p_noback = Pixel();
            Check(abs(int(p_noback[0]) - 128) <= 3 && p_noback[1] == 0 && p_noback[2] == 0 &&
                  d8.Shaders().Stats().begin_calls == 4 &&
                  d8.Shaders().Stats().back_allocations == 0 &&
                  d8.Shaders().Stats().back_captures == 0 &&
                  !d8.Shaders().HasBackSurfaceAllocated(0),
                  "DX11 test 8: custom uses_back==false shader renders without allocating/copying back FBO");

            // Custom DX11 shader with uses_back == true -> lazily allocates & captures real blue back!
            d8.SetProps("2", {{"shader", "uses_back"}});
            l2 = d8.FindLayerById("2");
            Check(l2 && d8.Shaders().EffectUsesBack(l2->effect),
                  "DX11 test 8: uses_back shader reports uses_back == true");
            d8.Draw();
            const auto p_back = Pixel();
            Check(abs(int(p_back[0]) - 128) <= 3 && p_back[1] == 0 && abs(int(p_back[2]) - 128) <= 3 &&
                  d8.Shaders().HasBackSurfaceAllocated(0) &&
                  d8.Shaders().Stats().back_allocations == 1 &&
                  d8.Shaders().Stats().back_captures == 1 &&
                  glGetError() == GL_NO_ERROR,
                  "DX11 test 8: uses_back==true shader lazily allocates back FBO once and blends real background");

            // Bonus: LoadShader smart dx11/ probing + lazy auxiliary static texture + DXBC override dir.
            Check(d8.LoadShader("probed_aux", "shader/probed_aux.glsl"),
                  "DX11 bonus: LoadShader probes shader/dx11/probed_aux.hlsl from shader/probed_aux.glsl");
            d8.SetProps("2", {{"shader", "probed_aux"}, {"auxLut", "lut/cyan.tga"}});
            d8.Draw();
            const auto p_aux = Pixel();
            Check(p_aux[0] < 5 && abs(int(p_aux[1]) - 220) <= 3 && abs(int(p_aux[2]) - 180) <= 3,
                  "DX11 bonus: custom Texture2D lazy-loads static auxiliary texture from PackManager");

            // DXBC without override fails cleanly (no crash), then succeeds via SetShaderOverrideDir.
            Check(!d8.LoadShader("dxbc_only", "shader/only_dxbc.cso"),
                  "DX11 bonus: precompiled DXBC without override returns false with diagnostic");
            const auto ov_dir = std::filesystem::temp_directory_path() /
                ("artemis-shader-ov-" +
                 std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
            std::filesystem::create_directories(ov_dir / "shader");
            {
                std::ofstream ov(ov_dir / "shader" / "only_dxbc.glsl");
                ov << "precision mediump float; void main(){ gl_FragColor = vec4(0.0, 1.0, 0.5, 1.0); }\n";
            }
            d8.SetShaderOverrideDir(ov_dir.string());
            Check(d8.LoadShader("dxbc_only", "shader/only_dxbc.cso"),
                  "DX11 bonus: SetShaderOverrideDir resolves offline-transpiled GLSL for DXBC entry");
            d8.SetProps("2", {{"shader", "dxbc_only"}});
            d8.Draw();
            const auto p_ov = Pixel();
            Check(p_ov[0] < 5 && p_ov[1] > 250 && abs(int(p_ov[2]) - 128) <= 3 &&
                  glGetError() == GL_NO_ERROR,
                  "DX11 bonus: override GLSL renders cleanly for DXBC shader");
            std::error_code rm_ec;
            std::filesystem::remove_all(ov_dir, rm_ec);

            // Bonus: custom VS (vs_5_0 UV flip) + 2-target MRT (SV_Target0/SV_Target1) pass.
            if (caps.has_mrt && caps.max_color_attachments >= 2) {
                artc::LayerShaders mrt_shaders;
                const std::string custom_vs_mrt = R"(
Texture2D textureFore : register(t0);
SamplerState s0 : register(s0) {
    Filter = MIN_MAG_MIP_POINT;
    AddressU = CLAMP;
    AddressV = CLAMP;
};
struct VS_IN { float2 pos : POSITION; float2 uv : TEXCOORD0; };
struct VS_OUT { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
struct PS_OUT { float4 c0 : SV_Target0; float4 c1 : SV_Target1; };
VS_OUT vs_flip(VS_IN input) {
    VS_OUT o;
    o.pos = float4(input.pos, 0.0, 1.0);
    o.uv = float2(1.0 - input.uv.x, input.uv.y);
    return o;
}
PS_OUT ps_mrt(VS_OUT input) {
    PS_OUT o;
    o.c0 = textureFore.Sample(s0, input.uv);
    o.c1 = float4(0.0, 1.0, 0.0, 1.0);
    return o;
}
float4 ps_copy(VS_OUT input) : SV_Target {
    return textureFore.Sample(s0, input.uv);
}
technique11 CustomVsMrt {
    pass P0 {
        SetVertexShader(CompileShader(vs_5_0, vs_flip()));
        SetPixelShader(CompileShader(ps_5_0, ps_mrt()));
    }
    pass P1 {
        SetPixelShader(CompileShader(ps_5_0, ps_copy()));
    }
}
)";
                Check(mrt_shaders.Load("vs_mrt", custom_vs_mrt),
                      "DX11 bonus: compile custom VS + 2-target MRT technique11");
                artc::LayerEffect eff;
                eff.Set({{"shader", "vs_mrt"}});
                glBindFramebuffer(GL_FRAMEBUFFER, ARTC_DEFAULT_FBO);
                glViewport(0, 0, 32, 32);
                glClearColor(0, 0, 0, 1);
                glClear(GL_COLOR_BUFFER_BIT);
                const uint32_t mid_fbo = mrt_shaders.Begin(0, 32, 32, ARTC_DEFAULT_FBO, false, eff);
                Check(mid_fbo != 0, "DX11 bonus: begin custom VS + MRT group");
                // Draw red on left half, blue on right half of the group input FBO.
                glEnable(GL_SCISSOR_TEST);
                glScissor(0, 0, 16, 32);
                glClearColor(1, 0, 0, 1);
                glClear(GL_COLOR_BUFFER_BIT);
                glScissor(16, 0, 16, 32);
                glClearColor(0, 0, 1, 1);
                glClear(GL_COLOR_BUFFER_BIT);
                glDisable(GL_SCISSOR_TEST);
                Check(mrt_shaders.End(0, eff, ARTC_DEFAULT_FBO, false, 1.0f, {}, {}, 32, 32, 32, 32),
                      "DX11 bonus: end custom VS + MRT group");
                // Custom VS flipped UV.x, so left half must now be BLUE and right half RED!
                const auto p_left = At(8, 16);
                const auto p_right = At(24, 16);
                Check(p_left[0] < 5 && p_left[2] > 250 &&
                      p_right[0] > 250 && p_right[2] < 5 && glGetError() == GL_NO_ERROR,
                      "DX11 bonus: custom VS flipped UV and 2-target MRT drew cleanly");
                mrt_shaders.ReleaseGl();
            }
            d8.Shutdown();
        }

        std::error_code rm_pack_ec;
        std::filesystem::remove(dx11_pack_path, rm_pack_ec);
    }

    c.Shutdown();
    Check(glGetError()==GL_NO_ERROR, "resource cleanup");
#if defined(ARTC_TEST_CGL)
    CGLSetCurrentContext(nullptr);
#else
    eglMakeCurrent(d,EGL_NO_SURFACE,EGL_NO_SURFACE,EGL_NO_CONTEXT);
    eglDestroyContext(d,ctx); eglDestroySurface(d,surface); eglTerminate(d);
#endif
    std::cout << "retained framebuffer regression passed\n";
}
