/* pk-backend-apt.cpp
 *
 * Copyright (C) 2007-2008 Richard Hughes <richard@hughsie.com>
 * Copyright (C) 2009-2016 Daniel Nicoletti <dantti12@gmail.com>
 * Copyright (C) 2016 Harald Sitter <sitter@kde.org>
 * Copyright (C) 2018-2025 Matthias Klumpp <matthias@tenstral.net>
 *
 * Licensed under the GNU General Public License Version 2
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 2 of the license, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include <cerrno>
#include <set>

#include <config.h>
#include <pk-backend.h>
#include <pk-debug.h>

#include <apt-pkg/aptconfiguration.h>
#include <apt-pkg/error.h>
#include <apt-pkg/fileutl.h>
#include <apt-pkg/init.h>
#include <apt-pkg/pkgsystem.h>

#include "apt-job.h"
#include "apt-cache-file.h"
#include "apt-messages.h"
#include "acqpkitstatus.h"
#include "apt-repo-install.h"
#include "apt-sourceslist.h"

const gchar *pk_backend_get_description(PkBackend *backend)
{
    return "APT";
}

const gchar *pk_backend_get_author(PkBackend *backend)
{
    return "Daniel Nicoletti <dantti12@gmail.com>, "
           "Matthias Klumpp <mak@debian.org>";
}

gboolean pk_backend_supports_parallelization(PkBackend *backend)
{
    // we need to set this to TRUE as soon as the parallelization work is completed!
    return FALSE;
}

gboolean pk_backend_supports_frontend_socket(PkBackend *backend)
{
    // debconf questions of maintainer scripts
    return TRUE;
}

void pk_backend_initialize(GKeyFile *conf, PkBackend *backend)
{
    /* use logging */
    pk_debug_add_log_domain(G_LOG_DOMAIN);
    pk_debug_add_log_domain("APT");

    g_debug("Using APT: %s", pkgVersion);

    // Disable apt-listbugs as it freezes PK
    g_setenv("APT_LISTBUGS_FRONTEND", "none", 1);

    // Set apt-listchanges frontend to "debconf" to make it's output visible
    // (without using the debconf frontend, PK will freeze)
    g_setenv("APT_LISTCHANGES_FRONTEND", "debconf", 1);

    // pkgInitConfig makes sure the config is ready for the
    // get-filters call which needs to know about multi-arch
    if (!pkgInitConfig(*_config)) {
        g_debug("ERROR initializing backend configuration");
    }

    // pkgInitSystem is needed to compare the changelog verstion to
    // current package using DoCmpVersion()
    if (!pkgInitSystem(*_config, _system)) {
        g_debug("ERROR initializing backend system");
    }

    // Select the new solver
    if (APT_PKG_ABI >= 700)
        _config->Set("APT::Solver", "3.0");
}

void pk_backend_destroy(PkBackend *backend)
{
    g_debug("APT backend being destroyed");
}

PkBitfield pk_backend_get_groups(PkBackend *backend)
{
    return pk_bitfield_from_enums(
        PK_GROUP_ENUM_ADMIN,
        PK_GROUP_ENUM_COMMUNICATION,
        PK_GROUP_ENUM_DATABASES,
        PK_GROUP_ENUM_DEBUG,
        PK_GROUP_ENUM_DESKTOP_GNOME,
        PK_GROUP_ENUM_DESKTOP_KDE,
        PK_GROUP_ENUM_DESKTOP_OTHER,
        PK_GROUP_ENUM_DEVEL,
        PK_GROUP_ENUM_DOCUMENTATION,
        PK_GROUP_ENUM_EDITORS,
        PK_GROUP_ENUM_EDUCATION,
        PK_GROUP_ENUM_ELECTRONICS,
        PK_GROUP_ENUM_FONTS,
        PK_GROUP_ENUM_GAMES,
        PK_GROUP_ENUM_GRAPHICS,
        PK_GROUP_ENUM_INTERNET,
        PK_GROUP_ENUM_LANG_GO,
        PK_GROUP_ENUM_LANG_HASKELL,
        PK_GROUP_ENUM_LANG_JAVA,
        PK_GROUP_ENUM_LANG_JAVASCRIPT,
        PK_GROUP_ENUM_LANG_LISP,
        PK_GROUP_ENUM_LANG_OCAML,
        PK_GROUP_ENUM_LANG_PERL,
        PK_GROUP_ENUM_LANG_PHP,
        PK_GROUP_ENUM_LANG_PYTHON,
        PK_GROUP_ENUM_LANG_RUBY,
        PK_GROUP_ENUM_LANG_RUST,
        PK_GROUP_ENUM_LEGACY,
        PK_GROUP_ENUM_LIBRARIES,
        PK_GROUP_ENUM_LOCALIZATION,
        PK_GROUP_ENUM_META,
        PK_GROUP_ENUM_MULTIMEDIA,
        PK_GROUP_ENUM_NETWORK,
        PK_GROUP_ENUM_OTHER,
        PK_GROUP_ENUM_PROGRAMMING,
        PK_GROUP_ENUM_PUBLISHING,
        PK_GROUP_ENUM_SCIENCE,
        PK_GROUP_ENUM_SERVERS,
        PK_GROUP_ENUM_SHELLS,
        PK_GROUP_ENUM_SYSTEM,
        PK_GROUP_ENUM_UTILITIES,
        PK_GROUP_ENUM_VIRTUALIZATION,
        -1);
}

PkBitfield pk_backend_get_filters(PkBackend *backend)
{
    PkBitfield filters;
    filters = pk_bitfield_from_enums(
        PK_FILTER_ENUM_INSTALLED,
        PK_FILTER_ENUM_DEVELOPMENT,
        PK_FILTER_ENUM_SUPPORTED,
        PK_FILTER_ENUM_FREE,
        PK_FILTER_ENUM_APPLICATION,
        PK_FILTER_ENUM_DOWNLOADED,
        PK_FILTER_ENUM_RESIDUAL,
        -1);

    // if we have multiArch support we add the native filter
    if (APT::Configuration::getArchitectures(false).size() > 1) {
        pk_bitfield_add(filters, PK_FILTER_ENUM_ARCH);
    }

    return filters;
}

gchar **pk_backend_get_mime_types(PkBackend *backend)
{
    const gchar *mime_types[] = {"application/vnd.debian.binary-package", "application/x-deb", nullptr};
    return g_strdupv((gchar **)mime_types);
}

void pk_backend_start_job(PkBackend *backend, PkBackendJob *job)
{
    /* create private state for this job */
    auto apt = new AptJob(job);
    pk_backend_job_set_user_data(job, apt);
}

void pk_backend_stop_job(PkBackend *backend, PkBackendJob *job)
{
    auto apt = static_cast<AptJob *>(pk_backend_job_get_user_data(job));
    if (apt)
        delete apt;

    /* make debugging easier */
    pk_backend_job_set_user_data(job, nullptr);
}

void pk_backend_cancel(PkBackend *backend, PkBackendJob *job)
{
    auto apt = static_cast<AptJob *>(pk_backend_job_get_user_data(job));
    if (apt) {
        /* try to cancel the thread */
        g_debug("cancelling transaction");
        apt->cancel();
    }
}

static void backend_get_dependencies_or_requires_thread(PkBackendJob *job, GVariant *params, gpointer user_data)
{
    PkRoleEnum role;
    PkBitfield filters;
    g_autofree gchar **package_ids = nullptr;
    gboolean recursive;
    gchar *pi;

    g_variant_get(params, "(t^a&sb)", &filters, &package_ids, &recursive);
    role = pk_backend_job_get_role(job);

    pk_backend_job_set_allow_cancel(job, true);

    auto apt = static_cast<AptJob *>(pk_backend_job_get_user_data(job));
    if (!apt->init()) {
        g_debug("Failed to create apt cache");
        return;
    }

    pk_backend_job_set_status(job, PK_STATUS_ENUM_QUERY);
    PkgList output;
    for (uint i = 0; i < g_strv_length(package_ids); ++i) {
        if (apt->cancelled()) {
            break;
        }
        pi = package_ids[i];
        if (pk_package_id_check(pi) == false) {
            pk_backend_job_error_code(job, PK_ERROR_ENUM_PACKAGE_ID_INVALID, "%s", pi);
            return;
        }

        const PkgInfo &pkInfo = apt->aptCacheFile()->resolvePkgID(pi);
        if (pkInfo.ver.end()) {
            pk_backend_job_error_code(job, PK_ERROR_ENUM_PACKAGE_NOT_FOUND, "Couldn't find package %s", pi);
            return;
        }

        if (role == PK_ROLE_ENUM_GET_DEPENDENCIES) {
            apt->getDepends(output, pkInfo.ver, recursive);
        } else {
            apt->getRequires(output, pkInfo.ver, recursive);
        }
    }

    // It's faster to emit the packages here than in the matching part
    apt->emitPackages(output, filters);
}

static void backend_get_files_thread(PkBackendJob *job, GVariant *params, gpointer user_data)
{
    g_autofree gchar **package_ids = nullptr;
    gchar *pi;

    g_variant_get(params, "(^a&s)", &package_ids);

    auto apt = static_cast<AptJob *>(pk_backend_job_get_user_data(job));
    if (!apt->init()) {
        g_debug("Failed to create apt cache");
        return;
    }

    if (package_ids == nullptr) {
        pk_backend_job_error_code(job, PK_ERROR_ENUM_PACKAGE_ID_INVALID, "Invalid package id");
        return;
    }

    pk_backend_job_set_status(job, PK_STATUS_ENUM_QUERY);
    for (uint i = 0; i < g_strv_length(package_ids); ++i) {
        pi = package_ids[i];
        if (pk_package_id_check(pi) == false) {
            pk_backend_job_error_code(job, PK_ERROR_ENUM_PACKAGE_ID_INVALID, "%s", pi);
            return;
        }

        const PkgInfo &pkInfo = apt->aptCacheFile()->resolvePkgID(pi);
        if (pkInfo.ver.end()) {
            pk_backend_job_error_code(job, PK_ERROR_ENUM_PACKAGE_NOT_FOUND, "Couldn't find package %s", pi);
            return;
        }

        apt->emitPackageFiles(pi);
    }
}

static void backend_get_details_thread(PkBackendJob *job, GVariant *params, gpointer user_data)
{
    g_autofree gchar **package_ids = nullptr;
    g_auto(GStrv) files = nullptr;
    PkRoleEnum role;
    role = pk_backend_job_get_role(job);

    if (role == PK_ROLE_ENUM_GET_DETAILS_LOCAL) {
        g_autoptr(GVariant) handles = nullptr;
        g_autoptr(GError) fileError = nullptr;
        g_variant_get(params, "(@ah)", &handles);
        files = pk_backend_job_get_file_paths(job, handles, &fileError);
        if (files == nullptr) {
            pk_backend_job_error_code(job, PK_ERROR_ENUM_INVALID_PACKAGE_FILE, "%s", fileError->message);
            return;
        }
    } else {
        g_variant_get(params, "(^a&s)", &package_ids);
    }

    auto apt = static_cast<AptJob *>(pk_backend_job_get_user_data(job));
    if (!apt->init(files)) {
        g_debug("Failed to create apt cache");
        return;
    }

    pk_backend_job_set_status(job, PK_STATUS_ENUM_QUERY);
    PkgList pkgs;
    if (role == PK_ROLE_ENUM_GET_DETAILS_LOCAL) {
        pkgs = apt->resolveLocalFiles(files);
    } else {
        pkgs = apt->resolvePackageIds(package_ids);
    }

    if (role == PK_ROLE_ENUM_GET_UPDATE_DETAIL) {
        apt->emitUpdateDetails(pkgs);
    } else {
        apt->emitDetails(pkgs);
    }
}

static void backend_get_files_local_thread(PkBackendJob *job, GVariant *params, gpointer user_data)
{
    g_autoptr(GVariant) handles = nullptr;
    g_autoptr(GError) fileError = nullptr;
    g_variant_get(params, "(@ah)", &handles);
    g_auto(GStrv) files = pk_backend_job_get_file_paths(job, handles, &fileError);
    if (files == nullptr) {
        pk_backend_job_error_code(job, PK_ERROR_ENUM_INVALID_PACKAGE_FILE, "%s", fileError->message);
        return;
    }
    auto apt = static_cast<AptJob *>(pk_backend_job_get_user_data(job));

    for (guint i = 0; files[i] != nullptr; ++i)
        apt->emitPackageFilesLocal(files[i]);
}

static void backend_get_updates_thread(PkBackendJob *job, GVariant *params, gpointer user_data)
{
    PkBitfield filters;
    g_variant_get(params, "(t)", &filters);

    pk_backend_job_set_allow_cancel(job, true);

    auto apt = static_cast<AptJob *>(pk_backend_job_get_user_data(job));
    if (!apt->init()) {
        g_debug("Failed to create APT cache");
        return;
    }

    pk_backend_job_set_status(job, PK_STATUS_ENUM_QUERY);

    auto plan = apt->computeUpdatePlan();
    if (!plan)
        return;

    apt->emitUpdates(plan->updates, filters);
    apt->emitPackages(plan->installs, filters, PK_INFO_ENUM_INSTALL);
    apt->emitPackages(plan->removals, filters, PK_INFO_ENUM_REMOVE);
    apt->emitPackages(plan->obsoleted, filters, PK_INFO_ENUM_OBSOLETE);
    apt->emitPackages(plan->downgrades, filters, PK_INFO_ENUM_DOWNGRADE);
    apt->emitUpdates(plan->blocked, filters, true);
}

static void backend_what_provides_thread(PkBackendJob *job, GVariant *params, gpointer user_data)
{
    PkBitfield filters;
    g_autofree gchar **values = nullptr;
    auto apt = static_cast<AptJob *>(pk_backend_job_get_user_data(job));

    g_variant_get(params, "(t^a&s)", &filters, &values);

    pk_backend_job_set_status(job, PK_STATUS_ENUM_QUERY);

    // We can handle libraries, mimetypes and codecs
    if (!apt->init()) {
        g_debug("Failed to create apt cache");
        return;
    }

    pk_backend_job_set_status(job, PK_STATUS_ENUM_QUERY);

    PkgList output;
    apt->providesLibrary(output, values);
    apt->providesCodec(output, values);
    apt->providesMimeType(output, values);

    // It's faster to emit the packages here rather than in the matching part
    apt->emitPackages(output, filters);
}

/**
 * pk_backend_download_packages_thread:
 */
static void pk_backend_download_packages_thread(PkBackendJob *job, GVariant *params, gpointer user_data)
{
    g_autofree gchar **package_ids = nullptr;
    const gchar *tmpDir;
    std::string directory;

    g_variant_get(params, "(^a&s&s)", &package_ids, &tmpDir);
    directory = _config->FindDir("Dir::Cache::archives");
    pk_backend_job_set_allow_cancel(job, true);

    auto apt = static_cast<AptJob *>(pk_backend_job_get_user_data(job));
    if (!apt->init()) {
        g_debug("Failed to create apt cache");
        return;
    }

    pk_backend_job_set_status(job, PK_STATUS_ENUM_QUERY);
    // Create the progress
    AcqPackageKitStatus Stat(apt);

    // get a fetcher
    pkgAcquire fetcher(&Stat);
    gchar *pi;

    // TODO this might be useful when the item is in the cache
    // 	for (pkgAcquire::ItemIterator I = fetcher.ItemsBegin(); I < fetcher.ItemsEnd();)
    // 	{
    // 		if ((*I)->Local == true)
    // 		{
    // 			I++;
    // 			continue;
    // 		}
    //
    // 		// Close the item and check if it was found in cache
    // 		(*I)->Finished();
    // 		if ((*I)->Complete == false) {
    // 			Transient = true;
    // 		}
    //
    // 		// Clear it out of the fetch list
    // 		delete *I;
    // 		I = fetcher.ItemsBegin();
    // 	}

    for (uint i = 0; i < g_strv_length(package_ids); ++i) {
        pi = package_ids[i];
        if (pk_package_id_check(pi) == false) {
            pk_backend_job_error_code(job, PK_ERROR_ENUM_PACKAGE_ID_INVALID, "%s", pi);
            return;
        }

        if (apt->cancelled()) {
            break;
        }

        const PkgInfo &pkInfo = apt->aptCacheFile()->resolvePkgID(pi);
        // Ignore packages that could not be found or that exist only due to dependencies.
        if (pkInfo.ver.end()) {
            _error->Error("Can't find this package id \"%s\".", pi);
            continue;
        } else {
            if (!pkInfo.ver.Downloadable()) {
                _error->Error(
                    "No downloadable files for %s,"
                    "perhaps it is a local or obsolete"
                    "package?",
                    pi);
                continue;
            }

            std::string storeFileName;
            if (!apt->getArchive(&fetcher, pkInfo.ver, directory, storeFileName)) {
                return;
            }

            g_autoptr(GPtrArray) files = g_ptr_array_new_with_free_func((GDestroyNotify)pk_file_free);
            g_autofree gchar *path = g_strdup_printf(
                "%s/%s",
                directory.c_str(),
                std::string{flNotDir(storeFileName)}.c_str());
            g_ptr_array_add(files, pk_file_new(path, PK_FILE_KIND_ENUM_REGULAR));
            pk_backend_job_files(job, pi, files);
        }
    }

    if (fetcher.Run() != pkgAcquire::Continue && apt->cancelled() == false) {
        // We failed and we did not cancel
        show_errors(job, PK_ERROR_ENUM_PACKAGE_DOWNLOAD_FAILED);
        return;
    }
}

static void pk_backend_refresh_cache_thread(PkBackendJob *job, GVariant *params, gpointer user_data)
{
    pk_backend_job_set_allow_cancel(job, true);

    auto apt = static_cast<AptJob *>(pk_backend_job_get_user_data(job));
    if (!apt->init()) {
        g_debug("Failed to create apt cache");
        return;
    }

    apt->refreshCache();

    if (_error->PendingError() == true) {
        show_errors(job, PK_ERROR_ENUM_CANNOT_FETCH_SOURCES, true);
    }
}

static void pk_backend_resolve_thread(PkBackendJob *job, GVariant *params, gpointer user_data)
{
    g_autofree gchar **search = nullptr;
    PkBitfield filters;

    g_variant_get(params, "(t^a&s)", &filters, &search);
    pk_backend_job_set_allow_cancel(job, true);

    auto apt = static_cast<AptJob *>(pk_backend_job_get_user_data(job));
    if (!apt->init()) {
        g_debug("Failed to initialize APT job");
        return;
    }

    PkgList pkgs = apt->resolvePackageIds(search);

    // It's faster to emit the packages here rather than in the matching part
    apt->emitPackages(pkgs, filters, PK_INFO_ENUM_UNKNOWN, true);
}

static void pk_backend_search_files_thread(PkBackendJob *job, GVariant *params, gpointer user_data)
{
    g_autofree gchar **search = nullptr;
    PkBitfield filters;
    auto apt = static_cast<AptJob *>(pk_backend_job_get_user_data(job));

    g_variant_get(params, "(t^a&s)", &filters, &search);

    pk_backend_job_set_allow_cancel(job, true);

    // as we can only search for installed files lets avoid the opposite
    if (!pk_bitfield_contain(filters, PK_FILTER_ENUM_NOT_INSTALLED)) {
        if (!apt->init()) {
            g_debug("Failed to create apt cache");
            return;
        }

        pk_backend_job_set_status(job, PK_STATUS_ENUM_QUERY);
        PkgList output;
        output = apt->searchPackageFiles(search);

        // It's faster to emit the packages here rather than in the matching part
        apt->emitPackages(output, filters);
    }
}

static void backend_search_groups_thread(PkBackendJob *job, GVariant *params, gpointer user_data)
{
    g_autofree gchar **search = nullptr;
    PkBitfield filters;

    g_variant_get(params, "(t^a&s)", &filters, &search);

    auto apt = static_cast<AptJob *>(pk_backend_job_get_user_data(job));
    if (!apt->init()) {
        g_debug("Failed to create apt cache");
        return;
    }

    // It's faster to emit the packages here rather than in the matching part
    PkgList output;
    output = apt->getPackagesFromGroup(search);
    apt->emitPackages(output, filters);

    pk_backend_job_set_percentage(job, 100);
}

static void backend_search_package_thread(PkBackendJob *job, GVariant *params, gpointer user_data)
{
    g_autofree gchar **values = nullptr;
    PkBitfield filters;
    PkRoleEnum role;
    vector<std::string> queries;

    g_variant_get(params, "(t^a&s)", &filters, &values);

    if (*values) {
        for (gint i = 0; values[i] != nullptr; i++) {
            queries.push_back(values[i]);
        }
    }

    auto apt = static_cast<AptJob *>(pk_backend_job_get_user_data(job));
    if (!apt->init()) {
        g_debug("Failed to create apt cache");
        return;
    }

    if (_error->PendingError() == true) {
        return;
    }

    pk_backend_job_set_status(job, PK_STATUS_ENUM_QUERY);
    pk_backend_job_set_percentage(job, PK_BACKEND_PERCENTAGE_INVALID);
    pk_backend_job_set_allow_cancel(job, true);

    PkgList output;
    role = pk_backend_job_get_role(job);
    if (role == PK_ROLE_ENUM_SEARCH_DETAILS) {
        output = apt->searchPackageDetails(queries);
    } else {
        output = apt->searchPackageName(queries);
    }

    // It's faster to emit the packages here than in the matching part
    apt->emitPackages(output, filters, PK_INFO_ENUM_UNKNOWN, true);

    pk_backend_job_set_percentage(job, 100);
}

/**
 * Open the package cache for resolving the packages of a transaction request.
 */
static bool apt_init_for_request(PkBackendJob *job, AptJob *apt, gchar **localDebs = nullptr)
{
    if (!apt->init(localDebs)) {
        g_debug("Failed to create apt cache");
        return false;
    }
    pk_backend_job_set_status(job, PK_STATUS_ENUM_QUERY);
    return true;
}

static std::optional<TransactionRequest> requestForInstall(PkBackendJob *job, AptJob *apt, GVariant *params)
{
    g_autofree gchar **package_ids = nullptr;
    TransactionRequest request;
    g_variant_get(params, "(t^a&s)", &request.flags, &package_ids);

    if (!apt_init_for_request(job, apt))
        return std::nullopt;
    request.install = apt->resolvePackageIds(package_ids);
    // the user asked for these, so they are manually installed
    for (PkgInfo &pki : request.install)
        pki.mode = InstallMode::Manual;
    return request;
}

static std::optional<TransactionRequest> requestForRemove(PkBackendJob *job, AptJob *apt, GVariant *params)
{
    g_autofree gchar **package_ids = nullptr;
    TransactionRequest request;
    g_variant_get(params, "(t^a&s)", &request.flags, &package_ids);
    request.allowRemoveDeps = pk_bitfield_contain(request.flags, PK_TRANSACTION_FLAG_ENUM_REMOVE_DEPENDENTS);
    request.autoremove = pk_bitfield_contain(request.flags, PK_TRANSACTION_FLAG_ENUM_AUTOREMOVE);

    if (!apt_init_for_request(job, apt))
        return std::nullopt;
    request.remove = apt->resolvePackageIds(package_ids);
    return request;
}

static std::optional<TransactionRequest> requestForUpdate(PkBackendJob *job, AptJob *apt, GVariant *params)
{
    g_autofree gchar **package_ids = nullptr;
    TransactionRequest request;
    g_variant_get(params, "(t^a&s)", &request.flags, &package_ids);
    request.autoremove = pk_bitfield_contain(request.flags, PK_TRANSACTION_FLAG_ENUM_AUTOREMOVE);

    if (!apt_init_for_request(job, apt))
        return std::nullopt;
    PkgList downgradeIgnored; // FIXME: We likely shouldn't ignore downgrades here...
    if (!apt->resolvePackageUpdateIds(
            package_ids,
            request.update,
            downgradeIgnored,
            request.install,
            request.remove,
            request.remove)) {
        // the resolve method already emitted the error message
        return std::nullopt;
    }
    return request;
}

static std::optional<TransactionRequest> requestForInstallFiles(PkBackendJob *job, AptJob *apt, GVariant *params)
{
    g_autoptr(GVariant) handles = nullptr;
    g_autoptr(GError) fileError = nullptr;
    TransactionRequest request;
    g_variant_get(params, "(t@ah)", &request.flags, &handles);
    g_auto(GStrv) full_paths = pk_backend_job_get_file_paths(job, handles, &fileError);
    if (full_paths == nullptr) {
        pk_backend_job_error_code(job, PK_ERROR_ENUM_INVALID_PACKAGE_FILE, "%s", fileError->message);
        return std::nullopt;
    }

    if (!apt_init_for_request(job, apt, full_paths))
        return std::nullopt;
    request.install = apt->resolveLocalFiles(full_paths);
    for (PkgInfo &pki : request.install)
        pki.mode = InstallMode::Manual;

    // Local packages are never trusted. When simulating we report them as
    // such instead of failing, so the client knows that it has to set
    // ALLOW_UNTRUSTED for the real transaction.
    if (pk_bitfield_contain(request.flags, PK_TRANSACTION_FLAG_ENUM_SIMULATE)
        && !pk_bitfield_contain(request.flags, PK_TRANSACTION_FLAG_ENUM_ALLOW_UNTRUSTED)) {
        PkgList untrusted = request.install;
        apt->emitPackages(untrusted, PK_FILTER_ENUM_NONE, PK_INFO_ENUM_UNTRUSTED);
    }
    return request;
}

static std::optional<TransactionRequest> requestForRepair(PkBackendJob *job, AptJob *apt, GVariant *params)
{
    TransactionRequest request;
    g_variant_get(params, "(t)", &request.flags);

    // Nothing to resolve: the cache is opened allowing broken packages for this
    // role, and runTransaction() has the problem resolver fix what it finds.
    if (!apt_init_for_request(job, apt))
        return std::nullopt;
    return request;
}

static void backend_manage_packages_thread(PkBackendJob *job, GVariant *params, gpointer user_data)
{
    pk_backend_job_set_allow_cancel(job, true);
    auto apt = static_cast<AptJob *>(pk_backend_job_get_user_data(job));

    // This method is called by install/remove/update/repair
    const PkRoleEnum role = pk_backend_job_get_role(job);
    std::optional<TransactionRequest> request;
    switch (role) {
    case PK_ROLE_ENUM_INSTALL_PACKAGES:
        request = requestForInstall(job, apt, params);
        break;
    case PK_ROLE_ENUM_REMOVE_PACKAGES:
        request = requestForRemove(job, apt, params);
        break;
    case PK_ROLE_ENUM_UPDATE_PACKAGES:
        request = requestForUpdate(job, apt, params);
        break;
    case PK_ROLE_ENUM_INSTALL_FILES:
        request = requestForInstallFiles(job, apt, params);
        break;
    case PK_ROLE_ENUM_REPAIR_SYSTEM:
        request = requestForRepair(job, apt, params);
        break;
    default:
        pk_backend_job_error_code(
            job,
            PK_ERROR_ENUM_PACKAGE_NOT_FOUND,
            "Could not figure out what to do to apply the change.");
        return;
    }
    if (!request)
        return;

    if (role != PK_ROLE_ENUM_REPAIR_SYSTEM && request->install.empty() && request->remove.empty()
        && request->update.empty()) {
        pk_backend_job_error_code(job, PK_ERROR_ENUM_PACKAGE_NOT_FOUND, "Could not find package(s)");
        return;
    }

    // Install/Update/Remove packages, or just simulate
    if (!apt->runTransaction(*request))
        g_debug("AptJob::runTransaction() failed: %i", _error->PendingError());
}

static void backend_repo_manager_thread(PkBackendJob *job, GVariant *params, gpointer user_data)
{
    // list
    PkBitfield filters;
    PkBitfield transaction_flags = 0;
    // enable
    const gchar *repo_id;
    gboolean enabled;
    gboolean autoremove;
    bool found = false;
    std::set<std::string> reportedPlainIds;
    // generic
    PkRoleEnum role;

    role = pk_backend_job_get_role(job);
    if (role == PK_ROLE_ENUM_GET_REPO_LIST) {
        pk_backend_job_set_status(job, PK_STATUS_ENUM_QUERY);
        g_variant_get(params, "(t)", &filters);
    } else if (role == PK_ROLE_ENUM_REPO_REMOVE) {
        g_variant_get(params, "(t&sb)", &transaction_flags, &repo_id, &autoremove);
    } else {
        pk_backend_job_set_status(job, PK_STATUS_ENUM_REQUEST);
        g_variant_get(params, "(&sb)", &repo_id, &enabled);
    }

    SourcesList sourcesList;
    if (sourcesList.ReadSources() == false) {
        _error->Warning("Ignoring invalid record(s) in sources.list file!");
        // return false;
    }

    if (sourcesList.ReadVendors() == false) {
        _error->Error("Cannot read vendors.list file");
        show_errors(job, PK_ERROR_ENUM_FAILED_CONFIG_PARSING);
        return;
    }

    for (const auto &sourceRecord : sourcesList.SourceRecords) {

        if (sourceRecord->Type & SourcesList::Comment) {
            continue;
        }

        std::string sections = sourceRecord->joinedSections();

        // A repository with a sources file of its own is known by the name of
        // that file, and is one repository however many suites it has.
        const auto plainId = sourcesList.PlainRepoId(*sourceRecord);
        std::string repoId = plainId ? *plainId : sourceRecord->repoId();

        if (role == PK_ROLE_ENUM_GET_REPO_LIST) {
            if (pk_bitfield_contain(filters, PK_FILTER_ENUM_NOT_DEVELOPMENT)
                && (sourceRecord->Type & SourcesList::DebSrc)) {
                continue;
            }
            if (plainId && !reportedPlainIds.insert(*plainId).second)
                continue;

            pk_backend_job_repo_detail(
                job,
                repoId.c_str(),
                plainId && !sourceRecord->Name.empty() ? sourceRecord->Name.c_str() : sourceRecord->niceName().c_str(),
                !(sourceRecord->Type & SourcesList::Disabled));
        } else if (repoId.compare(repo_id) == 0) {
            // Found the repo to enable/disable
            found = true;

            // the file of the record, as the record does not outlive its removal
            const std::string sourceFile = sourceRecord->SourceFile;

            if (role == PK_ROLE_ENUM_REPO_ENABLE && plainId) {
                // only the one field changes, the stanza stays as it was written
                const auto changed = apt_repo_file_set_enabled(sourceFile, enabled);
                if (!changed)
                    pk_backend_job_error_code(
                        job,
                        PK_ERROR_ENUM_CANNOT_WRITE_REPO_CONFIG,
                        "%s",
                        changed.error().c_str());
            } else if (role == PK_ROLE_ENUM_REPO_ENABLE) {
                if (enabled) {
                    sourceRecord->Type = sourceRecord->Type & ~SourcesList::Disabled;
                } else {
                    sourceRecord->Type |= SourcesList::Disabled;
                }

                // Commit changes
                if (!sourcesList.UpdateSources(sourceFile)) {
                    _error->Error("Could not update sources file");
                    show_errors(job, PK_ERROR_ENUM_CANNOT_WRITE_REPO_CONFIG);
                }
            } else if (role == PK_ROLE_ENUM_REPO_REMOVE) {
                if (autoremove) {
                    auto apt = static_cast<AptJob *>(pk_backend_job_get_user_data(job));
                    if (!apt->init()) {
                        g_debug("Failed to create apt cache");
                        return;
                    }

                    TransactionRequest request;
                    if (plainId) {
                        // the packages of all suites of the repository
                        for (const auto &rec : sourcesList.SourceRecords) {
                            if (rec->SourceFile != sourceFile || (rec->Type & SourcesList::Comment))
                                continue;
                            for (const auto &pkg : apt->getPackagesFromRepo(rec.get()))
                                request.remove.append(pkg);
                        }
                    } else {
                        request.remove = apt->getPackagesFromRepo(sourceRecord.get());
                    }
                    request.flags = transaction_flags;
                    if (request.remove.size() > 0) {
                        // Remove packages, or just simulate
                        if (!apt->runTransaction(request)) {
                            // Print transaction errors
                            g_debug("AptJob::runTransaction() failed: %i", _error->PendingError());
                            return;
                        }
                    }
                }

                // Now if we are not simulating remove the repository
                if (!pk_bitfield_contain(transaction_flags, PK_TRANSACTION_FLAG_ENUM_SIMULATE)) {
                    if (plainId) {
                        // the file holds this repository and nothing else
                        if (unlink(sourceFile.c_str()) != 0)
                            pk_backend_job_error_code(
                                job,
                                PK_ERROR_ENUM_CANNOT_WRITE_REPO_CONFIG,
                                "Could not remove %s: %s",
                                sourceFile.c_str(),
                                g_strerror(errno));
                    } else {
                        sourcesList.RemoveSource(sourceRecord.get());

                        // Commit changes
                        if (!sourcesList.UpdateSources(sourceFile)) {
                            _error->Error("Could not update sources file");
                            show_errors(job, PK_ERROR_ENUM_CANNOT_WRITE_REPO_CONFIG);
                        }
                    }
                }
            }

            // Leave the search loop
            break;
        }
    }

    if ((role == PK_ROLE_ENUM_REPO_ENABLE || role == PK_ROLE_ENUM_REPO_REMOVE) && !found) {
        _error->Error("Could not find the repository");
        show_errors(job, PK_ERROR_ENUM_REPO_NOT_AVAILABLE);
    }
}

static void backend_repo_install_thread(PkBackendJob *job, GVariant *params, gpointer user_data)
{
    g_autoptr(PkBackendRepoSpec) spec = pk_backend_repo_spec_new(params);
    auto apt = static_cast<AptJob *>(pk_backend_job_get_user_data(job));

    pk_backend_job_set_status(job, PK_STATUS_ENUM_REQUEST);
    pk_backend_job_set_allow_cancel(job, false);

    AptRepoSpec repo;
    repo.id = spec->id != nullptr ? spec->id : "";
    repo.name = spec->name != nullptr ? spec->name : "";
    repo.url = spec->url != nullptr ? spec->url : "";

    for (guint i = 0; i < spec->keys->len; i++) {
        auto key = static_cast<const PkBackendRepoKey *>(g_ptr_array_index(spec->keys, i));
        if (g_strcmp0(key->kind, "openpgp") != 0) {
            pk_backend_job_error_code(
                job,
                PK_ERROR_ENUM_REPO_FILE_INVALID,
                "Keys of the kind '%s' are not supported.",
                key->kind);
            return;
        }
        repo.keys.emplace_back(key->data);
    }

    // options which are not known are for a later version of this backend
    const std::pair<const char *, std::vector<std::string> *> lists[] = {
        {"suites",        &repo.suites       },
        {"components",    &repo.components   },
        {"architectures", &repo.architectures},
    };
    for (const auto &[name, values] : lists) {
        g_autofree const gchar **strv = nullptr;
        if (!g_variant_lookup(spec->options, name, "^a&s", &strv))
            continue;
        for (guint i = 0; strv[i] != nullptr; i++)
            values->emplace_back(strv[i]);
    }

    const auto installed = apt->installRepository(repo);
    if (!installed)
        pk_backend_job_error_code(job, installed.error().code, "%s", installed.error().message.c_str());
}

static void backend_get_packages_thread(PkBackendJob *job, GVariant *params, gpointer user_data)
{
    PkBitfield filters;
    g_variant_get(params, "(t)", &filters);
    pk_backend_job_set_allow_cancel(job, true);

    auto apt = static_cast<AptJob *>(pk_backend_job_get_user_data(job));
    if (!apt->init()) {
        g_debug("Failed to create apt cache");
        return;
    }

    PkgList output;
    output = apt->getPackages();

    // It's faster to emit the packages rather here than in the matching part
    apt->emitPackages(output, filters);
}

void pk_backend_run_job(PkBackend *backend, PkBackendJob *job)
{
    const PkRoleEnum role = pk_backend_job_get_role(job);

    switch (role) {
    case PK_ROLE_ENUM_GET_DEPENDENCIES:
        pk_backend_job_thread_create(job, backend_get_dependencies_or_requires_thread, nullptr, nullptr);
        break;
    case PK_ROLE_ENUM_GET_DEPENDENTS:
        pk_backend_job_thread_create(job, backend_get_dependencies_or_requires_thread, nullptr, nullptr);
        break;
    case PK_ROLE_ENUM_GET_FILES:
        pk_backend_job_thread_create(job, backend_get_files_thread, nullptr, nullptr);
        break;
    case PK_ROLE_ENUM_GET_UPDATE_DETAIL:
        pk_backend_job_thread_create(job, backend_get_details_thread, nullptr, nullptr);
        break;
    case PK_ROLE_ENUM_GET_DETAILS:
        pk_backend_job_thread_create(job, backend_get_details_thread, nullptr, nullptr);
        break;
    case PK_ROLE_ENUM_GET_DETAILS_LOCAL:
        pk_backend_job_thread_create(job, backend_get_details_thread, nullptr, nullptr);
        break;
    case PK_ROLE_ENUM_GET_FILES_LOCAL:
        pk_backend_job_thread_create(job, backend_get_files_local_thread, nullptr, nullptr);
        break;
    case PK_ROLE_ENUM_GET_UPDATES:
        pk_backend_job_thread_create(job, backend_get_updates_thread, nullptr, nullptr);
        break;
    case PK_ROLE_ENUM_WHAT_PROVIDES:
        pk_backend_job_thread_create(job, backend_what_provides_thread, nullptr, nullptr);
        break;
    case PK_ROLE_ENUM_DOWNLOAD_PACKAGES:
        pk_backend_job_thread_create(job, pk_backend_download_packages_thread, nullptr, nullptr);
        break;
    case PK_ROLE_ENUM_REFRESH_CACHE:
        pk_backend_job_thread_create(job, pk_backend_refresh_cache_thread, nullptr, nullptr);
        break;
    case PK_ROLE_ENUM_RESOLVE:
        pk_backend_job_thread_create(job, pk_backend_resolve_thread, nullptr, nullptr);
        break;
    case PK_ROLE_ENUM_SEARCH_FILE:
        pk_backend_job_thread_create(job, pk_backend_search_files_thread, nullptr, nullptr);
        break;
    case PK_ROLE_ENUM_SEARCH_GROUP:
        pk_backend_job_thread_create(job, backend_search_groups_thread, nullptr, nullptr);
        break;
    case PK_ROLE_ENUM_SEARCH_NAME:
        pk_backend_job_thread_create(job, backend_search_package_thread, nullptr, nullptr);
        break;
    case PK_ROLE_ENUM_SEARCH_DETAILS:
        pk_backend_job_thread_create(job, backend_search_package_thread, nullptr, nullptr);
        break;
    case PK_ROLE_ENUM_INSTALL_PACKAGES:
        pk_backend_job_thread_create(job, backend_manage_packages_thread, nullptr, nullptr);
        break;
    case PK_ROLE_ENUM_UPDATE_PACKAGES:
        pk_backend_job_thread_create(job, backend_manage_packages_thread, nullptr, nullptr);
        break;
    case PK_ROLE_ENUM_INSTALL_FILES:
        pk_backend_job_thread_create(job, backend_manage_packages_thread, nullptr, nullptr);
        break;
    case PK_ROLE_ENUM_REMOVE_PACKAGES:
        pk_backend_job_thread_create(job, backend_manage_packages_thread, nullptr, nullptr);
        break;
    case PK_ROLE_ENUM_REPAIR_SYSTEM:
        pk_backend_job_thread_create(job, backend_manage_packages_thread, nullptr, nullptr);
        break;
    case PK_ROLE_ENUM_GET_REPO_LIST:
        pk_backend_job_thread_create(job, backend_repo_manager_thread, nullptr, nullptr);
        break;
    case PK_ROLE_ENUM_REPO_ENABLE:
        pk_backend_job_thread_create(job, backend_repo_manager_thread, nullptr, nullptr);
        break;
    case PK_ROLE_ENUM_REPO_REMOVE:
        pk_backend_job_thread_create(job, backend_repo_manager_thread, nullptr, nullptr);
        break;
    case PK_ROLE_ENUM_REPO_INSTALL:
        pk_backend_job_thread_create(job, backend_repo_install_thread, nullptr, nullptr);
        break;
    case PK_ROLE_ENUM_GET_PACKAGES:
        pk_backend_job_thread_create(job, backend_get_packages_thread, nullptr, nullptr);
        break;
    default:
        pk_backend_job_error_code(
            job,
            PK_ERROR_ENUM_NOT_SUPPORTED,
            "role %s is not supported",
            pk_role_enum_to_string(role));
        pk_backend_job_finished(job);
        break;
    }
}

PkBitfield pk_backend_get_transaction_flags(PkBackend *backend)
{
    return PK_BACKEND_TRANSACTION_FLAGS_COMMON | pk_bitfield_value(PK_TRANSACTION_FLAG_ENUM_ONLY_DOWNLOAD)
           | pk_bitfield_value(PK_TRANSACTION_FLAG_ENUM_SCHEDULE_OFFLINE);
}

PkBitfield pk_backend_get_roles(PkBackend *backend)
{
    PkBitfield roles;
    roles = pk_bitfield_from_enums(
        PK_ROLE_ENUM_CANCEL,
        PK_ROLE_ENUM_GET_DEPENDENCIES,
        PK_ROLE_ENUM_GET_DETAILS,
        PK_ROLE_ENUM_GET_DETAILS_LOCAL,
        PK_ROLE_ENUM_GET_FILES,
        PK_ROLE_ENUM_GET_FILES_LOCAL,
        PK_ROLE_ENUM_GET_DEPENDENTS,
        PK_ROLE_ENUM_GET_PACKAGES,
        PK_ROLE_ENUM_WHAT_PROVIDES,
        PK_ROLE_ENUM_GET_UPDATES,
        PK_ROLE_ENUM_GET_UPDATE_DETAIL,
        PK_ROLE_ENUM_INSTALL_PACKAGES,
        PK_ROLE_ENUM_TRUST_SIGNING_KEY,
        PK_ROLE_ENUM_REFRESH_CACHE,
        PK_ROLE_ENUM_REMOVE_PACKAGES,
        PK_ROLE_ENUM_DOWNLOAD_PACKAGES,
        PK_ROLE_ENUM_RESOLVE,
        PK_ROLE_ENUM_SEARCH_DETAILS,
        PK_ROLE_ENUM_SEARCH_FILE,
        PK_ROLE_ENUM_SEARCH_GROUP,
        PK_ROLE_ENUM_SEARCH_NAME,
        PK_ROLE_ENUM_UPDATE_PACKAGES,
        PK_ROLE_ENUM_GET_REPO_LIST,
        PK_ROLE_ENUM_REPO_ENABLE,
        PK_ROLE_ENUM_REPAIR_SYSTEM,
        PK_ROLE_ENUM_REPO_REMOVE,
        PK_ROLE_ENUM_REPO_INSTALL,
        PK_ROLE_ENUM_INSTALL_FILES,
        -1);

    return roles;
}
