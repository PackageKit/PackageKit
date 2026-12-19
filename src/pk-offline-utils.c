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

/* the group name in the files with what is prepared */
#define PK_OFFLINE_PREPARED_GROUP "update"

/* how long results are kept if nobody clears them, in seconds */
#define PK_OFFLINE_RESULTS_MAX_AGE (24 * 60 * 60)

typedef enum {
	PK_OFFLINE_FILE_PREPARED,
	PK_OFFLINE_FILE_PREPARED_UPGRADE,
	PK_OFFLINE_FILE_SCHEDULE,
	PK_OFFLINE_FILE_TRIGGER,
	PK_OFFLINE_FILE_TRIGGER_TOPLEVEL,
	PK_OFFLINE_FILE_RESULTS,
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
	[PK_OFFLINE_FILE_PREPARED]	   = "/var/lib/packagekit/prepared-update",
	[PK_OFFLINE_FILE_PREPARED_UPGRADE] = "/var/lib/packagekit/prepared-upgrade",
	[PK_OFFLINE_FILE_SCHEDULE]	   = "/var/lib/packagekit/offline-update",
	[PK_OFFLINE_FILE_TRIGGER]	   = "/etc/system-update",
	[PK_OFFLINE_FILE_TRIGGER_TOPLEVEL] = "/system-update",
	[PK_OFFLINE_FILE_RESULTS]	   = "/var/lib/packagekit/offline-update-results",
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
 * pk_offline_get_prepared_filename:
 *
 * Return value: the path of the file describing the prepared offline update
 **/
const gchar *
pk_offline_get_prepared_filename (void)
{
	return pk_offline_get_filename (PK_OFFLINE_FILE_PREPARED);
}

/*
 * pk_offline_get_prepared_upgrade_filename:
 *
 * Return value: the path of the file describing the prepared system upgrade
 **/
const gchar *
pk_offline_get_prepared_upgrade_filename (void)
{
	return pk_offline_get_filename (PK_OFFLINE_FILE_PREPARED_UPGRADE);
}

/*
 * pk_offline_get_trigger_filename:
 *
 * Return value: the path of the symlink that makes systemd boot into the
 * offline update target
 **/
const gchar *
pk_offline_get_trigger_filename (void)
{
	return pk_offline_get_filename (PK_OFFLINE_FILE_TRIGGER);
}

/*
 * pk_offline_get_trigger_toplevel_filename:
 *
 * Return value: the path of the other symlink systemd looks for. We never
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

/* whether the trigger at @filename is there and was set up by us */
static gboolean
pk_offline_trigger_is_ours (const gchar *filename)
{
	g_autofree gchar *target = g_file_read_link (filename, NULL);
	return g_strcmp0 (target, pk_offline_get_schedule_filename ()) == 0;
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
 * which case we leave the old trigger alone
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

/*
 * pk_offline_get_scheduled:
 * @kind: (out) (optional): what is scheduled
 * @legacy_trigger: (out) (optional): whether the next boot applies it
 * @action: (out) (optional): what to do after that, which is
 * %PK_OFFLINE_ACTION_UNKNOWN without a trigger
 * @allow_untrusted: (out) (optional): whether untrusted packages may be installed
 * @error: A #GError or %NULL
 *
 * Reads the record of what has been scheduled. If there is nothing scheduled,
 * %PK_OFFLINE_ERROR_NO_DATA is set.
 *
 * Return value: %TRUE for success, else %FALSE and @error set
 **/
gboolean
pk_offline_get_scheduled (PkOfflineKind *kind,
			  gboolean *legacy_trigger,
			  PkOfflineAction *action,
			  gboolean *allow_untrusted,
			  GError **error)
{
	gboolean allow_untrusted_tmp = FALSE;
	PkOfflineKind kind_tmp = PK_OFFLINE_KIND_UNKNOWN;
	PkOfflineAction action_tmp = PK_OFFLINE_ACTION_UNKNOWN;
	gboolean has_trigger;
	g_autofree gchar *data = NULL;
	g_auto(GStrv) lines = NULL;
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
		} else if (g_strcmp0 (lines[i], "ALLOW_UNTRUSTED=yes") == 0) {
			allow_untrusted_tmp = TRUE;
		}
	}

	has_trigger = pk_offline_has_trigger ();
	if (kind_tmp == PK_OFFLINE_KIND_UNKNOWN ||
	    (has_trigger && action_tmp != PK_OFFLINE_ACTION_REBOOT &&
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
	if (legacy_trigger != NULL)
		*legacy_trigger = has_trigger;
	if (action != NULL)
		*action = has_trigger ? action_tmp : PK_OFFLINE_ACTION_UNKNOWN;
	if (allow_untrusted != NULL)
		*allow_untrusted = allow_untrusted_tmp;
	return TRUE;
}

static gboolean
pk_offline_do_schedule (PkOfflineKind kind,
			gboolean legacy_trigger,
			PkOfflineAction action,
			gboolean allow_untrusted,
			PkOfflineApplyMode apply_mode,
			GError **error)
{
	const gchar *apply_modes[] = { "soft-reboot", "full-reboot" };
	const gchar *filename = pk_offline_get_schedule_filename ();
	gboolean prepared;
	gboolean ret = TRUE;
	g_autofree gchar *data_old = NULL;
	g_autoptr(GError) error_local = NULL;
	g_autoptr(GString) data = NULL;

	/* a prepared file we can not read is as good as none */
	if (kind == PK_OFFLINE_KIND_UPDATE) {
		g_auto(GStrv) package_ids = pk_offline_get_prepared_ids (&error_local);
		prepared = package_ids != NULL;
	} else if (kind == PK_OFFLINE_KIND_UPGRADE) {
		g_autofree gchar *upgrade_id = pk_offline_get_prepared_upgrade_id (&error_local);
		prepared = upgrade_id != NULL;
	} else {
		g_set_error (error,
			     PK_OFFLINE_ERROR,
			     PK_OFFLINE_ERROR_INVALID_VALUE,
			     "Failed to schedule invalid kind %i",
			     kind);
		return FALSE;
	}
	if (legacy_trigger && action != PK_OFFLINE_ACTION_REBOOT &&
	    action != PK_OFFLINE_ACTION_POWER_OFF) {
		g_set_error (error,
			     PK_OFFLINE_ERROR,
			     PK_OFFLINE_ERROR_INVALID_VALUE,
			     "Failed to set invalid action %i",
			     action);
		return FALSE;
	}
	g_return_val_if_fail ((guint) apply_mode < G_N_ELEMENTS (apply_modes), FALSE);

	/* logind decides when it is applied and what happens afterwards */
	if (pk_offline_can_register ())
		legacy_trigger = FALSE;

	if (!prepared) {
		g_set_error (error,
			     PK_OFFLINE_ERROR,
			     PK_OFFLINE_ERROR_NO_DATA,
			     "Nothing prepared to schedule: %s",
			     error_local->message);
		return FALSE;
	}

	/* a trigger needs a record that has an action, so it has to go before
	 * we write one without */
	if (!legacy_trigger && !pk_offline_remove_own_triggers (error))
		return FALSE;

	/* systemd only accepts this file if nobody else can write to it, so do
	 * not depend on the umask */
	data = g_string_new ("# Offline update scheduled by PackageKit\n");
	g_string_append_printf (data, "KIND=%s\n", pk_offline_kind_to_string (kind));
	if (legacy_trigger)
		g_string_append_printf (data, "ACTION=%s\n", pk_offline_action_to_string (action));
	g_string_append_printf (data, "APPLY_MODE=%s\n", apply_modes[apply_mode]);
	if (allow_untrusted)
		g_string_append (data, "ALLOW_UNTRUSTED=yes\n");

	/* only write it if something has changed: if several tools have registered
	 * updates, systemd applies the one with the oldest file first */
	if ((!g_file_get_contents (filename, &data_old, NULL, NULL) ||
	     g_strcmp0 (data_old, data->str) != 0) &&
	    !g_file_set_contents_full (filename,
				       data->str,
				       data->len,
				       G_FILE_SET_CONTENTS_CONSISTENT,
				       0644,
				       &error_local)) {
		g_set_error (error,
			     PK_OFFLINE_ERROR,
			     PK_OFFLINE_ERROR_FAILED,
			     "Failed to write file: %s",
			     error_local->message);
		return FALSE;
	}

	/* create symlink for the systemd-system-update-generator, in place of
	 * any other trigger */
	if (!legacy_trigger) {
		ret = pk_offline_set_registered (TRUE, error);
	} else if (!pk_offline_remove_triggers (error)) {
		ret = FALSE;
	} else if (symlink (filename, pk_offline_get_trigger_filename ()) != 0) {
		g_set_error (error,
			     PK_OFFLINE_ERROR,
			     PK_OFFLINE_ERROR_FAILED,
			     "Failed to create symlink %s: %s",
			     pk_offline_get_trigger_filename (),
			     g_strerror (errno));
		ret = FALSE;
	}

	/* the caller is told that this failed, so do not leave half of it */
	if (!ret) {
		pk_offline_remove_own_triggers (NULL);
		pk_offline_set_registered (FALSE, NULL);
		g_unlink (filename);
	}
	return ret;
}

/*
 * pk_offline_schedule:
 * @kind: what to schedule, it has to be prepared already
 * @legacy_trigger: whether to make the next boot apply it
 * @action: what to do after it has been applied, only used with @legacy_trigger
 * @allow_untrusted: whether the offline update helper may install packages that
 * are not trusted. The caller has to be authorized for that.
 * @apply_mode: how systemd should enter update mode for a registered update
 * @error: A #GError or %NULL
 *
 * Records the prepared update or system upgrade as scheduled, in place of
 * whatever was scheduled before.
 *
 * If systemd applies registered updates, the record is registered there and
 * @legacy_trigger is ignored. Otherwise, with @legacy_trigger this also sets up
 * the trigger for systemd, which replaces the one of any other update tool.
 * Without it, a trigger we have set up earlier is removed again.
 *
 * Return value: %TRUE for success, else %FALSE and @error set
 **/
gboolean
pk_offline_schedule (PkOfflineKind kind,
		     gboolean legacy_trigger,
		     PkOfflineAction action,
		     gboolean allow_untrusted,
		     PkOfflineApplyMode apply_mode,
		     GError **error)
{
	gboolean ret;

	g_return_val_if_fail (error == NULL || *error == NULL, FALSE);

	ret = pk_offline_do_schedule (kind,
				      legacy_trigger,
				      action,
				      allow_untrusted,
				      apply_mode,
				      error);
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
	      pk_offline_set_registered (FALSE, error) &&
	      pk_offline_delete_file (pk_offline_get_schedule_filename (), error);
	pk_offline_changed ();
	return ret;
}

/* makes sure that @kind is not scheduled, what is scheduled of the other kind
 * stays that way */
static gboolean
pk_offline_unschedule (PkOfflineKind kind, GError **error)
{
	PkOfflineKind kind_scheduled;

	/* nobody can apply a damaged record, so that one may go as well */
	if (pk_offline_get_scheduled (&kind_scheduled, NULL, NULL, NULL, NULL) &&
	    kind_scheduled != kind)
		return TRUE;

	/* this happens without anybody asking for it, so unlike cancelling it
	 * leaves the trigger of another update tool alone */
	return pk_offline_remove_own_triggers (error) && pk_offline_set_registered (FALSE, error) &&
	       pk_offline_delete_file (pk_offline_get_schedule_filename (), error);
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

	return pk_offline_delete_file (pk_offline_get_schedule_filename (), error);
}

/*
 * pk_offline_invalidate:
 * @kind: what is outdated
 * @error: A #GError or %NULL
 *
 * Drops the prepared update or system upgrade, and unschedules it. This is
 * normally done when the package cache has been refreshed, or when packages have
 * been changed in the meantime.
 *
 * Return value: %TRUE for success, else %FALSE and @error set
 **/
gboolean
pk_offline_invalidate (PkOfflineKind kind, GError **error)
{
	const gchar *filename;
	gboolean ret;

	g_return_val_if_fail (kind == PK_OFFLINE_KIND_UPDATE || kind == PK_OFFLINE_KIND_UPGRADE,
			      FALSE);
	g_return_val_if_fail (error == NULL || *error == NULL, FALSE);

	filename = kind == PK_OFFLINE_KIND_UPGRADE ? pk_offline_get_prepared_upgrade_filename ()
						   : pk_offline_get_prepared_filename ();
	ret = pk_offline_unschedule (kind, error) && pk_offline_delete_file (filename, error);
	pk_offline_changed ();
	return ret;
}

/*
 * pk_offline_invalidate_all:
 * @error: A #GError or %NULL
 *
 * Drops and unschedules everything that is prepared, because the installed
 * packages are not the ones it was prepared for anymore.
 *
 * Return value: %TRUE for success, else %FALSE and @error set
 **/
gboolean
pk_offline_invalidate_all (GError **error)
{
	return pk_offline_invalidate (PK_OFFLINE_KIND_UPDATE, error) &&
	       pk_offline_invalidate (PK_OFFLINE_KIND_UPGRADE, error);
}

/* loads one of our key files, a missing one is PK_OFFLINE_ERROR_NO_DATA */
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

/*
 * pk_offline_get_prepared_data:
 * @kind: %PK_OFFLINE_KIND_UPDATE or %PK_OFFLINE_KIND_UPGRADE
 *
 * Return value: (transfer full) (nullable): everything we know about what is
 * prepared, to tell whether it has been replaced in the meantime, or %NULL if
 * nothing is prepared
 **/
gchar *
pk_offline_get_prepared_data (PkOfflineKind kind)
{
	const gchar *filename = kind == PK_OFFLINE_KIND_UPGRADE
				    ? pk_offline_get_prepared_upgrade_filename ()
				    : pk_offline_get_prepared_filename ();
	gchar *data = NULL;

	if (!g_file_get_contents (filename, &data, NULL, NULL))
		return NULL;
	return data;
}

/* whether both have the same package IDs, in any order */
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

/*
 * pk_offline_set_prepared_ids:
 * @package_ids: Array of package-ids
 * @error: A #GError or %NULL
 *
 * Saves the package-ids of an update that is ready to be applied offline.
 *
 * If an update with other packages is scheduled it gets unscheduled, as nobody
 * has agreed to apply this one.
 *
 * Return value: %TRUE for success, else %FALSE and @error set
 **/
gboolean
pk_offline_set_prepared_ids (gchar **package_ids, GError **error)
{
	gboolean ret;
	g_autoptr(GKeyFile) keyfile = NULL;
	g_auto(GStrv) package_ids_old = NULL;

	g_return_val_if_fail (error == NULL || *error == NULL, FALSE);

	package_ids_old = pk_offline_get_prepared_ids (NULL);
	if (package_ids_old != NULL && pk_offline_same_package_ids (package_ids_old, package_ids))
		return TRUE;

	/* do this first, so there is no time at which the wrong one is scheduled */
	if (!pk_offline_unschedule (PK_OFFLINE_KIND_UPDATE, error)) {
		pk_offline_changed ();
		return FALSE;
	}

	keyfile = g_key_file_new ();
	g_key_file_set_list_separator (keyfile, ',');
	g_key_file_set_string_list (keyfile,
				    PK_OFFLINE_PREPARED_GROUP,
				    "prepared_ids",
				    (const gchar **) package_ids,
				    g_strv_length (package_ids));
	ret = g_key_file_save_to_file (keyfile, pk_offline_get_prepared_filename (), error);
	pk_offline_changed ();
	return ret;
}

/*
 * pk_offline_get_prepared_ids:
 * @error: A #GError or %NULL
 *
 * Gets the package-ids of the update that is ready to be applied offline. If
 * there is none, %PK_OFFLINE_ERROR_NO_DATA is set.
 *
 * Return value: (transfer full): array of package-ids, or %NULL and @error set
 **/
gchar **
pk_offline_get_prepared_ids (GError **error)
{
	const gchar *filename = pk_offline_get_prepared_filename ();
	g_autoptr(GKeyFile) keyfile = NULL;
	g_auto(GStrv) package_ids = NULL;

	g_return_val_if_fail (error == NULL || *error == NULL, NULL);

	keyfile = pk_offline_load_key_file (filename, error);
	if (keyfile == NULL)
		return NULL;
	package_ids = g_key_file_get_string_list (keyfile,
						  PK_OFFLINE_PREPARED_GROUP,
						  "prepared_ids",
						  NULL,
						  NULL);

	/* the file may be damaged, and these end up on the bus */
	for (guint i = 0; package_ids != NULL && package_ids[i] != NULL; i++) {
		if (!pk_package_id_check (package_ids[i]))
			g_clear_pointer (&package_ids, g_strfreev);
	}
	if (package_ids == NULL || package_ids[0] == NULL) {
		g_set_error (error,
			     PK_OFFLINE_ERROR,
			     PK_OFFLINE_ERROR_INVALID_VALUE,
			     "No valid package IDs in %s",
			     filename);
		return NULL;
	}
	return g_steal_pointer (&package_ids);
}

/*
 * pk_offline_set_prepared_upgrade_id:
 * @upgrade_id: The upgrade ID to pass to UpgradeSystem
 * @error: A #GError or %NULL
 *
 * Saves the ID of a system upgrade that is ready to be applied offline.
 *
 * If another system upgrade is scheduled it gets unscheduled, as nobody has agreed
 * to apply this one.
 *
 * Return value: %TRUE for success, else %FALSE and @error set
 **/
gboolean
pk_offline_set_prepared_upgrade_id (const gchar *upgrade_id, GError **error)
{
	gboolean ret;
	g_autofree gchar *upgrade_id_old = NULL;
	g_autoptr(GKeyFile) keyfile = NULL;

	g_return_val_if_fail (error == NULL || *error == NULL, FALSE);

	upgrade_id_old = pk_offline_get_prepared_upgrade_id (NULL);
	if (g_strcmp0 (upgrade_id_old, upgrade_id) == 0)
		return TRUE;

	/* as above, never have the wrong one scheduled */
	if (!pk_offline_unschedule (PK_OFFLINE_KIND_UPGRADE, error)) {
		pk_offline_changed ();
		return FALSE;
	}

	keyfile = g_key_file_new ();
	g_key_file_set_string (keyfile, PK_OFFLINE_PREPARED_GROUP, "releasever", upgrade_id);
	ret = g_key_file_save_to_file (keyfile, pk_offline_get_prepared_upgrade_filename (), error);
	pk_offline_changed ();
	return ret;
}

/*
 * pk_offline_get_prepared_upgrade_id:
 * @error: A #GError or %NULL
 *
 * Gets the ID of the system upgrade that is ready to be applied offline. If
 * there is none, %PK_OFFLINE_ERROR_NO_DATA is set.
 *
 * Return value: (transfer full): the upgrade ID, or %NULL and @error set
 **/
gchar *
pk_offline_get_prepared_upgrade_id (GError **error)
{
	const gchar *filename = pk_offline_get_prepared_upgrade_filename ();
	gchar *upgrade_id;
	g_autoptr(GKeyFile) keyfile = NULL;

	g_return_val_if_fail (error == NULL || *error == NULL, NULL);

	keyfile = pk_offline_load_key_file (filename, error);
	if (keyfile == NULL)
		return NULL;
	upgrade_id = g_key_file_get_string (keyfile, PK_OFFLINE_PREPARED_GROUP, "releasever", NULL);
	if (upgrade_id == NULL) {
		g_set_error (error,
			     PK_OFFLINE_ERROR,
			     PK_OFFLINE_ERROR_INVALID_VALUE,
			     "No valid upgrade ID in %s",
			     filename);
	}
	return upgrade_id;
}

/* whether the backend has told us about a package that it changed, which may also
 * be the case if the transaction failed later */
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
 * @package_ids: (nullable): the packages it was run on, if any
 * @upgrade_id: (nullable): the system upgrade it was run for, if any
 * @results: the results of the transaction
 *
 * Remembers what a transaction has prepared to be applied offline, or drops what
 * is prepared if the transaction has changed the system. To be called for every
 * transaction that has finished, unless it was only simulated.
 *
 * Refreshing the cache is not handled here, as we do not know whether that
 * brought anything new. The backend does, and has to tell us with
 * pk_backend_invalidate_offline().
 **/
void
pk_offline_handle_transaction (PkRoleEnum role,
			       PkBitfield transaction_flags,
			       gchar **package_ids,
			       const gchar *upgrade_id,
			       PkResults *results)
{
	gboolean ret = TRUE;
	gboolean success = pk_results_get_exit_code (results) == PK_EXIT_ENUM_SUCCESS;
	g_autoptr(GError) error = NULL;

	/* this changes nothing but what is prepared */
	if (pk_bitfield_contain (transaction_flags, PK_TRANSACTION_FLAG_ENUM_ONLY_DOWNLOAD)) {
		if (success && role == PK_ROLE_ENUM_UPDATE_PACKAGES)
			ret = pk_offline_set_prepared_ids (package_ids, &error);
		else if (success && role == PK_ROLE_ENUM_UPGRADE_SYSTEM)
			ret = pk_offline_set_prepared_upgrade_id (upgrade_id, &error);
		if (!ret)
			g_warning ("failed to write what was prepared: %s", error->message);
		return;
	}

	switch (role) {
	case PK_ROLE_ENUM_GET_UPDATES: {
		/* if there are no updates then drop the prepared one, so the UI
		 * doesn't display update & reboot */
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
		g_warning ("failed to drop prepared offline update: %s", error->message);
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
 * pk_offline_prepared_update_to_variant:
 *
 * Returns: (transfer full): the value of the PreparedUpdate D-Bus property, an
 * empty dictionary if no update is prepared.
 **/
GVariant *
pk_offline_prepared_update_to_variant (void)
{
	GVariantDict dict;
	g_auto(GStrv) package_ids = NULL;
	g_autoptr(GError) error = NULL;

	g_variant_dict_init (&dict, NULL);
	package_ids = pk_offline_get_prepared_ids (&error);
	if (package_ids != NULL)
		g_variant_dict_insert (&dict, "package-ids", "^as", package_ids);
	else if (!g_error_matches (error, PK_OFFLINE_ERROR, PK_OFFLINE_ERROR_NO_DATA))
		g_debug ("ignoring the prepared offline update: %s", error->message);
	return g_variant_ref_sink (g_variant_dict_end (&dict));
}

/*
 * pk_offline_prepared_upgrade_to_variant:
 *
 * Returns: (transfer full): the value of the PreparedUpgrade D-Bus property, an
 * empty dictionary if no system upgrade is prepared.
 **/
GVariant *
pk_offline_prepared_upgrade_to_variant (void)
{
	GVariantDict dict;
	g_autofree gchar *upgrade_id = NULL;
	g_autoptr(GError) error = NULL;

	g_variant_dict_init (&dict, NULL);
	upgrade_id = pk_offline_get_prepared_upgrade_id (&error);
	if (upgrade_id != NULL)
		g_variant_dict_insert (&dict, "upgrade-id", "s", upgrade_id);
	else if (!g_error_matches (error, PK_OFFLINE_ERROR, PK_OFFLINE_ERROR_NO_DATA))
		g_debug ("ignoring the prepared offline system upgrade: %s", error->message);
	return g_variant_ref_sink (g_variant_dict_end (&dict));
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
	gboolean allow_untrusted;
	gboolean legacy_trigger;
	g_autoptr(GError) error = NULL;

	g_variant_dict_init (&dict, NULL);
	if (pk_offline_get_scheduled (&kind, &legacy_trigger, &action, &allow_untrusted, &error)) {
		g_variant_dict_insert (&dict, "kind", "u", (guint32) kind);
		g_variant_dict_insert (&dict, "legacy-trigger", "b", legacy_trigger);
		g_variant_dict_insert (&dict, "allow-untrusted", "b", allow_untrusted);
		if (legacy_trigger)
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

/*
 * pk_offline_parse_schedule_options:
 * @options: the options of a Schedule D-Bus call, as a vardict
 * @legacy_trigger: (out): whether the next boot should apply the update
 * @action: (out): what to do once it is applied
 * @allow_untrusted: (out): whether untrusted packages may be installed
 * @error: A #GError or %NULL
 *
 * Gets the options out of a dictionary. What we do not know is ignored, so newer
 * clients keep working.
 *
 * Return value: %TRUE for success, else %FALSE and @error set
 **/
gboolean
pk_offline_parse_schedule_options (GVariant *options,
				   gboolean *legacy_trigger,
				   PkOfflineAction *action,
				   gboolean *allow_untrusted,
				   GError **error)
{
	GVariantIter iter;
	const gchar *key;
	GVariant *value;

	g_return_val_if_fail (error == NULL || *error == NULL, FALSE);

	*legacy_trigger = FALSE;
	*action = PK_OFFLINE_ACTION_REBOOT;
	*allow_untrusted = FALSE;

	g_variant_iter_init (&iter, options);
	while (g_variant_iter_next (&iter, "{&sv}", &key, &value)) {
		g_autoptr(GVariant) value_owned = value;
		const GVariantType *type;
		guint32 action_value;

		if (g_strcmp0 (key, "legacy-trigger") == 0 ||
		    g_strcmp0 (key, "allow-untrusted") == 0)
			type = G_VARIANT_TYPE_BOOLEAN;
		else if (g_strcmp0 (key, "action") == 0)
			type = G_VARIANT_TYPE_UINT32;
		else
			continue;

		if (!g_variant_is_of_type (value, type)) {
			g_set_error (error,
				     PK_OFFLINE_ERROR,
				     PK_OFFLINE_ERROR_INVALID_VALUE,
				     "option '%s' expects type '%.*s', not '%s'",
				     key,
				     (gint) g_variant_type_get_string_length (type),
				     g_variant_type_peek_string (type),
				     g_variant_get_type_string (value));
			return FALSE;
		}
		if (g_strcmp0 (key, "legacy-trigger") == 0) {
			*legacy_trigger = g_variant_get_boolean (value);
			continue;
		}
		if (g_strcmp0 (key, "allow-untrusted") == 0) {
			*allow_untrusted = g_variant_get_boolean (value);
			continue;
		}
		action_value = g_variant_get_uint32 (value);
		if (action_value == PK_OFFLINE_ACTION_UNKNOWN ||
		    action_value >= PK_OFFLINE_ACTION_LAST) {
			g_set_error (error,
				     PK_OFFLINE_ERROR,
				     PK_OFFLINE_ERROR_INVALID_VALUE,
				     "action %u unsupported",
				     action_value);
			return FALSE;
		}
		*action = action_value;
	}
	return TRUE;
}
