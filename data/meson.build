
subdir('config')
subdir('policy')

dbus_config_data = configuration_data()
dbus_config_data.set('PACKAGEKIT_USER', get_option('daemon-user'))
dbus_config_data.set('libexecdir', join_paths(get_option('prefix'), get_option('libexecdir')))

dbus_sys_dir = get_option('dbus-sys')
if dbus_sys_dir == ''
    dbus_sys_dir = join_paths(get_option('datadir'), 'dbus-1', 'system.d')
endif

configure_file(
    input: 'org.freedesktop.packagekit1.conf.in',
    output: 'org.freedesktop.packagekit1.conf',
    configuration: dbus_config_data,
    install: true,
    install_dir: dbus_sys_dir,
)

dbus_services_dir = get_option('dbus-services')
if dbus_services_dir == ''
    dbus_services_dir = join_paths(get_option('datadir'), 'dbus-1', 'system-services')
endif

configure_file(
    input: 'org.freedesktop.packagekit1.service.in',
    output: 'org.freedesktop.packagekit1.service',
    configuration: dbus_config_data,
    install: true,
    install_dir: dbus_services_dir,
)


if get_option('systemd')
    configure_file(
        input: 'packagekit.service.in',
        output: 'packagekit.service',
        configuration: dbus_config_data,
        install: true,
        install_dir: systemd_system_unit_dir,
    )

    if get_option('offline-updates')
        # the first one applies updates that are registered with systemd, the
        # second one is for a systemd that can not do that yet
        foreach unit : [
            'packagekit-offline-update.service',
            'packagekit-offline-update-legacy.service',
        ]
            configure_file(
                input: unit + '.in',
                output: unit,
                configuration: dbus_config_data,
                install: true,
                install_dir: systemd_system_unit_dir,
            )
            install_symlink(
                unit,
                pointing_to: '..' / unit,
                install_dir: systemd_system_unit_dir / 'system-update.target.wants'
            )
        endforeach
    endif
endif

# the MIME type of repository files
install_data(
    'org.freedesktop.packagekit.repo.xml',
    install_dir: join_paths(get_option('datadir'), 'mime', 'packages'),
)

# Validate & install MetaInfo file
metainfo_file = files('org.freedesktop.packagekit.metainfo.xml')
install_data(
    metainfo_file,
    install_dir:join_paths(get_option('datadir'), 'metainfo'),
)
ascli_exe = find_program('appstreamcli', required: false)
if ascli_exe.found()
    test('validate metainfo file',
        ascli_exe,
        suite: 'validate',
        args: ['validate',
            '--no-net',
            '--pedantic',
            metainfo_file]
    )
endif
