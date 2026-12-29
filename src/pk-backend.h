/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 *
 * Copyright (C) 2007-2014 Richard Hughes <richard@hughsie.com>
 * Copyright (C) 2016-2026 Matthias Klumpp <matthias@tenstral.net>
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

#ifndef __PK_BACKEND_H
#define __PK_BACKEND_H

#include <glib.h>
#include <glib-object.h>
#include <gmodule.h>

/* these include the includes the backends should be using */
#include <pk-enum.h>
#include <pk-common.h>
#include <pk-bitfield.h>
#include <pk-package.h>
#include <pk-package-id.h>
#include <pk-package-ids.h>
#include <pk-bitfield.h>
#include <pk-update-detail.h>
#include <pk-system-upgrade.h>
#include <pk-files.h>
#include <pk-offline-update.h>

#include "pk-backend.h"
#include "pk-backend-job.h"

G_BEGIN_DECLS

#define PK_TYPE_BACKEND (pk_backend_get_type ())
G_DECLARE_FINAL_TYPE (PkBackend, pk_backend, PK, BACKEND, GObject)

/**
 * PK_BACKEND_PERCENTAGE_INVALID:
 *
 * The unknown percentage value
 */
#define PK_BACKEND_PERCENTAGE_INVALID 101

PkBackend *pk_backend_new (GKeyFile *conf);

/* utilities */
gboolean   pk_backend_load (PkBackend *backend,
			    GError   **error) G_GNUC_WARN_UNUSED_RESULT;
gboolean   pk_backend_unload (PkBackend *backend) G_GNUC_WARN_UNUSED_RESULT;

/**
 * PkBackendRepoKey:
 * @kind: the kind of key, e.g. "openpgp"
 * @data: the key material; for "openpgp" an ASCII-armored public key block
 *
 * A signing key of a repository that is to be added.
 */
typedef struct
{
	const gchar *kind;
	const gchar *data;
} PkBackendRepoKey;

/**
 * PkBackendRepoSpec:
 * @transaction_flags: the flags of the transaction
 * @id: the ID to register the repository under, which is a valid file name
 * @name: the name of the repository, for display
 * @vendor: the name of the vendor of the repository, for display
 * @url: the location of the repository, always an https URL
 * @keys: (element-type PkBackendRepoKey): the keys that packages of the
 *	repository are signed with, at least one
 * @options: an `a{sv}` with the settings that are specific to the backend
 *
 * The parameters of a %PK_ROLE_ENUM_REPO_INSTALL job. The strings belong to
 * the parameters of the job, and are valid for as long as the job is.
 */
typedef struct
{
	PkBitfield   transaction_flags;
	const gchar *id;
	const gchar *name;
	const gchar *vendor;
	const gchar *url;
	GPtrArray   *keys;
	GVariant    *options;
} PkBackendRepoSpec;

PkBackendRepoSpec *pk_backend_repo_spec_new (GVariant *params);
void		   pk_backend_repo_spec_free (PkBackendRepoSpec *spec);
G_DEFINE_AUTOPTR_CLEANUP_FUNC (PkBackendRepoSpec, pk_backend_repo_spec_free)

gboolean     pk_backend_is_implemented (PkBackend *backend,
					PkRoleEnum role);
gchar	    *pk_backend_get_accepted_eula_string (PkBackend *backend);
void	     pk_backend_repo_list_changed (PkBackend *backend);
void	     pk_backend_installed_db_changed (PkBackend *backend);
void	     pk_backend_invalidate_offline (PkBackend *backend);

gboolean     pk_backend_updates_changed (PkBackend *backend);
gboolean     pk_backend_updates_changed_delay (PkBackend *backend,
					       guint	  timeout);

void	     pk_backend_transaction_inhibit_start (PkBackend *backend);
void	     pk_backend_transaction_inhibit_end (PkBackend *backend);
gboolean     pk_backend_is_transaction_inhibited (PkBackend *backend);
const gchar *pk_backend_bool_to_string (gboolean value);
gchar	    *pk_backend_convert_uri (const gchar *proxy);
gchar	    *pk_backend_convert_uri_socks (const gchar *proxy);

/* config changed functions */
typedef void (*PkBackendFileChanged) (PkBackend *backend,
				      gpointer	 data);
gboolean     pk_backend_watch_file (PkBackend		*backend,
				    const gchar		*filename,
				    PkBackendFileChanged func,
				    gpointer		 data);

/**
 * PK_BACKEND_TRANSACTION_FLAGS_COMMON:
 *
 * The transaction flags a backend is assumed to be able to handle if it does not
 * explicitly define its supported ones.
 * This leaves out the flags that ask for something to be prepared instead of being
 * done, like %PK_TRANSACTION_FLAG_ENUM_ONLY_DOWNLOAD, so we do not change the system
 * by accident (SIMULATE is the exception, as backends must support it to be complete).
 */
/* clang-format off */
#define PK_BACKEND_TRANSACTION_FLAGS_COMMON                         \
	(pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_SIMULATE) |          \
	 pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_REMOVE_DEPENDENTS) | \
	 pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_AUTOREMOVE) |        \
	 pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_PURGE) |             \
	 pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_ALLOW_UNTRUSTED) |   \
	 pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_ALLOW_REINSTALL) |   \
	 pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_JUST_REINSTALL) |    \
	 pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_ALLOW_DOWNGRADE))
/* clang-format on */

/* call into the backend using a vfunc */
const gchar *pk_backend_get_name (PkBackend *backend) G_GNUC_WARN_UNUSED_RESULT;
const gchar *pk_backend_get_description (PkBackend *backend) G_GNUC_WARN_UNUSED_RESULT;
const gchar *pk_backend_get_author (PkBackend *backend) G_GNUC_WARN_UNUSED_RESULT;
PkBitfield   pk_backend_get_groups (PkBackend *backend);
PkBitfield   pk_backend_get_filters (PkBackend *backend);
PkBitfield   pk_backend_get_roles (PkBackend *backend);
PkBitfield   pk_backend_get_transaction_flags (PkBackend *backend);
gchar	   **pk_backend_get_mime_types (PkBackend *backend);
gboolean     pk_backend_supports_parallelization (PkBackend *backend);
gboolean     pk_backend_supports_frontend_socket (PkBackend *backend);
void	     pk_backend_initialize (GKeyFile  *conf,
				    PkBackend *backend);
void	     pk_backend_destroy (PkBackend *backend);
void	     pk_backend_start_job (PkBackend	*backend,
				   PkBackendJob *job);
void	     pk_backend_stop_job (PkBackend    *backend,
				  PkBackendJob *job);
void	     pk_backend_run_job (PkBackend    *backend,
				 PkBackendJob *job);
void	     pk_backend_cancel (PkBackend    *backend,
				PkBackendJob *job);
void	     pk_backend_download_packages (PkBackend	*backend,
					   PkBackendJob *job,
					   gchar       **package_ids,
					   const gchar	*directory);
void	     pk_backend_get_dependencies (PkBackend    *backend,
					  PkBackendJob *job,
					  PkBitfield	filters,
					  gchar	      **package_ids,
					  gboolean	recursive);
void	     pk_backend_get_details (PkBackend	  *backend,
				     PkBackendJob *job,
				     gchar	 **package_ids);
void	     pk_backend_get_details_local (PkBackend	*backend,
					   PkBackendJob *job,
					   GUnixFDList	*fds);
void	     pk_backend_get_files_local (PkBackend    *backend,
					 PkBackendJob *job,
					 GUnixFDList  *fds);
void	     pk_backend_get_system_upgrades (PkBackend	  *backend,
					     PkBackendJob *job);
void	     pk_backend_get_files (PkBackend	*backend,
				   PkBackendJob *job,
				   gchar       **package_ids);
void	     pk_backend_get_dependents (PkBackend    *backend,
					PkBackendJob *job,
					PkBitfield    filters,
					gchar	    **package_ids,
					gboolean      recursive);
void	     pk_backend_get_update_detail (PkBackend	*backend,
					   PkBackendJob *job,
					   gchar       **package_ids);
void	     pk_backend_get_updates (PkBackend	  *backend,
				     PkBackendJob *job,
				     PkBitfield	   filters);
void	     pk_backend_install_packages (PkBackend    *backend,
					  PkBackendJob *job,
					  PkBitfield	transaction_flags,
					  gchar	      **package_ids);
void	     pk_backend_trust_signing_key (PkBackend	*backend,
					   PkBackendJob *job,
					   const gchar	*key_id,
					   const gchar	*repo_id);
void	     pk_backend_install_files (PkBackend    *backend,
				       PkBackendJob *job,
				       PkBitfield    transaction_flags,
				       GUnixFDList  *fds);
void	     pk_backend_refresh_cache (PkBackend    *backend,
				       PkBackendJob *job,
				       gboolean	     force);
void	     pk_backend_remove_packages (PkBackend    *backend,
					 PkBackendJob *job,
					 PkBitfield    transaction_flags,
					 gchar	     **package_ids);
void	     pk_backend_resolve (PkBackend    *backend,
				 PkBackendJob *job,
				 PkBitfield    filters,
				 gchar	     **packages);
void	     pk_backend_search_details (PkBackend    *backend,
					PkBackendJob *job,
					PkBitfield    filters,
					gchar	    **search);
void	     pk_backend_search_files (PkBackend	   *backend,
				      PkBackendJob *job,
				      PkBitfield    filters,
				      gchar	  **search);
void	     pk_backend_search_groups (PkBackend    *backend,
				       PkBackendJob *job,
				       PkBitfield    filters,
				       gchar	   **search);
void	     pk_backend_search_names (PkBackend	   *backend,
				      PkBackendJob *job,
				      PkBitfield    filters,
				      gchar	  **search);
void	     pk_backend_update_packages (PkBackend    *backend,
					 PkBackendJob *job,
					 PkBitfield    transaction_flags,
					 gchar	     **package_ids);
void	     pk_backend_get_repo_list (PkBackend    *backend,
				       PkBackendJob *job,
				       PkBitfield    filters);
void	     pk_backend_repo_enable (PkBackend	  *backend,
				     PkBackendJob *job,
				     const gchar  *repo_id,
				     gboolean	   enabled);
void	     pk_backend_repo_set_data (PkBackend    *backend,
				       PkBackendJob *job,
				       const gchar  *repo_id,
				       const gchar  *parameter,
				       const gchar  *value);
void	     pk_backend_repo_remove (PkBackend	  *backend,
				     PkBackendJob *job,
				     PkBitfield	   transaction_flags,
				     const gchar  *repo_id,
				     gboolean	   autoremove);
void	     pk_backend_repo_install (PkBackend	   *backend,
				      PkBackendJob *job,
				      PkBitfield    transaction_flags,
				      const gchar  *repo_id,
				      GVariant	   *repo,
				      GVariant	   *options);
void	     pk_backend_what_provides (PkBackend    *backend,
				       PkBackendJob *job,
				       PkBitfield    filters,
				       gchar	   **search);
void	     pk_backend_get_packages (PkBackend	   *backend,
				      PkBackendJob *job,
				      PkBitfield    filters);
void	     pk_backend_upgrade_system (PkBackend    *backend,
					PkBackendJob *job,
					PkBitfield    transaction_flags,
					const gchar  *upgrade_id);
void	     pk_backend_repair_system (PkBackend    *backend,
				       PkBackendJob *job,
				       PkBitfield    transaction_flags);

/* thread helpers */
void	     pk_backend_thread_start (PkBackend	   *backend,
				      PkBackendJob *job,
				      gpointer	    func);
void	     pk_backend_thread_stop (PkBackend	  *backend,
				     PkBackendJob *job,
				     gpointer	   func);

/* global backend state */
void	     pk_backend_accept_eula (PkBackend	 *backend,
				     const gchar *eula_id);
gboolean     pk_backend_is_eula_valid (PkBackend   *backend,
				       const gchar *eula_id);
gpointer     pk_backend_get_user_data (PkBackend *backend);
void	     pk_backend_set_user_data (PkBackend *backend,
				       gpointer	  user_data);

G_END_DECLS

#endif /* __PK_BACKEND_H */
