# Personal Cutefish Video Player — Guide

> This is **your** personal copy of Cutefish Video Player with two extras:
> - **`j` / `l` seek shortcuts** (`±5s`, `Shift` for `±30s`)
> - **Smooth touchpad pinch-to-zoom (`1×–8×`) and two-finger pan** (with crisp FSR1 upscaling once you stop moving; `2`-finger scroll at `1×` does nothing so it never accidentally seeks or changes volume)
>
> GitHub (`snse00/video-player`) is just a backup in case you wipe this laptop. Your machine uses a single folder (`~/Downloads/Setup/VPlayer`), a single branch (`main`), and auto-rebuilds after `apt upgrade`.

*(Note: Upstream's root `README.md` and `.gitignore` are left untouched on purpose so updates stay conflict-free. This `personal/README.md` is your guide.)*

---

## How Auto-Updates Work (Plain English)

1. You run `sudo apt upgrade` as usual.
2. If **`cutefish-video-player`** or **`cutefish-toolkit`** was upgraded, the APT hook triggers `/usr/local/libexec/cutefish-video-player-trigger`.
3. That starts the background systemd service `cutefish-video-player-rebuild.service` (as **your user**, never `root` for git/cmake).
4. `personal/update.sh --build-only` runs:
   - Stops immediately if you have uncommitted edits (keeps your working player safe).
   - Fetches `upstream` (`cutefishos/video-player`) and rebases your commits onto the exact version installed by `apt`.
   - Builds **only** `cutefish-video-player` inside `build/`.
   - Saves everything to `build/update.log`.
5. If the build succeeds, systemd installs `build/cutefish-video-player` to `/usr/bin/cutefish-video-player` (the stock Cutefish binary stays safely parked at `/usr/bin/cutefish-video-player.distrib` via `dpkg-divert`) and records the version in `build/.last-installed-ver`.
6. If anything fails (for example, a rebase conflict or build error), the old working player stays installed, the rebase is safely aborted, and details are saved to **`build/last-failure.log`**.

---

## When Something Breaks (8 Months Later)

1. **Check why it failed:**
   ```bash
   cat build/last-failure.log
   ```
   *(Deleted automatically after the next successful update.)*
2. **See one-line history of every update run (fastest check):**
   ```bash
   cat build/update-history.log
   ```
3. **See the full history of recent update runs:**
   ```bash
   tail -n 60 build/update.log
   journalctl -u cutefish-video-player-rebuild.service -n 50
   ```
4. **Quick status check (read-only, safe anytime):**
   ```bash
   ./personal/update.sh --dry-run
   ```
4. **Fix manually or with Antigravity:**
   - Open this folder and tell Antigravity: *"Read `AGENTS.md` and `build/last-failure.log`, fix the failed update, rebuild, and verify."*
   - To resolve a conflict yourself:
     ```bash
     ./personal/update.sh          # reproduces the conflict without auto-aborting
     # fix the files listed in the error
     git add <files>
     git rebase --continue
     ./personal/update.sh          # builds and installs
     git push --force-with-lease   # updates your GitHub backup
     ```

---

## Everyday Commands

| Goal | Command |
| --- | --- |
| Check if an update is needed | `./personal/update.sh --dry-run` |
| Run a manual update + install | `./personal/update.sh` |
| Skip rebuilding the already-installed version | `./personal/update.sh --stamp-only` |
| Fresh laptop / after wipe | `git clone https://github.com/snse00/video-player.git ~/Downloads/Setup/VPlayer && cd ~/Downloads/Setup/VPlayer && ./personal/setup.sh` |
| Check zoom FPS/timing live | `VPLAYER_ZOOM_DEBUG=1 cutefish-video-player /path/to/video.mp4` |

### Save Your Own Code Edits Later
Keep code changes (`src/`, `CMakeLists.txt`, `tests/`) in a separate commit from `personal/` or `AGENTS.md`, then back up to GitHub:
```bash
git add -A
git commit -m "feat: describe change"
git push origin main
./personal/update.sh
```

### Roll Back to Stock Cutefish Player
```bash
sudo rm -f /usr/bin/cutefish-video-player
sudo dpkg-divert --local --rename --remove /usr/bin/cutefish-video-player
```
*(Once the diversion is removed, auto-updates automatically become a no-op.)*

---

## Two Rules to Remember

1. **Never edit the root `README.md` or `.gitignore`** — keeping them identical to upstream prevents rebase conflicts forever.
2. **Never click GitHub's "Sync fork → Discard commits" button** on `main` — it deletes your custom zoom and shortcut commits. `personal/update.sh` handles syncing automatically.

---

## Where Everything Lives

- **Your personal guide:** `personal/README.md` *(this file)*
- **Technical notes for AI / future debugging:** `AGENTS.md`
- **Auto-update script & systemd templates:** `personal/`
- **Logs & version stamp (ignored by git):** `build/update-history.log` (one line per run), `build/update.log`, `build/last-failure.log`, `build/.last-installed-ver`
- **Custom code (isolated for easy updates):** `src/views/touchpadzoom.*`, `src/views/zoomengine.*`, `src/views/zoomgl.*`
