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

/* The state of offline updates, as the daemon and the offline update helper keep
 * it on disk. Nobody else may look at these files, clients get all of this from
 * the Offline D-Bus interface of the daemon. */

#include <config.h>

#include <glib.h>
#include <glib/gstdio.h>
#include <errno.h>
#include <string.h>
#include <unistd.h>

#include <packagekit.h>

#include "pk-offline-utils.h"

/* the group name in the file that says what is pending */
#define PK_OFFLINE_PENDING_GROUP "OfflineUpdateTask"

/* how long results are kept if nobody clears them, in seconds */
#define PK_OFFLINE_RESULTS_MAX_AGE (24 * 60 * 60)

typedef enum {
	PK_OFFLINE_FILE_PENDING,
	PK_OFFLINE_FILE_SCHEDULE,
	PK_OFFLINE_FILE_RESULTS,
	PK_OFFLINE_FILE_TRIGGER,
	PK_OFFLINE_FILE_TRIGGER_TOPLEVEL,
	PK_OFFLINE_FILE_RUNNING,
	PK_OFFLINE_FILE_REGISTRATION_DIR,
	PK_OFFLINE_FILE_REGISTRATION,
	PK_OFFLINE_FILE_SYSTEMD_STATE,
	PK_OFFLINE_FILE_LAST
} PkOfflineFile;

/* the state files, relative to the root directory; systemd's
 * system-update-generator looks for a trigger in both of the two locations,
 * the one in /etc needs at least systemd 254. The registration directory only
 * exists if systemd can apply registered updates, see systemd.offline-updates(7) */
/* clang-format off */
static const gchar *pk_offline_file_paths[PK_OFFLINE_FILE_LAST] = {
	[PK_OFFLINE_FILE_PENDING]	   = "/var/lib/packagekit/offline-update.pending",
	[PK_OFFLINE_FILE_SCHEDULE]	   = "/var/lib/packagekit/offline-update.reg",
	[PK_OFFLINE_FILE_RESULTS]	   = "/var/lib/packagekit/offline-update.results",
	[PK_OFFLINE_FILE_TRIGGER]	   = "/etc/system-update",
	[PK_OFFLINE_FILE_TRIGGER_TOPLEVEL] = "/system-update",
	[PK_OFFLINE_FILE_RUNNING]	   = "/run/packagekit/offline-update-running",
	[PK_OFFLINE_FILE_REGISTRATION_DIR] = "/run/systemd/system-update",
	[PK_OFFLINE_FILE_REGISTRATION]	   = "/run/systemd/system-update/20-packagekit",
	[PK_OFFLINE_FILE_SYSTEMD_STATE]	   = "/run/systemd/system-update.state",
};
/* clang-format on */

G_LOCK_DEFINE_STATIC (pk_offline_root);
static gchar *pk_offline_root_dir = NULL;
static gchar *pk_offline_filenames[PK_OFFLINE_FILE_LAST] = { NULL };

/* must be called with the lock held */
static void
pk_offline_build_filenames_locked (const gchar *root_dir)
{
	g_free (pk_offline_root_dir);
	pk_offline_root_dir = g_strdup (root_dir);
	for (guint i = 0; i < PK_OFFLINE_FILE_LAST; i++) {
		g_free (pk_offline_filenames[i]);
		pk_offline_filenames[i] = g_build_filename (root_dir,
							    pk_offline_file_paths[i],
							    NULL);
	}
}

/*
 * pk_offline_set_root_dir:
 * @root_dir: the directory to treat as "/", or %NULL for the real root
 *
 * Sets the directory the offline update state files are looked up in. The
 * daemon uses this to honor its RootDir configuration and the self tests use
 * it to keep the system state untouched.
 *
 * Call this before any other pk_offline function: the strings returned by the
 * filename getters stay valid only until the root directory is changed again.
 **/
void
pk_offline_set_root_dir (const gchar *root_dir)
{
	G_LOCK (pk_offline_root);
	pk_offline_build_filenames_locked (root_dir != NULL && root_dir[0] != '\0' ? root_dir
										   : "/");
	G_UNLOCK (pk_offline_root);
}

static const gchar *
pk_offline_get_filename (PkOfflineFile file)
{
	const gchar *filename;

	G_LOCK (pk_offline_root);
	if (pk_offline_root_dir == NULL)
		pk_offline_build_filenames_locked ("/");
	filename = pk_offline_filenames[file];
	G_UNLOCK (pk_offline_root);
	return filename;
}

/*
 * pk_offline_get_trigger_filename:
 *
 * Return value: the path of the trigger that makes systemd boot into the
 * offline update target: a symlink to the record, or a file that names it if
 * systemd applies registered updates
 **/
const gchar *
pk_offline_get_trigger_filename (void)
{
	return pk_offline_get_filename (PK_OFFLINE_FILE_TRIGGER);
}

/*
 * pk_offline_get_trigger_toplevel_filename:
 *
 * Return value: the path of the other trigger systemd looks for. We never
 * create it, but another update tool may have done so.
 **/
const gchar *
pk_offline_get_trigger_toplevel_filename (void)
{
	return pk_offline_get_filename (PK_OFFLINE_FILE_TRIGGER_TOPLEVEL);
}

/*
 * pk_offline_get_results_filename:
 *
 * Return value: the path of the keyfile holding the results of the last
 * offline update
 **/
const gchar *
pk_offline_get_results_filename (void)
{
	return pk_offline_get_filename (PK_OFFLINE_FILE_RESULTS);
}

/*
 * pk_offline_get_running_filename:
 *
 * Return value: the path of the file that exists while the offline update
 * helper applies an update
 **/
const gchar *
pk_offline_get_running_filename (void)
{
	return pk_offline_get_filename (PK_OFFLINE_FILE_RUNNING);
}

/*
 * pk_offline_get_schedule_filename:
 *
 * Return value: the path of the file recording what is scheduled to be applied
 * offline
 **/
const gchar *
pk_offline_get_schedule_filename (void)
{
	return pk_offline_get_filename (PK_OFFLINE_FILE_SCHEDULE);
}

/*
 * pk_offline_get_systemd_state_filename:
 *
 * Return value: the path of the file in which systemd tells which registered
 * update is to be applied in this boot, and what to do after that
 **/
const gchar *
pk_offline_get_systemd_state_filename (void)
{
	return pk_offline_get_filename (PK_OFFLINE_FILE_SYSTEMD_STATE);
}

static PkOfflineChangedFunc pk_offline_changed_func = NULL;
static gpointer pk_offline_changed_user_data = NULL;

/*
 * pk_offline_set_changed_func:
 * @func: (nullable): the function to call, or %NULL for none
 * @user_data: the data to pass to @func
 *
 * Sets a function that is called each time the state may have been changed by
 * this process, so the daemon can update its properties and tell the clients.
 **/
void
pk_offline_set_changed_func (PkOfflineChangedFunc func, gpointer user_data)
{
	pk_offline_changed_func = func;
	pk_offline_changed_user_data = user_data;
}

static void
pk_offline_changed (void)
{
	if (pk_offline_changed_func != NULL)
		pk_offline_changed_func (pk_offline_changed_user_data);
}

/**
 * pk_offline_trigger_is_ours:
 *
 * Check whether the trigger at @filename is there and was set up by us,
 * or by systemd for us: If so, it is either a link to our record, or a
 * file that names it.
 */
static gboolean
pk_offline_trigger_is_ours (const gchar *filename)
{
	GStatBuf st;
	g_autofree gchar *data = NULL;
	g_autofree gchar *provider = NULL;
	g_autofree gchar *target = g_file_read_link (filename, NULL);
	g_auto(GStrv) lines = NULL;

	if (target != NULL)
		return g_strcmp0 (target, pk_offline_get_schedule_filename ()) == 0;
	if (g_lstat (filename, &st) != 0 || !S_ISREG (st.st_mode) || st.st_size > 4096 ||
	    !g_file_get_contents (filename, &data, NULL, NULL))
		return FALSE;
	provider = g_strdup_printf ("PROVIDER=%s", pk_offline_get_schedule_filename ());
	lines = g_strsplit (data, "\n", -1);
	return g_strv_contains ((const gchar *const *) lines, provider);
}

/*
 * pk_offline_has_trigger:
 *
 * Return value: %TRUE if the next boot applies what we have scheduled, because
 * there is a trigger for systemd which points to our record
 **/
gboolean
pk_offline_has_trigger (void)
{
	return pk_offline_trigger_is_ours (pk_offline_get_trigger_filename ()) ||
	       pk_offline_trigger_is_ours (pk_offline_get_trigger_toplevel_filename ());
}

/*
 * pk_offline_has_foreign_trigger:
 *
 * Return value: %TRUE if another update tool has set up a trigger for the next
 * boot, which is possible next to ours as there are two places for it
 **/
gboolean
pk_offline_has_foreign_trigger (void)
{
	const gchar *triggers[] = { pk_offline_get_trigger_filename (),
				    pk_offline_get_trigger_toplevel_filename () };
	GStatBuf st;

	for (guint i = 0; i < G_N_ELEMENTS (triggers); i++) {
		if (g_lstat (triggers[i], &st) == 0 && !pk_offline_trigger_is_ours (triggers[i]))
			return TRUE;
	}
	return FALSE;
}

/* deletes a file, which is allowed to be missing already */
static gboolean
pk_offline_delete_file (const gchar *filename, GError **error)
{
	GStatBuf st;

	/* on a read-only file system, deleting what does not exist fails with
	 * EROFS, so look first; lstat, as the target of a trigger may be gone */
	if (g_lstat (filename, &st) != 0 && errno == ENOENT)
		return TRUE;
	if (g_unlink (filename) != 0 && errno != ENOENT) {
		g_set_error (error,
			     PK_OFFLINE_ERROR,
			     PK_OFFLINE_ERROR_FAILED,
			     "Cannot delete %s: %s",
			     filename,
			     g_strerror (errno));
		return FALSE;
	}
	return TRUE;
}

/*
 * pk_offline_can_register:
 *
 * Return value: %TRUE if systemd applies updates that are registered with it, in
 * which case a trigger is a file instead of a symlink, and we leave the one of
 * another update tool alone
 **/
gboolean
pk_offline_can_register (void)
{
	return g_file_test (pk_offline_get_filename (PK_OFFLINE_FILE_REGISTRATION_DIR),
			    G_FILE_TEST_IS_DIR);
}

/*
 * pk_offline_set_registered:
 * @registered: whether logind should offer to apply scheduled updates
 * @error: A #GError or %NULL
 *
 * Registers the record of what is scheduled with systemd, or withdraws it. If
 * systemd does not know about registered updates, this does nothing.
 *
 * Return value: %TRUE for success, else %FALSE and @error set
 **/
gboolean
pk_offline_set_registered (gboolean registered, GError **error)
{
	const gchar *filename = pk_offline_get_filename (PK_OFFLINE_FILE_REGISTRATION);
	g_autofree gchar *dirname = NULL;
	g_autofree gchar *filename_tmp = NULL;

	g_return_val_if_fail (error == NULL || *error == NULL, FALSE);

	if (!registered)
		return pk_offline_delete_file (filename, error);
	if (!pk_offline_can_register ())
		return TRUE;

	/* logind only looks at this again if the link is new, so always replace
	 * it; hidden files are ignored there */
	dirname = g_path_get_dirname (filename);
	filename_tmp = g_build_filename (dirname, ".20-packagekit.tmp", NULL);
	g_unlink (filename_tmp);
	if (symlink (pk_offline_get_schedule_filename (), filename_tmp) != 0 ||
	    g_rename (filename_tmp, filename) != 0) {
		g_set_error (error,
			     PK_OFFLINE_ERROR,
			     PK_OFFLINE_ERROR_FAILED,
			     "Failed to create symlink %s: %s",
			     filename,
			     g_strerror (errno));
		g_unlink (filename_tmp);
		return FALSE;
	}
	return TRUE;
}

/* removes the trigger for systemd, no matter which update tool set it up */
static gboolean
pk_offline_remove_triggers (GError **error)
{
	return pk_offline_delete_file (pk_offline_get_trigger_filename (), error) &&
	       pk_offline_delete_file (pk_offline_get_trigger_toplevel_filename (), error);
}

/*
 * pk_offline_remove_own_triggers:
 * @error: A #GError or %NULL
 *
 * Removes the trigger for systemd, unless another update tool has set it up.
 *
 * Return value: %TRUE for success, else %FALSE and @error set
 **/
gboolean
pk_offline_remove_own_triggers (GError **error)
{
	const gchar *triggers[] = { pk_offline_get_trigger_filename (),
				    pk_offline_get_trigger_toplevel_filename () };

	g_return_val_if_fail (error == NULL || *error == NULL, FALSE);

	for (guint i = 0; i < G_N_ELEMENTS (triggers); i++) {
		if (pk_offline_trigger_is_ours (triggers[i]) &&
		    !pk_offline_delete_file (triggers[i], error))
			return FALSE;
	}
	return TRUE;
}

/**
 * pk_offline_load_key_file:
 *
 * Loads one of our key files, a missing one sets
 * %PK_OFFLINE_ERROR_NO_DATA as error.
 */
static GKeyFile *
pk_offline_load_key_file (const gchar *filename, GError **error)
{
	g_autoptr(GKeyFile) keyfile = g_key_file_new ();
	g_autoptr(GError) error_local = NULL;

	g_key_file_set_list_separator (keyfile, ',');
	if (!g_key_file_load_from_file (keyfile, filename, G_KEY_FILE_NONE, &error_local)) {
		gboolean missing = g_error_matches (error_local, G_FILE_ERROR, G_FILE_ERROR_NOENT);
		g_set_error (error,
			     PK_OFFLINE_ERROR,
			     missing ? PK_OFFLINE_ERROR_NO_DATA : PK_OFFLINE_ERROR_FAILED,
			     "Failed to read %s: %s",
			     filename,
			     error_local->message);
		return NULL;
	}
	return g_steal_pointer (&keyfile);
}

/**
 * pk_offline_get_pending:
 *
 * Reads the pending offline-update task.
 */
static gboolean
pk_offline_get_pending (gchar ***package_ids,
			gchar **upgrade_id,
			PkBitfield *transaction_flags,
			GError **error)
{
	const gchar *filename = pk_offline_get_filename (PK_OFFLINE_FILE_PENDING);
	PkBitfield transaction_flags_tmp = 0;
	g_autofree gchar *upgrade_id_tmp = NULL;
	g_autoptr(GKeyFile) keyfile = NULL;
	g_auto(GStrv) flags = NULL;
	g_auto(GStrv) package_ids_tmp = NULL;

	keyfile = pk_offline_load_key_file (filename, error);
	if (keyfile == NULL)
		return FALSE;

	/* The flags decide whether untrusted packages get installed. A file
	 * without them, or with one that we would not have written, is not
	 * something to guess about. */
	flags = g_key_file_get_string_list (keyfile,
					    PK_OFFLINE_PENDING_GROUP,
					    "TransactionFlags",
					    NULL,
					    NULL);
	for (guint i = 0; flags != NULL && flags[i] != NULL; i++) {
		PkTransactionFlagEnum flag = pk_transaction_flag_enum_from_string (flags[i]);
		PkBitfield value = flag < PK_TRANSACTION_FLAG_ENUM_LAST ? pk_bitfield_value (flag)
									: 0;

		if ((value & PK_OFFLINE_ALLOWED_TRANSACTION_FLAGS) == 0) {
			g_clear_pointer (&flags, g_strfreev);
			break;
		}
		transaction_flags_tmp |= value;
	}
	if (flags == NULL) {
		g_set_error (error,
			     PK_OFFLINE_ERROR,
			     PK_OFFLINE_ERROR_INVALID_VALUE,
			     "Failed to parse %s",
			     filename);
		return FALSE;
	}
	package_ids_tmp = g_key_file_get_string_list (keyfile,
						      PK_OFFLINE_PENDING_GROUP,
						      "PackageIds",
						      NULL,
						      NULL);
	upgrade_id_tmp = g_key_file_get_string (keyfile,
						PK_OFFLINE_PENDING_GROUP,
						"UpgradeId",
						NULL);

	/* the file may be damaged, and these end up on the bus */
	for (guint i = 0; package_ids_tmp != NULL && package_ids_tmp[i] != NULL; i++) {
		if (!pk_package_id_check (package_ids_tmp[i])) {
			g_clear_pointer (&package_ids_tmp, g_strfreev);
			break;
		}
	}
	if (package_ids_tmp != NULL && package_ids_tmp[0] == NULL)
		g_clear_pointer (&package_ids_tmp, g_strfreev);
	if (upgrade_id_tmp != NULL && upgrade_id_tmp[0] == '\0')
		g_clear_pointer (&upgrade_id_tmp, g_free);

	if (package_ids != NULL)
		*package_ids = g_steal_pointer (&package_ids_tmp);
	if (upgrade_id != NULL)
		*upgrade_id = g_steal_pointer (&upgrade_id_tmp);
	if (transaction_flags != NULL)
		*transaction_flags = transaction_flags_tmp;
	return TRUE;
}

/* the action in a trigger file as systemd writes it, which is what we write as
 * well if systemd applies registered updates */
static PkOfflineAction
pk_offline_get_trigger_file_action (void)
{
	g_autofree gchar *data = NULL;
	g_auto(GStrv) lines = NULL;

	if (!pk_offline_trigger_is_ours (pk_offline_get_trigger_filename ()) ||
	    !g_file_test (pk_offline_get_trigger_filename (), G_FILE_TEST_IS_REGULAR) ||
	    g_file_test (pk_offline_get_trigger_filename (), G_FILE_TEST_IS_SYMLINK) ||
	    !g_file_get_contents (pk_offline_get_trigger_filename (), &data, NULL, NULL))
		return PK_OFFLINE_ACTION_UNKNOWN;

	lines = g_strsplit (data, "\n", -1);
	for (guint i = 0; lines[i] != NULL; i++) {
		if (g_strcmp0 (lines[i], "ACTION=reboot") == 0)
			return PK_OFFLINE_ACTION_REBOOT;
		if (g_strcmp0 (lines[i], "ACTION=poweroff") == 0)
			return PK_OFFLINE_ACTION_POWER_OFF;
	}
	return PK_OFFLINE_ACTION_UNKNOWN;
}

/*
 * pk_offline_get_scheduled:
 * @kind: (out) (optional): what is scheduled
 * @triggered: (out) (optional): whether the next boot applies it
 * @action: (out) (optional): what to do after that, which is
 * %PK_OFFLINE_ACTION_UNKNOWN without a trigger
 * @transaction_flags: (out) (optional): the transaction flags it is applied
 * with, a subset of %PK_OFFLINE_ALLOWED_TRANSACTION_FLAGS
 * @error: A #GError or %NULL
 *
 * Reads the record of what has been scheduled. If there is nothing scheduled,
 * %PK_OFFLINE_ERROR_NO_DATA is set. A record without the packages or the system
 * upgrade it is about is of no use, and reported as invalid.
 *
 * Return value: %TRUE for success, else %FALSE and @error set
 **/
gboolean
pk_offline_get_scheduled (PkOfflineKind *kind,
			  gboolean *triggered,
			  PkOfflineAction *action,
			  PkBitfield *transaction_flags,
			  GError **error)
{
	PkBitfield transaction_flags_tmp = 0;
	gboolean has_content = FALSE;
	PkOfflineKind kind_tmp = PK_OFFLINE_KIND_UNKNOWN;
	PkOfflineAction action_tmp = PK_OFFLINE_ACTION_UNKNOWN;
	PkOfflineAction action_trigger;
	gboolean has_trigger;
	g_autofree gchar *data = NULL;
	g_autofree gchar *upgrade_id = NULL;
	g_auto(GStrv) lines = NULL;
	g_auto(GStrv) package_ids = NULL;
	g_autoptr(GError) error_local = NULL;

	g_return_val_if_fail (error == NULL || *error == NULL, FALSE);

	if (!g_file_get_contents (pk_offline_get_schedule_filename (), &data, NULL, &error_local)) {
		gboolean missing = g_error_matches (error_local, G_FILE_ERROR, G_FILE_ERROR_NOENT);
		g_set_error (error,
			     PK_OFFLINE_ERROR,
			     missing ? PK_OFFLINE_ERROR_NO_DATA : PK_OFFLINE_ERROR_FAILED,
			     "%s",
			     missing ? "No offline update is scheduled" : error_local->message);
		return FALSE;
	}

	/* we are the only one writing this, and none of our values ever needs
	 * to be quoted */
	lines = g_strsplit (data, "\n", -1);
	for (guint i = 0; lines[i] != NULL; i++) {
		const gchar *value;

		if (g_str_has_prefix (lines[i], "KIND=")) {
			value = lines[i] + strlen ("KIND=");
			kind_tmp = pk_offline_kind_from_string (value);
		} else if (g_str_has_prefix (lines[i], "ACTION=")) {
			value = lines[i] + strlen ("ACTION=");
			action_tmp = pk_offline_action_from_string (value);
		}
	}

	/* a trigger file has the action in it, a trigger symlink leaves it to us */
	action_trigger = pk_offline_get_trigger_file_action ();
	if (action_trigger != PK_OFFLINE_ACTION_UNKNOWN)
		action_tmp = action_trigger;

	if (pk_offline_get_pending (&package_ids, &upgrade_id, &transaction_flags_tmp, NULL)) {
		has_content = (kind_tmp == PK_OFFLINE_KIND_UPDATE && package_ids != NULL) ||
			      (kind_tmp == PK_OFFLINE_KIND_UPGRADE && upgrade_id != NULL);
	}

	has_trigger = pk_offline_has_trigger ();
	if (!has_content || (has_trigger && action_tmp != PK_OFFLINE_ACTION_REBOOT &&
			     action_tmp != PK_OFFLINE_ACTION_POWER_OFF)) {
		g_set_error (error,
			     PK_OFFLINE_ERROR,
			     PK_OFFLINE_ERROR_INVALID_VALUE,
			     "Failed to parse %s",
			     pk_offline_get_schedule_filename ());
		return FALSE;
	}

	if (kind != NULL)
		*kind = kind_tmp;
	if (triggered != NULL)
		*triggered = has_trigger;
	if (action != NULL)
		*action = has_trigger ? action_tmp : PK_OFFLINE_ACTION_UNKNOWN;
	if (transaction_flags != NULL)
		*transaction_flags = transaction_flags_tmp;
	return TRUE;
}

/*
 * pk_offline_get_scheduled_package_ids:
 * @error: A #GError or %NULL
 *
 * Gets the package-ids of the update that is scheduled. If no update is
 * scheduled, %PK_OFFLINE_ERROR_NO_DATA is set.
 *
 * Return value: (transfer full): array of package-ids, or %NULL and @error set
 **/
gchar **
pk_offline_get_scheduled_package_ids (GError **error)
{
	PkOfflineKind kind;
	g_auto(GStrv) package_ids = NULL;

	g_return_val_if_fail (error == NULL || *error == NULL, NULL);

	if (!pk_offline_get_scheduled (&kind, NULL, NULL, NULL, error))
		return NULL;
	if (kind != PK_OFFLINE_KIND_UPDATE) {
		g_set_error_literal (error,
				     PK_OFFLINE_ERROR,
				     PK_OFFLINE_ERROR_NO_DATA,
				     "No offline update is scheduled");
		return NULL;
	}
	if (!pk_offline_get_pending (&package_ids, NULL, NULL, error))
		return NULL;
	return g_steal_pointer (&package_ids);
}

/*
 * pk_offline_get_scheduled_upgrade_id:
 * @error: A #GError or %NULL
 *
 * Gets the ID of the system upgrade that is scheduled. If there is none,
 * %PK_OFFLINE_ERROR_NO_DATA is set.
 *
 * Return value: (transfer full): the upgrade ID, or %NULL and @error set
 **/
gchar *
pk_offline_get_scheduled_upgrade_id (GError **error)
{
	PkOfflineKind kind;
	g_autofree gchar *upgrade_id = NULL;

	g_return_val_if_fail (error == NULL || *error == NULL, NULL);

	if (!pk_offline_get_scheduled (&kind, NULL, NULL, NULL, error))
		return NULL;
	if (kind != PK_OFFLINE_KIND_UPGRADE) {
		g_set_error_literal (error,
				     PK_OFFLINE_ERROR,
				     PK_OFFLINE_ERROR_NO_DATA,
				     "No offline system upgrade is scheduled");
		return NULL;
	}
	if (!pk_offline_get_pending (NULL, &upgrade_id, NULL, error))
		return NULL;
	return g_steal_pointer (&upgrade_id);
}

/**
 * pk_offline_same_package_ids:
 *
 * Check whether both have the same package IDs, in any order.
 */
static gboolean
pk_offline_same_package_ids (gchar **ids1, gchar **ids2)
{
	for (guint i = 0; ids1[i] != NULL; i++) {
		if (!g_strv_contains ((const gchar *const *) ids2, ids1[i]))
			return FALSE;
	}
	for (guint i = 0; ids2[i] != NULL; i++) {
		if (!g_strv_contains ((const gchar *const *) ids1, ids2[i]))
			return FALSE;
	}
	return TRUE;
}

/**
 * pk_offline_is_scheduled:
 *
 * Check whether this exact offline-update task is scheduled already.
 */
static gboolean
pk_offline_is_scheduled (PkOfflineKind kind,
			 gchar **package_ids,
			 const gchar *upgrade_id,
			 PkBitfield transaction_flags)
{
	PkOfflineKind kind_old;
	PkBitfield transaction_flags_old;
	g_autofree gchar *upgrade_id_old = NULL;
	g_auto(GStrv) package_ids_old = NULL;

	if (!pk_offline_get_scheduled (&kind_old, NULL, NULL, &transaction_flags_old, NULL) ||
	    !pk_offline_get_pending (&package_ids_old, &upgrade_id_old, NULL, NULL))
		return FALSE;
	if (kind_old != kind || transaction_flags_old != transaction_flags)
		return FALSE;
	if (kind == PK_OFFLINE_KIND_UPDATE)
		return pk_offline_same_package_ids (package_ids_old, package_ids);
	return g_strcmp0 (upgrade_id_old, upgrade_id) == 0;
}

/**
 * pk_offline_remove_record:
 *
 * Removes the record of what is scheduled, with everything that
 * refers to it except for the trigger(s).
 */
static gboolean
pk_offline_remove_record (GError **error)
{
	return pk_offline_set_registered (FALSE, error) &&
	       pk_offline_delete_file (pk_offline_get_schedule_filename (), error) &&
	       pk_offline_delete_file (pk_offline_get_filename (PK_OFFLINE_FILE_PENDING), error);
}

/**
 * pk_offline_write_file:
 *
 * Safe file writer for offline-updates.
 * systemd only accepts the record if nobody else can write to it, so do not
 * depend on the umask.
 */
static gboolean
pk_offline_write_file (const gchar *filename, const gchar *data, GError **error)
{
	g_autoptr(GError) error_local = NULL;

	if (!g_file_set_contents_full (filename,
				       data,
				       -1,
				       G_FILE_SET_CONTENTS_CONSISTENT,
				       0644,
				       &error_local)) {
		g_set_error (error,
			     PK_OFFLINE_ERROR,
			     PK_OFFLINE_ERROR_FAILED,
			     "Failed to write %s: %s",
			     filename,
			     error_local->message);
		return FALSE;
	}
	return TRUE;
}

static gboolean
pk_offline_do_schedule (PkOfflineKind kind,
			gchar **package_ids,
			const gchar *upgrade_id,
			PkBitfield transaction_flags,
			PkOfflineApplyMode apply_mode,
			GError **error)
{
	const gchar *apply_modes[] = { "soft-reboot", "full-reboot" };
	const gchar *flags[PK_TRANSACTION_FLAG_ENUM_LAST + 1] = { NULL };
	guint n_flags = 0;
	const gchar *filename = pk_offline_get_schedule_filename ();
	gboolean ret;
	g_autofree gchar *content = NULL;
	g_autoptr(GKeyFile) keyfile = g_key_file_new ();
	g_autoptr(GString) data = NULL;

	if (kind != PK_OFFLINE_KIND_UPDATE && kind != PK_OFFLINE_KIND_UPGRADE) {
		g_set_error (error,
			     PK_OFFLINE_ERROR,
			     PK_OFFLINE_ERROR_INVALID_VALUE,
			     "Failed to schedule invalid kind %i",
			     kind);
		return FALSE;
	}
	if ((kind == PK_OFFLINE_KIND_UPDATE && (package_ids == NULL || package_ids[0] == NULL)) ||
	    (kind == PK_OFFLINE_KIND_UPGRADE && (upgrade_id == NULL || upgrade_id[0] == '\0'))) {
		g_set_error_literal (error,
				     PK_OFFLINE_ERROR,
				     PK_OFFLINE_ERROR_INVALID_VALUE,
				     "Nothing to schedule");
		return FALSE;
	}
	g_return_val_if_fail ((guint) apply_mode < G_N_ELEMENTS (apply_modes), FALSE);

	/* the same again: leave the files alone, as systemd applies the update
	 * with the oldest record first if several tools have registered one, and
	 * keep the trigger. logind only looks at the link if it is new. */
	if (pk_offline_is_scheduled (kind, package_ids, upgrade_id, transaction_flags))
		return pk_offline_set_registered (TRUE, error);

	/* whoever set up the trigger wanted something else to be applied */
	if (!pk_offline_remove_own_triggers (error))
		return FALSE;

	g_key_file_set_list_separator (keyfile, ',');
	if (kind == PK_OFFLINE_KIND_UPDATE) {
		g_key_file_set_string_list (keyfile,
					    PK_OFFLINE_PENDING_GROUP,
					    "PackageIds",
					    (const gchar **) package_ids,
					    g_strv_length (package_ids));
	} else {
		g_key_file_set_string (keyfile, PK_OFFLINE_PENDING_GROUP, "UpgradeId", upgrade_id);
	}
	for (guint i = 0; i < PK_TRANSACTION_FLAG_ENUM_LAST; i++) {
		if (pk_bitfield_contain (transaction_flags, i))
			flags[n_flags++] = pk_transaction_flag_enum_to_string (i);
	}
	g_key_file_set_string_list (keyfile,
				    PK_OFFLINE_PENDING_GROUP,
				    "TransactionFlags",
				    flags,
				    n_flags);
	content = g_key_file_to_data (keyfile, NULL, NULL);

	data = g_string_new ("# Offline update scheduled by PackageKit\n");
	g_string_append_printf (data, "KIND=%s\n", pk_offline_kind_to_string (kind));
	g_string_append_printf (data, "APPLY_MODE=%s\n", apply_modes[apply_mode]);

	/* the record goes first and comes back last, so there is no time at
	 * which it is about something else than what the caller agreed to */
	ret = pk_offline_remove_record (error) &&
	      pk_offline_write_file (pk_offline_get_filename (PK_OFFLINE_FILE_PENDING),
				     content,
				     error) &&
	      pk_offline_write_file (filename, data->str, error) &&
	      pk_offline_set_registered (TRUE, error);

	/* the caller is told that this failed, so do not leave half of it */
	if (!ret)
		pk_offline_remove_record (NULL);
	return ret;
}

/*
 * pk_offline_schedule:
 * @kind: what to schedule
 * @package_ids: (nullable): the packages to update, for %PK_OFFLINE_KIND_UPDATE
 * @upgrade_id: (nullable): the system upgrade, for %PK_OFFLINE_KIND_UPGRADE
 * @transaction_flags: the flags of the transaction that has downloaded it. Those
 * in %PK_OFFLINE_ALLOWED_TRANSACTION_FLAGS are kept, and the offline update helper
 * applies the update with them. With %PK_TRANSACTION_FLAG_ENUM_ALLOW_UNTRUSTED it
 * may install packages that are not trusted, the caller has to be authorized
 * for that.
 * @apply_mode: how systemd should enter update mode for a registered update
 * @error: A #GError or %NULL
 *
 * Records an update or system upgrade as scheduled, in place of whatever was
 * scheduled before, and registers it with systemd if that can apply registered
 * updates. Everything has to be downloaded already.
 *
 * A trigger for the next boot only survives this if the very same thing was
 * scheduled before.
 *
 * Return value: %TRUE for success, else %FALSE and @error set
 **/
gboolean
pk_offline_schedule (PkOfflineKind kind,
		     gchar **package_ids,
		     const gchar *upgrade_id,
		     PkBitfield transaction_flags,
		     PkOfflineApplyMode apply_mode,
		     GError **error)
{
	gboolean ret;

	g_return_val_if_fail (error == NULL || *error == NULL, FALSE);

	ret = pk_offline_do_schedule (kind,
				      package_ids,
				      upgrade_id,
				      transaction_flags & PK_OFFLINE_ALLOWED_TRANSACTION_FLAGS,
				      apply_mode,
				      error);
	pk_offline_changed ();
	return ret;
}

static gboolean
pk_offline_do_trigger (PkOfflineAction action, GError **error)
{
	const gchar *filename = pk_offline_get_schedule_filename ();
	const gchar *filename_trigger = pk_offline_get_trigger_filename ();
	g_autofree gchar *data = NULL;
	g_auto(GStrv) lines = NULL;
	g_autoptr(GString) data_new = NULL;

	if (action != PK_OFFLINE_ACTION_REBOOT && action != PK_OFFLINE_ACTION_POWER_OFF) {
		g_set_error (error,
			     PK_OFFLINE_ERROR,
			     PK_OFFLINE_ERROR_INVALID_VALUE,
			     "Failed to set invalid action %i",
			     action);
		return FALSE;
	}

	/* a damaged record is as good as none */
	if (!pk_offline_get_scheduled (NULL, NULL, NULL, NULL, NULL)) {
		g_set_error_literal (error,
				     PK_OFFLINE_ERROR,
				     PK_OFFLINE_ERROR_NO_DATA,
				     "No offline update is scheduled");
		return FALSE;
	}

	/* systemd takes a trigger file that names the record of a registered
	 * update, and does what the file says once the update is applied */
	if (pk_offline_can_register ()) {
		g_autofree gchar *trigger = NULL;

		if (pk_offline_has_foreign_trigger ()) {
			g_set_error_literal (error,
					     PK_OFFLINE_ERROR,
					     PK_OFFLINE_ERROR_FAILED,
					     "Another update tool has set up an update for the "
					     "next boot");
			return FALSE;
		}
		trigger = g_strdup_printf ("PROVIDER=%s\nACTION=%s\n",
					   filename,
					   action == PK_OFFLINE_ACTION_POWER_OFF ? "poweroff"
										 : "reboot");
		return pk_offline_remove_own_triggers (error) &&
		       pk_offline_write_file (filename_trigger, trigger, error);
	}

	/* otherwise the trigger is a link to the record, and the offline update
	 * helper finds what to do afterwards in there */
	if (!g_file_get_contents (filename, &data, NULL, NULL))
		data = g_strdup ("");
	data_new = g_string_new (NULL);
	lines = g_strsplit (data, "\n", -1);
	for (guint i = 0; lines[i] != NULL; i++) {
		if (lines[i][0] != '\0' && !g_str_has_prefix (lines[i], "ACTION="))
			g_string_append_printf (data_new, "%s\n", lines[i]);
	}
	g_string_append_printf (data_new, "ACTION=%s\n", pk_offline_action_to_string (action));
	if (g_strcmp0 (data, data_new->str) != 0 &&
	    !pk_offline_write_file (filename, data_new->str, error))
		return FALSE;

	/* in place of the trigger of any other update tool */
	if (!pk_offline_remove_triggers (error))
		return FALSE;
	if (symlink (filename, filename_trigger) != 0) {
		g_set_error (error,
			     PK_OFFLINE_ERROR,
			     PK_OFFLINE_ERROR_FAILED,
			     "Failed to create symlink %s: %s",
			     filename_trigger,
			     g_strerror (errno));
		return FALSE;
	}
	return TRUE;
}

/*
 * pk_offline_trigger:
 * @action: what to do after the update has been applied
 * @error: A #GError or %NULL
 *
 * Makes the next boot apply what is scheduled. If there is nothing scheduled,
 * %PK_OFFLINE_ERROR_NO_DATA is set.
 *
 * If systemd applies registered updates, this fails if another update tool has
 * set up a trigger. Otherwise ours takes the place of that one.
 *
 * Return value: %TRUE for success, else %FALSE and @error set
 **/
gboolean
pk_offline_trigger (PkOfflineAction action, GError **error)
{
	gboolean ret;

	g_return_val_if_fail (error == NULL || *error == NULL, FALSE);

	ret = pk_offline_do_trigger (action, error);
	pk_offline_changed ();
	return ret;
}

/*
 * pk_offline_cancel:
 * @error: A #GError or %NULL
 *
 * Cancels the offline operation that has been scheduled, and removes any
 * trigger for it. If systemd applies registered updates, only our own trigger
 * is removed. If there is no scheduled offline operation then this method
 * returns with success.
 *
 * Return value: %TRUE for success, else %FALSE and @error set
 **/
gboolean
pk_offline_cancel (GError **error)
{
	gboolean ret;

	g_return_val_if_fail (error == NULL || *error == NULL, FALSE);

	ret = (pk_offline_can_register () ? pk_offline_remove_own_triggers (error)
					  : pk_offline_remove_triggers (error)) &&
	      pk_offline_remove_record (error);
	pk_offline_changed ();
	return ret;
}

/*
 * pk_offline_expire_schedule:
 * @error: A #GError or %NULL
 *
 * systemd forgets about registered updates when the system is rebooted, and we
 * do not register them again: whoever has scheduled an update gets to look at
 * the system again after a reboot, and schedules what it wants then. So drop a
 * record that is left over from an earlier boot.
 *
 * The daemon calls this when it starts.
 *
 * Return value: %TRUE for success, else %FALSE and @error set
 **/
gboolean
pk_offline_expire_schedule (GError **error)
{
	GStatBuf st;

	g_return_val_if_fail (error == NULL || *error == NULL, FALSE);

	/* a trigger makes the record last until it is applied */
	if (!pk_offline_can_register () || pk_offline_has_trigger ())
		return TRUE;

	/* still registered, or about to be applied in this boot: logind writes its
	 * trigger as a regular file, which becomes the state file early on */
	if (g_lstat (pk_offline_get_filename (PK_OFFLINE_FILE_REGISTRATION), &st) == 0 ||
	    g_file_test (pk_offline_get_systemd_state_filename (), G_FILE_TEST_EXISTS) ||
	    (g_lstat (pk_offline_get_trigger_filename (), &st) == 0 && S_ISREG (st.st_mode)))
		return TRUE;

	return pk_offline_remove_record (error);
}

/*
 * pk_offline_invalidate:
 * @kind: what is outdated
 * @error: A #GError or %NULL
 *
 * Unschedules the update or system upgrade, if one of this kind is scheduled.
 * Unlike cancelling, this leaves the trigger of another update tool alone, as
 * it happens without anybody asking for it.
 *
 * Return value: %TRUE for success, else %FALSE and @error set
 **/
gboolean
pk_offline_invalidate (PkOfflineKind kind, GError **error)
{
	PkOfflineKind kind_scheduled;
	gboolean ret;

	g_return_val_if_fail (kind == PK_OFFLINE_KIND_UPDATE || kind == PK_OFFLINE_KIND_UPGRADE,
			      FALSE);
	g_return_val_if_fail (error == NULL || *error == NULL, FALSE);

	/* nobody can apply a damaged record, so that one may go as well */
	if (pk_offline_get_scheduled (&kind_scheduled, NULL, NULL, NULL, NULL) &&
	    kind_scheduled != kind)
		return TRUE;
	ret = pk_offline_remove_own_triggers (error) && pk_offline_remove_record (error);
	pk_offline_changed ();
	return ret;
}

/*
 * pk_offline_invalidate_all:
 * @error: A #GError or %NULL
 *
 * Unschedules whatever is scheduled, because the installed packages are not
 * the ones it was prepared for anymore, or because it can not be applied for
 * some other reason.
 *
 * Return value: %TRUE for success, else %FALSE and @error set
 **/
gboolean
pk_offline_invalidate_all (GError **error)
{
	gboolean ret;

	g_return_val_if_fail (error == NULL || *error == NULL, FALSE);

	ret = pk_offline_remove_own_triggers (error) && pk_offline_remove_record (error);
	pk_offline_changed ();
	return ret;
}

/*
 * pk_offline_get_apply_mode:
 * @conf: the daemon configuration
 * @kind: what is to be scheduled
 *
 * Return value: how systemd should enter update mode for what we register
 **/
PkOfflineApplyMode
pk_offline_get_apply_mode (GKeyFile *conf, PkOfflineKind kind)
{
	gboolean is_upgrade = kind == PK_OFFLINE_KIND_UPGRADE;
	const gchar *key = is_upgrade ? "OfflineUpgradeApplyMode" : "OfflineUpdateApplyMode";
	g_autofree gchar *value = g_key_file_get_string (conf, "Daemon", key, NULL);

	if (g_strcmp0 (value, "soft-reboot") == 0)
		return PK_OFFLINE_APPLY_MODE_SOFT_REBOOT;
	if (g_strcmp0 (value, "full-reboot") == 0)
		return PK_OFFLINE_APPLY_MODE_FULL_REBOOT;
	if (value != NULL)
		g_warning ("ignoring invalid value '%s' of %s", value, key);

	/* a new release of the system should not be installed on the old kernel */
	return is_upgrade ? PK_OFFLINE_APPLY_MODE_FULL_REBOOT : PK_OFFLINE_APPLY_MODE_SOFT_REBOOT;
}

/**
 * pk_offline_has_changed_packages:
 *
 * Check whether the backend has told us about changed packages, which may also
 * be the case if the transaction failed later.
 */
static gboolean
pk_offline_has_changed_packages (PkResults *results)
{
	g_autoptr(GPtrArray) packages = pk_results_get_package_array (results);

	for (guint i = 0; i < packages->len; i++) {
		switch (pk_package_get_info (g_ptr_array_index (packages, i))) {
		case PK_INFO_ENUM_INSTALLING:
		case PK_INFO_ENUM_UPDATING:
		case PK_INFO_ENUM_REINSTALLING:
		case PK_INFO_ENUM_DOWNGRADING:
		case PK_INFO_ENUM_REMOVING:
		case PK_INFO_ENUM_OBSOLETING:
		case PK_INFO_ENUM_CLEANUP:
			return TRUE;
		default:
			break;
		}
	}
	return FALSE;
}

/*
 * pk_offline_handle_transaction:
 * @role: the role of the transaction
 * @transaction_flags: the flags it was run with
 * @results: the results of the transaction
 *
 * Unschedules what was to be applied offline if the transaction has changed the
 * system. To be called for every transaction that has finished, unless it was
 * only simulated.
 *
 * Refreshing the cache is not handled here, as we do not know whether that
 * brought anything new. The backend does, and has to tell us with
 * pk_backend_invalidate_offline().
 **/
void
pk_offline_handle_transaction (PkRoleEnum role, PkBitfield transaction_flags, PkResults *results)
{
	gboolean ret = TRUE;
	gboolean success = pk_results_get_exit_code (results) == PK_EXIT_ENUM_SUCCESS;
	g_autoptr(GError) error = NULL;

	/* these transactions don't modify the system yet, or will in future and are handled separately */
	if (pk_bitfield_contain (transaction_flags, PK_TRANSACTION_FLAG_ENUM_ONLY_DOWNLOAD) ||
	    pk_bitfield_contain (transaction_flags, PK_TRANSACTION_FLAG_ENUM_SCHEDULE_OFFLINE))
		return;

	switch (role) {
	case PK_ROLE_ENUM_GET_UPDATES: {
		/* if there are no updates then the scheduled one is of no use, and
		 * the UI should not offer update & reboot */
		g_autoptr(GPtrArray) updates = pk_results_get_package_array (results);
		if (success && updates->len == 0)
			ret = pk_offline_invalidate (PK_OFFLINE_KIND_UPDATE, &error);
		break;
	}
	case PK_ROLE_ENUM_REPO_SET_DATA:
	case PK_ROLE_ENUM_REPO_ENABLE:
	case PK_ROLE_ENUM_REPO_REMOVE:
	case PK_ROLE_ENUM_INSTALL_FILES:
	case PK_ROLE_ENUM_INSTALL_PACKAGES:
	case PK_ROLE_ENUM_REMOVE_PACKAGES:
	case PK_ROLE_ENUM_REPAIR_SYSTEM:
	case PK_ROLE_ENUM_UPDATE_PACKAGES:
	case PK_ROLE_ENUM_UPGRADE_SYSTEM:
		if (success || pk_offline_has_changed_packages (results))
			ret = pk_offline_invalidate_all (&error);
		break;
	default:
		break;
	}
	if (!ret)
		g_warning ("failed to unschedule the offline update: %s", error->message);
}

/*
 * pk_offline_clear_results:
 * @error: A #GError or %NULL
 *
 * Deletes the results of the last offline operation, which may be success or
 * failure. If there are none then this method returns success.
 *
 * Return value: %TRUE for success, else %FALSE and @error set
 **/
gboolean
pk_offline_clear_results (GError **error)
{
	gboolean ret;

	g_return_val_if_fail (error == NULL || *error == NULL, FALSE);

	ret = pk_offline_delete_file (pk_offline_get_results_filename (), error);
	pk_offline_changed ();
	return ret;
}

/*
 * pk_offline_expire_results:
 * @error: A #GError or %NULL
 *
 * Deletes the results of the last offline update if they are old. Not every
 * client clears them, and at some point nobody is interested anymore.
 *
 * The daemon calls this when it starts. The first start after the update boot
 * only records that the system came up again, which also sets the time of the
 * file. We count from there, as the system may have been off for a while.
 *
 * Return value: %TRUE for success, else %FALSE and @error set
 **/
gboolean
pk_offline_expire_results (GError **error)
{
	const gchar *filename = pk_offline_get_results_filename ();
	gint64 age;
	GStatBuf st;
	g_autoptr(GError) error_local = NULL;
	g_autoptr(GKeyFile) keyfile = NULL;

	g_return_val_if_fail (error == NULL || *error == NULL, FALSE);

	/* we were started to apply the update; a registered one may end with a
	 * soft-reboot, and only the file of systemd is gone for sure after that */
	if (g_file_test (pk_offline_get_running_filename (), G_FILE_TEST_EXISTS) ||
	    g_file_test (pk_offline_get_systemd_state_filename (), G_FILE_TEST_EXISTS))
		return TRUE;

	keyfile = pk_offline_load_key_file (filename, &error_local);
	if (keyfile == NULL) {
		if (g_error_matches (error_local, PK_OFFLINE_ERROR, PK_OFFLINE_ERROR_NO_DATA))
			return TRUE;
		g_propagate_error (error, g_steal_pointer (&error_local));
		return FALSE;
	}
	if (g_stat (filename, &st) != 0) {
		g_set_error (error,
			     PK_OFFLINE_ERROR,
			     PK_OFFLINE_ERROR_FAILED,
			     "failed to stat %s: %s",
			     filename,
			     g_strerror (errno));
		return FALSE;
	}

	/* start over if the file is from the future, the clock was wrong then */
	age = g_get_real_time () / G_USEC_PER_SEC - (gint64) st.st_mtime;
	if (age >= 0 &&
	    g_key_file_get_boolean (keyfile, PK_OFFLINE_RESULTS_GROUP, "RebootSuccess", NULL)) {
		if (age < PK_OFFLINE_RESULTS_MAX_AGE)
			return TRUE;
		g_debug ("dropping old offline update results");
		return pk_offline_clear_results (error);
	}

	g_key_file_set_boolean (keyfile, PK_OFFLINE_RESULTS_GROUP, "RebootSuccess", TRUE);
	if (!g_key_file_save_to_file (keyfile, filename, &error_local)) {
		g_set_error (error,
			     PK_OFFLINE_ERROR,
			     PK_OFFLINE_ERROR_FAILED,
			     "failed to write file: %s",
			     error_local->message);
		return FALSE;
	}
	return TRUE;
}

/*
 * pk_offline_scheduled_to_variant:
 *
 * Returns: (transfer full): the value of the Scheduled D-Bus property, an empty
 * dictionary if nothing is scheduled.
 **/
GVariant *
pk_offline_scheduled_to_variant (void)
{
	GVariantDict dict;
	PkOfflineKind kind;
	PkOfflineAction action;
	PkBitfield transaction_flags;
	gboolean triggered;
	g_autofree gchar *upgrade_id = NULL;
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) package_ids = NULL;

	g_variant_dict_init (&dict, NULL);
	if (pk_offline_get_scheduled (&kind, &triggered, &action, &transaction_flags, &error) &&
	    pk_offline_get_pending (&package_ids, &upgrade_id, NULL, &error)) {
		g_variant_dict_insert (&dict, "kind", "u", (guint32) kind);
		if (kind == PK_OFFLINE_KIND_UPDATE)
			g_variant_dict_insert (&dict, "package-ids", "^as", package_ids);
		else
			g_variant_dict_insert (&dict, "upgrade-id", "s", upgrade_id);
		g_variant_dict_insert (&dict,
				       "transaction-flags",
				       "t",
				       (guint64) transaction_flags);
		g_variant_dict_insert (&dict, "triggered", "b", triggered);
		if (triggered)
			g_variant_dict_insert (&dict, "action", "u", (guint32) action);
	} else if (!g_error_matches (error, PK_OFFLINE_ERROR, PK_OFFLINE_ERROR_NO_DATA)) {
		g_debug ("ignoring the scheduled offline update: %s", error->message);
	}
	return g_variant_ref_sink (g_variant_dict_end (&dict));
}

/*
 * pk_offline_results_to_variant:
 *
 * Returns: (transfer full): the value of the Results D-Bus property, an empty
 * dictionary if there are none.
 **/
GVariant *
pk_offline_results_to_variant (void)
{
	gboolean success;
	guint64 time_finished;
	GVariantBuilder ids_builder;
	GVariantDict dict;
	g_autofree gchar *role = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GKeyFile) keyfile = NULL;
	g_auto(GStrv) package_ids = NULL;

	g_variant_dict_init (&dict, NULL);
	keyfile = pk_offline_load_key_file (pk_offline_get_results_filename (), &error);
	if (keyfile == NULL) {
		if (!g_error_matches (error, PK_OFFLINE_ERROR, PK_OFFLINE_ERROR_NO_DATA))
			g_debug ("ignoring the offline update results: %s", error->message);
		return g_variant_ref_sink (g_variant_dict_end (&dict));
	}

	success = g_key_file_get_boolean (keyfile, PK_OFFLINE_RESULTS_GROUP, "Success", NULL);
	g_variant_dict_insert (&dict, "success", "b", success);
	time_finished = g_key_file_get_uint64 (keyfile,
					       PK_OFFLINE_RESULTS_GROUP,
					       "TimeFinished",
					       NULL);
	if (time_finished > 0)
		g_variant_dict_insert (&dict, "time-finished", "t", time_finished);

	role = g_key_file_get_string (keyfile, PK_OFFLINE_RESULTS_GROUP, "Role", NULL);
	switch (pk_role_enum_from_string (role)) {
	case PK_ROLE_ENUM_UPDATE_PACKAGES:
		g_variant_dict_insert (&dict, "kind", "u", (guint32) PK_OFFLINE_KIND_UPDATE);
		break;
	case PK_ROLE_ENUM_UPGRADE_SYSTEM:
		g_variant_dict_insert (&dict, "kind", "u", (guint32) PK_OFFLINE_KIND_UPGRADE);
		break;
	default:
		break;
	}

	g_variant_builder_init (&ids_builder, G_VARIANT_TYPE_STRING_ARRAY);
	package_ids = g_key_file_get_string_list (keyfile,
						  PK_OFFLINE_RESULTS_GROUP,
						  "Packages",
						  NULL,
						  NULL);
	for (guint i = 0; package_ids != NULL && package_ids[i] != NULL; i++) {
		if (pk_package_id_check (package_ids[i]))
			g_variant_builder_add (&ids_builder, "s", package_ids[i]);
	}
	g_variant_dict_insert_value (&dict, "package-ids", g_variant_builder_end (&ids_builder));

	if (!success) {
		g_autofree gchar *code = NULL;
		g_autofree gchar *details = NULL;

		code = g_key_file_get_string (keyfile, PK_OFFLINE_RESULTS_GROUP, "ErrorCode", NULL);
		details = g_key_file_get_string (keyfile,
						 PK_OFFLINE_RESULTS_GROUP,
						 "ErrorDetails",
						 NULL);
		g_variant_dict_insert (&dict,
				       "error-code",
				       "u",
				       (guint32) pk_error_enum_from_string (code));
		g_variant_dict_insert (&dict, "error-details", "s", details != NULL ? details : "");
	}
	return g_variant_ref_sink (g_variant_dict_end (&dict));
}
