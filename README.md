# Commander

Commander is a dual-pane file manager for GNOME. Select files in one pane, open a destination in the other, then press **F5** to copy or **F6** to move. The arrows on the command bar show which way the files will go.

## Everyday shortcuts

| Key | Action |
| --- | --- |
| Tab | Switch source and destination panes |
| Ctrl+T / Ctrl+W / Ctrl+Shift+T | Open, close or reopen a tab. Ctrl+W closes a visible preview first. |
| Ctrl+L / Ctrl+O | Enter a path or filter the current listing |
| Ctrl+F | Find files recursively, or find text in a focused editor or terminal |
| Ctrl+P | Search the command palette |
| F2 / Ctrl+M | Rename one file or preview a batch rename |
| F3 / F4 | Preview or edit the selected file |
| Shift+F3 | Compare two files or images |
| F7 / F8 | Create a folder or move selected items to Trash |
| Ctrl+Z | Undo a supported file operation |
| Ctrl+E | Compare folders, review a sync plan or load a profile |
| F9 | Open settings and customize panel shortcuts |
| F1 / Shift+/ | Open docked help or the keyboard guide |

- **Edit a folder path** by clicking its name or pressing Ctrl+L. Press Enter or click the arrow to open it. Escape or × cancels the edit. Tab switches panes and discards the draft.
- **Find files** can open matches in a working tab. Select results from several folders and copy them together. Result tabs last for the session. Refresh checks the listed paths again.
- **Commands** includes the transfer center, remote connections, disk usage, duplicate detection, SHA-256 and SHA-512 checksums, tags and custom commands. Filter local tags with `tag:blue` or `tag:` in Ctrl+O. Tags stay with their paths.
- **View** offers compact and thumbnail layouts, Git status and automatic preview. Git indicators and automatic preview start disabled.
- **Transfer safety** includes conflict previews, optional copy verification and backups before replacement. Replacements and folder merges cannot be undone. Review the sync plan before applying it.

## Build and install

Use a GNU11 C compiler, Meson 1.0 or newer, Ninja, pkg-config, GLib schema tools and development files for GTK 4.22+, libadwaita 1.5+, VTE for GTK 4 0.60+, GtkSourceView 5.4+, JSON-GLib 1.10+, libgit2 1.5+, PCRE2, libarchive, libexif, Poppler GLib and MD4C.

From the source directory, build and run without installing.

```sh
meson setup build --buildtype=release --prefix="$HOME/.local"
meson compile -C build
GSETTINGS_SCHEMA_DIR="$PWD/build/data" ./build/src/commander
```

For a per-user installation, run `meson install -C build`. Include `$HOME/.local/bin` in your desktop session’s PATH. Check the installed version with `commander --version`.

GNOME users with Python 3, PyGObject and the GNOME Settings Daemon schemas can run `tools/gnome-shortcut.py` to make **Win+E** launch or focus the installed app. Use `--check` to check availability, `--build-dir build` for the checkout, or `--remove` to unregister the binding.

If you used the Win+C launcher in 1.1.0, rerun the helper to move the existing Commander shortcut to Win+E. The helper leaves other apps’ Copy and Paste shortcuts unchanged.

If Win+E is saved but does nothing, check for a conflicting GNOME Shell extension shortcut. The helper checks standard keyboard settings and shortcuts stored in enabled extensions’ local schemas. Clear or change the conflicting shortcut in its own settings, then rerun the helper to register Win+E again.

Install the relevant GVfs backends for SFTP, SMB and WebDAV. Authentication uses the desktop mount dialog. Media playback depends on GTK’s GStreamer backend and codecs. FFmpeg enables local video thumbnails.

## Settings and profiles

Use **Settings → General → Portable settings** to export or import appearance, layout and file preferences. This export excludes personal paths, history, shortcuts and executable command templates.

To keep a separate full configuration, run `commander --config-file /path/to/commander.ini`. Choose a new file in a writable directory or a trusted profile. Full profiles can contain private paths, session data and custom commands. Launching the same profile again focuses its existing window.

## Tests

Run `meson test -C build --print-errorlogs`. The [CI workflow](.github/workflows/pull-request.yml) lists dependencies for X11, Wayland, WebDAV and shortcut tests. See [AGENTS.md](AGENTS.md) for individual suites and development notes.

## License

GNU General Public License, version 3 or later. See [LICENSE](LICENSE).
