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

#ifndef __PK_ENGINE_H
#define __PK_ENGINE_H

#include <glib-object.h>
#include <pk-common.h>

G_BEGIN_DECLS

#define PK_TYPE_ENGINE (pk_engine_get_type ())
G_DECLARE_FINAL_TYPE (PkEngine, pk_engine, PK, ENGINE, GObject)

#define PK_ENGINE_ERROR (pk_engine_error_quark ())

/**
 * PkEngineError:
 * @PK_ENGINE_ERROR_DENIED: the caller is not authorized, or the authorization could not be checked
 * @PK_ENGINE_ERROR_INVALID_STATE: the request can not be carried out in the current state
 * @PK_ENGINE_ERROR_NOT_SUPPORTED: the request, or a value passed with it, is not supported
 * @PK_ENGINE_ERROR_CANNOT_SET_PROXY: the proxy settings were invalid or could not be stored
 * @PK_ENGINE_ERROR_CANNOT_CREATE_TRANSACTION: no new transaction could be created
 * @PK_ENGINE_ERROR_NO_DATA: there is nothing to return, e.g. no offline update results
 *
 * The errors of the main and the offline interface. They are sent over D-Bus
 * as `org.freedesktop.packagekit1.Error.<Name>`, so they are part of the API:
 * values can be added, but the names must not change.
 */
typedef enum {
	PK_ENGINE_ERROR_DENIED,
	PK_ENGINE_ERROR_INVALID_STATE,
	PK_ENGINE_ERROR_NOT_SUPPORTED,
	PK_ENGINE_ERROR_CANNOT_SET_PROXY,
	PK_ENGINE_ERROR_CANNOT_CREATE_TRANSACTION,
	PK_ENGINE_ERROR_NO_DATA,
	PK_ENGINE_ERROR_LAST
} PkEngineError;

GQuark	  pk_engine_error_quark (void);
PkEngine *pk_engine_new (GKeyFile *conf);

guint	  pk_engine_get_seconds_idle (PkEngine *engine);
gboolean  pk_engine_load_backend (PkEngine *engine,
				  GError  **error);

#endif /* __PK_ENGINE_H */
