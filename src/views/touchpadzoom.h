// SPDX-FileCopyrightText: 2026 Reion Wong <reionwong@gmail.com>
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include "player.h"

#include "ui/event.h"
#include "ui/geometry.h"

// Zero-allocation touchpad pinch-to-zoom and 2-finger pan controller.
// On Wayland, VideoSurface presents its transform on the compositor's frame
// callback (refresh-rate agnostic) with direct 1:1 interactive bilinear tracking,
// active pan/zoom rubber-band overscroll, elastic coast bounce, and 80 ms settled
// 2-pass FSR1 (EASU -> RCAS). Headless/SoftwareVideo falls back to Player::setVideoTransform().
class TouchpadZoom
{
public:
    static constexpr double kMinScale = 1.0;
    static constexpr double kMaxScale = 8.0;
    static constexpr double kSnapScale = 1.02;
    static constexpr double kMinOverscrollScale = 0.90;
    static constexpr double kMaxOverscrollScale = 8.8;
    static constexpr double kMaxPanOverscrollPx = 90.0;
    static constexpr double kMaxPanOverscrollNorm = 0.18;
    static constexpr double kCoastTauSec = 0.25;

    struct Outcome
    {
        bool consumed = false;
        bool changed = false;
        bool showZoomOsd = false;
    };

    struct Coast
    {
        bool active = false;
        double panX = 0.0;
        double panY = 0.0;
        double velX = 0.0;
        double velY = 0.0;
        double scaledW = 0.0;
        double scaledH = 0.0;
        double maxPanX = 0.0;
        double maxPanY = 0.0;
    };

    double scale() const { return m_scale; }
    double zoomLog2() const;
    double visualZoomLog2() const;
    double panX() const { return m_panX; }
    double panY() const { return m_panY; }
    double visualPanX() const { return m_visualPanX; }
    double visualPanY() const { return m_visualPanY; }
    int displayScaleTenths() const;
    bool isZoomed() const { return m_scale > kMinScale + 1e-4; }
    bool isPinching() const { return m_pinching; }
    bool isScrolling() const { return m_scrolling; }
    bool isCoasting() const { return m_coasting; }

    bool setGeometry(cutefish::ui::SizeF viewport, Player::Size videoSize);
    bool reset();
    void finishPinch();
    void stopCoast();

    Coast coastState() const;
    void applyCoastState(const Coast& state);
    static bool stepCoast(Coast& state, double dtSec);
    static double rubberBand(double overshoot, double limit);
    static double signedRubberBand(double delta, double limit);

    Outcome handleGesture(const cutefish::ui::GestureEvent& event, cutefish::ui::PointF pointer);
    Outcome handleScroll(const cutefish::ui::ScrollEvent& event, double timeMs);
    bool advanceCoast(double dtSec);

    cutefish::ui::SizeF baseVideoSize() const;
    double maxPanX() const;
    double maxPanY() const;

private:
    void clampPan();
    void updateScaleKeepingAnchor(double nextScale, cutefish::ui::PointF delta);
    static double panGain(double speedPxPerSec);

    cutefish::ui::SizeF m_viewport;
    Player::Size m_videoSize;

    double m_scale = 1.0;
    double m_visualScale = 1.0;
    double m_panX = 0.0;
    double m_panY = 0.0;
    double m_visualPanX = 0.0;
    double m_visualPanY = 0.0;
    double m_overscrollX = 0.0;
    double m_overscrollY = 0.0;

    bool m_pinching = false;
    bool m_pendingGlitch = false;
    double m_beginScale = 1.0;
    double m_beginPanX = 0.0;
    double m_beginPanY = 0.0;
    cutefish::ui::PointF m_anchor;

    bool m_scrolling = false;
    bool m_coasting = false;
    double m_lastScrollMs = -1.0;
    double m_smoothPanSpeed = 0.0;
    double m_velX = 0.0;
    double m_velY = 0.0;
};
