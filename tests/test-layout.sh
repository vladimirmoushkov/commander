#!/usr/bin/env bash
# End-to-end panel and session tests with isolated settings.
set -Eeuo pipefail
bin=${1:-./build/src/commander}
tmp=$(mktemp -d /tmp/commander-layout.XXXXXXXX)
trap 'rm -rf -- "$tmp"' EXIT
trap 'echo "Failed at line $LINENO"; tail -40 "$tmp/log"' ERR
export HOME=$tmp/home XDG_RUNTIME_DIR=$tmp/runtime
export XDG_CONFIG_HOME=$HOME/.config XDG_STATE_HOME=$HOME/.local/state
export XDG_CACHE_HOME=$HOME/.cache XDG_DATA_HOME=$HOME/.local/share
mkdir -m 700 "$HOME" "$XDG_RUNTIME_DIR"
export GSETTINGS_SCHEMA_DIR="$(dirname "$bin")/../data" GSETTINGS_BACKEND=memory
export GTK_A11Y=none GSK_RENDERER=cairo GDK_BACKEND=x11 WAYLAND_DISPLAY=
export COMMANDER_TEST_LOG=1 COMMANDER_TEST_WAIT=1 COMMANDER_TEST_CONFIRM=yes
display=-a
if xvfb-run --help | grep -q -- '--auto-display'; then display=-d; fi
src=$tmp/source
dst=$tmp/destination
mkdir -p "$src/sub" "$dst/sub" "$src/unpaired"
echo sample >"$src/a.txt"
echo second >"$src/sub/b.txt"
echo copy >"$dst/sub/c.txt"
export COMMANDER_TEST_SRC=$src COMMANDER_TEST_DST=$dst
run () {
  local keys="$1"
  shift
  echo "Testing $keys"
  env COMMANDER_TEST_KEY="$keys" "$@" timeout 22 xvfb-run "$display" -w 0 \
    -s "-screen 0 1280x800x24" dbus-run-session -- env G_DEBUG=fatal-criticals "$bin" >"$tmp/log" 2>&1
}

run 'action-link-panels enter' COMMANDER_TEST_PICK="$src/sub"
grep -Fq "linked=1 view=0 pathb=$dst/sub" "$tmp/log"
run 'action-link-panels enter' COMMANDER_TEST_PICK="$src/unpaired"
grep -Fq "linked=0 view=0 pathb=$dst" "$tmp/log"
[[ ! -e $dst/unpaired ]]
run 'action-link-panels ctrl-t'
grep -q 'linked=0' "$tmp/log"
run 'action-same-folder'
grep -Fq "pathb=$src" "$tmp/log"
run 'action-view-thumbnails action-view-compact action-view-details action-swap-panels' COMMANDER_TEST_PICK="$src/a.txt"
grep -Fq "patha=$dst " "$tmp/log"
grep -q 'active=b .*selected=a.txt ' "$tmp/log"
run 'action-single-panel tab'
grep -q 'TEST-DOCK: lists=0/1' "$tmp/log"
run 'ctrl-t ctrl-w ctrl-shift-t'
grep -q 'a=2/2 b=1/1' "$tmp/log"

export GSETTINGS_BACKEND=keyfile
schema=moushkov.vladimir.commander
gsettings set "$schema" list-scale large
run 'ctrl-t action-pin-tab action-lock-tab action-toolbar action-places action-view-compact tab ctrl-t F10' COMMANDER_TEST_NAV=sub
gsettings get "$schema" last-session | grep -q 'active-right'
run 'escape' COMMANDER_TEST_KEEP_DIRS=1
grep -q 'a=2/2 b=2/2' "$tmp/log"
grep -Fq "patha=$src/sub " "$tmp/log"
grep -q 'active=b ' "$tmp/log"
grep -q 'places=1 toolbar=1 single=0 linked=0 view=1' "$tmp/log"
run 'tab' COMMANDER_TEST_KEEP_DIRS=1
grep -q 'pinned=1 locked=1' "$tmp/log"
gsettings set "$schema" restore-session false
run 'escape' COMMANDER_TEST_KEEP_DIRS=1
grep -q 'a=1/1 b=1/1' "$tmp/log"
grep -q 'places=0 toolbar=0 single=0 linked=0 view=0' "$tmp/log"
gsettings set "$schema" double-click-open true
run 'dblclick dblclick' COMMANDER_TEST_PICK="$src/a.txt"
grep -q 'viewer=open viewfile=a.txt' "$tmp/log"
