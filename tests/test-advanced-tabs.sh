#!/usr/bin/env bash
# Drive independent folder tabs through the real keyboard handlers.
set -euo pipefail
bin=${1:-./build/src/commander}
tmp=$(mktemp -d /tmp/commander-tabs.XXXXXXXX)
trap 'rm -rf -- "$tmp"' EXIT
trap 'echo "Failed at line $LINENO"; tail -40 "$tmp/log"' ERR
export HOME=$tmp/home XDG_RUNTIME_DIR=$tmp/runtime
export XDG_CONFIG_HOME=$HOME/.config XDG_STATE_HOME=$HOME/.local/state
export XDG_CACHE_HOME=$HOME/.cache XDG_DATA_HOME=$HOME/.local/share
mkdir -m 700 "$HOME" "$XDG_RUNTIME_DIR"
export GSETTINGS_SCHEMA_DIR="$(dirname "$bin")/../data" GSETTINGS_BACKEND=memory
export GTK_A11Y=none GSK_RENDERER=cairo GDK_BACKEND=x11 WAYLAND_DISPLAY=
export COMMANDER_TEST_LOG=1 COMMANDER_TEST_WAIT=1
display=-a
if xvfb-run --help | grep -q -- '--auto-display'; then display=-d; fi

src=$tmp/source
dst=$tmp/destination
mkdir -p "$src/sub" "$dst"
echo sample >"$src/sub/alpha.txt"
echo other >"$src/sub/beta.txt"
echo sibling >"$src/other.txt"
export COMMANDER_TEST_SRC=$src COMMANDER_TEST_DST=$dst

run () {
  local keys="$1"
  shift
  echo "Testing $keys"
  env COMMANDER_TEST_KEY="$keys" "$@" \
    timeout 18 xvfb-run "$display" -w 0 -s "-screen 0 1280x800x24" dbus-run-session -- \
    env G_DEBUG=fatal-criticals "$bin" >"$tmp/log" 2>&1
  grep -q 'TEST-STATE:' "$tmp/log"
}

# A pinned tab resists close until unpinned.
run 'ctrl-t action-pin-tab ctrl-w'
grep -Fq 'TEST-TABS: a=2/2 b=1/1' "$tmp/log"
grep -Fq 'pinned=1 locked=0' "$tmp/log"
run 'ctrl-t action-pin-tab action-pin-tab ctrl-w'
grep -Fq 'TEST-TABS: a=1/1 b=1/1' "$tmp/log"

# Navigating away from a locked folder keeps the original tab.
run 'action-lock-tab enter' COMMANDER_TEST_PICK="$src/sub"
grep -Fq 'TEST-TABS: a=2/2 b=1/1' "$tmp/log"
grep -Fq "patha=$src/sub " "$tmp/log"
run 'action-lock-tab enter ctrl-pgup' COMMANDER_TEST_PICK="$src/sub"
grep -Fq 'pinned=0 locked=1' "$tmp/log"
grep -Fq "patha=$src " "$tmp/log"

# Reopen restores the original active selection by file, including its
# quick filter and sort order.
run 'ctrl-t ctrl-pgup ctrl-w action-reopen-tab' COMMANDER_TEST_NAV=sub \
    COMMANDER_TEST_FILTER=alpha COMMANDER_TEST_SORT=size:desc \
    COMMANDER_TEST_PICK="$src/sub/alpha.txt"
grep -Fq 'TEST-TABS: a=2/2 b=1/1' "$tmp/log"
grep -Fq "patha=$src/sub sort=a-size:desc,b-name:asc selected=alpha.txt " "$tmp/log"
grep -Fq 'filter=1/active' "$tmp/log"

# Moving a tab to the other panel transfers its sort and filter.
run 'ctrl-t ctrl-pgup action-move-tab' COMMANDER_TEST_NAV=sub \
    COMMANDER_TEST_FILTER=alpha COMMANDER_TEST_SORT=size:desc
grep -Fq 'TEST-TABS: a=1/1 b=2/2' "$tmp/log"
grep -Fq 'sort=a-name:asc,b-size:desc ' "$tmp/log"
grep -Fq 'filter=1/active' "$tmp/log"
