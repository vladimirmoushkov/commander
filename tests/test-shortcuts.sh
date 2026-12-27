#!/usr/bin/env bash
# Drive the productivity shortcuts in a private HOME.
set -euo pipefail
bin=${1:-./build/src/commander}
tmp=$(mktemp -d /tmp/commander-shortcuts.XXXXXXXX)
trap 'rm -rf -- "$tmp"' EXIT
trap 'echo "Failed at line $LINENO"; tail -40 "$tmp/log"' ERR
export HOME=$tmp/home XDG_RUNTIME_DIR=$tmp/runtime
export XDG_CONFIG_HOME=$HOME/.config XDG_STATE_HOME=$HOME/.local/state
export XDG_CACHE_HOME=$HOME/.cache XDG_DATA_HOME=$HOME/.local/share
mkdir -m 700 "$HOME" "$XDG_RUNTIME_DIR"
export GSETTINGS_SCHEMA_DIR="$(dirname "$bin")/../data" GSETTINGS_BACKEND=keyfile
export GTK_A11Y=none GSK_RENDERER=cairo GDK_BACKEND=x11 WAYLAND_DISPLAY=
export COMMANDER_TEST_LOG=1 COMMANDER_TEST_WAIT=1 COMMANDER_TEST_CONFIRM=yes
display=-a
if xvfb-run --help | grep -q -- '--auto-display'; then display=-d; fi

fixture () {
  src=$tmp/$1/source
  dst=$tmp/$1/destination
  mkdir -p "$src" "$dst"
  echo sample >"$src/a.txt"
  echo "Testing $1"
}

run () {
  local keys="$1"
  shift
  : >"$tmp/log"
  env COMMANDER_TEST_SRC="$src" COMMANDER_TEST_DST="$dst" COMMANDER_TEST_KEY="$keys" "$@" \
    timeout 18 xvfb-run "$display" -w 0 -s "-screen 0 1280x800x24" dbus-run-session -- \
    env G_DEBUG=fatal-criticals "$bin" >"$tmp/log" 2>&1
  grep -q 'TEST-STATE:' "$tmp/log"
}

schema=moushkov.vladimir.commander
bind_panel () {
  gsettings set "$schema" panel-shortcuts "$1"
}

fixture remap
bind_panel "{'new-tab': '<Shift><Control>j', 'view': ''}"
run 'ctrl-t F3'
grep -q 'TEST-TABS: a=1/1 b=1/1' "$tmp/log"
grep -q 'viewer=closed' "$tmp/log"
run 'ctrl-shift-j'
grep -q 'TEST-TABS: a=2/2 b=1/1' "$tmp/log"
run 'ctrl-l ctrl-shift-j'
grep -q 'TEST-TABS: a=1/1 b=1/1' "$tmp/log"
run 'ctrl-o ctrl-t'
grep -q 'TEST-TABS: a=1/1 b=1/1' "$tmp/log"
run 'ctrl-grave ctrl-shift-j'
grep -q 'terminal=a' "$tmp/log"
grep -q 'TEST-TABS: a=1/1 b=1/1' "$tmp/log"

fixture swap
bind_panel "{'new-tab': 'F3', 'view': '<Control>t'}"
run 'F3'
grep -q 'TEST-TABS: a=2/2 b=1/1' "$tmp/log"
run 'ctrl-t'
grep -q 'viewer=open viewfile=a.txt' "$tmp/log"

fixture invalid
bind_panel "{'view': '<Control>t', 'new-tab': '<Ctrl>q', 'search-files': 'r'}"
run 'ctrl-t'
grep -q 'TEST-TABS: a=2/2 b=1/1' "$tmp/log"
grep -q 'viewer=closed' "$tmp/log"
gsettings set "$schema" shortcut-aliases "{'J': 'new-tab'}"
bind_panel "{'view': '<Control><Shift>j'}"
run 'ctrl-shift-j'
grep -q 'TEST-TABS: a=2/2 b=1/1' "$tmp/log"
grep -q 'viewer=closed' "$tmp/log"

fixture custom
gsettings reset "$schema" shortcut-aliases
gsettings set "$schema" custom-commands "[('test-id', 'One <two> & three', 'touch marker')]"
bind_panel "{'new-tab': '<Shift><Control>j', 'custom:test-id': '<Ctrl><Shift>j'}"
run 'ctrl-shift-j'
[[ ! -e $src/marker ]]
grep -q 'TEST-TABS: a=1/1 b=1/1' "$tmp/log"
bind_panel "{'custom:test-id': '<Ctrl><Shift>j'}"
run 'F4 ctrl-shift-j'
grep -q 'viewer=open viewfile=a.txt' "$tmp/log"
[[ ! -e $src/marker ]]
run 'ctrl-p'
grep -q 'dialog=1' "$tmp/log"
[[ ! -e $src/marker ]]
run 'ctrl-shift-j'
[[ -f $src/marker ]]
fixture deleted
gsettings reset "$schema" custom-commands
run 'ctrl-shift-j'
[[ ! -e $src/marker ]]
grep -q 'dialog=0' "$tmp/log"

fixture dock
gsettings reset "$schema" panel-shortcuts
run 'F4 F1 F1 ctrl-f'
grep -q 'viewer=open .*search=on .*bottom=viewer' "$tmp/log"
run 'F3 F1 escape'
grep -q 'viewer=open .*bottom=viewer help=closed' "$tmp/log"
run 'F3 ctrl-grave tab ctrl-w escape'
grep -q 'viewer=open .*terminal=a active=a bottom=terminal' "$tmp/log"
run 'ctrl-grave F3 ctrl-grave'
grep -q 'viewer=open .*terminal=a active=a bottom=terminal' "$tmp/log"
run 'F3 ctrl-l ctrl-w'
grep -q 'viewer=open .*bottom=viewer' "$tmp/log"
run 'ctrl-grave F1 F1 ctrl-f'
grep -q 'TEST-DOCK: lists=1/1 terminal-search=1' "$tmp/log"
