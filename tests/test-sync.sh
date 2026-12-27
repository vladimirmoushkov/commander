#!/usr/bin/env bash
# Folder sync preview, transfer workers and queue, using temporary files.
set -eu
binary=${1:-./build/src/commander}
root=$(mktemp -d /tmp/commander-sync.XXXXXXXX)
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

run () {
  echo "Testing $src $*"
  env COMMANDER_TEST_SRC="$src" COMMANDER_TEST_DST="$dst" \
      COMMANDER_TEST_KEY=sync COMMANDER_TEST_CONFIRM=yes "$@" \
      timeout 22 xvfb-run "$display" -w 0 -s "-screen 0 1280x800x24" dbus-run-session -- \
      env G_DEBUG=fatal-criticals "$binary" >"$root/log" 2>&1
  grep -q 'TEST-SYNC:' "$root/log"
  grep -q 'TEST-STATE:' "$root/log"
}

fixture recursive
mkdir -p "$src/sub/whole/empty" "$dst/sub" "$src/clash"
echo source >"$src/sub/source.txt"
echo target >"$dst/sub/target.txt"
echo hidden >"$src/sub/whole/.secret"
echo special >"$dst/clash"
ln -s .. "$src/sub/loop"
mkfifo "$src/pipe"
echo current >"$src/main"
echo older >"$dst/main"
touch -d 2020-03-04 "$dst/main"
run
grep -q 'sub/whole | Only in current · Whole folder | Copy to other' "$root/log"
grep -q 'sub/loop | Link or special file | Skip' "$root/log"
grep -q 'clash | File / folder conflict | Skip' "$root/log"
grep -q 'main | Newer in current | Replace in other' "$root/log"
grep -q 'sub/target.txt | Only in other | Skip' "$root/log"
[[ ! -e $dst/sub/whole && $(cat "$dst/main") == older ]]
run COMMANDER_TEST_SYNC_CANCEL=1
grep -q 'TEST-SYNC: Comparison stopped' "$root/log"
run COMMANDER_TEST_SYNC_APPLY=1 COMMANDER_TEST_CONFIRM=no
[[ ! -e $dst/sub/whole && ! -e $dst/sub/source.txt && $(cat "$dst/main") == older ]]
run COMMANDER_TEST_SYNC_APPLY=1
[[ ! -e $dst/sub/loop && ! -e $dst/pipe && -d $dst/sub/whole/empty ]]
[[ ! -e $src/sub/target.txt && $(cat "$dst/clash") == special ]]
cmp "$src/sub/whole/.secret" "$dst/sub/whole/.secret"
cmp "$src/sub/source.txt" "$dst/sub/source.txt"
cmp "$src/main" "$dst/main"

fixture both
mkdir "$src/sub" "$dst/sub"
echo left >"$src/sub/left"
echo right >"$dst/sub/right"
echo newer >"$dst/revised"
echo stale >"$src/revised"
touch -d 2022-01-02 "$src/revised"
echo foo >"$src/both"
echo bar >"$dst/both"
touch -r "$src/both" "$dst/both"
run COMMANDER_TEST_SYNC_MODE=both COMMANDER_TEST_SYNC_APPLY=1 COMMANDER_TEST_SYNC_CHECKSUM=1
grep -q 'both | Different · no newer side | Skip' "$root/log"
grep -q 'revised | Newer in other | Replace in current' "$root/log"
[[ $(cat "$src/both") == foo && $(cat "$dst/both") == bar ]]
cmp "$src/revised" "$dst/revised"
cmp "$src/sub/left" "$dst/sub/left"
cmp "$src/sub/right" "$dst/sub/right"
run COMMANDER_TEST_SYNC_MODE=reverse COMMANDER_TEST_SYNC_CHECKSUM=1 COMMANDER_TEST_SYNC_APPLY=1
cmp "$src/both" "$dst/both"
run COMMANDER_TEST_SYNC_CHECKSUM=1
grep -q 'TEST-SYNC: No differences found' "$root/log"

fixture nanoseconds
echo foo >"$src/data"
echo bar >"$dst/data"
touch -d @1700000000.123456123 "$src/data"
touch -d @1700000000.123456789 "$dst/data"
if [[ "$dst/data" -nt "$src/data" ]]; then
  run COMMANDER_TEST_SYNC_MODE=both COMMANDER_TEST_SYNC_APPLY=1
  grep -q 'data | Newer in other | Replace in current' "$root/log"
  grep -qx bar "$src/data"
  grep -qx bar "$dst/data"
fi

fixture select
echo first >"$src/first"
echo second >"$src/second"
run COMMANDER_TEST_SYNC_SKIP_FIRST=1 COMMANDER_TEST_SYNC_APPLY=1
[[ ! -e $dst/first && -e $dst/second ]]
run COMMANDER_TEST_KEY='sync ctrl-z' COMMANDER_TEST_SYNC_APPLY=1 COMMANDER_TEST_SYNC_CHECKSUM=1
grep -q 'TEST-UNDO: Synchronize' "$root/log"
[[ ! -e $dst/first && -e $dst/second && -e $src/first ]]

fixture nested-conflict
mkdir "$src/dir" "$dst/dir"
echo before >"$dst/dir/log"
echo after >"$src/dir/log"
run COMMANDER_TEST_SYNC_APPLY=1 COMMANDER_TEST_CONFIRM=keep-both
[[ $(cat "$dst/dir/log") == before && $(cat "$dst/dir/log (2)") == after ]]
run COMMANDER_TEST_DST="$src/dir" COMMANDER_TEST_SYNC_APPLY=1
grep -q 'Choose separate folders' "$root/log"
run COMMANDER_TEST_DST="$src"
grep -q 'Choose separate folders' "$root/log"

# A stale source must not overwrite an existing destination, and replacing
# the parent of the second item must not redirect a queued copy.
for change in source parent; do
  fixture "changed-$change"
  mkdir "$src/sub" "$dst/sub" "$root/outside-$change"
  echo first >"$src/a"
  echo before >"$dst/a"
  echo second >"$src/sub/b"
  (
    for _ in {1..500}; do
      if compgen -G "$dst/.commander-copy-*" >/dev/null; then
        if [[ $change == source ]]; then
          echo revised >"$src/a"
        else
          mv "$dst/sub" "$dst/old"
          ln -s "$root/outside-$change" "$dst/sub"
        fi
        exit 0
      fi
      sleep 0.02
    done
    exit 1
  ) &
  editor=$!
  run COMMANDER_TEST_SYNC_APPLY=1 COMMANDER_TEST_COPY_PAUSE_MS=500
  wait "$editor"
  if [[ $change == source ]]; then
    grep -q 'TEST-DIALOG:.*incoming item changed' "$root/log"
    [[ $(cat "$dst/a") == before && $(cat "$src/a") == revised ]]
  else
    grep -q 'TEST-DIALOG:.*symbolic links' "$root/log"
    [[ $(cat "$dst/a") == first && ! -e $root/outside-$change/b ]]
  fi
done
echo 'Sync tests passed'
