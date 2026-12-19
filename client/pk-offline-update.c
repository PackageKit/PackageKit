/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 *
 * Copyright (C) 2012 Richard Hughes <richard@hughsie.com>
 * Copyright (C) 2026 Matthias Klumpp <matthias@tenstral.net>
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

#include "config.h"

#include <glib.h>
#include <glib-unix.h>
#include <glib/gi18n.h>
#include <glib/gstdio.h>
#include <gio/gio.h>
#include <locale.h>
#include <packagekit.h>
#include <packagekit-private.h>
#include <stdlib.h>
#include <unistd.h>
#ifdef HAVE_SYSTEMD_SD_JOURNAL_H
#include <systemd/sd-journal.h>
#else
#define LOG_INFO    STDERR_FILENO
#define LOG_WARNING STDERR_FILENO
static int
sd_journal_print (int fd, const char *format, ...)
{
	va_list ap;
	int ret;

	va_start (ap, format);
	ret = vdprintf (fd, format, ap);
	va_end (ap);
	dprintf (fd, "\n");
	return (ret);
}
#endif

#include "pk-offline-utils.h"

static void
pk_offline_update_set_plymouth_msg (const gchar *msg)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *cmdargv = NULL;
	g_autofree gchar *cmdline = NULL;

	/* allow testing without sending commands to plymouth */
	if (g_getenv ("PK_OFFLINE_UPDATE_TEST") != NULL)
		return;
	cmdargv = g_find_program_in_path ("plymouth");
	if (cmdargv == NULL)
		return;
	cmdline = g_strdup_printf ("plymouth display-message --text=\"%s\"", msg);
	if (!g_spawn_command_line_async (cmdline, &error)) {
		sd_journal_print (LOG_WARNING,
				  "failed to display message on splash: %s",
				  error->message);
	} else {
		sd_journal_print (LOG_INFO, "sent msg to plymouth '%s'", msg);
	}
}

static void
pk_offline_update_set_plymouth_mode (const gchar *mode)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *cmdargv = NULL;
	g_autofree gchar *cmdline = NULL;

	/* allow testing without sending commands to plymouth */
	if (g_getenv ("PK_OFFLINE_UPDATE_TEST") != NULL)
		return;
	cmdargv = g_find_program_in_path ("plymouth");
	if (cmdargv == NULL)
		return;
	cmdline = g_strdup_printf ("plymouth change-mode --%s", mode);
	if (!g_spawn_command_line_async (cmdline, &error)) {
		sd_journal_print (LOG_WARNING,
				  "failed to change mode for splash: %s",
				  error->message);
	} else {
		sd_journal_print (LOG_INFO, "sent mode to plymouth '%s'", mode);
	}
}

static void
pk_offline_update_set_plymouth_percentage (guint percentage)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *cmdargv = NULL;
	g_autofree gchar *cmdline = NULL;

	/* allow testing without sending commands to plymouth */
	if (g_getenv ("PK_OFFLINE_UPDATE_TEST") != NULL)
		return;
	cmdargv = g_find_program_in_path ("plymouth");
	if (cmdargv == NULL)
		return;
	cmdline = g_strdup_printf ("plymouth system-update --progress=%i", percentage);
	if (!g_spawn_command_line_async (cmdline, &error)) {
		sd_journal_print (LOG_WARNING,
				  "failed to set percentage for splash: %s",
				  error->message);
	}
}

static void
pk_offline_update_progress_cb (PkProgress *progress, PkProgressType type, gpointer user_data)
{
	PkInfoEnum info;
	PkProgressBar *progressbar = PK_PROGRESS_BAR (user_data);
	PkRoleEnum role;
	PkStatusEnum status;
	gint percentage;
	g_autofree gchar *msg = NULL;
	g_autofree gchar *tmp_perc = NULL;
	g_autoptr(PkPackage) pkg = NULL;

	switch (type) {
	case PK_PROGRESS_TYPE_ROLE:
		sd_journal_print (LOG_INFO, "assigned role");
		pk_progress_bar_start (progressbar, "Updating system");
		break;
	case PK_PROGRESS_TYPE_PACKAGE:
		g_object_get (progress, "package", &pkg, NULL);
		info = pk_package_get_info (pkg);
		if (info == PK_INFO_ENUM_UPDATING) {
			msg = g_strdup_printf ("Updating %s", pk_package_get_name (pkg));
			pk_progress_bar_start (progressbar, msg);
		} else if (info == PK_INFO_ENUM_INSTALLING) {
			msg = g_strdup_printf ("Installing %s", pk_package_get_name (pkg));
			pk_progress_bar_start (progressbar, msg);
		} else if (info == PK_INFO_ENUM_REMOVING) {
			msg = g_strdup_printf ("Removing %s", pk_package_get_name (pkg));
			pk_progress_bar_start (progressbar, msg);
		}
		sd_journal_print (LOG_INFO,
				  "package %s\t%s-%s.%s (%s)",
				  pk_info_enum_to_string (info),
				  pk_package_get_name (pkg),
				  pk_package_get_version (pkg),
				  pk_package_get_arch (pkg),
				  pk_package_get_origin (pkg));
		break;
	case PK_PROGRESS_TYPE_PERCENTAGE:
		g_object_get (progress, "percentage", &percentage, NULL);
		if (percentage < 0)
			return;
		sd_journal_print (LOG_INFO, "percentage %i%%", percentage);

		/* TRANSLATORS: this is a percentage value we use in messages, e.g. "90%" */
		tmp_perc = g_strdup_printf (_("%i%%"), percentage);

		role = pk_progress_get_role (progress);
		if (role == PK_ROLE_ENUM_UPGRADE_SYSTEM) {
			/* TRANSLATORS: this is the message we send plymouth to
			 * advise of the new percentage completion when installing OS upgrades */
			msg = g_strdup_printf ("%s — %s", _("Installing System Upgrade"), tmp_perc);
		} else {
			/* TRANSLATORS: this is the message we send plymouth to
			 * advise of the new percentage completion when installing updates */
			msg = g_strdup_printf ("%s — %s", _("Installing Updates"), tmp_perc);
		}
		if (percentage > 10)
			pk_offline_update_set_plymouth_msg (msg);

		/* print on terminal */
		pk_progress_bar_set_percentage (progressbar, percentage);

		/* update plymouth */
		pk_offline_update_set_plymouth_percentage (percentage);
		break;
	case PK_PROGRESS_TYPE_STATUS:
		g_object_get (progress, "status", &status, NULL);
		sd_journal_print (LOG_INFO, "status %s", pk_status_enum_to_string (status));
	default:
		break;
	}
}

static int
pk_offline_update_reboot (void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GDBusConnection) connection = NULL;
	g_autoptr(GVariant) val = NULL;

	/* reboot using systemd */
	sd_journal_print (LOG_INFO, "rebooting");
	pk_offline_update_set_plymouth_mode ("reboot");

	/* TRANSLATORS: we've finished doing offline updates */
	pk_offline_update_set_plymouth_msg (_("Rebooting after installing updates…"));
	connection = g_bus_get_sync (G_BUS_TYPE_SYSTEM, NULL, &error);
	if (connection == NULL) {
		sd_journal_print (LOG_WARNING,
				  "Failed to get system bus connection: %s",
				  error->message);
		return EXIT_FAILURE;
	}
	val = g_dbus_connection_call_sync (
	    connection,
	    "org.freedesktop.systemd1",
	    "/org/freedesktop/systemd1",
	    "org.freedesktop.systemd1.Manager",
	    "StartUnit",
	    g_variant_new ("(ss)", "reboot.target", "replace-irreversibly"),
	    NULL,
	    G_DBUS_CALL_FLAGS_NONE,
	    -1,
	    NULL,
	    &error);
	if (val == NULL) {
		sd_journal_print (LOG_WARNING, "Failed to reboot: %s", error->message);
		return EXIT_FAILURE;
	}

	return EXIT_SUCCESS;
}

static int
pk_offline_update_power_off (void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GDBusConnection) connection = NULL;
	g_autoptr(GVariant) val = NULL;

	/* reboot using systemd */
	sd_journal_print (LOG_INFO, "shutting down");
	pk_offline_update_set_plymouth_mode ("shutdown");
	/* TRANSLATORS: we've finished doing offline updates */
	pk_offline_update_set_plymouth_msg (_("Shutting down after installing updates…"));
	connection = g_bus_get_sync (G_BUS_TYPE_SYSTEM, NULL, &error);
	if (connection == NULL) {
		sd_journal_print (LOG_WARNING,
				  "Failed to get system bus connection: %s",
				  error->message);
		return EXIT_FAILURE;
	}
	val = g_dbus_connection_call_sync (
	    connection,
	    "org.freedesktop.systemd1",
	    "/org/freedesktop/systemd1",
	    "org.freedesktop.systemd1.Manager",
	    "StartUnit",
	    g_variant_new ("(ss)", "poweroff.target", "replace-irreversibly"),
	    NULL,
	    G_DBUS_CALL_FLAGS_NONE,
	    -1,
	    NULL,
	    &error);
	if (val == NULL) {
		sd_journal_print (LOG_WARNING, "Failed to power off: %s", error->message);
		return EXIT_FAILURE;
	}

	return EXIT_SUCCESS;
}

/**
 * pk_offline_update_set_running:
 *
 * Tells the daemon that we start and the system has not been rebooted yet. The
 * file is gone after a reboot, even if we crash. Not needed for registered
 * updates, where the state file of systemd tells the same.
 **/
static void
pk_offline_update_set_running (gboolean running)
{
	const gchar *filename = pk_offline_get_running_filename ();
	g_autofree gchar *dir = NULL;
	g_autoptr(GError) error = NULL;

	if (!running) {
		g_unlink (filename);
		return;
	}

	/* the daemon keeps its own state there, and wants it to be private */
	dir = g_path_get_dirname (filename);
	g_mkdir_with_parents (dir, 0700);
	if (!g_file_set_contents (filename, "", 0, &error))
		sd_journal_print (LOG_WARNING, "%s", error->message);
}

/**
 * pk_offline_update_write_results:
 *
 * Saves the results for the daemon, which serves them once the system is up
 * again.
 **/
static void
pk_offline_update_write_results (PkResults *results)
{
	PkRoleEnum role;
	g_autoptr(GError) error = NULL;
	g_autoptr(GKeyFile) key_file = NULL;
	g_autoptr(GPtrArray) packages = NULL;
	g_autoptr(PkError) pk_error = NULL;

	if (pk_results_get_exit_code (results) == PK_EXIT_ENUM_SUCCESS)
		sd_journal_print (LOG_INFO, "writing success results");
	else
		sd_journal_print (LOG_INFO, "writing failure results");

	key_file = g_key_file_new ();
	g_key_file_set_list_separator (key_file, ',');
	pk_error = pk_results_get_error_code (results);
	g_key_file_set_boolean (key_file, PK_OFFLINE_RESULTS_GROUP, "Success", pk_error == NULL);
	if (pk_error != NULL) {
		g_key_file_set_string (key_file,
				       PK_OFFLINE_RESULTS_GROUP,
				       "ErrorCode",
				       pk_error_enum_to_string (pk_error_get_code (pk_error)));
		g_key_file_set_string (key_file,
				       PK_OFFLINE_RESULTS_GROUP,
				       "ErrorDetails",
				       pk_error_get_details (pk_error));
	}
	g_key_file_set_uint64 (key_file,
			       PK_OFFLINE_RESULTS_GROUP,
			       "TimeFinished",
			       (guint64) (g_get_real_time () / G_USEC_PER_SEC));

	/* save role */
	role = pk_results_get_role (results);
	if (role != PK_ROLE_ENUM_UNKNOWN) {
		g_key_file_set_string (key_file,
				       PK_OFFLINE_RESULTS_GROUP,
				       "Role",
				       pk_role_enum_to_string (role));
	}

	/* save packages if any set */
	packages = pk_results_get_package_array (results);
	if (packages->len > 0) {
		g_autoptr(GPtrArray) pkgids = g_ptr_array_new ();

		for (guint i = 0; i < packages->len; i++) {
			PkPackage *package = g_ptr_array_index (packages, i);
			switch (pk_package_get_info (package)) {
			case PK_INFO_ENUM_UPDATING:
			case PK_INFO_ENUM_INSTALLING:
				g_ptr_array_add (pkgids, (gpointer) pk_package_get_id (package));
				break;
			default:
				break;
			}
		}

		g_key_file_set_string_list (key_file,
					    PK_OFFLINE_RESULTS_GROUP,
					    "Packages",
					    (const gchar **) pkgids->pdata,
					    pkgids->len);
	}

	if (!g_key_file_save_to_file (key_file, pk_offline_get_results_filename (), &error))
		sd_journal_print (LOG_WARNING, "failed to write results: %s", error->message);
}

static void
pk_offline_update_write_failure (PkOfflineKind kind, PkErrorEnum code, const gchar *details)
{
	g_autoptr(PkError) pk_error = NULL;
	g_autoptr(PkResults) results = NULL;

	results = pk_results_new ();
	pk_results_set_exit_code (results, PK_EXIT_ENUM_FAILED);
	if (kind == PK_OFFLINE_KIND_UPDATE)
		pk_results_set_role (results, PK_ROLE_ENUM_UPDATE_PACKAGES);
	else if (kind == PK_OFFLINE_KIND_UPGRADE)
		pk_results_set_role (results, PK_ROLE_ENUM_UPGRADE_SYSTEM);
	pk_error = pk_error_new ();
	g_object_set (pk_error, "code", code, "details", details, NULL);
	pk_results_set_error_code (results, pk_error);
	pk_offline_update_write_results (results);
}

static void
pk_offline_update_write_error (PkOfflineKind kind, const GError *error)
{
	PkErrorEnum code = PK_ERROR_ENUM_FAILED_INITIALIZATION;

	/* errors of the transaction are stored at an offset */
	if (error->domain == PK_CLIENT_ERROR && error->code > 0xFF &&
	    error->code < 0xFF + PK_ERROR_ENUM_LAST)
		code = error->code - 0xFF;

	sd_journal_print (LOG_INFO, "writing failed results");
	pk_offline_update_write_failure (kind, code, error->message);
}

/**
 * pk_offline_update_write_dummy_results:
 *
 * If the transaction crashes, the kernel oopses or we loose power
 * during the transaction then we never get a chance to write the actual
 * transaction success / failure file.
 *
 * Write a dummy file so at least the user gets notified that something
 * bad happened.
 **/
static void
pk_offline_update_write_dummy_results (PkOfflineKind kind)
{
	sd_journal_print (LOG_INFO, "writing dummy results");
	pk_offline_update_write_failure (kind,
					 PK_ERROR_ENUM_FAILED_INITIALIZATION,
					 "The transaction did not complete");

	/* ensure this is written to disk */
	sync ();
}

static gboolean
pk_offline_update_loop_quit_cb (gpointer user_data)
{
	GMainLoop *loop = (GMainLoop *) user_data;
	g_main_loop_quit (loop);
	return FALSE;
}

static gboolean
pk_offline_update_sigint_cb (gpointer user_data)
{
	sd_journal_print (LOG_WARNING, "Handling SIGINT");
	return FALSE;
}

static gboolean
pk_offline_update_do_update (PkTask *task,
			     PkBitfield transaction_flags,
			     PkProgressBar *progressbar,
			     GError **error)
{
	g_autoptr(PkResults) results = NULL;
	g_auto(GStrv) package_ids = NULL;

	/* get the list of packages to update */
	package_ids = pk_offline_get_prepared_ids (error);
	if (package_ids == NULL)
		return FALSE;

	pk_offline_update_set_plymouth_mode ("updates");
	/* TRANSLATORS: we've started doing offline updates */
	pk_offline_update_set_plymouth_msg (_("Installing updates; this could take a while..."));
	pk_offline_update_write_dummy_results (PK_OFFLINE_KIND_UPDATE);
	results = pk_client_update_packages (PK_CLIENT (task),
					     transaction_flags,
					     package_ids,
					     NULL, /* GCancellable */
					     pk_offline_update_progress_cb,
					     progressbar, /* user_data */
					     error);
	if (results == NULL) {
		return FALSE;
	}

	pk_offline_update_write_results (results);

	return TRUE;
}

static gboolean
pk_offline_update_do_upgrade (PkTask *task,
			      PkBitfield transaction_flags,
			      PkProgressBar *progressbar,
			      GError **error)
{
	g_autofree gchar *upgrade_id = NULL;
	g_autoptr(PkResults) results = NULL;

	/* get the system upgrade to apply */
	upgrade_id = pk_offline_get_prepared_upgrade_id (error);
	if (upgrade_id == NULL)
		return FALSE;

	pk_offline_update_set_plymouth_mode ("system-upgrade");

	pk_offline_update_set_plymouth_msg (
	    /* TRANSLATORS: we've started doing an offline OS upgrade */
	    _("Installing operating system upgrade; this could take a while..."));
	pk_offline_update_write_dummy_results (PK_OFFLINE_KIND_UPGRADE);
	results = pk_client_upgrade_system (PK_CLIENT (task),
					    transaction_flags,
					    upgrade_id,
					    NULL, /* GCancellable */
					    pk_offline_update_progress_cb,
					    progressbar, /* user_data */
					    error);
	if (results == NULL) {
		return FALSE;
	}

	pk_offline_update_write_results (results);

	return TRUE;
}

/**
 * pk_offline_update_get_systemd_provider:
 *
 * If systemd has started this boot to apply a registered update, it has left
 * a state file that names the registration file of the tool that should run.
 * See systemd.offline-updates(7).
 *
 * Returns: (transfer full) (nullable): the registration file, or %NULL if we aren't applying updates
 **/
static gchar *
pk_offline_update_get_systemd_provider (void)
{
	g_autofree gchar *data = NULL;
	g_auto(GStrv) lines = NULL;

	if (!g_file_get_contents (pk_offline_get_systemd_state_filename (), &data, NULL, NULL))
		return NULL;

	/* systemd only writes plain paths there, but may quote them */
	lines = g_strsplit (data, "\n", -1);
	for (guint i = 0; lines[i] != NULL; i++) {
		if (!g_str_has_prefix (lines[i], "PROVIDER="))
			continue;
		return g_shell_unquote (lines[i] + strlen ("PROVIDER="), NULL);
	}
	return g_strdup ("");
}

int
main (int argc, char *argv[])
{
	PkOfflineAction action = PK_OFFLINE_ACTION_UNKNOWN;
	gint retval;
	g_autoptr(GError) error = NULL;
	g_autoptr(GError) error_trigger = NULL;
	PkOfflineKind kind = PK_OFFLINE_KIND_UNKNOWN;
	gboolean ret;
	gboolean registered;
	gboolean allow_untrusted = FALSE;
	PkBitfield transaction_flags;
	g_autofree gchar *provider = NULL;
	g_autoptr(GMainLoop) loop = NULL;
	g_autoptr(GFile) file = NULL;
	g_autoptr(PkProgressBar) progressbar = NULL;
	g_autoptr(PkTask) task = NULL;

	setlocale (LC_ALL, "");
	bindtextdomain (GETTEXT_PACKAGE, PACKAGE_LOCALE_DIR);
	bind_textdomain_codeset (GETTEXT_PACKAGE, "UTF-8");
	textdomain (GETTEXT_PACKAGE);

	/* ensure root user */
	if (getuid () != 0 || geteuid () != 0) {
		retval = EXIT_FAILURE;
		g_print ("This program can only be used using root\n");
		sd_journal_print (LOG_WARNING, "not called with the root user");
		goto out;
	}

	/* is it our turn, if systemd applies registered updates in this boot? */
	provider = pk_offline_update_get_systemd_provider ();
	registered = g_strcmp0 (provider, pk_offline_get_schedule_filename ()) == 0;
	if (provider != NULL && !registered) {
		sd_journal_print (LOG_INFO, "the update of another tool gets applied, exiting");
		return EXIT_SUCCESS;
	}

	/* verify the trigger is ours */
	if (!registered && !pk_offline_has_trigger ()) {
		sd_journal_print (LOG_INFO, "no trigger set up by PackageKit, exiting");
		retval = EXIT_SUCCESS;
		goto out;
	}

	/* updating in parallel is not safe; ours stays scheduled, and is applied
	 * by the next boot unless the trigger gets cleaned up */
	if (!registered && pk_offline_has_foreign_trigger ()) {
		sd_journal_print (LOG_WARNING,
				  "another framework set up a trigger as well, exiting");
		retval = EXIT_SUCCESS;
		goto out;
	}

	/* read what we are supposed to do, we can not ask for it again later */
	ret = pk_offline_get_scheduled (&kind, NULL, &action, &allow_untrusted, &error);
	if (!ret)
		action = PK_OFFLINE_ACTION_REBOOT;

	/* systemd does what the user has asked for once we are done or fail */
	if (registered)
		action = PK_OFFLINE_ACTION_UNKNOWN;

	/* allow testing without rebooting */
	if (g_getenv ("PK_OFFLINE_UPDATE_TEST") != NULL) {
		g_print ("TESTING, so not doing action\n");
		action = PK_OFFLINE_ACTION_UNKNOWN;
	}

	/* always do this first to avoid a loop if this tool segfaults */
	if (!pk_offline_remove_own_triggers (&error_trigger))
		sd_journal_print (LOG_WARNING, "%s", error_trigger->message);
	pk_offline_set_registered (FALSE, NULL);
	g_unlink (pk_offline_get_schedule_filename ());

	/* the daemon must not take this for the boot after the update */
	if (!registered)
		pk_offline_update_set_running (TRUE);

	if (!ret) {
		retval = EXIT_FAILURE;
		pk_offline_update_write_error (kind, error);
		sd_journal_print (LOG_WARNING,
				  "failed to read what is scheduled: %s",
				  error->message);
		goto out;
	}

	/* do stuff on ctrl-c */
	g_unix_signal_add_full (G_PRIORITY_DEFAULT,
				SIGINT,
				pk_offline_update_sigint_cb,
				NULL,
				NULL);

	/* use a progress bar when the user presses <esc> in plymouth */
	progressbar = pk_progress_bar_new ();
	pk_progress_bar_set_size (progressbar, 46);

	/* Nobody is there to be asked now, so an untrusted package makes this fail
	 * unless whoever has scheduled it was allowed to install such packages. */
	transaction_flags = allow_untrusted
				? 0
				: pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_ONLY_TRUSTED);

	task = pk_task_new ();
	pk_client_set_interactive (PK_CLIENT (task), FALSE);

	if (kind == PK_OFFLINE_KIND_UPGRADE) {
		/* do system upgrade */
		if (!pk_offline_update_do_upgrade (task, transaction_flags, progressbar, &error)) {
			retval = EXIT_FAILURE;
			pk_offline_update_write_error (kind, error);
			sd_journal_print (LOG_WARNING,
					  "failed to upgrade the OS: %s",
					  error->message);
			goto out;
		}
	} else {
		/* just update the system */
		if (!pk_offline_update_do_update (task, transaction_flags, progressbar, &error)) {
			retval = EXIT_FAILURE;
			pk_offline_update_write_error (kind, error);
			sd_journal_print (LOG_WARNING,
					  "failed to update system: %s",
					  error->message);
			goto out;
		}
	}

	pk_progress_bar_end (progressbar);

	/* delete prepared-update and prepared-upgrade files as they are
	 * both now out of date */
	if (!pk_offline_invalidate_all (&error)) {
		retval = EXIT_FAILURE;
		sd_journal_print (LOG_WARNING,
				  "failed to drop prepared update: %s",
				  error->message);
		goto out;
	}

	retval = EXIT_SUCCESS;
out:
	/* if we failed, we pause to show any error on the screen */
	if (retval != EXIT_SUCCESS) {
		loop = g_main_loop_new (NULL, FALSE);
		g_timeout_add_seconds (10, pk_offline_update_loop_quit_cb, loop);
		g_main_loop_run (loop);
	}

	pk_offline_update_set_running (FALSE);

	/* we have to manually either restart or shutdown, unless systemd does it for us */
	if (action == PK_OFFLINE_ACTION_REBOOT)
		retval = pk_offline_update_reboot ();
	else if (action == PK_OFFLINE_ACTION_POWER_OFF)
		retval = pk_offline_update_power_off ();

	/* We must return success if we queued the shutdown or reboot
	 * request, so the failure action specified by the unit is not
	 * triggered. If we failed to enqueue, return failure which
	 * will cause systemd to trigger the failure action. */
	return retval;
}
