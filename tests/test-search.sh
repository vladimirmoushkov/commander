#!/usr/bin/env bash
# Drive the Find files dialog, including live result publication and reveal.
set -euo pipefail
bin=${1:-./build/src/commander}
tmp=$(mktemp -d /tmp/commander-test-search.XXXXXXXX)
trap 'rm -rf -- "$tmp"' EXIT
trap 'echo "Failed at line $LINENO"; tail -40 "$tmp/log"' ERR
export HOME=$tmp/home XDG_RUNTIME_DIR=$tmp/runtime
export XDG_CONFIG_HOME=$HOME/.config XDG_STATE_HOME=$HOME/.local/state
export XDG_CACHE_HOME=$HOME/.cache XDG_DATA_HOME=$HOME/.local/share
mkdir -m 700 "$HOME" "$XDG_RUNTIME_DIR"
export GSETTINGS_SCHEMA_DIR="$(dirname "$bin")/../data" GSETTINGS_BACKEND=memory
export GTK_A11Y=none GSK_RENDERER=cairo GDK_BACKEND=x11 WAYLAND_DISPLAY=
export COMMANDER_TEST_LOG=1 COMMANDER_TEST_WAIT=1
src=$tmp/src
export COMMANDER_TEST_SRC=$src COMMANDER_TEST_DST=$tmp/dst
mkdir -p "$src/sub/deep" "$src/.hidden" "$tmp/dst"
ln -s .. "$src/sub/loop"
ln -s sub/deep/Alpha.TXT "$src/link.txt"
mkfifo "$src/pipe.txt"
echo small >"$src/sample.txt"
echo secret >"$src/.hidden/alpha.txt"
head -c 65533 /dev/zero >"$src/sub/deep/Alpha.TXT"
printf 'needle\n' >>"$src/sub/deep/Alpha.TXT"
touch -d '2022-05-01 19:00' "$src/sub/deep/Alpha.TXT"
display=-a
if xvfb-run --help | grep -q -- '--auto-display'; then display=-d; fi

run () {
  local query=$1
  shift
  echo "Testing search '$query' $*"
  env COMMANDER_TEST_SEARCH="$query" COMMANDER_TEST_KEY=ctrl-f "$@" \
    timeout 18 xvfb-run "$display" -w 0 -s "-screen 0 1280x800x24" dbus-run-session -- \
    env G_DEBUG=fatal-criticals "$bin" >"$tmp/log" 2>&1
  grep -q 'TEST-STATE:' "$tmp/log"
}

run alpha COMMANDER_TEST_SEARCH_CANCEL=1 COMMANDER_TEST_SEARCH_REVEAL=current
grep -q 'TEST-SEARCH: Stopped' "$tmp/log"
grep -q 'TEST-SEARCH: 1 result$' "$tmp/log"
grep -Fq "patha=$src/sub/deep " "$tmp/log"
grep -q 'selected=Alpha.TXT' "$tmp/log"

run '*.txt' COMMANDER_TEST_SEARCH_MODE=1 COMMANDER_TEST_SEARCH_CONTENTS=needle \
  COMMANDER_TEST_SEARCH_REVEAL=other COMMANDER_TEST_SEARCH_SAVE=1
grep -q 'TEST-SEARCH: 1 result$' "$tmp/log"
grep -q 'active=b ' "$tmp/log"
grep -Fq "patha=$src " "$tmp/log"
grep -q 'selected=Alpha.TXT' "$tmp/log"

run '^alpha[.]txt$' COMMANDER_TEST_SEARCH_MODE=2 COMMANDER_TEST_KEY='ctrl-h ctrl-f'
grep -q 'TEST-SEARCH: 2 results$' "$tmp/log"
grep -q 'TEST-SEARCH-HIT: .hidden/alpha.txt' "$tmp/log"

run '' COMMANDER_TEST_SEARCH_KIND=2
grep -q 'TEST-SEARCH: 2 results$' "$tmp/log"
grep -q 'TEST-SEARCH-HIT: sub/deep$' "$tmp/log"
run '' COMMANDER_TEST_SEARCH_KIND=3
grep -q 'TEST-SEARCH: 2 results$' "$tmp/log"
grep -q 'TEST-SEARCH-HIT: sub/loop$' "$tmp/log"

run '' COMMANDER_TEST_SEARCH_MIN=64 COMMANDER_TEST_SEARCH_MAX=65 \
  COMMANDER_TEST_SEARCH_FROM=2022-05-01 COMMANDER_TEST_SEARCH_TO=2022-05-01
grep -q 'TEST-SEARCH: 1 result$' "$tmp/log"
grep -q 'TEST-SEARCH-HIT: sub/deep/Alpha.TXT$' "$tmp/log"
run '' COMMANDER_TEST_SEARCH_MAX=1
grep -q 'TEST-SEARCH: 1 result$' "$tmp/log"
grep -q 'TEST-SEARCH-HIT: sample.txt$' "$tmp/log"
run '' COMMANDER_TEST_SEARCH_MIN=0
grep -q 'TEST-SEARCH: 2 results$' "$tmp/log"
run alpha COMMANDER_TEST_SEARCH_TO=2022-04-30
grep -q 'TEST-SEARCH: 0 results$' "$tmp/log"

run '[' COMMANDER_TEST_SEARCH_MODE=2
grep -q 'TEST-SEARCH: .*\[' "$tmp/log"
run '' COMMANDER_TEST_SEARCH_FROM=2024-02-31
grep -q 'TEST-SEARCH: Enter a valid date' "$tmp/log"
run '' COMMANDER_TEST_SEARCH_MIN=9 COMMANDER_TEST_SEARCH_MAX=1
grep -q 'TEST-SEARCH: Enter a valid size' "$tmp/log"
echo 'Search tests passed'
