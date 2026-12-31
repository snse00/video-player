// SPDX-FileCopyrightText: 2026 Reion Wong <reionwong@gmail.com>
// SPDX-License-Identifier: BSD-3-Clause

#include "zoomgl.h"

#include "base/logging.h"
#include "ui/subsurface.h"

#include <algorithm>
#include <cmath>

using cutefish::base::LogCategory;
using cutefish::base::LogLevel;
using cutefish::ui::Subsurface;

static const LogCategory cfZoomGl("cutefish.videoplayer.video", LogLevel::Warning);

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
// with highp float/int coordinates (safe beyond 16K) and FP16-safe thresholds.
static const char* kEasuFragmentShader = R"(#version 300 es
precision mediump float;
uniform sampler2D uTexture;
uniform highp vec2 uTexSize;
uniform highp ivec2 uMaxTexel;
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
    highp ivec2 p = ivec2(fpH);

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

// Pass 2: AMD FidelityFX FSR 1.0 RCAS-style safe contrast-adaptive sharpening (FP16-safe, highp ints).
static const char* kRcasFragmentShader = R"(#version 300 es
precision mediump float;
uniform sampler2D uTexture;
uniform highp ivec2 uQuadMin;
uniform highp ivec2 uQuadMax;
uniform float uSharpness;
out vec4 fragColor;

float fastLuma(vec3 c) {
    return c.b * 0.5 + (c.r * 0.5 + c.g);
}

vec3 fetchQuad(highp ivec2 coord) {
    return texelFetch(uTexture, clamp(coord, uQuadMin, uQuadMax), 0).rgb;
}

void main() {
    highp ivec2 sp = ivec2(gl_FragCoord.xy);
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

template<typename T>
static bool loadGlProc(T& fn, const char* name)
{
    fn = reinterpret_cast<T>(Subsurface::getProcAddress(name));
    return fn != nullptr;
}

GLuint ZoomGl::compile(GLenum type, const char* source, const char* label)
{
    const GLuint shader = m_createShader(type);
    m_shaderSource(shader, 1, &source, nullptr);
    m_compileShader(shader);
    GLint ok = 0;
    m_getShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char info[512]{};
        m_getShaderInfoLog(shader, sizeof(info) - 1, nullptr, info);
        CF_WARNING(cfZoomGl).printf("ZoomGl: %s shader compile failed: %s", label, info);
        m_deleteShader(shader);
        return 0;
    }
    return shader;
}

GLuint ZoomGl::linkProgramFrom(GLuint vs, const char* fsSource, const char* label)
{
    const GLuint fs = compile(GL_FRAGMENT_SHADER, fsSource, label);
    if (!fs)
        return 0;
    const GLuint prog = m_createProgram();
    m_attachShader(prog, vs);
    m_attachShader(prog, fs);
    m_linkProgram(prog);
    m_deleteShader(fs);
    GLint linked = 0;
    m_getProgramiv(prog, GL_LINK_STATUS, &linked);
    if (!linked) {
        char info[512]{};
        m_getProgramInfoLog(prog, sizeof(info) - 1, nullptr, info);
        CF_WARNING(cfZoomGl).printf("ZoomGl: %s program link failed: %s", label, info);
        m_deleteProgram(prog);
        return 0;
    }
    return prog;
}

bool ZoomGl::init()
{
    if (m_ready)
        return true;
    if (m_failed)
        return false;
    const bool ok = loadGlProc(m_getIntegerv, "glGetIntegerv")
            && loadGlProc(m_createShader, "glCreateShader")
            && loadGlProc(m_shaderSource, "glShaderSource")
            && loadGlProc(m_compileShader, "glCompileShader")
            && loadGlProc(m_getShaderiv, "glGetShaderiv")
            && loadGlProc(m_getShaderInfoLog, "glGetShaderInfoLog")
            && loadGlProc(m_deleteShader, "glDeleteShader")
            && loadGlProc(m_createProgram, "glCreateProgram")
            && loadGlProc(m_attachShader, "glAttachShader")
            && loadGlProc(m_linkProgram, "glLinkProgram")
            && loadGlProc(m_getProgramiv, "glGetProgramiv")
            && loadGlProc(m_getProgramInfoLog, "glGetProgramInfoLog")
            && loadGlProc(m_deleteProgram, "glDeleteProgram")
            && loadGlProc(m_useProgram, "glUseProgram")
            && loadGlProc(m_getUniformLocation, "glGetUniformLocation")
            && loadGlProc(m_uniform1f, "glUniform1f")
            && loadGlProc(m_uniform1i, "glUniform1i")
            && loadGlProc(m_uniform2f, "glUniform2f")
            && loadGlProc(m_uniform2i, "glUniform2i")
            && loadGlProc(m_uniform4f, "glUniform4f")
            && loadGlProc(m_genVertexArrays, "glGenVertexArrays")
            && loadGlProc(m_bindVertexArray, "glBindVertexArray")
            && loadGlProc(m_deleteVertexArrays, "glDeleteVertexArrays")
            && loadGlProc(m_genFramebuffers, "glGenFramebuffers")
            && loadGlProc(m_bindFramebuffer, "glBindFramebuffer")
            && loadGlProc(m_framebufferTexture2D, "glFramebufferTexture2D")
            && loadGlProc(m_checkFramebufferStatus, "glCheckFramebufferStatus")
            && loadGlProc(m_deleteFramebuffers, "glDeleteFramebuffers")
            && loadGlProc(m_genTextures, "glGenTextures")
            && loadGlProc(m_bindTexture, "glBindTexture")
            && loadGlProc(m_activeTexture, "glActiveTexture")
            && loadGlProc(m_texStorage2D, "glTexStorage2D")
            && loadGlProc(m_texParameteri, "glTexParameteri")
            && loadGlProc(m_generateMipmap, "glGenerateMipmap")
            && loadGlProc(m_deleteTextures, "glDeleteTextures")
            && loadGlProc(m_viewport, "glViewport")
            && loadGlProc(m_scissor, "glScissor")
            && loadGlProc(m_enable, "glEnable")
            && loadGlProc(m_disable, "glDisable")
            && loadGlProc(m_clearColor, "glClearColor")
            && loadGlProc(m_clear, "glClear")
            && loadGlProc(m_drawArrays, "glDrawArrays");
    if (!ok) {
        CF_WARNING(cfZoomGl) << "ZoomGl: missing required GL ES 3.0 entry points";
        m_failed = true;
        return false;
    }
    m_getIntegerv(GL_MAX_TEXTURE_SIZE, &m_maxTexSize);
    const GLuint quadVs = compile(GL_VERTEX_SHADER, kZoomVertexShader, "quad-vertex");
    const GLuint fullVs = compile(GL_VERTEX_SHADER, kFullscreenVertexShader, "fullscreen-vertex");
    if (!quadVs || !fullVs) {
        if (quadVs)
            m_deleteShader(quadVs);
        if (fullVs)
            m_deleteShader(fullVs);
        m_failed = true;
        return false;
    }
    m_downProgram = linkProgramFrom(quadVs, kDownFragmentShader, "down");
    m_easuProgram = linkProgramFrom(quadVs, kEasuFragmentShader, "easu");
    m_rcasProgram = linkProgramFrom(fullVs, kRcasFragmentShader, "rcas");
    m_deleteShader(quadVs);
    m_deleteShader(fullVs);
    if (!m_downProgram || !m_easuProgram || !m_rcasProgram) {
        destroy();
        m_failed = true;
        return false;
    }

    m_downDstRect = m_getUniformLocation(m_downProgram, "uDstRect");
    m_downBoxHalfStep = m_getUniformLocation(m_downProgram, "uBoxHalfStep");
    m_downLod = m_getUniformLocation(m_downProgram, "uLod");
    m_downMode = m_getUniformLocation(m_downProgram, "uDownMode");

    m_easuDstRect = m_getUniformLocation(m_easuProgram, "uDstRect");
    m_easuTexSize = m_getUniformLocation(m_easuProgram, "uTexSize");
    m_easuMaxTexel = m_getUniformLocation(m_easuProgram, "uMaxTexel");
    m_easuBlend = m_getUniformLocation(m_easuProgram, "uBlend");

    m_rcasQuadMin = m_getUniformLocation(m_rcasProgram, "uQuadMin");
    m_rcasQuadMax = m_getUniformLocation(m_rcasProgram, "uQuadMax");
    m_rcasSharpness = m_getUniformLocation(m_rcasProgram, "uSharpness");

    // Bind invariant sampler unit 0 once per program.
    m_useProgram(m_downProgram);
    m_uniform1i(m_getUniformLocation(m_downProgram, "uTexture"), 0);
    m_useProgram(m_easuProgram);
    m_uniform1i(m_getUniformLocation(m_easuProgram, "uTexture"), 0);
    m_useProgram(m_rcasProgram);
    m_uniform1i(m_getUniformLocation(m_rcasProgram, "uTexture"), 0);
    m_useProgram(0);

    m_genVertexArrays(1, &m_vao);
    m_ready = true;
    return true;
}

bool ZoomGl::allocateRenderTarget(GLuint& outFbo, GLuint& outTex, int w, int h,
                                  int levels, GLenum minFilter, GLenum internalFormat)
{
    if (outFbo) {
        m_deleteFramebuffers(1, &outFbo);
        outFbo = 0;
    }
    if (outTex) {
        m_deleteTextures(1, &outTex);
        outTex = 0;
    }
    m_activeTexture(GL_TEXTURE0);
    m_genTextures(1, &outTex);
    m_bindTexture(GL_TEXTURE_2D, outTex);
    m_texStorage2D(GL_TEXTURE_2D, levels, internalFormat, w, h);
    m_texParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, minFilter);
    m_texParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    m_texParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    m_texParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    m_genFramebuffers(1, &outFbo);
    m_bindFramebuffer(GL_FRAMEBUFFER, outFbo);
    m_framebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, outTex, 0);
    const bool complete = m_checkFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    m_bindFramebuffer(GL_FRAMEBUFFER, 0);
    m_bindTexture(GL_TEXTURE_2D, 0);
    if (!complete) {
        m_deleteFramebuffers(1, &outFbo);
        m_deleteTextures(1, &outTex);
        outFbo = 0;
        outTex = 0;
        return false;
    }
    return true;
}

bool ZoomGl::allocateTarget(int w, int h, GLenum internalFormat)
{
    const int levels = 1 + int(std::floor(std::log2(double(std::max(w, h)))));
    if (!allocateRenderTarget(m_fbo, m_tex, w, h, levels, GL_LINEAR_MIPMAP_LINEAR, internalFormat))
        return false;
    m_fboFormat = internalFormat;
    m_fboW = w;
    m_fboH = h;
    m_mipsValid = false;
    return true;
}

bool ZoomGl::ensureMidFbo(int vpW, int vpH)
{
    if (m_midFailed) {
        if (vpW == m_midFailW && vpH == m_midFailH)
            return false;
        // Retry once viewport size changes (e.g. after shrinking from an oversized monitor).
        m_midFailed = false;
    }
    if (m_midFbo && m_midW == vpW && m_midH == vpH)
        return true;
    const int cap = m_maxTexSize > 0 ? m_maxTexSize : kMaxFboDim;
    if (vpW <= cap && vpH <= cap
        && (allocateRenderTarget(m_midFbo, m_midTex, vpW, vpH, 1, GL_NEAREST, GL_RGB10_A2)
            || allocateRenderTarget(m_midFbo, m_midTex, vpW, vpH, 1, GL_NEAREST, GL_RGBA8))) {
        m_midW = vpW;
        m_midH = vpH;
        return true;
    }
    destroyMidFbo();
    m_midFailed = true;
    m_midFailW = vpW;
    m_midFailH = vpH;
    CF_WARNING(cfZoomGl) << "ZoomGl: intermediate RCAS FBO failed; falling back to single-pass EASU";
    return false;
}

int ZoomGl::ensureFbo(int reqW, int reqH)
{
    if (!init())
        return -1;
    const int cap = std::min(m_maxTexSize > 0 ? m_maxTexSize : kMaxFboDim, kMaxFboDim);
    int w = std::max(1, reqW);
    int h = std::max(1, reqH);
    if (w > cap || h > cap) {
        const double s = std::min(double(cap) / w, double(cap) / h);
        w = std::max(1, int(std::lround(w * s)));
        h = std::max(1, int(std::lround(h * s)));
    }
    if (m_fbo && m_fboW == w && m_fboH == h)
        return 0;
    destroyFbo();
    if (allocateTarget(w, h, GL_RGB10_A2) || allocateTarget(w, h, GL_RGBA8))
        return 1;
    destroyFbo();
    return -1;
}

void ZoomGl::destroyMidFbo()
{
    if (m_midFbo) {
        m_deleteFramebuffers(1, &m_midFbo);
        m_midFbo = 0;
    }
    if (m_midTex) {
        m_deleteTextures(1, &m_midTex);
        m_midTex = 0;
    }
    m_midW = 0;
    m_midH = 0;
}

void ZoomGl::destroyFbo()
{
    destroyMidFbo();
    if (m_fbo) {
        m_deleteFramebuffers(1, &m_fbo);
        m_fbo = 0;
    }
    if (m_tex) {
        m_deleteTextures(1, &m_tex);
        m_tex = 0;
    }
    m_fboFormat = 0;
    m_fboW = 0;
    m_fboH = 0;
    m_easuCachedW = 0;
    m_easuCachedH = 0;
    m_mipsValid = false;
    m_midFailed = false;
    m_midFailW = 0;
    m_midFailH = 0;
}

void ZoomGl::destroy()
{
    destroyFbo();
    if (m_vao) {
        m_deleteVertexArrays(1, &m_vao);
        m_vao = 0;
    }
    if (m_downProgram) {
        m_deleteProgram(m_downProgram);
        m_downProgram = 0;
    }
    if (m_easuProgram) {
        m_deleteProgram(m_easuProgram);
        m_easuProgram = 0;
    }
    if (m_rcasProgram) {
        m_deleteProgram(m_rcasProgram);
        m_rcasProgram = 0;
    }
    m_ready = false;
}

bool ZoomGl::drawQuad(const ZoomQuadLayout& layout, int vpW, int vpH)
{
    m_bindVertexArray(m_vao);
    m_activeTexture(GL_TEXTURE0);

    bool usedFsr = false;
    if (layout.mode == ZoomQuadLayout::Mode::FsrEasuRcas
        || layout.mode == ZoomQuadLayout::Mode::FsrEasuSingle) {
        usedFsr = true;
        const bool twoPass = layout.mode == ZoomQuadLayout::Mode::FsrEasuRcas && ensureMidFbo(vpW, vpH);
        m_bindFramebuffer(GL_FRAMEBUFFER, twoPass ? m_midFbo : 0);
        m_viewport(0, 0, vpW, vpH);
        if (!twoPass && layout.needsClear) {
            m_clearColor(0.0f, 0.0f, 0.0f, 1.0f);
            m_clear(GL_COLOR_BUFFER_BIT);
        }
        m_useProgram(m_easuProgram);
        m_bindTexture(GL_TEXTURE_2D, m_tex);
        m_uniform4f(m_easuDstRect, layout.x0, layout.yBot, layout.x1, layout.yTop);
        if (m_easuCachedW != m_fboW || m_easuCachedH != m_fboH) {
            m_uniform2f(m_easuTexSize, float(m_fboW), float(m_fboH));
            m_uniform2i(m_easuMaxTexel, m_fboW - 1, m_fboH - 1);
            m_easuCachedW = m_fboW;
            m_easuCachedH = m_fboH;
        }
        m_uniform1f(m_easuBlend, layout.easuBlend);
        m_drawArrays(GL_TRIANGLE_STRIP, 0, 4);

        if (twoPass) {
            m_bindFramebuffer(GL_FRAMEBUFFER, 0);
            m_viewport(0, 0, vpW, vpH);
            if (layout.needsClear) {
                m_clearColor(0.0f, 0.0f, 0.0f, 1.0f);
                m_clear(GL_COLOR_BUFFER_BIT);
            }
            m_enable(GL_SCISSOR_TEST);
            m_scissor(layout.qMinX, layout.qMinY,
                      layout.qMaxX - layout.qMinX + 1,
                      layout.qMaxY - layout.qMinY + 1);
            m_useProgram(m_rcasProgram);
            m_bindTexture(GL_TEXTURE_2D, m_midTex);
            m_uniform2i(m_rcasQuadMin, layout.qMinX, layout.qMinY);
            m_uniform2i(m_rcasQuadMax, layout.qMaxX, layout.qMaxY);
            m_uniform1f(m_rcasSharpness, layout.rcasSharpness);
            m_drawArrays(GL_TRIANGLE_STRIP, 0, 4);
            m_disable(GL_SCISSOR_TEST);
        }
    } else {
        if (layout.needsMipmaps && !m_mipsValid) {
            m_bindTexture(GL_TEXTURE_2D, m_tex);
            m_generateMipmap(GL_TEXTURE_2D);
            m_mipsValid = true;
        }
        m_bindFramebuffer(GL_FRAMEBUFFER, 0);
        m_viewport(0, 0, vpW, vpH);
        if (layout.needsClear) {
            m_clearColor(0.0f, 0.0f, 0.0f, 1.0f);
            m_clear(GL_COLOR_BUFFER_BIT);
        }
        m_useProgram(m_downProgram);
        m_bindTexture(GL_TEXTURE_2D, m_tex);
        m_uniform4f(m_downDstRect, layout.x0, layout.yBot, layout.x1, layout.yTop);
        m_uniform2f(m_downBoxHalfStep, layout.halfStepX, layout.halfStepY);
        m_uniform1f(m_downLod, layout.lod);
        m_uniform1i(m_downMode, layout.mode == ZoomQuadLayout::Mode::MipDownBox4 ? 1 : 0);
        m_drawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }

    m_bindVertexArray(0);
    m_bindTexture(GL_TEXTURE_2D, 0);
    m_useProgram(0);
    return usedFsr;
}
