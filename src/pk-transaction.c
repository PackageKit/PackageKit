/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 *
 * Copyright (C) 2008-2014 Richard Hughes <richard@hughsie.com>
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

#include <stdlib.h>
#include <stdio.h>
#include <errno.h>
#include <signal.h>

#include <string.h>
#include <sys/types.h>
#ifdef HAVE_UNISTD_H
#include <unistd.h>
#endif /* HAVE_UNISTD_H */

#include <sys/wait.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <syslog.h>

#include <glib/gstdio.h>
#include <glib/gi18n.h>
#include <gio/gio.h>
#include <gio/gunixfdlist.h>
#include <gio/gunixsocketaddress.h>
#include <pk-common.h>
#include <pk-common-private.h>
#include <pk-enum.h>
#include <pk-package-id.h>
#include <pk-os-release-private.h>
#include <pk-package-ids.h>
#include <pk-repo-file-private.h>
#include <pk-results.h>
#include <polkit/polkit.h>

#include "pk-backend.h"
#include "pk-dbus.h"
#include "pk-offline-utils.h"
#include "pk-proxy-store.h"
#include "pk-shared.h"
#include "pk-transaction-db.h"
#include "pk-transaction.h"
#include "pk-transaction-private.h"

static void pk_transaction_finalize (GObject *object);
static void pk_transaction_dispose (GObject *object);

#define PK_TRANSACTION_UPDATES_CHANGED_TIMEOUT 100 /* ms */

/* when the UID is invalid or not known */
#define PK_TRANSACTION_UID_INVALID G_MAXUINT32

/* when the client PID is invalid or not known */
#define PK_TRANSACTION_PID_INVALID G_MAXUINT32

/* maximum number of items that can be resolved in one go */
#define PK_TRANSACTION_MAX_ITEMS_TO_RESOLVE 10000

struct _PkTransaction
{
	GObject parent;

	PkRoleEnum role;
	PkStatusEnum status;
	PkTransactionState state;
	guint percentage;
	guint64 speed;
	guint download_size_remaining;
	gboolean finished;
	gboolean emitted_finished;
	gboolean emitted_error_code;
	gboolean allow_cancel;
	gboolean waiting_for_auth;
	gboolean emit_eula_required;
	gboolean emit_signing_key_required;
	gboolean caller_active;
	gboolean exclusive;
	guint32 client_uid;
	guint32 client_pid;
	guint watch_id;
	PkBackend *backend;
	PkBackendJob *job;
	GKeyFile *conf;
	PkDbus *dbus;
	PolkitAuthority *authority;
	PolkitSubject *subject;
	GCancellable *cancellable;
	gboolean skip_auth_check;

	/* Rate limiting of progress reporting */
	gboolean progress_changed;
	GSource *progress_timeout_source; /* (nullable) (owned) */

	/* Results the backend reports one by one, collected for batched emission */
	GVariantBuilder *details_batch; /* (nullable) (owned) */
	guint details_batch_len;
	GVariantBuilder *repo_details_batch; /* (nullable) (owned) */
	guint repo_details_batch_len;
	GSource *results_timeout_source; /* (nullable) (owned) */

	/* needed for gui coldplugging */
	gchar *tid;
	gchar *sender;
	gchar *cmdline;
	PkResults *results;
	PkTransactionDb *transaction_db;

	/* cached */
	gboolean cached_force;
	gboolean cached_autoremove;
	gboolean cached_enabled;
	PkBitfield cached_transaction_flags;
	gchar **cached_package_ids;
	gchar *cached_transaction_id;
	GUnixFDList *cached_fds;
	GSocket *frontend_socket;
	gchar *frontend_socket_path;
	PkBitfield cached_filters;
	gchar **cached_values;
	gchar *cached_repo_id;
	gchar *cached_key_id;
	gchar *cached_parameter;
	gchar *cached_value;
	gchar *cached_directory;
	gchar *cached_cat_id;

	/* RepoInstall: the repository file, and the repository to set up */
	PkRepoFile *repo_file;	   /* (nullable) (owned) */
	PkRepoFilePlan *repo_plan; /* (nullable) (owned) */

	/* how a transaction ends that the daemon answers itself, without the backend */
	PkErrorEnum daemon_error_code;
	gchar *daemon_error_details; /* (nullable) (owned) */
	guint registration_id;
	GDBusConnection *connection;
	GDBusNodeInfo *introspection;
};

typedef enum {
	PK_TRANSACTION_ERROR_DENIED,
	PK_TRANSACTION_ERROR_NOT_RUNNING,
	PK_TRANSACTION_ERROR_NO_ROLE,
	PK_TRANSACTION_ERROR_CANNOT_CANCEL,
	PK_TRANSACTION_ERROR_NOT_SUPPORTED,
	PK_TRANSACTION_ERROR_NO_SUCH_TRANSACTION,
	PK_TRANSACTION_ERROR_NO_SUCH_FILE,
	PK_TRANSACTION_ERROR_NO_SUCH_DIRECTORY,
	PK_TRANSACTION_ERROR_TRANSACTION_EXISTS_WITH_ROLE,
	PK_TRANSACTION_ERROR_REFUSED_BY_POLICY,
	PK_TRANSACTION_ERROR_PACKAGE_ID_INVALID,
	PK_TRANSACTION_ERROR_SEARCH_INVALID,
	PK_TRANSACTION_ERROR_SEARCH_PATH_INVALID,
	PK_TRANSACTION_ERROR_FILTER_INVALID,
	PK_TRANSACTION_ERROR_INPUT_INVALID,
	PK_TRANSACTION_ERROR_INVALID_STATE,
	PK_TRANSACTION_ERROR_INITIALIZE_FAILED,
	PK_TRANSACTION_ERROR_COMMIT_FAILED,
	PK_TRANSACTION_ERROR_INVALID_PROVIDE,
	PK_TRANSACTION_ERROR_PACK_INVALID,
	PK_TRANSACTION_ERROR_MIME_TYPE_NOT_SUPPORTED,
	PK_TRANSACTION_ERROR_NUMBER_OF_PACKAGES_INVALID,
	PK_TRANSACTION_ERROR_LAST
} PkTransactionError;

enum {
	SIGNAL_FINISHED,
	SIGNAL_STATE_CHANGED,
	SIGNAL_ALLOW_CANCEL_CHANGED,
	SIGNAL_LAST
};

static guint signals[SIGNAL_LAST] = { 0 };

G_DEFINE_TYPE (PkTransaction, pk_transaction, G_TYPE_OBJECT)

/* clang-format off */
static const GDBusErrorEntry pk_transaction_error_entries[] = {
	{ PK_TRANSACTION_ERROR_DENIED,                       PK_DBUS_INTERFACE_TRANSACTION ".Denied" },
	{ PK_TRANSACTION_ERROR_NOT_RUNNING,                  PK_DBUS_INTERFACE_TRANSACTION ".NotRunning" },
	{ PK_TRANSACTION_ERROR_NO_ROLE,                      PK_DBUS_INTERFACE_TRANSACTION ".NoRole" },
	{ PK_TRANSACTION_ERROR_CANNOT_CANCEL,                PK_DBUS_INTERFACE_TRANSACTION ".CannotCancel" },
	{ PK_TRANSACTION_ERROR_NOT_SUPPORTED,                PK_DBUS_INTERFACE_TRANSACTION ".NotSupported" },
	{ PK_TRANSACTION_ERROR_NO_SUCH_TRANSACTION,          PK_DBUS_INTERFACE_TRANSACTION ".NoSuchTransaction" },
	{ PK_TRANSACTION_ERROR_NO_SUCH_FILE,                 PK_DBUS_INTERFACE_TRANSACTION ".NoSuchFile" },
	{ PK_TRANSACTION_ERROR_NO_SUCH_DIRECTORY,            PK_DBUS_INTERFACE_TRANSACTION ".NoSuchDirectory" },
	{ PK_TRANSACTION_ERROR_TRANSACTION_EXISTS_WITH_ROLE, PK_DBUS_INTERFACE_TRANSACTION ".TransactionExistsWithRole" },
	{ PK_TRANSACTION_ERROR_REFUSED_BY_POLICY,            PK_DBUS_INTERFACE_TRANSACTION ".RefusedByPolicy" },
	{ PK_TRANSACTION_ERROR_PACKAGE_ID_INVALID,           PK_DBUS_INTERFACE_TRANSACTION ".PackageIdInvalid" },
	{ PK_TRANSACTION_ERROR_SEARCH_INVALID,               PK_DBUS_INTERFACE_TRANSACTION ".SearchInvalid" },
	{ PK_TRANSACTION_ERROR_SEARCH_PATH_INVALID,          PK_DBUS_INTERFACE_TRANSACTION ".PathInvalid" },
	{ PK_TRANSACTION_ERROR_FILTER_INVALID,               PK_DBUS_INTERFACE_TRANSACTION ".FilterInvalid" },
	{ PK_TRANSACTION_ERROR_INPUT_INVALID,                PK_DBUS_INTERFACE_TRANSACTION ".InputInvalid" },
	{ PK_TRANSACTION_ERROR_INVALID_STATE,                PK_DBUS_INTERFACE_TRANSACTION ".InvalidState" },
	{ PK_TRANSACTION_ERROR_INITIALIZE_FAILED,            PK_DBUS_INTERFACE_TRANSACTION ".InitializeFailed" },
	{ PK_TRANSACTION_ERROR_COMMIT_FAILED,                PK_DBUS_INTERFACE_TRANSACTION ".CommitFailed" },
	{ PK_TRANSACTION_ERROR_INVALID_PROVIDE,              PK_DBUS_INTERFACE_TRANSACTION ".InvalidProvide" },
	{ PK_TRANSACTION_ERROR_PACK_INVALID,                 PK_DBUS_INTERFACE_TRANSACTION ".PackInvalid" },
	{ PK_TRANSACTION_ERROR_MIME_TYPE_NOT_SUPPORTED,      PK_DBUS_INTERFACE_TRANSACTION ".MimeTypeNotSupported" },
	{ PK_TRANSACTION_ERROR_NUMBER_OF_PACKAGES_INVALID,   PK_DBUS_INTERFACE_TRANSACTION ".NumberOfPackagesInvalid" },
};
/* clang-format on */

GQuark
pk_transaction_error_quark (void)
{
	G_STATIC_ASSERT (G_N_ELEMENTS (pk_transaction_error_entries) == PK_TRANSACTION_ERROR_LAST);
	static gsize quark = 0;
	g_dbus_error_register_error_domain ("pk-transaction-error-quark",
					    &quark,
					    pk_transaction_error_entries,
					    G_N_ELEMENTS (pk_transaction_error_entries));
	return (GQuark) quark;
}

static guint
pk_transaction_get_runtime (PkTransaction *transaction)
{
	g_return_val_if_fail (PK_IS_TRANSACTION (transaction), 0);
	g_return_val_if_fail (transaction->tid != NULL, 0);

	return pk_backend_job_get_runtime (transaction->job);
}

gboolean
pk_transaction_get_background (PkTransaction *transaction)
{
	g_return_val_if_fail (PK_IS_TRANSACTION (transaction), FALSE);

	return pk_backend_job_get_background (transaction->job);
}

static gboolean
pk_transaction_finish_invalidate_caches (PkTransaction *transaction)
{
	g_return_val_if_fail (PK_IS_TRANSACTION (transaction), FALSE);

	/* could the update list have changed? */
	if (pk_bitfield_contain (transaction->cached_transaction_flags,
				 PK_TRANSACTION_FLAG_ENUM_SIMULATE))
		goto out;
	if (pk_bitfield_contain (transaction->cached_transaction_flags,
				 PK_TRANSACTION_FLAG_ENUM_ONLY_DOWNLOAD) ||
	    pk_bitfield_contain (transaction->cached_transaction_flags,
				 PK_TRANSACTION_FLAG_ENUM_SCHEDULE_OFFLINE))
		goto out;
	if (transaction->role == PK_ROLE_ENUM_UPDATE_PACKAGES ||
	    transaction->role == PK_ROLE_ENUM_INSTALL_PACKAGES ||
	    transaction->role == PK_ROLE_ENUM_REMOVE_PACKAGES ||
	    transaction->role == PK_ROLE_ENUM_REPO_ENABLE ||
	    transaction->role == PK_ROLE_ENUM_REPO_SET_DATA ||
	    transaction->role == PK_ROLE_ENUM_REPO_REMOVE ||
	    transaction->role == PK_ROLE_ENUM_REPO_INSTALL ||
	    transaction->role == PK_ROLE_ENUM_REFRESH_CACHE) {

		/* this needs to be done after a small delay */
		pk_backend_updates_changed_delay (transaction->backend,
						  PK_TRANSACTION_UPDATES_CHANGED_TIMEOUT);
	}
out:
	return TRUE;
}

static GVariant *pk_transaction_repo_install_build_repo (PkTransaction *transaction);
static void
pk_transaction_dict_add_string (GVariantBuilder *dict, const gchar *key, const gchar *value);
static void pk_transaction_dict_add_strv (GVariantBuilder *dict, const gchar *key, gchar **value);
static void pk_transaction_emit_properties_changed (PkTransaction *transaction,
						    const gchar *first_property_name,
						    GVariant *first_property_value,
						    ...) G_GNUC_NULL_TERMINATED;

static void
pk_transaction_emit_properties_changed (PkTransaction *transaction,
					const gchar *first_property_name,
					GVariant *first_property_value,
					...)
{
	GVariantBuilder builder;
	GVariantBuilder invalidated_builder;
	va_list args;
	const gchar *property_name;
	GVariant *property_value;

	/* build the dict */
	g_variant_builder_init (&invalidated_builder, G_VARIANT_TYPE ("as"));
	g_variant_builder_init (&builder, G_VARIANT_TYPE_ARRAY);

	va_start (args, first_property_value);

	for (property_name = first_property_name, property_value = first_property_value;
	     property_name != NULL;
	     property_name = va_arg (args, const gchar *),
	    property_value = (property_name != NULL) ? va_arg (args, GVariant *) : NULL) {
		g_variant_builder_add (&builder, "{sv}", property_name, property_value);
	}

	va_end (args);

	g_dbus_connection_emit_signal (transaction->connection,
				       NULL,
				       transaction->tid,
				       "org.freedesktop.DBus.Properties",
				       "PropertiesChanged",
				       g_variant_new ("(sa{sv}as)",
						      PK_DBUS_INTERFACE_TRANSACTION,
						      &builder,
						      &invalidated_builder),
				       NULL);
}

static void
pk_transaction_emit_property_changed (PkTransaction *transaction,
				      const gchar *property_name,
				      GVariant *property_value)
{
	pk_transaction_emit_properties_changed (transaction, property_name, property_value, NULL);
}

/* If any progress-related properties have changed since the last
 * `PropertiesChanged` emission, immediately emit that D-Bus signal with the
 * latest values and clear the pending changes flag.
 *
 * See schedule_progress_changed().
 */
static void
flush_progress_changed (PkTransaction *transaction)
{
	if (!transaction->progress_changed)
		return;

	transaction->progress_changed = FALSE;

	/* Emit a D-Bus signal to notify of the progress changes. */
	pk_transaction_emit_properties_changed (
	    transaction,
	    "Percentage",
	    g_variant_new_uint32 (transaction->percentage),
	    "Speed",
	    g_variant_new_uint64 (transaction->speed),
	    "DownloadSizeRemaining",
	    g_variant_new_uint64 (transaction->download_size_remaining),
	    NULL);
}

static gboolean
progress_timeout_cb (gpointer user_data)
{
	PkTransaction *transaction = PK_TRANSACTION (user_data);

	/* The timeout is one-shot: clear our source ref before flushing so any
	 * progress change queued during signal emission can schedule a new one. */
	g_clear_pointer (&transaction->progress_timeout_source, g_source_unref);
	flush_progress_changed (transaction);

	return G_SOURCE_REMOVE;
}

/* Aggregate progress-related property notifications so that the transaction
 * doesn’t emit multiple D-Bus signals every millisecond for fast-progressing
 * operations (which are quite common).
 *
 * Instead, emit signals on a timer, set to 100ms (which should be fast enough
 * for users to not notice the quantisation).
 *
 * This significantly reduces the context switching overhead between
 * packagekitd, dbus-daemon, and the PackageKit clients.
 *
 * If the transaction reaches a point where property notifications need to be
 * synced up with other externally-visible transaction state (such as if another
 * progress calls `org.freedesktop.DBus.Properties.Get()`), call
 * flush_progress_changed().
 */
static void
schedule_progress_changed (PkTransaction *transaction)
{
	transaction->progress_changed = TRUE;

	if (transaction->progress_timeout_source == NULL) {
		g_autoptr(GSource) source = NULL;

		source = g_timeout_source_new (100 /* ms */);
		g_source_set_callback (source,
				       G_SOURCE_FUNC (progress_timeout_cb),
				       transaction,
				       NULL);

#if GLIB_CHECK_VERSION(2, 70, 0)
		g_source_set_static_name (source, "PkTransaction progress timeout");
#endif

		g_source_attach (source, g_main_context_get_thread_default ());
		transaction->progress_timeout_source = g_steal_pointer (&source);
	}
}

/* Remove the @progress_timeout_source, if set. */
static void
unschedule_progress_changed (PkTransaction *transaction)
{
	flush_progress_changed (transaction);

	if (transaction->progress_timeout_source != NULL) {
		g_source_destroy (transaction->progress_timeout_source);
		g_clear_pointer (&transaction->progress_timeout_source, g_source_unref);
	}
}

/* Maximum number of items to put into a single Details or RepoDetails signal
 * emission. Package descriptions can be long, so batches are kept smaller
 * than for packages. */
#define PK_TRANSACTION_DETAILS_BATCH_SIZE 100

/* How long results that the backend reports one by one are collected before they are sent */
#define PK_TRANSACTION_RESULTS_BATCH_DELAY_MSEC 100

static void
pk_transaction_emit_results_batch (PkTransaction *transaction,
				   const gchar *signal_name,
				   GVariantBuilder **batch,
				   guint *batch_len)
{
	g_autoptr(GError) error = NULL;

	if (*batch == NULL)
		return;

	g_debug ("emitting %s with %u items", signal_name, *batch_len);
	if (!g_dbus_connection_emit_signal (transaction->connection,
					    NULL,
					    transaction->tid,
					    PK_DBUS_INTERFACE_TRANSACTION,
					    signal_name,
					    g_variant_new ("(a(sa{sv}))", *batch),
					    &error))
		g_warning ("Failed to emit %s signal: %s", signal_name, error->message);

	g_clear_pointer (batch, g_variant_builder_unref);
	*batch_len = 0;
}

/**
 * pk_transaction_flush_results:
 *
 * Send all results that are still waiting to be emitted, and stop the timer
 * that would have done so. This has to happen before `Finished` is emitted.
 */
static void
pk_transaction_flush_results (PkTransaction *transaction)
{
	if (transaction->results_timeout_source != NULL) {
		g_source_destroy (transaction->results_timeout_source);
		g_clear_pointer (&transaction->results_timeout_source, g_source_unref);
	}

	pk_transaction_emit_results_batch (transaction,
					   "Details",
					   &transaction->details_batch,
					   &transaction->details_batch_len);
	pk_transaction_emit_results_batch (transaction,
					   "RepoDetails",
					   &transaction->repo_details_batch,
					   &transaction->repo_details_batch_len);
}

static gboolean
pk_transaction_results_timeout_cb (gpointer user_data)
{
	PkTransaction *transaction = PK_TRANSACTION (user_data);

	pk_transaction_flush_results (transaction);
	return G_SOURCE_REMOVE;
}

/*
 * pk_transaction_results_batch_add:
 * @batch: the batch to add to, created if it is %NULL
 * @batch_len: the number of items in @batch
 * @id: the ID of the item, i.e. a package ID or repository ID
 * @dict: the remaining fields of the item, as a vardict builder that is consumed
 *
 * Queue one result for a batched `a(sa{sv})` signal. Backends report details
 * and repositories one at a time, and sending one D-Bus signal for each is a lot
 * of context switching between us, the bus daemon and the client.
 * So we collect them for a moment, and send a batch once it is full, a short time
 * has passed or the transaction finishes, whichever comes first.
 */
static void
pk_transaction_results_batch_add (PkTransaction *transaction,
				  const gchar *signal_name,
				  GVariantBuilder **batch,
				  guint *batch_len,
				  const gchar *id,
				  GVariantBuilder *dict)
{
	if (*batch == NULL)
		*batch = g_variant_builder_new (G_VARIANT_TYPE ("a(sa{sv})"));
	g_variant_builder_add (*batch, "(sa{sv})", id, dict);
	(*batch_len)++;

	if (*batch_len >= PK_TRANSACTION_DETAILS_BATCH_SIZE) {
		pk_transaction_emit_results_batch (transaction, signal_name, batch, batch_len);
		return;
	}

	if (transaction->results_timeout_source == NULL) {
		g_autoptr(GSource) source = NULL;

		source = g_timeout_source_new (PK_TRANSACTION_RESULTS_BATCH_DELAY_MSEC);
		g_source_set_callback (source,
				       pk_transaction_results_timeout_cb,
				       transaction,
				       NULL);
		g_source_set_static_name (source, "[PkTransaction] results batch");
		g_source_attach (source, g_main_context_get_thread_default ());
		transaction->results_timeout_source = g_steal_pointer (&source);
	}
}

static void
pk_transaction_progress_changed_emit (PkTransaction *transaction, guint percentage)
{
	g_return_if_fail (PK_IS_TRANSACTION (transaction));

	if (transaction->percentage == percentage)
		return;

	transaction->percentage = percentage;

	schedule_progress_changed (transaction);
}

static void
pk_transaction_allow_cancel_emit (PkTransaction *transaction, gboolean allow_cancel)
{
	g_return_if_fail (PK_IS_TRANSACTION (transaction));

	/* already set */
	if (transaction->allow_cancel == allow_cancel)
		return;

	transaction->allow_cancel = allow_cancel;

	/* proxy this up so we can change the system inhibit */
	g_signal_emit (transaction, signals[SIGNAL_ALLOW_CANCEL_CHANGED], 0, allow_cancel);

	/* emit */
	pk_transaction_emit_property_changed (transaction,
					      "AllowCancel",
					      g_variant_new_boolean (allow_cancel));
}

static void
pk_transaction_status_changed_emit (PkTransaction *transaction, PkStatusEnum status)
{
	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	/* already set */
	if (transaction->status == status)
		return;

	transaction->status = status;

	/* Emit the status change, and also flush out any pending progress updates,
	 * since the client will want to know the latest values of those
	 * alongside the status. */
	flush_progress_changed (transaction);
	pk_transaction_emit_property_changed (transaction, "Status", g_variant_new_uint32 (status));
}

static void
pk_transaction_finished_emit (PkTransaction *transaction, PkExitEnum exit_enum, guint time_ms)
{
	g_assert (!transaction->emitted_finished);
	transaction->emitted_finished = TRUE;

	/* nobody listens for results after this */
	pk_transaction_flush_results (transaction);

	g_debug ("emitting finished '%s', %i", pk_exit_enum_to_string (exit_enum), time_ms);
	g_dbus_connection_emit_signal (transaction->connection,
				       NULL,
				       transaction->tid,
				       PK_DBUS_INTERFACE_TRANSACTION,
				       "Finished",
				       g_variant_new ("(uu)", exit_enum, time_ms),
				       NULL);

	/* For the transaction list */
	g_signal_emit (transaction, signals[SIGNAL_FINISHED], 0);
}

static void
pk_transaction_error_code_emit (PkTransaction *transaction,
				PkErrorEnum error_enum,
				const gchar *details)
{
	g_debug ("emitting error-code %s, '%s'", pk_error_enum_to_string (error_enum), details);
	transaction->emitted_error_code = TRUE;
	g_dbus_connection_emit_signal (transaction->connection,
				       NULL,
				       transaction->tid,
				       PK_DBUS_INTERFACE_TRANSACTION,
				       "ErrorCode",
				       g_variant_new ("(us)", error_enum, details),
				       NULL);
}

static void
pk_transaction_allow_cancel_cb (PkBackendJob *job,
				gboolean allow_cancel,
				PkTransaction *transaction)
{
	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	g_debug ("emitting allow-cancel %i", allow_cancel);
	pk_transaction_allow_cancel_emit (transaction, allow_cancel);
}

static void
pk_transaction_locked_changed_cb (PkBackendJob *job, gboolean locked, PkTransaction *transaction)
{
	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	g_debug ("backend job lock status changed: %i", locked);

	/* if backend cache is locked at some time, this transaction is running in exclusive mode */
	if (locked)
		pk_transaction_make_exclusive (transaction);
}

static void
pk_transaction_details_cb (PkBackendJob *job, PkDetails *item, PkTransaction *transaction)
{
	GVariantBuilder builder;
	PkGroupEnum group;
	const gchar *tmp;
	guint64 size;

	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	/* add to results */
	pk_results_add_details (transaction->results, item);

	/* queue for emission */
	g_variant_builder_init (&builder, G_VARIANT_TYPE ("a{sv}"));
	group = pk_details_get_group (item);
	if (group != PK_GROUP_ENUM_UNKNOWN)
		g_variant_builder_add (&builder, "{sv}", "group", g_variant_new_uint32 (group));
	tmp = pk_details_get_summary (item);
	if (tmp != NULL)
		g_variant_builder_add (&builder, "{sv}", "summary", g_variant_new_string (tmp));
	tmp = pk_details_get_description (item);
	if (tmp != NULL)
		g_variant_builder_add (&builder, "{sv}", "description", g_variant_new_string (tmp));
	tmp = pk_details_get_url (item);
	if (tmp != NULL)
		g_variant_builder_add (&builder, "{sv}", "url", g_variant_new_string (tmp));
	tmp = pk_details_get_license (item);
	if (tmp != NULL)
		g_variant_builder_add (&builder, "{sv}", "license", g_variant_new_string (tmp));
	size = pk_details_get_size (item);
	if (size != 0)
		g_variant_builder_add (&builder, "{sv}", "size", g_variant_new_uint64 (size));
	size = pk_details_get_download_size (item);
	if (size != G_MAXUINT64)
		g_variant_builder_add (&builder,
				       "{sv}",
				       "download-size",
				       g_variant_new_uint64 (size));

	pk_transaction_results_batch_add (transaction,
					  "Details",
					  &transaction->details_batch,
					  &transaction->details_batch_len,
					  pk_details_get_package_id (item),
					  &builder);
}

static void
pk_transaction_error_code_cb (PkBackendJob *job, PkError *item, PkTransaction *transaction)
{
	PkErrorEnum code;
	g_autofree gchar *details = NULL;

	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	/* get data */
	g_object_get (item, "code", &code, "details", &details, NULL);

	/* clients are told about one error only, so if the daemon stopped the
	 * transaction they get that reason and not what the backend made of it */
	if (transaction->emitted_error_code) {
		g_debug ("ignoring error %s, another one was already emitted",
			 pk_error_enum_to_string (code));
		return;
	}

	if (code == PK_ERROR_ENUM_UNKNOWN) {
		g_warning ("%s emitted 'unknown error'",
			   pk_role_enum_to_string (transaction->role));
	}

	/* A fetch that failed while we have no network is likely due to that, so we
	 * can give a better answer in those cases. We only check the monitor after
	 * a real failure, so we never block a system in case its answer is wrong. */
	if ((code == PK_ERROR_ENUM_CANNOT_FETCH_SOURCES ||
	     code == PK_ERROR_ENUM_PACKAGE_DOWNLOAD_FAILED) &&
	    !g_network_monitor_get_network_available (g_network_monitor_get_default ())) {
		code = PK_ERROR_ENUM_NO_NETWORK;
		g_object_set (item, "code", code, NULL);
	}

	/* add to results */
	pk_results_set_error_code (transaction->results, item);

	/* the backend failed to get a lock for this action, so the scheduler runs
	 * it again in exclusive mode; clients only hear of it if that never works */
	if (code == PK_ERROR_ENUM_LOCK_REQUIRED) {
		pk_transaction_make_exclusive (transaction);
		return;
	}

	pk_transaction_error_code_emit (transaction, code, details);
}

/**
 * pk_transaction_daemon_error_emit:
 *
 * This is called by the daemon itself, in case it wants to cancel
 * a pending transaction with an error.
 */
static void
pk_transaction_daemon_error_emit (PkTransaction *transaction,
				  PkErrorEnum error_enum,
				  const gchar *details)
{
	g_autoptr(PkError) item = pk_error_new ();

	g_object_set (item, "code", error_enum, "details", details, NULL);
	pk_transaction_error_code_cb (transaction->job, item, transaction);
}

static void
pk_transaction_files_cb (PkBackendJob *job, PkFiles *item, PkTransaction *transaction)
{
	const gchar *package_id = pk_files_get_package_id (item);
	GPtrArray *files = pk_files_get_files (item);
	GVariantBuilder builder;

	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	/* ensure the files have the correct prefix */
	if (transaction->role == PK_ROLE_ENUM_DOWNLOAD_PACKAGES &&
	    transaction->cached_directory != NULL) {
		for (guint i = 0; i < files->len; i++) {
			const gchar *path = pk_file_get_path (g_ptr_array_index (files, i));
			if (!g_str_has_prefix (path, transaction->cached_directory)) {
				g_warning ("%s does not have the correct prefix (%s)",
					   path,
					   transaction->cached_directory);
			}
		}
	}

	/* add to results */
	pk_results_add_files (transaction->results, item);

	/* emit */
	g_debug ("emitting files %s", package_id);
	g_variant_builder_init (&builder, G_VARIANT_TYPE ("a(su)"));
	for (guint i = 0; i < files->len; i++) {
		PkFile *file = g_ptr_array_index (files, i);
		g_variant_builder_add (&builder,
				       "(su)",
				       pk_file_get_path (file),
				       pk_file_get_kind (file));
	}
	g_dbus_connection_emit_signal (
	    transaction->connection,
	    NULL,
	    transaction->tid,
	    PK_DBUS_INTERFACE_TRANSACTION,
	    "Files",
	    g_variant_new ("(sa(su))", package_id != NULL ? package_id : "", &builder),
	    NULL);
}

static void
pk_transaction_item_progress_cb (PkBackendJob *job,
				 PkItemProgress *item_progress,
				 PkTransaction *transaction)
{
	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	/* emit */
	g_debug ("emitting item-progress %s, %s: %u",
		 pk_item_progress_get_package_id (item_progress),
		 pk_status_enum_to_string (pk_item_progress_get_status (item_progress)),
		 pk_item_progress_get_percentage (item_progress));
	g_dbus_connection_emit_signal (
	    transaction->connection,
	    NULL,
	    transaction->tid,
	    PK_DBUS_INTERFACE_TRANSACTION,
	    "ItemProgress",
	    g_variant_new ("(suu)",
			   pk_item_progress_get_package_id (item_progress),
			   pk_item_progress_get_status (item_progress),
			   pk_item_progress_get_percentage (item_progress)),
	    NULL);
}

static gchar *
pk_transaction_package_list_to_string (GPtrArray *array)
{
	GString *string;
	PkPackage *pkg;
	guint i;

	string = g_string_new ("");
	for (i = 0; i < array->len; i++) {
		const gchar *summary;

		pkg = g_ptr_array_index (array, i);
		summary = pk_package_get_summary (pkg);
		g_string_append_printf (string,
					"%s\t%s\t%s\n",
					pk_info_enum_to_string (pk_package_get_info (pkg)),
					pk_package_get_id (pkg),
					summary != NULL ? summary : "");
	}

	/* remove trailing newline */
	if (string->len != 0)
		g_string_set_size (string, string->len - 1);
	return g_string_free (string, FALSE);
}

const gchar *
pk_transaction_state_to_string (PkTransactionState state)
{
	if (state == PK_TRANSACTION_STATE_NEW)
		return "new";
	if (state == PK_TRANSACTION_STATE_WAITING_FOR_AUTH)
		return "waiting-for-auth";
	if (state == PK_TRANSACTION_STATE_READY)
		return "ready";
	if (state == PK_TRANSACTION_STATE_RUNNING)
		return "running";
	if (state == PK_TRANSACTION_STATE_FINISHED)
		return "finished";
	if (state == PK_TRANSACTION_STATE_ERROR)
		return "error";
	return NULL;
}

/*
 * pk_transaction_is_recorded:
 *
 * Returns: %TRUE if the transaction changes the installed packages and
 * is therefore saved in the transaction history
 */
static gboolean
pk_transaction_is_recorded (PkTransaction *transaction)
{
	/* simulations do not change anything */
	if (pk_bitfield_contain (transaction->cached_transaction_flags,
				 PK_TRANSACTION_FLAG_ENUM_SIMULATE))
		return FALSE;

	switch (transaction->role) {
	case PK_ROLE_ENUM_INSTALL_FILES:
	case PK_ROLE_ENUM_INSTALL_PACKAGES:
	case PK_ROLE_ENUM_REMOVE_PACKAGES:
	case PK_ROLE_ENUM_REPAIR_SYSTEM:
	case PK_ROLE_ENUM_UPDATE_PACKAGES:
	case PK_ROLE_ENUM_UPGRADE_SYSTEM:
		return TRUE;
	default:
		return FALSE;
	}
}

/**
 * pk_transaction_set_state:
 *
 * A transaction can have only one state at any time as it is processed.
 * Typically, these states will be:
 *
 * 1. 'new'
 * 2. 'waiting for auth'  <--- waiting for PolicyKit (optional)
 * 3. 'ready'	     <--- when the transaction is ready to be run
 * 4. 'running'	   <--- where PkBackend gets used
 * 5. 'finished'
 *
 **/
void
pk_transaction_set_state (PkTransaction *transaction, PkTransactionState state)
{
	/* check we're not going backwards */
	if (transaction->state != PK_TRANSACTION_STATE_UNKNOWN && transaction->state > state) {
		g_warning ("cannot set %s, as already %s",
			   pk_transaction_state_to_string (state),
			   pk_transaction_state_to_string (transaction->state));
		return;
	}

	/* check we're not assuming the same state twice */
	if (transaction->state == state) {
		g_warning ("cannot set %s, as already in that state",
			   pk_transaction_state_to_string (state));
		return;
	}

	g_debug ("transaction now %s", pk_transaction_state_to_string (state));
	transaction->state = state;
	g_signal_emit (transaction, signals[SIGNAL_STATE_CHANGED], 0, state);

	/* only get cmdline when it's going to be shown to polkit or saved into the database */
	if ((state == PK_TRANSACTION_STATE_WAITING_FOR_AUTH ||
	     state == PK_TRANSACTION_STATE_READY) &&
	    pk_transaction_is_recorded (transaction)) {
		if (transaction->client_pid != PK_TRANSACTION_PID_INVALID &&
		    transaction->cmdline == NULL)
			transaction->cmdline = pk_get_cmdline_for_pid (transaction->client_pid);
	}

	/* only save into the database for useful stuff */
	if (state == PK_TRANSACTION_STATE_READY && pk_transaction_is_recorded (transaction)) {

		/* add to database */
		pk_transaction_db_add (transaction->transaction_db, transaction->tid);

		/* save role in the database */
		pk_transaction_db_set_role (transaction->transaction_db,
					    transaction->tid,
					    transaction->role);

		/* save uid */
		pk_transaction_db_set_uid (transaction->transaction_db,
					   transaction->tid,
					   transaction->client_uid);

		/* save cmdline in db */
		if (transaction->cmdline != NULL)
			pk_transaction_db_set_cmdline (transaction->transaction_db,
						       transaction->tid,
						       transaction->cmdline);

		/* report to syslog */
		syslog (LOG_DAEMON | LOG_DEBUG,
			"new %s transaction %s scheduled from uid %i",
			pk_role_enum_to_string (transaction->role),
			transaction->tid,
			transaction->client_uid);
	}

	/* update GUI */
	if (state == PK_TRANSACTION_STATE_WAITING_FOR_AUTH) {
		pk_transaction_status_changed_emit (transaction, PK_STATUS_ENUM_WAITING_FOR_AUTH);
		pk_transaction_progress_changed_emit (transaction, PK_BACKEND_PERCENTAGE_INVALID);

	} else if (state == PK_TRANSACTION_STATE_READY) {
		pk_transaction_status_changed_emit (transaction, PK_STATUS_ENUM_WAIT);
		pk_transaction_progress_changed_emit (transaction, PK_BACKEND_PERCENTAGE_INVALID);
	}
}

PkTransactionState
pk_transaction_get_state (PkTransaction *transaction)
{
	g_return_val_if_fail (PK_IS_TRANSACTION (transaction), PK_TRANSACTION_STATE_UNKNOWN);

	return transaction->state;
}

guint
pk_transaction_get_uid (PkTransaction *transaction)
{
	g_return_val_if_fail (PK_IS_TRANSACTION (transaction), 0);

	return transaction->client_uid;
}

void
pk_transaction_set_backend (PkTransaction *transaction, PkBackend *backend)
{
	g_return_if_fail (PK_IS_TRANSACTION (transaction));

	g_set_object (&transaction->backend, backend);
}

/**
* pk_transaction_get_backend_job:
*
* Returns: (transfer none): Current PkBackendJob for this transaction
**/
PkBackendJob *
pk_transaction_get_backend_job (PkTransaction *transaction)
{
	g_return_val_if_fail (PK_IS_TRANSACTION (transaction), NULL);

	return transaction->job;
}

/**
 * pk_transaction_is_finished_with_lock_required:
 **/
gboolean
pk_transaction_is_finished_with_lock_required (PkTransaction *transaction)
{
	g_autoptr(PkError) error_code = NULL;

	g_return_val_if_fail (PK_IS_TRANSACTION (transaction), FALSE);

	error_code = pk_results_get_error_code (transaction->results);
	if (error_code != NULL && pk_error_get_code (error_code) == PK_ERROR_ENUM_LOCK_REQUIRED) {
		return TRUE;
	}
	return FALSE;
}

/*
 * pk_transaction_schedule_offline:
 *
 * Schedules what the transaction has just downloaded to be applied offline.
 */
static gboolean
pk_transaction_schedule_offline (PkTransaction *transaction, GError **error)
{
	gboolean is_upgrade = transaction->role == PK_ROLE_ENUM_UPGRADE_SYSTEM;
	PkOfflineKind kind = is_upgrade ? PK_OFFLINE_KIND_UPGRADE : PK_OFFLINE_KIND_UPDATE;

	/* the offline update helper applies it with the flags the caller was
	 * authorized for, and not with whatever it likes */
	return pk_offline_schedule (kind,
				    is_upgrade ? NULL : transaction->cached_package_ids,
				    is_upgrade ? transaction->cached_value : NULL,
				    transaction->cached_transaction_flags,
				    pk_offline_get_apply_mode (transaction->conf, kind),
				    error);
}

static void
pk_transaction_finished_cb (PkBackendJob *job, PkExitEnum exit_enum, PkTransaction *transaction)
{
	guint time_ms;
	guint i;
	PkPackage *item;
	PkInfoEnum info;
	PkBitfield transaction_flags;

	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	/* have we already been marked as finished? */
	if (transaction->finished) {
		g_warning ("Already finished");
		return;
	}

	/* Ensure any pending progress has been emitted and remove the progress
	 * timer since it’s unlikely to be used again. */
	unschedule_progress_changed (transaction);

	/* save this so we know if the cache is valid */
	pk_results_set_exit_code (transaction->results, exit_enum);

	/* don't really finish the transaction if we only completed to wait for lock */
	if (exit_enum != PK_EXIT_ENUM_CANCELLED &&
	    pk_transaction_is_finished_with_lock_required (transaction)) {
		/* the backend is done with this attempt all the same */
		pk_backend_stop_job (transaction->backend, transaction->job);

		/* finish only for the transaction list */
		g_signal_emit (transaction, signals[SIGNAL_FINISHED], 0);
		return;
	}

	/* handle offline updates */
	transaction_flags = transaction->cached_transaction_flags;
	if (!pk_bitfield_contain (transaction_flags, PK_TRANSACTION_FLAG_ENUM_SIMULATE)) {
		g_autoptr(GError) error = NULL;

		/* everything is downloaded, so this is the other half of what
		 * the client asked for, and it gets to know if we fail at it */
		if (exit_enum == PK_EXIT_ENUM_SUCCESS &&
		    pk_bitfield_contain (transaction_flags,
					 PK_TRANSACTION_FLAG_ENUM_SCHEDULE_OFFLINE) &&
		    !pk_transaction_schedule_offline (transaction, &error)) {
			pk_transaction_error_code_emit (transaction,
							PK_ERROR_ENUM_INTERNAL_ERROR,
							error->message);
			exit_enum = PK_EXIT_ENUM_FAILED;
			pk_results_set_exit_code (transaction->results, exit_enum);
		}
		pk_offline_handle_transaction (transaction->role,
					       transaction_flags,
					       transaction->results);
	}

	/* we should get no more from the backend with this tid */
	transaction->finished = TRUE;

	/* if we did ::signing-key-required or ::eula-required, change the error code */
	if (transaction->emit_signing_key_required)
		exit_enum = PK_EXIT_ENUM_KEY_REQUIRED;
	else if (transaction->emit_eula_required)
		exit_enum = PK_EXIT_ENUM_EULA_REQUIRED;

	/* invalidate some caches if we succeeded */
	if (exit_enum == PK_EXIT_ENUM_SUCCESS)
		pk_transaction_finish_invalidate_caches (transaction);

	/* find the length of time we have been running */
	time_ms = pk_transaction_get_runtime (transaction);
	g_debug ("backend was running for %i ms", time_ms);

	/* add to the database if we are going to log it */
	if (pk_transaction_is_recorded (transaction)) {
		g_autoptr(GPtrArray) array = NULL;
		g_autofree gchar *packages = NULL;

		array = pk_results_get_package_array (transaction->results);

		/* save to database */
		packages = pk_transaction_package_list_to_string (array);
		if (!pk_strzero (packages))
			pk_transaction_db_set_data (transaction->transaction_db,
						    transaction->tid,
						    packages);

		/* report to syslog */
		for (i = 0; i < array->len; i++) {
			item = g_ptr_array_index (array, i);
			info = pk_package_get_info (item);
			if (info == PK_INFO_ENUM_REMOVING || info == PK_INFO_ENUM_INSTALLING ||
			    info == PK_INFO_ENUM_UPDATING) {
				syslog (LOG_DAEMON | LOG_DEBUG,
					"in %s for %s package %s was %s for uid %i",
					transaction->tid,
					pk_role_enum_to_string (transaction->role),
					pk_package_get_id (item),
					pk_info_enum_to_string (info),
					transaction->client_uid);
			}
		}
	}

	/* the repo list will have changed */
	/* a repository may have been added even if the transaction failed */
	if (transaction->role == PK_ROLE_ENUM_REPO_ENABLE ||
	    transaction->role == PK_ROLE_ENUM_REPO_REMOVE ||
	    transaction->role == PK_ROLE_ENUM_REPO_INSTALL ||
	    transaction->role == PK_ROLE_ENUM_REPO_SET_DATA) {
		pk_backend_repo_list_changed (transaction->backend);
	}

	/* only reset the time if we succeeded */
	if (exit_enum == PK_EXIT_ENUM_SUCCESS)
		pk_transaction_db_action_time_reset (transaction->transaction_db,
						     transaction->role);

	/* did we finish okay? */
	if (exit_enum == PK_EXIT_ENUM_SUCCESS)
		pk_transaction_db_set_finished (transaction->transaction_db,
						transaction->tid,
						TRUE,
						time_ms);
	else
		pk_transaction_db_set_finished (transaction->transaction_db,
						transaction->tid,
						FALSE,
						time_ms);

	/* remove any inhibit */
	//TODO: on main interface

	/* report to syslog */
	if (transaction->client_uid != PK_TRANSACTION_UID_INVALID) {
		syslog (LOG_DAEMON | LOG_DEBUG,
			"%s transaction %s from uid %i finished with %s after %ims",
			pk_role_enum_to_string (transaction->role),
			transaction->tid,
			transaction->client_uid,
			pk_exit_enum_to_string (exit_enum),
			time_ms);
	} else {
		syslog (LOG_DAEMON | LOG_DEBUG,
			"%s transaction %s finished with %s after %ims",
			pk_role_enum_to_string (transaction->role),
			transaction->tid,
			pk_exit_enum_to_string (exit_enum),
			time_ms);
	}

	/* this disconnects any pending signals */
	pk_backend_job_disconnect_vfuncs (transaction->job);

	/* destroy the job, unless it ran out of lock retries and was not started again */
	if (pk_backend_job_get_started (transaction->job))
		pk_backend_stop_job (transaction->backend, transaction->job);

	/* we emit last, as other backends will be running very soon after us, and we don't want to be notified */
	pk_transaction_finished_emit (transaction, exit_enum, time_ms);
}

/* Maximum number of items to put into a single Packages signal emission.
 *
 * Grouping multiple packages into a single signal reduces the number of
 * signals and hence the amount of context switching between packagekitd,
 * dbus-daemon and the client process, which results in much improved
 * performance compared to emitting one signal per package.
 *
 * A single D-Bus message must stay below the D-Bus limits (maximum array
 * size of 64MB, maximum message size of 128MB) though, so large result sets
 * are split into batches of this size. */
#define PK_TRANSACTION_PACKAGES_BATCH_SIZE 1000

/* Maximum number of items to put into a single UpdateDetails signal emission.
 * Update details may carry large changelogs, so batches are kept smaller
 * than for packages. */
#define PK_TRANSACTION_UPDATE_DETAILS_BATCH_SIZE 100

/* Maximum number of past transactions to put into a single History signal
 * emission; each may carry a long package list. */
#define PK_HISTORY_BATCH_SIZE 50

static void
pk_transaction_emit_packages_batch (PkTransaction *transaction, GVariantBuilder *builder)
{
	g_autoptr(GError) error = NULL;

	/* this consumes @builder, which has to be re-initialized to be used again */
	if (!g_dbus_connection_emit_signal (transaction->connection,
					    NULL,
					    transaction->tid,
					    PK_DBUS_INTERFACE_TRANSACTION,
					    "Packages",
					    g_variant_new ("(a(uuss))", builder),
					    &error))
		g_warning ("Failed to emit Packages signal: %s", error->message);
}

/**
 * pk_transaction_packages_cb:
 * @backend: a #PkBackend
 * @package_array: (element-type PkPackage): a #GPtrArray of #PkPackage
 * @transaction: a #PkTransaction
 */
static void
pk_transaction_packages_cb (PkBackend *backend,
			    GPtrArray *package_array,
			    PkTransaction *transaction)
{
	g_auto(GVariantBuilder) builder = G_VARIANT_BUILDER_INIT (G_VARIANT_TYPE ("a(uuss)"));
	guint n_added_packages = 0;
	guint n_in_batch = 0;

	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	/* have we already been marked as finished? */
	if (transaction->finished) {
		g_warning ("Already finished");
		return;
	}

	/* Loop through the packages and build the signal emissions. */
	for (guint i = 0; i < package_array->len; i++) {
		PkPackage *item = g_ptr_array_index (package_array, i);
		const gchar *role_text;
		PkInfoEnum info;
		const gchar *package_id;
		const gchar *summary = NULL;

		/* check the backend is doing the right thing */
		info = pk_package_get_info (item);
		if (transaction->role == PK_ROLE_ENUM_INSTALL_PACKAGES ||
		    transaction->role == PK_ROLE_ENUM_UPDATE_PACKAGES) {
			if (info == PK_INFO_ENUM_INSTALLED) {
				role_text = pk_role_enum_to_string (transaction->role);
				g_warning ("%s emitted 'installed' rather than 'installing'",
					   role_text);
				continue;
			}
		}

		/* check we are respecting the filters */
		if (pk_bitfield_contain (transaction->cached_filters,
					 PK_FILTER_ENUM_NOT_INSTALLED)) {
			if (info == PK_INFO_ENUM_INSTALLED) {
				role_text = pk_role_enum_to_string (transaction->role);
				g_warning ("%s emitted package that was installed when "
					   "the ~installed filter is in place",
					   role_text);
				continue;
			}
		}
		if (pk_bitfield_contain (transaction->cached_filters, PK_FILTER_ENUM_INSTALLED)) {
			if (info == PK_INFO_ENUM_AVAILABLE || info == PK_INFO_ENUM_RESIDUAL) {
				role_text = pk_role_enum_to_string (transaction->role);
				g_warning ("%s emitted package that was ~installed when "
					   "the installed filter is in place",
					   role_text);
				continue;
			}
		}

		/* replaces an earlier result for the same package */
		pk_results_add_package (transaction->results, item);

		/* emit */
		package_id = pk_package_get_id (item);
		summary = pk_package_get_summary (item);
		if (transaction->role != PK_ROLE_ENUM_GET_PACKAGES) {
			g_debug ("emit package %s, %s, %s",
				 pk_info_enum_to_string (info),
				 package_id,
				 summary);
		}

		g_variant_builder_add (&builder,
				       "(uuss)",
				       info,
				       pk_package_get_update_severity (item),
				       package_id,
				       summary ? summary : "");
		n_added_packages++;
		n_in_batch++;

		/* emit a full batch and start a new one */
		if (n_in_batch >= PK_TRANSACTION_PACKAGES_BATCH_SIZE) {
			pk_transaction_emit_packages_batch (transaction, &builder);
			g_variant_builder_init (&builder, G_VARIANT_TYPE ("a(uuss)"));
			n_in_batch = 0;
		}
	}

	if (n_added_packages == 0) {
		g_debug ("Empty package array");
		return;
	}

	/* emit the remaining packages */
	if (n_in_batch > 0)
		pk_transaction_emit_packages_batch (transaction, &builder);
}

static void
pk_transaction_package_cb (PkBackend *backend, PkPackage *item, PkTransaction *transaction)
{
	g_autoptr(GPtrArray) package_array = NULL;

	package_array = g_ptr_array_new_with_free_func (g_object_unref);
	g_ptr_array_add (package_array, g_object_ref (item));
	pk_transaction_packages_cb (backend, package_array, transaction);
}

/**
 * pk_transaction_repo_detail_emit:
 * @transaction: the transaction that reports the repository
 * @item: the repository
 * @configured: whether the repository is one that is configured on the system
 *
 * Adds a repository to the results of the transaction and queues it for
 * emission. Only a repository that exists on the system has a state to
 * report, so `enabled` is left out for one that was only read from a
 * repository file.
 **/
static void
pk_transaction_repo_detail_emit (PkTransaction *transaction,
				 PkRepoDetail *item,
				 gboolean configured)
{
	GVariantBuilder dict;
	/* add to results */
	pk_results_add_repo_detail (transaction->results, item);

	/* queue for emission */
	g_variant_builder_init (&dict, G_VARIANT_TYPE ("a{sv}"));
	pk_transaction_dict_add_string (&dict, "name", pk_repo_detail_get_name (item));
	if (configured)
		g_variant_builder_add (&dict,
				       "{sv}",
				       "enabled",
				       g_variant_new_boolean (pk_repo_detail_get_enabled (item)));
	pk_transaction_dict_add_string (&dict, "vendor", pk_repo_detail_get_vendor (item));
	pk_transaction_dict_add_string (&dict, "homepage", pk_repo_detail_get_homepage (item));
	pk_transaction_dict_add_string (&dict, "help-url", pk_repo_detail_get_help_url (item));
	pk_transaction_dict_add_string (&dict, "url", pk_repo_detail_get_url (item));
	pk_transaction_dict_add_string (&dict, "url-host", pk_repo_detail_get_url_host (item));
	pk_transaction_dict_add_strv (&dict,
				      "suggested-packages",
				      (gchar **) pk_repo_detail_get_suggested_packages (item));
	pk_transaction_dict_add_strv (&dict,
				      "key-fingerprints",
				      (gchar **) pk_repo_detail_get_key_fingerprints (item));
	pk_transaction_dict_add_strv (&dict,
				      "key-checksums",
				      (gchar **) pk_repo_detail_get_key_checksums (item));
	pk_transaction_results_batch_add (transaction,
					  "RepoDetails",
					  &transaction->repo_details_batch,
					  &transaction->repo_details_batch_len,
					  pk_repo_detail_get_id (item),
					  &dict);
}

static void
pk_transaction_repo_detail_cb (PkBackend *backend, PkRepoDetail *item, PkTransaction *transaction)
{
	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	pk_transaction_repo_detail_emit (transaction, item, TRUE);
}

static void
pk_transaction_signing_key_required_cb (PkBackend *backend,
					PkSigningKeyRequired *item,
					PkTransaction *transaction)
{
	/* the properties of the item and their keys in the signal are the same */
	static const gchar *const keys[] = { "package-id",   "repo-id", "key-url",
					     "key-userid",   "key-id",	"key-fingerprint",
					     "key-timestamp" };
	GVariantBuilder dict;

	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	/* add to results */
	pk_results_add_signing_key_required (transaction->results, item);

	/* emit, leaving out what the backend did not tell us */
	g_variant_builder_init (&dict, G_VARIANT_TYPE_VARDICT);
	for (guint i = 0; i < G_N_ELEMENTS (keys); i++) {
		g_autofree gchar *value = NULL;

		g_object_get (item, keys[i], &value, NULL);
		if (value != NULL && value[0] != '\0')
			g_variant_builder_add (&dict,
					       "{sv}",
					       keys[i],
					       g_variant_new_string (value));
	}
	g_debug ("emitting signing-key-required");
	g_dbus_connection_emit_signal (transaction->connection,
				       NULL,
				       transaction->tid,
				       PK_DBUS_INTERFACE_TRANSACTION,
				       "SigningKeyRequired",
				       g_variant_new ("(a{sv})", &dict),
				       NULL);

	/* we should mark this transaction so that we finish with a special code */
	transaction->emit_signing_key_required = TRUE;
}

static void
pk_transaction_eula_required_cb (PkBackend *backend,
				 PkEulaRequired *item,
				 PkTransaction *transaction)
{
	const gchar *eula_id;
	const gchar *package_id;
	const gchar *vendor_name;
	const gchar *license_agreement;

	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	/* add to results */
	pk_results_add_eula_required (transaction->results, item);

	/* get data */
	eula_id = pk_eula_required_get_eula_id (item);
	package_id = pk_eula_required_get_package_id (item);
	vendor_name = pk_eula_required_get_vendor_name (item);
	license_agreement = pk_eula_required_get_license_agreement (item);

	/* emit */
	g_debug ("emitting eula-required %s, %s, %s, %s",
		 eula_id,
		 package_id,
		 vendor_name,
		 license_agreement);
	g_dbus_connection_emit_signal (
	    transaction->connection,
	    NULL,
	    transaction->tid,
	    PK_DBUS_INTERFACE_TRANSACTION,
	    "EulaRequired",
	    g_variant_new ("(ssss)",
			   eula_id,
			   package_id,
			   vendor_name != NULL ? vendor_name : "",
			   license_agreement != NULL ? license_agreement : ""),
	    NULL);

	/* we should mark this transaction so that we finish with a special code */
	transaction->emit_eula_required = TRUE;
}

static void
pk_transaction_require_restart_cb (PkBackend *backend,
				   PkRequireRestart *item,
				   PkTransaction *transaction)
{
	PkRequireRestart *item_tmp;
	gboolean found = FALSE;
	guint i;
	PkRestartEnum restart;
	g_autofree gchar *package_id = NULL;
	g_autoptr(GPtrArray) array = NULL;

	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	/* get data */
	g_object_get (item, "package-id", &package_id, "restart", &restart, NULL);

	/* filter out duplicates, unless the restart became more severe */
	array = pk_results_get_require_restart_array (transaction->results);
	for (i = 0; i < array->len; i++) {
		g_autofree gchar *package_id_tmp = NULL;
		PkRestartEnum restart_tmp;
		item_tmp = g_ptr_array_index (array, i);
		g_object_get (item_tmp,
			      "package-id",
			      &package_id_tmp,
			      "restart",
			      &restart_tmp,
			      NULL);
		if (g_strcmp0 (package_id, package_id_tmp) == 0 && restart_tmp >= restart) {
			found = TRUE;
			break;
		}
	}

	/* ignore */
	if (found) {
		g_debug ("ignoring %s (%s) as already sent",
			 pk_restart_enum_to_string (restart),
			 package_id);
		return;
	}

	/* add to results */
	pk_results_add_require_restart (transaction->results, item);

	/* remember a required system restart until the next boot */
	if (restart == PK_RESTART_ENUM_SYSTEM &&
	    !pk_bitfield_contain (transaction->cached_transaction_flags,
				  PK_TRANSACTION_FLAG_ENUM_SIMULATE) &&
	    !pk_bitfield_contain (transaction->cached_transaction_flags,
				  PK_TRANSACTION_FLAG_ENUM_SCHEDULE_OFFLINE)) {
		g_autoptr(GError) error = NULL;
		if (!pk_util_reboot_state_add (transaction->conf, package_id, &error))
			g_warning ("failed to record required restart: %s", error->message);
	}

	/* emit */
	g_debug ("emitting require-restart %s, '%s'",
		 pk_restart_enum_to_string (restart),
		 package_id);
	g_dbus_connection_emit_signal (transaction->connection,
				       NULL,
				       transaction->tid,
				       PK_DBUS_INTERFACE_TRANSACTION,
				       "RequireRestart",
				       g_variant_new ("(us)", restart, package_id),
				       NULL);
}

static void
pk_transaction_status_changed_cb (PkBackendJob *job,
				  PkStatusEnum status,
				  PkTransaction *transaction)
{
	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	/* don't proxy this on the bus, just for use internal */
	if (status == PK_STATUS_ENUM_WAIT)
		return;

	/* have we already been marked as finished? */
	if (transaction->finished) {
		g_warning ("Already finished, so can't proxy status %s",
			   pk_status_enum_to_string (status));
		return;
	}

	pk_transaction_status_changed_emit (transaction, status);
}

static void
pk_transaction_emit_update_details_batch (PkTransaction *transaction, GVariantBuilder *builder)
{
	g_autoptr(GError) error = NULL;

	/* this consumes @builder, which has to be re-initialized to be used again */
	if (!g_dbus_connection_emit_signal (transaction->connection,
					    NULL,
					    transaction->tid,
					    PK_DBUS_INTERFACE_TRANSACTION,
					    "UpdateDetails",
					    g_variant_new ("(a(sa{sv}))", builder),
					    &error))
		g_warning ("Failed to emit UpdateDetails signal: %s", error->message);
}

/**
 * pk_transaction_issues_to_variant:
 * @issues: (element-type PkIssue): a #GPtrArray of #PkIssue
 *
 * Build the `issues` value of an update detail as `aa{sv}`
 */
static GVariant *
pk_transaction_issues_to_variant (GPtrArray *issues)
{
	GVariantBuilder builder;

	g_variant_builder_init (&builder, G_VARIANT_TYPE ("aa{sv}"));
	for (guint i = 0; i < issues->len; i++) {
		PkIssue *issue = g_ptr_array_index (issues, i);
		GVariantBuilder dict;

		g_variant_builder_init (&dict, G_VARIANT_TYPE ("a{sv}"));
		g_variant_builder_add (&dict,
				       "{sv}",
				       "kind",
				       g_variant_new_uint32 (pk_issue_get_kind (issue)));
		g_variant_builder_add (&dict,
				       "{sv}",
				       "url",
				       g_variant_new_string (pk_issue_get_url (issue)));
		if (pk_issue_get_id (issue) != NULL)
			g_variant_builder_add (&dict,
					       "{sv}",
					       "id",
					       g_variant_new_string (pk_issue_get_id (issue)));
		if (pk_issue_get_title (issue) != NULL)
			g_variant_builder_add (&dict,
					       "{sv}",
					       "title",
					       g_variant_new_string (pk_issue_get_title (issue)));
		g_variant_builder_add_value (&builder, g_variant_builder_end (&dict));
	}

	return g_variant_builder_end (&builder);
}

static void
pk_transaction_dict_add_string (GVariantBuilder *dict, const gchar *key, const gchar *value)
{
	if (value != NULL && value[0] != '\0')
		g_variant_builder_add (dict, "{sv}", key, g_variant_new_string (value));
}

static void
pk_transaction_dict_add_strv (GVariantBuilder *dict, const gchar *key, gchar **value)
{
	if (value != NULL && value[0] != NULL)
		g_variant_builder_add (dict,
				       "{sv}",
				       key,
				       g_variant_new_strv ((const gchar *const *) value, -1));
}

static void
pk_transaction_system_upgrade_cb (PkBackendJob *job,
				  PkSystemUpgrade *item,
				  PkTransaction *transaction)
{
	const gchar *id = pk_system_upgrade_get_id (item);
	const gchar *os_id;
	g_auto(GVariantBuilder) dict = G_VARIANT_BUILDER_INIT (G_VARIANT_TYPE ("a{sv}"));
	g_autoptr(GError) error = NULL;

	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	/* the ID must be acceptable to UpgradeSystem later on */
	if (!pk_transaction_upgrade_id_validate (id, &error)) {
		g_warning ("ignoring OS upgrade reported by the backend: %s", error->message);
		return;
	}

	/* an upgrade that does not name its OS is one of the running OS */
	os_id = pk_system_upgrade_get_os_id (item);
	if (os_id == NULL || os_id[0] == '\0') {
		g_autofree gchar *host_os_id = NULL;
		g_autoptr(GError) error_local = NULL;

		host_os_id = pk_get_os_appstream_id (&error_local);
		if (host_os_id != NULL)
			g_object_set (item, "os-id", host_os_id, NULL);
		else
			g_debug ("cannot determine the OS component ID: %s", error_local->message);
	}

	/* add to results */
	pk_results_add_system_upgrade (transaction->results, item);

	/* emit */
	g_debug ("emitting system-upgrade %s", id);
	g_variant_builder_add (&dict, "{sv}", "id", g_variant_new_string (id));
	pk_transaction_dict_add_string (&dict, "os-id", pk_system_upgrade_get_os_id (item));
	pk_transaction_dict_add_string (&dict, "version", pk_system_upgrade_get_version (item));
	pk_transaction_dict_add_string (&dict, "name", pk_system_upgrade_get_name (item));
	pk_transaction_dict_add_string (&dict, "summary", pk_system_upgrade_get_summary (item));
	if (pk_system_upgrade_get_kind (item) != PK_RELEASE_KIND_ENUM_UNKNOWN)
		g_variant_builder_add (&dict,
				       "{sv}",
				       "kind",
				       g_variant_new_uint32 (pk_system_upgrade_get_kind (item)));
	if (pk_system_upgrade_get_download_size (item) > 0)
		g_variant_builder_add (
		    &dict,
		    "{sv}",
		    "download-size",
		    g_variant_new_uint64 (pk_system_upgrade_get_download_size (item)));
	pk_transaction_dict_add_string (&dict, "url", pk_system_upgrade_get_url (item));
	g_dbus_connection_emit_signal (transaction->connection,
				       NULL,
				       transaction->tid,
				       PK_DBUS_INTERFACE_TRANSACTION,
				       "SystemUpgrade",
				       g_variant_new ("(a{sv})", &dict),
				       NULL);
}

static void
pk_transaction_update_details_cb (
    PkBackend *backend,
    GPtrArray *update_details_array, /* (element-type PkUpdateDetail) */
    PkTransaction *transaction)
{
	g_auto(GVariantBuilder) builder = G_VARIANT_BUILDER_INIT (G_VARIANT_TYPE ("a(sa{sv})"));
	guint n_in_batch = 0;

	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	if (update_details_array->len == 0) {
		g_debug ("Empty update details array");
		return;
	}

	/* Loop through the update details and build the signal emissions. */
	for (guint i = 0; i < update_details_array->len; i++) {
		PkUpdateDetail *item = g_ptr_array_index (update_details_array, i);
		GPtrArray *issues;
		GVariantBuilder dict;

		/* add to results */
		pk_results_add_update_detail (transaction->results, item);

		/* emit */
		g_debug ("emitting update-detail for %s", pk_update_detail_get_package_id (item));
		g_variant_builder_init (&dict, G_VARIANT_TYPE ("a{sv}"));
		pk_transaction_dict_add_strv (&dict,
					      "updates",
					      pk_update_detail_get_updates (item));
		pk_transaction_dict_add_strv (&dict,
					      "obsoletes",
					      pk_update_detail_get_obsoletes (item));
		issues = pk_update_detail_get_issues (item);
		if (issues != NULL && issues->len > 0)
			g_variant_builder_add (&dict,
					       "{sv}",
					       "issues",
					       pk_transaction_issues_to_variant (issues));
		if (pk_update_detail_get_restart (item) != PK_RESTART_ENUM_UNKNOWN)
			g_variant_builder_add (
			    &dict,
			    "{sv}",
			    "restart",
			    g_variant_new_uint32 (pk_update_detail_get_restart (item)));
		pk_transaction_dict_add_string (&dict,
						"update-text",
						pk_update_detail_get_update_text (item));
		pk_transaction_dict_add_string (&dict,
						"changelog",
						pk_update_detail_get_changelog (item));
		if (pk_update_detail_get_state (item) != PK_UPDATE_STATE_ENUM_UNKNOWN)
			g_variant_builder_add (
			    &dict,
			    "{sv}",
			    "state",
			    g_variant_new_uint32 (pk_update_detail_get_state (item)));
		pk_transaction_dict_add_string (&dict,
						"time-issued",
						pk_update_detail_get_time_issued (item));
		g_variant_builder_add (&builder,
				       "(sa{sv})",
				       pk_update_detail_get_package_id (item),
				       &dict);
		n_in_batch++;

		/* emit a full batch and start a new one */
		if (n_in_batch >= PK_TRANSACTION_UPDATE_DETAILS_BATCH_SIZE) {
			pk_transaction_emit_update_details_batch (transaction, &builder);
			g_variant_builder_init (&builder, G_VARIANT_TYPE ("a(sa{sv})"));
			n_in_batch = 0;
		}
	}

	/* emit the remaining update details */
	if (n_in_batch > 0)
		pk_transaction_emit_update_details_batch (transaction, &builder);
}

static gboolean
pk_transaction_set_session_state (PkTransaction *transaction, GError **error)
{
	g_autofree gchar *cmdline = NULL;
	g_autofree gchar *session = NULL;
	g_autoptr(PkProxySettings) proxy = NULL;

	/* the proxy registered for the caller's session, if any */
	if (!pk_dbus_connect (transaction->dbus, error))
		return FALSE;
	session = pk_dbus_get_session (transaction->dbus, transaction->sender);
	if (!pk_proxy_store_load (transaction->conf,
				  transaction->client_uid,
				  session,
				  &proxy,
				  error))
		return FALSE;
	if (proxy != NULL) {
		pk_backend_job_set_proxy (transaction->job,
					  proxy->http,
					  proxy->https,
					  proxy->ftp,
					  proxy->socks,
					  proxy->no_proxy,
					  proxy->pac);
	}

	/* try to set the new uid and cmdline */
	cmdline = g_strdup_printf ("PackageKit: %s", pk_role_enum_to_string (transaction->role));
	pk_backend_job_set_uid (transaction->job, transaction->client_uid);
	pk_backend_job_set_cmdline (transaction->job, cmdline);
	return TRUE;
}

static void
pk_transaction_speed_cb (PkBackendJob *job, guint64 *speed, PkTransaction *transaction)
{
	if (transaction->speed == *speed)
		return;

	transaction->speed = *speed;

	schedule_progress_changed (transaction);
}

static void
pk_transaction_download_size_remaining_cb (PkBackendJob *job,
					   guint64 *download_size_remaining,
					   PkTransaction *transaction)
{
	if (transaction->download_size_remaining == *download_size_remaining)
		return;

	transaction->download_size_remaining = *download_size_remaining;

	schedule_progress_changed (transaction);
}

static void
pk_transaction_percentage_cb (PkBackendJob *job, guint percentage, PkTransaction *transaction)
{
	if (transaction->percentage == percentage)
		return;

	transaction->percentage = percentage;

	schedule_progress_changed (transaction);
}

gboolean
pk_transaction_run (PkTransaction *transaction)
{
	GError *error = NULL;
	PkExitEnum exit_status;

	g_return_val_if_fail (PK_IS_TRANSACTION (transaction), FALSE);
	g_return_val_if_fail (transaction->tid != NULL, FALSE);
	g_return_val_if_fail (transaction->backend != NULL, FALSE);

	/* we are no longer waiting, we are setting up */
	pk_transaction_status_changed_emit (transaction, PK_STATUS_ENUM_SETUP);

	/* set proxy */
	if (!pk_transaction_set_session_state (transaction, &error)) {
		g_debug ("failed to set the session state (non-fatal): %s", error->message);
		g_clear_error (&error);
	}

	/* already cancelled? */
	exit_status = pk_backend_job_get_exit_code (transaction->job);
	if (exit_status == PK_EXIT_ENUM_CANCELLED ||
	    exit_status == PK_EXIT_ENUM_CANCELLED_PRIORITY) {
		pk_transaction_finished_emit (transaction, exit_status, 0);
		return TRUE;
	}

	/* run the job */
	pk_backend_start_job (transaction->backend, transaction->job);

	/* is an error code set? */
	if (pk_backend_job_get_is_error_set (transaction->job)) {
		exit_status = pk_backend_job_get_exit_code (transaction->job);
		pk_transaction_finished_emit (transaction, exit_status, 0);
		/* do not fail the transaction */
	}

	/* check if we should skip this transaction */
	if (pk_backend_job_get_exit_code (transaction->job) == PK_EXIT_ENUM_SKIP_TRANSACTION) {
		pk_transaction_finished_emit (transaction, PK_EXIT_ENUM_SUCCESS, 0);
		/* do not fail the transaction */
	}

	/* set the role */
	pk_backend_job_set_role (transaction->job, transaction->role);
	g_debug ("setting role for %s to %s",
		 transaction->tid,
		 pk_role_enum_to_string (transaction->role));

	/* reset after the pre-transaction checks */
	pk_backend_job_set_percentage (transaction->job, PK_BACKEND_PERCENTAGE_INVALID);

	/* connect signal to receive backend lock changes */
	pk_backend_job_set_vfunc (transaction->job,
				  PK_BACKEND_SIGNAL_LOCKED_CHANGED,
				  PK_BACKEND_JOB_VFUNC (pk_transaction_locked_changed_cb),
				  transaction);
	pk_backend_job_set_vfunc (transaction->job,
				  PK_BACKEND_SIGNAL_ALLOW_CANCEL,
				  PK_BACKEND_JOB_VFUNC (pk_transaction_allow_cancel_cb),
				  transaction);
	pk_backend_job_set_vfunc (transaction->job,
				  PK_BACKEND_SIGNAL_DETAILS,
				  PK_BACKEND_JOB_VFUNC (pk_transaction_details_cb),
				  transaction);
	pk_backend_job_set_vfunc (transaction->job,
				  PK_BACKEND_SIGNAL_ERROR_CODE,
				  PK_BACKEND_JOB_VFUNC (pk_transaction_error_code_cb),
				  transaction);
	pk_backend_job_set_vfunc (transaction->job,
				  PK_BACKEND_SIGNAL_FILES,
				  PK_BACKEND_JOB_VFUNC (pk_transaction_files_cb),
				  transaction);
	pk_backend_job_set_vfunc (transaction->job,
				  PK_BACKEND_SIGNAL_SYSTEM_UPGRADE,
				  PK_BACKEND_JOB_VFUNC (pk_transaction_system_upgrade_cb),
				  transaction);
	pk_backend_job_set_vfunc (transaction->job,
				  PK_BACKEND_SIGNAL_FINISHED,
				  PK_BACKEND_JOB_VFUNC (pk_transaction_finished_cb),
				  transaction);
	pk_backend_job_set_vfunc (transaction->job,
				  PK_BACKEND_SIGNAL_PACKAGE,
				  PK_BACKEND_JOB_VFUNC (pk_transaction_package_cb),
				  transaction);
	pk_backend_job_set_vfunc (transaction->job,
				  PK_BACKEND_SIGNAL_PACKAGES,
				  PK_BACKEND_JOB_VFUNC (pk_transaction_packages_cb),
				  transaction);
	pk_backend_job_set_vfunc (transaction->job,
				  PK_BACKEND_SIGNAL_ITEM_PROGRESS,
				  PK_BACKEND_JOB_VFUNC (pk_transaction_item_progress_cb),
				  transaction);
	pk_backend_job_set_vfunc (transaction->job,
				  PK_BACKEND_SIGNAL_PERCENTAGE,
				  PK_BACKEND_JOB_VFUNC (pk_transaction_percentage_cb),
				  transaction);
	pk_backend_job_set_vfunc (transaction->job,
				  PK_BACKEND_SIGNAL_SPEED,
				  PK_BACKEND_JOB_VFUNC (pk_transaction_speed_cb),
				  transaction);
	pk_backend_job_set_vfunc (transaction->job,
				  PK_BACKEND_SIGNAL_DOWNLOAD_SIZE_REMAINING,
				  PK_BACKEND_JOB_VFUNC (pk_transaction_download_size_remaining_cb),
				  transaction);
	pk_backend_job_set_vfunc (transaction->job,
				  PK_BACKEND_SIGNAL_REPO_DETAIL,
				  PK_BACKEND_JOB_VFUNC (pk_transaction_repo_detail_cb),
				  transaction);
	pk_backend_job_set_vfunc (transaction->job,
				  PK_BACKEND_SIGNAL_SIGNING_KEY_REQUIRED,
				  PK_BACKEND_JOB_VFUNC (pk_transaction_signing_key_required_cb),
				  transaction);
	pk_backend_job_set_vfunc (transaction->job,
				  PK_BACKEND_SIGNAL_EULA_REQUIRED,
				  PK_BACKEND_JOB_VFUNC (pk_transaction_eula_required_cb),
				  transaction);
	pk_backend_job_set_vfunc (transaction->job,
				  PK_BACKEND_SIGNAL_REQUIRE_RESTART,
				  PK_BACKEND_JOB_VFUNC (pk_transaction_require_restart_cb),
				  transaction);
	pk_backend_job_set_vfunc (transaction->job,
				  PK_BACKEND_SIGNAL_STATUS_CHANGED,
				  PK_BACKEND_JOB_VFUNC (pk_transaction_status_changed_cb),
				  transaction);
	pk_backend_job_set_vfunc (transaction->job,
				  PK_BACKEND_SIGNAL_UPDATE_DETAILS,
				  PK_BACKEND_JOB_VFUNC (pk_transaction_update_details_cb),
				  transaction);

	/* do the correct action with the cached parameters */
	switch (transaction->role) {
	case PK_ROLE_ENUM_GET_DEPENDENCIES:
		pk_backend_get_dependencies (transaction->backend,
					     transaction->job,
					     transaction->cached_filters,
					     transaction->cached_package_ids,
					     transaction->cached_force);
		break;
	case PK_ROLE_ENUM_GET_UPDATE_DETAIL:
		pk_backend_get_update_detail (transaction->backend,
					      transaction->job,
					      transaction->cached_package_ids);
		break;
	case PK_ROLE_ENUM_RESOLVE:
		pk_backend_resolve (transaction->backend,
				    transaction->job,
				    transaction->cached_filters,
				    transaction->cached_package_ids);
		break;
	case PK_ROLE_ENUM_DOWNLOAD_PACKAGES:
		pk_backend_download_packages (transaction->backend,
					      transaction->job,
					      transaction->cached_package_ids,
					      transaction->cached_directory);
		break;
	case PK_ROLE_ENUM_GET_DETAILS:
		pk_backend_get_details (transaction->backend,
					transaction->job,
					transaction->cached_package_ids);
		break;
	case PK_ROLE_ENUM_GET_DETAILS_LOCAL:
		pk_backend_get_details_local (transaction->backend,
					      transaction->job,
					      transaction->cached_fds);
		break;
	case PK_ROLE_ENUM_GET_FILES_LOCAL:
		pk_backend_get_files_local (transaction->backend,
					    transaction->job,
					    transaction->cached_fds);
		break;
	case PK_ROLE_ENUM_GET_SYSTEM_UPGRADES:
		pk_backend_get_system_upgrades (transaction->backend, transaction->job);
		break;
	case PK_ROLE_ENUM_GET_FILES:
		pk_backend_get_files (transaction->backend,
				      transaction->job,
				      transaction->cached_package_ids);
		break;
	case PK_ROLE_ENUM_GET_DEPENDENTS:
		pk_backend_get_dependents (transaction->backend,
					   transaction->job,
					   transaction->cached_filters,
					   transaction->cached_package_ids,
					   transaction->cached_force);
		break;
	case PK_ROLE_ENUM_WHAT_PROVIDES:
		pk_backend_what_provides (transaction->backend,
					  transaction->job,
					  transaction->cached_filters,
					  transaction->cached_values);
		break;
	case PK_ROLE_ENUM_GET_UPDATES:
		pk_backend_get_updates (transaction->backend,
					transaction->job,
					transaction->cached_filters);
		break;
	case PK_ROLE_ENUM_GET_PACKAGES:
		pk_backend_get_packages (transaction->backend,
					 transaction->job,
					 transaction->cached_filters);
		break;
	case PK_ROLE_ENUM_SEARCH_DETAILS:
		pk_backend_search_details (transaction->backend,
					   transaction->job,
					   transaction->cached_filters,
					   transaction->cached_values);
		break;
	case PK_ROLE_ENUM_SEARCH_FILE:
		pk_backend_search_files (transaction->backend,
					 transaction->job,
					 transaction->cached_filters,
					 transaction->cached_values);
		break;
	case PK_ROLE_ENUM_SEARCH_GROUP:
		pk_backend_search_groups (transaction->backend,
					  transaction->job,
					  transaction->cached_filters,
					  transaction->cached_values);
		break;
	case PK_ROLE_ENUM_SEARCH_NAME:
		pk_backend_search_names (transaction->backend,
					 transaction->job,
					 transaction->cached_filters,
					 transaction->cached_values);
		break;
	case PK_ROLE_ENUM_INSTALL_PACKAGES:
		pk_backend_install_packages (transaction->backend,
					     transaction->job,
					     transaction->cached_transaction_flags,
					     transaction->cached_package_ids);
		break;
	case PK_ROLE_ENUM_INSTALL_FILES:
		pk_backend_install_files (transaction->backend,
					  transaction->job,
					  transaction->cached_transaction_flags,
					  transaction->cached_fds);
		break;
	case PK_ROLE_ENUM_TRUST_SIGNING_KEY:
		pk_backend_trust_signing_key (transaction->backend,
					      transaction->job,
					      transaction->cached_key_id,
					      transaction->cached_repo_id);
		break;
	case PK_ROLE_ENUM_REFRESH_CACHE:
		pk_backend_refresh_cache (transaction->backend,
					  transaction->job,
					  transaction->cached_force);
		break;
	case PK_ROLE_ENUM_REMOVE_PACKAGES:
		pk_backend_remove_packages (transaction->backend,
					    transaction->job,
					    transaction->cached_transaction_flags,
					    transaction->cached_package_ids);
		break;
	case PK_ROLE_ENUM_UPDATE_PACKAGES:
		pk_backend_update_packages (transaction->backend,
					    transaction->job,
					    transaction->cached_transaction_flags,
					    transaction->cached_package_ids);
		break;
	case PK_ROLE_ENUM_GET_REPO_LIST:
		pk_backend_get_repo_list (transaction->backend,
					  transaction->job,
					  transaction->cached_filters);
		break;
	case PK_ROLE_ENUM_REPO_ENABLE:
		pk_backend_repo_enable (transaction->backend,
					transaction->job,
					transaction->cached_repo_id,
					transaction->cached_enabled);
		break;
	case PK_ROLE_ENUM_REPO_SET_DATA:
		pk_backend_repo_set_data (transaction->backend,
					  transaction->job,
					  transaction->cached_repo_id,
					  transaction->cached_parameter,
					  transaction->cached_value);
		break;
	case PK_ROLE_ENUM_REPO_REMOVE:
		pk_backend_repo_remove (transaction->backend,
					transaction->job,
					transaction->cached_transaction_flags,
					transaction->cached_repo_id,
					transaction->cached_autoremove);
		break;
	case PK_ROLE_ENUM_REPO_INSTALL:
		pk_backend_repo_install (transaction->backend,
					 transaction->job,
					 transaction->cached_transaction_flags,
					 transaction->cached_repo_id,
					 pk_transaction_repo_install_build_repo (transaction),
					 pk_repo_file_plan_get_extra (transaction->repo_plan));
		break;
	case PK_ROLE_ENUM_UPGRADE_SYSTEM:
		pk_backend_upgrade_system (transaction->backend,
					   transaction->job,
					   transaction->cached_transaction_flags,
					   transaction->cached_value);
		break;
	case PK_ROLE_ENUM_REPAIR_SYSTEM:
		pk_backend_repair_system (transaction->backend,
					  transaction->job,
					  transaction->cached_transaction_flags);
		break;
	/* handled in the engine without a transaction */
	case PK_ROLE_ENUM_CANCEL:
	case PK_ROLE_ENUM_GET_HISTORY:
	case PK_ROLE_ENUM_ACCEPT_EULA:
		g_warning ("role %s should be handled by engine",
			   pk_role_enum_to_string (transaction->role));
		break;
	default:
		g_error ("failed to run as role not assigned");
		return FALSE;
		break;
	}
	return TRUE;
}

const gchar *
pk_transaction_get_tid (PkTransaction *transaction)
{
	g_return_val_if_fail (PK_IS_TRANSACTION (transaction), NULL);
	g_return_val_if_fail (transaction->tid != NULL, NULL);

	return transaction->tid;
}

gboolean
pk_transaction_is_exclusive (PkTransaction *transaction)
{
	g_return_val_if_fail (PK_IS_TRANSACTION (transaction), FALSE);

	return transaction->exclusive;
}

void
pk_transaction_make_exclusive (PkTransaction *transaction)
{
	g_return_if_fail (PK_IS_TRANSACTION (transaction));

	g_debug ("changing transaction to exclusive mode");

	transaction->exclusive = TRUE;
}

static gboolean pk_transaction_cancel_pending (PkTransaction *transaction,
					       PkErrorEnum error_enum,
					       const gchar *details);

/**
 * pk_transaction_caller_vanished:
 *
 * The client that created the transaction is gone from the bus.
 * If the backend has not started to work on the transaction it yet, we drop it.
 * A transaction that is running already is left to finish, as stopping a
 * package manager half way is worse than letting it complete.
 **/
void
pk_transaction_caller_vanished (PkTransaction *transaction)
{
	g_autofree gchar *details = NULL;

	g_return_if_fail (PK_IS_TRANSACTION (transaction));

	if (!transaction->caller_active)
		return;
	transaction->caller_active = FALSE;

	/* emit */
	pk_transaction_emit_property_changed (transaction,
					      "CallerActive",
					      g_variant_new_boolean (transaction->caller_active));

	if (transaction->emitted_finished)
		return;

	details = g_strdup_printf ("%s was dropped as its caller disconnected", transaction->tid);
	if (pk_transaction_cancel_pending (transaction,
					   PK_ERROR_ENUM_TRANSACTION_CANCELLED,
					   details))
		g_debug ("dropped %s, the caller vanished before it was run", transaction->tid);
}

static void
pk_transaction_vanished_cb (GDBusConnection *connection, const gchar *name, gpointer user_data)
{
	pk_transaction_caller_vanished (PK_TRANSACTION (user_data));
}

gboolean
pk_transaction_set_sender (PkTransaction *transaction, const gchar *sender)
{
	g_autoptr(GError) error = NULL;

	g_return_val_if_fail (PK_IS_TRANSACTION (transaction), FALSE);
	g_return_val_if_fail (sender != NULL, FALSE);
	g_return_val_if_fail (transaction->sender == NULL, FALSE);

	g_debug ("setting sender to %s", sender);
	transaction->sender = g_strdup (sender);

	/* The test suite creates transactions for a sender that is not on the
	 * bus (see pk-dbus.c), which would count as vanished right away. */
	if (g_strcmp0 (sender, ":" PK_DBUS_SERVICE) != 0)
		transaction->watch_id = g_bus_watch_name (G_BUS_TYPE_SYSTEM,
							  sender,
							  G_BUS_NAME_WATCHER_FLAGS_NONE,
							  NULL,
							  pk_transaction_vanished_cb,
							  transaction,
							  NULL);

	/* we get the UID of all callers, for authorization and accounting */
	transaction->subject = polkit_system_bus_name_new (sender);
	if (!pk_dbus_connect (transaction->dbus, &error)) {
		g_warning ("cannot get UID: %s", error->message);
		return FALSE;
	}

	/* get uid and pid of the caller */
	if (!pk_dbus_get_uid_pid (transaction->dbus,
				  sender,
				  &transaction->client_uid,
				  &transaction->client_pid)) {
		/* fallback in case our D-Bus does not support GetConnectionCredentials */
		transaction->client_uid = pk_dbus_get_uid (transaction->dbus, sender);
		transaction->client_pid = pk_dbus_get_pid (transaction->dbus, sender);
	}

	/* set in the test suite */
	if (g_strcmp0 (sender, ":" PK_DBUS_SERVICE) == 0) {
		g_debug ("using self-check shortcut");
		transaction->cmdline = g_strdup ("/usr/sbin/packagekit");
	}

	return TRUE;
}

static gboolean
pk_transaction_finished_idle_cb (gpointer user_data)
{
	g_autoptr(PkTransaction) transaction = PK_TRANSACTION (user_data);

	/* already finished, e.g. because it was cancelled or its caller went away */
	if (transaction->emitted_finished)
		return G_SOURCE_REMOVE;

	/* the daemon found a reason to not run the transaction at all */
	if (transaction->daemon_error_code != PK_ERROR_ENUM_UNKNOWN) {
		pk_transaction_daemon_error_emit (transaction,
						  transaction->daemon_error_code,
						  transaction->daemon_error_details);
		pk_results_set_exit_code (transaction->results, PK_EXIT_ENUM_FAILED);
		pk_transaction_status_changed_emit (transaction, PK_STATUS_ENUM_FINISHED);
		pk_transaction_finished_emit (transaction, PK_EXIT_ENUM_FAILED, 0);
		return G_SOURCE_REMOVE;
	}

	/* the results of a transaction that ended are asked for its error, which
	 * is taken as missing if no exit code says that there is none */
	pk_results_set_exit_code (transaction->results, PK_EXIT_ENUM_SUCCESS);
	pk_transaction_status_changed_emit (transaction, PK_STATUS_ENUM_FINISHED);
	pk_transaction_finished_emit (transaction, PK_EXIT_ENUM_SUCCESS, 0);
	return G_SOURCE_REMOVE;
}

/**
 * pk_transaction_strvalidate:
 * @text: The text to check for validity
 *
 * Tests a string to see if it may be dangerous or invalid.
 *
 * Return value: %TRUE if the string is valid
 **/
gboolean
pk_transaction_strvalidate (const gchar *text, GError **error)
{
	guint length;

	/* maximum size is 1024 */
	length = pk_strlen (text, 1024);
	if (length == 0) {
		g_set_error_literal (error,
				     PK_TRANSACTION_ERROR,
				     PK_TRANSACTION_ERROR_INPUT_INVALID,
				     "Invalid input passed to daemon: zero length string");
		return FALSE;
	}
	if (length >= 1024) {
		g_set_error (error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_INPUT_INVALID,
			     "Invalid input passed to daemon: input too long: %u",
			     length);
		return FALSE;
	}

	/* no caller-supplied string (e.g. a search term, which needs no
	 * authorization) has a legitimate use for line or field separators
	 * or terminal escape sequences */
	if (!pk_check_string_safe (text, length)) {
		g_set_error_literal (error,
				     PK_TRANSACTION_ERROR,
				     PK_TRANSACTION_ERROR_INPUT_INVALID,
				     "Invalid input passed to daemon: "
				     "not valid UTF-8 or contains a control character");
		return FALSE;
	}

	return TRUE;
}

/**
 * pk_transaction_identifier_validate:
 * @text: The identifier to check, e.g. a locale or a key ID
 * @what: A human-readable name of the identifier for the error message
 * @error: The #GError to store any failure, or %NULL
 *
 * Tests a caller-supplied identifier. As backends may use it as part of a
 * filesystem path or pass it on to tools in the environment, only a single
 * path segment consisting of a conservative set of ASCII characters is allowed.
 *
 * Return value: %TRUE if the identifier is valid
 **/
static gboolean
pk_transaction_identifier_validate (const gchar *text, const gchar *what, GError **error)
{
	if (!pk_check_path_segment_safe (text, -1, TRUE)) {
		g_set_error (error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_INPUT_INVALID,
			     "Invalid %s passed to daemon",
			     what);
		return FALSE;
	}
	return TRUE;
}

/**
 * pk_transaction_upgrade_id_validate:
 * @upgrade_id: The distribution ID to check, e.g. "fedora-14"
 * @error: The #GError to store any failure, or %NULL
 *
 * Tests a distribution ID for validity.
 *
 * Backends might build privileged filesystem paths out of this string, yet
 * it arrives over D-Bus from an unauthenticated caller, as a simulated system
 * upgrade needs no polkit authorization. Only a conservative set of characters
 * is therefore allowed, so that the ID can never name anything but a single
 * directory entry.
 *
 * Return value: %TRUE if the distribution ID is valid
 **/
gboolean
pk_transaction_upgrade_id_validate (const gchar *upgrade_id, GError **error)
{
	/* catch the empty, overlong and non-UTF-8 cases first */
	if (!pk_transaction_strvalidate (upgrade_id, error))
		return FALSE;

	/* has to start with an alphanumeric, so that it can never be read as an
	 * option, a relative path or a hidden directory */
	if (!g_ascii_isalnum (upgrade_id[0])) {
		g_set_error (error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_INPUT_INVALID,
			     "Invalid distribution ID passed to daemon: "
			     "does not start with an alphanumeric character: %s",
			     upgrade_id);
		return FALSE;
	}

	for (guint i = 0; upgrade_id[i] != '\0'; i++) {
		if (g_ascii_isalnum (upgrade_id[i]))
			continue;
		if (upgrade_id[i] == '.' || upgrade_id[i] == '_' || upgrade_id[i] == '+' ||
		    upgrade_id[i] == '-')
			continue;
		g_set_error (error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_INPUT_INVALID,
			     "Invalid distribution ID passed to daemon: "
			     "invalid character '%c': %s",
			     upgrade_id[i],
			     upgrade_id);
		return FALSE;
	}

	/* no path traversal, even though there is no directory separator left */
	if (strstr (upgrade_id, "..") != NULL) {
		g_set_error (error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_INPUT_INVALID,
			     "Invalid distribution ID passed to daemon: "
			     "contains a path traversal sequence: %s",
			     upgrade_id);
		return FALSE;
	}

	return TRUE;
}

static gboolean
pk_transaction_search_check_item (const gchar *values, GError **error)
{
	guint size;

	/* limit to a 1k chunk */
	if (values == NULL) {
		g_set_error_literal (error,
				     PK_TRANSACTION_ERROR,
				     PK_TRANSACTION_ERROR_SEARCH_INVALID,
				     "Search is null. This isn't supposed to happen...");
		return FALSE;
	}
	size = pk_strlen (values, 1024);
	if (size == 0) {
		g_set_error_literal (error,
				     PK_TRANSACTION_ERROR,
				     PK_TRANSACTION_ERROR_SEARCH_INVALID,
				     "Search string zero length");
		return FALSE;
	}
	if (strstr (values, "*") != NULL) {
		g_set_error_literal (error,
				     PK_TRANSACTION_ERROR,
				     PK_TRANSACTION_ERROR_SEARCH_INVALID,
				     "Invalid search containing '*'");
		return FALSE;
	}
	if (strstr (values, "?") != NULL) {
		g_set_error_literal (error,
				     PK_TRANSACTION_ERROR,
				     PK_TRANSACTION_ERROR_SEARCH_INVALID,
				     "Invalid search containing '?'");
		return FALSE;
	}
	if (size >= 1024) {
		g_set_error_literal (error,
				     PK_TRANSACTION_ERROR,
				     PK_TRANSACTION_ERROR_SEARCH_INVALID,
				     "The search string length is too large");
		return FALSE;
	}
	return pk_transaction_strvalidate (values, error);
}

static gboolean
pk_transaction_search_check (gchar **values, GError **error)
{
	guint i;

	/* check each parameter */
	for (i = 0; values[i] != NULL; i++) {
		if (!pk_transaction_search_check_item (values[i], error))
			return FALSE;
	}
	return TRUE;
}

struct AuthorizeActionsData
{
	PkTransaction *transaction;
	PkRoleEnum role;
	/** Array of policy actions to authorize. They will are processed sequentially,
	 * which can result in several chained callbacks. */
	GPtrArray *actions;
};

static gboolean
pk_transaction_authorize_actions (PkTransaction *transaction, PkRoleEnum role, GPtrArray *actions);

static gboolean
pk_transaction_accept_eula_idle_cb (gpointer user_data)
{
	g_autoptr(PkTransaction) transaction = PK_TRANSACTION (user_data);

	/* already finished, e.g. by a cancel request */
	if (transaction->emitted_finished)
		return G_SOURCE_REMOVE;

	/* cancelled after the authorization succeeded, but before we got here */
	if (g_cancellable_is_cancelled (transaction->cancellable)) {
		pk_transaction_status_changed_emit (transaction, PK_STATUS_ENUM_FINISHED);
		pk_transaction_finished_emit (transaction,
					      pk_backend_job_get_exit_code (transaction->job),
					      0);
		return G_SOURCE_REMOVE;
	}

	g_debug ("accepting EULA %s", transaction->cached_value);
	pk_backend_accept_eula (transaction->backend, transaction->cached_value);
	pk_transaction_finished_emit (transaction, PK_EXIT_ENUM_SUCCESS, 0);
	return G_SOURCE_REMOVE;
}

/**
 * pk_transaction_authorized:
 *
 * Called once the client is allowed to do what it asked for.
 **/
static void
pk_transaction_authorized (PkTransaction *transaction)
{
	guint idle_id;

	if (transaction->role != PK_ROLE_ENUM_ACCEPT_EULA) {
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_READY);
		return;
	}

	/* EULAs are accepted by the daemon itself, and never reach the backend.
	 * We may be called from within the AcceptEula method call, so do this
	 * from an idle callback to not emit ::Finished before the method returned. */
	idle_id = g_idle_add (pk_transaction_accept_eula_idle_cb, g_object_ref (transaction));
	g_source_set_name_by_id (idle_id, "[PkTransaction] accept EULA");
}

static gboolean
pk_transaction_refused_auth_idle_cb (gpointer user_data)
{
	g_autoptr(PkTransaction) transaction = PK_TRANSACTION (user_data);

	pk_transaction_status_changed_emit (transaction, PK_STATUS_ENUM_FINISHED);
	pk_transaction_finished_emit (transaction,
				      pk_backend_job_get_exit_code (transaction->job),
				      0);
	return G_SOURCE_REMOVE;
}

/**
 * pk_transaction_authorize_actions_finished_cb:
 *
 * A callback processing the result of action's authorization done by
 * polkit daemon. If the action was authorized, it pops another
 * from *data->actions* and schedules it for authorization. This continues
 * until an action is denied or all of them are authorized.
 **/
static void
pk_transaction_authorize_actions_finished_cb (GObject *source_object,
					      GAsyncResult *res,
					      struct AuthorizeActionsData *data)
{
	PkTransaction *transaction = data->transaction;
	const gchar *action_id = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(PolkitAuthorizationResult) result = NULL;
	g_assert (data->actions && data->actions->len > 0);

	/* get the first action */
	action_id = g_ptr_array_index (data->actions, 0);

	/* finish the call */
	result = polkit_authority_check_authorization_finish (transaction->authority, res, &error);

	/* failed because the request was cancelled */
	if (g_cancellable_is_cancelled (transaction->cancellable)) {
		PkExitEnum exit_enum = pk_backend_job_get_exit_code (transaction->job);

		/* emit an ::StatusChanged, ::ErrorCode() and then ::Finished() */
		transaction->waiting_for_auth = FALSE;
		pk_transaction_status_changed_emit (data->transaction, PK_STATUS_ENUM_FINISHED);

		/* stopped while the user was being asked for authorization, and
		 * the error was emitted already */
		if (exit_enum != PK_EXIT_ENUM_UNKNOWN) {
			pk_transaction_finished_emit (data->transaction, exit_enum, 0);
			goto out;
		}

		pk_transaction_error_code_emit (
		    data->transaction,
		    PK_ERROR_ENUM_NOT_AUTHORIZED,
		    "The authentication was cancelled due to a timeout.");
		pk_transaction_finished_emit (data->transaction, PK_EXIT_ENUM_FAILED, 0);
		goto out;
	}

	/* failed, maybe polkit is messed up? */
	if (result == NULL) {
		g_autofree gchar *message = NULL;
		transaction->waiting_for_auth = FALSE;
		g_warning ("failed to check for auth: %s", error->message);

		/* emit an ::StatusChanged, ::ErrorCode() and then ::Finished() */
		pk_transaction_status_changed_emit (data->transaction, PK_STATUS_ENUM_FINISHED);
		message = g_strdup_printf ("Failed to check for authentication: %s",
					   error->message);
		pk_transaction_error_code_emit (data->transaction,
						PK_ERROR_ENUM_NOT_AUTHORIZED,
						message);
		pk_transaction_finished_emit (data->transaction, PK_EXIT_ENUM_FAILED, 0);
		goto out;
	}

	/* did not auth */
	if (!polkit_authorization_result_get_is_authorized (result)) {
		transaction->waiting_for_auth = FALSE;
		/* emit an ::StatusChanged, ::ErrorCode() and then ::Finished() */
		pk_transaction_status_changed_emit (data->transaction, PK_STATUS_ENUM_FINISHED);
		pk_transaction_error_code_emit (data->transaction,
						PK_ERROR_ENUM_NOT_AUTHORIZED,
						"Failed to obtain authentication.");
		pk_transaction_finished_emit (data->transaction, PK_EXIT_ENUM_FAILED, 0);
		syslog (LOG_AUTH | LOG_NOTICE,
			"uid %i failed to obtain auth",
			transaction->client_uid);
		goto out;
	}

	if (data->actions->len <= 1) {
		/* authentication finished successfully */
		transaction->waiting_for_auth = FALSE;
		pk_transaction_authorized (data->transaction);
		/* log success too */
		syslog (LOG_AUTH | LOG_INFO,
			"uid %i obtained auth for %s",
			transaction->client_uid,
			action_id);
	} else {
		/* process the rest of actions */
		g_ptr_array_remove_index (data->actions, 0);
		pk_transaction_authorize_actions (data->transaction, data->role, data->actions);
	}

out:
	g_object_unref (data->transaction);
	g_ptr_array_unref (data->actions);
	g_free (data);
}

/**
 * pk_transaction_authorize_actions:
 *
 * Param actions is an array of policy actions that shall be authorized. They
 * will be processed one-by-one until one action is denied or all of them are
 * authorized. Each action results in one asynchronous function call to polkit
 * daemon.
 *
 * Return value: %TRUE if no authorization is required or the first action
 *		is scheduled for processing.
 */
static gboolean
pk_transaction_authorize_actions (PkTransaction *transaction, PkRoleEnum role, GPtrArray *actions)
{
	const gchar *action_id = NULL;
	g_autoptr(PolkitDetails) details = NULL;
	g_autofree gchar *package_ids = NULL;
	GString *string = NULL;
	const gchar *text = NULL;
	struct AuthorizeActionsData *data = NULL;
	PolkitCheckAuthorizationFlags flags;

	if (actions->len <= 0) {
		g_debug ("No authentication required");
		pk_transaction_authorized (transaction);
		return TRUE;
	}
	action_id = g_ptr_array_index (actions, 0);

	/* log */
	syslog (LOG_AUTH | LOG_INFO,
		"uid %i is trying to obtain %s auth (allow_untrusted:%i)",
		transaction->client_uid,
		action_id,
		pk_bitfield_contain (transaction->cached_transaction_flags,
				     PK_TRANSACTION_FLAG_ENUM_ALLOW_UNTRUSTED));

	/* set transaction state */
	pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_WAITING_FOR_AUTH);

	/* stopped as the state changed, so there is nothing to ask for */
	if (g_cancellable_is_cancelled (transaction->cancellable)) {
		g_idle_add (pk_transaction_refused_auth_idle_cb, g_object_ref (transaction));
		return TRUE;
	}

	/* check subject */
	transaction->waiting_for_auth = TRUE;

	/* insert details about the authorization */
	details = polkit_details_new ();

	/* do we have package details? */
	if (transaction->cached_package_ids != NULL)
		package_ids = pk_package_ids_to_string (transaction->cached_package_ids);

	/* save optional stuff */
	if (package_ids != NULL)
		polkit_details_insert (details, "package_ids", package_ids);
	/* let the agent and polkit rules see which key is about to be trusted */
	if (role == PK_ROLE_ENUM_TRUST_SIGNING_KEY && transaction->cached_key_id != NULL)
		polkit_details_insert (details, "key_id", transaction->cached_key_id);
	if (role == PK_ROLE_ENUM_TRUST_SIGNING_KEY && transaction->cached_repo_id != NULL)
		polkit_details_insert (details, "repo_id", transaction->cached_repo_id);
	if (transaction->cmdline != NULL)
		polkit_details_insert (details, "cmdline", transaction->cmdline);

	/* Adding a repository means to trust whoever controls it with the system.
	 * The host is the one thing about a repository file that is not just a
	 * claim, so it comes first, and the vendor is worded as what it is. */
	if (role == PK_ROLE_ENUM_REPO_INSTALL && transaction->repo_file != NULL &&
	    transaction->repo_plan != NULL) {
		polkit_details_insert (details, "repo_id", transaction->cached_repo_id);
		polkit_details_insert (details,
				       "repo_host",
				       pk_repo_file_plan_get_url_host (transaction->repo_plan));
		polkit_details_insert (details,
				       "repo_name",
				       pk_repo_file_get_name (transaction->repo_file));
		polkit_details_insert (details,
				       "vendor",
				       pk_repo_file_get_vendor (transaction->repo_file));
		polkit_details_insert (details, "polkit.icon_name", "emblem-important");
		polkit_details_insert (details, "polkit.gettext_domain", GETTEXT_PACKAGE);
		polkit_details_insert (
		    details,
		    "polkit.message",
		    /* TRANSLATORS: the text of the authentication dialog for adding a
		     * software repository. The parts in $() are replaced by polkit and
		     * must be kept as they are: repo_host is the host name the software is
		     * downloaded from, repo_name and vendor are names from a file which
		     * nobody has verified */
		    N_ ("Authentication is required to add a software repository from "
			"$(repo_host). Software from there will be trusted like the software "
			"of the operating system. The repository calls itself “$(repo_name)” "
			"by “$(vendor)”, which is not verified."));
	}

	/* do not use the default icon and wording for some roles */
	if ((role == PK_ROLE_ENUM_INSTALL_PACKAGES || role == PK_ROLE_ENUM_UPDATE_PACKAGES) &&
	    pk_bitfield_contain (transaction->cached_transaction_flags,
				 PK_TRANSACTION_FLAG_ENUM_ALLOW_UNTRUSTED)) {

		/* don't use the friendly PackageKit icon as this is
		 * might be a ricky authorisation */
		polkit_details_insert (details, "polkit.icon_name", "emblem-important");

		string = g_string_new ("");

		g_string_append (string,
				 g_dgettext (GETTEXT_PACKAGE,
					     /* TRANSLATORS: is not GPG signed */
					     N_ ("The software is not from a trusted source.")));
		g_string_append (string, "\n");

		/* UpdatePackages */
		if (transaction->role == PK_ROLE_ENUM_UPDATE_PACKAGES) {

			/* TRANSLATORS: user has to trust provider -- I know, this sucks */
			text = g_dngettext (GETTEXT_PACKAGE,
					    N_ ("Do not update this package unless you are sure it "
						"is safe to do so."),
					    N_ ("Do not update these packages unless you are sure "
						"it is safe to do so."),
					    g_strv_length (transaction->cached_package_ids));
			g_string_append (string, text);
		}

		/* InstallPackages */
		if (transaction->role == PK_ROLE_ENUM_INSTALL_PACKAGES) {

			/* TRANSLATORS: user has to trust provider -- I know, this sucks */
			text = g_dngettext (GETTEXT_PACKAGE,
					    N_ ("Do not install this package unless you are sure "
						"it is safe to do so."),
					    N_ ("Do not install these packages unless you are sure "
						"it is safe to do so."),
					    g_strv_length (transaction->cached_package_ids));
			g_string_append (string, text);
		}
		if (string->len > 0) {
			polkit_details_insert (details, "polkit.gettext_domain", GETTEXT_PACKAGE);
			polkit_details_insert (details, "polkit.message", string->str);
		}
	}

	data = g_new (struct AuthorizeActionsData, 1);
	data->transaction = g_object_ref (transaction);
	data->role = role;
	data->actions = g_ptr_array_ref (actions);

	/* create if required */
	if (transaction->authority == NULL) {
		g_autoptr(GError) error = NULL;
		transaction->authority = polkit_authority_get_sync (NULL, &error);
		if (transaction->authority == NULL) {
			g_warning ("failed to get polkit authority: %s", error->message);
			return FALSE;
		}
	}

	flags = POLKIT_CHECK_AUTHORIZATION_FLAGS_NONE;
	if (pk_backend_job_get_interactive (transaction->job))
		flags |= POLKIT_CHECK_AUTHORIZATION_FLAGS_ALLOW_USER_INTERACTION;

	g_debug ("authorizing action %s", action_id);
	/* do authorization async */
	polkit_authority_check_authorization (
	    transaction->authority,
	    transaction->subject,
	    action_id,
	    details,
	    flags,
	    transaction->cancellable,
	    (GAsyncReadyCallback) pk_transaction_authorize_actions_finished_cb,
	    data);
	return TRUE;
}

/**
 * pk_transaction_role_to_actions:
 *
 * Produces a list of policy actions needing authorization for given role
 * and transaction flags.
 *
 * Return value: array of policy action ids
 **/
static GPtrArray *
pk_transaction_role_to_actions (PkRoleEnum role, guint64 transaction_flags)
{
	const gchar *policy = NULL;
	GPtrArray *result = NULL;
	gboolean allow_untrusted;
	gboolean check_install_untrusted = FALSE;

	allow_untrusted = pk_bitfield_contain (transaction_flags,
					       PK_TRANSACTION_FLAG_ENUM_ALLOW_UNTRUSTED);

	result = g_ptr_array_new_with_free_func (g_free);
	if (result == NULL)
		return result;

	/* Scheduling an update to be applied offline has actions of its own, so
	 * it can be allowed where updating the running system is not, and the
	 * other way around. No other flag that needs an authorization can be
	 * combined with it, see pk_transaction_check_flags_for_role(). */
	if (pk_bitfield_contain (transaction_flags, PK_TRANSACTION_FLAG_ENUM_SCHEDULE_OFFLINE)) {
		if (allow_untrusted)
			g_ptr_array_add (
			    result,
			    g_strdup ("org.freedesktop.packagekit.package-install-untrusted"));
		g_ptr_array_add (
		    result,
		    g_strdup (role == PK_ROLE_ENUM_UPGRADE_SYSTEM
				  ? "org.freedesktop.packagekit.schedule-offline-upgrade"
				  : "org.freedesktop.packagekit.schedule-offline-update"));
		return result;
	}

	if (allow_untrusted &&
	    (role == PK_ROLE_ENUM_INSTALL_PACKAGES || role == PK_ROLE_ENUM_UPDATE_PACKAGES)) {
		g_ptr_array_add (result,
				 g_strdup ("org.freedesktop.packagekit.package-install-untrusted"));
		check_install_untrusted = TRUE;
	}

	/* a local file is not something the configured repositories offer, the
	 * user brought it along, so installing one has actions of its own */
	if (allow_untrusted && role == PK_ROLE_ENUM_INSTALL_FILES) {
		g_ptr_array_add (
		    result,
		    g_strdup ("org.freedesktop.packagekit.package-file-install-untrusted"));
		check_install_untrusted = TRUE;
	}

	/* upgrading or repairing the system installs packages too, so untrusted
	 * ones need the same authorization here, on top of the one for the role */
	if (allow_untrusted &&
	    (role == PK_ROLE_ENUM_UPGRADE_SYSTEM || role == PK_ROLE_ENUM_REPAIR_SYSTEM)) {
		g_ptr_array_add (result,
				 g_strdup ("org.freedesktop.packagekit.package-install-untrusted"));
	}

	if (role == PK_ROLE_ENUM_INSTALL_PACKAGES &&
	    pk_bitfield_contain (transaction_flags, PK_TRANSACTION_FLAG_ENUM_ALLOW_REINSTALL)) {
		g_ptr_array_add (result, g_strdup ("org.freedesktop.packagekit.package-reinstall"));
	}

	/* purging deletes the data of every package the transaction removes, so it
	 * needs the same authorization as removing packages (RemovePackages already
	 * checks it as its role action) */
	if (role != PK_ROLE_ENUM_REMOVE_PACKAGES &&
	    pk_bitfield_contain (transaction_flags, PK_TRANSACTION_FLAG_ENUM_PURGE)) {
		g_ptr_array_add (result, g_strdup ("org.freedesktop.packagekit.package-remove"));
	}

	if ((role == PK_ROLE_ENUM_INSTALL_PACKAGES || role == PK_ROLE_ENUM_UPDATE_PACKAGES) &&
	    pk_bitfield_contain (transaction_flags, PK_TRANSACTION_FLAG_ENUM_ALLOW_DOWNGRADE)) {
		g_ptr_array_add (result, g_strdup ("org.freedesktop.packagekit.package-downgrade"));
	} else if (!check_install_untrusted) {
		switch (role) {
		case PK_ROLE_ENUM_UPDATE_PACKAGES:
			policy = "org.freedesktop.packagekit.system-update";
			break;
		case PK_ROLE_ENUM_TRUST_SIGNING_KEY:
			policy = "org.freedesktop.packagekit.system-trust-signing-key";
			break;
		case PK_ROLE_ENUM_REPO_ENABLE:
		case PK_ROLE_ENUM_REPO_SET_DATA:
		case PK_ROLE_ENUM_REPO_REMOVE:
			policy = "org.freedesktop.packagekit.system-sources-configure";
			break;
		case PK_ROLE_ENUM_REPO_INSTALL:
			policy = "org.freedesktop.packagekit.system-sources-install";
			break;
		case PK_ROLE_ENUM_REFRESH_CACHE:
			policy = "org.freedesktop.packagekit.system-sources-refresh";
			break;
		case PK_ROLE_ENUM_REMOVE_PACKAGES:
			policy = "org.freedesktop.packagekit.package-remove";
			break;
		case PK_ROLE_ENUM_INSTALL_PACKAGES:
			policy = "org.freedesktop.packagekit.package-install";
			break;
		case PK_ROLE_ENUM_INSTALL_FILES:
			policy = "org.freedesktop.packagekit.package-file-install";
			break;
		case PK_ROLE_ENUM_ACCEPT_EULA:
			policy = "org.freedesktop.packagekit.package-eula-accept";
			break;
		case PK_ROLE_ENUM_UPGRADE_SYSTEM:
			policy = "org.freedesktop.packagekit.upgrade-system";
			break;
		case PK_ROLE_ENUM_REPAIR_SYSTEM:
			policy = "org.freedesktop.packagekit.repair-system";
			break;
		default:
			break;
		}
		if (policy != NULL)
			g_ptr_array_add (result, g_strdup (policy));
	}

	return result;
}

/**
 * pk_transaction_role_supports_only_download:
 *
 * Return whether the ONLY_DOWNLOAD transaction flag is meaningful for a given
 * role, i.e. whether the role may fetch packages from a repository as part of its
 * operation.
 **/
static gboolean
pk_transaction_role_supports_only_download (PkRoleEnum role)
{
	switch (role) {
	case PK_ROLE_ENUM_INSTALL_PACKAGES:
	case PK_ROLE_ENUM_INSTALL_FILES:
	case PK_ROLE_ENUM_UPDATE_PACKAGES:
	case PK_ROLE_ENUM_UPGRADE_SYSTEM:
		return TRUE;
	default:
		return FALSE;
	}
}

/*
 * pk_transaction_check_flags_for_role:
 * @role: the role of the transaction
 * @transaction_flags: the flags the client passed
 * @error: a #GError, or %NULL
 *
 * Refuse transaction flags that have no meaning for @role, so a client does
 * not believe that they had any effect.
 *
 * Returns: %TRUE if all flags are valid for @role
 */
static gboolean
pk_transaction_check_flags_for_role (PkRoleEnum role, PkBitfield transaction_flags, GError **error)
{
	/* ONLY_DOWNLOAD only makes sense for roles that may download packages.
	 * Rejecting it elsewhere prevents the no-auth short-circuit for it from
	 * being allowed on unexpected transactions. */
	if (pk_bitfield_contain (transaction_flags, PK_TRANSACTION_FLAG_ENUM_ONLY_DOWNLOAD) &&
	    !pk_transaction_role_supports_only_download (role)) {
		g_set_error (error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_INPUT_INVALID,
			     "the only-download transaction flag is not valid for role %s",
			     pk_role_enum_to_string (role));
		return FALSE;
	}

	/* The offline update helper applies the update on its own later, with
	 * the flags that are kept for it. So refuse what would get lost on the
	 * way. */
	if (pk_bitfield_contain (transaction_flags, PK_TRANSACTION_FLAG_ENUM_SCHEDULE_OFFLINE)) {
		const PkBitfield allowed = PK_OFFLINE_ALLOWED_TRANSACTION_FLAGS |
					   pk_bitfield_value (
					       PK_TRANSACTION_FLAG_ENUM_SCHEDULE_OFFLINE) |
					   pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_SIMULATE);

		if (role != PK_ROLE_ENUM_UPDATE_PACKAGES && role != PK_ROLE_ENUM_UPGRADE_SYSTEM) {
			g_set_error (
			    error,
			    PK_TRANSACTION_ERROR,
			    PK_TRANSACTION_ERROR_INPUT_INVALID,
			    "the schedule-offline transaction flag is not valid for role %s",
			    pk_role_enum_to_string (role));
			return FALSE;
		}
		if ((transaction_flags & ~allowed) != 0) {
			g_set_error_literal (
			    error,
			    PK_TRANSACTION_ERROR,
			    PK_TRANSACTION_ERROR_INPUT_INVALID,
			    "the schedule-offline transaction flag can only be "
			    "combined with allow-untrusted, autoremove and simulate");
			return FALSE;
		}
	}

	/* purging is a removal modifier, it makes no sense when installing */
	if (pk_bitfield_contain (transaction_flags, PK_TRANSACTION_FLAG_ENUM_PURGE) &&
	    (role == PK_ROLE_ENUM_INSTALL_FILES || role == PK_ROLE_ENUM_INSTALL_PACKAGES)) {
		g_set_error (error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_NOT_SUPPORTED,
			     "the purge transaction flag is not valid for role %s",
			     pk_role_enum_to_string (role));
		return FALSE;
	}

	/* picks what else to remove when removing packages */
	if (pk_bitfield_contain (transaction_flags, PK_TRANSACTION_FLAG_ENUM_REMOVE_DEPENDENTS) &&
	    role != PK_ROLE_ENUM_REMOVE_PACKAGES) {
		g_set_error (error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_NOT_SUPPORTED,
			     "the remove-dependents transaction flag is not valid for role %s",
			     pk_role_enum_to_string (role));
		return FALSE;
	}

	/* only makes sense where packages can become unneeded */
	if (pk_bitfield_contain (transaction_flags, PK_TRANSACTION_FLAG_ENUM_AUTOREMOVE) &&
	    role != PK_ROLE_ENUM_REMOVE_PACKAGES && role != PK_ROLE_ENUM_UPDATE_PACKAGES &&
	    role != PK_ROLE_ENUM_UPGRADE_SYSTEM) {
		g_set_error (error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_NOT_SUPPORTED,
			     "the autoremove transaction flag is not valid for role %s",
			     pk_role_enum_to_string (role));
		return FALSE;
	}

	return TRUE;
}

/*
 * pk_transaction_check_flags_for_backend:
 * @transaction: a #PkTransaction
 * @transaction_flags: the flags the client passed
 * @error: a #GError, or %NULL
 *
 * Refuse transaction flags the backend does not handle, and flags nobody
 * knows.
 *
 * Returns: %TRUE if the backend handles all flags
 */
static gboolean
pk_transaction_check_flags_for_backend (PkTransaction *transaction,
					PkBitfield transaction_flags,
					GError **error)
{
	PkBitfield unsupported;
	g_autoptr(GString) names = NULL;

	unsupported = transaction_flags & ~pk_backend_get_transaction_flags (transaction->backend);
	if (unsupported == 0)
		return TRUE;

	names = g_string_new (NULL);
	for (guint i = 0; i < sizeof (PkBitfield) * 8; i++) {
		if (!pk_bitfield_contain (unsupported, i))
			continue;
		if (names->len > 0)
			g_string_append (names, ", ");
		if (i < PK_TRANSACTION_FLAG_ENUM_LAST)
			g_string_append (names, pk_transaction_flag_enum_to_string (i));
		else
			g_string_append_printf (names, "unknown flag %u", i);
	}
	g_set_error (error,
		     PK_TRANSACTION_ERROR,
		     PK_TRANSACTION_ERROR_NOT_SUPPORTED,
		     "the backend does not support these transaction flags: %s",
		     names->str);
	return FALSE;
}

/**
 * pk_transaction_obtain_authorization:
 *
 * Only valid from an async caller, which is fine, as we won't prompt the user
 * when not async.
 *
 * Because checking for authentication might have to respond to user input, this
 * is treated as async. As such, the transaction should only be added to the
 * transaction list when authorised, and not before.
 **/
static gboolean
pk_transaction_obtain_authorization (PkTransaction *transaction, PkRoleEnum role, GError **error)
{
	g_autoptr(GPtrArray) actions = NULL;
	g_autofree gchar *package_ids = NULL;
	g_autoptr(PolkitDetails) details = NULL;
	g_autoptr(GString) string = NULL;

	g_return_val_if_fail (transaction->sender != NULL, FALSE);

	/* the flags have to make sense for the role, which we need to know before
	 * the no-auth short-circuit below gets to look at them */
	if (!pk_transaction_check_flags_for_role (role,
						  transaction->cached_transaction_flags,
						  error))
		return FALSE;
	if (!pk_transaction_check_flags_for_backend (transaction,
						     transaction->cached_transaction_flags,
						     error))
		return FALSE;

	/* we don't need to authenticate at all to just download
	 * packages or if we're running unit tests */
	if (pk_bitfield_contain (transaction->cached_transaction_flags,
				 PK_TRANSACTION_FLAG_ENUM_ONLY_DOWNLOAD) ||
	    pk_bitfield_contain (transaction->cached_transaction_flags,
				 PK_TRANSACTION_FLAG_ENUM_SIMULATE) ||
	    transaction->skip_auth_check == TRUE) {
		g_debug ("No authentication required");
		pk_transaction_authorized (transaction);
		return TRUE;
	}

	/* we should always have subject */
	if (transaction->subject == NULL) {
		g_set_error (error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_REFUSED_BY_POLICY,
			     "subject %s not found",
			     transaction->sender);
		return FALSE;
	}

	actions = pk_transaction_role_to_actions (role, transaction->cached_transaction_flags);
	if (actions == NULL)
		return FALSE;

	return pk_transaction_authorize_actions (transaction, role, actions);
}

/**
 * pk_transaction_skip_auth_checks:
 *
 * Skip authorization checks.
 * NOTE: This is *only* for testing, do never
 * use it somewhere else!
 **/
void
pk_transaction_skip_auth_checks (PkTransaction *transaction, gboolean skip_checks)
{
	g_return_if_fail (PK_IS_TRANSACTION (transaction));

	transaction->skip_auth_check = skip_checks;
}

PkRoleEnum
pk_transaction_get_role (PkTransaction *transaction)
{
	g_return_val_if_fail (PK_IS_TRANSACTION (transaction), FALSE);
	return transaction->role;
}

static void
pk_transaction_set_role (PkTransaction *transaction, PkRoleEnum role)
{
	transaction->role = role;

	/* always set transaction exclusive for some actions (improves performance) */
	if (role == PK_ROLE_ENUM_INSTALL_FILES || role == PK_ROLE_ENUM_INSTALL_PACKAGES ||
	    role == PK_ROLE_ENUM_REMOVE_PACKAGES || role == PK_ROLE_ENUM_UPDATE_PACKAGES ||
	    role == PK_ROLE_ENUM_UPGRADE_SYSTEM || role == PK_ROLE_ENUM_REPAIR_SYSTEM ||
	    role == PK_ROLE_ENUM_REPO_INSTALL) {
		pk_transaction_make_exclusive (transaction);
	}

	pk_transaction_emit_property_changed (transaction, "Role", g_variant_new_uint32 (role));
}

static void
pk_transaction_dbus_return (GDBusMethodInvocation *context, const GError *error)
{
	/* not set inside the test suite */
	if (context == NULL) {
		if (error != NULL)
			g_warning ("context null, and error: %s", error->message);
		return;
	}
	if (error != NULL)
		g_dbus_method_invocation_return_gerror (context, error);
	else
		g_dbus_method_invocation_return_value (context, NULL);
}

static void
pk_transaction_accept_eula (PkTransaction *transaction,
			    GVariant *params,
			    GDBusMethodInvocation *context)
{
	gboolean ret;
	const gchar *eula_id = NULL;
	g_autoptr(GError) error = NULL;

	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	g_variant_get (params, "(&s)", &eula_id);

	/* check for sanity */
	ret = pk_transaction_identifier_validate (eula_id, "EULA ID", &error);
	if (!ret) {
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	g_debug ("AcceptEula method called: %s", eula_id);
	transaction->cached_value = g_strdup (eula_id);
	pk_transaction_set_role (transaction, PK_ROLE_ENUM_ACCEPT_EULA);

	/* try to get authorization, the EULA is only accepted once we have it */
	ret = pk_transaction_obtain_authorization (transaction, PK_ROLE_ENUM_ACCEPT_EULA, &error);
	if (!ret) {
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}
out:
	pk_transaction_dbus_return (context, error);
}

/*
 * pk_transaction_cancel_pending:
 *
 * Gets rid of a transaction that has not been handed to the backend yet.
 *
 * Return value: %FALSE if the backend has the transaction already
 */
static gboolean
pk_transaction_cancel_pending (PkTransaction *transaction,
			       PkErrorEnum error_enum,
			       const gchar *details)
{
	/* same as pk_backend_job_error_code() does */
	PkExitEnum exit_enum = error_enum == PK_ERROR_ENUM_CANCELLED_PRIORITY
				   ? PK_EXIT_ENUM_CANCELLED_PRIORITY
				   : PK_EXIT_ENUM_CANCELLED;

	switch (transaction->state) {
	case PK_TRANSACTION_STATE_NEW:
	case PK_TRANSACTION_STATE_READY:
		pk_transaction_daemon_error_emit (transaction, error_enum, details);
		pk_transaction_finished_emit (transaction, exit_enum, 0);
		return TRUE;
	case PK_TRANSACTION_STATE_WAITING_FOR_AUTH:
		/* already being stopped */
		if (g_cancellable_is_cancelled (transaction->cancellable))
			return TRUE;

		/* the polkit callback would finish the transaction a second
		 * time, so abort the check and let the callback finish it with
		 * our exit code. While the state is still changing the check
		 * has not been started, and pk_transaction_authorize_actions()
		 * skips it */
		pk_transaction_daemon_error_emit (transaction, error_enum, details);
		pk_backend_job_set_exit_code (transaction->job, exit_enum);
		g_cancellable_cancel (transaction->cancellable);
		return TRUE;
	case PK_TRANSACTION_STATE_RUNNING:
		if (pk_backend_job_get_started (transaction->job))
			return FALSE;

		/* already being stopped */
		if (pk_backend_job_get_exit_code (transaction->job) != PK_EXIT_ENUM_UNKNOWN)
			return TRUE;

		/* scheduled, but not run yet: pk_transaction_run() finishes it instead */
		pk_transaction_daemon_error_emit (transaction, error_enum, details);
		pk_backend_job_set_exit_code (transaction->job, exit_enum);
		return TRUE;
	default:
		return FALSE;
	}
}

void
pk_transaction_cancel_bg (PkTransaction *transaction)
{
	g_debug ("CancelBg method called on %s", transaction->tid);

	/* transaction is already finished */
	if (transaction->state == PK_TRANSACTION_STATE_FINISHED)
		return;

	/* if it's never been run, just remove this transaction from the list */
	if (pk_transaction_cancel_pending (
		transaction,
		PK_ERROR_ENUM_CANCELLED_PRIORITY,
		"Cancelled to make way for a task with a higher priority"))
		return;

	/* not implemented yet */
	if (!pk_backend_is_implemented (transaction->backend, PK_ROLE_ENUM_CANCEL)) {
		g_warning ("Cancel not supported by backend");
		return;
	}

	/* the backend must not be interrupted right now, e.g. while it changes
	 * the system, so this one is left to finish */
	if (!pk_backend_job_get_allow_cancel (transaction->job)) {
		g_debug ("cannot cancel %s, the backend does not allow it now", transaction->tid);
		return;
	}

	/* set the state, as cancelling might take a few seconds */
	pk_backend_job_set_status (transaction->job, PK_STATUS_ENUM_CANCEL);

	/* we don't want to cancel twice */
	pk_backend_job_set_allow_cancel (transaction->job, FALSE);

	/* we need ::finished to not return success or failed */
	pk_backend_job_set_exit_code (transaction->job, PK_EXIT_ENUM_CANCELLED_PRIORITY);

	/* actually run the method */
	pk_backend_cancel (transaction->backend, transaction->job);
}

/**
 * pk_transaction_cancel_uncommitted:
 *
 * Stops a transaction that was not committed in time, either because the client
 * never asked it to do anything or because the user never answered the
 * authorization request.
 **/
void
pk_transaction_cancel_uncommitted (PkTransaction *transaction)
{
	g_autofree gchar *details = NULL;

	g_return_if_fail (PK_IS_TRANSACTION (transaction));

	/* the polkit callback tells the client that the authentication timed out */
	if (transaction->state == PK_TRANSACTION_STATE_WAITING_FOR_AUTH) {
		g_cancellable_cancel (transaction->cancellable);
		return;
	}

	details = g_strdup_printf ("%s was not committed in time", transaction->tid);
	pk_transaction_cancel_pending (transaction, PK_ERROR_ENUM_TRANSACTION_CANCELLED, details);
}

/**
 * pk_transaction_yield:
 *
 * Stops the transaction because the daemon makes way for another package management tool.
 * Anything that has not reached the backend yet is always stopped, running foreground
 * transactions are left to finish, and running background ones are only stopped if the
 * backend can cancel them at that point.
 **/
void
pk_transaction_yield (PkTransaction *transaction)
{
	const gchar
	    *details = "PackageKit was asked to make way for another package management tool";

	g_return_if_fail (PK_IS_TRANSACTION (transaction));

	if (transaction->emitted_finished)
		return;

	g_debug ("yielding %s", transaction->tid);
	if (pk_transaction_cancel_pending (transaction, PK_ERROR_ENUM_DAEMON_YIELDED, details))
		return;
	if (transaction->state != PK_TRANSACTION_STATE_RUNNING)
		return;

	/* already being stopped */
	if (pk_backend_job_get_exit_code (transaction->job) != PK_EXIT_ENUM_UNKNOWN)
		return;

	/* somebody is waiting for a foreground transaction, let it finish */
	if (!pk_transaction_get_background (transaction))
		return;
	if (!pk_backend_is_implemented (transaction->backend, PK_ROLE_ENUM_CANCEL)) {
		g_debug ("cannot stop %s, the backend cannot cancel", transaction->tid);
		return;
	}

	/* the backend must not be interrupted right now, e.g. while it changes
	 * the system, so this one is left to finish as well */
	if (!pk_backend_job_get_allow_cancel (transaction->job)) {
		g_debug ("cannot stop %s, the backend does not allow it now", transaction->tid);
		return;
	}

	pk_transaction_daemon_error_emit (transaction, PK_ERROR_ENUM_DAEMON_YIELDED, details);
	pk_backend_job_set_status (transaction->job, PK_STATUS_ENUM_CANCEL);
	pk_backend_job_set_allow_cancel (transaction->job, FALSE);
	pk_backend_job_set_exit_code (transaction->job, PK_EXIT_ENUM_CANCELLED);
	pk_backend_cancel (transaction->backend, transaction->job);
}

static void
pk_transaction_cancel (PkTransaction *transaction, GVariant *params, GDBusMethodInvocation *context)
{
	g_autofree gchar *msg = NULL;
	g_autoptr(GError) error = NULL;

	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	g_debug ("Cancel method called on %s", transaction->tid);

	/* transaction is already finished */
	if (transaction->state == PK_TRANSACTION_STATE_FINISHED) {
		g_set_error (&error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_NOT_RUNNING,
			     "Transaction is already finished");
		goto out;
	}

	/* transaction failed, and is about to be removed */
	if (transaction->state == PK_TRANSACTION_STATE_ERROR) {
		g_set_error (&error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_NOT_RUNNING,
			     "Transaction has already failed");
		goto out;
	}

	/* cancelling something that is done already is no error */
	if (transaction->finished) {
		g_debug ("No point trying to cancel a finished transaction, ignoring");
		goto out;
	}

	/* check to see if we have an action */
	if (transaction->role == PK_ROLE_ENUM_UNKNOWN) {
		g_set_error (&error, PK_TRANSACTION_ERROR, PK_TRANSACTION_ERROR_NO_ROLE, "No role");
		goto out;
	}

	/* Only the connection that created the transaction gets here, as
	 * pk_transaction_method_call() refuses everybody else. So there is
	 * nothing left to check about who is asking. */

	/* if it's never been run, just remove this transaction from the list */
	msg = g_strdup_printf ("%s was cancelled and was never run", transaction->tid);
	if (pk_transaction_cancel_pending (transaction, PK_ERROR_ENUM_TRANSACTION_CANCELLED, msg))
		goto out;

	/* not implemented yet */
	if (!pk_backend_is_implemented (transaction->backend, PK_ROLE_ENUM_CANCEL)) {
		g_set_error (&error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_NOT_SUPPORTED,
			     "Cancel not supported by backend");
		goto out;
	}

	/* the backend must not be interrupted right now, or is being cancelled already */
	if (!pk_backend_job_get_allow_cancel (transaction->job)) {
		g_set_error (&error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_CANNOT_CANCEL,
			     "The transaction cannot be cancelled right now");
		goto out;
	}

	/* set the state, as cancelling might take a few seconds */
	pk_backend_job_set_status (transaction->job, PK_STATUS_ENUM_CANCEL);

	/* we don't want to cancel twice */
	pk_backend_job_set_allow_cancel (transaction->job, FALSE);

	/* we need ::finished to not return success or failed */
	pk_backend_job_set_exit_code (transaction->job, PK_EXIT_ENUM_CANCELLED);

	/* actually run the method */
	pk_backend_cancel (transaction->backend, transaction->job);
out:
	pk_transaction_dbus_return (context, error);
}

static void
pk_transaction_download_packages (PkTransaction *transaction,
				  GVariant *params,
				  GDBusMethodInvocation *context)
{
	gboolean ret;
	gint retval;
	gboolean store_in_cache;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *directory = NULL;
	g_autofree gchar **package_ids = NULL;
	g_autofree gchar *package_ids_temp = NULL;

	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	g_variant_get (params, "(b^a&s)", &store_in_cache, &package_ids);

	package_ids_temp = pk_package_ids_to_string (package_ids);
	g_debug ("DownloadPackages method called: %s", package_ids_temp);

	/* not implemented yet */
	if (!pk_backend_is_implemented (transaction->backend, PK_ROLE_ENUM_DOWNLOAD_PACKAGES)) {
		g_set_error (&error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_NOT_SUPPORTED,
			     "DownloadPackages not supported by backend");
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	/* check package_ids */
	ret = pk_package_ids_check (package_ids);
	if (!ret) {
		g_set_error (&error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_PACKAGE_ID_INVALID,
			     "The package-IDs '%s' are not valid",
			     package_ids_temp);
		goto out;
	}

	/* create cache directory */
	if (!store_in_cache) {
		g_autofree gchar *cache_dir = pk_util_get_cache_dir (transaction->conf);
		directory = g_build_filename (cache_dir, "downloads", transaction->tid, NULL);
		/* rwxrwxr-x */
		retval = g_mkdir_with_parents (directory, 0775);
		if (retval != 0) {
			g_set_error (&error,
				     PK_TRANSACTION_ERROR,
				     PK_TRANSACTION_ERROR_DENIED,
				     "cannot create %s",
				     directory);
			goto out;
		}
	}

	/* save so we can run later */
	transaction->cached_package_ids = g_strdupv (package_ids);
	transaction->cached_directory = g_strdup (directory);
	pk_transaction_set_role (transaction, PK_ROLE_ENUM_DOWNLOAD_PACKAGES);
	pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_READY);
out:
	pk_transaction_dbus_return (context, error);
}

static void
pk_transaction_get_dependencies (PkTransaction *transaction,
				 GVariant *params,
				 GDBusMethodInvocation *context)
{
	gboolean ret;
	gchar *package_ids_temp;
	PkBitfield filter;
	gboolean recursive;
	g_autofree gchar **package_ids = NULL;
	g_autoptr(GError) error = NULL;

	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	g_variant_get (params, "(t^a&sb)", &filter, &package_ids, &recursive);

	package_ids_temp = pk_package_ids_to_string (package_ids);
	g_debug ("GetDependencies method called: %s (recursive %i)", package_ids_temp, recursive);

	/* not implemented yet */
	if (!pk_backend_is_implemented (transaction->backend, PK_ROLE_ENUM_GET_DEPENDENCIES)) {
		g_set_error (&error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_NOT_SUPPORTED,
			     "GetDependencies not supported by backend");
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	/* check package_ids */
	ret = pk_package_ids_check (package_ids);
	if (!ret) {
		g_set_error (&error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_PACKAGE_ID_INVALID,
			     "The package-IDs '%s' are not valid",
			     package_ids_temp);
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	/* save so we can run later */
	transaction->cached_filters = filter;
	transaction->cached_package_ids = g_strdupv (package_ids);
	transaction->cached_force = recursive;
	pk_transaction_set_role (transaction, PK_ROLE_ENUM_GET_DEPENDENCIES);
	pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_READY);
out:
	pk_transaction_dbus_return (context, error);
}

static void
pk_transaction_get_details (PkTransaction *transaction,
			    GVariant *params,
			    GDBusMethodInvocation *context)
{
	gboolean ret;
	g_autofree gchar **package_ids = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *package_ids_temp = NULL;

	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	g_variant_get (params, "(^a&s)", &package_ids);

	package_ids_temp = pk_package_ids_to_string (package_ids);
	g_debug ("GetDetails method called: %s", package_ids_temp);

	/* not implemented yet */
	if (!pk_backend_is_implemented (transaction->backend, PK_ROLE_ENUM_GET_DETAILS)) {
		g_set_error (&error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_NOT_SUPPORTED,
			     "GetDetails not supported by backend");
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	/* check package_ids */
	ret = pk_package_ids_check (package_ids);
	if (!ret) {
		g_set_error (&error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_PACKAGE_ID_INVALID,
			     "The package-IDs '%s' are not valid",
			     package_ids_temp);
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	/* save so we can run later */
	transaction->cached_package_ids = g_strdupv (package_ids);
	pk_transaction_set_role (transaction, PK_ROLE_ENUM_GET_DETAILS);
	pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_READY);
out:
	pk_transaction_dbus_return (context, error);
}

static void
pk_transaction_get_system_upgrades (PkTransaction *transaction,
				    GVariant *params,
				    GDBusMethodInvocation *context)
{
	g_autoptr(GError) error = NULL;

	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	g_debug ("GetSystemUpgrades method called");

	/* not implemented yet */
	if (!pk_backend_is_implemented (transaction->backend, PK_ROLE_ENUM_GET_SYSTEM_UPGRADES)) {
		g_set_error (&error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_NOT_SUPPORTED,
			     "GetSystemUpgrades not supported by backend");
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	/* save so we can run later */
	pk_transaction_set_role (transaction, PK_ROLE_ENUM_GET_SYSTEM_UPGRADES);
	pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_READY);
out:
	pk_transaction_dbus_return (context, error);
}

static void
pk_transaction_get_files (PkTransaction *transaction,
			  GVariant *params,
			  GDBusMethodInvocation *context)
{
	gboolean ret;
	g_autoptr(GError) error = NULL;
	g_autofree gchar **package_ids = NULL;
	g_autofree gchar *package_ids_temp = NULL;

	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	g_variant_get (params, "(^a&s)", &package_ids);

	package_ids_temp = pk_package_ids_to_string (package_ids);
	g_debug ("GetFiles method called: %s", package_ids_temp);

	/* not implemented yet */
	if (!pk_backend_is_implemented (transaction->backend, PK_ROLE_ENUM_GET_FILES)) {
		g_set_error (&error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_NOT_SUPPORTED,
			     "GetFiles not supported by backend");
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	/* check package_ids */
	ret = pk_package_ids_check (package_ids);
	if (!ret) {
		g_set_error (&error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_PACKAGE_ID_INVALID,
			     "The package-IDs '%s' are not valid",
			     package_ids_temp);
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	/* save so we can run later */
	transaction->cached_package_ids = g_strdupv (package_ids);
	pk_transaction_set_role (transaction, PK_ROLE_ENUM_GET_FILES);
	pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_READY);
out:
	pk_transaction_dbus_return (context, error);
}

static void
pk_transaction_get_packages (PkTransaction *transaction,
			     GVariant *params,
			     GDBusMethodInvocation *context)
{
	PkBitfield filter;
	g_autoptr(GError) error = NULL;

	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	g_variant_get (params, "(t)", &filter);

	g_debug ("GetPackages method called: %" G_GUINT64_FORMAT, filter);

	/* not implemented yet */
	if (!pk_backend_is_implemented (transaction->backend, PK_ROLE_ENUM_GET_PACKAGES)) {
		g_set_error (&error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_NOT_SUPPORTED,
			     "GetPackages not supported by backend");
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	/* save so we can run later */
	transaction->cached_filters = filter;
	pk_transaction_set_role (transaction, PK_ROLE_ENUM_GET_PACKAGES);
	pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_READY);
out:
	pk_transaction_dbus_return (context, error);
}

static void
pk_transaction_emit_history_batch (PkTransaction *transaction, GVariantBuilder *builder)
{
	g_autoptr(GError) error = NULL;

	/* this consumes @builder, which has to be re-initialized to be used again */
	if (!g_dbus_connection_emit_signal (transaction->connection,
					    NULL,
					    transaction->tid,
					    PK_DBUS_INTERFACE_TRANSACTION,
					    "History",
					    g_variant_new ("(a(sa{sv}))", builder),
					    &error))
		g_warning ("Failed to emit History signal: %s", error->message);
}

/*
 * pk_transaction_history_packages_to_variant:
 * @packages: (element-type PkPackage): a #GPtrArray of #PkPackage
 *
 * Build the `packages` value of a past transaction as `a(uss)`
 */
static GVariant *
pk_transaction_history_packages_to_variant (GPtrArray *packages)
{
	GVariantBuilder builder;

	g_variant_builder_init (&builder, G_VARIANT_TYPE ("a(uss)"));
	for (guint i = 0; i < packages->len; i++) {
		PkPackage *pkg = g_ptr_array_index (packages, i);
		const gchar *summary = pk_package_get_summary (pkg);
		g_variant_builder_add (&builder,
				       "(uss)",
				       pk_package_get_info (pkg),
				       pk_package_get_id (pkg),
				       summary != NULL ? summary : "");
	}
	return g_variant_builder_end (&builder);
}

static gboolean
pk_transaction_history_package_matches (PkPackage *pkg, PkBitfield flags, gchar **names)
{
	if (names[0] != NULL &&
	    !g_strv_contains ((const gchar *const *) names, pk_package_get_name (pkg)))
		return FALSE;
	if (!pk_bitfield_contain (flags, PK_HISTORY_FLAG_ENUM_PACKAGE_CHANGES))
		return TRUE;
	switch (pk_package_get_info (pkg)) {
	case PK_INFO_ENUM_INSTALLING:
	case PK_INFO_ENUM_REMOVING:
	case PK_INFO_ENUM_UPDATING:
		return TRUE;
	default:
		return FALSE;
	}
}

void
pk_transaction_get_history (PkTransaction *transaction,
			    GVariant *params,
			    GDBusMethodInvocation *context)
{
	g_auto(GVariantBuilder) builder = G_VARIANT_BUILDER_INIT (G_VARIANT_TYPE ("a(sa{sv})"));
	GList *l;
	GList *transactions = NULL;
	GPtrArray *packages;
	gboolean filter_packages;
	guint count;
	guint db_limit;
	guint idle_id;
	guint n_in_batch = 0;
	guint n_items = 0;
	PkBitfield flags;
	PkHistoryItem *item;
	g_autoptr(GError) error = NULL;
	g_autofree gchar **names = NULL;

	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	g_variant_get (params, "(tu^a&s)", &flags, &count, &names);

	g_debug ("GetHistory method called");

	/* check each name for sanity */
	for (guint i = 0; names[i] != NULL; i++) {
		if (!pk_transaction_strvalidate (names[i], &error)) {
			pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
			pk_transaction_dbus_return (context, error);
			return;
		}
	}

	pk_transaction_set_role (transaction, PK_ROLE_ENUM_GET_HISTORY);

	/* filters skip rows, so the database cannot apply @count for us */
	filter_packages = names[0] != NULL ||
			  pk_bitfield_contain (flags, PK_HISTORY_FLAG_ENUM_PACKAGE_CHANGES);
	if (filter_packages || pk_bitfield_contain (flags, PK_HISTORY_FLAG_ENUM_SUCCEEDED))
		db_limit = 0;
	else
		db_limit = count;
	transactions = pk_transaction_db_get_list (transaction->transaction_db, db_limit);
	for (l = transactions; l != NULL; l = l->next) {
		GVariantBuilder dict;
		item = PK_HISTORY_ITEM (l->data);

		if (count > 0 && n_items >= count)
			break;
		if (pk_bitfield_contain (flags, PK_HISTORY_FLAG_ENUM_SUCCEEDED) &&
		    !pk_history_item_get_succeeded (item))
			continue;
		if (filter_packages) {
			g_autoptr(GPtrArray) filtered = NULL;

			filtered = g_ptr_array_new_with_free_func (g_object_unref);
			packages = pk_history_item_get_packages (item);
			for (guint i = 0; packages != NULL && i < packages->len; i++) {
				PkPackage *pkg = g_ptr_array_index (packages, i);
				if (pk_transaction_history_package_matches (pkg, flags, names))
					g_ptr_array_add (filtered, g_object_ref (pkg));
			}
			if (filtered->len == 0)
				continue;
			g_object_set (item, "packages", filtered, NULL);
		}
		n_items++;

		/* add to results */
		pk_results_add_history_item (transaction->results, item);

		/* emit */
		g_debug ("adding transaction %s", pk_history_item_get_id (item));
		g_variant_builder_init (&dict, G_VARIANT_TYPE ("a{sv}"));
		if (pk_history_item_get_time_started (item) != NULL) {
			g_autofree gchar *time_started = g_date_time_format_iso8601 (
			    pk_history_item_get_time_started (item));
			pk_transaction_dict_add_string (&dict, "time-started", time_started);
		}
		g_variant_builder_add (
		    &dict,
		    "{sv}",
		    "succeeded",
		    g_variant_new_boolean (pk_history_item_get_succeeded (item)));
		if (pk_history_item_get_role (item) != PK_ROLE_ENUM_UNKNOWN)
			g_variant_builder_add (
			    &dict,
			    "{sv}",
			    "role",
			    g_variant_new_uint32 (pk_history_item_get_role (item)));
		g_variant_builder_add (&dict,
				       "{sv}",
				       "duration",
				       g_variant_new_uint32 (pk_history_item_get_duration (item)));
		packages = pk_history_item_get_packages (item);
		if (packages != NULL && packages->len > 0)
			g_variant_builder_add (
			    &dict,
			    "{sv}",
			    "packages",
			    pk_transaction_history_packages_to_variant (packages));
		if (pk_history_item_get_uid (item) != G_MAXUINT)
			g_variant_builder_add (
			    &dict,
			    "{sv}",
			    "uid",
			    g_variant_new_uint32 (pk_history_item_get_uid (item)));
		pk_transaction_dict_add_string (&dict,
						"cmdline",
						pk_history_item_get_cmdline (item));
		g_variant_builder_add (&builder, "(sa{sv})", pk_history_item_get_id (item), &dict);
		n_in_batch++;

		/* emit a full batch and start a new one */
		if (n_in_batch >= PK_HISTORY_BATCH_SIZE) {
			pk_transaction_emit_history_batch (transaction, &builder);
			g_variant_builder_init (&builder, G_VARIANT_TYPE ("a(sa{sv})"));
			n_in_batch = 0;
		}
	}
	if (n_in_batch > 0)
		pk_transaction_emit_history_batch (transaction, &builder);
	g_list_free_full (transactions, (GDestroyNotify) g_object_unref);

	idle_id = g_idle_add (pk_transaction_finished_idle_cb, g_object_ref (transaction));
	g_source_set_name_by_id (idle_id, "[PkTransaction] finished from get-history");

	pk_transaction_dbus_return (context, NULL);
}

static void
pk_transaction_get_repo_list (PkTransaction *transaction,
			      GVariant *params,
			      GDBusMethodInvocation *context)
{
	PkBitfield filter;
	g_autoptr(GError) error = NULL;

	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	g_variant_get (params, "(t)", &filter);

	g_debug ("GetRepoList method called");

	/* not implemented yet */
	if (!pk_backend_is_implemented (transaction->backend, PK_ROLE_ENUM_GET_REPO_LIST)) {
		g_set_error (&error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_NOT_SUPPORTED,
			     "GetRepoList not supported by backend");
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	/* save so we can run later */
	transaction->cached_filters = filter;
	pk_transaction_set_role (transaction, PK_ROLE_ENUM_GET_REPO_LIST);
	pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_READY);
out:
	pk_transaction_dbus_return (context, error);
}

static void
pk_transaction_get_dependents (PkTransaction *transaction,
			       GVariant *params,
			       GDBusMethodInvocation *context)
{
	gboolean ret;
	PkBitfield filter;
	gboolean recursive;
	g_autoptr(GError) error = NULL;
	g_autofree gchar **package_ids = NULL;
	g_autofree gchar *package_ids_temp = NULL;

	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	g_variant_get (params, "(t^a&sb)", &filter, &package_ids, &recursive);

	package_ids_temp = pk_package_ids_to_string (package_ids);
	g_debug ("GetDependents method called: %s (recursive %i)", package_ids_temp, recursive);

	/* not implemented yet */
	if (!pk_backend_is_implemented (transaction->backend, PK_ROLE_ENUM_GET_DEPENDENTS)) {
		g_set_error (&error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_NOT_SUPPORTED,
			     "GetDependents not supported by backend");
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	/* check package_ids */
	ret = pk_package_ids_check (package_ids);
	if (!ret) {
		g_set_error (&error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_PACKAGE_ID_INVALID,
			     "The package-IDs '%s' are not valid",
			     package_ids_temp);
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	/* save so we can run later */
	transaction->cached_filters = filter;
	transaction->cached_package_ids = g_strdupv (package_ids);
	transaction->cached_force = recursive;
	pk_transaction_set_role (transaction, PK_ROLE_ENUM_GET_DEPENDENTS);
	pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_READY);
out:
	pk_transaction_dbus_return (context, error);
}

static void
pk_transaction_get_update_detail (PkTransaction *transaction,
				  GVariant *params,
				  GDBusMethodInvocation *context)
{
	gboolean ret;
	GError *error = NULL;
	g_autofree gchar **package_ids = NULL;
	g_autofree gchar *package_ids_temp = NULL;

	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	g_variant_get (params, "(^a&s)", &package_ids);

	package_ids_temp = pk_package_ids_to_string (package_ids);
	g_debug ("GetUpdateDetail method called: %s", package_ids_temp);

	/* not implemented yet */
	if (!pk_backend_is_implemented (transaction->backend, PK_ROLE_ENUM_GET_UPDATE_DETAIL)) {
		g_set_error (&error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_NOT_SUPPORTED,
			     "GetUpdateDetail not supported by backend");
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	/* check package_ids */
	ret = pk_package_ids_check (package_ids);
	if (!ret) {
		g_set_error (&error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_PACKAGE_ID_INVALID,
			     "The package-IDs '%s' are not valid",
			     package_ids_temp);
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	/* save so we can run later */
	transaction->cached_package_ids = g_strdupv (package_ids);
	pk_transaction_set_role (transaction, PK_ROLE_ENUM_GET_UPDATE_DETAIL);
	pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_READY);
out:
	pk_transaction_dbus_return (context, error);
}

void
pk_transaction_get_updates (PkTransaction *transaction,
			    GVariant *params,
			    GDBusMethodInvocation *context)
{
	PkBitfield filter;
	g_autoptr(GError) error = NULL;

	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	g_variant_get (params, "(t)", &filter);

	g_debug ("GetUpdates method called");

	/* not implemented yet */
	if (!pk_backend_is_implemented (transaction->backend, PK_ROLE_ENUM_GET_UPDATES)) {
		g_set_error (&error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_NOT_SUPPORTED,
			     "GetUpdates not supported by backend");
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	/* save so we can run later */
	transaction->cached_filters = filter;
	pk_transaction_set_role (transaction, PK_ROLE_ENUM_GET_UPDATES);
	pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_READY);
out:
	pk_transaction_dbus_return (context, error);
}

/*
 * pk_transaction_set_files:
 *
 * Shared by the methods that take package files from the client. The files
 * arrive as fds. Only the shape of the request is checked here, the job copies
 * or checks each file right before the backend reads it.
 */
static gboolean
pk_transaction_set_files (PkTransaction *transaction,
			  PkRoleEnum role,
			  GVariant *handles,
			  GDBusMethodInvocation *context,
			  GError **error)
{
	GUnixFDList *fd_list = NULL;
	const gint32 *h;
	gsize n_handles = 0;

	/* not implemented yet */
	if (!pk_backend_is_implemented (transaction->backend, role)) {
		g_set_error (error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_NOT_SUPPORTED,
			     "%s not supported by backend",
			     pk_role_enum_to_string (role));
		return FALSE;
	}

	/* every handle has to name a fd that came with the message, in order */
	if (context != NULL) {
		fd_list = g_dbus_message_get_unix_fd_list (
		    g_dbus_method_invocation_get_message (context));
	}
	h = g_variant_get_fixed_array (handles, &n_handles, sizeof (gint32));
	if (n_handles == 0) {
		g_set_error_literal (error,
				     PK_TRANSACTION_ERROR,
				     PK_TRANSACTION_ERROR_NUMBER_OF_PACKAGES_INVALID,
				     "No files listed");
		return FALSE;
	}
	if (fd_list == NULL || (gsize) g_unix_fd_list_get_length (fd_list) != n_handles) {
		g_set_error (error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_INPUT_INVALID,
			     "expected %" G_GSIZE_FORMAT " file descriptors",
			     n_handles);
		return FALSE;
	}
	for (gsize i = 0; i < n_handles; i++) {
		if (h[i] != (gint32) i) {
			g_set_error_literal (error,
					     PK_TRANSACTION_ERROR,
					     PK_TRANSACTION_ERROR_INPUT_INVALID,
					     "file handles have to be 0..n-1 in order");
			return FALSE;
		}
	}

	/* save so we can run later */
	transaction->cached_fds = g_object_ref (fd_list);
	return TRUE;
}

static void
pk_transaction_get_details_local (PkTransaction *transaction,
				  GVariant *params,
				  GDBusMethodInvocation *context)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GVariant) handles = NULL;

	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	g_variant_get (params, "(@ah)", &handles);
	g_debug ("GetDetailsLocal method called: %" G_GSIZE_FORMAT " files",
		 g_variant_n_children (handles));

	if (!pk_transaction_set_files (transaction,
				       PK_ROLE_ENUM_GET_DETAILS_LOCAL,
				       handles,
				       context,
				       &error)) {
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}
	pk_transaction_set_role (transaction, PK_ROLE_ENUM_GET_DETAILS_LOCAL);
	pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_READY);

out:
	pk_transaction_dbus_return (context, error);
}

static void
pk_transaction_get_files_local (PkTransaction *transaction,
				GVariant *params,
				GDBusMethodInvocation *context)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GVariant) handles = NULL;

	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	g_variant_get (params, "(@ah)", &handles);
	g_debug ("GetFilesLocal method called: %" G_GSIZE_FORMAT " files",
		 g_variant_n_children (handles));

	if (!pk_transaction_set_files (transaction,
				       PK_ROLE_ENUM_GET_FILES_LOCAL,
				       handles,
				       context,
				       &error)) {
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}
	pk_transaction_set_role (transaction, PK_ROLE_ENUM_GET_FILES_LOCAL);
	pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_READY);

out:
	pk_transaction_dbus_return (context, error);
}

static void
pk_transaction_install_files (PkTransaction *transaction,
			      GVariant *params,
			      GDBusMethodInvocation *context)
{
	PkBitfield transaction_flags;
	g_autoptr(GError) error = NULL;
	g_autoptr(GVariant) handles = NULL;
	g_autofree gchar *transaction_flags_temp = NULL;

	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	g_variant_get (params, "(t@ah)", &transaction_flags, &handles);
	transaction_flags_temp = pk_transaction_flag_bitfield_to_string (transaction_flags);
	g_debug ("InstallFiles method called: %" G_GSIZE_FORMAT " files (transaction_flags: %s)",
		 g_variant_n_children (handles),
		 transaction_flags_temp);

	if (!pk_transaction_set_files (transaction,
				       PK_ROLE_ENUM_INSTALL_FILES,
				       handles,
				       context,
				       &error)) {
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	/* save so we can run later */
	transaction->cached_transaction_flags = transaction_flags;
	pk_transaction_set_role (transaction, PK_ROLE_ENUM_INSTALL_FILES);

	/* this changed */
	pk_transaction_emit_property_changed (transaction,
					      "TransactionFlags",
					      g_variant_new_uint64 (transaction_flags));

	/* try to get authorization */
	if (!pk_transaction_obtain_authorization (transaction, PK_ROLE_ENUM_INSTALL_FILES, &error))
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);

out:
	pk_transaction_dbus_return (context, error);
}

void
pk_transaction_install_packages (PkTransaction *transaction,
				 GVariant *params,
				 GDBusMethodInvocation *context)
{
	gboolean ret;
	PkBitfield transaction_flags;
	g_autoptr(GError) error = NULL;
	g_autofree gchar **package_ids = NULL;
	g_autofree gchar *package_ids_temp = NULL;
	g_autofree gchar *transaction_flags_temp = NULL;

	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	g_variant_get (params, "(t^a&s)", &transaction_flags, &package_ids);

	package_ids_temp = pk_package_ids_to_string (package_ids);
	transaction_flags_temp = pk_transaction_flag_bitfield_to_string (transaction_flags);
	g_debug ("InstallPackages method called: %s (transaction_flags: %s)",
		 package_ids_temp,
		 transaction_flags_temp);

	/* not implemented yet */
	if (!pk_backend_is_implemented (transaction->backend, PK_ROLE_ENUM_INSTALL_PACKAGES)) {
		g_set_error (&error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_NOT_SUPPORTED,
			     "InstallPackages not supported by backend");
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	/* check package_ids */
	ret = pk_package_ids_check (package_ids);
	if (!ret) {
		g_set_error (&error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_PACKAGE_ID_INVALID,
			     "The package-IDs '%s' are not valid",
			     package_ids_temp);
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	/* save so we can run later */
	transaction->cached_transaction_flags = transaction_flags;
	transaction->cached_package_ids = g_strdupv (package_ids);
	pk_transaction_set_role (transaction, PK_ROLE_ENUM_INSTALL_PACKAGES);

	/* this changed */
	pk_transaction_emit_property_changed (transaction,
					      "TransactionFlags",
					      g_variant_new_uint64 (transaction_flags));

	/* try to get authorization */
	ret = pk_transaction_obtain_authorization (transaction,
						   PK_ROLE_ENUM_INSTALL_PACKAGES,
						   &error);
	if (!ret) {
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

out:
	pk_transaction_dbus_return (context, error);
}

static void
pk_transaction_trust_signing_key (PkTransaction *transaction,
				  GVariant *params,
				  GDBusMethodInvocation *context)
{
	gboolean ret;
	const gchar *key_id = NULL;
	const gchar *repo_id = NULL;
	g_autoptr(GVariant) signing_key = NULL;
	g_autoptr(GVariant) key_id_v = NULL;
	g_autoptr(GVariant) repo_id_v = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *tmp = NULL;

	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	g_variant_get (params, "(@a{sv})", &signing_key);

	tmp = g_variant_print (signing_key, FALSE);
	g_debug ("TrustSigningKey method called: %s", tmp);

	/* the key is identified by its ID, entries of the dictionary that we do
	 * not know are ignored so newer clients keep working */
	key_id_v = g_variant_lookup_value (signing_key, "key-id", NULL);
	if (key_id_v == NULL || !g_variant_is_of_type (key_id_v, G_VARIANT_TYPE_STRING)) {
		g_set_error_literal (&error,
				     PK_TRANSACTION_ERROR,
				     PK_TRANSACTION_ERROR_INPUT_INVALID,
				     "The signing key needs a 'key-id' of type 's'");
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}
	key_id = g_variant_get_string (key_id_v, NULL);

	/* the repository the key is trusted for is optional */
	repo_id_v = g_variant_lookup_value (signing_key, "repo-id", NULL);
	if (repo_id_v != NULL) {
		if (!g_variant_is_of_type (repo_id_v, G_VARIANT_TYPE_STRING)) {
			g_set_error_literal (
			    &error,
			    PK_TRANSACTION_ERROR,
			    PK_TRANSACTION_ERROR_INPUT_INVALID,
			    "The 'repo-id' of a signing key has to be of type 's'");
			pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
			goto out;
		}
		repo_id = g_variant_get_string (repo_id_v, NULL);
		if (repo_id[0] == '\0')
			repo_id = NULL;
	}
	if (repo_id != NULL && !pk_transaction_strvalidate (repo_id, &error)) {
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	/* not implemented yet */
	if (!pk_backend_is_implemented (transaction->backend, PK_ROLE_ENUM_TRUST_SIGNING_KEY)) {
		g_set_error (&error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_NOT_SUPPORTED,
			     "TrustSigningKey not supported by backend");
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	/* check for sanity */
	ret = pk_transaction_identifier_validate (key_id, "key ID", &error);
	if (!ret) {
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	/* save so we can run later */
	transaction->cached_key_id = g_strdup (key_id);
	transaction->cached_repo_id = g_strdup (repo_id);
	pk_transaction_set_role (transaction, PK_ROLE_ENUM_TRUST_SIGNING_KEY);

	/* try to get authorization */
	ret = pk_transaction_obtain_authorization (transaction,
						   PK_ROLE_ENUM_TRUST_SIGNING_KEY,
						   &error);
	if (!ret) {
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}
out:
	pk_transaction_dbus_return (context, error);
}

void
pk_transaction_refresh_cache (PkTransaction *transaction,
			      GVariant *params,
			      GDBusMethodInvocation *context)
{
	gboolean ret;
	gboolean force;
	g_autoptr(GError) error = NULL;

	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	g_variant_get (params, "(b)", &force);

	g_debug ("RefreshCache method called: %i", force);

	/* not implemented yet */
	if (!pk_backend_is_implemented (transaction->backend, PK_ROLE_ENUM_REFRESH_CACHE)) {
		g_set_error (&error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_NOT_SUPPORTED,
			     "RefreshCache not supported by backend");
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	/* save so we can run later */
	transaction->cached_force = force;
	pk_transaction_set_role (transaction, PK_ROLE_ENUM_REFRESH_CACHE);

	/* try to get authorization */
	ret = pk_transaction_obtain_authorization (transaction, PK_ROLE_ENUM_REFRESH_CACHE, &error);
	if (!ret) {
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}
out:
	pk_transaction_dbus_return (context, error);
}

static void
pk_transaction_remove_packages (PkTransaction *transaction,
				GVariant *params,
				GDBusMethodInvocation *context)
{
	gboolean ret;
	PkBitfield transaction_flags;
	g_autoptr(GError) error = NULL;
	g_autofree gchar **package_ids = NULL;
	g_autofree gchar *package_ids_temp = NULL;
	g_autofree gchar *transaction_flags_temp = NULL;

	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	g_variant_get (params, "(t^a&s)", &transaction_flags, &package_ids);

	package_ids_temp = pk_package_ids_to_string (package_ids);
	transaction_flags_temp = pk_transaction_flag_bitfield_to_string (transaction_flags);
	g_debug ("RemovePackages method called: %s (transaction_flags: %s)",
		 package_ids_temp,
		 transaction_flags_temp);

	/* not implemented yet */
	if (!pk_backend_is_implemented (transaction->backend, PK_ROLE_ENUM_REMOVE_PACKAGES)) {
		g_set_error (&error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_NOT_SUPPORTED,
			     "RemovePackages not supported by backend");
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	/* check package_ids */
	ret = pk_package_ids_check (package_ids);
	if (!ret) {
		g_set_error (&error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_PACKAGE_ID_INVALID,
			     "The package-IDs '%s' are not valid",
			     package_ids_temp);
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	/* save so we can run later */
	transaction->cached_transaction_flags = transaction_flags;
	transaction->cached_package_ids = g_strdupv (package_ids);
	pk_transaction_set_role (transaction, PK_ROLE_ENUM_REMOVE_PACKAGES);

	/* this changed */
	pk_transaction_emit_property_changed (transaction,
					      "TransactionFlags",
					      g_variant_new_uint64 (transaction_flags));

	/* try to get authorization */
	ret = pk_transaction_obtain_authorization (transaction,
						   PK_ROLE_ENUM_REMOVE_PACKAGES,
						   &error);
	if (!ret) {
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}
out:
	pk_transaction_dbus_return (context, error);
}

static void
pk_transaction_repo_enable (PkTransaction *transaction,
			    GVariant *params,
			    GDBusMethodInvocation *context)
{
	gboolean ret;
	const gchar *repo_id;
	gboolean enabled;
	g_autoptr(GError) error = NULL;

	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	g_variant_get (params, "(&sb)", &repo_id, &enabled);

	g_debug ("RepoEnable method called: %s, %i", repo_id, enabled);

	/* not implemented yet */
	if (!pk_backend_is_implemented (transaction->backend, PK_ROLE_ENUM_REPO_ENABLE)) {
		g_set_error (&error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_NOT_SUPPORTED,
			     "RepoEnable not supported by backend");
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	/* check for sanity */
	ret = pk_transaction_strvalidate (repo_id, &error);
	if (!ret) {
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	/* save so we can run later */
	transaction->cached_repo_id = g_strdup (repo_id);
	transaction->cached_enabled = enabled;
	pk_transaction_set_role (transaction, PK_ROLE_ENUM_REPO_ENABLE);

	/* try to get authorization */
	ret = pk_transaction_obtain_authorization (transaction, PK_ROLE_ENUM_REPO_ENABLE, &error);
	if (!ret) {
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}
out:
	pk_transaction_dbus_return (context, error);
}

static void
pk_transaction_repo_set_data (PkTransaction *transaction,
			      GVariant *params,
			      GDBusMethodInvocation *context)
{
	gboolean ret;
	const gchar *repo_id;
	const gchar *parameter;
	const gchar *value;
	g_autoptr(GError) error = NULL;

	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	g_variant_get (params, "(&s&s&s)", &repo_id, &parameter, &value);

	g_debug ("RepoSetData method called: %s, %s, %s", repo_id, parameter, value);

	/* not implemented yet */
	if (!pk_backend_is_implemented (transaction->backend, PK_ROLE_ENUM_REPO_SET_DATA)) {
		g_set_error (&error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_NOT_SUPPORTED,
			     "RepoSetData not supported by backend");
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	/* check for sanity, some parameters (e.g. a repo removal) take no value */
	ret = pk_transaction_strvalidate (repo_id, &error) &&
	      pk_transaction_strvalidate (parameter, &error) &&
	      (value[0] == '\0' || pk_transaction_strvalidate (value, &error));
	if (!ret) {
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	/* save so we can run later */
	transaction->cached_repo_id = g_strdup (repo_id);
	transaction->cached_parameter = g_strdup (parameter);
	transaction->cached_value = g_strdup (value);
	pk_transaction_set_role (transaction, PK_ROLE_ENUM_REPO_SET_DATA);

	/* try to get authorization */
	ret = pk_transaction_obtain_authorization (transaction, PK_ROLE_ENUM_REPO_SET_DATA, &error);
	if (!ret) {
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}
out:
	pk_transaction_dbus_return (context, error);
}

/**
 * pk_transaction_repo_install_build_detail:
 * @file: a repository file of which the [info] table was read
 * @plan: (nullable): the repository to set up on this system, if a section applies
 *
 * Describes the repository of a repository file for the client, with no
 * more than a frontend shows to the user. Of the signing keys, that is the
 * fingerprint, or the checksum of the key data where no fingerprint could
 * be determined.
 *
 * Returns: (transfer full): the repository
 **/
static PkRepoDetail *
pk_transaction_repo_install_build_detail (PkRepoFile *file, PkRepoFilePlan *plan)
{
	PkRepoDetail *item = pk_repo_detail_new ();
	g_autoptr(GPtrArray) fingerprints = g_ptr_array_new ();
	g_autoptr(GPtrArray) checksums = g_ptr_array_new ();
	GPtrArray *plan_keys;

	g_object_set (item,
		      "repo-id",
		      pk_repo_file_get_id (file),
		      "name",
		      pk_repo_file_get_name (file),
		      "vendor",
		      pk_repo_file_get_vendor (file),
		      "homepage",
		      pk_repo_file_get_homepage (file),
		      "help-url",
		      pk_repo_file_get_help_url (file),
		      "suggested-packages",
		      pk_repo_file_get_suggested_packages (file),
		      NULL);
	if (plan == NULL)
		return item;

	/* the strings stay owned by the keys of the plan */
	plan_keys = pk_repo_file_plan_get_keys (plan);
	for (guint i = 0; i < plan_keys->len; i++) {
		PkRepoFileKey *key = g_ptr_array_index (plan_keys, i);
		const gchar *fingerprint = pk_repo_file_key_get_fingerprint (key);

		if (fingerprint != NULL)
			g_ptr_array_add (fingerprints, (gpointer) fingerprint);
		else
			g_ptr_array_add (checksums, (gpointer) pk_repo_file_key_get_checksum (key));
	}
	g_ptr_array_add (fingerprints, NULL);
	g_ptr_array_add (checksums, NULL);
	g_object_set (item,
		      "url",
		      pk_repo_file_plan_get_url (plan),
		      "url-host",
		      pk_repo_file_plan_get_url_host (plan),
		      "key-fingerprints",
		      fingerprints->pdata,
		      "key-checksums",
		      checksums->pdata,
		      NULL);
	return item;
}

/**
 * pk_transaction_repo_install_build_repo:
 * @transaction: a RepoInstall transaction that passed all checks
 *
 * Builds the description of the repository for the backend. Unlike the
 * details for the client, it includes the key material.
 *
 * Returns: (transfer floating): an `a{sv}` dictionary
 **/
static GVariant *
pk_transaction_repo_install_build_repo (PkTransaction *transaction)
{
	GVariantBuilder dict;
	GVariantBuilder keys;
	GPtrArray *plan_keys = pk_repo_file_plan_get_keys (transaction->repo_plan);

	g_variant_builder_init (&dict, G_VARIANT_TYPE_VARDICT);
	pk_transaction_dict_add_string (&dict,
					"name",
					pk_repo_file_get_name (transaction->repo_file));
	pk_transaction_dict_add_string (&dict,
					"vendor",
					pk_repo_file_get_vendor (transaction->repo_file));
	pk_transaction_dict_add_string (&dict,
					"url",
					pk_repo_file_plan_get_url (transaction->repo_plan));

	g_variant_builder_init (&keys, G_VARIANT_TYPE ("a(ss)"));
	for (guint i = 0; i < plan_keys->len; i++) {
		PkRepoFileKey *key = g_ptr_array_index (plan_keys, i);

		g_variant_builder_add (&keys,
				       "(ss)",
				       pk_repo_file_key_get_kind (key),
				       pk_repo_file_key_get_data (key));
	}
	g_variant_builder_add (&dict, "{sv}", "keys", g_variant_builder_end (&keys));
	return g_variant_builder_end (&dict);
}

/**
 * pk_transaction_finish_from_idle:
 * @transaction: a transaction which is still new
 * @error_code: why the transaction fails, or %PK_ERROR_ENUM_UNKNOWN if it succeeds
 * @details: (nullable): the message that goes with @error_code
 *
 * Ends a transaction that the daemon answers itself, without authorization
 * and without the backend. The result is sent from an idle callback, since
 * the client has to get the reply to its method call first.
 **/
static void
pk_transaction_finish_from_idle (PkTransaction *transaction,
				 PkErrorEnum error_code,
				 const gchar *details)
{
	guint idle_id;

	transaction->daemon_error_code = error_code;
	transaction->daemon_error_details = g_strdup (details);
	idle_id = g_idle_add (pk_transaction_finished_idle_cb, g_object_ref (transaction));
	g_source_set_name_by_id (idle_id, "[PkTransaction] finished by the daemon");
}

/**
 * pk_transaction_repo_install:
 * @transaction: a new transaction
 * @params: the `(tsa{sv})` arguments of the RepoInstall method
 * @context: the method invocation to reply to
 *
 * Handles the RepoInstall method. The repository file is read right here,
 * before any authorization: what the user is asked to authorize depends on
 * the content of the file, and a file that can not be used needs no
 * authorization to say so.
 *
 * Only a file that is valid and has a section for this system leads to an
 * authorization request and a job for the backend. In all other cases the
 * transaction ends by itself. The repository of the file is reported with
 * RepoDetails if the file has a description, so that the client can refer
 * the user to the help page of the vendor.
 **/
void
pk_transaction_repo_install (PkTransaction *transaction,
			     GVariant *params,
			     GDBusMethodInvocation *context)
{
	PkBitfield transaction_flags;
	PkErrorEnum error_code = PK_ERROR_ENUM_UNKNOWN;
	const gchar *content;
	g_autoptr(GVariant) options = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GError) error_file = NULL;
	g_autoptr(PkRepoFile) file = NULL;
	g_autoptr(PkRepoFilePlan) plan = NULL;
	g_autofree gchar *tmp = NULL;

	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	/* the content is not copied here, and never logged */
	g_variant_get (params, "(t&s@a{sv})", &transaction_flags, &content, &options);

	tmp = pk_transaction_flag_bitfield_to_string (transaction_flags);
	g_debug ("RepoInstall method called: %s", tmp);

	/* nothing but a simulation can be asked for */
	if ((transaction_flags & ~pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_SIMULATE)) != 0) {
		g_set_error (&error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_INPUT_INVALID,
			     "the transaction flags %s are not valid for RepoInstall",
			     tmp);
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	/* an option we do not know may be one the client relies on */
	if (g_variant_n_children (options) > 0) {
		g_set_error_literal (&error,
				     PK_TRANSACTION_ERROR,
				     PK_TRANSACTION_ERROR_INPUT_INVALID,
				     "RepoInstall does not support any options yet");
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	transaction->cached_transaction_flags = transaction_flags;
	pk_transaction_set_role (transaction, PK_ROLE_ENUM_REPO_INSTALL);
	pk_transaction_emit_property_changed (transaction,
					      "TransactionFlags",
					      g_variant_new_uint64 (transaction_flags));

	/* read the file and find the repository it stands for on this system */
	file = pk_repo_file_new ();
	if (!pk_repo_file_parse (file, content, -1, &error_file)) {
		error_code = PK_ERROR_ENUM_REPO_FILE_INVALID;
	} else if (!pk_backend_is_implemented (transaction->backend, PK_ROLE_ENUM_REPO_INSTALL)) {
		error_code = PK_ERROR_ENUM_REPO_NOT_SUPPORTED_ON_OS;
		g_set_error (&error_file,
			     PK_REPO_FILE_ERROR,
			     PK_REPO_FILE_ERROR_NOT_SUPPORTED,
			     "adding repositories is not supported with the '%s' backend",
			     pk_backend_get_name (transaction->backend));
	} else {
		g_autoptr(GError) error_os = NULL;
		g_autoptr(GHashTable) os_release = NULL;
		g_autofree gchar *root_dir = pk_util_get_root_dir (transaction->conf);

		/* read on every call, so that a release upgrade is noticed */
		os_release = pk_os_release_load (root_dir, &error_os);
		if (os_release == NULL) {
			g_warning ("failed to load os-release: %s", error_os->message);
			os_release = g_hash_table_new (g_str_hash, g_str_equal);
		}
		plan = pk_repo_file_resolve (file,
					     pk_backend_get_name (transaction->backend),
					     os_release,
					     &error_file);
		if (plan == NULL) {
			if (g_error_matches (error_file,
					     PK_REPO_FILE_ERROR,
					     PK_REPO_FILE_ERROR_NOT_SUPPORTED))
				error_code = PK_ERROR_ENUM_REPO_NOT_SUPPORTED_ON_OS;
			else
				error_code = PK_ERROR_ENUM_REPO_FILE_INVALID;
		}
	}

	/* the description is of use even if nothing else in the file is; nothing
	 * is configured at this point, so the repository has no state yet */
	if (pk_repo_file_has_info (file)) {
		g_autoptr(PkRepoDetail) item = NULL;

		item = pk_transaction_repo_install_build_detail (file, plan);
		pk_transaction_repo_detail_emit (transaction, item, FALSE);
	}

	if (error_code != PK_ERROR_ENUM_UNKNOWN) {
		pk_transaction_finish_from_idle (transaction, error_code, error_file->message);
		goto out;
	}

	/* a simulation ends here, it has told the client all there is to know */
	if (pk_bitfield_contain (transaction_flags, PK_TRANSACTION_FLAG_ENUM_SIMULATE)) {
		pk_transaction_finish_from_idle (transaction, PK_ERROR_ENUM_UNKNOWN, NULL);
		goto out;
	}

	/* save so we can run later */
	transaction->cached_repo_id = g_strdup (pk_repo_file_get_id (file));
	transaction->repo_file = g_steal_pointer (&file);
	transaction->repo_plan = g_steal_pointer (&plan);

	/* try to get authorization */
	if (!pk_transaction_obtain_authorization (transaction, PK_ROLE_ENUM_REPO_INSTALL, &error))
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
out:
	pk_transaction_dbus_return (context, error);
}

static void
pk_transaction_repo_remove (PkTransaction *transaction,
			    GVariant *params,
			    GDBusMethodInvocation *context)
{
	PkBitfield transaction_flags;
	const gchar *repo_id;
	gboolean autoremove;
	gboolean ret;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *tmp = NULL;

	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	g_variant_get (params, "(t&sb)", &transaction_flags, &repo_id, &autoremove);

	tmp = pk_transaction_flag_bitfield_to_string (transaction_flags);
	g_debug ("RepoRemove method called: %s, %s, %i", tmp, repo_id, autoremove);

	/* not implemented yet */
	if (!pk_backend_is_implemented (transaction->backend, PK_ROLE_ENUM_REPO_REMOVE)) {
		g_set_error_literal (&error,
				     PK_TRANSACTION_ERROR,
				     PK_TRANSACTION_ERROR_NOT_SUPPORTED,
				     "RepoSetData not supported by backend");
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	/* check for sanity */
	ret = pk_transaction_strvalidate (repo_id, &error);
	if (!ret) {
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	/* save so we can run later */
	transaction->cached_repo_id = g_strdup (repo_id);
	transaction->cached_transaction_flags = transaction_flags;
	transaction->cached_autoremove = autoremove;
	pk_transaction_set_role (transaction, PK_ROLE_ENUM_REPO_REMOVE);

	/* try to get authorization */
	ret = pk_transaction_obtain_authorization (transaction, PK_ROLE_ENUM_REPO_REMOVE, &error);
	if (!ret) {
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}
out:
	pk_transaction_dbus_return (context, error);
}

static void
pk_transaction_resolve (PkTransaction *transaction,
			GVariant *params,
			GDBusMethodInvocation *context)
{
	gboolean ret;
	guint i;
	guint length;
	PkBitfield filter;
	g_autoptr(GError) error = NULL;
	g_autofree gchar **packages = NULL;
	g_autofree gchar *packages_temp = NULL;

	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	g_variant_get (params, "(t^a&s)", &filter, &packages);

	packages_temp = pk_package_ids_to_string (packages);
	g_debug ("Resolve method called: %" G_GUINT64_FORMAT ", %s", filter, packages_temp);

	/* not implemented yet */
	if (!pk_backend_is_implemented (transaction->backend, PK_ROLE_ENUM_RESOLVE)) {
		g_set_error (&error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_NOT_SUPPORTED,
			     "Resolve not supported by backend");
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	/* check for length sanity */
	length = g_strv_length (packages);
	if (length == 0) {
		g_set_error (&error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_INPUT_INVALID,
			     "Too few items to process");
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}
	if (length > PK_TRANSACTION_MAX_ITEMS_TO_RESOLVE) {
		g_set_error (&error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_INPUT_INVALID,
			     "Too many items to process (%i/%i)",
			     length,
			     PK_TRANSACTION_MAX_ITEMS_TO_RESOLVE);
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	/* check each package for sanity */
	for (i = 0; i < length; i++) {
		ret = pk_transaction_strvalidate (packages[i], &error);
		if (!ret) {
			pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
			goto out;
		}
	}

	/* save so we can run later */
	transaction->cached_package_ids = g_strdupv (packages);
	transaction->cached_filters = filter;
	pk_transaction_set_role (transaction, PK_ROLE_ENUM_RESOLVE);
	pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_READY);
out:
	pk_transaction_dbus_return (context, error);
}

void
pk_transaction_search_details (PkTransaction *transaction,
			       GVariant *params,
			       GDBusMethodInvocation *context)
{
	gboolean ret;
	PkBitfield filter;
	g_autofree gchar **values = NULL;
	g_autoptr(GError) error = NULL;

	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	g_variant_get (params, "(t^a&s)", &filter, &values);

	g_debug ("SearchDetails method called: %" G_GUINT64_FORMAT ", %s", filter, values[0]);

	/* not implemented yet */
	if (!pk_backend_is_implemented (transaction->backend, PK_ROLE_ENUM_SEARCH_DETAILS)) {
		g_set_error (&error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_NOT_SUPPORTED,
			     "SearchDetails not supported by backend");
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	/* check the search term */
	ret = pk_transaction_search_check (values, &error);
	if (!ret) {
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	/* save so we can run later */
	transaction->cached_filters = filter;
	transaction->cached_values = g_strdupv (values);
	pk_transaction_set_role (transaction, PK_ROLE_ENUM_SEARCH_DETAILS);
	pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_READY);
out:
	pk_transaction_dbus_return (context, error);
}

static void
pk_transaction_search_files (PkTransaction *transaction,
			     GVariant *params,
			     GDBusMethodInvocation *context)
{
	gboolean ret;
	guint i;
	PkBitfield filter;
	g_autofree gchar **values = NULL;
	g_autoptr(GError) error = NULL;

	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	g_variant_get (params, "(t^a&s)", &filter, &values);

	g_debug ("SearchFiles method called: %" G_GUINT64_FORMAT ", %s", filter, values[0]);

	/* not implemented yet */
	if (!pk_backend_is_implemented (transaction->backend, PK_ROLE_ENUM_SEARCH_FILE)) {
		g_set_error (&error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_NOT_SUPPORTED,
			     "SearchFiles not supported by backend");
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	/* check the search term */
	ret = pk_transaction_search_check (values, &error);
	if (!ret) {
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	/* when not an absolute path, disallow slashes in search */
	for (i = 0; values[i] != NULL; i++) {
		if (values[i][0] != '/' && strstr (values[i], "/") != NULL) {
			g_set_error (&error,
				     PK_TRANSACTION_ERROR,
				     PK_TRANSACTION_ERROR_SEARCH_PATH_INVALID,
				     "Invalid search path");
			pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
			goto out;
		}
	}

	/* save so we can run later */
	transaction->cached_filters = filter;
	transaction->cached_values = g_strdupv (values);
	pk_transaction_set_role (transaction, PK_ROLE_ENUM_SEARCH_FILE);
	pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_READY);
out:
	pk_transaction_dbus_return (context, error);
}

static void
pk_transaction_search_groups (PkTransaction *transaction,
			      GVariant *params,
			      GDBusMethodInvocation *context)
{
	gboolean ret;
	guint i;
	PkBitfield filter;
	g_autofree gchar **values = NULL;
	g_autoptr(GError) error = NULL;

	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	g_variant_get (params, "(t^a&s)", &filter, &values);

	g_debug ("SearchGroups method called: %" G_GUINT64_FORMAT ", %s", filter, values[0]);

	/* not implemented yet */
	if (!pk_backend_is_implemented (transaction->backend, PK_ROLE_ENUM_SEARCH_GROUP)) {
		g_set_error (&error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_NOT_SUPPORTED,
			     "SearchGroups not supported by backend");
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	/* check the search term */
	ret = pk_transaction_search_check (values, &error);
	if (!ret) {
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	/* do not allow spaces */
	for (i = 0; values[i] != NULL; i++) {
		if (strstr (values[i], " ") != NULL) {
			g_set_error (&error,
				     PK_TRANSACTION_ERROR,
				     PK_TRANSACTION_ERROR_SEARCH_INVALID,
				     "Invalid search containing spaces");
			pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
			goto out;
		}
	}

	/* save so we can run later */
	transaction->cached_filters = filter;
	transaction->cached_values = g_strdupv (values);
	pk_transaction_set_role (transaction, PK_ROLE_ENUM_SEARCH_GROUP);
	pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_READY);
out:
	pk_transaction_dbus_return (context, error);
}

void
pk_transaction_search_names (PkTransaction *transaction,
			     GVariant *params,
			     GDBusMethodInvocation *context)
{
	gboolean ret;
	PkBitfield filter;
	g_autofree gchar **values = NULL;
	g_autoptr(GError) error = NULL;

	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	g_variant_get (params, "(t^a&s)", &filter, &values);

	g_debug ("SearchNames method called: %" G_GUINT64_FORMAT ", %s", filter, values[0]);

	/* not implemented yet */
	if (!pk_backend_is_implemented (transaction->backend, PK_ROLE_ENUM_SEARCH_NAME)) {
		g_set_error (&error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_NOT_SUPPORTED,
			     "SearchNames not supported by backend");
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	/* check the search term */
	ret = pk_transaction_search_check (values, &error);
	if (!ret) {
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	/* save so we can run later */
	transaction->cached_filters = filter;
	transaction->cached_values = g_strdupv (values);
	pk_transaction_set_role (transaction, PK_ROLE_ENUM_SEARCH_NAME);
	pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_READY);
out:
	pk_transaction_dbus_return (context, error);
}

static gboolean
pk_transaction_hint_check_type (const gchar *key,
				GVariant *value,
				const GVariantType *type,
				GError **error)
{
	if (g_variant_is_of_type (value, type))
		return TRUE;
	g_set_error (error,
		     PK_TRANSACTION_ERROR,
		     PK_TRANSACTION_ERROR_INPUT_INVALID,
		     "hint '%s' expects type '%s', not '%s'",
		     key,
		     (const gchar *) type,
		     g_variant_get_type_string (value));
	return FALSE;
}

static gboolean
pk_transaction_set_hint (PkTransaction *transaction,
			 const gchar *key,
			 GVariant *value,
			 GError **error)
{
	/* we may log unknown hint names */
	if (!pk_check_string_safe (key, -1)) {
		g_set_error_literal (error,
				     PK_TRANSACTION_ERROR,
				     PK_TRANSACTION_ERROR_INPUT_INVALID,
				     "Invalid hint name passed to daemon");
		return FALSE;
	}

	if (g_strcmp0 (key, "locale") == 0) {
		const gchar *locale;

		if (!pk_transaction_hint_check_type (key, value, G_VARIANT_TYPE_STRING, error))
			return FALSE;

		/* backends hand the locale to setlocale() and to the environment
		 * of the tools they run, which look up files by its name */
		locale = g_variant_get_string (value, NULL);
		if (!pk_transaction_identifier_validate (locale, "locale", error))
			return FALSE;
		pk_backend_job_set_locale (transaction->job, locale);
		return TRUE;
	}

	if (g_strcmp0 (key, "background") == 0) {
		if (!pk_transaction_hint_check_type (key, value, G_VARIANT_TYPE_BOOLEAN, error))
			return FALSE;
		pk_backend_job_set_background (transaction->job, g_variant_get_boolean (value));
		return TRUE;
	}

	if (g_strcmp0 (key, "interactive") == 0) {
		if (!pk_transaction_hint_check_type (key, value, G_VARIANT_TYPE_BOOLEAN, error))
			return FALSE;
		pk_backend_job_set_interactive (transaction->job, g_variant_get_boolean (value));
		return TRUE;
	}

	if (g_strcmp0 (key, "cache-age") == 0) {
		guint cache_age;

		if (!pk_transaction_hint_check_type (key, value, G_VARIANT_TYPE_UINT32, error))
			return FALSE;
		cache_age = g_variant_get_uint32 (value);
		if (cache_age == 0) {
			g_set_error_literal (error,
					     PK_TRANSACTION_ERROR,
					     PK_TRANSACTION_ERROR_INPUT_INVALID,
					     "cannot set a cache age of zero");
			return FALSE;
		}
		pk_backend_job_set_cache_age (transaction->job, cache_age);
		return TRUE;
	}

	/* to preserve forwards and backwards compatibility, we ignore
	 * extra options here */
	g_warning ("unknown hint: %s", key);
	return TRUE;
}

static void
pk_transaction_get_frontend_socket (PkTransaction *transaction,
				    GVariant *params,
				    GDBusMethodInvocation *context)
{
	gint handle;
	g_autoptr(GError) error = NULL;
	g_autoptr(GUnixFDList) fds = g_unix_fd_list_new ();

	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	g_debug ("GetFrontendSocket method called");

	if (!pk_backend_supports_frontend_socket (transaction->backend)) {
		g_set_error_literal (&error,
				     PK_TRANSACTION_ERROR,
				     PK_TRANSACTION_ERROR_NOT_SUPPORTED,
				     "GetFrontendSocket not supported by backend");
		pk_transaction_dbus_return (context, error);
		return;
	}

	if (transaction->frontend_socket == NULL) {
		g_autofree gchar *runtime_dir = NULL;
		g_autofree gchar *name = NULL;
		g_autofree gchar *path = NULL;
		g_autoptr(GSocketAddress) address = NULL;
		g_autoptr(GSocket) socket = NULL;

		/* the runtime dir is private to root, as are the backend processes
		 * that connect to the socket */
		runtime_dir = pk_util_get_runtime_dir (transaction->conf, &error);
		if (runtime_dir == NULL)
			goto out;
		name = g_path_get_basename (transaction->tid);
		path = g_strdup_printf ("%s/frontend-%s.sock", runtime_dir, name);
		socket = g_socket_new (G_SOCKET_FAMILY_UNIX,
				       G_SOCKET_TYPE_STREAM,
				       G_SOCKET_PROTOCOL_DEFAULT,
				       &error);
		if (socket == NULL)
			goto out;
		address = g_unix_socket_address_new (path);
		if (!g_socket_bind (socket, address, TRUE, &error) ||
		    !g_socket_listen (socket, &error))
			goto out;
		transaction->frontend_socket = g_steal_pointer (&socket);
		transaction->frontend_socket_path = g_steal_pointer (&path);
		pk_backend_job_set_frontend_socket (transaction->job,
						    transaction->frontend_socket_path);
	}

	handle = g_unix_fd_list_append (fds,
					g_socket_get_fd (transaction->frontend_socket),
					&error);
	if (handle < 0)
		goto out;
	g_dbus_method_invocation_return_value_with_unix_fd_list (context,
								 g_variant_new ("(h)", handle),
								 fds);
	return;

out:
	g_prefix_error (&error, "cannot create frontend socket: ");
	pk_transaction_dbus_return (context, error);
}

/**
 * pk_transaction_set_hints:
 * @transaction: a #PkTransaction
 * @hints: the hints as a vardict, i.e. `a{sv}`
 * @error: a #GError, or %NULL
 *
 * Applies the hints the client passed when it created the transaction.
 * Hints can only be set before the transaction is used, so the backend
 * sees the same values for the whole run.
 *
 * Returns: %TRUE if all hints were valid
 **/
gboolean
pk_transaction_set_hints (PkTransaction *transaction, GVariant *hints, GError **error)
{
	const gchar *key;
	GVariant *value;
	GVariantIter iter;
	g_autofree gchar *dbg = NULL;

	g_return_val_if_fail (PK_IS_TRANSACTION (transaction), FALSE);
	g_return_val_if_fail (transaction->tid != NULL, FALSE);
	g_return_val_if_fail (hints != NULL, FALSE);
	g_return_val_if_fail (g_variant_is_of_type (hints, G_VARIANT_TYPE_VARDICT), FALSE);

	dbg = g_variant_print (hints, FALSE);
	g_debug ("setting hints on %s: %s", transaction->tid, dbg);

	g_variant_iter_init (&iter, hints);
	while (g_variant_iter_loop (&iter, "{&sv}", &key, &value)) {
		if (!pk_transaction_set_hint (transaction, key, value, error)) {
			g_variant_unref (value);
			return FALSE;
		}
	}
	return TRUE;
}

static void
pk_transaction_update_packages (PkTransaction *transaction,
				GVariant *params,
				GDBusMethodInvocation *context)
{
	gboolean ret;
	PkBitfield transaction_flags;
	g_autoptr(GError) error = NULL;
	g_autofree gchar **package_ids = NULL;
	g_autofree gchar *package_ids_temp = NULL;
	g_autofree gchar *transaction_flags_temp = NULL;

	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	g_variant_get (params, "(t^a&s)", &transaction_flags, &package_ids);

	package_ids_temp = pk_package_ids_to_string (package_ids);
	transaction_flags_temp = pk_transaction_flag_bitfield_to_string (transaction_flags);
	g_debug ("UpdatePackages method called: %s (transaction_flags: %s)",
		 package_ids_temp,
		 transaction_flags_temp);

	/* not implemented yet */
	if (!pk_backend_is_implemented (transaction->backend, PK_ROLE_ENUM_UPDATE_PACKAGES)) {
		g_set_error (&error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_NOT_SUPPORTED,
			     "UpdatePackages not supported by backend");
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	/* check package_ids */
	ret = pk_package_ids_check (package_ids);
	if (!ret) {
		g_set_error (&error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_PACKAGE_ID_INVALID,
			     "The package-IDs '%s' are not valid",
			     package_ids_temp);
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	/* save so we can run later */
	transaction->cached_transaction_flags = transaction_flags;
	transaction->cached_package_ids = g_strdupv (package_ids);
	pk_transaction_set_role (transaction, PK_ROLE_ENUM_UPDATE_PACKAGES);

	/* this changed */
	pk_transaction_emit_property_changed (transaction,
					      "TransactionFlags",
					      g_variant_new_uint64 (transaction_flags));

	/* try to get authorization */
	ret = pk_transaction_obtain_authorization (transaction,
						   PK_ROLE_ENUM_UPDATE_PACKAGES,
						   &error);
	if (!ret) {
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}
out:
	pk_transaction_dbus_return (context, error);
}

static void
pk_transaction_what_provides (PkTransaction *transaction,
			      GVariant *params,
			      GDBusMethodInvocation *context)
{
	gboolean ret;
	PkBitfield filter;
	g_autofree gchar **values = NULL;
	g_autoptr(GError) error = NULL;

	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	g_variant_get (params, "(t^a&s)", &filter, &values);

	g_debug ("WhatProvides method called: %s", values[0]);

	/* not implemented yet */
	if (!pk_backend_is_implemented (transaction->backend, PK_ROLE_ENUM_WHAT_PROVIDES)) {
		g_set_error (&error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_NOT_SUPPORTED,
			     "WhatProvides not supported by backend");
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	/* check the search term */
	ret = pk_transaction_search_check (values, &error);
	if (!ret) {
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	/* save so we can run later */
	transaction->cached_filters = filter;
	transaction->cached_values = g_strdupv (values);
	pk_transaction_set_role (transaction, PK_ROLE_ENUM_WHAT_PROVIDES);
	pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_READY);
out:
	pk_transaction_dbus_return (context, error);
}

static void
pk_transaction_upgrade_system (PkTransaction *transaction,
			       GVariant *params,
			       GDBusMethodInvocation *context)
{
	gboolean ret;
	PkBitfield transaction_flags;
	const gchar *upgrade_id;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *transaction_flags_temp = NULL;

	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	g_variant_get (params, "(t&s)", &transaction_flags, &upgrade_id);

	transaction_flags_temp = pk_transaction_flag_bitfield_to_string (transaction_flags);
	g_debug ("UpgradeSystem method called: %s (transaction_flags: %s)",
		 upgrade_id,
		 transaction_flags_temp);

	/* not implemented yet */
	if (!pk_backend_is_implemented (transaction->backend, PK_ROLE_ENUM_UPGRADE_SYSTEM)) {
		g_set_error (&error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_NOT_SUPPORTED,
			     "UpgradeSystem not supported by backend");
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	/* validate the upgrade ID and ensure it is sane */
	if (!pk_transaction_upgrade_id_validate (upgrade_id, &error)) {
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	/* save so we can run later */
	transaction->cached_transaction_flags = transaction_flags;
	transaction->cached_value = g_strdup (upgrade_id);
	pk_transaction_set_role (transaction, PK_ROLE_ENUM_UPGRADE_SYSTEM);

	/* this changed */
	pk_transaction_emit_property_changed (transaction,
					      "TransactionFlags",
					      g_variant_new_uint64 (transaction_flags));

	/* try to get authorization */
	ret = pk_transaction_obtain_authorization (transaction,
						   PK_ROLE_ENUM_UPGRADE_SYSTEM,
						   &error);
	if (!ret) {
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}
out:
	pk_transaction_dbus_return (context, error);
}

static void
pk_transaction_repair_system (PkTransaction *transaction,
			      GVariant *params,
			      GDBusMethodInvocation *context)
{
	gboolean ret;
	PkBitfield transaction_flags;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *transaction_flags_temp = NULL;

	g_return_if_fail (PK_IS_TRANSACTION (transaction));
	g_return_if_fail (transaction->tid != NULL);

	g_variant_get (params, "(t)", &transaction_flags);

	transaction_flags_temp = pk_transaction_flag_bitfield_to_string (transaction_flags);
	g_debug ("RepairSystem method called  (transaction_flags: %s)", transaction_flags_temp);

	/* not implemented yet */
	if (!pk_backend_is_implemented (transaction->backend, PK_ROLE_ENUM_REPAIR_SYSTEM)) {
		g_set_error (&error,
			     PK_TRANSACTION_ERROR,
			     PK_TRANSACTION_ERROR_NOT_SUPPORTED,
			     "RepairSystem not supported by backend");
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}

	/* save so we can run later */
	transaction->cached_transaction_flags = transaction_flags;
	pk_transaction_set_role (transaction, PK_ROLE_ENUM_REPAIR_SYSTEM);

	/* this changed */
	pk_transaction_emit_property_changed (transaction,
					      "TransactionFlags",
					      g_variant_new_uint64 (transaction_flags));

	/* try to get authorization */
	ret = pk_transaction_obtain_authorization (transaction, PK_ROLE_ENUM_REPAIR_SYSTEM, &error);
	if (!ret) {
		pk_transaction_set_state (transaction, PK_TRANSACTION_STATE_ERROR);
		goto out;
	}
out:
	pk_transaction_dbus_return (context, error);
}

static GVariant *
_g_variant_new_maybe_string (const gchar *value)
{
	if (value == NULL)
		return g_variant_new_string ("");
	return g_variant_new_string (value);
}

static GVariant *
pk_transaction_get_property (GDBusConnection *connection_,
			     const gchar *sender,
			     const gchar *object_path,
			     const gchar *interface_name,
			     const gchar *property_name,
			     GError **error,
			     gpointer user_data)
{
	PkTransaction *transaction = PK_TRANSACTION (user_data);

	/* Ensure that progress signal emissions are done before we potentially
	 * return more up-to-date property values. */
	flush_progress_changed (transaction);

	if (g_strcmp0 (property_name, "Role") == 0)
		return g_variant_new_uint32 (transaction->role);
	if (g_strcmp0 (property_name, "Status") == 0)
		return g_variant_new_uint32 (transaction->status);
	if (g_strcmp0 (property_name, "Uid") == 0)
		return g_variant_new_uint32 (transaction->client_uid);
	if (g_strcmp0 (property_name, "Sender") == 0)
		return _g_variant_new_maybe_string (transaction->sender);
	if (g_strcmp0 (property_name, "Percentage") == 0)
		return g_variant_new_uint32 (transaction->percentage);
	if (g_strcmp0 (property_name, "AllowCancel") == 0)
		return g_variant_new_boolean (transaction->allow_cancel);
	if (g_strcmp0 (property_name, "CallerActive") == 0)
		return g_variant_new_boolean (transaction->caller_active);
	if (g_strcmp0 (property_name, "Speed") == 0)
		return g_variant_new_uint64 (transaction->speed);
	if (g_strcmp0 (property_name, "DownloadSizeRemaining") == 0)
		return g_variant_new_uint64 (transaction->download_size_remaining);
	if (g_strcmp0 (property_name, "TransactionFlags") == 0)
		return g_variant_new_uint64 (transaction->cached_transaction_flags);

	g_set_error (error,
		     G_DBUS_ERROR,
		     G_DBUS_ERROR_UNKNOWN_PROPERTY,
		     "Unknown transaction property ‘%s’",
		     property_name);
	return NULL;
}

static void
pk_transaction_method_call (GDBusConnection *connection_,
			    const gchar *sender,
			    const gchar *object_path,
			    const gchar *interface_name,
			    const gchar *method_name,
			    GVariant *parameters,
			    GDBusMethodInvocation *invocation,
			    gpointer user_data)
{
	PkTransaction *transaction = PK_TRANSACTION (user_data);

	g_return_if_fail (transaction->sender != NULL);

	/* check is the same as the sender that did CreateTransaction */
	if (g_strcmp0 (transaction->sender, sender) != 0) {
		g_dbus_method_invocation_return_error (invocation,
						       PK_TRANSACTION_ERROR,
						       PK_TRANSACTION_ERROR_REFUSED_BY_POLICY,
						       "sender does not match (%s vs %s)",
						       sender,
						       transaction->sender);
		return;
	}
	if (g_strcmp0 (method_name, "Cancel") == 0) {
		pk_transaction_cancel (transaction, parameters, invocation);
		return;
	}

	/* All action methods below must only be invoked once on a new transaction.
	 * Reject any attempt to re-invoke them after the transaction has been initialized,
	 * preventing situations where a second D-Bus call could overwrite transaction flags
	 * (or other cached state) after authorization has already been granted for the previous
	 * request based on the old parameters. */
	if (transaction->state != PK_TRANSACTION_STATE_NEW) {
		g_dbus_method_invocation_return_error (
		    invocation,
		    PK_TRANSACTION_ERROR,
		    PK_TRANSACTION_ERROR_INVALID_STATE,
		    "cannot call %s on transaction %s: "
		    "already in state %s",
		    method_name,
		    transaction->tid,
		    pk_transaction_state_to_string (transaction->state));
		return;
	}

	/* A transaction which the daemon answers itself stays new until its
	 * result is sent from an idle callback, and has a role by then. */
	if (transaction->role != PK_ROLE_ENUM_UNKNOWN) {
		g_dbus_method_invocation_return_error (
		    invocation,
		    PK_TRANSACTION_ERROR,
		    PK_TRANSACTION_ERROR_INVALID_STATE,
		    "cannot call %s on transaction %s: it is used for %s already",
		    method_name,
		    transaction->tid,
		    pk_role_enum_to_string (transaction->role));
		return;
	}

	if (g_strcmp0 (method_name, "GetFrontendSocket") == 0) {
		pk_transaction_get_frontend_socket (transaction, parameters, invocation);
		return;
	}
	if (g_strcmp0 (method_name, "AcceptEula") == 0) {
		pk_transaction_accept_eula (transaction, parameters, invocation);
		return;
	}
	if (g_strcmp0 (method_name, "DownloadPackages") == 0) {
		pk_transaction_download_packages (transaction, parameters, invocation);
		return;
	}
	if (g_strcmp0 (method_name, "GetDependencies") == 0) {
		pk_transaction_get_dependencies (transaction, parameters, invocation);
		return;
	}
	if (g_strcmp0 (method_name, "GetDetails") == 0) {
		pk_transaction_get_details (transaction, parameters, invocation);
		return;
	}
	if (g_strcmp0 (method_name, "GetDetailsLocal") == 0) {
		pk_transaction_get_details_local (transaction, parameters, invocation);
		return;
	}
	if (g_strcmp0 (method_name, "GetFilesLocal") == 0) {
		pk_transaction_get_files_local (transaction, parameters, invocation);
		return;
	}
	if (g_strcmp0 (method_name, "GetFiles") == 0) {
		pk_transaction_get_files (transaction, parameters, invocation);
		return;
	}
	if (g_strcmp0 (method_name, "GetHistory") == 0) {
		pk_transaction_get_history (transaction, parameters, invocation);
		return;
	}
	if (g_strcmp0 (method_name, "GetPackages") == 0) {
		pk_transaction_get_packages (transaction, parameters, invocation);
		return;
	}
	if (g_strcmp0 (method_name, "GetRepoList") == 0) {
		pk_transaction_get_repo_list (transaction, parameters, invocation);
		return;
	}
	if (g_strcmp0 (method_name, "GetDependents") == 0) {
		pk_transaction_get_dependents (transaction, parameters, invocation);
		return;
	}
	if (g_strcmp0 (method_name, "GetUpdateDetail") == 0) {
		pk_transaction_get_update_detail (transaction, parameters, invocation);
		return;
	}
	if (g_strcmp0 (method_name, "GetUpdates") == 0) {
		pk_transaction_get_updates (transaction, parameters, invocation);
		return;
	}
	if (g_strcmp0 (method_name, "GetSystemUpgrades") == 0) {
		pk_transaction_get_system_upgrades (transaction, parameters, invocation);
		return;
	}
	if (g_strcmp0 (method_name, "InstallFiles") == 0) {
		pk_transaction_install_files (transaction, parameters, invocation);
		return;
	}
	if (g_strcmp0 (method_name, "InstallPackages") == 0) {
		pk_transaction_install_packages (transaction, parameters, invocation);
		return;
	}
	if (g_strcmp0 (method_name, "TrustSigningKey") == 0) {
		pk_transaction_trust_signing_key (transaction, parameters, invocation);
		return;
	}
	if (g_strcmp0 (method_name, "RefreshCache") == 0) {
		pk_transaction_refresh_cache (transaction, parameters, invocation);
		return;
	}
	if (g_strcmp0 (method_name, "RemovePackages") == 0) {
		pk_transaction_remove_packages (transaction, parameters, invocation);
		return;
	}
	if (g_strcmp0 (method_name, "RepoEnable") == 0) {
		pk_transaction_repo_enable (transaction, parameters, invocation);
		return;
	}
	if (g_strcmp0 (method_name, "RepoSetData") == 0) {
		pk_transaction_repo_set_data (transaction, parameters, invocation);
		return;
	}
	if (g_strcmp0 (method_name, "RepoInstall") == 0) {
		pk_transaction_repo_install (transaction, parameters, invocation);
		return;
	}
	if (g_strcmp0 (method_name, "RepoRemove") == 0) {
		pk_transaction_repo_remove (transaction, parameters, invocation);
		return;
	}
	if (g_strcmp0 (method_name, "Resolve") == 0) {
		pk_transaction_resolve (transaction, parameters, invocation);
		return;
	}
	if (g_strcmp0 (method_name, "SearchDetails") == 0) {
		pk_transaction_search_details (transaction, parameters, invocation);
		return;
	}
	if (g_strcmp0 (method_name, "SearchFiles") == 0) {
		pk_transaction_search_files (transaction, parameters, invocation);
		return;
	}
	if (g_strcmp0 (method_name, "SearchGroups") == 0) {
		pk_transaction_search_groups (transaction, parameters, invocation);
		return;
	}
	if (g_strcmp0 (method_name, "SearchNames") == 0) {
		pk_transaction_search_names (transaction, parameters, invocation);
		return;
	}
	if (g_strcmp0 (method_name, "UpdatePackages") == 0) {
		pk_transaction_update_packages (transaction, parameters, invocation);
		return;
	}
	if (g_strcmp0 (method_name, "WhatProvides") == 0) {
		pk_transaction_what_provides (transaction, parameters, invocation);
		return;
	}
	if (g_strcmp0 (method_name, "UpgradeSystem") == 0) {
		pk_transaction_upgrade_system (transaction, parameters, invocation);
		return;
	}
	if (g_strcmp0 (method_name, "RepairSystem") == 0) {
		pk_transaction_repair_system (transaction, parameters, invocation);
		return;
	}

	/* nothing matched */
	g_dbus_method_invocation_return_error (invocation,
					       PK_TRANSACTION_ERROR,
					       PK_TRANSACTION_ERROR_INVALID_STATE,
					       "method from %s not recognised",
					       sender);
}

gboolean
pk_transaction_set_tid (PkTransaction *transaction, const gchar *tid)
{
	static const GDBusInterfaceVTable interface_vtable = {
		.method_call = pk_transaction_method_call,
		.get_property = pk_transaction_get_property,
		.set_property = NULL
	};

	g_return_val_if_fail (PK_IS_TRANSACTION (transaction), FALSE);
	g_return_val_if_fail (tid != NULL, FALSE);
	g_return_val_if_fail (transaction->tid == NULL, FALSE);

	transaction->tid = g_strdup (tid);

	/* register org.freedesktop.packagekit1.Transaction */
	transaction->connection = g_bus_get_sync (G_BUS_TYPE_SYSTEM, NULL, NULL);
	g_assert (transaction->connection != NULL);
	transaction->registration_id = g_dbus_connection_register_object (
	    transaction->connection,
	    tid,
	    transaction->introspection->interfaces[0],
	    &interface_vtable,
	    transaction, /* user_data */
	    NULL,	 /* user_data_free_func */
	    NULL);	 /* GError** */
	g_assert (transaction->registration_id > 0);
	return TRUE;
}

void
pk_transaction_reset_after_lock_error (PkTransaction *transaction)
{
	g_return_if_fail (PK_IS_TRANSACTION (transaction));

	/* clear results */
	g_object_unref (transaction->results);
	transaction->results = pk_results_new ();
	transaction->emitted_error_code = FALSE;

	/* the next attempt starts with a clean job */
	pk_backend_job_reset (transaction->job);

	/* reset transaction state, set_state() refuses to go back to an earlier one */
	transaction->state = PK_TRANSACTION_STATE_READY;

	g_debug ("transaction has been reset after lock-required issue.");
}

/**
 * pk_transaction_fail_after_lock_error:
 *
 * Gives up on a transaction that was reset after failing to get the lock too
 * often. It is finished right away, so it never looks like it is waiting to run.
 **/
void
pk_transaction_fail_after_lock_error (PkTransaction *transaction)
{
	g_return_if_fail (PK_IS_TRANSACTION (transaction));

	pk_transaction_daemon_error_emit (
	    transaction,
	    PK_ERROR_ENUM_CANNOT_GET_LOCK,
	    "Unable to lock package database! There is probably another "
	    "application using it already.");
	pk_transaction_finished_cb (transaction->job, PK_EXIT_ENUM_FAILED, transaction);
}

static void
pk_transaction_class_init (PkTransactionClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);
	object_class->dispose = pk_transaction_dispose;
	object_class->finalize = pk_transaction_finalize;

	signals[SIGNAL_FINISHED] = g_signal_new ("finished",
						 G_TYPE_FROM_CLASS (object_class),
						 G_SIGNAL_RUN_LAST,
						 0,
						 NULL,
						 NULL,
						 g_cclosure_marshal_VOID__VOID,
						 G_TYPE_NONE,
						 0);
	signals[SIGNAL_STATE_CHANGED] = g_signal_new ("state-changed",
						      G_TYPE_FROM_CLASS (object_class),
						      G_SIGNAL_RUN_LAST,
						      0,
						      NULL,
						      NULL,
						      g_cclosure_marshal_VOID__UINT,
						      G_TYPE_NONE,
						      1,
						      G_TYPE_UINT);
	signals[SIGNAL_ALLOW_CANCEL_CHANGED] = g_signal_new ("allow-cancel-changed",
							     G_TYPE_FROM_CLASS (object_class),
							     G_SIGNAL_RUN_LAST,
							     0,
							     NULL,
							     NULL,
							     g_cclosure_marshal_VOID__UINT,
							     G_TYPE_NONE,
							     1,
							     G_TYPE_UINT);
}

static void
pk_transaction_init (PkTransaction *transaction)
{
	transaction->allow_cancel = TRUE;
	transaction->caller_active = TRUE;
	transaction->cached_transaction_flags = PK_TRANSACTION_FLAG_ENUM_NONE;
	transaction->cached_filters = PK_FILTER_ENUM_NONE;
	transaction->client_uid = PK_TRANSACTION_UID_INVALID;
	transaction->client_pid = PK_TRANSACTION_PID_INVALID;
	transaction->role = PK_ROLE_ENUM_UNKNOWN;
	transaction->status = PK_STATUS_ENUM_WAIT;
	transaction->percentage = PK_BACKEND_PERCENTAGE_INVALID;
	transaction->state = PK_TRANSACTION_STATE_UNKNOWN;
	transaction->dbus = pk_dbus_new ();
	transaction->results = pk_results_new ();
	transaction->cancellable = g_cancellable_new ();
}

static void
pk_transaction_dispose (GObject *object)
{
	PkTransaction *transaction;

	g_return_if_fail (PK_IS_TRANSACTION (object));

	transaction = PK_TRANSACTION (object);

	/* were we waiting for the client to authorise */
	if (transaction->waiting_for_auth) {
		g_cancellable_cancel (transaction->cancellable);
		/* emit an ::ErrorCode() and then ::Finished() */
		pk_transaction_error_code_emit (transaction,
						PK_ERROR_ENUM_NOT_AUTHORIZED,
						"client did not authorize action");
		pk_transaction_finished_emit (transaction, PK_EXIT_ENUM_FAILED, 0);
	}

	if (transaction->registration_id > 0) {
		/* We should have emitted ::Finished if the object was ever registered and committed */
		if (transaction->state != PK_TRANSACTION_STATE_UNKNOWN &&
		    transaction->state != PK_TRANSACTION_STATE_ERROR &&
		    transaction->state != PK_TRANSACTION_STATE_NEW)
			g_assert (transaction->emitted_finished);

		g_dbus_connection_unregister_object (transaction->connection,
						     transaction->registration_id);
		transaction->registration_id = 0;
	}

	unschedule_progress_changed (transaction);
	pk_transaction_flush_results (transaction);

	/* send signal to clients that we are about to be destroyed */
	if (transaction->connection != NULL) {
		g_debug ("emitting destroy %s", transaction->tid);
		g_dbus_connection_emit_signal (transaction->connection,
					       NULL,
					       transaction->tid,
					       PK_DBUS_INTERFACE_TRANSACTION,
					       "Destroy",
					       NULL,
					       NULL);
	}

	G_OBJECT_CLASS (pk_transaction_parent_class)->dispose (object);
}

static void
pk_transaction_finalize (GObject *object)
{
	PkTransaction *transaction;

	g_return_if_fail (PK_IS_TRANSACTION (object));

	transaction = PK_TRANSACTION (object);

	if (transaction->results_timeout_source != NULL) {
		g_source_destroy (transaction->results_timeout_source);
		g_clear_pointer (&transaction->results_timeout_source, g_source_unref);
	}
	g_clear_pointer (&transaction->details_batch, g_variant_builder_unref);
	g_clear_pointer (&transaction->repo_details_batch, g_variant_builder_unref);
	if (transaction->subject != NULL)
		g_object_unref (transaction->subject);
	if (transaction->watch_id > 0)
		g_bus_unwatch_name (transaction->watch_id);
	g_free (transaction->cached_key_id);
	g_strfreev (transaction->cached_package_ids);
	g_free (transaction->cached_transaction_id);
	g_free (transaction->cached_directory);
	g_clear_object (&transaction->cached_fds);
	if (transaction->frontend_socket != NULL) {
		/* the client and its agent hold copies of the socket: shutting
		 * it down tells them the transaction is gone */
		g_socket_shutdown (transaction->frontend_socket, TRUE, TRUE, NULL);
		g_socket_close (transaction->frontend_socket, NULL);
		g_unlink (transaction->frontend_socket_path);
	}
	g_clear_object (&transaction->frontend_socket);
	g_free (transaction->frontend_socket_path);
	g_strfreev (transaction->cached_values);
	g_free (transaction->cached_repo_id);
	g_clear_object (&transaction->repo_file);
	g_clear_object (&transaction->repo_plan);
	g_free (transaction->daemon_error_details);
	g_free (transaction->cached_parameter);
	g_free (transaction->cached_value);
	g_free (transaction->tid);
	g_free (transaction->sender);
	g_free (transaction->cmdline);

	if (transaction->connection != NULL)
		g_object_unref (transaction->connection);
	if (transaction->introspection != NULL)
		g_dbus_node_info_unref (transaction->introspection);

	g_key_file_unref (transaction->conf);
	g_object_unref (transaction->dbus);
	if (transaction->backend != NULL)
		g_object_unref (transaction->backend);
	g_object_unref (transaction->job);
	g_object_unref (transaction->transaction_db);
	g_object_unref (transaction->results);
	if (transaction->authority != NULL)
		g_object_unref (transaction->authority);
	g_object_unref (transaction->cancellable);

	G_OBJECT_CLASS (pk_transaction_parent_class)->finalize (object);
}

PkTransaction *
pk_transaction_new (GKeyFile *conf, GDBusNodeInfo *introspection)
{
	PkTransaction *transaction;
	g_autoptr(GError) error = NULL;

	transaction = g_object_new (PK_TYPE_TRANSACTION, NULL);
	transaction->conf = g_key_file_ref (conf);
	transaction->job = pk_backend_job_new (conf);
	transaction->introspection = g_dbus_node_info_ref (introspection);

	transaction->transaction_db = pk_transaction_db_new (conf);
	if (!pk_transaction_db_load (transaction->transaction_db, &error))
		g_error ("PkEngine: failed to load transaction db: %s", error->message);

	return PK_TRANSACTION (transaction);
}
