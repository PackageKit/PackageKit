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

#ifndef __PK_SIGNING_KEY_REQUIRED_H
#define __PK_SIGNING_KEY_REQUIRED_H

#include <glib-object.h>

#include "pk-source.h"

G_BEGIN_DECLS

#define PK_TYPE_SIGNING_KEY_REQUIRED (pk_signing_key_required_get_type ())
#define PK_SIGNING_KEY_REQUIRED(o) \
	(G_TYPE_CHECK_INSTANCE_CAST ((o), PK_TYPE_SIGNING_KEY_REQUIRED, PkSigningKeyRequired))
#define PK_SIGNING_KEY_REQUIRED_CLASS(k) \
	(G_TYPE_CHECK_CLASS_CAST((k), PK_TYPE_SIGNING_KEY_REQUIRED, PkSigningKeyRequiredClass))
#define PK_IS_SIGNING_KEY_REQUIRED(o) \
	(G_TYPE_CHECK_INSTANCE_TYPE ((o), PK_TYPE_SIGNING_KEY_REQUIRED))
#define PK_IS_SIGNING_KEY_REQUIRED_CLASS(k) \
	(G_TYPE_CHECK_CLASS_TYPE ((k), PK_TYPE_SIGNING_KEY_REQUIRED))
#define PK_SIGNING_KEY_REQUIRED_GET_CLASS(o) \
	(G_TYPE_INSTANCE_GET_CLASS ((o), PK_TYPE_SIGNING_KEY_REQUIRED, PkSigningKeyRequiredClass))

typedef struct _PkSigningKeyRequiredPrivate PkSigningKeyRequiredPrivate;
typedef struct _PkSigningKeyRequired	    PkSigningKeyRequired;
typedef struct _PkSigningKeyRequiredClass   PkSigningKeyRequiredClass;

#ifdef G_DEFINE_AUTOPTR_CLEANUP_FUNC
G_DEFINE_AUTOPTR_CLEANUP_FUNC(PkSigningKeyRequired, g_object_unref)
#endif

struct _PkSigningKeyRequired
{
	PkSource		     parent;
	PkSigningKeyRequiredPrivate *priv;
};

struct _PkSigningKeyRequiredClass
{
	PkSourceClass parent_class;
	/* padding for future expansion */
	void (*_pk_reserved1) (void);
	void (*_pk_reserved2) (void);
	void (*_pk_reserved3) (void);
	void (*_pk_reserved4) (void);
	void (*_pk_reserved5) (void);
};

GType		      pk_signing_key_required_get_type (void);
PkSigningKeyRequired *pk_signing_key_required_new (void);

G_END_DECLS

#endif /* __PK_SIGNING_KEY_REQUIRED_H */
