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
#include <pk-offline.h>
#include <pk-offline-private.h>
#include <pk-version.h>
#include <polkit/polkit.h>

#include "pk-backend.h"
#include "pk-dbus.h"
#include "pk-engine.h"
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
#define PK_POLKIT_ACTION_TRIGGER_OFFLINE_UPDATE "org.freedesktop.packagekit.trigger-offline-update"
#define PK_POLKIT_ACTION_TRIGGER_OFFLINE_UPGRADE \
	"org.freedesktop.packagekit.trigger-offline-upgrade"
#define PK_POLKIT_ACTION_CLEAR_OFFLINE_UPDATE "org.freedesktop.packagekit.clear-offline-update"

/* polkit action guarding DaemonYield, which stops pending transactions for all users */
#define PK_POLKIT_ACTION_DAEMON_YIELD "org.freedesktop.packagekit.daemon-yield"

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
	GFileMonitor *monitor_offline;
	GFileMonitor *monitor_offline_upgrade;
	PkBitfield roles;
	PkBitfield groups;
	PkBitfield filters;
	gchar **mime_types;
	const gchar *backend_name;
	const gchar *backend_description;
	const gchar *backend_author;
	gchar *os_id;
	gchar **reboot_package_ids;	    /* NULL if no system restart is pending */
	GVariant *offline_prepared_update;  /* a{sv}, empty if nothing is prepared */
	GVariant *offline_prepared_upgrade; /* a{sv}, empty if nothing is prepared */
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
	g_autoptr(GError) error = NULL;

	g_return_val_if_fail (PK_IS_ENGINE (engine), FALSE);

	/* we're done something low-level */
	if (!pk_offline_auth_invalidate (&error))
		g_warning ("failed to invalidate: %s", error->message);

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
	if (error_offline == NULL) {
		g_set_error_literal (error,
				     PK_ENGINE_ERROR,
				     PK_ENGINE_ERROR_INVALID_STATE,
				     "unknown failure");
		return;
	}
	g_set_error_literal (
	    error,
	    PK_ENGINE_ERROR,
	    g_error_matches (error_offline, PK_OFFLINE_ERROR, PK_OFFLINE_ERROR_NO_DATA)
		? PK_ENGINE_ERROR_NO_DATA
		: PK_ENGINE_ERROR_INVALID_STATE,
	    error_offline->message);
}

/*
 * pk_engine_offline_read_prepared_update:
 *
 * Returns: (transfer full): the value of the PreparedUpdate property as it
 * is on disk, an empty dictionary if no update is prepared.
 */
static GVariant *
pk_engine_offline_read_prepared_update (void)
{
	GVariantBuilder builder;
	GVariantBuilder ids_builder;
	g_auto(GStrv) package_ids = NULL;
	g_autoptr(GError) error = NULL;

	g_variant_builder_init (&builder, G_VARIANT_TYPE_VARDICT);
	package_ids = pk_offline_get_prepared_ids (&error);
	if (package_ids == NULL) {
		if (error != NULL &&
		    !g_error_matches (error, PK_OFFLINE_ERROR, PK_OFFLINE_ERROR_NO_DATA))
			g_debug ("ignoring the prepared offline update: %s", error->message);
		return g_variant_ref_sink (g_variant_builder_end (&builder));
	}

	/* the file may be damaged, and anything that is no package ID must not
	 * end up on the bus */
	g_variant_builder_init (&ids_builder, G_VARIANT_TYPE_STRING_ARRAY);
	for (guint i = 0; package_ids[i] != NULL; i++) {
		if (package_ids[i][0] == '\0')
			continue;
		if (!pk_package_id_check (package_ids[i])) {
			g_debug ("ignoring the prepared offline update: invalid package ID");
			g_variant_builder_clear (&ids_builder);
			return g_variant_ref_sink (g_variant_builder_end (&builder));
		}
		g_variant_builder_add (&ids_builder, "s", package_ids[i]);
	}
	g_variant_builder_add (&builder,
			       "{sv}",
			       "package-ids",
			       g_variant_builder_end (&ids_builder));
	return g_variant_ref_sink (g_variant_builder_end (&builder));
}

/*
 * pk_engine_offline_read_prepared_upgrade:
 *
 * Returns: (transfer full): the value of the PreparedUpgrade property as it
 * is on disk, an empty dictionary if no system upgrade is prepared.
 */
static GVariant *
pk_engine_offline_read_prepared_upgrade (void)
{
	GVariantBuilder builder;
	g_autofree gchar *name = NULL;
	g_autofree gchar *version = NULL;
	g_autoptr(GError) error = NULL;

	g_variant_builder_init (&builder, G_VARIANT_TYPE_VARDICT);
	if (pk_offline_get_prepared_upgrade (&name, &version, &error)) {
		if (name != NULL)
			g_variant_builder_add (&builder,
					       "{sv}",
					       "name",
					       g_variant_new_string (name));
		if (version != NULL)
			g_variant_builder_add (&builder,
					       "{sv}",
					       "version",
					       g_variant_new_string (version));
	} else if (!g_error_matches (error, PK_OFFLINE_ERROR, PK_OFFLINE_ERROR_NO_DATA)) {
		g_debug ("ignoring the prepared offline system upgrade: %s", error->message);
	}
	return g_variant_ref_sink (g_variant_builder_end (&builder));
}

/*
 * pk_engine_offline_refresh_prepared:
 *
 * Reads what is prepared for an offline update and a system upgrade again,
 * and tells the clients if any of it changed.
 */
static void
pk_engine_offline_refresh_prepared (PkEngine *engine)
{
	g_autoptr(GVariant) update = pk_engine_offline_read_prepared_update ();
	g_autoptr(GVariant) upgrade = pk_engine_offline_read_prepared_upgrade ();

	if (engine->offline_prepared_update == NULL ||
	    !g_variant_equal (update, engine->offline_prepared_update)) {
		g_clear_pointer (&engine->offline_prepared_update, g_variant_unref);
		engine->offline_prepared_update = g_steal_pointer (&update);
		pk_engine_emit_offline_property_changed (engine,
							 "PreparedUpdate",
							 engine->offline_prepared_update);
	}
	if (engine->offline_prepared_upgrade == NULL ||
	    !g_variant_equal (upgrade, engine->offline_prepared_upgrade)) {
		g_clear_pointer (&engine->offline_prepared_upgrade, g_variant_unref);
		engine->offline_prepared_upgrade = g_steal_pointer (&upgrade);
		pk_engine_emit_offline_property_changed (engine,
							 "PreparedUpgrade",
							 engine->offline_prepared_upgrade);
	}
}

static void
pk_engine_offline_prepared_file_changed_cb (GFileMonitor *file_monitor,
					    GFile *file,
					    GFile *other_file,
					    GFileMonitorEvent event_type,
					    PkEngine *engine)
{
	g_return_if_fail (PK_IS_ENGINE (engine));
	pk_engine_offline_refresh_prepared (engine);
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

	/* set up the prepared update monitor */
	engine->monitor_offline = pk_offline_get_prepared_monitor (NULL, &error);
	if (engine->monitor_offline == NULL) {
		g_warning ("Failed to set watch on %s: %s",
			   pk_offline_get_prepared_filename (),
			   error->message);
		return;
	}
	g_signal_connect (engine->monitor_offline,
			  "changed",
			  G_CALLBACK (pk_engine_offline_prepared_file_changed_cb),
			  engine);

	/* set up the prepared system upgrade monitor */
	engine->monitor_offline_upgrade = pk_offline_get_prepared_upgrade_monitor (NULL, &error);
	if (engine->monitor_offline_upgrade == NULL) {
		g_warning ("Failed to set watch on %s: %s",
			   pk_offline_get_prepared_upgrade_filename (),
			   error->message);
		return;
	}
	g_signal_connect (engine->monitor_offline_upgrade,
			  "changed",
			  G_CALLBACK (pk_engine_offline_prepared_file_changed_cb),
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

static gboolean
pk_engine_offline_is_triggered (const gchar *filename)
{
	/* look at the symlink target */
	g_autofree gchar *link = NULL;
	link = g_file_read_link (pk_offline_get_trigger_filename (), NULL);
	return g_strcmp0 (link, filename) == 0;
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

	if (g_strcmp0 (property_name, "TriggerAction") == 0) {
		PkOfflineAction action = pk_offline_get_action (NULL);
		return g_variant_new_string (pk_offline_action_to_string (action));
	}

	/* the file monitors are not instant, so make sure we answer with what
	 * is on disk right now */
	if (g_strcmp0 (property_name, "PreparedUpdate") == 0) {
		pk_engine_offline_refresh_prepared (engine);
		return g_variant_ref (engine->offline_prepared_update);
	}
	if (g_strcmp0 (property_name, "PreparedUpgrade") == 0) {
		pk_engine_offline_refresh_prepared (engine);
		return g_variant_ref (engine->offline_prepared_upgrade);
	}

	if (g_strcmp0 (property_name, "UpdateTriggered") == 0) {
		return g_variant_new_boolean (
		    pk_engine_offline_is_triggered (pk_offline_get_prepared_filename ()));
	}

	if (g_strcmp0 (property_name, "UpgradeTriggered") == 0) {
		return g_variant_new_boolean (
		    pk_engine_offline_is_triggered (pk_offline_get_prepared_upgrade_filename ()));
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

		/* have we already scheduled priority? */
		if (engine->timeout_priority_id != 0) {
			g_debug ("Already asked to refresh priority state less than %i seconds ago",
				 PK_ENGINE_STATE_CHANGED_TIMEOUT_PRIORITY);
			g_dbus_method_invocation_return_value (invocation, NULL);
			return;
		}

		/* don't bombard the user 10 seconds after resuming */
		g_variant_get (parameters, "(&s)", &tmp);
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
	PK_ENGINE_OFFLINE_ROLE_TRIGGER,
	PK_ENGINE_OFFLINE_ROLE_TRIGGER_UPGRADE,
	PK_ENGINE_OFFLINE_ROLE_LAST
} PkEngineOfflineRole;

typedef struct
{
	GDBusMethodInvocation *invocation;
	PkEngine *engine;
	PkEngineOfflineRole role;
	PkOfflineAction action;
	const gchar *action_id; /* polkit action being authorized */
} PkEngineOfflineAsyncHelper;

static void
pk_engine_offline_helper_free (PkEngineOfflineAsyncHelper *helper)
{
	g_object_unref (helper->engine);
	g_object_unref (helper->invocation);
	g_free (helper);
}

/*
 * Returns the polkit action a caller needs for @role, given the trigger that
 * is currently armed. Removing or replacing an armed system upgrade has to
 * cost as much as arming it did, otherwise an administrator-authorized
 * upgrade could be thrown away by anyone allowed to trigger a plain offline
 * update.
 */
static const gchar *
pk_engine_offline_get_action_id_for_role (PkEngineOfflineRole role)
{
	switch (role) {
	case PK_ENGINE_OFFLINE_ROLE_CLEAR_RESULTS:
		return PK_POLKIT_ACTION_CLEAR_OFFLINE_UPDATE;
	case PK_ENGINE_OFFLINE_ROLE_TRIGGER_UPGRADE:
		return PK_POLKIT_ACTION_TRIGGER_OFFLINE_UPGRADE;
	case PK_ENGINE_OFFLINE_ROLE_CANCEL:
	case PK_ENGINE_OFFLINE_ROLE_TRIGGER:
		if (pk_engine_offline_is_triggered (pk_offline_get_prepared_upgrade_filename ()))
			return PK_POLKIT_ACTION_TRIGGER_OFFLINE_UPGRADE;
		return PK_POLKIT_ACTION_TRIGGER_OFFLINE_UPDATE;
	default:
		g_assert_not_reached ();
	}
	return NULL;
}

static void
pk_engine_offline_helper_cb (GObject *source, GAsyncResult *res, gpointer user_data)
{
	PkEngineOfflineAsyncHelper *helper = (PkEngineOfflineAsyncHelper *) user_data;
	PkOfflineAction action;
	gboolean ret;
	g_autofree gchar *link = NULL;
	g_autofree gchar *name = NULL;
	g_autofree gchar *version = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GFile) file = NULL;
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

	/* the trigger may have been changed by someone else while polkit was
	 * being asked, so make sure the authorization we got still covers
	 * what we are about to do */
	if (g_strcmp0 (pk_engine_offline_get_action_id_for_role (helper->role),
		       helper->action_id) != 0) {
		g_dbus_method_invocation_return_error (
		    helper->invocation,
		    PK_ENGINE_ERROR,
		    PK_ENGINE_ERROR_DENIED,
		    "the offline trigger changed while waiting for authorization");
		pk_engine_offline_helper_free (helper);
		return;
	}

	switch (helper->role) {
	case PK_ENGINE_OFFLINE_ROLE_CLEAR_RESULTS:
		ret = pk_offline_auth_clear_results (&error);
		break;
	case PK_ENGINE_OFFLINE_ROLE_CANCEL:
		ret = pk_offline_auth_cancel (&error);
		break;
	case PK_ENGINE_OFFLINE_ROLE_TRIGGER:
		ret = pk_offline_auth_trigger (helper->action, &error);
		break;
	case PK_ENGINE_OFFLINE_ROLE_TRIGGER_UPGRADE:
		ret = pk_offline_auth_trigger_upgrade (helper->action, &error);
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

	/* refresh cached dbus properties */
	action = pk_offline_get_action (NULL);
	pk_engine_emit_offline_property_changed (
	    helper->engine,
	    "TriggerAction",
	    g_variant_new_string (pk_offline_action_to_string (action)));

	link = g_file_read_link (pk_offline_get_trigger_filename (), NULL);
	pk_engine_emit_offline_property_changed (
	    helper->engine,
	    "UpdateTriggered",
	    g_variant_new_boolean (g_strcmp0 (link, pk_offline_get_prepared_filename ()) == 0));
	pk_engine_emit_offline_property_changed (
	    helper->engine,
	    "UpgradeTriggered",
	    g_variant_new_boolean (g_strcmp0 (link, pk_offline_get_prepared_upgrade_filename ()) ==
				   0));

	pk_engine_offline_refresh_prepared (helper->engine);

	g_dbus_method_invocation_return_value (helper->invocation, NULL);
	pk_engine_offline_helper_free (helper);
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
	g_autoptr(PolkitSubject) subject = NULL;

	g_return_if_fail (PK_IS_ENGINE (engine));

	/* reset the timer */
	pk_engine_reset_timer (engine);

	/* set up polkit */
	subject = polkit_system_bus_name_new (sender);

	if (g_strcmp0 (method_name, "Cancel") == 0) {
		helper = g_new0 (PkEngineOfflineAsyncHelper, 1);
		helper->engine = g_object_ref (engine);
		helper->role = PK_ENGINE_OFFLINE_ROLE_CANCEL;
		helper->invocation = g_object_ref (invocation);
		helper->action_id = pk_engine_offline_get_action_id_for_role (helper->role);
		polkit_authority_check_authorization (
		    engine->authority,
		    subject,
		    helper->action_id,
		    NULL,
		    get_polkit_flags_for_dbus_invocation (invocation),
		    NULL,
		    pk_engine_offline_helper_cb,
		    helper);
		return;
	}
	if (g_strcmp0 (method_name, "ClearResults") == 0) {
		helper = g_new0 (PkEngineOfflineAsyncHelper, 1);
		helper->engine = g_object_ref (engine);
		helper->role = PK_ENGINE_OFFLINE_ROLE_CLEAR_RESULTS;
		helper->invocation = g_object_ref (invocation);
		helper->action_id = pk_engine_offline_get_action_id_for_role (helper->role);
		polkit_authority_check_authorization (
		    engine->authority,
		    subject,
		    helper->action_id,
		    NULL,
		    get_polkit_flags_for_dbus_invocation (invocation),
		    NULL,
		    pk_engine_offline_helper_cb,
		    helper);
		return;
	}
	if (g_strcmp0 (method_name, "Trigger") == 0 ||
	    g_strcmp0 (method_name, "TriggerUpgrade") == 0) {
		const gchar *tmp;
		gboolean is_upgrade = g_strcmp0 (method_name, "TriggerUpgrade") == 0;
		PkEngineOfflineRole role = is_upgrade ? PK_ENGINE_OFFLINE_ROLE_TRIGGER_UPGRADE
						      : PK_ENGINE_OFFLINE_ROLE_TRIGGER;
		PkOfflineAction action;
		g_variant_get (parameters, "(&s)", &tmp);
		action = pk_offline_action_from_string (tmp);
		if (action == PK_OFFLINE_ACTION_UNKNOWN) {
			g_dbus_method_invocation_return_error (invocation,
							       PK_ENGINE_ERROR,
							       PK_ENGINE_ERROR_NOT_SUPPORTED,
							       "action %s unsupported",
							       tmp);
			return;
		}
		if (action == PK_OFFLINE_ACTION_UNSET) {
			/* removing the trigger is a cancellation and must not
			 * be reachable through a mere action change */
			g_dbus_method_invocation_return_error (
			    invocation,
			    PK_ENGINE_ERROR,
			    PK_ENGINE_ERROR_NOT_SUPPORTED,
			    "action %s unsupported, use Cancel to remove the trigger",
			    tmp);
			return;
		}

		/* already triggered: only the post-update action changes,
		 * which needs no authorization */
		if (pk_engine_offline_is_triggered (
			is_upgrade ? pk_offline_get_prepared_upgrade_filename ()
				   : pk_offline_get_prepared_filename ())) {
			if (!pk_offline_auth_set_action (action, &error)) {
				g_autoptr(GError) error_engine = NULL;

				pk_engine_set_error_from_offline (&error_engine, error);
				g_dbus_method_invocation_return_gerror (invocation, error_engine);
				return;
			}
			pk_engine_emit_offline_property_changed (
			    engine,
			    "TriggerAction",
			    g_variant_new_string (pk_offline_action_to_string (action)));
			g_dbus_method_invocation_return_value (invocation, NULL);
			return;
		}

		helper = g_new0 (PkEngineOfflineAsyncHelper, 1);
		helper->engine = g_object_ref (engine);
		helper->invocation = g_object_ref (invocation);
		helper->action = action;
		helper->role = role;
		helper->action_id = pk_engine_offline_get_action_id_for_role (role);
		polkit_authority_check_authorization (
		    engine->authority,
		    subject,
		    helper->action_id,
		    NULL,
		    get_polkit_flags_for_dbus_invocation (invocation),
		    NULL,
		    pk_engine_offline_helper_cb,
		    helper);
		return;
	}
	if (g_strcmp0 (method_name, "GetResults") == 0) {
		g_autoptr(PkResults) results = NULL;
		g_autoptr(PkPackageSack) results_sack = NULL;
		gboolean success = FALSE;
		PkErrorEnum error_code = PK_ERROR_ENUM_UNKNOWN;
		g_autofree gchar *error_msg = NULL;
		g_autoptr(PkError) pk_error = NULL;
		GVariant *value = NULL;

		results = pk_offline_get_results (&error);
		if (results == NULL) {
			g_autoptr(GError) error_engine = NULL;

			pk_engine_set_error_from_offline (&error_engine, error);
			g_dbus_method_invocation_return_gerror (invocation, error_engine);
			return;
		}

		pk_error = pk_results_get_error_code (results);
		success = pk_results_get_exit_code (results) == PK_EXIT_ENUM_SUCCESS;
		if (!success) {
			pk_error = pk_results_get_error_code (results);
			if (pk_error == NULL) {
				error_code = PK_ERROR_ENUM_UNKNOWN;
				error_msg = g_strdup (
				    "Offline update failed without error_code set");
			} else {
				error_code = pk_error_get_code (pk_error),
				error_msg = g_strdup (pk_error_get_details (pk_error));
			}
		}

		results_sack = pk_results_get_package_sack (results);

		if (error_msg == NULL)
			error_msg = g_strdup ("");

		value = g_variant_new ("(b^asutus)",
				       success,
				       pk_package_sack_get_ids (results_sack),
				       pk_results_get_role (results),
				       pk_offline_get_results_mtime (&error),
				       error_code,
				       error_msg);

		g_dbus_method_invocation_return_value (invocation, value);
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
	g_object_unref (engine->monitor_offline);
	g_object_unref (engine->monitor_offline_upgrade);
	g_object_unref (engine->scheduler);
	g_object_unref (engine->transaction_db);
	if (engine->authority != NULL)
		g_object_unref (engine->authority);
	g_object_unref (engine->backend);
	g_key_file_unref (engine->conf);
	g_object_unref (engine->dbus);
	g_strfreev (engine->mime_types);
	g_strfreev (engine->reboot_package_ids);
	g_clear_pointer (&engine->offline_prepared_update, g_variant_unref);
	g_clear_pointer (&engine->offline_prepared_upgrade, g_variant_unref);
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

	engine = g_object_new (PK_TYPE_ENGINE, NULL);
	engine->conf = g_key_file_ref (conf);
	engine->reboot_package_ids = pk_util_reboot_state_load (conf);
	engine->offline_prepared_update = pk_engine_offline_read_prepared_update ();
	engine->offline_prepared_upgrade = pk_engine_offline_read_prepared_upgrade ();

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
