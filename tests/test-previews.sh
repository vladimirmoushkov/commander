#!/usr/bin/env bash
# Open read-only previews through the real viewer. F4 must keep the original text.
set -euo pipefail
bin=${1:-./build/src/commander}
tmp=$(mktemp -d /tmp/commander-previews.XXXXXXXX)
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

src=$tmp/source
mkdir "$src" "$tmp/dest"
export COMMANDER_TEST_SRC=$src COMMANDER_TEST_DST=$tmp/dest
run () {
  local name=$1 keys=$2
  shift 2
  echo "Testing $keys $name"
  env COMMANDER_TEST_PICK="$src/$name" COMMANDER_TEST_KEY="$keys" "$@" \
    timeout 18 xvfb-run "$display" -w 0 -s "-screen 0 1280x800x24" dbus-run-session -- \
    env G_DEBUG=fatal-criticals "$bin" >"$tmp/log" 2>&1
  grep -q 'TEST-STATE: viewer=open' "$tmp/log"
}

python3 - "$src" <<'PY'
import gzip, io, pathlib, sys, tarfile, zipfile

src = pathlib.Path(sys.argv[1])
with zipfile.ZipFile(src / "mini.zip", "w") as archive:
    archive.writestr("sub/a.txt", "ZIP")
with tarfile.open(src / "mini.tar.gz", "w:gz") as archive:
    entry = tarfile.TarInfo("sub/a.txt")
    entry.size = 3
    archive.addfile(entry, io.BytesIO(b"TAR"))
with gzip.open(src / "mini.gz", "wb") as stream:
    stream.write(b"GZIP")
with zipfile.ZipFile(src / "many.zip", "w") as archive:
    for i in range(1100):
        archive.writestr(str(i), b"")
# Two pages with different sizes. Keep the fixture independent of PDF utilities.
pdf = bytearray(b"%PDF-1.4\n")
offsets = []
for number, body in enumerate([
    "<< /Type /Catalog /Pages 2 0 R >>",
    "<< /Type /Pages /Count 2 /Kids [3 0 R 4 0 R] >>",
    "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 400 600] /Resources << >> >>",
    "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 400] /Resources << >> >>",
], 1):
    offsets.append(len(pdf))
    pdf.extend(f"{number} 0 obj\n{body}\nendobj\n".encode())
xref = len(pdf)
pdf.extend(b"xref\n0 5\n0000000000 65535 f \n")
for offset in offsets:
    pdf.extend(f"{offset:010d} 00000 n \n".encode())
pdf.extend(f"trailer << /Size 5 /Root 1 0 R >>\nstartxref\n{xref}\n%%EOF\n".encode())
(src / "pages.PDF").write_bytes(pdf)
PY

printf '# Héllo <test>\n\n- **Ωmega** and _more_.\n' >"$src/readme.md"
printf '%s' '{"amount":1.2300,"list":[{},2,"a,}"]}' >"$src/data.json"
echo '{bad json}' >"$src/bad.json"
echo failed >"$src/bad.pdf"
echo failed >"$src/bad.zip"
run readme.md space COMMANDER_TEST_PREVIEW_TEXT='• Ωmega and more.'
grep -q 'TEST-VIEWER: markdown styles=3' "$tmp/log"
grep -q 'expected-text=1 editable=0' "$tmp/log"
run readme.md F4 COMMANDER_TEST_PREVIEW_TEXT='**Ωmega**'
grep -q 'expected-text=1 editable=1' "$tmp/log"
run data.json F3 COMMANDER_TEST_PREVIEW_TEXT=$'{\n  "amount": 1.2300,\n  "list": [\n    {},\n    2,\n    "a,}"\n  ]\n}'
grep -q 'TEST-VIEWER: json' "$tmp/log"
grep -q 'expected-text=1 editable=0' "$tmp/log"
run data.json F4 COMMANDER_TEST_PREVIEW_TEXT='{"amount":1.2300,'
grep -q 'expected-text=1 editable=1' "$tmp/log"
run bad.json F3 COMMANDER_TEST_PREVIEW_TEXT='{bad json}'
grep -q 'expected-text=1 editable=0' "$tmp/log"
run pages.PDF F3 COMMANDER_TEST_PDF_NEXT=1
grep -q 'TEST-VIEWER: pdf page=1 / 2' "$tmp/log"
grep -q 'TEST-VIEWER: pdf page=2 / 2' "$tmp/log"
for suffix in zip tar.gz; do
  run "mini.$suffix" F3 COMMANDER_TEST_PREVIEW_TEXT='sub/a.txt'
  grep -q 'TEST-VIEWER: archive' "$tmp/log"
  grep -q 'expected-text=1 editable=0' "$tmp/log"
done
run mini.gz F4
grep -q 'TEST-VIEWER: archive' "$tmp/log"
run many.zip F3 COMMANDER_TEST_PREVIEW_TEXT='Preview limit reached'
grep -q 'expected-text=1 editable=0' "$tmp/log"
for suffix in pdf zip; do
  run "bad.$suffix" F3
  grep -q 'TEST-VIEWER: preview-failed' "$tmp/log"
done
echo 'Preview tests passed'
