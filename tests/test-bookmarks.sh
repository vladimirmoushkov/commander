#!/usr/bin/env bash
# Exercise the window shortcuts, dialog actions and persistence in a private HOME.
set -euo pipefail
bin=${1:-./build/src/commander}
tmp=$(mktemp -d /tmp/commander-bookmarks.XXXXXXXX)
trap 'rm -rf -- "$tmp"' EXIT
trap 'echo "Failed at line $LINENO"; tail -40 "$tmp/log"' ERR
export HOME=$tmp/home XDG_RUNTIME_DIR=$tmp/runtime
export XDG_CONFIG_HOME=$HOME/.config XDG_STATE_HOME=$HOME/.local/state
export XDG_CACHE_HOME=$HOME/.cache XDG_DATA_HOME=$HOME/.local/share
mkdir -m 700 "$HOME" "$XDG_RUNTIME_DIR"
export GSETTINGS_SCHEMA_DIR="$(dirname "$bin")/../data" GSETTINGS_BACKEND=keyfile
export GTK_A11Y=none GSK_RENDERER=cairo GDK_BACKEND=x11 WAYLAND_DISPLAY=
export COMMANDER_TEST_LOG=1 COMMANDER_TEST_WAIT=1
display=-a
if xvfb-run --help | grep -q -- '--auto-display'; then display=-d; fi
src="$tmp/Dir <A> & B"
dst="$tmp/destination"
mkdir -p "$src" "$dst"
touch "$src/one" "$src/two"

run () {
  local keys="$1"
  shift
  : >"$tmp/log"
  env COMMANDER_TEST_SRC="$src" COMMANDER_TEST_DST="$dst" COMMANDER_TEST_KEY="$keys" "$@" \
    timeout 18 xvfb-run "$display" -w 0 -s "-screen 0 1280x800x24" dbus-run-session -- \
    env G_DEBUG=fatal-criticals "$bin" >"$tmp/log" 2>&1
  grep -q 'TEST-STATE:' "$tmp/log"
}

bookmarks () {
  gsettings get moushkov.vladimir.commander bookmarks
}

run ctrl-b
grep -q 'dialog=1' "$tmp/log"
run ctrl-d
[[ $(bookmarks) == *'Dir <A> & B'* ]]
first=$(bookmarks)
run ctrl-b COMMANDER_TEST_BOOKMARK_ACTION=add
[[ $(bookmarks) == "$first" ]]
run ctrl-b COMMANDER_TEST_BOOKMARK_ACTION=rename COMMANDER_TEST_ANSWER='  A & <B>  '
[[ $(bookmarks) == *"'A & <B>'"* ]]
renamed=$(bookmarks)
run ctrl-b COMMANDER_TEST_BOOKMARK_ACTION=rename COMMANDER_TEST_ANSWER=''
[[ $(bookmarks) == "$renamed" ]]

# Opening from a different folder must use the saved URI, not the label.
run ctrl-b COMMANDER_TEST_SRC="$dst" COMMANDER_TEST_BOOKMARK_ACTION=open
grep -Fq "patha=$src " "$tmp/log"
grep -q 'dialog=0' "$tmp/log"
run ctrl-b COMMANDER_TEST_BOOKMARK_ACTION=other
grep -q 'entries=2/2' "$tmp/log"
grep -q 'active=b ' "$tmp/log"
grep -q 'dialog=0' "$tmp/log"
run ctrl-b COMMANDER_TEST_BOOKMARK_ACTION=remove
[[ $(bookmarks) == *'[]' ]]
run ctrl-b COMMANDER_TEST_BOOKMARK_ACTION=add
[[ $(bookmarks) == "$first" ]]
run ctrl-d
[[ $(bookmarks) == *'[]' ]]

# A local-only VFS keeps this offline while exercising remote URI handling.
run ctrl-d GIO_USE_VFS=local COMMANDER_TEST_SRC='sftp://reader:password@example.invalid/folder?token=abcd'
[[ $(bookmarks) == *'sftp://reader@example.invalid/folder'* ]]
[[ $(bookmarks) != *password* && $(bookmarks) != *token* ]]
echo 'Bookmarks passed'
