/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 *
 * Copyright (C) 2014 Richard Hughes <richard@hughsie.com>
 * Copyright (C) 2026 Matthias Klumpp <matthias@tenstral.net>
 *
 * Licensed under the GNU Lesser General Public License Version 2.1
 *
 * This library is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published by
 * the Free Software Foundation, either version 2.1 of the license, or
 * (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public License
 * along with this library.  If not, see <http://www.gnu.org/licenses/>.
 */

#pragma once

#include <glib.h>
#include <packagekit.h>

G_BEGIN_DECLS

/* the group name in the results file, which the offline update helper writes */
#define PK_OFFLINE_RESULTS_GROUP "OfflineUpdateResults"

/* The transaction flags that may be combined with schedule-offline, apart from
 * simulating. Those the scheduling transaction has set are recorded, and the
 * update is applied with them when the system is in update mode. */
#define PK_OFFLINE_ALLOWED_TRANSACTION_FLAGS                            \
	(pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_ALLOW_UNTRUSTED) | \
	 pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_AUTOREMOVE))

/**
 * PkOfflineApplyMode:
 *
 * How systemd should enter update mode for an update
 * that is registered with it.
 */
typedef enum {
	PK_OFFLINE_APPLY_MODE_SOFT_REBOOT,
	PK_OFFLINE_APPLY_MODE_FULL_REBOOT
} PkOfflineApplyMode;

/* called each time this process may have changed the state */
typedef void (*PkOfflineChangedFunc) (gpointer user_data);

/* the state files live under the root directory set with
 * pk_offline_set_root_dir(), which is "/" unless the daemon or the self tests
 * point it somewhere else */
void		   pk_offline_set_root_dir (const gchar *root_dir);
void		   pk_offline_set_changed_func (PkOfflineChangedFunc func,
						gpointer	     user_data);

/* the record of what is scheduled, which our trigger points to */
const gchar	  *pk_offline_get_schedule_filename (void);
/* the trigger file that systemd uses to start a different boot target */
const gchar	  *pk_offline_get_trigger_filename (void);
/* the other place systemd looks for a trigger file, which we do not create */
const gchar	  *pk_offline_get_trigger_toplevel_filename (void);
/* the keyfile describing the outcome of the latest offline update */
const gchar	  *pk_offline_get_results_filename (void);
/* written by systemd for the boot in which a registered update is applied */
const gchar	  *pk_offline_get_systemd_state_filename (void);
/* exists while the offline update helper applies an update */
const gchar	  *pk_offline_get_running_filename (void);

gboolean	   pk_offline_invalidate (PkOfflineKind kind,
					  GError      **error);
gboolean	   pk_offline_invalidate_all (GError **error);
void		   pk_offline_handle_transaction (PkRoleEnum role,
						  PkBitfield transaction_flags,
						  PkResults *results);

gboolean	   pk_offline_has_trigger (void);
gboolean	   pk_offline_has_foreign_trigger (void);
gboolean	   pk_offline_get_scheduled (PkOfflineKind   *kind,
					     gboolean	     *triggered,
					     PkOfflineAction *action,
					     PkBitfield	     *transaction_flags,
					     GError	    **error);
gchar		 **pk_offline_get_scheduled_package_ids (GError **error);
gchar		  *pk_offline_get_scheduled_upgrade_id (GError **error);
PkOfflineApplyMode pk_offline_get_apply_mode (GKeyFile	   *conf,
					      PkOfflineKind kind);
gboolean	   pk_offline_schedule (PkOfflineKind	   kind,
					gchar		 **package_ids,
					const gchar	  *upgrade_id,
					PkBitfield	   transaction_flags,
					PkOfflineApplyMode apply_mode,
					GError		 **error);
gboolean	   pk_offline_trigger (PkOfflineAction action,
				       GError	     **error);
gboolean	   pk_offline_can_register (void);
gboolean	   pk_offline_set_registered (gboolean registered,
					      GError **error);
gboolean	   pk_offline_expire_schedule (GError **error);
gboolean	   pk_offline_cancel (GError **error);
gboolean	   pk_offline_remove_own_triggers (GError **error);

gboolean	   pk_offline_clear_results (GError **error);
gboolean	   pk_offline_expire_results (GError **error);

/* the D-Bus side of all this */
GVariant	  *pk_offline_scheduled_to_variant (void);
GVariant	  *pk_offline_results_to_variant (void);

G_END_DECLS
