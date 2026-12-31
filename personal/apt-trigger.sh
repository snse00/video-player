#!/usr/bin/env bash
# Invoked by DPkg::Post-Invoke as root; always exits 0 so it never breaks apt.
# Installed to /usr/local/libexec/cutefish-video-player-trigger (root:root 0755).
STAMP_FILE="__STAMP_FILE__"

dpkg-divert --list /usr/bin/cutefish-video-player 2>/dev/null | grep -q '[.]distrib$' || exit 0

vp_ver="$(dpkg-query -W -f='${Version}' cutefish-video-player 2>/dev/null)" || exit 0
tk_ver="$(dpkg-query -W -f='${Version}' cutefish-toolkit 2>/dev/null || true)"
[ -n "$vp_ver" ] || exit 0

current="${vp_ver}|${tk_ver}"
if [ -f "$STAMP_FILE" ] && [ "$(cat "$STAMP_FILE")" = "$current" ]; then
    exit 0
fi

systemctl start --no-block cutefish-video-player-rebuild.service >/dev/null 2>&1 || true
exit 0
