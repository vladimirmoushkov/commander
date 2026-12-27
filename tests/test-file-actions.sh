#!/usr/bin/env bash
# Drive the actual window commands in isolated folder and settings fixtures.
set -Eeuo pipefail
bin=${1:-./build/src/commander}
tmp=$(mktemp -d /tmp/commander-actions.XXXXXXXX)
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
src="$tmp/source"
dst="$tmp/destination"
mkdir -p "$src/sub" "$dst"
echo sample >"$src/a.txt"
echo other >"$src/a (2).txt"
echo nested >"$src/sub/b.txt"

run () {
  local keys="$1"
  shift
  echo "Testing $keys"
  env COMMANDER_TEST_SRC="$src" COMMANDER_TEST_DST="$dst" COMMANDER_TEST_KEY="$keys" "$@" \
    timeout 18 xvfb-run "$display" -w 0 dbus-run-session -- \
    env G_DEBUG=fatal-criticals "$bin" >"$tmp/log" 2>&1
  grep -q 'TEST-STATE:' "$tmp/log"
}

run 'shift-f4' COMMANDER_TEST_ANSWER=empty
[[ -f $src/empty && ! -s $src/empty ]]
grep -q 'TEST-HISTORY: New file' "$tmp/log"
run 'shift-f4' COMMANDER_TEST_ANSWER=a.txt
grep -q 'TEST-DIALOG: Cannot create file' "$tmp/log"
[[ $(cat "$src/a.txt") == sample ]]
run 'shift-f4' COMMANDER_TEST_ANSWER=../escape
grep -q 'TEST-DIALOG: Invalid name' "$tmp/log"
[[ ! -e $tmp/escape ]]
run 'shift-f4 ctrl-z' COMMANDER_TEST_ANSWER=undo
grep -q 'TEST-UNDO: New file' "$tmp/log"
[[ ! -e $src/undo ]]

run 'kp-subtract' COMMANDER_TEST_ANSWER='*.TXT'
grep -q 'TEST-UI: .*count=2' "$tmp/log"
run 'kp-add' COMMANDER_TEST_ANSWER='a*.txt' COMMANDER_TEST_PICK="$src/sub"
grep -q 'TEST-UI: .*count=3' "$tmp/log"
run 'ctrl-shift-c action-copy-name' COMMANDER_TEST_PICK="$src/a (2).txt"
grep -Fxq "TEST-COPY-TEXT: $src/a (2).txt" "$tmp/log"
grep -Fxq "TEST-COPY-TEXT: a (2).txt" "$tmp/log"
run 'alt-enter' COMMANDER_TEST_PICK="$src/sub"
grep -Fq "TEST-PROPERTIES: $src/sub" "$tmp/log"
grep -q '1 file' "$tmp/log"
run 'action-open-in-tab' COMMANDER_TEST_PICK="$src/sub"
grep -q 'TEST-TABS: a=2/2' "$tmp/log"
grep -Fq "patha=$src/sub " "$tmp/log"

run 'action-duplicate' COMMANDER_TEST_PICK="$src/a.txt"
cmp "$src/a.txt" "$src/a (3).txt"
[[ $(cat "$src/a (2).txt") == other ]]
run 'action-duplicate ctrl-z' COMMANDER_TEST_PICK="$src/sub"
grep -q 'TEST-UNDO: Duplicate' "$tmp/log"
[[ ! -e "$src/sub (2)" && -e $src/sub/b.txt ]]

run 'action-compress' COMMANDER_TEST_ANSWER=bundle
python3 - "$src/bundle.zip" <<'PY'
import sys, zipfile
with zipfile.ZipFile(sys.argv[1]) as archive:
    assert archive.testzip() is None
    assert archive.read('sub/b.txt') == b'nested\n'
    assert archive.read('a.txt') == b'sample\n'
    assert archive.read('empty') == b''
PY
run 'action-compress' COMMANDER_TEST_ANSWER=a.txt COMMANDER_TEST_PICK="$src/a.txt"
[[ -s $src/a.txt.zip ]]
cp "$src/bundle.zip" "$tmp/original.zip"
run 'action-compress' COMMANDER_TEST_ANSWER=bundle.zip COMMANDER_TEST_PICK="$src/a.txt"
grep -q 'TEST-DIALOG: Cannot create archive' "$tmp/log"
cmp "$src/bundle.zip" "$tmp/original.zip"
run 'action-symlink' COMMANDER_TEST_ANSWER=link COMMANDER_TEST_PICK="$src/a.txt"
[[ $(readlink "$src/link") == "$src/a.txt" ]]
run 'action-compress' COMMANDER_TEST_ANSWER=failed COMMANDER_TEST_PICK="$src/link"
grep -q 'TEST-DIALOG: Cannot create archive' "$tmp/log"
[[ ! -e $src/failed.zip ]]
[[ -z $(find "$src" -name '.commander-*' -print -quit) ]]
