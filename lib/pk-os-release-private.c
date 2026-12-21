/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 *
 * Copyright (C) 2024-2026 Matthias Klumpp <matthias@tenstral.net>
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

#include "config.h"

#include <glib.h>
#include <string.h>

#include "pk-os-release-private.h"

/**
 * pk_os_release_key_is_valid:
 * @key: the text left of the '=' on an os-release line
 *
 * Checks that @key is a variable name as os-release(5) defines it: upper-case
 * letters, digits and underscores, not starting with a digit.
 *
 * Returns: %TRUE if @key is a valid os-release variable name
 **/
static gboolean
pk_os_release_key_is_valid (const gchar *key)
{
	if (key[0] == '\0' || g_ascii_isdigit (key[0]))
		return FALSE;
	for (const gchar *p = key; *p != '\0'; p++) {
		if (!g_ascii_isupper (*p) && !g_ascii_isdigit (*p) && *p != '_')
			return FALSE;
	}
	return TRUE;
}

/**
 * pk_os_release_load:
 * @root_dir: (nullable): the root of the file system to read from, or %NULL for "/"
 * @error: a #GError, or %NULL
 *
 * Reads the operating system identification data of the system below
 * @root_dir. The file etc/os-release is used if it exists, and
 * usr/lib/os-release otherwise, as described in os-release(5).
 *
 * Every well-formed assignment ends up in the returned table, with shell
 * quoting removed from the value. Lines which are not understood are
 * skipped. If a variable is assigned more than once, the last assignment wins.
 * A variable with an empty value is treated like one that is not set.
 *
 * Returns: (transfer full) (element-type utf8 utf8): the variables by name,
 *          or %NULL if no os-release file could be read
 **/
GHashTable *
pk_os_release_load (const gchar *root_dir, GError **error)
{
	g_autofree gchar *filename = NULL;
	g_autofree gchar *contents = NULL;
	g_auto(GStrv) lines = NULL;
	g_autoptr(GHashTable) vars = NULL;

	if (root_dir == NULL)
		root_dir = "/";

	filename = g_build_filename (root_dir, "etc", "os-release", NULL);
	if (!g_file_test (filename, G_FILE_TEST_EXISTS)) {
		g_free (filename);
		filename = g_build_filename (root_dir, "usr", "lib", "os-release", NULL);
	}
	if (!g_file_get_contents (filename, &contents, NULL, error))
		return NULL;

	vars = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
	lines = g_strsplit (contents, "\n", -1);
	for (guint i = 0; lines[i] != NULL; i++) {
		gchar *line = g_strstrip (lines[i]);
		gchar *sep;
		gchar *value;

		if (line[0] == '\0' || line[0] == '#')
			continue;
		sep = strchr (line, '=');
		if (sep == NULL)
			continue;
		*sep = '\0';
		if (!pk_os_release_key_is_valid (line))
			continue;

		/* an unquoted value passes through unchanged, a badly quoted one is dropped */
		value = g_shell_unquote (sep + 1, NULL);
		if (value == NULL)
			continue;
		if (!g_utf8_validate (value, -1, NULL)) {
			g_free (value);
			continue;
		}

		/* an empty value says no more than a missing one */
		if (value[0] == '\0') {
			g_hash_table_remove (vars, line);
			g_free (value);
			continue;
		}
		g_hash_table_replace (vars, g_strdup (line), value);
	}

	return g_steal_pointer (&vars);
}
