// hlsl_glsl_regressions.cpp — Artemis HLSL-subset -> GLSL translation.

#include "render/hlsl_glsl.h"

#include <iostream>
#include <string>

namespace {

int g_failures = 0;
void Check(bool ok, const std::string &what) {
    if (!ok) { ++g_failures; std::cerr << "FAIL: " << what << "\n"; }
}
bool Has(const std::string &s, const std::string &needle) {
    return s.find(needle) != std::string::npos;
}

void TestTranslate() {
    const std::string hlsl = R"(
sampler2D samplerFore : register(s0);
sampler2D samplerMask : register(s1);

float4 ps(float2 uv : TEXCOORD0) : COLOR
{
    float4 c = tex2D(samplerFore, uv);
    float3 g = lerp(c.rgb, dot(c.rgb, float3(0.3, 0.6, 0.1)), 0.5);
    return saturate(float4(g, c.a) * colorMultiply);
}
)";
    Check(artc::LooksLikeHlsl(hlsl), "detects HLSL");
    const std::string glsl = artc::TranslateHlslToGlsl(hlsl);
    Check(Has(glsl, "uniform sampler2D textureFore;"), "register sampler -> uniform + alias");
    Check(!Has(glsl, "register"), "no register left");
    Check(Has(glsl, "void main()"), "ps -> main");
    // TEXCOORD<n> maps to resultCoord<n>; the layer vertex shader feeds both
    // varyings with the quad UV (see layer_shader.cpp), so either would sample
    // correctly, but the mapping has to stay stable for the rest of the file.
    Check(Has(glsl, "vec2 uv = resultCoord0;"), "TEXCOORD0 bound to resultCoord0");
    Check(Has(glsl, "varying vec2 resultCoord0;"), "varying declared for resultCoord0");
    Check(Has(glsl, "texture2D(textureFore"), "tex2D -> texture2D");
    Check(Has(glsl, "vec4 c"), "float4 -> vec4");
    Check(Has(glsl, "mix(c.rgb"), "lerp -> mix");
    Check(Has(glsl, "vec3(0.3, 0.6, 0.1)"), "float3 -> vec3");
    Check(Has(glsl, "clamp(") && Has(glsl, ", 0.0, 1.0)"), "saturate -> clamp");
    Check(Has(glsl, "gl_FragColor ="), "return -> gl_FragColor");
}

void TestNestedCalls() {
    const std::string hlsl = R"(
sampler2D samplerFore : register(s0);
float4 ps(float2 uv : TEXCOORD0) : COLOR
{
    float4 a = tex2D(samplerFore, uv);
    float3 m = lerp(a.rgb, lerp(float3(1.0, 0.0, 0.0), float3(0.0, 1.0, 0.0), uv.x), uv.y);
    float s = saturate(saturate(uv.x) + lerp(0.0, 0.5, uv.y));
    return float4(m * s, a.a);
}
)";
    const std::string glsl = artc::TranslateHlslToGlsl(hlsl);
    Check(!Has(glsl, "lerp("), "nested lerp calls fully translated");
    Check(!Has(glsl, "saturate("), "nested saturate calls fully translated");
    Check(Has(glsl, "mix(a.rgb, mix(vec3(1.0, 0.0, 0.0), vec3(0.0, 1.0, 0.0), uv.x), uv.y)"),
          "nested lerp produces nested mix");
    Check(Has(glsl, "clamp(clamp(uv.x, 0.0, 1.0) + mix(0.0, 0.5, uv.y), 0.0, 1.0)"),
          "nested saturate+lerp produces nested clamp+mix");
}

void TestHelperFunctionsAndEarlyReturns() {
    const std::string hlsl = R"(
sampler2D samplerFore : register(s0);
float gain;
float3 tint(float3 v)
{
    float scale = gain * 0.5;
    if (scale <= 0.0) return v;
    return v * scale;
}
float4 ps(float2 uv : TEXCOORD0) : COLOR
{
    float4 c = tex2D(samplerFore, uv);
    if (c.a < 0.01) return float4(0.0, 0.0, 0.0, 0.0);
    return float4(tint(c.rgb), c.a);
}
)";
    const std::string glsl = artc::TranslateHlslToGlsl(hlsl);
    Check(Has(glsl, "uniform float gain;"), "true top-level global promoted to uniform");
    Check(!Has(glsl, "uniform float scale"), "helper local variable is not promoted to uniform");
    Check(Has(glsl, "return v;") && Has(glsl, "return v * scale;"),
          "helper function returns are preserved untouched");
    Check(Has(glsl, "{ gl_FragColor = vec4(0.0, 0.0, 0.0, 0.0); return; }"),
          "early return in main writes gl_FragColor and returns");
    Check(Has(glsl, "{ gl_FragColor = vec4(tint(c.rgb), c.a); return; }"),
          "final return in main writes gl_FragColor and returns");
}

void TestVoidPsOutColorEarlyReturn() {
    const std::string hlsl = R"(
sampler2D samplerFore : register(s0);
void ps(float2 uv : TEXCOORD0, out float4 col : COLOR0)
{
    if (uv.x < 0.5) {
        col = float4(1.0, 0.0, 0.0, 1.0);
        return;
    }
    col = tex2D(samplerFore, uv);
}
)";
    const std::string glsl = artc::TranslateHlslToGlsl(hlsl);
    Check(Has(glsl, "{ gl_FragColor = col; return; }"),
          "bare return in void ps flushes out COLOR variable to gl_FragColor");
}

void TestNonHlslUntouched() {
    const std::string glsl = "precision highp float;\nvoid main(){gl_FragColor=vec4(1.0);}";
    Check(!artc::LooksLikeHlsl(glsl), "GLSL not detected as HLSL");
}

} // namespace

int main() {
    TestTranslate();
    TestNestedCalls();
    TestHelperFunctionsAndEarlyReturns();
    TestVoidPsOutColorEarlyReturn();
    TestNonHlslUntouched();
    if (g_failures == 0) std::cout << "hlsl_glsl_regressions: ok\n";
    return g_failures == 0 ? 0 : 1;
}
