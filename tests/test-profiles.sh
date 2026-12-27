#!/usr/bin/env bash
set -euo pipefail
bin=$(realpath "${1:-./build/src/commander}")
tmp=$(mktemp -d /tmp/commander-profiles.XXXXXXXX)
trap 'rm -rf -- "$tmp"' EXIT
trap 'echo "Failed at line $LINENO"; tail -40 "$tmp/log"' ERR
export HOME=$tmp/home XDG_RUNTIME_DIR=$tmp/runtime GSETTINGS_BACKEND=keyfile
export XDG_CONFIG_HOME=$HOME/.config XDG_STATE_HOME=$HOME/.local/state
export XDG_CACHE_HOME=$HOME/.cache XDG_DATA_HOME=$HOME/.local/share
mkdir -m 700 "$HOME" "$XDG_RUNTIME_DIR" "$tmp/src" "$tmp/dst"
export GSETTINGS_SCHEMA_DIR="$(dirname "$bin")/../data"
export GTK_A11Y=none GSK_RENDERER=cairo GDK_BACKEND=x11 WAYLAND_DISPLAY=
export COMMANDER_TEST_SRC=$tmp/src COMMANDER_TEST_DST=$tmp/dst
export COMMANDER_TEST_LOG=1 COMMANDER_TEST_WAIT=1
display=-a
if xvfb-run --help | grep -q -- '--auto-display'; then display=-d; fi
profile="$tmp/portable settings.ini"
run () {
  echo "Testing $1"
  export COMMANDER_TEST_KEY="$1"
  shift
  env "$@" timeout 18 xvfb-run "$display" -w 0 -s "-screen 0 640x480x24" dbus-run-session -- \
    env G_DEBUG=fatal-criticals "$bin" --config-file "$profile" >"$tmp/log" 2>&1
  grep -q 'TEST-STATE:' "$tmp/log"
}
echo one >"$tmp/src/Draft A.TXT"
echo two >"$tmp/src/Draft B.TXT"
touch "$tmp/src/.private"
run 'escape' COMMANDER_TEST_MRENAME='{n:3}-{name}{ext}' COMMANDER_TEST_RENAME_FIND='Draft ' \
  COMMANDER_TEST_RENAME_REPLACE='New-' COMMANDER_TEST_RENAME_CASE=lower
grep -qx one "$tmp/src/001-new-a.TXT"
grep -qx two "$tmp/src/002-new-b.TXT"
run 'escape' COMMANDER_TEST_MRENAME='{name}{ext}' COMMANDER_TEST_RENAME_FIND=new \
  COMMANDER_TEST_RENAME_REPLACE='../bad'
grep -q 'TEST-MRENAME: collision' "$tmp/log"
grep -qx one "$tmp/src/001-new-a.TXT"
run 'ctrl-h action-git-status'
grep -q '^show-hidden=true' "$profile"
grep -q '^git-status=true' "$profile"
[[ $(gsettings get moushkov.vladimir.commander show-hidden) == false ]]
run 'escape'
grep -q 'entries=3/0' "$tmp/log"
echo '[Other]' >"$tmp/other"
if "$bin" --config-file "$tmp/other" >"$tmp/log" 2>&1; then exit 1; fi
grep -q 'Cannot open profile' "$tmp/log"
grep -Fqx '[Other]' "$tmp/other"

# Second activation completes immediately and the original process stays alive.
timeout 18 xvfb-run "$display" -w 0 dbus-run-session -- bash -eu -c '
  COMMANDER_TEST_KEY=escape COMMANDER_TEST_WAIT=5 "$1" &
  first=$!
  gdbus wait --session --timeout 4 moushkov.vladimir.commander
  timeout 3 "$1"
  kill -0 "$first"
  wait "$first"
' bash "$bin" >"$tmp/log" 2>&1
grep -q TEST-STATE "$tmp/log"
