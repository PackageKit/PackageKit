/*
 * Copyright (C) Serenity Cybersecurity, LLC <license@futurecrew.ru>
 *               Author: Gleb Popov <arrowd@FreeBSD.org>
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

#pragma once

class PKJobCanceller {
public:
    PKJobCanceller(PkBackendJob* _job)
    : job(_job) {
        allowCancel ();
    }

    bool cancelIfRequested() {
        if (aborting)
            return true;
        if (pk_backend_job_is_cancelled (job)) {
            pk_backend_job_error_code (job, PK_ERROR_ENUM_TRANSACTION_CANCELLED,
                "The task was stopped successfully");
            aborting = true;
            return true;
        }
        return false;
    }

    void allowCancel() const { pk_backend_job_set_allow_cancel (job, TRUE); }
    void disallowCancel() const { pk_backend_job_set_allow_cancel (job, FALSE); }

private:
    PkBackendJob* job;
    bool aborting = false;
};
