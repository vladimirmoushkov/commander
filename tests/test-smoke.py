"""Exercise Commander on a private Wayland display or a GVfs WebDAV mount."""

import functools
import http.server
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
import time
from urllib.parse import quote, urlsplit
from xml.etree import ElementTree as ET


class WebDAVHandler(http.server.SimpleHTTPRequestHandler):
    """The WebDAV operations used by GIO for the isolated fixtures."""

    def do_OPTIONS(self):
        self.send_response(200)
        self.send_header("DAV", "1")
        self.send_header("Allow", "OPTIONS, PROPFIND, HEAD, GET, MKCOL, PUT, MOVE, DELETE")
        self.end_headers()

    def do_PROPFIND(self):
        self.server.propfind_requests.append((self.path.rstrip("/"), self.headers.get("Depth")))
        path = Path(self.translate_path(self.path))
        if not path.exists():
            self.send_error(404)
            return

        root = ET.Element("{DAV:}multistatus")
        entries = [path]
        if path.is_dir() and self.headers.get("Depth") != "0":
            entries.extend(sorted(path.iterdir()))
        for entry in entries:
            response = ET.SubElement(root, "{DAV:}response")
            relative = entry.relative_to(self.directory)
            href = "/" if relative == Path(".") else "/" + quote(relative.as_posix())
            if entry.is_dir() and href != "/":
                href += "/"
            ET.SubElement(response, "{DAV:}href").text = href
            propstat = ET.SubElement(response, "{DAV:}propstat")
            prop = ET.SubElement(propstat, "{DAV:}prop")
            file_type = ET.SubElement(prop, "{DAV:}resourcetype")
            stat = entry.stat()
            if entry.is_dir():
                ET.SubElement(file_type, "{DAV:}collection")
            else:
                ET.SubElement(prop, "{DAV:}getcontentlength").text = str(stat.st_size)
                ET.SubElement(prop, "{DAV:}getcontenttype").text = self.guess_type(str(entry))
            # Keep the validator stable across a MOVE, but distinguish files
            # written or replaced within the same HTTP-date second.
            ET.SubElement(prop, "{DAV:}getetag").text = f'"{stat.st_ino:x}-{stat.st_mtime_ns:x}-{stat.st_size:x}"'
            ET.SubElement(prop, "{DAV:}getlastmodified").text = self.date_time_string(stat.st_mtime)
            ET.SubElement(propstat, "{DAV:}status").text = "HTTP/1.1 200 OK"

        body = ET.tostring(root, encoding="utf-8", xml_declaration=True)
        self.send_response(207)
        self.send_header("Content-Type", "application/xml; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def finish_write(self, status):
        self.send_response(status)
        self.send_header("Content-Length", "0")
        self.end_headers()

    def do_MKCOL(self):
        self.server.created_collections.append(self.path)
        try:
            Path(self.translate_path(self.path)).mkdir()
        except FileExistsError:
            self.send_error(405)
        except FileNotFoundError:
            self.send_error(409)
        else:
            self.finish_write(201)

    def do_PUT(self):
        path = Path(self.translate_path(self.path))
        contents = self.rfile.read(int(self.headers.get("Content-Length", "0")))
        try:
            if self.server.fail_upload and contents:
                # A server may leave a partial resource after running out of space.
                path.write_bytes(contents[:2])
                self.finish_write(507)
                return
            status = 204 if path.exists() else 201
            path.write_bytes(contents)
        except FileNotFoundError:
            self.send_error(409)
        else:
            self.finish_write(status)

    def do_MOVE(self):
        source = Path(self.translate_path(self.path))
        location = urlsplit(self.headers["Destination"])
        if location.netloc and location.netloc != self.headers["Host"]:
            self.send_error(502)
            return
        destination = Path(self.translate_path(location.path))
        exists = destination.exists()
        if exists and self.headers.get("Overwrite") == "F":
            self.send_error(412)
            return
        try:
            source.replace(destination)
        except FileNotFoundError:
            self.send_error(404)
        else:
            self.finish_write(204 if exists else 201)

    def do_DELETE(self):
        path = Path(self.translate_path(self.path))
        try:
            if path.is_dir():
                path.rmdir()
            else:
                path.unlink()
        except FileNotFoundError:
            self.send_error(404)
        else:
            self.finish_write(204)


def run_scenario(binary, source, destination, name, backend, keys, **options):
    pick = source / name if isinstance(source, Path) else source + name
    env = os.environ | {
        "GDK_BACKEND": backend,
        "G_DEBUG": "fatal-criticals",
        "GSETTINGS_SCHEMA_DIR": str(binary.parent.parent / "data"),
        "COMMANDER_TEST_SRC": str(source),
        "COMMANDER_TEST_DST": str(destination),
        "COMMANDER_TEST_PICK": str(pick),
        "COMMANDER_TEST_KEY": keys,
        "COMMANDER_TEST_LOG": "1",
        "COMMANDER_TEST_WAIT": "2",
        **options,
    }
    if backend == "wayland":
        env.pop("DISPLAY", None)
        env["WAYLAND_DISPLAY"] = "commander-test"
    run = subprocess.run([binary], env=env, stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT, text=True, timeout=30)
    print(run.stdout, end="")
    if run.returncode != 0:
        raise RuntimeError(f"Commander exited with status {run.returncode}")
    return run.stdout


def run_commander(binary, source, destination, name, backend):
    log = run_scenario(binary, source, destination, name, backend, "F5 F3",
                       GSETTINGS_BACKEND="keyfile")
    if "TEST-TRANSFER: 100%" not in log or "TEST-STATE: viewer=open" not in log:
        raise RuntimeError("The copy or viewer did not finish")
    if "Verified 1 copied item" not in log:
        raise RuntimeError("Staged copy verification did not finish")


def check_search(binary, source, destination, backend):
    # WebDAV can omit optional metadata such as standard::is-hidden.
    log = run_scenario(binary, source, destination, "example.txt", backend,
                       "ctrl-t ctrl-d ctrl-f", COMMANDER_TEST_SEARCH="*.txt",
                       COMMANDER_TEST_SEARCH_MODE="1",
                       COMMANDER_TEST_SEARCH_CONTENTS="special phrase",
                       COMMANDER_TEST_SEARCH_REVEAL="other")
    for expected in ("TEST-TABS: a=2/2 b=1/1", "TEST-SEARCH: 1 result",
                     "active=b ", "selected=nested.txt", "dialog=0"):
        if expected not in log:
            raise RuntimeError(f"Recursive search did not report {expected}")


def check_copy(source, destination):
    if source.read_bytes() != destination.read_bytes():
        raise RuntimeError("The copied contents differ from the source")


def check_personalization(binary, source, destination, backend):
    # Preconfigure a fresh profile and reopen it in Commander. A saved
    # command can act on local paths, never a remote working directory.
    env = os.environ | {"GSETTINGS_SCHEMA_DIR": str(binary.parent.parent / "data"),
                        "GSETTINGS_BACKEND": "keyfile"}
    for key, value in {
        "color-scheme": "light",
        "row-density": "compact",
        "verify-copies": "true",
        "custom-commands": "[('lines', 'Count lines', 'wc -l {file}')]",
        "panel-shortcuts": "{'custom:lines': '<Control><Shift>j', 'view': ''}",
    }.items():
        subprocess.run(["gsettings", "set", "moushkov.vladimir.commander", key, value],
                       env=env, check=True, timeout=5)
    log = run_scenario(binary, source, destination, "example.txt", backend, "F3 ctrl-shift-j",
                       GSETTINGS_BACKEND="keyfile")
    expected = "dialog=1" if isinstance(source, Path) else "Open a local folder first"
    if "viewer=closed" not in log or expected not in log:
        raise RuntimeError("Panel shortcut did not respect the active folder")
    # Keep copy verification enabled for the transfer checks, but restore
    # F3 after deliberately disabling it in the shortcut regression.
    subprocess.run(["gsettings", "reset", "moushkov.vladimir.commander", "panel-shortcuts"],
                   env=env, check=True, timeout=5)


def check_sync(binary, source, destination, fixture, backend):
    # Compare identical files by content and bring across a missing nested
    # file. The folder itself already exists at both ends.
    (destination / "sub").mkdir()
    log = run_scenario(binary, source, destination, "example.txt", backend, "sync",
                       COMMANDER_TEST_SYNC_CHECKSUM="1", COMMANDER_TEST_SYNC_APPLY="1")
    if "TEST-SYNC-ROW: sub/nested.txt" not in log or "TEST-SYNC-ROW: example.txt" in log:
        raise RuntimeError("The checksum plan did not isolate the missing file")
    check_copy(fixture.parent / "sub/nested.txt", destination / "sub/nested.txt")
    log = run_scenario(binary, source, destination, "example.txt", backend, "compare")
    if "TEST-COMPARE: Files are identical" not in log:
        raise RuntimeError("The copied file did not compare equal")


def wayland_smoke(binary, mutter, source, destination, fixture):
    runtime = Path(os.environ["XDG_RUNTIME_DIR"])
    log = runtime / "mutter.log"
    with log.open("w") as output:
        compositor = subprocess.Popen(
            [mutter, "--wayland", "--headless", "--no-x11",
             "--virtual-monitor", "1280x720", "--wayland-display", "commander-test"],
            stdout=output, stderr=subprocess.STDOUT,
        )
        try:
            deadline = time.monotonic() + 10
            while not (runtime / "commander-test").is_socket():
                if compositor.poll() is not None or time.monotonic() >= deadline:
                    raise RuntimeError("Mutter did not start a Wayland display")
                time.sleep(0.05)
            layout = run_scenario(binary, source, destination, fixture.name, "wayland",
                                  "action-places action-toolbar action-view-thumbnails ctrl-t ctrl-w ctrl-shift-t")
            if "places=1 toolbar=1 single=0 linked=0 view=2" not in layout or "a=2/2 b=1/1" not in layout:
                raise RuntimeError("The new layout or tab shortcuts did not work under Wayland")
            for action in ("disk-usage", "file-tags", "checksums", "connections"):
                log = run_scenario(binary, source, destination, fixture.name, "wayland", "action-" + action)
                if "dialog=1" not in log:
                    raise RuntimeError(f"The {action} dialog did not open under Wayland")
            check_search(binary, source, destination, "wayland")
            hits = run_scenario(
                binary, source, destination, fixture.name, "wayland", "ctrl-f",
                COMMANDER_TEST_SEARCH="*.txt", COMMANDER_TEST_SEARCH_MODE="1",
                COMMANDER_TEST_SEARCH_TAB="1", COMMANDER_TEST_SEARCH_WITHIN="sub/")
            if "TEST-TABS: a=2/2 b=1/1" not in hits or "TEST-SEARCH-VISIBLE: 1" not in hits:
                raise RuntimeError("Filtered search results did not open in a Wayland tab")
            check_personalization(binary, source, destination, "wayland")
            run_commander(binary, source, destination, fixture.name, "wayland")
            check_copy(fixture, destination / fixture.name)
            results = run_scenario(
                binary, source, destination, fixture.name, "wayland", "F5 action-transfers",
                COMMANDER_TEST_CONFIRM="identical", GSETTINGS_BACKEND="keyfile")
            if "Skipped identical file" not in results:
                raise RuntimeError("The transfer center did not report the identical file")
            check_copy(fixture, destination / fixture.name)
            check_sync(binary, source, destination, fixture, "wayland")
        except Exception:
            print(log.read_text(), end="", file=sys.stderr)
            raise
        finally:
            if compositor.poll() is None:
                compositor.terminate()
                compositor.wait(timeout=5)


def check_remote_upload(binary, server, local, uploads, uri, name):
    target = uploads / name
    run_commander(binary, local, uri + "uploads/", name, "x11")
    check_copy(local / name, target)
    if list(uploads.iterdir()) != [target]:
        raise RuntimeError("The upload left staging files on the mount")

    original = target.read_bytes()
    (local / name).write_bytes(b"replacement")
    server.fail_upload = True
    try:
        log = run_scenario(binary, local, uri + "uploads/", name, "x11", "F5",
                           COMMANDER_TEST_CONFIRM="yes")
        if "TEST-DIALOG: Copy failed" not in log:
            raise RuntimeError("The failed upload was not reported")
        if target.read_bytes() != original or list(uploads.iterdir()) != [target]:
            raise RuntimeError("A partial upload replaced the destination or left a staged file")
        if server.created_collections:
            raise RuntimeError("Individual uploads should not require WebDAV collections")
    finally:
        server.fail_upload = False
        (local / name).write_bytes(original)


def check_remote_merge(binary, server, local, uploads, uri):
    # Cancel at the folder conflict to isolate the preflight requests
    # from the fresh per-file checks immediately before publication.
    incoming = local / "merge" / "chapter"
    existing = uploads / "merge" / "chapter"
    incoming.mkdir(parents=True)
    existing.mkdir(parents=True)
    for i in range(12):
        (incoming / f"note-{i}.txt").write_text("new")
        (existing / f"note-{i}.txt").write_text("old")
    server.propfind_requests.clear()
    log = run_scenario(binary, local, uri + "uploads/", "merge", "x11", "F5",
                       COMMANDER_TEST_CONFIRM="no")
    if "TEST-CONFLICT: merge no" not in log:
        raise RuntimeError("The remote folder conflict was not presented")
    folder = "/uploads/merge/chapter"
    if (folder, "1") not in server.propfind_requests or any(
            path.startswith(folder + "/") for path, _ in server.propfind_requests):
        raise RuntimeError(f"Expected a batched remote merge scan: {server.propfind_requests}")
    if any((existing / f"note-{i}.txt").read_text() != "old" for i in range(12)):
        raise RuntimeError("Cancelled merge changed a remote file")


def remote_smoke(binary, gio, source, destination, fixture):
    uploads = source / "uploads"
    uploads.mkdir()
    handler = functools.partial(WebDAVHandler, directory=source)
    with http.server.ThreadingHTTPServer(("127.0.0.1", 0), handler) as server:
        server.propfind_requests = []
        server.created_collections = []
        server.fail_upload = False
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        uri = f"dav://127.0.0.1:{server.server_port}/"
        try:
            mount = subprocess.run([gio, "mount", uri], stdout=subprocess.PIPE,
                                   stderr=subprocess.STDOUT, text=True, timeout=15)
            if mount.returncode != 0:
                print(mount.stdout, end="", file=sys.stderr)
                if ("volume doesn’t implement mount" in mount.stdout or
                        "volume doesn't implement mount" in mount.stdout or
                        "specified location is not supported" in mount.stdout):
                    return 77
                return 1
            try:
                check_search(binary, uri, destination, "x11")
                check_personalization(binary, uri, destination, "x11")
                run_commander(binary, uri, destination, fixture.name, "x11")
                check_copy(fixture, destination / fixture.name)
                remote = run_scenario(binary, destination, source, fixture.name, "x11",
                                      "action-connections", COMMANDER_TEST_CONNECTION=uri)
                if "TEST-CONNECTION: opened" not in remote:
                    raise RuntimeError("The connection manager did not open the WebDAV mount")
                check_remote_upload(binary, server, destination, uploads, uri, fixture.name)
                (destination / "uploads").mkdir()
                check_sync(binary, uri, destination, fixture, "x11")
                check_copy(fixture, destination / "uploads" / fixture.name)
                check_remote_merge(binary, server, destination, uploads, uri)
            finally:
                subprocess.run([gio, "mount", "-u", uri], timeout=10, check=True)
        finally:
            server.shutdown()
            thread.join()
    return 0


def in_session(mode, binary, backend, root):
    source = root / "source"
    destination = root / "destination"
    source.mkdir()
    destination.mkdir()
    fixture = source / "example.txt"
    fixture.write_text("Commander smoke-test data\n", encoding="utf-8")
    (source / "sub").mkdir()
    (source / "sub" / "nested.txt").write_text("special phrase", encoding="utf-8")

    if mode == "wayland":
        wayland_smoke(binary, backend, source, destination, fixture)
        return 0
    return remote_smoke(binary, backend, source, destination, fixture)


def main():
    if sys.argv[1] == "--session":
        _, _, mode, binary, backend, root = sys.argv
        return in_session(mode, Path(binary), backend, Path(root))

    _, mode, binary, dbus, backend, *display = sys.argv
    with tempfile.TemporaryDirectory(prefix="commander-smoke.") as temporary:
        root = Path(temporary)
        home, runtime = root / "home", root / "runtime"
        home.mkdir(mode=0o700)
        runtime.mkdir(mode=0o700)
        env = os.environ | {
            "HOME": str(home),
            "XDG_CONFIG_HOME": str(home / ".config"),
            "XDG_DATA_HOME": str(home / ".local/share"),
            "XDG_CACHE_HOME": str(home / ".cache"),
            "XDG_STATE_HOME": str(home / ".local/state"),
            "XDG_RUNTIME_DIR": str(runtime),
            "GSETTINGS_BACKEND": "memory",
            "GSK_RENDERER": "cairo",
            "GTK_A11Y": "none",
            "LC_ALL": "C",
        }
        wrapper = []
        if display:
            help_text = subprocess.check_output([display[0], "--help"], text=True)
            wrapper = [display[0], "-d" if "--auto-display" in help_text else "-a", "-w", "0"]
        args = [dbus, "--", sys.executable, __file__, "--session", mode,
                str(Path(binary).resolve()), backend, temporary]
        return subprocess.run(wrapper + args, env=env, timeout=70).returncode


if __name__ == "__main__":
    sys.exit(main())
