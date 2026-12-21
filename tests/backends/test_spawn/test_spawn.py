#!/usr/bin/env python3
#
# Copyright (C) 2026 Matthias Klumpp <matthias@tenstral.net>
#
# SPDX-License-Identifier: LGPL-2.1-or-later
#
# Spawned test backend for the daemon test suite. It emits every event the
# protocol knows, and misbehaves on request: install-packages waits for a
# cancel, remove-packages ignores cancel and SIGTERM, a forced refresh-cache
# exits mid-job, and resolve raises.

import os
import signal
import time

import packagekit_backend as pkb

PACKAGES = {
    'foo': ('foo;1.0;x86_64;main;', pkb.INFO_INSTALLED, 'A foo'),
    'bar': ('bar;2.1;x86_64;main;', pkb.INFO_AVAILABLE, 'A bar'),
    'baz': ('baz;0.3;noarch;extra;', pkb.INFO_AVAILABLE, 'A baz'),
}


class TestSpawnBackend(pkb.Backend):
    name = 'test_spawn'
    description = 'Test spawn backend'
    author = 'PackageKit developers'
    filters = (pkb.FILTER_INSTALLED, pkb.FILTER_DEVELOPMENT)
    groups = (pkb.GROUP_SYSTEM, pkb.GROUP_OTHER)
    mime_types = ('application/x-test',)
    transaction_flags = ('simulate', 'allow-untrusted')
    batch_size = 2

    def search_name(self, filters, values):
        self.status(pkb.STATUS_QUERY)
        self.percentage(None)
        self.log(
            'info', 'searching %r with filters %r for uid %d' % (values, filters, self.ctx.uid)
        )
        for name, (package_id, info, summary) in PACKAGES.items():
            if any(value in name for value in values):
                self.package(package_id, info, summary)
        self.percentage(100)

    def get_details(self, package_ids):
        for package_id in package_ids:
            self.details(
                package_id,
                summary='A package',
                license='MIT',
                group=pkb.GROUP_SYSTEM,
                description='Long\ndescription',
                url='https://example.org',
                size=1234,
            )

    def get_update_detail(self, package_ids):
        for package_id in package_ids:
            self.update_detail(
                package_id,
                updates=['foo;0.9;x86_64;installed;'],
                issues=[
                    pkb.Issue(
                        pkb.ISSUE_KIND_CVE,
                        'https://www.cve.org/CVERecord?id=CVE-2026-0001',
                        'CVE-2026-0001',
                    )
                ],
                restart=pkb.RESTART_SESSION,
                update_text='Fixes things.',
                state=pkb.UPDATE_STATE_STABLE,
                time_issued='2026-01-01T00:00:00Z',
            )

    def get_files(self, package_ids):
        for package_id in package_ids:
            self.files(
                package_id,
                {
                    '/usr/bin/foo': pkb.FILE_KIND_REGULAR,
                    '/usr/share/doc/foo': pkb.FILE_KIND_DIRECTORY,
                },
            )

    def get_repo_list(self, filters):
        self.repo_detail('main', 'Main repository', True)
        self.repo_detail('extra', 'Extra repository', False)

    def get_system_upgrades(self):
        self.system_upgrade(
            'test-2',
            pkb.RELEASE_KIND_STABLE,
            version='2',
            os_id='org.example.test',
            name='Test OS 2',
            download_size=1234,
            url='https://example.org/2',
        )

    def install_packages(self, flags, package_ids):
        self.allow_cancel(True)
        self.status(pkb.STATUS_DOWNLOAD)
        for package_id in package_ids:
            self.package_status(package_id, pkb.INFO_DOWNLOADING)
            self.item_progress(package_id, pkb.STATUS_DOWNLOAD, 50)
            self.speed(1024)
            self.download_size_remaining(4096)
        if pkb.TRANSACTION_FLAG_SIMULATE in flags:
            self.require_restart(pkb.RESTART_SESSION, package_ids[0])
            return
        # a real install only ends through an in-band cancel
        self.status(pkb.STATUS_INSTALL)
        while True:
            self.check_cancelled()
            time.sleep(0.05)

    def remove_packages(self, flags, package_ids):
        # ignores cancel and SIGTERM: only SIGKILL ends this job
        signal.signal(signal.SIGTERM, signal.SIG_IGN)
        time.sleep(60)

    def refresh_cache(self, force):
        if force:
            os._exit(3)  # pretend to crash mid-job

    def repo_enable(self, repo_id, enabled):
        self.eula_required('eula-1', 'foo;1.0;x86_64;main;', 'Vendor', 'Agree to everything.')

    def repo_set_data(self, repo_id, parameter, value):
        self.signing_key_required(
            'foo;1.0;x86_64;main;',
            repo_id,
            'https://example.org/key',
            'Key <key@example.org>',
            'ABCDEF',
            'fingerprint',
            '2026-01-01T00:00:00Z',
        )

    def repo_install(self, flags, repo_id, repo, options):
        # report the repository only if all arguments arrived as the test sent them
        key = repo['keys'][0]
        if (
            'simulate' in flags
            or len(repo['keys']) != 1
            or key['kind'] != 'openpgp'
            or not key['data'].startswith('-----BEGIN PGP PUBLIC KEY BLOCK-----\n\n')
            or repo['url'] != 'https://packages.example.org/spawn'
            or repo['vendor'] != 'Example Corp'
            or options
            != {'suites': ['stable', 'testing'], 'signed': True, 'priority': 7, 'channel': 'beta'}
        ):
            raise pkb.PkError(pkb.ERROR_REPO_FILE_INVALID, 'unexpected arguments')
        self.repo_detail(repo_id, repo['name'], True)

    def trust_signing_key(self, key_id, repo_id):
        raise pkb.PkError(pkb.ERROR_GPG_FAILURE, 'bad key %s' % key_id)

    def resolve(self, filters, values):
        raise ValueError('resolve always fails here')


if __name__ == '__main__':
    TestSpawnBackend().main()
