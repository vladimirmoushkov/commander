#!/usr/bin/env bash
# Drive the productivity shortcuts in a private HOME.
set -euo pipefail
bin=${1:-./build/src/commander}
tmp=$(mktemp -d /tmp/commander-productivity.XXXXXXXX)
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

fixture cut
run 'ctrl-x'
[[ -f $src/a.txt && ! -e $dst/a.txt ]]
run 'ctrl-x tab ctrl-t ctrl-v'
[[ ! -e $src/a.txt && $(cat "$dst/a.txt") == sample ]]
grep -q 'TEST-TABS: a=1/1 b=2/2' "$tmp/log"

fixture undo
run 'ctrl-x tab ctrl-v ctrl-z'
grep -q 'TEST-UNDO: Move' "$tmp/log"
[[ -f $src/a.txt && ! -e $dst/a.txt ]]

fixture replace
run 'ctrl-x ctrl-c tab ctrl-v'
cmp "$src/a.txt" "$dst/a.txt"

fixture preview
run 'space'
grep -q 'viewer=open viewfile=a.txt' "$tmp/log"
run 'space space'
grep -q 'viewer=closed' "$tmp/log"
run 'ctrl-l space ctrl-x ctrl-p ctrl-t'
grep -q 'editing=1 .*dialog=0' "$tmp/log"
grep -q 'viewer=closed' "$tmp/log"
grep -q 'TEST-TABS: a=1/1 b=1/1' "$tmp/log"

fixture palette
run 'ctrl-p'
grep -q 'dialog=1' "$tmp/log"
export GSETTINGS_BACKEND=keyfile
gsettings set moushkov.vladimir.commander shortcut-aliases "{'J': 'new-tab'}"
run 'ctrl-shift-j'
grep -q 'TEST-TABS: a=2/2 b=1/1' "$tmp/log"
run 'ctrl-grave ctrl-shift-j ctrl-t ctrl-p'
grep -q 'terminal=a' "$tmp/log"
grep -q 'dialog=0' "$tmp/log"
grep -q 'TEST-TABS: a=1/1 b=1/1' "$tmp/log"

run 'ctrl-t ctrl-grave ctrl-f'
grep -q 'TEST-DOCK: lists=1/1 terminal-search=1' "$tmp/log"
grep -q 'TEST-TABS: a=2/2 b=1/1' "$tmp/log"
grep -q 'dialog=0' "$tmp/log"

fixture compact
mkdir -p "$XDG_CONFIG_HOME/commander"
printf '[window]\nwidth=540\nheight=680\n' >"$XDG_CONFIG_HOME/commander/window-state"
run 'ctrl-t F1'
grep -q 'TEST-MENU: compact' "$tmp/log"
grep -q 'help=open .*stacked=yes' "$tmp/log"
grep -q 'TEST-TABS: a=2/2 b=1/1' "$tmp/log"

fixture keyboard
echo sample >"$src/Яблоко.txt"
# A type-ahead jump must move keyboard focus to the selected row. Insert
# toggles that row independently of whether it is already selected.
run 'insert' COMMANDER_TEST_TYPE=яб
grep -q 'TEST-UI: .*count=0' "$tmp/log"
run 'insert insert' COMMANDER_TEST_TYPE=яб
grep -q 'selected=Яблоко.txt' "$tmp/log"
grep -q 'TEST-UI: .*count=1' "$tmp/log"

fixture terminal
run 'ctrl-grave ctrl-f' COMMANDER_TEST_TERM_QUERY='['
grep -q 'TEST-TERM-SEARCH: query=1' "$tmp/log"
run 'ctrl-grave' SHELL="$tmp/no-such-shell"
grep -q 'TEST-DIALOG: Cannot start terminal' "$tmp/log"
grep -q 'terminal=none .*bottom=hidden' "$tmp/log"

fixture shell-input
# The shell remains the foreground process while its own read builtin
# waits. Navigating into a folder must never answer that read.
folder="$src/Work notes"
mkdir "$folder"
cat >"$tmp/read-shell" <<'SHELL'
#!/usr/bin/env bash
if [[ $PROMPT != no ]]; then
  printf '\033]666;vte.shell.precmd!\033\\'
fi
if [[ $PROMPT == busy ]]; then
  printf '\033]666;vte.shell.preexec!\033\\'
fi
if IFS= read -r -t 1.2 line; then
  printf '%s\n' "$line" >"$HOME/read-result"
else
  printf 'no input\n' >"$HOME/read-result"
fi
SHELL
chmod +x "$tmp/read-shell"
run 'ctrl-grave ctrl-grave enter' SHELL="$tmp/read-shell" COMMANDER_TEST_PICK="$folder" PROMPT=no
grep -Fq "patha=$folder " "$tmp/log"
grep -Fxq 'no input' "$HOME/read-result"

# A shell advertising an empty prompt can still follow the listing.
if pkg-config --atleast-version=0.78 vte-2.91-gtk4; then
  run 'ctrl-grave ctrl-grave enter' SHELL="$tmp/read-shell" COMMANDER_TEST_PICK="$folder" PROMPT=yes
  grep -Fxq "cd -- '$folder'" "$HOME/read-result"
  run 'ctrl-grave ctrl-grave enter' SHELL="$tmp/read-shell" COMMANDER_TEST_PICK="$folder" PROMPT=busy
  grep -Fxq 'no input' "$HOME/read-result"
fi
