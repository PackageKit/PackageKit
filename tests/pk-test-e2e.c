/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 *
 * Copyright (C) 2007-2014 Richard Hughes <richard@hughsie.com>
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

#include "config.h"

#include <string.h>
#include <glib-object.h>
#include <glib/gstdio.h>
#include <gio/gunixsocketaddress.h>

#include "pk-client.h"
#include "pk-common.h"
#include "pk-client-helper-private.h"
#include "pk-control.h"
#include "pk-console-private.h"
#include "pk-offline-update.h"
#include "pk-package-id.h"
#include "pk-package-ids.h"
#include "pk-results.h"
#include "pk-task.h"
#include "pk-task-text.h"
#include "pk-task-wrapper.h"
#include "pk-transaction-list.h"
#include "pk-version.h"
#include "pk-control-sync.h"
#include "pk-client-sync.h"
#include "pk-debug.h"

/** ver:1.0 ***********************************************************/
static GMainLoop *_test_loop = NULL;
static guint _test_loop_timeout_id = 0;
static gchar *_test_root_dir = NULL; /* what the daemon treats as "/" */

static gboolean
_g_test_hang_check_cb (gpointer user_data)
{
	guint timeout_ms = *((guint *) user_data);
	g_main_loop_quit (_test_loop);
	g_warning ("loop not completed in %ims", timeout_ms);
	g_assert_not_reached ();
	return FALSE;
}

/*
 * _g_test_loop_run_with_timeout:
 **/
static void
_g_test_loop_run_with_timeout (guint timeout_ms)
{
	g_assert (_test_loop_timeout_id == 0);
	_test_loop = g_main_loop_new (NULL, FALSE);
	_test_loop_timeout_id = g_timeout_add (timeout_ms, _g_test_hang_check_cb, &timeout_ms);
	g_main_loop_run (_test_loop);
}

#if 0
static gboolean
_g_test_hang_wait_cb (gpointer user_data)
{
	g_main_loop_quit (_test_loop);
	_test_loop_timeout_id = 0;
	return FALSE;
}

/*
 * _g_test_loop_wait:
 **/
static void
_g_test_loop_wait (guint timeout_ms)
{
	g_assert (_test_loop_timeout_id == 0);
	_test_loop = g_main_loop_new (NULL, FALSE);
	_test_loop_timeout_id = g_timeout_add (timeout_ms, _g_test_hang_wait_cb, &timeout_ms);
	g_main_loop_run (_test_loop);
}
#endif

/*
 * _g_test_loop_quit:
 **/
static void
_g_test_loop_quit (void)
{
	if (_test_loop_timeout_id > 0) {
		g_source_remove (_test_loop_timeout_id);
		_test_loop_timeout_id = 0;
	}
	if (_test_loop != NULL) {
		g_main_loop_quit (_test_loop);
		g_main_loop_unref (_test_loop);
		_test_loop = NULL;
	}
}

/**********************************************************************/

static void
pk_test_offline_cb (GObject *object, GAsyncResult *res, gpointer user_data)
{
	PkClient *client = PK_CLIENT (object);
	g_autoptr(GError) error = NULL;
	g_autoptr(PkResults) results = NULL;

	/* get the results */
	results = pk_client_generic_finish (client, res, &error);
	g_assert_no_error (error);
	g_assert (results != NULL);

	_g_test_loop_quit ();
}

static void
pk_test_offline_method_cb (GObject *object, GAsyncResult *res, gpointer user_data)
{
	PkOfflineUpdate *offline = PK_OFFLINE_UPDATE (object);
	gboolean ret;
	g_autoptr(GError) error = NULL;

	if (g_async_result_is_tagged (res, pk_offline_update_trigger_async))
		ret = pk_offline_update_trigger_finish (offline, res, &error);
	else if (g_async_result_is_tagged (res, pk_offline_update_cancel_async))
		ret = pk_offline_update_cancel_finish (offline, res, &error);
	else
		ret = pk_offline_update_get_properties_finish (offline, res, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	_g_test_loop_quit ();
}

static void
pk_test_offline_notify_cb (PkOfflineUpdate *offline, GParamSpec *pspec, guint *count)
{
	(*count)++;
}

/*
 * pk_test_offline_wait_for:
 *
 * Runs the main loop until the object got to know that an action of @kind is what is
 * scheduled, %PK_OFFLINE_KIND_UNKNOWN for nothing.
 */
static void
pk_test_offline_wait_for (PkOfflineUpdate *offline, PkOfflineKind kind)
{
	gint64 deadline = g_get_monotonic_time () + 5 * G_USEC_PER_SEC;

	while (pk_offline_update_get_scheduled_kind (offline) != kind &&
	       g_get_monotonic_time () < deadline) {
		if (!g_main_context_iteration (NULL, FALSE))
			g_usleep (10000);
	}
	g_assert_cmpint (pk_offline_update_get_scheduled_kind (offline), ==, kind);
}

/* the link systemd looks for, below the root directory of the daemon */
static gboolean
pk_test_offline_has_trigger (void)
{
	g_autofree gchar *filename = g_build_filename (_test_root_dir,
						       "etc",
						       "system-update",
						       NULL);
	return g_file_test (filename, G_FILE_TEST_IS_SYMLINK);
}

/* writes one of the state files of the daemon, below its root directory */
static void
pk_test_offline_write_state (const gchar *name, const gchar *contents)
{
	gboolean ret;
	g_autofree gchar *filename = NULL;
	g_autoptr(GError) error = NULL;

	filename = g_build_filename (_test_root_dir, "var", "lib", "packagekit", name, NULL);
	ret = g_file_set_contents (filename, contents, -1, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
}

/* The daemon loads its state at startup and after it has changed something, it does
 * not notice that we have written a file. Cancelling makes it load everything
 * again, even if nothing is scheduled. */
static void
pk_test_offline_reload (PkOfflineUpdate *offline)
{
	gboolean ret;
	g_autoptr(GError) error = NULL;

	ret = pk_offline_update_cancel (offline, PK_OFFLINE_FLAGS_NONE, NULL, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
}

/* tells the daemon that another tool has done something */
static void
pk_test_offline_state_has_changed (const gchar *reason)
{
	g_autoptr(GDBusConnection) connection = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GVariant) value = NULL;

	connection = g_bus_get_sync (G_BUS_TYPE_SYSTEM, NULL, &error);
	g_assert_no_error (error);
	value = g_dbus_connection_call_sync (connection,
					     PK_DBUS_SERVICE,
					     PK_DBUS_PATH,
					     PK_DBUS_INTERFACE,
					     "StateHasChanged",
					     g_variant_new ("(s)", reason),
					     NULL,
					     G_DBUS_CALL_FLAGS_NONE,
					     -1,
					     NULL,
					     &error);
	g_assert_no_error (error);
	g_assert_nonnull (value);
}

/**
 * pk_test_offline_schedule_upgrade:
 *
 * Schedules a test system upgrade to be applied offline.
 */
static void
pk_test_offline_schedule_upgrade (PkClient *client, const gchar *upgrade_id)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(PkResults) results = NULL;

	results = pk_client_upgrade_system (
	    client,
	    pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_SCHEDULE_OFFLINE),
	    upgrade_id,
	    NULL,
	    NULL,
	    NULL,
	    &error);
	g_assert_no_error (error);
	g_assert_nonnull (results);
	g_assert_cmpint (pk_results_get_exit_code (results), ==, PK_EXIT_ENUM_SUCCESS);
}

static void
pk_test_offline_func (void)
{
	const PkBitfield schedule = pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_SCHEDULE_OFFLINE);
	gboolean ret;
	guint n_scheduled = 0;
	const gchar *const *scheduled_ids;
	g_autoptr(GError) error = NULL;
	g_autoptr(PkClient) client = NULL;
	g_autoptr(PkOfflineUpdate) offline = NULL;
	g_autoptr(PkOfflineUpdate) offline_sync = NULL;
	g_autoptr(PkError) pk_error = NULL;
	g_autoptr(GPtrArray) packages = NULL;
	g_auto(GStrv) package_ids = NULL;
	PkResults *results;

	/* nothing is scheduled yet, which is no error */
	offline = pk_offline_update_new ();
	g_signal_connect (offline,
			  "notify::scheduled-kind",
			  G_CALLBACK (pk_test_offline_notify_cb),
			  &n_scheduled);
	pk_offline_update_get_properties_async (offline, NULL, pk_test_offline_method_cb, NULL);
	_g_test_loop_run_with_timeout (25000);
	g_assert_cmpint (pk_offline_update_get_scheduled_kind (offline),
			 ==,
			 PK_OFFLINE_KIND_UNKNOWN);
	g_assert_null (pk_offline_update_get_scheduled_package_ids (offline));
	g_assert_null (pk_offline_update_get_scheduled_upgrade_id (offline));
	g_assert_false (pk_offline_update_get_triggered (offline));
	g_assert_null (pk_offline_update_get_results (offline));
	g_assert_cmpuint (pk_offline_update_get_results_time (offline), ==, 0);

	/* so there is nothing to trigger either */
	offline_sync = pk_offline_update_new ();
	ret = pk_offline_update_trigger (offline_sync,
					 PK_OFFLINE_ACTION_REBOOT,
					 PK_OFFLINE_FLAGS_NONE,
					 NULL,
					 &error);
	g_assert_error (error, PK_OFFLINE_ERROR, PK_OFFLINE_ERROR_NO_DATA);
	g_assert_false (ret);
	g_clear_error (&error);

	/* scheduling is for updates and system upgrades only, and can not be
	 * combined with flags the offline update helper would not get to see */
	client = pk_client_new ();
	package_ids = pk_package_ids_from_string ("powertop;1.8-1.fc8;i386;fedora;");
	{
		g_autoptr(PkResults) refused = NULL;

		refused = pk_client_install_packages (client,
						      schedule,
						      package_ids,
						      NULL,
						      NULL,
						      NULL,
						      &error);
		g_assert_nonnull (error);
		g_assert_null (refused);
		g_clear_error (&error);

		refused = pk_client_update_packages (
		    client,
		    schedule | pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_ONLY_DOWNLOAD),
		    package_ids,
		    NULL,
		    NULL,
		    NULL,
		    &error);
		g_assert_nonnull (error);
		g_assert_null (refused);
		g_clear_error (&error);
	}

	/* simulating does not schedule anything */
	{
		g_autoptr(PkResults) simulated = NULL;

		simulated = pk_client_upgrade_system (
		    client,
		    schedule | pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_SIMULATE),
		    "fedora-43",
		    NULL,
		    NULL,
		    NULL,
		    &error);
		g_assert_no_error (error);
		g_assert_nonnull (simulated);
		g_assert_true (pk_offline_update_get_properties (offline_sync, NULL, &error));
		g_assert_no_error (error);
		g_assert_cmpint (pk_offline_update_get_scheduled_kind (offline_sync),
				 ==,
				 PK_OFFLINE_KIND_UNKNOWN);
	}

	/* Schedule an offline update, the object is told without asking. Of the
	 * transaction flags, autoremove is kept for the offline update helper. */
	g_assert_cmpuint (n_scheduled, ==, 0);
	pk_client_update_packages_async (
	    client,
	    schedule | pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_AUTOREMOVE),
	    package_ids,
	    NULL,
	    NULL,
	    NULL,
	    pk_test_offline_cb,
	    NULL);
	_g_test_loop_run_with_timeout (60000);
	pk_test_offline_wait_for (offline, PK_OFFLINE_KIND_UPDATE);
	g_assert_cmpuint (n_scheduled, ==, 1);
	scheduled_ids = pk_offline_update_get_scheduled_package_ids (offline);
	g_assert_nonnull (scheduled_ids);
	g_assert_cmpuint (g_strv_length ((gchar **) scheduled_ids), ==, 1);
	g_assert_cmpstr (scheduled_ids[0], ==, "powertop;1.8-1.fc8;i386;fedora;");
	g_assert_null (pk_offline_update_get_scheduled_upgrade_id (offline));
	g_assert_cmpuint (pk_offline_update_get_scheduled_transaction_flags (offline),
			  ==,
			  pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_AUTOREMOVE));
	g_assert_false (pk_offline_update_get_triggered (offline));
	g_assert_cmpint (pk_offline_update_get_action (offline), ==, PK_OFFLINE_ACTION_UNKNOWN);
	g_assert_false (pk_test_offline_has_trigger ());

	/* trigger it, the properties are up to date once that is done */
	pk_offline_update_trigger_async (offline,
					 PK_OFFLINE_ACTION_REBOOT,
					 PK_OFFLINE_FLAGS_NONE,
					 NULL,
					 pk_test_offline_method_cb,
					 NULL);
	_g_test_loop_run_with_timeout (25000);
	g_assert_true (pk_offline_update_get_triggered (offline));
	g_assert_cmpint (pk_offline_update_get_action (offline), ==, PK_OFFLINE_ACTION_REBOOT);
	g_assert_cmpint (pk_offline_update_get_scheduled_kind (offline),
			 ==,
			 PK_OFFLINE_KIND_UPDATE);
	g_assert_true (pk_test_offline_has_trigger ());

	/* cancel, which drops all of it */
	pk_offline_update_cancel_async (offline,
					PK_OFFLINE_FLAGS_INTERACTIVE,
					NULL,
					pk_test_offline_method_cb,
					NULL);
	_g_test_loop_run_with_timeout (25000);
	g_assert_cmpint (pk_offline_update_get_scheduled_kind (offline),
			 ==,
			 PK_OFFLINE_KIND_UNKNOWN);
	g_assert_null (pk_offline_update_get_scheduled_package_ids (offline));
	g_assert_false (pk_offline_update_get_triggered (offline));
	g_assert_false (pk_test_offline_has_trigger ());

	/* results of an offline update, as the helper leaves them behind; what is
	 * not a package ID gets skipped */
	pk_test_offline_write_state ("offline-update.results",
				     "[OfflineUpdateResults]\n"
				     "Success=true\n"
				     "TimeFinished=1234\n"
				     "Role=update-packages\n"
				     "Packages=powertop;1.8-1.fc8;i386;fedora;,damaged,\n");
	pk_test_offline_reload (offline_sync);
	results = pk_offline_update_get_results (offline_sync);
	g_assert_nonnull (results);
	g_assert_cmpint (pk_results_get_exit_code (results), ==, PK_EXIT_ENUM_SUCCESS);
	g_assert_cmpint (pk_results_get_role (results), ==, PK_ROLE_ENUM_UPDATE_PACKAGES);
	g_assert_null (pk_results_get_error_code (results));
	g_assert_cmpuint (pk_offline_update_get_results_time (offline_sync), ==, 1234);
	packages = pk_results_get_package_array (results);
	g_assert_cmpuint (packages->len, ==, 1);
	g_assert_cmpstr (pk_package_get_id (g_ptr_array_index (packages, 0)),
			 ==,
			 "powertop;1.8-1.fc8;i386;fedora;");

	/* a failed one */
	pk_test_offline_write_state ("offline-update.results",
				     "[OfflineUpdateResults]\n"
				     "Success=false\n"
				     "Role=upgrade-system\n"
				     "ErrorCode=no-space-on-device\n"
				     "ErrorDetails=disk is full\n");
	pk_test_offline_reload (offline_sync);
	results = pk_offline_update_get_results (offline_sync);
	g_assert_nonnull (results);
	g_assert_cmpint (pk_results_get_exit_code (results), ==, PK_EXIT_ENUM_FAILED);
	g_assert_cmpint (pk_results_get_role (results), ==, PK_ROLE_ENUM_UPGRADE_SYSTEM);
	pk_error = pk_results_get_error_code (results);
	g_assert_nonnull (pk_error);
	g_assert_cmpint (pk_error_get_code (pk_error), ==, PK_ERROR_ENUM_NO_SPACE_ON_DEVICE);
	g_assert_cmpstr (pk_error_get_details (pk_error), ==, "disk is full");

	/* schedule a system upgrade, which leaves the results alone */
	pk_test_offline_schedule_upgrade (client, "fedora-43");
	pk_test_offline_wait_for (offline, PK_OFFLINE_KIND_UPGRADE);
	g_assert_true (pk_offline_update_get_properties (offline_sync, NULL, &error));
	g_assert_no_error (error);
	g_assert_cmpint (pk_offline_update_get_scheduled_kind (offline_sync),
			 ==,
			 PK_OFFLINE_KIND_UPGRADE);
	g_assert_cmpstr (pk_offline_update_get_scheduled_upgrade_id (offline_sync),
			 ==,
			 "fedora-43");
	g_assert_null (pk_offline_update_get_scheduled_package_ids (offline_sync));
	g_assert_false (pk_offline_update_get_triggered (offline_sync));
	g_assert_false (pk_test_offline_has_trigger ());
	g_assert_nonnull (pk_offline_update_get_results (offline_sync));

	/* clearing the results leaves the rest alone */
	ret = pk_offline_update_clear_results (offline_sync, PK_OFFLINE_FLAGS_NONE, NULL, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_null (pk_offline_update_get_results (offline_sync));
	g_assert_cmpuint (pk_offline_update_get_results_time (offline_sync), ==, 0);
	g_assert_cmpstr (pk_offline_update_get_scheduled_upgrade_id (offline_sync),
			 ==,
			 "fedora-43");

	/* trigger the system upgrade, this time without a main loop */
	ret = pk_offline_update_trigger (offline_sync,
					 PK_OFFLINE_ACTION_POWER_OFF,
					 PK_OFFLINE_FLAGS_NONE,
					 NULL,
					 &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_true (pk_offline_update_get_triggered (offline_sync));
	g_assert_cmpint (pk_offline_update_get_action (offline_sync),
			 ==,
			 PK_OFFLINE_ACTION_POWER_OFF);
	g_assert_true (pk_test_offline_has_trigger ());

	/* Another tool that reports a refreshed cache leaves the scheduled
	 * system upgrade alone, one that reports changed packages makes the
	 * daemon drop it together with the trigger. */
	pk_test_offline_state_has_changed ("cache-update");
	g_assert_true (pk_offline_update_get_properties (offline_sync, NULL, &error));
	g_assert_no_error (error);
	g_assert_cmpint (pk_offline_update_get_scheduled_kind (offline_sync),
			 ==,
			 PK_OFFLINE_KIND_UPGRADE);
	pk_test_offline_state_has_changed ("posttrans");
	pk_test_offline_wait_for (offline, PK_OFFLINE_KIND_UNKNOWN);
	g_assert_false (pk_test_offline_has_trigger ());

	/* A RefreshCache transaction drops the scheduled system upgrade as
	 * well, because the dummy backend reports new package data. The refresh
	 * also makes the dummy backend offer its updates again, which the tests
	 * after this one need. */
	pk_test_offline_schedule_upgrade (client, "fedora-43");
	pk_test_offline_wait_for (offline, PK_OFFLINE_KIND_UPGRADE);
	pk_client_refresh_cache_async (client, FALSE, NULL, NULL, NULL, pk_test_offline_cb, NULL);
	_g_test_loop_run_with_timeout (25000);
	pk_test_offline_wait_for (offline, PK_OFFLINE_KIND_UNKNOWN);
}

/*
 * pk_test_client_helper_output_cb:
 **/
static gboolean
pk_test_client_helper_output_cb (GSocket *socket, GIOCondition condition, gpointer user_data)
{
	GError *error = NULL;
	gsize len;
	gchar buffer[6] = { 0 };
	gboolean ret = TRUE;

	/* the helper process exited */
	if ((condition & G_IO_HUP) > 0) {
		g_debug ("socket was disconnected");
		ret = FALSE;
		goto out;
	}

	/* there is data */
	if ((condition & G_IO_IN) > 0) {
		len = g_socket_receive (socket, buffer, 6, NULL, &error);
		g_assert_no_error (error);
		g_assert_cmpint (len, >, 0);

		/* good for us */
		if (strncmp (buffer, "pong\n", len) == 0) {
			_g_test_loop_quit ();
			goto out;
		}
		/* bad */
		g_warning ("child returned unexpected data: %s", buffer);
	}
out:
	return ret;
}

static void
pk_test_client_helper_func (void)
{
	gboolean ret;
	GError *error = NULL;
	gchar *filename;
	PkClientHelper *client_helper;
	const gchar *argv[] = { TESTDATADIR "/pk-client-helper-test.py", NULL };
	const gchar *envp[] = { "DAVE=1", NULL };
	GSocket *socket = NULL;
	GSocketAddress *address = NULL;
	gsize wrote;
	GSource *source;
	g_autoptr(GSocket) listen_socket = NULL;

	client_helper = pk_client_helper_new ();
	g_assert (client_helper != NULL);

	/* unref without using */
	g_object_unref (client_helper);

	/* new object */
	client_helper = pk_client_helper_new ();
	g_assert (client_helper != NULL);

	/* create a socket filename */
	filename = g_build_filename (g_get_tmp_dir (), "pk-self-test.socket", NULL);

	/* ensure previous sockets are deleted */
	g_unlink (filename);

	/* listen like the daemon does */
	address = g_unix_socket_address_new (filename);
	listen_socket = g_socket_new (G_SOCKET_FAMILY_UNIX,
				      G_SOCKET_TYPE_STREAM,
				      G_SOCKET_PROTOCOL_DEFAULT,
				      &error);
	g_assert_no_error (error);
	g_assert (g_socket_bind (listen_socket, address, TRUE, &error));
	g_assert (g_socket_listen (listen_socket, &error));
	g_assert_no_error (error);

	/* start a demo program */
	ret = pk_client_helper_start (client_helper,
				      listen_socket,
				      (gchar **) argv,
				      (gchar **) envp,
				      &error);
	g_assert_no_error (error);
	g_assert (ret);

	/* create socket */
	socket = g_socket_new (G_SOCKET_FAMILY_UNIX,
			       G_SOCKET_TYPE_STREAM,
			       G_SOCKET_PROTOCOL_DEFAULT,
			       &error);
	g_assert_no_error (error);
	g_assert (socket != NULL);
	g_socket_set_blocking (socket, FALSE);
	g_socket_set_keepalive (socket, TRUE);

	/* connect to it */
	ret = g_socket_connect (socket, address, NULL, &error);
	g_assert_no_error (error);
	g_assert (ret);

	/* socket has data */
	source = g_socket_create_source (socket, G_IO_IN | G_IO_ERR | G_IO_HUP | G_IO_NVAL, NULL);
	g_source_set_callback (source, G_SOURCE_FUNC (pk_test_client_helper_output_cb), NULL, NULL);
	g_source_attach (source, NULL);

	/* send some data */
	wrote = g_socket_send (socket, "ping\n", 5, NULL, &error);
	g_assert_no_error (error);
	g_assert_cmpint (wrote, ==, 5);

	/* run for a few seconds */
	_g_test_loop_run_with_timeout (1000);

	/* stop the demo program */
	ret = pk_client_helper_stop (client_helper, &error);
	g_assert_no_error (error);
	g_assert (ret);

	/* delete socket */
	g_unlink (filename);

	g_free (filename);
	g_object_unref (socket);
	g_object_unref (address);
	g_object_unref (client_helper);
}

static void
async_result_cb (GObject *object, GAsyncResult *result, void *user_data)
{
	GAsyncResult **result_out = user_data;

	g_assert (result_out != NULL);
	g_assert (*result_out == NULL);
	*result_out = g_object_ref (result);

	g_main_context_wakeup (g_main_context_get_thread_default ());
}

static void
pk_test_client_resolve_cb (GObject *object, GAsyncResult *res, gpointer user_data)
{
	PkClient *client = PK_CLIENT (object);
	GError *error = NULL;
	PkResults *results = NULL;
	PkExitEnum exit_enum;
	GPtrArray *packages;
	gboolean idle;

	/* get the results */
	results = pk_client_generic_finish (client, res, &error);
	g_assert_no_error (error);
	g_assert (results != NULL);

	exit_enum = pk_results_get_exit_code (results);
	g_assert_cmpint (exit_enum, ==, PK_EXIT_ENUM_SUCCESS);

	packages = pk_results_get_package_array (results);
	g_assert (packages != NULL);

	/* check idle */
	g_object_get (client, "idle", &idle, NULL);
	g_assert (idle);
	g_assert_cmpint (packages->len, ==, 2);

	g_ptr_array_unref (packages);

	g_debug ("results exit enum = %s", pk_exit_enum_to_string (exit_enum));

	g_object_unref (results);
	_g_test_loop_quit ();
}

static void
pk_test_client_get_details_cb (GObject *object, GAsyncResult *res, gpointer user_data)
{
	PkClient *client = PK_CLIENT (object);
	GError *error = NULL;
	PkResults *results = NULL;
	PkExitEnum exit_enum;
	GPtrArray *details;

	/* get the results */
	results = pk_client_generic_finish (client, res, &error);
	g_assert_no_error (error);
	g_assert (results != NULL);

	exit_enum = pk_results_get_exit_code (results);
	g_assert_cmpint (exit_enum, ==, PK_EXIT_ENUM_SUCCESS);

	details = pk_results_get_details_array (results);
	g_assert (details != NULL);
	g_assert_cmpint (details->len, ==, 1);

	g_ptr_array_unref (details);

	g_debug ("results exit enum = %s", pk_exit_enum_to_string (exit_enum));

	g_object_unref (results);
	_g_test_loop_quit ();
}

static void
pk_test_client_get_updates_cb (GObject *object, GAsyncResult *res, gpointer user_data)
{
	PkClient *client = PK_CLIENT (object);
	GError *error = NULL;
	PkResults *results = NULL;
	PkExitEnum exit_enum;
	PkPackageSack *sack;
	PkPackage *package;
	guint size;

	/* get the results */
	results = pk_client_generic_finish (client, res, &error);
	g_assert_no_error (error);
	g_assert (results != NULL);

	exit_enum = pk_results_get_exit_code (results);
	g_assert_cmpint (exit_enum, ==, PK_EXIT_ENUM_SUCCESS);

	sack = pk_results_get_package_sack (results);
	g_assert (sack != NULL);

	/* check size */
	size = pk_package_sack_get_size (sack);
	g_assert_cmpint (size, ==, 3);

	/* an explicit severity */
	package = pk_package_sack_find_by_id (sack, "powertop;1.8-1.fc8;i386;fedora;");
	g_assert_nonnull (package);
	g_assert_cmpint (pk_package_get_info (package), ==, PK_INFO_ENUM_UPDATE);
	g_assert_cmpint (pk_package_get_update_severity (package), ==, PK_SEVERITY_ENUM_LOW);
	g_object_unref (package);

	/* the default severity of an update */
	package = pk_package_sack_find_by_id (sack,
					      "kernel;2.6.23-0.115.rc3.git1.fc8;i386;;installed");
	g_assert_nonnull (package);
	g_assert_cmpint (pk_package_get_info (package), ==, PK_INFO_ENUM_UPDATE);
	g_assert_cmpint (pk_package_get_update_severity (package), ==, PK_SEVERITY_ENUM_MEDIUM);
	g_object_unref (package);

	package = pk_package_sack_find_by_id (sack, "gtkhtml2;2.19.1-4.fc8;i386;fedora;");
	g_assert_nonnull (package);
	g_assert_cmpint (pk_package_get_info (package), ==, PK_INFO_ENUM_UPDATE_SECURITY);
	g_assert_cmpint (pk_package_get_update_severity (package), ==, PK_SEVERITY_ENUM_CRITICAL);
	g_object_unref (package);

	g_object_unref (sack);

	g_debug ("results exit enum = %s", pk_exit_enum_to_string (exit_enum));

	g_object_unref (results);
	_g_test_loop_quit ();
}

static void
pk_test_client_search_name_cb (GObject *object, GAsyncResult *res, gpointer user_data)
{
	PkClient *client = PK_CLIENT (object);
	GError *error = NULL;
	PkResults *results = NULL;
	PkExitEnum exit_enum;
	PkError *error_code = NULL;

	/* get the results */
	results = pk_client_generic_finish (client, res, &error);
	g_assert_no_error (error);
	g_assert (results != NULL);

	exit_enum = pk_results_get_exit_code (results);
	g_assert_cmpint (exit_enum, ==, PK_EXIT_ENUM_CANCELLED);

	/* check error code */
	error_code = pk_results_get_error_code (results);
	g_assert_cmpint (pk_error_get_code (error_code), ==, PK_ERROR_ENUM_TRANSACTION_CANCELLED);
	g_assert_cmpstr (pk_error_get_details (error_code),
			 ==,
			 "The task was stopped successfully");
	//	g_assert_cmpstr (pk_error_get_details (error_code), ==, "transaction was cancelled");

	if (error_code != NULL)
		g_object_unref (error_code);
	if (results != NULL)
		g_object_unref (results);
	_g_test_loop_quit ();
}

static void
pk_test_client_search_name_cancellable_cancelled_cb (GObject *object,
						     GAsyncResult *res,
						     gpointer user_data)
{
	PkClient *client = PK_CLIENT (object);
	GError *error = NULL;
	PkResults *results = NULL;
	results = pk_client_generic_finish (client, res, &error);
	g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	g_assert (results == NULL);
	_g_test_loop_quit ();
}

static guint _progress_cb = 0;
static guint _status_cb = 0;
static guint _package_cb = 0;
static guint _allow_cancel_cb = 0;
gchar *_tid = NULL;

static void
pk_test_client_progress_cb (PkProgress *progress, PkProgressType type, gpointer user_data)
{
	gchar *tid;
	if (type == PK_PROGRESS_TYPE_PACKAGE_ID)
		_package_cb++;
	if (type == PK_PROGRESS_TYPE_PERCENTAGE)
		_progress_cb++;
	if (type == PK_PROGRESS_TYPE_ALLOW_CANCEL)
		_allow_cancel_cb++;
	if (type == PK_PROGRESS_TYPE_STATUS)
		_status_cb++;

	/* get the running transaction id if we've not set it before */
	g_object_get (progress, "transaction-id", &tid, NULL);
	if (tid != NULL && _tid == NULL)
		_tid = g_strdup (tid);
	g_free (tid);
}

static gboolean
pk_test_client_cancel_cb (GCancellable *cancellable)
{
	g_debug ("cancelling method");
	g_cancellable_cancel (cancellable);
	return FALSE;
}

static void
pk_test_client_download_cb (GObject *object, GAsyncResult *res, gpointer user_data)
{
	PkClient *client = PK_CLIENT (object);
	GError *error = NULL;
	PkResults *results = NULL;
	PkExitEnum exit_enum;
	PkFiles *item;
	GPtrArray *array = NULL;
	gchar *package_id = NULL;
	GPtrArray *files = NULL;

	/* get the results */
	results = pk_client_generic_finish (client, res, &error);
	g_assert_no_error (error);
	g_assert (results != NULL);

	exit_enum = pk_results_get_exit_code (results);
	g_assert_cmpint (exit_enum, ==, PK_EXIT_ENUM_SUCCESS);

	/* check number */
	array = pk_results_get_files_array (results);
	g_assert_cmpint (array->len, ==, 2);

	/* check a result */
	item = g_ptr_array_index (array, 0);
	g_object_get (item, "package-id", &package_id, "files", &files, NULL);
	g_assert_cmpstr (package_id, ==, "powertop-common;1.8-1.fc8;i386;fedora;");
	g_assert_cmpint (files->len, ==, 1);
	g_assert_cmpstr (pk_file_get_path (g_ptr_array_index (files, 0)),
			 ==,
			 "/tmp/powertop-common-1.8-1.fc8.rpm");
	g_assert_cmpint (pk_file_get_kind (g_ptr_array_index (files, 0)),
			 ==,
			 PK_FILE_KIND_ENUM_REGULAR);

	g_ptr_array_unref (files);
	g_free (package_id);
	g_ptr_array_unref (array);
	if (results != NULL)
		g_object_unref (results);
	_g_test_loop_quit ();
}

#if 0
static void
pk_test_client_recursive_signal_cb (PkControl *control, gpointer user_data)
{
	gboolean ret;
	ret = pk_control_get_properties (control, NULL, NULL);
	g_assert (ret);
}
#endif

static void
pk_test_client_notify_idle_cb (PkClient *client, GParamSpec *pspec, gpointer user_data)
{
	gboolean idle;
	g_object_get (client, "idle", &idle, NULL);
	g_debug ("idle=%i", idle);
}

static void
pk_test_client_update_system_socket_test_cb (GObject *object, GAsyncResult *res, gpointer user_data)
{
	PkClient *client = PK_CLIENT (object);
	GError *error = NULL;
	g_autoptr(PkResults) results = NULL;
	g_autoptr(PkPackageSack) sack = NULL;
	g_autoptr(PkPackage) marker = NULL;

	/* get the results */
	results = pk_client_generic_finish (client, res, &error);
	g_assert_no_error (error);
	g_assert (results != NULL);

	/* make sure we handled the ping/pong frontend-socket thing: the dummy
	 * backend emits a marker package once it has received our reply */
	sack = pk_results_get_package_sack (results);
	marker = pk_package_sack_find_by_id (sack, "testsocket-pong;0.1;i386;fedora;");
	g_assert_nonnull (marker);
	_g_test_loop_quit ();
}

static void
pk_test_client_func (void)
{
	gchar **package_ids;
	//	gchar *file;
	gboolean ret;
	gchar **values;
	GError *error = NULL;
	PkProgress *progress;
	gchar *tid;
	PkRoleEnum role;
	PkStatusEnum status;
	//	PkResults *results;
	g_autoptr(GCancellable) cancellable = NULL;
	g_autoptr(PkClient) client = NULL;

#if 0
	/* test user temp */
	file = pk_client_get_user_temp ("self-test", NULL);
	g_assert (g_str_has_suffix (file, "/.PackageKit/self-test"));
	g_assert (g_str_has_prefix (file, "/home/"));
	g_free (file);

	/* test native TRUE */
	ret = pk_client_is_file_native ("/tmp");
	g_assert (ret);

	/* test native FALSE */
	ret = pk_client_is_file_native ("/tmp/.gvfs/moo");
	g_assert (!ret);

	/* test resolve NULL */
	file = pk_client_real_path (NULL);
	g_assert (file == NULL);

	/* test resolve /etc/hosts */
	file = pk_client_real_path ("/etc/hosts");
	g_assert_cmpstr (file, ==, "/etc/hosts");
	g_free (file);

	/* test resolve /etc/../etc/hosts */
	file = pk_client_real_path ("/etc/../etc/hosts");
	g_assert_cmpstr (file, ==, "/etc/hosts");
	g_free (file);
#endif

	/* get client */
	client = pk_client_new ();
	g_signal_connect (client, "notify::idle", G_CALLBACK (pk_test_client_notify_idle_cb), NULL);
	g_assert (client != NULL);

	/* check idle */
	g_object_get (client, "idle", &ret, NULL);
	g_assert (ret);

	/* resolve package */
	package_ids = pk_package_ids_from_string ("glib2;2.14.0;i386;fedora;&powertop");
	pk_client_resolve_async (client,
				 pk_bitfield_value (PK_FILTER_ENUM_INSTALLED),
				 package_ids,
				 NULL,
				 (PkProgressCallback) pk_test_client_progress_cb,
				 NULL,
				 (GAsyncReadyCallback) pk_test_client_resolve_cb,
				 NULL);
	g_strfreev (package_ids);
	_g_test_loop_run_with_timeout (15000);
	g_debug ("resolved in %f", g_test_timer_elapsed ());

	/* check idle */
	g_object_get (client, "idle", &ret, NULL);
	g_assert (ret);

	/* get progress of past transaction */
	progress = pk_client_get_progress (client, _tid, NULL, &error);
	g_object_get (progress, "transaction-id", &tid, "role", &role, "status", &status, NULL);
	g_assert_cmpstr (tid, ==, _tid);
	g_assert_cmpint (role, ==, PK_ROLE_ENUM_RESOLVE);
	g_assert_cmpint (status, ==, PK_STATUS_ENUM_FINISHED);
	g_debug ("got progress in %f", g_test_timer_elapsed ());
	g_object_unref (progress);
	g_free (tid);
	g_free (_tid);

	/* got updates */
	g_assert_cmpint (_progress_cb, >, 0);
	g_assert_cmpint (_status_cb, >, 0);

	/* reset */
	_progress_cb = 0;
	_status_cb = 0;
	//	_package_cb = 0;

	/* get details about package */
	package_ids = pk_package_ids_from_id ("powertop;1.8-1.fc8;i386;fedora;");
	pk_client_get_details_async (client,
				     package_ids,
				     NULL,
				     (PkProgressCallback) pk_test_client_progress_cb,
				     NULL,
				     (GAsyncReadyCallback) pk_test_client_get_details_cb,
				     NULL);
	g_strfreev (package_ids);
	_g_test_loop_run_with_timeout (15000);
	g_debug ("resolved in %f", g_test_timer_elapsed ());

	/* got updates */
	g_assert_cmpint (_progress_cb, >, 0);
	g_assert_cmpint (_status_cb, >, 0);

	/* reset */
	_progress_cb = 0;
	_status_cb = 0;
	//	_package_cb = 0;

	/* get updates */
	pk_client_get_updates_async (client,
				     pk_bitfield_value (PK_FILTER_ENUM_NONE),
				     NULL,
				     (PkProgressCallback) pk_test_client_progress_cb,
				     NULL,
				     (GAsyncReadyCallback) pk_test_client_get_updates_cb,
				     NULL);
	_g_test_loop_run_with_timeout (15000);
	g_debug ("got updates in %f", g_test_timer_elapsed ());

	/* it takes more than 50ms to get the progress of the transaction, and if
	 * getting updates from internal cache, then it'll take a shed load less
	 * than this to complete */
	if (g_test_timer_elapsed () > 100) {
		/* got status updates */
		g_assert_cmpint (_status_cb, >, 0);
	}

	/* search by name */
	cancellable = g_cancellable_new ();
	values = g_strsplit ("power", "&", -1);
	pk_client_search_names_async (client,
				      pk_bitfield_value (PK_FILTER_ENUM_NONE),
				      values,
				      cancellable,
				      (PkProgressCallback) pk_test_client_progress_cb,
				      NULL,
				      (GAsyncReadyCallback) pk_test_client_search_name_cb,
				      NULL);
	g_timeout_add (500, G_SOURCE_FUNC (pk_test_client_cancel_cb), cancellable);
	_g_test_loop_run_with_timeout (15000);
	g_debug ("cancelled in %f", g_test_timer_elapsed ());

	/* ensure we abort with error if we cancel */
	pk_client_search_names_async (
	    client,
	    pk_bitfield_value (PK_FILTER_ENUM_NONE),
	    values,
	    cancellable,
	    (PkProgressCallback) pk_test_client_progress_cb,
	    NULL,
	    (GAsyncReadyCallback) pk_test_client_search_name_cancellable_cancelled_cb,
	    NULL);
	_g_test_loop_run_with_timeout (15000);

	g_strfreev (values);

	/* okay now */
	g_cancellable_reset (cancellable);

	/* do the update-packages role to trigger the fake pipe stuff */
	package_ids = pk_package_ids_from_string ("testsocket;0.1;i386;fedora;");
	pk_client_update_packages_async (
	    client,
	    0,
	    package_ids,
	    NULL,
	    (PkProgressCallback) pk_test_client_progress_cb,
	    NULL,
	    (GAsyncReadyCallback) pk_test_client_update_system_socket_test_cb,
	    NULL);
	g_strfreev (package_ids);
	_g_test_loop_run_with_timeout (15000);

	/* the dummy backend reported a kernel update, which the daemon must
	 * remember as a required system restart */
	{
		g_autoptr(PkControl) control = pk_control_new ();
		g_auto(GStrv) restart_ids = NULL;
		PkRestartEnum restart;

		ret = pk_control_get_properties (control, NULL, &error);
		g_assert_no_error (error);
		g_assert_true (ret);
		g_object_get (control,
			      "reboot-required",
			      &restart,
			      "reboot-required-package-ids",
			      &restart_ids,
			      NULL);
		g_assert_cmpint (restart, ==, PK_RESTART_ENUM_SYSTEM);
		g_assert_nonnull (restart_ids);
		g_assert_true (
		    g_strv_contains ((const gchar *const *) restart_ids,
				     "kernel;2.6.23-0.115.rc3.git1.fc8;i386;;installed"));
	}

	/* the update must now show up in the history, and filter correctly */
	{
		g_autoptr(PkResults) results = NULL;
		g_autoptr(GPtrArray) items = NULL;
		g_autofree gchar *name = NULL;
		gchar *names[] = { NULL, NULL };
		PkHistoryItem *item;
		GPtrArray *packages;

		results = pk_client_get_history (client, 0, 1, NULL, NULL, NULL, NULL, &error);
		g_assert_no_error (error);
		items = pk_results_get_history_array (results);
		g_assert_cmpint (items->len, ==, 1);
		item = g_ptr_array_index (items, 0);
		g_assert_cmpint (pk_history_item_get_role (item), ==, PK_ROLE_ENUM_UPDATE_PACKAGES);
		packages = pk_history_item_get_packages (item);
		g_assert_nonnull (packages);
		g_assert_cmpint (packages->len, >, 0);
		name = g_strdup (pk_package_get_name (g_ptr_array_index (packages, 0)));
		g_clear_pointer (&items, g_ptr_array_unref);
		g_clear_object (&results);

		names[0] = name;
		results = pk_client_get_history (client, 0, 0, names, NULL, NULL, NULL, &error);
		g_assert_no_error (error);
		items = pk_results_get_history_array (results);
		g_assert_cmpint (items->len, >, 0);
		for (guint i = 0; i < items->len; i++) {
			packages = pk_history_item_get_packages (g_ptr_array_index (items, i));
			for (guint j = 0; j < packages->len; j++)
				g_assert_cmpstr (
				    pk_package_get_name (g_ptr_array_index (packages, j)),
				    ==,
				    name);
		}
		g_clear_pointer (&items, g_ptr_array_unref);
		g_clear_object (&results);

		results = pk_client_get_history (
		    client,
		    pk_bitfield_from_enums (PK_HISTORY_FLAG_ENUM_SUCCEEDED,
					    PK_HISTORY_FLAG_ENUM_PACKAGE_CHANGES,
					    -1),
		    0,
		    NULL,
		    NULL,
		    NULL,
		    NULL,
		    &error);
		g_assert_no_error (error);
		items = pk_results_get_history_array (results);
		for (guint i = 0; i < items->len; i++) {
			item = g_ptr_array_index (items, i);
			g_assert_true (pk_history_item_get_succeeded (item));
			packages = pk_history_item_get_packages (item);
			g_assert_cmpint (packages->len, >, 0);
			for (guint j = 0; j < packages->len; j++) {
				PkInfoEnum info = pk_package_get_info (
				    g_ptr_array_index (packages, j));
				g_assert_true (info == PK_INFO_ENUM_INSTALLING ||
					       info == PK_INFO_ENUM_REMOVING ||
					       info == PK_INFO_ENUM_UPDATING);
			}
		}
	}

	/* ensure previous files are deleted */
	g_unlink ("/tmp/powertop-1.8-1.fc8.rpm");
	g_unlink ("/tmp/powertop-common-1.8-1.fc8.rpm");

	/* do downloads */
	package_ids = pk_package_ids_from_id ("powertop;1.8-1.fc8;i386;fedora;");
	pk_client_download_packages_async (client,
					   package_ids,
					   "/tmp",
					   cancellable,
					   (PkProgressCallback) pk_test_client_progress_cb,
					   NULL,
					   (GAsyncReadyCallback) pk_test_client_download_cb,
					   NULL);
	g_strfreev (package_ids);
	_g_test_loop_run_with_timeout (15000);
	g_debug ("downloaded and copied in %f", g_test_timer_elapsed ());

	/* test recursive signal handling */
#if 0
	g_signal_connect (client->priv->control, "repo-list-changed", G_CALLBACK (pk_test_client_recursive_signal_cb), NULL);
	results = pk_client_repo_set_data (client, "dave", "moo", "data", NULL, NULL, NULL, NULL);
	g_assert (results != NULL);
	g_object_unref (results);
#endif
}

static gboolean
idle_cancel_cb (void *user_data)
{
	GCancellable *cancellable = G_CANCELLABLE (user_data);

	/* Don’t necessarily just cancel on the first idle callback. Sometimes
	 * delay a bit. */
	if (g_random_boolean ()) {
		g_debug ("%s: Cancelling %p", G_STRFUNC, cancellable);
		g_cancellable_cancel (cancellable);
		return G_SOURCE_REMOVE;
	}

	return G_SOURCE_CONTINUE;
}

static void
cancellation_progress_cb (PkProgress *progress, PkProgressType type, void *user_data)
{
	char ***tid_out = user_data;

	g_assert (tid_out != NULL);
	g_assert (*tid_out != NULL);

	if (type != PK_PROGRESS_TYPE_TRANSACTION_ID)
		return;

	g_debug ("%s: Got TID %s", G_STRFUNC, pk_progress_get_transaction_id (progress));
	g_assert (**tid_out == NULL);
	**tid_out = g_strdup (pk_progress_get_transaction_id (progress));

	g_main_context_wakeup (g_main_context_get_thread_default ());
}

static void
pk_test_client_local_files_func (void)
{
	PkFiles *item;
	gchar *files[2] = { NULL, NULL };
	g_autofree gchar *dir = NULL;
	g_autofree gchar *rpm = NULL;
	g_autofree gchar *txt = NULL;
	g_auto(GStrv) split = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) array = NULL;
	g_autoptr(PkClient) client = pk_client_new ();
	g_autoptr(PkResults) results = NULL;

	/* the daemon only sees these through the fds we send, so they can live anywhere */
	dir = g_dir_make_tmp ("pk-test-local-XXXXXX", &error);
	g_assert_no_error (error);
	rpm = g_build_filename (dir, "powertop-1.8-1.fc8.rpm", NULL);
	txt = g_build_filename (dir, "notes.txt", NULL);
	g_assert_true (g_file_set_contents (rpm, "not really an rpm", -1, &error));
	g_assert_no_error (error);
	g_assert_true (g_file_set_contents (txt, "hello", -1, &error));
	g_assert_no_error (error);

	/* details of a local package file */
	files[0] = rpm;
	results = pk_client_get_details_local (client, files, NULL, NULL, NULL, &error);
	g_assert_no_error (error);
	g_assert_cmpint (pk_results_get_exit_code (results), ==, PK_EXIT_ENUM_SUCCESS);
	array = pk_results_get_details_array (results);
	g_assert_cmpint (array->len, ==, 1);
	g_clear_pointer (&array, g_ptr_array_unref);
	g_clear_object (&results);

	/* file list: the dummy backend reports the private copy the daemon handed it */
	results = pk_client_get_files_local (client, files, NULL, NULL, NULL, &error);
	g_assert_no_error (error);
	g_assert_cmpint (pk_results_get_exit_code (results), ==, PK_EXIT_ENUM_SUCCESS);
	array = pk_results_get_files_array (results);
	g_assert_cmpint (array->len, ==, 1);
	item = g_ptr_array_index (array, 0);
	split = pk_package_id_split (pk_files_get_package_id (item));
	g_assert_nonnull (split);
	g_assert_true (g_str_has_suffix (split[PK_PACKAGE_ID_DATA], "/0/powertop-1.8-1.fc8.rpm"));
	g_assert_nonnull (g_strstr_len (split[PK_PACKAGE_ID_DATA],
					-1,
					LOCALSTATEDIR "/cache/packagekit/staging/"));
	g_assert_cmpstr (split[PK_PACKAGE_ID_DATA], !=, rpm);
	g_clear_pointer (&array, g_ptr_array_unref);
	g_clear_object (&results);

	/* install it; the dummy backend takes two seconds */
	results = pk_client_install_files (client,
					   pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_NONE),
					   files,
					   NULL,
					   NULL,
					   NULL,
					   &error);
	g_assert_no_error (error);
	g_assert_cmpint (pk_results_get_exit_code (results), ==, PK_EXIT_ENUM_SUCCESS);
	g_clear_object (&results);

	/* not a package file: the job rejects it right before the backend would read it */
	files[0] = txt;
	results = pk_client_get_details_local (client, files, NULL, NULL, NULL, &error);
	g_assert_null (results);
	g_assert_nonnull (error);
	g_assert_nonnull (g_strstr_len (error->message, -1, "unsupported content type"));
	g_clear_error (&error);

	/* a file we cannot open never reaches the daemon */
	files[0] = (gchar *) "/nonexistent/foo.rpm";
	results = pk_client_get_details_local (client, files, NULL, NULL, NULL, &error);
	g_assert_null (results);
	g_assert_error (error, PK_CLIENT_ERROR, PK_CLIENT_ERROR_INVALID_INPUT);

	g_unlink (rpm);
	g_unlink (txt);
	g_rmdir (dir);
}

/**
 * pk_test_client_repo_file_new:
 * @id: the ID of the repository
 * @sections: the repository sections of the file
 *
 * Builds a repository file from the head of a file of the test corpus,
 * which has the description and a signing key called "main".
 *
 * Returns: (transfer full): the text of the repository file
 */
static gchar *
pk_test_client_repo_file_new (const gchar *id, const gchar *sections)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *filename = NULL;
	g_autofree gchar *data = NULL;
	g_auto(GStrv) head = NULL;
	g_auto(GStrv) parts = NULL;

	filename = g_build_filename (TESTDATADIR, "pkgrepo", "valid", "minimal.pkgrepo", NULL);
	g_file_get_contents (filename, &data, NULL, &error);
	g_assert_no_error (error);

	head = g_strsplit (data, "[repo.", 2);
	g_assert_cmpuint (g_strv_length (head), ==, 2);
	parts = g_strsplit (head[0], "\"org.example.product\"", 2);
	g_assert_cmpuint (g_strv_length (parts), ==, 2);
	return g_strconcat (parts[0], "\"", id, "\"", parts[1], sections, NULL);
}

static void
pk_test_client_repo_install_progress_cb (PkProgress *progress,
					 PkProgressType type,
					 gpointer user_data)
{
	PkRepoDetail **details = user_data;

	if (type == PK_PROGRESS_TYPE_REPO_DETAIL)
		g_set_object (details, pk_progress_get_repo_detail (progress));
}

/**
 * pk_test_client_repo_is_listed:
 * @client: the client to use
 * @repo_id: the ID of a repository
 * @enabled: (out) (optional): whether the repository is enabled
 *
 * Checks whether the backend knows a repository.
 *
 * Returns: %TRUE if the repository list has @repo_id
 */
static gboolean
pk_test_client_repo_is_listed (PkClient *client, const gchar *repo_id, gboolean *enabled)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(PkResults) results = NULL;
	g_autoptr(GPtrArray) repos = NULL;

	results = pk_client_get_repo_list (client, 0, NULL, NULL, NULL, &error);
	g_assert_no_error (error);
	repos = pk_results_get_repo_detail_array (results);
	for (guint i = 0; i < repos->len; i++) {
		PkRepoDetail *repo = g_ptr_array_index (repos, i);

		if (g_strcmp0 (pk_repo_detail_get_id (repo), repo_id) != 0)
			continue;
		if (enabled != NULL)
			*enabled = pk_repo_detail_get_enabled (repo);
		return TRUE;
	}
	return FALSE;
}

static void
pk_test_client_repo_install_func (void)
{
	const PkBitfield simulate = pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_SIMULATE);
	g_autoptr(GError) error = NULL;
	g_autoptr(PkClient) client = pk_client_new ();
	g_autoptr(PkResults) results = NULL;
	g_autoptr(PkRepoDetail) details = NULL;
	g_autoptr(GPtrArray) repos = NULL;
	g_autoptr(PkRepoDetail) details_failed = NULL;
	g_autofree gchar *file = NULL;
	g_autofree gchar *file_other_os = NULL;
	g_autofree gchar *file_newer = NULL;
	g_autofree gchar *policy = NULL;
	g_auto(GStrv) parts = NULL;
	const gchar *const *fingerprints;
	gboolean enabled = FALSE;

	/* the test root has an os-release with ID=pktest and VERSION_ID=1.2 */
	file = pk_test_client_repo_file_new ("org.example.e2e",
					     "[repo.\"dummy.pktest.1.2\"]\n"
					     "keys = [\"main\"]\n"
					     "url = \"https://packages.example.org/e2e/${ID}\"\n");

	/* a simulation reports the repository of the file and changes nothing */
	results = pk_client_repo_install (client, simulate, file, NULL, NULL, NULL, &error);
	g_assert_no_error (error);
	g_assert_nonnull (results);
	g_assert_cmpint (pk_results_get_exit_code (results), ==, PK_EXIT_ENUM_SUCCESS);
	repos = pk_results_get_repo_detail_array (results);
	g_assert_cmpuint (repos->len, ==, 1);
	details = g_object_ref (g_ptr_array_index (repos, 0));
	g_assert_false (pk_repo_detail_get_enabled (details));
	g_assert_cmpstr (pk_repo_detail_get_id (details), ==, "org.example.e2e");
	g_assert_cmpstr (pk_repo_detail_get_name (details), ==, "Example Product");
	g_assert_cmpstr (pk_repo_detail_get_vendor (details), ==, "Example Corp");
	g_assert_cmpstr (pk_repo_detail_get_url (details),
			 ==,
			 "https://packages.example.org/e2e/pktest");
	g_assert_cmpstr (pk_repo_detail_get_url_host (details), ==, "packages.example.org");
	fingerprints = pk_repo_detail_get_key_fingerprints (details);
	g_assert_nonnull (fingerprints);
	g_assert_cmpuint (g_strv_length ((gchar **) fingerprints), ==, 1);
	g_assert_cmpstr (fingerprints[0], ==, "51DC83D15C073ECF39148D0286EF591BC949F3D7");
	g_assert_null (pk_repo_detail_get_key_checksums (details));
	g_assert_false (pk_test_client_repo_is_listed (client, "org.example.e2e", NULL));
	g_clear_object (&results);

	/* an older policy on the system does not know the action to authorize with */
	g_file_get_contents ("/usr/share/polkit-1/actions/org.freedesktop.packagekit.policy",
			     &policy,
			     NULL,
			     NULL);
	if (policy == NULL || strstr (policy, "system-sources-install") == NULL) {
		g_test_skip ("the installed polkit policy lacks the system-sources-install action");
		return;
	}

	/* the repository is added, and then is one like any other */
	results = pk_client_repo_install (client, 0, file, NULL, NULL, NULL, &error);
	g_assert_no_error (error);
	g_assert_nonnull (results);
	g_assert_cmpint (pk_results_get_exit_code (results), ==, PK_EXIT_ENUM_SUCCESS);
	g_clear_object (&results);
	g_assert_true (pk_test_client_repo_is_listed (client, "org.example.e2e", &enabled));
	g_assert_true (enabled);

	results = pk_client_repo_enable (client,
					 "org.example.e2e",
					 FALSE,
					 NULL,
					 NULL,
					 NULL,
					 &error);
	g_assert_no_error (error);
	g_clear_object (&results);
	g_assert_true (pk_test_client_repo_is_listed (client, "org.example.e2e", &enabled));
	g_assert_false (enabled);

	/* nothing is replaced, not even a disabled repository */
	results = pk_client_repo_install (client, 0, file, NULL, NULL, NULL, &error);
	g_assert_error (error, PK_CLIENT_ERROR, 0xFF + PK_ERROR_ENUM_REPO_ALREADY_EXISTS);
	g_assert_null (results);
	g_clear_error (&error);

	results =
	    pk_client_repo_remove (client, 0, "org.example.e2e", FALSE, NULL, NULL, NULL, &error);
	g_assert_no_error (error);
	g_clear_object (&results);
	g_assert_false (pk_test_client_repo_is_listed (client, "org.example.e2e", NULL));

	/* a file for other systems fails, and its description comes with the progress */
	file_other_os = pk_test_client_repo_file_new (
	    "org.example.other",
	    "[repo.\"dummy.otheros.*\"]\n"
	    "keys = [\"main\"]\n"
	    "url = \"https://packages.example.org/other\"\n");
	results = pk_client_repo_install (client,
					  0,
					  file_other_os,
					  NULL,
					  pk_test_client_repo_install_progress_cb,
					  &details_failed,
					  &error);
	g_assert_error (error, PK_CLIENT_ERROR, 0xFF + PK_ERROR_ENUM_REPO_NOT_SUPPORTED_ON_OS);
	g_assert_null (results);
	g_clear_error (&error);
	g_assert_nonnull (details_failed);
	g_assert_cmpstr (pk_repo_detail_get_id (details_failed), ==, "org.example.other");
	g_assert_true (g_str_has_prefix (pk_repo_detail_get_help_url (details_failed),
					 "https://www.example.org/help/"));
	g_assert_null (pk_repo_detail_get_url (details_failed));
	g_assert_null (pk_repo_detail_get_key_fingerprints (details_failed));

	/* data that is no repository file */
	results = pk_client_repo_install (client,
					  simulate,
					  "not a repository file",
					  NULL,
					  NULL,
					  NULL,
					  &error);
	g_assert_error (error, PK_CLIENT_ERROR, 0xFF + PK_ERROR_ENUM_REPO_FILE_INVALID);
	g_assert_null (results);
	g_clear_error (&error);

	/* a file of a later format version */
	parts = g_strsplit (file, "format = 1\n", 2);
	g_assert_cmpuint (g_strv_length (parts), ==, 2);
	file_newer = g_strconcat (parts[0], "format = 2\n", parts[1], NULL);
	results = pk_client_repo_install (client, simulate, file_newer, NULL, NULL, NULL, &error);
	g_assert_error (error, PK_CLIENT_ERROR, 0xFF + PK_ERROR_ENUM_REPO_FILE_INVALID);
	g_assert_nonnull (strstr (error->message, "newer"));
	g_assert_null (results);
	g_clear_error (&error);

	/* no other flag than the one to simulate makes sense */
	results = pk_client_repo_install (
	    client,
	    pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_ONLY_DOWNLOAD),
	    file,
	    NULL,
	    NULL,
	    NULL,
	    &error);
	g_assert_nonnull (error);
	g_assert_null (results);
	g_assert_false (pk_test_client_repo_is_listed (client, "org.example.e2e", NULL));
}

/* the purge flag is a removal modifier: rejected for installs, passed on for removals */
static void
pk_test_client_purge_flag_func (void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(PkClient) client = pk_client_new ();
	g_autoptr(PkResults) results = NULL;
	g_auto(GStrv) package_ids = pk_package_ids_from_string ("powertop;1.8-1.fc8;i386;fedora;");
	const PkBitfield purge = pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_PURGE);

	results = pk_client_install_packages (client, purge, package_ids, NULL, NULL, NULL, &error);
	g_assert_error (error, PK_CLIENT_ERROR, PK_CLIENT_ERROR_NOT_SUPPORTED);
	g_assert_null (results);
	g_clear_error (&error);

	/* a flag nobody knows is refused as well, a backend would just ignore it */
	results = pk_client_install_packages (
	    client,
	    pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_LAST + 20),
	    package_ids,
	    NULL,
	    NULL,
	    NULL,
	    &error);
	g_assert_error (error, PK_CLIENT_ERROR, PK_CLIENT_ERROR_NOT_SUPPORTED);
	g_assert_null (results);
	g_clear_error (&error);

	/* the flags that pick what else gets removed make no sense when installing */
	results = pk_client_install_packages (
	    client,
	    pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_REMOVE_DEPENDENTS),
	    package_ids,
	    NULL,
	    NULL,
	    NULL,
	    &error);
	g_assert_error (error, PK_CLIENT_ERROR, PK_CLIENT_ERROR_NOT_SUPPORTED);
	g_assert_null (results);
	g_clear_error (&error);
	results = pk_client_install_packages (
	    client,
	    pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_AUTOREMOVE),
	    package_ids,
	    NULL,
	    NULL,
	    NULL,
	    &error);
	g_assert_error (error, PK_CLIENT_ERROR, PK_CLIENT_ERROR_NOT_SUPPORTED);
	g_assert_null (results);
	g_clear_error (&error);

	/* the dummy backend ignores the flag and fails its removal the usual way */
	results = pk_client_remove_packages (
	    client,
	    purge | pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_REMOVE_DEPENDENTS),
	    package_ids,
	    NULL,
	    NULL,
	    NULL,
	    &error);
	g_assert_nonnull (error);
	g_assert_nonnull (strstr (error->message, "No network"));
}

static void
pk_test_client_system_upgrades_func (void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(PkClient) client = pk_client_new ();
	g_autoptr(PkResults) results = NULL;
	g_autoptr(GPtrArray) upgrades = NULL;
	PkSystemUpgrade *item;

	/* the dummy backend only reports upgrades when asked to */
	results = pk_client_repo_set_data (client,
					   "dummy",
					   "use-system-upgrade",
					   "1",
					   NULL,
					   NULL,
					   NULL,
					   &error);
	g_assert_no_error (error);
	g_assert_nonnull (results);
	g_clear_object (&results);

	results = pk_client_get_system_upgrades (client, NULL, NULL, NULL, &error);
	g_assert_no_error (error);
	g_assert_nonnull (results);
	upgrades = pk_results_get_system_upgrade_array (results);
	g_assert_cmpuint (upgrades->len, ==, 2);

	/* everything the backend reported survives the vardict round trip */
	item = g_ptr_array_index (upgrades, 0);
	g_assert_cmpstr (pk_system_upgrade_get_id (item), ==, "fedora-42");
	g_assert_cmpstr (pk_system_upgrade_get_os_id (item), ==, "org.fedoraproject.fedora");
	g_assert_cmpstr (pk_system_upgrade_get_version (item), ==, "42");
	g_assert_cmpstr (pk_system_upgrade_get_name (item), ==, "Fedora 42");
	g_assert_cmpstr (pk_system_upgrade_get_summary (item),
			 ==,
			 "The latest stable Fedora release");
	g_assert_cmpint (pk_system_upgrade_get_kind (item), ==, PK_RELEASE_KIND_ENUM_STABLE);
	g_assert_cmpuint (pk_system_upgrade_get_download_size (item), ==, 1500000000);
	g_assert_cmpstr (pk_system_upgrade_get_url (item),
			 ==,
			 "https://fedoraproject.org/wiki/Releases/42");

	/* the backend left os-id unset, so the daemon filled in the running OS */
	item = g_ptr_array_index (upgrades, 1);
	g_assert_cmpstr (pk_system_upgrade_get_id (item), ==, "fedora-43-beta");
	g_assert_nonnull (pk_system_upgrade_get_os_id (item));
	g_assert_cmpstr (pk_system_upgrade_get_os_id (item), !=, "");
	g_assert_cmpstr (pk_system_upgrade_get_version (item), ==, "43");
	g_assert_null (pk_system_upgrade_get_summary (item));
	g_assert_cmpint (pk_system_upgrade_get_kind (item), ==, PK_RELEASE_KIND_ENUM_DEVELOPMENT);
	g_assert_cmpuint (pk_system_upgrade_get_download_size (item), ==, 0);
	g_assert_null (pk_system_upgrade_get_url (item));
	g_clear_object (&results);

	/* UpgradeSystem takes the ID from the list; simulate so nothing is changed */
	results = pk_client_upgrade_system (client,
					    pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_SIMULATE),
					    "fedora-42",
					    NULL,
					    NULL,
					    NULL,
					    &error);
	g_assert_no_error (error);
	g_assert_nonnull (results);
	g_assert_cmpint (pk_results_get_exit_code (results), ==, PK_EXIT_ENUM_SUCCESS);
	g_clear_object (&results);

	/* an ID that would be rejected as a filename component is refused */
	results = pk_client_upgrade_system (client,
					    pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_SIMULATE),
					    "../etc",
					    NULL,
					    NULL,
					    NULL,
					    &error);
	g_assert_nonnull (error);
	g_assert_null (results);
	g_clear_error (&error);

	results = pk_client_repo_set_data (client,
					   "dummy",
					   "use-system-upgrade",
					   "0",
					   NULL,
					   NULL,
					   NULL,
					   &error);
	g_assert_no_error (error);
}

static void
pk_test_client_cancellation_func (void)
{
	g_auto(GStrv)
		   package_ids = pk_package_ids_from_string ("glib2;2.14.0;i386;fedora;&powertop");
	g_autoptr(PkClient) client = NULL;
	gboolean idle;
	const unsigned int n_iterations = g_test_thorough () ? 500 : 250;

	/* get client */
	client = pk_client_new ();
	g_signal_connect (client, "notify::idle", G_CALLBACK (pk_test_client_notify_idle_cb), NULL);
	g_assert_nonnull (client);

	/* check idle */
	g_object_get (client, "idle", &idle, NULL);
	g_assert_true (idle);

	/* Try resolving a package in a loop, cancelling just after making the
	 * call, to exercise the cancellation paths during setup of a
	 * task/PkClientState. */
	for (unsigned int i = 0; i < n_iterations; i++) {
		g_autoptr(GCancellable) cancellable = g_cancellable_new ();
		g_autoptr(GSource) idle_source = g_idle_source_new ();
		g_autoptr(GAsyncResult) async_result = NULL;
		g_autoptr(PkResults) results = NULL;
		g_autoptr(GError) local_error = NULL;
		g_autofree char *tid = NULL;
		g_autofree char ***tid_wrapper = NULL;

		/* Sometimes we want to test cancelling after the TID is set
		 * (the first D-Bus call by the client library). Waiting in an
		 * idle callback is never going to trigger that, so delay when
		 * we attach the idle source. */
		const gboolean cancel_after_tid_set = ((i % 2) == 0);

		/* We also want to catch progress callbacks after async_result_cb()
		 * has been called, so force a use-after-free in that case by
		 * using a heap-allocated pointer for progress user data and
		 * freeing it at the end of the iteration. */
		tid_wrapper = g_new0 (char **, 1);
		*tid_wrapper = &tid;

		g_debug ("%s: Iteration %u", G_STRFUNC, i);

		pk_client_resolve_async (client,
					 pk_bitfield_value (PK_FILTER_ENUM_INSTALLED),
					 package_ids,
					 cancellable,
					 (PkProgressCallback) cancellation_progress_cb,
					 tid_wrapper,
					 (GAsyncReadyCallback) async_result_cb,
					 &async_result);

		g_source_set_callback (idle_source, idle_cancel_cb, cancellable, NULL);
		if (!cancel_after_tid_set)
			g_source_attach (idle_source, NULL);

		while (async_result == NULL && tid == NULL)
			g_main_context_iteration (NULL, TRUE);

		if (cancel_after_tid_set)
			g_source_attach (idle_source, NULL);

		while (async_result == NULL)
			g_main_context_iteration (NULL, TRUE);

		/* Process the results; this could either be a cancelled error
		 * or success, depending on timing. */
		results = pk_client_generic_finish (client, async_result, &local_error);

		if (results == NULL) {
			g_assert_error (local_error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
		} else {
			PkExitEnum exit_enum = pk_results_get_exit_code (results);
			g_assert_cmpint (exit_enum, ==, PK_EXIT_ENUM_SUCCESS);
		}

		/* check idle */
		g_object_get (client, "idle", &idle, NULL);
		g_assert_true (idle);

		g_source_destroy (idle_source);
	}

	/* check idle */
	g_object_get (client, "idle", &idle, NULL);
	g_assert_true (idle);
}

static void
pk_test_console_func (void)
{
	gboolean ret;

	/* get prompt 1 */
	ret = pk_console_get_prompt ("press enter", TRUE);
	g_assert (ret);

	/* get prompt 2 */
	ret = pk_console_get_prompt ("press enter", TRUE);
	g_assert (ret);

	/* get prompt 3 */
	ret = pk_console_get_prompt ("press Y", TRUE);
	g_assert (ret);

	/* get prompt 3 */
	ret = pk_console_get_prompt ("press N", TRUE);
	g_assert (!ret);
}

static guint _refcount = 0;

static void
pk_test_control_get_tid_cb (GObject *object, GAsyncResult *res, gpointer user_data)
{
	PkControl *control = PK_CONTROL (object);
	GError *error = NULL;
	gchar *tid;

	/* get the result */
	tid = pk_control_get_tid_finish (control, res, &error);
	g_assert_no_error (error);
	g_assert (tid != NULL);

	g_debug ("tid = %s", tid);
	g_free (tid);
	if (--_refcount == 0)
		_g_test_loop_quit ();
}

static void
pk_test_control_get_properties_cb (GObject *object, GAsyncResult *res, gpointer user_data)
{
	PkControl *control = PK_CONTROL (object);
	GError *error = NULL;
	gboolean ret;
	PkBitfield roles;
	PkBitfield filters;
	PkBitfield groups;
	gchar **mime_types;
	gchar *text;

	/* get the result */
	ret = pk_control_get_properties_finish (control, res, &error);
	g_assert_no_error (error);
	g_assert (ret);

	/* get values */
	g_object_get (control,
		      "mime-types",
		      &mime_types,
		      "roles",
		      &roles,
		      "filters",
		      &filters,
		      "groups",
		      &groups,
		      NULL);

	/* check mime_types */
	text = g_strjoinv (";", mime_types);
	g_assert_cmpstr (text, ==, "application/x-rpm;application/x-deb");
	g_free (text);
	g_strfreev (mime_types);

	/* check roles */
	text = pk_role_bitfield_to_string (roles);
	g_assert_cmpstr (
	    text,
	    ==,
	    "cancel;get-dependencies;get-details;get-files;get-packages;get-repo-list;"
	    "get-dependents;get-update-detail;get-updates;install-files;install-packages;"
	    "trust-signing-key;"
	    "refresh-cache;remove-packages;repo-enable;repo-set-data;resolve;"
	    "search-details;search-file;search-group;search-name;update-packages;"
	    "what-provides;download-packages;get-system-upgrades;"
	    "get-history;repair-system;get-details-local;"
	    "get-files-local;repo-remove;upgrade-system;repo-install");
	g_free (text);

	/* check filters */
	text = pk_filter_bitfield_to_string (filters);
	g_assert_cmpstr (text, ==, "installed;devel;application");
	g_free (text);

	/* check groups */
	text = pk_group_bitfield_to_string (groups);
	g_assert_cmpstr (text, ==, "accessibility;games;system");
	g_debug ("groups = %s", text);

	g_free (text);

	if (--_refcount == 0)
		_g_test_loop_quit ();
}

static void
pk_test_control_get_time_since_action_cb (GObject *object, GAsyncResult *res, gpointer user_data)
{
	PkControl *control = PK_CONTROL (object);
	GError *error = NULL;
	guint seconds;

	/* get the result */
	seconds = pk_control_get_time_since_action_finish (control, res, &error);
	g_assert_no_error (error);
	g_assert_cmpint (seconds, !=, 0);

	_g_test_loop_quit ();
}

static void
pk_test_control_func (void)
{
	PkControl *control;
	guint version;
	GError *error = NULL;
	gboolean ret;
	gchar *text;
	PkBitfield roles;
	guint i;
	const guint LOOP_SIZE = 5;

	/* get control */
	control = pk_control_new ();
	g_assert (control != NULL);

	/* get TID async */
	_refcount = 1;
	pk_control_get_tid_async (control,
				  NULL,
				  NULL,
				  (GAsyncReadyCallback) pk_test_control_get_tid_cb,
				  NULL);
	_g_test_loop_run_with_timeout (5000);
	g_debug ("got tid in %f", g_test_timer_elapsed ());

	/* get multiple TIDs async */
	_refcount = LOOP_SIZE;
	for (i = 0; i < _refcount; i++) {
		g_debug ("getting #%i", i + 1);
		pk_control_get_tid_async (control,
					  NULL,
					  NULL,
					  (GAsyncReadyCallback) pk_test_control_get_tid_cb,
					  NULL);
	}
	_g_test_loop_run_with_timeout (5000);
	g_debug ("got %i tids in %f", LOOP_SIZE, g_test_timer_elapsed ());

	/* get properties async */
	_refcount = 1;
	pk_control_get_properties_async (control,
					 NULL,
					 (GAsyncReadyCallback) pk_test_control_get_properties_cb,
					 NULL);
	_g_test_loop_run_with_timeout (5000);
	g_debug ("got properties types in %f", g_test_timer_elapsed ());

	/* get properties async (again, to test caching) */
	_refcount = 1;
	pk_control_get_properties_async (control,
					 NULL,
					 (GAsyncReadyCallback) pk_test_control_get_properties_cb,
					 NULL);
	_g_test_loop_run_with_timeout (5000);
	g_debug ("got properties in %f", g_test_timer_elapsed ());

	/* do multiple requests async */
	_refcount = LOOP_SIZE * 4;
	for (i = 0; i < _refcount; i++) {
		g_debug ("getting #%i", i + 1);
		pk_control_get_tid_async (control,
					  NULL,
					  NULL,
					  (GAsyncReadyCallback) pk_test_control_get_tid_cb,
					  NULL);
		pk_control_get_properties_async (
		    control,
		    NULL,
		    (GAsyncReadyCallback) pk_test_control_get_properties_cb,
		    NULL);
		pk_control_get_tid_async (control,
					  NULL,
					  NULL,
					  (GAsyncReadyCallback) pk_test_control_get_tid_cb,
					  NULL);
		pk_control_get_properties_async (
		    control,
		    NULL,
		    (GAsyncReadyCallback) pk_test_control_get_properties_cb,
		    NULL);
	}
	_g_test_loop_run_with_timeout (5000);
	g_debug ("got %i 2*properties and 2*tids in %f", LOOP_SIZE, g_test_timer_elapsed ());

	/* get time since async */
	pk_control_get_time_since_action_async (
	    control,
	    PK_ROLE_ENUM_GET_UPDATES,
	    NULL,
	    (GAsyncReadyCallback) pk_test_control_get_time_since_action_cb,
	    NULL);
	_g_test_loop_run_with_timeout (5000);
	g_debug ("got get time since in %f", g_test_timer_elapsed ());

	/* version major */
	g_object_get (control, "version-major", &version, NULL);
	g_assert_cmpint (version, ==, PK_MAJOR_VERSION);

	/* version minor */
	g_object_get (control, "version-minor", &version, NULL);
	g_assert_cmpint (version, ==, PK_MINOR_VERSION);

	/* version micro */
	g_object_get (control, "version-micro", &version, NULL);
	g_assert_cmpint (version, ==, PK_MICRO_VERSION);

	/* get properties sync */
	ret = pk_control_get_properties (control, NULL, &error);
	g_assert_no_error (error);
	g_assert (ret);

	/* get data */
	g_object_get (control, "roles", &roles, NULL);

	/* check data */
	text = pk_role_bitfield_to_string (roles);
	g_assert_cmpstr (
	    text,
	    ==,
	    "cancel;get-dependencies;get-details;get-files;get-packages;get-repo-list;"
	    "get-dependents;get-update-detail;get-updates;install-files;install-packages;"
	    "trust-signing-key;"
	    "refresh-cache;remove-packages;repo-enable;repo-set-data;resolve;"
	    "search-details;search-file;search-group;search-name;update-packages;"
	    "what-provides;download-packages;get-system-upgrades;"
	    "get-history;repair-system;get-details-local;"
	    "get-files-local;repo-remove;upgrade-system;repo-install");
	g_free (text);

	g_object_unref (control);
}

static void
pk_test_package_sack_resolve_cb (GObject *object, GAsyncResult *res, gpointer user_data)
{
	PkPackageSack *sack = PK_PACKAGE_SACK (object);
	GError *error = NULL;
	gboolean ret;

	/* get the result */
	ret = pk_package_sack_merge_generic_finish (sack, res, &error);
	g_assert_no_error (error);
	g_assert (ret);

	_g_test_loop_quit ();
}

static void
pk_test_package_sack_details_cb (GObject *object, GAsyncResult *res, gpointer user_data)
{
	PkPackageSack *sack = PK_PACKAGE_SACK (object);
	GError *error = NULL;
	gboolean ret;

	/* get the result */
	ret = pk_package_sack_merge_generic_finish (sack, res, &error);
	g_assert_no_error (error);
	g_assert (ret);

	_g_test_loop_quit ();
}

static void
pk_test_package_sack_update_detail_cb (GObject *object, GAsyncResult *res, gpointer user_data)
{
	PkPackageSack *sack = PK_PACKAGE_SACK (object);
	GError *error = NULL;
	gboolean ret;

	/* get the result */
	ret = pk_package_sack_merge_generic_finish (sack, res, &error);
	g_assert_no_error (error);
	g_assert (ret);

	_g_test_loop_quit ();
}

/*
 * pk_test_package_sack_filter_cb:
 **/
static gboolean
pk_test_package_sack_filter_cb (PkPackage *package, gpointer user_data)
{
	if (pk_package_get_info (package) == PK_INFO_ENUM_UNKNOWN)
		return FALSE;
	return TRUE;
}

static void
pk_test_package_sack_func (void)
{
	gboolean ret;
	PkPackageSack *sack;
	PkPackage *package;
	gchar *text;
	GPtrArray *issues;
	PkIssue *issue;
	guint size;
	PkInfoEnum info = PK_INFO_ENUM_UNKNOWN;
	guint64 bytes;

	sack = pk_package_sack_new ();
	g_assert (sack != NULL);

	/* get size of unused package sack */
	size = pk_package_sack_get_size (sack);
	g_assert (size == 0);

	/* remove package not present */
	ret = pk_package_sack_remove_package_by_id (sack, "powertop;1.8-1.fc8;i386;fedora;");
	g_assert (!ret);

	/* find package not present */
	package = pk_package_sack_find_by_id (sack, "powertop;1.8-1.fc8;i386;fedora;");
	g_assert (package == NULL);

	/* add package */
	ret = pk_package_sack_add_package_by_id (sack, "powertop;1.8-1.fc8;i386;fedora;", NULL);
	g_assert (ret);

	/* get size of package sack */
	size = pk_package_sack_get_size (sack);
	g_assert (size == 1);

	/* merge resolve results */
	pk_package_sack_resolve_async (sack,
				       NULL,
				       NULL,
				       NULL,
				       (GAsyncReadyCallback) pk_test_package_sack_resolve_cb,
				       NULL);
	_g_test_loop_run_with_timeout (5000);
	g_debug ("resolved in %f", g_test_timer_elapsed ());

	/* find package which is present */
	package = pk_package_sack_find_by_id (sack, "powertop;1.8-1.fc8;i386;fedora;");
	g_assert (package != NULL);

	/* check new summary */
	g_object_get (package, "info", &info, "summary", &text, NULL);
	g_assert_cmpstr (text, ==, "Power consumption monitor");

	/* check new info */
	g_assert_cmpint (info, ==, PK_INFO_ENUM_INSTALLED);

	g_free (text);
	g_object_unref (package);

	/* merge details results */
	pk_package_sack_get_details_async (sack,
					   NULL,
					   NULL,
					   NULL,
					   (GAsyncReadyCallback) pk_test_package_sack_details_cb,
					   NULL);
	_g_test_loop_run_with_timeout (5000);
	g_debug ("got details in %f", g_test_timer_elapsed ());

	/* find package which is present */
	package = pk_package_sack_find_by_id (sack, "powertop;1.8-1.fc8;i386;fedora;");
	g_assert (package != NULL);

	/* check new url */
	g_object_get (package, "url", &text, NULL);
	g_assert_cmpstr (text, ==, "http://live.gnome.org/powertop");
	g_object_unref (package);
	g_free (text);

	/* merge update detail results */
	pk_package_sack_get_update_detail_async (
	    sack,
	    NULL,
	    NULL,
	    NULL,
	    (GAsyncReadyCallback) pk_test_package_sack_update_detail_cb,
	    NULL);
	_g_test_loop_run_with_timeout (5000);
	g_debug ("got update detail in %f", g_test_timer_elapsed ());

	/* find package which is present */
	package = pk_package_sack_find_by_id (sack, "powertop;1.8-1.fc8;i386;fedora;");
	g_assert (package != NULL);

	/* check the issue references survived the round trip */
	g_object_get (package, "update-issues", &issues, NULL);
	g_assert_nonnull (issues);
	g_assert_cmpuint (issues->len, ==, 2);
	issue = g_ptr_array_index (issues, 0);
	g_assert_cmpint (pk_issue_get_kind (issue), ==, PK_ISSUE_KIND_ENUM_ADVISORY);
	g_assert_cmpstr (pk_issue_get_url (issue), ==, "http://www.distro-update.org/page?moo");
	g_assert_null (pk_issue_get_id (issue));
	g_assert_null (pk_issue_get_title (issue));
	issue = g_ptr_array_index (issues, 1);
	g_assert_cmpint (pk_issue_get_kind (issue), ==, PK_ISSUE_KIND_ENUM_GENERIC);
	g_assert_cmpstr (pk_issue_get_id (issue), ==, "12344");
	g_assert_cmpstr (pk_issue_get_title (issue), ==, "crash on startup");
	g_ptr_array_unref (issues);

	g_object_unref (package);

	/* chck size in bytes */
	bytes = pk_package_sack_get_total_bytes (sack);
	g_assert_cmpint (bytes, ==, 103424);

	/* remove package */
	ret = pk_package_sack_remove_package_by_id (sack, "powertop;1.8-1.fc8;i386;fedora;");
	g_assert (ret);

	/* get size of package sack */
	size = pk_package_sack_get_size (sack);
	g_assert_cmpint (size, ==, 0);

	/* remove already removed package */
	ret = pk_package_sack_remove_package_by_id (sack, "powertop;1.8-1.fc8;i386;fedora;");
	g_assert (!ret);

	/* remove by filter */
	pk_package_sack_add_package_by_id (sack, "powertop;1.8-1.fc8;i386;fedora;", NULL);
	pk_package_sack_add_package_by_id (sack, "powertop-debuginfo;1.8-1.fc8;i386;fedora;", NULL);
	ret = pk_package_sack_remove_by_filter (sack, pk_test_package_sack_filter_cb, NULL);
	g_assert (ret);

	/* check all removed */
	size = pk_package_sack_get_size (sack);
	g_assert_cmpint (size, ==, 0);

	g_object_unref (sack);
}

static void
pk_test_task_install_packages_cb (GObject *object, GAsyncResult *res, gpointer user_data)
{
	PkTask *task = PK_TASK (object);
	g_autoptr(GError) error = NULL;
	g_autoptr(PkResults) results = NULL;

	/* get the results */
	results = pk_task_generic_finish (task, res, &error);
	g_assert (results == NULL);
	g_assert_cmpstr (error->message, ==, "could not do untrusted question as no klass support");

	_g_test_loop_quit ();
}

static void
pk_test_task_progress_cb (PkProgress *progress, PkProgressType type, gpointer user_data)
{
	PkStatusEnum status;
	if (type == PK_PROGRESS_TYPE_STATUS) {
		g_object_get (progress, "status", &status, NULL);
		g_debug ("now %s", pk_status_enum_to_string (status));
	}
}

static void
pk_test_task_func (void)
{
	PkTask *task;
	gchar **package_ids;

	task = pk_task_new ();
	g_assert (task != NULL);

	/* install package */
	package_ids = pk_package_ids_from_id ("glib2;2.14.0;i386;fedora;");
	pk_task_install_packages_async (task,
					package_ids,
					NULL,
					(PkProgressCallback) pk_test_task_progress_cb,
					NULL,
					(GAsyncReadyCallback) pk_test_task_install_packages_cb,
					NULL);
	g_strfreev (package_ids);
	_g_test_loop_run_with_timeout (150000);
	g_debug ("installed in %f", g_test_timer_elapsed ());

	g_object_unref (task);
}

static void
pk_test_task_text_install_packages_cb (GObject *object, GAsyncResult *res, gpointer user_data)
{
	PkTaskText *task = PK_TASK_TEXT (object);
	GError *error = NULL;
	PkResults *results;
	PkExitEnum exit_enum;
	GPtrArray *packages;

	/* get the results */
	results = pk_task_generic_finish (PK_TASK (task), res, &error);
	g_assert_no_error (error);
	g_assert (results != NULL);

	exit_enum = pk_results_get_exit_code (results);
	g_assert_cmpint (exit_enum, ==, PK_EXIT_ENUM_SUCCESS);

	/* installing gtkhtml2 (replacing downloading) and installing gtkhtml2-devel;
	 * the duplicate emission of gtkhtml2-devel is dropped by the daemon */
	packages = pk_results_get_package_array (results);
	g_assert (packages != NULL);
	g_assert_cmpint (packages->len, ==, 2);

	g_ptr_array_unref (packages);

	g_debug ("results exit enum = %s", pk_exit_enum_to_string (exit_enum));

	if (results != NULL)
		g_object_unref (results);
	_g_test_loop_quit ();
}

static void
pk_test_task_text_progress_cb (PkProgress *progress, PkProgressType type, gpointer user_data)
{
	PkStatusEnum status;
	if (type == PK_PROGRESS_TYPE_STATUS) {
		g_object_get (progress, "status", &status, NULL);
		g_debug ("now %s", pk_status_enum_to_string (status));
	}
}

static void
pk_test_task_text_func (void)
{
	PkTaskText *task;
	gchar **package_ids;

	task = pk_task_text_new ();
	g_assert (task != NULL);

	/* For testing, you will need to manually do:
	pkcon repo-set-data dummy use-gpg 1
	pkcon repo-set-data dummy use-eula 1
	*/

	/* install package */
	package_ids = pk_package_ids_from_id ("vips-doc;7.12.4-2.fc8;noarch;linva;");
	pk_task_install_packages_async (PK_TASK (task),
					package_ids,
					NULL,
					(PkProgressCallback) pk_test_task_text_progress_cb,
					NULL,
					(GAsyncReadyCallback) pk_test_task_text_install_packages_cb,
					NULL);
	g_strfreev (package_ids);
	_g_test_loop_run_with_timeout (150000);
	g_debug ("installed in %f", g_test_timer_elapsed ());

	g_object_unref (task);
}

static void
pk_test_task_wrapper_install_packages_cb (GObject *object, GAsyncResult *res, gpointer user_data)
{
	PkTaskWrapper *task = PK_TASK_WRAPPER (object);
	GError *error = NULL;
	PkResults *results;
	PkExitEnum exit_enum;
	GPtrArray *packages;

	/* get the results */
	results = pk_task_generic_finish (PK_TASK (task), res, &error);
	g_assert_no_error (error);
	g_assert (results != NULL);

	exit_enum = pk_results_get_exit_code (results);
	g_assert_cmpint (exit_enum, ==, PK_EXIT_ENUM_SUCCESS);

	/* installing gtkhtml2 (replacing downloading) and installing gtkhtml2-devel;
	 * the duplicate emission of gtkhtml2-devel is dropped by the daemon */
	packages = pk_results_get_package_array (results);
	g_assert (packages != NULL);
	g_assert_cmpint (packages->len, ==, 2);

	g_ptr_array_unref (packages);

	g_debug ("results exit enum = %s", pk_exit_enum_to_string (exit_enum));

	if (results != NULL)
		g_object_unref (results);
	_g_test_loop_quit ();
}

static void
pk_test_task_wrapper_progress_cb (PkProgress *progress, PkProgressType type, gpointer user_data)
{
	PkStatusEnum status;
	if (type == PK_PROGRESS_TYPE_STATUS) {
		g_object_get (progress, "status", &status, NULL);
		g_debug ("now %s", pk_status_enum_to_string (status));
	}
}

static void
pk_test_task_wrapper_func (void)
{
	PkTaskWrapper *task;
	gchar **package_ids;

	task = pk_task_wrapper_new ();
	g_assert (task != NULL);

	/* install package */
	package_ids = pk_package_ids_from_id ("vips-doc;7.12.4-2.fc8;noarch;linva;");
	pk_task_install_packages_async (
	    PK_TASK (task),
	    package_ids,
	    NULL,
	    (PkProgressCallback) pk_test_task_wrapper_progress_cb,
	    NULL,
	    (GAsyncReadyCallback) pk_test_task_wrapper_install_packages_cb,
	    NULL);
	g_strfreev (package_ids);
	_g_test_loop_run_with_timeout (150000);
	g_debug ("installed in %f", g_test_timer_elapsed ());

	g_object_unref (task);
}

guint _added = 0;
guint _removed = 0;
//guint _refcount = 0;

static void
pk_test_transaction_list_resolve_cb (GObject *object, GAsyncResult *res, gpointer user_data)
{
	PkClient *client = PK_CLIENT (object);
	GError *error = NULL;
	PkResults *results = NULL;
	PkExitEnum exit_enum;

	/* get the results */
	results = pk_client_generic_finish (client, res, &error);
	g_assert_no_error (error);
	g_assert (results != NULL);

	exit_enum = pk_results_get_exit_code (results);
	g_assert_cmpint (exit_enum, ==, PK_EXIT_ENUM_SUCCESS);

	if (results != NULL)
		g_object_unref (results);
	if (--_refcount == 0)
		_g_test_loop_quit ();
}

static void
pk_test_transaction_list_added_cb (PkTransactionList *tlist, const gchar *tid, gpointer user_data)
{
	g_debug ("added %s", tid);
	_added++;
}

static void
pk_test_transaction_list_removed_cb (PkTransactionList *tlist, const gchar *tid, gpointer user_data)
{
	g_debug ("removed %s", tid);
	_removed++;
}

static gboolean
pk_transaction_list_delay_cb (gpointer user_data)
{
	_g_test_loop_quit ();
	return FALSE;
}

static void
pk_test_transaction_list_func (void)
{
	PkTransactionList *tlist;
	PkClient *client;
	gchar **package_ids;

	/* get transaction_list object */
	tlist = pk_transaction_list_new ();
	g_assert (tlist != NULL);
	g_signal_connect (tlist, "added", G_CALLBACK (pk_test_transaction_list_added_cb), NULL);
	g_signal_connect (tlist, "removed", G_CALLBACK (pk_test_transaction_list_removed_cb), NULL);

	/* get client */
	client = pk_client_new ();
	g_assert (client != NULL);

	/* resolve package */
	package_ids = pk_package_ids_from_string ("glib2;2.14.0;i386;fedora;&powertop");
	_refcount = 2;
	pk_client_resolve_async (client,
				 pk_bitfield_value (PK_FILTER_ENUM_INSTALLED),
				 package_ids,
				 NULL,
				 NULL,
				 NULL,
				 (GAsyncReadyCallback) pk_test_transaction_list_resolve_cb,
				 NULL);
	pk_client_resolve_async (client,
				 pk_bitfield_value (PK_FILTER_ENUM_NOT_INSTALLED),
				 package_ids,
				 NULL,
				 NULL,
				 NULL,
				 (GAsyncReadyCallback) pk_test_transaction_list_resolve_cb,
				 NULL);
	g_strfreev (package_ids);
	_g_test_loop_run_with_timeout (15000);
	g_debug ("resolved in %f", g_test_timer_elapsed ());

	/* wait for remove */
	g_timeout_add (100, G_SOURCE_FUNC (pk_transaction_list_delay_cb), NULL);
	_g_test_loop_run_with_timeout (15000);
	g_debug ("resolved in %f", g_test_timer_elapsed ());

	/* correct number of added signals */
	g_assert_cmpint (_added, ==, 2);

	/* correct number of removed signals */
	g_assert_cmpint (_removed, ==, 2);

	g_object_unref (tlist);
	g_object_unref (client);
}

/*
 * pk_test_load_root_dir:
 *
 * Finds the fake root the daemon is configured with, so this test can see what
 * the daemon does to the system. The test runner hands the daemon a
 * configuration derived for the run and names it in PK_TEST_CONF_FILE; without
 * that, use the one generated in the build tree.
 */
static void
pk_test_load_root_dir (void)
{
	const gchar *conf_file;
	g_autoptr(GKeyFile) conf = g_key_file_new ();
	g_autoptr(GError) error = NULL;

	conf_file = g_getenv ("PK_TEST_CONF_FILE");
	if (conf_file == NULL || conf_file[0] == '\0')
		conf_file = PK_TEST_CONF_FILE;
	g_key_file_load_from_file (conf, conf_file, G_KEY_FILE_NONE, &error);
	g_assert_no_error (error);

	_test_root_dir = g_key_file_get_string (conf, "Daemon", "RootDir", NULL);
	g_assert_nonnull (_test_root_dir);
	g_assert_cmpstr (_test_root_dir, !=, "/");
}

int
main (int argc, char **argv)
{
	g_test_init (&argc, &argv, NULL);

	pk_debug_set_verbose (TRUE);
	pk_debug_add_log_domain (G_LOG_DOMAIN);

	/* some libraries need to know */
	g_setenv ("PK_SELF_TEST", "1", TRUE);
	g_setenv ("PK_TEST_DATA_DIR", TESTDATADIR, TRUE);

	/* the daemon under test never touches the real system */
	pk_test_load_root_dir ();

	/* tests go here */
	g_test_add_func ("/libpackagekit/offline", pk_test_offline_func);
	g_test_add_func ("/libpackagekit/control", pk_test_control_func);
	g_test_add_func ("/libpackagekit/transaction-list", pk_test_transaction_list_func);
	g_test_add_func ("/libpackagekit/client-helper", pk_test_client_helper_func);
	g_test_add_func ("/libpackagekit/client", pk_test_client_func);
	g_test_add_func ("/libpackagekit/client/cancellation", pk_test_client_cancellation_func);
	g_test_add_func ("/libpackagekit/client/local-files", pk_test_client_local_files_func);
	g_test_add_func ("/libpackagekit/client/purge-flag", pk_test_client_purge_flag_func);
	g_test_add_func ("/libpackagekit/client/repo-install", pk_test_client_repo_install_func);
	g_test_add_func ("/libpackagekit/client/system-upgrades",
			 pk_test_client_system_upgrades_func);
	g_test_add_func ("/libpackagekit/package-sack", pk_test_package_sack_func);
	g_test_add_func ("/libpackagekit/task", pk_test_task_func);
	g_test_add_func ("/libpackagekit/task-wrapper", pk_test_task_wrapper_func);
	g_test_add_func ("/libpackagekit/task-text", pk_test_task_text_func);
	g_test_add_func ("/libpackagekit/console", pk_test_console_func);

	return g_test_run ();
}
