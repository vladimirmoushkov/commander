#!/usr/bin/env python3
"""Install or remove Commander's Win+E shortcut for the current GNOME user."""
import argparse
from pathlib import Path
import shlex
import shutil
import sys

from gi.repository import Gio, GLib

MEDIA = "org.gnome.settings-daemon.plugins.media-keys"
CUSTOM = MEDIA + ".custom-keybinding"
KEY = "custom-keybindings"
PATH = "/org/gnome/settings-daemon/plugins/media-keys/custom-keybindings/commander/"
TITLE = "Launch or focus Commander"
BINDING = "<Super>e"


def uses_shortcut(value):
    if isinstance(value, str):
        return value.casefold() in (BINDING.casefold(), "<mod4>e", "super+e")
    if isinstance(value, dict):
        return any(uses_shortcut(v) for v in value.values())
    if isinstance(value, (tuple, list)):
        return any(uses_shortcut(v) for v in value)
    return False


def check_extensions(source):
    """Shell extensions can grab a key before GNOME's media-keys service."""
    schema = source.lookup("org.gnome.shell", True)
    if not schema or not schema.has_key("enabled-extensions"):
        return
    shell = Gio.Settings.new_full(schema, None, None)
    if schema.has_key("disable-user-extensions") and shell.get_boolean("disable-user-extensions"):
        return
    disabled = shell.get_strv("disabled-extensions") if schema.has_key("disabled-extensions") else []
    roots = [GLib.get_user_data_dir(), *GLib.get_system_data_dirs()]
    for uuid in shell.get_strv("enabled-extensions"):
        if not uuid or "/" in uuid or uuid in (".", "..") or uuid in disabled:
            continue
        for root in roots:
            folder = Path(root) / "gnome-shell/extensions" / uuid
            if not (folder / "metadata.json").is_file():
                continue
            schemas = folder / "schemas"
            if not (schemas / "gschemas.compiled").is_file():
                break
            try:
                local = Gio.SettingsSchemaSource.new_from_directory(str(schemas), source, False)
            except GLib.Error:
                break
            fixed, _ = local.list_schemas(False)
            for name in fixed:
                extension = local.lookup(name, False)
                settings = Gio.Settings.new_full(extension, None, None)
                for key in extension.list_keys():
                    if extension.get_key(key).get_value_type().dup_string() != "as":
                        continue
                    if uses_shortcut(settings.get_strv(key)):
                        raise ValueError(f"Win+E is already assigned to {uuid} ({key}). "
                                         "Change that binding before registering Commander.")
            break


def check_other_bindings(source, paths):
    check_extensions(source)
    for path in paths:
        if path != PATH and uses_shortcut(Gio.Settings.new_with_path(CUSTOM, path).get_string("binding")):
            raise ValueError(f"Win+E is already assigned at {path}")
    for name in (MEDIA, "org.gnome.desktop.wm.keybindings", "org.gnome.mutter.keybindings",
                 "org.gnome.mutter.wayland.keybindings", "org.gnome.shell.keybindings"):
        schema = source.lookup(name, True)
        if schema:
            settings = Gio.Settings.new(name)
            for key in schema.list_keys():
                if uses_shortcut(settings.get_value(key).unpack()):
                    raise ValueError(f"Win+E is already assigned to {name} {key}")
    portal = "org.gnome.settings-daemon.global-shortcuts"
    if source.lookup(portal, True) and source.lookup(portal + ".application", True):
        for app in Gio.Settings.new(portal).get_strv("applications"):
            if not app or "/" in app:
                continue
            path = f"/org/gnome/settings-daemon/global-shortcuts/{app}/"
            settings = Gio.Settings.new_with_path(portal + ".application", path)
            if uses_shortcut(settings.get_value("shortcuts").unpack()):
                raise ValueError(f"Win+E is already assigned to {app}")


def launcher(build):
    if build:
        root = build.resolve()
        if not (root / "data/gschemas.compiled").is_file():
            raise ValueError("Compile the Commander schemas first")
        binary = root / "src/commander"
        args = ["env", f"GSETTINGS_SCHEMA_DIR={root / 'data'}", str(binary)]
    else:
        binary = shutil.which("commander")
        args = [binary]
    if not binary or not shutil.which(str(binary)):
        raise ValueError("Commander executable unavailable. Specify --build-dir or install Commander.")
    return shlex.join(args)


def configure(args):
    source = Gio.SettingsSchemaSource.get_default()
    if not source or not all(source.lookup(s, True) for s in (MEDIA, CUSTOM)):
        raise ValueError("GNOME Settings Daemon keyboard shortcut schemas are required")
    media = Gio.Settings.new(MEDIA)
    shortcut = Gio.Settings.new_with_path(CUSTOM, PATH)
    paths = media.get_strv(KEY)
    if shortcut.get_string("name") != TITLE and (PATH in paths or shortcut.get_string("command")):
        raise ValueError("A different shortcut occupies Commander's settings path")
    if not media.is_writable(KEY) or not all(shortcut.is_writable(k) for k in ("name", "command", "binding")):
        raise ValueError("GNOME keyboard settings are locked")
    if args.remove:
        if PATH not in paths:
            return
        if not media.set_strv(KEY, [p for p in paths if p != PATH]):
            raise ValueError("Unable to update the GNOME shortcut list")
        for key in ("name", "command", "binding"):
            shortcut.reset(key)
        Gio.Settings.sync()
        print("Removed Commander shortcut")
        return
    check_other_bindings(source, paths)
    command = launcher(args.build_dir)
    if args.check:
        print("Win+E", "configured" if PATH in paths and shortcut.get_string("binding") == BINDING
              and shortcut.get_string("command") == command else "available for", command)
        return
    # A previous grab may have failed even when the setting was saved.
    # Changing the binding explicitly asks GNOME to register it again.
    if PATH in paths and shortcut.get_string("binding") == BINDING:
        if not shortcut.set_string("binding", ""):
            raise ValueError("Cannot refresh the Commander shortcut")
        Gio.Settings.sync()
    shortcut.delay()
    for key, value in (("name", TITLE), ("command", command), ("binding", BINDING)):
        if not shortcut.set_string(key, value):
            raise ValueError(f"Cannot set {key}")
    shortcut.apply()
    if PATH not in paths and not media.set_strv(KEY, paths + [PATH]):
        raise ValueError("Unable to register the GNOME shortcut")
    Gio.Settings.sync()
    print("Win+E launches or focuses Commander using", command)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, help="Launch from this Meson build instead of PATH")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--remove", action="store_true")
    mode.add_argument("--check", action="store_true", help="Check for conflicting bindings without changing anything")
    try:
        configure(parser.parse_args())
    except ValueError as exc:
        sys.exit(str(exc))
