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
        env = os.environ | {"HOME": root, "XDG_CONFIG_HOME": root, "GSETTINGS_BACKEND": "keyfile"}

        def run(*cmd, success=True):
            result = subprocess.run(cmd, text=True, capture_output=True, env=env)
            if (result.returncode == 0) != success:
                raise RuntimeError(result.stdout + result.stderr)
            return (result.stdout if success else result.stderr).strip()

        args = [sys.executable, tool, "--build-dir", build]
        run("gsettings", "set", media, key, repr([existing]))
        run("gsettings", "set", custom + ":" + existing, "binding", "<Super>C")
        assert "already assigned" in run(*args, success=False)
        assert run("gsettings", "get", media, key) == repr([existing])
        run("gsettings", "set", custom + ":" + existing, "binding", "<Super>y")
        run(*args, "--check")
        assert run("gsettings", "get", media, key) == repr([existing])
        run(*args)
        run(*args)
        assert "configured" in run(*args, "--check")
        assert run("gsettings", "get", media, key) == repr([existing, target])
        assert run("gsettings", "get", custom + ":" + target, "binding") == "'<Super>c'"
        command = run("gsettings", "get", custom + ":" + target, "command")
        import ast
        assert shlex.split(ast.literal_eval(command)) == ["env", f"GSETTINGS_SCHEMA_DIR={build / 'data'}", str(binary)]
        run(*args, "--remove")
        assert run("gsettings", "get", media, key) == repr([existing])
        assert run("gsettings", "get", custom + ":" + existing, "binding") == "'<Super>y'"
    return 0


if __name__ == "__main__":
    sys.exit(main())
