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

/**
 * SECTION:pk-common
 * @short_description: Common utility functions for PackageKit
 *
 * This file contains functions that may be useful.
 */

#include "config.h"

#include <errno.h>
#include <ftw.h>
#include <limits.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <sys/stat.h>
#include <unistd.h>
#include <string.h>

#include <pk-common.h>

#include "pk-shared.h"

#ifdef linux
#include <sys/syscall.h>
#endif

#ifdef __FreeBSD__
#include <fcntl.h>
#include <sys/types.h>
#include <sys/user.h>
#endif

#ifdef PK_BUILD_DAEMON
#include "pk-resources.h"
#endif

gboolean
pk_is_thread_default_real (const gchar *strloc, const gchar *strfunc)
{
	static gpointer main_thread = NULL;

	/* first run */
	if (main_thread == NULL) {
		main_thread = g_thread_self ();
		return TRUE;
	}

	/* check we're on the main thread */
	if (main_thread != g_thread_self ()) {
		g_warning ("%s [%s] called from non-main thread", strfunc, strloc);
		return FALSE;
	}
	return TRUE;
}

gboolean
pk_directory_remove_contents (const gchar *directory)
{
	gboolean ret = FALSE;
	const gchar *filename;
	gint retval;
	g_autoptr(GError) error = NULL;
	g_autoptr(GDir) dir = NULL;

	/* try to open */
	dir = g_dir_open (directory, 0, &error);
	if (dir == NULL) {
		g_warning ("cannot open directory: %s", error->message);
		goto out;
	}

	/* find each */
	while ((filename = g_dir_read_name (dir))) {
		g_autofree gchar *src = NULL;
		src = g_build_filename (directory, filename, NULL);
		ret = g_file_test (src, G_FILE_TEST_IS_DIR);
		if (ret) {
			g_debug ("directory %s found in %s, deleting", filename, directory);
			/* recurse, but should be only 1 level deep */
			pk_directory_remove_contents (src);
			retval = g_remove (src);
			if (retval != 0)
				g_warning ("failed to delete %s", src);
		} else {
			g_debug ("file found in %s, deleting", directory);
			retval = g_unlink (src);
			if (retval != 0)
				g_warning ("failed to delete %s", src);
		}
	}
	ret = TRUE;
out:
	return ret;
}

static void
find_files_recursively (const gchar *directory, const gchar *filename_suffix, GPtrArray *array)
{
	g_autoptr(GDir) dir = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *filename;

	/* open directory */
	dir = g_dir_open (directory, 0, &error);
	if (dir == NULL) {
		g_warning ("failed to open directory %s: %s", directory, error->message);
		return;
	}

	/* recursively go through the directories and collect any matching filenames to the array */
	while ((filename = g_dir_read_name (dir))) {
		GStatBuf s;
		g_autofree gchar *path = g_build_filename (directory, filename, NULL);

		if ((g_lstat (path, &s) != 0))
			continue;

		if (S_ISLNK (s.st_mode)) {
			/* skip symlinks */
		} else if (S_ISDIR (s.st_mode)) {
			find_files_recursively (path, filename_suffix, array);
		} else if (g_str_has_suffix (filename, filename_suffix)) {
			g_ptr_array_add (array, g_steal_pointer (&path));
		}
	}
}

/**
 * pk_directory_find_files_with_suffix:
 * @directory: The directory to search
 * @filename_suffix: The filename suffix to match
 *
 * Search a directory and return any file names that match the suffix.
 *
 * Returns: (transfer full) (element-type utf8): an array of file names
 **/
GPtrArray *
pk_directory_find_files_with_suffix (const gchar *directory, const gchar *filename_suffix)
{
	g_autoptr(GPtrArray) array = g_ptr_array_new_with_free_func (g_free);

	find_files_recursively (directory, filename_suffix, array);
	return g_steal_pointer (&array);
}

GDBusNodeInfo *
pk_load_introspection (const gchar *filename, GError **error)
{
#ifdef PK_BUILD_DAEMON
	g_autoptr(GBytes) data = NULL;
	g_autofree gchar *path = NULL;

	/* lookup data */
	path = g_build_filename (PK_DBUS_PATH, filename, NULL);
	data = g_resource_lookup_data (pk_get_resource (),
				       path,
				       G_RESOURCE_LOOKUP_FLAGS_NONE,
				       error);
	if (data == NULL)
		return NULL;

	/* build introspection from XML */
	return g_dbus_node_info_new_for_xml (g_bytes_get_data (data, NULL), error);
#else
	return NULL;
#endif
}

/**
 * pk_strtoint:
 * @text: The text the convert
 * @value: The return numeric return value
 *
 * Converts a string into a signed integer value in a safe way.
 *
 * Return value: %TRUE if the string was converted correctly
 **/
gboolean
pk_strtoint (const gchar *text, gint *value)
{
	gchar *endptr = NULL;
	gint64 value_raw;

	/* invalid */
	if (text == NULL)
		return FALSE;

	/* parse */
	value_raw = g_ascii_strtoll (text, &endptr, 10);

	/* parsing error */
	if (endptr == text)
		return FALSE;

	/* out of range */
	if (value_raw > G_MAXINT || value_raw < G_MININT)
		return FALSE;

	/* cast back down to value */
	*value = (gint) value_raw;
	return TRUE;
}

/**
 * pk_strtouint64:
 * @text: The text the convert
 * @value: The return numeric return value
 *
 * Converts a string into a unsigned integer value in a safe way.
 *
 * Return value: %TRUE if the string was converted correctly
 **/
gboolean
pk_strtouint64 (const gchar *text, guint64 *value)
{
	gchar *endptr = NULL;

	/* invalid */
	if (text == NULL)
		return FALSE;

	/* parse */
	*value = g_ascii_strtoull (text, &endptr, 10);
	if (endptr == text)
		return FALSE;

	return TRUE;
}

/**
 * pk_strtouint:
 * @text: The text the convert
 * @value: The return numeric return value
 *
 * Converts a string into a unsigned integer value in a safe way.
 *
 * Return value: %TRUE if the string was converted correctly
 **/
gboolean
pk_strtouint (const gchar *text, guint *value)
{
	gboolean ret;
	guint64 value_raw;

	ret = pk_strtouint64 (text, &value_raw);
	if (!ret)
		return FALSE;

	/* out of range */
	if (value_raw > G_MAXUINT)
		return FALSE;

	/* cast back down to value */
	*value = (guint) value_raw;
	return TRUE;
}

/**
 * pk_strtoulong:
 * @text: The string to convert
 * @value: The numeric return value
 *
 * Converts a string into a unsigned long value in a safe way.
 *
 * Return value: %TRUE if the string was converted correctly
 **/
gboolean
pk_strtoulong (const gchar *text, gulong *value)
{
	gboolean ret;
	guint64 value_raw;

	ret = pk_strtouint64 (text, &value_raw);
	if (!ret)
		return FALSE;

	/* out of range */
	if (value_raw > G_MAXULONG)
		return FALSE;

	/* cast back down to value */
	*value = (gulong) value_raw;
	return TRUE;
}

/**
 * pk_strzero:
 * @text: The text to check
 *
 * This function is a much safer way of doing "if (strlen (text) == 0))"
 * as it does not rely on text being NULL terminated. It's also much
 * quicker as it only checks the first byte rather than scanning the whole
 * string just to verify it's not zero length.
 *
 * Return value: %TRUE if the string was converted correctly
 **/
gboolean
pk_strzero (const gchar *text)
{
	if (text == NULL)
		return TRUE;
	if (text[0] == '\0')
		return TRUE;
	return FALSE;
}

/**
 * pk_strlen:
 * @text: The text to check
 * @len: The maximum length of the string
 *
 * This function is a much safer way of doing strlen as it checks for NULL and
 * a stupidly long string.
 *
 * Return value: the length of the string, or len if the string is too long.
 **/
guint
pk_strlen (const gchar *text, guint len)
{
	guint i;

	/* common case */
	if (text == NULL || text[0] == '\0')
		return 0;

	/* only count up to len */
	for (i = 1; i < len; i++) {
		if (text[i] == '\0')
			break;
	}
	return i;
}

/**
 * pk_util_load_config:
 * @conf: the key file to fill
 * @filename: (nullable): an explicit config file, or %NULL for the defaults
 * @error: a #GError, or %NULL
 *
 * Loads the daemon configuration. Without an explicit @filename the vendor
 * defaults from the data directory are read first and every key set in the
 * system configuration directory overrides them.
 *
 * Returns: %TRUE on success
 */
gboolean
pk_util_load_config (GKeyFile *conf, const gchar *filename, GError **error)
{
	const gchar *dirs[] = { DATADIR "/packagekit", SYSCONFDIR "/packagekit", NULL };

	if (filename != NULL)
		return g_key_file_load_from_file (conf, filename, G_KEY_FILE_NONE, error);

	for (guint i = 0; dirs[i] != NULL; i++) {
		g_autofree gchar *path = g_build_filename (dirs[i], "PackageKit.conf", NULL);
		g_autoptr(GKeyFile) file = g_key_file_new ();
		g_autoptr(GError) error_local = NULL;
		g_auto(GStrv) groups = NULL;

		if (!g_key_file_load_from_file (file, path, G_KEY_FILE_NONE, &error_local)) {
			if (g_error_matches (error_local, G_FILE_ERROR, G_FILE_ERROR_NOENT))
				continue;
			g_propagate_prefixed_error (error,
						    g_steal_pointer (&error_local),
						    "%s: ",
						    path);
			return FALSE;
		}

		g_debug ("loading config from %s", path);
		groups = g_key_file_get_groups (file, NULL);
		for (guint j = 0; groups[j] != NULL; j++) {
			g_auto(GStrv) keys = g_key_file_get_keys (file, groups[j], NULL, NULL);
			for (guint k = 0; keys[k] != NULL; k++) {
				g_autofree gchar *value = g_key_file_get_value (file,
										groups[j],
										keys[k],
										NULL);
				g_key_file_set_value (conf, groups[j], keys[k], value);
			}
		}
	}
	return TRUE;
}

/**
 * pk_util_get_root_dir:
 * @conf: the daemon configuration
 *
 * Returns the directory the daemon treats as "/": the "RootDir" override
 * from the configuration if present (used to run from a build tree without
 * touching the state of the host system), otherwise the real root.
 *
 * Returns: (transfer full): the directory path
 */
gchar *
pk_util_get_root_dir (GKeyFile *conf)
{
	gchar *dir;

	dir = g_key_file_get_string (conf, "Daemon", "RootDir", NULL);
	if (dir != NULL && dir[0] != '\0')
		return dir;
	g_free (dir);

	return g_strdup ("/");
}

/**
 * pk_util_get_cache_dir:
 *
 * The daemon's cache directory below the configured root, where downloads
 * and staged package files live.
 **/
gchar *
pk_util_get_cache_dir (GKeyFile *conf)
{
	g_autofree gchar *root_dir = pk_util_get_root_dir (conf);

	return g_build_filename (root_dir, LOCALSTATEDIR, "cache", "packagekit", NULL);
}

/*
 * pk_util_state_dir_merge:
 *
 * Moves every entry of @old_dir over to @new_dir, unless @new_dir already has
 * one of the same name; in that case the new one wins and the old one stays.
 *
 * Returns: %TRUE if @old_dir is empty afterwards
 */
static gboolean
pk_util_state_dir_merge (const gchar *old_dir, const gchar *new_dir)
{
	const gchar *name;
	gboolean complete = TRUE;
	g_autoptr(GDir) dir = NULL;
	g_autoptr(GError) error = NULL;

	dir = g_dir_open (old_dir, 0, &error);
	if (dir == NULL) {
		g_warning ("failed to open %s: %s", old_dir, error->message);
		return FALSE;
	}
	while ((name = g_dir_read_name (dir)) != NULL) {
		GStatBuf st;
		g_autofree gchar *old_path = g_build_filename (old_dir, name, NULL);
		g_autofree gchar *new_path = g_build_filename (new_dir, name, NULL);

		/* lstat, so a dangling symlink counts as taken too */
		if (g_lstat (new_path, &st) == 0) {
			g_warning ("not migrating %s, %s already exists", old_path, new_path);
			complete = FALSE;
			continue;
		}
		if (g_rename (old_path, new_path) != 0) {
			g_warning ("failed to move %s to %s: %s",
				   old_path,
				   new_path,
				   g_strerror (errno));
			complete = FALSE;
		}
	}
	return complete;
}

/*
 * pk_util_state_dir_migrate_one:
 *
 * Renames @parent/PackageKit below @root_dir to @parent/packagekit, or merges
 * it into the latter if that is already populated.
 */
static void
pk_util_state_dir_migrate_one (const gchar *root_dir, const gchar *parent)
{
	GStatBuf st_old;
	GStatBuf st_new;
	g_autofree gchar *old_dir = g_build_filename (root_dir, parent, "PackageKit", NULL);
	g_autofree gchar *new_dir = g_build_filename (root_dir, parent, "packagekit", NULL);
	g_autofree gchar *trigger = NULL;
	g_autofree gchar *target = NULL;
	g_autofree gchar *old_prefix = NULL;
	g_autofree gchar *action_file = NULL;
	g_autofree gchar *results_old = NULL;
	g_autofree gchar *results_new = NULL;

	/* nothing to do, or something an admin placed there on purpose */
	if (g_lstat (old_dir, &st_old) != 0 || !S_ISDIR (st_old.st_mode))
		return;

	if (g_lstat (new_dir, &st_new) == 0) {
		/* case-insensitive file system, both names are the same directory */
		if (st_old.st_dev == st_new.st_dev && st_old.st_ino == st_new.st_ino)
			return;
		if (!S_ISDIR (st_new.st_mode)) {
			g_warning ("not migrating %s, %s is not a directory", old_dir, new_dir);
			return;
		}
	}

	/* rename() happily replaces an empty directory, e.g. one the
	 * distribution package created, so only a populated one needs a merge */
	if (g_rename (old_dir, new_dir) == 0) {
		g_message ("moved state directory %s to %s", old_dir, new_dir);
	} else if (errno == ENOTEMPTY || errno == EEXIST) {
		if (pk_util_state_dir_merge (old_dir, new_dir)) {
			if (g_rmdir (old_dir) != 0)
				g_warning ("failed to remove %s: %s", old_dir, g_strerror (errno));
			g_message ("merged state directory %s into %s", old_dir, new_dir);
		} else {
			g_warning ("could not fully merge %s into %s, leftovers stay in place",
				   old_dir,
				   new_dir);
		}
	} else {
		g_warning ("failed to move %s to %s: %s", old_dir, new_dir, g_strerror (errno));
		return;
	}

	/* the offline update tool won't recognize a trigger pointing at the old
	 * location anyway, so drop it rather than reboot into an update that
	 * then does nothing; the prepared update can simply be triggered again */
	trigger = g_build_filename (root_dir, "system-update", NULL);
	target = g_file_read_link (trigger, NULL);
	old_prefix = g_strconcat (old_dir, G_DIR_SEPARATOR_S, NULL);
	if (target != NULL && g_str_has_prefix (target, old_prefix)) {
		if (g_unlink (trigger) == 0)
			g_message ("removed stale offline update trigger %s", trigger);
		else
			g_warning ("failed to remove %s: %s", trigger, g_strerror (errno));
	}

	/* the results had a typo in their name */
	results_old = g_build_filename (new_dir, "offline-update-competed", NULL);
	results_new = g_build_filename (new_dir, "offline-update-results", NULL);
	if (g_rename (results_old, results_new) != 0 && errno != ENOENT)
		g_warning ("failed to rename %s: %s", results_old, g_strerror (errno));

	/* belonged to that trigger, nothing reads it anymore */
	action_file = g_build_filename (new_dir, "offline-update-action", NULL);
	if (g_unlink (action_file) != 0 && errno != ENOENT)
		g_warning ("failed to remove %s: %s", action_file, g_strerror (errno));
}

/* nftw() takes no user data; this only ever runs once, at startup */
static guint pk_util_old_cache_remove_failures = 0;

static int
pk_util_old_cache_remove_cb (const char *path,
			     const struct stat *sb G_GNUC_UNUSED,
			     int typeflag G_GNUC_UNUSED,
			     struct FTW *ftwbuf G_GNUC_UNUSED)
{
	/* keep going, so as much as possible gets cleaned up */
	if (remove (path) != 0) {
		g_warning ("failed to remove %s: %s", path, g_strerror (errno));
		pk_util_old_cache_remove_failures++;
	}
	return 0;
}

/*
 * pk_util_old_cache_remove:
 *
 * Deletes the cache directory the backends used to keep below
 * /var/cache/PackageKit. Anything in there can be downloaded again.
 */
static void
pk_util_old_cache_remove (const gchar *root_dir)
{
	GStatBuf st_old;
	GStatBuf st_new;
	g_autofree gchar *old_dir = g_build_filename (root_dir, "/var/cache", "PackageKit", NULL);
	g_autofree gchar *new_dir = g_build_filename (root_dir, "/var/cache", "packagekit", NULL);

	if (g_lstat (old_dir, &st_old) != 0 || !S_ISDIR (st_old.st_mode))
		return;

	/* still the current cache, through a case-insensitive file system or
	 * a compat symlink an admin set up, so follow links here */
	if (g_stat (new_dir, &st_new) == 0 && st_old.st_dev == st_new.st_dev &&
	    st_old.st_ino == st_new.st_ino)
		return;

	/* depth first, without following symlinks or leaving the file system */
	pk_util_old_cache_remove_failures = 0;
	if (nftw (old_dir, pk_util_old_cache_remove_cb, 16, FTW_DEPTH | FTW_PHYS | FTW_MOUNT) != 0)
		g_warning ("failed to remove %s: %s", old_dir, g_strerror (errno));
	else if (pk_util_old_cache_remove_failures > 0)
		g_warning ("could not fully remove old cache directory %s", old_dir);
	else
		g_message ("removed old cache directory %s", old_dir);
}

/**
 * pk_util_state_dir_migrate:
 * @root_dir: the directory the daemon treats as "/"
 *
 * PackageKit up to version 1.4 kept its persistent state in an uppercase
 * "PackageKit" directory below /var/lib. Move an existing one over to the
 * lowercase name, so the transaction history and the other state survive
 * the upgrade.
 *
 * A /system-update trigger pointing into the old directory is removed, as
 * the offline update tool would not recognize it anymore.
 *
 * The backends' old cache in /var/cache/PackageKit is deleted, rather than
 * moved, as it is only a cache.
 *
 * This has to run before anything opens a file in the state directory.
 **/
void
pk_util_state_dir_migrate (const gchar *root_dir)
{
	g_autofree gchar *db_parent = g_build_filename (LOCALSTATEDIR, "lib", NULL);

	pk_util_state_dir_migrate_one (root_dir, db_parent);

	/* the offline update files are always in /var/lib, no matter what
	 * localstatedir we were built with */
	if (g_strcmp0 (db_parent, "/var/lib") != 0)
		pk_util_state_dir_migrate_one (root_dir, "/var/lib");

	pk_util_old_cache_remove (root_dir);
}

/**
 * pk_util_get_runtime_dir:
 * @conf: the daemon configuration
 * @error: a #GError, or %NULL
 *
 * Returns the daemon's runtime state directory, /run/packagekit below the
 * root directory, creating it if needed.
 * It is only accessible to the daemon's own user.
 *
 * Returns: (transfer full): the directory path, or %NULL on error
 */
gchar *
pk_util_get_runtime_dir (GKeyFile *conf, GError **error)
{
	g_autofree gchar *root_dir = pk_util_get_root_dir (conf);
	g_autofree gchar *dir = g_build_filename (root_dir, "run", "packagekit", NULL);

	if (g_mkdir_with_parents (dir, 0700) < 0) {
		g_set_error (error,
			     G_IO_ERROR,
			     g_io_error_from_errno (errno),
			     "failed to create %s: %s",
			     dir,
			     g_strerror (errno));
		return NULL;
	}

	return g_steal_pointer (&dir);
}

static gint
pk_util_sort_backends_cb (const gchar **name1, const gchar **name2)
{
	return g_strcmp0 (*name2, *name1);
}

gboolean
pk_util_set_auto_backend (GKeyFile *conf, GError **error)
{
	const gchar *tmp;
	gchar *name_tmp;
	g_autoptr(GDir) dir = NULL;
	g_autoptr(GPtrArray) array = NULL;
	g_autofree gchar *root_dir = NULL;
	g_autofree gchar *backend_dir = NULL;

	root_dir = pk_util_get_root_dir (conf);
	backend_dir = g_build_filename (root_dir, PK_BACKENDS_DIR, NULL);
	dir = g_dir_open (backend_dir, 0, error);
	if (dir == NULL)
		return FALSE;
	array = g_ptr_array_new_with_free_func (g_free);
	do {
		tmp = g_dir_read_name (dir);
		if (tmp == NULL)
			break;
		if (!g_str_has_prefix (tmp, "libpk_backend_"))
			continue;
		if (!g_str_has_suffix (tmp, G_MODULE_SUFFIX))
			continue;
		if (g_strstr_len (tmp, -1, "libpk_backend_dummy"))
			continue;
		/* only usable together with a backend manifest */
		if (g_strstr_len (tmp, -1, "libpk_backend_spawn"))
			continue;

		/* turn 'libpk_backend_apt.so' into 'apt' */
		name_tmp = g_strdup (tmp + 14);
		g_strdelimit (name_tmp, ".", '\0');
		g_ptr_array_add (array, name_tmp);
	} while (1);

	/* need to sort by id predictably */
	g_ptr_array_sort (array, (GCompareFunc) pk_util_sort_backends_cb);

	/* set best backend */
	if (array->len == 0) {
		g_set_error_literal (error, 1, 0, "No backends found");
		return FALSE;
	}
	tmp = g_ptr_array_index (array, 0);
	g_key_file_set_string (conf, "Daemon", "DefaultBackend", tmp);
	return TRUE;
}

gboolean
pk_ioprio_set_idle (GPid pid)
{
#if defined(PK_BUILD_DAEMON) && defined(linux)
	enum {
		IOPRIO_CLASS_NONE,
		IOPRIO_CLASS_RT,
		IOPRIO_CLASS_BE,
		IOPRIO_CLASS_IDLE
	};

	enum {
		IOPRIO_WHO_PROCESS = 1,
		IOPRIO_WHO_PGRP,
		IOPRIO_WHO_USER
	};
#define IOPRIO_CLASS_SHIFT 13
	gint prio = 7;
	gint class = IOPRIO_CLASS_IDLE << IOPRIO_CLASS_SHIFT;
	/* FIXME: glibc should have this function */
	return syscall (SYS_ioprio_set, IOPRIO_WHO_PROCESS, pid, prio | class) == 0;
#else
	return TRUE;
#endif
}

guint
pk_string_replace (GString *string, const gchar *search, const gchar *replace)
{
	gchar *tmp;
	guint count = 0;
	guint replace_len;
	guint search_len;

	search_len = strlen (search);
	replace_len = strlen (replace);

	do {
		tmp = g_strstr_len (string->str, -1, search);
		if (tmp == NULL)
			goto out;

		/* reallocate the string if required */
		if (search_len > replace_len) {
			g_string_erase (string, tmp - string->str, search_len - replace_len);
		}
		if (search_len < replace_len) {
			g_string_insert_len (string,
					     tmp - string->str,
					     search,
					     replace_len - search_len);
		}

		/* just memcmp in the new string */
		memcpy (tmp, replace, replace_len);
		count++;
	} while (TRUE);
out:
	return count;
}

/**
 * pk_path_segment_char_valid:
 *
 * Check if a character may appear in a filesystem path segment.
 */
static inline gboolean
pk_path_segment_char_valid (gunichar c, gboolean ascii_only)
{
	if (c < 0x80) {
		/* we use a strict allowlist for ASCII characters */
		if (g_ascii_isalnum ((gchar) c))
			return TRUE;
		return c == '-' || c == '_' || c == '.' || c == '+' || c == '@' || c == ' ';
	}
	if (ascii_only)
		return FALSE;

	/* for anything else, we only permit printable characters (which excludes
	 * control, format, surrogate and unassigned ones) and never allow any
	 * kind of whitespace besides the plain ASCII space */
	return g_unichar_isprint (c) && !g_unichar_isspace (c);
}

/**
 * pk_check_path_segment_safe:
 * @str: The string to test.
 * @len: The length of the string in bytes, or -1 if it is nul-terminated.
 * @ascii_only: %TRUE to reject any non-ASCII character.
 *
 * Verify that a string can safely be used as a single segment of a filesystem
 * path, that is, that it can not escape the directory it is used in and does
 * not contain any character that may confuse other tools operating on the
 * resulting path.
 *
 * We deliberately use a strict allowlist here (ASCII alphanumerics as well as
 * `-`, `_`, `.`, `+`, `@` and the plain space, plus any printable non-ASCII
 * UTF-8 character unless @ascii_only is set), as this function is used to
 * validate names which we read from untrusted, remotely obtained metadata.
 * The string also must not be longer than `NAME_MAX` bytes.
 *
 * Every string rejected by pk_check_string_safe() is rejected here as well.
 *
 * Returns: %TRUE if the string is safe to use as a path segment.
 */
gboolean
pk_check_path_segment_safe (const gchar *str, gssize len, gboolean ascii_only)
{
	const gchar *end;

	if (str == NULL)
		return FALSE;
	if (len < 0)
		len = pk_strlen (str, NAME_MAX + 1);

	/* no filesystem would accept a longer name anyway */
	if (len == 0 || len > NAME_MAX)
		return FALSE;

	/* never permit relative path components, hidden entries or names
	 * with leading/trailing spaces */
	if (str[0] == '.' || str[0] == ' ' || str[len - 1] == ' ')
		return FALSE;

	/* the allowlist already excludes every control character, so on top
	 * of it we only need to validate the UTF-8 encoding, which also rejects
	 * any nul byte within @len */
	end = str + len;
	for (const gchar *p = str; p < end; p = g_utf8_next_char (p)) {
		gunichar c = g_utf8_get_char_validated (p, end - p);
		if (c == (gunichar) -1 || c == (gunichar) -2)
			return FALSE;
		if (!pk_path_segment_char_valid (c, ascii_only))
			return FALSE;
	}

	return TRUE;
}

/**
 * pk_get_cmdline_for_pid:
 * @dbus: the #PkDbus instance
 * @pid: the process ID to get the command line for.
 *
 * Gets the command line for the given PID.
 * NOTE: This is racy when the PID is reused while the function is called,
 * so keep this in mind when using the returned value.
 *
 * Return value: (nullable): the cmdline, or %NULL if it could not be obtained
 **/
gchar *
pk_get_cmdline_for_pid (guint32 pid)
{
	gboolean ret;
	gchar *cmdline = NULL;
	g_autofree gchar *filename = NULL;
	g_autoptr(GError) error = NULL;

	/* get command line from proc */
	filename = g_strdup_printf ("/proc/%i/cmdline", pid);
	ret = g_file_get_contents (filename, &cmdline, NULL, &error);
	if (!ret)
		g_warning ("failed to get cmdline: %s", error->message);
	return cmdline;
}

#define PK_REBOOT_STATE_GROUP "RebootRequired"

static gchar *
pk_util_reboot_state_get_path (GKeyFile *conf, GError **error)
{
	g_autofree gchar *dir = pk_util_get_runtime_dir (conf, error);
	if (dir == NULL)
		return NULL;
	return g_build_filename (dir, "reboot-required", NULL);
}

/**
 * pk_util_reboot_state_load:
 * @conf: the daemon configuration
 *
 * Loads the package IDs recorded as requiring a system restart since the
 * system was booted.
 *
 * Returns: (transfer full) (nullable): the package IDs, or %NULL if no reboot is required.
 */
gchar **
pk_util_reboot_state_load (GKeyFile *conf)
{
	gchar **ids;
	g_autofree gchar *path = NULL;
	g_autoptr(GKeyFile) kf = g_key_file_new ();
	g_autoptr(GError) error = NULL;

	path = pk_util_reboot_state_get_path (conf, &error);
	if (path == NULL) {
		g_warning ("failed to locate restart state: %s", error->message);
		return NULL;
	}
	g_key_file_set_list_separator (kf, ',');
	if (!g_key_file_load_from_file (kf, path, G_KEY_FILE_NONE, &error)) {
		if (!g_error_matches (error, G_FILE_ERROR, G_FILE_ERROR_NOENT))
			g_warning ("failed to load %s: %s", path, error->message);
		return NULL;
	}
	ids = g_key_file_get_string_list (kf, PK_REBOOT_STATE_GROUP, "PackageIds", NULL, NULL);
	if (ids == NULL)
		ids = g_new0 (gchar *, 1);
	return ids;
}

/**
 * pk_util_reboot_state_add:
 * @conf: the daemon configuration
 * @package_id: the package that requires a system restart
 * @error: a #GError, or %NULL
 *
 * Records that a system restart is required because of @package_id.
 *
 * Returns: %TRUE on success
 */
gboolean
pk_util_reboot_state_add (GKeyFile *conf, const gchar *package_id, GError **error)
{
	g_autofree gchar *path = NULL;
	g_auto(GStrv) ids = NULL;
	g_autoptr(GPtrArray) new_ids = NULL;
	g_autoptr(GKeyFile) kf = g_key_file_new ();

	path = pk_util_reboot_state_get_path (conf, error);
	if (path == NULL)
		return FALSE;

	ids = pk_util_reboot_state_load (conf);
	if (ids != NULL && g_strv_contains ((const gchar *const *) ids, package_id))
		return TRUE;

	new_ids = g_ptr_array_new ();
	for (guint i = 0; ids != NULL && ids[i] != NULL; i++)
		g_ptr_array_add (new_ids, ids[i]);
	g_ptr_array_add (new_ids, (gpointer) package_id);

	g_key_file_set_list_separator (kf, ',');
	g_key_file_set_string_list (kf,
				    PK_REBOOT_STATE_GROUP,
				    "PackageIds",
				    (const gchar *const *) new_ids->pdata,
				    new_ids->len);
	return g_key_file_save_to_file (kf, path, error);
}

/**
 * pk_fd_get_basename:
 *
 * The basename of the file @fd was opened on, or "file" if the kernel
 * will not tell us.
 **/
gchar *
pk_fd_get_basename (gint fd)
{
	g_autofree gchar *link = g_strdup_printf ("/proc/self/fd/%d", fd);
	g_autofree gchar *target = g_file_read_link (link, NULL);

#ifdef F_KINFO
	/* no procfs on FreeBSD; kf_path is empty if the name cache misses */
	if (target == NULL) {
		struct kinfo_file kif = { .kf_structsize = KINFO_FILE_SIZE };

		if (fcntl (fd, F_KINFO, &kif) == 0)
			target = g_strdup (kif.kf_path);
	}
#endif

	if (target == NULL || target[0] != '/')
		return g_strdup ("file");
	if (g_str_has_suffix (target, " (deleted)"))
		target[strlen (target) - strlen (" (deleted)")] = '\0';
	return g_path_get_basename (target);
}
