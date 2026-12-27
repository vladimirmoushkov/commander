#!/usr/bin/env bash
# Multi-job tests with real window actions and isolated transfer fixtures.
set -euo pipefail

bin=${1:-"$(dirname "$0")/../build/src/commander"}
tmp=$(mktemp -d /tmp/commander-queue.XXXXXXXX)
log="$tmp/log"
cleanup () {
  if [[ $? == 0 ]]; then
    rm -rf -- "$tmp"
  else
    echo "Queue test failed. See $log" >&2
    cat "$log" >&2
  fi
}
trap cleanup EXIT
export HOME="$tmp/home" XDG_RUNTIME_DIR="$tmp/run"
export XDG_CONFIG_HOME="$HOME/.config" XDG_CACHE_HOME="$HOME/.cache"
export XDG_STATE_HOME="$HOME/.local/state" XDG_DATA_HOME="$HOME/.local/share"
mkdir -m 700 "$HOME" "$XDG_RUNTIME_DIR" "$tmp/original"
echo first > "$tmp/original/a"
echo second > "$tmp/original/b"
display=-a
if xvfb-run --help | grep -q -- '--auto-display'; then display=-d; fi

run_queue () {
  local id=$1 keys=$2
  shift 2
  src="$tmp/$id/src"
  dst="$tmp/$id/dst"
  mkdir -p "$src" "$dst"
  cp "$tmp/original/"* "$src/"
  env GTK_A11Y=none GSK_RENDERER=cairo GDK_BACKEND=x11 WAYLAND_DISPLAY= \
    GSETTINGS_BACKEND=memory GSETTINGS_SCHEMA_DIR="$(dirname "$bin")/../data" \
    ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=0}" \
    COMMANDER_TEST_KEY="$keys" COMMANDER_TEST_LOG=1 COMMANDER_TEST_WAIT=1 \
    COMMANDER_TEST_SRC="$src" COMMANDER_TEST_DST="$dst" \
    COMMANDER_TEST_CONFIRM=yes-all COMMANDER_TEST_COPY_PAUSE_MS=800 "$@" \
    timeout 18 xvfb-run "$display" -w 0 -e "$tmp/xvfb" dbus-run-session -- \
    env G_DEBUG="${G_DEBUG:+$G_DEBUG,}fatal-criticals" "$bin" >"$log" 2>&1
  grep -q '^TEST-QUEUE: queued .* visible=1$' "$log"
  diff -r "$tmp/original" "$dst"
}

# Navigating away after queuing a move must not retarget either job.
run_queue serial 'F5 F6 alt-left'
test -z "$(ls -A "$src")"
grep -Fq "patha=$HOME " "$log"
test "$(grep -c '^TEST-TRANSFER: 100%' "$log")" = 2
awk '/^TEST-TRANSFER: 100%/ { completions++ }
     /^TEST-QUEUE: started move/ { if (completions != 1) exit 1; moved = 1 }
     END { if (!moved) exit 1 }' "$log"

# Clicking the waiting row's Cancel button must leave the head alone.
run_queue remove 'F5 F6' COMMANDER_TEST_CANCEL_QUEUED=1
diff -r "$tmp/original" "$src"
test "$(grep -c '^TEST-QUEUE: started' "$log")" = 1
grep -q '^TEST-HISTORY: Move .*Cancelled' "$log"

# Cancellation during the copy must release the queue for the next job.
run_queue advance 'F5 F6' COMMANDER_TEST_CANCEL_AT=40
test -z "$(ls -A "$src")"
grep -q '^TEST-QUEUE: started move' "$log"
test "$(grep -c '^TEST-TRANSFER: 100%' "$log")" = 1
grep -q '^TEST-HISTORY: Copy .*Cancelled' "$log"

# Both late copies refer to the original paths, which the move has removed.
# The first preflight error must not strand the remaining queue entry.
run_queue failure 'F5 F6 F5 F5' COMMANDER_TEST_COPY_PAUSE_MS=1200
test -z "$(ls -A "$src")"
test "$(grep -c '^TEST-QUEUE: started' "$log")" = 4
test "$(grep -c '^TEST-HISTORY: Copy .*Failed' "$log")" = 2

# Clipboard transfers use the same ordering and preflight path.
run_queue paste 'ctrl-c F5 tab ctrl-v'
diff -r "$tmp/original" "$src"
grep -q '^TEST-QUEUE: queued copy' "$log"
test "$(grep -c '^TEST-TRANSFER: 100%' "$log")" = 2
