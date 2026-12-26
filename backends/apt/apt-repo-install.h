/* apt-repo-install.h
 *
 *  Copyright (c) 2026 Matthias Klumpp <matthias@tenstral.net>
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, either version 2 of the license, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#ifndef APT_REPO_INSTALL_H
#define APT_REPO_INSTALL_H

#include <expected>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <pk-backend.h>

/**
 * A repository that is to be added to the system, as read from a
 * repository file by the daemon.
 */
struct AptRepoSpec {
    /// The ID of the repository, which also is the name of its sources file
    std::string id;
    /// The name to show for the repository, may be empty
    std::string name;
    /// The base address of the repository
    std::string url;
    /// The suites to use, at least one
    std::vector<std::string> suites;
    /// The components to use, at least one
    std::vector<std::string> components;
    /// The architectures the repository has packages for, empty for all
    std::vector<std::string> architectures;
    /// ASCII-armored OpenPGP public key blocks
    std::vector<std::string> keys;
};

/**
 * The reason for which a repository could not be added.
 */
struct AptRepoError {
    PkErrorEnum code;
    std::string message;
};

/**
 * Get the sources file that holds the repository with the given ID.
 */
std::string apt_repo_file_path(const std::string &id);

/**
 * Take all messages from APT's error stack and join them into one text.
 */
std::string apt_repo_drain_errors();

/**
 * Write the deb822 stanza for a repository, with its keys embedded.
 *
 * Of the architectures of the repository, the stanza lists those which
 * the system uses. A repository that has none of them is refused.
 */
std::expected<std::string, AptRepoError> apt_repo_render_stanza(const AptRepoSpec &spec);

/**
 * Check that a repository can be added to the sources that are configured.
 *
 * The sources file of the repository must not exist, and no other source
 * may use the same location.
 */
std::expected<void, AptRepoError> apt_repo_check_conflicts(const AptRepoSpec &spec);

/**
 * Write a file so that it is either there completely or not at all.
 *
 * @param replace Whether an existing file is replaced. If not, writing
 *                fails with std::errc::file_exists.
 */
std::expected<void, std::error_code> apt_repo_write_file(
    const std::string &path,
    std::string_view content,
    bool replace);

/**
 * Enable or disable the repository of a sources file with a single stanza,
 * leaving everything else in the file as it is.
 */
std::expected<void, std::string> apt_repo_file_set_enabled(const std::string &path, bool enabled);

#endif
