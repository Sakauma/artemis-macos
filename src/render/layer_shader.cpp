#include "render/layer_shader.h"
#include "log/logger.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <limits>
#if defined(ARTC_HAS_GLES)
#include "render/gles2_headers.h"
#include "render/shader_compat.h"
#include "render/hlsl_glsl.h"
#endif
namespace artc {
void LayerEffect::Set(const std::map<std::string,std::string>& attrs) {
    for(const auto& v:attrs) {
        parameters[v.first]=v.second;
        if(v.first=="shader")shader=v.second;
        else if(v.first=="negative")negative=v.second!="0";
        else if(v.first=="grayscale")grayscale=std::clamp(std::strtof(v.second.c_str(),nullptr),0.0f,1.0f);
        else if(v.first=="colormultiply")multiply=std::strtoul(v.second.c_str(),nullptr,0)&0xffffff;
        else if(v.first=="layermode")blend=v.second.empty()?"normal":v.second;
        else if(v.first=="intermediate_render")intermediate=std::atoi(v.second.c_str());
        else if(v.first=="intermediate_render_mask")mask=v.second;
    }
}
#if defined(ARTC_HAS_GLES)
namespace {
const char* vertex=R"(
attribute vec2 a_pos;
attribute vec2 a_uv;
uniform float artc_top_down;
varying vec2 resultCoord0;
varying vec2 resultCoord1;
void main() {
    gl_Position=vec4(a_pos.x,mix(-a_pos.y,a_pos.y,artc_top_down),0.0,1.0);
    resultCoord0=a_uv;resultCoord1=a_uv;
})";
const char* copy_fs=R"(
precision highp float;
varying vec2 resultCoord1;
uniform sampler2D textureFore;
uniform float flip;
void main() {
    vec2 uv=resultCoord1;uv.y=mix(uv.y,1.0-uv.y,flip);
    vec4 c=texture2D(textureFore,uv);
    gl_FragColor=vec4(c.a>0.0?c.rgb/c.a:vec3(0.0),c.a);
})";
const char* builtin_fs=R"(
precision highp float;
varying vec2 resultCoord1;
uniform sampler2D textureFore;
uniform vec3 colorMultiply;
uniform float negative;
uniform float grayscale;
void main() {
    vec4 c=texture2D(textureFore,resultCoord1);
    c.rgb=mix(c.rgb,vec3(1.0)-c.rgb,negative);
    c.rgb=mix(c.rgb,vec3(dot(c.rgb,vec3(0.298912,0.586611,0.114478))),grayscale);
    gl_FragColor=vec4(c.rgb*colorMultiply,c.a);
})";
const char* coverage_fragment=R"(
precision highp float;
varying vec2 resultCoord1;
uniform sampler2D artc_fore;
uniform sampler2D artc_mask;
uniform vec2 artc_stage;
uniform mat3 artc_inverse;
uniform vec4 artc_rect;
uniform vec2 artc_mask_size;
uniform float artc_clip;
uniform float artc_use_mask;
uniform float artc_mask_alpha;
void main() {
    vec2 local=(artc_inverse*vec3(resultCoord1*artc_stage,1.0)).xy;
    float alpha=1.0;
    if(artc_clip>0.5 && (local.x<artc_rect.x || local.y<artc_rect.y ||
       local.x>=artc_rect.x+artc_rect.z || local.y>=artc_rect.y+artc_rect.w))alpha=0.0;
    if(artc_use_mask>0.5) {
        vec2 uv=local/artc_mask_size;
        if(uv.x<0.0 || uv.y<0.0 || uv.x>=1.0 || uv.y>=1.0)alpha=0.0;
        else {vec4 m=texture2D(artc_mask,uv);alpha*=artc_mask_alpha>0.5?m.a:m.r*m.a;}
    }
    gl_FragColor=texture2D(artc_fore,resultCoord1)*alpha;
})";
bool EffectTraceEnabled() {
    static const bool enabled = std::getenv("ARTC_EFFECT_TRACE") != nullptr;
    return enabled;
}
void ParseNumbers(const std::string& s, std::vector<float>& out) {
    out.clear();
    const char* p = s.c_str();
    auto is_sep = [](unsigned char c) { return c == ',' || std::isspace(c); };
    while (*p && is_sep(static_cast<unsigned char>(*p))) ++p;
    while (*p) {
        char* end = nullptr;
        const float f = std::strtof(p, &end);
        if (end == p || !std::isfinite(f) || out.size() >= 256) { out.clear(); return; }
        if (*end && !is_sep(static_cast<unsigned char>(*end))) { out.clear(); return; }
        out.push_back(f);
        p = end;
        while (*p && is_sep(static_cast<unsigned char>(*p))) ++p;
    }
}
void SetUniform1f(int loc, float value) { if (loc >= 0) glUniform1f(loc, value); }
void SetUniform1i(int loc, int value) { if (loc >= 0) glUniform1i(loc, value); }
}
bool LayerShaders::CompileProgram(Program& out,const std::string& source,bool wrap,bool is_builtin) {
    // Artemis PC effects are an HLSL subset; adapt them to GLSL first.
    std::string fragment=LooksLikeHlsl(source)?TranslateHlslToGlsl(source):source;
    if(wrap) {
        // Keep an optional #version as the first directive. Game shaders produce
        // straight RGBA; the wrapper applies group opacity exactly once and
        // premultiplies for normal/add/screen composition.
        size_t prefix=0;
        if(fragment.rfind("#version",0)==0){prefix=fragment.find('\n');if(prefix==std::string::npos)return false;++prefix;}
        fragment.insert(prefix,"#define main artc_game_main\n");
        fragment+="\n#undef main\nuniform lowp float artc_opacity;\nvoid main(){artc_game_main();if(!(gl_FragColor.a>0.0)){gl_FragColor=vec4(0.0);}else{gl_FragColor=vec4(gl_FragColor.r>=0.0?min(gl_FragColor.r,1.0):0.0,gl_FragColor.g>=0.0?min(gl_FragColor.g,1.0):0.0,gl_FragColor.b>=0.0?min(gl_FragColor.b,1.0):0.0,min(gl_FragColor.a,1.0));gl_FragColor.a*=artc_opacity;gl_FragColor.rgb*=gl_FragColor.a;}}\n";
    }
    auto shader=[](GLenum type,const std::string& code)->GLuint {
        const std::string adapted=ShaderSourceForBackend(code);
        GLuint id=glCreateShader(type);const char* s=adapted.c_str();glShaderSource(id,1,&s,nullptr);glCompileShader(id);
        GLint ok=0;glGetShaderiv(id,GL_COMPILE_STATUS,&ok);
        if(!ok){char log[2048]={};glGetShaderInfoLog(id,sizeof(log),nullptr,log);
            Log(kLogError,std::string("layer shader compile: ")+log);glDeleteShader(id);return 0;}
        return id;
    };
    const GLuint vs=shader(GL_VERTEX_SHADER,vertex),fs=shader(GL_FRAGMENT_SHADER,fragment);
    if(!vs||!fs){if(vs)glDeleteShader(vs);if(fs)glDeleteShader(fs);return false;}
    GLuint p=glCreateProgram();glAttachShader(p,vs);glAttachShader(p,fs);
    glBindAttribLocation(p,0,"a_pos");glBindAttribLocation(p,1,"a_uv");glLinkProgram(p);
    glDeleteShader(vs);glDeleteShader(fs);GLint ok=0;glGetProgramiv(p,GL_LINK_STATUS,&ok);
    if(!ok){char log[2048]={};glGetProgramInfoLog(p,sizeof(log),nullptr,log);
        Log(kLogError,std::string("layer shader link: ")+log);glDeleteProgram(p);return false;}
    out.gl=p;
    out.u_top_down=glGetUniformLocation(p,"artc_top_down");
    out.u_alpha=glGetUniformLocation(p,"alpha");
    out.u_opacity=glGetUniformLocation(p,"artc_opacity");
    out.u_color_multiply=glGetUniformLocation(p,"colorMultiply");
    out.u_negative=glGetUniformLocation(p,"negative");
    out.u_grayscale=glGetUniformLocation(p,"grayscale");
    out.u_flip=glGetUniformLocation(p,"flip");
    out.u_texture_fore=glGetUniformLocation(p,"textureFore");
    out.u_artc_fore=glGetUniformLocation(p,"artc_fore");
    out.u_artc_mask=glGetUniformLocation(p,"artc_mask");
    out.u_artc_stage=glGetUniformLocation(p,"artc_stage");
    out.u_artc_inverse=glGetUniformLocation(p,"artc_inverse");
    out.u_artc_rect=glGetUniformLocation(p,"artc_rect");
    out.u_artc_mask_size=glGetUniformLocation(p,"artc_mask_size");
    out.u_artc_clip=glGetUniformLocation(p,"artc_clip");
    out.u_artc_use_mask=glGetUniformLocation(p,"artc_use_mask");
    out.u_artc_mask_alpha=glGetUniformLocation(p,"artc_mask_alpha");
    out.uniforms.clear();
    if(wrap) {
        GLint count=0;glGetProgramiv(p,GL_ACTIVE_UNIFORMS,&count);
        out.uniforms.reserve(size_t(std::max(0,count)));
        for(int i=0;i<count;++i) {
            char name[256]={};GLint length=0;GLenum type=0;
            glGetActiveUniform(p,i,sizeof(name),nullptr,&length,&type,name);
            std::string key=name;
            auto bracket=key.find('[');
            if(bracket!=std::string::npos)key.resize(bracket);
            GLint location=glGetUniformLocation(p,name);
            if(location<0)continue;
            // Native standard uniforms are bound via cached locations below.
            if(type!=GL_SAMPLER_2D && (key=="artc_top_down" || key=="artc_opacity" ||
               key=="alpha" || key=="colorMultiply" ||
               (is_builtin && (key=="negative" || key=="grayscale"))))continue;
            UniformInfo info;
            info.key=std::move(key);
            info.location=location;
            info.length=length;
            info.type=type;
            info.is_sampler=(type==GL_SAMPLER_2D);
            info.is_fore=(info.key=="textureFore");
            info.is_back=(info.key=="textureBack");
            if(info.is_sampler && length>1 && !info.is_fore && !info.is_back) {
                info.array_keys.reserve(size_t(length));
                for(int n=0;n<length;++n)info.array_keys.push_back(info.key+"["+std::to_string(n)+"]");
            }
            if(type==GL_FLOAT_VEC2 || type==GL_INT_VEC2 || type==GL_BOOL_VEC2)info.width=2;
            else if(type==GL_FLOAT_VEC3 || type==GL_INT_VEC3 || type==GL_BOOL_VEC3)info.width=3;
            else if(type==GL_FLOAT_VEC4 || type==GL_INT_VEC4 || type==GL_BOOL_VEC4)info.width=4;
            else if(type==GL_FLOAT_MAT2)info.width=4;
            else if(type==GL_FLOAT_MAT3)info.width=9;
            else if(type==GL_FLOAT_MAT4)info.width=16;
            info.is_bool=(type==GL_BOOL || type==GL_BOOL_VEC2 || type==GL_BOOL_VEC3 || type==GL_BOOL_VEC4);
            info.is_int=(info.is_bool || type==GL_INT || type==GL_INT_VEC2 || type==GL_INT_VEC3 || type==GL_INT_VEC4);
            out.uniforms.push_back(std::move(info));
        }
    }
    return true;
}
bool LayerShaders::Load(const std::string& id,const std::string& source) {
    if(id.empty() || source.empty() || source.size()>1024*1024)return false;
    Program next;next.source=source;
    if(!CompileProgram(next,source,true))return false;
    auto& old=programs_[id];if(old.gl)glDeleteProgram(old.gl);old=std::move(next);return true;
}
void LayerShaders::ReleaseGl() {
    for(auto& p:programs_) {
        if(p.second.gl)glDeleteProgram(p.second.gl);
        p.second.gl=0;
        p.second.uniforms.clear();
    }
    for(auto& g:groups_)for(auto* s:{&g.raw,&g.fore,&g.back,&g.capture}) {
        if(s->fbo)glDeleteFramebuffers(1,&s->fbo);if(s->texture)glDeleteTextures(1,&s->texture);
    }
    groups_.clear();
    if(copy_.gl)glDeleteProgram(copy_.gl);
    if(builtin_.gl)glDeleteProgram(builtin_.gl);
    if(coverage_.gl)glDeleteProgram(coverage_.gl);
    if(white_)glDeleteTextures(1,&white_);
    copy_={};builtin_={};coverage_={};white_=0;max_texture_units_=0;
}
bool LayerShaders::Allocate(Group& g,int w,int h) {
    if(g.width==w && g.height==h && g.raw.fbo)return true;
    if(w<=0||h<=0||uint64_t(w)*h>16*1024*1024)return false;
    for(auto* s:{&g.raw,&g.fore,&g.back,&g.capture}) {
        if(!s->texture)glGenTextures(1,&s->texture);if(!s->fbo)glGenFramebuffers(1,&s->fbo);
        glBindTexture(GL_TEXTURE_2D,s->texture);
        glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA,w,h,0,GL_RGBA,GL_UNSIGNED_BYTE,nullptr);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_LINEAR);glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_S,GL_CLAMP_TO_EDGE);glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_T,GL_CLAMP_TO_EDGE);
        glBindFramebuffer(GL_FRAMEBUFFER,s->fbo);glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,s->texture,0);
        if(glCheckFramebufferStatus(GL_FRAMEBUFFER)!=GL_FRAMEBUFFER_COMPLETE)return false;
    }
    g.width=w;g.height=h;return true;
}
void LayerShaders::Quad(const Program& p,const Surface& target,int w,int h,bool top_down) {
    glBindFramebuffer(GL_FRAMEBUFFER,target.fbo);glViewport(0,0,w,h);glUseProgram(p.gl);
    SetUniform1f(p.u_top_down,top_down?1.f:0.f);
    // a_pos.y is in top-down clip coordinates, a_uv in native texture coordinates.
    const float v[]={-1,-1,0,0, 1,-1,1,0, -1,1,0,1, 1,1,1,1};
    glDisableVertexAttribArray(2);glVertexAttrib1f(2,1);
    glVertexAttribPointer(0,2,GL_FLOAT,GL_FALSE,16,v);glEnableVertexAttribArray(0);
    glVertexAttribPointer(1,2,GL_FLOAT,GL_FALSE,16,v+2);glEnableVertexAttribArray(1);
    glDrawArrays(GL_TRIANGLE_STRIP,0,4);
    glDisableVertexAttribArray(0);
    glDisableVertexAttribArray(1);
}
uint32_t LayerShaders::Begin(size_t depth,int w,int h,uint32_t parent,bool top_down) {
    if (EffectTraceEnabled()) {
        GLint vp[4] = {0,0,0,0}; glGetIntegerv(GL_VIEWPORT, vp);
        Log(kLogInfo, "effect-trace: begin depth=" + std::to_string(depth) + " size=" +
                          std::to_string(w) + "x" + std::to_string(h) + " parent=" +
                          std::to_string(parent) + " vp=" + std::to_string(vp[2]) + "x" +
                          std::to_string(vp[3]));
    }
    if(depth>=32)return 0;
    if(groups_.size()<=depth)groups_.resize(depth+1);
    auto& g=groups_[depth];
    if(!copy_.gl)CompileProgram(copy_,copy_fs,false);
    if(!builtin_.gl)CompileProgram(builtin_,builtin_fs,true,true);
    if(!copy_.gl||!builtin_.gl||!Allocate(g,w,h)){glBindFramebuffer(GL_FRAMEBUFFER,parent);return 0;}
    glActiveTexture(GL_TEXTURE0);glBindFramebuffer(GL_FRAMEBUFFER,parent);
    glBindTexture(GL_TEXTURE_2D,g.capture.texture);glCopyTexSubImage2D(GL_TEXTURE_2D,0,0,0,0,0,w,h);
    glDisable(GL_BLEND);glUseProgram(copy_.gl);SetUniform1i(copy_.u_texture_fore,0);
    SetUniform1f(copy_.u_flip,top_down?0.f:1.f);Quad(copy_,g.back,w,h,true);
    glBindFramebuffer(GL_FRAMEBUFFER,g.raw.fbo);glClearColor(0,0,0,0);glClear(GL_COLOR_BUFFER_BIT);
    return g.raw.fbo;
}
bool LayerShaders::End(size_t depth,const LayerEffect& effect,uint32_t parent,bool top_down,
                       float opacity,const std::vector<std::pair<std::string,uint32_t>>& textures,const LayerCoverage& coverage,
                       int parent_w, int parent_h, int stage_w, int stage_h) {
    auto& g=groups_.at(depth);
    const int out_w = parent_w > 0 ? parent_w : g.width;
    const int out_h = parent_h > 0 ? parent_h : g.height;
    glDisable(GL_BLEND);glUseProgram(copy_.gl);SetUniform1f(copy_.u_flip,0.f);
    glActiveTexture(GL_TEXTURE0);glBindTexture(GL_TEXTURE_2D,g.raw.texture);
    // Resolve g.raw into g.fore at g's own dimensions (not parent_w/parent_h).
    Quad(copy_,g.fore,g.width,g.height,true);
    Program* prog=&builtin_;
    if(!effect.shader.empty()) {
        auto it=programs_.find(effect.shader);
        if(it!=programs_.end()) {
            if(!it->second.gl)CompileProgram(it->second,it->second.source,true);
            if(it->second.gl)prog=&it->second;
        }
    }
    glUseProgram(prog->gl);
    if(!white_) {
        const uint8_t rgba[4]={255,255,255,255};glGenTextures(1,&white_);glBindTexture(GL_TEXTURE_2D,white_);
        glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA,1,1,0,GL_RGBA,GL_UNSIGNED_BYTE,rgba);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_NEAREST);glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_NEAREST);
    }
    if(max_texture_units_<=0) {
        GLint max_units=0;glGetIntegerv(GL_MAX_TEXTURE_IMAGE_UNITS,&max_units);
        max_texture_units_=max_units;
    }
    int unit=0;
    for(const auto& u:prog->uniforms) {
        if(u.is_sampler) {
            if(u.length>max_texture_units_-unit) {
                glBindFramebuffer(GL_FRAMEBUFFER,parent);glViewport(0,0,out_w,out_h);
                Log(kLogError,"layer shader exceeds texture unit limit");return false;
            }
            int_scratch_.clear();
            for(int n=0;n<u.length;++n) {
                uint32_t texture=white_;
                if(u.is_fore)texture=g.fore.texture;
                else if(u.is_back)texture=g.back.texture;
                else {
                    auto binding=effect.parameters.find(u.length>1?u.array_keys[size_t(n)]:u.key);
                    if(binding==effect.parameters.end() && n==0)binding=effect.parameters.find(u.key);
                    if(binding!=effect.parameters.end()) {
                        // Small table (one entry per textured layer): linear scan
                        // keeps the draw path allocation-free (T2-2).
                        for(const auto& entry:textures)
                            if(entry.first==binding->second) { texture=entry.second; break; }
                    }
                }
                glActiveTexture(GL_TEXTURE0+unit);glBindTexture(GL_TEXTURE_2D,texture);int_scratch_.push_back(unit++);
            }
            glUniform1iv(u.location,u.length,int_scratch_.data());continue;
        }
        float_scratch_.clear();
        if(auto it=effect.parameters.find(u.key);it!=effect.parameters.end())ParseNumbers(it->second,float_scratch_);
        float_scratch_.resize(size_t(u.length)*size_t(u.width),0.f); // no uniform state leaks from another layer
        if(u.is_int) {
            int_scratch_.clear();int_scratch_.reserve(float_scratch_.size());
            for(float x:float_scratch_)
                int_scratch_.push_back(u.is_bool?(x!=0?1:0):GLint(std::clamp(double(x),double(std::numeric_limits<GLint>::min()),double(std::numeric_limits<GLint>::max()))));
            if(u.width==1)glUniform1iv(u.location,u.length,int_scratch_.data());
            else if(u.width==2)glUniform2iv(u.location,u.length,int_scratch_.data());
            else if(u.width==3)glUniform3iv(u.location,u.length,int_scratch_.data());
            else glUniform4iv(u.location,u.length,int_scratch_.data());
        } else {
            switch(u.type) {
            case GL_FLOAT:glUniform1fv(u.location,u.length,float_scratch_.data());break;
            case GL_FLOAT_VEC2:glUniform2fv(u.location,u.length,float_scratch_.data());break;
            case GL_FLOAT_VEC3:glUniform3fv(u.location,u.length,float_scratch_.data());break;
            case GL_FLOAT_VEC4:glUniform4fv(u.location,u.length,float_scratch_.data());break;
            case GL_FLOAT_MAT2:glUniformMatrix2fv(u.location,u.length,GL_FALSE,float_scratch_.data());break;
            case GL_FLOAT_MAT3:glUniformMatrix3fv(u.location,u.length,GL_FALSE,float_scratch_.data());break;
            case GL_FLOAT_MAT4:glUniformMatrix4fv(u.location,u.length,GL_FALSE,float_scratch_.data());break;
            default: break;
            }
        }
    }
    SetUniform1f(prog->u_alpha,1.f);SetUniform1f(prog->u_opacity,std::clamp(opacity,0.f,1.f));
    if(prog->u_color_multiply>=0) {
        glUniform3f(prog->u_color_multiply,((effect.multiply>>16)&255)/255.f,
                    ((effect.multiply>>8)&255)/255.f,(effect.multiply&255)/255.f);
    }
    if(prog==&builtin_){SetUniform1f(prog->u_negative,effect.negative?1.f:0.f);SetUniform1f(prog->u_grayscale,effect.grayscale);}
    if(coverage.Active()) {
        if(!coverage_.gl)CompileProgram(coverage_,coverage_fragment,false);
        if(!coverage_.gl){glBindFramebuffer(GL_FRAMEBUFFER,parent);return false;}
        // The raw input has already been resolved to fore, so its surface can
        // hold the processed premultiplied result without a texture feedback loop.
        glDisable(GL_BLEND);Quad(*prog,g.raw,g.width,g.height,true);
        prog=&coverage_;glUseProgram(prog->gl);
        glActiveTexture(GL_TEXTURE0);glBindTexture(GL_TEXTURE_2D,g.raw.texture);
        SetUniform1i(prog->u_artc_fore,0);
        glActiveTexture(GL_TEXTURE1);glBindTexture(GL_TEXTURE_2D,coverage.mask?coverage.mask:white_);
        SetUniform1i(prog->u_artc_mask,1);
        // Stage-space, not target pixels: the inverse transform maps stage
        // coordinates, so a supersampled target must not scale this uniform.
        if(prog->u_artc_stage>=0) {
            glUniform2f(prog->u_artc_stage,
                        (float)(stage_w > 0 ? stage_w : g.width),
                        (float)(stage_h > 0 ? stage_h : g.height));
        }
        if(prog->u_artc_inverse>=0)glUniformMatrix3fv(prog->u_artc_inverse,1,GL_FALSE,coverage.inverse);
        if(prog->u_artc_rect>=0)glUniform4fv(prog->u_artc_rect,1,coverage.rect);
        if(prog->u_artc_mask_size>=0)glUniform2f(prog->u_artc_mask_size,std::max(1,coverage.mask_width),std::max(1,coverage.mask_height));
        SetUniform1f(prog->u_artc_clip,coverage.clip?1.f:0.f);
        SetUniform1f(prog->u_artc_use_mask,coverage.mask!=0?1.f:0.f);
        SetUniform1f(prog->u_artc_mask_alpha,coverage.mask_alpha?1.f:0.f);
    }
    glEnable(GL_BLEND);
    if(effect.blend=="add")glBlendFuncSeparate(GL_ONE,GL_ONE,GL_ZERO,GL_ONE);
    else if(effect.blend=="screen")glBlendFuncSeparate(GL_ONE,GL_ONE_MINUS_SRC_COLOR,GL_ONE,GL_ONE_MINUS_SRC_ALPHA);
    else if(effect.blend=="multiply")glBlendFuncSeparate(GL_DST_COLOR,GL_ONE_MINUS_SRC_ALPHA,GL_ZERO,GL_ONE);
    else if(effect.blend=="subtract") {
        // E-mote native reverse-subtract: dst - premultiplied src.
        glBlendEquationSeparate(GL_FUNC_REVERSE_SUBTRACT,GL_FUNC_ADD);
        glBlendFuncSeparate(GL_ONE,GL_ONE,GL_ZERO,GL_ONE);
    }
    else glBlendFuncSeparate(GL_ONE,GL_ONE_MINUS_SRC_ALPHA,GL_ONE,GL_ONE_MINUS_SRC_ALPHA);
    // Composite into the parent at the PARENT's size: with a supersampled
    // scene FBO a stage-sized viewport confined the whole frame to a corner.
    Quad(*prog,Surface{0,parent},out_w,out_h,top_down);
    glBlendEquationSeparate(GL_FUNC_ADD,GL_FUNC_ADD);
    return true;
}
#else
bool LayerShaders::Load(const std::string& id,const std::string& source) {
    if(id.empty()||source.empty())return false;
    Program p;p.source=source;programs_[id]=std::move(p);return true;
}
void LayerShaders::ReleaseGl() {}
uint32_t LayerShaders::Begin(size_t,int,int,uint32_t,bool){return 0;}
bool LayerShaders::End(size_t,const LayerEffect&,uint32_t,bool,float,const std::vector<std::pair<std::string,uint32_t>>&,const LayerCoverage&,int,int,int,int){return false;}
#endif
}
