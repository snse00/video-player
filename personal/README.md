# Personal Cutefish Video Player Setup

Single folder, single `.git`, single branch (`main`). GitHub (`snse00/video-player`) is for backup only.

## First time / after wiping laptop

```bash
git clone https://github.com/snse00/video-player.git ~/Downloads/Setup/VPlayer
cd ~/Downloads/Setup/VPlayer
./personal/setup.sh
```

## Day-to-day use

- **When Cutefish updates (`sudo apt upgrade`):** nothing to do — rebuilds and installs automatically in the background as your user.
- **When you edit shortcuts or gestures:**
  ```bash
  git add -A
  git commit -m "feat: describe change"
  git push --force-with-lease
  ./personal/update.sh
  ```

## Useful commands

- Dry-run check: `./personal/update.sh --dry-run`
- Full update log: `build/update.log` (auto-rotates at 512 KiB to `build/update.log.prev`)
- Last failure snapshot (for debugging): `build/last-failure.log` (deleted automatically on the next successful build; captures conflict files and `git diff` before auto-abort)
- Auto-update systemd logs: `journalctl -u cutefish-video-player-rebuild.service -n 50`
- Roll back to stock Cutefish binary:
  ```bash
  sudo rm -f /usr/bin/cutefish-video-player
  sudo dpkg-divert --local --rename --remove /usr/bin/cutefish-video-player
  ```
  *(Once the diversion is removed, auto-updates stop automatically.)*
