#!/usr/bin/env bash
# One-time / fresh-machine setup for personal Cutefish Video Player builds + auto-updates.
set -euo pipefail

if [[ "$(id -u)" -eq 0 ]]; then
    echo "ERROR: Run ./personal/setup.sh as your normal user (it uses sudo only where needed)." >&2
    exit 1
fi

REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
RUN_USER="$(id -un)"
RUN_GROUP="$(id -gn)"
RUN_HOME="$HOME"
STAMP_FILE="${REPO_DIR}/build/.last-installed-ver"
UPSTREAM_URL="https://github.com/cutefishos/video-player.git"

case "${REPO_DIR}${RUN_USER}${RUN_GROUP}${RUN_HOME}" in
    *'|'*) echo "ERROR: Paths/names must not contain '|'." >&2; exit 1 ;;
esac

PACKAGES=(
    cmake
    pkg-config
    gettext
    libmpv-dev
    libicu-dev
    libgtest-dev
    libavformat-dev
    libavcodec-dev
    libavutil-dev
    libswscale-dev
    libpng-dev
)

# Match libgbm-dev to trixie-backports when libgbm1 comes from backports (avoids Mesa downgrade conflict).
if dpkg-query -W -f='${Version}' libgbm1 2>/dev/null | grep -q '~bpo13+'; then
    echo "Detected backports libgbm1; pinning libgbm-dev/trixie-backports."
    PACKAGES+=(libgbm-dev/trixie-backports)
fi

echo "Installing build dependencies..."
sudo apt update
sudo apt install -y "${PACKAGES[@]}"

if git -C "$REPO_DIR" remote get-url upstream >/dev/null 2>&1; then
    git -C "$REPO_DIR" remote set-url upstream "$UPSTREAM_URL"
else
    git -C "$REPO_DIR" remote add upstream "$UPSTREAM_URL"
fi

if ! dpkg-divert --list /usr/bin/cutefish-video-player 2>/dev/null | grep -q '[.]distrib$'; then
    echo "Setting up dpkg-divert for /usr/bin/cutefish-video-player -> /usr/bin/cutefish-video-player.distrib"
    sudo dpkg-divert --local --rename --add --divert /usr/bin/cutefish-video-player.distrib /usr/bin/cutefish-video-player
fi

tmp_dir="$(mktemp -d)"
trap 'rm -rf "$tmp_dir"' EXIT

sed -e "s|__STAMP_FILE__|${STAMP_FILE}|g" \
    "${REPO_DIR}/personal/apt-trigger.sh" > "${tmp_dir}/trigger"

sed -e "s|__USER__|${RUN_USER}|g" \
    -e "s|__GROUP__|${RUN_GROUP}|g" \
    -e "s|__HOME__|${RUN_HOME}|g" \
    -e "s|__REPO_DIR__|${REPO_DIR}|g" \
    "${REPO_DIR}/personal/cutefish-video-player-rebuild.service.in" > "${tmp_dir}/rebuild.service"

cat > "${tmp_dir}/99-cutefish-video-player-rebuild" <<'EOF'
// Triggers an asynchronous, privilege-separated rebuild after apt upgrades cutefish-video-player or cutefish-toolkit.
DPkg::Post-Invoke { "if [ -x /usr/local/libexec/cutefish-video-player-trigger ]; then /usr/local/libexec/cutefish-video-player-trigger || true; fi"; };
EOF

echo "Installing auto-update trigger, APT hook, and systemd service..."
sudo install -d -m 0755 /usr/local/libexec
sudo install -o root -g root -m 0755 "${tmp_dir}/trigger" /usr/local/libexec/cutefish-video-player-trigger
sudo install -o root -g root -m 0644 "${tmp_dir}/99-cutefish-video-player-rebuild" /etc/apt/apt.conf.d/99-cutefish-video-player-rebuild
sudo install -o root -g root -m 0644 "${tmp_dir}/rebuild.service" /etc/systemd/system/cutefish-video-player-rebuild.service
sudo systemctl daemon-reload

echo "Running initial build and install..."
"${REPO_DIR}/personal/update.sh"

echo ""
echo "Setup complete! Future apt upgrades to cutefish-video-player or cutefish-toolkit"
echo "will rebuild and install automatically in the background."
echo "Logs: journalctl -u cutefish-video-player-rebuild.service"
