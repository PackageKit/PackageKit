/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 *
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

#ifndef __PK_REPO_FILE_PRIVATE_H
#define __PK_REPO_FILE_PRIVATE_H

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * PK_REPO_FILE_MAX_SIZE:
 *
 * The largest repository file, in bytes, is permitted.
 */
#define PK_REPO_FILE_MAX_SIZE (256 * 1024)

/**
 * PK_REPO_FILE_FORMAT_VERSION:
 *
 * The newest major version of the repository file format that is understood.
 */
#define PK_REPO_FILE_FORMAT_VERSION 1

#define PK_REPO_FILE_ERROR (pk_repo_file_error_quark ())

/**
 * PkRepoFileError:
 * @PK_REPO_FILE_ERROR_INVALID: the data is not a valid repository file
 * @PK_REPO_FILE_ERROR_TOO_NEW: the file uses a newer major format version
 * @PK_REPO_FILE_ERROR_NOT_SUPPORTED: the file has no section for the running system
 *
 * The reasons for which a repository file can not be used.
 */
typedef enum {
	PK_REPO_FILE_ERROR_INVALID,
	PK_REPO_FILE_ERROR_TOO_NEW,
	PK_REPO_FILE_ERROR_NOT_SUPPORTED,
	/*< private >*/
	PK_REPO_FILE_ERROR_LAST
} PkRepoFileError;

#define PK_TYPE_REPO_FILE (pk_repo_file_get_type ())
G_DECLARE_FINAL_TYPE (PkRepoFile, pk_repo_file, PK, REPO_FILE, GObject)

#define PK_TYPE_REPO_FILE_KEY (pk_repo_file_key_get_type ())
G_DECLARE_FINAL_TYPE (PkRepoFileKey, pk_repo_file_key, PK, REPO_FILE_KEY, GObject)

#define PK_TYPE_REPO_FILE_PLAN (pk_repo_file_plan_get_type ())
G_DECLARE_FINAL_TYPE (PkRepoFilePlan, pk_repo_file_plan, PK, REPO_FILE_PLAN, GObject)

GQuark		    pk_repo_file_error_quark (void);

PkRepoFile	   *pk_repo_file_new (void);
gboolean	    pk_repo_file_parse (PkRepoFile  *file,
					const gchar *data,
					gssize	     len,
					GError	   **error);

gboolean	    pk_repo_file_has_info (PkRepoFile *file);
const gchar	   *pk_repo_file_get_id (PkRepoFile *file);
const gchar	   *pk_repo_file_get_name (PkRepoFile *file);
const gchar	   *pk_repo_file_get_vendor (PkRepoFile *file);
const gchar	   *pk_repo_file_get_homepage (PkRepoFile *file);
const gchar	   *pk_repo_file_get_help_url (PkRepoFile *file);
const gchar *const *pk_repo_file_get_suggested_packages (PkRepoFile *file);
gchar		  **pk_repo_file_get_selectors (PkRepoFile *file);
gchar		   *pk_repo_file_to_json (PkRepoFile *file);

PkRepoFilePlan	   *pk_repo_file_resolve (PkRepoFile  *file,
					  const gchar *backend,
					  GHashTable  *os_release,
					  GError     **error);

const gchar	   *pk_repo_file_plan_get_selector (PkRepoFilePlan *plan);
const gchar	   *pk_repo_file_plan_get_url (PkRepoFilePlan *plan);
const gchar	   *pk_repo_file_plan_get_url_host (PkRepoFilePlan *plan);
GPtrArray	   *pk_repo_file_plan_get_keys (PkRepoFilePlan *plan);
GVariant	   *pk_repo_file_plan_get_extra (PkRepoFilePlan *plan);

const gchar	   *pk_repo_file_key_get_name (PkRepoFileKey *key);
const gchar	   *pk_repo_file_key_get_kind (PkRepoFileKey *key);
const gchar	   *pk_repo_file_key_get_data (PkRepoFileKey *key);
const gchar	   *pk_repo_file_key_get_checksum (PkRepoFileKey *key);
const gchar	   *pk_repo_file_key_get_fingerprint (PkRepoFileKey *key);

gboolean	    pk_repo_file_id_is_valid (const gchar *id);
const gchar	   *pk_repo_file_backend_canonical_name (const gchar *backend);

G_END_DECLS

#endif /* __PK_REPO_FILE_PRIVATE_H */
