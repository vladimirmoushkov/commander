#!/usr/bin/env bash
# Side-by-side comparison, preview navigation and persisted dock sizes.
set -euo pipefail
bin=${1:-./build/src/commander}
tmp=$(mktemp -d /tmp/commander-comparison.XXXXXXXX)
trap 'rm -rf -- "$tmp"' EXIT
trap 'echo "Failed at line $LINENO"; tail -40 "$tmp/log"' ERR
export HOME=$tmp/home XDG_RUNTIME_DIR=$tmp/runtime
export XDG_CONFIG_HOME=$HOME/.config XDG_STATE_HOME=$HOME/.local/state
export XDG_CACHE_HOME=$HOME/.cache XDG_DATA_HOME=$HOME/.local/share
mkdir -m 700 "$HOME" "$XDG_RUNTIME_DIR"
export GSETTINGS_SCHEMA_DIR="$(dirname "$bin")/../data" GSETTINGS_BACKEND=memory
export GTK_A11Y=none GSK_RENDERER=cairo GDK_BACKEND=x11 WAYLAND_DISPLAY=
export COMMANDER_TEST_LOG=1 COMMANDER_TEST_WAIT=1
display=-a
if xvfb-run --help | grep -q -- '--auto-display'; then display=-d; fi

run () {
  local keys="$1"
  shift
  echo "Testing $keys"
  env COMMANDER_TEST_KEY="$keys" "$@" \
    timeout 18 xvfb-run "$display" -w 0 -s "-screen 0 1280x800x24" dbus-run-session -- \
    env G_DEBUG=fatal-criticals "$bin" >"$tmp/log" 2>&1
  grep -q 'TEST-STATE:' "$tmp/log"
}

src=$tmp/source
dst=$tmp/destination
mkdir -p "$src" "$dst"
export COMMANDER_TEST_SRC=$src COMMANDER_TEST_DST=$dst COMMANDER_TEST_PICK=$src/a.txt
printf 'first\nold\nshared\nlast\n' >"$src/a.txt"
printf 'first\nnew\nadded\nshared\nend\n' >"$dst/a.txt"
run 'compare'
grep -q 'TEST-COMPARE: Change 1 of 2' "$tmp/log"
grep -q 'dialog=1' "$tmp/log"
cp "$src/a.txt" "$dst/a.txt"
run 'compare'
grep -q 'TEST-COMPARE: Files are identical' "$tmp/log"
printf '\x00\x01' >"$dst/a.txt"
run 'compare'
grep -q 'TEST-COMPARE: Binary files differ' "$tmp/log"
truncate -s 1048577 "$dst/a.txt"
run 'compare'
grep -q 'TEST-COMPARE: .*up to 1 MiB' "$tmp/log"

# Two selected files in one pane, including a change at EOF.
printf 'first\nold\nshared\nlast' >"$src/b.txt"
unset COMMANDER_TEST_PICK
run 'compare'
grep -q 'TEST-COMPARE: Change 1 of 1' "$tmp/log"
export COMMANDER_TEST_PICK=$src/a.txt
mkdir "$src/sub"
mkfifo "$src/ab.pipe"
run 'space right'
grep -q 'viewer=open viewfile=b.txt .*selected=b.txt ' "$tmp/log"
run 'space right left'
grep -q 'viewer=open viewfile=a.txt .*selected=a.txt ' "$tmp/log"
run 'F4 right'
grep -q 'viewer=open viewfile=a.txt .*selected=a.txt ' "$tmp/log"

# Dragging the divider and maximizing the editor leave preview size alone.
export GSETTINGS_BACKEND=keyfile
run 'F3 split-40 F4 split-60 F3'
grep -q 'TEST-SPLIT: preview=40 editor=60 current=40' "$tmp/log"
run 'F4'
grep -q 'TEST-SPLIT: preview=40 editor=60 current=60' "$tmp/log"
run 'F4 maximize F3'
grep -q 'viewer=open .*maximized=no hidden=-' "$tmp/log"
run 'F4'
grep -q 'viewer=open .*maximized=yes hidden=b' "$tmp/log"

# A newline at the end of the last supported line does not count as another line.
seq 2500 >"$src/a.txt"
sed '10s/.*/changed/' "$src/a.txt" >"$dst/a.txt"
run 'compare'
grep -q 'TEST-COMPARE: Change 1 of 1' "$tmp/log"
echo 'one more' >>"$src/a.txt"
run 'compare'
grep -q 'TEST-COMPARE: .*Preview limited' "$tmp/log"

# Both previews must be laid out in the comparison dialog.
printf '%s' 'iVBORw0KGgoAAAANSUhEUgAAAAgAAAAICAIAAABLbSncAAAAEklEQVR4nGP4z8CAFWEXHbQSACj/P8Fu7N9hAAAAAElFTkSuQmCC' | base64 -d >"$src/photo.png"
cp "$src/photo.png" "$dst/photo.png"
run 'compare' COMMANDER_TEST_PICK="$src/photo.png" COMMANDER_TEST_WAIT=2
grep -q 'dialog=1' "$tmp/log"
[[ $(grep -c 'TEST-VIEWER: picture alloc=.* mapped=1 laid=1' "$tmp/log") == 2 ]]
