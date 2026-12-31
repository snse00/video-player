# AGENTS.md — Cutefish Video Player (Personal Fork)

Read this file first before making any changes.

## What This Repo Is

- **Single flat folder, single `.git`, single branch (`main`).**
- **Personal-use backup fork** (`origin` → `https://github.com/snse00/video-player.git`) of `upstream` (`https://github.com/cutefishos/video-player.git`).
- **Not used for upstream PRs.** GitHub exists solely as wipe-recovery backup; the machine runs local-first with automatic rebuilds after every `apt upgrade`.

## Invariants (Do Not Break)

1. **Never edit upstream `README.md` or `.gitignore`.** Upstream already ignores `/build/`, and keeping those files untouched guarantees conflict-free rebases.
2. **Keep personal tooling strictly inside `personal/`** and agent notes in this root `AGENTS.md` (neither exists upstream).
3. **Keep `src/` edits in separate commits from `personal/` edits** — cleaner history, easier conflict resolution.
4. **Never run `git`, `cmake`, or builds as `root`.** Only the final `install -m 0755 -T` into `/usr/bin/cutefish-video-player` runs as `root`.
5. **Never click GitHub's "Sync fork → Discard commits" button** on `main` — `personal/update.sh` handles all syncing from `upstream`.
6. **Track full `cutefish-video-player|cutefish-toolkit` Debian versions** in `build/.last-installed-ver` (not just the git SHA), because `trixie-nightly` rebuilds `video-player` when `cutefish-toolkit` changes ABI even at the same git commit.
7. **Always build `--target cutefish-video-player` only.** `cutefish-video-thumbnailer`, `.desktop`, and `.mo` files stay managed by `apt`.
8. **Respect `dpkg-divert`.** Stock binary is diverted to `/usr/bin/cutefish-video-player.distrib`. If the diversion is removed (rollback), the APT trigger must stay a no-op.

## Repository Map

```text
VPlayer/                              # Single clone of snse00/video-player (branch: main)
├── AGENTS.md                         # This file
├── personal/
│   ├── README.md                     # Short human cheat sheet
│   ├── setup.sh                      # One-time / fresh-machine installer (deps, divert, systemd, apt hook)
│   ├── update.sh                     # Fetch/rebase/build/install (manual + systemd target)
│   ├── apt-trigger.sh                # Source template installed to /usr/local/libexec/cutefish-video-player-trigger
│   └── cutefish-video-player-rebuild.service.in  # systemd oneshot template
├── src/views/mainwindow.cpp          # Only modified upstream file (J/L seek shortcuts)
└── build/                            # [gitignored by upstream] CMake cache + .last-installed-ver + .update.lock
```

## How Automatic Updates Work

1. After `apt upgrade` finishes a full transaction (so `cutefish-toolkit` and `cutefish-video-player` match), `DPkg::Post-Invoke` (`/etc/apt/apt.conf.d/99-cutefish-video-player-rebuild`) runs `/usr/local/libexec/cutefish-video-player-trigger` (`root:root 0755`).
2. The trigger checks two things in `<5ms`: (a) `/usr/bin/cutefish-video-player` is diverted to `.distrib`, and (b) `${vp_ver}|${tk_ver}` differs from `build/.last-installed-ver`.
3. If so, it runs `systemctl start --no-block cutefish-video-player-rebuild.service` (never blocks `apt`, never breaks `apt`).
4. The service executes in 3 ordered steps:
   - `ExecStart` (as user): `personal/update.sh --build-only`
     - Acquires `flock` on `build/.update.lock`
     - Refuses to rebase if working tree is dirty
     - Fast-path: if `TARGET_SHA` is already an ancestor of `HEAD`, skips `git fetch` and `git rebase` (handles toolkit-only ABI rebuilds even offline)
     - Otherwise fetches `upstream` with network timeouts and rebases `HEAD` onto `TARGET_SHA` (on conflict in `--build-only`, runs `git rebase --abort` so the repo stays clean and exits non-zero)
     - Builds `--target cutefish-video-player` (retries once after clearing `CMakeCache.txt`/`CMakeFiles` if incremental build fails)
   - `ExecStartPost=+` (as root, only if build exited 0): verifies `.distrib` diversion and runs `install -m 0755 -T build/cutefish-video-player /usr/bin/cutefish-video-player` (atomic unlink+replace; running videos don't crash)
   - `ExecStartPost` (as user): `personal/update.sh --stamp-only` writes `build/.last-installed-ver`
5. Logs go to `journald`: `journalctl -u cutefish-video-player-rebuild.service`.

## Current Customizations

Modified file: `src/views/mainwindow.cpp` (`MainWindow::bindShortcuts()`)

| Key | Action | Notes |
| --- | --- | --- |
| `j` | Seek back −5s | Overwrites upstream `j` (`cycleSubtitle(1)`) |
| `Shift+j` | Seek back −30s | Overwrites upstream `Shift+j` (`cycleSubtitle(-1)`) |
| `l` | Seek forward +5s | Mirrors `Right` |
| `Shift+l` | Seek forward +30s | Mirrors `Shift+Right` |
| `k`, `a`, `Backspace` | Upstream defaults | Play/pause, cycle audio, reset speed to 1× |

## Future Planned Feature Entry Points (Touchpad Pinch/Zoom/Pan)

Verified directly against installed `cutefish-toolkit` headers:
- **Touchpad gestures:** `View::gesture(const GestureEvent&)` in `/usr/include/cutefish-toolkit/ui/view.h` (line 319)
- **Event types:** `GestureEvent` (`SwipeBegin/Update/End`, `PinchBegin/Update/End`) in `/usr/include/cutefish-toolkit/ui/event.h` (lines 79–104)
- **Reference implementation in toolkit:** `/usr/include/cutefish-toolkit/ui/zoomable_image_view.h`
- **Video zoom/pan backend:** `libmpv` properties `video-zoom`, `video-pan-x`, `video-pan-y` via `src/player.cpp`
- **Recommended structure:** Put new gesture logic in a dedicated helper file under `src/views/` (e.g., `touchpadgestures.h/.cpp`) with minimal hooks in `mainwindow.cpp` to minimize future rebase conflicts.

## Environment Notes

- **OS:** Cutefish OS on Debian 13 (`trixie`) with `trixie-nightly` Cutefish repo and `trixie-backports` Mesa (`libgbm1`).
- **`cutefish-toolkit`:** Ships headers (`/usr/include/cutefish-toolkit/`) and CMake config (`/usr/lib/x86_64-linux-gnu/cmake/CutefishToolkit`) directly — never rebuild Skia or `cutefish-toolkit`.
- **Backports quirk:** `personal/setup.sh` detects `~bpo13+` in `libgbm1` and pins `libgbm-dev/trixie-backports` automatically to avoid Mesa downgrade conflicts.
