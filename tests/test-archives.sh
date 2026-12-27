#!/usr/bin/env bash
# Exercise archive browsing, safe extraction, updates and history.
set -euo pipefail
bin=${1:-./build/src/commander}
tmp=$(mktemp -d /tmp/commander-archives.XXXXXXXX)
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

src=$tmp/source
dst=$tmp/destination
export TMPDIR=$tmp/staging COMMANDER_TEST_SRC=$src COMMANDER_TEST_DST=$dst
mkdir -p "$src" "$dst" "$TMPDIR"

python3 - "$src" <<'PY'
import gzip, io, pathlib, sys, tarfile, zipfile
base = pathlib.Path(sys.argv[1])
with zipfile.ZipFile(base / 'project.zip', 'w') as archive:
    archive.writestr('folder/docs/notes.txt', 'notes')
    archive.writestr('folder/new.txt', 'sample')
    archive.writestr('empty/', '')
with zipfile.ZipFile(base / 'unsafe.zip', 'w') as archive:
    archive.writestr('../outside', 'escaped')
with zipfile.ZipFile(base / 'absolute.zip', 'w') as archive:
    archive.writestr('/absolute.txt', 'unsafe')
with zipfile.ZipFile(base / 'self.zip', 'w') as archive:
    archive.writestr('self.zip', 'do not overwrite the source')
with tarfile.open(base / 'bundle.tar.gz', 'w:gz') as archive:
    info = tarfile.TarInfo('report')
    info.size = 4
    archive.addfile(info, io.BytesIO(b'data'))
with tarfile.open(base / 'link.tar', 'w') as archive:
    link = tarfile.TarInfo('symlink')
    link.type = tarfile.SYMTYPE
    link.linkname = '../unsafe'
    archive.addfile(link)
with gzip.open(base / 'plain.txt.gz', 'wb') as stream:
    stream.write(b'plain text')
PY
echo 'broken' >"$src/broken.zip"
cp "$src/project.zip" "$tmp/original"

run () {
  local archive=$1 keys=$2
  shift 2
  echo "Testing $keys $archive $*"
  env COMMANDER_TEST_KEY="$keys" COMMANDER_TEST_PICK="$src/$archive" "$@" \
    timeout 18 xvfb-run "$display" -w 0 -s "-screen 0 1280x800x24" dbus-run-session -- \
    env G_DEBUG=fatal-criticals "$bin" >"$tmp/log" 2>&1
  grep -q 'TEST-STATE:' "$tmp/log"
  ! compgen -G "$TMPDIR/commander-extract-*" >/dev/null || return 1
  ! compgen -G "$src/.commander-archive-*" >/dev/null || return 1
}

run project.zip enter COMMANDER_TEST_ARCHIVE_FOLDER=folder/docs COMMANDER_TEST_ARCHIVE_EXTRACT=notes.txt
grep -q 'TEST-MEMBER: folder/docs/notes.txt' "$tmp/log"
[[ $(cat "$dst/notes.txt") == notes ]]
run project.zip archive COMMANDER_TEST_ARCHIVE_EXTRACT=folder
[[ $(cat "$dst/folder/docs/notes.txt") == notes && $(cat "$dst/folder/new.txt") == sample ]]
run project.zip 'archive ctrl-z' COMMANDER_TEST_ARCHIVE_EXTRACT=empty COMMANDER_TEST_CONFIRM=yes
grep -q 'TEST-UNDO: Copy' "$tmp/log"
[[ ! -e $dst/empty ]]
echo before >"$dst/notes.txt"
run project.zip archive COMMANDER_TEST_ARCHIVE_FOLDER=folder/docs COMMANDER_TEST_ARCHIVE_EXTRACT=notes.txt COMMANDER_TEST_CONFIRM=no
[[ $(cat "$dst/notes.txt") == before ]]
run plain.txt.gz archive COMMANDER_TEST_ARCHIVE_EXTRACT=plain.txt
[[ $(cat "$dst/plain.txt") == 'plain text' ]]
run link.tar archive
grep -q 'Omitted 1 ' "$tmp/log"
run self.zip archive COMMANDER_TEST_ARCHIVE_EXTRACT=self.zip COMMANDER_TEST_DST="$src"
grep -q 'avoid overwriting the archive' "$tmp/log"
ln -s "$src" "$tmp/alias"
cp "$src/self.zip" "$tmp/self-original"
run self.zip archive COMMANDER_TEST_ARCHIVE_EXTRACT=self.zip COMMANDER_TEST_DST="$tmp/alias" COMMANDER_TEST_CONFIRM=yes
grep -q 'avoid overwriting the archive' "$tmp/log"
cmp "$src/self.zip" "$tmp/self-original"
run plain.txt.gz archive COMMANDER_TEST_ARCHIVE_EXTRACT=plain.txt COMMANDER_TEST_DST="$tmp/alias"
grep -qx 'plain text' "$src/plain.txt"
for name in unsafe.zip absolute.zip; do
  run "$name" archive
  grep -q 'TEST-ARCHIVE: Unsafe' "$tmp/log"
done
run broken.zip archive
grep -q 'TEST-ARCHIVE: Unrecognized archive format' "$tmp/log"

# Add files and directories selected on the opposite side.
dst=$tmp/add
mkdir -p "$dst/extra"
export COMMANDER_TEST_DST=$dst
echo added >"$dst/extra/one"
echo second >"$dst/two"
run project.zip archive COMMANDER_TEST_ARCHIVE_ADD=1 COMMANDER_TEST_CONFIRM=no
cmp "$src/project.zip" "$tmp/original"
[[ ! -e $src/project.zip.bak ]]
run project.zip archive COMMANDER_TEST_ARCHIVE_FOLDER=folder COMMANDER_TEST_ARCHIVE_ADD=1 COMMANDER_TEST_CONFIRM=yes
grep -q 'TEST-HISTORY: Update archive' "$tmp/log"
cmp "$src/project.zip.bak" "$tmp/original"
cp "$src/project.zip" "$tmp/updated"
run project.zip archive COMMANDER_TEST_ARCHIVE_FOLDER=folder COMMANDER_TEST_ARCHIVE_ADD=1 COMMANDER_TEST_CONFIRM=yes
grep -q 'already exists in the archive' "$tmp/log"
cmp "$src/project.zip" "$tmp/updated"

run bundle.tar.gz archive COMMANDER_TEST_ARCHIVE_ADD=1 COMMANDER_TEST_CONFIRM=yes
python3 - "$src" <<'PY'
import pathlib, sys, tarfile, zipfile
base = pathlib.Path(sys.argv[1])
with zipfile.ZipFile(base / 'project.zip') as archive:
    assert archive.read('folder/docs/notes.txt') == b'notes'
    assert archive.read('folder/extra/one') == b'added\n'
    assert archive.read('folder/two') == b'second\n'
with tarfile.open(base / 'bundle.tar.gz', 'r:gz') as archive:
    assert archive.extractfile('report').read() == b'data'
    assert archive.extractfile('extra/one').read() == b'added\n'
PY
echo 'Archive tests passed'
