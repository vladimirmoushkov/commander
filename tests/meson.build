xvfb_run = find_program('xvfb-run', required: false)
dbus_run_session = find_program('dbus-run-session', required: false)

if xvfb_run.found() and dbus_run_session.found()
  test('headless-regression', find_program('run-tests.sh'),
    args: [commander],
    depends: [compiled_schema],
    timeout: 540,
  )

  foreach suite : ['conflicts', 'queue', 'history', 'tabs', 'bookmarks', 'search', 'productivity', 'previews', 'comparison', 'sync', 'archives', 'shortcuts', 'file-actions', 'places', 'advanced-tabs', 'layout', 'smart-conflicts', 'search-plus', 'profiles']
    test(suite, find_program('test-' + suite + '.sh'),
      args: [commander], depends: [compiled_schema], timeout: 120)
  endforeach

  # Ask Xvfb to allocate the display atomically when running tests in parallel.
  xvfb_help = run_command(xvfb_run, '--help', check: true)
  xvfb_args = xvfb_help.stdout().contains('--auto-display') ? ['-d', '-w', '0'] : ['-a']
  foreach suite : ['state', 'appearance', 'custom-commands', 'panel-state', 'workspaces', 'transfer-center', 'transfer-safety', 'conflict-preview', 'transfer-queue', 'result-tabs', 'rich-previews', 'search-engine', 'discovery', 'thumbnails', 'git-tags', 'connections', 'disk-tools', 'preferences-file']
    unit_test = executable('test-' + suite,
      'test-' + suite + '.c', link_with: commander_core,
      include_directories: include_directories('../src'),
      dependencies: commander_deps,
    )
    test(suite == 'state' ? 'state-regression' : suite, xvfb_run,
      depends: [compiled_schema],
      args: xvfb_args + [dbus_run_session.full_path(), '--', unit_test],
      env: {
        'GDK_BACKEND': 'x11',
        'GSK_RENDERER': 'cairo',
        'GTK_A11Y': 'none',
        'GSETTINGS_BACKEND': 'memory',
        'GSETTINGS_SCHEMA_DIR': meson.project_build_root() / 'data',
        'COMMANDER_TEST_CONFIRM': suite == 'custom-commands' ? 'yes' : 'no',
        'COMMANDER_TEST_LOG': '1',
      },
    )
  endforeach
endif

python = find_program('python3', required: false)
mutter = find_program('mutter', required: false)
gio = find_program('gio', required: false)
if python.found() and dbus_run_session.found()
  if mutter.found()
    test('wayland-smoke', python,
      args: [files('test-smoke.py'), 'wayland', commander,
             dbus_run_session.full_path(), mutter.full_path()],
      depends: [compiled_schema],
      timeout: 80,
    )
  endif
  if xvfb_run.found() and gio.found()
    test('webdav-smoke', python,
      args: [files('test-smoke.py'), 'webdav', commander,
             dbus_run_session.full_path(), gio.full_path(), xvfb_run.full_path()],
      depends: [compiled_schema],
      timeout: 80,
    )
  endif
endif
if python.found()
  test('gnome-shortcut', python, args: [files('test-gnome-shortcut.py')])
endif
