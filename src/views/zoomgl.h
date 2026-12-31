// SPDX-FileCopyrightText: 2026 Reion Wong <reionwong@gmail.com>
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include "zoomengine.h"

#include <GLES3/gl3.h>

// Thin OpenGL ES 3.0 executor driven exclusively by ZoomQuadLayout.
// Allocates an immutable GL_RGB10_A2 (GL_RGBA8 fallback) source FBO with full
// mipmap chain lazily while zoomed > 1x, and a viewport-sized intermediate FBO
// lazily for settled 2-pass AMD FSR1 (EASU -> RCAS). Both are destroyed upon
// returning to 1x so normal playback has 0 B extra RAM/VRAM overhead.
struct ZoomGl
{
    static constexpr int kMaxFboDim = 4096;

    GLuint fbo() const { return m_fbo; }
    GLenum fboFormat() const { return m_fboFormat; }
    int fboWidth() const { return m_fboW; }
    int fboHeight() const { return m_fboH; }
    bool midFboAvailable(int vpW, int vpH) const
    {
        return !m_midFailed || vpW != m_midFailW || vpH != m_midFailH;
    }

    void markSourceDirty() { m_mipsValid = false; }

    // Returns 1 if newly allocated (caller must render mpv into fbo immediately),
    // 0 if already valid, -1 on failure.
    int ensureFbo(int reqW, int reqH);

    // Executes the layout calculated by ZoomQuadLayout::compute().
    // Returns true if FSR1 EASU (1- or 2-pass) executed.
    bool drawQuad(const ZoomQuadLayout& layout, int vpW, int vpH);

    void destroyFbo();
    void destroy();

private:
    bool init();
    GLuint compile(GLenum type, const char* source, const char* label);
    GLuint linkProgramFrom(GLuint vs, const char* fsSource, const char* label);
    bool allocateRenderTarget(GLuint& outFbo, GLuint& outTex, int w, int h,
                              int levels, GLenum minFilter, GLenum internalFormat);
    bool allocateTarget(int w, int h, GLenum internalFormat);
    bool ensureMidFbo(int vpW, int vpH);
    void destroyMidFbo();

    PFNGLGETINTEGERVPROC m_getIntegerv = nullptr;
    PFNGLCREATESHADERPROC m_createShader = nullptr;
    PFNGLSHADERSOURCEPROC m_shaderSource = nullptr;
    PFNGLCOMPILESHADERPROC m_compileShader = nullptr;
    PFNGLGETSHADERIVPROC m_getShaderiv = nullptr;
    PFNGLGETSHADERINFOLOGPROC m_getShaderInfoLog = nullptr;
    PFNGLDELETESHADERPROC m_deleteShader = nullptr;
    PFNGLCREATEPROGRAMPROC m_createProgram = nullptr;
    PFNGLATTACHSHADERPROC m_attachShader = nullptr;
    PFNGLLINKPROGRAMPROC m_linkProgram = nullptr;
    PFNGLGETPROGRAMIVPROC m_getProgramiv = nullptr;
    PFNGLGETPROGRAMINFOLOGPROC m_getProgramInfoLog = nullptr;
    PFNGLDELETEPROGRAMPROC m_deleteProgram = nullptr;
    PFNGLUSEPROGRAMPROC m_useProgram = nullptr;
    PFNGLGETUNIFORMLOCATIONPROC m_getUniformLocation = nullptr;
    PFNGLUNIFORM1FPROC m_uniform1f = nullptr;
    PFNGLUNIFORM1IPROC m_uniform1i = nullptr;
    PFNGLUNIFORM2FPROC m_uniform2f = nullptr;
    PFNGLUNIFORM2IPROC m_uniform2i = nullptr;
    PFNGLUNIFORM4FPROC m_uniform4f = nullptr;
    PFNGLGENVERTEXARRAYSPROC m_genVertexArrays = nullptr;
    PFNGLBINDVERTEXARRAYPROC m_bindVertexArray = nullptr;
    PFNGLDELETEVERTEXARRAYSPROC m_deleteVertexArrays = nullptr;
    PFNGLGENFRAMEBUFFERSPROC m_genFramebuffers = nullptr;
    PFNGLBINDFRAMEBUFFERPROC m_bindFramebuffer = nullptr;
    PFNGLFRAMEBUFFERTEXTURE2DPROC m_framebufferTexture2D = nullptr;
    PFNGLCHECKFRAMEBUFFERSTATUSPROC m_checkFramebufferStatus = nullptr;
    PFNGLDELETEFRAMEBUFFERSPROC m_deleteFramebuffers = nullptr;
    PFNGLGENTEXTURESPROC m_genTextures = nullptr;
    PFNGLBINDTEXTUREPROC m_bindTexture = nullptr;
    PFNGLACTIVETEXTUREPROC m_activeTexture = nullptr;
    PFNGLTEXSTORAGE2DPROC m_texStorage2D = nullptr;
    PFNGLTEXPARAMETERIPROC m_texParameteri = nullptr;
    PFNGLGENERATEMIPMAPPROC m_generateMipmap = nullptr;
    PFNGLDELETETEXTURESPROC m_deleteTextures = nullptr;
    PFNGLVIEWPORTPROC m_viewport = nullptr;
    PFNGLSCISSORPROC m_scissor = nullptr;
    PFNGLENABLEPROC m_enable = nullptr;
    PFNGLDISABLEPROC m_disable = nullptr;
    PFNGLCLEARCOLORPROC m_clearColor = nullptr;
    PFNGLCLEARPROC m_clear = nullptr;
    PFNGLDRAWARRAYSPROC m_drawArrays = nullptr;

    GLuint m_downProgram = 0;
    GLuint m_easuProgram = 0;
    GLuint m_rcasProgram = 0;
    GLuint m_vao = 0;

    GLuint m_fbo = 0;
    GLuint m_tex = 0;
    GLenum m_fboFormat = 0;
    int m_fboW = 0;
    int m_fboH = 0;
    bool m_mipsValid = false;

    GLuint m_midFbo = 0;
    GLuint m_midTex = 0;
    int m_midW = 0;
    int m_midH = 0;
    bool m_midFailed = false;
    int m_midFailW = 0;
    int m_midFailH = 0;

    GLint m_downDstRect = -1;
    GLint m_downBoxHalfStep = -1;
    GLint m_downLod = -1;
    GLint m_downMode = -1;

    GLint m_easuDstRect = -1;
    GLint m_easuTexSize = -1;
    GLint m_easuMaxTexel = -1;
    GLint m_easuBlend = -1;
    int m_easuCachedW = 0;
    int m_easuCachedH = 0;

    GLint m_rcasQuadMin = -1;
    GLint m_rcasQuadMax = -1;
    GLint m_rcasSharpness = -1;

    int m_maxTexSize = 0;
    bool m_ready = false;
    bool m_failed = false;
};
