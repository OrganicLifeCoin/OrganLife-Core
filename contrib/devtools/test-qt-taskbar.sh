#!/usr/bin/env bash
# Regression test for Linux desktops without a system tray.
# Requires xvfb-run, dbus-run-session, openbox, xdotool, xprop and wmctrl.
set -euo pipefail
umask 077

wallet=$(realpath "${1:-src/qt/organiclife-qt}")
test -x "$wallet"
scratch=$(mktemp -d)
trap 'rm -rf -- "$scratch"' EXIT
export HOME="$scratch" XDG_RUNTIME_DIR="$scratch/runtime" XDG_CONFIG_HOME="$scratch/config"
export XDG_DATA_HOME="$scratch/data" XDG_CACHE_HOME="$scratch/cache" QT_QPA_PLATFORM=xcb
unset WAYLAND_DISPLAY
mkdir -p "$XDG_RUNTIME_DIR" "$XDG_CONFIG_HOME/OrganicLife" "$scratch/chain"
cat > "$XDG_CONFIG_HOME/OrganicLife/OrganicLife-testnet.conf" <<'SETTINGS'
[General]
fMinimizeToTray=true
fMinimizeOnClose=true
SETTINGS

xvfb-run -a -s '-screen 0 1600x1000x24' dbus-run-session -- bash -es -- "$wallet" <<'TEST'
set -uo pipefail
openbox >"$HOME/wm.log" 2>&1 &
wm=$!
"$1" -regtest -datadir="$HOME/chain" -listen=0 -connect=0 -dnsseed=0 -discover=0 \
    -staking=0 -splash=0 -createwalletbackups=0 >"$HOME/qt.log" 2>&1 &
pid=$!
cleanup() {
    if kill -TERM "$pid" 2>/dev/null; then
        for i in {1..100}; do kill -0 "$pid" 2>/dev/null || break; sleep .1; done
        kill -KILL "$pid" 2>/dev/null || true
    fi
    wait "$pid" || true
    kill "$wm" 2>/dev/null || true
}
trap cleanup EXIT
for i in {1..150}; do
    win=$(wmctrl -lp 2>/dev/null | awk -v pid="$pid" '$3 == pid && /OrganicLife/ {print $1; exit}' || true)
    if [[ -n "$win" ]]; then break; fi
    kill -0 "$pid" || break
    sleep .2
done
if [[ -z "$win" ]]; then wmctrl -lp; tail "$HOME/qt.log"; exit 1; fi
check_state() {
    for i in {1..30}; do
        if LC_ALL=C xprop -id "$win" WM_STATE | grep -q "window state: $1"; then return; fi
        sleep .1
    done
    echo "Expected $1, got:" >&2
    xprop -id "$win" WM_STATE >&2
    exit 1
}
check_state Normal
for action in minimize close; do
    if [[ "$action" == minimize ]]; then xdotool windowminimize "$win"; else wmctrl -ic "$win"; fi
    # Allow Qt's deferred hide to run before checking the taskbar entry.
    sleep .5
    check_state Iconic
    wmctrl -lp | awk -v pid="$pid" '$3 == pid {found=1} END {exit !found}'
    wmctrl -ia "$win"
    check_state Normal
    echo "$action and restore passed"
done
xdotool windowactivate --sync "$win" key ctrl+q
for i in {1..150}; do
    if ! kill -0 "$pid" 2>/dev/null; then
        wait "$pid"
        trap - EXIT
        kill "$wm"
        echo "Explicit exit passed"
        exit 0
    fi
    sleep .1
done
echo "Minimize on close blocked explicit exit" >&2
exit 1
TEST
