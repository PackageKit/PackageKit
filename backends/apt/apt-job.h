/* apt-job.h - Interface to APT
 *
 * Copyright (c) 1999-2002, 2004-2005, 2007-2008 Daniel Burrows
 * Copyright (c) 2009-2016 Daniel Nicoletti <dantti12@gmail.com>
 *               2012-2026 Matthias Klumpp <matthias@tenstral.net>
 *               2016 Harald Sitter <sitter@kde.org>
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

#pragma once

#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <glib.h>
#include <glib/gstdio.h>

#include <apt-pkg/depcache.h>
#include <apt-pkg/acquire.h>

#include <pk-backend.h>

#include "pkg-list.h"
#include "apt-repo-install.h"
#include "apt-sourceslist.h"

class pkgProblemResolver;
typedef struct _AsPool AsPool;
class pkgPackageManager;
class Matcher;
class AptCacheFile;

/**
 * The result of resolving a full upgrade of the system: what would be
 * upgraded, newly installed, removed, obsoleted, downgraded or is held back.
 * Computed by AptJob::computeUpdatePlan().
 */
struct UpdatePlan {
    PkgList updates;
    PkgList blocked;
    PkgList downgrades;
    PkgList installs;
    PkgList removals;
    PkgList obsoleted;
};

/**
 * Everything a transaction needs: which packages to install, remove or
 * update, the transaction flags, and how to treat dependent packages.
 */
struct TransactionRequest {
    PkgList install;
    PkgList remove;
    PkgList update;
    PkBitfield flags = 0;
    bool autoremove = false;
    bool allowRemoveDeps = true;
};

class AptJob
{
public:
    AptJob(PkBackendJob *job);
    ~AptJob();

    bool init(gchar **localDebs = nullptr);
    void cancel();
    bool cancelled() const;

    /**
     * Returns the PackageKit backend job associated with this APT job.
     */
    PkBackendJob *pkJob() const;

    /**
     * Tries to find a list of packages mathing the package ids
     * @returns a list of pkgCache::VerIterator, if the list is empty no package was found
     */
    PkgList resolvePackageIds(gchar **package_ids, PkBitfield filters = PK_FILTER_ENUM_NONE);

    /**
     * Tries to resolve a list of local deb files
     * @returns a list of pkgCache::VerIterator, if the list is empty no package was found
     */
    PkgList resolveLocalFiles(gchar **localDebs);

    /**
     * Tries to resolve package updates for the given package ids
     * @returns true if the package updates could be resolved
     */
    bool resolvePackageUpdateIds(
        gchar **package_ids,
        PkgList &updates,
        PkgList &downgrades,
        PkgList &installs,
        PkgList &removals,
        PkgList &obsoleted);

    /**
     * Determines all available updates and their consequences.
     * Leaves the cache without any install/remove marks.
     * @returns the plan, or std::nullopt if the upgrade could not be resolved.
     */
    std::optional<UpdatePlan> computeUpdatePlan();

    /**
     * Refreshes the sources of packages
     */
    void refreshCache();

    /**
     * Add a repository to the sources of the system and fetch its indexes.
     *
     * Nothing that exists is replaced. If the indexes of the repository
     * were fetched and then rejected, for instance since their signature
     * does not match the keys, the repository is removed again. If they
     * could not be fetched for a reason that may go away, the repository
     * stays, and the error is PK_ERROR_ENUM_REPO_INSTALL_REFRESH_FAILED.
     * After any other error the system is as it was before.
     */
    std::expected<void, AptRepoError> installRepository(const AptRepoSpec &spec);

    /**
     * Tries to resolve a pkg file installation of the given \sa file
     * @param install is where the packages to be installed will be stored
     * @param remove is where the packages to be removed will be stored
     * @returns true if the package can be installed
     */
    bool markFileForInstall(std::string const &file);

    /**
     * Runs a transaction to install/remove/update packages, or simulates it
     * if the request's flags say so. An empty request repairs broken packages.
     */
    bool runTransaction(const TransactionRequest &request);

    /**
     *  Get package depends
     */
    void getDepends(PkgList &output, const pkgCache::VerIterator &ver, bool recursive);

    /**
     *  Get package requires
     */
    void getRequires(PkgList &output, const pkgCache::VerIterator &ver, bool recursive);

    /**
     * Returns a list of all packages in the cache
     */
    PkgList getPackages();

    /**
     * The state (installed, available, residual) to report for a package version
     */
    PkInfoEnum packageStateFromVer(const pkgCache::VerIterator &ver) const;

    /**
     * Returns a list of all packages in the cache
     */
    PkgList getPackagesFromRepo(SourcesList::SourceRecord *rec);

    /**
     * Returns a list of all packages in the given groups
     */
    PkgList getPackagesFromGroup(gchar **values);

    /**
     * Returns a list of all packages that matched their names with matcher
     */
    PkgList searchPackageName(const std::vector<std::string> &queries);

    /**
     * Returns a list of all packages that matched their description with matcher
     */
    PkgList searchPackageDetails(const std::vector<std::string> &queries);

    /**
     * Returns a list of all packages that matched contains the given files
     */
    PkgList searchPackageFiles(gchar **values);

    /**
     *  Emits a package with the given state
     */
    void emitPackage(const pkgCache::VerIterator &ver, PkInfoEnum state = PK_INFO_ENUM_UNKNOWN);

    /**
     *  Emits a package with the given percentage
     */
    void emitPackageProgress(const pkgCache::VerIterator &ver, PkStatusEnum status, uint percentage);

    /**
     * Emits a list of packages that matches the given filters
     */
    void emitPackages(
        PkgList &output,
        PkBitfield filters = PK_FILTER_ENUM_NONE,
        PkInfoEnum state = PK_INFO_ENUM_UNKNOWN,
        bool multiversion = false);

    void emitRequireRestart(PkgList &output);

    /**
     * Emits a list of updates that matches the given filters
     */
    void emitUpdates(PkgList &output, PkBitfield filters = PK_FILTER_ENUM_NONE, bool blocked = false);

    /**
     * Checks if a given package matches the filters
     * @returns true if it passed the filters
     */
    bool matchPackage(const pkgCache::VerIterator &ver, PkBitfield filters);

    /**
     * Returns the list of packages with the ones that passed the given filters
     */
    PkgList filterPackages(const PkgList &packages, PkBitfield filters);

    /**
     * Emits details of the given package
     */
    void emitPackageDetail(const pkgCache::VerIterator &ver);

    /**
     * Emits details of the given package list
     */
    void emitDetails(PkgList &pkgs);

    /**
     * Emits update datails for the given list
     */
    void emitUpdateDetails(const PkgList &pkgs);

    /**
     *  Emits the files of a package
     */
    void emitPackageFiles(const gchar *pi);

    /**
     *  Emits the files of a package
     */
    void emitPackageFilesLocal(const gchar *file);

    /**
     *  Download and install packages
     */
    bool installPackages(PkBitfield flags);

    /**
     *  Check which package provides the codec
     */
    void providesCodec(PkgList &output, gchar **values);

    /**
     *  Check which package provides a shared library
     */
    void providesLibrary(PkgList &output, gchar **values);

    /**
     *  returns a list of packages names
     */
    void providesMimeType(PkgList &output, gchar **values);

    /** Like pkgAcqArchive, but uses generic File objects to download to
     *  the cwd (and copies from file:/ URLs).
     */
    bool getArchive(
        pkgAcquire *Owner,
        pkgCache::VerIterator const &Version,
        std::string directory,
        std::string &StoreFilename);

    AptCacheFile *aptCacheFile() const;

    /**
     * Find a package of the running transaction by name, falling back to
     * the cache for packages dpkg touches that we did not mark ourselves.
     */
    pkgCache::VerIterator findTransactionPackage(const std::string &name);

private:
    void setEnvLocaleFromJob();
    bool checkTrusted(pkgAcquire &fetcher, PkBitfield flags);

    /**
     * Check that the archives can be downloaded: emit the download size,
     * require a network connection if anything is left to fetch, and make
     * sure the archive directory has enough free space.
     */
    bool checkDownloadRequirements(pkgAcquire &fetcher);

    /**
     * Fork dpkg via the package manager, relay its progress and conffile
     * prompts, and report an error if it fails.
     */
    bool runDpkg(pkgPackageManager &PM);

    /**
     * Load the system AppStream metadata pool.
     * @returns a new pool reference, or nullptr (and emits an error) if loading failed.
     */
    AsPool *loadAppStreamPool();

    /** Whether the package of @verIter provides a desktop application according to AppStream. */
    bool isApplication(const pkgCache::VerIterator &verIter);

    bool packageIsSupported(const pkgCache::VerIterator &verIter, std::string component);

    bool matchesQueries(const std::vector<std::string> &queries, std::string s);
    bool dpkgHasForceConfFileSet();
    void stagePackageForEmit(
        GPtrArray *array,
        const pkgCache::VerIterator &ver,
        PkInfoEnum state = PK_INFO_ENUM_UNKNOWN,
        PkSeverityEnum updateSeverity = PK_SEVERITY_ENUM_NONE) const;
    void stageUpdateDetail(GPtrArray *updateArray, const pkgCache::VerIterator &candver);

    /**
     * Check that no packages are marked for deletion other than those the user
     * explicitly asked to remove. Used when the caller did not set the remove-dependents
     * flag on RemovePackages.
     * @returns true if no implicit removals were detected; false (and emits
     * an error) otherwise.
     */
    bool checkNoImplicitRemovals(const std::vector<unsigned int> &explicitRemovalPkgIds);

    /**
     * Mark any package for removal that became garbage as a result of the
     * current transaction (i.e. was not garbage initially).
     */
    void markNewGarbageForRemoval(pkgProblemResolver &Fix, const PkgList &initialGarbage, bool purge);

    PkgList checkChangedPackages(bool emitChanged);

    /**
     * Append the packages of this transaction that listed themselves in
     * one of the reboot-required flag files to output.
     */
    void readRebootRequiredPackages(PkgList &output);

    std::unique_ptr<AptCacheFile> m_cache;
    PkBackendJob *m_job;
    bool m_cancel;

    bool m_isMultiArch;
    PkgList m_pkgs;
    PkgList m_restartPackages;

    bool m_interactive;
    pid_t m_child_pid;

    /* package names of all AppStream desktop applications, loaded on first use */
    std::optional<std::set<std::string>> m_appPkgNames;
};
