// SPDX-FileCopyrightText: 2026 Reion Wong <reionwong@gmail.com>
// SPDX-License-Identifier: BSD-3-Clause

#include "touchpadzoom.h"

#include <algorithm>
#include <cmath>

using cutefish::ui::GestureEvent;
using cutefish::ui::PointF;
using cutefish::ui::ScrollEvent;
using cutefish::ui::SizeF;

static constexpr double kMinCoastSpeed = 20.0;
static constexpr double kMaxCoastSpeed = 5000.0;
static constexpr double kMaxPinchDeltaPx = 250.0;
static constexpr double kGlitchRatioLow = 0.55;
static constexpr double kGlitchRatioHigh = 2.20;
static constexpr double kCancelRevertLog2 = 0.08; // ~6% scale change

double TouchpadZoom::rubberBand(double overshoot, double limit)
{
    if (overshoot <= 0.0 || limit <= 0.0)
        return 0.0;
    return (limit * overshoot) / (limit + overshoot);
}

double TouchpadZoom::signedRubberBand(double delta, double limit)
{
    if (delta == 0.0 || limit <= 0.0)
        return 0.0;
    return delta > 0.0 ? rubberBand(delta, limit) : -rubberBand(-delta, limit);
}

double TouchpadZoom::zoomLog2() const
{
    return m_scale > kMinScale ? std::log2(m_scale) : 0.0;
}

double TouchpadZoom::visualZoomLog2() const
{
    return m_visualScale > 1e-4 ? std::log2(m_visualScale) : 0.0;
}

int TouchpadZoom::displayScaleTenths() const
{
    return int(std::lround(std::clamp(m_scale, kMinScale, kMaxScale) * 10.0));
}

SizeF TouchpadZoom::baseVideoSize() const
{
    if (m_viewport.width <= 0 || m_viewport.height <= 0 || m_videoSize.isEmpty())
        return {};
    const double vw = double(m_videoSize.width);
    const double vh = double(m_videoSize.height);
    const double fit = std::min(m_viewport.width / vw, m_viewport.height / vh);
    return {vw * fit, vh * fit};
}

double TouchpadZoom::maxPanX() const
{
    const double scaledW = baseVideoSize().width * m_scale;
    return (scaledW > m_viewport.width && scaledW > 0)
            ? std::max(0.0, 0.5 - m_viewport.width / (2.0 * scaledW))
            : 0.0;
}

double TouchpadZoom::maxPanY() const
{
    const double scaledH = baseVideoSize().height * m_scale;
    return (scaledH > m_viewport.height && scaledH > 0)
            ? std::max(0.0, 0.5 - m_viewport.height / (2.0 * scaledH))
            : 0.0;
}

void TouchpadZoom::clampPan()
{
    const double mx = maxPanX();
    const double my = maxPanY();
    m_panX = mx == 0.0 ? 0.0 : std::clamp(m_panX, -mx, mx);
    m_panY = my == 0.0 ? 0.0 : std::clamp(m_panY, -my, my);
}

double TouchpadZoom::panGain(double speedPxPerSec)
{
    // Exact 1.0x precision for slow nudges; smoothstep up to 2.4x for brisk swipes.
    const double t = std::clamp((speedPxPerSec - 80.0) / 520.0, 0.0, 1.0);
    return 1.0 + 1.4 * (t * t * (3.0 - 2.0 * t));
}

void TouchpadZoom::updateScaleKeepingAnchor(double nextScale, PointF delta)
{
    const SizeF base = baseVideoSize();
    if (base.width <= 0 || base.height <= 0) {
        m_scale = nextScale;
        return;
    }
    const double prevW = base.width * m_scale;
    const double prevH = base.height * m_scale;
    const double nextW = base.width * nextScale;
    const double nextH = base.height * nextScale;
    const double cx = m_viewport.width * 0.5;
    const double cy = m_viewport.height * 0.5;

    const double ux = std::clamp((m_anchor.x - cx) / prevW - m_panX, -0.5, 0.5);
    const double uy = std::clamp((m_anchor.y - cy) / prevH - m_panY, -0.5, 0.5);

    m_scale = nextScale;
    m_panX = (m_anchor.x + delta.x - cx) / nextW - ux;
    m_panY = (m_anchor.y + delta.y - cy) / nextH - uy;
    clampPan();
}

bool TouchpadZoom::setGeometry(SizeF viewport, Player::Size videoSize)
{
    const double prevPanX = m_panX;
    const double prevPanY = m_panY;
    const bool hadOverscroll = m_overscrollX != 0.0 || m_overscrollY != 0.0
            || m_visualPanX != m_panX || m_visualPanY != m_panY;
    m_viewport = viewport;
    if (!videoSize.isEmpty())
        m_videoSize = videoSize;
    if (m_viewport.width <= 0 || m_viewport.height <= 0 || m_videoSize.isEmpty())
        return false;
    clampPan();
    if (maxPanX() <= 0.0)
        m_velX = 0.0;
    if (maxPanY() <= 0.0)
        m_velY = 0.0;
    if (m_velX == 0.0 && m_velY == 0.0)
        m_coasting = false;
    m_overscrollX = 0.0;
    m_overscrollY = 0.0;
    m_visualPanX = m_panX;
    m_visualPanY = m_panY;
    return m_panX != prevPanX || m_panY != prevPanY || hadOverscroll;
}

bool TouchpadZoom::reset()
{
    const bool changed = m_scale != kMinScale || m_visualScale != kMinScale
            || m_panX != 0.0 || m_panY != 0.0
            || m_visualPanX != 0.0 || m_visualPanY != 0.0;
    m_scale = kMinScale;
    m_visualScale = kMinScale;
    m_panX = 0.0;
    m_panY = 0.0;
    m_visualPanX = 0.0;
    m_visualPanY = 0.0;
    m_overscrollX = 0.0;
    m_overscrollY = 0.0;
    m_pinching = false;
    m_pendingGlitch = false;
    m_scrolling = false;
    m_coasting = false;
    m_lastScrollMs = -1.0;
    m_smoothPanSpeed = 0.0;
    m_velX = 0.0;
    m_velY = 0.0;
    return changed;
}

void TouchpadZoom::finishPinch()
{
    m_pinching = false;
    m_scrolling = false;
    m_pendingGlitch = false;
    m_visualScale = m_scale;
    m_overscrollX = 0.0;
    m_overscrollY = 0.0;
    m_visualPanX = m_panX;
    m_visualPanY = m_panY;
    m_lastScrollMs = -1.0;
    m_smoothPanSpeed = 0.0;
}

void TouchpadZoom::stopCoast()
{
    m_coasting = false;
    m_smoothPanSpeed = 0.0;
    m_velX = 0.0;
    m_velY = 0.0;
}

TouchpadZoom::Outcome TouchpadZoom::handleGesture(const GestureEvent& event, PointF pointer)
{
    Outcome out;
    switch (event.type) {
    case GestureEvent::Type::PinchBegin: {
        if (m_viewport.width <= 0 || m_viewport.height <= 0 || m_videoSize.isEmpty())
            return out;
        if (m_pinching) {
            out.consumed = true;
            return out;
        }
        stopCoast();
        m_scrolling = false;
        m_overscrollX = 0.0;
        m_overscrollY = 0.0;
        m_pinching = true;
        m_pendingGlitch = false;
        m_beginScale = m_scale;
        m_beginPanX = m_panX;
        m_beginPanY = m_panY;
        m_visualScale = m_scale;
        m_visualPanX = m_panX;
        m_visualPanY = m_panY;
        const bool inside = pointer.x >= 0 && pointer.x <= m_viewport.width
                && pointer.y >= 0 && pointer.y <= m_viewport.height;
        m_anchor = inside ? pointer : PointF{m_viewport.width * 0.5, m_viewport.height * 0.5};
        out.consumed = true;
        return out;
    }
    case GestureEvent::Type::PinchUpdate: {
        if (!m_pinching)
            return out;
        out.consumed = true;
        if (!std::isfinite(event.scale) || event.scale <= 0.0)
            return out;
        const double rawScale = m_beginScale * event.scale;
        if (!std::isfinite(rawScale) || rawScale <= 0.0)
            return out;

        // Single-packet outlier guard: ignore an isolated jump outside [0.55x, 2.20x]
        // relative to current scale unless a consecutive packet confirms it.
        const double stepRatio = rawScale / std::max(m_scale, 0.1);
        if (stepRatio < kGlitchRatioLow || stepRatio > kGlitchRatioHigh) {
            if (!m_pendingGlitch) {
                m_pendingGlitch = true;
                return out;
            }
        }
        m_pendingGlitch = false;

        double dx = std::isfinite(event.delta.x) ? event.delta.x : 0.0;
        double dy = std::isfinite(event.delta.y) ? event.delta.y : 0.0;
        const double deltaLen = std::hypot(dx, dy);
        if (deltaLen > kMaxPinchDeltaPx) {
            const double clampFactor = kMaxPinchDeltaPx / deltaLen;
            dx *= clampFactor;
            dy *= clampFactor;
        }

        const double prevScale = m_scale;
        const double prevVisual = m_visualScale;
        const int prevTenths = displayScaleTenths();
        const double prevPanX = m_panX;
        const double prevPanY = m_panY;
        const double prevVisualPanX = m_visualPanX;
        const double prevVisualPanY = m_visualPanY;

        // Capture focal texel coordinate before mutating scale so rubber-band
        // overscroll past 1.0x or 8.0x stays glued under the user's fingers.
        const SizeF base = baseVideoSize();
        const bool hasBase = base.width > 0.0 && base.height > 0.0;
        const double cx = m_viewport.width * 0.5;
        const double cy = m_viewport.height * 0.5;
        const double ux = hasBase
                ? std::clamp((m_anchor.x - cx) / (base.width * m_scale) - m_panX, -0.5, 0.5)
                : 0.0;
        const double uy = hasBase
                ? std::clamp((m_anchor.y - cy) / (base.height * m_scale) - m_panY, -0.5, 0.5)
                : 0.0;

        updateScaleKeepingAnchor(std::clamp(rawScale, kMinScale, kMaxScale), {dx, dy});

        // Smooth rubber-band resistance when pinching slightly past 1.0x or 8.0x.
        if (rawScale < kMinScale) {
            m_visualScale = kMinScale - rubberBand(kMinScale - rawScale, kMinScale - kMinOverscrollScale);
        } else if (rawScale > kMaxScale) {
            m_visualScale = kMaxScale + rubberBand(rawScale - kMaxScale, kMaxOverscrollScale - kMaxScale);
        } else {
            m_visualScale = m_scale;
        }

        if (m_visualScale != m_scale && hasBase) {
            const double visW = base.width * m_visualScale;
            const double visH = base.height * m_visualScale;
            const double anchoredPanX = (m_anchor.x + dx - cx) / visW - ux;
            const double anchoredPanY = (m_anchor.y + dy - cy) / visH - uy;
            if (rawScale > kMaxScale) {
                // Keep exact focal anchor pinned while stretching past 8.0x.
                m_visualPanX = anchoredPanX;
                m_visualPanY = anchoredPanY;
            } else {
                // Below 1.0x, soften pan excursion so the frame shrinks gently toward fingers.
                m_visualPanX = std::clamp(anchoredPanX, -0.15, 0.15);
                m_visualPanY = std::clamp(anchoredPanY, -0.15, 0.15);
            }
        } else {
            m_visualPanX = m_panX;
            m_visualPanY = m_panY;
        }

        out.changed = m_scale != prevScale || m_visualScale != prevVisual
                || m_panX != prevPanX || m_panY != prevPanY
                || m_visualPanX != prevVisualPanX || m_visualPanY != prevVisualPanY;
        out.showZoomOsd = displayScaleTenths() != prevTenths;
        return out;
    }
    case GestureEvent::Type::PinchEnd: {
        if (!m_pinching)
            return out;
        m_pinching = false;
        m_pendingGlitch = false;
        out.consumed = true;
        const double prevScale = m_scale;
        const double prevVisual = m_visualScale;
        const int prevTenths = displayScaleTenths();
        const double prevPanX = m_panX;
        const double prevPanY = m_panY;
        const double prevVisualPanX = m_visualPanX;
        const double prevVisualPanY = m_visualPanY;
        if (event.cancelled) {
            // Only revert when libinput cancels a tiny accidental twitch (e.g. scroll handoff).
            // If the user already zoomed meaningfully (e.g. 1x -> 2x) and hit a palm/lift-off
            // cancel, keep the zoom instead of snapping back to 1x.
            const double deltaLog2 = std::abs(std::log2(std::max(m_scale, 0.1) / std::max(m_beginScale, 0.1)));
            if (deltaLog2 < kCancelRevertLog2) {
                m_scale = m_beginScale;
                m_panX = m_beginPanX;
                m_panY = m_beginPanY;
                clampPan();
            } else {
                clampPan();
            }
            m_visualScale = m_scale;
            m_visualPanX = m_panX;
            m_visualPanY = m_panY;
        } else if (m_scale <= kSnapScale && m_scale != kMinScale) {
            m_scale = kMinScale;
            m_visualScale = kMinScale;
            m_panX = 0.0;
            m_panY = 0.0;
            m_visualPanX = 0.0;
            m_visualPanY = 0.0;
            out.changed = true;
            out.showZoomOsd = true;
            return out;
        } else {
            m_visualScale = m_scale;
            m_visualPanX = m_panX;
            m_visualPanY = m_panY;
        }
        out.changed = m_scale != prevScale || m_visualScale != prevVisual
                || m_panX != prevPanX || m_panY != prevPanY
                || m_visualPanX != prevVisualPanX || m_visualPanY != prevVisualPanY;
        out.showZoomOsd = displayScaleTenths() != prevTenths;
        return out;
    }
    default:
        return out;
    }
}

TouchpadZoom::Outcome TouchpadZoom::handleScroll(const ScrollEvent& event, double timeMs)
{
    Outcome out;
    if (!isZoomed() && !m_scrolling && !m_coasting)
        return out;
    out.consumed = true;
    if (m_pinching)
        return out;
    if (event.stop) {
        m_scrolling = false;
        m_lastScrollMs = -1.0;
        m_smoothPanSpeed = 0.0;
        const bool wasOverscrolledX = m_overscrollX != 0.0;
        const bool wasOverscrolledY = m_overscrollY != 0.0;
        const bool hadVisualOffset = m_visualPanX != m_panX || m_visualPanY != m_panY;
        if (wasOverscrolledX)
            m_velX = 0.0;
        if (wasOverscrolledY)
            m_velY = 0.0;
        m_overscrollX = 0.0;
        m_overscrollY = 0.0;
        m_visualPanX = m_panX;
        m_visualPanY = m_panY;
        m_coasting = std::hypot(m_velX, m_velY) >= kMinCoastSpeed;
        if (!m_coasting) {
            m_velX = 0.0;
            m_velY = 0.0;
        }
        out.changed = hadVisualOffset;
        return out;
    }

    const double dx = std::isfinite(event.deltaX) ? event.deltaX : 0.0;
    const double dy = std::isfinite(event.deltaY) ? event.deltaY : 0.0;
    const bool starting = !m_scrolling;
    if (starting) {
        stopCoast();
        m_overscrollX = 0.0;
        m_overscrollY = 0.0;
        m_visualPanX = m_panX;
        m_visualPanY = m_panY;
        m_scrolling = true;
    }

    // Nominal 60 Hz dt on the first packet, or after uint32_t Wayland timestamp
    // wraparound (49.7 days uptime) / out-of-order jumps.
    double dtSec = 1.0 / 60.0;
    if (!starting && m_lastScrollMs >= 0.0) {
        const double deltaMs = timeMs - m_lastScrollMs;
        if (deltaMs > 0.0 && deltaMs <= 200.0)
            dtSec = std::clamp(deltaMs / 1000.0, 0.004, 0.1);
    }
    m_lastScrollMs = timeMs;

    // Smooth instantaneous packet speed so Wayland/I2C timing jitter cannot make
    // pan gain surge abruptly between 1.0x and 2.4x.
    const double rawSpeed = std::hypot(dx, dy) / dtSec;
    m_smoothPanSpeed = starting ? rawSpeed : (m_smoothPanSpeed + (rawSpeed - m_smoothPanSpeed) * 0.30);
    const double gain = panGain(m_smoothPanSpeed);
    const double stepX = dx * gain;
    const double stepY = dy * gain;

    const double mx = maxPanX();
    const double my = maxPanY();
    const double instVX = mx > 0.0 ? std::clamp(stepX / dtSec, -kMaxCoastSpeed, kMaxCoastSpeed) : 0.0;
    const double instVY = my > 0.0 ? std::clamp(stepY / dtSec, -kMaxCoastSpeed, kMaxCoastSpeed) : 0.0;
    const double alpha = starting ? 1.0 : 0.45;
    m_velX = mx > 0.0 ? (m_velX + (instVX - m_velX) * alpha) : 0.0;
    m_velY = my > 0.0 ? (m_velY + (instVY - m_velY) * alpha) : 0.0;

    const SizeF base = baseVideoSize();
    const double sw = base.width * m_scale;
    const double sh = base.height * m_scale;
    if (sw <= 0.0 || sh <= 0.0)
        return out;

    const double prevPanX = m_panX;
    const double prevPanY = m_panY;
    const double prevVisualPanX = m_visualPanX;
    const double prevVisualPanY = m_visualPanY;

    auto applyAxis = [](double& pan, double& overscroll, double& visualPan,
                        double maxPan, double deltaNorm, double limit) {
        if (maxPan <= 0.0) {
            pan = 0.0;
            overscroll = 0.0;
            visualPan = 0.0;
            return;
        }
        // Pull back from overscroll at exact 1:1 before moving pan inside bounds.
        double remaining = deltaNorm;
        if (overscroll != 0.0) {
            if ((overscroll > 0.0 && remaining < 0.0) || (overscroll < 0.0 && remaining > 0.0)) {
                if (std::abs(remaining) <= std::abs(overscroll)) {
                    overscroll += remaining;
                    remaining = 0.0;
                } else {
                    remaining += overscroll;
                    overscroll = 0.0;
                }
            }
        }
        if (remaining != 0.0) {
            const double next = pan + remaining;
            if (next > maxPan) {
                pan = maxPan;
                overscroll += next - maxPan;
            } else if (next < -maxPan) {
                pan = -maxPan;
                overscroll += next + maxPan;
            } else {
                pan = next;
                overscroll = 0.0;
            }
        }
        visualPan = pan + signedRubberBand(overscroll, limit);
    };

    const double limitX = std::min(kMaxPanOverscrollPx / sw, kMaxPanOverscrollNorm);
    const double limitY = std::min(kMaxPanOverscrollPx / sh, kMaxPanOverscrollNorm);
    applyAxis(m_panX, m_overscrollX, m_visualPanX, mx, -stepX / sw, limitX);
    applyAxis(m_panY, m_overscrollY, m_visualPanY, my, -stepY / sh, limitY);

    out.changed = m_panX != prevPanX || m_panY != prevPanY
            || m_visualPanX != prevVisualPanX || m_visualPanY != prevVisualPanY;
    return out;
}

TouchpadZoom::Coast TouchpadZoom::coastState() const
{
    const SizeF base = baseVideoSize();
    return {
        m_coasting,
        m_panX,
        m_panY,
        m_velX,
        m_velY,
        base.width * m_scale,
        base.height * m_scale,
        maxPanX(),
        maxPanY(),
    };
}

void TouchpadZoom::applyCoastState(const Coast& state)
{
    m_coasting = state.active;
    m_panX = state.panX;
    m_panY = state.panY;
    m_velX = state.velX;
    m_velY = state.velY;
    clampPan();
    if (maxPanX() <= 0.0)
        m_velX = 0.0;
    if (maxPanY() <= 0.0)
        m_velY = 0.0;
    if (m_velX == 0.0 && m_velY == 0.0)
        m_coasting = false;
    m_overscrollX = 0.0;
    m_overscrollY = 0.0;
    m_visualPanX = m_panX;
    m_visualPanY = m_panY;
}

bool TouchpadZoom::stepCoast(Coast& state, double dtSec)
{
    if (!state.active)
        return false;
    if (state.scaledW <= 0.0 || state.scaledH <= 0.0) {
        state.active = false;
        state.velX = 0.0;
        state.velY = 0.0;
        return false;
    }

    const double dt = std::clamp(dtSec, 0.001, 0.05);
    const double decay = std::exp(-dt / kCoastTauSec);
    const double travel = kCoastTauSec * (1.0 - decay);

    const double prevPanX = state.panX;
    const double prevPanY = state.panY;
    state.panX -= (state.velX * travel) / state.scaledW;
    state.panY -= (state.velY * travel) / state.scaledH;
    state.velX *= decay;
    state.velY *= decay;

    if (state.panX <= -state.maxPanX || state.panX >= state.maxPanX)
        state.velX = 0.0;
    if (state.panY <= -state.maxPanY || state.panY >= state.maxPanY)
        state.velY = 0.0;
    state.panX = state.maxPanX == 0.0 ? 0.0 : std::clamp(state.panX, -state.maxPanX, state.maxPanX);
    state.panY = state.maxPanY == 0.0 ? 0.0 : std::clamp(state.panY, -state.maxPanY, state.maxPanY);

    if (std::hypot(state.velX, state.velY) < kMinCoastSpeed) {
        state.active = false;
        state.velX = 0.0;
        state.velY = 0.0;
    }
    return state.panX != prevPanX || state.panY != prevPanY;
}

bool TouchpadZoom::advanceCoast(double dtSec)
{
    if (!m_coasting)
        return false;
    Coast state = coastState();
    const bool moved = stepCoast(state, dtSec);
    applyCoastState(state);
    return moved;
}
