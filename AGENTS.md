# AGENTS.md — Cutefish Video Player (Personal Fork)

Read this file first before making any changes.

## What This Repo Is

- **Single flat folder, single `.git`, single branch (`main`).**
- **Personal-use backup fork** (`origin` → `https://github.com/snse00/video-player.git`) of `upstream` (`https://github.com/cutefishos/video-player.git`).
- **Not used for upstream PRs.** GitHub exists solely as wipe-recovery backup; the machine runs local-first with automatic rebuilds after every `apt upgrade`.

## Invariants (Do Not Break)

1. **Never edit upstream `README.md` or `.gitignore`.** Upstream already ignores `/build/`, and keeping those files untouched guarantees conflict-free rebases.
2. **Keep personal tooling strictly inside `personal/`** and agent notes in this root `AGENTS.md` (neither exists upstream).
3. **Keep `src/` edits in separate commits from `personal/`/`AGENTS.md` edits** — cleaner history, easier conflict resolution.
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
├── CMakeLists.txt                    # +1 line: adds src/views/touchpadzoom.cpp to player-ui
├── personal/
│   ├── README.md                     # Short human cheat sheet
│   ├── setup.sh                      # One-time / fresh-machine installer
│   ├── update.sh                     # Fetch/rebase/build/install (manual + systemd target)
│   ├── apt-trigger.sh                # Template for /usr/local/libexec/cutefish-video-player-trigger
│   └── cutefish-video-player-rebuild.service.in
├── src/
│   ├── player.h / player.cpp         # Balanced low-RAM libmpv options, auto cscale, SoftwareVideo fallback
│   └── views/
│       ├── mainwindow.cpp            # J/L seek shortcuts, gesture/scroll routing, size-gated layout, tiled-window fix
│       ├── pages.cpp                 # Osd::show() skips parent relayout when pill size is unchanged
│       ├── touchpadzoom.h / .cpp     # Zero-alloc zoom/pan/coast/glitch-guard/focal+pan rubber-band controller
│       └── videoview.h / .cpp        # Lazy adaptive bilinear -> 80 ms settled FSR1 (EASU->RCAS) + VRAM mipmaps
├── tests/ui_test.cpp                 # TouchpadZoomTest unit tests + headless UiTest integration tests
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

### 2. Touchpad-Only Pinch Zoom & Two-Finger Pan (Uncommitted in working tree)

**Requirements:**
- Touchpad-only zoom `[1.0×, 8.0×]` (snap `<= 1.02×` → `1.0×` on release) and 2-finger pan when zoomed.
- Conflicting touchpad 2-finger seek/scrub and volume gestures **removed** (consumed as no-op at `1×`; upstream `m_seekFlush`/`m_pendingSeek` deleted). Discrete vertical mouse wheel keeps volume control.
- UI overlays (`WindowHeader`, `ControlBar`, `SidePanel`) stay unaffected and ignore pinches/scrolls over them.
- Zoom resets to `1×` on file switch/stop (not fullscreen toggle, resize, or rotation). OSD shows e.g. `2.0×` only when the displayed tenth changes (does not call `poke()`, so hidden controls stay hidden).

**Current Architecture (Adaptive Bilinear → Settled FSR1, Refresh-Rate Agnostic):**
- **`src/views/touchpadzoom.{h,cpp}` (`TouchpadZoom`):**
  - Zero-allocation state & math controller.
  - Exact telescoping focal-point anchoring with simultaneous `PinchUpdate::delta`.
  - EMA-smoothed velocity-adaptive pan gain (`alpha = 0.30`, `1.0×` slow → `2.4×` brisk smoothstep, `1/60s` nominal first-packet `dt`).
  - Flick inertia coast (`tau = 0.25s`, EMA velocity, shared `TouchpadZoom::stepCoast()`), strictly zeroed on locked axes (`maxPan == 0`).
  - **Bad-input hardening:**
    - Rejects non-finite / `<= 0` scale, duplicate `PinchBegin`, and clamps absurd `delta` spikes (`> 250 px/packet`).
    - Single-packet glitch guard: ignores isolated `event.scale` jumps outside `[0.55×, 2.20×]` relative to current scale unless a consecutive packet confirms it.
    - Smart `PinchEnd{cancelled = true}`: reverts only if scale changed `< ~6%` (`|Δlog2| < 0.08`, e.g., accidental scroll handoff); preserves intentional zooms (e.g., `1× → 2×`) when libinput cancels during finger-lift / palm contact.
  - **Rubber-band overscroll (both zoom and active 2-finger pan):**
    - Zoom past `[1.0×, 8.0×]` stretches hyperbolically (`0.90×`–`8.8×`) while `visualPanX/Y` keeps the focal pixel glued past `8.0×` (softened to `[-0.15, 0.15]` below `1.0×`).
    - Active 2-finger pan past `±maxPan` on unlocked axes stretches up to `min(90 px, 0.18)` via `signedRubberBand()`, pulls back `1:1`, clears coast velocity on overscrolled axes, and springs back on `event.stop`.
- **`src/views/videoview.{h,cpp}` (`ZoomGl` inside `VideoSurface::run()`):**
  - Resolves GL ES 3.0 procs via `Subsurface::getProcAddress` (zero extra linked libraries).
  - **At `1×` (settled):** `mpv` renders straight to `fbo=0`; both FBOs are destroyed (**0 B extra RAM/VRAM**, 0 shader overhead).
  - **While zoomed or animating:** lazily allocates an immutable `glTexStorage2D` source FBO (`GL_RGB10_A2` preferred, `GL_RGBA8` fallback, full mipmap chain, capped at `4096`), passing explicit `internal_format` to `mpv_opengl_fbo`.
  - **Adaptive quality (smooth first, razor-sharp when settled):**
    - During active pinch, scroll, coast, spring, window resize, and the first `80 ms` after motion stops: ultra-fast **1-tap hardware bilinear** (or 1-tap mip LOD when `ratio > 1.08`; **zero `midFbo` allocation, zero EASU/RCAS**). Measured `~0.73 ms` warm on Vega 8 (vs `~3.89–4.08 ms` warm / `>16 ms` at 200 MHz idle for 2-pass FSR1).
    - After `80 ms` of stillness:
      - `ratio < 0.98`: **2-pass AMD FSR 1.0-style EASU → RCAS** (12-tap edge-directed `texelFetch` with inner 2×2 anti-ringing into a lazy viewport-sized `GL_RGB10_A2` `midFbo`, followed by 5-tap safe contrast-adaptive sharpening with noise suppression, zoom-adaptive taper past `3.5× → 8×`, and scissor/border clamping to `[uQuadMin, uQuadMax]`; single-pass EASU fallback if `midFbo` fails).
      - `ratio > 1.08`: on-demand `glGenerateMipmap` (only on new video frames when downscaling; `0.0 ms` when zoomed in) + 4-tap linear-light box on mip LOD.
  - **`mpv` only renders into the FBO when `fboState > 0` or `MPV_RENDER_UPDATE_FRAME` is set.** `mpv_render_context_report_swap()` runs strictly after `endFrame()`.
  - **Refresh-rate-agnostic pacing & elastic bounce:** `smoothRefreshSec` tracks observed `waitForFrame` cadence (EMA `[1/240s, 1/30s]`). Direct 1:1 tracking during gestures/coast; exponential re-grab offset decay (`tau = 25 ms`) prevents pops when grabbing mid-spring; elastic spring (`omega = 28/26, zeta = 0.78`) handles release and coast edge kicks (guarded on `maxPan > 0`).
  - **Power/CPU & telemetry:** skips redundant redraws when zoomed/idle and at idle `1×` wakes; lock-free `m_hasCoastAtomic` avoids double locking in `takeCoast()`. Optional zero-overhead `VPLAYER_ZOOM_DEBUG=1` logs `fps`, `drawAvg`/`drawMax`, `mpvAvg`, `quadAvg`, `waitMax`, and `refresh`.
  - Headless `SoftwareVideo` tests fall back cleanly to `Player::setVideoTransform()`.
- **`src/player.{h,cpp}` (`ensurePlayer()`, `updateChromaScaler()`, & `resetMedia()`):**
  - Balanced RAM settings (leaner than stock `mpv`'s `150 MiB / 50 MiB / 3,600,000s / 8 threads`, expanded slightly for 4K remuxes):
    - `fbo-format = rgb10_a2` (10-bit at 4 B/px instead of 8 B/px `rgba16`/`rgba16f`)
    - `demuxer-max-bytes = 96 MiB`, `demuxer-max-back-bytes = 24 MiB`, `cache-secs = 45`
    - `vd-lavc-threads = 4` (matches 4 physical Zen cores; measured `-126.5 MiB` RSS vs auto=8 on 4K H.264 SW decode)
    - Keeps upstream `hwdec = auto-safe` and auto-selects `cscale`: `catmull_rom` for `<= 2560×1440` pixels, `bilinear` above `1440p` (updated once per `processEvents()` batch after `FILE_LOADED`/`dwidth`/`dheight`).
  - `resetMedia()` only sends `video-zoom` / `video-pan-x` / `video-pan-y` resets when non-zero.
- **`src/views/pages.cpp` & `src/views/mainwindow.cpp`:**
  - `Osd::show()` skips `parent()->requestLayout()` when the OSD pill size is unchanged, and `Root::layout()` skips `video->setGeometry()`, `setViewHeight()`, `updateVideoGeometry()`, and `updateGlass()` unless window `(width, height)` changed (eliminates ~70× root-relayout + blur storms per pinch).
  - `PinchBegin` pushes `stopCoast()` immediately; `finishVideoPinch()` pushes `pinching = false` on focus loss; `scroll()` avoids calling `syncZoomFromSurface()` over chrome during coast; `onInteractiveResizeChanged` skips `setResizing(true)` while zoomed.
  - `fitToVideo()` and `fitToLaunch()` check `m_window.states().tiled` (in addition to `fullScreen` and `maximized`).

## What We Tried & Rejected (Do Not Repeat)

1. **`cutefish::ui::Scroller` + UI `Animation` driving `VideoSurface`:** Dual unsynchronized Wayland frame clocks caused jitter and bolted-on elastic bounce.
2. **Heavy `VideoZoomRenderer` (~1,135 lines) + `fbo-format=rgba16f` + `spline36`/`mitchell`/`catmull_rom` + `antiring` + mipmaps:** Saturated the 15W Vega 8 / shared DDR4 bus and dropped Cutefish desktop UI frames.
3. **Driving `libmpv` `video-zoom`/`video-pan-x`/`video-pan-y` directly via async properties or `mpv_command_string`:** Even atomic `mpv_command_string` (0.22 ms median) runs through `mpv`'s core thread and re-runs the full 4K scaler on every touchpad packet, causing snapping/jitter and 1–2 frame lag. `setResizing(true/false)` on pinch start/end also caused a 10-property scaling rebuild hitch and quality pop.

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

## Ideas for Future Polish

- **Fine-tune spring/settle constants** (`omega = 28/26, zeta = 0.78`, `kQualitySettleNs = 80 ms`, RCAS sharpness taper) if desired after extended live use.
- **Inspect `hwdec-current` & live `RSS`** (`ps -eo pid,rss,comm | grep cutefish-video`) and `VPLAYER_ZOOM_DEBUG=1` on 4K60 H.264/HEVC/VP9 clips.
- **Commit split:** Remember to commit `CMakeLists.txt`/`src/`/`tests/` separately from `AGENTS.md` (and push only when user asks).

## Environment Notes

- **Hardware:** AMD Ryzen 5 3500U (Zen 1, 4C/8T), Radeon Vega 8 Mobile (8 CUs, **2048 MB UMA VRAM carveout + 5.7 GiB system RAM**), VA-API 1.22 (H.264, HEVC 8/10-bit, VP9 0/2; no HW AV1 decode), Mesa `26.1.6-1~bpo13+1`.
- **OS:** Cutefish OS on Debian 13 (`trixie`) with `trixie-nightly` Cutefish repo and `trixie-backports` Mesa.
- **Note:** `Cannot load libcuda.so.1` on launch is harmless (`hwdec=auto-safe` probes `nvdec` before succeeding on AMD `vaapi`). `CUTEFISH_LOG` env var is not auto-read by `libcutefish-toolkit-base`.
