// SPDX-FileCopyrightText: 2026 Reion Wong <reionwong@gmail.com>
// SPDX-License-Identifier: BSD-3-Clause

#include "zoomengine.h"

#include <algorithm>
#include <cmath>

static float smoothStep(float edge0, float edge1, float x)
{
    const float t = std::clamp((x - edge0) / (edge1 - edge0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

static bool isLifecycleCommand(ZoomCommand::Type type, bool flag)
{
    switch (type) {
    case ZoomCommand::Type::PinchBegin:
    case ZoomCommand::Type::PinchEnd:
    case ZoomCommand::Type::SetGeometry:
    case ZoomCommand::Type::FinishPinch:
    case ZoomCommand::Type::Reset:
        return true;
    case ZoomCommand::Type::Scroll:
        return flag; // stop event ends a gesture
    case ZoomCommand::Type::PinchUpdate:
        return false;
    }
    return true;
}

uint64_t ZoomSnapshot::pack() const
{
    const uint64_t t = uint64_t(std::clamp(displayTenths, 10, 80)) & 0xFFull;
    const uint64_t flags = (zoomed ? (1ull << 8) : 0ull)
            | (pinching ? (1ull << 9) : 0ull)
            | (scrolling ? (1ull << 10) : 0ull)
            | (coasting ? (1ull << 11) : 0ull);
    return t | flags | (lastDrainedSeq << 12);
}

ZoomSnapshot ZoomSnapshot::unpack(uint64_t bits)
{
    ZoomSnapshot s;
    s.displayTenths = int(bits & 0xFFull);
    s.zoomed = (bits & (1ull << 8)) != 0;
    s.pinching = (bits & (1ull << 9)) != 0;
    s.scrolling = (bits & (1ull << 10)) != 0;
    s.coasting = (bits & (1ull << 11)) != 0;
    s.lastDrainedSeq = bits >> 12;
    return s;
}

bool ZoomCommandRing::tryWriteRaw(size_t& tail, size_t free, const ZoomCommand& cmd)
{
    if (free == 0)
        return false;
    m_slots[tail & kMask] = cmd;
    ++tail;
    m_tail.store(tail, std::memory_order_release);
    return true;
}

uint64_t ZoomCommandRing::push(ZoomCommand cmd)
{
    cmd.seq = m_nextSeq++;
    const size_t head = m_head.load(std::memory_order_acquire);
    size_t tail = m_tail.load(std::memory_order_relaxed);
    size_t free = kCapacity - (tail - head);

    // Clear stale overflow accumulators at gesture boundaries so pre-pinch
    // scroll or pinch deltas can never leak into a later gesture.
    if (cmd.type == ZoomCommand::Type::PinchBegin
        || cmd.type == ZoomCommand::Type::FinishPinch
        || cmd.type == ZoomCommand::Type::Reset) {
        m_hasPendingPinch = false;
        m_pendingPinchDx = 0.0;
        m_pendingPinchDy = 0.0;
        m_hasDroppedScroll = false;
        m_droppedScrollX = 0.0;
        m_droppedScrollY = 0.0;
    }

    if (cmd.type == ZoomCommand::Type::PinchUpdate) {
        if (free <= kReservedLifecycle) {
            if (std::isfinite(cmd.c) && cmd.c > 0.0)
                m_pendingPinchScale = cmd.c;
            if (std::isfinite(cmd.a))
                m_pendingPinchDx += cmd.a;
            if (std::isfinite(cmd.b))
                m_pendingPinchDy += cmd.b;
            m_hasPendingPinch = true;
            m_coalescedCount.fetch_add(1, std::memory_order_relaxed);
            return cmd.seq;
        }
        if (m_hasPendingPinch) {
            if (std::isfinite(cmd.a))
                cmd.a += m_pendingPinchDx;
            else
                cmd.a = m_pendingPinchDx;
            if (std::isfinite(cmd.b))
                cmd.b += m_pendingPinchDy;
            else
                cmd.b = m_pendingPinchDy;
            m_hasPendingPinch = false;
            m_pendingPinchDx = 0.0;
            m_pendingPinchDy = 0.0;
        }
        tryWriteRaw(tail, free, cmd);
        return cmd.seq;
    }

    if (cmd.type == ZoomCommand::Type::Scroll && !cmd.flag) {
        if (free <= kReservedLifecycle) {
            if (std::isfinite(cmd.a))
                m_droppedScrollX += cmd.a;
            if (std::isfinite(cmd.b))
                m_droppedScrollY += cmd.b;
            m_hasDroppedScroll = true;
            m_coalescedCount.fetch_add(1, std::memory_order_relaxed);
            return cmd.seq;
        }
        if (m_hasDroppedScroll) {
            if (std::isfinite(cmd.a))
                cmd.a += m_droppedScrollX;
            else
                cmd.a = m_droppedScrollX;
            if (std::isfinite(cmd.b))
                cmd.b += m_droppedScrollY;
            else
                cmd.b = m_droppedScrollY;
            m_hasDroppedScroll = false;
            m_droppedScrollX = 0.0;
            m_droppedScrollY = 0.0;
        }
        tryWriteRaw(tail, free, cmd);
        return cmd.seq;
    }

    // Flush any coalesced update before its matching end/stop when headroom allows.
    if (cmd.type == ZoomCommand::Type::PinchEnd && m_hasPendingPinch) {
        if (free > 1) {
            ZoomCommand flush = ZoomCommand::pinchUpdate({m_pendingPinchDx, m_pendingPinchDy},
                                                         m_pendingPinchScale);
            flush.seq = cmd.seq;
            cmd.seq = m_nextSeq++;
            tryWriteRaw(tail, free, flush);
            --free;
        }
        m_hasPendingPinch = false;
        m_pendingPinchDx = 0.0;
        m_pendingPinchDy = 0.0;
    } else if (cmd.type == ZoomCommand::Type::Scroll && cmd.flag && m_hasDroppedScroll) {
        if (free > 1) {
            ZoomCommand flush = ZoomCommand::scroll(m_droppedScrollX, m_droppedScrollY, false, cmd.timeMs);
            flush.seq = cmd.seq;
            cmd.seq = m_nextSeq++;
            tryWriteRaw(tail, free, flush);
            --free;
        }
        m_hasDroppedScroll = false;
        m_droppedScrollX = 0.0;
        m_droppedScrollY = 0.0;
    }

    if (isLifecycleCommand(cmd.type, cmd.flag)) {
        if (tryWriteRaw(tail, free, cmd))
            return cmd.seq;
        // Extreme stall (> 4 consecutive lifecycle commands with no drain): preserve
        // Reset and FinishPinch atomically so critical state can never be lost.
        m_coalescedCount.fetch_add(1, std::memory_order_relaxed);
        if (cmd.type == ZoomCommand::Type::Reset)
            m_resetSeq.store(cmd.seq, std::memory_order_release);
        else if (cmd.type == ZoomCommand::Type::FinishPinch)
            m_finishSeq.store(cmd.seq, std::memory_order_release);
        return cmd.seq;
    }

    return cmd.seq;
}

void VsyncClock::observeFrameInterval(uint64_t deltaNs)
{
    // Cover 20 Hz projectors through 500 Hz displays; ignore idle pauses.
    if (deltaNs < 2000000ull || deltaNs > 50000000ull)
        return;
    const double obs = std::clamp(double(deltaNs) * 1e-9, kMinRefreshSec, kMaxRefreshSec);
    const double diff = std::abs(obs - m_refreshSec);
    if (diff > 0.35 * m_refreshSec) {
        // 4 consecutive shifted frames indicate a monitor refresh-rate switch
        // (e.g. 60 Hz laptop -> 144/240 Hz external display), not VRR jitter.
        if (++m_shiftCount >= 4) {
            m_refreshSec = obs;
            m_jitterSec = 0.0;
            m_shiftCount = 0;
        }
        return;
    }
    m_shiftCount = 0;
    m_refreshSec = m_refreshSec * 0.8 + obs * 0.2;
    m_jitterSec = m_jitterSec * 0.8 + std::abs(obs - m_refreshSec) * 0.2;
}

double VsyncClock::computeDt(uint64_t nowNs)
{
    if (m_lastAnimNs == 0 || nowNs <= m_lastAnimNs) {
        m_lastAnimNs = nowNs;
        return m_refreshSec;
    }
    const double rawDt = double(nowNs - m_lastAnimNs) * 1e-9;
    if (!isVrrFallback() && rawDt >= 0.55 * m_refreshSec && rawDt <= 3.5 * m_refreshSec) {
        const double steps = std::clamp(std::round(rawDt / m_refreshSec), 1.0, 3.0);
        const double dt = steps * m_refreshSec;
        const uint64_t advanceNs = uint64_t(dt * 1e9);
        const uint64_t nextAnchor = m_lastAnimNs + advanceNs;
        const double driftSec = std::abs(double(int64_t(nowNs - nextAnchor)) * 1e-9);
        m_lastAnimNs = driftSec > 1.5 * m_refreshSec ? nowNs : nextAnchor;
        return dt;
    }
    m_lastAnimNs = nowNs;
    return std::clamp(rawDt, 0.001, 0.05);
}

ZoomQuadLayout ZoomQuadLayout::compute(int vpW, int vpH, int fboW, int fboH,
                                       Player::Size videoSize, double zoomLog2,
                                       double panX, double panY,
                                       bool settledQuality, bool midFboAvailable)
{
    ZoomQuadLayout out;
    if (vpW <= 0 || vpH <= 0 || fboW <= 0 || fboH <= 0)
        return out;

    const double vw = videoSize.width > 0 ? double(videoSize.width) : double(fboW);
    const double vh = videoSize.height > 0 ? double(videoSize.height) : double(fboH);
    const double fit = std::min(double(vpW) / vw, double(vpH) / vh);
    const double scale = std::exp2(zoomLog2);
    const double scaledW = vw * fit * scale;
    const double scaledH = vh * fit * scale;
    const double leftPx = (double(vpW) - scaledW) * 0.5 + panX * scaledW;
    const double topPx = (double(vpH) - scaledH) * 0.5 + panY * scaledH;

    out.x0 = float(2.0 * (leftPx / vpW) - 1.0);
    out.x1 = float(2.0 * ((leftPx + scaledW) / vpW) - 1.0);
    out.yTop = float(1.0 - 2.0 * (topPx / vpH));
    out.yBot = float(1.0 - 2.0 * ((topPx + scaledH) / vpH));
    out.needsClear = out.x0 > -1.0f || out.x1 < 1.0f || out.yBot > -1.0f || out.yTop < 1.0f;

    const float invW = 1.0f / float(fboW);
    const float invH = 1.0f / float(fboH);
    const float tpx = float(double(fboW) / std::max(scaledW, 1.0));
    const float tpy = float(double(fboH) / std::max(scaledH, 1.0));
    out.ratio = std::max(tpx, tpy);

    if (settledQuality && out.ratio < 0.98f) {
        const float blend = smoothStep(0.98f, 0.78f, out.ratio);
        if (blend >= 0.02f) {
            const float taper = smoothStep(0.286f, 0.125f, out.ratio);
            const float sharpnessStops = 0.25f + 0.85f * taper;
            out.easuBlend = blend;
            out.rcasSharpness = blend * std::exp2(-sharpnessStops);

            const double glBot = double(vpH) - (topPx + scaledH);
            const double glTop = double(vpH) - topPx;
            out.qMinX = std::clamp(int(std::ceil(leftPx - 0.5)), 0, vpW - 1);
            out.qMaxX = std::clamp(int(std::floor(leftPx + scaledW - 0.5)), out.qMinX, vpW - 1);
            out.qMinY = std::clamp(int(std::ceil(glBot - 0.5)), 0, vpH - 1);
            out.qMaxY = std::clamp(int(std::floor(glTop - 0.5)), out.qMinY, vpH - 1);

            const bool useTwoPass = midFboAvailable && out.rcasSharpness >= 0.01f;
            out.mode = useTwoPass ? Mode::FsrEasuRcas : Mode::FsrEasuSingle;
            return out;
        }
    }

    const bool useMipDown = out.ratio > 1.08f;
    out.needsMipmaps = useMipDown;
    out.lod = useMipDown ? std::max(std::log2(out.ratio) - 1.0f, 0.0f) : 0.0f;
    if (settledQuality && useMipDown) {
        out.mode = Mode::MipDownBox4;
        out.halfStepX = std::min(std::max(tpx - 1.0f, 0.0f) * 0.5f, tpx * 0.25f) * invW;
        out.halfStepY = std::min(std::max(tpy - 1.0f, 0.0f) * 0.5f, tpy * 0.25f) * invH;
    } else {
        out.mode = useMipDown ? Mode::MipDown1Tap : Mode::Bilinear;
    }
    return out;
}

void ZoomEngine::stepSpring(double& pos, double& vel, double target, double omega, double zeta, double dt)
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

bool ZoomEngine::apply(const ZoomCommand& cmd)
{
    if (cmd.seq > m_lastDrainedSeq)
        m_lastDrainedSeq = cmd.seq;

    switch (cmd.type) {
    case ZoomCommand::Type::PinchBegin: {
        cutefish::ui::GestureEvent g;
        g.type = cutefish::ui::GestureEvent::Type::PinchBegin;
        if (m_zoom.handleGesture(g, {cmd.a, cmd.b}).consumed) {
            // Capture residual spring offset at the exact moment of re-grab, before
            // subsequent PinchUpdate packets in the same drain batch advance the goal.
            m_grabZoomOffset = m_renderZoomLog2 - m_zoom.visualZoomLog2();
            m_grabPanOffsetX = m_renderPanX - m_zoom.visualPanX();
            m_grabPanOffsetY = m_renderPanY - m_zoom.visualPanY();
            if (std::abs(m_grabZoomOffset) < 1e-3)
                m_grabZoomOffset = 0.0;
            if (std::abs(m_grabPanOffsetX) < 5e-4)
                m_grabPanOffsetX = 0.0;
            if (std::abs(m_grabPanOffsetY) < 5e-4)
                m_grabPanOffsetY = 0.0;
        }
        return false;
    }
    case ZoomCommand::Type::PinchUpdate: {
        cutefish::ui::GestureEvent g;
        g.type = cutefish::ui::GestureEvent::Type::PinchUpdate;
        g.delta = {cmd.a, cmd.b};
        g.scale = cmd.c;
        const auto out = m_zoom.handleGesture(g, {});
        if (out.showZoomOsd) {
            m_pendingOsd = true;
            m_pendingOsdTenths = m_zoom.displayScaleTenths();
        }
        return out.showZoomOsd;
    }
    case ZoomCommand::Type::PinchEnd: {
        cutefish::ui::GestureEvent g;
        g.type = cutefish::ui::GestureEvent::Type::PinchEnd;
        g.cancelled = cmd.flag;
        const auto out = m_zoom.handleGesture(g, {});
        if (out.showZoomOsd) {
            m_pendingOsd = true;
            m_pendingOsdTenths = m_zoom.displayScaleTenths();
        }
        return out.showZoomOsd;
    }
    case ZoomCommand::Type::Scroll: {
        cutefish::ui::ScrollEvent s;
        s.precise = true;
        s.deltaX = cmd.a;
        s.deltaY = cmd.b;
        s.stop = cmd.flag;
        m_zoom.handleScroll(s, cmd.timeMs);
        return false;
    }
    case ZoomCommand::Type::SetGeometry: {
        const Player::Size nextVideo{int(cmd.c), int(cmd.d)};
        if (!nextVideo.isEmpty())
            m_videoSize = nextVideo;
        m_zoom.stopCoast();
        m_zoom.setGeometry({cmd.a, cmd.b}, nextVideo);
        return false;
    }
    case ZoomCommand::Type::FinishPinch: {
        m_zoom.finishPinch();
        return false;
    }
    case ZoomCommand::Type::Reset: {
        m_zoom.reset();
        m_renderZoomLog2 = 0.0;
        m_renderPanX = 0.0;
        m_renderPanY = 0.0;
        m_zoomVel = 0.0;
        m_panVelX = 0.0;
        m_panVelY = 0.0;
        m_grabZoomOffset = 0.0;
        m_grabPanOffsetX = 0.0;
        m_grabPanOffsetY = 0.0;
        m_lastGoalZoom = 0.0;
        m_lastGoalPanX = 0.0;
        m_lastGoalPanY = 0.0;
        m_animating = false;
        m_lastMotionNs = 0;
        m_lastSettledQuality = false;
        m_pendingOsd = false;
        m_resetPending = true;
        m_clock.resetAnchor();
        return false;
    }
    }
    return false;
}

ZoomEngine::TickResult ZoomEngine::step(uint64_t nowNs, int vpW, int vpH)
{
    TickResult res;
    res.resetNow = m_resetPending;
    m_resetPending = false;
    res.showZoomOsd = m_pendingOsd;
    res.displayTenths = m_pendingOsd ? m_pendingOsdTenths : m_zoom.displayScaleTenths();
    m_pendingOsd = false;

    const double dt = (m_zoom.isCoasting() || m_animating) ? m_clock.computeDt(nowNs) : m_clock.refreshSec();
    double edgeBounceX = 0.0;
    double edgeBounceY = 0.0;
    bool coastActive = false;
    bool coastMovingX = false;
    bool coastMovingY = false;

    if (m_zoom.isCoasting()) {
        TouchpadZoom::Coast coast = m_zoom.coastState();
        const double preVX = coast.velX;
        const double preVY = coast.velY;
        const double sw = std::max(coast.scaledW, 1.0);
        const double sh = std::max(coast.scaledH, 1.0);
        TouchpadZoom::stepCoast(coast, dt);
        m_zoom.applyCoastState(coast);
        if (coast.maxPanX > 0.0 && preVX != 0.0 && coast.velX == 0.0)
            edgeBounceX = std::clamp(-(preVX / sw) * 0.55, -0.9, 0.9);
        if (coast.maxPanY > 0.0 && preVY != 0.0 && coast.velY == 0.0)
            edgeBounceY = std::clamp(-(preVY / sh) * 0.55, -0.9, 0.9);
        coastActive = coast.active;
        coastMovingX = coastActive && coast.velX != 0.0;
        coastMovingY = coastActive && coast.velY != 0.0;
    }

    const bool pinching = m_zoom.isPinching();
    const bool scrolling = m_zoom.isScrolling();
    const double targetZoomLog2 = m_zoom.zoomLog2();
    const double goalZoomLog2 = pinching ? m_zoom.visualZoomLog2() : targetZoomLog2;
    const double targetPanX = (pinching || scrolling) ? m_zoom.visualPanX() : m_zoom.panX();
    const double targetPanY = (pinching || scrolling) ? m_zoom.visualPanY() : m_zoom.panY();

    const bool goalChanged = goalZoomLog2 != m_lastGoalZoom || targetPanX != m_lastGoalPanX
            || targetPanY != m_lastGoalPanY;
    m_lastGoalZoom = goalZoomLog2;
    m_lastGoalPanX = targetPanX;
    m_lastGoalPanY = targetPanY;

    bool stillAnimating = false;
    const double grabDecay = std::exp(-dt / 0.025);
    if (pinching) {
        if (m_grabZoomOffset != 0.0) {
            m_grabZoomOffset *= grabDecay;
            if (std::abs(m_grabZoomOffset) < 5e-4)
                m_grabZoomOffset = 0.0;
            else
                stillAnimating = true;
        }
        m_renderZoomLog2 = goalZoomLog2 + m_grabZoomOffset;
        m_zoomVel = 0.0;
    } else {
        m_grabZoomOffset = 0.0;
        if (std::abs(m_renderZoomLog2 - goalZoomLog2) > 5e-4 || std::abs(m_zoomVel) > 1e-3) {
            stepSpring(m_renderZoomLog2, m_zoomVel, goalZoomLog2, 28.0, 0.78, dt);
            if (std::abs(m_renderZoomLog2 - goalZoomLog2) < 5e-4 && std::abs(m_zoomVel) < 1e-3) {
                m_renderZoomLog2 = goalZoomLog2;
                m_zoomVel = 0.0;
            } else {
                stillAnimating = true;
            }
        } else {
            m_renderZoomLog2 = goalZoomLog2;
            m_zoomVel = 0.0;
        }
    }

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
    updatePanAxis(m_renderPanX, m_panVelX, m_grabPanOffsetX, targetPanX, edgeBounceX, coastMovingX);
    updatePanAxis(m_renderPanY, m_panVelY, m_grabPanOffsetY, targetPanY, edgeBounceY, coastMovingY);

    m_animating = stillAnimating;
    const bool zoomed = targetZoomLog2 > 1e-4 || std::abs(m_renderZoomLog2) > 1e-4 || m_animating;
    const bool vpResized = zoomed && vpW > 0 && vpH > 0 && m_lastVpW > 0 && m_lastVpH > 0
            && (vpW != m_lastVpW || vpH != m_lastVpH);
    const bool interactive = pinching || scrolling || coastActive || m_animating || goalChanged || vpResized;
    if (interactive)
        m_lastMotionNs = nowNs;

    if (!coastActive && !m_animating)
        m_clock.resetAnchor();

    res.zoomed = zoomed;
    res.exitedZoom = m_wasZoomed && !zoomed;
    res.qualitySettled = !zoomed ? false : ((m_lastMotionNs == 0) || (nowNs >= m_lastMotionNs + kQualitySettleNs));
    res.animating = m_animating;
    res.renderZoomLog2 = zoomed ? m_renderZoomLog2 : 0.0;
    res.renderPanX = zoomed ? m_renderPanX : 0.0;
    res.renderPanY = zoomed ? m_renderPanY : 0.0;
    return res;
}

int64_t ZoomEngine::settleWaitNs(uint64_t nowNs) const
{
    if (!m_wasZoomed || m_lastSettledQuality || m_lastMotionNs == 0)
        return -1;
    const uint64_t deadline = m_lastMotionNs + kQualitySettleNs;
    return nowNs >= deadline ? 0 : int64_t(deadline - nowNs);
}

void ZoomEngine::markDrawn(bool zoomed, bool settledQuality, int vpW, int vpH)
{
    m_wasZoomed = zoomed;
    m_lastSettledQuality = zoomed && settledQuality;
    if (!zoomed) {
        m_lastMotionNs = 0;
        m_clock.resetAnchor();
    }
    if (vpW > 0 && vpH > 0) {
        m_lastVpW = vpW;
        m_lastVpH = vpH;
    }
}

ZoomSnapshot ZoomEngine::snapshot() const
{
    ZoomSnapshot s;
    s.displayTenths = m_zoom.displayScaleTenths();
    s.zoomed = m_zoom.isZoomed() || m_animating;
    s.pinching = m_zoom.isPinching();
    s.scrolling = m_zoom.isScrolling();
    s.coasting = m_zoom.isCoasting();
    s.lastDrainedSeq = m_lastDrainedSeq;
    return s;
}
