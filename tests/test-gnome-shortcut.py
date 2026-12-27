"""Test shortcut lifecycle in an isolated GLib keyfile, without a desktop session."""
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile


def main():
    try:
        from gi.repository import Gio
    except ImportError:
        return 77
    media = "org.gnome.settings-daemon.plugins.media-keys"
    if not Gio.SettingsSchemaSource.get_default().lookup(media, True):
        return 77
    custom = media + ".custom-keybinding"
    key = "custom-keybindings"
    path = "/org/gnome/settings-daemon/plugins/media-keys/custom-keybindings/"
    existing = path + "custom0/"
    target = path + "commander/"
    tool = Path(__file__).resolve().parents[1] / "tools/gnome-shortcut.py"
    with tempfile.TemporaryDirectory() as root:
        build = Path(root) / "build with spaces"
        (build / "src").mkdir(parents=True)
        (build / "data").mkdir()
        binary = build / "src/commander"
        binary.symlink_to(sys.executable)
        (build / "data/gschemas.compiled").touch()
        env = os.environ | {"HOME": root, "XDG_CONFIG_HOME": root, "XDG_DATA_HOME": root,
                            "GSETTINGS_BACKEND": "keyfile", "GSETTINGS_SCHEMA_DIR": root}

        def run(*cmd, success=True):
            result = subprocess.run(cmd, text=True, capture_output=True, env=env)
            if (result.returncode == 0) != success:
                raise RuntimeError(result.stdout + result.stderr)
            return (result.stdout if success else result.stderr).strip()

        args = [sys.executable, tool, "--build-dir", build]
        # A local Shell extension has its own schema directory, invisible to
        # the default GSettings source. A saved binding alone cannot prove
        # the media-keys daemon succeeded in grabbing it.
        (Path(root) / "shell.gschema.xml").write_text("""
          <schemalist><schema id="org.gnome.shell" path="/org/gnome/shell/">
            <key name="enabled-extensions" type="as"><default>['test@local']</default></key>
            <key name="disabled-extensions" type="as"><default>[]</default></key>
          </schema></schemalist>""")
        extension = Path(root) / "gnome-shell/extensions/test@local"
        schemas = extension / "schemas"
        schemas.mkdir(parents=True)
        (extension / "metadata.json").write_text('{"uuid":"test@local"}')
        (schemas / "copy.gschema.xml").write_text("""
          <schemalist><schema id="org.example.Copy" path="/org/example/copy/">
            <key name="copy" type="as"><default>['&lt;Super&gt;c']</default></key>
            <key name="explorer" type="as"><default>['&lt;Super&gt;e']</default></key>
          </schema></schemalist>""")
        for folder in (root, schemas):
            run("glib-compile-schemas", "--strict", folder)
        assert "test@local (explorer)" in run(*args, "--check", success=False)
        assert "test@local (explorer)" in run(*args, success=False)
        run("gsettings", "set", "org.gnome.shell", "disabled-extensions", "['test@local']")
        run(*args, "--check")
        run("gsettings", "reset", "org.gnome.shell", "disabled-extensions")
        run("gsettings", "--schemadir", schemas, "set", "org.example.Copy", "explorer", "[]")
        run("gsettings", "set", media, key, repr([existing]))
        run("gsettings", "set", custom + ":" + existing, "binding", "<Super>E")
        assert "already assigned" in run(*args, success=False)
        assert run("gsettings", "get", media, key) == repr([existing])
        run("gsettings", "set", custom + ":" + existing, "binding", "<Super>y")
        run(*args, "--check")
        assert run("gsettings", "get", media, key) == repr([existing])
        run(*args)
        assert run("gsettings", "get", custom + ":" + target, "binding") == "'<Super>e'"

        # Upgrade the old launcher in place. A conflict must leave the
        # original launcher usable until the conflicting key is released.
        run("gsettings", "set", custom + ":" + target, "binding", "<Super>c")
        run("gsettings", "set", custom + ":" + existing, "binding", "<Mod4>e")
        assert "already assigned" in run(*args, success=False)
        assert run("gsettings", "get", custom + ":" + target, "binding") == "'<Super>c'"
        run("gsettings", "set", custom + ":" + existing, "binding", "<Super>y")
        run(*args)
        run(*args)
        assert "configured" in run(*args, "--check")
        assert run("gsettings", "get", media, key) == repr([existing, target])
        assert run("gsettings", "get", custom + ":" + target, "binding") == "'<Super>e'"
        assert run("gsettings", "--schemadir", schemas, "get", "org.example.Copy", "copy") == "['<Super>c']"
        command = run("gsettings", "get", custom + ":" + target, "command")
        import ast
        assert shlex.split(ast.literal_eval(command)) == ["env", f"GSETTINGS_SCHEMA_DIR={build / 'data'}", str(binary)]
        run(*args, "--remove")
        assert run("gsettings", "get", media, key) == repr([existing])
        assert run("gsettings", "get", custom + ":" + existing, "binding") == "'<Super>y'"
    return 0


if __name__ == "__main__":
    sys.exit(main())
