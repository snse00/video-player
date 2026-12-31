// SPDX-FileCopyrightText: 2026 Reion Wong <reionwong@gmail.com>
// SPDX-License-Identifier: BSD-3-Clause

#include "videoview.h"
#include "mainwindow.h"
#include "mpvhandle.h"
#include "player.h"
#include "softwarevideo.h"
#include "zoomgl.h"

#include "base/logging.h"
#include "ui/application.h"
#include "ui/painter.h"
#include "ui/subsurface.h"
#include "ui/window.h"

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

uint64_t VideoSurface::postZoomCommand(const ZoomCommand& cmd)
{
    const uint64_t seq = m_zoomQueue.push(cmd);
    {
        std::lock_guard lock(m_mutex);
        m_zoomDirty = true;
    }
    m_wake.notify_one();
    return seq;
}

ZoomSnapshot VideoSurface::zoomSnapshot() const
{
    return ZoomSnapshot::unpack(m_snapshot.load(std::memory_order_acquire));
}

void VideoSurface::notifyOsd(int tenths)
{
    // Seq-cst Dekker handshake with repostOsd() prevents lost wakeups on all CPUs.
    m_osdTenths.store(tenths, std::memory_order_seq_cst);
    if (!m_osdPosted.exchange(true, std::memory_order_seq_cst))
        repostOsd();
}

void VideoSurface::clearOsd()
{
    m_osdTenths.store(-1, std::memory_order_seq_cst);
}

void VideoSurface::repostOsd()
{
    m_handle->post([weak = m_selfWeak] {
        if (!weak)
            return;
        const int tenths = weak->m_osdTenths.exchange(-1, std::memory_order_seq_cst);
        if (tenths >= 0) {
            const std::function<void(int)> cb = weak->onZoomOsd;
            if (cb)
                cb(tenths);
        }
        weak->m_osdPosted.store(false, std::memory_order_seq_cst);
        if (weak->m_osdTenths.load(std::memory_order_seq_cst) >= 0
            && !weak->m_osdPosted.exchange(true, std::memory_order_seq_cst)) {
            weak->repostOsd();
        }
    });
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
                self->m_wake.notify_one();
            },
            this);
    m_contextReady = true;
    // Files load once the output can draw.
    m_handle->post([player = m_playerWeak] {
        if (player)
            player->setRenderReady();
    });

    ZoomEngine engine;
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
    uint64_t prevFrameDoneNs = 0;

    double lastRenderZoom = 0.0;
    double lastRenderPanX = 0.0;
    double lastRenderPanY = 0.0;
    int lastVpW = 0;
    int lastVpH = 0;
    Player::Size lastVideoSize;
    bool pendingResetDraw = false;
    bool pendingExitDraw = false;
    bool waitSettle = true;

    for (;;) {
        {
            std::unique_lock lock(m_mutex);
            for (;;) {
                const bool pendingWork = m_stopping || m_dirty || m_zoomDirty || engine.needsContinuousTicks();
                if (pendingWork)
                    break;
                const int64_t waitNs = waitSettle ? engine.settleWaitNs(monotonicNs()) : -1;
                if (waitNs == 0)
                    break;
                if (waitNs > 0)
                    m_wake.wait_for(lock, std::chrono::nanoseconds(waitNs));
                else
                    m_wake.wait(lock);
            }
            if (m_stopping)
                break;
            m_dirty = false;
            m_zoomDirty = false;
            waitSettle = true;
        }

        m_zoomQueue.drain([&](const ZoomCommand& cmd) { engine.apply(cmd); });
        const uint64_t updateFlags = mpv_render_context_update(context);
        const base::Size size = m_surface->beginFrame();
        const uint64_t nowNs = monotonicNs();
        const ZoomEngine::TickResult tick = engine.step(nowNs, size.width(), size.height());
        m_snapshot.store(engine.snapshot().pack(), std::memory_order_release);
        if (tick.resetNow) {
            clearOsd();
            pendingResetDraw = true;
        } else if (tick.showZoomOsd) {
            notifyOsd(tick.displayTenths);
        }
        if (tick.exitedZoom)
            pendingExitDraw = true;

        if (size.width() <= 0 || size.height() <= 0) {
            waitSettle = false;
            continue;
        }

        const Player::Size videoSize = engine.videoSize();
        int fboState = -1;
        if (tick.zoomed) {
            const int targetW = videoSize.width > 0 ? videoSize.width : size.width();
            const int targetH = videoSize.height > 0 ? videoSize.height : size.height();
            fboState = zoomGl.ensureFbo(targetW, targetH);
        } else {
            zoomGl.destroyFbo();
        }

        if (tick.zoomed && fboState >= 0) {
            const bool renderMpv = fboState > 0 || (updateFlags & MPV_RENDER_UPDATE_FRAME);
            const bool viewChanged = tick.renderZoomLog2 != lastRenderZoom
                    || tick.renderPanX != lastRenderPanX || tick.renderPanY != lastRenderPanY
                    || size.width() != lastVpW || size.height() != lastVpH
                    || videoSize != lastVideoSize
                    || tick.qualitySettled != engine.lastSettledQuality();
            if (!renderMpv && !viewChanged)
                continue;
            const uint64_t tDrawStart = debugZoom ? monotonicNs() : 0;
            uint64_t tAfterMpv = tDrawStart;
            if (renderMpv) {
                mpv_opengl_fbo fbo{int(zoomGl.fbo()), zoomGl.fboWidth(), zoomGl.fboHeight(),
                                   int(zoomGl.fboFormat())};
                int flipY = 1;
                int block = 0;
                mpv_render_param render[] = {
                    {MPV_RENDER_PARAM_OPENGL_FBO, &fbo},
                    {MPV_RENDER_PARAM_FLIP_Y, &flipY},
                    {MPV_RENDER_PARAM_BLOCK_FOR_TARGET_TIME, &block},
                    {MPV_RENDER_PARAM_INVALID, nullptr},
                };
                mpv_render_context_render(context, render);
                zoomGl.markSourceDirty();
                if (debugZoom)
                    tAfterMpv = monotonicNs();
            }
            const ZoomQuadLayout layout = ZoomQuadLayout::compute(
                    size.width(), size.height(), zoomGl.fboWidth(), zoomGl.fboHeight(),
                    videoSize, tick.renderZoomLog2, tick.renderPanX, tick.renderPanY,
                    tick.qualitySettled, zoomGl.midFboAvailable(size.width(), size.height()));
            const bool usedFsr = zoomGl.drawQuad(layout, size.width(), size.height());
            const uint64_t tAfterQuad = debugZoom ? monotonicNs() : 0;
            m_surface->endFrame();
            const uint64_t tAfterEnd = debugZoom ? monotonicNs() : 0;
            if (renderMpv)
                mpv_render_context_report_swap(context);

            engine.markDrawn(true, tick.qualitySettled, size.width(), size.height());
            pendingResetDraw = false;
            pendingExitDraw = false;
            lastRenderZoom = tick.renderZoomLog2;
            lastRenderPanX = tick.renderPanX;
            lastRenderPanY = tick.renderPanY;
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
            const bool needDraw = (updateFlags & MPV_RENDER_UPDATE_FRAME) || pendingResetDraw
                    || pendingExitDraw || size.width() != lastVpW || size.height() != lastVpH;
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

            engine.markDrawn(false, false, size.width(), size.height());
            pendingResetDraw = false;
            pendingExitDraw = false;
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
        if (gotFrame && prevFrameDoneNs > 0 && frameDoneNs > prevFrameDoneNs)
            engine.observeFrameInterval(frameDoneNs - prevFrameDoneNs);
        prevFrameDoneNs = gotFrame ? frameDoneNs : 0;
        if (debugZoom && dbgFrames > 0) {
            const double waitMs = double(frameDoneNs - waitStartNs) * 1e-6;
            dbgMaxWaitMs = std::max(dbgMaxWaitMs, waitMs);
            const double elapsedSec = double(frameDoneNs - dbgWindowStartNs) * 1e-9;
            if (elapsedSec >= 0.5) {
                const VsyncClock& clk = engine.clock();
                std::fprintf(stderr,
                             "[zoom-dbg] fps=%.1f frames=%d (fsr=%d mpv=%d) zoom=%.2fx "
                             "drawAvg=%.2fms drawMax=%.2fms mpvAvg=%.2fms quadAvg=%.2fms "
                             "waitMax=%.2fms refresh=%.2fms jitter=%.2f vrr=%d coalesced=%llu\n",
                             double(dbgFrames) / elapsedSec, dbgFrames, dbgFsrFrames, dbgMpvFrames,
                             std::exp2(tick.renderZoomLog2), dbgSumDrawMs / dbgFrames, dbgMaxDrawMs,
                             dbgMpvFrames ? dbgSumMpvMs / dbgMpvFrames : 0.0, dbgSumQuadMs / dbgFrames,
                             dbgMaxWaitMs, clk.refreshSec() * 1000.0, clk.jitterRatio(),
                             clk.isVrrFallback() ? 1 : 0,
                             static_cast<unsigned long long>(m_zoomQueue.coalescedCount()));
                std::fflush(stderr);
                dbgWindowStartNs = frameDoneNs;
                dbgFrames = dbgFsrFrames = dbgMpvFrames = 0;
                dbgSumDrawMs = dbgMaxDrawMs = dbgSumMpvMs = dbgSumQuadMs = dbgMaxWaitMs = 0.0;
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
            m_surface->onZoomOsd = [this](int tenths) {
                if (onZoomOsd)
                    onZoomOsd(tenths);
            };
            m_surface->onFailed = [this] {
                const uint64_t lastSeq = m_surface->zoomSnapshot().lastDrainedSeq;
                m_fallbackSeq = std::max(m_fallbackSeq, lastSeq + 1);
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
    if (m_surface) {
        m_surface->onFailed = nullptr;
        m_surface->onZoomOsd = nullptr;
    }
    return std::move(m_surface);
}

uint64_t VideoView::postZoomCommand(const ZoomCommand& cmd)
{
    if (m_surface)
        return m_surface->postZoomCommand(cmd);

    ZoomCommand stamped = cmd;
    stamped.seq = m_fallbackSeq++;
    m_fallbackEngine.apply(stamped);
    const int vpW = std::max(0, int(std::lround(geometry().width)));
    const int vpH = std::max(0, int(std::lround(geometry().height)));
    const ZoomEngine::TickResult tick = m_fallbackEngine.step(monotonicNs(), vpW, vpH);
    m_fallbackEngine.markDrawn(tick.zoomed, tick.qualitySettled, vpW, vpH);
    if (tick.resetNow)
        m_owner.player().setVideoTransform(0.0, 0.0, 0.0);
    else if (tick.zoomed || tick.exitedZoom)
        m_owner.player().setVideoTransform(tick.renderZoomLog2, tick.renderPanX, tick.renderPanY);
    if (tick.showZoomOsd && onZoomOsd)
        onZoomOsd(tick.displayTenths);
    return stamped.seq;
}

ZoomSnapshot VideoView::zoomSnapshot() const
{
    return m_surface ? m_surface->zoomSnapshot() : m_fallbackEngine.snapshot();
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
