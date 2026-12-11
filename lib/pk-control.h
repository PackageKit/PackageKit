/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 *
 * Copyright (C) 2009 Richard Hughes <richard@hughsie.com>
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

#ifndef __PK_CONTROL_H
#define __PK_CONTROL_H

#include <glib-object.h>
#include <gio/gio.h>

#include "pk-enum.h"

G_BEGIN_DECLS

#define PK_TYPE_CONTROL		(pk_control_get_type ())
#define PK_CONTROL(o)		(G_TYPE_CHECK_INSTANCE_CAST ((o), PK_TYPE_CONTROL, PkControl))
#define PK_CONTROL_CLASS(k)	(G_TYPE_CHECK_CLASS_CAST((k), PK_TYPE_CONTROL, PkControlClass))
#define PK_IS_CONTROL(o)	(G_TYPE_CHECK_INSTANCE_TYPE ((o), PK_TYPE_CONTROL))
#define PK_IS_CONTROL_CLASS(k)	(G_TYPE_CHECK_CLASS_TYPE ((k), PK_TYPE_CONTROL))
#define PK_CONTROL_GET_CLASS(o) (G_TYPE_INSTANCE_GET_CLASS ((o), PK_TYPE_CONTROL, PkControlClass))
#define PK_CONTROL_ERROR	(pk_control_error_quark ())

typedef struct _PkControlPrivate PkControlPrivate;
typedef struct _PkControl	 PkControl;
typedef struct _PkControlClass	 PkControlClass;

#ifdef G_DEFINE_AUTOPTR_CLEANUP_FUNC
G_DEFINE_AUTOPTR_CLEANUP_FUNC(PkControl, g_object_unref)
#endif

/**
 * PkControlError:
 * @PK_CONTROL_ERROR_FAILED: the transaction failed for an unknown reason
 * @PK_CONTROL_ERROR_CANNOT_START_DAEMON: the PackageKit daemon failed to start
 *
 * Errors that can be thrown
 */
typedef enum {
	PK_CONTROL_ERROR_FAILED,
	PK_CONTROL_ERROR_CANNOT_START_DAEMON
} PkControlError;

/**
 * PkControlFlags:
 * @PK_CONTROL_FLAGS_NONE: No specific flag
 * @PK_CONTROL_FLAGS_INTERACTIVE: Allow polkit to ask the user for authentication
 *
 * Flags for #PkControl methods.
 *
 * Since: 2.0.0
 */
typedef enum {
	PK_CONTROL_FLAGS_NONE	     = 0,
	PK_CONTROL_FLAGS_INTERACTIVE = 1 << 0
} PkControlFlags;

struct _PkControl
{
	GObject		  parent;
	PkControlPrivate *priv;
};

struct _PkControlClass
{
	GObjectClass parent_class;

	/* signals */
	void (*transaction_list_changed) (PkControl *control,
					  gchar	   **transaction_ids);
	void (*updates_changed) (PkControl *control);
	void (*repo_list_changed) (PkControl *control);
	void (*daemon_restarting) (PkControl *control);
	void (*locked) (PkControl *control,
			gboolean   is_locked);
	void (*connection_changed) (PkControl *control,
				    gboolean   connected);
	void (*installed_changed) (PkControl *control);
	/* padding for future expansion */
	void (*_pk_reserved1) (void);
	void (*_pk_reserved2) (void);
	void (*_pk_reserved3) (void);
	void (*_pk_reserved4) (void);
};

GQuark		pk_control_error_quark (void);
GType		pk_control_get_type (void);
PkControl      *pk_control_new (void);

void		pk_control_get_tid_async (PkControl	     *control,
					  GVariant	     *hints,
					  GCancellable	     *cancellable,
					  GAsyncReadyCallback callback,
					  gpointer	      user_data);
gchar	       *pk_control_get_tid_finish (PkControl	*control,
					   GAsyncResult *res,
					   GError      **error);
void		pk_control_daemon_yield_async (PkControl	  *control,
					       PkControlFlags	   flags,
					       GCancellable	  *cancellable,
					       GAsyncReadyCallback callback,
					       gpointer		   user_data);
gboolean	pk_control_daemon_yield_finish (PkControl    *control,
						GAsyncResult *res,
						GError	    **error);
void		pk_control_get_daemon_state_async (PkControl	      *control,
						   GCancellable	      *cancellable,
						   GAsyncReadyCallback callback,
						   gpointer	       user_data);
gchar	       *pk_control_get_daemon_state_finish (PkControl	 *control,
						    GAsyncResult *res,
						    GError	**error);
void		pk_control_set_proxy_async (PkControl	       *control,
					    const gchar	       *proxy_http,
					    const gchar	       *proxy_ftp,
					    GCancellable       *cancellable,
					    GAsyncReadyCallback callback,
					    gpointer		user_data);
void		pk_control_set_proxy2_async (PkControl		*control,
					     const gchar	*proxy_http,
					     const gchar	*proxy_https,
					     const gchar	*proxy_ftp,
					     const gchar	*proxy_socks,
					     const gchar	*no_proxy,
					     const gchar	*pac,
					     GCancellable	*cancellable,
					     GAsyncReadyCallback callback,
					     gpointer		 user_data);
gboolean	pk_control_set_proxy_finish (PkControl	  *control,
					     GAsyncResult *res,
					     GError	 **error);
void		pk_control_get_time_since_action_async (PkControl	   *control,
							PkRoleEnum	    role,
							GCancellable	   *cancellable,
							GAsyncReadyCallback callback,
							gpointer	    user_data);
guint		pk_control_get_time_since_action_finish (PkControl    *control,
							 GAsyncResult *res,
							 GError	     **error);
void		pk_control_get_transaction_list_async (PkControl	  *control,
						       GCancellable	  *cancellable,
						       GAsyncReadyCallback callback,
						       gpointer		   user_data);
gchar	      **pk_control_get_transaction_list_finish (PkControl    *control,
							GAsyncResult *res,
							GError	    **error);
void		pk_control_can_authorize_async (PkControl	   *control,
						const gchar	   *action_id,
						GCancellable	   *cancellable,
						GAsyncReadyCallback callback,
						gpointer	    user_data);
PkAuthorizeEnum pk_control_can_authorize_finish (PkControl    *control,
						 GAsyncResult *res,
						 GError	     **error);
void		pk_control_get_properties_async (PkControl	    *control,
						 GCancellable	    *cancellable,
						 GAsyncReadyCallback callback,
						 gpointer	     user_data);
gboolean	pk_control_get_properties_finish (PkControl    *control,
						  GAsyncResult *res,
						  GError      **error);

G_END_DECLS

#endif /* __PK_CONTROL_H */
