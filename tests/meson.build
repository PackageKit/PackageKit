# Testsuite for PackageKit

# A fake root directory the daemon and the tests treat as "/" when run from
# the build tree: backend modules are linked into the installed module
# location below it, and all state the daemon writes ends up below it, so a
# test run never touches the host system.
pk_test_root_dir = join_paths(meson.current_build_dir(), '_test-root')

# spawned backends and the Python library are linked into the root at their
# installed locations
pk_test_root_links = [
    '--link', join_paths(pk_backends_dir, 'test_spawn') + '='
    + join_paths(meson.current_source_dir(), 'backends', 'test_spawn'),
]
pk_test_root_deps = []
if get_option('python-backend')
    pk_test_root_links += [
        '--link', pk_python_dir + '=' + join_paths(build_root, 'src', 'python'),
    ]
    pk_test_root_deps += pk_backend_py
endif
pk_test_root = custom_target(
    'test-root',
    input: pk_backend_modules,
    output: 'test-root.stamp',
    command: [
        find_program('runner/setup-test-root.py'),
        '--root', pk_test_root_dir,
        '--backend-dir', pk_backends_dir,
        '--stamp', '@OUTPUT@',
        pk_test_root_links,
        '@INPUT@',
    ],
    depends: pk_test_root_deps,
    build_by_default: true,
)

# Configuration for running the daemon and the tests from the build tree
pk_test_conf_data = configuration_data()
pk_test_conf_data.set('ROOT_DIR', pk_test_root_dir)
pk_test_conf = configure_file(
    input: 'data/PackageKit.conf.in',
    output: 'PackageKit.conf',
    configuration: pk_test_conf_data,
)
pk_test_conf_file = join_paths(meson.current_build_dir(), 'PackageKit.conf')

pk_test_lib_exe = executable(
    'pk-test-library',
    'pk-test-library.c',
    pk_enum_type,
    libpackagekit_priv_src,
    libpackagekit_src,
    include_directories: libpackagekit_includes,
    dependencies: [
        glib_dep,
        gobject_dep,
        gio_dep,
        gio_unix_dep,
        config_dep,
    ],
    c_args: [
        '-DPK_COMPILATION=1',
        '-DG_LOG_DOMAIN="PackageKit"',
        '-DTESTDATADIR="@0@"'.format(test_data_dir),
    ],
    build_by_default: true,
    install: false,
)

test(
    'pk-test-library',
    pk_test_lib_exe,
    suite: 'main',
    timeout: 360,
)

# the reader for repository files, which needs nothing but GLib and GObject
pk_test_repo_file_exe = executable(
    'pk-test-repo-file',
    'pk-test-repo-file.c',
    libpackagekit_repo_file_src,
    include_directories: libpackagekit_includes,
    dependencies: [
        glib_dep,
        gobject_dep,
        config_dep,
    ],
    c_args: [
        '-DPK_COMPILATION=1',
        '-DG_LOG_DOMAIN="PackageKit"',
        '-DTESTDATADIR="@0@"'.format(test_data_dir),
    ],
    build_by_default: true,
    install: false,
)

test(
    'pk-test-repo-file',
    pk_test_repo_file_exe,
    suite: 'main',
    timeout: 120,
)

test(
    'pk-test-repo-file-toml',
    find_program('pk-test-repo-file-toml.py'),
    args: [pk_test_repo_file_exe, join_paths(test_data_dir, 'pkgrepo')],
    suite: 'main',
    timeout: 300,
)

pk_test_daemon_priv_exe = executable(
    'pk-test-daemon-internal',
    'pk-test-daemon-internal.c',
    pk_daemon_shared_src,
    pk_resources,
    dependencies: [
        libpackagekit_dep,
        jansson_dep,
        libsystemd,
        elogind,
        polkit_dep,
        gmodule_dep,
        sqlite3_dep,
    ],
    include_directories: [packagekit_src_include],
    c_args: [
        '-DPK_BUILD_DAEMON=1',
        '-DPK_DB_DIR="@0@"'.format(pk_db_dir),
        '-DLIBEXECDIR="@0@"'.format(join_paths(get_option('prefix'), get_option('libexecdir'))),
        '-DTESTDATADIR="@0@"'.format(test_data_dir),
        '-DGETTEXT_PACKAGE="@0@"'.format(meson.project_name()),
        '-DSOURCEROOTDIR="@0@"'.format(source_root),
        '-DPK_TEST_CONF_FILE="@0@"'.format(pk_test_conf_file),
    ]
)

pk_test_e2e_exe = executable(
    'pk-test-e2e',
    'pk-test-e2e.c',
    dependencies: [
        libpackagekit_dep,
        glib_dep,
        gobject_dep,
        gio_dep,
        gio_unix_dep,
        config_dep,
    ],
    c_args: [
        '-DPK_COMPILATION=1',
        '-DG_LOG_DOMAIN="PackageKit"',
        '-DTESTDATADIR="@0@"'.format(test_data_dir),
        '-DPK_TEST_CONF_FILE="@0@"'.format(pk_test_conf_file),
    ],
    build_by_default: true,
    install: false,
)

if get_option('python-backend')
    test('pk-test-python-backend',
        find_program('pk-test-python-backend.py'),
        depends: pk_backend_py,
        env: [
            'PYTHONPATH=@0@'.format(join_paths(build_root, 'src', 'python')),
        ],
        suite: 'main',
        timeout: 120,
    )
endif

# Integration test that drives a live packagekitd (dummy backend) over D-Bus. It
# needs the D-Bus/polkit policy installed to system paths, so we allow it to auto-SKIP
# in case those are not installed.
if get_option('daemon-tests')
    run_with_dbus = find_program('runner/run-ensure-dbus.py')
    run_daemon_test = find_program('runner/run-daemon-test.py')

    # our backend stubs for testing purposes are needed
    subdir('backends')

    test('pk-test-daemon-internal',
        run_with_dbus,
        args: [pk_test_daemon_priv_exe],
        depends: [
            pk_test_daemon_priv_exe,
            pk_test_root,
        ],
        suite: 'daemon',
        is_parallel: false,
        timeout: 360,
    )

    test('pk-test-e2e',
        run_daemon_test,
        args: [
            '--daemon', packagekitd_exe,
            '--test', pk_test_e2e_exe,
            '--config', pk_test_conf_file,
        ],
        depends: [
            packagekitd_exe,
            pk_test_e2e_exe,
            pk_test_root,
        ],
        suite: 'e2e',
        is_parallel: false,
        timeout: 480,
    )
endif
