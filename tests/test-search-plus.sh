#!/usr/bin/env bash
# Exercise real search criteria, history and result tabs in a private profile.
set -euo pipefail
bin=${1:-./build/src/commander}
tmp=$(mktemp -d /tmp/commander-search-plus.XXXXXXXX)
trap 'rm -rf -- "$tmp"' EXIT
trap 'echo "Failed at line $LINENO"; tail -40 "$tmp/log"' ERR
export HOME=$tmp/home XDG_RUNTIME_DIR=$tmp/runtime
export XDG_CONFIG_HOME=$HOME/.config XDG_STATE_HOME=$HOME/.local/state
export XDG_CACHE_HOME=$HOME/.cache XDG_DATA_HOME=$HOME/.local/share
mkdir -m 700 "$HOME" "$XDG_RUNTIME_DIR"
export GSETTINGS_SCHEMA_DIR="$(dirname "$bin")/../data" GSETTINGS_BACKEND=keyfile
export GTK_A11Y=none GSK_RENDERER=cairo GDK_BACKEND=x11 WAYLAND_DISPLAY=
export COMMANDER_TEST_LOG=1 COMMANDER_TEST_WAIT=1
src=$tmp/src
export COMMANDER_TEST_SRC=$src COMMANDER_TEST_DST=$tmp/dst
mkdir -p "$src/sub" "$src/build" "$src/sub/Scratch" "$tmp/dst"
echo Äpfel >"$src/sub/today.TXT"
echo Äpfel >"$src/build/today.TXT"
echo Äpfel >"$src/sub/Scratch/today.TXT"
echo Äpfel >"$src/sub/today.bak"
echo apples >"$src/sub/today.txt"
touch "$src/week" "$src/month"
touch -d "$(date -d "$(date +%u) days ago" +%F) 12:00" "$src/week"
touch -d "$(date -d "$(date +%-d) days ago" +%F) 12:00" "$src/month"
display=-a
if xvfb-run --help | grep -q -- '--auto-display'; then display=-d; fi
schema=moushkov.vladimir.commander

run () {
  local query=$1
  shift
  echo "Testing '$query' $*"
  env COMMANDER_TEST_SEARCH="$query" COMMANDER_TEST_KEY=ctrl-f "$@" \
    timeout 18 xvfb-run "$display" -w 0 -s "-screen 0 640x480x24" dbus-run-session -- \
    env G_DEBUG=fatal-criticals "$bin" >"$tmp/log" 2>&1
  grep -q 'TEST-STATE:' "$tmp/log"
}

run 'today' COMMANDER_TEST_SEARCH_RANGE=1 COMMANDER_TEST_SEARCH_WITHIN=SUB/ \
  COMMANDER_TEST_SEARCH_TAB=1
grep -q 'TEST-SEARCH: 5 results$' "$tmp/log"
grep -q 'TEST-SEARCH-VISIBLE: 4' "$tmp/log"
grep -q 'TEST-TABS: a=2/2 b=1/1' "$tmp/log"
grep -q 'entries=4/0' "$tmp/log"
[[ $(gsettings get "$schema" search-history) == *'[]' ]]

run 'week' COMMANDER_TEST_SEARCH_RANGE=3
grep -q 'TEST-SEARCH: 1 result$' "$tmp/log"
run 'month' COMMANDER_TEST_SEARCH_RANGE=4
grep -q 'TEST-SEARCH: 1 result$' "$tmp/log"

# Load a saved search created before name excludes and case switches existed.
gsettings set "$schema" saved-searches "[['Legacy','0','1','month','','','','','']]"
run 'today' COMMANDER_TEST_SEARCH_SAVE=1
grep -q 'TEST-SEARCH-HIT: month$' "$tmp/log"

# Criteria include the original name flags, folder pruning and text case.
gsettings set "$schema" remember-searches true
run '*.TXT' COMMANDER_TEST_SEARCH_MODE=1 COMMANDER_TEST_SEARCH_CONTENTS=äpfel \
  COMMANDER_TEST_SEARCH_MATCH_NAMES=1 COMMANDER_TEST_SEARCH_FOLD_CONTENTS=1 \
  COMMANDER_TEST_SEARCH_SKIP_DIRS='build, Scratch' COMMANDER_TEST_SEARCH_SKIP_FILES='*.bak' \
  COMMANDER_TEST_SEARCH_RANGE=2
grep -q 'TEST-SEARCH: 1 result$' "$tmp/log"
grep -q 'TEST-SEARCH-HIT: sub/today.TXT$' "$tmp/log"
[[ $(gsettings get "$schema" search-history) != *"$src"* ]]
run '' COMMANDER_TEST_SEARCH_HISTORY=load
grep -q 'TEST-SEARCH: 1 result$' "$tmp/log"
grep -q 'TEST-SEARCH-HIT: sub/today.TXT$' "$tmp/log"
grep -q 'TEST-SEARCH-HISTORY: 1$' "$tmp/log"
run '' COMMANDER_TEST_SEARCH_HISTORY=clear
[[ $(gsettings get "$schema" search-history) == *'[]' ]]
run 'sftp://example.invalid/path'
[[ $(gsettings get "$schema" search-history) == *'[]' ]]
echo "Extended search tests passed"
