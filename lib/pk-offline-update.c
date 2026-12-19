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

#include <config.h>

#include <glib.h>
#include <string.h>

#include "pk-common.h"
#include "pk-enum-types.h"
#include "pk-offline-update.h"
#include "pk-package.h"

/* the daemon only replies once polkit is done, which takes as long as the user
 * needs to type a password, so do not give up on our own */
#define PK_OFFLINE_UPDATE_DBUS_METHOD_TIMEOUT G_MAXINT

/**
 * PkOfflineUpdate:
 *
 * Gives access to updates and system upgrades that are applied offline
 * during a system reboot cycle.
 *
 * An update is prepared by running pk_client_update_packages_async() with
 * %PK_TRANSACTION_FLAG_ENUM_ONLY_DOWNLOAD, a system upgrade by running
 * pk_client_upgrade_system_async() with that flag. It can be scheduled after
 * that with pk_offline_update_schedule_async(). Once the system has rebooted,
 * the offline-update results tell how it went.
 *
 * All of this is known to the PackageKit daemon only, so the properties are not
 * set until pk_offline_update_get_properties_async() was called. From then on
 * they follow the daemon, and #GObject::notify is emitted if one changes. This
 * happens in the thread-default main context of the first asynchronous call.
 *
 * Since: 2.0.0
 */

struct _PkOfflineUpdate
{
	GObject parent_instance;

	GDBusConnection *connection;
	guint subscription_id;

	gchar **prepared_ids;
	gchar *prepared_upgrade_id;
	PkOfflineKind scheduled_kind;
	gboolean legacy_trigger;
	gboolean allow_untrusted;
	PkOfflineAction action;
	PkResults *results;
	guint64 results_time;
	GVariant *results_value; /* raw data for PkResults on the bus */
};

enum {
	PROP_0,
	PROP_PREPARED_IDS,
	PROP_PREPARED_UPGRADE_ID,
	PROP_SCHEDULED_KIND,
	PROP_LEGACY_TRIGGER,
	PROP_ALLOW_UNTRUSTED,
	PROP_ACTION,
	PROP_RESULTS,
	PROP_RESULTS_TIME,
	PROP_LAST
};

static GParamSpec *obj_properties[PROP_LAST] = {
	NULL,
};

G_DEFINE_FINAL_TYPE (PkOfflineUpdate, pk_offline_update, G_TYPE_OBJECT)

/**
 * pk_offline_error_quark:
 *
 * An error quark for #PkOfflineError.
 *
 * Return value: an error quark.
 *
 * Since: 0.9.6
 **/
G_DEFINE_QUARK (pk-offline-error-quark, pk_offline_error)

/**
 * pk_offline_kind_to_string:
 * @kind: a #PkOfflineKind, e.g. %PK_OFFLINE_KIND_UPDATE
 *
 * Converts the enumerated value to a string.
 *
 * Return value: (nullable): string value, or %NULL for invalid
 *
 * Since: 2.0.0
 **/
const gchar *
pk_offline_kind_to_string (PkOfflineKind kind)
{
	if (kind == PK_OFFLINE_KIND_UPDATE)
		return "update";
	if (kind == PK_OFFLINE_KIND_UPGRADE)
		return "upgrade";
	return NULL;
}

/**
 * pk_offline_kind_from_string:
 * @kind: (nullable): a string representation of a #PkOfflineKind, e.g. "update"
 *
 * Converts the string to the enumerated value.
 *
 * Return value: A #PkOfflineKind, or %PK_OFFLINE_KIND_UNKNOWN for invalid
 *
 * Since: 2.0.0
 **/
PkOfflineKind
pk_offline_kind_from_string (const gchar *kind)
{
	if (g_strcmp0 (kind, "update") == 0)
		return PK_OFFLINE_KIND_UPDATE;
	if (g_strcmp0 (kind, "upgrade") == 0)
		return PK_OFFLINE_KIND_UPGRADE;
	return PK_OFFLINE_KIND_UNKNOWN;
}

/**
 * pk_offline_action_to_string:
 * @action: a #PkOfflineAction, e.g. %PK_OFFLINE_ACTION_REBOOT
 *
 * Converts the enumerated value to a string.
 *
 * Return value: (nullable): string value, or %NULL for invalid
 *
 * Since: 0.9.6
 **/
const gchar *
pk_offline_action_to_string (PkOfflineAction action)
{
	if (action == PK_OFFLINE_ACTION_REBOOT)
		return "reboot";
	if (action == PK_OFFLINE_ACTION_POWER_OFF)
		return "power-off";
	return NULL;
}

/**
 * pk_offline_action_from_string:
 * @action: (nullable): a string representation of a #PkOfflineAction, e.g. "reboot"
 *
 * Converts the string to the enumerated value.
 *
 * Return value: A #PkOfflineAction, or %PK_OFFLINE_ACTION_UNKNOWN for invalid
 *
 * Since: 0.9.6
 **/
PkOfflineAction
pk_offline_action_from_string (const gchar *action)
{
	if (g_strcmp0 (action, "reboot") == 0)
		return PK_OFFLINE_ACTION_REBOOT;
	if (g_strcmp0 (action, "power-off") == 0)
		return PK_OFFLINE_ACTION_POWER_OFF;
	return PK_OFFLINE_ACTION_UNKNOWN;
}

/* a newer daemon may send values we do not know */
static PkOfflineKind
pk_offline_update_lookup_kind (GVariant *value)
{
	guint32 kind = PK_OFFLINE_KIND_UNKNOWN;

	g_variant_lookup (value, "kind", "u", &kind);
	return kind < PK_OFFLINE_KIND_LAST ? kind : PK_OFFLINE_KIND_UNKNOWN;
}

static PkOfflineAction
pk_offline_update_lookup_action (GVariant *value)
{
	guint32 action = PK_OFFLINE_ACTION_UNKNOWN;

	g_variant_lookup (value, "action", "u", &action);
	return action < PK_OFFLINE_ACTION_LAST ? action : PK_OFFLINE_ACTION_UNKNOWN;
}

/*
 * pk_offline_update_fixup_error:
 *
 * Turns an error the daemon sent into one of ours.
 */
static void
pk_offline_update_fixup_error (GError **error)
{
	PkOfflineError code = PK_OFFLINE_ERROR_FAILED;
	g_autofree gchar *name = NULL;
	g_autoptr(GError) error_dbus = NULL;

	if (error == NULL || *error == NULL ||
	    g_error_matches (*error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		return;

	error_dbus = g_steal_pointer (error);
	name = g_dbus_error_get_remote_error (error_dbus);
	g_dbus_error_strip_remote_error (error_dbus);
	if (g_strcmp0 (name, PK_DBUS_INTERFACE ".Error.NoData") == 0)
		code = PK_OFFLINE_ERROR_NO_DATA;
	else if (g_strcmp0 (name, PK_DBUS_INTERFACE ".Error.Denied") == 0)
		code = PK_OFFLINE_ERROR_DENIED;
	else if (g_strcmp0 (name, PK_DBUS_INTERFACE ".Error.NotSupported") == 0)
		code = PK_OFFLINE_ERROR_INVALID_VALUE;
	g_set_error_literal (error, PK_OFFLINE_ERROR, code, error_dbus->message);
}

static void
pk_offline_update_set_prepared_update (PkOfflineUpdate *self, GVariant *value)
{
	g_auto(GStrv) ids = NULL;

	g_variant_lookup (value, "package-ids", "^as", &ids);
	if (ids == NULL && self->prepared_ids == NULL)
		return;
	if (ids != NULL && self->prepared_ids != NULL &&
	    g_strv_equal ((const gchar *const *) ids, (const gchar *const *) self->prepared_ids))
		return;
	g_strfreev (self->prepared_ids);
	self->prepared_ids = g_steal_pointer (&ids);
	g_object_notify_by_pspec (G_OBJECT (self), obj_properties[PROP_PREPARED_IDS]);
}

static void
pk_offline_update_set_prepared_upgrade (PkOfflineUpdate *self, GVariant *value)
{
	const gchar *upgrade_id = NULL;

	g_variant_lookup (value, "upgrade-id", "&s", &upgrade_id);
	if (g_set_str (&self->prepared_upgrade_id, upgrade_id))
		g_object_notify_by_pspec (G_OBJECT (self), obj_properties[PROP_PREPARED_UPGRADE_ID]);
}

static void
pk_offline_update_set_scheduled (PkOfflineUpdate *self, GVariant *value)
{
	gboolean legacy_trigger = FALSE;
	gboolean allow_untrusted = FALSE;
	PkOfflineKind kind = pk_offline_update_lookup_kind (value);
	PkOfflineAction action = pk_offline_update_lookup_action (value);

	g_variant_lookup (value, "legacy-trigger", "b", &legacy_trigger);
	g_variant_lookup (value, "allow-untrusted", "b", &allow_untrusted);

	if (self->scheduled_kind != kind) {
		self->scheduled_kind = kind;
		g_object_notify_by_pspec (G_OBJECT (self), obj_properties[PROP_SCHEDULED_KIND]);
	}
	if (self->legacy_trigger != legacy_trigger) {
		self->legacy_trigger = legacy_trigger;
		g_object_notify_by_pspec (G_OBJECT (self), obj_properties[PROP_LEGACY_TRIGGER]);
	}
	if (self->allow_untrusted != allow_untrusted) {
		self->allow_untrusted = allow_untrusted;
		g_object_notify_by_pspec (G_OBJECT (self), obj_properties[PROP_ALLOW_UNTRUSTED]);
	}
	if (self->action != action) {
		self->action = action;
		g_object_notify_by_pspec (G_OBJECT (self), obj_properties[PROP_ACTION]);
	}
}

/**
 * pk_offline_update_parse_results:
 *
 * Returns: (transfer full) (nullable): the results as an object
 */
static PkResults *
pk_offline_update_parse_results (GVariant *value)
{
	gboolean success;
	g_autofree const gchar **package_ids = NULL;
	g_autoptr(PkResults) results = NULL;

	/* empty if there are no results */
	if (!g_variant_lookup (value, "success", "b", &success))
		return NULL;

	results = pk_results_new ();
	pk_results_set_exit_code (results, success ? PK_EXIT_ENUM_SUCCESS : PK_EXIT_ENUM_FAILED);
	if (!success) {
		const gchar *details = "";
		guint32 code = PK_ERROR_ENUM_UNKNOWN;
		g_autoptr(PkError) pk_error = pk_error_new ();

		g_variant_lookup (value, "error-code", "u", &code);
		g_variant_lookup (value, "error-details", "&s", &details);
		if (code >= PK_ERROR_ENUM_LAST)
			code = PK_ERROR_ENUM_UNKNOWN;
		g_object_set (pk_error, "code", code, "details", details, NULL);
		pk_results_set_error_code (results, pk_error);
	}

	switch (pk_offline_update_lookup_kind (value)) {
	case PK_OFFLINE_KIND_UPDATE:
		pk_results_set_role (results, PK_ROLE_ENUM_UPDATE_PACKAGES);
		break;
	case PK_OFFLINE_KIND_UPGRADE:
		pk_results_set_role (results, PK_ROLE_ENUM_UPGRADE_SYSTEM);
		break;
	default:
		break;
	}

	g_variant_lookup (value, "package-ids", "^a&s", &package_ids);
	for (guint i = 0; package_ids != NULL && package_ids[i] != NULL; i++) {
		g_autoptr(PkPackage) pkg = pk_package_new ();

		pk_package_set_info (pkg, PK_INFO_ENUM_UPDATING);
		if (pk_package_set_id (pkg, package_ids[i], NULL))
			pk_results_add_package (results, pkg);
	}
	return g_steal_pointer (&results);
}

static void
pk_offline_update_set_results (PkOfflineUpdate *self, GVariant *value)
{
	guint64 results_time = 0;
	gboolean had_results = self->results != NULL;

	if (self->results_value != NULL && g_variant_equal (self->results_value, value))
		return;
	g_clear_pointer (&self->results_value, g_variant_unref);
	self->results_value = g_variant_ref (value);

	g_variant_lookup (value, "time-finished", "t", &results_time);
	if (self->results_time != results_time) {
		self->results_time = results_time;
		g_object_notify_by_pspec (G_OBJECT (self), obj_properties[PROP_RESULTS_TIME]);
	}

	g_clear_object (&self->results);
	self->results = pk_offline_update_parse_results (value);
	if (had_results || self->results != NULL)
		g_object_notify_by_pspec (G_OBJECT (self), obj_properties[PROP_RESULTS]);
}

/*
 * pk_offline_update_apply:
 * @properties: the properties of the D-Bus interface that changed, as a vardict
 */
static void
pk_offline_update_apply (PkOfflineUpdate *self, GVariant *properties)
{
	GVariantIter iter;
	const gchar *name;
	GVariant *value;

	g_object_freeze_notify (G_OBJECT (self));
	g_variant_iter_init (&iter, properties);
	while (g_variant_iter_loop (&iter, "{&sv}", &name, &value)) {
		/* all the ones we know are dictionaries */
		if (!g_variant_is_of_type (value, G_VARIANT_TYPE_VARDICT))
			continue;
		if (g_strcmp0 (name, "PreparedUpdate") == 0)
			pk_offline_update_set_prepared_update (self, value);
		else if (g_strcmp0 (name, "PreparedUpgrade") == 0)
			pk_offline_update_set_prepared_upgrade (self, value);
		else if (g_strcmp0 (name, "Scheduled") == 0)
			pk_offline_update_set_scheduled (self, value);
		else if (g_strcmp0 (name, "Results") == 0)
			pk_offline_update_set_results (self, value);
	}
	g_object_thaw_notify (G_OBJECT (self));
}

static void
pk_offline_update_changed_cb (GDBusConnection *connection,
			      const gchar *sender_name,
			      const gchar *object_path,
			      const gchar *interface_name,
			      const gchar *signal_name,
			      GVariant *parameters,
			      gpointer user_data)
{
	g_autoptr(PkOfflineUpdate) self = g_weak_ref_get ((GWeakRef *) user_data);
	g_autoptr(GVariant) properties = NULL;

	if (self == NULL || !g_variant_is_of_type (parameters, G_VARIANT_TYPE ("(sa{sv}as)")))
		return;
	properties = g_variant_get_child_value (parameters, 1);
	pk_offline_update_apply (self, properties);
}

static void
pk_offline_update_weak_ref_free (gpointer data)
{
	g_weak_ref_clear ((GWeakRef *) data);
	g_free (data);
}

/**
 * pk_offline_update_subscribe:
 *
 * Starts to listen for changes. Only to be called for asynchronous use: the
 * signals are delivered in the current thread-default main context, and for the
 * synchronous functions that may be one which runs in another thread.
 */
static void
pk_offline_update_subscribe (PkOfflineUpdate *self)
{
	GWeakRef *weak_ref;

	if (self->subscription_id != 0)
		return;

	weak_ref = g_new0 (GWeakRef, 1);
	g_weak_ref_init (weak_ref, self);
	self->subscription_id = g_dbus_connection_signal_subscribe (
	    self->connection,
	    PK_DBUS_SERVICE,
	    "org.freedesktop.DBus.Properties",
	    "PropertiesChanged",
	    PK_DBUS_PATH,
	    PK_DBUS_INTERFACE_OFFLINE,
	    G_DBUS_SIGNAL_FLAGS_NONE,
	    pk_offline_update_changed_cb,
	    weak_ref,
	    pk_offline_update_weak_ref_free);
}

static GDBusCallFlags
pk_offline_flags_to_gdbus_call_flags (PkOfflineFlags flags)
{
	if ((flags & PK_OFFLINE_FLAGS_INTERACTIVE) != 0)
		return G_DBUS_CALL_FLAGS_ALLOW_INTERACTIVE_AUTHORIZATION;
	return G_DBUS_CALL_FLAGS_NONE;
}

/**
 * PkOfflineUpdateCall:
 *
 * A method call to the daemon that is waiting for the bus connection.
 */
typedef struct
{
	const gchar *interface;
	const gchar *method;
	GVariant *parameters; /* (nullable) */
	const GVariantType *reply_type;
	GDBusCallFlags flags;
} PkOfflineUpdateCall;

static void
pk_offline_update_call_free (gpointer data)
{
	PkOfflineUpdateCall *call = data;

	g_clear_pointer (&call->parameters, g_variant_unref);
	g_free (call);
}

static void
pk_offline_update_call_cb (GObject *source, GAsyncResult *res, gpointer user_data)
{
	g_autoptr(GTask) task = G_TASK (user_data);
	g_autoptr(GError) error = NULL;
	g_autoptr(GVariant) reply = NULL;

	reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), res, &error);
	if (reply == NULL) {
		pk_offline_update_fixup_error (&error);
		g_task_return_error (task, g_steal_pointer (&error));
		return;
	}

	/* only GetAll returns something */
	if (g_variant_is_of_type (reply, G_VARIANT_TYPE ("(a{sv})"))) {
		g_autoptr(GVariant) properties = g_variant_get_child_value (reply, 0);
		pk_offline_update_apply (g_task_get_source_object (task), properties);
	}
	g_task_return_boolean (task, TRUE);
}

/* takes the task */
static void
pk_offline_update_call_run (GTask *task)
{
	PkOfflineUpdate *self = g_task_get_source_object (task);
	PkOfflineUpdateCall *call = g_task_get_task_data (task);

	pk_offline_update_subscribe (self);
	g_dbus_connection_call (self->connection,
				PK_DBUS_SERVICE,
				PK_DBUS_PATH,
				call->interface,
				call->method,
				call->parameters,
				call->reply_type,
				call->flags,
				PK_OFFLINE_UPDATE_DBUS_METHOD_TIMEOUT,
				g_task_get_cancellable (task),
				pk_offline_update_call_cb,
				task);
}

static void
pk_offline_update_bus_get_cb (GObject *source, GAsyncResult *res, gpointer user_data)
{
	g_autoptr(GTask) task = G_TASK (user_data);
	g_autoptr(GDBusConnection) connection = NULL;
	g_autoptr(GError) error = NULL;
	PkOfflineUpdate *self = g_task_get_source_object (task);

	connection = g_bus_get_finish (res, &error);
	if (connection == NULL) {
		pk_offline_update_fixup_error (&error);
		g_task_return_error (task, g_steal_pointer (&error));
		return;
	}
	if (self->connection == NULL)
		self->connection = g_steal_pointer (&connection);
	pk_offline_update_call_run (g_steal_pointer (&task));
}

/* takes the task, and completes it once the daemon has replied */
static void
pk_offline_update_call_full_async (GTask *task,
				   const gchar *interface,
				   const gchar *method,
				   GVariant *parameters,
				   const GVariantType *reply_type,
				   PkOfflineFlags flags)
{
	PkOfflineUpdate *self = g_task_get_source_object (task);
	PkOfflineUpdateCall *call = g_new0 (PkOfflineUpdateCall, 1);

	call->interface = interface;
	call->method = method;
	call->parameters = parameters != NULL ? g_variant_ref_sink (parameters) : NULL;
	call->reply_type = reply_type;
	call->flags = pk_offline_flags_to_gdbus_call_flags (flags);
	g_task_set_task_data (task, call, pk_offline_update_call_free);

	if (self->connection != NULL)
		pk_offline_update_call_run (task);
	else
		g_bus_get (G_BUS_TYPE_SYSTEM,
			   g_task_get_cancellable (task),
			   pk_offline_update_bus_get_cb,
			   task);
}

static void
pk_offline_update_call_async (GTask *task,
			      const gchar *method,
			      GVariant *parameters,
			      PkOfflineFlags flags)
{
	pk_offline_update_call_full_async (task,
					   PK_DBUS_INTERFACE_OFFLINE,
					   method,
					   parameters,
					   G_VARIANT_TYPE_UNIT,
					   flags);
}

/* takes the floating reference of the parameters */
static GVariant *
pk_offline_update_call_full_sync (PkOfflineUpdate *self,
				  const gchar *interface,
				  const gchar *method,
				  GVariant *parameters,
				  const GVariantType *reply_type,
				  PkOfflineFlags flags,
				  GCancellable *cancellable,
				  GError **error)
{
	GVariant *reply = NULL;
	g_autoptr(GError) error_local = NULL;
	g_autoptr(GVariant) parameters_owned = NULL;

	if (parameters != NULL)
		parameters_owned = g_variant_ref_sink (parameters);
	if (self->connection == NULL)
		self->connection = g_bus_get_sync (G_BUS_TYPE_SYSTEM, cancellable, &error_local);
	if (self->connection != NULL)
		reply = g_dbus_connection_call_sync (self->connection,
						     PK_DBUS_SERVICE,
						     PK_DBUS_PATH,
						     interface,
						     method,
						     parameters_owned,
						     reply_type,
						     pk_offline_flags_to_gdbus_call_flags (flags),
						     PK_OFFLINE_UPDATE_DBUS_METHOD_TIMEOUT,
						     cancellable,
						     &error_local);
	if (reply == NULL) {
		pk_offline_update_fixup_error (&error_local);
		g_propagate_error (error, g_steal_pointer (&error_local));
	}
	return reply;
}

static gboolean
pk_offline_update_call_sync (PkOfflineUpdate *self,
			     const gchar *method,
			     GVariant *parameters,
			     PkOfflineFlags flags,
			     GCancellable *cancellable,
			     GError **error)
{
	g_autoptr(GVariant) reply = NULL;

	reply = pk_offline_update_call_full_sync (self,
						  PK_DBUS_INTERFACE_OFFLINE,
						  method,
						  parameters,
						  G_VARIANT_TYPE_UNIT,
						  flags,
						  cancellable,
						  error);
	if (reply == NULL)
		return FALSE;

	/* the caller may have no main loop, in which case it never gets to see
	 * the change signal; the call itself worked though */
	pk_offline_update_get_properties (self, cancellable, NULL);
	return TRUE;
}

/**
 * pk_offline_update_get_properties_async:
 * @self: a #PkOfflineUpdate
 * @cancellable: (nullable): a #GCancellable or %NULL
 * @callback: the function to run on completion
 * @user_data: the data to pass to @callback
 *
 * Gets the current state from the daemon, which is started if it is not
 * running. This sets all properties of the object, and keeps them up to date
 * from then on.
 *
 * Since: 2.0.0
 **/
void
pk_offline_update_get_properties_async (PkOfflineUpdate *self,
					GCancellable *cancellable,
					GAsyncReadyCallback callback,
					gpointer user_data)
{
	GTask *task;

	g_return_if_fail (PK_IS_OFFLINE_UPDATE (self));
	g_return_if_fail (cancellable == NULL || G_IS_CANCELLABLE (cancellable));

	task = g_task_new (self, cancellable, callback, user_data);
	g_task_set_source_tag (task, pk_offline_update_get_properties_async);
	pk_offline_update_call_full_async (task,
					   "org.freedesktop.DBus.Properties",
					   "GetAll",
					   g_variant_new ("(s)", PK_DBUS_INTERFACE_OFFLINE),
					   G_VARIANT_TYPE ("(a{sv})"),
					   PK_OFFLINE_FLAGS_NONE);
}

/**
 * pk_offline_update_get_properties_finish:
 * @self: a #PkOfflineUpdate
 * @res: the #GAsyncResult
 * @error: A #GError or %NULL
 *
 * Gets the result of pk_offline_update_get_properties_async().
 *
 * Return value: %TRUE if the properties were set, else %FALSE and @error set
 *
 * Since: 2.0.0
 **/
gboolean
pk_offline_update_get_properties_finish (PkOfflineUpdate *self, GAsyncResult *res, GError **error)
{
	g_return_val_if_fail (PK_IS_OFFLINE_UPDATE (self), FALSE);
	g_return_val_if_fail (g_task_is_valid (res, self), FALSE);
	g_return_val_if_fail (
	    g_async_result_is_tagged (res, pk_offline_update_get_properties_async),
	    FALSE);
	g_return_val_if_fail (error == NULL || *error == NULL, FALSE);

	return g_task_propagate_boolean (G_TASK (res), error);
}

/**
 * pk_offline_update_get_properties:
 * @self: a #PkOfflineUpdate
 * @cancellable: (nullable): a #GCancellable or %NULL
 * @error: A #GError or %NULL
 *
 * Gets the current state from the daemon, which is started if it is not
 * running. This sets all properties of the object, but unlike the asynchronous
 * version it does not make them follow later changes.
 *
 * Warning: this function is synchronous, and may block. Do not use it in GUI
 * applications.
 *
 * Return value: %TRUE if the properties were set, else %FALSE and @error set
 *
 * Since: 2.0.0
 **/
gboolean
pk_offline_update_get_properties (PkOfflineUpdate *self, GCancellable *cancellable, GError **error)
{
	g_autoptr(GVariant) properties = NULL;
	g_autoptr(GVariant) reply = NULL;

	g_return_val_if_fail (PK_IS_OFFLINE_UPDATE (self), FALSE);
	g_return_val_if_fail (cancellable == NULL || G_IS_CANCELLABLE (cancellable), FALSE);
	g_return_val_if_fail (error == NULL || *error == NULL, FALSE);

	reply = pk_offline_update_call_full_sync (self,
						  "org.freedesktop.DBus.Properties",
						  "GetAll",
						  g_variant_new ("(s)", PK_DBUS_INTERFACE_OFFLINE),
						  G_VARIANT_TYPE ("(a{sv})"),
						  PK_OFFLINE_FLAGS_NONE,
						  cancellable,
						  error);
	if (reply == NULL)
		return FALSE;
	g_variant_get (reply, "(@a{sv})", &properties);
	pk_offline_update_apply (self, properties);
	return TRUE;
}

static GVariant *
pk_offline_update_build_schedule (PkOfflineKind kind, PkOfflineAction action, PkOfflineFlags flags)
{
	GVariantBuilder options;
	gboolean legacy_trigger = (flags & PK_OFFLINE_FLAGS_LEGACY_TRIGGER) != 0;

	g_variant_builder_init (&options, G_VARIANT_TYPE_VARDICT);
	g_variant_builder_add (&options,
			       "{sv}",
			       "legacy-trigger",
			       g_variant_new_boolean (legacy_trigger));
	if (action != PK_OFFLINE_ACTION_UNKNOWN)
		g_variant_builder_add (&options, "{sv}", "action", g_variant_new_uint32 (action));
	if ((flags & PK_OFFLINE_FLAGS_ALLOW_UNTRUSTED) != 0)
		g_variant_builder_add (&options,
				       "{sv}",
				       "allow-untrusted",
				       g_variant_new_boolean (TRUE));
	return g_variant_new ("(ua{sv})", (guint32) kind, &options);
}

/**
 * pk_offline_update_schedule_async:
 * @self: a #PkOfflineUpdate
 * @kind: what to schedule, e.g. %PK_OFFLINE_KIND_UPDATE
 * @action: what to do once it has been applied, or %PK_OFFLINE_ACTION_UNKNOWN for
 *   the default, which is to reboot. Only used along with
 *   %PK_OFFLINE_FLAGS_LEGACY_TRIGGER.
 * @flags: bit-or of #PkOfflineFlags
 * @cancellable: (nullable): a #GCancellable or %NULL
 * @callback: the function to run on completion
 * @user_data: the data to pass to @callback
 *
 * Schedules the prepared update or system upgrade to be applied offline, in
 * place of whatever was scheduled before. If nothing of this kind is prepared,
 * %PK_OFFLINE_ERROR_NO_DATA is set.
 *
 * The daemon registers it with systemd, so it can be applied when the system
 * is shut down, see pk_offline_update_get_legacy_trigger(). Only if systemd is
 * too old for that, %PK_OFFLINE_FLAGS_LEGACY_TRIGGER makes the next boot apply
 * it, and without that flag a trigger which was set up earlier is removed again.
 *
 * Since: 2.0.0
 **/
void
pk_offline_update_schedule_async (PkOfflineUpdate *self,
				  PkOfflineKind kind,
				  PkOfflineAction action,
				  PkOfflineFlags flags,
				  GCancellable *cancellable,
				  GAsyncReadyCallback callback,
				  gpointer user_data)
{
	GTask *task;

	g_return_if_fail (PK_IS_OFFLINE_UPDATE (self));
	g_return_if_fail (cancellable == NULL || G_IS_CANCELLABLE (cancellable));
	g_return_if_fail (pk_offline_kind_to_string (kind) != NULL);
	g_return_if_fail (action < PK_OFFLINE_ACTION_LAST);

	task = g_task_new (self, cancellable, callback, user_data);
	g_task_set_source_tag (task, pk_offline_update_schedule_async);
	pk_offline_update_call_async (task,
				      "Schedule",
				      pk_offline_update_build_schedule (kind, action, flags),
				      flags);
}

/**
 * pk_offline_update_schedule_finish:
 * @self: a #PkOfflineUpdate
 * @res: the #GAsyncResult
 * @error: A #GError or %NULL
 *
 * Gets the result of pk_offline_update_schedule_async().
 *
 * Return value: %TRUE for success, else %FALSE and @error set
 *
 * Since: 2.0.0
 **/
gboolean
pk_offline_update_schedule_finish (PkOfflineUpdate *self, GAsyncResult *res, GError **error)
{
	g_return_val_if_fail (PK_IS_OFFLINE_UPDATE (self), FALSE);
	g_return_val_if_fail (g_task_is_valid (res, self), FALSE);
	g_return_val_if_fail (g_async_result_is_tagged (res, pk_offline_update_schedule_async),
			      FALSE);
	g_return_val_if_fail (error == NULL || *error == NULL, FALSE);

	return g_task_propagate_boolean (G_TASK (res), error);
}

/**
 * pk_offline_update_schedule:
 * @self: a #PkOfflineUpdate
 * @kind: what to schedule, e.g. %PK_OFFLINE_KIND_UPDATE
 * @action: what to do once it has been applied, or %PK_OFFLINE_ACTION_UNKNOWN for
 *   the default, which is to reboot. Only used along with
 *   %PK_OFFLINE_FLAGS_LEGACY_TRIGGER.
 * @flags: bit-or of #PkOfflineFlags
 * @cancellable: (nullable): a #GCancellable or %NULL
 * @error: A #GError or %NULL
 *
 * Schedules the prepared update or system upgrade to be applied offline, in
 * place of whatever was scheduled before. If nothing of this kind is prepared,
 * %PK_OFFLINE_ERROR_NO_DATA is set.
 *
 * The daemon registers it with systemd, so it can be applied when the system
 * is shut down, see pk_offline_update_get_legacy_trigger(). Only if systemd is
 * too old for that, %PK_OFFLINE_FLAGS_LEGACY_TRIGGER makes the next boot apply
 * it, and without that flag a trigger which was set up earlier is removed again.
 *
 * Warning: this function is synchronous, and may block. Do not use it in GUI
 * applications.
 *
 * Return value: %TRUE for success, else %FALSE and @error set
 *
 * Since: 2.0.0
 **/
gboolean
pk_offline_update_schedule (PkOfflineUpdate *self,
			    PkOfflineKind kind,
			    PkOfflineAction action,
			    PkOfflineFlags flags,
			    GCancellable *cancellable,
			    GError **error)
{
	g_return_val_if_fail (PK_IS_OFFLINE_UPDATE (self), FALSE);
	g_return_val_if_fail (cancellable == NULL || G_IS_CANCELLABLE (cancellable), FALSE);
	g_return_val_if_fail (error == NULL || *error == NULL, FALSE);
	g_return_val_if_fail (pk_offline_kind_to_string (kind) != NULL, FALSE);
	g_return_val_if_fail (action < PK_OFFLINE_ACTION_LAST, FALSE);

	return pk_offline_update_call_sync (self,
					    "Schedule",
					    pk_offline_update_build_schedule (kind, action, flags),
					    flags,
					    cancellable,
					    error);
}

/**
 * pk_offline_update_cancel_async:
 * @self: a #PkOfflineUpdate
 * @flags: bit-or of #PkOfflineFlags
 * @cancellable: (nullable): a #GCancellable or %NULL
 * @callback: the function to run on completion
 * @user_data: the data to pass to @callback
 *
 * Cancels what has been scheduled, and keeps what is prepared. If nothing is
 * scheduled this is a success.
 *
 * Since: 2.0.0
 **/
void
pk_offline_update_cancel_async (PkOfflineUpdate *self,
				PkOfflineFlags flags,
				GCancellable *cancellable,
				GAsyncReadyCallback callback,
				gpointer user_data)
{
	GTask *task;

	g_return_if_fail (PK_IS_OFFLINE_UPDATE (self));
	g_return_if_fail (cancellable == NULL || G_IS_CANCELLABLE (cancellable));

	task = g_task_new (self, cancellable, callback, user_data);
	g_task_set_source_tag (task, pk_offline_update_cancel_async);
	pk_offline_update_call_async (task, "Cancel", NULL, flags);
}

/**
 * pk_offline_update_cancel_finish:
 * @self: a #PkOfflineUpdate
 * @res: the #GAsyncResult
 * @error: A #GError or %NULL
 *
 * Gets the result of pk_offline_update_cancel_async().
 *
 * Return value: %TRUE for success, else %FALSE and @error set
 *
 * Since: 2.0.0
 **/
gboolean
pk_offline_update_cancel_finish (PkOfflineUpdate *self, GAsyncResult *res, GError **error)
{
	g_return_val_if_fail (PK_IS_OFFLINE_UPDATE (self), FALSE);
	g_return_val_if_fail (g_task_is_valid (res, self), FALSE);
	g_return_val_if_fail (g_async_result_is_tagged (res, pk_offline_update_cancel_async),
			      FALSE);
	g_return_val_if_fail (error == NULL || *error == NULL, FALSE);

	return g_task_propagate_boolean (G_TASK (res), error);
}

/**
 * pk_offline_update_cancel:
 * @self: a #PkOfflineUpdate
 * @flags: bit-or of #PkOfflineFlags
 * @cancellable: (nullable): a #GCancellable or %NULL
 * @error: A #GError or %NULL
 *
 * Cancels what has been scheduled, and keeps what is prepared. If nothing is
 * scheduled this is a success.
 *
 * Warning: this function is synchronous, and may block. Do not use it in GUI
 * applications.
 *
 * Return value: %TRUE for success, else %FALSE and @error set
 *
 * Since: 2.0.0
 **/
gboolean
pk_offline_update_cancel (PkOfflineUpdate *self,
			  PkOfflineFlags flags,
			  GCancellable *cancellable,
			  GError **error)
{
	g_return_val_if_fail (PK_IS_OFFLINE_UPDATE (self), FALSE);
	g_return_val_if_fail (cancellable == NULL || G_IS_CANCELLABLE (cancellable), FALSE);
	g_return_val_if_fail (error == NULL || *error == NULL, FALSE);

	return pk_offline_update_call_sync (self, "Cancel", NULL, flags, cancellable, error);
}

/**
 * pk_offline_update_clear_results_async:
 * @self: a #PkOfflineUpdate
 * @flags: bit-or of #PkOfflineFlags
 * @cancellable: (nullable): a #GCancellable or %NULL
 * @callback: the function to run on completion
 * @user_data: the data to pass to @callback
 *
 * Deletes the results of the last offline update. If there are none this is a
 * success.
 *
 * Since: 2.0.0
 **/
void
pk_offline_update_clear_results_async (PkOfflineUpdate *self,
				       PkOfflineFlags flags,
				       GCancellable *cancellable,
				       GAsyncReadyCallback callback,
				       gpointer user_data)
{
	GTask *task;

	g_return_if_fail (PK_IS_OFFLINE_UPDATE (self));
	g_return_if_fail (cancellable == NULL || G_IS_CANCELLABLE (cancellable));

	task = g_task_new (self, cancellable, callback, user_data);
	g_task_set_source_tag (task, pk_offline_update_clear_results_async);
	pk_offline_update_call_async (task, "ClearResults", NULL, flags);
}

/**
 * pk_offline_update_clear_results_finish:
 * @self: a #PkOfflineUpdate
 * @res: the #GAsyncResult
 * @error: A #GError or %NULL
 *
 * Gets the result of pk_offline_update_clear_results_async().
 *
 * Return value: %TRUE for success, else %FALSE and @error set
 *
 * Since: 2.0.0
 **/
gboolean
pk_offline_update_clear_results_finish (PkOfflineUpdate *self, GAsyncResult *res, GError **error)
{
	g_return_val_if_fail (PK_IS_OFFLINE_UPDATE (self), FALSE);
	g_return_val_if_fail (g_task_is_valid (res, self), FALSE);
	g_return_val_if_fail (g_async_result_is_tagged (res, pk_offline_update_clear_results_async),
			      FALSE);
	g_return_val_if_fail (error == NULL || *error == NULL, FALSE);

	return g_task_propagate_boolean (G_TASK (res), error);
}

/**
 * pk_offline_update_clear_results:
 * @self: a #PkOfflineUpdate
 * @flags: bit-or of #PkOfflineFlags
 * @cancellable: (nullable): a #GCancellable or %NULL
 * @error: A #GError or %NULL
 *
 * Deletes the results of the last offline update. If there are none this is a
 * success.
 *
 * Warning: this function is synchronous, and may block. Do not use it in GUI
 * applications.
 *
 * Return value: %TRUE for success, else %FALSE and @error set
 *
 * Since: 2.0.0
 **/
gboolean
pk_offline_update_clear_results (PkOfflineUpdate *self,
				 PkOfflineFlags flags,
				 GCancellable *cancellable,
				 GError **error)
{
	g_return_val_if_fail (PK_IS_OFFLINE_UPDATE (self), FALSE);
	g_return_val_if_fail (cancellable == NULL || G_IS_CANCELLABLE (cancellable), FALSE);
	g_return_val_if_fail (error == NULL || *error == NULL, FALSE);

	return pk_offline_update_call_sync (self, "ClearResults", NULL, flags, cancellable, error);
}

/**
 * pk_offline_update_get_prepared_ids:
 * @self: a #PkOfflineUpdate
 *
 * Gets the packages of the update that is ready to be scheduled.
 *
 * Return value: (transfer none) (nullable) (array zero-terminated=1): the package IDs, or %NULL if no update
 *   is prepared
 *
 * Since: 2.0.0
 **/
const gchar *const *
pk_offline_update_get_prepared_ids (PkOfflineUpdate *self)
{
	g_return_val_if_fail (PK_IS_OFFLINE_UPDATE (self), NULL);
	return (const gchar *const *) self->prepared_ids;
}

/**
 * pk_offline_update_get_prepared_upgrade_id:
 * @self: a #PkOfflineUpdate
 *
 * Gets the system upgrade that is ready to be scheduled.
 *
 * Return value: (transfer none) (nullable): the ID it was passed to
 *   pk_client_upgrade_system_async() with, or %NULL if no system upgrade is prepared
 *
 * Since: 2.0.0
 **/
const gchar *
pk_offline_update_get_prepared_upgrade_id (PkOfflineUpdate *self)
{
	g_return_val_if_fail (PK_IS_OFFLINE_UPDATE (self), NULL);
	return self->prepared_upgrade_id;
}

/**
 * pk_offline_update_get_scheduled_kind:
 * @self: a #PkOfflineUpdate
 *
 * Gets what is scheduled to be applied offline.
 *
 * Return value: a #PkOfflineKind, %PK_OFFLINE_KIND_UNKNOWN if nothing is scheduled
 *
 * Since: 2.0.0
 **/
PkOfflineKind
pk_offline_update_get_scheduled_kind (PkOfflineUpdate *self)
{
	g_return_val_if_fail (PK_IS_OFFLINE_UPDATE (self), PK_OFFLINE_KIND_UNKNOWN);
	return self->scheduled_kind;
}

/**
 * pk_offline_update_get_legacy_trigger:
 * @self: a #PkOfflineUpdate
 *
 * Gets whether the next boot applies what is scheduled.
 *
 * If something is scheduled and this is %FALSE, look at the
 * `OfflineUpdatePending` property of logind: if an update is registered there,
 * it is applied if the system is shut down or rebooted with the
 * `SD_LOGIND_APPLY_OFFLINE_UPDATE` flag, see systemd.offline-updates(7).
 *
 * Return value: %TRUE if it does
 *
 * Since: 2.0.0
 **/
gboolean
pk_offline_update_get_legacy_trigger (PkOfflineUpdate *self)
{
	g_return_val_if_fail (PK_IS_OFFLINE_UPDATE (self), FALSE);
	return self->legacy_trigger;
}

/**
 * pk_offline_update_get_allow_untrusted:
 * @self: a #PkOfflineUpdate
 *
 * Gets whether what is scheduled may install packages that are not trusted. If
 * not, an untrusted package makes the offline update fail.
 *
 * Return value: %TRUE if it was scheduled with %PK_OFFLINE_FLAGS_ALLOW_UNTRUSTED
 *
 * Since: 2.0.0
 **/
gboolean
pk_offline_update_get_allow_untrusted (PkOfflineUpdate *self)
{
	g_return_val_if_fail (PK_IS_OFFLINE_UPDATE (self), FALSE);
	return self->allow_untrusted;
}

/**
 * pk_offline_update_get_action:
 * @self: a #PkOfflineUpdate
 *
 * Gets what happens once the update has been applied.
 *
 * Return value: a #PkOfflineAction, %PK_OFFLINE_ACTION_UNKNOWN if the next boot does not
 *   apply anything
 *
 * Since: 2.0.0
 **/
PkOfflineAction
pk_offline_update_get_action (PkOfflineUpdate *self)
{
	g_return_val_if_fail (PK_IS_OFFLINE_UPDATE (self), PK_OFFLINE_ACTION_UNKNOWN);
	return self->action;
}

/**
 * pk_offline_update_get_results:
 * @self: a #PkOfflineUpdate
 *
 * Gets the results of the last offline update. Their role tells whether this was
 * an update or a system upgrade.
 *
 * Return value: (transfer none) (nullable): the results, or %NULL if there are none
 *
 * Since: 2.0.0
 **/
PkResults *
pk_offline_update_get_results (PkOfflineUpdate *self)
{
	g_return_val_if_fail (PK_IS_OFFLINE_UPDATE (self), NULL);
	return self->results;
}

/**
 * pk_offline_update_get_results_time:
 * @self: a #PkOfflineUpdate
 *
 * Gets when the last offline update has finished.
 *
 * Return value: a unix timestamp, or 0 if there are no results
 *
 * Since: 2.0.0
 **/
guint64
pk_offline_update_get_results_time (PkOfflineUpdate *self)
{
	g_return_val_if_fail (PK_IS_OFFLINE_UPDATE (self), 0);
	return self->results_time;
}

static void
pk_offline_update_get_property (GObject *object, guint prop_id, GValue *value, GParamSpec *pspec)
{
	PkOfflineUpdate *self = PK_OFFLINE_UPDATE (object);

	switch (prop_id) {
	case PROP_PREPARED_IDS:
		g_value_set_boxed (value, self->prepared_ids);
		break;
	case PROP_PREPARED_UPGRADE_ID:
		g_value_set_string (value, self->prepared_upgrade_id);
		break;
	case PROP_SCHEDULED_KIND:
		g_value_set_enum (value, self->scheduled_kind);
		break;
	case PROP_LEGACY_TRIGGER:
		g_value_set_boolean (value, self->legacy_trigger);
		break;
	case PROP_ALLOW_UNTRUSTED:
		g_value_set_boolean (value, self->allow_untrusted);
		break;
	case PROP_ACTION:
		g_value_set_enum (value, self->action);
		break;
	case PROP_RESULTS:
		g_value_set_object (value, self->results);
		break;
	case PROP_RESULTS_TIME:
		g_value_set_uint64 (value, self->results_time);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
		break;
	}
}

static void
pk_offline_update_finalize (GObject *object)
{
	PkOfflineUpdate *self = PK_OFFLINE_UPDATE (object);

	if (self->subscription_id != 0)
		g_dbus_connection_signal_unsubscribe (self->connection, self->subscription_id);
	g_clear_object (&self->connection);
	g_strfreev (self->prepared_ids);
	g_free (self->prepared_upgrade_id);
	g_clear_object (&self->results);
	g_clear_pointer (&self->results_value, g_variant_unref);

	G_OBJECT_CLASS (pk_offline_update_parent_class)->finalize (object);
}

static void
pk_offline_update_class_init (PkOfflineUpdateClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);
	const GParamFlags flags = G_PARAM_READABLE | G_PARAM_STATIC_STRINGS |
				  G_PARAM_EXPLICIT_NOTIFY;

	object_class->get_property = pk_offline_update_get_property;
	object_class->finalize = pk_offline_update_finalize;

	/**
	 * PkOfflineUpdate:prepared-ids:
	 *
	 * The package IDs of the prepared update, or %NULL.
	 *
	 * Since: 2.0.0
	 */
	obj_properties[PROP_PREPARED_IDS] = g_param_spec_boxed ("prepared-ids",
								NULL,
								NULL,
								G_TYPE_STRV,
								flags);

	/**
	 * PkOfflineUpdate:prepared-upgrade-id:
	 *
	 * The ID of the prepared system upgrade, or %NULL.
	 *
	 * Since: 2.0.0
	 */
	obj_properties[PROP_PREPARED_UPGRADE_ID] = g_param_spec_string ("prepared-upgrade-id",
									NULL,
									NULL,
									NULL,
									flags);

	/**
	 * PkOfflineUpdate:scheduled-kind:
	 *
	 * What is scheduled to be applied offline.
	 *
	 * Since: 2.0.0
	 */
	obj_properties[PROP_SCHEDULED_KIND] = g_param_spec_enum ("scheduled-kind",
								 NULL,
								 NULL,
								 PK_TYPE_OFFLINE_KIND,
								 PK_OFFLINE_KIND_UNKNOWN,
								 flags);

	/**
	 * PkOfflineUpdate:legacy-trigger:
	 *
	 * Whether the next boot applies what is scheduled.
	 *
	 * Since: 2.0.0
	 */
	obj_properties[PROP_LEGACY_TRIGGER] = g_param_spec_boolean ("legacy-trigger",
								    NULL,
								    NULL,
								    FALSE,
								    flags);

	/**
	 * PkOfflineUpdate:allow-untrusted:
	 *
	 * Whether what is scheduled may install packages that are not trusted.
	 *
	 * Since: 2.0.0
	 */
	obj_properties[PROP_ALLOW_UNTRUSTED] = g_param_spec_boolean ("allow-untrusted",
								     NULL,
								     NULL,
								     FALSE,
								     flags);

	/**
	 * PkOfflineUpdate:action:
	 *
	 * What happens once the update has been applied.
	 *
	 * Since: 2.0.0
	 */
	obj_properties[PROP_ACTION] = g_param_spec_enum ("action",
							 NULL,
							 NULL,
							 PK_TYPE_OFFLINE_ACTION,
							 PK_OFFLINE_ACTION_UNKNOWN,
							 flags);

	/**
	 * PkOfflineUpdate:results:
	 *
	 * The results of the last offline update, or %NULL.
	 *
	 * Since: 2.0.0
	 */
	obj_properties[PROP_RESULTS] = g_param_spec_object ("results",
							    NULL,
							    NULL,
							    PK_TYPE_RESULTS,
							    flags);

	/**
	 * PkOfflineUpdate:results-time:
	 *
	 * When the last offline update has finished, as a unix timestamp.
	 *
	 * Since: 2.0.0
	 */
	obj_properties[PROP_RESULTS_TIME] = g_param_spec_uint64 ("results-time",
								 NULL,
								 NULL,
								 0,
								 G_MAXUINT64,
								 0,
								 flags);

	g_object_class_install_properties (object_class, PROP_LAST, obj_properties);
}

static void
pk_offline_update_init (PkOfflineUpdate *self)
{}

/**
 * pk_offline_update_new:
 *
 * Creates a new object to work with offline updates. It knows nothing until
 * pk_offline_update_get_properties_async() was called.
 *
 * Return value: (transfer full): a new #PkOfflineUpdate
 *
 * Since: 2.0.0
 **/
PkOfflineUpdate *
pk_offline_update_new (void)
{
	return g_object_new (PK_TYPE_OFFLINE_UPDATE, NULL);
}
