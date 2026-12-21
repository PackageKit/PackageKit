#!/usr/bin/python
# -*- coding: utf-8 -*-
#
# Licensed under the GNU General Public License Version 2
#
# This program is free software: you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation, either version 2 of the license, or
# (at your option) any later version.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# GNU General Public License for more details.
#
# You should have received a copy of the GNU General Public License
# along with this program.  If not, see <http://www.gnu.org/licenses/>.
#
# Copyright (C) 2007 S.Çağlar Onur <caglar@pardus.org.tr>
# Copyright (C) 2013 Ikey Doherty <ikey@solusos.com>
# Copyright (C) 2024 Solus Developers <releng@getsol.us>

# Notes to PiSi based distribution maintainers
# /usr/share/packagekit/eopkg.d/groups.list (or a replacement for it in
# /etc/packagekit/eopkg.d) must contain a mapping of PiSi component to
# PackageKit groups for correct operation, i.e.
#   system.utils       = system
#   desktop.gnome      = desktop-gnome
# If you have a BTS you must also provide Bug-Regex and Bug-URI fields, i.e:
#   Bug-Regex = Bug-SolusOS: T(\d+)
#   Bug-URI = http://inf.solusos.com/T%s
# We use simple python string formatting to replace the %s with the first
# matched group in the regular expression. So in the example above, we expect
# to see "Bug-SolusOS: T9" for example, on its own line in a package update
# comment.

import os.path
import re
import traceback
from collections import Counter
from operator import attrgetter

import pisi
import pisi.api
import pisi.config
import pisi.context
import pisi.db
import pisi.fetcher
import pisi.ui
import pisi.util
import packagekit_backend as pkb
from pisi.package import PackageResource


# Override PiSi UI so we can get callbacks for progress and events
class SimplePisiHandler(pisi.ui.UI):
    def __init__(self, base):
        pisi.ui.UI.__init__(self, False, False)
        self.errors = 0
        self.warnings = 0

        # PackageKitPisiBackend
        self.base = base

        # Progress bar helpers for sequential operations
        self.packagestogo = 0
        self.currentpackage = 0
        self.cur_pkg = None
        self.cur_status = None
        self.is_downloading = False

    def _update_global_progress(self, item_percent):
        if self.packagestogo <= 0:
            self.base._set_percent(item_percent)
            return

        # Weight global progress: 90% for packages (allowing for usysconf), 100% if just downloading
        weight = 100.0 if self.is_downloading else 90.0
        slice_size = weight / self.packagestogo

        # currentpackage is 1-indexed (1..N)
        base_percent = (self.currentpackage - 1) * slice_size
        progress = base_percent + (item_percent / 100.0) * slice_size
        self.base._set_percent(progress)

    def display_progress(self, **kw):
        operation = kw.get("operation")
        percent = int(kw.get("percent", 0))

        if operation == "fetching_overall":
            self.base._set_percent(percent)

        elif operation == "fetching":
            filename = kw.get("filename")
            if filename and not filename.startswith("eopkg-index.xml"):
                pkg_name = pisi.util.parse_package_name(filename)[0]

                if pisi.db.packagedb.PackageDB().has_package(pkg_name):
                    pkg = pisi.db.packagedb.PackageDB().get_package(pkg_name)
                    self.base.item_progress(self.base._pkg_to_id(pkg), pkb.STATUS_DOWNLOAD, percent)

        elif operation == "extracting":
            if self.cur_pkg and self.cur_status:
                self.base.item_progress(
                    self.base._pkg_to_id(self.cur_pkg), self.cur_status, percent
                )
            self._update_global_progress(percent)

        elif operation == "indexing":
            self.base._set_percent(percent)

        else:
            # Fallback for other operations
            if self.packagestogo > 0:
                self._update_global_progress(percent)
            else:
                self.base._set_percent(percent)

    def notify(self, event, **keywords):
        if event == pisi.ui.packagestogo:
            self.packagestogo = len(keywords["order"])
            self.currentpackage = 0

        elif event == pisi.ui.downloading:
            if not self.is_downloading:
                self.is_downloading = True

            pkg_resource: PackageResource = keywords["packageresource"]

            if pisi.db.packagedb.PackageDB().has_package(pkg_resource.name):
                pkg = pisi.db.packagedb.PackageDB().get_package(pkg_resource.name)
                self.base.status(pkb.STATUS_DOWNLOAD)
                self.base._set_status(pkg, pkb.INFO_DOWNLOADING)

        elif event in (pisi.ui.installing, pisi.ui.upgrading):
            if self.is_downloading:
                self.is_downloading = False
                self.currentpackage = 0

            self.currentpackage += 1
            self.cur_pkg = keywords["package"]
            self.cur_status = (
                pkb.STATUS_INSTALL if event == pisi.ui.installing else pkb.STATUS_UPDATE
            )
            info = pkb.INFO_INSTALLING if event == pisi.ui.installing else pkb.INFO_UPDATING

            self.base.status(self.cur_status)
            self.base._set_status(self.cur_pkg, info)
            self.base.item_progress(self.base._pkg_to_id(self.cur_pkg), self.cur_status, 0)

        elif event == pisi.ui.removing:
            self.is_downloading = False
            if self.currentpackage >= self.packagestogo:
                self.currentpackage = 0
            self.currentpackage += 1
            self.cur_pkg = keywords["package"]
            self.cur_status = pkb.STATUS_REMOVE
            self.base.status(self.cur_status)
            self.base._set_status(self.cur_pkg, pkb.INFO_REMOVING)
            self.base.item_progress(self.base._pkg_to_id(self.cur_pkg), self.cur_status, 0)

        elif event == pisi.ui.extracting:
            self.cur_pkg = keywords.get("package", self.cur_pkg)
            # Item progress and global percentage are now handled live in display_progress

        elif event in (pisi.ui.installed, pisi.ui.upgraded, pisi.ui.removed):
            status = pkb.STATUS_INSTALL
            if event == pisi.ui.upgraded:
                status = pkb.STATUS_UPDATE
            if event == pisi.ui.removed:
                status = pkb.STATUS_REMOVE

            if self.cur_pkg:
                self.base.item_progress(self.base._pkg_to_id(self.cur_pkg), status, 100)

        elif event == pisi.ui.systemconf:
            self.base._set_percent(90)


class PackageKitEopkgBackend(pkb.Backend):
    # a copy in /etc replaces the vendor file as a whole
    SETTINGS_FILES = (
        "/etc/packagekit/eopkg.d/groups.list",
        "/usr/share/packagekit/eopkg.d/groups.list",
    )

    name = "eopkg"
    description = "Eopkg - Solus Package Manager"
    author = "Solus Developers <releng@getsol.us>"
    filters = (pkb.FILTER_APPLICATION, pkb.FILTER_INSTALLED)
    transaction_flags = pkb.Backend.transaction_flags + (
        pkb.TRANSACTION_FLAG_ONLY_DOWNLOAD,
        pkb.TRANSACTION_FLAG_SCHEDULE_OFFLINE,
    )
    groups = (
        pkb.GROUP_UTILITIES,
        pkb.GROUP_EDUCATION,
        pkb.GROUP_GAMES,
        pkb.GROUP_INTERNET,
        pkb.GROUP_OTHER,
        pkb.GROUP_PROGRAMMING,
        pkb.GROUP_MULTIMEDIA,
        pkb.GROUP_SYSTEM,
        pkb.GROUP_DESKTOP_GNOME,
        pkb.GROUP_DESKTOP_KDE,
        pkb.GROUP_DESKTOP_OTHER,
        pkb.GROUP_PUBLISHING,
        pkb.GROUP_SERVERS,
        pkb.GROUP_FONTS,
        pkb.GROUP_ADMIN,
        pkb.GROUP_EDITORS,
        pkb.GROUP_SECURITY,
        pkb.GROUP_LANG_HASKELL,
        pkb.GROUP_LANG_JAVA,
        pkb.GROUP_LANG_PERL,
        pkb.GROUP_LANG_PYTHON,
        pkb.GROUP_LANG_RUBY,
        pkb.GROUP_LOCALIZATION,
        pkb.GROUP_VIRTUALIZATION,
        pkb.GROUP_UNKNOWN,
    )
    mime_types = ("application/zip",)

    def __init__(self):
        self.bug_regex = None
        self.bug_uri = None
        self._load_settings()
        pkb.Backend.__init__(self)

        self.get_db()

        # Do not ask any question to users
        self.options = pisi.config.Options()
        self.options.yes_all = True

        self.saved_ui = pisi.context.ui

    def get_db(self):
        self.componentdb = pisi.db.componentdb.ComponentDB()
        # self.filesdb = pisi.db.filesdb.FilesDB()
        self.installdb = pisi.db.installdb.InstallDB()
        self.packagedb = pisi.db.packagedb.PackageDB()
        self.historydb = pisi.db.historydb.HistoryDB()
        self.repodb = pisi.db.repodb.RepoDB()

    def _load_settings(self):
        """Load the PK Group-> PiSi component mapping"""
        settings_file = next(
            (path for path in self.SETTINGS_FILES if os.path.exists(path)), None
        )
        if settings_file is not None:
            with open(settings_file, "r") as mapping:
                self.groups = {}
                for line in mapping.readlines():
                    line = line.replace("\r", "").replace("\n", "").strip()
                    if line.strip() == "" or "#" in line:
                        continue

                    splits = line.split("=")
                    key = splits[0].strip()
                    value = splits[1].strip()

                    # Check if this contains our bug keys
                    if key == "Bug-Regex":
                        self.bug_regex = re.compile(value)
                        continue
                    if key == "Bug-URI":
                        self.bug_uri = value
                        continue
                    self.groups[key] = value
        else:
            self.groups = {}

    def _set_percent(self, percent):
        if percent <= 100:
            self.percentage(int(percent))

    def privileged(func):
        """
        Decorator for synchronizing privileged functions
        """

        def wrapper(self, *__args, **__kw):
            ui = SimplePisiHandler(self)
            pisi.api.set_userinterface(ui)
            try:
                func(self, *__args, **__kw)
                self.percentage(100)
            finally:
                self.get_db()
                pisi.api.set_userinterface(self.saved_ui)

        return wrapper

    def _pkg_to_id(self, pkg):
        """PiSi pkg to pk id"""
        # FIXME: when getting repo, we can't use self.packagedb/installdb here
        # as they get invalidated by the pisi.api call.
        if pisi.db.packagedb.PackageDB().has_package(pkg.name):
            repo = pisi.db.packagedb.PackageDB().which_repo(pkg.name)
        elif pisi.db.installdb.InstallDB().has_package(pkg.name):
            repo = ""
        else:
            repo = "local"
        version = self.__get_package_version(pkg)
        pkg_id = pkb.get_package_id(pkg.name, version, pkg.architecture, repo)
        return pkg_id

    def _get_package_obj_from_id(self, package_id):
        """Centralized helper to get package object and origin from id"""
        name, version, arch, origin, data = pkb.split_package_id(package_id)
        pkg = None

        # installed packages share their id with the package of the repository
        # they are available from, so take the installed package if the version matches
        if self.installdb.has_package(name):
            installed = self.installdb.get_package(name)
            if origin == "local" or self.__get_package_version(installed) == version:
                pkg = installed

        if pkg is None and self.packagedb.has_package(name):
            pkg, repo = self.packagedb.get_package_repo(name, None)
            origin = repo

        if pkg is None and self.installdb.has_package(name):
            pkg = self.installdb.get_package(name)
            origin = "local"

        if pkg is None:
            raise pkb.PkError(pkb.ERROR_PACKAGE_NOT_FOUND, "Package %s was not found" % name)

        return pkg, origin

    def _set_status(self, pkg, info):
        self.package_status(self._pkg_to_id(pkg), info)

    def __get_package_version(self, package):
        """Returns version string of given package"""
        # Internal FIXME: PiSi may provide this
        if package.build is not None:
            version = "%s-%s-%s" % (package.version, package.release, package.build)
        else:
            version = "%s-%s" % (package.version, package.release)
        return version

    def __get_package(self, package, filters=None):
        """Returns package object suitable for other methods"""

        installed = (
            self.installdb.get_package(package) if self.installdb.has_package(package) else None
        )
        available, repo = (
            self.packagedb.get_package_repo(package)
            if self.packagedb.has_package(package)
            else (None, None)
        )

        # Not found
        if installed is None and available is None:
            raise pkb.PkError(pkb.ERROR_PACKAGE_NOT_FOUND, "Package %s not found" % package)

        # We will collect candidate packages here: (pkg, status, origin)
        candidates = []

        # Check if we have any status filters
        status_filters = [pkb.FILTER_INSTALLED, pkb.FILTER_NOT_INSTALLED, pkb.FILTER_NEWEST]
        has_status_filter = filters and any(f in status_filters for f in filters)

        if has_status_filter:
            if pkb.FILTER_INSTALLED in filters:
                if installed:
                    candidates.append((installed, pkb.INFO_INSTALLED, repo or ""))
            elif pkb.FILTER_NOT_INSTALLED in filters:
                if available:
                    candidates.append((available, pkb.INFO_AVAILABLE, repo))
            elif pkb.FILTER_NEWEST in filters:
                if installed and available:
                    # Compare versions/releases
                    v_inst = self.installdb.get_version_and_distro_release(package)
                    v_avail = self.packagedb.get_version_and_distro_release(package, repo)

                    # (version, release, build, distro, distro_release)
                    # If version is different, we should probably compare versions.
                    # But if they are the same, release comparison is sufficient.
                    # In Solus/eopkg, release is the primary versioning for updates.
                    if v_inst[0] == v_avail[0]:
                        if int(v_avail[1]) > int(v_inst[1]):
                            candidates.append((available, pkb.INFO_AVAILABLE, repo))
                        elif int(v_avail[1]) == int(v_inst[1]):
                            # Same version, show both
                            candidates.append((installed, pkb.INFO_INSTALLED, repo or ""))
                            candidates.append((available, pkb.INFO_AVAILABLE, repo))
                        else:
                            # Installed is newer
                            candidates.append((installed, pkb.INFO_INSTALLED, repo or ""))
                    else:
                        # Versions differ, we'd need a version comparison tool here.
                        # For now, if versions differ, we'll just show both or available
                        # if it looks newer (e.g. higher release).
                        # Most often, version is the same.
                        if int(v_avail[1]) > int(v_inst[1]):
                            candidates.append((available, pkb.INFO_AVAILABLE, repo))
                        else:
                            candidates.append((installed, pkb.INFO_INSTALLED, repo or ""))
                elif available:
                    candidates.append((available, pkb.INFO_AVAILABLE, repo))
                elif installed:
                    candidates.append((installed, pkb.INFO_INSTALLED, ""))
        else:
            # No status filters, show both if they exist
            if installed:
                candidates.append((installed, pkb.INFO_INSTALLED, repo or ""))
            if available:
                candidates.append((available, pkb.INFO_AVAILABLE, repo))

        for pkg, status, origin in candidates:
            if filters is not None:
                if pkb.FILTER_APPLICATION in filters and "app:gui" not in pkg.isA:
                    continue
                if pkb.FILTER_NOT_APPLICATION in filters and "app:gui" in pkg.isA:
                    continue
                # FIXME: To lower
                nonfree = ["EULA", "Distributable"]
                if pkb.FILTER_FREE in filters:
                    if any(l in pkg.license for l in nonfree):
                        continue
                if pkb.FILTER_NOT_FREE in filters:
                    if not any(l in pkg.license for l in nonfree):
                        continue
                if pkb.FILTER_DEVELOPMENT in filters and "-devel" not in pkg.name:
                    continue
                if pkb.FILTER_NOT_DEVELOPMENT in filters and "-devel" in pkg.name:
                    continue
                pkg_subtypes = ["-devel", "-dbginfo", "-32bit", "-docs"]
                if pkb.FILTER_BASENAME in filters:
                    if any(suffix in pkg.name for suffix in pkg_subtypes):
                        continue
                if pkb.FILTER_NOT_BASENAME in filters:
                    if not any(suffix in pkg.name for suffix in pkg_subtypes):
                        continue

            version = self.__get_package_version(pkg)
            pkg_id = pkb.get_package_id(pkg.name, version, pkg.architecture, origin)
            self.package(pkg_id, status, pkg.summary)

    def get_dependencies(self, filters, package_ids, recursive):
        """Prints a list of depends for a given package"""
        self.status(pkb.STATUS_QUERY)
        self.allow_cancel(True)
        self.percentage(None)

        for package_id in package_ids:
            try:
                pkg, origin = self._get_package_obj_from_id(package_id)
            except pkb.PkError as e:
                self.error(e.code, e.details)
                continue

            for dep in pkg.runtimeDependencies():
                self.__get_package(dep.package)

    def repair_system(self, transaction_flags):
        """Deletes caches, rebuilds filesdb and reinits pisi caches"""

        if pkb.TRANSACTION_FLAG_SIMULATE in transaction_flags:
            return

        self.status(pkb.STATUS_CLEANUP)
        pisi.api.delete_cache()
        self.status(pkb.STATUS_REFRESH_CACHE)
        pisi.api.rebuild_db(files=True)
        pisi.db.update_caches()

    def get_details(self, package_ids):
        """Prints a detailed description for a given packages"""
        self.status(pkb.STATUS_QUERY)
        self.allow_cancel(True)
        self.percentage(None)

        for package_id in package_ids:
            try:
                pkg, origin = self._get_package_obj_from_id(package_id)
            except pkb.PkError as e:
                self.error(e.code, e.details)
                continue

            size = pkg.installedSize
            dl_size = pkg.packageSize

            pkg_id = pkb.get_package_id(
                pkg.name, self.__get_package_version(pkg), pkg.architecture, origin
            )

            if pkg.partOf in self.groups:
                group = self.groups[pkg.partOf]
            else:
                group = pkb.GROUP_UNKNOWN
            homepage = pkg.source.homepage if pkg.source.homepage is not None else ""

            description = str(pkg.description).replace("\n", " ")

            self.details(
                pkg_id,
                pkg.summary,
                ",".join(pkg.license),
                group,
                description,
                homepage,
                size,
                dl_size,
            )

    def get_details_local(self, files):

        self.allow_cancel(True)
        self.percentage(None)
        self.status(pkb.STATUS_INFO)

        for f in files:
            if not f.endswith(".eopkg"):
                self.error(pkb.ERROR_PACKAGE_NOT_FOUND, "Eopkg %s was not found" % f)
            try:
                metadata, files = pisi.api.info_file(f)
            except pkb.PkError as e:
                if e.code == pkb.ERROR_PACKAGE_NOT_FOUND:
                    self.log("warning", e.details)
                    continue
                raise
            if metadata:
                pkg = metadata.package

            pkg_id = pkb.get_package_id(
                pkg.name, self.__get_package_version(pkg), pkg.architecture, "local"
            )

            if pkg.partOf in self.groups:
                group = self.groups[pkg.partOf]
            else:
                group = pkb.GROUP_UNKNOWN
            homepage = pkg.source.homepage if pkg.source.homepage is not None else ""

            size = pkg.installedSize
            dl_size = os.path.getsize(f)

            self.details(
                pkg_id,
                pkg.summary,
                ",".join(pkg.license),
                group,
                pkg.description,
                homepage,
                size,
                dl_size,
            )

    def get_files(self, package_ids):
        """Prints a file list for a given packages"""
        self.allow_cancel(True)
        self.percentage(None)

        for package_id in package_ids:
            try:
                pkg, origin = self._get_package_obj_from_id(package_id)
            except pkb.PkError as e:
                self.error(e.code, e.details)
                continue

            if self.installdb.has_package(pkg.name):
                pkg_id = pkb.get_package_id(
                    pkg.name, self.__get_package_version(pkg), pkg.architecture, origin
                )

                pkg_files = self.installdb.get_files(pkg.name)

                files = ["/%s" % y.path for y in pkg_files.list]
                self.files(pkg_id, files)
            else:
                self.error(
                    pkb.ERROR_PACKAGE_NOT_FOUND,
                    "Package %s must be installed to get file list" % pkg.name,
                )

    def get_packages(self, filters):
        self.status(pkb.STATUS_QUERY)
        self.allow_cancel(True)
        self.percentage(None)

        packages = list()
        installed = self.installdb.list_installed()
        available = self.packagedb.list_packages(None)

        if pkb.FILTER_INSTALLED in filters:
            packages = installed
        elif pkb.FILTER_NOT_INSTALLED in filters:
            cntInstalled = Counter(installed)
            cntAvailable = Counter(available)

            diff = cntAvailable - cntInstalled
            packages = diff.elements()
        else:
            packages = available

        for package in packages:
            self.__get_package(package)

    def get_repo_list(self, filters):
        """Prints available repositories"""
        self.allow_cancel(True)
        self.percentage(None)
        self.status(pkb.STATUS_INFO)

        for repo in self.repodb.list_repos(only_active=False):
            uri = self.repodb.get_repo_url(repo)
            enabled = False
            if self.repodb.repo_active(repo):
                enabled = True
            self.repo_detail(repo, uri, enabled)

    def get_dependents(self, filters, package_ids, recursive):
        """Prints a list of requires for a given package"""
        self.status(pkb.STATUS_QUERY)
        self.allow_cancel(True)
        self.percentage(None)

        for package_id in package_ids:
            try:
                pkg, origin = self._get_package_obj_from_id(package_id)
            except pkb.PkError as e:
                self.error(e.code, e.details)
                continue

            for dep in self.packagedb.get_rev_deps(pkg.name):
                self.__get_package(dep[0])

    def get_updates(self, filters):
        """Prints available updates and types"""
        self.allow_cancel(True)
        self.percentage(None)

        for package in pisi.api.list_upgradable():
            # FIXME: we need to handle replaces here more effectively
            if self.packagedb.has_package(package):
                pkg, repo = self.packagedb.get_package_repo(package, None)

            version = self.__get_package_version(pkg)
            id = pkb.get_package_id(pkg.name, version, pkg.architecture, repo)
            installed_package = self.installdb.get_package(package)

            oldRelease = int(installed_package.release)
            histories = self._get_history_between(oldRelease, pkg)

            securities = [x for x in histories if x.type == "security"]
            if len(securities) > 0:
                self.package(id, pkb.INFO_UPDATE_SECURITY, pkg.summary)
            else:
                self.package(id, pkb.INFO_UPDATE, pkg.summary)

    def _get_history_between(self, old_release, new):
        """Get the history items between the old release and new pkg"""
        ret = list()

        for i in new.history:
            if int(i.release) <= int(old_release):
                continue
            ret.append(i)
        return sorted(ret, key=attrgetter("release"), reverse=True)

    def get_update_detail(self, package_ids):
        self.status(pkb.STATUS_INFO)
        self.allow_cancel(True)
        self.percentage(None)

        upgradables = pisi.api.list_upgradable()

        for package_id in package_ids:
            try:
                pkg, origin = self._get_package_obj_from_id(package_id)
            except pkb.PkError:
                continue

            if pkg.name not in upgradables:
                continue

            if self.installdb.has_package(pkg.name):
                current_pkg = self.installdb.get_package(pkg.name)
                # Note: installed pkgs do not record their repo of origin, assume it's the same for now
                #       we could cross-examine but it's of little benefit
                version = self.__get_package_version(current_pkg)
                updates = pkb.get_package_id(
                    current_pkg.name, version, current_pkg.architecture, origin
                )
            else:
                updates = ""

            package_url = pkg.source.homepage
            vendor_url = package_url if package_url is not None else ""

            update_message = pkg.history[0].comment

            issued_date = pkg.history[0].date

            changelog = ""  # we do not have an enforced standard for changelogs in commit msgs

            cvelist = re.findall(r"(CVE\-[0-9]+\-[0-9]+)", str(update_message))

            # TODO: Other than repo naming convection we have no mechanism to
            #       determine the stability of an update
            state = pkb.UPDATE_STATE_STABLE
            reboot = "none"

            # TODO: Eopkg doesn't provide any time
            split_date = issued_date.split("-")
            time_issued = "{}-{}-{}T00:00:00Z".format(split_date[0], split_date[1], split_date[2])

            issues = [pkb.Issue(pkb.ISSUE_KIND_ADVISORY, vendor_url)] if vendor_url else []
            issues += [
                pkb.Issue(pkb.ISSUE_KIND_CVE, 'https://www.cve.org/CVERecord?id=' + cve, cve)
                for cve in cvelist
            ]

            self.update_detail(
                package_id,
                updates=[updates] if updates else [],
                issues=issues,
                restart=reboot,
                update_text=update_message,
                changelog=changelog,
                state=state,
                time_issued=time_issued,
            )

    @privileged
    def download_packages(self, package_ids, directory):
        """Download the given packages to a directory"""
        self.allow_cancel(True)
        self.percentage(0)
        self.status(pkb.STATUS_DOWNLOAD)

        packages = list()

        for package_id in package_ids:
            package = pkb.split_package_id(package_id)[0]
            packages.append(package)
            try:
                pkg = self.packagedb.get_package(package)
            except:
                self.error(pkb.ERROR_PACKAGE_NOT_FOUND, "Package was not found")
        try:
            if directory is None:
                directory = os.path.curdir
            pisi.api.fetch(packages, directory)
            # Scan for package
            for package in packages:
                package_obj = self.packagedb.get_package(package)
                uri = package_obj.packageURI.split("/")[-1]
                location = os.path.join(directory, uri)
                self.files(package_id, [location])
        except pisi.fetcher.FetchError as e:
            self.error(pkb.ERROR_PACKAGE_DOWNLOAD_FAILED, "Could not download package: %s" % e)
        except IOError as e:
            self.error(pkb.ERROR_NO_SPACE_ON_DEVICE, "Disk error: %s" % e)
        except pisi.Error as e:
            self.error(pkb.ERROR_PACKAGE_DOWNLOAD_FAILED, "Could not download package: %s" % e)
        except Exception:
            self.error(pkb.ERROR_INTERNAL_ERROR, traceback.format_exc())

    @privileged
    def install_files(self, transaction_flags, inst_files):
        """Installs given package into system"""

        # FIXME: refuse untrusted packages unless allow-untrusted is set

        if pkb.TRANSACTION_FLAG_SIMULATE in transaction_flags:
            for f in inst_files:
                metadata, _ = pisi.api.info_file(f)
                pkg_id = pkb.get_package_id(
                    metadata.package.name,
                    metadata.package.version,
                    metadata.package.architecture,
                    "local",
                )
                self.package(pkg_id, pkb.INFO_INSTALL, metadata.package.summary)
                for dep in metadata.package.runtimeDependencies():
                    if not dep.satisfied_by_installed():
                        if not self.packagedb.has_package(dep.package):
                            self.error(
                                pkb.ERROR_DEP_RESOLUTION_FAILED,
                                "Cannot install: %s. Can't resolve dependency %s"
                                % (f, dep.package),
                            )
                        dep_pkg = self.packagedb.get_package(dep.package)
                        pkg, repo = self.packagedb.get_package_repo(dep_pkg.name, None)
                        dep_id = pkb.get_package_id(
                            dep_pkg.name, dep_pkg.version, dep_pkg.architecture, repo
                        )
                        self.package(dep_id, pkb.INFO_INSTALL, dep_pkg.summary)
            return

        self.allow_cancel(False)
        try:
            # Actually install
            pisi.api.install(inst_files)
        except pisi.fetcher.FetchError as e:
            self.error(pkb.ERROR_PACKAGE_DOWNLOAD_FAILED, "Could not download package: %s" % e)
        except IOError as e:
            self.error(pkb.ERROR_NO_SPACE_ON_DEVICE, "Disk error: %s" % e)
        except pisi.Error as e:
            self.error(pkb.ERROR_LOCAL_INSTALL_FAILED, "Could not install: %s" % e)
        except Exception:
            self.error(pkb.ERROR_INTERNAL_ERROR, traceback.format_exc())

    @privileged
    def install_packages(self, transaction_flags, package_ids):
        """Installs given package into system"""
        self.allow_cancel(False)
        self.percentage(0)
        packages = list()

        # FIXME: refuse untrusted packages unless allow-untrusted is set
        for package_id in package_ids:
            package = pkb.split_package_id(package_id)[0]
            if self.installdb.has_package(package):
                self.error(pkb.ERROR_PACKAGE_ALREADY_INSTALLED, "Package is already installed")
            packages.append(package)

        if pkb.TRANSACTION_FLAG_SIMULATE in transaction_flags:
            pkgSet = set(packages)
            order = pisi.api.get_install_order(pkgSet)
            # Merge any forced system.base upgrades to the order as well
            base_order = pisi.api.get_base_upgrade_order(pkgSet)
            order = base_order + order
            for dep in order:
                dep_pkg = self.packagedb.get_package(dep)
                repo = self.packagedb.get_package_repo(dep_pkg.name, None)
                version = self.__get_package_version(dep_pkg)
                pkg_id = pkb.get_package_id(dep_pkg.name, version, dep_pkg.architecture, repo[1])
                self.package(pkg_id, pkb.INFO_INSTALL, dep_pkg.summary)
            return

        if pkb.TRANSACTION_FLAG_ONLY_DOWNLOAD in transaction_flags:
            pisi.context.set_option("fetch_only", True)

        try:
            pisi.api.install(packages)
        except pisi.fetcher.FetchError as e:
            self.error(pkb.ERROR_PACKAGE_DOWNLOAD_FAILED, "Could not download package: %s" % e)
        except IOError as e:
            self.error(pkb.ERROR_NO_SPACE_ON_DEVICE, "Disk error: %s" % e)
        except pisi.Error as e:
            self.error(pkb.ERROR_PACKAGE_FAILED_TO_INSTALL, "Could not install: %s" % e)
        except Exception:
            self.error(pkb.ERROR_INTERNAL_ERROR, traceback.format_exc())

    @privileged
    def refresh_cache(self, force):
        """Updates repository indexes"""
        # TODO: use force ?
        self.allow_cancel(False)
        self.percentage(0)
        self.status(pkb.STATUS_REFRESH_CACHE)

        slice = (100 // len(pisi.api.list_repos())) // 2

        percentage = 0
        for repo in pisi.api.list_repos():
            pisi.api.update_repo(repo)
            percentage += slice
            self.percentage(percentage)

        # The repository indexes may list other package versions now than the
        # ones a scheduled offline update has downloaded.
        self.invalidate_offline()

    @privileged
    def remove_packages(self, transaction_flags, package_ids):
        """Removes given package from system"""
        autoremove = pkb.TRANSACTION_FLAG_AUTOREMOVE in transaction_flags
        self.allow_cancel(False)
        self.percentage(0)
        packages = list()

        for package_id in package_ids:
            package = pkb.split_package_id(package_id)[0]
            if not self.installdb.has_package(package):
                self.error(pkb.ERROR_PACKAGE_NOT_INSTALLED, "Package is not installed")
            packages.append(package)

        if pkb.TRANSACTION_FLAG_SIMULATE in transaction_flags:
            pkgSet = set(packages)
            order = pisi.api.get_remove_order(pkgSet, autoremove)
            for dep in order:
                dep_pkg = self.packagedb.get_package(dep)
                if dep_pkg.partOf == "system.base":
                    self.error(
                        pkb.ERROR_CANNOT_REMOVE_SYSTEM_PACKAGE,
                        "Cannot remove system.base package: %s" % dep_pkg.name,
                    )
                repo = self.packagedb.get_package_repo(dep_pkg.name, None)
                version = self.__get_package_version(dep_pkg)
                pkg_id = pkb.get_package_id(dep_pkg.name, version, dep_pkg.architecture, repo[1])
                self.package(pkg_id, pkb.INFO_REMOVE, dep_pkg.summary)
            return

        try:
            if autoremove:
                pisi.api.autoremove(packages)
            else:
                pisi.api.remove(packages)
        except pisi.fetcher.FetchError as e:
            self.error(pkb.ERROR_PACKAGE_DOWNLOAD_FAILED, "Could not download package: %s" % e)
        except IOError as e:
            self.error(pkb.ERROR_NO_SPACE_ON_DEVICE, "Disk error: %s" % e)
        except pisi.Error as e:
            self.error(pkb.ERROR_PACKAGE_FAILED_TO_REMOVE, "Could not remove: %s" % e)
        except Exception:
            self.error(pkb.ERROR_INTERNAL_ERROR, traceback.format_exc())

    @privileged
    def repo_enable(self, repoid, enable):
        self.status(pkb.STATUS_INFO)
        self.allow_cancel(True)
        self.percentage(None)
        if self.repodb.has_repo(repoid):
            pisi.api.set_repo_activity(repoid, enable)
            return
        else:
            self.error(pkb.ERROR_REPO_NOT_FOUND, "Repository %s was not found" % repoid)

    @privileged
    def repo_set_data(self, repoid, parameter, value):
        """Sets a parameter for the repository specified"""
        self.allow_cancel(False)
        self.percentage(None)

        if parameter == "add-repo":
            try:
                pisi.api.add_repo(repoid, value)
            except pisi.Error as e:
                self.error(pkb.ERROR_UNKNOWN, e)

            try:
                pisi.api.update_repo(repoid)
            except pisi.fetcher.FetchError:
                pisi.api.remove_repo(repoid)
                err = "Could not reach the repository, removing from system"
                self.error(pkb.ERROR_REPO_NOT_FOUND, err)
        elif parameter == "remove-repo":
            try:
                pisi.api.remove_repo(repoid)
            except pisi.Error:
                self.error(pkb.ERROR_REPO_NOT_FOUND, "Repository does not exist")
        else:
            self.error(pkb.ERROR_NOT_SUPPORTED, "Valid parameters are add-repo and remove-repo")

    def resolve(self, filters, values):
        """Turns a single package name into a package_id
        suitable for the other methods"""
        self.allow_cancel(True)
        self.percentage(None)
        self.status(pkb.STATUS_QUERY)

        for package in values:
            name = pkb.split_package_id(package)[0]
            try:
                self.__get_package(name, filters)
            except pkb.PkError as e:
                if e.code == pkb.ERROR_PACKAGE_NOT_FOUND:
                    continue
                raise

    def search_details(self, filters, values):
        """Prints a detailed list of packages contains search term"""
        self.allow_cancel(True)
        self.percentage(None)
        self.status(pkb.STATUS_INFO)

        # Internal FIXME: Use search_details instead of _package when API
        # gains that ability :)
        for pkg in pisi.api.search_package(values):
            self.__get_package(pkg, filters)

    def search_file(self, filters, values):
        """Prints the installed package which contains the specified file"""
        self.allow_cancel(True)
        self.percentage(None)
        self.status(pkb.STATUS_INFO)

        for value in values:
            # Internal FIXME: Why it is needed?
            value = value.lstrip("/")

            for pkg, files in pisi.api.search_file(value):
                self.__get_package(pkg)

    def search_group(self, filters, values):
        """Prints a list of packages belongs to searched group"""
        self.allow_cancel(True)
        self.percentage(None)
        self.status(pkb.STATUS_INFO)

        for value in values:
            packages = list()
            for item in self.groups:
                if self.groups[item] == value:
                    try:
                        pkgs = self.componentdb.get_packages(item, walk=False)
                        packages.extend(pkgs)
                    except:
                        self.error(pkb.ERROR_GROUP_NOT_FOUND, "Component %s was not found" % value)
            for pkg in packages:
                self.__get_package(pkg, filters)

    def search_name(self, filters, values):
        """Prints a list of packages contains search term in its name"""
        self.allow_cancel(True)
        self.percentage(None)
        self.status(pkb.STATUS_INFO)

        for value in values:
            for pkg in pisi.api.search_package([value]):
                self.__get_package(pkg, filters)

    @privileged
    def update_packages(self, transaction_flags, package_ids):
        """Updates given package to its latest version"""

        # FIXME: refuse untrusted packages unless allow-untrusted is set
        # FIXME: install progress
        self.allow_cancel(True)
        self.percentage(None)
        self.status(pkb.STATUS_RUNNING)

        packages = list()
        for package_id in package_ids:
            package = pkb.split_package_id(package_id)[0]
            if not self.installdb.has_package(package):
                self.error(
                    pkb.ERROR_PACKAGE_NOT_INSTALLED,
                    "Cannot update a package that is not installed",
                )
            packages.append(package)

        if pkb.TRANSACTION_FLAG_SIMULATE in transaction_flags:
            pkgSet = set(packages)
            order = pisi.api.get_upgrade_order(pkgSet)
            # Merge any forced system.base upgrades to the order as well
            base_order = pisi.api.get_base_upgrade_order(pkgSet)
            order = base_order + order
            for dep in order:
                dep_pkg = self.packagedb.get_package(dep)
                repo = self.packagedb.get_package_repo(dep_pkg.name, None)
                version = self.__get_package_version(dep_pkg)
                pkg_id = pkb.get_package_id(dep_pkg.name, version, dep_pkg.architecture, repo[1])
                self.package(pkg_id, pkb.INFO_INSTALL, dep_pkg.summary)
            return

        # An update that is scheduled as offline update is only fetched, the
        # offline update helper installs it later from the package cache.
        if (
            pkb.TRANSACTION_FLAG_ONLY_DOWNLOAD in transaction_flags
            or pkb.TRANSACTION_FLAG_SCHEDULE_OFFLINE in transaction_flags
        ):
            pisi.context.set_option("fetch_only", True)

        try:
            # Actually upgrade
            pisi.api.upgrade(packages)
        except pisi.fetcher.FetchError as e:
            self.error(pkb.ERROR_PACKAGE_DOWNLOAD_FAILED, "Could not download package: %s" % e)
        except IOError as e:
            self.error(pkb.ERROR_NO_SPACE_ON_DEVICE, "Disk error: %s" % e)
        except pisi.Error as e:
            self.error(pkb.ERROR_PACKAGE_FAILED_TO_INSTALL, "Could not update: %s" % e)
        except Exception:
            self.error(pkb.ERROR_INTERNAL_ERROR, traceback.format_exc())


def main():
    PackageKitEopkgBackend().main()


if __name__ == "__main__":
    main()
