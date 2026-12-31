#!/usr/bin/env bash
# Single driver for manual and systemd-triggered rebuilds of Cutefish Video Player.
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${ROOT_DIR}/build"
STAMP_FILE="${BUILD_DIR}/.last-installed-ver"
LOCK_FILE="${BUILD_DIR}/.update.lock"
LOG_FILE="${BUILD_DIR}/update.log"
PREV_LOG_FILE="${BUILD_DIR}/update.log.prev"
HISTORY_FILE="${BUILD_DIR}/update-history.log"
FAILURE_LOG_FILE="${BUILD_DIR}/last-failure.log"
MAX_LOG_BYTES=524288 # 512 KiB
UPSTREAM_URL="https://github.com/cutefishos/video-player.git"
REQUIRED_PKGS=(
    cmake
    pkg-config
    gettext
    libmpv-dev
    libicu-dev
    libavformat-dev
    libavcodec-dev
    libavutil-dev
    libswscale-dev
    libpng-dev
)

BUILD_ONLY=false
STAMP_ONLY=false
NO_INSTALL=false
USE_MAIN=false
DRY_RUN=false

usage() {
    cat <<'EOF'
Usage: ./personal/update.sh [OPTIONS]

Options:
  --build-only  Fetch/rebase/build without installing or updating stamp (used by systemd)
  --stamp-only  Write installed video-player|toolkit version stamp only (used by systemd)
  --no-install  Fetch/rebase/build without installing or updating stamp
  --main        Rebase onto upstream/main instead of the installed apt package SHA
  --dry-run     Show remotes, installed versions, stamp, and whether a rebuild is needed
  -h, --help    Show this help message
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --build-only) BUILD_ONLY=true ;;
        --stamp-only) STAMP_ONLY=true ;;
        --no-install) NO_INSTALL=true ;;
        --main) USE_MAIN=true ;;
        --dry-run) DRY_RUN=true ;;
        -h|--help) usage; exit 0 ;;
        *) echo "Unknown option: $1" >&2; usage; exit 2 ;;
    esac
    shift
done

current_pkg_stamp() {
    local vp_ver tk_ver
    vp_ver="$(dpkg-query -W -f='${Version}' cutefish-video-player 2>/dev/null || true)"
    tk_ver="$(dpkg-query -W -f='${Version}' cutefish-toolkit 2>/dev/null || true)"
    if [[ -z "$vp_ver" ]]; then
        return 1
    fi
    printf '%s|%s\n' "$vp_ver" "$tk_ver"
}

extract_vp_sha() {
    local vp_ver
    vp_ver="$(dpkg-query -W -f='${Version}' cutefish-video-player 2>/dev/null || true)"
    if [[ "$vp_ver" =~ \.([0-9a-f]{7,40})- ]]; then
        printf '%s\n' "${BASH_REMATCH[1]}"
        return 0
    fi
    return 1
}

ensure_upstream() {
    if git -C "$ROOT_DIR" remote get-url upstream >/dev/null 2>&1; then
        git -C "$ROOT_DIR" remote set-url upstream "$UPSTREAM_URL"
    else
        git -C "$ROOT_DIR" remote add upstream "$UPSTREAM_URL"
    fi
}

check_deps() {
    local missing=() pkg
    for pkg in "${REQUIRED_PKGS[@]}"; do
        if ! dpkg-query -W -f='${Status}' "$pkg" 2>/dev/null | grep -q '^install ok installed$'; then
            missing+=("$pkg")
        fi
    done
    if [[ ${#missing[@]} -gt 0 ]]; then
        echo "Missing build dependencies: ${missing[*]}" >&2
        echo "Run: ./personal/setup.sh" >&2
        return 1
    fi
}

configure_and_build() {
    cmake -S "$ROOT_DIR" -B "$BUILD_DIR" \
        -DCMAKE_INSTALL_PREFIX=/usr \
        -DCMAKE_BUILD_TYPE=Release \
        -DBUILD_TESTING=OFF
    cmake --build "$BUILD_DIR" --target cutefish-video-player -j"$(nproc)"
}

if [[ "$STAMP_ONLY" == true ]]; then
    mkdir -p "$BUILD_DIR"
    stamp="$(current_pkg_stamp)"
    printf '%s\n' "$stamp" > "$STAMP_FILE"
    echo "Recorded installed version stamp: ${stamp}"
    exit 0
fi

if [[ "$DRY_RUN" == true ]]; then
    installed_stamp="$(current_pkg_stamp || echo 'not-installed')"
    recorded_stamp="(none)"
    [[ -f "$STAMP_FILE" ]] && recorded_stamp="$(cat "$STAMP_FILE")"
    target_sha="$(extract_vp_sha || echo 'upstream/main')"
    echo "Repo dir:          ${ROOT_DIR}"
    echo "Origin:            $(git -C "$ROOT_DIR" remote get-url origin 2>/dev/null || echo '(missing)')"
    echo "Upstream:          $(git -C "$ROOT_DIR" remote get-url upstream 2>/dev/null || echo '(will add on run)')"
    echo "Installed stamp:   ${installed_stamp}"
    echo "Recorded stamp:    ${recorded_stamp}"
    echo "Target SHA:        ${target_sha}"
    if [[ "$installed_stamp" != "$recorded_stamp" ]]; then
        echo "Rebuild needed:    yes"
    else
        echo "Rebuild needed:    no (versions match)"
    fi
    if [[ -n "$(git -C "$ROOT_DIR" status --porcelain)" ]]; then
        echo "Working tree:      DIRTY (commit or stash before rebasing)"
    else
        echo "Working tree:      clean"
    fi
    exit 0
fi

if [[ "$(id -u)" -eq 0 ]]; then
    echo "ERROR: Do not run update.sh as root (git/cmake must stay user-owned)." >&2
    exit 1
fi

mkdir -p "$BUILD_DIR"
exec 9>"$LOCK_FILE"
if ! flock -n 9; then
    echo "Another update.sh run is already in progress; exiting." >&2
    exit 1
fi

# Persist logs in build/ (gitignored) so apt-triggered and manual failures are
# easy to inspect later. Rotate once update.log exceeds 512 KiB.
if [[ "$STAMP_ONLY" == false ]]; then
    if [[ -f "$LOG_FILE" ]]; then
        log_size="$(wc -c < "$LOG_FILE" 2>/dev/null || echo 0)"
        if (( log_size > MAX_LOG_BYTES )); then
            mv -f "$LOG_FILE" "$PREV_LOG_FILE"
        fi
    fi
    exec > >(tee -a "$LOG_FILE") 2>&1
    RUN_TS="$(date -Iseconds)"
    RUN_MODE="manual"
    TARGET_REF=""
    FAIL_REASON=""
    [[ "$BUILD_ONLY" == true ]] && RUN_MODE="build-only (systemd)"
    [[ "$NO_INSTALL" == true ]] && RUN_MODE="no-install"
    echo ""
    echo "=== [${RUN_TS}] update.sh (${RUN_MODE}) ==="
    echo "HEAD:            $(git -C "$ROOT_DIR" rev-parse --short HEAD 2>/dev/null || echo 'unknown')"
    echo "Installed stamp: $(current_pkg_stamp || echo 'not-installed')"
    echo "Recorded stamp:  $([[ -f "$STAMP_FILE" ]] && cat "$STAMP_FILE" || echo '(none)')"
    on_exit() {
        local rc=$?
        local end_ts short_ts head_sha stamp_now
        end_ts="$(date -Iseconds)"
        short_ts="$(date '+%Y-%m-%d %H:%M:%S')"
        head_sha="$(git -C "$ROOT_DIR" rev-parse --short HEAD 2>/dev/null || echo 'unknown')"
        stamp_now="$(current_pkg_stamp || echo 'not-installed')"
        if (( rc == 0 )); then
            rm -f "$FAILURE_LOG_FILE"
            printf '%s | OK | %s | HEAD=%s | %s\n' "$short_ts" "$RUN_MODE" "$head_sha" "$stamp_now" >> "$HISTORY_FILE"
            echo "=== [${end_ts}] RESULT: OK ==="
        else
            local reason="${FAIL_REASON:-exit=${rc}}"
            printf '%s | FAILED (%s) | %s | HEAD=%s | target=%s\n' \
                "$short_ts" "$reason" "$RUN_MODE" "$head_sha" "${TARGET_REF:-unknown}" >> "$HISTORY_FILE"
            echo "=== [${end_ts}] RESULT: FAILED (exit=${rc}) ==="
            if [[ "$FAIL_REASON" != "rebase-conflict" ]]; then
                {
                    echo "timestamp: ${end_ts}"
                    echo "reason:    ${reason}"
                    echo "mode:      ${RUN_MODE}"
                    echo "exit_code: ${rc}"
                    echo "head:      ${head_sha}"
                    echo "installed: ${stamp_now}"
                    echo "--- tail of ${LOG_FILE} ---"
                    tail -n 120 "$LOG_FILE" 2>/dev/null || true
                } > "$FAILURE_LOG_FILE"
            fi
            echo "Failure details saved to: ${FAILURE_LOG_FILE}"
        fi
    }
    trap on_exit EXIT
fi

if [[ -n "$(git -C "$ROOT_DIR" status --porcelain)" ]]; then
    FAIL_REASON="dirty-tree"
    echo "ERROR: Working tree has uncommitted changes; aborting to keep installed binary safe." >&2
    git -C "$ROOT_DIR" status --short >&2
    exit 1
fi

ensure_upstream

need_fetch=true
if [[ "$USE_MAIN" == true ]]; then
    TARGET_REF="upstream/main"
else
    if TARGET_SHA="$(extract_vp_sha)"; then
        TARGET_REF="$TARGET_SHA"
        if git -C "$ROOT_DIR" cat-file -e "${TARGET_SHA}^{commit}" 2>/dev/null \
            && git -C "$ROOT_DIR" merge-base --is-ancestor "$TARGET_SHA" HEAD; then
            need_fetch=false
            echo "HEAD already includes ${TARGET_SHA}; skipping fetch/rebase."
        fi
    else
        echo "Could not parse commit SHA from cutefish-video-player; falling back to upstream/main" >&2
        TARGET_REF="upstream/main"
    fi
fi

if [[ "$need_fetch" == true ]]; then
    echo "Fetching upstream..."
    GIT_HTTP_LOW_SPEED_LIMIT=1000 GIT_HTTP_LOW_SPEED_TIME=15 \
        git -C "$ROOT_DIR" fetch upstream --tags

    echo "Rebasing HEAD onto ${TARGET_REF}..."
    if ! git -C "$ROOT_DIR" rebase "$TARGET_REF"; then
        FAIL_REASON="rebase-conflict"
        {
            echo "timestamp:  $(date -Iseconds)"
            echo "reason:     rebase-conflict"
            echo "mode:       ${RUN_MODE}"
            echo "head:       $(git -C "$ROOT_DIR" rev-parse --short HEAD 2>/dev/null || echo 'unknown')"
            echo "target_ref: ${TARGET_REF}"
            echo "installed:  $(current_pkg_stamp || echo 'not-installed')"
            echo "--- conflicting files ---"
            git -C "$ROOT_DIR" diff --name-only --diff-filter=U 2>/dev/null || true
            echo "--- git status --short ---"
            git -C "$ROOT_DIR" status --short 2>/dev/null || true
            echo "--- git diff (conflict hunks) ---"
            git -C "$ROOT_DIR" diff 2>/dev/null || true
        } > "$FAILURE_LOG_FILE"
        if [[ "$BUILD_ONLY" == true ]]; then
            echo "ERROR: Rebase conflict onto ${TARGET_REF} during automatic build; aborting rebase to keep repo clean." >&2
            git -C "$ROOT_DIR" rebase --abort || true
        else
            cat >&2 <<EOF
ERROR: Rebase conflict onto ${TARGET_REF}.
Resolve conflicts, then run:
  git add <files> && git rebase --continue
  ./personal/update.sh
Or cancel with:
  git rebase --abort
EOF
        fi
        exit 1
    fi
fi

check_deps

echo "Building cutefish-video-player..."
if ! configure_and_build; then
    echo "Incremental build failed; clearing CMake cache and retrying once..." >&2
    rm -rf "${BUILD_DIR}/CMakeCache.txt" "${BUILD_DIR}/CMakeFiles"
    configure_and_build
fi

if [[ "$BUILD_ONLY" == true || "$NO_INSTALL" == true ]]; then
    echo "Build complete (install skipped). Binary: ${BUILD_DIR}/cutefish-video-player"
    exit 0
fi

if ! dpkg-divert --list /usr/bin/cutefish-video-player 2>/dev/null | grep -q '[.]distrib$'; then
    echo "Setting up dpkg-divert for /usr/bin/cutefish-video-player -> /usr/bin/cutefish-video-player.distrib"
    sudo dpkg-divert --local --rename --add --divert /usr/bin/cutefish-video-player.distrib /usr/bin/cutefish-video-player
fi

echo "Installing custom binary to /usr/bin/cutefish-video-player..."
sudo install -m 0755 -T "${BUILD_DIR}/cutefish-video-player" /usr/bin/cutefish-video-player

stamp="$(current_pkg_stamp)"
printf '%s\n' "$stamp" > "$STAMP_FILE"
echo "Done. Installed custom binary for ${stamp}."
