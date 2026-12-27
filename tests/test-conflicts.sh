#!/usr/bin/env bash
# Real conflict dialog, transfer workers and queue, using temporary files.
set -eu
binary=${1:-./build/src/commander}
root=$(mktemp -d /tmp/commander-conflicts.XXXXXXXX)
trap 'rm -rf -- "$root"' EXIT
trap 'echo "Failed at line $LINENO"; cat "$root/log"' ERR
export HOME=$root/home XDG_RUNTIME_DIR=$root/runtime
export XDG_CONFIG_HOME=$HOME/.config XDG_STATE_HOME=$HOME/.local/state
export XDG_CACHE_HOME=$HOME/.cache XDG_DATA_HOME=$HOME/.local/share
mkdir "$HOME" "$XDG_RUNTIME_DIR"
chmod 700 "$XDG_RUNTIME_DIR"
export GSETTINGS_SCHEMA_DIR="$(dirname "$binary")/../data" GSETTINGS_BACKEND=memory
export GDK_BACKEND=x11 WAYLAND_DISPLAY= GSK_RENDERER=cairo GTK_A11Y=none
export COMMANDER_TEST_LOG=1 COMMANDER_TEST_WAIT=1
display=-a
if xvfb-run --help | grep -q -- '--auto-display'; then display=-d; fi

fixture () {
  src=$root/$1/source
  dst=$root/$1/destination
  mkdir -p "$src" "$dst"
}

transfer () {
  echo "Testing $1 with $2"
  env COMMANDER_TEST_SRC="$src" COMMANDER_TEST_DST="$dst" \
      COMMANDER_TEST_KEY="$1" COMMANDER_TEST_CONFIRM="$2" \
      timeout 25 xvfb-run "$display" -w 0 dbus-run-session -- \
      env G_DEBUG=fatal-criticals "$binary" >"$root/log" 2>&1
  grep -q 'TEST-CONFLICT:' "$root/log"
  grep -q 'TEST-STATE:' "$root/log"
}

fixture individual
for file in a b c; do
  echo "new $file" > "$src/$file.txt"
  echo "old $file" > "$dst/$file.txt"
done
echo unopposed > "$src/d.txt"
transfer F6 yes,skip,keep-both
[[ $(cat "$dst/a.txt") == "new a" && ! -e "$src/a.txt" ]]
[[ $(cat "$dst/b.txt") == "old b" && $(cat "$src/b.txt") == "new b" ]]
[[ $(cat "$dst/c.txt") == "old c" && $(cat "$dst/c (2).txt") == "new c" ]]
[[ ! -e "$src/c.txt" && ! -e "$src/d.txt" && -e "$dst/d.txt" ]]

fixture keep
echo old >"$dst/photo.jpg"
echo old >"$dst/photo (2).jpg"
echo incoming >"$src/photo.jpg"
echo reserved >"$src/photo (3).jpg"
echo old >"$dst/log"
echo incoming >"$src/log"
transfer F5 keep-both-all
[[ $(grep -c 'TEST-CONFLICT:' "$root/log") == 1 ]]
cmp "$src/photo.jpg" "$dst/photo (4).jpg"
cmp "$src/photo (3).jpg" "$dst/photo (3).jpg"
cmp "$src/log" "$dst/log (2)"
[[ $(cat "$dst/photo (2).jpg") == old && $(cat "$dst/log") == old ]]

fixture skip
for file in a b c; do
  echo incoming >"$src/$file"
  echo original >"$dst/$file"
done
transfer F6 skip-all
[[ $(grep -c 'TEST-CONFLICT:' "$root/log") == 1 ]]
for file in a b c; do
  [[ $(cat "$src/$file") == incoming && $(cat "$dst/$file") == original ]]
done

# A later cancel aborts the entire preflight before moving even the first item.
echo new >"$src/0"
transfer F6 yes,no
[[ ! -e "$dst/0" && $(cat "$dst/a") == original && -e "$src/a" ]]

fixture folder
for name in reports.2026 reports.2027; do
  mkdir "$src/$name" "$dst/$name"
  echo incoming >"$src/$name/a"
  echo old >"$dst/$name/a"
done
echo old >"$dst/log"
echo incoming >"$src/log"
transfer F5 keep-both-all,yes
[[ $(grep -c 'TEST-CONFLICT:' "$root/log") == 2 ]]
cmp "$src/reports.2026/a" "$dst/reports.2026 (2)/a"
cmp "$src/reports.2027/a" "$dst/reports.2027 (2)/a"
[[ $(cat "$dst/reports.2026/a") == old && $(cat "$dst/log") == incoming ]]

fixture compare
head -c 70000 /dev/zero >"$src/a"
cp "$src/a" "$dst/a"
cp "$src/a" "$src/b"
cp "$src/a" "$dst/b"
printf x >>"$src/b"
printf y >>"$dst/b"
COMMANDER_TEST_COMPARE=1 transfer F5 skip,skip
grep -q 'TEST-COMPARE: Identical contents' "$root/log"
grep -q 'TEST-COMPARE: Different contents' "$root/log"

fixture changed
echo incoming >"$src/a"
echo old >"$dst/a"
(
  for _ in {1..500}; do
    if compgen -G "$dst/.commander-copy-*" >/dev/null; then
      echo newer >"$dst/a"
      exit 0
    fi
    sleep 0.02
  done
  exit 1
) &
editor=$!
COMMANDER_TEST_COPY_PAUSE_MS=500 transfer F5 yes
wait "$editor"
grep -q 'TEST-DIALOG:.*destination changed' "$root/log"
[[ $(cat "$dst/a") == newer && $(cat "$src/a") == incoming ]]

# Editing a nested file in place does not touch the parent folder timestamps.
# A merge must protect it even if the top-level conflict was confirmed.
for key in F5 F6; do
  fixture "nested-$key"
  mkdir -p "$src/photos/trip" "$dst/photos/trip"
  echo incoming >"$src/photos/trip/notes"
  echo original >"$dst/photos/trip/notes"
  (
    for _ in {1..500}; do
      if compgen -G "$dst/.commander-copy-*" >/dev/null; then
        echo newer >"$dst/photos/trip/notes"
        exit 0
      fi
      sleep .02
    done
    exit 1
  ) &
  editor=$!
  COMMANDER_TEST_COPY_PAUSE_MS=500 transfer "$key" yes
  wait "$editor"
  grep -q 'TEST-DIALOG:.*destination changed' "$root/log"
  [[ $(cat "$src/photos/trip/notes") == incoming && $(cat "$dst/photos/trip/notes") == newer ]]
  ! compgen -G "$dst/.commander-copy-*" >/dev/null
done

# A confirmation for one source must not publish replacement contents.
fixture incoming
echo agreed >"$src/a"
echo original >"$dst/a"
(
  for _ in {1..500}; do
    if compgen -G "$dst/.commander-copy-*" >/dev/null; then
      echo newer >"$src/a"
      exit 0
    fi
    sleep .02
  done
  exit 1
) &
editor=$!
COMMANDER_TEST_COPY_PAUSE_MS=500 transfer F5 yes
wait "$editor"
grep -q 'TEST-DIALOG:.*source changed' "$root/log"
[[ $(cat "$src/a") == newer && $(cat "$dst/a") == original ]]
