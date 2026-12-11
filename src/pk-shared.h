/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 *
 * Copyright (C) 2007-2008 Richard Hughes <richard@hughsie.com>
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

#ifndef __PK_SHARED_H
#define __PK_SHARED_H

#include <glib.h>
#include <gio/gio.h>

G_BEGIN_DECLS

gboolean       pk_directory_remove_contents (const gchar *directory);
gchar	      *pk_fd_get_basename (gint fd);
GPtrArray     *pk_directory_find_files_with_suffix (const gchar *directory,
						    const gchar *filename_suffix);
guint	       pk_strlen (const gchar *text,
			  guint	       len) G_GNUC_WARN_UNUSED_RESULT;
gboolean       pk_strzero (const gchar *text) G_GNUC_WARN_UNUSED_RESULT;
gboolean       pk_strtoint (const gchar *text,
			    gint	*value);
gboolean       pk_strtouint (const gchar *text,
			     guint	 *value);
gboolean       pk_strtoulong (const gchar *text,
			      gulong	  *value);
gboolean       pk_strtouint64 (const gchar *text,
			       guint64	   *value);
GDBusNodeInfo *pk_load_introspection (const gchar *filename,
				      GError	 **error);

gboolean       pk_util_load_config (GKeyFile	*conf,
				    const gchar *filename,
				    GError     **error);
gchar	      *pk_util_get_root_dir (GKeyFile *conf);
gchar	      *pk_util_get_cache_dir (GKeyFile *conf);
void	       pk_util_state_dir_migrate (const gchar *root_dir);
gchar	      *pk_util_get_runtime_dir (GKeyFile *conf,
					GError	**error);
gchar	     **pk_util_reboot_state_load (GKeyFile *conf);
gboolean       pk_util_reboot_state_add (GKeyFile    *conf,
					 const gchar *package_id,
					 GError	    **error);
gboolean       pk_util_set_auto_backend (GKeyFile *conf,
					 GError	 **error);

#define pk_is_thread_default() pk_is_thread_default_real (G_STRLOC, G_STRFUNC)
gboolean pk_is_thread_default_real (const gchar *strloc,
				    const gchar *strfunc);

gboolean pk_ioprio_set_idle (GPid pid);
guint	 pk_string_replace (GString	*string,
			    const gchar *search,
			    const gchar *replace);
gboolean pk_check_path_segment_safe (const gchar *str,
				     gssize	  len,
				     gboolean	  ascii_only);

gchar	*pk_get_cmdline_for_pid (guint32 pid);

G_END_DECLS

#endif /* __PK_SHARED_H */
