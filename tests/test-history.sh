#!/usr/bin/env bash
# Drive the actual window actions, file jobs, history and undo in a private HOME.
set -euo pipefail
bin=${1:-./build/src/commander}
tmp=$(mktemp -d /tmp/commander-history.XXXXXXXX)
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

fixture navigation
run 'tab'
grep -q 'source=no/yes direction=Copy ←' "$tmp/log"
run 'ctrl-l'
grep -q 'editing=1' "$tmp/log"
run 'ctrl-l tab'
grep -q 'source=no/yes .*editing=0' "$tmp/log"
grep -Fq "patha=$src " "$tmp/log"
run 'ctrl-l tab tab'
grep -q 'source=yes/no .*editing=0' "$tmp/log"
touch "$src/.hidden"
run 'ctrl-h ctrl-r'
grep -q 'entries=2/0' "$tmp/log"
run '' COMMANDER_TEST_EDIT_PATH=/
grep -q 'patha=/ ' "$tmp/log"
mkdir -p "$src/a/b"
run 'alt-left alt-left alt-right alt-left' COMMANDER_TEST_NAV='a b'
grep -Fq "patha=$src " "$tmp/log"

fixture toolbar
run 'bar-copy history'
cmp "$src/a.txt" "$dst/a.txt"
grep -q 'undo=1 dialog=1' "$tmp/log"
fixture batch
mkdir "$src/sub"
echo nested >"$src/sub/b"
ln -s ../a.txt "$src/sub/link"
run 'F5 ctrl-z'
grep -q 'TEST-UNDO: Copy · 2 items' "$tmp/log"
[[ -z $(ls -A "$dst") && -L $src/sub/link ]]
run 'F6 ctrl-z'
grep -q 'TEST-UNDO: Move · 2 items' "$tmp/log"
[[ -z $(ls -A "$dst") && -L $src/sub/link && $(cat "$src/sub/b") == nested ]]

fixture rename
run 'F2 ctrl-z' COMMANDER_TEST_ANSWER=renamed
grep -q 'TEST-UNDO: Rename' "$tmp/log"
[[ -f $src/a.txt && ! -e $src/renamed ]]
fixture swapped
mv "$src/a.txt" "$src/1.txt"
echo bigger-text >"$src/2.txt"
run 'ctrl-z' COMMANDER_TEST_SORT=size:desc COMMANDER_TEST_MRENAME='{n}{ext}'
grep -q 'TEST-UNDO: Mass rename' "$tmp/log"
[[ $(cat "$src/1.txt") == sample && $(cat "$src/2.txt") == bigger-text ]]

fixture folder
run 'F7 ctrl-z' COMMANDER_TEST_ANSWER=docs
grep -q 'TEST-UNDO: New folder' "$tmp/log"
[[ ! -e $src/docs ]]
fixture trash
run 'delete ctrl-z'
grep -q 'TEST-UNDO: Trash' "$tmp/log"
[[ $(cat "$src/a.txt") == sample ]]
fixture nestedtrash
mkdir -p "$src/NestedTrash/NestedTrashSub"
echo inside >"$src/NestedTrash/NestedTrashSub/NestedTrash.txt"
echo sibling >"$src/NestedTrashOther.txt"
run 'ctrl-f action-sort-name action-select-pattern delete ctrl-z' COMMANDER_TEST_ANSWER='*' \
  COMMANDER_TEST_SEARCH='NestedTrash' COMMANDER_TEST_SEARCH_TAB=1
grep -q 'TEST-SEARCH: 4 results' "$tmp/log"
grep -q 'TEST-UNDO: Trash · 2 items' "$tmp/log"
grep -qx inside "$src/NestedTrash/NestedTrashSub/NestedTrash.txt"
grep -qx sibling "$src/NestedTrashOther.txt"
grep -qx sample "$src/a.txt"
fixture stack
run 'F5 F7 ctrl-z ctrl-z' COMMANDER_TEST_ANSWER=docs
[[ $(grep -c 'TEST-UNDO:' "$tmp/log") == 2 && ! -e $src/docs && ! -e $dst/a.txt ]]

fixture conflict
echo old >"$dst/a.txt"
run 'F5 ctrl-z' COMMANDER_TEST_CONFIRM=keep-both
grep -q 'TEST-UNDO: Copy' "$tmp/log"
[[ $(cat "$dst/a.txt") == old && ! -e "$dst/a (2).txt" ]]
run 'F5 ctrl-z'
grep -q 'Undo unavailable' "$tmp/log"
[[ $(cat "$dst/a.txt") == sample ]]

# Make a concurrent change after publication, before the next key is sent.
fixture occupied
(
  for _ in {1..500}; do
    if [[ -e "$dst/a.txt" ]]; then echo external >"$src/a.txt"; exit; fi
    sleep .02
  done
  exit 1
) &
writer=$!
run 'F6 ctrl-r ctrl-z'
wait "$writer"
grep -q 'Cannot undo operation' "$tmp/log"
[[ $(cat "$src/a.txt") == external && $(cat "$dst/a.txt") == sample ]]

fixture modified
mkdir "$src/sub"
echo original >"$src/sub/b"
(
  for _ in {1..500}; do
    if grep -q '^TEST-HISTORY: Copy' "$tmp/log"; then
      echo external >"$dst/sub/b"
      exit
    fi
    sleep .02
  done
  exit 1
) &
writer=$!
run 'F5 ctrl-r ctrl-z'
wait "$writer"
grep -q 'Cannot undo operation' "$tmp/log"
[[ $(cat "$dst/sub/b") == external && -f $dst/a.txt ]]

fixture nested
mkdir "$src/existing"
run 'F7 ctrl-z' COMMANDER_TEST_ANSWER=existing/new/leaf
grep -q 'TEST-UNDO: New folder' "$tmp/log"
[[ -d $src/existing && ! -e $src/existing/new ]]

fixture invalid
for path in "../outside" "$tmp/invalid/absolute" "new/../outside"; do
  run 'F7' COMMANDER_TEST_ANSWER="$path"
  grep -q 'TEST-DIALOG: Invalid name' "$tmp/log"
  [[ ! -e $tmp/invalid/outside && ! -e $tmp/invalid/absolute && ! -e $src/outside ]]
done
