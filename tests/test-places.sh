#!/usr/bin/env bash
# Open sidebar rows in either panel and restore only isolated Trash fixtures.
set -Eeuo pipefail
bin=${1:-./build/src/commander}
tmp=$(mktemp -d /tmp/commander-places.XXXXXXXX)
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

run 'action-places' COMMANDER_TEST_PLACE=home
grep -Fq "patha=$HOME " "$tmp/log"
run 'ctrl-d tab action-places' COMMANDER_TEST_PLACE=bookmarks
grep -q 'TEST-PLACES: open bookmarks' "$tmp/log"
grep -q 'active=b ' "$tmp/log"
grep -q 'entries=2/2' "$tmp/log"
run 'action-places' COMMANDER_TEST_PLACE=recent
grep -q 'TEST-PLACES: open recent' "$tmp/log"

# Some installations have no GVfs Trash backend. Use a private session bus
# so the daemon picks up the temporary data home.
if ! dbus-run-session -- gio info trash:/// >"$tmp/log" 2>&1; then
  echo 'Places passed. GVfs Trash backend unavailable.'
  exit 0
fi
tag=${tmp##*/}
document="$tag-document.txt"
collection="$tag-collection"
echo original >"$HOME/$document"
mkdir "$HOME/$collection"
echo nested >"$HOME/$collection/item"
dbus-run-session -- gio trash "$HOME/$document" "$HOME/$collection"
trash=$XDG_DATA_HOME/Trash/files
[[ -f $trash/$document && -f $trash/$collection/item ]]

run 'action-trash'
grep -q 'entries=2/0' "$tmp/log"
src='trash:///'
# Restrict every selection to these fixtures even if a GVfs backend also
# discovers an unrelated trash folder on a removable device.
export COMMANDER_TEST_FILTER="$tag"
run 'action-restore' COMMANDER_TEST_CONFIRM=no
[[ ! -e $HOME/$document && -f $trash/$document ]]
echo newer >"$HOME/$document"
run 'action-restore' COMMANDER_TEST_PICK="trash:///$document"
grep -q 'TEST-DIALOG: Restored 0 of 1' "$tmp/log"
[[ $(cat "$HOME/$document") == newer && $(cat "$trash/$document") == original ]]
mv "$HOME/$document" "$HOME/newer.txt"
run 'action-restore'
[[ $(cat "$HOME/$document") == original && $(cat "$HOME/$collection/item") == nested ]]
[[ ! -e $trash/$document && ! -e $trash/$collection ]]
echo 'Places and Trash restore passed'
