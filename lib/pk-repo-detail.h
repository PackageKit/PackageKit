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

#ifndef __PK_REPO_DETAIL_H
#define __PK_REPO_DETAIL_H

#include <glib-object.h>

#include "pk-source.h"

G_BEGIN_DECLS

#define PK_TYPE_REPO_DETAIL (pk_repo_detail_get_type ())
#define PK_REPO_DETAIL(o)   (G_TYPE_CHECK_INSTANCE_CAST ((o), PK_TYPE_REPO_DETAIL, PkRepoDetail))
#define PK_REPO_DETAIL_CLASS(k)	   (G_TYPE_CHECK_CLASS_CAST((k), PK_TYPE_REPO_DETAIL, PkRepoDetailClass))
#define PK_IS_REPO_DETAIL(o)	   (G_TYPE_CHECK_INSTANCE_TYPE ((o), PK_TYPE_REPO_DETAIL))
#define PK_IS_REPO_DETAIL_CLASS(k) (G_TYPE_CHECK_CLASS_TYPE ((k), PK_TYPE_REPO_DETAIL))
#define PK_REPO_DETAIL_GET_CLASS(o) \
	(G_TYPE_INSTANCE_GET_CLASS ((o), PK_TYPE_REPO_DETAIL, PkRepoDetailClass))

typedef struct _PkRepoDetailPrivate PkRepoDetailPrivate;
typedef struct _PkRepoDetail	    PkRepoDetail;
typedef struct _PkRepoDetailClass   PkRepoDetailClass;

#ifdef G_DEFINE_AUTOPTR_CLEANUP_FUNC
G_DEFINE_AUTOPTR_CLEANUP_FUNC(PkRepoDetail, g_object_unref)
#endif

struct _PkRepoDetail
{
	PkSource	     parent;
	PkRepoDetailPrivate *priv;
};

struct _PkRepoDetailClass
{
	PkSourceClass parent_class;
	/* padding for future expansion */
	void (*_pk_reserved1) (void);
	void (*_pk_reserved2) (void);
	void (*_pk_reserved3) (void);
	void (*_pk_reserved4) (void);
	void (*_pk_reserved5) (void);
};

GType		    pk_repo_detail_get_type (void);
PkRepoDetail	   *pk_repo_detail_new (void);

const gchar	   *pk_repo_detail_get_id (PkRepoDetail *repo_detail);
const gchar	   *pk_repo_detail_get_name (PkRepoDetail *repo_detail);
gboolean	    pk_repo_detail_get_enabled (PkRepoDetail *repo_detail);
const gchar	   *pk_repo_detail_get_vendor (PkRepoDetail *repo_detail);
const gchar	   *pk_repo_detail_get_homepage (PkRepoDetail *repo_detail);
const gchar	   *pk_repo_detail_get_help_url (PkRepoDetail *repo_detail);
const gchar	   *pk_repo_detail_get_url (PkRepoDetail *repo_detail);
const gchar	   *pk_repo_detail_get_url_host (PkRepoDetail *repo_detail);
const gchar *const *pk_repo_detail_get_suggested_packages (PkRepoDetail *repo_detail);
const gchar *const *pk_repo_detail_get_key_fingerprints (PkRepoDetail *repo_detail);
const gchar *const *pk_repo_detail_get_key_checksums (PkRepoDetail *repo_detail);

G_END_DECLS

#endif /* __PK_REPO_DETAIL_H */
