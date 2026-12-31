// SPDX-FileCopyrightText: 2026 Reion Wong <reionwong@gmail.com>
// SPDX-License-Identifier: BSD-3-Clause

#include "videoview.h"
#include "mainwindow.h"
#include "mpvhandle.h"
#include "player.h"
#include "softwarevideo.h"

#include "base/logging.h"
#include "ui/application.h"
#include "ui/painter.h"
#include "ui/subsurface.h"
#include "ui/window.h"

#include <GLES3/gl3.h>
#include <mpv/render_gl.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <string_view>

using namespace cutefish;
using namespace cutefish::ui;
using namespace std::chrono_literals;

static const base::LogCategory cfVideo("cutefish.videoplayer.video", base::LogLevel::Warning);

static constexpr int kMaxZoomFboDim = 4096;
static constexpr uint64_t kQualitySettleNs = 80000000ull; // 80 ms stillness -> FSR1 lock-in

static bool zoomDebugEnabled()
{
    static const bool enabled = [] {
        const char* env = std::getenv("VPLAYER_ZOOM_DEBUG");
        return env && env[0] == '1';
    }();
    return enabled;
}

static uint64_t monotonicNs()
{
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return uint64_t(ts.tv_sec) * 1000000000ull + uint64_t(ts.tv_nsec);
}

static void stepSpring(double& pos, double& vel, double target, double omega, double zeta, double dt)
{
    const double clampedDt = std::clamp(dt, 0.001, 0.05);
    const int substeps = std::max(1, int(std::ceil(clampedDt / 0.012)));
    const double h = clampedDt / double(substeps);
    const double k = omega * omega;
    const double c = 2.0 * zeta * omega;
    for (int i = 0; i < substeps; ++i) {
        const double acc = -k * (pos - target) - c * vel;
        vel += acc * h;
        pos += vel * h;
    }
}

static const char* kZoomVertexShader = R"(#version 300 es
uniform vec4 uDstRect;
out vec2 vUv;
void main() {
    vec2 corner = vec2(float(gl_VertexID & 1), float((gl_VertexID >> 1) & 1));
    vUv = corner;
    gl_Position = vec4(mix(uDstRect.xy, uDstRect.zw, corner), 0.0, 1.0);
}
)";

static const char* kFullscreenVertexShader = R"(#version 300 es
void main() {
    vec2 corner = vec2(float(gl_VertexID & 1), float((gl_VertexID >> 1) & 1));
    gl_Position = vec4(corner * 2.0 - 1.0, 0.0, 1.0);
}
)";

// Downscale / 1:1 shader backed by on-demand hardware mipmaps to prevent 4K shimmer.
static const char* kDownFragmentShader = R"(#version 300 es
precision highp float;
uniform sampler2D uTexture;
uniform vec2 uBoxHalfStep;
uniform float uLod;
uniform int uDownMode;
in vec2 vUv;
out vec4 fragColor;

void main() {
    vec3 color;
    if (uDownMode == 1) {
        vec3 c0 = textureLod(uTexture, vUv + vec2(-uBoxHalfStep.x, -uBoxHalfStep.y), uLod).rgb;
        vec3 c1 = textureLod(uTexture, vUv + vec2( uBoxHalfStep.x, -uBoxHalfStep.y), uLod).rgb;
        vec3 c2 = textureLod(uTexture, vUv + vec2(-uBoxHalfStep.x,  uBoxHalfStep.y), uLod).rgb;
        vec3 c3 = textureLod(uTexture, vUv + vec2( uBoxHalfStep.x,  uBoxHalfStep.y), uLod).rgb;
        vec3 lin = (c0 * c0 + c1 * c1 + c2 * c2 + c3 * c3) * 0.25;
        color = sqrt(max(lin, vec3(0.0)));
    } else {
        color = textureLod(uTexture, vUv, uLod).rgb;
    }
    fragColor = vec4(color, 1.0);
}
)";

// Pass 1: AMD FidelityFX FSR 1.0 EASU-style 12-tap edge-directed upscaler (GLES 3.0).
// Uses mediump FP16 math for color/luma/weights (2x packed math on GCN5/Vega 8)
// while keeping highp coordinates; FP16-safe thresholds prevent subnormal NaNs.
static const char* kEasuFragmentShader = R"(#version 300 es
precision mediump float;
uniform sampler2D uTexture;
uniform highp vec2 uTexSize;
uniform ivec2 uMaxTexel;
uniform float uBlend;
in highp vec2 vUv;
out vec4 fragColor;

float fastLuma(vec3 c) {
    return c.b * 0.5 + (c.r * 0.5 + c.g);
}

void easuSet(inout vec2 dir, inout float len, float w,
             float lA, float lB, float lC, float lD, float lE) {
    float dc = lD - lC;
    float cb = lC - lB;
    float lenX = max(abs(dc), abs(cb));
    float dirX = lD - lB;
    dir.x += dirX * w;
    lenX = lenX > 1e-4 ? clamp(abs(dirX) / lenX, 0.0, 1.0) : 0.0;
    len += (lenX * lenX) * w;

    float ec = lE - lC;
    float ca = lC - lA;
    float lenY = max(abs(ec), abs(ca));
    float dirY = lE - lA;
    dir.y += dirY * w;
    lenY = lenY > 1e-4 ? clamp(abs(dirY) / lenY, 0.0, 1.0) : 0.0;
    len += (lenY * lenY) * w;
}

void easuTap(inout vec3 aC, inout float aW, vec2 off, vec2 rdx, vec2 rdy,
             float lob, float clp, vec3 c) {
    vec2 v = off.x * rdx + off.y * rdy;
    float d2 = min(dot(v, v), clp);
    float wB = 0.4 * d2 - 1.0;
    float wA = lob * d2 - 1.0;
    wB *= wB;
    wA *= wA;
    float w = (1.5625 * wB - 0.5625) * wA;
    aC += c * w;
    aW += w;
}

void main() {
    if (uBlend <= 0.0) {
        fragColor = vec4(textureLod(uTexture, vUv, 0.0).rgb, 1.0);
        return;
    }

    highp vec2 ppH = vUv * uTexSize - 0.5;
    highp vec2 fpH = floor(ppH);
    vec2 pp = vec2(ppH - fpH);
    ivec2 p = ivec2(fpH);

    // 12-tap rounded-cross footprint around (f, g, j, k); skip per-tap clamp in interior.
    vec3 b, c, e, f, g, h, i, j, k, l, n, o;
    if (p.x >= 1 && p.y >= 1 && p.x + 2 <= uMaxTexel.x && p.y + 2 <= uMaxTexel.y) {
        b = texelFetch(uTexture, p + ivec2( 0, -1), 0).rgb;
        c = texelFetch(uTexture, p + ivec2( 1, -1), 0).rgb;
        e = texelFetch(uTexture, p + ivec2(-1,  0), 0).rgb;
        f = texelFetch(uTexture, p,                 0).rgb;
        g = texelFetch(uTexture, p + ivec2( 1,  0), 0).rgb;
        h = texelFetch(uTexture, p + ivec2( 2,  0), 0).rgb;
        i = texelFetch(uTexture, p + ivec2(-1,  1), 0).rgb;
        j = texelFetch(uTexture, p + ivec2( 0,  1), 0).rgb;
        k = texelFetch(uTexture, p + ivec2( 1,  1), 0).rgb;
        l = texelFetch(uTexture, p + ivec2( 2,  1), 0).rgb;
        n = texelFetch(uTexture, p + ivec2( 0,  2), 0).rgb;
        o = texelFetch(uTexture, p + ivec2( 1,  2), 0).rgb;
    } else {
        b = texelFetch(uTexture, clamp(p + ivec2( 0, -1), ivec2(0), uMaxTexel), 0).rgb;
        c = texelFetch(uTexture, clamp(p + ivec2( 1, -1), ivec2(0), uMaxTexel), 0).rgb;
        e = texelFetch(uTexture, clamp(p + ivec2(-1,  0), ivec2(0), uMaxTexel), 0).rgb;
        f = texelFetch(uTexture, clamp(p,                 ivec2(0), uMaxTexel), 0).rgb;
        g = texelFetch(uTexture, clamp(p + ivec2( 1,  0), ivec2(0), uMaxTexel), 0).rgb;
        h = texelFetch(uTexture, clamp(p + ivec2( 2,  0), ivec2(0), uMaxTexel), 0).rgb;
        i = texelFetch(uTexture, clamp(p + ivec2(-1,  1), ivec2(0), uMaxTexel), 0).rgb;
        j = texelFetch(uTexture, clamp(p + ivec2( 0,  1), ivec2(0), uMaxTexel), 0).rgb;
        k = texelFetch(uTexture, clamp(p + ivec2( 1,  1), ivec2(0), uMaxTexel), 0).rgb;
        l = texelFetch(uTexture, clamp(p + ivec2( 2,  1), ivec2(0), uMaxTexel), 0).rgb;
        n = texelFetch(uTexture, clamp(p + ivec2( 0,  2), ivec2(0), uMaxTexel), 0).rgb;
        o = texelFetch(uTexture, clamp(p + ivec2( 1,  2), ivec2(0), uMaxTexel), 0).rgb;
    }

    float bL = fastLuma(b), cL = fastLuma(c), eL = fastLuma(e), fL = fastLuma(f);
    float gL = fastLuma(g), hL = fastLuma(h), iL = fastLuma(i), jL = fastLuma(j);
    float kL = fastLuma(k), lL = fastLuma(l), nL = fastLuma(n), oL = fastLuma(o);

    vec2 dir = vec2(0.0);
    float len = 0.0;
    float opx = 1.0 - pp.x;
    float opy = 1.0 - pp.y;
    easuSet(dir, len, opx * opy,  bL, eL, fL, gL, jL);
    easuSet(dir, len, pp.x * opy, cL, fL, gL, hL, kL);
    easuSet(dir, len, opx * pp.y, fL, iL, jL, kL, nL);
    easuSet(dir, len, pp.x * pp.y, gL, jL, kL, lL, oL);

    float dirR = dot(dir, dir);
    bool zro = dirR < (1.0 / 16384.0);
    dir = zro ? vec2(1.0, 0.0) : dir * inversesqrt(dirR);

    len = len * 0.5;
    len *= len;
    float stretch = 1.0 / max(abs(dir.x), abs(dir.y));
    vec2 len2 = vec2(1.0 + (stretch - 1.0) * len, 1.0 - 0.5 * len);
    float lob = 0.5 - 0.29 * len;
    float clp = 1.0 / lob;

    vec2 rdx = vec2(dir.x, -dir.y) * len2;
    vec2 rdy = vec2(dir.y,  dir.x) * len2;

    vec3 aC = vec3(0.0);
    float aW = 0.0;
    easuTap(aC, aW, vec2( 0.0, -1.0) - pp, rdx, rdy, lob, clp, b);
    easuTap(aC, aW, vec2( 1.0, -1.0) - pp, rdx, rdy, lob, clp, c);
    easuTap(aC, aW, vec2(-1.0,  0.0) - pp, rdx, rdy, lob, clp, e);
    easuTap(aC, aW, vec2( 0.0,  0.0) - pp, rdx, rdy, lob, clp, f);
    easuTap(aC, aW, vec2( 1.0,  0.0) - pp, rdx, rdy, lob, clp, g);
    easuTap(aC, aW, vec2( 2.0,  0.0) - pp, rdx, rdy, lob, clp, h);
    easuTap(aC, aW, vec2(-1.0,  1.0) - pp, rdx, rdy, lob, clp, i);
    easuTap(aC, aW, vec2( 0.0,  1.0) - pp, rdx, rdy, lob, clp, j);
    easuTap(aC, aW, vec2( 1.0,  1.0) - pp, rdx, rdy, lob, clp, k);
    easuTap(aC, aW, vec2( 2.0,  1.0) - pp, rdx, rdy, lob, clp, l);
    easuTap(aC, aW, vec2( 0.0,  2.0) - pp, rdx, rdy, lob, clp, n);
    easuTap(aC, aW, vec2( 1.0,  2.0) - pp, rdx, rdy, lob, clp, o);

    vec3 min4 = min(min(f, g), min(j, k));
    vec3 max4 = max(max(f, g), max(j, k));
    vec3 easu = clamp(aC / max(aW, 1e-3), min4, max4);
    vec3 color = uBlend >= 1.0 ? easu : mix(textureLod(uTexture, vUv, 0.0).rgb, easu, uBlend);
    fragColor = vec4(color, 1.0);
}
)";

// Pass 2: AMD FidelityFX FSR 1.0 RCAS-style safe contrast-adaptive sharpening (FP16-safe).
static const char* kRcasFragmentShader = R"(#version 300 es
precision mediump float;
uniform sampler2D uTexture;
uniform ivec2 uQuadMin;
uniform ivec2 uQuadMax;
uniform float uSharpness;
out vec4 fragColor;

float fastLuma(vec3 c) {
    return c.b * 0.5 + (c.r * 0.5 + c.g);
}

vec3 fetchQuad(ivec2 coord) {
    return texelFetch(uTexture, clamp(coord, uQuadMin, uQuadMax), 0).rgb;
}

void main() {
    ivec2 sp = ivec2(gl_FragCoord.xy);
    vec3 e = fetchQuad(sp);
    if (uSharpness <= 0.0) {
        fragColor = vec4(e, 1.0);
        return;
    }

    vec3 b = fetchQuad(sp + ivec2( 0,  1));
    vec3 d = fetchQuad(sp + ivec2(-1,  0));
    vec3 f = fetchQuad(sp + ivec2( 1,  0));
    vec3 h = fetchQuad(sp + ivec2( 0, -1));

    float bL = fastLuma(b), dL = fastLuma(d), eL = fastLuma(e), fL = fastLuma(f), hL = fastLuma(h);

    // Suppress isolated single-pixel noise and flat-area macroblock grain.
    float nz = 0.25 * (bL + dL + fL + hL) - eL;
    float maxL = max(max(max(bL, dL), max(fL, hL)), eL);
    float minL = min(min(min(bL, dL), min(fL, hL)), eL);
    nz = clamp(abs(nz) / max(maxL - minL, 1e-3), 0.0, 1.0);
    nz = -0.5 * nz + 1.0;

    // Closed-form zero-clipping negative lobe bounds (AMD FSR1 limit = 0.1875).
    vec3 mn4 = min(min(b, d), min(f, h));
    vec3 mx4 = max(max(b, d), max(f, h));
    vec3 hitMin = min(mn4, e) / max(4.0 * mx4, vec3(1e-3));
    vec3 hitMax = (1.0 - max(mx4, e)) / min(4.0 * mn4 - 4.0, vec3(-1e-3));
    vec3 lobeRGB = max(-hitMin, hitMax);
    float lobe = max(-0.1875, min(max(lobeRGB.r, max(lobeRGB.g, lobeRGB.b)), 0.0)) * uSharpness;
    lobe *= nz;

    vec3 rcas = (lobe * (b + d + f + h) + e) / (4.0 * lobe + 1.0);
    fragColor = vec4(clamp(rcas, 0.0, 1.0), 1.0);
}
)";

static float smoothStep(float edge0, float edge1, float x)
{
    const float t = std::clamp((x - edge0) / (edge1 - edge0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

// Adaptive zoom presenter: ultra-fast 1-tap hardware bilinear (or mip LOD when
// downscaling) during active motion, locking in 2-pass AMD FSR1 (EASU -> RCAS)
// after 80 ms of stillness. FBOs are created lazily only while zoomed > 1x and
// destroyed immediately upon returning to 1x (0 B extra VRAM/RAM during normal playback).
struct ZoomGl
{
    PFNGLGETINTEGERVPROC getIntegerv = nullptr;
    PFNGLCREATESHADERPROC createShader = nullptr;
    PFNGLSHADERSOURCEPROC shaderSource = nullptr;
    PFNGLCOMPILESHADERPROC compileShader = nullptr;
    PFNGLGETSHADERIVPROC getShaderiv = nullptr;
    PFNGLGETSHADERINFOLOGPROC getShaderInfoLog = nullptr;
    PFNGLDELETESHADERPROC deleteShader = nullptr;
    PFNGLCREATEPROGRAMPROC createProgram = nullptr;
    PFNGLATTACHSHADERPROC attachShader = nullptr;
    PFNGLLINKPROGRAMPROC linkProgram = nullptr;
    PFNGLGETPROGRAMIVPROC getProgramiv = nullptr;
    PFNGLGETPROGRAMINFOLOGPROC getProgramInfoLog = nullptr;
    PFNGLDELETEPROGRAMPROC deleteProgram = nullptr;
    PFNGLUSEPROGRAMPROC useProgram = nullptr;
    PFNGLGETUNIFORMLOCATIONPROC getUniformLocation = nullptr;
    PFNGLUNIFORM1FPROC uniform1f = nullptr;
    PFNGLUNIFORM1IPROC uniform1i = nullptr;
    PFNGLUNIFORM2FPROC uniform2f = nullptr;
    PFNGLUNIFORM2IPROC uniform2i = nullptr;
    PFNGLUNIFORM4FPROC uniform4f = nullptr;
    PFNGLGENVERTEXARRAYSPROC genVertexArrays = nullptr;
    PFNGLBINDVERTEXARRAYPROC bindVertexArray = nullptr;
    PFNGLDELETEVERTEXARRAYSPROC deleteVertexArrays = nullptr;
    PFNGLGENFRAMEBUFFERSPROC genFramebuffers = nullptr;
    PFNGLBINDFRAMEBUFFERPROC bindFramebuffer = nullptr;
    PFNGLFRAMEBUFFERTEXTURE2DPROC framebufferTexture2D = nullptr;
    PFNGLCHECKFRAMEBUFFERSTATUSPROC checkFramebufferStatus = nullptr;
    PFNGLDELETEFRAMEBUFFERSPROC deleteFramebuffers = nullptr;
    PFNGLGENTEXTURESPROC genTextures = nullptr;
    PFNGLBINDTEXTUREPROC bindTexture = nullptr;
    PFNGLACTIVETEXTUREPROC activeTexture = nullptr;
    PFNGLTEXSTORAGE2DPROC texStorage2D = nullptr;
    PFNGLTEXPARAMETERIPROC texParameteri = nullptr;
    PFNGLGENERATEMIPMAPPROC generateMipmap = nullptr;
    PFNGLDELETETEXTURESPROC deleteTextures = nullptr;
    PFNGLVIEWPORTPROC viewport = nullptr;
    PFNGLSCISSORPROC scissor = nullptr;
    PFNGLENABLEPROC enable = nullptr;
    PFNGLDISABLEPROC disable = nullptr;
    PFNGLCLEARCOLORPROC clearColor = nullptr;
    PFNGLCLEARPROC clear = nullptr;
    PFNGLDRAWARRAYSPROC drawArrays = nullptr;

    GLuint downProgram = 0;
    GLuint easuProgram = 0;
    GLuint rcasProgram = 0;
    GLuint vao = 0;

    GLuint fbo = 0;
    GLuint tex = 0;
    GLenum fboFormat = 0;
    int fboW = 0;
    int fboH = 0;
    bool mipsValid = false;

    GLuint midFbo = 0;
    GLuint midTex = 0;
    int midW = 0;
    int midH = 0;
    bool midFailed = false;

    GLint downDstRect = -1;
    GLint downBoxHalfStep = -1;
    GLint downLod = -1;
    GLint downMode = -1;

    GLint easuDstRect = -1;
    GLint easuTexSize = -1;
    GLint easuMaxTexel = -1;
    GLint easuBlend = -1;
    int easuCachedW = 0;
    int easuCachedH = 0;

    GLint rcasQuadMin = -1;
    GLint rcasQuadMax = -1;
    GLint rcasSharpness = -1;

    int maxTexSize = 0;
    bool ready = false;
    bool failed = false;

    template<typename T>
    static bool loadProc(T& fn, const char* name)
    {
        fn = reinterpret_cast<T>(Subsurface::getProcAddress(name));
        return fn != nullptr;
    }

    GLuint compile(GLenum type, const char* source, const char* label)
    {
        const GLuint shader = createShader(type);
        shaderSource(shader, 1, &source, nullptr);
        compileShader(shader);
        GLint ok = 0;
        getShaderiv(shader, GL_COMPILE_STATUS, &ok);
        if (!ok) {
            char info[512]{};
            getShaderInfoLog(shader, sizeof(info) - 1, nullptr, info);
            CF_WARNING(cfVideo).printf("ZoomGl: %s shader compile failed: %s", label, info);
            deleteShader(shader);
            return 0;
        }
        return shader;
    }

    GLuint linkProgramFrom(GLuint vs, const char* fsSource, const char* label)
    {
        const GLuint fs = compile(GL_FRAGMENT_SHADER, fsSource, label);
        if (!fs)
            return 0;
        const GLuint prog = createProgram();
        attachShader(prog, vs);
        attachShader(prog, fs);
        linkProgram(prog);
        deleteShader(fs);
        GLint linked = 0;
        getProgramiv(prog, GL_LINK_STATUS, &linked);
        if (!linked) {
            char info[512]{};
            getProgramInfoLog(prog, sizeof(info) - 1, nullptr, info);
            CF_WARNING(cfVideo).printf("ZoomGl: %s program link failed: %s", label, info);
            deleteProgram(prog);
            return 0;
        }
        return prog;
    }

    bool init()
    {
        if (ready)
            return true;
        if (failed)
            return false;
        const bool ok = loadProc(getIntegerv, "glGetIntegerv")
                && loadProc(createShader, "glCreateShader")
                && loadProc(shaderSource, "glShaderSource")
                && loadProc(compileShader, "glCompileShader")
                && loadProc(getShaderiv, "glGetShaderiv")
                && loadProc(getShaderInfoLog, "glGetShaderInfoLog")
                && loadProc(deleteShader, "glDeleteShader")
                && loadProc(createProgram, "glCreateProgram")
                && loadProc(attachShader, "glAttachShader")
                && loadProc(linkProgram, "glLinkProgram")
                && loadProc(getProgramiv, "glGetProgramiv")
                && loadProc(getProgramInfoLog, "glGetProgramInfoLog")
                && loadProc(deleteProgram, "glDeleteProgram")
                && loadProc(useProgram, "glUseProgram")
                && loadProc(getUniformLocation, "glGetUniformLocation")
                && loadProc(uniform1f, "glUniform1f")
                && loadProc(uniform1i, "glUniform1i")
                && loadProc(uniform2f, "glUniform2f")
                && loadProc(uniform2i, "glUniform2i")
                && loadProc(uniform4f, "glUniform4f")
                && loadProc(genVertexArrays, "glGenVertexArrays")
                && loadProc(bindVertexArray, "glBindVertexArray")
                && loadProc(deleteVertexArrays, "glDeleteVertexArrays")
                && loadProc(genFramebuffers, "glGenFramebuffers")
                && loadProc(bindFramebuffer, "glBindFramebuffer")
                && loadProc(framebufferTexture2D, "glFramebufferTexture2D")
                && loadProc(checkFramebufferStatus, "glCheckFramebufferStatus")
                && loadProc(deleteFramebuffers, "glDeleteFramebuffers")
                && loadProc(genTextures, "glGenTextures")
                && loadProc(bindTexture, "glBindTexture")
                && loadProc(activeTexture, "glActiveTexture")
                && loadProc(texStorage2D, "glTexStorage2D")
                && loadProc(texParameteri, "glTexParameteri")
                && loadProc(generateMipmap, "glGenerateMipmap")
                && loadProc(deleteTextures, "glDeleteTextures")
                && loadProc(viewport, "glViewport")
                && loadProc(scissor, "glScissor")
                && loadProc(enable, "glEnable")
                && loadProc(disable, "glDisable")
                && loadProc(clearColor, "glClearColor")
                && loadProc(clear, "glClear")
                && loadProc(drawArrays, "glDrawArrays");
        if (!ok) {
            CF_WARNING(cfVideo) << "ZoomGl: missing required GL ES 3.0 entry points";
            failed = true;
            return false;
        }
        getIntegerv(GL_MAX_TEXTURE_SIZE, &maxTexSize);
        const GLuint quadVs = compile(GL_VERTEX_SHADER, kZoomVertexShader, "quad-vertex");
        const GLuint fullVs = compile(GL_VERTEX_SHADER, kFullscreenVertexShader, "fullscreen-vertex");
        if (!quadVs || !fullVs) {
            if (quadVs)
                deleteShader(quadVs);
            if (fullVs)
                deleteShader(fullVs);
            failed = true;
            return false;
        }
        downProgram = linkProgramFrom(quadVs, kDownFragmentShader, "down");
        easuProgram = linkProgramFrom(quadVs, kEasuFragmentShader, "easu");
        rcasProgram = linkProgramFrom(fullVs, kRcasFragmentShader, "rcas");
        deleteShader(quadVs);
        deleteShader(fullVs);
        if (!downProgram || !easuProgram || !rcasProgram) {
            destroy();
            failed = true;
            return false;
        }

        downDstRect = getUniformLocation(downProgram, "uDstRect");
        downBoxHalfStep = getUniformLocation(downProgram, "uBoxHalfStep");
        downLod = getUniformLocation(downProgram, "uLod");
        downMode = getUniformLocation(downProgram, "uDownMode");

        easuDstRect = getUniformLocation(easuProgram, "uDstRect");
        easuTexSize = getUniformLocation(easuProgram, "uTexSize");
        easuMaxTexel = getUniformLocation(easuProgram, "uMaxTexel");
        easuBlend = getUniformLocation(easuProgram, "uBlend");

        rcasQuadMin = getUniformLocation(rcasProgram, "uQuadMin");
        rcasQuadMax = getUniformLocation(rcasProgram, "uQuadMax");
        rcasSharpness = getUniformLocation(rcasProgram, "uSharpness");

        // Bind invariant sampler unit 0 once per program.
        useProgram(downProgram);
        uniform1i(getUniformLocation(downProgram, "uTexture"), 0);
        useProgram(easuProgram);
        uniform1i(getUniformLocation(easuProgram, "uTexture"), 0);
        useProgram(rcasProgram);
        uniform1i(getUniformLocation(rcasProgram, "uTexture"), 0);
        useProgram(0);

        genVertexArrays(1, &vao);
        ready = true;
        return true;
    }

    bool allocateRenderTarget(GLuint& outFbo, GLuint& outTex, int w, int h,
                              int levels, GLenum minFilter, GLenum internalFormat)
    {
        if (outFbo) {
            deleteFramebuffers(1, &outFbo);
            outFbo = 0;
        }
        if (outTex) {
            deleteTextures(1, &outTex);
            outTex = 0;
        }
        activeTexture(GL_TEXTURE0);
        genTextures(1, &outTex);
        bindTexture(GL_TEXTURE_2D, outTex);
        texStorage2D(GL_TEXTURE_2D, levels, internalFormat, w, h);
        texParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, minFilter);
        texParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        texParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        texParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        genFramebuffers(1, &outFbo);
        bindFramebuffer(GL_FRAMEBUFFER, outFbo);
        framebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, outTex, 0);
        const bool complete = checkFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
        bindFramebuffer(GL_FRAMEBUFFER, 0);
        bindTexture(GL_TEXTURE_2D, 0);
        if (!complete) {
            deleteFramebuffers(1, &outFbo);
            deleteTextures(1, &outTex);
            outFbo = 0;
            outTex = 0;
            return false;
        }
        return true;
    }

    bool allocateTarget(int w, int h, GLenum internalFormat)
    {
        const int levels = 1 + int(std::floor(std::log2(double(std::max(w, h)))));
        if (!allocateRenderTarget(fbo, tex, w, h, levels, GL_LINEAR_MIPMAP_LINEAR, internalFormat))
            return false;
        fboFormat = internalFormat;
        fboW = w;
        fboH = h;
        mipsValid = false;
        return true;
    }

    bool ensureMidFbo(int vpW, int vpH)
    {
        if (midFailed)
            return false;
        if (midFbo && midW == vpW && midH == vpH)
            return true;
        if (allocateRenderTarget(midFbo, midTex, vpW, vpH, 1, GL_NEAREST, GL_RGB10_A2)
                || allocateRenderTarget(midFbo, midTex, vpW, vpH, 1, GL_NEAREST, GL_RGBA8)) {
            midW = vpW;
            midH = vpH;
            return true;
        }
        destroyMidFbo();
        midFailed = true;
        CF_WARNING(cfVideo) << "ZoomGl: intermediate RCAS FBO failed; falling back to single-pass EASU";
        return false;
    }

    // Returns 1 if newly allocated (caller must render mpv into fbo immediately),
    // 0 if already valid, -1 on failure.
    int ensureFbo(int reqW, int reqH)
    {
        if (!init())
            return -1;
        const int cap = std::min(maxTexSize > 0 ? maxTexSize : kMaxZoomFboDim, kMaxZoomFboDim);
        int w = std::max(1, reqW);
        int h = std::max(1, reqH);
        if (w > cap || h > cap) {
            const double s = std::min(double(cap) / w, double(cap) / h);
            w = std::max(1, int(std::lround(w * s)));
            h = std::max(1, int(std::lround(h * s)));
        }
        if (fbo && fboW == w && fboH == h)
            return 0;
        destroyFbo();
        if (allocateTarget(w, h, GL_RGB10_A2) || allocateTarget(w, h, GL_RGBA8))
            return 1;
        destroyFbo();
        return -1;
    }

    void destroyMidFbo()
    {
        if (midFbo) {
            deleteFramebuffers(1, &midFbo);
            midFbo = 0;
        }
        if (midTex) {
            deleteTextures(1, &midTex);
            midTex = 0;
        }
        midW = 0;
        midH = 0;
    }

    void destroyFbo()
    {
        destroyMidFbo();
        if (fbo) {
            deleteFramebuffers(1, &fbo);
            fbo = 0;
        }
        if (tex) {
            deleteTextures(1, &tex);
            tex = 0;
        }
        fboFormat = 0;
        fboW = 0;
        fboH = 0;
        easuCachedW = 0;
        easuCachedH = 0;
        mipsValid = false;
        midFailed = false;
    }

    void destroy()
    {
        destroyFbo();
        if (vao) {
            deleteVertexArrays(1, &vao);
            vao = 0;
        }
        if (downProgram) {
            deleteProgram(downProgram);
            downProgram = 0;
        }
        if (easuProgram) {
            deleteProgram(easuProgram);
            easuProgram = 0;
        }
        if (rcasProgram) {
            deleteProgram(rcasProgram);
            rcasProgram = 0;
        }
        ready = false;
    }

    // Returns true if FSR1 2-pass ran, false for lightweight 1-pass bilinear/downscale.
    bool drawQuad(int vpW, int vpH, Player::Size videoSize, double zoomLog2, double panX, double panY,
                  bool settledQuality)
    {
        const double vw = videoSize.width > 0 ? double(videoSize.width) : double(fboW);
        const double vh = videoSize.height > 0 ? double(videoSize.height) : double(fboH);
        const double fit = std::min(double(vpW) / vw, double(vpH) / vh);
        const double scale = std::exp2(zoomLog2);
        const double scaledW = vw * fit * scale;
        const double scaledH = vh * fit * scale;
        const double leftPx = (double(vpW) - scaledW) * 0.5 + panX * scaledW;
        const double topPx = (double(vpH) - scaledH) * 0.5 + panY * scaledH;

        const float x0 = float(2.0 * (leftPx / vpW) - 1.0);
        const float x1 = float(2.0 * ((leftPx + scaledW) / vpW) - 1.0);
        const float yTop = float(1.0 - 2.0 * (topPx / vpH));
        const float yBot = float(1.0 - 2.0 * ((topPx + scaledH) / vpH));
        const bool needsClear = x0 > -1.0f || x1 < 1.0f || yBot > -1.0f || yTop < 1.0f;

        const float invW = 1.0f / float(fboW);
        const float invH = 1.0f / float(fboH);
        const float tpx = float(double(fboW) / std::max(scaledW, 1.0));
        const float tpy = float(double(fboH) / std::max(scaledH, 1.0));
        const float ratio = std::max(tpx, tpy);

        bindVertexArray(vao);
        activeTexture(GL_TEXTURE0);

        // Ultra-fast 1-tap hardware bilinear (or mip LOD when downscaling) while
        // fingers/spring/coast are moving; full 2-pass FSR1 EASU->RCAS only once settled
        // (and skip 2-pass overhead when the blend factor is visually negligible < 2%).
        if (settledQuality && ratio < 0.98f) {
            const float blend = smoothStep(0.98f, 0.78f, ratio);
            if (blend >= 0.02f) {
                const float taper = smoothStep(0.286f, 0.125f, ratio);
                const float sharpnessStops = 0.25f + 0.85f * taper;
                const float sharpness = blend * std::exp2(-sharpnessStops);

                const double glBot = double(vpH) - (topPx + scaledH);
                const double glTop = double(vpH) - topPx;
                const int qMinX = std::clamp(int(std::ceil(leftPx - 0.5)), 0, vpW - 1);
                const int qMaxX = std::clamp(int(std::floor(leftPx + scaledW - 0.5)), qMinX, vpW - 1);
                const int qMinY = std::clamp(int(std::ceil(glBot - 0.5)), 0, vpH - 1);
                const int qMaxY = std::clamp(int(std::floor(glTop - 0.5)), qMinY, vpH - 1);

                const bool twoPass = sharpness >= 0.01f && ensureMidFbo(vpW, vpH);
                bindFramebuffer(GL_FRAMEBUFFER, twoPass ? midFbo : 0);
                viewport(0, 0, vpW, vpH);
                if (!twoPass && needsClear) {
                    clearColor(0.0f, 0.0f, 0.0f, 1.0f);
                    clear(GL_COLOR_BUFFER_BIT);
                }
                useProgram(easuProgram);
                bindTexture(GL_TEXTURE_2D, tex);
                uniform4f(easuDstRect, x0, yBot, x1, yTop);
                if (easuCachedW != fboW || easuCachedH != fboH) {
                    uniform2f(easuTexSize, float(fboW), float(fboH));
                    uniform2i(easuMaxTexel, fboW - 1, fboH - 1);
                    easuCachedW = fboW;
                    easuCachedH = fboH;
                }
                uniform1f(easuBlend, blend);
                drawArrays(GL_TRIANGLE_STRIP, 0, 4);

                if (twoPass) {
                    bindFramebuffer(GL_FRAMEBUFFER, 0);
                    viewport(0, 0, vpW, vpH);
                    if (needsClear) {
                        clearColor(0.0f, 0.0f, 0.0f, 1.0f);
                        clear(GL_COLOR_BUFFER_BIT);
                    }
                    enable(GL_SCISSOR_TEST);
                    scissor(qMinX, qMinY, qMaxX - qMinX + 1, qMaxY - qMinY + 1);
                    useProgram(rcasProgram);
                    bindTexture(GL_TEXTURE_2D, midTex);
                    uniform2i(rcasQuadMin, qMinX, qMinY);
                    uniform2i(rcasQuadMax, qMaxX, qMaxY);
                    uniform1f(rcasSharpness, sharpness);
                    drawArrays(GL_TRIANGLE_STRIP, 0, 4);
                    disable(GL_SCISSOR_TEST);
                }

                bindVertexArray(0);
                bindTexture(GL_TEXTURE_2D, 0);
                useProgram(0);
                return true;
            }
        }

        const bool useMipDown = ratio > 1.08f;
        if (useMipDown && !mipsValid) {
            bindTexture(GL_TEXTURE_2D, tex);
            generateMipmap(GL_TEXTURE_2D);
            mipsValid = true;
        }
        const bool useDownBox = settledQuality && useMipDown;
        bindFramebuffer(GL_FRAMEBUFFER, 0);
        viewport(0, 0, vpW, vpH);
        if (needsClear) {
            clearColor(0.0f, 0.0f, 0.0f, 1.0f);
            clear(GL_COLOR_BUFFER_BIT);
        }
        const float lod = useMipDown ? std::max(std::log2(ratio) - 1.0f, 0.0f) : 0.0f;
        const float halfStepX = useDownBox
                ? std::min(std::max(tpx - 1.0f, 0.0f) * 0.5f, tpx * 0.25f) * invW
                : 0.0f;
        const float halfStepY = useDownBox
                ? std::min(std::max(tpy - 1.0f, 0.0f) * 0.5f, tpy * 0.25f) * invH
                : 0.0f;

        useProgram(downProgram);
        bindTexture(GL_TEXTURE_2D, tex);
        uniform4f(downDstRect, x0, yBot, x1, yTop);
        uniform2f(downBoxHalfStep, halfStepX, halfStepY);
        uniform1f(downLod, lod);
        uniform1i(downMode, useDownBox ? 1 : 0);
        drawArrays(GL_TRIANGLE_STRIP, 0, 4);

        bindVertexArray(0);
        bindTexture(GL_TEXTURE_2D, 0);
        useProgram(0);
        return false;
    }
};

static void* procAddress(void*, const char* name)
{
    return Subsurface::getProcAddress(name);
}

// Of the current context.
static bool isGles2()
{
    using GetString = const unsigned char* (*)(unsigned int);
    constexpr unsigned int glVersion = 0x1F02;
    static const auto getString = reinterpret_cast<GetString>(Subsurface::getProcAddress("glGetString"));
    const unsigned char* version = getString ? getString(glVersion) : nullptr;
    return version && std::string_view(reinterpret_cast<const char*>(version)).starts_with("OpenGL ES 2");
}

VideoSurface::VideoSurface(Player& player, Window* window)
    : m_player(player)
    , m_playerWeak(player.weakPtr())
    , m_handle(player.handle())
    , m_surface(std::make_unique<Subsurface>(window, Subsurface::Stacking::Below))
{
    if (!m_surface->isValid())
        return;
    m_surface->setOpaque(true);
    m_surface->onResize = [this](base::Size) {
        {
            std::lock_guard lock(m_mutex);
            m_dirty = true;
        }
        m_wake.notify_one();
        m_surface->wakeUp();
    };
    m_selfWeak = m_weakFactory.getWeakPtr();
    m_thread = std::thread([this] { run(); });
}

VideoSurface::~VideoSurface()
{
    stopThread();
    m_surface.reset();
    if (m_contextReady && m_playerWeak)
        m_playerWeak->setRenderLost();
}

bool VideoSurface::isValid() const
{
    return m_surface && m_surface->isValid();
}

void VideoSurface::stopThread()
{
    if (!m_thread.joinable())
        return;
    {
        std::lock_guard lock(m_mutex);
        m_stopping = true;
    }
    m_wake.notify_one();
    m_surface->wakeUp();
    m_thread.join();
}

void VideoSurface::setGeometry(const RectF& rect)
{
    if (m_surface)
        m_surface->setGeometry(rect);
}

void VideoSurface::setTransform(double zoomLog2, double visualZoomLog2, double panX, double panY,
                                double visualPanX, double visualPanY,
                                bool pinching, bool scrolling, Player::Size videoSize,
                                const TouchpadZoom::Coast& coast)
{
    {
        std::lock_guard lock(m_mutex);
        m_zoomLog2 = zoomLog2;
        m_visualZoomLog2 = visualZoomLog2;
        m_panX = panX;
        m_panY = panY;
        m_visualPanX = visualPanX;
        m_visualPanY = visualPanY;
        m_pinching = pinching;
        m_scrolling = scrolling;
        if (!videoSize.isEmpty())
            m_videoSize = videoSize;
        m_coast = coast;
        m_hasCoast = coast.active;
        m_hasCoastAtomic.store(coast.active, std::memory_order_release);
        m_dirty = true;
    }
    m_wake.notify_one();
}

bool VideoSurface::takeCoast(TouchpadZoom::Coast& out)
{
    if (!m_hasCoastAtomic.load(std::memory_order_acquire))
        return false;
    std::lock_guard lock(m_mutex);
    if (!m_hasCoast)
        return false;
    out = m_coast;
    m_coast.active = false;
    m_hasCoast = false;
    m_hasCoastAtomic.store(false, std::memory_order_release);
    return true;
}

void VideoSurface::resetTransform()
{
    {
        std::lock_guard lock(m_mutex);
        m_hasCoast = false;
        m_hasCoastAtomic.store(false, std::memory_order_release);
        m_pinching = false;
        m_scrolling = false;
        m_zoomLog2 = 0.0;
        m_visualZoomLog2 = 0.0;
        m_panX = 0.0;
        m_panY = 0.0;
        m_visualPanX = 0.0;
        m_visualPanY = 0.0;
        m_coast = {};
        m_resetPending = true;
        m_dirty = true;
    }
    m_wake.notify_one();
}

// From the thread; the surface may be gone by the time the loop runs it.
void VideoSurface::fail()
{
    m_handle->post([weak = m_selfWeak] {
        if (!weak || !weak->onFailed)
            return;
        // A copy: the handler may destroy this surface.
        const std::function<void()> failed = weak->onFailed;
        failed();
    });
}

void VideoSurface::run()
{
    if (!m_surface->makeCurrent() || !m_handle->mpv) {
        CF_WARNING(cfVideo) << "No OpenGL context for the video";
        fail();
        return;
    }
    // mpv reads the chroma of a frame shared without a copy from the wrong
    // channel on GLES 2.
    if (isGles2())
        mpv_set_option_string(m_handle->mpv, "hwdec", "auto-copy-safe");
    mpv_opengl_init_params glParams{procAddress, nullptr};
    mpv_render_param display{MPV_RENDER_PARAM_INVALID, nullptr};
    // Lets hardware decoders hand frames to GL without a copy.
    if (wl_display* wayland = Subsurface::waylandDisplay())
        display = {MPV_RENDER_PARAM_WL_DISPLAY, wayland};
    mpv_render_param params[] = {
        {MPV_RENDER_PARAM_API_TYPE, const_cast<char*>(MPV_RENDER_API_TYPE_OPENGL)},
        {MPV_RENDER_PARAM_OPENGL_INIT_PARAMS, &glParams},
        display,
        {MPV_RENDER_PARAM_INVALID, nullptr},
    };
    mpv_render_context* context = nullptr;
    if (mpv_render_context_create(&context, m_handle->mpv, params) < 0) {
        CF_WARNING(cfVideo) << "mpv: could not create the OpenGL render context";
        m_surface->doneCurrent();
        fail();
        return;
    }
    mpv_render_context_set_update_callback(
            context,
            [](void* data) {
                auto* self = static_cast<VideoSurface*>(data);
                {
                    std::lock_guard lock(self->m_mutex);
                    self->m_dirty = true;
                }
                self->m_wake.notify_all();
            },
            this);
    m_contextReady = true;
    // Files load once the output can draw.
    m_handle->post([player = m_playerWeak] {
        if (player)
            player->setRenderReady();
    });

    ZoomGl zoomGl;
    const bool debugZoom = zoomDebugEnabled();
    uint64_t dbgWindowStartNs = monotonicNs();
    int dbgFrames = 0;
    int dbgFsrFrames = 0;
    int dbgMpvFrames = 0;
    double dbgSumDrawMs = 0.0;
    double dbgMaxDrawMs = 0.0;
    double dbgSumMpvMs = 0.0;
    double dbgSumQuadMs = 0.0;
    double dbgMaxWaitMs = 0.0;
    uint64_t lastAnimNs = 0;
    uint64_t lastMotionNs = 0;
    uint64_t prevFrameDoneNs = 0;
    double smoothRefreshSec = 1.0 / 60.0;
    double renderZoomLog2 = 0.0;
    double renderPanX = 0.0;
    double renderPanY = 0.0;
    double zoomVel = 0.0;
    double panVelX = 0.0;
    double panVelY = 0.0;
    double grabZoomOffset = 0.0;
    double grabPanOffsetX = 0.0;
    double grabPanOffsetY = 0.0;
    bool wasPinching = false;
    bool wasZoomed = false;
    bool lastSettledQuality = false;
    bool animating = false;
    double lastRenderZoom = 0.0;
    double lastRenderPanX = 0.0;
    double lastRenderPanY = 0.0;
    double lastGoalZoom = 0.0;
    double lastGoalPanX = 0.0;
    double lastGoalPanY = 0.0;
    int lastVpW = 0;
    int lastVpH = 0;
    Player::Size lastVideoSize;
    for (;;) {
        double targetZoomLog2 = 0.0;
        double goalZoomLog2 = 0.0;
        double targetPanX = 0.0;
        double targetPanY = 0.0;
        bool pinching = false;
        bool resetNow = false;
        bool coastActive = false;
        bool coastMovingX = false;
        bool coastMovingY = false;
        bool settledQuality = false;
        double edgeBounceX = 0.0;
        double edgeBounceY = 0.0;
        uint64_t tickNowNs = 0;
        Player::Size videoSize;
        {
            std::unique_lock lock(m_mutex);
            for (;;) {
                const bool pendingWork = m_stopping || m_dirty || m_coast.active || animating;
                if (pendingWork)
                    break;
                if (wasZoomed && !lastSettledQuality && lastMotionNs > 0) {
                    const uint64_t nowW = monotonicNs();
                    const uint64_t deadline = lastMotionNs + kQualitySettleNs;
                    if (nowW >= deadline)
                        break;
                    m_wake.wait_for(lock, std::chrono::nanoseconds(deadline - nowW));
                } else {
                    m_wake.wait(lock);
                }
            }
            if (m_stopping)
                break;
            m_dirty = false;
            resetNow = m_resetPending;
            m_resetPending = false;
            const uint64_t nowNs = monotonicNs();
            tickNowNs = nowNs;
            const double dt = (lastAnimNs > 0 && nowNs > lastAnimNs)
                    ? std::clamp(double(nowNs - lastAnimNs) * 1e-9, 0.001, 0.05)
                    : smoothRefreshSec;
            if (m_coast.active) {
                const double preVX = m_coast.velX;
                const double preVY = m_coast.velY;
                const double sw = std::max(m_coast.scaledW, 1.0);
                const double sh = std::max(m_coast.scaledH, 1.0);
                if (TouchpadZoom::stepCoast(m_coast, dt)) {
                    m_panX = m_coast.panX;
                    m_panY = m_coast.panY;
                    m_visualPanX = m_panX;
                    m_visualPanY = m_panY;
                }
                // Convert a hard coast edge hit into a subtle elastic spring kick
                // only on axes that actually have pan range (maxPan > 0).
                if (m_coast.maxPanX > 0.0 && preVX != 0.0 && m_coast.velX == 0.0)
                    edgeBounceX = std::clamp(-(preVX / sw) * 0.55, -0.9, 0.9);
                if (m_coast.maxPanY > 0.0 && preVY != 0.0 && m_coast.velY == 0.0)
                    edgeBounceY = std::clamp(-(preVY / sh) * 0.55, -0.9, 0.9);
                coastActive = m_coast.active;
                coastMovingX = coastActive && m_coast.velX != 0.0;
                coastMovingY = coastActive && m_coast.velY != 0.0;
            }
            targetZoomLog2 = m_zoomLog2;
            pinching = m_pinching;
            const bool scrolling = m_scrolling;
            goalZoomLog2 = pinching ? m_visualZoomLog2 : m_zoomLog2;
            targetPanX = (pinching || scrolling) ? m_visualPanX : m_panX;
            targetPanY = (pinching || scrolling) ? m_visualPanY : m_panY;
            videoSize = m_videoSize;

            if (resetNow) {
                renderZoomLog2 = 0.0;
                renderPanX = 0.0;
                renderPanY = 0.0;
                zoomVel = 0.0;
                panVelX = 0.0;
                panVelY = 0.0;
                grabZoomOffset = 0.0;
                grabPanOffsetX = 0.0;
                grabPanOffsetY = 0.0;
                wasPinching = false;
                animating = false;
                lastAnimNs = 0;
                lastMotionNs = 0;
                lastGoalZoom = 0.0;
                lastGoalPanX = 0.0;
                lastGoalPanY = 0.0;
                settledQuality = false;
            } else {
                const bool goalChanged = goalZoomLog2 != lastGoalZoom || targetPanX != lastGoalPanX
                        || targetPanY != lastGoalPanY;
                lastGoalZoom = goalZoomLog2;
                lastGoalPanX = targetPanX;
                lastGoalPanY = targetPanY;

                bool stillAnimating = false;
                if (pinching && !wasPinching) {
                    grabZoomOffset = renderZoomLog2 - goalZoomLog2;
                    grabPanOffsetX = renderPanX - targetPanX;
                    grabPanOffsetY = renderPanY - targetPanY;
                    if (std::abs(grabZoomOffset) < 1e-3)
                        grabZoomOffset = 0.0;
                    if (std::abs(grabPanOffsetX) < 5e-4)
                        grabPanOffsetX = 0.0;
                    if (std::abs(grabPanOffsetY) < 5e-4)
                        grabPanOffsetY = 0.0;
                }
                wasPinching = pinching;

                const double grabDecay = std::exp(-dt / 0.025);
                // Zoom: direct 1:1 while fingers are pinching (zero lag, exact focal anchor);
                // re-grabbing mid-spring smoothly decays the residual offset without popping.
                if (pinching) {
                    if (grabZoomOffset != 0.0) {
                        grabZoomOffset *= grabDecay;
                        if (std::abs(grabZoomOffset) < 5e-4)
                            grabZoomOffset = 0.0;
                        else
                            stillAnimating = true;
                    }
                    renderZoomLog2 = goalZoomLog2 + grabZoomOffset;
                    zoomVel = 0.0;
                } else {
                    grabZoomOffset = 0.0;
                    if (std::abs(renderZoomLog2 - goalZoomLog2) > 5e-4 || std::abs(zoomVel) > 1e-3) {
                        stepSpring(renderZoomLog2, zoomVel, goalZoomLog2, 28.0, 0.78, dt);
                        if (std::abs(renderZoomLog2 - goalZoomLog2) < 5e-4 && std::abs(zoomVel) < 1e-3) {
                            renderZoomLog2 = goalZoomLog2;
                            zoomVel = 0.0;
                        } else {
                            stillAnimating = true;
                        }
                    } else {
                        renderZoomLog2 = goalZoomLog2;
                        zoomVel = 0.0;
                    }
                }

                // Pan X/Y: direct 1:1 during active pinch, active 2-finger scroll (including
                // rubber-band overscroll), and coast; crisp elastic spring on release or edge hit.
                auto updatePanAxis = [&](double& pos, double& vel, double& grabOffset,
                                         double target, double kick, bool axisCoasting) {
                    vel += kick;
                    if (pinching) {
                        if (grabOffset != 0.0) {
                            grabOffset *= grabDecay;
                            if (std::abs(grabOffset) < 2e-4)
                                grabOffset = 0.0;
                            else
                                stillAnimating = true;
                        }
                        pos = target + grabOffset;
                        vel = 0.0;
                        return;
                    }
                    grabOffset = 0.0;
                    const bool coastDirect = axisCoasting && kick == 0.0 && vel == 0.0;
                    if (scrolling || coastDirect) {
                        pos = target;
                        vel = 0.0;
                        return;
                    }
                    if (std::abs(pos - target) > 2e-4 || std::abs(vel) > 5e-4) {
                        stepSpring(pos, vel, target, 26.0, 0.78, dt);
                        if (std::abs(pos - target) < 2e-4 && std::abs(vel) < 5e-4) {
                            pos = target;
                            vel = 0.0;
                        } else {
                            stillAnimating = true;
                        }
                    } else {
                        pos = target;
                        vel = 0.0;
                    }
                };
                updatePanAxis(renderPanX, panVelX, grabPanOffsetX, targetPanX, edgeBounceX, coastMovingX);
                updatePanAxis(renderPanY, panVelY, grabPanOffsetY, targetPanY, edgeBounceY, coastMovingY);

                animating = stillAnimating;
                const bool interactive = pinching || scrolling || coastActive || animating || goalChanged;
                if (interactive)
                    lastMotionNs = nowNs;
                settledQuality = (lastMotionNs == 0) || (nowNs >= lastMotionNs + kQualitySettleNs);
                lastAnimNs = (animating || coastActive) ? nowNs : 0;
            }
        }
        const uint64_t updateFlags = mpv_render_context_update(context);
        const base::Size size = m_surface->beginFrame();
        if (size.width() > 0 && size.height() > 0) {
            const bool zoomed = targetZoomLog2 > 1e-4 || std::abs(renderZoomLog2) > 1e-4 || animating;
            const bool justExitedZoom = wasZoomed && !zoomed;
            int fboState = -1;
            if (zoomed) {
                const int targetW = videoSize.width > 0 ? videoSize.width : size.width();
                const int targetH = videoSize.height > 0 ? videoSize.height : size.height();
                fboState = zoomGl.ensureFbo(targetW, targetH);
            } else {
                zoomGl.destroyFbo();
            }
            if (zoomed && fboState >= 0) {
                const bool vpResized = lastVpW > 0 && lastVpH > 0
                        && (size.width() != lastVpW || size.height() != lastVpH);
                if (vpResized) {
                    // Stay in fast 1-tap bilinear during window-edge drags so midFbo
                    // is not reallocated on every pixel step; FSR1 locks in after 80 ms.
                    lastMotionNs = tickNowNs;
                    settledQuality = false;
                }
                const bool renderMpv = fboState > 0 || (updateFlags & MPV_RENDER_UPDATE_FRAME);
                const bool viewChanged = renderZoomLog2 != lastRenderZoom || renderPanX != lastRenderPanX
                        || renderPanY != lastRenderPanY || size.width() != lastVpW || size.height() != lastVpH
                        || videoSize != lastVideoSize || settledQuality != lastSettledQuality;
                if (!renderMpv && !viewChanged)
                    continue;
                const uint64_t tDrawStart = debugZoom ? monotonicNs() : 0;
                uint64_t tAfterMpv = tDrawStart;
                if (renderMpv) {
                    mpv_opengl_fbo fbo{int(zoomGl.fbo), zoomGl.fboW, zoomGl.fboH, int(zoomGl.fboFormat)};
                    int flipY = 1;
                    int block = 0;
                    mpv_render_param render[] = {
                        {MPV_RENDER_PARAM_OPENGL_FBO, &fbo},
                        {MPV_RENDER_PARAM_FLIP_Y, &flipY},
                        {MPV_RENDER_PARAM_BLOCK_FOR_TARGET_TIME, &block},
                        {MPV_RENDER_PARAM_INVALID, nullptr},
                    };
                    mpv_render_context_render(context, render);
                    zoomGl.mipsValid = false;
                    if (debugZoom)
                        tAfterMpv = monotonicNs();
                }
                const bool usedFsr = zoomGl.drawQuad(size.width(), size.height(), videoSize,
                                                     renderZoomLog2, renderPanX, renderPanY, settledQuality);
                const uint64_t tAfterQuad = debugZoom ? monotonicNs() : 0;
                m_surface->endFrame();
                const uint64_t tAfterEnd = debugZoom ? monotonicNs() : 0;
                if (renderMpv)
                    mpv_render_context_report_swap(context);
                wasZoomed = true;
                lastSettledQuality = settledQuality;
                lastRenderZoom = renderZoomLog2;
                lastRenderPanX = renderPanX;
                lastRenderPanY = renderPanY;
                lastVpW = size.width();
                lastVpH = size.height();
                lastVideoSize = videoSize;
                if (debugZoom) {
                    const double drawMs = double(tAfterEnd - tDrawStart) * 1e-6;
                    const double mpvMs = renderMpv ? double(tAfterMpv - tDrawStart) * 1e-6 : 0.0;
                    const double quadMs = double(tAfterQuad - tAfterMpv) * 1e-6;
                    ++dbgFrames;
                    if (usedFsr)
                        ++dbgFsrFrames;
                    if (renderMpv)
                        ++dbgMpvFrames;
                    dbgSumDrawMs += drawMs;
                    dbgMaxDrawMs = std::max(dbgMaxDrawMs, drawMs);
                    dbgSumMpvMs += mpvMs;
                    dbgSumQuadMs += quadMs;
                }
            } else {
                const bool needDraw = (updateFlags & MPV_RENDER_UPDATE_FRAME) || resetNow || justExitedZoom
                        || size.width() != lastVpW || size.height() != lastVpH;
                if (!needDraw)
                    continue;
                mpv_opengl_fbo fbo{0, size.width(), size.height(), 0};
                int flipY = 1;
                int block = 0;
                mpv_render_param render[] = {
                    {MPV_RENDER_PARAM_OPENGL_FBO, &fbo},
                    {MPV_RENDER_PARAM_FLIP_Y, &flipY},
                    {MPV_RENDER_PARAM_BLOCK_FOR_TARGET_TIME, &block},
                    {MPV_RENDER_PARAM_INVALID, nullptr},
                };
                mpv_render_context_render(context, render);
                m_surface->endFrame();
                mpv_render_context_report_swap(context);
                wasZoomed = false;
                lastSettledQuality = false;
                lastRenderZoom = 0.0;
                lastRenderPanX = 0.0;
                lastRenderPanY = 0.0;
                lastVpW = size.width();
                lastVpH = size.height();
                lastVideoSize = videoSize;
            }
            // Paced by the compositor's frame callbacks; track observed refresh period.
            const uint64_t waitStartNs = debugZoom ? monotonicNs() : 0;
            const bool gotFrame = m_surface->waitForFrame(100);
            const uint64_t frameDoneNs = monotonicNs();
            if (gotFrame && prevFrameDoneNs > 0 && frameDoneNs > prevFrameDoneNs) {
                const uint64_t deltaNs = frameDoneNs - prevFrameDoneNs;
                if (deltaNs >= 4000000ull && deltaNs <= 35000000ull) {
                    const double obsSec = std::clamp(double(deltaNs) * 1e-9, 1.0 / 240.0, 1.0 / 30.0);
                    smoothRefreshSec = smoothRefreshSec * 0.8 + obsSec * 0.2;
                }
            }
            prevFrameDoneNs = gotFrame ? frameDoneNs : 0;
            if (debugZoom && dbgFrames > 0) {
                const double waitMs = double(frameDoneNs - waitStartNs) * 1e-6;
                dbgMaxWaitMs = std::max(dbgMaxWaitMs, waitMs);
                const double elapsedSec = double(frameDoneNs - dbgWindowStartNs) * 1e-9;
                if (elapsedSec >= 0.5) {
                    std::fprintf(stderr,
                                 "[zoom-dbg] fps=%.1f frames=%d (fsr=%d mpv=%d) zoom=%.2fx "
                                 "drawAvg=%.2fms drawMax=%.2fms mpvAvg=%.2fms quadAvg=%.2fms "
                                 "waitMax=%.2fms refresh=%.2fms\n",
                                 double(dbgFrames) / elapsedSec, dbgFrames, dbgFsrFrames, dbgMpvFrames,
                                 std::exp2(renderZoomLog2), dbgSumDrawMs / dbgFrames, dbgMaxDrawMs,
                                 dbgMpvFrames ? dbgSumMpvMs / dbgMpvFrames : 0.0, dbgSumQuadMs / dbgFrames,
                                 dbgMaxWaitMs, smoothRefreshSec * 1000.0);
                    std::fflush(stderr);
                    dbgWindowStartNs = frameDoneNs;
                    dbgFrames = dbgFsrFrames = dbgMpvFrames = 0;
                    dbgSumDrawMs = dbgMaxDrawMs = dbgSumMpvMs = dbgSumQuadMs = dbgMaxWaitMs = 0.0;
                }
            }
        }
    }
    zoomGl.destroy();
    releaseOutput(context);
    mpv_render_context_free(context);
    m_surface->doneCurrent();
}

// Freeing the context takes mpv's video output down, but an output in the
// middle of a file waits up to 200 ms for the frame it handed over last. An
// unloaded file takes it down while this thread still takes its frames.
void VideoSurface::releaseOutput(mpv_render_context* context)
{
    const char* stop[] = {"stop", nullptr};
    if (mpv_command(m_handle->mpv, stop) < 0)
        return;
    const auto deadline = std::chrono::steady_clock::now() + 1s;
    while (std::chrono::steady_clock::now() < deadline) {
        int configured = 0;
        if (mpv_get_property(m_handle->mpv, "vo-configured", MPV_FORMAT_FLAG, &configured) < 0 || !configured)
            return;
        {
            std::unique_lock lock(m_mutex);
            if (!m_wake.wait_for(lock, 5ms, [this] { return m_dirty; }))
                continue;
            m_dirty = false;
        }
        if (mpv_render_context_update(context) & MPV_RENDER_UPDATE_FRAME) {
            int skip = 1;
            mpv_render_param render[] = {
                {MPV_RENDER_PARAM_SKIP_RENDERING, &skip},
                {MPV_RENDER_PARAM_INVALID, nullptr},
            };
            mpv_render_context_render(context, render);
            mpv_render_context_report_swap(context);
        }
    }
}

VideoView::VideoView(MainWindow& owner)
    : m_owner(owner)
{
    setName("player");
}

VideoView::~VideoView() = default;

void VideoView::attach()
{
    if (m_surface || m_software)
        return;
    const ui::Application* application = ui::Application::instance();
    if (application && application->platform() == ui::Application::Platform::Wayland && window()) {
        auto surface = std::make_unique<VideoSurface>(m_owner.player(), window());
        if (surface->isValid()) {
            m_surface = std::move(surface);
            m_surface->onFailed = [this] {
                m_surface.reset();
                attachSoftware();
            };
            m_surface->setGeometry(windowRect());
            return;
        }
    }
    attachSoftware();
}

void VideoView::attachSoftware()
{
    m_software = std::make_unique<SoftwareVideo>(m_owner.player());
    m_frames = m_software->frameDue.connect([this] { requestPaint(); });
    m_software->ensureContext();
    requestPaint();
}

std::unique_ptr<VideoSurface> VideoView::takeSurface()
{
    if (m_surface)
        m_surface->onFailed = nullptr;
    return std::move(m_surface);
}

void VideoView::setTransform(double zoomLog2, double visualZoomLog2, double panX, double panY,
                             double visualPanX, double visualPanY,
                             bool pinching, bool scrolling, Player::Size videoSize,
                             const TouchpadZoom::Coast& coast)
{
    m_zoomed = zoomLog2 > 1e-4 || std::abs(visualZoomLog2) > 1e-4;
    if (m_surface)
        m_surface->setTransform(zoomLog2, visualZoomLog2, panX, panY, visualPanX, visualPanY,
                                pinching, scrolling, videoSize, coast);
}

bool VideoView::takeCoast(TouchpadZoom::Coast& out)
{
    return m_surface && m_surface->takeCoast(out);
}

void VideoView::resetTransform()
{
    m_zoomed = false;
    if (m_surface)
        m_surface->resetTransform();
}

RectF VideoView::windowRect() const
{
    const PointF origin = mapToWindow({0, 0});
    return {origin.x, origin.y, geometry().width, geometry().height};
}

void VideoView::layout()
{
    if (m_surface)
        m_surface->setGeometry(windowRect());
}

void VideoView::paint(Painter& painter)
{
    if (!m_software || !m_software->hasContext())
        return;
    const RectF rect = localRect();
    const int width = std::max(1, int(std::lround(rect.width * painter.scale())));
    const int height = std::max(1, int(std::lround(rect.height * painter.scale())));
    painter.drawImage(m_software->render(width, height), rect);
}
