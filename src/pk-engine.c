/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 *
 * Copyright (C) 2007-2011 Richard Hughes <richard@hughsie.com>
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
#include <time.h>
#include <errno.h>

#include <string.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/utsname.h>
#include <sys/stat.h>
#ifdef HAVE_UNISTD_H
#include <unistd.h>
#endif /* HAVE_UNISTD_H */

#include <glib/gi18n.h>
#include <glib/gstdio.h>
#include <gio/gunixfdlist.h>
#include <pk-common-private.h>
#include <pk-version.h>
#include <polkit/polkit.h>

#include "pk-backend.h"
#include "pk-dbus.h"
#include "pk-engine.h"
#include "pk-offline-utils.h"
#include "pk-proxy-store.h"
#include "pk-shared.h"
#include "pk-transaction-db.h"
#include "pk-transaction.h"
#include "pk-scheduler.h"

static void pk_engine_finalize (GObject *object);
static void pk_engine_set_locked (PkEngine *engine, gboolean is_locked);
static void pk_engine_refresh_reboot_required (PkEngine *engine);

/* how long to wait when we get the StateHasChanged method */
#define PK_ENGINE_STATE_CHANGED_TIMEOUT_PRIORITY 2 /* s */

/* how long to wait after the computer has been resumed or any system event */
#define PK_ENGINE_STATE_CHANGED_TIMEOUT_NORMAL 600 /* s */

/* polkit actions guarding the offline update machinery */
#define PK_POLKIT_ACTION_SCHEDULE_OFFLINE_UPDATE \
	"org.freedesktop.packagekit.schedule-offline-update"
#define PK_POLKIT_ACTION_SCHEDULE_OFFLINE_UPGRADE \
	"org.freedesktop.packagekit.schedule-offline-upgrade"
#define PK_POLKIT_ACTION_INSTALL_UNTRUSTED "org.freedesktop.packagekit.package-install-untrusted"
#define PK_POLKIT_ACTION_CLEAR_OFFLINE_RESULTS "org.freedesktop.packagekit.clear-offline-results"

/* polkit action guarding DaemonYield, which stops pending transactions for all users */
#define PK_POLKIT_ACTION_DAEMON_YIELD "org.freedesktop.packagekit.daemon-yield"

/* the properties of the Offline interface, which are all dictionaries */
typedef enum {
	PK_ENGINE_OFFLINE_PROP_PREPARED_UPDATE,
	PK_ENGINE_OFFLINE_PROP_PREPARED_UPGRADE,
	PK_ENGINE_OFFLINE_PROP_SCHEDULED,
	PK_ENGINE_OFFLINE_PROP_RESULTS,
	PK_ENGINE_OFFLINE_PROP_LAST
} PkEngineOfflineProp;

static const struct
{
	const gchar *name;
	GVariant *(*read) (void);
} pk_engine_offline_props[PK_ENGINE_OFFLINE_PROP_LAST] = {
	[PK_ENGINE_OFFLINE_PROP_PREPARED_UPDATE] = { "PreparedUpdate",
						     pk_offline_prepared_update_to_variant },
	[PK_ENGINE_OFFLINE_PROP_PREPARED_UPGRADE] = { "PreparedUpgrade",
						      pk_offline_prepared_upgrade_to_variant },
	[PK_ENGINE_OFFLINE_PROP_SCHEDULED] = { "Scheduled", pk_offline_scheduled_to_variant },
	[PK_ENGINE_OFFLINE_PROP_RESULTS] = { "Results", pk_offline_results_to_variant },
};

struct _PkEngine
{
	GObject parent;
	GTimer *timer;
	gboolean notify_clients_of_upgrade;
	gboolean shutdown_when_convenient;
	guint yield_quit_id;
	PkScheduler *scheduler;
	PkTransactionDb *transaction_db;
	PkBackend *backend;
	GKeyFile *conf;
	PkDbus *dbus;
	GFileMonitor *monitor_conf;
	GFileMonitor *monitor_binary;
	PkBitfield roles;
	PkBitfield groups;
	PkBitfield filters;
	gchar **mime_types;
	const gchar *backend_name;
	const gchar *backend_description;
	const gchar *backend_author;
	gchar *os_id;
	gchar **reboot_package_ids; /* NULL if no system restart is pending */
	GVariant *offline_props[PK_ENGINE_OFFLINE_PROP_LAST]; /* last known values */
	guint timeout_priority_id;
	guint timeout_normal_id;
	PolkitAuthority *authority;
	gboolean locked;
	guint owner_id;
	GDBusNodeInfo *introspection;
	GDBusConnection *connection;
	GDBusProxy *logind_proxy;
	gint logind_fd;
	gboolean logind_tried;
};

enum {
	SIGNAL_QUIT,
	SIGNAL_LAST
};

static guint signals[SIGNAL_LAST] = { 0 };

G_DEFINE_TYPE (PkEngine, pk_engine, G_TYPE_OBJECT)

/* prototype */
gboolean pk_engine_filter_check (const gchar *filter, GError **error);

#define PK_ENGINE_ERROR_PREFIX PK_DBUS_INTERFACE ".Error."

/* clang-format off */
static const GDBusErrorEntry pk_engine_error_entries[] = {
	{ PK_ENGINE_ERROR_DENIED,                    PK_ENGINE_ERROR_PREFIX "Denied" },
	{ PK_ENGINE_ERROR_INVALID_STATE,             PK_ENGINE_ERROR_PREFIX "InvalidState" },
	{ PK_ENGINE_ERROR_NOT_SUPPORTED,             PK_ENGINE_ERROR_PREFIX "NotSupported" },
	{ PK_ENGINE_ERROR_CANNOT_SET_PROXY,          PK_ENGINE_ERROR_PREFIX "CannotSetProxy" },
	{ PK_ENGINE_ERROR_CANNOT_CREATE_TRANSACTION, PK_ENGINE_ERROR_PREFIX "CannotCreateTransaction" },
	{ PK_ENGINE_ERROR_NO_DATA,                   PK_ENGINE_ERROR_PREFIX "NoData" },
};
/* clang-format on */

GQuark
pk_engine_error_quark (void)
{
	G_STATIC_ASSERT (G_N_ELEMENTS (pk_engine_error_entries) == PK_ENGINE_ERROR_LAST);
	static gsize quark = 0;
	g_dbus_error_register_error_domain ("pk-engine-error-quark",
					    &quark,
					    pk_engine_error_entries,
					    G_N_ELEMENTS (pk_engine_error_entries));
	return (GQuark) quark;
}

static void
pk_engine_reset_timer (PkEngine *engine)
{
	g_timer_reset (engine->timer);
}

static void pk_engine_inhibit (PkEngine *engine);
static void pk_engine_uninhibit (PkEngine *engine);

static void
pk_engine_set_inhibited (PkEngine *engine, gboolean inhibited)
{
	g_return_if_fail (PK_IS_ENGINE (engine));

	/* inhibit shutdown and suspend */
	if (inhibited)
		pk_engine_inhibit (engine);
	else
		pk_engine_uninhibit (engine);
}

static gboolean
pk_engine_yield_quit_cb (gpointer user_data)
{
	PkEngine *engine = PK_ENGINE (user_data);
	g_autoptr(GError) error = NULL;

	engine->yield_quit_id = 0;

	/* we are queued again once the scheduler changes */
	if (pk_scheduler_is_busy (engine->scheduler))
		return G_SOURCE_REMOVE;

	/* clients should see their transactions end before we are gone */
	if (engine->connection != NULL &&
	    !g_dbus_connection_flush_sync (engine->connection, NULL, &error))
		g_warning ("failed to flush the bus connection: %s", error->message);

	g_debug ("yielded on explicit request, quitting");
	g_signal_emit (engine, signals[SIGNAL_QUIT], 0);
	return G_SOURCE_REMOVE;
}

static void
pk_engine_queue_yield_quit (PkEngine *engine)
{
	if (engine->yield_quit_id != 0)
		return;
	engine->yield_quit_id = g_idle_add (pk_engine_yield_quit_cb, engine);
	g_source_set_name_by_id (engine->yield_quit_id, "[PkEngine] yield quit");
}

static void
pk_engine_scheduler_changed_cb (PkScheduler *scheduler, PkEngine *engine)
{
	g_auto(GStrv) transaction_list = NULL;

	g_return_if_fail (PK_IS_ENGINE (engine));

	/* automatically locked if the transaction cannot be cancelled */
	pk_engine_set_locked (engine, pk_scheduler_get_locked (scheduler));
	pk_engine_set_inhibited (engine, pk_scheduler_get_inhibited (scheduler));
	pk_engine_refresh_reboot_required (engine);

	transaction_list = pk_scheduler_get_array (scheduler);
	g_dbus_connection_emit_signal (engine->connection,
				       NULL,
				       PK_DBUS_PATH,
				       PK_DBUS_INTERFACE,
				       "TransactionListChanged",
				       g_variant_new ("(^a&o)", transaction_list),
				       NULL);
	pk_engine_reset_timer (engine);

	if (pk_scheduler_get_yielding (scheduler))
		pk_engine_queue_yield_quit (engine);
}

static void
pk_engine_emit_property_changed (PkEngine *engine,
				 const gchar *property_name,
				 GVariant *property_value)
{
	GVariantBuilder builder;
	GVariantBuilder invalidated_builder;

	/* not yet connected */
	if (engine->connection == NULL)
		return;

	/* build the dict */
	g_variant_builder_init (&invalidated_builder, G_VARIANT_TYPE ("as"));
	g_variant_builder_init (&builder, G_VARIANT_TYPE_ARRAY);
	g_variant_builder_add (&builder, "{sv}", property_name, property_value);
	g_dbus_connection_emit_signal (
	    engine->connection,
	    NULL,
	    PK_DBUS_PATH,
	    "org.freedesktop.DBus.Properties",
	    "PropertiesChanged",
	    g_variant_new ("(sa{sv}as)", PK_DBUS_INTERFACE, &builder, &invalidated_builder),
	    NULL);
}

static GVariant *
pk_engine_get_reboot_required_variant (PkEngine *engine)
{
	GVariantBuilder builder;
	const gchar *const *ids = (const gchar *const *) engine->reboot_package_ids;
	PkRestartEnum restart = ids != NULL ? PK_RESTART_ENUM_SYSTEM : PK_RESTART_ENUM_NONE;

	g_variant_builder_init (&builder, G_VARIANT_TYPE_VARDICT);
	g_variant_builder_add (&builder, "{sv}", "restart", g_variant_new_uint32 (restart));
	g_variant_builder_add (&builder,
			       "{sv}",
			       "package-ids",
			       g_variant_new_strv (ids, ids != NULL ? -1 : 0));
	return g_variant_builder_end (&builder);
}

static void
pk_engine_refresh_reboot_required (PkEngine *engine)
{
	g_auto(GStrv) ids = pk_util_reboot_state_load (engine->conf);
	const gchar *const *old_ids = (const gchar *const *) engine->reboot_package_ids;

	if ((ids == NULL) == (old_ids == NULL) &&
	    (ids == NULL || g_strv_equal ((const gchar *const *) ids, old_ids)))
		return;

	g_strfreev (engine->reboot_package_ids);
	engine->reboot_package_ids = g_steal_pointer (&ids);
	pk_engine_emit_property_changed (engine,
					 "RebootRequired",
					 pk_engine_get_reboot_required_variant (engine));
}

static void
pk_engine_emit_offline_property_changed (PkEngine *engine,
					 const gchar *property_name,
					 GVariant *property_value)
{
	GVariantBuilder builder;
	GVariantBuilder invalidated_builder;

	/* not yet connected */
	if (engine->connection == NULL)
		return;

	/* build the dict */
	g_variant_builder_init (&invalidated_builder, G_VARIANT_TYPE ("as"));
	g_variant_builder_init (&builder, G_VARIANT_TYPE ("a{sv}"));

	if (property_value == NULL) {
		g_variant_builder_add (&invalidated_builder, "s", property_name);
	} else {
		g_variant_builder_add (&builder, "{sv}", property_name, property_value);
	}
	g_dbus_connection_emit_signal (
	    engine->connection,
	    NULL,
	    PK_DBUS_PATH,
	    "org.freedesktop.DBus.Properties",
	    "PropertiesChanged",
	    g_variant_new ("(sa{sv}as)", PK_DBUS_INTERFACE_OFFLINE, &builder, &invalidated_builder),
	    NULL);
}

static void
pk_engine_inhibit (PkEngine *engine)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GUnixFDList) out_fd_list = NULL;
	g_autoptr(GVariant) res = NULL;

	/* already inhibited */
	if (engine->logind_fd != 0)
		return;

	/* not yet connected */
	if (engine->logind_proxy == NULL) {
		g_warning ("no logind connection to use");
		return;
	}

	/* block shutdown and idle */
	res = g_dbus_proxy_call_with_unix_fd_list_sync (engine->logind_proxy,
							"Inhibit",
							g_variant_new ("(ssss)",
								       "shutdown:idle",
								       "Package Updater",
								       "Package Update in Progress",
								       "block"),
							G_DBUS_CALL_FLAGS_NONE,
							-1,
							NULL, /* fd_list */
							&out_fd_list,
							NULL, /* GCancellable */
							&error);
	if (res == NULL) {
		g_warning ("Failed to Inhibit using logind: %s", error->message);
		return;
	}

	/* keep fd as cookie */
	if (g_unix_fd_list_get_length (out_fd_list) != 1) {
		g_warning ("invalid response from logind");
		return;
	}
	engine->logind_fd = g_unix_fd_list_get (out_fd_list, 0, NULL);
	g_debug ("opened logind fd %i", engine->logind_fd);
}

static void
pk_engine_uninhibit (PkEngine *engine)
{
	if (engine->logind_fd == 0)
		return;
	g_debug ("closed logind fd %i", engine->logind_fd);
	close (engine->logind_fd);
	engine->logind_fd = 0;
}

static void
pk_engine_set_locked (PkEngine *engine, gboolean is_locked)
{
	g_return_if_fail (PK_IS_ENGINE (engine));

	/* already set */
	if (engine->locked == is_locked)
		return;
	engine->locked = is_locked;

	/* emit */
	pk_engine_emit_property_changed (engine, "Locked", g_variant_new_boolean (is_locked));
}

static void
pk_engine_backend_installed_changed_cb (PkBackend *backend, PkEngine *engine)
{
	g_return_if_fail (PK_IS_ENGINE (engine));

	g_debug ("emitting InstalledChanged");
	g_dbus_connection_emit_signal (engine->connection,
				       NULL,
				       PK_DBUS_PATH,
				       PK_DBUS_INTERFACE,
				       "InstalledChanged",
				       NULL,
				       NULL);
}

static void
pk_engine_backend_repo_list_changed_cb (PkBackend *backend, PkEngine *engine)
{
	g_return_if_fail (PK_IS_ENGINE (engine));

	g_debug ("emitting RepoListChanged");
	g_dbus_connection_emit_signal (engine->connection,
				       NULL,
				       PK_DBUS_PATH,
				       PK_DBUS_INTERFACE,
				       "RepoListChanged",
				       NULL,
				       NULL);
}

static void
pk_engine_backend_updates_changed_cb (PkBackend *backend, PkEngine *engine)
{
	g_return_if_fail (PK_IS_ENGINE (engine));

	g_debug ("emitting UpdatesChanged");
	g_dbus_connection_emit_signal (engine->connection,
				       NULL,
				       PK_DBUS_PATH,
				       PK_DBUS_INTERFACE,
				       "UpdatesChanged",
				       NULL,
				       NULL);
}

static gboolean
pk_engine_state_changed_cb (gpointer data)
{
	PkEngine *engine = PK_ENGINE (data);

	g_return_val_if_fail (PK_IS_ENGINE (engine), FALSE);

	pk_backend_updates_changed (engine->backend);

	/* reset, now valid */
	engine->timeout_priority_id = 0;
	engine->timeout_normal_id = 0;

	/* reset the timer */
	pk_engine_reset_timer (engine);

	return FALSE;
}

static void
pk_engine_emit_daemon_restarting (PkEngine *engine)
{
	g_return_if_fail (PK_IS_ENGINE (engine));

	g_debug ("emitting DaemonRestarting");
	g_dbus_connection_emit_signal (engine->connection,
				       NULL,
				       PK_DBUS_PATH,
				       PK_DBUS_INTERFACE,
				       "DaemonRestarting",
				       NULL,
				       NULL);
}

guint
pk_engine_get_seconds_idle (PkEngine *engine)
{
	guint idle;
	guint size;

	g_return_val_if_fail (PK_IS_ENGINE (engine), 0);
	g_return_val_if_fail (pk_is_thread_default (), 0);

	/* check for transactions running - a transaction that takes a *long* time might not
	 * give sufficient percentage updates to not be marked as idle */
	size = pk_scheduler_get_size (engine->scheduler);
	if (size != 0) {
		g_debug ("engine idle zero as %i transactions in progress", size);
		return 0;
	}

	/* have we been updated? */
	if (engine->notify_clients_of_upgrade) {
		pk_engine_emit_daemon_restarting (engine);
		return G_MAXUINT;
	}

	/* do we need to restart once we are idle */
	if (engine->shutdown_when_convenient) {
		g_debug ("need to restart daemon when idle");
		return G_MAXUINT;
	}

	idle = (guint) g_timer_elapsed (engine->timer, NULL);
	return idle;
}

static gboolean
pk_engine_set_proxy_internal (PkEngine *engine,
			      const gchar *sender,
			      const gchar *proxy_http,
			      const gchar *proxy_https,
			      const gchar *proxy_ftp,
			      const gchar *proxy_socks,
			      const gchar *no_proxy,
			      const gchar *pac,
			      GError **error)
{
	guint uid;
	g_autofree gchar *session = NULL;
	g_autoptr(GError) error_local = NULL;
	g_autoptr(PkProxySettings) settings = NULL;

	if (!pk_dbus_connect (engine->dbus, error)) {
		g_set_error_literal (error,
				     PK_ENGINE_ERROR,
				     PK_ENGINE_ERROR_CANNOT_SET_PROXY,
				     "failed to get the D-Bus proxy");
		return FALSE;
	}

	/* get uid */
	uid = pk_dbus_get_uid (engine->dbus, sender);
	if (uid == G_MAXUINT) {
		g_set_error_literal (error,
				     PK_ENGINE_ERROR,
				     PK_ENGINE_ERROR_CANNOT_SET_PROXY,
				     "failed to get the uid");
		return FALSE;
	}

	/* save for the lifetime of the caller's session */
	session = pk_dbus_get_session (engine->dbus, sender);
	settings = pk_proxy_settings_new (proxy_http,
					  proxy_https,
					  proxy_ftp,
					  proxy_socks,
					  no_proxy,
					  pac);
	if (!pk_proxy_store_save (engine->conf, uid, session, settings, &error_local)) {
		g_set_error (error,
			     PK_ENGINE_ERROR,
			     PK_ENGINE_ERROR_CANNOT_SET_PROXY,
			     "failed to save the proxy: %s",
			     error_local->message);
		return FALSE;
	}
	return TRUE;
}

typedef struct
{
	GDBusMethodInvocation *context;
	PkEngine *engine;
	gchar *sender;
	gchar *value1;
	gchar *value2;
	gchar *value3;
	gchar *value4;
	gchar *value5;
	gchar *value6;
} PkEngineDbusState;

static void
pk_engine_action_obtain_proxy_authorization_finished_cb (PolkitAuthority *authority,
							 GAsyncResult *res,
							 PkEngineDbusState *state)
{
	gboolean ret;
	PkEngine *engine = state->engine;
	g_autoptr(GError) error = NULL;
	g_autoptr(GError) error_local = NULL;
	g_autoptr(PolkitAuthorizationResult) result = NULL;

	/* finish the call */
	result = polkit_authority_check_authorization_finish (engine->authority, res, &error_local);

	/* failed */
	if (result == NULL) {
		error = g_error_new (PK_ENGINE_ERROR,
				     PK_ENGINE_ERROR_DENIED,
				     "setting the proxy failed, could not check for auth: %s",
				     error_local->message);
		g_dbus_method_invocation_return_gerror (state->context, error);
		goto out;
	}

	/* did not auth */
	if (!polkit_authorization_result_get_is_authorized (result)) {
		error = g_error_new_literal (PK_ENGINE_ERROR,
					     PK_ENGINE_ERROR_DENIED,
					     "failed to obtain auth");
		g_dbus_method_invocation_return_gerror (state->context, error);
		goto out;
	}

	/* try to set the new proxy and save to database */
	ret = pk_engine_set_proxy_internal (state->engine,
					    state->sender,
					    state->value1,
					    state->value2,
					    state->value3,
					    state->value4,
					    state->value5,
					    state->value6,
					    &error_local);
	if (!ret) {
		g_set_error (&error,
			     PK_ENGINE_ERROR,
			     PK_ENGINE_ERROR_CANNOT_SET_PROXY,
			     "setting the proxy failed: %s",
			     error_local->message);
		g_dbus_method_invocation_return_gerror (state->context, error);
		goto out;
	}

	/* only set after the auth success */
	g_debug ("changing http proxy to %s for %s", state->value1, state->sender);
	g_debug ("changing https proxy to %s for %s", state->value2, state->sender);
	g_debug ("changing ftp proxy to %s for %s", state->value3, state->sender);
	g_debug ("changing socks proxy to %s for %s", state->value4, state->sender);
	g_debug ("changing no proxy to %s for %s", state->value5, state->sender);
	g_debug ("changing PAC proxy to %s for %s", state->value6, state->sender);

	/* all okay */
	g_dbus_method_invocation_return_value (state->context, NULL);
out:
	/* unref state, we're done */
	g_object_unref (state->engine);
	g_free (state->sender);
	g_free (state->value1);
	g_free (state->value2);
	g_free (state->value3);
	g_free (state->value4);
	g_free (state->value5);
	g_free (state->value6);
	g_free (state);
}

static gboolean
pk_engine_is_proxy_unchanged (PkEngine *engine,
			      const gchar *sender,
			      const gchar *proxy_http,
			      const gchar *proxy_https,
			      const gchar *proxy_ftp,
			      const gchar *proxy_socks,
			      const gchar *no_proxy,
			      const gchar *pac)
{
	guint uid;
	g_autofree gchar *session = NULL;
	g_autoptr(GError) error_local = NULL;
	g_autoptr(PkProxySettings) stored = NULL;
	g_autoptr(PkProxySettings) requested = NULL;

	if (!pk_dbus_connect (engine->dbus, NULL)) {
		g_warning ("failed to get the D-Bus proxy");
		return FALSE;
	}

	/* get uid */
	uid = pk_dbus_get_uid (engine->dbus, sender);
	if (uid == G_MAXUINT) {
		g_warning ("failed to get the uid for %s", sender);
		return FALSE;
	}

	/* find out if they are the same as what we tried to set before */
	session = pk_dbus_get_session (engine->dbus, sender);
	if (!pk_proxy_store_load (engine->conf, uid, session, &stored, &error_local)) {
		g_warning ("failed to load the proxy for uid %u: %s", uid, error_local->message);
		return FALSE;
	}
	requested = pk_proxy_settings_new (proxy_http,
					   proxy_https,
					   proxy_ftp,
					   proxy_socks,
					   no_proxy,
					   pac);
	return pk_proxy_settings_equal (stored, requested);
}

static PolkitCheckAuthorizationFlags
get_polkit_flags_for_dbus_invocation (GDBusMethodInvocation *invocation)
{
	PolkitCheckAuthorizationFlags flags = POLKIT_CHECK_AUTHORIZATION_FLAGS_NONE;
	GDBusMessage *message = g_dbus_method_invocation_get_message (invocation);

	if (g_dbus_message_get_flags (message) &
	    G_DBUS_MESSAGE_FLAGS_ALLOW_INTERACTIVE_AUTHORIZATION)
		flags |= POLKIT_CHECK_AUTHORIZATION_FLAGS_ALLOW_USER_INTERACTION;

	return flags;
}

static gboolean
pk_engine_proxy_setting_check (const gchar *name, const gchar *value, GError **error)
{
	auto value_len = pk_strlen (value, 1024);

	/* blank is allowed and means unset */
	if (value_len >= 1024) {
		g_set_error (error,
			     PK_ENGINE_ERROR,
			     PK_ENGINE_ERROR_CANNOT_SET_PROXY,
			     "%s was too long",
			     name);
		return FALSE;
	}
	if (value != NULL && !pk_check_string_safe (value, value_len)) {
		g_set_error (error,
			     PK_ENGINE_ERROR,
			     PK_ENGINE_ERROR_CANNOT_SET_PROXY,
			     "%s contains invalid characters",
			     name);
		return FALSE;
	}
	return TRUE;
}

static void
pk_engine_set_proxy (PkEngine *engine,
		     const gchar *proxy_http,
		     const gchar *proxy_https,
		     const gchar *proxy_ftp,
		     const gchar *proxy_socks,
		     const gchar *no_proxy,
		     const gchar *pac,
		     GDBusMethodInvocation *context)
{
	g_autoptr(GError) error = NULL;
	gboolean ret;
	const gchar *sender;
	PkEngineDbusState *state;
	g_autoptr(PolkitSubject) subject = NULL;

	g_return_if_fail (PK_IS_ENGINE (engine));

	/* blank is NULL */
	if (proxy_http != NULL && proxy_http[0] == '\0')
		proxy_http = NULL;
	if (proxy_ftp != NULL && proxy_ftp[0] == '\0')
		proxy_ftp = NULL;

	g_debug ("SetProxy method called: %s, %s", proxy_http, proxy_ftp);

	/* check every setting, as all of them end up in the environment of the backends */
	if (!pk_engine_proxy_setting_check ("http proxy", proxy_http, &error) ||
	    !pk_engine_proxy_setting_check ("https proxy", proxy_https, &error) ||
	    !pk_engine_proxy_setting_check ("ftp proxy", proxy_ftp, &error) ||
	    !pk_engine_proxy_setting_check ("socks proxy", proxy_socks, &error) ||
	    !pk_engine_proxy_setting_check ("no-proxy list", no_proxy, &error) ||
	    !pk_engine_proxy_setting_check ("PAC", pac, &error)) {
		g_dbus_method_invocation_return_gerror (context, error);
		goto out;
	}

	/* save sender */
	sender = g_dbus_method_invocation_get_sender (context);

	/* is exactly the same proxy? */
	ret = pk_engine_is_proxy_unchanged (engine,
					    sender,
					    proxy_http,
					    proxy_https,
					    proxy_ftp,
					    proxy_socks,
					    no_proxy,
					    pac);
	if (ret) {
		g_debug ("not changing proxy as the same as before");
		g_dbus_method_invocation_return_value (context, NULL);
		goto out;
	}

	/* check subject */
	subject = polkit_system_bus_name_new (sender);

	/* cache state */
	state = g_new0 (PkEngineDbusState, 1);
	state->context = context;
	state->engine = g_object_ref (engine);
	state->sender = g_strdup (sender);
	state->value1 = g_strdup (proxy_http);
	state->value2 = g_strdup (proxy_https);
	state->value3 = g_strdup (proxy_ftp);
	state->value4 = g_strdup (proxy_socks);
	state->value5 = g_strdup (no_proxy);
	state->value6 = g_strdup (pac);

	/* do authorization async */
	polkit_authority_check_authorization (
	    engine->authority,
	    subject,
	    "org.freedesktop.packagekit.system-network-proxy-configure",
	    NULL,
	    get_polkit_flags_for_dbus_invocation (context),
	    NULL,
	    (GAsyncReadyCallback) pk_engine_action_obtain_proxy_authorization_finished_cb,
	    state);

	/* reset the timer */
	pk_engine_reset_timer (engine);
out:
	return;
}

static void
pk_engine_class_init (PkEngineClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);

	object_class->finalize = pk_engine_finalize;

	/* signals */
	signals[SIGNAL_QUIT] = g_signal_new ("quit",
					     G_TYPE_FROM_CLASS (object_class),
					     G_SIGNAL_RUN_LAST,
					     0,
					     NULL,
					     NULL,
					     g_cclosure_marshal_VOID__VOID,
					     G_TYPE_NONE,
					     0);
}

static void
pk_engine_conf_file_changed_cb (GFileMonitor *file_monitor,
				GFile *file,
				GFile *other_file,
				GFileMonitorEvent event_type,
				PkEngine *engine)
{
	g_return_if_fail (PK_IS_ENGINE (engine));
	g_debug ("setting shutdown_when_convenient TRUE");
	engine->shutdown_when_convenient = TRUE;
}

static void
pk_engine_binary_file_changed_cb (GFileMonitor *file_monitor,
				  GFile *file,
				  GFile *other_file,
				  GFileMonitorEvent event_type,
				  PkEngine *engine)
{
	g_return_if_fail (PK_IS_ENGINE (engine));
	g_debug ("setting notify_clients_of_upgrade TRUE");
	engine->notify_clients_of_upgrade = TRUE;
}

/*
 * pk_engine_set_error_from_offline:
 *
 * The offline helpers have an error domain of their own, which has no names
 * on the bus. Turn their errors into ours, so clients can tell "there is
 * nothing" from a real failure.
 */
static void
pk_engine_set_error_from_offline (GError **error, const GError *error_offline)
{
	PkEngineError code = PK_ENGINE_ERROR_INVALID_STATE;

	if (error_offline == NULL) {
		g_set_error_literal (error,
				     PK_ENGINE_ERROR,
				     PK_ENGINE_ERROR_INVALID_STATE,
				     "unknown failure");
		return;
	}
	if (g_error_matches (error_offline, PK_OFFLINE_ERROR, PK_OFFLINE_ERROR_NO_DATA))
		code = PK_ENGINE_ERROR_NO_DATA;
	else if (g_error_matches (error_offline, PK_OFFLINE_ERROR, PK_OFFLINE_ERROR_INVALID_VALUE))
		code = PK_ENGINE_ERROR_NOT_SUPPORTED;
	g_set_error_literal (error, PK_ENGINE_ERROR, code, error_offline->message);
}

/*
 * pk_engine_offline_refresh:
 *
 * Loads the state of offline updates from disk, and tells the clients if any of
 * it changed. This is only needed at startup and after we changed the state: the
 * only other writer is the offline update helper, and the system always reboots
 * once that is done.
 */
static void
pk_engine_offline_refresh (PkEngine *engine)
{
	for (guint i = 0; i < PK_ENGINE_OFFLINE_PROP_LAST; i++) {
		g_autoptr(GVariant) value = pk_engine_offline_props[i].read ();

		if (engine->offline_props[i] != NULL &&
		    g_variant_equal (engine->offline_props[i], value))
			continue;
		g_clear_pointer (&engine->offline_props[i], g_variant_unref);
		engine->offline_props[i] = g_steal_pointer (&value);
		pk_engine_emit_offline_property_changed (engine,
							 pk_engine_offline_props[i].name,
							 engine->offline_props[i]);
	}
}

static void
pk_engine_offline_changed_cb (gpointer user_data)
{
	pk_engine_offline_refresh (PK_ENGINE (user_data));
}

static void
pk_engine_setup_file_monitors (PkEngine *engine)
{
	const gchar *filename = SYSCONFDIR "/packagekit/PackageKit.conf";
	g_autoptr(GError) error = NULL;
	g_autoptr(GFile) file_binary = NULL;
	g_autoptr(GFile) file_conf = NULL;

	/* monitor the binary file for changes */
	file_binary = g_file_new_for_path (LIBEXECDIR "/packagekitd");
	engine->monitor_binary = g_file_monitor_file (file_binary,
						      G_FILE_MONITOR_NONE,
						      NULL,
						      &error);
	if (engine->monitor_binary == NULL) {
		g_warning ("Failed to set watch on %s: %s",
			   LIBEXECDIR "/packagekitd",
			   error->message);
		return;
	}
	g_signal_connect (engine->monitor_binary,
			  "changed",
			  G_CALLBACK (pk_engine_binary_file_changed_cb),
			  engine);

	/* monitor config file for changes */
	g_debug ("setting config file watch on %s", filename);
	file_conf = g_file_new_for_path (filename);
	engine->monitor_conf = g_file_monitor_file (file_conf, G_FILE_MONITOR_NONE, NULL, &error);
	if (engine->monitor_conf == NULL) {
		g_warning ("Failed to set watch on %s: %s", filename, error->message);
		return;
	}
	g_signal_connect (engine->monitor_conf,
			  "changed",
			  G_CALLBACK (pk_engine_conf_file_changed_cb),
			  engine);
}

gboolean
pk_engine_load_backend (PkEngine *engine, GError **error)
{
	/* load any backend init */
	if (!pk_backend_load (engine->backend, error))
		return FALSE;

	/* load anything that can fail */
	engine->authority = polkit_authority_get_sync (NULL, error);
	if (engine->authority == NULL)
		return FALSE;
	if (!pk_transaction_db_load (engine->transaction_db, error))
		return FALSE;

	/* create a new backend so we can get the static stuff */
	engine->roles = pk_backend_get_roles (engine->backend);
	engine->groups = pk_backend_get_groups (engine->backend);
	engine->filters = pk_backend_get_filters (engine->backend);
	engine->mime_types = pk_backend_get_mime_types (engine->backend);
	engine->backend_name = pk_backend_get_name (engine->backend);
	engine->backend_description = pk_backend_get_description (engine->backend);
	engine->backend_author = pk_backend_get_author (engine->backend);
	return TRUE;
}

static GVariant *
_g_variant_new_maybe_string (const gchar *value)
{
	if (value == NULL)
		return g_variant_new_string ("");
	return g_variant_new_string (value);
}

static GVariant *
pk_engine_offline_get_property (GDBusConnection *connection_,
				const gchar *sender,
				const gchar *object_path,
				const gchar *interface_name,
				const gchar *property_name,
				GError **error,
				gpointer user_data)
{
	PkEngine *engine = PK_ENGINE (user_data);

	/* reset the timer */
	pk_engine_reset_timer (engine);

	for (guint i = 0; i < PK_ENGINE_OFFLINE_PROP_LAST; i++) {
		if (g_strcmp0 (property_name, pk_engine_offline_props[i].name) == 0)
			return g_variant_ref (engine->offline_props[i]);
	}

	/* return an error */
	g_set_error (error,
		     PK_ENGINE_ERROR,
		     PK_ENGINE_ERROR_NOT_SUPPORTED,
		     "failed to get property '%s'",
		     property_name);
	return NULL;
}

static GVariant *
pk_engine_daemon_get_property (GDBusConnection *connection_,
			       const gchar *sender,
			       const gchar *object_path,
			       const gchar *interface_name,
			       const gchar *property_name,
			       GError **error,
			       gpointer user_data)
{
	PkEngine *engine = PK_ENGINE (user_data);

	g_return_val_if_fail (pk_is_thread_default (), NULL);

	/* reset the timer */
	pk_engine_reset_timer (engine);

	if (g_strcmp0 (property_name, "VersionMajor") == 0)
		return g_variant_new_uint32 (PK_MAJOR_VERSION);
	if (g_strcmp0 (property_name, "VersionMinor") == 0)
		return g_variant_new_uint32 (PK_MINOR_VERSION);
	if (g_strcmp0 (property_name, "VersionMicro") == 0)
		return g_variant_new_uint32 (PK_MICRO_VERSION);
	if (g_strcmp0 (property_name, "BackendName") == 0)
		return g_variant_new_string (engine->backend_name);
	if (g_strcmp0 (property_name, "BackendDescription") == 0)
		return _g_variant_new_maybe_string (engine->backend_description);
	if (g_strcmp0 (property_name, "BackendAuthor") == 0)
		return _g_variant_new_maybe_string (engine->backend_author);
	if (g_strcmp0 (property_name, "Roles") == 0)
		return g_variant_new_uint64 (engine->roles);
	if (g_strcmp0 (property_name, "Groups") == 0)
		return g_variant_new_uint64 (engine->groups);
	if (g_strcmp0 (property_name, "Filters") == 0)
		return g_variant_new_uint64 (engine->filters);
	if (g_strcmp0 (property_name, "MimeTypes") == 0)
		return g_variant_new_strv ((const gchar *const *) engine->mime_types, -1);
	if (g_strcmp0 (property_name, "Locked") == 0)
		return g_variant_new_boolean (engine->locked);
	if (g_strcmp0 (property_name, "OsId") == 0)
		return _g_variant_new_maybe_string (engine->os_id);
	if (g_strcmp0 (property_name, "RebootRequired") == 0)
		return pk_engine_get_reboot_required_variant (engine);

	/* return an error */
	g_set_error (error,
		     PK_ENGINE_ERROR,
		     PK_ENGINE_ERROR_NOT_SUPPORTED,
		     "failed to get property '%s'",
		     property_name);
	return NULL;
}

typedef struct
{
	GDBusMethodInvocation *invocation;
	PkEngine *engine;
} PkEngineQuitHelper;

static void
pk_engine_quit_helper_free (PkEngineQuitHelper *helper)
{
	g_object_unref (helper->engine);
	g_object_unref (helper->invocation);
	g_free (helper);
}

static void
pk_engine_daemon_yield_auth_cb (GObject *source, GAsyncResult *res, gpointer user_data)
{
	PkEngineQuitHelper *helper = (PkEngineQuitHelper *) user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(PolkitAuthorizationResult) result = NULL;

	result = polkit_authority_check_authorization_finish (POLKIT_AUTHORITY (source),
							      res,
							      &error);
	if (result == NULL) {
		g_dbus_method_invocation_return_error (helper->invocation,
						       PK_ENGINE_ERROR,
						       PK_ENGINE_ERROR_DENIED,
						       "could not check for auth: %s",
						       error->message);
		pk_engine_quit_helper_free (helper);
		return;
	}
	if (!polkit_authorization_result_get_is_authorized (result)) {
		g_dbus_method_invocation_return_error (helper->invocation,
						       PK_ENGINE_ERROR,
						       PK_ENGINE_ERROR_DENIED,
						       "failed to obtain auth");
		pk_engine_quit_helper_free (helper);
		return;
	}

	/* stop what we can, refuse anything new and quit as soon as the
	 * transactions we have to wait for are done */
	pk_scheduler_yield (helper->engine->scheduler);
	g_dbus_method_invocation_return_value (helper->invocation, NULL);
	pk_engine_queue_yield_quit (helper->engine);
	pk_engine_quit_helper_free (helper);
}

static void
pk_engine_daemon_method_call (GDBusConnection *connection_,
			      const gchar *sender,
			      const gchar *object_path,
			      const gchar *interface_name,
			      const gchar *method_name,
			      GVariant *parameters,
			      GDBusMethodInvocation *invocation,
			      gpointer user_data)
{
	const gchar *tmp = NULL;
	gboolean ret;
	guint time_since;
	GVariant *value = NULL;
	PkEngine *engine = PK_ENGINE (user_data);
	PkRoleEnum role;
	gboolean is_priority = TRUE;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *data = NULL;
	g_auto(GStrv) array = NULL;

	g_return_if_fail (PK_IS_ENGINE (engine));
	g_return_if_fail (pk_is_thread_default ());

	/* reset the timer */
	pk_engine_reset_timer (engine);

	if (g_strcmp0 (method_name, "GetTimeSinceAction") == 0) {
		g_variant_get (parameters, "(u)", &role);
		time_since = pk_transaction_db_action_time_since (engine->transaction_db, role);
		value = g_variant_new ("(u)", time_since);
		g_dbus_method_invocation_return_value (invocation, value);
		return;
	}

	if (g_strcmp0 (method_name, "GetDaemonState") == 0) {
		data = pk_scheduler_get_state (engine->scheduler);
		value = g_variant_new ("(s)", data);
		g_dbus_method_invocation_return_value (invocation, value);
		return;
	}

	if (g_strcmp0 (method_name, "CreateTransaction") == 0) {
		g_autoptr(GVariant) hints = NULL;
		PkTransaction *transaction;

		g_debug ("CreateTransaction method called");
		g_variant_get (parameters, "(@a{sv})", &hints);
		data = pk_transaction_db_generate_id (engine->transaction_db);
		g_assert (data != NULL);
		ret = pk_scheduler_create (engine->scheduler, data, sender, &error);
		if (!ret) {
			g_dbus_method_invocation_return_error (
			    invocation,
			    PK_ENGINE_ERROR,
			    PK_ENGINE_ERROR_CANNOT_CREATE_TRANSACTION,
			    "could not create transaction %s: %s",
			    data,
			    error->message);
			return;
		}

		/* the hints are fixed for the lifetime of the transaction, a
		 * transaction with invalid ones is never handed out */
		transaction = pk_scheduler_get_transaction (engine->scheduler, data);
		if (!pk_transaction_set_hints (transaction, hints, &error)) {
			pk_scheduler_remove (engine->scheduler, data);
			g_dbus_method_invocation_return_gerror (invocation, error);
			return;
		}

		g_debug ("sending object path: '%s'", data);
		value = g_variant_new ("(o)", data);
		g_dbus_method_invocation_return_value (invocation, value);
		return;
	}

	if (g_strcmp0 (method_name, "GetTransactionList") == 0) {
		g_auto(GStrv) transaction_list = NULL;
		transaction_list = pk_scheduler_get_array (engine->scheduler);
		value = g_variant_new ("(^a&o)", transaction_list);
		g_dbus_method_invocation_return_value (invocation, value);
		return;
	}

	if (g_strcmp0 (method_name, "DaemonYield") == 0) {
		PkEngineQuitHelper *helper;
		g_autoptr(PolkitSubject) subject = NULL;

		/* this stops the transactions of every user and keeps anybody
		 * from starting new ones, so only an admin may do it */
		subject = polkit_system_bus_name_new (sender);
		helper = g_new0 (PkEngineQuitHelper, 1);
		helper->engine = g_object_ref (engine);
		helper->invocation = g_object_ref (invocation);
		polkit_authority_check_authorization (
		    engine->authority,
		    subject,
		    PK_POLKIT_ACTION_DAEMON_YIELD,
		    NULL,
		    get_polkit_flags_for_dbus_invocation (invocation),
		    NULL,
		    pk_engine_daemon_yield_auth_cb,
		    helper);
		return;
	}

	if (g_strcmp0 (method_name, "StateHasChanged") == 0) {

		/* Packages were changed, so nothing that was prepared before fits
		 * anymore. Do not wait with this, or we would also drop what gets
		 * prepared in the meantime. */
		g_variant_get (parameters, "(&s)", &tmp);
		if (g_strcmp0 (tmp, "posttrans") == 0 && !pk_offline_invalidate_all (&error))
			g_warning ("failed to invalidate: %s", error->message);

		/* have we already scheduled priority? */
		if (engine->timeout_priority_id != 0) {
			g_debug ("Already asked to refresh priority state less than %i seconds ago",
				 PK_ENGINE_STATE_CHANGED_TIMEOUT_PRIORITY);
			g_dbus_method_invocation_return_value (invocation, NULL);
			return;
		}

		/* don't bombard the user 10 seconds after resuming */
		if (g_strcmp0 (tmp, "resume") == 0)
			is_priority = FALSE;

		/* are we normal, and already scheduled normal? */
		if (!is_priority && engine->timeout_normal_id != 0) {
			g_debug ("Already asked to refresh normal state less than %i seconds ago",
				 PK_ENGINE_STATE_CHANGED_TIMEOUT_NORMAL);
			g_dbus_method_invocation_return_value (invocation, NULL);
			return;
		}

		/* are we priority, and already scheduled normal? */
		if (is_priority && engine->timeout_normal_id != 0) {
			/* clear normal, as we are about to schedule a priority */
			g_source_remove (engine->timeout_normal_id);
			engine->timeout_normal_id = 0;
		}

		/* wait a little delay in case we get multiple requests */
		if (is_priority) {
			engine->timeout_priority_id = g_timeout_add_seconds (
			    PK_ENGINE_STATE_CHANGED_TIMEOUT_PRIORITY,
			    pk_engine_state_changed_cb,
			    engine);
			g_source_set_name_by_id (engine->timeout_priority_id,
						 "[PkEngine] priority");
		} else {
			engine->timeout_normal_id = g_timeout_add_seconds (
			    PK_ENGINE_STATE_CHANGED_TIMEOUT_NORMAL,
			    pk_engine_state_changed_cb,
			    engine);
			g_source_set_name_by_id (engine->timeout_normal_id, "[PkEngine] normal");
		}
		g_dbus_method_invocation_return_value (invocation, NULL);
		return;
	}

	if (g_strcmp0 (method_name, "SetProxy") == 0) {
		/* the order of pk_engine_set_proxy()'s arguments */
		static const gchar *const proxy_keys[] = { "http",  "https",	"ftp",
							   "socks", "no-proxy", "pac" };
		const gchar *proxy_values[G_N_ELEMENTS (proxy_keys)] = { NULL };
		g_autoptr(GVariant) proxies = NULL;
		GVariantIter iter;
		const gchar *key;
		GVariant *val;

		g_variant_get (parameters, "(@a{sv})", &proxies);
		g_variant_iter_init (&iter, proxies);
		while (g_variant_iter_loop (&iter, "{&sv}", &key, &val)) {
			guint i;

			for (i = 0; i < G_N_ELEMENTS (proxy_keys); i++) {
				if (g_strcmp0 (key, proxy_keys[i]) == 0)
					break;
			}
			/* ignore what we do not know, so newer clients keep working */
			if (i == G_N_ELEMENTS (proxy_keys))
				continue;

			if (!g_variant_is_of_type (val, G_VARIANT_TYPE_STRING)) {
				g_dbus_method_invocation_return_error (
				    invocation,
				    PK_ENGINE_ERROR,
				    PK_ENGINE_ERROR_CANNOT_SET_PROXY,
				    "proxy setting '%s' expects type 's', not '%s'",
				    proxy_keys[i],
				    g_variant_get_type_string (val));
				g_variant_unref (val);
				return;
			}

			/* the strings are owned by @proxies, which outlives the call below */
			proxy_values[i] = g_variant_get_string (val, NULL);
		}
		pk_engine_set_proxy (engine,
				     proxy_values[0],
				     proxy_values[1],
				     proxy_values[2],
				     proxy_values[3],
				     proxy_values[4],
				     proxy_values[5],
				     invocation);
		return;
	}
}

typedef enum {
	PK_ENGINE_OFFLINE_ROLE_CANCEL,
	PK_ENGINE_OFFLINE_ROLE_CLEAR_RESULTS,
	PK_ENGINE_OFFLINE_ROLE_SCHEDULE,
	PK_ENGINE_OFFLINE_ROLE_LAST
} PkEngineOfflineRole;

typedef struct
{
	GDBusMethodInvocation *invocation;
	PkEngine *engine;
	PkEngineOfflineRole role;
	PkOfflineKind kind;	  /* only for Schedule */
	gboolean legacy_trigger;  /* only for Schedule */
	gboolean allow_untrusted; /* only for Schedule */
	PkOfflineAction action;	  /* only for Schedule */
	const gchar *action_id;	  /* polkit action being authorized */
	gchar *prepared;	  /* what was prepared when the caller asked */
	gboolean untrusted_authorized;
} PkEngineOfflineAsyncHelper;

static void
pk_engine_offline_helper_free (PkEngineOfflineAsyncHelper *helper)
{
	g_object_unref (helper->engine);
	g_object_unref (helper->invocation);
	g_free (helper->prepared);
	g_free (helper);
}

/*
 * Returns the polkit action a caller needs for the request, given what is
 * currently scheduled. Removing or replacing a scheduled system upgrade has to
 * cost as much as scheduling it did, otherwise an administrator-authorized
 * upgrade could be thrown away by anyone allowed to schedule a plain offline
 * update.
 */
static const gchar *
pk_engine_offline_get_action_id (PkEngineOfflineAsyncHelper *helper)
{
	PkOfflineKind kind_scheduled = PK_OFFLINE_KIND_UNKNOWN;
	g_autoptr(GError) error = NULL;

	if (helper->role == PK_ENGINE_OFFLINE_ROLE_CLEAR_RESULTS)
		return PK_POLKIT_ACTION_CLEAR_OFFLINE_RESULTS;

	/* a record we can not read may be one of a system upgrade */
	if (!pk_offline_get_scheduled (&kind_scheduled, NULL, NULL, NULL, &error) &&
	    !g_error_matches (error, PK_OFFLINE_ERROR, PK_OFFLINE_ERROR_NO_DATA))
		return PK_POLKIT_ACTION_SCHEDULE_OFFLINE_UPGRADE;

	if (helper->kind == PK_OFFLINE_KIND_UPGRADE || kind_scheduled == PK_OFFLINE_KIND_UPGRADE)
		return PK_POLKIT_ACTION_SCHEDULE_OFFLINE_UPGRADE;
	return PK_POLKIT_ACTION_SCHEDULE_OFFLINE_UPDATE;
}

/**
 * pk_engine_offline_get_apply_mode:
 *
 * Check how systemd enters offline-update mode for what we register with it.
 */
static PkOfflineApplyMode
pk_engine_offline_get_apply_mode (PkEngine *engine, PkOfflineKind kind)
{
	gboolean is_upgrade = kind == PK_OFFLINE_KIND_UPGRADE;
	const gchar *key = is_upgrade ? "OfflineUpgradeApplyMode" : "OfflineUpdateApplyMode";
	g_autofree gchar *value = g_key_file_get_string (engine->conf, "Daemon", key, NULL);

	if (g_strcmp0 (value, "soft-reboot") == 0)
		return PK_OFFLINE_APPLY_MODE_SOFT_REBOOT;
	if (g_strcmp0 (value, "full-reboot") == 0)
		return PK_OFFLINE_APPLY_MODE_FULL_REBOOT;
	if (value != NULL)
		g_warning ("ignoring invalid value '%s' of %s", value, key);

	/* a new release of the system should not be installed on the old kernel */
	return is_upgrade ? PK_OFFLINE_APPLY_MODE_FULL_REBOOT : PK_OFFLINE_APPLY_MODE_SOFT_REBOOT;
}

static void
pk_engine_offline_helper_cb (GObject *source, GAsyncResult *res, gpointer user_data)
{
	PkEngineOfflineAsyncHelper *helper = (PkEngineOfflineAsyncHelper *) user_data;
	gboolean ret;
	g_autoptr(GError) error = NULL;
	g_autoptr(PolkitAuthorizationResult) result = NULL;

	/* finish the call */
	result = polkit_authority_check_authorization_finish (POLKIT_AUTHORITY (source),
							      res,
							      &error);
	if (result == NULL) {
		g_dbus_method_invocation_return_error (helper->invocation,
						       PK_ENGINE_ERROR,
						       PK_ENGINE_ERROR_DENIED,
						       "could not check for auth: %s",
						       error->message);
		pk_engine_offline_helper_free (helper);
		return;
	}

	/* did not auth */
	if (!polkit_authorization_result_get_is_authorized (result)) {
		g_dbus_method_invocation_return_error (helper->invocation,
						       PK_ENGINE_ERROR,
						       PK_ENGINE_ERROR_DENIED,
						       "failed to obtain auth");
		pk_engine_offline_helper_free (helper);
		return;
	}

	/* the schedule may have been changed by someone else while polkit was
	 * being asked, so make sure the authorization we got still covers
	 * what we are about to do */
	if (g_strcmp0 (pk_engine_offline_get_action_id (helper), helper->action_id) != 0) {
		g_dbus_method_invocation_return_error (
		    helper->invocation,
		    PK_ENGINE_ERROR,
		    PK_ENGINE_ERROR_DENIED,
		    "the offline schedule changed while waiting for authorization");
		pk_engine_offline_helper_free (helper);
		return;
	}

	if (helper->role == PK_ENGINE_OFFLINE_ROLE_SCHEDULE) {
		g_autofree gchar *prepared = pk_offline_get_prepared_data (helper->kind);

		/* downloading needs no authorization, so anybody could have
		 * replaced what the caller wants to have installed */
		if (g_strcmp0 (prepared, helper->prepared) != 0) {
			g_dbus_method_invocation_return_error (
			    helper->invocation,
			    PK_ENGINE_ERROR,
			    PK_ENGINE_ERROR_DENIED,
			    "what is prepared changed while waiting for authorization");
			pk_engine_offline_helper_free (helper);
			return;
		}

		/* Installing untrusted packages right away needs this as well, so
		 * having the offline update helper do it must not be a way around
		 * that. */
		if (helper->allow_untrusted && !helper->untrusted_authorized) {
			const gchar *sender;
			g_autoptr(PolkitSubject) subject = NULL;

			sender = g_dbus_method_invocation_get_sender (helper->invocation);
			subject = polkit_system_bus_name_new (sender);
			helper->untrusted_authorized = TRUE;
			polkit_authority_check_authorization (
			    helper->engine->authority,
			    subject,
			    PK_POLKIT_ACTION_INSTALL_UNTRUSTED,
			    NULL,
			    get_polkit_flags_for_dbus_invocation (helper->invocation),
			    NULL,
			    pk_engine_offline_helper_cb,
			    helper);
			return;
		}
	}

	switch (helper->role) {
	case PK_ENGINE_OFFLINE_ROLE_CLEAR_RESULTS:
		ret = pk_offline_clear_results (&error);
		break;
	case PK_ENGINE_OFFLINE_ROLE_CANCEL:
		ret = pk_offline_cancel (&error);
		break;
	case PK_ENGINE_OFFLINE_ROLE_SCHEDULE:
		ret = pk_offline_schedule (
		    helper->kind,
		    helper->legacy_trigger,
		    helper->action,
		    helper->allow_untrusted,
		    pk_engine_offline_get_apply_mode (helper->engine, helper->kind),
		    &error);
		break;
	default:
		g_assert_not_reached ();
	}

	if (!ret) {
		g_autoptr(GError) error_engine = NULL;

		pk_engine_set_error_from_offline (&error_engine, error);
		g_dbus_method_invocation_return_gerror (helper->invocation, error_engine);
		pk_engine_offline_helper_free (helper);
		return;
	}

	g_dbus_method_invocation_return_value (helper->invocation, NULL);
	pk_engine_offline_helper_free (helper);
}

/*
 * pk_engine_offline_authorize:
 * @helper: (transfer full): the request, with everything but the polkit action
 * filled in
 *
 * Asks polkit whether the caller may do this, and then does it.
 */
static void
pk_engine_offline_authorize (PkEngineOfflineAsyncHelper *helper)
{
	const gchar *sender = g_dbus_method_invocation_get_sender (helper->invocation);
	g_autoptr(PolkitSubject) subject = polkit_system_bus_name_new (sender);

	helper->action_id = pk_engine_offline_get_action_id (helper);
	if (helper->role == PK_ENGINE_OFFLINE_ROLE_SCHEDULE)
		helper->prepared = pk_offline_get_prepared_data (helper->kind);
	polkit_authority_check_authorization (
	    helper->engine->authority,
	    subject,
	    helper->action_id,
	    NULL,
	    get_polkit_flags_for_dbus_invocation (helper->invocation),
	    NULL,
	    pk_engine_offline_helper_cb,
	    helper);
}

static void
pk_engine_offline_method_call (GDBusConnection *connection_,
			       const gchar *sender,
			       const gchar *object_path,
			       const gchar *interface_name,
			       const gchar *method_name,
			       GVariant *parameters,
			       GDBusMethodInvocation *invocation,
			       gpointer user_data)
{
	PkEngine *engine = PK_ENGINE (user_data);
	PkEngineOfflineAsyncHelper *helper;
	g_autoptr(GError) error = NULL;

	g_return_if_fail (PK_IS_ENGINE (engine));

	/* reset the timer */
	pk_engine_reset_timer (engine);

	if (g_strcmp0 (method_name, "Cancel") == 0) {
		helper = g_new0 (PkEngineOfflineAsyncHelper, 1);
		helper->engine = g_object_ref (engine);
		helper->invocation = g_object_ref (invocation);
		helper->role = PK_ENGINE_OFFLINE_ROLE_CANCEL;
		pk_engine_offline_authorize (helper);
		return;
	}
	if (g_strcmp0 (method_name, "ClearResults") == 0) {
		helper = g_new0 (PkEngineOfflineAsyncHelper, 1);
		helper->engine = g_object_ref (engine);
		helper->invocation = g_object_ref (invocation);
		helper->role = PK_ENGINE_OFFLINE_ROLE_CLEAR_RESULTS;
		pk_engine_offline_authorize (helper);
		return;
	}
	if (g_strcmp0 (method_name, "Schedule") == 0) {
		guint32 kind;
		g_autoptr(GVariant) options = NULL;

		helper = g_new0 (PkEngineOfflineAsyncHelper, 1);
		helper->engine = g_object_ref (engine);
		helper->invocation = g_object_ref (invocation);
		helper->role = PK_ENGINE_OFFLINE_ROLE_SCHEDULE;

		g_variant_get (parameters, "(u@a{sv})", &kind, &options);
		if (kind == PK_OFFLINE_KIND_UNKNOWN || kind >= PK_OFFLINE_KIND_LAST) {
			g_dbus_method_invocation_return_error (invocation,
							       PK_ENGINE_ERROR,
							       PK_ENGINE_ERROR_NOT_SUPPORTED,
							       "kind %u unsupported",
							       kind);
			pk_engine_offline_helper_free (helper);
			return;
		}
		helper->kind = kind;
		if (!pk_offline_parse_schedule_options (options,
							&helper->legacy_trigger,
							&helper->action,
							&helper->allow_untrusted,
							&error)) {
			g_autoptr(GError) error_engine = NULL;

			pk_engine_set_error_from_offline (&error_engine, error);
			g_dbus_method_invocation_return_gerror (invocation, error_engine);
			pk_engine_offline_helper_free (helper);
			return;
		}
		pk_engine_offline_authorize (helper);
		return;
	}
}

static void
pk_engine_proxy_logind_cb (GObject *source_object, GAsyncResult *res, gpointer user_data)
{
	g_autoptr(GError) error = NULL;
	PkEngine *engine = PK_ENGINE (user_data);
	GDBusConnection *connection;

	engine->logind_proxy = g_dbus_proxy_new_finish (res, &error);
	// https://gitlab.gnome.org/GNOME/glib/-/issues/879
	if (g_dbus_proxy_get_name_owner (engine->logind_proxy) == NULL) {
		g_warning ("failed to connect to logind: %s",
			   error ? error->message : "no such service");
		if (!engine->logind_tried) {
			engine->logind_tried = TRUE;
			connection = g_dbus_proxy_get_connection (engine->logind_proxy);
			g_clear_object (&engine->logind_proxy);
			g_dbus_proxy_new (connection,
					  G_DBUS_PROXY_FLAGS_DO_NOT_LOAD_PROPERTIES,
					  NULL,
					  "org.freedesktop.ConsoleKit",
					  "/org/freedesktop/ConsoleKit",
					  "org.freedesktop.ConsoleKit.Manager",
					  NULL, /* GCancellable */
					  pk_engine_proxy_logind_cb,
					  engine);
		}
	}
}

static void
pk_engine_on_bus_acquired_cb (GDBusConnection *connection, const gchar *name, gpointer user_data)
{
	PkEngine *engine = PK_ENGINE (user_data);
	guint registration_id;
	static const GDBusInterfaceVTable iface_daemon_vtable = {
		.method_call = pk_engine_daemon_method_call,
		.get_property = pk_engine_daemon_get_property,
		.set_property = NULL
	};
	static const GDBusInterfaceVTable iface_offline_vtable = {
		.method_call = pk_engine_offline_method_call,
		.get_property = pk_engine_offline_get_property,
		.set_property = NULL
	};

	/* save copy for emitting signals */
	engine->connection = g_object_ref (connection);

	/* connect to logind */
	g_dbus_proxy_new (connection,
			  G_DBUS_PROXY_FLAGS_DO_NOT_LOAD_PROPERTIES,
			  NULL,
			  "org.freedesktop.login1",
			  "/org/freedesktop/login1",
			  "org.freedesktop.login1.Manager",
			  NULL, /* GCancellable */
			  pk_engine_proxy_logind_cb,
			  engine);

	/* register org.freedesktop.packagekit1 */
	registration_id = g_dbus_connection_register_object (connection,
							     PK_DBUS_PATH,
							     engine->introspection->interfaces[0],
							     &iface_daemon_vtable,
							     engine, /* user_data */
							     NULL,   /* user_data_free_func */
							     NULL);  /* GError** */
	g_assert (registration_id > 0);
	registration_id = g_dbus_connection_register_object (connection,
							     PK_DBUS_PATH,
							     engine->introspection->interfaces[1],
							     &iface_offline_vtable,
							     engine, /* user_data */
							     NULL,   /* user_data_free_func */
							     NULL);  /* GError** */
	g_assert (registration_id > 0);
}

static void
pk_engine_on_name_acquired_cb (GDBusConnection *connection_, const gchar *name, gpointer user_data)
{
	g_debug ("PkEngine: acquired name: %s", name);
}

static void
pk_engine_on_name_lost_cb (GDBusConnection *connection_, const gchar *name, gpointer user_data)
{
	PkEngine *engine = PK_ENGINE (user_data);
	g_debug ("PkEngine: lost name: %s", name);
	g_signal_emit (engine, signals[SIGNAL_QUIT], 0);
}

static void
pk_engine_init (PkEngine *engine)
{
	g_autoptr(GError) error = NULL;

	/* load introspection */
	engine->introspection = pk_load_introspection (PK_DBUS_INTERFACE ".xml", &error);
	if (engine->introspection == NULL) {
		g_error ("PkEngine: failed to load daemon introspection: %s", error->message);
	}

	/* try to get the distro id */
	engine->os_id = pk_get_os_id ();

	engine->timer = g_timer_new ();

	/* we need the uid and the session for the proxy setting mechanism */
	engine->dbus = pk_dbus_new ();

	/* we need to be able to clear this */
	engine->timeout_priority_id = 0;
	engine->timeout_normal_id = 0;

	/* setup file watches */
	pk_engine_setup_file_monitors (engine);

	/* own the object */
	engine->owner_id = g_bus_own_name (G_BUS_TYPE_SYSTEM,
					   PK_DBUS_SERVICE,
					   G_BUS_NAME_OWNER_FLAGS_ALLOW_REPLACEMENT |
					       G_BUS_NAME_OWNER_FLAGS_REPLACE,
					   pk_engine_on_bus_acquired_cb,
					   pk_engine_on_name_acquired_cb,
					   pk_engine_on_name_lost_cb,
					   engine,
					   NULL);
}

static void
pk_engine_finalize (GObject *object)
{
	PkEngine *engine;

	g_return_if_fail (object != NULL);
	g_return_if_fail (PK_IS_ENGINE (object));

	engine = PK_ENGINE (object);

	g_return_if_fail (engine != NULL);

	/* if we set an state changed notifier, clear */
	if (engine->timeout_priority_id != 0) {
		g_source_remove (engine->timeout_priority_id);
		engine->timeout_priority_id = 0;
	}
	if (engine->timeout_normal_id != 0) {
		g_source_remove (engine->timeout_normal_id);
		engine->timeout_normal_id = 0;
	}
	g_clear_handle_id (&engine->yield_quit_id, g_source_remove);

	/* unlock if we locked this */
	if (!pk_backend_unload (engine->backend))
		g_warning ("couldn't unload the backend");

	/* unown */
	if (engine->owner_id > 0)
		g_bus_unown_name (engine->owner_id);

	if (engine->introspection != NULL)
		g_dbus_node_info_unref (engine->introspection);
	if (engine->connection != NULL)
		g_object_unref (engine->connection);

	/* uninhibit */
	if (engine->logind_fd != 0)
		close (engine->logind_fd);
	if (engine->logind_proxy != NULL)
		g_object_unref (engine->logind_proxy);

	/* compulsory gobjects */
	g_timer_destroy (engine->timer);
	g_object_unref (engine->monitor_conf);
	g_object_unref (engine->monitor_binary);
	pk_offline_set_changed_func (NULL, NULL);
	g_object_unref (engine->scheduler);
	g_object_unref (engine->transaction_db);
	if (engine->authority != NULL)
		g_object_unref (engine->authority);
	g_object_unref (engine->backend);
	g_key_file_unref (engine->conf);
	g_object_unref (engine->dbus);
	g_strfreev (engine->mime_types);
	g_strfreev (engine->reboot_package_ids);
	for (guint i = 0; i < PK_ENGINE_OFFLINE_PROP_LAST; i++)
		g_clear_pointer (&engine->offline_props[i], g_variant_unref);
	g_free (engine->os_id);

	G_OBJECT_CLASS (pk_engine_parent_class)->finalize (object);
}

PkEngine *
pk_engine_new (GKeyFile *conf)
{
	PkEngine *engine;
	g_autofree gchar *cache_dir = NULL;
	g_autofree gchar *download_dir = NULL;
	g_autofree gchar *staging_dir = NULL;
	g_autoptr(GError) error_offline = NULL;
	g_autoptr(GError) error_schedule = NULL;

	engine = g_object_new (PK_TYPE_ENGINE, NULL);
	engine->conf = g_key_file_ref (conf);
	engine->reboot_package_ids = pk_util_reboot_state_load (conf);
	if (!pk_offline_expire_results (&error_offline))
		g_warning ("failed to expire the offline update results: %s",
			   error_offline->message);
	if (!pk_offline_expire_schedule (&error_schedule))
		g_warning ("failed to drop the old offline schedule: %s", error_schedule->message);
	pk_engine_offline_refresh (engine);
	pk_offline_set_changed_func (pk_engine_offline_changed_cb, engine);

	/* clear the download cache */
	cache_dir = pk_util_get_cache_dir (conf);
	download_dir = g_build_filename (cache_dir, "downloads", NULL);
	if (g_file_test (download_dir, G_FILE_TEST_EXISTS)) {
		g_debug ("clearing download cache at %s", download_dir);
		pk_directory_remove_contents (download_dir);
	}

	/* clear package files a transaction staged before a crash */
	staging_dir = g_build_filename (cache_dir, "staging", NULL);
	if (g_file_test (staging_dir, G_FILE_TEST_EXISTS)) {
		g_debug ("clearing staged files at %s", staging_dir);
		pk_directory_remove_contents (staging_dir);
	}

	/* we use a transaction db to store old transactions */
	engine->transaction_db = pk_transaction_db_new (conf);

	engine->backend = pk_backend_new (engine->conf);
	g_signal_connect (engine->backend,
			  "installed-changed",
			  G_CALLBACK (pk_engine_backend_installed_changed_cb),
			  engine);
	g_signal_connect (engine->backend,
			  "repo-list-changed",
			  G_CALLBACK (pk_engine_backend_repo_list_changed_cb),
			  engine);
	g_signal_connect (engine->backend,
			  "updates-changed",
			  G_CALLBACK (pk_engine_backend_updates_changed_cb),
			  engine);
	engine->scheduler = pk_scheduler_new (engine->conf);
	pk_scheduler_set_backend (engine->scheduler, engine->backend);
	g_signal_connect (engine->scheduler,
			  "changed",
			  G_CALLBACK (pk_engine_scheduler_changed_cb),
			  engine);
	return PK_ENGINE (engine);
}
