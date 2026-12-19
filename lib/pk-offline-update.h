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

#if !defined(__PACKAGEKIT_H_INSIDE__) && !defined(PK_COMPILATION)
#error "Only <packagekit/packagekit.h> can be included directly."
#endif

#ifndef __PK_OFFLINE_UPDATE_H
#define __PK_OFFLINE_UPDATE_H

#include <glib-object.h>
#include <gio/gio.h>

#include "pk-results.h"

G_BEGIN_DECLS

#define PK_TYPE_OFFLINE_UPDATE (pk_offline_update_get_type ())
G_DECLARE_FINAL_TYPE (PkOfflineUpdate, pk_offline_update, PK, OFFLINE_UPDATE, GObject)

#define PK_OFFLINE_ERROR (pk_offline_error_quark ())

/**
 * PkOfflineKind:
 * @PK_OFFLINE_KIND_UNKNOWN:	Unknown, or nothing at all
 * @PK_OFFLINE_KIND_UPDATE:	An update of the installed packages
 * @PK_OFFLINE_KIND_UPGRADE:	An upgrade to a new release of the operating system
 *
 * What is applied offline.
 *
 * Since: 2.0.0
 */
typedef enum {
	PK_OFFLINE_KIND_UNKNOWN,
	PK_OFFLINE_KIND_UPDATE,
	PK_OFFLINE_KIND_UPGRADE,
	/*< private >*/
	PK_OFFLINE_KIND_LAST
} PkOfflineKind;

/**
 * PkOfflineAction:
 * @PK_OFFLINE_ACTION_UNKNOWN:		Unknown, or no action at all
 * @PK_OFFLINE_ACTION_REBOOT:		Reboot
 * @PK_OFFLINE_ACTION_POWER_OFF:	Power-off
 *
 * Actions that can be taken after an offline operation.
 */
typedef enum {
	PK_OFFLINE_ACTION_UNKNOWN,
	PK_OFFLINE_ACTION_REBOOT,
	PK_OFFLINE_ACTION_POWER_OFF,
	/*< private >*/
	PK_OFFLINE_ACTION_LAST
} PkOfflineAction;

/**
 * PkOfflineError:
 * @PK_OFFLINE_ERROR_FAILED:		No specific reason
 * @PK_OFFLINE_ERROR_INVALID_VALUE:	An invalid value was specified
 * @PK_OFFLINE_ERROR_NO_DATA:		No data was available
 * @PK_OFFLINE_ERROR_DENIED:		The user is not authorized to do this (Since: 2.0.0)
 *
 * Errors that can be thrown
 */
typedef enum {
	PK_OFFLINE_ERROR_FAILED,
	PK_OFFLINE_ERROR_INVALID_VALUE,
	PK_OFFLINE_ERROR_NO_DATA,
	PK_OFFLINE_ERROR_DENIED,
	/*< private >*/
	PK_OFFLINE_ERROR_LAST
} PkOfflineError;

/**
 * PkOfflineFlags:
 * @PK_OFFLINE_FLAGS_NONE:		No specific flag
 * @PK_OFFLINE_FLAGS_INTERACTIVE:	Run the action in an interactive mode, allowing polkit authentication dialogs
 * @PK_OFFLINE_FLAGS_LEGACY_TRIGGER:	Make the next boot apply what is scheduled, if systemd is too old to
 *					apply registered updates on shutdown. Only used for scheduling (Since: 2.0.0)
 * @PK_OFFLINE_FLAGS_ALLOW_UNTRUSTED:	Let the offline update install packages that are not trusted, which
 *					needs additional authorization. Only used for scheduling (Since: 2.0.0)
 *
 * Flags to be used for the method invocations.
 *
 * Since: 1.2.5
 */
typedef enum {
	PK_OFFLINE_FLAGS_NONE		 = 0,
	PK_OFFLINE_FLAGS_INTERACTIVE	 = 1 << 0,
	PK_OFFLINE_FLAGS_LEGACY_TRIGGER	 = 1 << 1,
	PK_OFFLINE_FLAGS_ALLOW_UNTRUSTED = 1 << 2
} PkOfflineFlags;

GQuark		    pk_offline_error_quark (void);
const gchar	   *pk_offline_kind_to_string (PkOfflineKind kind);
PkOfflineKind	    pk_offline_kind_from_string (const gchar *kind);
const gchar	   *pk_offline_action_to_string (PkOfflineAction action);
PkOfflineAction	    pk_offline_action_from_string (const gchar *action);

PkOfflineUpdate	   *pk_offline_update_new (void);

const gchar *const *pk_offline_update_get_prepared_ids (PkOfflineUpdate *self);
const gchar	   *pk_offline_update_get_prepared_upgrade_id (PkOfflineUpdate *self);
PkOfflineKind	    pk_offline_update_get_scheduled_kind (PkOfflineUpdate *self);
gboolean	    pk_offline_update_get_legacy_trigger (PkOfflineUpdate *self);
gboolean	    pk_offline_update_get_allow_untrusted (PkOfflineUpdate *self);
PkOfflineAction	    pk_offline_update_get_action (PkOfflineUpdate *self);
PkResults	   *pk_offline_update_get_results (PkOfflineUpdate *self);
guint64		    pk_offline_update_get_results_time (PkOfflineUpdate *self);

void		    pk_offline_update_get_properties_async (PkOfflineUpdate    *self,
							    GCancellable       *cancellable,
							    GAsyncReadyCallback callback,
							    gpointer		user_data);
gboolean	    pk_offline_update_get_properties_finish (PkOfflineUpdate *self,
							     GAsyncResult    *res,
							     GError	    **error);
gboolean	    pk_offline_update_get_properties (PkOfflineUpdate *self,
						      GCancellable    *cancellable,
						      GError	     **error);

void		    pk_offline_update_schedule_async (PkOfflineUpdate	 *self,
						      PkOfflineKind	  kind,
						      PkOfflineAction	  action,
						      PkOfflineFlags	  flags,
						      GCancellable	 *cancellable,
						      GAsyncReadyCallback callback,
						      gpointer		  user_data);
gboolean	    pk_offline_update_schedule_finish (PkOfflineUpdate *self,
						       GAsyncResult    *res,
						       GError	      **error);
gboolean	    pk_offline_update_schedule (PkOfflineUpdate *self,
						PkOfflineKind	 kind,
						PkOfflineAction	 action,
						PkOfflineFlags	 flags,
						GCancellable	*cancellable,
						GError	       **error);

void		    pk_offline_update_cancel_async (PkOfflineUpdate    *self,
						    PkOfflineFlags	flags,
						    GCancellable       *cancellable,
						    GAsyncReadyCallback callback,
						    gpointer		user_data);
gboolean	    pk_offline_update_cancel_finish (PkOfflineUpdate *self,
						     GAsyncResult    *res,
						     GError	    **error);
gboolean	    pk_offline_update_cancel (PkOfflineUpdate *self,
					      PkOfflineFlags   flags,
					      GCancellable    *cancellable,
					      GError	     **error);

void		    pk_offline_update_clear_results_async (PkOfflineUpdate    *self,
							   PkOfflineFlags      flags,
							   GCancellable	      *cancellable,
							   GAsyncReadyCallback callback,
							   gpointer	       user_data);
gboolean	    pk_offline_update_clear_results_finish (PkOfflineUpdate *self,
							    GAsyncResult    *res,
							    GError	   **error);
gboolean	    pk_offline_update_clear_results (PkOfflineUpdate *self,
						     PkOfflineFlags   flags,
						     GCancellable    *cancellable,
						     GError	    **error);

G_END_DECLS

#endif /* __PK_OFFLINE_UPDATE_H */
