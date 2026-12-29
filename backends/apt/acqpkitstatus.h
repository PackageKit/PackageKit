/* acqpkitstatus.h
 *
 * Copyright (c) 2009 Daniel Nicoletti <dantti12@gmail.com>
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

#ifndef ACQ_PKIT_STATUS_H
#define ACQ_PKIT_STATUS_H

#include <string>
#include <vector>
#include <apt-pkg/acquire-item.h>
#include <pk-backend.h>

#include "pkg-list.h"

class AptJob;
class AcqPackageKitStatus : public pkgAcquireStatus
{
public:
    AcqPackageKitStatus(AptJob *apt);

    bool MediaChange(std::string Media, std::string Drive) override;
    void IMSHit(pkgAcquire::ItemDesc &Itm) override;
    void Fetch(pkgAcquire::ItemDesc &Itm) override;
    void Done(pkgAcquire::ItemDesc &Itm) override;
    void Fail(pkgAcquire::ItemDesc &Itm) override;
    void Start() override;
    void Stop() override;

    bool Pulse(pkgAcquire *Owner) override;

    /**
     * Whether the data of a repository was fetched and found to be not
     * trustworthy: its signature is bad, or it has none at all.
     */
    bool verificationFailed() const;

private:
    void updateStatus(pkgAcquire::ItemDesc &Itm, int status);
    void reportRefreshedItem(pkgAcquire::ItemDesc &Itm, bool success);

    unsigned long m_lastPercent;
    double m_lastCPS;

    // what was reported for every item while refreshing, indexed by item ID - 1
    std::vector<bool> m_reportedItems;

    bool m_verificationFailed = false;
    bool m_releaseFetched = false;

    AptJob *m_apt;
    PkBackendJob *m_job;
};

class pkgAcqArchiveSane : public pkgAcqArchive
{
public:
    // This is insane the version is protected
    pkgCache::VerIterator version()
    {
        return Version;
    }
};

#endif
