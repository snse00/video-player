# AGENTS.md — Cutefish Video Player (Personal Fork)

Read this file first before making any changes.

## What This Repo Is

- **Single flat folder, single `.git`, single branch (`main`).**
- **Personal-use backup fork** (`origin` → `https://github.com/snse00/video-player.git`) of `upstream` (`https://github.com/cutefishos/video-player.git`).
- **Not used for upstream PRs.** GitHub exists solely as wipe-recovery backup; the machine runs local-first with automatic rebuilds after every `apt upgrade`.

## Invariants (Do Not Break)

1. **Never edit upstream `README.md` or `.gitignore`.** Upstream already ignores `/build/`, and keeping those files untouched guarantees conflict-free rebases.
2. **Keep personal tooling strictly inside `personal/`** and agent notes in this root `AGENTS.md` (neither exists upstream).
3. **Keep `src/`/`CMakeLists.txt`/`tests/` edits in separate commits from `personal/`/`AGENTS.md` edits** — cleaner history, easier conflict resolution.
4. **Never run `git`, `cmake`, or builds as `root`.** Only the final `install -m 0755 -T` into `/usr/bin/cutefish-video-player` runs as `root`.
5. **Never click GitHub's "Sync fork → Discard commits" button** on `main` — `personal/update.sh` handles all syncing from `upstream`.
6. **Track full `cutefish-video-player|cutefish-toolkit` Debian versions** in `build/.last-installed-ver` (not just the git SHA), because `trixie-nightly` rebuilds `video-player` when `cutefish-toolkit` changes ABI even at the same git commit.
7. **Always build `--target cutefish-video-player` only.** `cutefish-video-thumbnailer`, `.desktop`, and `.mo` files stay managed by `apt`.
8. **Respect `dpkg-divert`.** Stock binary is diverted to `/usr/bin/cutefish-video-player.distrib`. If the diversion is removed (rollback), the APT trigger must stay a no-op.
9. **Do not break `src/mpvlibrary.cpp` lazy loading.** `libmpv` is opened via `dlopen` on first playback; any new `mpv_*` symbol used directly must be forwarded there (currently none beyond upstream).
10. **Leave `src/views/mainwindow.h`, `src/views/dialogs.cpp`, and `po/` untouched** unless explicitly requested.

## Repository Map

```text
VPlayer/                              # Single clone of snse00/video-player (branch: main)
├── AGENTS.md                         # This file
├── CMakeLists.txt                    # Adds touchpadzoom.cpp, zoomengine.cpp, zoomgl.cpp to player-ui
├── personal/
│   ├── README.md                     # Short human cheat sheet
│   ├── setup.sh                      # One-time / fresh-machine installer
│   ├── update.sh                     # Fetch/rebase/build/install (manual + systemd target)
│   ├── apt-trigger.sh                # Template for /usr/local/libexec/cutefish-video-player-trigger
│   └── cutefish-video-player-rebuild.service.in
├── src/
│   ├── player.h / player.cpp         # Balanced low-RAM libmpv options, auto cscale, SoftwareVideo fallback
│   └── views/
│       ├── mainwindow.cpp            # J/L shortcuts, thin input forwarding, size-gated layout, tiled-window fix
│       ├── pages.cpp                 # Osd::show() skips parent relayout when pill size is unchanged
│       ├── touchpadzoom.h / .cpp     # Pure zoom/pan/coast/glitch-guard/focal+pan rubber-band math
│       ├── zoomengine.h / .cpp       # Single authoritative FSM + SPSC ring + VsyncClock + ZoomQuadLayout
│       ├── zoomgl.h / .cpp           # Thin GLES 3.0 executor (adaptive bilinear -> 80 ms settled FSR1)
│       └── videoview.h / .cpp        # VideoSurface thread host, coalesced OSD handshake, headless fallback
├── tests/ui_test.cpp                 # TouchpadZoomTest + ZoomEngineTest + headless UiTest integration tests
└── build/                            # [gitignored by upstream] CMake cache + .last-installed-ver + .update.lock
```

## Current Customizations

### 1. Keyboard Shortcuts (`src/views/mainwindow.cpp`, committed in `8defa73`)

| Key | Action | Notes |
| --- | --- | --- |
| `j` | Seek back −5s | Overwrites upstream `j` (`cycleSubtitle(1)`) |
| `Shift+j` | Seek back −30s | Overwrites upstream `Shift+j` (`cycleSubtitle(-1)`) |
| `l` | Seek forward +5s | Mirrors `Right` |
| `Shift+l` | Seek forward +30s | Mirrors `Shift+Right` |
| `k`, `a`, `Backspace` | Upstream defaults | Play/pause, cycle audio, reset speed to 1× |

### 2. Touchpad-Only Pinch Zoom & Two-Finger Pan

**Requirements:**
- Touchpad-only zoom `[1.0×, 8.0×]` (snap `<= 1.02×` → `1.0×` on release) and 2-finger pan when zoomed.
- Conflicting touchpad 2-finger seek/scrub and volume gestures **removed** (consumed as no-op at `1×` with zero ring/thread wakes). Discrete vertical mouse wheel keeps volume control.
- UI overlays (`WindowHeader`, `ControlBar`, `SidePanel`) stay unaffected and ignore pinches/scrolls over them.
- Zoom resets to `1×` on file switch/stop (not fullscreen toggle, resize, or rotation). OSD shows e.g. `2.0×` only when the displayed tenth changes (does not call `poke()`, so hidden controls stay hidden).

**Final Single-Owner Architecture (Minimal Upstream Rebase Footprint):**
- **`src/views/touchpadzoom.{h,cpp}` (`TouchpadZoom`):**
  - Zero-allocation state & math controller.
  - Exact telescoping focal-point anchoring with simultaneous `PinchUpdate::delta`.
  - EMA-smoothed velocity-adaptive pan gain (`alpha = 0.30`, `1.0×` slow → `2.4×` brisk smoothstep, `1/60s` nominal first-packet `dt`).
  - `uint32_t` Wayland scroll timestamp wraparound (49.7-day uptime) and out-of-order/gap guard (`deltaMs <= 0 || deltaMs > 200` falls back to nominal `1/60s`).
  - Flick inertia coast (`tau = 0.25s`, EMA velocity, shared `TouchpadZoom::stepCoast()`), strictly zeroed on locked axes (`maxPan == 0`), stray mid-pinch scrolls ignored.
  - **Bad-input hardening:** rejects non-finite / `<= 0` scale, duplicate `PinchBegin`, clamps `delta` spikes (`> 250 px/packet`), single-packet glitch guard outside `[0.55×, 2.20×]` unless confirmed, smart `PinchEnd{cancelled = true}` (reverts only if `|Δlog2| < 0.08`).
  - **Rubber-band overscroll:** hyperbolic zoom stretch (`0.90×`–`8.8×`) with glued focal point past `8.0×` (softened `[-0.15, 0.15]` below `1.0×`), active 2-finger pan stretch up to `min(90 px, 0.18)` via `signedRubberBand()` on unlocked axes (`1:1` pull-back, springs back on `event.stop`).
- **`src/views/zoomengine.{h,cpp}` (`ZoomCommand`, `ZoomSnapshot`, `ZoomCommandRing`, `VsyncClock`, `ZoomQuadLayout`, `ZoomEngine`):**
  - **Single authoritative owner** of zoom/pan/coast/spring/re-grab/edge-bounce/80 ms settle FSM (no split-brain UI/render state).
  - **`ZoomCommandRing`:** wait-free, zero-alloc, cache-line-padded (`alignas(64)`) SPSC ring (`256` slots, `4` reserved lifecycle slots). High-frequency `PinchUpdate`/`Scroll` coalesce safely under stalls and clear at gesture boundaries; `Reset` and `FinishPinch` have atomic `m_resetSeq`/`m_finishSeq` overflow fallbacks so they can never be lost.
  - **`ZoomSnapshot`:** single packed `std::atomic<uint64_t>` carrying `displayTenths`, `zoomed`, `pinching`, `scrolling`, `coasting`, and 52-bit `lastDrainedSeq` for exact zero-wake scroll gating at `1×`.
  - **`VsyncClock`:** refresh-rate tracker covering `20–500 Hz`, 4-frame monitor-switch snap (e.g. `60 → 144/240 Hz`), and automatic VRR jitter fallback (`jitterRatio > 0.20`).
  - **`ZoomQuadLayout`:** pure zero-GL selector for quad NDC rect, clear flag, scissor bounds, mip LOD, 4-tap box half-step, EASU blend, RCAS sharpness taper (`3.5× → 8.0×`), and rendering mode (`Bilinear`, `MipDown1Tap`, `MipDownBox4`, `FsrEasuSingle`, `FsrEasuRcas`).
- **`src/views/zoomgl.{h,cpp}` (`ZoomGl`):**
  - Thin GLES 3.0 executor driven by `ZoomQuadLayout` via `Subsurface::getProcAddress` (zero extra linked libs).
  - At `1×`: both FBOs destroyed (**0 B extra RAM/VRAM**).
  - While zoomed: lazy immutable `glTexStorage2D` source FBO (`GL_RGB10_A2` preferred, `GL_RGBA8` fallback, full mipmaps, capped at `4096`).
  - Adaptive path: ultra-fast **1-tap hardware bilinear** (or mip LOD when `ratio > 1.08`) during motion/resize and first `80 ms` after motion stops; after `80 ms`, **2-pass AMD FSR 1.0-style EASU → RCAS** with lazy `midFbo` (viewport-scoped `m_midFailed` retry) and on-demand `glGenerateMipmap` + 4-tap linear-light box when downscaling.
  - Shaders use `mediump` FP16 math for color/luma/weights (2× packed on Vega 8) with **`highp ivec2`** coordinates/uniforms, hardened FP16 denominators (`>= 1e-3`, `>= 1/16384`, `> 1e-4`), interior unclamped fast-path, and RCAS scissor/border clamping.
- **`src/views/videoview.{h,cpp}` (`VideoSurface` & `VideoView`):**
  - Hosts `ZoomCommandRing`, `ZoomEngine`, `ZoomGl`, and seq-cst Dekker coalesced OSD delivery (`m_osdTenths` + `m_osdPosted`, cancelled on `Reset`).
  - `mpv` renders into source FBO only when `fboState > 0` or `MPV_RENDER_UPDATE_FRAME`; `mpv_render_context_report_swap()` runs strictly after `endFrame()`.
  - `notify_one()` wakes on mpv frame updates; parks cleanly with `int64_t settleWaitNs()` (`< 0` indefinite, `0` settle now, `> 0` wait_for) and `waitSettle` unmapped-window guard.
  - Headless `SoftwareVideo` path drives `m_fallbackEngine` synchronously and calls `Player::setVideoTransform()`.
  - Zero-overhead `VPLAYER_ZOOM_DEBUG=1` logs `fps`, `drawAvg`/`drawMax`, `mpvAvg`, `quadAvg`, `waitMax`, `refresh`, `jitter`, `vrr`, and `coalesced`.
- **`src/player.{h,cpp}`:**
  - Balanced RAM settings: `fbo-format = rgb10_a2`, `demuxer-max-bytes = 96 MiB`, `demuxer-max-back-bytes = 24 MiB`, `cache-secs = 45`, `vd-lavc-threads = 4`, upstream `hwdec = auto-safe`, auto `cscale` (`catmull_rom` `<= 2560×1440`, `bilinear` above `1440p`).
  - `resetMedia()` only resets `video-zoom` / `video-pan-x` / `video-pan-y` when non-zero.
- **`src/views/pages.cpp` & `src/views/mainwindow.cpp`:**
  - `Osd::show()` skips `parent()->requestLayout()` when pill size is unchanged; `Root::layout()` gates `video->setGeometry()`, `setViewHeight()`, `updateVideoGeometry()`, and `updateGlass()` on `(width, height)` change.
  - `mainwindow.cpp` is a thin input forwarder (`m_pinchActive`, `m_scrollActive`, `m_sentPinchEndSeq`, `lastDrainedSeq` scroll gate, `video->onZoomOsd`, `video->zoomSnapshot().zoomed`).
  - `fitToVideo()` and `fitToLaunch()` check `m_window.states().tiled`.

## What We Tried & Rejected (Do Not Repeat)

1. **`cutefish::ui::Scroller` + UI `Animation` driving `VideoSurface`:** Dual unsynchronized Wayland frame clocks caused jitter and bolted-on elastic bounce.
2. **Heavy `VideoZoomRenderer` (~1,135 lines) + `fbo-format=rgba16f` + `spline36`/`mitchell`/`catmull_rom` + `antiring` + mipmaps:** Saturated the 15W Vega 8 / shared DDR4 bus and dropped Cutefish desktop UI frames.
3. **Driving `libmpv` `video-zoom`/`video-pan-x`/`video-pan-y` directly via async properties or `mpv_command_string`:** Runs through `mpv`'s core thread and re-runs the full 4K scaler on every touchpad packet, causing snapping/jitter and 1–2 frame lag.
4. **Split-brain UI + render zoom state with dual `TouchpadZoom`/mutex-copied `Coast`:** Replaced by single-owner `ZoomEngine` + lock-free SPSC `ZoomCommandRing` + packed `ZoomSnapshot`.

## Build, Test & Install Commands

```bash
# Production build (normal user only, target cutefish-video-player only)
cmake --build build --target cutefish-video-player -j4

# Full headless GTest suite (out-of-tree so build/ stays BUILD_TESTING=OFF)
cmake -S . -B /tmp/vplayer-test-build -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON
cmake --build /tmp/vplayer-test-build -j4
dbus-run-session -- ctest --test-dir /tmp/vplayer-test-build --output-on-failure
rm -rf /tmp/vplayer-test-build

# Install (requires sudo; user runs this)
sudo install -m 0755 -T build/cutefish-video-player /usr/bin/cutefish-video-player
```

## Environment Notes

- **Hardware:** AMD Ryzen 5 3500U (Zen 1, 4C/8T), Radeon Vega 8 Mobile (8 CUs, **2048 MB UMA VRAM carveout + 5.7 GiB system RAM**), VA-API 1.22 (H.264, HEVC 8/10-bit, VP9 0/2; no HW AV1 decode), Mesa `26.1.6-1~bpo13+1` (GLES 3.2).
- **OS:** Cutefish OS on Debian 13 (`trixie`) with `trixie-nightly` Cutefish repo and `trixie-backports` Mesa.
- **Note:** `Cannot load libcuda.so.1` on launch is harmless (`hwdec=auto-safe` probes `nvdec` before succeeding on AMD `vaapi`). `CUTEFISH_LOG` env var is not auto-read by `libcutefish-toolkit-base`.
