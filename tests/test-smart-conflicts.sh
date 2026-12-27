#!/usr/bin/env bash
# Drive the actual conflict responses and ensure nothing is committed
# before the entire selection is ready, including asynchronous choices.
set -euo pipefail
binary=${1:-./build/src/commander}
root=$(mktemp -d /tmp/commander-smart.XXXXXXXX)
trap 'rm -rf -- "$root"' EXIT
trap 'echo "Failed at line $LINENO"; cat "$root/log"' ERR
export HOME=$root/home XDG_RUNTIME_DIR=$root/runtime
export XDG_CONFIG_HOME=$HOME/.config XDG_STATE_HOME=$HOME/.local/state
export XDG_CACHE_HOME=$HOME/.cache XDG_DATA_HOME=$HOME/.local/share
mkdir -m 700 "$HOME" "$XDG_RUNTIME_DIR"
export GSETTINGS_SCHEMA_DIR="$(dirname "$binary")/../data" GSETTINGS_BACKEND=keyfile
export GDK_BACKEND=x11 WAYLAND_DISPLAY= GSK_RENDERER=cairo GTK_A11Y=none
export COMMANDER_TEST_LOG=1 COMMANDER_TEST_WAIT=1
display=-a
if xvfb-run --help | grep -q -- '--auto-display'; then display=-d; fi
gsettings set moushkov.vladimir.commander verify-copies true

fixture () {
  src=$root/$1/source
  dst=$root/$1/destination
  mkdir -p "$src" "$dst"
}

transfer () {
  env COMMANDER_TEST_SRC="$src" COMMANDER_TEST_DST="$dst" \
      COMMANDER_TEST_KEY="$1" COMMANDER_TEST_CONFIRM="$2" \
      timeout 22 xvfb-run "$display" -w 0 dbus-run-session -- \
      env G_DEBUG=fatal-criticals "$binary" >"$root/log" 2>&1
  grep -q 'TEST-STATE:' "$root/log"
  grep -q 'TEST-RESULT:' "$root/log"
  ! compgen -G "$dst/.commander-*" >/dev/null
}

fixture newer
for f in a b c; do
  echo incoming >"$src/$f"
  echo original >"$dst/$f"
  touch -d @1600000000 "$src/$f" "$dst/$f"
done
touch -d @1600000001 "$src/a" "$dst/b"
COMMANDER_TEST_BACKUP=1 transfer F6 newer-all
[[ $(cat "$dst/a") == incoming && $(cat "$dst/a.bak") == original && ! -e "$src/a" ]]
for f in b c; do
  [[ $(cat "$dst/$f") == original && -e "$src/$f" && ! -e "$dst/$f.bak" ]]
done
grep -q '2 skipped' "$root/log"
grep -q 'Backup .*a.bak' "$root/log"

fixture identical
for f in a b c; do
  echo first >"$dst/$f"
  cp "$dst/$f" "$src/$f"
done
echo other >"$src/b"
transfer F6 identical-all,keep-both
[[ -e "$src/a" && -e "$src/c" && ! -e "$src/b" && $(cat "$dst/b (2)") == other ]]
[[ $(grep -c 'Skipped identical file' "$root/log") == 2 ]]
[[ $(grep -c 'TEST-CONFLICT:' "$root/log") == 2 ]]

fixture rename
echo first >"$dst/a"
echo other >"$src/a"
COMMANDER_TEST_NEW_NAME="New file — Σ.txt" transfer F5 rename
cmp "$src/a" "$dst/New file — Σ.txt"
[[ $(cat "$dst/a") == first ]]
echo reserved >"$src/planned"
COMMANDER_TEST_NEW_NAME=planned transfer F6 rename
[[ ! -e "$dst/planned" && -e "$src/a" && $(cat "$dst/a") == first ]]
COMMANDER_TEST_NEW_NAME="../escape" transfer F6 rename
[[ ! -e "$root/rename/escape" && -e "$src/a" && $(cat "$dst/a") == first ]]

fixture backups
echo old >"$dst/a"
echo older >"$dst/a.bak"
echo incoming >"$src/a"
echo reserved >"$src/a.bak.2"
COMMANDER_TEST_BACKUP=1 transfer F5 yes
[[ $(cat "$dst/a.bak") == older && $(cat "$dst/a.bak.3") == old ]]
cmp "$src/a.bak.2" "$dst/a.bak.2"
cmp "$src/a" "$dst/a"

fixture cancel
for f in a b; do
  echo old >"$dst/$f"
  echo incoming >"$src/$f"
done
COMMANDER_TEST_BACKUP=1 transfer F6 yes,no
[[ -e "$src/a" && -e "$src/b" && ! -e "$dst/a.bak" && $(cat "$dst/a") == old ]]

fixture space
# A sparse file exercises the warning without consuming the space.
capacity=$(df --output=size -B1 "$dst" |tail -1)
truncate -s "$((capacity + 1048576))" "$src/large"
transfer F5 no
grep -q 'TEST-SPACE:' "$root/log"
[[ ! -e "$dst/large" && -e "$src/large" ]]

# Modify only staged data after one file is finished and before its
# sibling has copied. Verification must protect the existing folder.
fixture verify
mkdir "$src/tree" "$dst/tree"
echo existing >"$dst/tree/a"
for f in a b; do echo original >"$src/tree/$f"; done
(
  for _ in {1..500}; do
    for staged in "$dst"/.commander-copy-*/item/*; do
      if [[ -s "$staged" ]]; then
        echo mismatch >"$staged"
        exit 0
      fi
    done
    sleep .02
  done
  exit 1
) &
writer=$!
COMMANDER_TEST_COPY_PAUSE_MS=450 transfer F5 yes
wait "$writer"
grep -q 'staged copy does not match' "$root/log"
[[ $(cat "$src/tree/a") == original && $(cat "$src/tree/b") == original ]]
[[ $(cat "$dst/tree/a") == existing && ! -e "$dst/tree/b" ]]
