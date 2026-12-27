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

state=(COMMANDER_TEST_NAV=sub COMMANDER_TEST_FILTER=alpha COMMANDER_TEST_SORT=size:desc
       COMMANDER_TEST_PICK="$src/sub/alpha.txt")
# Duplicate the folder, with independent history, selection, filter and sort.
run 'ctrl-t' "${state[@]}"
grep -Fq 'TEST-TABS: a=2/2 b=1/1' "$tmp/log"
grep -Fq "hist=0-0/1-0 patha=$src/sub sort=a-name:asc,b-name:asc selected=- " "$tmp/log"
grep -Fq 'filter=2/inactive' "$tmp/log"

# Return to the first tab and verify the full snapshot.
run 'ctrl-t ctrl-pgup' "${state[@]}"
grep -Fq 'TEST-TABS: a=1/2 b=1/1' "$tmp/log"
grep -Fq "hist=2-0/1-0 patha=$src/sub sort=a-size:desc,b-name:asc selected=alpha.txt " "$tmp/log"
grep -Fq 'filter=1/active' "$tmp/log"

# Navigate in one tab only, then wrap around in both directions.
run 'ctrl-t ctrl-pgdn enter ctrl-pgup' COMMANDER_TEST_PICK="$src/sub"
grep -Fq 'TEST-TABS: a=2/2 b=1/1' "$tmp/log"
grep -Fq "hist=0-0/1-0 patha=$src " "$tmp/log"

# Closing the second tab brings back the original forward branch.
run 'alt-left ctrl-t ctrl-w alt-right ctrl-w' COMMANDER_TEST_NAV=sub
grep -Fq 'TEST-TABS: a=1/1 b=1/1' "$tmp/log"
grep -Fq "hist=2-0/1-0 patha=$src/sub " "$tmp/log"

# Each pane keeps its own tabs, even after changing layout.
run 'ctrl-t tab ctrl-t ctrl-t stack ctrl-pgup'
grep -Fq 'TEST-TABS: a=2/2 b=2/3' "$tmp/log"
grep -Fq 'active=b ' "$tmp/log"

# A viewer takes precedence over closing an underlying folder tab.
run 'ctrl-t ctrl-pgup F3 ctrl-w' COMMANDER_TEST_PICK="$src/other.txt" COMMANDER_TEST_CONFIRM=yes
grep -Fq 'viewer=closed' "$tmp/log"
grep -Fq 'TEST-TABS: a=1/2 b=1/1' "$tmp/log"
