// SPDX-FileCopyrightText: 2026 Reion Wong <reionwong@gmail.com>
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include "touchpadzoom.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

// Immutable input command sent from UI thread to the single authoritative ZoomEngine.
// Uses double precision for exact parity with TouchpadZoom.
struct ZoomCommand
{
    enum class Type : uint8_t {
        PinchBegin,
        PinchUpdate,
        PinchEnd,
        Scroll,
        SetGeometry,
        FinishPinch,
        Reset,
    };

    uint64_t seq = 0;
    Type type = Type::Reset;
    bool flag = false; // PinchEnd: cancelled; Scroll: stop
    double a = 0.0;    // PinchBegin: ptr.x | PinchUpdate: dx | Scroll: dx | SetGeometry: vpW
    double b = 0.0;    // PinchBegin: ptr.y | PinchUpdate: dy | Scroll: dy | SetGeometry: vpH
    double c = 0.0;    // PinchUpdate: scale | SetGeometry: videoW
    double d = 0.0;    // SetGeometry: videoH
    double timeMs = 0.0;

    static ZoomCommand pinchBegin(cutefish::ui::PointF pointer)
    {
        ZoomCommand cmd;
        cmd.type = Type::PinchBegin;
        cmd.a = pointer.x;
        cmd.b = pointer.y;
        return cmd;
    }

    static ZoomCommand pinchUpdate(cutefish::ui::PointF delta, double scale)
    {
        ZoomCommand cmd;
        cmd.type = Type::PinchUpdate;
        cmd.a = delta.x;
        cmd.b = delta.y;
        cmd.c = scale;
        return cmd;
    }

    static ZoomCommand pinchEnd(bool cancelled)
    {
        ZoomCommand cmd;
        cmd.type = Type::PinchEnd;
        cmd.flag = cancelled;
        return cmd;
    }

    static ZoomCommand scroll(double dx, double dy, bool stop, double timeMs)
    {
        ZoomCommand cmd;
        cmd.type = Type::Scroll;
        cmd.flag = stop;
        cmd.a = dx;
        cmd.b = dy;
        cmd.timeMs = timeMs;
        return cmd;
    }

    static ZoomCommand setGeometry(cutefish::ui::SizeF viewport, Player::Size videoSize)
    {
        ZoomCommand cmd;
        cmd.type = Type::SetGeometry;
        cmd.a = viewport.width;
        cmd.b = viewport.height;
        cmd.c = double(videoSize.width);
        cmd.d = double(videoSize.height);
        return cmd;
    }

    static ZoomCommand finishPinch()
    {
        ZoomCommand cmd;
        cmd.type = Type::FinishPinch;
        return cmd;
    }

    static ZoomCommand reset()
    {
        ZoomCommand cmd;
        cmd.type = Type::Reset;
        return cmd;
    }
};

// Packed single-word snapshot published by the render thread (lock-free UI readback).
// bits  0..7:  displayTenths (10..80)
// bit   8:     zoomed
// bit   9:     pinching
// bit  10:     scrolling
// bit  11:     coasting
// bits 12..63: lastDrainedSeq (52 bits; >140,000 years at 1,000 events/s)
struct ZoomSnapshot
{
    int displayTenths = 10;
    bool zoomed = false;
    bool pinching = false;
    bool scrolling = false;
    bool coasting = false;
    uint64_t lastDrainedSeq = 0;

    uint64_t pack() const;
    static ZoomSnapshot unpack(uint64_t bits);
};

// Wait-free, zero-allocation SPSC ring buffer (single UI producer, single render consumer).
// Reserves kReservedLifecycle slots exclusively for lifecycle events (PinchBegin/End,
// FinishPinch, SetGeometry, Scroll{stop=true}, Reset). Under prolonged stalls, high-frequency
// PinchUpdate/Scroll packets coalesce safely and clear cleanly across gesture boundaries.
// Reset and FinishPinch also carry atomic overflow fallbacks so they can never be lost.
class ZoomCommandRing
{
public:
    static constexpr size_t kCapacity = 256;
    static constexpr size_t kMask = kCapacity - 1;
    static constexpr size_t kReservedLifecycle = 4;

    static_assert((kCapacity & kMask) == 0, "kCapacity must be a power of two");

    // Producer thread (UI). Returns assigned monotonic command sequence number.
    uint64_t push(ZoomCommand cmd);

    // Consumer thread (render). Invokes fn(const ZoomCommand&) in FIFO order.
    template<typename Fn>
    void drain(Fn&& fn)
    {
        const size_t tail = m_tail.load(std::memory_order_acquire);
        size_t head = m_head.load(std::memory_order_relaxed);
        if (head != tail) {
            do {
                fn(m_slots[head & kMask]);
                ++head;
            } while (head != tail);
            m_head.store(head, std::memory_order_release);
        }
        const uint64_t resetSeq = m_resetSeq.exchange(0, std::memory_order_acq_rel);
        if (resetSeq > 0) {
            ZoomCommand cmd = ZoomCommand::reset();
            cmd.seq = resetSeq;
            fn(cmd);
        }
        const uint64_t finishSeq = m_finishSeq.exchange(0, std::memory_order_acq_rel);
        if (finishSeq > 0) {
            ZoomCommand cmd = ZoomCommand::finishPinch();
            cmd.seq = finishSeq;
            fn(cmd);
        }
    }

    uint64_t coalescedCount() const { return m_coalescedCount.load(std::memory_order_relaxed); }

private:
    bool tryWriteRaw(size_t& tail, size_t free, const ZoomCommand& cmd);

    // Producer-owned (UI thread only).
    uint64_t m_nextSeq = 1;
    bool m_hasPendingPinch = false;
    double m_pendingPinchScale = 1.0;
    double m_pendingPinchDx = 0.0;
    double m_pendingPinchDy = 0.0;
    bool m_hasDroppedScroll = false;
    double m_droppedScrollX = 0.0;
    double m_droppedScrollY = 0.0;

    // Cache-line-isolated shared indices (prevents false sharing).
    alignas(64) std::atomic<size_t> m_head{0};
    alignas(64) std::atomic<size_t> m_tail{0};
    alignas(64) std::atomic<uint64_t> m_resetSeq{0};
    std::atomic<uint64_t> m_finishSeq{0};
    std::atomic<uint64_t> m_coalescedCount{0};
    std::array<ZoomCommand, kCapacity> m_slots{};
};

// Display-refresh-rate tracker covering 20-500 Hz with instant monitor-switch
// detection (4 consecutive shifted frames) and automatic VRR jitter fallback.
class VsyncClock
{
public:
    static constexpr double kMinRefreshSec = 1.0 / 500.0;
    static constexpr double kMaxRefreshSec = 1.0 / 20.0;

    void observeFrameInterval(uint64_t deltaNs);
    double computeDt(uint64_t nowNs);
    void resetAnchor() { m_lastAnimNs = 0; }

    double refreshSec() const { return m_refreshSec; }
    double jitterRatio() const { return m_refreshSec > 0.0 ? m_jitterSec / m_refreshSec : 0.0; }
    bool isVrrFallback() const { return jitterRatio() > 0.20; }

private:
    double m_refreshSec = 1.0 / 60.0;
    double m_jitterSec = 0.0;
    int m_shiftCount = 0;
    uint64_t m_lastAnimNs = 0;
};

// Pure geometry, scissor, LOD, sharpness, and filter-mode selector (zero GL).
struct ZoomQuadLayout
{
    enum class Mode : uint8_t {
        Bilinear,
        MipDown1Tap,
        MipDownBox4,
        FsrEasuSingle,
        FsrEasuRcas,
    };

    Mode mode = Mode::Bilinear;
    float x0 = -1.0f;
    float yBot = -1.0f;
    float x1 = 1.0f;
    float yTop = 1.0f;
    bool needsClear = false;
    int qMinX = 0;
    int qMinY = 0;
    int qMaxX = 0;
    int qMaxY = 0;
    float ratio = 1.0f;
    float easuBlend = 0.0f;
    float rcasSharpness = 0.0f;
    float lod = 0.0f;
    float halfStepX = 0.0f;
    float halfStepY = 0.0f;
    bool needsMipmaps = false;

    static ZoomQuadLayout compute(int vpW, int vpH, int fboW, int fboH,
                                  Player::Size videoSize, double zoomLog2,
                                  double panX, double panY,
                                  bool settledQuality, bool midFboAvailable);
};

// Single authoritative zoom/pan/coast/spring/settle state machine (zero GL/Wayland).
// Owned exclusively by VideoSurface's render thread on Wayland, or synchronously
// by VideoView on the headless SoftwareVideo fallback.
class ZoomEngine
{
public:
    static constexpr uint64_t kQualitySettleNs = 80000000ull; // 80 ms stillness -> FSR1 lock-in

    struct TickResult
    {
        bool zoomed = false;
        bool exitedZoom = false;
        bool resetNow = false;
        bool qualitySettled = false;
        bool animating = false;
        bool showZoomOsd = false;
        int displayTenths = 10;
        double renderZoomLog2 = 0.0;
        double renderPanX = 0.0;
        double renderPanY = 0.0;
    };

    // Applies one command in FIFO order. Returns true when displayTenths changed
    // from a user pinch (never true on Reset or FinishPinch).
    bool apply(const ZoomCommand& cmd);

    // Advances coast, springs, re-grab offset decay, and the 80 ms settle FSM.
    TickResult step(uint64_t nowNs, int vpW, int vpH);

    void observeFrameInterval(uint64_t deltaNs) { m_clock.observeFrameInterval(deltaNs); }
    // Returns < 0 when no settle is pending, 0 when deadline elapsed, or > 0 ns to wait.
    int64_t settleWaitNs(uint64_t nowNs) const;
    bool needsContinuousTicks() const { return m_zoom.isCoasting() || m_animating; }
    bool lastSettledQuality() const { return m_lastSettledQuality; }
    Player::Size videoSize() const { return m_videoSize; }
    void markDrawn(bool zoomed, bool settledQuality, int vpW, int vpH);

    ZoomSnapshot snapshot() const;
    const TouchpadZoom& controller() const { return m_zoom; }
    const VsyncClock& clock() const { return m_clock; }

private:
    static void stepSpring(double& pos, double& vel, double target, double omega, double zeta, double dt);

    TouchpadZoom m_zoom;
    VsyncClock m_clock;

    uint64_t m_lastDrainedSeq = 0;
    uint64_t m_lastMotionNs = 0;

    double m_renderZoomLog2 = 0.0;
    double m_renderPanX = 0.0;
    double m_renderPanY = 0.0;
    double m_zoomVel = 0.0;
    double m_panVelX = 0.0;
    double m_panVelY = 0.0;
    double m_grabZoomOffset = 0.0;
    double m_grabPanOffsetX = 0.0;
    double m_grabPanOffsetY = 0.0;
    double m_lastGoalZoom = 0.0;
    double m_lastGoalPanX = 0.0;
    double m_lastGoalPanY = 0.0;

    int m_lastVpW = 0;
    int m_lastVpH = 0;
    Player::Size m_videoSize;
    bool m_wasZoomed = false;
    bool m_lastSettledQuality = false;
    bool m_animating = false;
    bool m_resetPending = false;
    bool m_pendingOsd = false;
    int m_pendingOsdTenths = 10;
};
