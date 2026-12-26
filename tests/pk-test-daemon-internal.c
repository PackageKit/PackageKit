/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 *
 * Copyright (C) 2007-2011 Richard Hughes <richard@hughsie.com>
 * Copyright (C) 2011-2014 Matthias Klumpp <matthias@tenstral.net>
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

#include <config.h>

#include <fcntl.h>
#include <unistd.h>
#include <utime.h>
#include <gio/gunixfdlist.h>
#include <glib.h>
#include <glib-object.h>
#include <glib/gstdio.h>

#include "pk-backend.h"
#include "pk-backend-spawn.h"
#include "pk-backend-protocol.h"
#include "pk-dbus.h"
#include "pk-engine.h"
#include "pk-offline-utils.h"
#include "pk-proxy-store.h"
#include "pk-transaction-db.h"
#include "pk-transaction.h"
#include "pk-transaction-private.h"
#include "pk-scheduler.h"
#include "pk-shared.h"

#include <pk-json-private.h>

#define PK_TRANSACTION_ERROR_INPUT_INVALID 14
#define GET_DETAILS_TEST_DATA                                            \
	"details\tgimp;3.0.4-84;x86_64;Solus;\tGNU Image Manipulation "  \
	"Program\tGPL-3.0-or-later\tmultimedia\tGIMP is a mature image " \
	"editor.\thttps://www.gimp.org/\t"

/**
 * pk_test_conf_new:
 *
 * Loads the configuration generated for running from the build tree, which
 * points the backend loader at the modules built here.
 */
static GKeyFile *
pk_test_conf_new (void)
{
	GKeyFile *conf = g_key_file_new ();
	g_autoptr(GError) error = NULL;

	g_key_file_load_from_file (conf, PK_TEST_CONF_FILE, G_KEY_FILE_NONE, &error);
	g_assert_no_error (error);

	return conf;
}

/*
 * pk_test_remove_transaction_db:
 *
 * Deletes the transaction database a previous run may have left behind, so
 * the tests start from an empty one.
 */
static void
pk_test_remove_transaction_db (void)
{
	const gchar *filename;
	g_autoptr(GKeyFile) conf = pk_test_conf_new ();
	g_autoptr(PkTransactionDb) db = pk_transaction_db_new (conf);

	filename = pk_transaction_db_get_filename (db);
	if (g_file_test (filename, G_FILE_TEST_EXISTS)) {
		g_debug ("Removing %s", filename);
		g_assert_cmpint (g_unlink (filename), ==, 0);
	}
}

/*
 * pk_test_reboot_state_func:
 *
 * The required-restart state is a key file in the runtime directory that
 * transactions append to and the engine reads back.
 */
static void
pk_test_reboot_state_func (void)
{
	g_autoptr(GKeyFile) conf = pk_test_conf_new ();
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) ids = NULL;
	g_autofree gchar *root_dir = g_dir_make_tmp ("pk-test-reboot-XXXXXX", &error);

	g_assert_no_error (error);
	g_key_file_set_string (conf, "Daemon", "RootDir", root_dir);

	/* nothing recorded */
	g_assert_null (pk_util_reboot_state_load (conf));

	/* record a package twice, and another one */
	g_assert_true (pk_util_reboot_state_add (conf, "kernel;1;x86_64;fedora", &error));
	g_assert_no_error (error);
	g_assert_true (pk_util_reboot_state_add (conf, "kernel;1;x86_64;fedora", &error));
	g_assert_no_error (error);
	g_assert_true (pk_util_reboot_state_add (conf, "glibc;2;x86_64;fedora", &error));
	g_assert_no_error (error);

	ids = pk_util_reboot_state_load (conf);
	g_assert_nonnull (ids);
	g_assert_cmpuint (g_strv_length (ids), ==, 2);
	g_assert_cmpstr (ids[0], ==, "kernel;1;x86_64;fedora");
	g_assert_cmpstr (ids[1], ==, "glibc;2;x86_64;fedora");

	g_assert_true (pk_directory_remove_contents (root_dir));
	g_assert_cmpint (g_rmdir (root_dir), ==, 0);
}

/** ver:1.0 ***********************************************************/
static GMainLoop *_test_loop = NULL;
static guint _test_loop_timeout_id = 0;

static gboolean
_g_test_hang_check_cb (gpointer user_data)
{
	guint timeout_ms = *((guint *) user_data);
	g_main_loop_quit (_test_loop);
	g_warning ("loop not completed in %ims", timeout_ms);
	g_assert_not_reached ();
	return FALSE;
}

static void
_g_test_loop_run_with_timeout (guint timeout_ms)
{
	g_assert_true (_test_loop_timeout_id == 0);
	_test_loop = g_main_loop_new (NULL, FALSE);
	_test_loop_timeout_id = g_timeout_add (timeout_ms, _g_test_hang_check_cb, &timeout_ms);
	g_main_loop_run (_test_loop);
}

static gboolean
_g_test_hang_wait_cb (gpointer user_data)
{
	g_main_loop_quit (_test_loop);
	_test_loop_timeout_id = 0;
	return FALSE;
}

static void
_g_test_loop_wait (guint timeout_ms)
{
	g_assert_true (_test_loop_timeout_id == 0);
	_test_loop = g_main_loop_new (NULL, FALSE);
	_test_loop_timeout_id = g_timeout_add (timeout_ms, _g_test_hang_wait_cb, &timeout_ms);
	g_main_loop_run (_test_loop);
}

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

static guint number_packages = 0;

static void
pk_test_backend_finished_cb (PkBackend *backend, PkExitEnum exit, gpointer user_data)
{
	_g_test_loop_quit ();
}

static void
pk_test_backend_watch_file_cb (PkBackend *backend, gpointer user_data)
{
	_g_test_loop_quit ();
}

static void
pk_test_backend_func_true (PkBackendJob *job, GVariant *params, gpointer user_data)
{
	g_usleep (1000 * 1000);
	g_assert_cmpint (GPOINTER_TO_INT (user_data), ==, 999);
	/* trigger duplicate test */

	pk_backend_job_package_status (job,
				       "vips-doc;7.12.4-2.fc8;noarch;linva;",
				       PK_INFO_ENUM_AVAILABLE);
	pk_backend_job_package_status (job,
				       "vips-doc;7.12.4-2.fc8;noarch;linva;",
				       PK_INFO_ENUM_AVAILABLE);
}

static void
pk_test_backend_func_immediate_false (PkBackendJob *job, GVariant *params, gpointer user_data)
{}

static void
pk_test_backend_package_cb (PkBackend *backend, PkPackage *package, gpointer user_data)
{
	g_debug ("package:%s", pk_package_get_id (package));
	number_packages++;
}

static void
pk_test_backend_packages_cb (PkBackend *backend, GPtrArray *package_array, gpointer user_data)
{
	for (guint i = 0; i < package_array->len; i++) {
		PkPackage *package = g_ptr_array_index (package_array, i);

		g_debug ("package:%s", pk_package_get_id (package));
		number_packages++;
	}
}

static void
pk_test_backend_func (void)
{
	const gchar *text;
	gboolean ret;
	const gchar *filename;
	GError *error = NULL;
	g_autoptr(GKeyFile) conf = NULL;
	g_autoptr(PkBackend) backend = NULL;
	g_autoptr(PkBackendJob) job = NULL;

	/* get an backend */
	conf = pk_test_conf_new ();
	backend = pk_backend_new (conf);
	g_assert_true (backend != NULL);

	/* create a config file */
	filename = "/tmp/dave";
	ret = g_file_set_contents (filename, "foo", -1, NULL);
	g_assert_true (ret);

	/* set up a watch file on a config file */
	ret = pk_backend_watch_file (backend,
				     filename,
				     (PkBackendFileChanged) pk_test_backend_watch_file_cb,
				     NULL);
	g_assert_true (ret);

	/* change the config file */
	ret = g_file_set_contents (filename, "bar", -1, NULL);
	g_assert_true (ret);

	/* wait for config file change */
	_g_test_loop_run_with_timeout (5000);

	/* delete the config file */
	ret = g_unlink (filename);
	g_assert_true (!ret);

	/* wait for config file change */
	_g_test_loop_run_with_timeout (5000);

	/* connect */
	job = pk_backend_job_new (conf);
	pk_backend_job_set_backend (job, backend);
	pk_backend_job_set_vfunc (job,
				  PK_BACKEND_SIGNAL_PACKAGE,
				  PK_BACKEND_JOB_VFUNC (pk_test_backend_package_cb),
				  NULL);
	pk_backend_job_set_vfunc (job,
				  PK_BACKEND_SIGNAL_PACKAGES,
				  PK_BACKEND_JOB_VFUNC (pk_test_backend_packages_cb),
				  NULL);
	pk_backend_job_set_vfunc (job,
				  PK_BACKEND_SIGNAL_FINISHED,
				  PK_BACKEND_JOB_VFUNC (pk_test_backend_finished_cb),
				  NULL);

	/* get eula that does not exist */
	ret = pk_backend_is_eula_valid (backend, "license_foo");
	g_assert_true (!ret);

	/* accept eula */
	pk_backend_accept_eula (backend, "license_foo");

	/* get eula that does exist */
	ret = pk_backend_is_eula_valid (backend, "license_foo");
	g_assert_true (ret);

	/* accept eula (again) */
	pk_backend_accept_eula (backend, "license_foo");

	/* load an invalid backend */
	g_key_file_set_string (conf, "Daemon", "DefaultBackend", "invalid");
	ret = pk_backend_load (backend, &error);
	g_assert_error (error, 1, 0);
	g_assert_true (!ret);
	g_clear_error (&error);

	/* try to load a valid backend */
	g_key_file_set_string (conf, "Daemon", "DefaultBackend", "dummy");
	ret = pk_backend_load (backend, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	/* load an valid backend again */
	ret = pk_backend_load (backend, &error);
	g_assert_error (error, 1, 0);
	g_assert_true (!ret);
	g_clear_error (&error);

	/* get backend name */
	text = pk_backend_get_name (backend);
	g_assert_cmpstr (text, ==, "dummy");

	/* the common transaction flags, and the others the backend lists */
	g_assert_cmpuint (pk_backend_get_transaction_flags (backend),
			  ==,
			  PK_BACKEND_TRANSACTION_FLAGS_COMMON |
			      pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_NONE) |
			      pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_ONLY_DOWNLOAD) |
			      pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_SCHEDULE_OFFLINE));

	/* unlock an valid backend */
	ret = pk_backend_unload (backend);
	g_assert_true (ret);

	/* unlock an valid backend again */
	ret = pk_backend_unload (backend);
	g_assert_true (ret);

	/* check we are not finished */
	ret = pk_backend_job_get_is_finished (job);
	g_assert_true (!ret);

	/* check we have no error */
	ret = pk_backend_job_has_set_error_code (job);
	g_assert_true (!ret);

	/* wait for a thread to return true */
	ret = pk_backend_load (backend, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	ret = pk_backend_job_thread_create (job,
					    pk_test_backend_func_true,
					    GINT_TO_POINTER (999),
					    NULL);
	g_assert_true (ret);

	/* wait for Finished */
	_g_test_loop_wait (2000);

	/* check duplicate filter */
	g_assert_cmpint (number_packages, ==, 1);

	/* reset */
	g_object_unref (job);
	job = pk_backend_job_new (conf);
	pk_backend_job_set_backend (job, backend);

	/* wait for a thread to return false (straight away) */
	ret = pk_backend_job_thread_create (job, pk_test_backend_func_immediate_false, NULL, NULL);
	g_assert_true (ret);

	/* wait for Finished */
	_g_test_loop_wait (10);

	/* reset */
	g_object_unref (job);
	job = pk_backend_job_new (conf);
	pk_backend_job_set_backend (job, backend);
	pk_backend_job_error_code (job, PK_ERROR_ENUM_GPG_FAILURE, "test error");

	/* get exit code from error code */
	g_assert_cmpint (pk_backend_job_get_exit_code (job), ==, PK_EXIT_ENUM_NEED_UNTRUSTED);
}

/**
 * pk_test_engine_error_func:
 *
 * Check that errors of the main and offline interface have stable names on the bus
 */
static void
pk_test_engine_error_func (void)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *name = NULL;

	g_set_error_literal (&error, PK_ENGINE_ERROR, PK_ENGINE_ERROR_DENIED, "not allowed");
	name = g_dbus_error_encode_gerror (error);
	g_assert_cmpstr (name, ==, PK_DBUS_INTERFACE ".Error.Denied");
	g_clear_error (&error);
	g_clear_pointer (&name, g_free);

	g_set_error_literal (&error, PK_ENGINE_ERROR, PK_ENGINE_ERROR_NO_DATA, "nothing here");
	name = g_dbus_error_encode_gerror (error);
	g_assert_cmpstr (name, ==, PK_DBUS_INTERFACE ".Error.NoData");
	g_clear_error (&error);
	g_clear_pointer (&name, g_free);

	/* and none of them falls back to a name GLib made up */
	for (gint i = 0; i < PK_ENGINE_ERROR_LAST; i++) {
		g_set_error_literal (&error, PK_ENGINE_ERROR, i, "test");
		name = g_dbus_error_encode_gerror (error);
		g_assert_true (g_str_has_prefix (name, PK_DBUS_INTERFACE ".Error."));
		g_clear_error (&error);
		g_clear_pointer (&name, g_free);
	}
}

static void
pk_test_dbus_func (void)
{
	g_autoptr(PkDbus) dbus = NULL;

	dbus = pk_dbus_new ();
	g_assert_true (dbus != NULL);
}

/* ---- PkBackendSpawn ---- */

static GPtrArray *bp_lines = NULL;
static gint bp_exit_type = -1;
static gint bp_exit_status = -1;
static guint bp_exited_count = 0;

static void
pk_test_backend_spawn_line_cb (PkBackendSpawn *process, const gchar *line, gpointer user_data)
{
	g_debug ("protocol line '%s'", line);
	g_ptr_array_add (bp_lines, g_strdup (line));
	if (g_str_has_prefix (line, "echo:") || g_strcmp0 (line, "ready") == 0)
		_g_test_loop_quit ();
}

static void
pk_test_backend_spawn_exited_cb (PkBackendSpawn *process,
				 gint exit_type,
				 gint status,
				 gpointer user_data)
{
	bp_exit_type = exit_type;
	bp_exit_status = status;
	bp_exited_count++;
	g_assert_false (pk_backend_spawn_is_running (process));
	_g_test_loop_quit ();
}

static PkBackendSpawn *
pk_test_backend_spawn_new (void)
{
	PkBackendSpawn *process = pk_backend_spawn_new ("test");
	g_signal_connect (process, "line", G_CALLBACK (pk_test_backend_spawn_line_cb), NULL);
	g_signal_connect (process, "exited", G_CALLBACK (pk_test_backend_spawn_exited_cb), NULL);
	g_clear_pointer (&bp_lines, g_ptr_array_unref);
	bp_lines = g_ptr_array_new_with_free_func (g_free);
	bp_exit_type = -1;
	bp_exit_status = -1;
	bp_exited_count = 0;
	return process;
}

static gboolean
pk_test_backend_spawn_kill_cb (gpointer user_data)
{
	pk_backend_spawn_kill (PK_BACKEND_SPAWN (user_data));
	return G_SOURCE_REMOVE;
}

static void
pk_test_backend_spawn_func (void)
{
	g_autoptr(PkBackendSpawn) process = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *extra_env[] = { "PK_TEST_EXTRA=yes", NULL };
	gboolean ret;

	/* a missing executable fails synchronously and never emits ::exited */
	process = pk_test_backend_spawn_new ();
	ret = pk_backend_spawn_start (process,
				      TESTDATADIR "/pk-backend-spawn-does-not-exist.sh",
				      NULL,
				      &error);
	g_assert_error (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
	g_assert_false (ret);
	g_assert_false (pk_backend_spawn_is_running (process));
	g_clear_error (&error);
	ret = pk_backend_spawn_send_line (process, "hello", &error);
	g_assert_error (error, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED);
	g_assert_false (ret);
	g_clear_error (&error);
	_g_test_loop_wait (100);
	g_assert_cmpuint (bp_exited_count, ==, 0);

	/* protocol round trip on fd 3, stdout noise ignored, stderr logged as a warning */
	g_clear_object (&process);
	process = pk_test_backend_spawn_new ();
	g_test_expect_message ("PackageKit-test",
			       G_LOG_LEVEL_WARNING,
			       "*stderr: helper started, PATH=*");
	ret = pk_backend_spawn_start (process,
				      TESTDATADIR "/pk-backend-spawn-echo.py",
				      extra_env,
				      &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_true (pk_backend_spawn_is_running (process));

	ret = pk_backend_spawn_send_line (process, "hello world", &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	_g_test_loop_run_with_timeout (5000);
	g_assert_cmpuint (bp_lines->len, ==, 1);
	g_assert_cmpstr (g_ptr_array_index (bp_lines, 0), ==, "echo:hello world");

	/* second request on the same instance */
	ret = pk_backend_spawn_send_line (process, "again", &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	_g_test_loop_run_with_timeout (5000);
	g_assert_cmpuint (bp_lines->len, ==, 2);
	g_assert_cmpstr (g_ptr_array_index (bp_lines, 1), ==, "echo:again");

	/* a deadline that is cleared in time does nothing */
	pk_backend_spawn_set_exit_deadline (process, 100);
	pk_backend_spawn_clear_exit_deadline (process);
	_g_test_loop_wait (300);
	g_assert_true (pk_backend_spawn_is_running (process));
	g_assert_cmpuint (bp_exited_count, ==, 0);

	/* clean exit on request */
	ret = pk_backend_spawn_send_line (process, "exit", &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	_g_test_loop_run_with_timeout (5000);
	g_assert_cmpuint (bp_exited_count, ==, 1);
	g_assert_cmpint (bp_exit_type, ==, PK_BACKEND_SPAWN_EXIT_SUCCESS);
	g_assert_cmpint (bp_exit_status, ==, 0);
	g_assert_false (pk_backend_spawn_is_running (process));
	g_test_assert_expected_messages ();

	/* the same object can be started again; a non-zero exit is reported as failed */
	g_test_expect_message ("PackageKit-test",
			       G_LOG_LEVEL_WARNING,
			       "*stderr: helper started, PATH=*");
	bp_exited_count = 0;
	ret = pk_backend_spawn_start (process,
				      TESTDATADIR "/pk-backend-spawn-echo.py",
				      NULL,
				      &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	ret = pk_backend_spawn_start (process,
				      TESTDATADIR "/pk-backend-spawn-echo.py",
				      NULL,
				      &error);
	g_assert_error (error, G_IO_ERROR, G_IO_ERROR_BUSY);
	g_assert_false (ret);
	g_clear_error (&error);
	ret = pk_backend_spawn_send_line (process, "die", &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	_g_test_loop_run_with_timeout (5000);
	g_assert_cmpuint (bp_exited_count, ==, 1);
	g_assert_cmpint (bp_exit_type, ==, PK_BACKEND_SPAWN_EXIT_FAILED);
	g_assert_cmpint (bp_exit_status, ==, 3);
	g_test_assert_expected_messages ();

	/* a helper that handles SIGTERM gets to say goodbye and exits cleanly */
	g_clear_object (&process);
	process = pk_test_backend_spawn_new ();
	ret = pk_backend_spawn_start (process,
				      TESTDATADIR "/pk-backend-spawn-sigterm.py",
				      NULL,
				      &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	_g_test_loop_run_with_timeout (5000);
	g_assert_cmpuint (bp_lines->len, ==, 1);
	g_assert_cmpstr (g_ptr_array_index (bp_lines, 0), ==, "ready");
	pk_backend_spawn_set_exit_deadline (process, 200);
	_g_test_loop_run_with_timeout (5000);
	g_assert_cmpuint (bp_exited_count, ==, 1);
	g_assert_cmpint (bp_exit_type, ==, PK_BACKEND_SPAWN_EXIT_SUCCESS);
	/* the goodbye line was delivered before ::exited */
	g_assert_cmpuint (bp_lines->len, ==, 2);
	g_assert_cmpstr (g_ptr_array_index (bp_lines, 1), ==, "bye");

	/* a helper without a SIGTERM handler dies from it */
	g_clear_object (&process);
	process = pk_test_backend_spawn_new ();
	g_test_expect_message ("PackageKit-test",
			       G_LOG_LEVEL_WARNING,
			       "*stderr: helper started, PATH=*");
	ret = pk_backend_spawn_start (process,
				      TESTDATADIR "/pk-backend-spawn-echo.py",
				      NULL,
				      &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	g_timeout_add (200, pk_test_backend_spawn_kill_cb, process);
	_g_test_loop_run_with_timeout (5000);
	g_assert_cmpuint (bp_exited_count, ==, 1);
	g_assert_cmpint (bp_exit_type, ==, PK_BACKEND_SPAWN_EXIT_SIGTERM);
	g_assert_cmpint (bp_exit_status, ==, SIGTERM);
	g_test_assert_expected_messages ();

	/* a helper that ignores SIGTERM is SIGKILLed after the escalation delay */
	g_clear_object (&process);
	process = pk_test_backend_spawn_new ();
	g_object_set (process, "allow-sigkill", TRUE, NULL);
	g_test_expect_message ("PackageKit-test",
			       G_LOG_LEVEL_WARNING,
			       "*ignored SIGTERM, sending SIGKILL*");
	ret = pk_backend_spawn_start (process,
				      TESTDATADIR "/pk-backend-spawn-ignore-term.sh",
				      NULL,
				      &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	/* wait until the helper has installed its trap */
	_g_test_loop_run_with_timeout (5000);
	g_assert_cmpstr (g_ptr_array_index (bp_lines, 0), ==, "ready");
	pk_backend_spawn_set_exit_deadline (process, 200);
	_g_test_loop_run_with_timeout (10000);
	g_assert_cmpuint (bp_exited_count, ==, 1);
	g_assert_cmpint (bp_exit_type, ==, PK_BACKEND_SPAWN_EXIT_SIGKILL);
	g_assert_cmpint (bp_exit_status, ==, SIGKILL);
	g_test_assert_expected_messages ();

	/* without allow-sigkill the same helper survives SIGTERM well beyond the
	 * escalation delay; a second kill with allow-sigkill enabled then ends it
	 * immediately */
	g_clear_object (&process);
	process = pk_test_backend_spawn_new ();
	ret = pk_backend_spawn_start (process,
				      TESTDATADIR "/pk-backend-spawn-ignore-term.sh",
				      NULL,
				      &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	_g_test_loop_run_with_timeout (5000);
	g_assert_cmpstr (g_ptr_array_index (bp_lines, 0), ==, "ready");
	pk_backend_spawn_kill (process);
	_g_test_loop_wait (6000);
	g_assert_true (pk_backend_spawn_is_running (process));
	g_assert_cmpuint (bp_exited_count, ==, 0);
	g_object_set (process, "allow-sigkill", TRUE, NULL);
	g_test_expect_message ("PackageKit-test",
			       G_LOG_LEVEL_WARNING,
			       "*ignored SIGTERM, sending SIGKILL*");
	pk_backend_spawn_kill (process);
	_g_test_loop_run_with_timeout (5000);
	g_assert_cmpuint (bp_exited_count, ==, 1);
	g_assert_cmpint (bp_exit_type, ==, PK_BACKEND_SPAWN_EXIT_SIGKILL);
	g_test_assert_expected_messages ();

	g_clear_object (&process);
	g_clear_pointer (&bp_lines, g_ptr_array_unref);
}

/* ---- PkBackendProtocol ---- */

static guint proto_packages = 0;
static PkSeverityEnum proto_severities[3];
static guint proto_percentage = 0;
static gint proto_error = -1;
static gint proto_exit = -1;

static void
pk_test_backend_protocol_packages_cb (PkBackendJob *job, GPtrArray *packages, gpointer user_data)
{
	for (guint i = 0; i < packages->len && proto_packages + i < 3; i++)
		proto_severities[proto_packages + i] = pk_package_get_update_severity (
		    g_ptr_array_index (packages, i));
	proto_packages += packages->len;
}

static void
pk_test_backend_protocol_percentage_cb (PkBackendJob *job, guint percentage, gpointer user_data)
{
	proto_percentage = percentage;
}

static void
pk_test_backend_protocol_error_cb (PkBackendJob *job, PkError *item, gpointer user_data)
{
	proto_error = pk_error_get_code (item);
}

static void
pk_test_backend_protocol_finished_cb (PkBackendJob *job, PkExitEnum exit, gpointer user_data)
{
	proto_exit = exit;
}

static PkBackendJob *
pk_test_backend_protocol_job_new (GKeyFile *conf)
{
	PkBackendJob *job = pk_backend_job_new (conf);
	pk_backend_job_set_vfunc (job,
				  PK_BACKEND_SIGNAL_PACKAGES,
				  PK_BACKEND_JOB_VFUNC (pk_test_backend_protocol_packages_cb),
				  NULL);
	pk_backend_job_set_vfunc (job,
				  PK_BACKEND_SIGNAL_PERCENTAGE,
				  PK_BACKEND_JOB_VFUNC (pk_test_backend_protocol_percentage_cb),
				  NULL);
	pk_backend_job_set_vfunc (job,
				  PK_BACKEND_SIGNAL_ERROR_CODE,
				  PK_BACKEND_JOB_VFUNC (pk_test_backend_protocol_error_cb),
				  NULL);
	pk_backend_job_set_vfunc (job,
				  PK_BACKEND_SIGNAL_FINISHED,
				  PK_BACKEND_JOB_VFUNC (pk_test_backend_protocol_finished_cb),
				  NULL);
	proto_packages = 0;
	proto_percentage = 0;
	proto_error = -1;
	proto_exit = -1;
	return job;
}

static void
pk_test_backend_job_files_cb (PkBackendJob *job, PkFiles *item, gpointer user_data)
{
	PkFiles **out = user_data;
	*out = g_object_ref (item);
}

#define FILE_PATH(files, i) pk_file_get_path (g_ptr_array_index (files, i))
#define FILE_KIND(files, i) pk_file_get_kind (g_ptr_array_index (files, i))

/* trailing slashes mark directories and are stripped; everything else is passed through */
static void
pk_test_backend_job_files_func (void)
{
	g_autoptr(GKeyFile) conf = pk_test_conf_new ();
	g_autoptr(PkBackendJob) job = pk_backend_job_new (conf);
	g_autoptr(PkFiles) item = NULL;
	g_autoptr(GPtrArray) files = g_ptr_array_new_with_free_func ((GDestroyNotify) pk_file_free);
	GPtrArray *out;

	g_ptr_array_add (files, pk_file_new ("/", PK_FILE_KIND_ENUM_UNKNOWN));
	g_ptr_array_add (files, pk_file_new ("/usr/share/doc/", PK_FILE_KIND_ENUM_UNKNOWN));
	g_ptr_array_add (files, pk_file_new ("/etc", PK_FILE_KIND_ENUM_SYMLINK));

	pk_backend_job_set_vfunc (job,
				  PK_BACKEND_SIGNAL_FILES,
				  PK_BACKEND_JOB_VFUNC (pk_test_backend_job_files_cb),
				  &item);

	pk_backend_job_files (job, "foo;1.0;x86_64;main;", files);
	while (g_main_context_iteration (NULL, FALSE))
		;
	g_assert_nonnull (item);
	out = pk_files_get_files (item);
	g_assert_cmpuint (out->len, ==, 3);
	g_assert_cmpstr (FILE_PATH (out, 0), ==, "/");
	g_assert_cmpstr (FILE_PATH (out, 1), ==, "/usr/share/doc");
	g_assert_cmpstr (FILE_PATH (out, 2), ==, "/etc");
	g_assert_cmpint (FILE_KIND (out, 0), ==, PK_FILE_KIND_ENUM_UNKNOWN);
	g_assert_cmpint (FILE_KIND (out, 1), ==, PK_FILE_KIND_ENUM_DIRECTORY);
	g_assert_cmpint (FILE_KIND (out, 2), ==, PK_FILE_KIND_ENUM_SYMLINK);
}

static void
pk_test_backend_protocol_func (void)
{
	g_autoptr(GKeyFile) conf = pk_test_conf_new ();
	g_autoptr(PkBackendJob) job = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *line = NULL;
	g_autoptr(json_t) root = NULL;
	g_autoptr(PkBackendHello) hello = NULL;
	const gchar *values[] = { "power manager", "foo", NULL };
	gboolean finished = FALSE;
	gboolean ret;
	json_error_t jerr;

	/* request: search-name carries filters, values and the context */
	job = pk_test_backend_protocol_job_new (conf);
	pk_backend_job_set_role (job, PK_ROLE_ENUM_SEARCH_NAME);
	pk_backend_job_set_parameters (
	    job,
	    g_variant_new ("(t^as)",
			   pk_bitfield_from_enums (PK_FILTER_ENUM_INSTALLED,
						   PK_FILTER_ENUM_NOT_DEVELOPMENT,
						   -1),
			   values));
	pk_backend_job_set_locale (job, "de_DE.UTF-8");
	pk_backend_job_set_uid (job, 1000);
	pk_backend_job_set_proxy (job, "http://proxy:3128", NULL, NULL, NULL, "localhost", NULL);
	line = pk_backend_protocol_build_run (job, "7", &error);
	g_assert_no_error (error);
	g_assert_nonnull (line);
	root = json_loads (line, 0, &jerr);
	g_assert_nonnull (root);
	g_assert_cmpstr (json_string_value (json_object_get (root, "op")), ==, "run");
	g_assert_cmpstr (json_string_value (json_object_get (root, "job")), ==, "7");
	g_assert_cmpstr (json_string_value (json_object_get (root, "role")), ==, "search-name");
	g_assert_cmpuint (json_array_size (json_object_get (root, "filters")), ==, 2);
	g_assert_cmpstr (json_string_value (json_array_get (json_object_get (root, "filters"), 1)),
			 ==,
			 "~devel");
	g_assert_cmpstr (json_string_value (json_array_get (json_object_get (root, "values"), 0)),
			 ==,
			 "power manager");
	g_assert_cmpstr (
	    json_string_value (json_object_get (json_object_get (root, "ctx"), "locale")),
	    ==,
	    "de_DE.UTF-8");
	g_assert_cmpint (
	    json_integer_value (json_object_get (json_object_get (root, "ctx"), "uid")),
	    ==,
	    1000);
	g_assert_true (json_is_null (json_object_get (json_object_get (root, "ctx"), "cache_age")));
	g_assert_cmpstr (
	    json_string_value (
		json_object_get (json_object_get (json_object_get (root, "ctx"), "proxy"), "http")),
	    ==,
	    "http://proxy:3128");
	g_assert_null (
	    json_object_get (json_object_get (json_object_get (root, "ctx"), "proxy"), "https"));
	g_clear_pointer (&line, g_free);
	g_clear_pointer (&root, json_decref);

	/* request: trust-signing-key names the key, the repository is optional */
	g_clear_object (&job);
	job = pk_test_backend_protocol_job_new (conf);
	pk_backend_job_set_role (job, PK_ROLE_ENUM_TRUST_SIGNING_KEY);
	pk_backend_job_set_parameters (job, g_variant_new ("(sms)", "ABCD", NULL));
	line = pk_backend_protocol_build_run (job, "8", &error);
	g_assert_no_error (error);
	g_assert_nonnull (strstr (line, "\"key_id\":\"ABCD\""));
	g_assert_nonnull (strstr (line, "\"repo_id\":null"));
	g_clear_pointer (&line, g_free);

	/* request: a role without wire representation is refused */
	g_clear_object (&job);
	job = pk_test_backend_protocol_job_new (conf);
	pk_backend_job_set_role (job, PK_ROLE_ENUM_CANCEL);
	line = pk_backend_protocol_build_run (job, "9", &error);
	g_assert_error (error, PK_JSON_ERROR, PK_JSON_ERROR_INVALID);
	g_assert_null (line);
	g_clear_error (&error);

	/* the fixed requests */
	line = pk_backend_protocol_build_hello ();
	g_assert_nonnull (strstr (line, "\"protocol\":1"));
	g_clear_pointer (&line, g_free);
	line = pk_backend_protocol_build_cancel ("7");
	g_assert_cmpstr (line, ==, "{\"op\":\"cancel\",\"job\":\"7\"}");
	g_clear_pointer (&line, g_free);
	line = pk_backend_protocol_build_exit ();
	g_assert_cmpstr (line, ==, "{\"op\":\"exit\"}");
	g_clear_pointer (&line, g_free);

	/* hello: good */
	hello = pk_backend_protocol_parse_hello (
	    "{\"ev\":\"hello\",\"protocol\":1,\"name\":\"test\","
	    "\"roles\":[\"search-name\",\"install-packages\"],"
	    "\"filters\":[\"installed\"],\"groups\":[\"games\"],"
	    "\"mime_types\":[\"application/x-tar\"],"
	    "\"transaction_flags\":[\"simulate\",\"only-download\",\"simulate\"],"
	    "\"parallel\":false}",
	    &error);
	g_assert_no_error (error);
	g_assert_nonnull (hello);
	g_assert_cmpuint (hello->transaction_flags,
			  ==,
			  pk_bitfield_from_enums (PK_TRANSACTION_FLAG_ENUM_SIMULATE,
						  PK_TRANSACTION_FLAG_ENUM_ONLY_DOWNLOAD,
						  -1));
	g_assert_cmpstr (hello->name, ==, "test");
	g_assert_null (hello->description);
	g_assert_true (pk_bitfield_contain (hello->roles, PK_ROLE_ENUM_SEARCH_NAME));
	g_assert_true (pk_bitfield_contain (hello->roles, PK_ROLE_ENUM_INSTALL_PACKAGES));
	g_assert_false (pk_bitfield_contain (hello->roles, PK_ROLE_ENUM_REMOVE_PACKAGES));
	g_assert_true (pk_bitfield_contain (hello->filters, PK_FILTER_ENUM_INSTALLED));
	g_assert_true (pk_bitfield_contain (hello->groups, PK_GROUP_ENUM_GAMES));
	g_assert_cmpstr (hello->mime_types[0], ==, "application/x-tar");
	g_clear_pointer (&hello, pk_backend_hello_free);

	/* hello: wrong version, parallel, unknown role, not a hello */
	hello = pk_backend_protocol_parse_hello (
	    "{\"ev\":\"hello\",\"protocol\":2,\"roles\":[],\"parallel\":false}",
	    &error);
	g_assert_error (error, PK_JSON_ERROR, PK_JSON_ERROR_INVALID);
	g_assert_null (hello);
	g_clear_error (&error);

	/* hello: no transaction flags listed means the common ones, without
	 * only-download, and an empty list none */
	hello = pk_backend_protocol_parse_hello (
	    "{\"ev\":\"hello\",\"protocol\":1,\"roles\":[],\"parallel\":false}",
	    &error);
	g_assert_no_error (error);
	g_assert_cmpuint (hello->transaction_flags, ==, PK_BACKEND_TRANSACTION_FLAGS_COMMON);
	g_clear_pointer (&hello, pk_backend_hello_free);
	hello = pk_backend_protocol_parse_hello ("{\"ev\":\"hello\",\"protocol\":1,\"roles\":[],"
						 "\"transaction_flags\":[],\"parallel\":false}",
						 &error);
	g_assert_no_error (error);
	g_assert_cmpuint (hello->transaction_flags, ==, 0);
	g_clear_pointer (&hello, pk_backend_hello_free);
	hello = pk_backend_protocol_parse_hello (
	    "{\"ev\":\"hello\",\"protocol\":1,\"roles\":[],\"parallel\":true}",
	    &error);
	g_assert_error (error, PK_JSON_ERROR, PK_JSON_ERROR_INVALID);
	g_clear_error (&error);
	hello = pk_backend_protocol_parse_hello (
	    "{\"ev\":\"hello\",\"protocol\":1,\"roles\":[\"fly\"],\"parallel\":false}",
	    &error);
	g_assert_error (error, PK_JSON_ERROR, PK_JSON_ERROR_INVALID);
	g_clear_error (&error);
	hello = pk_backend_protocol_parse_hello (
	    "{\"ev\":\"hello\",\"protocol\":1,\"roles\":[],"
	    "\"transaction_flags\":[\"fly\"],\"parallel\":false}",
	    &error);
	g_assert_error (error, PK_JSON_ERROR, PK_JSON_ERROR_INVALID);
	g_clear_error (&error);
	hello = pk_backend_protocol_parse_hello ("{\"ev\":\"status\",\"job\":\"1\"}", &error);
	g_assert_error (error, PK_JSON_ERROR, PK_JSON_ERROR_INVALID);
	g_clear_error (&error);

	/* events: fatal protocol errors */
	g_clear_object (&job);
	job = pk_test_backend_protocol_job_new (conf);
	ret = pk_backend_protocol_handle_event (NULL,
						"this is not json",
						"1",
						job,
						&finished,
						&error);
	g_assert_error (error, PK_JSON_ERROR, PK_JSON_ERROR_PARSE_FAILED);
	g_assert_false (ret);
	g_clear_error (&error);
	ret = pk_backend_protocol_handle_event (NULL, "[1,2]", "1", job, &finished, &error);
	g_assert_error (error, PK_JSON_ERROR, PK_JSON_ERROR_INVALID);
	g_assert_false (ret);
	g_clear_error (&error);
	ret = pk_backend_protocol_handle_event (NULL,
						"{\"job\":\"1\"}",
						"1",
						job,
						&finished,
						&error);
	g_assert_error (error, PK_JSON_ERROR, PK_JSON_ERROR_INVALID);
	g_assert_false (ret);
	g_clear_error (&error);
	ret = pk_backend_protocol_handle_event (
	    NULL,
	    "{\"ev\":\"status\",\"job\":\"1\",\"status\":\"dancing\"}",
	    "1",
	    job,
	    &finished,
	    &error);
	g_assert_error (error, PK_JSON_ERROR, PK_JSON_ERROR_INVALID);
	g_assert_false (ret);
	g_clear_error (&error);
	ret = pk_backend_protocol_handle_event (
	    NULL,
	    "{\"ev\":\"percentage\",\"job\":\"1\",\"value\":\"50\"}",
	    "1",
	    job,
	    &finished,
	    &error);
	g_assert_error (error, PK_JSON_ERROR, PK_JSON_ERROR_INVALID);
	g_assert_false (ret);
	g_clear_error (&error);
	ret = pk_backend_protocol_handle_event (
	    NULL,
	    "{\"ev\":\"packages\",\"job\":\"1\",\"items\":[{\"package_id\":\"broken\",\"info\":"
	    "\"installed\"}]}",
	    "1",
	    job,
	    &finished,
	    &error);
	g_assert_error (error, PK_JSON_ERROR, PK_JSON_ERROR_INVALID);
	g_assert_false (ret);
	g_clear_error (&error);

	/* events: ignored ones */
	g_test_expect_message (G_LOG_DOMAIN,
			       G_LOG_LEVEL_WARNING,
			       "ignoring unknown event 'dance' from helper");
	ret = pk_backend_protocol_handle_event (NULL,
						"{\"ev\":\"dance\",\"job\":\"1\"}",
						"1",
						job,
						&finished,
						&error);
	g_assert_no_error (error);
	g_assert_true (ret);
	g_test_assert_expected_messages ();
	ret = pk_backend_protocol_handle_event (
	    NULL,
	    "{\"ev\":\"percentage\",\"job\":\"2\",\"value\":99}",
	    "1",
	    job,
	    &finished,
	    &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	ret = pk_backend_protocol_handle_event (
	    NULL,
	    "{\"ev\":\"percentage\",\"job\":\"1\",\"value\":99}",
	    NULL,
	    NULL,
	    &finished,
	    &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	ret = pk_backend_protocol_handle_event (
	    NULL,
	    "{\"ev\":\"log\",\"job\":null,\"level\":\"debug\",\"message\":\"hi\"}",
	    NULL,
	    NULL,
	    &finished,
	    &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	_g_test_loop_wait (10);
	g_assert_cmpuint (proto_percentage, ==, 0);

	/* events: the happy path of a job */
	ret = pk_backend_protocol_handle_event (
	    NULL,
	    "{\"ev\":\"status\",\"job\":\"1\",\"status\":\"query\"}",
	    "1",
	    job,
	    &finished,
	    &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	ret = pk_backend_protocol_handle_event (
	    NULL,
	    "{\"ev\":\"percentage\",\"job\":\"1\",\"value\":null}",
	    "1",
	    job,
	    &finished,
	    &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	_g_test_loop_wait (10);
	g_assert_cmpuint (proto_percentage, ==, PK_BACKEND_PERCENTAGE_INVALID);
	ret = pk_backend_protocol_handle_event (
	    NULL,
	    "{\"ev\":\"percentage\",\"job\":\"1\",\"value\":42}",
	    "1",
	    job,
	    &finished,
	    &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	ret = pk_backend_protocol_handle_event (
	    NULL,
	    "{\"ev\":\"packages\",\"job\":\"1\",\"items\":["
	    "{\"package_id\":\"foo;1;x86_64;main;\",\"info\":\"installed\",\"summary\":\"A foo\"},"
	    "{\"package_id\":\"bar;2;x86_64;main;\",\"info\":\"update-security\",\"summary\":\"A "
	    "bar\"},"
	    "{\"package_id\":\"baz;3;x86_64;main;\",\"info\":\"blocked\",\"summary\":\"A "
	    "baz\",\"severity\":\"critical\"}]}",
	    "1",
	    job,
	    &finished,
	    &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	ret = pk_backend_protocol_handle_event (
	    NULL,
	    "{\"ev\":\"package-status\",\"job\":\"1\",\"package_id\":\"foo;1;x86_64;main;\","
	    "\"info\":\"installing\"}",
	    "1",
	    job,
	    &finished,
	    &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	ret = pk_backend_protocol_handle_event (NULL,
						"{\"ev\":\"error\",\"job\":\"1\",\"code\":"
						"\"package-not-found\",\"details\":\"no\\nsuch\"}",
						"1",
						job,
						&finished,
						&error);
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_false (finished);
	ret = pk_backend_protocol_handle_event (NULL,
						"{\"ev\":\"finished\",\"job\":\"1\"}",
						"1",
						job,
						&finished,
						&error);
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_true (finished);
	_g_test_loop_wait (50);
	g_assert_cmpuint (proto_percentage, ==, 42);
	g_assert_cmpuint (proto_packages, ==, 3);
	/* not an update, an update with the default severity, an explicit severity */
	g_assert_cmpint (proto_severities[0], ==, PK_SEVERITY_ENUM_NONE);
	g_assert_cmpint (proto_severities[1], ==, PK_SEVERITY_ENUM_HIGH);
	g_assert_cmpint (proto_severities[2], ==, PK_SEVERITY_ENUM_CRITICAL);
	g_assert_cmpint (proto_error, ==, PK_ERROR_ENUM_PACKAGE_NOT_FOUND);
	g_assert_cmpint (proto_exit, ==, PK_EXIT_ENUM_FAILED);
}

static void
pk_test_path_segment_func (void)
{
	g_autofree gchar *name_max = g_strnfill (255, 'a');
	g_autofree gchar *name_too_long = g_strnfill (256, 'a');
	const gchar *valid[] = { "en_GB.UTF-8", "sr_RS@latin", "C",	 "BB7576AC",
				 "foo+bar",	"two words",   name_max, NULL };
	const gchar *valid_unicode[] = { "Grüße", "日本語", NULL };
	const gchar *invalid[] = { "",
				   ".",
				   "..",
				   ".hidden",
				   "../../../tmp/evil",
				   "/tmp/evil",
				   "a/b",
				   " leading",
				   "trailing ",
				   "a;b",
				   "a:b",
				   "a\\b",
				   "a\tb",
				   "a\nb",
				   "a\x1b[2J",
				   "a\x7f",
				   "a\xffz",
				   "a\xc0\xaf",	     /* overlong encoding of '/' */
				   "a\xed\xa0\x80",  /* UTF-16 surrogate */
				   "a\xc2\x9b",	     /* U+009B, the C1 CSI */
				   "a\xc2\xa0z",     /* U+00A0, no-break space */
				   "a\xe2\x80\xaez", /* U+202E, right-to-left override */
				   "a\xe2\x80\xa8z", /* U+2028, line separator */
				   name_too_long,
				   NULL };

	for (guint i = 0; valid[i] != NULL; i++) {
		g_assert_true (pk_check_path_segment_safe (valid[i], -1, FALSE));
		g_assert_true (pk_check_path_segment_safe (valid[i], -1, TRUE));
	}
	for (guint i = 0; valid_unicode[i] != NULL; i++) {
		g_assert_true (pk_check_path_segment_safe (valid_unicode[i], -1, FALSE));
		g_assert_false (pk_check_path_segment_safe (valid_unicode[i], -1, TRUE));
	}
	for (guint i = 0; invalid[i] != NULL; i++) {
		g_assert_false (pk_check_path_segment_safe (invalid[i], -1, FALSE));
		g_assert_false (pk_check_path_segment_safe (invalid[i], -1, TRUE));
	}
	g_assert_false (pk_check_path_segment_safe (NULL, -1, FALSE));

	/* only the first @len bytes are checked, and they must not contain a nul byte */
	g_assert_true (pk_check_path_segment_safe ("abc/def", 3, FALSE));
	g_assert_false (pk_check_path_segment_safe ("abc/def", 4, FALSE));
	g_assert_false (pk_check_path_segment_safe ("abc\0def", 7, FALSE));
	g_assert_false (pk_check_path_segment_safe ("abc", 0, FALSE));
	g_assert_true (pk_check_path_segment_safe (name_too_long, 255, FALSE));
}

static void
pk_test_transaction_func (void)
{
	gboolean ret;
	GError *error = NULL;
	g_autoptr(GDBusNodeInfo) introspection = NULL;
	g_autoptr(PkTransaction) transaction = NULL;
	g_autoptr(GKeyFile) conf = NULL;

	introspection = pk_load_introspection (PK_DBUS_INTERFACE_TRANSACTION ".xml", NULL);
	g_assert_true (introspection != NULL);

	/* get PkTransaction object */
	conf = pk_test_conf_new ();
	transaction = pk_transaction_new (conf, introspection);
	g_assert_true (transaction != NULL);

	/* validate incorrect text */
	ret = pk_transaction_strvalidate ("richard$\xffhughes", &error);
	g_assert_error (error, PK_TRANSACTION_ERROR, PK_TRANSACTION_ERROR_INPUT_INVALID);
	g_assert_true (!ret);
	g_clear_error (&error);

	/* validate correct text */
	ret = pk_transaction_strvalidate ("richardhughes", &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	g_clear_error (&error);

	/* reject control characters used as the spawn stdin protocol delimiters */
	ret = pk_transaction_strvalidate ("evil\tsecond", &error);
	g_assert_error (error, PK_TRANSACTION_ERROR, PK_TRANSACTION_ERROR_INPUT_INVALID);
	g_assert_true (!ret);
	g_clear_error (&error);

	ret = pk_transaction_strvalidate ("evil\ninstall-packages", &error);
	g_assert_error (error, PK_TRANSACTION_ERROR, PK_TRANSACTION_ERROR_INPUT_INVALID);
	g_assert_true (!ret);
	g_clear_error (&error);

	ret = pk_transaction_strvalidate ("evil\rsecond", &error);
	g_assert_error (error, PK_TRANSACTION_ERROR, PK_TRANSACTION_ERROR_INPUT_INVALID);
	g_assert_true (!ret);
	g_clear_error (&error);

	/* reject terminal escape sequences */
	ret = pk_transaction_strvalidate ("evil\x1b[2J", &error);
	g_assert_error (error, PK_TRANSACTION_ERROR, PK_TRANSACTION_ERROR_INPUT_INVALID);
	g_assert_true (!ret);
	g_clear_error (&error);

	/* but accept non-ASCII text */
	ret = pk_transaction_strvalidate ("Grüße aus Köln", &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	g_clear_error (&error);

	/* validate distro IDs */
	{
		const gchar *valid[] = { "fedora-14", "42",
					 "rawhide",   "openSUSE-Leap-15.6",
					 "24.04",     "1.0_alpha+1",
					 NULL };
		const gchar *invalid[] = { "",
					   "..",
					   "../../../tmp/pwn",
					   "fedora-14/../../etc",
					   "fedora\\14",
					   ".hidden",
					   "-42",
					   "fedora 14",
					   "fedora;14",
					   "fedora\n14",
					   "fedora..14",
					   NULL };

		for (guint i = 0; valid[i] != NULL; i++) {
			ret = pk_transaction_upgrade_id_validate (valid[i], &error);
			g_assert_no_error (error);
			g_assert_true (ret);
			g_clear_error (&error);
		}
		for (guint i = 0; invalid[i] != NULL; i++) {
			ret = pk_transaction_upgrade_id_validate (invalid[i], &error);
			g_assert_error (error,
					PK_TRANSACTION_ERROR,
					PK_TRANSACTION_ERROR_INPUT_INVALID);
			g_assert_true (!ret);
			g_clear_error (&error);
		}
	}
}

static void
pk_test_proxy_store_func (void)
{
	gboolean ret;
	g_autoptr(GKeyFile) conf = pk_test_conf_new ();
	g_autoptr(GError) error = NULL;
	const gchar *session = "/org/freedesktop/logind/session-7";
	g_autofree gchar *dir = pk_util_get_runtime_dir (conf, NULL);
	g_autofree gchar *session_file = g_build_filename (dir, "proxy-session-7", NULL);
	g_autofree gchar *uid_file = g_build_filename (dir, "proxy-uid-501", NULL);
	g_autoptr(PkProxySettings) settings = NULL;
	g_autoptr(PkProxySettings) loaded = NULL;

	g_unlink (session_file);
	g_unlink (uid_file);

	/* nothing stored yet */
	ret = pk_proxy_store_load (conf, 500, session, &loaded, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_null (loaded);

	/* save, then read back for the same session only */
	settings = pk_proxy_settings_new ("127.0.0.1:80", "", "127.0.0.1:21", NULL, NULL, NULL);
	ret = pk_proxy_store_save (conf, 500, session, settings, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_true (g_file_test (session_file, G_FILE_TEST_IS_REGULAR));

	ret = pk_proxy_store_load (conf, 500, session, &loaded, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_nonnull (loaded);
	g_assert_cmpstr (loaded->http, ==, "127.0.0.1:80");
	g_assert_cmpstr (loaded->https, ==, NULL);
	g_assert_cmpstr (loaded->ftp, ==, "127.0.0.1:21");
	g_assert_true (pk_proxy_settings_equal (settings, loaded));
	g_clear_pointer (&loaded, pk_proxy_settings_free);

	ret = pk_proxy_store_load (conf, 500, "/org/freedesktop/logind/session-8", &loaded, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_null (loaded);

	/* empty settings remove the file again */
	g_clear_pointer (&settings, pk_proxy_settings_free);
	settings = pk_proxy_settings_new ("", "", "", "", "", "");
	g_assert_true (pk_proxy_settings_is_empty (settings));
	g_assert_true (pk_proxy_settings_equal (settings, NULL));
	ret = pk_proxy_store_save (conf, 500, session, settings, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_false (g_file_test (session_file, G_FILE_TEST_EXISTS));

	/* a caller without a session is keyed by uid */
	g_clear_pointer (&settings, pk_proxy_settings_free);
	settings = pk_proxy_settings_new (NULL, NULL, NULL, "localhost:1080", NULL, NULL);
	ret = pk_proxy_store_save (conf, 501, NULL, settings, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_true (g_file_test (uid_file, G_FILE_TEST_IS_REGULAR));
	ret = pk_proxy_store_load (conf, 501, NULL, &loaded, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_nonnull (loaded);
	g_assert_cmpstr (loaded->socks, ==, "localhost:1080");
	g_unlink (uid_file);
}

static void
pk_test_transaction_db_func (void)
{
	guint value;
	gchar *tid;
	gboolean ret;
	gdouble ms;
	GError *error = NULL;
	g_autoptr(PkTransactionDb) db = NULL;
	g_autoptr(GKeyFile) conf = pk_test_conf_new ();

	/* remove the self check file */
	pk_test_remove_transaction_db ();

	/* check we created quickly */
	g_test_timer_start ();
	db = pk_transaction_db_new (conf);
	ret = pk_transaction_db_load (db, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	ms = g_test_timer_elapsed ();
	g_assert_cmpfloat (ms, <, 1.5);
	g_object_unref (db);

	/* check we opened quickly */
	g_test_timer_start ();
	db = pk_transaction_db_new (conf);
	ret = pk_transaction_db_load (db, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	ms = g_test_timer_elapsed ();
	g_assert_cmpfloat (ms, <, 0.1);

	/* do we get the correct time on a blank database */
	value = pk_transaction_db_action_time_since (db, PK_ROLE_ENUM_REFRESH_CACHE);
	g_assert_cmpint (value, ==, G_MAXUINT);

	/* get an tid object */
	g_test_timer_start ();
	tid = pk_transaction_db_generate_id (db);
	ms = g_test_timer_elapsed ();
	g_assert_cmpfloat (ms, <, 0.002);
	g_free (tid);

	/* get an tid object (no wait) */
	g_test_timer_start ();
	tid = pk_transaction_db_generate_id (db);
	ms = g_test_timer_elapsed ();
	g_assert_cmpfloat (ms, <, 0.005);
	g_free (tid);

	/* set the correct time */
	ret = pk_transaction_db_action_time_reset (db, PK_ROLE_ENUM_REFRESH_CACHE);
	g_assert_true (ret);

	/* do the deferred write */
	g_test_timer_start ();
	_g_test_loop_wait (2000);

	/* do we get the correct time */
	value = pk_transaction_db_action_time_since (db, PK_ROLE_ENUM_REFRESH_CACHE);
	g_assert_cmpint (value, >, 1);
	g_assert_cmpint (value, <=, 4);

	/* does the stored package list come back as package objects */
	{
		g_autoptr(GList) list = NULL;
		GPtrArray *packages;
		PkPackage *pkg;

		tid = pk_transaction_db_generate_id (db);
		g_assert_true (pk_transaction_db_add (db, tid));
		g_assert_true (pk_transaction_db_set_data (
		    db,
		    tid,
		    "installing\tfoo;1.0;x86_64;fedora;\tFoo summary\n"
		    "removing\tbar;2.0;noarch;;\t\n"
		    /* PackageKit 1.x IDs had no separate origin */
		    "updating\tbaz;3.0;i386;installed:fedora\tBaz summary"));
		g_free (tid);
		list = pk_transaction_db_get_list (db, 0);
		g_assert_cmpint (g_list_length (list), ==, 1);
		packages = pk_history_item_get_packages (PK_HISTORY_ITEM (list->data));
		g_assert_nonnull (packages);
		g_assert_cmpint (packages->len, ==, 3);
		pkg = g_ptr_array_index (packages, 0);
		g_assert_cmpint (pk_package_get_info (pkg), ==, PK_INFO_ENUM_INSTALLING);
		g_assert_cmpstr (pk_package_get_id (pkg), ==, "foo;1.0;x86_64;fedora;");
		g_assert_cmpstr (pk_package_get_summary (pkg), ==, "Foo summary");
		pkg = g_ptr_array_index (packages, 1);
		g_assert_cmpint (pk_package_get_info (pkg), ==, PK_INFO_ENUM_REMOVING);
		g_assert_cmpstr (pk_package_get_id (pkg), ==, "bar;2.0;noarch;;");
		pkg = g_ptr_array_index (packages, 2);
		g_assert_cmpint (pk_package_get_info (pkg), ==, PK_INFO_ENUM_UPDATING);
		g_assert_cmpstr (pk_package_get_id (pkg), ==, "baz;3.0;i386;installed:fedora;");
		g_assert_cmpstr (pk_package_get_summary (pkg), ==, "Baz summary");
		g_list_free_full (g_steal_pointer (&list), g_object_unref);
	}
}

static PkTransactionDb *db = NULL;

static void
pk_test_scheduler_finished_cb (PkTransaction *transaction,
			       const gchar *exit_text,
			       guint time,
			       gpointer user_data)
{
	_g_test_loop_quit ();
}

static gchar *
pk_test_scheduler_create_transaction (PkScheduler *tlist)
{
	gchar *tid;
	gboolean ret;
	GError *error = NULL;

	/* get tid */
	tid = pk_transaction_db_generate_id (db);

	/* create PkTransaction instance */
	ret = pk_scheduler_create (tlist, tid, ":" PK_DBUS_SERVICE, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	return tid;
}

/* ---- generic spawn module, driven through the real loader and a Python helper ---- */

static guint sm_packages = 0;
static guint sm_details = 0;
static guint sm_update_details = 0;
static guint sm_files = 0;
static guint sm_repo_details = 0;
static guint sm_system_upgrades = 0;
static guint sm_item_progress = 0;
static guint sm_require_restart = 0;
static guint sm_eula = 0;
static guint sm_repo_sig = 0;
static guint sm_percentage = 0;
static gint sm_status = -1;
static gint sm_error = -1;
static gint sm_exit = -1;

static void
pk_test_spawn_module_packages_cb (PkBackendJob *job, GPtrArray *packages, gpointer user_data)
{
	sm_packages += packages->len;
}

static void
pk_test_spawn_module_details_cb (PkBackendJob *job, PkDetails *item, gpointer user_data)
{
	g_assert_cmpstr (pk_details_get_license (item), ==, "MIT");
	g_assert_cmpuint (pk_details_get_size (item), ==, 1234);
	sm_details++;
}

static void
pk_test_spawn_module_update_details_cb (PkBackendJob *job, GPtrArray *items, gpointer user_data)
{
	for (guint i = 0; i < items->len; i++) {
		PkUpdateDetail *item = g_ptr_array_index (items, i);
		GPtrArray *issues = pk_update_detail_get_issues (item);
		PkIssue *issue;

		g_assert_cmpstr (pk_update_detail_get_time_issued (item),
				 ==,
				 "2026-01-01T00:00:00Z");
		g_assert_nonnull (issues);
		g_assert_cmpuint (issues->len, ==, 1);
		issue = g_ptr_array_index (issues, 0);
		g_assert_cmpint (pk_issue_get_kind (issue), ==, PK_ISSUE_KIND_ENUM_CVE);
		g_assert_cmpstr (pk_issue_get_id (issue), ==, "CVE-2026-0001");
		g_assert_null (pk_issue_get_title (issue));
	}
	sm_update_details += items->len;
}

static void
pk_test_spawn_module_files_cb (PkBackendJob *job, PkFiles *item, gpointer user_data)
{
	GPtrArray *files = pk_files_get_files (item);
	g_assert_cmpuint (files->len, ==, 2);
	g_assert_cmpstr (pk_file_get_path (g_ptr_array_index (files, 0)), ==, "/usr/bin/foo");
	g_assert_cmpint (pk_file_get_kind (g_ptr_array_index (files, 0)),
			 ==,
			 PK_FILE_KIND_ENUM_REGULAR);
	g_assert_cmpint (pk_file_get_kind (g_ptr_array_index (files, 1)),
			 ==,
			 PK_FILE_KIND_ENUM_DIRECTORY);
	sm_files++;
}

static void
pk_test_spawn_module_repo_detail_cb (PkBackendJob *job, PkRepoDetail *item, gpointer user_data)
{
	sm_repo_details++;
}

static void
pk_test_spawn_module_system_upgrade_cb (PkBackendJob *job,
					PkSystemUpgrade *item,
					gpointer user_data)
{
	sm_system_upgrades++;
	g_assert_cmpstr (pk_system_upgrade_get_id (item), ==, "test-2");
	g_assert_cmpstr (pk_system_upgrade_get_os_id (item), ==, "org.example.test");
	g_assert_cmpstr (pk_system_upgrade_get_version (item), ==, "2");
	g_assert_cmpstr (pk_system_upgrade_get_name (item), ==, "Test OS 2");
	g_assert_null (pk_system_upgrade_get_summary (item));
	g_assert_cmpint (pk_system_upgrade_get_kind (item), ==, PK_RELEASE_KIND_ENUM_STABLE);
	g_assert_cmpuint (pk_system_upgrade_get_download_size (item), ==, 1234);
	g_assert_cmpstr (pk_system_upgrade_get_url (item), ==, "https://example.org/2");
}

static void
pk_test_spawn_module_item_progress_cb (PkBackendJob *job, PkItemProgress *item, gpointer user_data)
{
	sm_item_progress++;
}

static void
pk_test_spawn_module_require_restart_cb (PkBackendJob *job,
					 PkRequireRestart *item,
					 gpointer user_data)
{
	sm_require_restart++;
}

static void
pk_test_spawn_module_eula_cb (PkBackendJob *job, PkEulaRequired *item, gpointer user_data)
{
	g_assert_cmpstr (pk_eula_required_get_eula_id (item), ==, "eula-1");
	sm_eula++;
}

static void
pk_test_spawn_module_repo_sig_cb (PkBackendJob *job, PkSigningKeyRequired *item, gpointer user_data)
{
	g_autofree gchar *key_id = NULL;
	g_object_get (item, "key-id", &key_id, NULL);
	g_assert_cmpstr (key_id, ==, "ABCDEF");
	sm_repo_sig++;
}

static void
pk_test_spawn_module_percentage_cb (PkBackendJob *job, guint percentage, gpointer user_data)
{
	sm_percentage = percentage;
}

static void
pk_test_spawn_module_status_cb (PkBackendJob *job, PkStatusEnum status, gpointer user_data)
{
	sm_status = status;
}

static void
pk_test_spawn_module_error_cb (PkBackendJob *job, PkError *item, gpointer user_data)
{
	sm_error = pk_error_get_code (item);
}

static void
pk_test_spawn_module_finished_cb (PkBackendJob *job, PkExitEnum exit, gpointer user_data)
{
	sm_exit = exit;
	_g_test_loop_quit ();
}

static PkBackendJob *
pk_test_spawn_module_job_new (GKeyFile *conf, PkBackend *backend)
{
	PkBackendJob *job = pk_backend_job_new (conf);
	struct
	{
		PkBackendJobSignal signal;
		gpointer cb;
	} vfuncs[] = {
		{ PK_BACKEND_SIGNAL_PACKAGES, pk_test_spawn_module_packages_cb },
		{ PK_BACKEND_SIGNAL_DETAILS, pk_test_spawn_module_details_cb },
		{ PK_BACKEND_SIGNAL_UPDATE_DETAILS, pk_test_spawn_module_update_details_cb },
		{ PK_BACKEND_SIGNAL_FILES, pk_test_spawn_module_files_cb },
		{ PK_BACKEND_SIGNAL_REPO_DETAIL, pk_test_spawn_module_repo_detail_cb },
		{ PK_BACKEND_SIGNAL_SYSTEM_UPGRADE, pk_test_spawn_module_system_upgrade_cb },
		{ PK_BACKEND_SIGNAL_ITEM_PROGRESS, pk_test_spawn_module_item_progress_cb },
		{ PK_BACKEND_SIGNAL_REQUIRE_RESTART, pk_test_spawn_module_require_restart_cb },
		{ PK_BACKEND_SIGNAL_EULA_REQUIRED, pk_test_spawn_module_eula_cb },
		{ PK_BACKEND_SIGNAL_SIGNING_KEY_REQUIRED, pk_test_spawn_module_repo_sig_cb },
		{ PK_BACKEND_SIGNAL_PERCENTAGE, pk_test_spawn_module_percentage_cb },
		{ PK_BACKEND_SIGNAL_STATUS_CHANGED, pk_test_spawn_module_status_cb },
		{ PK_BACKEND_SIGNAL_ERROR_CODE, pk_test_spawn_module_error_cb },
		{ PK_BACKEND_SIGNAL_FINISHED, pk_test_spawn_module_finished_cb },
	};

	pk_backend_job_set_backend (job, backend);
	for (guint i = 0; i < G_N_ELEMENTS (vfuncs); i++)
		pk_backend_job_set_vfunc (job,
					  vfuncs[i].signal,
					  PK_BACKEND_JOB_VFUNC (vfuncs[i].cb),
					  NULL);
	sm_packages = sm_details = sm_update_details = sm_files = sm_repo_details = 0;
	sm_system_upgrades = sm_item_progress = sm_require_restart = sm_eula = sm_repo_sig = 0;
	sm_percentage = 0;
	sm_status = sm_error = sm_exit = -1;
	pk_backend_start_job (backend, job);
	return job;
}

/* waits for the job to finish, then releases it */
static void
pk_test_spawn_module_job_wait (PkBackend *backend, PkBackendJob *job, guint timeout_ms)
{
	_g_test_loop_run_with_timeout (timeout_ms);
	g_assert_true (pk_backend_job_get_is_finished (job));
	pk_backend_stop_job (backend, job);
	g_object_unref (job);
}

static void
pk_test_spawn_module_func (void)
{
	gboolean ret;
	const gchar *package_ids[] = { "foo;1.0;x86_64;main;", "bar;2.1;x86_64;main;", NULL };
	const gchar *values[] = { "ba", "foo", NULL };
	const gchar *repo_suites[] = { "stable", "testing", NULL };
	GVariantBuilder repo;
	GVariantBuilder repo_keys;
	GVariantBuilder repo_options;
	g_autoptr(GError) error = NULL;
	g_autoptr(GKeyFile) conf = NULL;
	g_autoptr(PkBackend) backend = NULL;
	g_autoptr(PkBackend) broken = NULL;
	g_autofree gchar *root_dir = NULL;
	g_autofree gchar *broken_dir = NULL;
	g_autofree gchar *broken_manifest = NULL;
	g_auto(GStrv) mime_types = NULL;
	PkBackendJob *job;

	conf = pk_test_conf_new ();
	g_key_file_set_string (conf, "Daemon", "DefaultBackend", "test_spawn");
	g_key_file_set_integer (conf, "Daemon", "BackendShutdownTimeout", 1);

	/* no module of that name, but a manifest: the spawn module is loaded and says hello */
	backend = pk_backend_new (conf);
	ret = pk_backend_load (backend, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_cmpstr (pk_backend_get_name (backend), ==, "test_spawn");
	g_assert_cmpstr (pk_backend_get_description (backend), ==, "Test spawn backend");
	g_assert_cmpstr (pk_backend_get_author (backend), ==, "PackageKit developers");
	g_assert_true (
	    pk_bitfield_contain (pk_backend_get_roles (backend), PK_ROLE_ENUM_SEARCH_NAME));
	g_assert_true (pk_bitfield_contain (pk_backend_get_roles (backend), PK_ROLE_ENUM_RESOLVE));
	g_assert_false (
	    pk_bitfield_contain (pk_backend_get_roles (backend), PK_ROLE_ENUM_SEARCH_GROUP));
	g_assert_true (
	    pk_bitfield_contain (pk_backend_get_filters (backend), PK_FILTER_ENUM_DEVELOPMENT));
	g_assert_true (pk_bitfield_contain (pk_backend_get_groups (backend), PK_GROUP_ENUM_SYSTEM));
	mime_types = pk_backend_get_mime_types (backend);
	g_assert_cmpstr (mime_types[0], ==, "application/x-test");
	g_assert_null (mime_types[1]);

	/* only the transaction flags the helper lists, and "none" */
	g_assert_cmpuint (pk_backend_get_transaction_flags (backend),
			  ==,
			  pk_bitfield_from_enums (PK_TRANSACTION_FLAG_ENUM_NONE,
						  PK_TRANSACTION_FLAG_ENUM_SIMULATE,
						  PK_TRANSACTION_FLAG_ENUM_ALLOW_UNTRUSTED,
						  -1));

	/* a query: two batches of packages, progress, status */
	job = pk_test_spawn_module_job_new (conf, backend);
	pk_backend_search_names (backend,
				 job,
				 pk_bitfield_value (PK_FILTER_ENUM_INSTALLED),
				 (gchar **) values);
	pk_test_spawn_module_job_wait (backend, job, 5000);
	g_assert_cmpint (sm_exit, ==, PK_EXIT_ENUM_SUCCESS);
	g_assert_cmpint (sm_error, ==, -1);
	g_assert_cmpuint (sm_packages, ==, 3);
	g_assert_cmpuint (sm_percentage, ==, 100);
	g_assert_cmpint (sm_status, ==, PK_STATUS_ENUM_FINISHED);

	/* the other result events, on the same helper */
	job = pk_test_spawn_module_job_new (conf, backend);
	pk_backend_get_details (backend, job, (gchar **) package_ids);
	pk_test_spawn_module_job_wait (backend, job, 5000);
	g_assert_cmpint (sm_exit, ==, PK_EXIT_ENUM_SUCCESS);
	g_assert_cmpuint (sm_details, ==, 2);

	job = pk_test_spawn_module_job_new (conf, backend);
	pk_backend_get_update_detail (backend, job, (gchar **) package_ids);
	pk_test_spawn_module_job_wait (backend, job, 5000);
	g_assert_cmpuint (sm_update_details, ==, 2);

	job = pk_test_spawn_module_job_new (conf, backend);
	pk_backend_get_files (backend, job, (gchar **) package_ids);
	pk_test_spawn_module_job_wait (backend, job, 5000);
	g_assert_cmpuint (sm_files, ==, 2);

	job = pk_test_spawn_module_job_new (conf, backend);
	pk_backend_get_repo_list (backend, job, 0);
	pk_test_spawn_module_job_wait (backend, job, 5000);
	g_assert_cmpuint (sm_repo_details, ==, 2);

	job = pk_test_spawn_module_job_new (conf, backend);
	pk_backend_get_system_upgrades (backend, job);
	pk_test_spawn_module_job_wait (backend, job, 5000);
	g_assert_cmpuint (sm_system_upgrades, ==, 1);

	/* transaction progress events */
	job = pk_test_spawn_module_job_new (conf, backend);
	pk_backend_install_packages (backend,
				     job,
				     pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_SIMULATE),
				     (gchar **) package_ids);
	pk_test_spawn_module_job_wait (backend, job, 5000);
	g_assert_cmpint (sm_exit, ==, PK_EXIT_ENUM_SUCCESS);
	g_assert_cmpuint (sm_item_progress, ==, 2);
	g_assert_cmpuint (sm_require_restart, ==, 1);

	/* interaction events */
	job = pk_test_spawn_module_job_new (conf, backend);
	pk_backend_repo_enable (backend, job, "main", TRUE);
	pk_test_spawn_module_job_wait (backend, job, 5000);
	g_assert_cmpuint (sm_eula, ==, 1);

	job = pk_test_spawn_module_job_new (conf, backend);
	pk_backend_repo_set_data (backend, job, "main", "key", "value");
	pk_test_spawn_module_job_wait (backend, job, 5000);
	g_assert_cmpuint (sm_repo_sig, ==, 1);

	/* a repository to add, with its nested description and options */
	g_variant_builder_init (&repo, G_VARIANT_TYPE_VARDICT);
	g_variant_builder_add (&repo, "{sv}", "name", g_variant_new_string ("Example Product"));
	g_variant_builder_add (&repo, "{sv}", "vendor", g_variant_new_string ("Example Corp"));
	g_variant_builder_add (&repo,
			       "{sv}",
			       "url",
			       g_variant_new_string ("https://packages.example.org/spawn"));
	g_variant_builder_init (&repo_keys, G_VARIANT_TYPE ("a(ss)"));
	g_variant_builder_add (&repo_keys,
			       "(ss)",
			       "openpgp",
			       "-----BEGIN PGP PUBLIC KEY BLOCK-----\n\nAAAA\n"
			       "-----END PGP PUBLIC KEY BLOCK-----\n");
	g_variant_builder_add (&repo, "{sv}", "keys", g_variant_builder_end (&repo_keys));
	g_variant_builder_init (&repo_options, G_VARIANT_TYPE_VARDICT);
	g_variant_builder_add (&repo_options,
			       "{sv}",
			       "suites",
			       g_variant_new_strv (repo_suites, -1));
	g_variant_builder_add (&repo_options, "{sv}", "signed", g_variant_new_boolean (TRUE));
	g_variant_builder_add (&repo_options, "{sv}", "priority", g_variant_new_uint32 (7));
	g_variant_builder_add (&repo_options, "{sv}", "channel", g_variant_new_string ("beta"));
	sm_repo_details = 0;
	sm_error = -1;
	job = pk_test_spawn_module_job_new (conf, backend);
	pk_backend_repo_install (backend,
				 job,
				 0,
				 "org.example.spawn",
				 g_variant_builder_end (&repo),
				 g_variant_builder_end (&repo_options));
	pk_test_spawn_module_job_wait (backend, job, 5000);
	g_assert_cmpint (sm_error, ==, -1);
	g_assert_cmpint (sm_exit, ==, PK_EXIT_ENUM_SUCCESS);
	g_assert_cmpuint (sm_repo_details, ==, 1);

	/* errors: a specific one, and an exception in the helper */
	job = pk_test_spawn_module_job_new (conf, backend);
	pk_backend_trust_signing_key (backend, job, "KEY", "updates");
	pk_test_spawn_module_job_wait (backend, job, 5000);
	g_assert_cmpint (sm_error, ==, PK_ERROR_ENUM_GPG_FAILURE);

	job = pk_test_spawn_module_job_new (conf, backend);
	pk_backend_resolve (backend, job, 0, (gchar **) values);
	pk_test_spawn_module_job_wait (backend, job, 5000);
	g_assert_cmpint (sm_error, ==, PK_ERROR_ENUM_INTERNAL_ERROR);
	g_assert_cmpint (sm_exit, ==, PK_EXIT_ENUM_FAILED);

	/* in-band cancel: the helper stops at its next check */
	job = pk_test_spawn_module_job_new (conf, backend);
	pk_backend_install_packages (backend, job, 0, (gchar **) package_ids);
	pk_backend_cancel (backend, job);
	pk_test_spawn_module_job_wait (backend, job, 5000);
	g_assert_cmpint (sm_error, ==, PK_ERROR_ENUM_TRANSACTION_CANCELLED);

	/* the helper exits mid-job: internal error, and the next job gets a fresh helper */
	g_test_expect_message ("PackageKit-test_spawn",
			       G_LOG_LEVEL_WARNING,
			       "*helper exited during job*");
	job = pk_test_spawn_module_job_new (conf, backend);
	pk_backend_refresh_cache (backend, job, TRUE);
	pk_test_spawn_module_job_wait (backend, job, 5000);
	g_assert_cmpint (sm_error, ==, PK_ERROR_ENUM_INTERNAL_ERROR);

	job = pk_test_spawn_module_job_new (conf, backend);
	pk_backend_refresh_cache (backend, job, FALSE);
	pk_test_spawn_module_job_wait (backend, job, 5000);
	g_assert_cmpint (sm_exit, ==, PK_EXIT_ENUM_SUCCESS);

	/* idle exit after BackendShutdownTimeout, restart on the next job */
	_g_test_loop_wait (2500);
	job = pk_test_spawn_module_job_new (conf, backend);
	pk_backend_search_names (backend, job, 0, (gchar **) values);
	pk_test_spawn_module_job_wait (backend, job, 5000);
	g_assert_cmpuint (sm_packages, ==, 3);

	/* cancel escalation: cancel and SIGTERM are ignored, SIGKILL is allowed by the manifest */
	g_test_expect_message ("PackageKit-test_spawn",
			       G_LOG_LEVEL_WARNING,
			       "*did not finish job*");
	g_test_expect_message ("PackageKit-test_spawn",
			       G_LOG_LEVEL_WARNING,
			       "*ignored SIGTERM, sending SIGKILL*");
	job = pk_test_spawn_module_job_new (conf, backend);
	pk_backend_remove_packages (backend, job, 0, (gchar **) package_ids);
	pk_backend_cancel (backend, job);
	pk_test_spawn_module_job_wait (backend, job, 15000);
	g_assert_cmpint (sm_error, ==, PK_ERROR_ENUM_PROCESS_KILL);
	g_test_assert_expected_messages ();

	ret = pk_backend_unload (backend);
	g_assert_true (ret);

	/* a manifest whose helper cannot be started fails the load */
	root_dir = pk_util_get_root_dir (conf);
	broken_dir = g_build_filename (root_dir, PK_BACKENDS_DIR, "test_broken", NULL);
	broken_manifest = g_build_filename (broken_dir, "backend.conf", NULL);
	g_assert_cmpint (g_mkdir_with_parents (broken_dir, 0755), ==, 0);
	ret = g_file_set_contents (broken_manifest, "[Backend]\nExec=does-not-exist\n", -1, NULL);
	g_assert_true (ret);
	g_key_file_set_string (conf, "Daemon", "DefaultBackend", "test_broken");
	broken = pk_backend_new (conf);
	ret = pk_backend_load (broken, &error);
	g_assert_false (ret);
	g_assert_nonnull (error);
	g_assert_nonnull (strstr (error->message, "does-not-exist"));
}

static void
pk_test_scheduler_func (void)
{
	gboolean ret;
	gchar *tid;
	guint size;
	gchar **array;
	PkTransaction *transaction;
	GError *error = NULL;
	g_autofree gchar *tid_item1 = NULL;
	g_autofree gchar *tid_item2 = NULL;
	g_autofree gchar *tid_item3 = NULL;
	g_autoptr(GKeyFile) conf = NULL;
	g_autoptr(PkBackend) backend = NULL;
	g_autoptr(PkScheduler) tlist = NULL;

	/* remove the self check file */
	pk_test_remove_transaction_db ();

	conf = pk_test_conf_new ();
	db = pk_transaction_db_new (conf);
	ret = pk_transaction_db_load (db, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	/* try to load a valid backend */
	backend = pk_backend_new (conf);
	g_key_file_set_string (conf, "Daemon", "DefaultBackend", "dummy");
	g_key_file_set_string (conf, "Daemon", "MaximumPackagesToProcess", "1000");
	ret = pk_backend_load (backend, NULL);
	g_assert_true (ret);

	/* get a transaction list object */
	tlist = pk_scheduler_new (conf);
	g_assert_true (tlist != NULL);

	/* make sure we get a valid tid */
	pk_scheduler_set_backend (tlist, backend);
	tid = pk_transaction_db_generate_id (db);
	g_assert_true (tid != NULL);

	/* create a transaction object */
	ret = pk_scheduler_create (tlist, tid, ":" PK_DBUS_SERVICE, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	/* make sure we get the right object back */
	transaction = pk_scheduler_get_transaction (tlist, tid);
	g_assert_true (transaction != NULL);
	g_assert_cmpint (pk_transaction_get_state (transaction), ==, PK_TRANSACTION_STATE_NEW);

	/* the hints passed at creation time end up on the job */
	{
		PkBackendJob *job = pk_transaction_get_backend_job (transaction);
		g_autoptr(GVariant) hints = NULL;
		g_autoptr(GVariant) hints_bad_type = NULL;
		g_autoptr(GVariant) hints_bad_value = NULL;

		hints = g_variant_ref_sink (
		    g_variant_new_parsed ("{'locale': <'en_GB.UTF-8'>, 'background': <true>, "
					  "'interactive': <false>, 'cache-age': <uint32 3600>}"));
		ret = pk_transaction_set_hints (transaction, hints, &error);
		g_assert_no_error (error);
		g_assert_true (ret);
		g_assert_cmpstr (pk_backend_job_get_locale (job), ==, "en_GB.UTF-8");
		g_assert_true (pk_backend_job_get_background (job));
		g_assert_false (pk_backend_job_get_interactive (job));
		/* the job takes 30 minutes off the requested cache age */
		g_assert_cmpuint (pk_backend_job_get_cache_age (job), ==, 3600 - 30 * 60);

		/* a value of the wrong type is refused */
		hints_bad_type = g_variant_ref_sink (
		    g_variant_new_parsed ("{'background': <'yes'>}"));
		ret = pk_transaction_set_hints (transaction, hints_bad_type, &error);
		g_assert_error (error, PK_TRANSACTION_ERROR, PK_TRANSACTION_ERROR_INPUT_INVALID);
		g_assert_false (ret);
		g_clear_error (&error);

		/* and so is a value that makes no sense */
		hints_bad_value = g_variant_ref_sink (
		    g_variant_new_parsed ("{'cache-age': <uint32 0>}"));
		ret = pk_transaction_set_hints (transaction, hints_bad_value, &error);
		g_assert_error (error, PK_TRANSACTION_ERROR, PK_TRANSACTION_ERROR_INPUT_INVALID);
		g_assert_false (ret);
		g_clear_error (&error);
	}

	/* get size one we have in queue */
	size = pk_scheduler_get_size (tlist);
	g_assert_cmpint (size, ==, 1);

	/* get transactions (committed, not finished) in progress */
	array = pk_scheduler_get_array (tlist);
	size = g_strv_length (array);
	g_assert_cmpint (size, ==, 0);
	g_strfreev (array);

	/* add again the same tid (should fail) */
	ret = pk_scheduler_create (tlist, tid, ":" PK_DBUS_SERVICE, &error);
	g_assert_error (error, 1, 0);
	g_assert_true (!ret);
	g_clear_error (&error);

	/* remove without ever committing */
	ret = pk_scheduler_remove (tlist, tid);
	g_assert_true (ret);

	/* get size none we have in queue */
	size = pk_scheduler_get_size (tlist);
	g_assert_cmpint (size, ==, 0);

	/* get a new tid */
	g_free (tid);
	tid = pk_transaction_db_generate_id (db);

	/* create another transaction */
	ret = pk_scheduler_create (tlist, tid, ":" PK_DBUS_SERVICE, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	/* get from db */
	transaction = pk_scheduler_get_transaction (tlist, tid);
	g_assert_true (transaction != NULL);
	g_signal_connect (transaction,
			  "finished",
			  G_CALLBACK (pk_test_scheduler_finished_cb),
			  NULL);

	/* this tests the run-on-commit action */
	pk_transaction_get_updates (transaction,
				    g_variant_new ("(t)", pk_bitfield_value (PK_FILTER_ENUM_NONE)),
				    NULL);

	/* make sure transaction has correct flags */
	transaction = pk_scheduler_get_transaction (tlist, tid);
	g_assert_cmpint (pk_transaction_get_state (transaction), ==, PK_TRANSACTION_STATE_RUNNING);

	/* get present role */
	ret = pk_scheduler_role_present (tlist, PK_ROLE_ENUM_GET_UPDATES);
	g_assert_true (ret);

	/* get non-present role */
	ret = pk_scheduler_role_present (tlist, PK_ROLE_ENUM_SEARCH_NAME);
	g_assert_true (!ret);

	/* get size we have in queue */
	size = pk_scheduler_get_size (tlist);
	g_assert_cmpint (size, ==, 1);

	/* get transactions (committed, not finished) in progress */
	array = pk_scheduler_get_array (tlist);
	size = g_strv_length (array);
	g_assert_cmpint (size, ==, 1);
	g_strfreev (array);

	/* wait for Finished */
	_g_test_loop_run_with_timeout (2000);

	/* get size one we have in queue */
	size = pk_scheduler_get_size (tlist);
	g_assert_cmpint (size, ==, 1);

	/* get transactions (committed, not finished) in progress (none) */
	array = pk_scheduler_get_array (tlist);
	size = g_strv_length (array);
	g_assert_cmpint (size, ==, 0);
	g_strfreev (array);

	/* remove already removed */
	ret = pk_scheduler_remove (tlist, tid);
	g_assert_true (!ret);

	/* wait for Cleanup */
	_g_test_loop_wait (10000);

	/* make sure queue empty */
	size = pk_scheduler_get_size (tlist);
	g_assert_cmpint (size, ==, 0);

	g_free (tid);

	/* create three instances in list */
	tid_item1 = pk_test_scheduler_create_transaction (tlist);
	tid_item2 = pk_test_scheduler_create_transaction (tlist);
	tid_item3 = pk_test_scheduler_create_transaction (tlist);

	/* get all transactions in queue */
	size = pk_scheduler_get_size (tlist);
	g_assert_cmpint (size, ==, 3);

	/* get transactions (committed, not finished) committed */
	array = pk_scheduler_get_array (tlist);
	size = g_strv_length (array);
	g_assert_cmpint (size, ==, 0);
	g_strfreev (array);

	transaction = pk_scheduler_get_transaction (tlist, tid_item1);
	g_signal_connect (transaction,
			  "finished",
			  G_CALLBACK (pk_test_scheduler_finished_cb),
			  NULL);
	transaction = pk_scheduler_get_transaction (tlist, tid_item2);
	g_signal_connect (transaction,
			  "finished",
			  G_CALLBACK (pk_test_scheduler_finished_cb),
			  NULL);
	transaction = pk_scheduler_get_transaction (tlist, tid_item3);
	g_signal_connect (transaction,
			  "finished",
			  G_CALLBACK (pk_test_scheduler_finished_cb),
			  NULL);

	/* this starts one action */
	array = g_strsplit ("dave", " ", -1);
	transaction = pk_scheduler_get_transaction (tlist, tid_item1);
	pk_transaction_make_exclusive (transaction);
	pk_transaction_search_details (
	    transaction,
	    g_variant_new ("(t^as)", pk_bitfield_value (PK_FILTER_ENUM_NONE), array),
	    NULL);
	g_strfreev (array);

	/* this should be chained after the first action completes */
	array = g_strsplit ("power", " ", -1);
	transaction = pk_scheduler_get_transaction (tlist, tid_item2);
	pk_transaction_make_exclusive (transaction);
	pk_transaction_search_names (
	    transaction,
	    g_variant_new ("(t^as)", pk_bitfield_value (PK_FILTER_ENUM_NONE), array),
	    NULL);
	g_strfreev (array);

	/* this starts be chained after the second action completes */
	array = g_strsplit ("paul", " ", -1);
	transaction = pk_scheduler_get_transaction (tlist, tid_item3);
	pk_transaction_make_exclusive (transaction);
	pk_transaction_search_details (
	    transaction,
	    g_variant_new ("(t^as)", pk_bitfield_value (PK_FILTER_ENUM_NONE), array),
	    NULL);
	g_strfreev (array);

	/* get transactions (committed, not finished) in progress (all) */
	array = pk_scheduler_get_array (tlist);
	size = g_strv_length (array);
	g_assert_cmpint (size, ==, 3);
	g_strfreev (array);

	/* wait for first action */
	_g_test_loop_run_with_timeout (10000);

	/* get all transactions in queue */
	size = pk_scheduler_get_size (tlist);
	g_assert_cmpint (size, ==, 3);

	/* get transactions (committed, not finished) (two, first one finished) */
	array = pk_scheduler_get_array (tlist);
	size = g_strv_length (array);
	g_assert_cmpint (size, ==, 2);
	g_strfreev (array);

	/* make sure transaction1 has correct flags */
	transaction = pk_scheduler_get_transaction (tlist, tid_item1);
	g_assert_cmpint (pk_transaction_get_state (transaction), ==, PK_TRANSACTION_STATE_FINISHED);

	/* make sure transaction2 has correct flags */
	transaction = pk_scheduler_get_transaction (tlist, tid_item2);
	g_assert_cmpint (pk_transaction_get_state (transaction), ==, PK_TRANSACTION_STATE_RUNNING);

	/* make sure transaction3 has correct flags */
	transaction = pk_scheduler_get_transaction (tlist, tid_item3);
	g_assert_cmpint (pk_transaction_get_state (transaction), ==, PK_TRANSACTION_STATE_READY);

	/* wait for second action */
	_g_test_loop_run_with_timeout (10000);

	/* get all transactions in queue */
	size = pk_scheduler_get_size (tlist);
	g_assert_cmpint (size, ==, 3);

	/* get transactions (committed, not finished) in progress (one) */
	array = pk_scheduler_get_array (tlist);
	size = g_strv_length (array);
	g_assert_cmpint (size, ==, 1);
	g_strfreev (array);

	/* make sure transaction1 has correct flags */
	transaction = pk_scheduler_get_transaction (tlist, tid_item1);
	g_assert_cmpint (pk_transaction_get_state (transaction), ==, PK_TRANSACTION_STATE_FINISHED);

	/* make sure transaction2 has correct flags */
	transaction = pk_scheduler_get_transaction (tlist, tid_item2);
	g_assert_cmpint (pk_transaction_get_state (transaction), ==, PK_TRANSACTION_STATE_FINISHED);

	/* make sure transaction3 has correct flags */
	transaction = pk_scheduler_get_transaction (tlist, tid_item3);
	g_assert_cmpint (pk_transaction_get_state (transaction), ==, PK_TRANSACTION_STATE_RUNNING);

	/* wait for third action */
	_g_test_loop_run_with_timeout (10000);

	/* get all transactions in queue */
	size = pk_scheduler_get_size (tlist);
	g_assert_cmpint (size, ==, 3);

	/* get transactions (committed, not finished) in progress (none) */
	array = pk_scheduler_get_array (tlist);
	size = g_strv_length (array);
	g_assert_cmpint (size, ==, 0);
	g_strfreev (array);

	/* make sure transaction1 has correct flags */
	transaction = pk_scheduler_get_transaction (tlist, tid_item1);
	g_assert_cmpint (pk_transaction_get_state (transaction), ==, PK_TRANSACTION_STATE_FINISHED);

	/* make sure transaction2 has correct flags */
	transaction = pk_scheduler_get_transaction (tlist, tid_item2);
	g_assert_cmpint (pk_transaction_get_state (transaction), ==, PK_TRANSACTION_STATE_FINISHED);

	/* make sure transaction3 has correct flags */
	transaction = pk_scheduler_get_transaction (tlist, tid_item3);
	g_assert_cmpint (pk_transaction_get_state (transaction), ==, PK_TRANSACTION_STATE_FINISHED);

	/* wait for Cleanup */
	_g_test_loop_wait (10000);

	/* get transactions in queue */
	size = pk_scheduler_get_size (tlist);
	g_assert_cmpint (size, <, 3); /* at least one should have timed out */

	/* get transactions (committed, not finished) in progress (neither - again) */
	array = pk_scheduler_get_array (tlist);
	size = g_strv_length (array);
	g_assert_cmpint (size, ==, 0);
	g_strfreev (array);

	g_object_unref (db);
}

static void
pk_test_scheduler_parallel_func (void)
{
	guint size;
	gboolean ret;
	guint i;
	gchar **array;
	PkTransaction *transaction1;
	PkTransaction *transaction2;
	PkTransaction *transaction3;
	GError *error = NULL;
	g_autofree gchar *tid_item1 = NULL;
	g_autofree gchar *tid_item2 = NULL;
	g_autofree gchar *tid_item3 = NULL;
	g_autofree gchar *tid_item4 = NULL;
	g_autofree gchar *tid_item5 = NULL;
	g_autoptr(GKeyFile) conf = NULL;
	g_autoptr(PkBackend) backend = NULL;
	g_autoptr(PkScheduler) tlist = NULL;

	conf = pk_test_conf_new ();
	db = pk_transaction_db_new (conf);
	ret = pk_transaction_db_load (db, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	/* try to load a valid backend */
	g_key_file_set_string (conf, "Daemon", "MaximumPackagesToProcess", "1000");
	g_key_file_set_string (conf, "Daemon", "DefaultBackend", "dummy");
	backend = pk_backend_new (conf);
	ret = pk_backend_load (backend, NULL);
	g_assert_true (ret);

	/* get a transaction list object */
	tlist = pk_scheduler_new (conf);
	g_assert_true (tlist != NULL);

	pk_scheduler_set_backend (tlist, backend);

	/* create three instances in list */
	tid_item1 = pk_test_scheduler_create_transaction (tlist);
	tid_item2 = pk_test_scheduler_create_transaction (tlist);
	tid_item3 = pk_test_scheduler_create_transaction (tlist);
	tid_item4 = pk_test_scheduler_create_transaction (tlist);
	tid_item5 = pk_test_scheduler_create_transaction (tlist);

	/* get all transactions in queue */
	size = pk_scheduler_get_size (tlist);
	g_assert_cmpint (size, ==, 5);

	/* get transactions (committed, not finished) committed */
	array = pk_scheduler_get_array (tlist);
	size = g_strv_length (array);
	g_assert_cmpint (size, ==, 0);
	g_strfreev (array);

	transaction1 = pk_scheduler_get_transaction (tlist, tid_item1);
	g_signal_connect (transaction1,
			  "finished",
			  G_CALLBACK (pk_test_scheduler_finished_cb),
			  NULL);
	transaction1 = pk_scheduler_get_transaction (tlist, tid_item2);
	g_signal_connect (transaction1,
			  "finished",
			  G_CALLBACK (pk_test_scheduler_finished_cb),
			  NULL);
	transaction1 = pk_scheduler_get_transaction (tlist, tid_item3);
	g_signal_connect (transaction1,
			  "finished",
			  G_CALLBACK (pk_test_scheduler_finished_cb),
			  NULL);
	transaction1 = pk_scheduler_get_transaction (tlist, tid_item4);
	g_signal_connect (transaction1,
			  "finished",
			  G_CALLBACK (pk_test_scheduler_finished_cb),
			  NULL);
	transaction1 = pk_scheduler_get_transaction (tlist, tid_item5);
	g_signal_connect (transaction1,
			  "finished",
			  G_CALLBACK (pk_test_scheduler_finished_cb),
			  NULL);

	/* this starts one action */
	array = g_strsplit ("dave", " ", -1);
	transaction1 = pk_scheduler_get_transaction (tlist, tid_item1);
	pk_transaction_search_details (
	    transaction1,
	    g_variant_new ("(t^as)", pk_bitfield_value (PK_FILTER_ENUM_NONE), array),
	    NULL);
	g_strfreev (array);

	/* run a second (and exclusive!) action in parallel. The dummy backend
	 * does not trust this package, and would fail right away otherwise. */
	array = g_strsplit ("libawesome;42;amd64;debian;", " ", -1);
	transaction1 = pk_scheduler_get_transaction (tlist, tid_item2);
	pk_transaction_skip_auth_checks (transaction1, TRUE);
	pk_transaction_install_packages (
	    transaction1,
	    g_variant_new ("(t^as)",
			   pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_ALLOW_UNTRUSTED),
			   array),
	    NULL);
	g_strfreev (array);

	/* run a third action in parallel */
	array = g_strsplit ("power", " ", -1);
	transaction1 = pk_scheduler_get_transaction (tlist, tid_item3);
	pk_transaction_search_names (
	    transaction1,
	    g_variant_new ("(t^as)", pk_bitfield_value (PK_FILTER_ENUM_NONE), array),
	    NULL);
	g_strfreev (array);

	/* run a fourth (and exclusive!) action in parallel */
	array = g_strsplit ("foobar;1.1.0;i386;debian;", " ", -1);
	transaction1 = pk_scheduler_get_transaction (tlist, tid_item4);
	pk_transaction_skip_auth_checks (transaction1, TRUE);
	pk_transaction_install_packages (
	    transaction1,
	    g_variant_new ("(t^as)", pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_NONE), array),
	    NULL);
	g_strfreev (array);

	/* get transactions (committed, not finished) in progress (all should be RUNNING now) */
	array = pk_scheduler_get_array (tlist);
	size = g_strv_length (array);
	g_assert_cmpint (size, ==, 4);
	g_strfreev (array);

	/* wait for one action to complete */
	_g_test_loop_run_with_timeout (10000);

	/* make sure transaction4 (second exclusive) has correct flags (should be waiting for transaction2 to complete) */
	transaction1 = pk_scheduler_get_transaction (tlist, tid_item4);
	g_assert_cmpint (pk_transaction_get_state (transaction1), ==, PK_TRANSACTION_STATE_READY);

	/* make sure transaction3 (non-exlusive) is running (should still be running, because it was run at last) */
	transaction1 = pk_scheduler_get_transaction (tlist, tid_item3);
	g_assert_cmpint (pk_transaction_get_state (transaction1), ==, PK_TRANSACTION_STATE_RUNNING);

	/* make sure transaction2 (exlusive) is running too */
	transaction1 = pk_scheduler_get_transaction (tlist, tid_item2);
	g_assert_cmpint (pk_transaction_get_state (transaction1), ==, PK_TRANSACTION_STATE_RUNNING);

	/* run a fifth (non-exclusive) action in parallel to the running exclusive */
	array = g_strsplit ("paul", " ", -1);
	transaction1 = pk_scheduler_get_transaction (tlist, tid_item5);
	pk_transaction_search_details (
	    transaction1,
	    g_variant_new ("(t^as)", pk_bitfield_value (PK_FILTER_ENUM_NONE), array),
	    NULL);
	g_strfreev (array);

	/* get all transactions in queue */
	size = pk_scheduler_get_size (tlist);
	g_assert_cmpint (size, ==, 5);

	/* wait for all non-exclusive actions to complete */
	i = 0;
	while (TRUE) {
		_g_test_loop_run_with_timeout (10000 - i * 20);
		i++;

		/* ensure transaction objects are up-to-date */
		transaction1 = pk_scheduler_get_transaction (tlist, tid_item1);
		transaction2 = pk_scheduler_get_transaction (tlist, tid_item3);
		transaction3 = pk_scheduler_get_transaction (tlist, tid_item5);

		if (i >= 100 || transaction1 == NULL || transaction2 == NULL ||
		    transaction3 == NULL) {
			g_print ("Dumping scheduler state:\n%s\n", pk_scheduler_get_state (tlist));
			g_warning ("did not reach state where all non-exclusive transactions are "
				   "finished");
			g_assert_not_reached ();
		}

		if (pk_transaction_get_state (transaction1) == PK_TRANSACTION_STATE_FINISHED &&
		    pk_transaction_get_state (transaction2) == PK_TRANSACTION_STATE_FINISHED &&
		    pk_transaction_get_state (transaction3) == PK_TRANSACTION_STATE_FINISHED)
			break;
	}

	/* we should have two exlusive transactions left */
	array = pk_scheduler_get_array (tlist);
	size = g_strv_length (array);
	g_assert_cmpint (size, ==, 2);
	g_strfreev (array);

	/* wait for first exclusive transaction to complete */
	_g_test_loop_run_with_timeout (10000);

	/* make sure transaction2 (first exclusive) is FINISHED */
	transaction1 = pk_scheduler_get_transaction (tlist, tid_item2);
	g_assert_cmpint (pk_transaction_get_state (transaction1),
			 ==,
			 PK_TRANSACTION_STATE_FINISHED);

	/* make sure transaction4 (second exclusive) is RUNNING now */
	transaction1 = pk_scheduler_get_transaction (tlist, tid_item4);
	g_assert_cmpint (pk_transaction_get_state (transaction1), ==, PK_TRANSACTION_STATE_RUNNING);

	/* wait for last exclusive transaction to complete */
	_g_test_loop_run_with_timeout (20000);

	/* make sure transaction4 (second exclusive) is now finished too */
	transaction1 = pk_scheduler_get_transaction (tlist, tid_item4);
	g_assert_cmpint (pk_transaction_get_state (transaction1),
			 ==,
			 PK_TRANSACTION_STATE_FINISHED);

	/* we shouldn't have transactions left */
	array = pk_scheduler_get_array (tlist);
	size = g_strv_length (array);
	g_assert_cmpint (size, ==, 0);
	g_strfreev (array);

	g_object_unref (db);
}

/* what the clients were told, by transaction ID */
static GHashTable *client_errors = NULL;
static GHashTable *client_exits = NULL;
static GHashTable *client_repo_details = NULL;
static GHashTable *client_repo_ids = NULL;

static void
pk_test_scheduler_signal_cb (GDBusConnection *connection,
			     const gchar *sender_name,
			     const gchar *object_path,
			     const gchar *interface_name,
			     const gchar *signal_name,
			     GVariant *parameters,
			     gpointer user_data)
{
	guint code;

	if (g_strcmp0 (signal_name, "ErrorCode") == 0) {
		g_variant_get (parameters, "(u&s)", &code, NULL);
		g_hash_table_insert (client_errors,
				     g_strdup (object_path),
				     GUINT_TO_POINTER (code));
	} else if (g_strcmp0 (signal_name, "Finished") == 0) {
		g_variant_get (parameters, "(uu)", &code, NULL);
		g_hash_table_insert (client_exits, g_strdup (object_path), GUINT_TO_POINTER (code));
	} else if (g_strcmp0 (signal_name, "RepoDetails") == 0 && client_repo_details != NULL) {
		g_autoptr(GVariant) repos = g_variant_get_child_value (parameters, 0);
		g_autoptr(GVariant) repo = NULL;
		GVariant *dict = NULL;
		const gchar *repo_id = NULL;

		/* a RepoInstall transaction reports one repository, once */
		g_assert_cmpuint (g_variant_n_children (repos), ==, 1);
		g_assert_false (g_hash_table_contains (client_repo_details, object_path));
		repo = g_variant_get_child_value (repos, 0);
		g_variant_get (repo, "(&s@a{sv})", &repo_id, &dict);
		g_hash_table_insert (client_repo_details, g_strdup (object_path), dict);
		g_hash_table_insert (client_repo_ids, g_strdup (object_path), g_strdup (repo_id));
	}
}

static gboolean
pk_test_scheduler_tick_cb (gpointer user_data)
{
	return G_SOURCE_CONTINUE;
}

static void
pk_test_scheduler_wait_finished (const gchar *tid)
{
	gint64 deadline = g_get_monotonic_time () + 20 * G_USEC_PER_SEC;
	guint tick_id = g_timeout_add (50, pk_test_scheduler_tick_cb, NULL);

	while (!g_hash_table_contains (client_exits, tid)) {
		g_assert_cmpint (g_get_monotonic_time (), <, deadline);
		g_main_context_iteration (NULL, TRUE);
	}
	g_source_remove (tick_id);
}

static void
pk_test_scheduler_wait_started (PkTransaction *transaction)
{
	PkBackendJob *job = pk_transaction_get_backend_job (transaction);
	gint64 deadline = g_get_monotonic_time () + 20 * G_USEC_PER_SEC;
	guint tick_id = g_timeout_add (50, pk_test_scheduler_tick_cb, NULL);

	while (!pk_backend_job_get_started (job)) {
		g_assert_cmpint (g_get_monotonic_time (), <, deadline);
		g_main_context_iteration (NULL, TRUE);
	}
	g_source_remove (tick_id);
}

static void
pk_test_scheduler_yield_func (void)
{
	gboolean ret;
	guint subscription_id;
	const gchar *search[] = { "power", NULL };
	PkTransaction *transaction;
	GError *error = NULL;
	g_autofree gchar *tid_fg = NULL;
	g_autofree gchar *tid_bg = NULL;
	g_autofree gchar *tid_queued = NULL;
	g_autofree gchar *tid_new = NULL;
	g_autofree gchar *tid_auth = NULL;
	const gchar *package_ids[] = { "libawesome;42;amd64;debian;", NULL };
	g_autoptr(GDBusConnection) connection = NULL;
	g_autoptr(GKeyFile) conf = NULL;
	g_autoptr(PkBackend) backend = NULL;
	g_autoptr(PkScheduler) tlist = NULL;

	conf = pk_test_conf_new ();
	db = pk_transaction_db_new (conf);
	ret = pk_transaction_db_load (db, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	g_key_file_set_string (conf, "Daemon", "MaximumPackagesToProcess", "1000");
	g_key_file_set_string (conf, "Daemon", "DefaultBackend", "dummy");
	backend = pk_backend_new (conf);
	ret = pk_backend_load (backend, NULL);
	g_assert_true (ret);

	tlist = pk_scheduler_new (conf);
	pk_scheduler_set_backend (tlist, backend);

	/* listen to what the clients get to see */
	client_errors = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
	client_exits = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
	connection = g_bus_get_sync (G_BUS_TYPE_SYSTEM, NULL, &error);
	g_assert_no_error (error);
	subscription_id = g_dbus_connection_signal_subscribe (connection,
							      NULL,
							      PK_DBUS_INTERFACE_TRANSACTION,
							      NULL,
							      NULL,
							      NULL,
							      G_DBUS_SIGNAL_FLAGS_NONE,
							      pk_test_scheduler_signal_cb,
							      NULL,
							      NULL);

	tid_fg = pk_test_scheduler_create_transaction (tlist);
	tid_bg = pk_test_scheduler_create_transaction (tlist);
	tid_queued = pk_test_scheduler_create_transaction (tlist);
	tid_new = pk_test_scheduler_create_transaction (tlist);
	tid_auth = pk_test_scheduler_create_transaction (tlist);

	/* an exclusive foreground search runs, and a second one has to wait */
	transaction = pk_scheduler_get_transaction (tlist, tid_fg);
	pk_transaction_make_exclusive (transaction);
	pk_transaction_search_names (
	    transaction,
	    g_variant_new ("(t^as)", pk_bitfield_value (PK_FILTER_ENUM_NONE), search),
	    NULL);
	transaction = pk_scheduler_get_transaction (tlist, tid_queued);
	pk_transaction_make_exclusive (transaction);
	pk_transaction_search_names (
	    transaction,
	    g_variant_new ("(t^as)", pk_bitfield_value (PK_FILTER_ENUM_NONE), search),
	    NULL);
	g_assert_cmpint (pk_transaction_get_state (transaction), ==, PK_TRANSACTION_STATE_READY);

	/* while a background search runs next to the first one; started
	 * last, so the foreground ones do not cancel it */
	transaction = pk_scheduler_get_transaction (tlist, tid_bg);
	pk_backend_job_set_background (pk_transaction_get_backend_job (transaction), TRUE);
	pk_transaction_search_names (
	    transaction,
	    g_variant_new ("(t^as)", pk_bitfield_value (PK_FILTER_ENUM_NONE), search),
	    NULL);

	pk_test_scheduler_wait_started (pk_scheduler_get_transaction (tlist, tid_fg));
	pk_test_scheduler_wait_started (pk_scheduler_get_transaction (tlist, tid_bg));
	g_assert_true (pk_scheduler_is_busy (tlist));

	pk_scheduler_yield (tlist);

	/* the queued transaction never gets to run */
	pk_test_scheduler_wait_finished (tid_queued);
	g_assert_cmpuint (GPOINTER_TO_UINT (g_hash_table_lookup (client_errors, tid_queued)),
			  ==,
			  PK_ERROR_ENUM_DAEMON_YIELDED);
	g_assert_cmpuint (GPOINTER_TO_UINT (g_hash_table_lookup (client_exits, tid_queued)),
			  ==,
			  PK_EXIT_ENUM_CANCELLED);

	/* and neither does anything that asks to run from now on */
	transaction = pk_scheduler_get_transaction (tlist, tid_new);
	pk_transaction_get_updates (transaction,
				    g_variant_new ("(t)", pk_bitfield_value (PK_FILTER_ENUM_NONE)),
				    NULL);
	pk_test_scheduler_wait_finished (tid_new);
	g_assert_cmpuint (GPOINTER_TO_UINT (g_hash_table_lookup (client_errors, tid_new)),
			  ==,
			  PK_ERROR_ENUM_DAEMON_YIELDED);
	g_assert_cmpuint (GPOINTER_TO_UINT (g_hash_table_lookup (client_exits, tid_new)),
			  ==,
			  PK_EXIT_ENUM_CANCELLED);

	/* including what needs authorization, without asking the user first */
	transaction = pk_scheduler_get_transaction (tlist, tid_auth);
	pk_transaction_install_packages (
	    transaction,
	    g_variant_new ("(t^as)",
			   pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_NONE),
			   package_ids),
	    NULL);
	pk_test_scheduler_wait_finished (tid_auth);
	g_assert_cmpuint (GPOINTER_TO_UINT (g_hash_table_lookup (client_errors, tid_auth)),
			  ==,
			  PK_ERROR_ENUM_DAEMON_YIELDED);
	g_assert_cmpuint (GPOINTER_TO_UINT (g_hash_table_lookup (client_exits, tid_auth)),
			  ==,
			  PK_EXIT_ENUM_CANCELLED);

	/* the background search is cancelled, and the client is told why
	 * rather than what the backend reported */
	pk_test_scheduler_wait_finished (tid_bg);
	g_assert_cmpuint (GPOINTER_TO_UINT (g_hash_table_lookup (client_errors, tid_bg)),
			  ==,
			  PK_ERROR_ENUM_DAEMON_YIELDED);
	g_assert_cmpuint (GPOINTER_TO_UINT (g_hash_table_lookup (client_exits, tid_bg)),
			  ==,
			  PK_EXIT_ENUM_CANCELLED);

	/* while the foreground one completes */
	pk_test_scheduler_wait_finished (tid_fg);
	g_assert_false (g_hash_table_contains (client_errors, tid_fg));
	g_assert_cmpuint (GPOINTER_TO_UINT (g_hash_table_lookup (client_exits, tid_fg)),
			  ==,
			  PK_EXIT_ENUM_SUCCESS);
	g_assert_false (pk_scheduler_is_busy (tlist));

	g_dbus_connection_signal_unsubscribe (connection, subscription_id);
	g_clear_pointer (&client_errors, g_hash_table_unref);
	g_clear_pointer (&client_exits, g_hash_table_unref);
	g_object_unref (db);
}

/**
 * pk_test_scheduler_caller_vanished_func:
 *
 * Test that any non-started transaction disappears when the client diconnects.
 */
static void
pk_test_scheduler_caller_vanished_func (void)
{
	gboolean ret;
	guint subscription_id;
	const gchar *search[] = { "power", NULL };
	PkTransaction *transaction;
	GError *error = NULL;
	g_autofree gchar *tid_running = NULL;
	g_autofree gchar *tid_queued = NULL;
	g_autofree gchar *tid_new = NULL;
	g_autofree gchar *tid_history = NULL;
	const gchar *no_names[] = { NULL };
	g_autoptr(GDBusConnection) connection = NULL;
	g_autoptr(GKeyFile) conf = NULL;
	g_autoptr(PkBackend) backend = NULL;
	g_autoptr(PkScheduler) tlist = NULL;

	conf = pk_test_conf_new ();
	db = pk_transaction_db_new (conf);
	ret = pk_transaction_db_load (db, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	g_key_file_set_string (conf, "Daemon", "MaximumPackagesToProcess", "1000");
	g_key_file_set_string (conf, "Daemon", "DefaultBackend", "dummy");
	backend = pk_backend_new (conf);
	ret = pk_backend_load (backend, NULL);
	g_assert_true (ret);

	tlist = pk_scheduler_new (conf);
	pk_scheduler_set_backend (tlist, backend);

	/* listen to what the clients get to see */
	client_errors = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
	client_exits = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
	connection = g_bus_get_sync (G_BUS_TYPE_SYSTEM, NULL, &error);
	g_assert_no_error (error);
	subscription_id = g_dbus_connection_signal_subscribe (connection,
							      NULL,
							      PK_DBUS_INTERFACE_TRANSACTION,
							      NULL,
							      NULL,
							      NULL,
							      G_DBUS_SIGNAL_FLAGS_NONE,
							      pk_test_scheduler_signal_cb,
							      NULL,
							      NULL);

	tid_running = pk_test_scheduler_create_transaction (tlist);
	tid_queued = pk_test_scheduler_create_transaction (tlist);
	tid_new = pk_test_scheduler_create_transaction (tlist);

	/* an exclusive search runs, and a second one has to wait for it */
	transaction = pk_scheduler_get_transaction (tlist, tid_running);
	pk_transaction_make_exclusive (transaction);
	pk_transaction_search_names (
	    transaction,
	    g_variant_new ("(t^as)", pk_bitfield_value (PK_FILTER_ENUM_NONE), search),
	    NULL);
	transaction = pk_scheduler_get_transaction (tlist, tid_queued);
	pk_transaction_make_exclusive (transaction);
	pk_transaction_search_names (
	    transaction,
	    g_variant_new ("(t^as)", pk_bitfield_value (PK_FILTER_ENUM_NONE), search),
	    NULL);
	g_assert_cmpint (pk_transaction_get_state (transaction), ==, PK_TRANSACTION_STATE_READY);
	pk_test_scheduler_wait_started (pk_scheduler_get_transaction (tlist, tid_running));

	/* the clients of all three go away */
	pk_transaction_caller_vanished (pk_scheduler_get_transaction (tlist, tid_running));
	pk_transaction_caller_vanished (pk_scheduler_get_transaction (tlist, tid_queued));
	pk_transaction_caller_vanished (pk_scheduler_get_transaction (tlist, tid_new));

	/* the queued transaction never gets to run */
	pk_test_scheduler_wait_finished (tid_queued);
	g_assert_cmpuint (GPOINTER_TO_UINT (g_hash_table_lookup (client_errors, tid_queued)),
			  ==,
			  PK_ERROR_ENUM_TRANSACTION_CANCELLED);
	g_assert_cmpuint (GPOINTER_TO_UINT (g_hash_table_lookup (client_exits, tid_queued)),
			  ==,
			  PK_EXIT_ENUM_CANCELLED);

	/* and neither does the one that was never asked to do anything */
	pk_test_scheduler_wait_finished (tid_new);
	g_assert_cmpuint (GPOINTER_TO_UINT (g_hash_table_lookup (client_exits, tid_new)),
			  ==,
			  PK_EXIT_ENUM_CANCELLED);

	/* a history request answers at once and only has its Finished signal
	 * pending when the client goes away, which must not finish it twice */
	tid_history = pk_test_scheduler_create_transaction (tlist);
	transaction = pk_scheduler_get_transaction (tlist, tid_history);
	pk_transaction_get_history (transaction,
				    g_variant_new ("(tu^as)", (guint64) 0, 1, no_names),
				    NULL);
	pk_transaction_caller_vanished (transaction);
	pk_test_scheduler_wait_finished (tid_history);
	g_assert_true (g_hash_table_contains (client_exits, tid_history));

	/* while the one the backend is working on completes */
	pk_test_scheduler_wait_finished (tid_running);
	g_assert_false (g_hash_table_contains (client_errors, tid_running));
	g_assert_cmpuint (GPOINTER_TO_UINT (g_hash_table_lookup (client_exits, tid_running)),
			  ==,
			  PK_EXIT_ENUM_SUCCESS);
	g_assert_false (pk_scheduler_is_busy (tlist));

	g_dbus_connection_signal_unsubscribe (connection, subscription_id);
	g_clear_pointer (&client_errors, g_hash_table_unref);
	g_clear_pointer (&client_exits, g_hash_table_unref);
	g_object_unref (db);
}

static void
pk_test_scheduler_lock_required_func (void)
{
	gboolean ret;
	guint subscription_id;
	PkTransaction *transaction;
	GError *error = NULL;
	g_autofree gchar *tid_first = NULL;
	g_autofree gchar *tid_second = NULL;
	g_autoptr(GDBusConnection) connection = NULL;
	g_autoptr(GKeyFile) conf = NULL;
	g_autoptr(PkBackend) backend = NULL;
	g_autoptr(PkScheduler) tlist = NULL;

	conf = pk_test_conf_new ();
	db = pk_transaction_db_new (conf);
	ret = pk_transaction_db_load (db, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	g_key_file_set_string (conf, "Daemon", "DefaultBackend", "dummy");
	backend = pk_backend_new (conf);
	ret = pk_backend_load (backend, NULL);
	g_assert_true (ret);

	tlist = pk_scheduler_new (conf);
	pk_scheduler_set_backend (tlist, backend);

	client_errors = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
	client_exits = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
	connection = g_bus_get_sync (G_BUS_TYPE_SYSTEM, NULL, &error);
	g_assert_no_error (error);
	subscription_id = g_dbus_connection_signal_subscribe (connection,
							      NULL,
							      PK_DBUS_INTERFACE_TRANSACTION,
							      NULL,
							      NULL,
							      NULL,
							      G_DBUS_SIGNAL_FLAGS_NONE,
							      pk_test_scheduler_signal_cb,
							      NULL,
							      NULL);

	tid_first = pk_test_scheduler_create_transaction (tlist);
	tid_second = pk_test_scheduler_create_transaction (tlist);

	/* a refresh takes the lock of the dummy backend */
	transaction = pk_scheduler_get_transaction (tlist, tid_first);
	pk_transaction_skip_auth_checks (transaction, TRUE);
	pk_transaction_refresh_cache (transaction, g_variant_new ("(b)", FALSE), NULL);
	pk_test_scheduler_wait_started (transaction);

	/* so a second one fails with LOCK_REQUIRED, and runs again once
	 * the first one is done */
	transaction = pk_scheduler_get_transaction (tlist, tid_second);
	pk_transaction_skip_auth_checks (transaction, TRUE);
	pk_transaction_refresh_cache (transaction, g_variant_new ("(b)", FALSE), NULL);

	pk_test_scheduler_wait_finished (tid_first);
	g_assert_cmpuint (GPOINTER_TO_UINT (g_hash_table_lookup (client_exits, tid_first)),
			  ==,
			  PK_EXIT_ENUM_SUCCESS);
	pk_test_scheduler_wait_finished (tid_second);
	g_assert_false (g_hash_table_contains (client_errors, tid_second));
	g_assert_cmpuint (GPOINTER_TO_UINT (g_hash_table_lookup (client_exits, tid_second)),
			  ==,
			  PK_EXIT_ENUM_SUCCESS);

	g_dbus_connection_signal_unsubscribe (connection, subscription_id);
	g_clear_pointer (&client_errors, g_hash_table_unref);
	g_clear_pointer (&client_exits, g_hash_table_unref);
	g_object_unref (db);
}

/*
 * pk_test_repo_install_file_new:
 * @id: the ID of the repository
 * @sections: the repository sections of the file
 *
 * Builds a repository file from the head of a file of the test corpus,
 * which has the description and a signing key called "main".
 *
 * Returns: (transfer full): the text of the repository file
 */
static gchar *
pk_test_repo_install_file_new (const gchar *id, const gchar *sections)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *filename = NULL;
	g_autofree gchar *data = NULL;
	g_autofree gchar *with_id = NULL;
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

/*
 * pk_test_repo_install_run:
 * @tlist: the scheduler
 * @flags: the transaction flags
 * @content: the text of a repository file
 *
 * Runs a RepoInstall transaction to its end.
 *
 * Returns: (transfer full): the ID of the transaction
 */
static gchar *
pk_test_repo_install_run (PkScheduler *tlist, PkBitfield flags, const gchar *content)
{
	gchar *tid = pk_test_scheduler_create_transaction (tlist);
	PkTransaction *transaction = pk_scheduler_get_transaction (tlist, tid);

	pk_transaction_skip_auth_checks (transaction, TRUE);
	pk_transaction_repo_install (transaction,
				     g_variant_new ("(tsa{sv})", flags, content, NULL),
				     NULL);
	pk_test_scheduler_wait_finished (tid);
	return tid;
}

static void
pk_test_transaction_repo_install_func (void)
{
	gboolean ret;
	guint subscription_id;
	GVariant *details;
	GError *error = NULL;
	const gchar *str = NULL;
	g_autofree gchar *file = NULL;
	g_autofree gchar *file_other_os = NULL;
	g_autofree gchar *file_network = NULL;
	g_autofree gchar *file_signature = NULL;
	g_autofree gchar *file_fixed = NULL;
	g_autofree gchar *tid_simulate = NULL;
	g_autofree gchar *tid_install = NULL;
	g_autofree gchar *tid_again = NULL;
	g_autofree gchar *tid_invalid = NULL;
	g_autofree gchar *tid_other_os = NULL;
	g_autofree gchar *tid_network = NULL;
	g_autofree gchar *tid_network_again = NULL;
	g_autofree gchar *tid_signature = NULL;
	g_autofree gchar *tid_fixed = NULL;
	g_autofree const gchar **strv = NULL;
	g_autoptr(GDBusConnection) connection = NULL;
	g_autoptr(GKeyFile) conf = NULL;
	g_autoptr(PkBackend) backend = NULL;
	g_autoptr(PkScheduler) tlist = NULL;

	conf = pk_test_conf_new ();
	db = pk_transaction_db_new (conf);
	ret = pk_transaction_db_load (db, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	g_key_file_set_string (conf, "Daemon", "DefaultBackend", "dummy");
	backend = pk_backend_new (conf);
	ret = pk_backend_load (backend, NULL);
	g_assert_true (ret);

	tlist = pk_scheduler_new (conf);
	pk_scheduler_set_backend (tlist, backend);

	client_errors = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
	client_exits = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
	client_repo_ids = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
	client_repo_details = g_hash_table_new_full (g_str_hash,
						     g_str_equal,
						     g_free,
						     (GDestroyNotify) g_variant_unref);
	connection = g_bus_get_sync (G_BUS_TYPE_SYSTEM, NULL, &error);
	g_assert_no_error (error);
	subscription_id = g_dbus_connection_signal_subscribe (connection,
							      NULL,
							      PK_DBUS_INTERFACE_TRANSACTION,
							      NULL,
							      NULL,
							      NULL,
							      G_DBUS_SIGNAL_FLAGS_NONE,
							      pk_test_scheduler_signal_cb,
							      NULL,
							      NULL);

	/* the test root has an os-release with ID=pktest, VERSION_ID=1.2 and ID_LIKE=pkparent */
	file = pk_test_repo_install_file_new (
	    "org.example.one",
	    "[repo.\"dummy.pktest.1\"]\n"
	    "keys = [\"main\"]\n"
	    "url = \"https://packages.example.org/one/${VERSION_CODENAME}\"\n"
	    "channel = \"stable\"\n"
	    "\n"
	    "[repo.\"dummy.*\"]\n"
	    "keys = [\"main\"]\n"
	    "url = \"https://packages.example.org/any\"\n");

	/* a simulation reports the repository of the file and changes nothing */
	tid_simulate = pk_test_repo_install_run (
	    tlist,
	    pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_SIMULATE),
	    file);
	g_assert_false (g_hash_table_contains (client_errors, tid_simulate));
	g_assert_cmpuint (GPOINTER_TO_UINT (g_hash_table_lookup (client_exits, tid_simulate)),
			  ==,
			  PK_EXIT_ENUM_SUCCESS);
	details = g_hash_table_lookup (client_repo_details, tid_simulate);
	g_assert_nonnull (details);
	g_assert_cmpstr (g_hash_table_lookup (client_repo_ids, tid_simulate),
			 ==,
			 "org.example.one");
	g_assert_true (g_variant_lookup (details, "name", "&s", &str));
	g_assert_cmpstr (str, ==, "Example Product");
	g_assert_false (g_variant_lookup (details, "enabled", "b", &ret));
	g_assert_true (g_variant_lookup (details, "vendor", "&s", &str));
	g_assert_cmpstr (str, ==, "Example Corp");
	g_assert_true (g_variant_lookup (details, "help-url", "&s", &str));
	g_assert_true (g_str_has_prefix (str, "https://www.example.org/help/"));
	g_assert_true (g_variant_lookup (details, "url", "&s", &str));
	g_assert_cmpstr (str, ==, "https://packages.example.org/one/testing");
	g_assert_true (g_variant_lookup (details, "url-host", "&s", &str));
	g_assert_cmpstr (str, ==, "packages.example.org");

	/* of the keys, the client gets the fingerprint and nothing else */
	g_assert_true (g_variant_lookup (details, "key-fingerprints", "^a&s", &strv));
	g_assert_cmpuint (g_strv_length ((gchar **) strv), ==, 1);
	g_assert_cmpstr (strv[0], ==, "51DC83D15C073ECF39148D0286EF591BC949F3D7");
	g_assert_false (g_variant_lookup (details, "key-checksums", "^a&s", NULL));
	g_assert_false (g_variant_lookup (details, "keys", "@aa{sv}", NULL));
	g_assert_false (g_variant_lookup (details, "options", "@a{sv}", NULL));
	g_assert_false (g_variant_lookup (details, "selector", "&s", &str));

	/* the simulation did not add anything, so the repository can be added now */
	tid_install = pk_test_repo_install_run (tlist, 0, file);
	g_assert_false (g_hash_table_contains (client_errors, tid_install));
	g_assert_cmpuint (GPOINTER_TO_UINT (g_hash_table_lookup (client_exits, tid_install)),
			  ==,
			  PK_EXIT_ENUM_SUCCESS);
	g_assert_true (g_hash_table_contains (client_repo_details, tid_install));

	/* but only once */
	tid_again = pk_test_repo_install_run (tlist, 0, file);
	g_assert_cmpuint (GPOINTER_TO_UINT (g_hash_table_lookup (client_errors, tid_again)),
			  ==,
			  PK_ERROR_ENUM_REPO_ALREADY_EXISTS);
	g_assert_cmpuint (GPOINTER_TO_UINT (g_hash_table_lookup (client_exits, tid_again)),
			  ==,
			  PK_EXIT_ENUM_FAILED);

	/* data that is no repository file has no description either */
	tid_invalid = pk_test_repo_install_run (tlist, 0, "[Flatpak Repo]\nTitle=Something else\n");
	g_assert_cmpuint (GPOINTER_TO_UINT (g_hash_table_lookup (client_errors, tid_invalid)),
			  ==,
			  PK_ERROR_ENUM_REPO_FILE_INVALID);
	g_assert_cmpuint (GPOINTER_TO_UINT (g_hash_table_lookup (client_exits, tid_invalid)),
			  ==,
			  PK_EXIT_ENUM_FAILED);
	g_assert_false (g_hash_table_contains (client_repo_details, tid_invalid));

	/* a file for other systems still tells where to find help, also for a simulation */
	file_other_os = pk_test_repo_install_file_new (
	    "org.example.other",
	    "[repo.\"dummy.otheros.*\"]\n"
	    "keys = [\"main\"]\n"
	    "url = \"https://packages.example.org/other\"\n"
	    "\n"
	    "[repo.\"apt.*\"]\n"
	    "keys = [\"main\"]\n"
	    "url = \"https://packages.example.org/apt\"\n"
	    "suites = [\"stable\"]\n"
	    "components = [\"main\"]\n");
	tid_other_os = pk_test_repo_install_run (
	    tlist,
	    pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_SIMULATE),
	    file_other_os);
	g_assert_cmpuint (GPOINTER_TO_UINT (g_hash_table_lookup (client_errors, tid_other_os)),
			  ==,
			  PK_ERROR_ENUM_REPO_NOT_SUPPORTED_ON_OS);
	g_assert_cmpuint (GPOINTER_TO_UINT (g_hash_table_lookup (client_exits, tid_other_os)),
			  ==,
			  PK_EXIT_ENUM_FAILED);
	details = g_hash_table_lookup (client_repo_details, tid_other_os);
	g_assert_nonnull (details);
	g_assert_true (g_variant_lookup (details, "help-url", "&s", &str));
	g_assert_true (g_str_has_prefix (str, "https://www.example.org/help/"));
	g_assert_false (g_variant_lookup (details, "url", "&s", &str));
	g_assert_false (g_variant_lookup (details, "key-fingerprints", "^a&s", NULL));

	/* a section for the parent distribution applies, and its options reach the backend:
	 * the dummy backend keeps a repository of which the first refresh fails
	 * for a reason that may go away */
	file_network = pk_test_repo_install_file_new (
	    "org.example.network",
	    "[repo.\"dummy.pkparent.*\"]\n"
	    "derivatives = true\n"
	    "keys = [\"main\"]\n"
	    "url = \"https://packages.example.org/network\"\n"
	    "test-refresh = \"network\"\n");
	tid_network = pk_test_repo_install_run (tlist, 0, file_network);
	g_assert_cmpuint (GPOINTER_TO_UINT (g_hash_table_lookup (client_errors, tid_network)),
			  ==,
			  PK_ERROR_ENUM_REPO_INSTALL_REFRESH_FAILED);
	g_assert_cmpuint (GPOINTER_TO_UINT (g_hash_table_lookup (client_exits, tid_network)),
			  ==,
			  PK_EXIT_ENUM_FAILED);
	details = g_hash_table_lookup (client_repo_details, tid_network);
	g_assert_nonnull (details);
	g_assert_true (g_variant_lookup (details, "url", "&s", &str));
	g_assert_cmpstr (str, ==, "https://packages.example.org/network");
	tid_network_again = pk_test_repo_install_run (tlist, 0, file_network);
	g_assert_cmpuint (GPOINTER_TO_UINT (g_hash_table_lookup (client_errors, tid_network_again)),
			  ==,
			  PK_ERROR_ENUM_REPO_ALREADY_EXISTS);

	/* while one of which the metadata does not match the keys is not kept */
	file_signature = pk_test_repo_install_file_new (
	    "org.example.signature",
	    "[repo.\"dummy.*\"]\n"
	    "keys = [\"main\"]\n"
	    "url = \"https://packages.example.org/signature\"\n"
	    "test-refresh = \"signature\"\n");
	tid_signature = pk_test_repo_install_run (tlist, 0, file_signature);
	g_assert_cmpuint (GPOINTER_TO_UINT (g_hash_table_lookup (client_errors, tid_signature)),
			  ==,
			  PK_ERROR_ENUM_BAD_GPG_SIGNATURE);

	/* which is a plain failure: unlike a package, a repository can not be
	 * taken untrusted, so there is nothing for the client to retry */
	g_assert_cmpuint (GPOINTER_TO_UINT (g_hash_table_lookup (client_exits, tid_signature)),
			  ==,
			  PK_EXIT_ENUM_FAILED);
	file_fixed = pk_test_repo_install_file_new (
	    "org.example.signature",
	    "[repo.\"dummy.*\"]\n"
	    "keys = [\"main\"]\n"
	    "url = \"https://packages.example.org/signature\"\n");
	tid_fixed = pk_test_repo_install_run (tlist, 0, file_fixed);
	g_assert_false (g_hash_table_contains (client_errors, tid_fixed));
	g_assert_cmpuint (GPOINTER_TO_UINT (g_hash_table_lookup (client_exits, tid_fixed)),
			  ==,
			  PK_EXIT_ENUM_SUCCESS);

	g_dbus_connection_signal_unsubscribe (connection, subscription_id);
	g_clear_pointer (&client_errors, g_hash_table_unref);
	g_clear_pointer (&client_exits, g_hash_table_unref);
	g_clear_pointer (&client_repo_details, g_hash_table_unref);
	g_clear_pointer (&client_repo_ids, g_hash_table_unref);
	g_object_unref (db);
}

static void
pk_test_scheduler_wait_not_cancellable (PkTransaction *transaction)
{
	PkBackendJob *job = pk_transaction_get_backend_job (transaction);
	gint64 deadline = g_get_monotonic_time () + 20 * G_USEC_PER_SEC;
	guint tick_id = g_timeout_add (50, pk_test_scheduler_tick_cb, NULL);

	while (pk_backend_job_get_allow_cancel (job)) {
		g_assert_cmpint (g_get_monotonic_time (), <, deadline);
		g_main_context_iteration (NULL, TRUE);
	}
	g_source_remove (tick_id);
}

static void
pk_test_scheduler_yield_not_cancellable_func (void)
{
	gboolean ret;
	guint subscription_id;
	PkTransaction *transaction;
	GError *error = NULL;
	g_autofree gchar *tid = NULL;
	g_autoptr(GDBusConnection) connection = NULL;
	g_autoptr(GKeyFile) conf = NULL;
	g_autoptr(PkBackend) backend = NULL;
	g_autoptr(PkScheduler) tlist = NULL;

	conf = pk_test_conf_new ();
	db = pk_transaction_db_new (conf);
	ret = pk_transaction_db_load (db, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	g_key_file_set_string (conf, "Daemon", "DefaultBackend", "dummy");
	backend = pk_backend_new (conf);
	ret = pk_backend_load (backend, NULL);
	g_assert_true (ret);

	tlist = pk_scheduler_new (conf);
	pk_scheduler_set_backend (tlist, backend);

	client_errors = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
	client_exits = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
	connection = g_bus_get_sync (G_BUS_TYPE_SYSTEM, NULL, &error);
	g_assert_no_error (error);
	subscription_id = g_dbus_connection_signal_subscribe (connection,
							      NULL,
							      PK_DBUS_INTERFACE_TRANSACTION,
							      NULL,
							      NULL,
							      NULL,
							      G_DBUS_SIGNAL_FLAGS_NONE,
							      pk_test_scheduler_signal_cb,
							      NULL,
							      NULL);

	/* the dummy backend does not allow cancelling the end of a refresh */
	tid = pk_test_scheduler_create_transaction (tlist);
	transaction = pk_scheduler_get_transaction (tlist, tid);
	pk_transaction_skip_auth_checks (transaction, TRUE);
	pk_backend_job_set_background (pk_transaction_get_backend_job (transaction), TRUE);
	pk_transaction_refresh_cache (transaction, g_variant_new ("(b)", FALSE), NULL);
	pk_test_scheduler_wait_started (transaction);
	pk_test_scheduler_wait_not_cancellable (transaction);

	pk_scheduler_yield (tlist);

	/* so the background refresh is left to finish, like a foreground one */
	pk_test_scheduler_wait_finished (tid);
	g_assert_false (g_hash_table_contains (client_errors, tid));
	g_assert_cmpuint (GPOINTER_TO_UINT (g_hash_table_lookup (client_exits, tid)),
			  ==,
			  PK_EXIT_ENUM_SUCCESS);
	g_assert_false (pk_scheduler_is_busy (tlist));

	g_dbus_connection_signal_unsubscribe (connection, subscription_id);
	g_clear_pointer (&client_errors, g_hash_table_unref);
	g_clear_pointer (&client_exits, g_hash_table_unref);
	g_object_unref (db);
}

static void
pk_test_scheduler_background_not_cancellable_func (void)
{
	gboolean ret;
	guint subscription_id;
	const gchar *search[] = { "power", NULL };
	PkTransaction *transaction;
	GError *error = NULL;
	g_autofree gchar *tid_bg = NULL;
	g_autofree gchar *tid_fg = NULL;
	g_autoptr(GDBusConnection) connection = NULL;
	g_autoptr(GKeyFile) conf = NULL;
	g_autoptr(PkBackend) backend = NULL;
	g_autoptr(PkScheduler) tlist = NULL;

	conf = pk_test_conf_new ();
	db = pk_transaction_db_new (conf);
	ret = pk_transaction_db_load (db, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	g_key_file_set_string (conf, "Daemon", "DefaultBackend", "dummy");
	backend = pk_backend_new (conf);
	ret = pk_backend_load (backend, NULL);
	g_assert_true (ret);

	tlist = pk_scheduler_new (conf);
	pk_scheduler_set_backend (tlist, backend);

	client_errors = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
	client_exits = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
	connection = g_bus_get_sync (G_BUS_TYPE_SYSTEM, NULL, &error);
	g_assert_no_error (error);
	subscription_id = g_dbus_connection_signal_subscribe (connection,
							      NULL,
							      PK_DBUS_INTERFACE_TRANSACTION,
							      NULL,
							      NULL,
							      NULL,
							      G_DBUS_SIGNAL_FLAGS_NONE,
							      pk_test_scheduler_signal_cb,
							      NULL,
							      NULL);

	/* the dummy backend does not allow cancelling the end of a refresh */
	tid_bg = pk_test_scheduler_create_transaction (tlist);
	transaction = pk_scheduler_get_transaction (tlist, tid_bg);
	pk_transaction_skip_auth_checks (transaction, TRUE);
	pk_backend_job_set_background (pk_transaction_get_backend_job (transaction), TRUE);
	pk_transaction_refresh_cache (transaction, g_variant_new ("(b)", FALSE), NULL);
	pk_test_scheduler_wait_started (transaction);
	pk_test_scheduler_wait_not_cancellable (transaction);

	/* a foreground transaction cancels background ones... */
	tid_fg = pk_test_scheduler_create_transaction (tlist);
	transaction = pk_scheduler_get_transaction (tlist, tid_fg);
	pk_transaction_search_names (
	    transaction,
	    g_variant_new ("(t^as)", pk_bitfield_value (PK_FILTER_ENUM_NONE), search),
	    NULL);

	/* ...but this one is left to finish */
	pk_test_scheduler_wait_finished (tid_bg);
	g_assert_false (g_hash_table_contains (client_errors, tid_bg));
	g_assert_cmpuint (GPOINTER_TO_UINT (g_hash_table_lookup (client_exits, tid_bg)),
			  ==,
			  PK_EXIT_ENUM_SUCCESS);
	pk_test_scheduler_wait_finished (tid_fg);
	g_assert_cmpuint (GPOINTER_TO_UINT (g_hash_table_lookup (client_exits, tid_fg)),
			  ==,
			  PK_EXIT_ENUM_SUCCESS);

	g_dbus_connection_signal_unsubscribe (connection, subscription_id);
	g_clear_pointer (&client_errors, g_hash_table_unref);
	g_clear_pointer (&client_exits, g_hash_table_unref);
	g_object_unref (db);
}

static void
pk_test_scheduler_lock_holder_finished_cb (PkBackendJob *job, gpointer object, gpointer user_data)
{
	gboolean *finished = (gboolean *) user_data;
	*finished = TRUE;
}

/* anything may stop a transaction that waits to run, e.g. a Cancel() or a
 * DaemonYield call that arrives right after the scheduler gave up on it */
static void
pk_test_scheduler_lock_give_up_finished_cb (PkTransaction *transaction, PkScheduler *tlist)
{
	if (pk_transaction_get_state (transaction) == PK_TRANSACTION_STATE_READY)
		pk_scheduler_yield (tlist);
}

static void
pk_test_scheduler_lock_give_up_func (void)
{
	gboolean ret;
	gboolean holder_finished = FALSE;
	gint64 deadline;
	guint subscription_id;
	guint tick_id;
	PkTransaction *transaction;
	GError *error = NULL;
	g_autofree gchar *tid = NULL;
	g_autoptr(GDBusConnection) connection = NULL;
	g_autoptr(GKeyFile) conf = NULL;
	g_autoptr(PkBackend) backend = NULL;
	g_autoptr(PkBackendJob) holder = NULL;
	g_autoptr(PkScheduler) tlist = NULL;

	conf = pk_test_conf_new ();
	db = pk_transaction_db_new (conf);
	ret = pk_transaction_db_load (db, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	g_key_file_set_string (conf, "Daemon", "DefaultBackend", "dummy");
	backend = pk_backend_new (conf);
	ret = pk_backend_load (backend, NULL);
	g_assert_true (ret);

	tlist = pk_scheduler_new (conf);
	pk_scheduler_set_backend (tlist, backend);

	client_errors = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
	client_exits = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
	connection = g_bus_get_sync (G_BUS_TYPE_SYSTEM, NULL, &error);
	g_assert_no_error (error);
	subscription_id = g_dbus_connection_signal_subscribe (connection,
							      NULL,
							      PK_DBUS_INTERFACE_TRANSACTION,
							      NULL,
							      NULL,
							      NULL,
							      G_DBUS_SIGNAL_FLAGS_NONE,
							      pk_test_scheduler_signal_cb,
							      NULL,
							      NULL);

	/* something the scheduler does not know about holds the lock of the
	 * dummy backend, so running a transaction exclusively does not help */
	holder = pk_backend_job_new (conf);
	pk_backend_job_set_vfunc (holder,
				  PK_BACKEND_SIGNAL_FINISHED,
				  PK_BACKEND_JOB_VFUNC (pk_test_scheduler_lock_holder_finished_cb),
				  &holder_finished);
	pk_backend_start_job (backend, holder);
	pk_backend_refresh_cache (backend, holder, FALSE);

	/* a refresh fails with LOCK_REQUIRED every time it runs, until the
	 * scheduler gives up on it */
	tid = pk_test_scheduler_create_transaction (tlist);
	transaction = pk_scheduler_get_transaction (tlist, tid);
	pk_transaction_skip_auth_checks (transaction, TRUE);
	g_signal_connect_after (transaction,
				"finished",
				G_CALLBACK (pk_test_scheduler_lock_give_up_finished_cb),
				tlist);
	pk_transaction_refresh_cache (transaction, g_variant_new ("(b)", FALSE), NULL);

	pk_test_scheduler_wait_finished (tid);
	g_assert_cmpuint (GPOINTER_TO_UINT (g_hash_table_lookup (client_errors, tid)),
			  ==,
			  PK_ERROR_ENUM_CANNOT_GET_LOCK);
	g_assert_cmpuint (GPOINTER_TO_UINT (g_hash_table_lookup (client_exits, tid)),
			  ==,
			  PK_EXIT_ENUM_FAILED);
	g_assert_false (pk_scheduler_is_busy (tlist));

	/* the holder has to be done, and its thread to have let go of it */
	deadline = g_get_monotonic_time () + 20 * G_USEC_PER_SEC;
	tick_id = g_timeout_add (50, pk_test_scheduler_tick_cb, NULL);
	while (!holder_finished || G_OBJECT (holder)->ref_count > 1) {
		g_assert_cmpint (g_get_monotonic_time (), <, deadline);
		g_main_context_iteration (NULL, TRUE);
	}
	g_source_remove (tick_id);
	pk_backend_stop_job (backend, holder);

	g_dbus_connection_signal_unsubscribe (connection, subscription_id);
	g_clear_pointer (&client_errors, g_hash_table_unref);
	g_clear_pointer (&client_exits, g_hash_table_unref);
	g_object_unref (db);
}

static void
pk_test_backend_job_staged_files_func (void)
{
	const gchar *path;
	gchar buf[4] = { 0 };
	gint fd;
	gint pipefd[2];
	g_autofree gchar *root = NULL;
	g_autofree gchar *rpm = NULL;
	g_autofree gchar *txt = NULL;
	g_autofree gchar *contents = NULL;
	g_autofree gchar *handle_dir = NULL;
	g_autofree gchar *staging_dir = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GKeyFile) conf = pk_test_conf_new ();
	g_autoptr(GUnixFDList) fds = g_unix_fd_list_new ();
	g_autoptr(PkBackend) backend = NULL;
	PkBackendJob *job;

	/* the backend module lives below the test root, the staging dir below ours */
	g_key_file_set_string (conf, "Daemon", "DefaultBackend", "dummy");
	backend = pk_backend_new (conf);
	g_assert_true (pk_backend_load (backend, &error));
	g_assert_no_error (error);
	root = g_dir_make_tmp ("pk-test-root-XXXXXX", &error);
	g_assert_no_error (error);
	g_key_file_set_string (conf, "Daemon", "RootDir", root);
	rpm = g_build_filename (root, "powertop-1.8-1.fc8.rpm", NULL);
	txt = g_build_filename (root, "notes.txt", NULL);
	g_assert_true (g_file_set_contents (rpm, "not really an rpm", -1, NULL));
	g_assert_true (g_file_set_contents (txt, "hello", -1, NULL));

	/* handles: 0 and 3 a package file, 1 something else, 2 not a regular file */
	fd = open (rpm, O_RDONLY | O_CLOEXEC);
	g_assert_cmpint (g_unix_fd_list_append (fds, fd, NULL), ==, 0);
	close (fd);
	fd = open (txt, O_RDONLY | O_CLOEXEC);
	g_assert_cmpint (g_unix_fd_list_append (fds, fd, NULL), ==, 1);
	close (fd);
	g_assert_cmpint (pipe (pipefd), ==, 0);
	g_assert_cmpint (g_unix_fd_list_append (fds, pipefd[0], NULL), ==, 2);
	close (pipefd[0]);
	close (pipefd[1]);
	fd = open (rpm, O_RDONLY | O_CLOEXEC);
	g_assert_cmpint (g_unix_fd_list_append (fds, fd, NULL), ==, 3);
	close (fd);

	job = pk_backend_job_new (conf);
	pk_backend_job_set_backend (job, backend);
	pk_backend_job_set_file_fds (job, fds);

	/* a package file is copied below the root, keeping its name */
	path = pk_backend_job_get_file_path (job, 0, &error);
	g_assert_no_error (error);
	g_assert_nonnull (path);
	g_assert_true (g_str_has_prefix (path, root));
	g_assert_nonnull (g_strstr_len (path, -1, LOCALSTATEDIR "/cache/packagekit/staging/job-"));
	g_assert_true (g_str_has_suffix (path, "/0/powertop-1.8-1.fc8.rpm"));
	g_assert_true (g_file_get_contents (path, &contents, NULL, NULL));
	g_assert_cmpstr (contents, ==, "not really an rpm");

	/* a second lookup hits the copy again */
	g_assert_cmpstr (pk_backend_job_get_file_path (job, 0, NULL), ==, path);

	/* a backend that wants an fd gets the client's own, checked but not copied */
	fd = pk_backend_job_get_file_fd (job, 3, &error);
	g_assert_no_error (error);
	g_assert_cmpint (fd, >=, 0);
	g_assert_cmpint (read (fd, buf, 3), ==, 3);
	g_assert_cmpstr (buf, ==, "not");
	handle_dir = g_path_get_dirname (path);
	staging_dir = g_path_get_dirname (handle_dir);
	g_clear_pointer (&handle_dir, g_free);
	handle_dir = g_build_filename (staging_dir, "3", NULL);
	g_assert_false (g_file_test (handle_dir, G_FILE_TEST_EXISTS));

	/* wrong content type, whichever way it is asked for */
	g_assert_null (pk_backend_job_get_file_path (job, 1, &error));
	g_assert_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
	g_assert_nonnull (g_strstr_len (error->message, -1, "notes.txt"));
	g_clear_error (&error);
	g_assert_cmpint (pk_backend_job_get_file_fd (job, 1, &error), ==, -1);
	g_assert_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
	g_clear_error (&error);

	/* a pipe is never read */
	g_assert_cmpint (pk_backend_job_get_file_fd (job, 2, &error), ==, -1);
	g_assert_error (error, G_IO_ERROR, G_IO_ERROR_NOT_REGULAR_FILE);
	g_clear_error (&error);

	/* unknown handle */
	g_assert_null (pk_backend_job_get_file_path (job, 4, &error));
	g_assert_error (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
	g_clear_error (&error);

	/* the copies go away with the job */
	g_assert_true (g_file_test (staging_dir, G_FILE_TEST_IS_DIR));
	g_object_unref (job);
	g_assert_false (g_file_test (staging_dir, G_FILE_TEST_EXISTS));

	pk_directory_remove_contents (root);
	g_rmdir (root);
}

/* what the offline update tests use as "/" instead of the real one */
static gchar *pk_test_offline_root = NULL;

/*
 * pk_test_offline_reset_root:
 *
 * Removes all offline update state, so a test can start from a system where
 * nothing is scheduled.
 */
static void
pk_test_offline_reset_root (void)
{
	g_autofree gchar *state_dir = NULL;
	g_autofree gchar *etc_dir = NULL;

	g_assert_nonnull (pk_test_offline_root);
	state_dir = g_build_filename (pk_test_offline_root, "var", "lib", "packagekit", NULL);
	g_assert_cmpint (g_mkdir_with_parents (state_dir, 0755), ==, 0);
	etc_dir = g_build_filename (pk_test_offline_root, "etc", NULL);
	g_assert_cmpint (g_mkdir_with_parents (etc_dir, 0755), ==, 0);

	g_assert_true (pk_offline_cancel (NULL));
	g_assert_true (pk_offline_invalidate_all (NULL));
	g_assert_true (pk_offline_clear_results (NULL));
}

static void
pk_test_offline_count_cb (gpointer user_data)
{
	(*(guint *) user_data)++;
}

/* starts the daemon @hours after the results file was changed; returns the new
 * age of the file in hours, or -1 if it is gone */
static gint
pk_test_offline_expire_results (gint hours)
{
	const gchar *filename = pk_offline_get_results_filename ();
	const gint64 now = g_get_real_time () / G_USEC_PER_SEC;
	struct utimbuf times;
	GStatBuf st;
	g_autoptr(GError) error = NULL;

	times.actime = times.modtime = now - hours * 60 * 60;
	g_assert_cmpint (g_utime (filename, &times), ==, 0);
	pk_offline_expire_results (&error);
	g_assert_no_error (error);
	if (g_stat (filename, &st) != 0)
		return -1;
	return ABS (now - (gint64) st.st_mtime) / (60 * 60);
}

/*
 * pk_test_offline_expire_results_func:
 *
 * Check that results are dropped a day after the system came up again.
 */
static void
pk_test_offline_expire_results_func (void)
{
	const gchar *filename_running = pk_offline_get_running_filename ();
	const gchar *filename_state = pk_offline_get_systemd_state_filename ();
	guint64 time_finished = 0;
	g_autofree gchar *run_dir = g_path_get_dirname (filename_running);
	g_autofree gchar *systemd_dir = g_path_get_dirname (filename_state);
	g_autoptr(GVariant) value = NULL;

	pk_test_offline_reset_root ();
	g_assert_true (g_file_set_contents (pk_offline_get_results_filename (),
					    "[" PK_OFFLINE_RESULTS_GROUP "]\n"
					    "Success=true\n"
					    "TimeFinished=1234\n",
					    -1,
					    NULL));

	/* a daemon running while the update is applied leaves them alone */
	g_assert_cmpint (g_mkdir_with_parents (run_dir, 0700), ==, 0);
	g_assert_true (g_file_set_contents (filename_running, "", 0, NULL));
	g_assert_cmpint (pk_test_offline_expire_results (72), ==, 72);
	g_assert_cmpint (g_unlink (filename_running), ==, 0);

	/* same if systemd has started this boot to apply a registered update */
	g_assert_cmpint (g_mkdir_with_parents (systemd_dir, 0755), ==, 0);
	g_assert_true (g_file_set_contents (filename_state, "", 0, NULL));
	g_assert_cmpint (pk_test_offline_expire_results (72), ==, 72);
	g_assert_cmpint (g_unlink (filename_state), ==, 0);

	/* the day begins with the first start, no matter how long the system was off */
	g_assert_cmpint (pk_test_offline_expire_results (72), ==, 0);
	g_assert_cmpint (pk_test_offline_expire_results (23), ==, 23);

	/* it begins again if the clock was wrong */
	g_assert_cmpint (pk_test_offline_expire_results (-72), ==, 0);

	/* clients see the time of the update, and not that of the file */
	value = pk_offline_results_to_variant ();
	g_assert_true (g_variant_lookup (value, "time-finished", "t", &time_finished));
	g_assert_cmpuint (time_finished, ==, 1234);

	g_assert_cmpint (pk_test_offline_expire_results (25), ==, -1);
}

/* offline-updates the tests schedule */
static gchar *pk_test_offline_ids[] = { (gchar *) "powertop;0.1.3;i386;fedora;",
					(gchar *) "hal;0.1;i386;fedora;",
					NULL };

/* the update may install untrusted packages, so its record has a flag to keep */
static void
pk_test_offline_schedule_update (gchar **package_ids)
{
	g_autoptr(GError) error = NULL;

	pk_offline_schedule (PK_OFFLINE_KIND_UPDATE,
			     package_ids,
			     NULL,
			     pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_ALLOW_UNTRUSTED),
			     PK_OFFLINE_APPLY_MODE_SOFT_REBOOT,
			     &error);
	g_assert_no_error (error);
}

static void
pk_test_offline_schedule_upgrade (const gchar *upgrade_id)
{
	g_autoptr(GError) error = NULL;

	pk_offline_schedule (PK_OFFLINE_KIND_UPGRADE,
			     NULL,
			     upgrade_id,
			     pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_AUTOREMOVE),
			     PK_OFFLINE_APPLY_MODE_FULL_REBOOT,
			     &error);
	g_assert_no_error (error);
}

/* Checks the kind of the scheduled offline update, %PK_OFFLINE_KIND_UNKNOWN if
 * none is scheduled, and the action of its trigger, %PK_OFFLINE_ACTION_UNKNOWN
 * if it is not triggered. */
static void
pk_test_offline_assert_scheduled (PkOfflineKind kind, PkOfflineAction action)
{
	PkOfflineKind kind_scheduled = PK_OFFLINE_KIND_UNKNOWN;
	PkOfflineAction action_scheduled = PK_OFFLINE_ACTION_UNKNOWN;
	gboolean triggered = FALSE;
	g_autoptr(GVariant) value = pk_offline_scheduled_to_variant ();

	pk_offline_get_scheduled (&kind_scheduled,
				  &triggered,
				  &action_scheduled,
				  NULL,
				  NULL,
				  NULL,
				  NULL);
	g_assert_cmpint (kind_scheduled, ==, kind);
	g_assert_cmpint (action_scheduled, ==, action);
	g_assert_cmpint (triggered, ==, action != PK_OFFLINE_ACTION_UNKNOWN);
	g_assert_cmpint (pk_offline_has_trigger (), ==, triggered);

	/* the Scheduled property is an empty dictionary if nothing is scheduled */
	g_assert_true (g_variant_is_of_type (value, G_VARIANT_TYPE_VARDICT));
	g_assert_cmpint (g_variant_n_children (value) == 0, ==, kind == PK_OFFLINE_KIND_UNKNOWN);
}

/*
 * pk_test_offline_schedule_func:
 *
 * Check the record of what is scheduled, and the trigger for a systemd that
 * can not apply registered updates.
 */
static void
pk_test_offline_schedule_func (void)
{
	const gchar *schedule_file = pk_offline_get_schedule_filename ();
	gchar *ids_reordered[] = { pk_test_offline_ids[1], pk_test_offline_ids[0], NULL };
	gchar *ids_fewer[] = { pk_test_offline_ids[0], NULL };
	gchar *ids_none[] = { NULL };
	PkBitfield transaction_flags = 0;
	guint64 flags = 0;
	gboolean flag = FALSE;
	guint changed = 0;
	guint32 number = 0;
	const gchar *text = NULL;
	g_autofree gchar *link = NULL;
	g_autofree gchar *upgrade_id = NULL;
	g_autofree gchar *state_dir = g_path_get_dirname (schedule_file);
	g_autofree gchar *content_file = g_build_filename (state_dir,
							   "offline-update.pending",
							   NULL);
	g_autofree gchar *content = NULL;
	g_autofree gchar *content_bad = NULL;
	g_autofree gchar *trigger = NULL;
	g_autofree gchar *trigger_toplevel = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GVariant) value = NULL;
	g_autoptr(PkResults) no_updates = pk_results_new ();
	g_auto(GStrv) content_parts = NULL;
	g_auto(GStrv) ids = NULL;

	pk_test_offline_reset_root ();
	trigger = g_build_filename (pk_test_offline_root, "etc", "system-update", NULL);
	trigger_toplevel = g_build_filename (pk_test_offline_root, "system-update", NULL);
	pk_results_set_exit_code (no_updates, PK_EXIT_ENUM_SUCCESS);
	pk_test_offline_assert_scheduled (PK_OFFLINE_KIND_UNKNOWN, PK_OFFLINE_ACTION_UNKNOWN);

	/* nothing there to schedule or to trigger */
	g_assert_false (pk_offline_trigger (PK_OFFLINE_ACTION_REBOOT, &error));
	g_assert_error (error, PK_OFFLINE_ERROR, PK_OFFLINE_ERROR_NO_DATA);
	g_clear_error (&error);
	g_assert_false (pk_offline_schedule (PK_OFFLINE_KIND_UPDATE,
					     ids_none,
					     NULL,
					     0,
					     PK_OFFLINE_APPLY_MODE_SOFT_REBOOT,
					     &error));
	g_assert_error (error, PK_OFFLINE_ERROR, PK_OFFLINE_ERROR_INVALID_VALUE);
	g_clear_error (&error);
	g_assert_false (pk_offline_schedule (PK_OFFLINE_KIND_UPGRADE,
					     pk_test_offline_ids,
					     NULL,
					     0,
					     PK_OFFLINE_APPLY_MODE_FULL_REBOOT,
					     &error));
	g_assert_error (error, PK_OFFLINE_ERROR, PK_OFFLINE_ERROR_INVALID_VALUE);
	g_clear_error (&error);
	g_assert_false (g_file_test (schedule_file, G_FILE_TEST_EXISTS));

	/* an update, and everybody gets to know */
	pk_offline_set_changed_func (pk_test_offline_count_cb, &changed);
	pk_test_offline_schedule_update (pk_test_offline_ids);
	pk_offline_set_changed_func (NULL, NULL);
	g_assert_cmpuint (changed, ==, 1);
	g_assert_true (pk_offline_get_scheduled (NULL,
						 NULL,
						 NULL,
						 &transaction_flags,
						 &ids,
						 &upgrade_id,
						 &error));
	g_assert_no_error (error);
	g_assert_cmpuint (transaction_flags,
			  ==,
			  pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_ALLOW_UNTRUSTED));
	g_assert_cmpstrv (ids, pk_test_offline_ids);
	g_assert_null (upgrade_id);
	pk_test_offline_assert_scheduled (PK_OFFLINE_KIND_UPDATE, PK_OFFLINE_ACTION_UNKNOWN);

	/* the next boot applies it, instead of what another tool has set up */
	g_assert_cmpint (symlink ("/var/lib/fwupd", trigger_toplevel), ==, 0);
	g_assert_false (pk_offline_trigger (PK_OFFLINE_ACTION_UNKNOWN, &error));
	g_assert_error (error, PK_OFFLINE_ERROR, PK_OFFLINE_ERROR_INVALID_VALUE);
	g_clear_error (&error);
	g_assert_true (pk_offline_trigger (PK_OFFLINE_ACTION_POWER_OFF, &error));
	g_assert_no_error (error);
	pk_test_offline_assert_scheduled (PK_OFFLINE_KIND_UPDATE, PK_OFFLINE_ACTION_POWER_OFF);
	g_assert_false (pk_offline_has_foreign_trigger ());
	link = g_file_read_link (trigger, NULL);
	g_assert_cmpstr (link, ==, schedule_file);
	g_assert_true (pk_offline_trigger (PK_OFFLINE_ACTION_REBOOT, &error));
	g_assert_no_error (error);
	pk_test_offline_assert_scheduled (PK_OFFLINE_KIND_UPDATE, PK_OFFLINE_ACTION_REBOOT);

	value = pk_offline_scheduled_to_variant ();
	g_assert_true (g_variant_lookup (value, "kind", "u", &number));
	g_assert_cmpuint (number, ==, PK_OFFLINE_KIND_UPDATE);
	g_assert_true (g_variant_lookup (value, "package-ids", "^a&s", NULL));
	g_assert_false (g_variant_lookup (value, "upgrade-id", "&s", &text));
	g_assert_true (g_variant_lookup (value, "transaction-flags", "t", &flags));
	g_assert_cmpuint (flags, ==, pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_ALLOW_UNTRUSTED));
	g_assert_true (g_variant_lookup (value, "triggered", "b", &flag));
	g_assert_true (flag);
	g_assert_true (g_variant_lookup (value, "action", "u", &number));
	g_assert_cmpuint (number, ==, PK_OFFLINE_ACTION_REBOOT);
	g_clear_pointer (&value, g_variant_unref);

	/* the same again keeps the trigger, anything else was not what whoever
	 * triggered it had in mind */
	pk_test_offline_schedule_update (ids_reordered);
	pk_test_offline_assert_scheduled (PK_OFFLINE_KIND_UPDATE, PK_OFFLINE_ACTION_REBOOT);
	pk_test_offline_schedule_update (ids_fewer);
	pk_test_offline_assert_scheduled (PK_OFFLINE_KIND_UPDATE, PK_OFFLINE_ACTION_UNKNOWN);
	g_assert_true (pk_offline_trigger (PK_OFFLINE_ACTION_REBOOT, NULL));

	/* The same packages with other flags are a different update as well. Of
	 * the flags, only the ones the offline update helper passes on are kept. */
	g_assert_true (
	    pk_offline_schedule (PK_OFFLINE_KIND_UPDATE,
				 ids_fewer,
				 NULL,
				 PK_OFFLINE_ALLOWED_TRANSACTION_FLAGS |
				     pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_SCHEDULE_OFFLINE),
				 PK_OFFLINE_APPLY_MODE_SOFT_REBOOT,
				 NULL));
	pk_test_offline_assert_scheduled (PK_OFFLINE_KIND_UPDATE, PK_OFFLINE_ACTION_UNKNOWN);
	g_assert_true (
	    pk_offline_get_scheduled (NULL, NULL, NULL, &transaction_flags, NULL, NULL, NULL));
	g_assert_cmpuint (transaction_flags, ==, PK_OFFLINE_ALLOWED_TRANSACTION_FLAGS);

	/* no flags is a valid record of its own: trusted packages only */
	g_assert_true (pk_offline_schedule (PK_OFFLINE_KIND_UPDATE,
					    ids_fewer,
					    NULL,
					    0,
					    PK_OFFLINE_APPLY_MODE_SOFT_REBOOT,
					    NULL));
	g_assert_true (
	    pk_offline_get_scheduled (NULL, NULL, NULL, &transaction_flags, NULL, NULL, NULL));
	g_assert_cmpuint (transaction_flags, ==, 0);
	g_assert_true (g_file_get_contents (content_file, &content, NULL, NULL));
	g_assert_nonnull (strstr (content, "TransactionFlags=\n"));
	g_clear_pointer (&content, g_free);
	g_assert_true (pk_offline_trigger (PK_OFFLINE_ACTION_REBOOT, NULL));

	/* a system upgrade takes the place of the update */
	pk_test_offline_schedule_upgrade ("fedora-42");
	pk_test_offline_assert_scheduled (PK_OFFLINE_KIND_UPGRADE, PK_OFFLINE_ACTION_UNKNOWN);
	value = pk_offline_scheduled_to_variant ();
	g_assert_false (g_variant_lookup (value, "package-ids", "^a&s", NULL));
	g_assert_true (g_variant_lookup (value, "upgrade-id", "&s", &text));
	g_assert_cmpstr (text, ==, "fedora-42");
	g_assert_true (g_variant_lookup (value, "transaction-flags", "t", &flags));
	g_assert_cmpuint (flags, ==, pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_AUTOREMOVE));
	g_assert_false (g_variant_lookup (value, "action", "u", &number));
	g_clear_pointer (&value, g_variant_unref);

	/* scheduling the same system upgrade again keeps the trigger, and
	 * invalidating the upgrade removes the trigger with it */
	g_assert_true (pk_offline_trigger (PK_OFFLINE_ACTION_REBOOT, NULL));
	pk_test_offline_schedule_upgrade ("fedora-42");
	pk_test_offline_assert_scheduled (PK_OFFLINE_KIND_UPGRADE, PK_OFFLINE_ACTION_REBOOT);
	g_assert_true (pk_offline_invalidate_all (NULL));
	pk_test_offline_assert_scheduled (PK_OFFLINE_KIND_UNKNOWN, PK_OFFLINE_ACTION_UNKNOWN);

	/* cancelling makes the next boot a normal one, whoever set up a trigger */
	pk_test_offline_schedule_update (pk_test_offline_ids);
	g_assert_cmpint (symlink ("/var/lib/fwupd", trigger), ==, 0);
	g_assert_true (pk_offline_cancel (&error));
	g_assert_no_error (error);
	g_assert_false (pk_offline_has_foreign_trigger ());
	pk_test_offline_assert_scheduled (PK_OFFLINE_KIND_UNKNOWN, PK_OFFLINE_ACTION_UNKNOWN);

	/* nobody can apply a damaged record */
	pk_test_offline_schedule_update (pk_test_offline_ids);
	g_assert_true (g_file_set_contents (schedule_file, "KIND=nonsense\n", -1, NULL));
	g_assert_false (pk_offline_get_scheduled (NULL, NULL, NULL, NULL, NULL, NULL, &error));
	g_assert_error (error, PK_OFFLINE_ERROR, PK_OFFLINE_ERROR_INVALID_VALUE);
	g_clear_error (&error);
	pk_test_offline_assert_scheduled (PK_OFFLINE_KIND_UNKNOWN, PK_OFFLINE_ACTION_UNKNOWN);

	/* nor content that does not say which flags to apply it with, or names
	 * one that is never kept */
	pk_test_offline_schedule_update (pk_test_offline_ids);
	g_assert_true (g_file_get_contents (content_file, &content, NULL, NULL));
	g_assert_nonnull (strstr (content, "TransactionFlags=allow-untrusted,\n"));
	content_parts = g_strsplit (content, "TransactionFlags=allow-untrusted,\n", 2);
	content_bad = g_strjoinv ("TransactionFlags=allow-untrusted,allow-downgrade,\n",
				  content_parts);
	g_assert_true (g_file_set_contents (content_file, content_bad, -1, NULL));
	g_assert_false (pk_offline_get_scheduled (NULL, NULL, NULL, NULL, NULL, NULL, &error));
	g_assert_error (error, PK_OFFLINE_ERROR, PK_OFFLINE_ERROR_INVALID_VALUE);
	g_clear_error (&error);
	g_clear_pointer (&content_bad, g_free);
	content_bad = g_strjoinv ("", content_parts);
	g_assert_true (g_file_set_contents (content_file, content_bad, -1, NULL));
	g_assert_false (pk_offline_get_scheduled (NULL, NULL, NULL, NULL, NULL, NULL, &error));
	g_assert_error (error, PK_OFFLINE_ERROR, PK_OFFLINE_ERROR_INVALID_VALUE);
	g_clear_error (&error);
	pk_test_offline_assert_scheduled (PK_OFFLINE_KIND_UNKNOWN, PK_OFFLINE_ACTION_UNKNOWN);
	g_assert_false (pk_offline_trigger (PK_OFFLINE_ACTION_REBOOT, &error));
	g_assert_error (error, PK_OFFLINE_ERROR, PK_OFFLINE_ERROR_NO_DATA);
	g_clear_error (&error);

	/* nor one that is about a system upgrade nobody has named */
	g_assert_true (g_file_set_contents (schedule_file, "KIND=upgrade\n", -1, NULL));
	g_assert_false (pk_offline_get_scheduled (NULL, NULL, NULL, NULL, NULL, NULL, &error));
	g_assert_error (error, PK_OFFLINE_ERROR, PK_OFFLINE_ERROR_INVALID_VALUE);
	g_clear_error (&error);

	/* a GetUpdates transaction without any updates removes the damaged record */
	pk_offline_handle_transaction (PK_ROLE_ENUM_GET_UPDATES, 0, no_updates);
	g_assert_false (g_file_test (schedule_file, G_FILE_TEST_EXISTS));
}

/*
 * pk_test_offline_transaction_func:
 *
 * Check which transactions unschedule what is to be applied offline.
 */
static void
pk_test_offline_transaction_func (void)
{
	const PkBitfield only_download = pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_ONLY_DOWNLOAD);
	const PkBitfield schedule = pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_SCHEDULE_OFFLINE);
	const struct
	{
		PkRoleEnum role;
		PkBitfield transaction_flags;
		gboolean success;
		gboolean changes_packages;
		gboolean keeps_update;
		gboolean keeps_upgrade;
	} data[] = {
		{ PK_ROLE_ENUM_SEARCH_NAME, 0, TRUE, FALSE, TRUE, TRUE },
		/* only the backend knows whether there is anything new */
		{ PK_ROLE_ENUM_REFRESH_CACHE, 0, TRUE, FALSE, TRUE, TRUE },
		/* there are no updates anymore */
		{ PK_ROLE_ENUM_GET_UPDATES, 0, TRUE, FALSE, FALSE, TRUE },
		{ PK_ROLE_ENUM_GET_UPDATES, 0, FALSE, FALSE, TRUE, TRUE },
		/* this changes the system, no matter which packages */
		{ PK_ROLE_ENUM_INSTALL_PACKAGES, 0, TRUE, TRUE, FALSE, FALSE },
		{ PK_ROLE_ENUM_UPDATE_PACKAGES, 0, TRUE, TRUE, FALSE, FALSE },
		{ PK_ROLE_ENUM_UPGRADE_SYSTEM, 0, TRUE, TRUE, FALSE, FALSE },
		{ PK_ROLE_ENUM_REPO_REMOVE, 0, TRUE, FALSE, FALSE, FALSE },
		{ PK_ROLE_ENUM_REPO_INSTALL, 0, TRUE, FALSE, FALSE, FALSE },
		/* unless it failed before it got that far */
		{ PK_ROLE_ENUM_INSTALL_PACKAGES, 0, FALSE, FALSE, TRUE, TRUE },
		{ PK_ROLE_ENUM_INSTALL_PACKAGES, 0, FALSE, TRUE, FALSE, FALSE },
		/* or only downloads, for the cache or to schedule it: the latter
		 * is up to whoever ran the transaction */
		{ PK_ROLE_ENUM_UPDATE_PACKAGES, only_download, TRUE, FALSE, TRUE, TRUE },
		{ PK_ROLE_ENUM_UPGRADE_SYSTEM, only_download, TRUE, FALSE, TRUE, TRUE },
		{ PK_ROLE_ENUM_UPDATE_PACKAGES, schedule, TRUE, FALSE, TRUE, TRUE },
		{ PK_ROLE_ENUM_UPDATE_PACKAGES, schedule, FALSE, FALSE, TRUE, TRUE },
	};

	pk_test_offline_reset_root ();
	for (guint i = 0; i < G_N_ELEMENTS (data) * 2; i++) {
		gboolean is_upgrade = i % 2 == 1;
		guint n = i / 2;
		PkOfflineKind kind = PK_OFFLINE_KIND_UNKNOWN;
		g_autoptr(PkPackage) pkg = pk_package_new ();
		g_autoptr(PkResults) results = pk_results_new ();

		if (is_upgrade)
			pk_test_offline_schedule_upgrade ("fedora-42");
		else
			pk_test_offline_schedule_update (pk_test_offline_ids);

		g_test_message ("%s (case %u)", pk_role_enum_to_string (data[n].role), i);
		pk_results_set_exit_code (results,
					  data[n].success ? PK_EXIT_ENUM_SUCCESS
							  : PK_EXIT_ENUM_FAILED);
		if (data[n].changes_packages) {
			g_assert_true (pk_package_set_id (pkg, "hal;0.1;i386;fedora;", NULL));
			pk_package_set_info (pkg, PK_INFO_ENUM_INSTALLING);
			pk_results_add_package (results, pkg);
		}
		pk_offline_handle_transaction (data[n].role, data[n].transaction_flags, results);
		pk_offline_get_scheduled (&kind, NULL, NULL, NULL, NULL, NULL, NULL);
		g_assert_cmpint (kind != PK_OFFLINE_KIND_UNKNOWN,
				 ==,
				 is_upgrade ? data[n].keeps_upgrade : data[n].keeps_update);
	}
}

/*
 * pk_test_offline_register_func:
 *
 * Check that what is scheduled gets registered if systemd can apply registered
 * updates, and that the trigger is the one such a systemd wants.
 */
static void
pk_test_offline_register_func (void)
{
	const gchar *schedule_file = pk_offline_get_schedule_filename ();
	gchar *ids_fewer[] = { pk_test_offline_ids[0], NULL };
	GStatBuf st;
	GStatBuf st_again;
	struct utimbuf old_times = { .actime = 1000, .modtime = 1000 };
	g_autofree gchar *data = NULL;
	g_autofree gchar *expected = NULL;
	g_autofree gchar *link = NULL;
	g_autofree gchar *registration = NULL;
	g_autofree gchar *registration_dir = NULL;
	g_autofree gchar *trigger = NULL;
	g_autoptr(GError) error = NULL;
	gboolean finished = FALSE;
	g_autoptr(GKeyFile) conf = g_key_file_new ();
	g_autoptr(PkBackend) backend = pk_backend_new (conf);
	g_autoptr(PkBackendJob) job = pk_backend_job_new (conf);

	pk_test_offline_reset_root ();
	registration_dir = g_build_filename (pk_test_offline_root,
					     "run",
					     "systemd",
					     "system-update",
					     NULL);
	registration = g_build_filename (registration_dir, "20-packagekit", NULL);
	trigger = g_build_filename (pk_test_offline_root, "etc", "system-update", NULL);

	/* updates are quick to apply, a new release wants its own kernel */
	g_assert_cmpint (pk_offline_get_apply_mode (conf, PK_OFFLINE_KIND_UPDATE),
			 ==,
			 PK_OFFLINE_APPLY_MODE_SOFT_REBOOT);
	g_assert_cmpint (pk_offline_get_apply_mode (conf, PK_OFFLINE_KIND_UPGRADE),
			 ==,
			 PK_OFFLINE_APPLY_MODE_FULL_REBOOT);
	g_key_file_set_string (conf, "Daemon", "OfflineUpdateApplyMode", "full-reboot");
	g_assert_cmpint (pk_offline_get_apply_mode (conf, PK_OFFLINE_KIND_UPDATE),
			 ==,
			 PK_OFFLINE_APPLY_MODE_FULL_REBOOT);

	/* an old systemd is not bothered */
	pk_test_offline_schedule_update (pk_test_offline_ids);
	g_assert_false (g_file_test (registration_dir, G_FILE_TEST_EXISTS));
	g_assert_true (pk_offline_expire_schedule (NULL));
	g_assert_true (g_file_test (schedule_file, G_FILE_TEST_EXISTS));

	/* a current one finds the record, which nobody else may write to */
	g_assert_cmpint (g_mkdir_with_parents (registration_dir, 0755), ==, 0);
	pk_test_offline_schedule_update (pk_test_offline_ids);
	link = g_file_read_link (registration, NULL);
	g_assert_cmpstr (link, ==, schedule_file);
	g_assert_true (g_file_get_contents (schedule_file, &data, NULL, NULL));
	g_assert_nonnull (strstr (data, "\nAPPLY_MODE=soft-reboot\n"));
	g_clear_pointer (&data, g_free);
	g_assert_cmpint (g_stat (schedule_file, &st), ==, 0);
	g_assert_cmpint (st.st_mode & (S_IWGRP | S_IWOTH), ==, 0);

	/* the time of the record tells systemd whose turn it is, so the file is
	 * only written again if something else is scheduled */
	g_assert_cmpint (g_unlink (registration), ==, 0);
	pk_test_offline_schedule_update (pk_test_offline_ids);
	g_assert_true (g_file_test (registration, G_FILE_TEST_IS_SYMLINK));
	g_assert_cmpint (g_stat (schedule_file, &st_again), ==, 0);
	g_assert_cmpint (st.st_ino, ==, st_again.st_ino);
	g_assert_cmpint (st.st_mtim.tv_sec, ==, st_again.st_mtim.tv_sec);
	g_assert_cmpint (st.st_mtim.tv_nsec, ==, st_again.st_mtim.tv_nsec);

	g_assert_cmpint (g_utime (schedule_file, &old_times), ==, 0);
	pk_test_offline_schedule_update (ids_fewer);
	g_assert_cmpint (g_stat (schedule_file, &st_again), ==, 0);
	g_assert_cmpint (st_again.st_mtim.tv_sec, >, old_times.modtime);

	/* the trigger of another tool stays where it is, whatever we do */
	g_assert_cmpint (symlink ("/var/lib/fwupd", trigger), ==, 0);
	g_assert_false (pk_offline_trigger (PK_OFFLINE_ACTION_REBOOT, &error));
	g_assert_error (error, PK_OFFLINE_ERROR, PK_OFFLINE_ERROR_FAILED);
	g_clear_error (&error);
	g_assert_true (pk_offline_cancel (NULL));
	g_assert_false (g_file_test (registration, G_FILE_TEST_IS_SYMLINK));
	g_assert_true (pk_offline_has_foreign_trigger ());
	g_assert_cmpint (g_unlink (trigger), ==, 0);

	/* ours is a file that names the record, and tells systemd what to do
	 * once the update is applied */
	pk_test_offline_schedule_upgrade ("fedora-42");
	g_assert_true (pk_offline_trigger (PK_OFFLINE_ACTION_POWER_OFF, &error));
	g_assert_no_error (error);
	g_assert_true (g_file_get_contents (trigger, &data, NULL, NULL));
	expected = g_strdup_printf ("PROVIDER=%s\nACTION=poweroff\n", schedule_file);
	g_assert_cmpstr (data, ==, expected);
	g_assert_false (g_file_test (trigger, G_FILE_TEST_IS_SYMLINK));
	pk_test_offline_assert_scheduled (PK_OFFLINE_KIND_UPGRADE, PK_OFFLINE_ACTION_POWER_OFF);
	g_assert_true (pk_offline_trigger (PK_OFFLINE_ACTION_REBOOT, NULL));
	pk_test_offline_assert_scheduled (PK_OFFLINE_KIND_UPGRADE, PK_OFFLINE_ACTION_REBOOT);
	g_assert_false (pk_offline_has_foreign_trigger ());

	/* it makes the record last over a reboot, and goes away with it */
	g_assert_cmpint (g_unlink (registration), ==, 0);
	g_assert_true (pk_offline_expire_schedule (NULL));
	pk_test_offline_assert_scheduled (PK_OFFLINE_KIND_UPGRADE, PK_OFFLINE_ACTION_REBOOT);

	/* a spawned backend invalidates the offline update with an event of its
	 * running job, which ends in pk_backend_invalidate_offline() */
	pk_backend_job_set_backend (job, backend);
	g_assert_true (
	    pk_backend_protocol_handle_event (G_LOG_DOMAIN,
					      "{\"ev\":\"invalidate-offline\",\"job\":\"1\"}",
					      "1",
					      job,
					      &finished,
					      &error));
	g_assert_no_error (error);
	g_assert_false (finished);
	while (g_main_context_iteration (NULL, FALSE))
		;
	g_assert_false (g_file_test (trigger, G_FILE_TEST_EXISTS));
	pk_test_offline_assert_scheduled (PK_OFFLINE_KIND_UNKNOWN, PK_OFFLINE_ACTION_UNKNOWN);

	/* a file that names another tool is none of our business */
	g_assert_true (g_file_set_contents (trigger, "PROVIDER=/var/lib/fwupd\n", -1, NULL));
	pk_test_offline_schedule_update (pk_test_offline_ids);
	g_assert_true (pk_offline_has_foreign_trigger ());
	g_assert_false (pk_offline_has_trigger ());
	g_assert_cmpint (g_unlink (trigger), ==, 0);

	/* systemd drops the registrations at each reboot, and the daemon the record
	 * when it starts after that */
	g_assert_true (pk_offline_expire_schedule (NULL));
	g_assert_true (g_file_test (schedule_file, G_FILE_TEST_EXISTS));
	g_assert_cmpint (g_unlink (registration), ==, 0);
	g_assert_true (pk_offline_expire_schedule (NULL));
	g_assert_false (g_file_test (schedule_file, G_FILE_TEST_EXISTS));

	/* the other tests are about a systemd that can not do this */
	g_assert_cmpint (g_rmdir (registration_dir), ==, 0);
}

int
main (int argc, char **argv)
{
	int ret;
	g_autoptr(GError) error = NULL;

	g_test_init (&argc, &argv, NULL);

	/* keep all offline update state away from the host system, finishing a
	 * transaction may write to it as well */
	pk_test_offline_root = g_dir_make_tmp ("pk-test-offline-XXXXXX", &error);
	g_assert_no_error (error);
	pk_offline_set_root_dir (pk_test_offline_root);

	/* components */
	g_test_add_func ("/packagekit/reboot-state", pk_test_reboot_state_func);
	g_test_add_func ("/packagekit/path-segment", pk_test_path_segment_func);
	g_test_add_func ("/packagekit/transaction", pk_test_transaction_func);
	g_test_add_func ("/packagekit/engine-error", pk_test_engine_error_func);
	g_test_add_func ("/packagekit/dbus", pk_test_dbus_func);
	g_test_add_func ("/packagekit/backend-spawn", pk_test_backend_spawn_func);
	g_test_add_func ("/packagekit/backend-job-files", pk_test_backend_job_files_func);
	g_test_add_func ("/packagekit/backend-protocol", pk_test_backend_protocol_func);
	g_test_add_func ("/packagekit/spawn-module", pk_test_spawn_module_func);
	g_test_add_func ("/packagekit/scheduler", pk_test_scheduler_func);
	g_test_add_func ("/packagekit/scheduler-parallel", pk_test_scheduler_parallel_func);
	g_test_add_func ("/packagekit/scheduler-yield", pk_test_scheduler_yield_func);
	g_test_add_func ("/packagekit/scheduler-yield-not-cancellable",
			 pk_test_scheduler_yield_not_cancellable_func);
	g_test_add_func ("/packagekit/scheduler-background-not-cancellable",
			 pk_test_scheduler_background_not_cancellable_func);
	g_test_add_func ("/packagekit/scheduler-caller-vanished",
			 pk_test_scheduler_caller_vanished_func);
	g_test_add_func ("/packagekit/scheduler-lock-required",
			 pk_test_scheduler_lock_required_func);
	g_test_add_func ("/packagekit/scheduler-lock-give-up", pk_test_scheduler_lock_give_up_func);
	g_test_add_func ("/packagekit/transaction-repo-install",
			 pk_test_transaction_repo_install_func);
	g_test_add_func ("/packagekit/transaction-db", pk_test_transaction_db_func);
	g_test_add_func ("/packagekit/proxy-store", pk_test_proxy_store_func);

	/* backend stuff */
	g_test_add_func ("/packagekit/backend", pk_test_backend_func);
	g_test_add_func ("/packagekit/backend-job-staged-files",
			 pk_test_backend_job_staged_files_func);

	/* offline updates */
	g_test_add_func ("/packagekit/offline-transaction", pk_test_offline_transaction_func);
	g_test_add_func ("/packagekit/offline-expire-results", pk_test_offline_expire_results_func);
	g_test_add_func ("/packagekit/offline-schedule", pk_test_offline_schedule_func);
	g_test_add_func ("/packagekit/offline-register", pk_test_offline_register_func);

	ret = g_test_run ();
	pk_directory_remove_contents (pk_test_offline_root);
	g_rmdir (pk_test_offline_root);
	g_free (pk_test_offline_root);
	return ret;
}
