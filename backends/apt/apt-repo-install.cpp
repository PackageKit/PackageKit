/* apt-repo-install.cpp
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

#include "apt-repo-install.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <filesystem>

#include <apt-pkg/aptconfiguration.h>
#include <apt-pkg/configuration.h>
#include <apt-pkg/error.h>
#include <apt-pkg/fileutl.h>
#include <apt-pkg/strutl.h>

#include "apt-sourceslist.h"
#include "deb822.h"

static const std::string_view ARMOR_BEGIN = "-----BEGIN PGP PUBLIC KEY BLOCK-----";
static const std::string_view ARMOR_END = "-----END PGP PUBLIC KEY BLOCK-----";

std::string apt_repo_file_path(const std::string &id)
{
    return flCombine(_config->FindDir("Dir::Etc::sourceparts"), id + ".sources");
}

std::string apt_repo_drain_errors()
{
    std::string text;
    while (!_error->empty()) {
        std::string message;
        _error->PopMessage(message);
        if (!text.empty())
            text += "\n";
        text += message;
    }
    return text;
}

/**
 * Join words with single spaces, as the value of a deb822 field.
 */
static std::string join_words(const std::vector<std::string> &words)
{
    std::string joined;
    for (const auto &word : words) {
        if (!joined.empty())
            joined += " ";
        joined += word;
    }
    return joined;
}

/**
 * Split a text into its lines, without the line ends.
 */
static std::vector<std::string> split_lines(const std::string &text)
{
    std::vector<std::string> lines;
    std::string::size_type start = 0;
    while (start < text.size()) {
        auto end = text.find('\n', start);
        if (end == std::string::npos)
            end = text.size();
        std::string line = text.substr(start, end - start);
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        lines.push_back(std::move(line));
        start = end + 1;
    }
    return lines;
}

std::expected<std::string, AptRepoError> apt_repo_render_stanza(const AptRepoSpec &spec)
{
    auto invalid = [](const std::string &message) {
        return std::unexpected(AptRepoError{PK_ERROR_ENUM_REPO_FILE_INVALID, message});
    };

    if (spec.id.empty() || spec.url.empty())
        return invalid("The repository has no ID or no URL.");
    if (spec.suites.empty() || spec.components.empty())
        return invalid("An APT repository needs at least one suite and one component.");
    if (spec.keys.empty())
        return invalid("The repository has no signing key.");

    std::string stanza;
    if (!spec.name.empty())
        stanza += "X-Repolib-Name: " + spec.name + "\n";
    stanza += "Types: deb\n";
    stanza += "URIs: " + spec.url + "\n";
    stanza += "Suites: " + join_words(spec.suites) + "\n";
    stanza += "Components: " + join_words(spec.components) + "\n";

    // Only the architectures this system uses: APT would fetch the indexes of
    // all that are listed, and offer packages which can not be installed.
    if (!spec.architectures.empty()) {
        std::vector<std::string> usable;
        for (const auto &arch : spec.architectures) {
            if (APT::Configuration::checkArchitecture(arch))
                usable.push_back(arch);
        }
        if (usable.empty())
            return std::unexpected(
                AptRepoError{
                    PK_ERROR_ENUM_REPO_NOT_SUPPORTED_ON_OS,
                    "The repository has no packages for an architecture of this system."});
        stanza += "Architectures: " + join_words(usable) + "\n";
    }

    // The keys are embedded, so they are only valid for this one repository.
    // Every line of a multi-line value starts with a space, and since an empty
    // line would end the stanza, it is written as a single dot.
    stanza += "Signed-By:\n";
    for (const auto &key : spec.keys) {
        const auto lines = split_lines(key);
        const auto begins = std::count(lines.begin(), lines.end(), ARMOR_BEGIN);
        const auto ends = std::count(lines.begin(), lines.end(), ARMOR_END);
        if (lines.size() < 3 || lines.front() != ARMOR_BEGIN || lines.back() != ARMOR_END || begins != 1 || ends != 1)
            return invalid("A signing key of the repository is not a single armored OpenPGP public key block.");

        for (const auto &line : lines) {
            if (line.find_first_not_of(" \t") == std::string::npos)
                stanza += " .\n";
            else
                stanza += " " + line + "\n";
        }
    }

    return stanza;
}

/**
 * Reduce a repository URI to its host and path, which is what makes two
 * sources the same repository: the scheme, credentials and a trailing
 * slash do not matter for that.
 */
static std::string repo_location(const std::string &uri)
{
    const ::URI parsed{uri};
    std::string location = parsed.Host;
    std::transform(location.begin(), location.end(), location.begin(), [](unsigned char c) {
        return std::tolower(c);
    });
    if (parsed.Port != 0)
        location += ":" + std::to_string(parsed.Port);
    location += parsed.Path;
    while (!location.empty() && location.back() == '/')
        location.pop_back();
    return location;
}

std::expected<void, AptRepoError> apt_repo_check_conflicts(const AptRepoSpec &spec)
{
    // lstat, so that a dangling symlink counts as well
    const std::string path = apt_repo_file_path(spec.id);
    struct stat st;
    if (lstat(path.c_str(), &st) == 0)
        return std::unexpected(
            AptRepoError{PK_ERROR_ENUM_REPO_ALREADY_EXISTS, "The repository '" + spec.id + "' is configured already."});

    // a list that could only be read in part may hide the repository
    _error->PushToStack();
    SourcesList sources;
    const bool readOk = sources.ReadSources() && !_error->PendingError();
    const std::string messages = apt_repo_drain_errors();
    _error->RevertToStack();
    if (!readOk)
        return std::unexpected(
            AptRepoError{
                PK_ERROR_ENUM_FAILED_CONFIG_PARSING,
                "The software sources of this system could not be read: " + messages});

    // APT refuses to work at all if one repository is configured twice with
    // different keys, also if one of the entries only gets enabled later
    const std::string location = repo_location(spec.url);
    for (const auto &rec : sources.SourceRecords) {
        if (rec->Type & SourcesList::Comment)
            continue;

        bool same = !rec->PrimaryURI.empty() && repo_location(rec->PrimaryURI) == location;
        for (const auto &uri : rec->URIs)
            same = same || repo_location(uri) == location;
        if (same)
            return std::unexpected(
                AptRepoError{
                    PK_ERROR_ENUM_REPO_ALREADY_EXISTS,
                    "The repository at " + spec.url + " is configured already in " + rec->SourceFile + "."});
    }

    return {};
}

std::expected<void, std::error_code> apt_repo_write_file(
    const std::string &path,
    std::string_view content,
    bool replace)
{
    const std::filesystem::path target{path};
    const std::string dir = target.parent_path().string();

    // APT ignores hidden files, and files which do not end in .sources
    std::string tmpPath = (target.parent_path() / ("." + target.filename().string() + ".XXXXXX")).string();
    auto fail = [&tmpPath](int fd) {
        const std::error_code ec{errno, std::generic_category()};
        if (fd >= 0)
            close(fd);
        unlink(tmpPath.c_str());
        return std::unexpected(ec);
    };

    const int fd = mkostemp(tmpPath.data(), O_CLOEXEC);
    if (fd < 0)
        return std::unexpected(std::error_code{errno, std::generic_category()});

    // A new file holds nothing secret, and APT reads it as an unprivileged
    // user. A file that gets replaced keeps the mode its owner gave it.
    mode_t mode = 0644;
    struct stat st;
    if (replace && stat(path.c_str(), &st) == 0)
        mode = st.st_mode & 07777;
    if (fchmod(fd, mode) != 0)
        return fail(fd);

    size_t written = 0;
    while (written < content.size()) {
        const ssize_t n = write(fd, content.data() + written, content.size() - written);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return fail(fd);
        }
        written += static_cast<size_t>(n);
    }
    if (fsync(fd) != 0)
        return fail(fd);
    if (close(fd) != 0)
        return fail(-1);

    // a hard link fails if the name is taken, which a rename would not
    if (replace) {
        if (rename(tmpPath.c_str(), path.c_str()) != 0)
            return fail(-1);
    } else {
        if (link(tmpPath.c_str(), path.c_str()) != 0)
            return fail(-1);
        unlink(tmpPath.c_str());
    }

    // sync the directory as well, so that the new name survives a crash
    const int dirFd = open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dirFd >= 0) {
        fsync(dirFd);
        close(dirFd);
    }

    return {};
}

std::expected<void, std::string> apt_repo_file_set_enabled(const std::string &path, bool enabled)
{
    // if the file is a link, the file it leads to is the one to replace
    std::error_code ec;
    const std::string realPath = std::filesystem::canonical(path, ec).string();
    if (ec)
        return std::unexpected("Could not find " + path + ": " + ec.message());

    Deb822File file;
    if (!file.load(realPath))
        return std::unexpected("Could not read " + path);
    if (file.stanzaCount() != 1)
        return std::unexpected(path + " does not hold exactly one repository");

    // a repository is enabled unless the field says otherwise
    if (enabled)
        file.deleteField(0, "Enabled");
    else if (!file.updateField(0, "Enabled", "no"))
        return std::unexpected("Could not change " + path);

    const auto written = apt_repo_write_file(realPath, file.toString(), true);
    if (!written)
        return std::unexpected("Could not write " + path + ": " + written.error().message());
    return {};
}
