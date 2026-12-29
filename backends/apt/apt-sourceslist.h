/* apt-sourceslist.h - access the sources.list file
 *
 * Copyright (c) 1999 Patrick Cole <z@amused.net>
 *           (c) 2002 Synaptic development team
 *           (c) 2018-2026 Matthias Klumpp <matthias@tenstral.net>
 *
 * Author: Patrick Cole <z@amused.net>
 *         Michael Vogt <mvo@debian.org>
 *         Gustavo Niemeyer <niemeyer@conectiva.com>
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

#ifndef APT_SOURCESLIST_H
#define APT_SOURCESLIST_H

#include <apt-pkg/fileutl.h>
#include <apt-pkg/tagfile.h>
#include <apt-pkg/metaindex.h>

#include <list>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

class SourcesList
{
public:
    enum RecType {
        Deb = 1 << 0,
        DebSrc = 1 << 1,
        Disabled = 1 << 2,
        Comment = 1 << 3,
    };

    struct SourceRecord {
        unsigned int Type = 0;
        std::string VendorID;
        std::string PrimaryURI;
        std::vector<std::string> URIs;
        std::string Dist;
        std::vector<std::string> Sections;
        std::string Comment;

        std::string SourceFile;
        uint Deb822StanzaIdx = 0;

        /// The name a deb822 stanza gives to its repository (X-Repolib-Name)
        std::string Name;

        std::string joinedSections(const std::string &separator = " ") const;
        std::string niceName();
        std::string repoId();
        bool hasSection(const char *component) const;

        bool SetType(std::string);
        std::string GetType() const;
        bool SetURI(std::string);
        bool SetURIs(const std::vector<std::string> &newURIs);
    };

    struct VendorRecord {
        std::string VendorID;
        std::string FingerPrint;
        std::string Description;
    };

    std::list<std::unique_ptr<SourceRecord>> SourceRecords;
    std::list<std::unique_ptr<VendorRecord>> VendorRecords;

    /// The number of stanzas of every deb822 sources file that was read
    std::map<std::string, unsigned int> StanzaCounts;

private:
    SourceRecord *AddSourceNode(const SourceRecord &);
    VendorRecord *AddVendorNode(VendorRecord &);
    static bool OpenConfigurationFileFd(std::string const &File, FileFd &Fd);
    bool ParseDeb822Stanza(const char *Type, pkgTagSection &Tags, unsigned int const stanzaIdx, FileFd &Fd);
    bool UpdateSourceLegacy(const std::string &filename);
    bool UpdateSourceDeb822(const std::string &filename);

public:
    SourceRecord *AddSource(
        RecType Type,
        std::string VendorID,
        std::string URI,
        std::string Dist,
        std::vector<std::string> Sections,
        std::string SourceFile);
    SourceRecord *AddEmptySource();
    void RemoveSource(SourceRecord *rec);
    void SwapSources(SourceRecord *rec_one, SourceRecord *rec_two);
    bool ReadSourceDeb822(const std::string &listpath);
    bool ReadSourceLegacy(const std::string &listpath);
    bool ReadSourcePart(std::string listpath);
    bool ReadSourceDir(std::string Dir);
    bool ReadSources();

    /**
     * Write changed records back to their files.
     *
     * @param onlyFile The one file to write. If empty, all files are written.
     */
    bool UpdateSources(const std::string &onlyFile = {});

    /**
     * Get the ID of a repository that has a sources file of its own.
     *
     * Repositories which were added from a repository file live in a file
     * that is named after the reverse-DNS ID of the repository and holds a
     * single stanza. Such a repository is known by that ID as a whole, even
     * if its stanza lists several suites.
     *
     * @return The ID, or nothing if the record is not of that kind.
     */
    std::optional<std::string> PlainRepoId(const SourceRecord &rec) const;

    VendorRecord *AddVendor(std::string VendorID, std::string FingerPrint, std::string Description);
    void RemoveVendor(VendorRecord *rec);
    bool ReadVendors();
    bool UpdateVendors();

    SourcesList() = default;
    ~SourcesList() = default;
};

std::ostream &operator<<(std::ostream &, const SourcesList::SourceRecord &);
std::ostream &operator<<(std::ostream &os, const SourcesList::VendorRecord &rec);

#endif
