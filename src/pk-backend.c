/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 *
 * Copyright (C) 2008-2014 Richard Hughes <richard@hughsie.com>
 * Copyright (C) 2025-2026 Matthias Klumpp <matthias@tenstral.net>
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

#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#include <glib/gi18n.h>
#include <glib.h>
#include <gmodule.h>
#include <pk-package-id.h>
#include <pk-results.h>
#include <pk-common.h>
#include <pk-common-private.h>

#include "pk-backend.h"
#include "pk-offline-utils.h"
#include "pk-shared.h"

/**
 * PK_BACKEND_PERCENTAGE_DEFAULT:
 *
 * The default percentage value, should never be emitted, but should be
 * used so we can work out if a backend just calls NoPercentageUpdates
 */
#define PK_BACKEND_PERCENTAGE_DEFAULT 102

typedef struct
{
	const gchar *description;
	const gchar *author;
	void (*initialize) (GKeyFile *conf, PkBackend *backend);
	void (*destroy) (PkBackend *backend);
	PkBitfield (*get_groups) (PkBackend *backend);
	PkBitfield (*get_filters) (PkBackend *backend);
	PkBitfield (*get_roles) (PkBackend *backend);
	PkBitfield (*get_transaction_flags) (PkBackend *backend);
	PkBitfield (*get_provides) (PkBackend *backend);
	gchar **(*get_mime_types) (PkBackend *backend);
	gboolean (*supports_parallelization) (PkBackend *backend);
	gboolean (*supports_frontend_socket) (PkBackend *backend);
	void (*job_start) (PkBackend *backend, PkBackendJob *job);
	void (*job_stop) (PkBackend *backend, PkBackendJob *job);
	void (*run_job) (PkBackend *backend, PkBackendJob *job);
	void (*cancel) (PkBackend *backend, PkBackendJob *job);
} PkBackendDesc;

struct _PkBackend
{
	GObject parent;
	gboolean during_initialize;
	gboolean loaded;
	gchar *name;
	gpointer file_changed_data;
	GHashTable *eulas;
	GMutex eulas_mutex;
	GModule *handle;
	PkBackendDesc *desc;
	PkBackendFileChanged file_changed_func;
	PkBitfield roles;
	GKeyFile *conf;
	GFileMonitor *monitor;
	gpointer user_data;
	GHashTable *thread_hash;
	GMutex thread_hash_mutex;
	gboolean transaction_in_progress;
	guint transaction_inhibit_end_idle_id;
	guint repo_list_changed_id;
	guint installed_db_changed_id;
	guint updates_changed_id;
};

G_DEFINE_TYPE (PkBackend, pk_backend, G_TYPE_OBJECT)

enum {
	SIGNAL_INSTALLED_CHANGED,
	SIGNAL_REPO_LIST_CHANGED,
	SIGNAL_UPDATES_CHANGED,
	SIGNAL_LAST
};

static guint signals[SIGNAL_LAST] = { 0 };

PkBitfield
pk_backend_get_groups (PkBackend *backend)
{
	g_return_val_if_fail (PK_IS_BACKEND (backend), PK_GROUP_ENUM_UNKNOWN);
	g_return_val_if_fail (backend->loaded, PK_GROUP_ENUM_UNKNOWN);
	g_return_val_if_fail (pk_is_thread_default (), PK_GROUP_ENUM_UNKNOWN);

	/* not compulsory */
	if (backend->desc->get_groups == NULL)
		return PK_GROUP_ENUM_UNKNOWN;
	return backend->desc->get_groups (backend);
}

gchar **
pk_backend_get_mime_types (PkBackend *backend)
{
	g_return_val_if_fail (PK_IS_BACKEND (backend), NULL);
	g_return_val_if_fail (backend->loaded, NULL);
	g_return_val_if_fail (pk_is_thread_default (), NULL);

	/* not compulsory */
	if (backend->desc->get_mime_types == NULL)
		return g_new0 (gchar *, 1);
	return backend->desc->get_mime_types (backend);
}

gboolean
pk_backend_supports_parallelization (PkBackend *backend)
{
	g_return_val_if_fail (PK_IS_BACKEND (backend), FALSE);

	/* not compulsory */
	if (backend->desc->supports_parallelization == NULL)
		return FALSE;
	return backend->desc->supports_parallelization (backend);
}

/**
 * pk_backend_supports_frontend_socket:
 *
 * Whether the backend asks the user questions through the frontend socket
 * of a job, e.g. for debconf.
 **/
gboolean
pk_backend_supports_frontend_socket (PkBackend *backend)
{
	g_return_val_if_fail (PK_IS_BACKEND (backend), FALSE);

	/* not compulsory */
	if (backend->desc->supports_frontend_socket == NULL)
		return FALSE;
	return backend->desc->supports_frontend_socket (backend);
}

void
pk_backend_thread_start (PkBackend *backend, PkBackendJob *job, gpointer func)
{
	GMutex *mutex;
	gboolean ret;

	g_mutex_lock (&backend->thread_hash_mutex);
	mutex = g_hash_table_lookup (backend->thread_hash, func);
	if (mutex == NULL) {
		mutex = g_new0 (GMutex, 1);
		g_mutex_init (mutex);
		g_hash_table_insert (backend->thread_hash, func, mutex);
	}
	g_mutex_unlock (&backend->thread_hash_mutex);

	ret = g_mutex_trylock (mutex);
	if (!ret) {
		pk_backend_job_set_status (job, PK_STATUS_ENUM_WAITING_FOR_LOCK);
		g_mutex_lock (mutex);
	}
}

void
pk_backend_thread_stop (PkBackend *backend, PkBackendJob *job, gpointer func)
{
	GMutex *mutex;
	mutex = g_hash_table_lookup (backend->thread_hash, func);
	g_assert (mutex);
	g_mutex_unlock (mutex);
}

PkBitfield
pk_backend_get_filters (PkBackend *backend)
{
	g_return_val_if_fail (PK_IS_BACKEND (backend), PK_FILTER_ENUM_UNKNOWN);
	g_return_val_if_fail (backend->loaded, PK_FILTER_ENUM_UNKNOWN);
	g_return_val_if_fail (pk_is_thread_default (), PK_FILTER_ENUM_UNKNOWN);

	/* not compulsory */
	if (backend->desc->get_filters == NULL)
		return PK_FILTER_ENUM_UNKNOWN;
	return backend->desc->get_filters (backend);
}

PkBitfield
pk_backend_get_roles (PkBackend *backend)
{
	g_return_val_if_fail (PK_IS_BACKEND (backend), PK_ROLE_ENUM_UNKNOWN);
	g_return_val_if_fail (backend->loaded, PK_ROLE_ENUM_UNKNOWN);
	g_return_val_if_fail (pk_is_thread_default (), PK_ROLE_ENUM_UNKNOWN);

	backend->roles = backend->desc->get_roles (backend);
	pk_bitfield_add (backend->roles, PK_ROLE_ENUM_GET_HISTORY);
	return backend->roles;
}

/**
 * pk_backend_get_transaction_flags:
 *
 * Gets the transaction flags the backend can handle. The daemon refuses any
 * other flag, as a backend that ignores a flag would do something
 * else than what the client asked for.
 *
 * A backend that does not define this is assumed to handle
 * %PK_BACKEND_TRANSACTION_FLAGS_COMMON.
 **/
PkBitfield
pk_backend_get_transaction_flags (PkBackend *backend)
{
	PkBitfield transaction_flags = PK_BACKEND_TRANSACTION_FLAGS_COMMON;

	g_return_val_if_fail (PK_IS_BACKEND (backend), 0);
	g_return_val_if_fail (backend->loaded, 0);

	if (backend->desc->get_transaction_flags != NULL)
		transaction_flags = backend->desc->get_transaction_flags (backend);

	/* "none" asks for nothing */
	pk_bitfield_add (transaction_flags, PK_TRANSACTION_FLAG_ENUM_NONE);
	return transaction_flags;
}

gboolean
pk_backend_is_implemented (PkBackend *backend, PkRoleEnum role)
{
	PkBitfield roles;
	g_return_val_if_fail (PK_IS_BACKEND (backend), FALSE);
	roles = pk_backend_get_roles (backend);
	return pk_bitfield_contain (roles, role);
}

static gchar *
pk_backend_build_library_path (PkBackend *backend, const gchar *name)
{
	gchar *path;
	g_autofree gchar *filename = NULL;
	g_autofree gchar *root_dir = NULL;

	g_return_val_if_fail (PK_IS_BACKEND (backend), NULL);
	g_return_val_if_fail (name != NULL, NULL);

	filename = g_strdup_printf ("libpk_backend_%s.so", name);
	root_dir = pk_util_get_root_dir (backend->conf);
	path = g_build_filename (root_dir, PK_BACKENDS_DIR, filename, NULL);
	g_debug ("dlopening '%s'", path);

	return path;
}

/*
 * pk_backend_build_manifest_path:
 *
 * The manifest a spawned backend of this name would have, see
 * docs/extra/backend-spawn-protocol.md.
 */
static gchar *
pk_backend_build_manifest_path (PkBackend *backend, const gchar *name)
{
	g_autofree gchar *root_dir = pk_util_get_root_dir (backend->conf);
	return g_build_filename (root_dir, PK_BACKENDS_DIR, name, "backend.conf", NULL);
}

typedef gchar *(*PkBackendGetCompatStringFunc) (PkBackend *backend);
typedef gboolean (*PkBackendInitializeManifestFunc) (GKeyFile *conf,
						     PkBackend *backend,
						     const gchar *manifest_path,
						     GError **error);

/**
 * pk_backend_load:
 *
 * Responsible for initialising the external backend object.
 *
 * Typically this will involve taking database locks for exclusive package access.
 * This method should only be called from the engine, unless the backend object
 * is used in self-check code, in which case the lock and unlock will have to
 * be done manually.
 **/
gboolean
pk_backend_load (PkBackend *backend, GError **error)
{
	GModule *handle;
	gboolean ret = FALSE;
	gpointer func = NULL;
	PkBackendGetCompatStringFunc backend_vfunc;
	g_autofree gchar *backend_name = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *manifest = NULL;

	g_return_val_if_fail (PK_IS_BACKEND (backend), FALSE);
	g_return_val_if_fail (pk_is_thread_default (), FALSE);

	/* already loaded */
	if (backend->loaded) {
		g_set_error (error, 1, 0, "already set name to %s", backend->name);
		return FALSE;
	}

	/* can we load it? */
	backend_name = g_key_file_get_string (backend->conf, "Daemon", "DefaultBackend", error);
	if (backend_name == NULL)
		return FALSE;

	/* the "hawkey", "hif", and "dnf" backends are superseded by "dnf5" */
	if (g_strcmp0 (backend_name, "hawkey") == 0 || g_strcmp0 (backend_name, "yum") == 0 ||
	    g_strcmp0 (backend_name, "hif") == 0 || g_strcmp0 (backend_name, "dnf") == 0) {
		g_free (backend_name);
		backend_name = g_strdup ("dnf5");
	}

	g_debug ("Trying to load : %s", backend_name);
	path = pk_backend_build_library_path (backend, backend_name);
	if (!g_file_test (path, G_FILE_TEST_EXISTS)) {
		/* a backend without a module of its own may be a spawned one */
		manifest = pk_backend_build_manifest_path (backend, backend_name);
		if (g_file_test (manifest, G_FILE_TEST_EXISTS)) {
			g_debug ("using the spawn module for %s with manifest %s",
				 backend_name,
				 manifest);
			g_free (path);
			path = pk_backend_build_library_path (backend, "spawn");
		} else {
			g_clear_pointer (&manifest, g_free);
		}
	}
	handle = g_module_open (path, 0);
	if (handle == NULL) {
		g_set_error (error,
			     1,
			     0,
			     "opening module %s failed : %s",
			     backend_name,
			     g_module_error ());
		return FALSE;
	}

	/* then check for the new style exported functions */
	ret = g_module_symbol (handle, "pk_backend_get_description", (gpointer *) &func);
	if (ret) {
		PkBackendDesc *desc;
		desc = g_new0 (PkBackendDesc, 1);

		/* clang-format off */
		/* connect up exported methods */
		g_module_symbol (handle, "pk_backend_cancel", (gpointer *) &desc->cancel);
		g_module_symbol (handle, "pk_backend_destroy", (gpointer *) &desc->destroy);
		g_module_symbol (handle, "pk_backend_get_filters", (gpointer *) &desc->get_filters);
		g_module_symbol (handle, "pk_backend_get_groups", (gpointer *) &desc->get_groups);
		g_module_symbol (handle, "pk_backend_get_mime_types", (gpointer *) &desc->get_mime_types);
		g_module_symbol (handle, "pk_backend_supports_parallelization", (gpointer *) &desc->supports_parallelization);
		g_module_symbol (handle, "pk_backend_supports_frontend_socket", (gpointer *) &desc->supports_frontend_socket);
		g_module_symbol (handle, "pk_backend_get_roles", (gpointer *) &desc->get_roles);
		g_module_symbol (handle, "pk_backend_get_transaction_flags", (gpointer *) &desc->get_transaction_flags);
		g_module_symbol (handle, "pk_backend_get_provides", (gpointer *) &desc->get_provides);
		g_module_symbol (handle, "pk_backend_initialize", (gpointer *) &desc->initialize);
		g_module_symbol (handle, "pk_backend_start_job", (gpointer *) &desc->job_start);
		g_module_symbol (handle, "pk_backend_stop_job", (gpointer *) &desc->job_stop);
		g_module_symbol (handle, "pk_backend_run_job", (gpointer *) &desc->run_job);
		/* clang-format on */

		if (desc->run_job == NULL || desc->get_roles == NULL) {
			g_free (desc);
			g_module_close (handle);
			g_set_error (
			    error,
			    1,
			    0,
			    "plugin %s must export pk_backend_run_job and pk_backend_get_roles",
			    backend_name);
			return FALSE;
		}

		/* make available */
		backend->desc = desc;
	} else {
		g_module_close (handle);
		g_set_error (error,
			     1,
			     0,
			     "could not find description in plugin %s, not loading",
			     backend_name);
		return FALSE;
	}

	/* a module for spawned backends is useless without a manifest */
	if (manifest == NULL && g_module_symbol (handle, "pk_backend_initialize_manifest", &func)) {
		g_clear_pointer (&backend->desc, g_free);
		g_module_close (handle);
		g_set_error (error,
			     1,
			     0,
			     "module %s can only run backends that have a manifest",
			     backend_name);
		return FALSE;
	}

	/* save the backend name and handle */
	g_free (backend->name);
	backend->name = g_strdup (backend_name);
	backend->handle = handle;

	/* initialize if we can */
	if (manifest != NULL) {
		PkBackendInitializeManifestFunc initialize_manifest = NULL;
		ret = g_module_symbol (handle,
				       "pk_backend_initialize_manifest",
				       (gpointer *) &initialize_manifest);
		if (ret) {
			backend->during_initialize = TRUE;
			ret = initialize_manifest (backend->conf, backend, manifest, error);
			backend->during_initialize = FALSE;
		} else {
			g_set_error (error, 1, 0, "module %s cannot load manifest backends", path);
		}
		if (!ret) {
			g_prefix_error (error, "failed to load spawned backend %s: ", backend_name);
			g_clear_pointer (&backend->desc, g_free);
			g_module_close (handle);
			backend->handle = NULL;
			return FALSE;
		}
	} else if (backend->desc->initialize != NULL) {
		backend->during_initialize = TRUE;
		backend->desc->initialize (backend->conf, backend);
		backend->during_initialize = FALSE;
	}

	/* static string data */
	ret = g_module_symbol (handle, "pk_backend_get_author", (gpointer *) &backend_vfunc);
	if (ret)
		backend->desc->author = backend_vfunc (backend);
	ret = g_module_symbol (handle, "pk_backend_get_description", (gpointer *) &backend_vfunc);
	if (ret)
		backend->desc->description = backend_vfunc (backend);

	backend->loaded = TRUE;
	return TRUE;
}

/**
 * pk_backend_unload:
 *
 * Responsible for finalising the external backend object.
 *
 * Typically this will involve releasing database locks for any other access.
 * This method should only be called from the engine, unless the backend object
 * is used in self-check code, in which case it will have to be done manually.
 **/
gboolean
pk_backend_unload (PkBackend *backend)
{
	g_return_val_if_fail (PK_IS_BACKEND (backend), FALSE);
	g_return_val_if_fail (pk_is_thread_default (), FALSE);

	if (backend->loaded == FALSE) {
		g_debug ("already closed (nonfatal)");
		/* we don't return FALSE here, as the action didn't fail */
		return TRUE;
	}
	if (backend->desc == NULL) {
		g_warning ("not yet loaded backend, try pk_backend_load()");
		return FALSE;
	}
	if (backend->desc->destroy != NULL)
		backend->desc->destroy (backend);
	backend->loaded = FALSE;
	return TRUE;
}

static gboolean
pk_backend_repo_list_changed_cb (gpointer user_data)
{
	PkBackend *backend = PK_BACKEND (user_data);

	g_debug ("emitting repo-list-changed");
	g_signal_emit (backend, signals[SIGNAL_REPO_LIST_CHANGED], 0);
	backend->repo_list_changed_id = 0;
	return FALSE;
}

void
pk_backend_repo_list_changed (PkBackend *backend)
{
	g_return_if_fail (PK_IS_BACKEND (backend));
	g_return_if_fail (backend->loaded);

	/* already scheduled */
	if (backend->repo_list_changed_id != 0)
		return;

	/* idle add */
	backend->repo_list_changed_id = g_idle_add (pk_backend_repo_list_changed_cb, backend);
}
gboolean
pk_backend_updates_changed (PkBackend *backend)
{
	g_return_val_if_fail (PK_IS_BACKEND (backend), FALSE);
	g_return_val_if_fail (pk_is_thread_default (), FALSE);

	g_debug ("emitting updates-changed");
	g_signal_emit (backend, signals[SIGNAL_UPDATES_CHANGED], 0);
	return TRUE;
}

static gboolean
pk_backend_finished_updates_changed_cb (gpointer data)
{
	PkBackend *backend = PK_BACKEND (data);
	pk_backend_updates_changed (backend);
	backend->updates_changed_id = 0;
	return FALSE;
}

gboolean
pk_backend_updates_changed_delay (PkBackend *backend, guint timeout)
{
	g_return_val_if_fail (PK_IS_BACKEND (backend), FALSE);

	/* check if we did this more than once */
	if (backend->updates_changed_id != 0)
		return FALSE;

	/* schedule */
	backend->updates_changed_id = g_timeout_add (timeout,
						     pk_backend_finished_updates_changed_cb,
						     backend);
	g_source_set_name_by_id (backend->updates_changed_id, "[PkBackend] updates-changed");
	return TRUE;
}

static gboolean
pk_backend_installed_db_changed_cb (gpointer user_data)
{
	PkBackend *backend = PK_BACKEND (user_data);
	g_autoptr(GError) error = NULL;

	if (!backend->transaction_in_progress) {
		g_debug ("invalidating offline updates");
		if (!pk_offline_invalidate_all (&error))
			g_warning ("failed to invalidate: %s", error->message);
	}
	backend->installed_db_changed_id = 0;
	g_debug ("emitting installed-changed");
	g_signal_emit (backend, signals[SIGNAL_INSTALLED_CHANGED], 0);
	return FALSE;
}

/**
 * pk_backend_installed_db_changed:
 *
 * This method signals PackageKit to drop any internal caches that should be
 * invalidated when something external changes the package database, e.g. a
 * native command line package management tool.
 *
 * Typically, a backend would set up a file monitor and call this method when
 * the package database file has changed. To avoid invalidating caches for
 * transactions done by PackageKit itself, a backend would call
 * pk_backend_transaction_inhibit_start() before each transaction and
 * pk_backend_transaction_inhibit_end() after the transaction has finished.
 *
 * This function can be called on any thread.
 **/
void
pk_backend_installed_db_changed (PkBackend *backend)
{
	g_return_if_fail (PK_IS_BACKEND (backend));
	g_return_if_fail (backend->loaded);

	/* already scheduled */
	if (backend->installed_db_changed_id != 0)
		return;

	/* idle add */
	backend->installed_db_changed_id = g_idle_add (pk_backend_installed_db_changed_cb, backend);
}

static gboolean
pk_backend_invalidate_offline_cb (gpointer user_data)
{
	g_autoptr(GError) error = NULL;

	g_debug ("backend dropped the scheduled offline update/upgrade");
	if (!pk_offline_invalidate_all (&error))
		g_warning ("failed to invalidate: %s", error->message);
	return G_SOURCE_REMOVE;
}

/**
 * pk_backend_invalidate_offline:
 * @backend: a #PkBackend
 *
 * Call this method when the update or the system upgrade that is scheduled to be
 * applied offline can not be used anymore.
 *
 * PackageKit itself unschedules it as soon as installed packages or repositories
 * have been changed. It does not do so when the package cache was refreshed, as
 * only the backend knows whether there is any new data. Every backend should call
 * this method if refreshing the cache has made the scheduled update outdated.
 *
 * If this is called while a job downloads something to schedule it, only what was
 * scheduled before is dropped.
 *
 * This function can be called on any thread.
 **/
void
pk_backend_invalidate_offline (PkBackend *backend)
{
	g_return_if_fail (PK_IS_BACKEND (backend));

	g_idle_add (pk_backend_invalidate_offline_cb, NULL);
}

/**
 * pk_backend_transaction_inhibit_start:
 *
 * Call this method before each transaction that touches the installed package
 * database.
 **/
void
pk_backend_transaction_inhibit_start (PkBackend *backend)
{
	backend->transaction_in_progress = TRUE;
}

static gboolean
transaction_inhibit_end_idle (gpointer user_data)
{
	PkBackend *backend = user_data;

	backend->transaction_in_progress = FALSE;
	backend->transaction_inhibit_end_idle_id = 0;

	return G_SOURCE_REMOVE;
}

/**
 * pk_backend_transaction_inhibit_end:
 *
 * Call this method after each transaction that touches the installed package
 * database.
 **/
void
pk_backend_transaction_inhibit_end (PkBackend *backend)
{
	if (backend->transaction_inhibit_end_idle_id > 0)
		g_source_remove (backend->transaction_inhibit_end_idle_id);

	/* delay for 3 seconds in order to cover the 2 second rate limit
           timeout used by the gio file monitor */
	backend->transaction_inhibit_end_idle_id = g_timeout_add_seconds (
	    3,
	    transaction_inhibit_end_idle,
	    backend);
}

gboolean
pk_backend_is_transaction_inhibited (PkBackend *backend)
{
	return backend->transaction_in_progress;
}

/**
 * pk_backend_start_job:
 *
 * This is called just before the threaded transaction method, and in
 * the newly created thread context. e.g.
 *
 * >>> desc->job_start(backend)
 *     (locked backend)
 * >>> desc->backend_method_we_want_to_run(backend)
 * <<< ::Package(PK_INFO_ENUM_INSTALLING,"hal;0.1.1;i386;fedora;","Hardware Stuff")
 * >>> desc->job_stop(backend)
 *     (unlocked backend)
 * <<< ::Finished()
 *
 * or in the case of backend_method_we_want_to_run() failure:
 * >>> desc->job_start(backend)
 *     (locked backend)
 * >>> desc->backend_method_we_want_to_run(backend)
 * <<< ::ErrorCode(PK_ERROR_ENUM_FAILED_TO_FIND,"no package")
 * >>> desc->job_stop(backend)
 *     (unlocked backend)
 * <<< ::Finished()
 *
 * or in the case of job_start() failure:
 * >>> desc->job_start(backend)
 *     (failed to lock backend)
 * <<< ::ErrorCode(PK_ERROR_ENUM_FAILED_TO_LOCK,"no pid file")
 * >>> desc->job_stop(backend)
 * <<< ::Finished()
 *
 * It is *not* called for non-threaded backends, as multiple processes
 * would be inherently racy.
 */
void
pk_backend_start_job (PkBackend *backend, PkBackendJob *job)
{
	g_return_if_fail (PK_IS_BACKEND (backend));
	g_return_if_fail (pk_is_thread_default ());

	/* common stuff */
	pk_backend_job_set_backend (job, backend);

	if (pk_backend_job_get_started (job)) {
		g_warning ("trying to start an already started job again");
		return;
	}

	pk_backend_job_set_started (job, TRUE);

	/* optional */
	if (backend->desc->job_start != NULL)
		backend->desc->job_start (backend, job);
}

/**
 * pk_backend_stop_job:
 *
 * Always run for each transaction, *even* when the job_start()
 * vfunc fails.
 *
 * This method has no return value as the ErrorCode should have already
 * been set.
 */
void
pk_backend_stop_job (PkBackend *backend, PkBackendJob *job)
{
	g_return_if_fail (PK_IS_BACKEND (backend));
	g_return_if_fail (pk_is_thread_default ());

	if (!pk_backend_job_get_started (job)) {
		g_warning ("trying to stop job, but never started it before");
		return;
	}

	pk_backend_job_set_started (job, FALSE);

	/* optional */
	if (backend->desc->job_stop != NULL)
		backend->desc->job_stop (backend, job);
}

const gchar *
pk_backend_bool_to_string (gboolean value)
{
	if (value)
		return "yes";
	return "no";
}

/**
 * pk_backend_repo_spec_new:
 * @params: the parameters of a %PK_ROLE_ENUM_REPO_INSTALL job
 *
 * Unpacks the `(tsa{sv}a{sv})` parameters of a job that adds a repository.
 *
 * The daemon has checked all of it already: the ID is a reverse-DNS name,
 * the URL is a plain https URL, and no string in the options contains
 * whitespace, a comma, a quote or a control character. A backend still has
 * to validate the keys with the tools of its package manager, and has to
 * ignore options it does not know.
 *
 * Returns: (transfer full): the description of the repository, to be
 *	    freed with pk_backend_repo_spec_free()
 **/
PkBackendRepoSpec *
pk_backend_repo_spec_new (GVariant *params)
{
	PkBackendRepoSpec *spec;
	g_autoptr(GVariant) repo = NULL;
	g_autoptr(GVariantIter) keys = NULL;
	const gchar *kind;
	const gchar *data;

	g_return_val_if_fail (params != NULL, NULL);
	g_return_val_if_fail (g_variant_is_of_type (params, G_VARIANT_TYPE ("(tsa{sv}a{sv})")),
			      NULL);

	spec = g_new0 (PkBackendRepoSpec, 1);
	spec->keys = g_ptr_array_new_with_free_func (g_free);
	g_variant_get (params,
		       "(t&s@a{sv}@a{sv})",
		       &spec->transaction_flags,
		       &spec->id,
		       &repo,
		       &spec->options);

	/* the strings stay owned by @params, which holds the dictionary alive */
	g_variant_lookup (repo, "name", "&s", &spec->name);
	g_variant_lookup (repo, "vendor", "&s", &spec->vendor);
	g_variant_lookup (repo, "url", "&s", &spec->url);
	if (g_variant_lookup (repo, "keys", "a(ss)", &keys)) {
		while (g_variant_iter_next (keys, "(&s&s)", &kind, &data)) {
			PkBackendRepoKey *key = g_new0 (PkBackendRepoKey, 1);

			key->kind = kind;
			key->data = data;
			g_ptr_array_add (spec->keys, key);
		}
	}
	return spec;
}

/**
 * pk_backend_repo_spec_free:
 * @spec: (nullable): the description of a repository
 *
 * Frees the result of pk_backend_repo_spec_new().
 **/
void
pk_backend_repo_spec_free (PkBackendRepoSpec *spec)
{
	if (spec == NULL)
		return;
	g_ptr_array_unref (spec->keys);
	g_clear_pointer (&spec->options, g_variant_unref);
	g_free (spec);
}

/**
 * pk_backend_repo_install:
 * @backend: the backend
 * @job: the job to run
 * @transaction_flags: the flags of the transaction
 * @repo_id: the ID to register the repository under
 * @repo: an `a{sv}` with the `name`, `vendor` and `url` of the repository
 *	[`s`] and its `keys` as pairs of kind and data [`a(ss)`]
 * @options: an `a{sv}` with the settings that are specific to the backend
 *
 * Asks the backend to add a repository and to refresh it. The backend must
 * not replace anything: if a repository with the same ID or location
 * exists, the job fails with %PK_ERROR_ENUM_REPO_ALREADY_EXISTS.
 *
 * If the metadata of the new repository was fetched and then rejected, for
 * instance since its signature does not match the keys, the backend removes
 * the repository again. If the refresh fails for a reason that may go away,
 * like a network problem, the repository stays and the job fails with
 * %PK_ERROR_ENUM_REPO_INSTALL_REFRESH_FAILED. After any other error the
 * system is as it was before.
 **/
void
pk_backend_repo_install (PkBackend *backend,
			 PkBackendJob *job,
			 PkBitfield transaction_flags,
			 const gchar *repo_id,
			 GVariant *repo,
			 GVariant *options)
{
	g_return_if_fail (PK_IS_BACKEND (backend));
	g_return_if_fail (pk_is_thread_default ());
	g_return_if_fail (repo_id != NULL);

	/* final pre-flight checks */
	g_assert (pk_backend_job_get_vfunc_enabled (job, PK_BACKEND_SIGNAL_FINISHED));

	pk_backend_job_set_role (job, PK_ROLE_ENUM_REPO_INSTALL);
	pk_backend_job_set_transaction_flags (job, transaction_flags);
	pk_backend_job_set_parameters (
	    job,
	    g_variant_new ("(ts@a{sv}@a{sv})", transaction_flags, repo_id, repo, options));
	backend->desc->run_job (backend, job);
}

/**
 * pk_backend_convert_uri:
 *
 * Our proxy variable is typically 'username:password@server:port'
 * but http_proxy expects 'http://username:password@server:port/'
 **/
gchar *
pk_backend_convert_uri (const gchar *proxy)
{
	GString *string;
	string = g_string_new (proxy);

	/* if we didn't specify a prefix, add a default one */
	if (!g_str_has_prefix (proxy, "http://") && !g_str_has_prefix (proxy, "https://") &&
	    !g_str_has_prefix (proxy, "ftp://")) {
		g_string_prepend (string, "http://");
	}

	/* if we didn't specify a trailing slash, add one */
	if (!g_str_has_suffix (proxy, "/"))
		g_string_append_c (string, '/');

	return g_string_free (string, FALSE);
}

gchar *
pk_backend_convert_uri_socks (const gchar *proxy)
{
	GString *string;
	string = g_string_new (proxy);

	/* if we didn't specify a prefix, add a default one */
	if (!g_str_has_prefix (proxy, "socks://")) {
		g_string_prepend (string, "socks://");
	}

	/* if we didn't specify a trailing slash, add one */
	if (!g_str_has_suffix (proxy, "/"))
		g_string_append_c (string, '/');

	return g_string_free (string, FALSE);
}

const gchar *
pk_backend_get_name (PkBackend *backend)
{
	g_return_val_if_fail (PK_IS_BACKEND (backend), NULL);
	g_return_val_if_fail (backend->loaded, NULL);
	g_return_val_if_fail (pk_is_thread_default (), NULL);
	return backend->name;
}

const gchar *
pk_backend_get_description (PkBackend *backend)
{
	g_return_val_if_fail (PK_IS_BACKEND (backend), NULL);
	g_return_val_if_fail (backend->desc != NULL, NULL);
	g_return_val_if_fail (backend->loaded, NULL);
	g_return_val_if_fail (pk_is_thread_default (), NULL);
	return backend->desc->description;
}

const gchar *
pk_backend_get_author (PkBackend *backend)
{
	g_return_val_if_fail (PK_IS_BACKEND (backend), NULL);
	g_return_val_if_fail (backend->desc != NULL, NULL);
	g_return_val_if_fail (backend->loaded, NULL);
	g_return_val_if_fail (pk_is_thread_default (), NULL);
	return backend->desc->author;
}

void
pk_backend_accept_eula (PkBackend *backend, const gchar *eula_id)
{
	gpointer present;
	g_autoptr(GMutexLocker) locker = NULL;

	locker = g_mutex_locker_new (&backend->eulas_mutex);

	g_return_if_fail (PK_IS_BACKEND (backend));
	g_return_if_fail (eula_id != NULL);

	present = g_hash_table_lookup (backend->eulas, eula_id);
	if (present != NULL) {
		g_debug ("already added %s to accepted list", eula_id);
		return;
	}
	g_hash_table_insert (backend->eulas, g_strdup (eula_id), GINT_TO_POINTER (1));
}

gboolean
pk_backend_is_eula_valid (PkBackend *backend, const gchar *eula_id)
{
	gpointer present;
	g_autoptr(GMutexLocker) locker = NULL;

	locker = g_mutex_locker_new (&backend->eulas_mutex);

	g_return_val_if_fail (PK_IS_BACKEND (backend), FALSE);
	g_return_val_if_fail (eula_id != NULL, FALSE);

	present = g_hash_table_lookup (backend->eulas, eula_id);
	if (present != NULL)
		return TRUE;
	return FALSE;
}

gchar *
pk_backend_get_accepted_eula_string (PkBackend *backend)
{
	GString *string;
	GList *l;
	g_autoptr(GList) keys = NULL;
	g_autoptr(GMutexLocker) locker = NULL;

	locker = g_mutex_locker_new (&backend->eulas_mutex);

	g_return_val_if_fail (PK_IS_BACKEND (backend), FALSE);

	/* optimise for the common case */
	if (g_hash_table_size (backend->eulas) == 0)
		return NULL;

	/* create a string of the accepted EULAs */
	string = g_string_new ("");
	keys = g_hash_table_get_keys (backend->eulas);
	for (l = keys; l != NULL; l = l->next)
		g_string_append_printf (string, "%s;", (const gchar *) l->data);

	/* remove the trailing ';' */
	g_string_set_size (string, string->len - 1);
	return g_string_free (string, FALSE);
}

gpointer
pk_backend_get_user_data (PkBackend *backend)
{
	g_return_val_if_fail (PK_IS_BACKEND (backend), NULL);
	return backend->user_data;
}

void
pk_backend_set_user_data (PkBackend *backend, gpointer user_data)
{
	g_return_if_fail (PK_IS_BACKEND (backend));
	backend->user_data = user_data;
}

static void
pk_backend_file_monitor_changed_cb (GFileMonitor *monitor,
				    GFile *file,
				    GFile *other_file,
				    GFileMonitorEvent event_type,
				    PkBackend *backend)
{
	g_return_if_fail (PK_IS_BACKEND (backend));
	g_debug ("config file changed");
	backend->file_changed_func (backend, backend->file_changed_data);
}

gboolean
pk_backend_watch_file (PkBackend *backend,
		       const gchar *filename,
		       PkBackendFileChanged func,
		       gpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GFile) file = NULL;

	g_return_val_if_fail (PK_IS_BACKEND (backend), FALSE);
	g_return_val_if_fail (filename != NULL, FALSE);
	g_return_val_if_fail (func != NULL, FALSE);
	g_return_val_if_fail (pk_is_thread_default (), FALSE);

	if (backend->file_changed_func != NULL) {
		g_warning ("already set");
		return FALSE;
	}

	/* monitor config files for changes */
	file = g_file_new_for_path (filename);
	backend->monitor = g_file_monitor_file (file, G_FILE_MONITOR_NONE, NULL, &error);
	if (backend->monitor == NULL) {
		g_warning ("Failed to set watch on %s: %s", filename, error->message);
		return FALSE;
	}

	/* success */
	g_signal_connect (backend->monitor,
			  "changed",
			  G_CALLBACK (pk_backend_file_monitor_changed_cb),
			  backend);
	backend->file_changed_func = func;
	backend->file_changed_data = data;
	return TRUE;
}

static void
pk_backend_finalize (GObject *object)
{
	PkBackend *backend;
	g_return_if_fail (PK_IS_BACKEND (object));
	backend = PK_BACKEND (object);

	g_free (backend->name);

	g_key_file_unref (backend->conf);
	g_hash_table_destroy (backend->eulas);

	g_mutex_clear (&backend->eulas_mutex);
	g_mutex_clear (&backend->thread_hash_mutex);
	g_hash_table_unref (backend->thread_hash);
	g_free (backend->desc);

	if (backend->monitor != NULL)
		g_object_unref (backend->monitor);
	if (backend->transaction_inhibit_end_idle_id > 0)
		g_source_remove (backend->transaction_inhibit_end_idle_id);
	if (backend->updates_changed_id != 0)
		g_source_remove (backend->updates_changed_id);
	if (backend->handle != NULL)
		g_module_close (backend->handle);

	G_OBJECT_CLASS (pk_backend_parent_class)->finalize (object);
}

static void
pk_backend_class_init (PkBackendClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);
	object_class->finalize = pk_backend_finalize;

	signals[SIGNAL_INSTALLED_CHANGED] = g_signal_new ("installed-changed",
							  G_TYPE_FROM_CLASS (object_class),
							  G_SIGNAL_RUN_LAST,
							  0,
							  NULL,
							  NULL,
							  g_cclosure_marshal_VOID__VOID,
							  G_TYPE_NONE,
							  0);
	signals[SIGNAL_REPO_LIST_CHANGED] = g_signal_new ("repo-list-changed",
							  G_TYPE_FROM_CLASS (object_class),
							  G_SIGNAL_RUN_LAST,
							  0,
							  NULL,
							  NULL,
							  g_cclosure_marshal_VOID__VOID,
							  G_TYPE_NONE,
							  0);
	signals[SIGNAL_UPDATES_CHANGED] = g_signal_new ("updates-changed",
							G_TYPE_FROM_CLASS (object_class),
							G_SIGNAL_RUN_LAST,
							0,
							NULL,
							NULL,
							g_cclosure_marshal_VOID__VOID,
							G_TYPE_NONE,
							0);
}

void
pk_backend_cancel (PkBackend *backend, PkBackendJob *job)
{
	GCancellable *cancellable;
	g_return_if_fail (PK_IS_BACKEND (backend));
	g_return_if_fail (PK_IS_BACKEND_JOB (job));
	g_return_if_fail (pk_is_thread_default ());

	/* cancel */
	cancellable = pk_backend_job_get_cancellable (job);
	if (g_cancellable_is_cancelled (cancellable))
		return;
	g_cancellable_cancel (cancellable);

	/* call into the backend, if it wants to know */
	if (backend->desc->cancel != NULL)
		backend->desc->cancel (backend, job);
}

void
pk_backend_download_packages (PkBackend *backend,
			      PkBackendJob *job,
			      gchar **package_ids,
			      const gchar *directory)
{
	g_return_if_fail (PK_IS_BACKEND (backend));
	g_return_if_fail (pk_is_thread_default ());

	/* final pre-flight checks */
	g_assert (pk_backend_job_get_vfunc_enabled (job, PK_BACKEND_SIGNAL_FINISHED));

	pk_backend_job_set_role (job, PK_ROLE_ENUM_DOWNLOAD_PACKAGES);
	pk_backend_job_set_parameters (job, g_variant_new ("(^ass)", package_ids, directory));
	backend->desc->run_job (backend, job);
}

void
pk_backend_get_dependencies (PkBackend *backend,
			     PkBackendJob *job,
			     PkBitfield filters,
			     gchar **package_ids,
			     gboolean recursive)
{
	g_return_if_fail (PK_IS_BACKEND (backend));
	g_return_if_fail (pk_is_thread_default ());

	/* final pre-flight checks */
	g_assert (pk_backend_job_get_vfunc_enabled (job, PK_BACKEND_SIGNAL_FINISHED));

	pk_backend_job_set_role (job, PK_ROLE_ENUM_GET_DEPENDENCIES);
	pk_backend_job_set_parameters (job,
				       g_variant_new ("(t^asb)", filters, package_ids, recursive));
	backend->desc->run_job (backend, job);
}

void
pk_backend_get_details (PkBackend *backend, PkBackendJob *job, gchar **package_ids)
{
	g_return_if_fail (PK_IS_BACKEND (backend));
	g_return_if_fail (pk_is_thread_default ());

	/* final pre-flight checks */
	g_assert (pk_backend_job_get_vfunc_enabled (job, PK_BACKEND_SIGNAL_FINISHED));

	pk_backend_job_set_role (job, PK_ROLE_ENUM_GET_DETAILS);
	pk_backend_job_set_parameters (job, g_variant_new ("(^as)", package_ids));
	backend->desc->run_job (backend, job);
}

void
pk_backend_get_details_local (PkBackend *backend, PkBackendJob *job, GUnixFDList *fds)
{
	g_return_if_fail (PK_IS_BACKEND (backend));
	g_return_if_fail (pk_is_thread_default ());

	/* final pre-flight checks */
	g_assert (pk_backend_job_get_vfunc_enabled (job, PK_BACKEND_SIGNAL_FINISHED));

	pk_backend_job_set_role (job, PK_ROLE_ENUM_GET_DETAILS_LOCAL);
	pk_backend_job_set_file_fds (job, fds);
	pk_backend_job_set_parameters (job,
				       g_variant_new ("(@ah)", pk_unix_fd_list_get_handles (fds)));
	backend->desc->run_job (backend, job);
}

void
pk_backend_get_files_local (PkBackend *backend, PkBackendJob *job, GUnixFDList *fds)
{
	g_return_if_fail (PK_IS_BACKEND (backend));
	g_return_if_fail (pk_is_thread_default ());

	/* final pre-flight checks */
	g_assert (pk_backend_job_get_vfunc_enabled (job, PK_BACKEND_SIGNAL_FINISHED));

	pk_backend_job_set_role (job, PK_ROLE_ENUM_GET_FILES_LOCAL);
	pk_backend_job_set_file_fds (job, fds);
	pk_backend_job_set_parameters (job,
				       g_variant_new ("(@ah)", pk_unix_fd_list_get_handles (fds)));
	backend->desc->run_job (backend, job);
}

void
pk_backend_get_system_upgrades (PkBackend *backend, PkBackendJob *job)
{
	g_return_if_fail (PK_IS_BACKEND (backend));
	g_return_if_fail (pk_is_thread_default ());

	/* final pre-flight checks */
	g_assert (pk_backend_job_get_vfunc_enabled (job, PK_BACKEND_SIGNAL_FINISHED));

	pk_backend_job_set_role (job, PK_ROLE_ENUM_GET_SYSTEM_UPGRADES);
	backend->desc->run_job (backend, job);
}

void
pk_backend_get_files (PkBackend *backend, PkBackendJob *job, gchar **package_ids)
{
	g_return_if_fail (PK_IS_BACKEND (backend));
	g_return_if_fail (pk_is_thread_default ());

	/* final pre-flight checks */
	g_assert (pk_backend_job_get_vfunc_enabled (job, PK_BACKEND_SIGNAL_FINISHED));

	pk_backend_job_set_role (job, PK_ROLE_ENUM_GET_FILES);
	pk_backend_job_set_parameters (job, g_variant_new ("(^as)", package_ids));
	backend->desc->run_job (backend, job);
}

void
pk_backend_get_dependents (PkBackend *backend,
			   PkBackendJob *job,
			   PkBitfield filters,
			   gchar **package_ids,
			   gboolean recursive)
{
	g_return_if_fail (PK_IS_BACKEND (backend));
	g_return_if_fail (pk_is_thread_default ());

	/* final pre-flight checks */
	g_assert (pk_backend_job_get_vfunc_enabled (job, PK_BACKEND_SIGNAL_FINISHED));

	pk_backend_job_set_role (job, PK_ROLE_ENUM_GET_DEPENDENTS);
	pk_backend_job_set_parameters (job,
				       g_variant_new ("(t^asb)", filters, package_ids, recursive));
	backend->desc->run_job (backend, job);
}

void
pk_backend_get_update_detail (PkBackend *backend, PkBackendJob *job, gchar **package_ids)
{
	g_return_if_fail (PK_IS_BACKEND (backend));
	g_return_if_fail (pk_is_thread_default ());

	/* final pre-flight checks */
	g_assert (pk_backend_job_get_vfunc_enabled (job, PK_BACKEND_SIGNAL_FINISHED));

	pk_backend_job_set_role (job, PK_ROLE_ENUM_GET_UPDATE_DETAIL);
	pk_backend_job_set_parameters (job, g_variant_new ("(^as)", package_ids));
	backend->desc->run_job (backend, job);
}

void
pk_backend_get_updates (PkBackend *backend, PkBackendJob *job, PkBitfield filters)
{
	g_return_if_fail (PK_IS_BACKEND (backend));
	g_return_if_fail (pk_is_thread_default ());

	/* final pre-flight checks */
	g_assert (pk_backend_job_get_vfunc_enabled (job, PK_BACKEND_SIGNAL_FINISHED));

	pk_backend_job_set_role (job, PK_ROLE_ENUM_GET_UPDATES);
	pk_backend_job_set_parameters (job, g_variant_new ("(t)", filters));
	backend->desc->run_job (backend, job);
}

void
pk_backend_install_packages (PkBackend *backend,
			     PkBackendJob *job,
			     PkBitfield transaction_flags,
			     gchar **package_ids)
{
	g_return_if_fail (PK_IS_BACKEND (backend));
	g_return_if_fail (pk_is_thread_default ());

	/* final pre-flight checks */
	g_assert (pk_backend_job_get_vfunc_enabled (job, PK_BACKEND_SIGNAL_FINISHED));

	pk_backend_job_set_role (job, PK_ROLE_ENUM_INSTALL_PACKAGES);
	pk_backend_job_set_transaction_flags (job, transaction_flags);
	pk_backend_job_set_parameters (job,
				       g_variant_new ("(t^as)", transaction_flags, package_ids));
	backend->desc->run_job (backend, job);
}

void
pk_backend_trust_signing_key (PkBackend *backend,
			      PkBackendJob *job,
			      const gchar *key_id,
			      const gchar *repo_id)
{
	g_return_if_fail (PK_IS_BACKEND (backend));
	g_return_if_fail (pk_is_thread_default ());

	/* final pre-flight checks */
	g_assert (pk_backend_job_get_vfunc_enabled (job, PK_BACKEND_SIGNAL_FINISHED));

	pk_backend_job_set_role (job, PK_ROLE_ENUM_TRUST_SIGNING_KEY);
	pk_backend_job_set_parameters (job, g_variant_new ("(sms)", key_id, repo_id));
	backend->desc->run_job (backend, job);
}

void
pk_backend_install_files (PkBackend *backend,
			  PkBackendJob *job,
			  PkBitfield transaction_flags,
			  GUnixFDList *fds)
{
	g_return_if_fail (PK_IS_BACKEND (backend));
	g_return_if_fail (pk_is_thread_default ());

	/* final pre-flight checks */
	g_assert (pk_backend_job_get_vfunc_enabled (job, PK_BACKEND_SIGNAL_FINISHED));

	pk_backend_job_set_role (job, PK_ROLE_ENUM_INSTALL_FILES);
	pk_backend_job_set_transaction_flags (job, transaction_flags);
	pk_backend_job_set_file_fds (job, fds);
	pk_backend_job_set_parameters (
	    job,
	    g_variant_new ("(t@ah)", transaction_flags, pk_unix_fd_list_get_handles (fds)));
	backend->desc->run_job (backend, job);
}

void
pk_backend_refresh_cache (PkBackend *backend, PkBackendJob *job, gboolean force)
{
	g_return_if_fail (PK_IS_BACKEND (backend));
	g_return_if_fail (pk_is_thread_default ());

	/* final pre-flight checks */
	g_assert (pk_backend_job_get_vfunc_enabled (job, PK_BACKEND_SIGNAL_FINISHED));

	pk_backend_job_set_role (job, PK_ROLE_ENUM_REFRESH_CACHE);
	pk_backend_job_set_parameters (job, g_variant_new ("(b)", force));
	backend->desc->run_job (backend, job);
}

void
pk_backend_remove_packages (PkBackend *backend,
			    PkBackendJob *job,
			    PkBitfield transaction_flags,
			    gchar **package_ids)
{
	g_return_if_fail (PK_IS_BACKEND (backend));
	g_return_if_fail (pk_is_thread_default ());

	/* final pre-flight checks */
	g_assert (pk_backend_job_get_vfunc_enabled (job, PK_BACKEND_SIGNAL_FINISHED));

	pk_backend_job_set_role (job, PK_ROLE_ENUM_REMOVE_PACKAGES);
	pk_backend_job_set_transaction_flags (job, transaction_flags);
	pk_backend_job_set_parameters (job,
				       g_variant_new ("(t^as)", transaction_flags, package_ids));
	backend->desc->run_job (backend, job);
}

void
pk_backend_resolve (PkBackend *backend, PkBackendJob *job, PkBitfield filters, gchar **package_ids)
{
	g_return_if_fail (PK_IS_BACKEND (backend));
	g_return_if_fail (pk_is_thread_default ());

	/* final pre-flight checks */
	g_assert (pk_backend_job_get_vfunc_enabled (job, PK_BACKEND_SIGNAL_FINISHED));

	pk_backend_job_set_role (job, PK_ROLE_ENUM_RESOLVE);
	pk_backend_job_set_parameters (job, g_variant_new ("(t^as)", filters, package_ids));
	backend->desc->run_job (backend, job);
}

void
pk_backend_search_details (PkBackend *backend,
			   PkBackendJob *job,
			   PkBitfield filters,
			   gchar **values)
{
	g_return_if_fail (PK_IS_BACKEND (backend));
	g_return_if_fail (pk_is_thread_default ());

	/* final pre-flight checks */
	g_assert (pk_backend_job_get_vfunc_enabled (job, PK_BACKEND_SIGNAL_FINISHED));

	pk_backend_job_set_role (job, PK_ROLE_ENUM_SEARCH_DETAILS);
	pk_backend_job_set_parameters (job, g_variant_new ("(t^as)", filters, values));
	backend->desc->run_job (backend, job);
}

void
pk_backend_search_files (PkBackend *backend, PkBackendJob *job, PkBitfield filters, gchar **values)
{
	g_return_if_fail (PK_IS_BACKEND (backend));
	g_return_if_fail (pk_is_thread_default ());

	/* final pre-flight checks */
	g_assert (pk_backend_job_get_vfunc_enabled (job, PK_BACKEND_SIGNAL_FINISHED));

	pk_backend_job_set_role (job, PK_ROLE_ENUM_SEARCH_FILE);
	pk_backend_job_set_parameters (job, g_variant_new ("(t^as)", filters, values));
	backend->desc->run_job (backend, job);
}

void
pk_backend_search_groups (PkBackend *backend, PkBackendJob *job, PkBitfield filters, gchar **values)
{
	g_return_if_fail (PK_IS_BACKEND (backend));
	g_return_if_fail (pk_is_thread_default ());

	/* final pre-flight checks */
	g_assert (pk_backend_job_get_vfunc_enabled (job, PK_BACKEND_SIGNAL_FINISHED));

	pk_backend_job_set_role (job, PK_ROLE_ENUM_SEARCH_GROUP);
	pk_backend_job_set_parameters (job, g_variant_new ("(t^as)", filters, values));
	backend->desc->run_job (backend, job);
}

void
pk_backend_search_names (PkBackend *backend, PkBackendJob *job, PkBitfield filters, gchar **values)
{
	g_return_if_fail (PK_IS_BACKEND (backend));
	g_return_if_fail (pk_is_thread_default ());

	/* final pre-flight checks */
	g_assert (pk_backend_job_get_vfunc_enabled (job, PK_BACKEND_SIGNAL_FINISHED));

	pk_backend_job_set_role (job, PK_ROLE_ENUM_SEARCH_NAME);
	pk_backend_job_set_parameters (job, g_variant_new ("(t^as)", filters, values));
	backend->desc->run_job (backend, job);
}

void
pk_backend_update_packages (PkBackend *backend,
			    PkBackendJob *job,
			    PkBitfield transaction_flags,
			    gchar **package_ids)
{
	g_return_if_fail (PK_IS_BACKEND (backend));
	g_return_if_fail (pk_is_thread_default ());

	/* final pre-flight checks */
	g_assert (pk_backend_job_get_vfunc_enabled (job, PK_BACKEND_SIGNAL_FINISHED));

	pk_backend_job_set_role (job, PK_ROLE_ENUM_UPDATE_PACKAGES);
	pk_backend_job_set_transaction_flags (job, transaction_flags);
	pk_backend_job_set_parameters (job,
				       g_variant_new ("(t^as)", transaction_flags, package_ids));
	backend->desc->run_job (backend, job);
}

void
pk_backend_get_repo_list (PkBackend *backend, PkBackendJob *job, PkBitfield filters)
{
	g_return_if_fail (PK_IS_BACKEND (backend));
	g_return_if_fail (pk_is_thread_default ());

	/* final pre-flight checks */
	g_assert (pk_backend_job_get_vfunc_enabled (job, PK_BACKEND_SIGNAL_FINISHED));

	pk_backend_job_set_role (job, PK_ROLE_ENUM_GET_REPO_LIST);
	pk_backend_job_set_parameters (job, g_variant_new ("(t)", filters));
	backend->desc->run_job (backend, job);
}

void
pk_backend_repo_enable (PkBackend *backend,
			PkBackendJob *job,
			const gchar *repo_id,
			gboolean enabled)
{
	g_return_if_fail (PK_IS_BACKEND (backend));
	g_return_if_fail (pk_is_thread_default ());

	/* final pre-flight checks */
	g_assert (pk_backend_job_get_vfunc_enabled (job, PK_BACKEND_SIGNAL_FINISHED));

	pk_backend_job_set_role (job, PK_ROLE_ENUM_REPO_ENABLE);
	pk_backend_job_set_parameters (job, g_variant_new ("(sb)", repo_id, enabled));
	backend->desc->run_job (backend, job);
}

void
pk_backend_repo_set_data (PkBackend *backend,
			  PkBackendJob *job,
			  const gchar *repo_id,
			  const gchar *parameter,
			  const gchar *value)
{
	g_return_if_fail (PK_IS_BACKEND (backend));
	g_return_if_fail (pk_is_thread_default ());

	/* final pre-flight checks */
	g_assert (pk_backend_job_get_vfunc_enabled (job, PK_BACKEND_SIGNAL_FINISHED));

	pk_backend_job_set_role (job, PK_ROLE_ENUM_REPO_SET_DATA);
	pk_backend_job_set_parameters (job, g_variant_new ("(sss)", repo_id, parameter, value));
	backend->desc->run_job (backend, job);
}

void
pk_backend_repo_remove (PkBackend *backend,
			PkBackendJob *job,
			PkBitfield transaction_flags,
			const gchar *repo_id,
			gboolean autoremove)
{
	g_return_if_fail (PK_IS_BACKEND (backend));
	g_return_if_fail (pk_is_thread_default ());

	/* final pre-flight checks */
	g_assert (pk_backend_job_get_vfunc_enabled (job, PK_BACKEND_SIGNAL_FINISHED));

	pk_backend_job_set_role (job, PK_ROLE_ENUM_REPO_REMOVE);
	pk_backend_job_set_transaction_flags (job, transaction_flags);
	pk_backend_job_set_parameters (
	    job,
	    g_variant_new ("(tsb)", transaction_flags, repo_id, autoremove));
	backend->desc->run_job (backend, job);
}

void
pk_backend_what_provides (PkBackend *backend, PkBackendJob *job, PkBitfield filters, gchar **values)
{
	g_return_if_fail (PK_IS_BACKEND (backend));
	g_return_if_fail (pk_is_thread_default ());

	/* final pre-flight checks */
	g_assert (pk_backend_job_get_vfunc_enabled (job, PK_BACKEND_SIGNAL_FINISHED));

	pk_backend_job_set_role (job, PK_ROLE_ENUM_WHAT_PROVIDES);
	pk_backend_job_set_parameters (job, g_variant_new ("(t^as)", filters, values));
	backend->desc->run_job (backend, job);
}

void
pk_backend_get_packages (PkBackend *backend, PkBackendJob *job, PkBitfield filters)
{
	g_return_if_fail (PK_IS_BACKEND (backend));
	g_return_if_fail (pk_is_thread_default ());

	/* final pre-flight checks */
	g_assert (pk_backend_job_get_vfunc_enabled (job, PK_BACKEND_SIGNAL_FINISHED));

	pk_backend_job_set_role (job, PK_ROLE_ENUM_GET_PACKAGES);
	pk_backend_job_set_parameters (job, g_variant_new ("(t)", filters));
	backend->desc->run_job (backend, job);
}

void
pk_backend_upgrade_system (PkBackend *backend,
			   PkBackendJob *job,
			   PkBitfield transaction_flags,
			   const gchar *upgrade_id)
{
	g_return_if_fail (PK_IS_BACKEND (backend));

	/* final pre-flight checks */
	g_assert (pk_backend_job_get_vfunc_enabled (job, PK_BACKEND_SIGNAL_FINISHED));

	pk_backend_job_set_role (job, PK_ROLE_ENUM_UPGRADE_SYSTEM);
	pk_backend_job_set_transaction_flags (job, transaction_flags);
	pk_backend_job_set_parameters (job, g_variant_new ("(ts)", transaction_flags, upgrade_id));
	backend->desc->run_job (backend, job);
}

void
pk_backend_repair_system (PkBackend *backend, PkBackendJob *job, PkBitfield transaction_flags)
{
	g_return_if_fail (PK_IS_BACKEND (backend));
	g_return_if_fail (pk_is_thread_default ());

	/* final pre-flight checks */
	g_assert (pk_backend_job_get_vfunc_enabled (job, PK_BACKEND_SIGNAL_FINISHED));

	pk_backend_job_set_role (job, PK_ROLE_ENUM_REPAIR_SYSTEM);
	pk_backend_job_set_transaction_flags (job, transaction_flags);
	pk_backend_job_set_parameters (job, g_variant_new ("(t)", transaction_flags));
	backend->desc->run_job (backend, job);
}

static void
pk_backend_init (PkBackend *backend)
{
	backend->eulas = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
	backend->thread_hash = g_hash_table_new_full (g_direct_hash, g_direct_equal, NULL, g_free);
	g_mutex_init (&backend->eulas_mutex);
	g_mutex_init (&backend->thread_hash_mutex);
}

PkBackend *
pk_backend_new (GKeyFile *conf)
{
	PkBackend *backend;
	backend = g_object_new (PK_TYPE_BACKEND, NULL);
	backend->conf = g_key_file_ref (conf);
	return PK_BACKEND (backend);
}
