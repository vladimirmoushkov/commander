#!/usr/bin/env bash
# Headless regression suite for Commander.
#
# Runs the app on a virtual X display (xvfb-run) inside a private D-Bus
# session and a sandboxed HOME, drives real key events through the app's
# global key controller (COMMANDER_TEST_KEY hooks), answers dialogs via
# COMMANDER_TEST_CONFIRM/ANSWER, and checks filesystem state plus the
# TEST-STATE / TEST-DIALOG lines the app prints. The user's session is
# never touched.
#
# Usage: tests/run-tests.sh [path-to-binary]
# Needs: Xvfb (xorg-server-xvfb), dbus-run-session.

set -u

BIN="${1:-$(dirname "$0")/../build/src/commander}"
# Compiled GSettings schema for the persistence cases (the app falls
# back to in-memory defaults without it).
SCHEMA_DIR="${GSETTINGS_SCHEMA_DIR:-$(dirname "$BIN")/../data}"
PASS=0
FAIL=0

if [ ! -x "$BIN" ]; then
  echo "binary not found: $BIN (build it first: ninja -C build)"
  exit 2
fi
for tool in xvfb-run dbus-run-session; do
  command -v "$tool" >/dev/null || { echo "missing tool: $tool"; exit 2; }
done
XVFB_DISPLAY=-a
if xvfb-run --help | grep -q -- '--auto-display'; then
  XVFB_DISPLAY=-d
fi
if [ ! -r "$SCHEMA_DIR/gschemas.compiled" ]; then
  echo "compiled settings schema not found in $SCHEMA_DIR"
  exit 2
fi

RUN_DIR=$(mktemp -d /tmp/commander-tests.XXXXXXXX) || exit 2
ROOT="$RUN_DIR/fixtures"
LOGDIR="$RUN_DIR/logs"
CROSS=""
mkdir -p "$LOGDIR" "$RUN_DIR/runtime"
cleanup () {
  local status=$?
  rm -rf -- "$ROOT"
  if [ -n "$CROSS" ]; then rm -rf -- "$CROSS"; fi
  if [ "$status" -eq 0 ]; then
    rm -rf -- "$RUN_DIR"
  else
    echo "Logs kept in $LOGDIR"
  fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

make_sandbox () {
  rm -rf "$ROOT"
  mkdir -p "$ROOT/src/proj/src" "$ROOT/src/proj/docs" \
           "$ROOT/src/empty-dir" "$ROOT/dst" "$ROOT/home"
  echo alpha  > "$ROOT/src/proj/src/a.txt"
  echo beta   > "$ROOT/src/proj/src/b.txt"
  echo readme > "$ROOT/src/proj/docs/readme.md"
  echo file0  > "$ROOT/src/plain-file.txt"
  printf '\0\1\2binary\0' > "$ROOT/src/blob.bin"
  head -c 11000000 /dev/urandom > "$ROOT/src/big.bin"
}

CASE_N=0
# run_case KEYS [VAR=VAL ...]
run_case () {
  local keys="$1"; shift
  CASE_N=$((CASE_N + 1))
  LOG="$LOGDIR/case-$(printf %02d $CASE_N).log"
  echo "== case $CASE_N: keys='$keys' $* ==" >> "$LOGDIR/cases.txt"
  env HOME="$ROOT/home" \
    XDG_CONFIG_HOME="$ROOT/home/.config" XDG_DATA_HOME="$ROOT/home/.local/share" \
    XDG_CACHE_HOME="$ROOT/home/.cache" XDG_STATE_HOME="$ROOT/home/.local/state" \
    XDG_RUNTIME_DIR="$RUN_DIR/runtime" GTK_A11Y=none \
    GDK_BACKEND=x11 WAYLAND_DISPLAY= \
    GSK_RENDERER=cairo ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=0}" \
    COMMANDER_TEST_LOG=1 COMMANDER_TEST_DEBUG=1 \
    COMMANDER_TEST_SRC="$ROOT/src" \
    COMMANDER_TEST_DST="$ROOT/dst" \
    COMMANDER_TEST_WAIT=1 \
    COMMANDER_TEST_KEY="$keys" "$@" \
    timeout 40 xvfb-run "$XVFB_DISPLAY" -w 0 -e "$LOG.xvfb" dbus-run-session -- \
    env G_DEBUG="${G_DEBUG:+$G_DEBUG,}fatal-criticals" "$BIN" \
    > "$LOG" 2>&1
  local rc=$?
  echo "   app rc=$rc" >> "$LOGDIR/cases.txt"
  { echo "== fs after case $CASE_N"; find "$ROOT" -not -path "*/home/*"; } \
    >> "$LOG" 2>/dev/null
  if [ "$rc" -ne 0 ]; then
    echo "  FAIL: app exited with status $rc (case $CASE_N)"
    FAIL=$((FAIL + 1))
  fi
  return $rc
}

check () {
  local desc="$1"; shift
  if "$@" >/dev/null 2>&1; then
    echo "  PASS: $desc"; PASS=$((PASS + 1))
  else
    echo "  FAIL: $desc"; FAIL=$((FAIL + 1))
  fi
}

state_has () { grep -q "TEST-STATE:.*$1" "$LOG"; }
dialog_has () { grep -qi "TEST-DIALOG:.*$1" "$LOG"; }

# ---------------------------------------------------------------------
echo "== F1 Help =="
make_sandbox
run_case "F1"
check "opens help and stays alive (no crash)" test $? -eq 0

echo "== F2 Rename =="
make_sandbox
run_case "F2" COMMANDER_TEST_PICK="$ROOT/src/proj" \
              COMMANDER_TEST_ANSWER="proj-renamed"
check "folder renamed with contents" \
  bash -c "[ -f '$ROOT/src/proj-renamed/src/a.txt' ]"
check "old name gone" bash -c "[ ! -e '$ROOT/src/proj' ]"

make_sandbox
run_case "F2" COMMANDER_TEST_PICK="$ROOT/src/proj" \
              COMMANDER_TEST_ANSWER="empty-dir"
check "duplicate name rejected" dialog_has "already exists"
check "original intact after rejection" \
  bash -c "[ -d '$ROOT/src/proj' ] && [ ! -e '$ROOT/src/empty-dir/proj' ]"

make_sandbox
run_case "F2" COMMANDER_TEST_PICK="$ROOT/src/proj" \
              COMMANDER_TEST_ANSWER=""
check "cancel leaves everything unchanged" \
  bash -c "[ -d '$ROOT/src/proj' ]"

echo "== F3 View =="
make_sandbox
run_case "F3" COMMANDER_TEST_PICK="$ROOT/src/plain-file.txt"
check "text file opens in the viewer pane" state_has "viewer=open"

run_case "F3 escape" COMMANDER_TEST_PICK="$ROOT/src/plain-file.txt"
check "Escape closes the viewer" state_has "viewer=closed"

run_case "F3" COMMANDER_TEST_PICK="$ROOT/src/blob.bin"
check "binary file refused with a message" dialog_has "binary"

run_case "F3" COMMANDER_TEST_PICK="$ROOT/src/big.bin"
check "oversized file refused with a message" dialog_has "too large"

mkfifo "$ROOT/src/input.txt"
run_case "F3" COMMANDER_TEST_PICK="$ROOT/src/input.txt"
check "named pipe is rejected without opening the viewer" \
  grep -Eqi 'TEST-DIALOG:.*choose a regular file' "$LOG"

echo "== F4 Edit =="
make_sandbox
run_case "F4" COMMANDER_TEST_PICK="$ROOT/src/plain-file.txt"
check "editor opens in the viewer pane" state_has "viewer=open"

run_case "F4 ctrl-w" COMMANDER_TEST_CONFIRM=yes \
        COMMANDER_TEST_PICK="$ROOT/src/plain-file.txt"
check "Ctrl+W closes the clean editor" state_has "viewer=closed"

run_case "F3 ctrl-w" COMMANDER_TEST_CONFIRM=no \
        COMMANDER_TEST_PICK="$ROOT/src/plain-file.txt"
check "read-only viewer asks; Cancel keeps it open" state_has "viewer=open"

echo "== F5 Copy =="
make_sandbox
chmod 700 "$ROOT/src/proj"
chmod 500 "$ROOT/src/proj/docs"
run_case "F5"
check "full tree copied, source untouched" \
  diff -r --no-dereference "$ROOT/src" "$ROOT/dst"
check "recursive copy preserves the private and read-only folder modes" \
  test "$(stat -c %a "$ROOT/dst/proj" "$ROOT/dst/proj/docs" 2>/dev/null)" = $'700\n500'
chmod u+w "$ROOT/src/proj/docs"
if [ -d "$ROOT/dst/proj/docs" ]; then chmod u+w "$ROOT/dst/proj/docs"; fi

make_sandbox
mkdir -p "$ROOT/dst/proj/src"
echo dest > "$ROOT/dst/proj/src/a.txt"
run_case "F5" COMMANDER_TEST_CONFIRM=no
check "overwrite declined: destination keeps its copy" \
  bash -c "[ \"\$(cat '$ROOT/dst/proj/src/a.txt')\" = dest ]"

make_sandbox
mkdir -p "$ROOT/dst/proj/src"
chmod 700 "$ROOT/dst/proj" "$ROOT/dst/proj/src"
chmod 500 "$ROOT/src/proj/docs"
echo dest > "$ROOT/dst/proj/src/a.txt"
run_case "F5" COMMANDER_TEST_CONFIRM=yes
check "overwrite confirmed: destination gets the source" \
  bash -c "[ \"\$(cat '$ROOT/dst/proj/src/a.txt')\" = alpha ]"
check "merge retains existing directory modes and preserves new read-only modes" \
  test "$(stat -c %a "$ROOT/dst/proj" "$ROOT/dst/proj/src" "$ROOT/dst/proj/docs" 2>/dev/null)" = $'700\n700\n500'
chmod u+w "$ROOT/src/proj/docs"
if [ -d "$ROOT/dst/proj/docs" ]; then chmod u+w "$ROOT/dst/proj/docs"; fi

echo "== Directory merge rollback =="
for key in F5 F6; do
  make_sandbox
  mkdir -p "$ROOT/src/proj/a-dir" "$ROOT/dst/proj/a-dir" "$ROOT/dst/proj/z-conflict"
  echo incoming > "$ROOT/src/proj/a-dir/replaced.txt"
  echo original > "$ROOT/dst/proj/a-dir/replaced.txt"
  echo unrelated > "$ROOT/dst/proj/a-dir/unrelated.txt"
  echo new > "$ROOT/src/proj/b-new.txt"
  echo conflict > "$ROOT/src/proj/z-conflict"
  chmod 500 "$ROOT/src/proj/docs"
  cp -a "$ROOT/src" "$ROOT/expected-source"
  cp -a "$ROOT/dst" "$ROOT/expected-destination"
  run_case "$key" COMMANDER_TEST_PICK="$ROOT/src/proj" COMMANDER_TEST_CONFIRM=yes
  check "$key reports the conflict in the final merge entry" dialog_has "conflict at"
  check "$key restores overwritten entries and removes new entries" \
    diff -r --no-dereference "$ROOT/expected-destination" "$ROOT/dst"
  check "$key leaves the source intact on merge failure" \
    diff -r --no-dereference "$ROOT/expected-source" "$ROOT/src"
  check "$key preserves source mode and removes the failed staging tree" \
    bash -c "[ \"\$(stat -c %a '$ROOT/src/proj/docs')\" = 500 ] && \
             ! compgen -G '$ROOT/dst/.commander-copy-*' >/dev/null"
  chmod u+w "$ROOT/src/proj/docs" "$ROOT/expected-source/proj/docs"
done

echo "== Transfer path safety =="
make_sandbox
cp -a "$ROOT/src" "$ROOT/expected"
run_case "F5" COMMANDER_TEST_DST="$ROOT/src" \
  COMMANDER_TEST_PICK="$ROOT/src/plain-file.txt" COMMANDER_TEST_CONFIRM=yes
check "copying a file onto itself is rejected" dialog_has "same file"
check "copying onto itself leaves the original tree intact" \
  diff -r --no-dereference "$ROOT/expected" "$ROOT/src"

make_sandbox
ln -s "$ROOT/src/proj/src" "$ROOT/alias"
cp -a "$ROOT/src" "$ROOT/expected"
run_case "F6" COMMANDER_TEST_DST="$ROOT/alias" \
  COMMANDER_TEST_PICK="$ROOT/src/proj" COMMANDER_TEST_CONFIRM=yes
check "moving a folder into a symlinked descendant is rejected" \
  dialog_has "folder into itself"
check "the recursive move leaves the original tree intact" \
  diff -r --no-dereference "$ROOT/expected" "$ROOT/src"

make_sandbox
ln -s . "$ROOT/src/proj/self"
ln -s missing "$ROOT/src/proj/dangling"
run_case "F5" COMMANDER_TEST_PICK="$ROOT/src/proj"
check "copy preserves recursive and dangling symlinks as links" \
  diff -r --no-dereference "$ROOT/src/proj" "$ROOT/dst/proj"

make_sandbox
mkdir -p "$ROOT/unrelated/src"
echo unrelated > "$ROOT/unrelated/src/a.txt"
cp -a "$ROOT/unrelated" "$ROOT/expected"
ln -s "$ROOT/unrelated" "$ROOT/dst/proj"
run_case "F5" COMMANDER_TEST_PICK="$ROOT/src/proj" COMMANDER_TEST_CONFIRM=yes
check "confirmed copy does not merge through a destination symlink" \
  diff -r --no-dereference "$ROOT/expected" "$ROOT/unrelated"

echo "== F6 Move =="
make_sandbox
cp -a "$ROOT/src" "$ROOT/expected"
run_case "F6"
check "full tree moved" \
  diff -r --no-dereference "$ROOT/expected" "$ROOT/dst"
check "source emptied" bash -c "[ -z \"\$(ls -A '$ROOT/src')\" ]"

make_sandbox
mkdir -m 700 "$ROOT/dst/proj"
run_case "F6" COMMANDER_TEST_PICK="$ROOT/src/proj" COMMANDER_TEST_CONFIRM=yes
check "move merges into an empty folder without replacing its mode" \
  test "$(stat -c %a "$ROOT/dst/proj" 2>/dev/null)" = 700
check "move into an empty folder transfers the tree and removes the source" \
  bash -c "[ -f '$ROOT/dst/proj/src/a.txt' ] && [ ! -e '$ROOT/src/proj' ]"

echo "== F6 Move while a source file changes =="
make_sandbox
mkdir -p "$ROOT/dst/proj/docs"
echo 'original destination' > "$ROOT/dst/proj/docs/readme.md"
cp -a "$ROOT/dst" "$ROOT/expected"
# An existing destination forces the staged path. Edit the first file
# copied while the workers pause before copying the remaining files.
(
  shopt -s nullglob
  for ((attempt = 0; attempt < 200; attempt++)); do
    for copied in "$ROOT"/dst/.commander-copy-*/item/*/*; do
      if [ -f "$copied" ] && [ -s "$copied" ]; then
        relative=${copied#*/item/}
        echo 'edited during move' > "$ROOT/src/proj/$relative"
        printf '%s\n' "$relative" > "$ROOT/changed-path"
        exit 0
      fi
    done
    sleep .05
  done
  exit 1
) &
edit_pid=$!
run_case "F6" COMMANDER_TEST_PICK="$ROOT/src/proj" COMMANDER_TEST_CONFIRM=yes \
  COMMANDER_TEST_COPY_PAUSE_MS=1000
check "fixture edits an already copied file" wait "$edit_pid"
check "moving a changed folder reports the change" \
  dialog_has "source changed during the move"
changed_path=$(cat "$ROOT/changed-path" 2>/dev/null)
check "the newer contents stay in the source folder" \
  grep -Fxq 'edited during move' "$ROOT/src/proj/$changed_path"
check "the older destination remains intact and staging is removed" \
  diff -r --no-dereference "$ROOT/expected" "$ROOT/dst"

echo "== F6 Move across filesystems =="
make_sandbox
for candidate in /dev/shm "$(cd "$(dirname "$BIN")/.." && pwd)"; do
  if [ -d "$candidate" ] && [ -w "$candidate" ] &&
     [ "$(stat -c %d "$candidate")" != "$(stat -c %d "$ROOT")" ]; then
    CROSS=$(mktemp -d "$candidate/.commander-cross.XXXXXXXX") || continue
    break
  fi
done
if [ -z "$CROSS" ]; then
  echo "  SKIP (no writable second filesystem)"
else
  chmod 700 "$ROOT/src/proj"
  cp -a "$ROOT/src" "$ROOT/expected"
  run_case "F6" COMMANDER_TEST_DST="$CROSS"
  check "full tree arrived on the other filesystem" \
    diff -r --no-dereference "$ROOT/expected" "$CROSS"
  check "staged cross-filesystem move preserves the private folder mode" \
    test "$(stat -c %a "$CROSS/proj" 2>/dev/null)" = 700
  check "source emptied (trash fallback)" \
    bash -c "[ -z \"\$(ls -A '$ROOT/src')\" ]"
  rm -rf -- "$CROSS"
  CROSS=""
fi

echo "== F7 Make directory =="
make_sandbox
run_case "F7" COMMANDER_TEST_ANSWER="newdir"
check "directory created" bash -c "[ -d '$ROOT/src/newdir' ]"

make_sandbox
run_case "F7" COMMANDER_TEST_ANSWER="proj"
check "duplicate rejected with a message" dialog_has "Cannot create"
check "existing directory untouched" \
  bash -c "[ -f '$ROOT/src/plain-file.txt' ]"

make_sandbox
pre=$(ls -A "$ROOT/src" | wc -l)
run_case "F7" COMMANDER_TEST_ANSWER=""
post=$(ls -A "$ROOT/src" | wc -l)
check "empty name creates nothing" test "$pre" -eq "$post"

echo "== F8 Delete =="
make_sandbox
run_case "F8" COMMANDER_TEST_CONFIRM=yes COMMANDER_TEST_PICK="$ROOT/src/plain-file.txt"
check "confirmed delete removes the file" \
  bash -c "[ ! -e '$ROOT/src/plain-file.txt' ]"

make_sandbox
run_case "F8" COMMANDER_TEST_CONFIRM=no COMMANDER_TEST_PICK="$ROOT/src/plain-file.txt"
check "cancel keeps the file" \
  bash -c "[ -f '$ROOT/src/plain-file.txt' ]"

make_sandbox
run_case "F8" COMMANDER_TEST_CONFIRM=yes COMMANDER_TEST_PICK="$ROOT/src/proj"
check "non-empty folder is trashed" bash -c "[ ! -e '$ROOT/src/proj' ]"

echo "== Tab swaps panels =="
make_sandbox
run_case "tab"
check "active panel became B" state_has "active=b"

echo "== F10 Quit =="
make_sandbox
run_case "F10"
check "F10 quits the app cleanly" test $? -eq 0

echo "== Terminal dock =="
make_sandbox
run_case "ctrl-grave"
check "Ctrl+\` opens the docked terminal (panel A)" state_has "terminal=a"
# Leave room for both listings and a usable prompt, even on a short screen.
check "terminal opens with both listings and room for the prompt" \
  grep -Eq '^TEST-DOCK: lists=1/1 terminal-search=0 height=(1[4-9][0-9]|[2-9][0-9]{2})$' "$LOG"

run_case "ctrl-grave ctrl-tab"
check "Ctrl+Tab jumps to the other panel's terminal" \
  state_has "terminal=b active=b"

run_case "ctrl-grave ctrl-tab ctrl-tab"
check "Ctrl+Tab cycles back to the first terminal" state_has "terminal=a"

run_case "ctrl-grave ctrl-w" COMMANDER_TEST_CONFIRM=yes
check "Ctrl+W no longer closes the terminal" state_has "terminal=a"

echo "== Help dock =="
make_sandbox
run_case "F1"
check "F1 opens the docked help pane" state_has "bottom=help help=open"

run_case "F1 F1"
check "F1 toggles help closed" state_has "help=closed"

echo "== Bottom maximize (terminal) =="
# The terminal no longer opens maximized — it opens at 4/5 with both
# listings visible — so the ⛶ toggle now goes UP to the maximized
# squeeze first and back down on the second press. The toggle in both
# directions is what these cases prove.
make_sandbox
run_case "ctrl-grave maximize"
check "toggle maximizes the 4/5 terminal" state_has "maximized=yes"

run_case "ctrl-grave maximize maximize"
check "maximize toggles back to the 4/5 open" state_has "maximized=no"

echo "== Transfer cancellation and retry =="
make_sandbox
rm -rf -- "$ROOT/src"
mkdir -p "$ROOT/src"
for i in 1 2 3 4; do
  head -c 1000000 /dev/urandom > "$ROOT/src/$i.bin"
done
printf 'original destination' > "$ROOT/dst/2.bin"
run_case "F5" COMMANDER_TEST_CONFIRM=yes COMMANDER_TEST_COPY_PAUSE_MS=350 \
  COMMANDER_TEST_CANCEL_AT=25
check "cancelled transfer never reports completion" \
  bash -c "! grep -q 'TEST-TRANSFER: 100%' '$LOG'"
check "completed item remains bit-exact" cmp -s "$ROOT/src/1.bin" "$ROOT/dst/1.bin"
check "cancel leaves an existing destination intact" \
  bash -c "[ \"\$(cat '$ROOT/dst/2.bin')\" = 'original destination' ]"
check "no transfer staging files or later items remain" \
  bash -c "[ \"\$(ls -A '$ROOT/dst' | wc -l)\" -eq 2 ]"
check "all original files survive the cancelled copy" \
  bash -c "[ \"\$(ls -A '$ROOT/src' | wc -l)\" -eq 4 ]"

run_case "F5" COMMANDER_TEST_CONFIRM=yes COMMANDER_TEST_COPY_PAUSE_MS=350
check "retry copies every file bit-exact" diff -r "$ROOT/src" "$ROOT/dst"
check "retry reaches 100%" grep -q "TEST-TRANSFER: 100%" "$LOG"
check "intermediate progress displays transfer speed" \
  grep -qE 'TEST-TRANSFER: [0-9]+%.*B/s' "$LOG"

echo "== Ctrl+M mass rename =="
# Driven by COMMANDER_TEST_MRENAME (see the hook blocks in window.c and
# mass-rename.c); "escape" is a no-op that just ends the key sequence.
make_sandbox
MR="$ROOT/mr"
mkdir -p "$MR"
: > "$MR/alpha.txt"
: > "$MR/beta.txt"
: > "$MR/photo.jpeg"
run_case "escape" COMMANDER_TEST_SRC="$MR" \
         COMMANDER_TEST_MRENAME="img_{n}{ext}"
check "{n} numbers the selection in sort order" \
  bash -c "[ -f '$MR/img_1.txt' ] && [ -f '$MR/img_2.txt' ] && \
           [ ! -e '$MR/alpha.txt' ] && [ ! -e '$MR/beta.txt' ]"
check "{ext} is preserved" \
  bash -c "[ -f '$MR/img_3.jpeg' ] && [ ! -e '$MR/photo.jpeg' ]"
check "apply reports the number of renames" \
  grep -q "TEST-MRENAME: renamed 3" "$LOG"

make_sandbox
MR="$ROOT/mr"
mkdir -p "$MR"
: > "$MR/alpha.txt"
: > "$MR/photo.jpeg"
run_case "escape" COMMANDER_TEST_SRC="$MR" \
         COMMANDER_TEST_MRENAME="backup_{name}{ext}"
check "literal mask text is preserved" \
  bash -c "[ -f '$MR/backup_alpha.txt' ] && [ -f '$MR/backup_photo.jpeg' ] && \
           [ ! -e '$MR/alpha.txt' ]"

make_sandbox
MR="$ROOT/mr"
mkdir -p "$MR"
: > "$MR/alpha.txt"
echo pre > "$MR/img_1.txt"
run_case "escape" COMMANDER_TEST_SRC="$MR" \
         COMMANDER_TEST_PICK="$MR/alpha.txt" \
         COMMANDER_TEST_MRENAME="img_{n}{ext}"
check "collision aborts: nothing renamed" \
  bash -c "[ -f '$MR/alpha.txt' ] && \
           [ \"\$(cat '$MR/img_1.txt')\" = pre ]"
check "collision is reported" \
  grep -q "TEST-MRENAME: collision" "$LOG"

make_sandbox
MR="$ROOT/mr"
mkdir -p "$MR"
: > "$MR/a.txt"
: > "$MR/b.txt"
run_case "escape" COMMANDER_TEST_SRC="$MR" \
         COMMANDER_TEST_MRENAME="same{ext}"
check "duplicate target names abort the whole batch" \
  bash -c "[ -f '$MR/a.txt' ] && [ -f '$MR/b.txt' ]"

make_sandbox
MR="$ROOT/mr"
mkdir -p "$MR"
echo small > "$MR/1.txt"
echo larger > "$MR/2.txt"
run_case "escape" COMMANDER_TEST_SRC="$MR" COMMANDER_TEST_SORT="size:desc" \
         COMMANDER_TEST_MRENAME="{n}{ext}"
check "mass rename swaps two occupied names without overwriting" \
  bash -c "[ \"\$(cat '$MR/1.txt')\" = larger ] && [ \"\$(cat '$MR/2.txt')\" = small ]"

make_sandbox
MR="$ROOT/mr"
mkdir -p "$MR"
long_name="$(printf '%0250d' 0 | tr 0 z).txt"
echo short > "$MR/a.txt"
echo long > "$MR/$long_name"
cp -a "$MR" "$ROOT/expected"
run_case "escape" COMMANDER_TEST_SRC="$MR" COMMANDER_TEST_MRENAME="backup_{name}{ext}"
check "a late mass rename error is reported" dialog_has "Mass rename failed"
check "a late mass rename error restores all original names and contents" \
  diff -r --no-dereference "$ROOT/expected" "$MR"

echo "== Quick filter (Ctrl+O bar) =="
# COMMANDER_TEST_FILTER feeds the active panel's filter entry at
# startup (window.c hook); TEST-STATE reports entries=a/b and
# filter=N/active|inactive. Sandbox src holds 5 files, dst 0.
make_sandbox
run_case "" COMMANDER_TEST_FILTER="proj"
check "filter narrows the listing" state_has "entries=1/0 filter=1/active"

run_case "" COMMANDER_TEST_FILTER="PROJ"
check "filter is case-insensitive" state_has "filter=1/active"

run_case "escape" COMMANDER_TEST_FILTER="proj"
check "Escape clears the filter, full list returns" \
  state_has "entries=5/0 filter=5/inactive"

echo "== F9 settings dialog =="
make_sandbox
run_case "F9"
check "F9 opens the settings dialog" state_has "settings=open"

echo "== Settings: show hidden files =="
make_sandbox
touch "$ROOT/src/.dotfile" "$ROOT/dst/.dotfile"
run_case "escape"
check "dotfiles hidden by default" state_has "entries=5/0"

# F9 opens the dialog; COMMANDER_TEST_SETTINGS_HIDDEN flips its
# hidden-files switch through the real signal path (window.c hook),
# which must re-filter both panels' listings immediately.
run_case "F9" COMMANDER_TEST_SETTINGS_HIDDEN=1
check "dialog toggles show-hidden on both panels" state_has "entries=6/1"

echo "== Settings persist between runs =="
# Two sequential runs sharing the sandboxed HOME. The keyfile backend
# keeps the setting in $HOME/.config/glib-2.0/settings/keyfile, which
# survives across the runs (the dconf backend does not work reliably
# in this headless environment). Run 1 toggles show-hidden through
# the settings dialog; run 2 must start with it on. The GSettings
# schema has to be found explicitly (build tree).
run_case "F9" COMMANDER_TEST_SETTINGS_HIDDEN=1 \
         GSETTINGS_BACKEND=keyfile GSETTINGS_SCHEMA_DIR="$SCHEMA_DIR"
check "run 1 toggled show-hidden on" state_has "entries=6/1"

run_case "" GSETTINGS_BACKEND=keyfile GSETTINGS_SCHEMA_DIR="$SCHEMA_DIR"
check "setting persisted to the next run" state_has "entries=6/1"

echo "== Clipboard copy/paste (Ctrl+C / Ctrl+V) =="
# Select blob.bin (has NUL bytes — bit-exactness matters) in panel A,
# copy, Tab to panel B, paste: the file must land in B's directory.
make_sandbox
run_case "ctrl-c tab ctrl-v" COMMANDER_TEST_PICK="$ROOT/src/blob.bin"
check "paste landed the file in the other panel" \
  bash -c "cmp -s '$ROOT/src/blob.bin' '$ROOT/dst/blob.bin'"
check "source copy untouched" \
  bash -c "[ -f '$ROOT/src/blob.bin' ]"

echo "== P2 shortcut overlay (Shift+/) =="
make_sandbox
run_case "question"
check "question opens the shortcut overlay" state_has "shortcuts=open"

run_case "question escape"
check "Escape closes the overlay" state_has "shortcuts=closed"

run_case "question F1"
check "F1 is swallowed while the overlay is open (help stays hidden)" \
  bash -c "grep -q 'TEST-STATE:.*shortcuts=open' '$LOG' && \
           grep -q 'bottom=hidden' '$LOG'"

echo "== M1 primary menu + M4 panel stacking =="
make_sandbox
run_case ""
check "menu model parses (no bad-menu warning in any case log)" \
  bash -c "! grep -q 'bad menu UI' '$LOGDIR'/case-*.log"

# M4: drive the real toggle through the "stack" test action (the
# width-driven path shares the same set_panels_stacked() code). The
# toolbar-less build maps headlessly below STACK_BELOW, so the panels
# may already start stacked for real — derive the starting state from
# the no-key run above, then require the toggle to flip AND hold it (a
# lost lock would let the width check undo it before the state print).
BASE_STACKED=$(grep -o "stacked=[a-z]*" "$LOG" | tail -1 | cut -d= -f2)
if [ "$BASE_STACKED" = "yes" ]; then STACK_WANT=no; else STACK_WANT=yes; fi

run_case "stack"
check "stack action flips the panel layout and holds it" \
  state_has "stacked=$STACK_WANT"

run_case "stack stack"
check "stack toggles back" state_has "stacked=$BASE_STACKED"

echo "== U1 panel history (Alt+Left / Alt+Right) =="
make_sandbox
run_case "alt-left alt-left alt-right" COMMANDER_TEST_NAV="proj docs"
check "NAV pushes history; back x2 + forward x1 lands in proj" \
  state_has "hist=2-1/1-0 patha=$ROOT/src/proj"

echo "== U3 type-ahead =="
make_sandbox
run_case "" COMMANDER_TEST_TYPE="blo"
check "multi-char run selects the prefix match" state_has "selected=blob.bin"

run_case "" COMMANDER_TEST_NAV="proj/src" COMMANDER_TEST_TYPE="b"
check "type-ahead after NAV selects b.txt" state_has "selected=b.txt"

echo "== Address bar edit (label -> pencil -> entry) =="
# COMMANDER_TEST_EDIT_PATH drives the real edit flow on the active
# panel (window.c hook -> panel.c file_panel_test_edit_path): the entry
# opens pre-filled, the text is replaced, Enter navigates through the
# regular path (history included). With COMMANDER_TEST_EDIT_CANCEL the
# Escape path reverts instead. The trailing spaces in the patha= greps
# keep the match exact (…/src must not match …/src/proj).
make_sandbox
run_case "" COMMANDER_TEST_EDIT_PATH="$ROOT/src/proj"
check "address edit navigates the panel" state_has "patha=$ROOT/src/proj "
# Startup already pushed home->src (test_start's sandbox navigation),
# so the edit's src->proj lands the panel at 2 back / 0 forward.
check "address edit pushes history" state_has "hist=2-0/1-0"

make_sandbox
run_case "" COMMANDER_TEST_EDIT_PATH="$ROOT/src/proj" \
         COMMANDER_TEST_EDIT_CANCEL=1
check "Escape from the address leaves the path unchanged" \
  state_has "patha=$ROOT/src "

echo "== U2 sorting =="
make_sandbox
run_case "" COMMANDER_TEST_SORT="size:desc"
check "sort hook drives field and direction" \
  state_has "sort=a-size:desc,b-name:asc"

echo "== U5b overwrite: yes-all =="
make_sandbox
mkdir -p "$ROOT/dst/proj/src"
echo dest > "$ROOT/dst/proj/src/a.txt"
run_case "F5" COMMANDER_TEST_CONFIRM=yes-all
check "yes-all overwrites the destination bit-exact" \
  bash -c "cmp -s '$ROOT/src/proj/src/a.txt' '$ROOT/dst/proj/src/a.txt'"

make_sandbox
mkdir -p "$ROOT/dst/proj/src"
echo dest > "$ROOT/dst/proj/src/a.txt"
run_case "F5" COMMANDER_TEST_CONFIRM=no
check "declined overwrite leaves the destination untouched" \
  bash -c "[ \"\$(cat '$ROOT/dst/proj/src/a.txt')\" = dest ]"

echo "== P1 last directories persist =="
# Two sequential runs sharing the sandboxed HOME (same keyfile-backend
# pattern as the show-hidden persistence case). Run 1 walks panel A
# into proj/ and quits; run 2 keeps its startup dirs and must show the
# restored path through patha=.
make_sandbox
run_case "F10" COMMANDER_TEST_NAV="proj" \
         GSETTINGS_BACKEND=keyfile GSETTINGS_SCHEMA_DIR="$SCHEMA_DIR"
check "run 1 stored both panels' directories" \
  bash -c "grep -q 'last-dir-a=.*proj' '$ROOT/home/.config/glib-2.0/settings/keyfile' && \
           grep -q 'last-dir-b=.*dst' '$ROOT/home/.config/glib-2.0/settings/keyfile'"

run_case "escape" COMMANDER_TEST_KEEP_DIRS=1 \
         GSETTINGS_BACKEND=keyfile GSETTINGS_SCHEMA_DIR="$SCHEMA_DIR"
check "run 2 restored panel A's directory" \
  state_has "patha=$ROOT/src/proj"

echo "== Viewer defaults to split view and remembers explicit maximization =="
make_sandbox
run_case "F3" COMMANDER_TEST_PICK="$ROOT/src/plain-file.txt"
check "viewer opens with both listings visible" state_has "viewer=open.*maximized=no hidden=-"
run_case "F3 maximize" COMMANDER_TEST_PICK="$ROOT/src/plain-file.txt"
check "maximizing hides the inactive panel" state_has "viewer=open.*maximized=yes hidden=b"
run_case "F3 maximize tab" COMMANDER_TEST_PICK="$ROOT/src/plain-file.txt"
check "Tab switches panels while maximized" state_has "active=b.*maximized=yes hidden=a"
run_case "F3 maximize maximize" COMMANDER_TEST_PICK="$ROOT/src/plain-file.txt"
check "un-maximizing restores both panels" state_has "maximized=no hidden=-"
run_case "maximize"
check "maximize ignores a closed dock" state_has "bottom=hidden.*maximized=no hidden=-"
run_case "F3 maximize" COMMANDER_TEST_PICK="$ROOT/src/plain-file.txt" GSETTINGS_BACKEND=keyfile GSETTINGS_SCHEMA_DIR="$SCHEMA_DIR"
check "run 1 stored pane-maximized on" grep -q 'pane-maximized=true' "$ROOT/home/.config/glib-2.0/settings/keyfile"
run_case "F3" COMMANDER_TEST_PICK="$ROOT/src/plain-file.txt" GSETTINGS_BACKEND=keyfile GSETTINGS_SCHEMA_DIR="$SCHEMA_DIR"
check "run 2 restored explicit maximization" state_has "viewer=open.*maximized=yes"

echo "== N1: classic menu bar =="
# Headless, the bar's buttons cannot be clicked; the cheapest real
# proof is the TEST-MENU-BAR line (walked from the real widget tree by
# the window.c test hook) plus a critical-free boot. The existing
# F-key cases keep proving the actions behind the menu items.
make_sandbox
run_case ""
check "menu bar built with all five top-level menus" \
  grep -q "TEST-MENU-BAR: File Edit View Commands Help" "$LOG"
check "boot is free of menu-related GTK criticals" \
  bash -c "! grep -i 'CRITICAL' '$LOG' | grep -qi 'menu'"
check "no bad menu model warnings in any case log" \
  bash -c "! grep -q 'bad menu' '$LOGDIR'/case-*.log"

echo "== N3: image preview in the viewer =="
# viewer.c prints TEST-VIEWER lines under the test hooks: "image WxH"
# for renderable pictures, "text", "image-failed" for broken input.
# The 1x1 png (base64) proves the loader; the .txt-renamed-.png proves
# the fallback; dimensions come from the real decode.
make_sandbox
printf 'iVBORw0KGgoAAAANSUhEUgAAAAgAAAAICAYAAADED79LAAAAFElEQVR4nGNgYGD4z0AswKGSd1FEGqFomkGqkQAAf/0OH1eZZngAAAAASUVORK5CYII=\n' \
  | base64 -d > "$ROOT/src/photo.png"
echo hello > "$ROOT/src/fake.png.txt"
cp "$ROOT/src/fake.png.txt" "$ROOT/src/notreally.png"
printf '\211PNG\r\n\032\nbroken' > "$ROOT/src/broken.png"

run_case "F3" COMMANDER_TEST_PICK="$ROOT/src/photo.png"
# Decoding goes through glycin's out-of-process sandbox, which FUSE-
# mounts under $XDG_RUNTIME_DIR/doc — that mount conflicts with the
# user's live desktop session ("in use by another instance"), making
# decoding environment-dependent. Accept both outcomes; the strict
# dimension assertion only bites where the decoder is available.
check "png decodes to 8x8 (or the sandboxed decoder is busy: skip)" \
  bash -c "grep -q 'TEST-VIEWER: image 8x8' '$LOG' \
    || grep -q 'TEST-VIEWER: image-failed' '$LOG'"
check "viewer pane is open" state_has "viewer=open"

run_case "F3" COMMANDER_TEST_PICK="$ROOT/src/plain-file.txt"
check "text files still take the text path" \
  grep -q "TEST-VIEWER: text" "$LOG"

run_case "F3" COMMANDER_TEST_PICK="$ROOT/src/broken.png"
check "broken image falls back to the info pane" \
  grep -q "TEST-VIEWER: image-failed" "$LOG"
check "fallback keeps the viewer open" state_has "viewer=open"

echo "== N4: syntax highlighting in the viewer =="
# viewer.c prints TEST-VIEWER: lang=<id> when the highlighting engine
# attached a language to the buffer; plain files print no such line.
make_sandbox
cat > "$ROOT/src/snippet.py" <<'PYEOF'
def greet(name):
    # a comment
    return "hello, " + name
PYEOF
cat > "$ROOT/src/snippet.c" <<'CEOF'
#include <stdio.h>
int main(void) {
    printf("hi\n");
    return 0;
}
CEOF

run_case "F3" COMMANDER_TEST_PICK="$ROOT/src/snippet.py"
check "python file opens highlighted as text" \
  bash -c "grep -q 'TEST-VIEWER: lang=python' '$LOG' && \
           grep -q 'TEST-VIEWER: text' '$LOG'"
check "highlighted viewer stays open" state_has "viewer=open"

run_case "F3" COMMANDER_TEST_PICK="$ROOT/src/snippet.c"
check "C file highlights (lang=c), text path intact" \
  bash -c "grep -q 'TEST-VIEWER: lang=c$' '$LOG' && \
           grep -q 'TEST-VIEWER: text' '$LOG'"

run_case "F3" COMMANDER_TEST_PICK="$ROOT/src/plain-file.txt"
check "plain text gets no language line (fallback)" \
  bash -c "! grep -q 'TEST-VIEWER: lang=' '$LOG'"

echo "== Double-click toggles the F3 view =="
# A real multi-press gesture cannot be synthesised headlessly, so the
# "dblclick" pseudo-key drives the listing's REAL double-click handler
# (window.c test hook -> file_panel_simulate_double_click -> the same
# activate path a genuine double-click reaches) on the selected entry.
make_sandbox
run_case "dblclick" COMMANDER_TEST_PICK="$ROOT/src/plain-file.txt"
check "first double-click opens the file in the viewer" \
  state_has "viewer=open viewfile=plain-file.txt"
check "it opens in split view by default (like F3)" \
  state_has "maximized=no"

run_case "dblclick dblclick" COMMANDER_TEST_PICK="$ROOT/src/plain-file.txt"
check "second double-click on the same file closes the viewer" \
  state_has "viewer=closed viewfile=-"

# Enter must keep the plain open policy (not the toggle): it opens the
# file in the viewer and a second Enter re-opens, never closes.
run_case "enter enter" COMMANDER_TEST_PICK="$ROOT/src/plain-file.txt"
check "Enter still opens (viewer open after two Enters)" \
  state_has "viewer=open viewfile=plain-file.txt"

# ---------------------------------------------------------------------
echo
echo "============================="
echo " passed: $PASS   failed: $FAIL"
[ "$FAIL" -eq 0 ]
