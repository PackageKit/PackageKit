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

#include "config.h"

#include <glib-object.h>
#include <string.h>

#include "pk-repo-file-private.h"

/*
 * Reader for repository registration files (".pkgrepo").
 *
 * A repository file comes from a third party and is read by the daemon
 * before any authorization took place, so the reader is deliberately small:
 * one pass over the lines, no recursion, no backtracking and fixed upper
 * bounds on everything. The syntax is a strict subset of TOML, which means
 * that any file accepted here reads the same in a regular TOML parser.
 *
 * The format is described in docs/spec/repository-files.md.
 */

#define PK_REPO_FILE_MAGIC	      "[pkgrepo]\n"
#define PK_REPO_FILE_MAX_TABLES	      64
#define PK_REPO_FILE_MAX_KEYS	      64
#define PK_REPO_FILE_MAX_KEY_LEN      64
#define PK_REPO_FILE_MAX_NAME_LEN     32
#define PK_REPO_FILE_MAX_SELECTOR_LEN 128
#define PK_REPO_FILE_MAX_STRING_LEN   1024
#define PK_REPO_FILE_MAX_TEXT_LEN     (64 * 1024)
#define PK_REPO_FILE_MAX_ARRAY_ITEMS  32
#define PK_REPO_FILE_MAX_VALUE_ITEMS  8
#define PK_REPO_FILE_MAX_SIGNING_KEYS 4
#define PK_REPO_FILE_MAX_SUGGESTED    16
#define PK_REPO_FILE_MAX_LABEL_CHARS  64
#define PK_REPO_FILE_MAX_ID_LEN	      64
#define PK_REPO_FILE_MAX_HOST_LEN     253
#define PK_REPO_FILE_MAX_ARMOR_LINE   76

#define PK_REPO_FILE_ARMOR_BEGIN "-----BEGIN PGP PUBLIC KEY BLOCK-----"
#define PK_REPO_FILE_ARMOR_END	 "-----END PGP PUBLIC KEY BLOCK-----"

typedef enum {
	PK_REPO_FILE_VALUE_STRING,
	PK_REPO_FILE_VALUE_TEXT,
	PK_REPO_FILE_VALUE_BOOLEAN,
	PK_REPO_FILE_VALUE_INTEGER,
	PK_REPO_FILE_VALUE_ARRAY,
} PkRepoFileValueType;

typedef enum {
	PK_REPO_FILE_TABLE_PKGREPO,
	PK_REPO_FILE_TABLE_INFO,
	PK_REPO_FILE_TABLE_KEY,
	PK_REPO_FILE_TABLE_REPO,
} PkRepoFileTableKind;

typedef struct
{
	gchar *key;
	PkRepoFileValueType type;
	gchar *str;	  /* STRING and TEXT */
	gboolean boolean; /* BOOLEAN */
	guint integer;	  /* INTEGER */
	gchar **array;	  /* ARRAY */
} PkRepoFileEntry;

typedef struct
{
	PkRepoFileTableKind kind;
	guint line;
	gchar *name;	 /* KEY: the key name, REPO: the selector as written */
	gchar *selector; /* REPO: the selector in canonical form */
	gchar *backend;	 /* REPO: canonical backend name */
	gchar *distro;	 /* REPO: the distribution, or NULL for any */
	gchar *release;	 /* REPO: the release, or NULL for any */
	GPtrArray *entries;
} PkRepoFileTable;

/**
 * PkRepoFile:
 *
 * A repository file, as it was read by pk_repo_file_parse().
 */
struct _PkRepoFile
{
	GObject parent_instance;

	GPtrArray *tables;
	gboolean valid;
	gboolean too_new;
	gboolean has_info;
	guint format;
	const gchar *id;
	const gchar *name;
	const gchar *vendor;
	const gchar *homepage;
	const gchar *help_url;
	gchar **suggested_packages;
};

/**
 * PkRepoFileKey:
 *
 * A signing key that a repository section refers to.
 */
struct _PkRepoFileKey
{
	GObject parent_instance;

	gchar *name;
	gchar *kind;
	gchar *data;
	gchar *checksum;
	gchar *fingerprint;
};

/**
 * PkRepoFilePlan:
 *
 * The repository setup that a file resolves to on one particular system.
 */
struct _PkRepoFilePlan
{
	GObject parent_instance;

	gchar *selector;
	gchar *url;
	gchar *url_host;
	GPtrArray *keys;
	GVariant *extra;
};

typedef struct
{
	const gchar *name;
	PkRepoFileValueType type;
	gboolean mandatory;
} PkRepoFileKeySpec;

typedef struct
{
	const gchar *name;
	/* the package manager expands $releasever and $basearch in URLs itself */
	gboolean native_vars;
	const PkRepoFileKeySpec *keys;
} PkRepoFileBackendSpec;

/* clang-format off */
static const PkRepoFileKeySpec pk_repo_file_apt_keys[] = {
	{ "suites",		PK_REPO_FILE_VALUE_ARRAY,	TRUE },
	{ "components",		PK_REPO_FILE_VALUE_ARRAY,	TRUE },
	{ "architectures",	PK_REPO_FILE_VALUE_ARRAY,	FALSE },
	{ NULL,			0,				FALSE }
};

static const PkRepoFileKeySpec pk_repo_file_rpm_keys[] = {
	{ "signed-metadata",	PK_REPO_FILE_VALUE_BOOLEAN,	FALSE },
	{ NULL,			0,				FALSE }
};

static const PkRepoFileKeySpec pk_repo_file_no_keys[] = {
	{ NULL,			0,				FALSE }
};

/* the backends for which a repository file can carry a section */
static const PkRepoFileBackendSpec pk_repo_file_backends[] = {
	{ "apt",	FALSE,	pk_repo_file_apt_keys },
	{ "dnf",	TRUE,	pk_repo_file_rpm_keys },
	{ "zypp",	TRUE,	pk_repo_file_rpm_keys },
	{ "dummy",	FALSE,	pk_repo_file_no_keys },
};

/* the os-release variables a repository section may refer to */
static const gchar *const pk_repo_file_os_vars[] = {
	"ID",
	"VERSION_ID",
	"VERSION_CODENAME",
	"UBUNTU_CODENAME",
	"DEBIAN_CODENAME",
	NULL
};

/* variables which the package manager replaces, in backends with native_vars */
static const gchar *const pk_repo_file_native_vars[] = {
	"releasever",
	"basearch",
	NULL
};
/* clang-format on */

G_DEFINE_QUARK (pk-repo-file-error-quark, pk_repo_file_error)

G_DEFINE_FINAL_TYPE (PkRepoFile, pk_repo_file, G_TYPE_OBJECT)
G_DEFINE_FINAL_TYPE (PkRepoFileKey, pk_repo_file_key, G_TYPE_OBJECT)
G_DEFINE_FINAL_TYPE (PkRepoFilePlan, pk_repo_file_plan, G_TYPE_OBJECT)

/**
 * pk_repo_file_entry_free:
 * @entry: the key and value to free
 *
 * Frees one key of a table together with its value.
 **/
static void
pk_repo_file_entry_free (PkRepoFileEntry *entry)
{
	g_free (entry->key);
	g_free (entry->str);
	g_strfreev (entry->array);
	g_free (entry);
}

/**
 * pk_repo_file_table_free:
 * @table: the table to free
 *
 * Frees a table and all keys it holds.
 **/
static void
pk_repo_file_table_free (PkRepoFileTable *table)
{
	g_free (table->name);
	g_free (table->selector);
	g_free (table->backend);
	g_free (table->distro);
	g_free (table->release);
	g_ptr_array_unref (table->entries);
	g_free (table);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC (PkRepoFileEntry, pk_repo_file_entry_free)
G_DEFINE_AUTOPTR_CLEANUP_FUNC (PkRepoFileTable, pk_repo_file_table_free)

static void
pk_repo_file_finalize (GObject *object)
{
	PkRepoFile *file = PK_REPO_FILE (object);

	g_ptr_array_unref (file->tables);
	g_strfreev (file->suggested_packages);

	G_OBJECT_CLASS (pk_repo_file_parent_class)->finalize (object);
}

static void
pk_repo_file_class_init (PkRepoFileClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);

	object_class->finalize = pk_repo_file_finalize;
}

static void
pk_repo_file_init (PkRepoFile *file)
{
	file->tables = g_ptr_array_new_with_free_func ((GDestroyNotify) pk_repo_file_table_free);
}

/**
 * pk_repo_file_new:
 *
 * Creates an empty repository file object, to be filled by pk_repo_file_parse().
 *
 * Returns: (transfer full): a new #PkRepoFile
 **/
PkRepoFile *
pk_repo_file_new (void)
{
	return g_object_new (PK_TYPE_REPO_FILE, NULL);
}

static void
pk_repo_file_key_finalize (GObject *object)
{
	PkRepoFileKey *key = PK_REPO_FILE_KEY (object);

	g_free (key->name);
	g_free (key->kind);
	g_free (key->data);
	g_free (key->checksum);
	g_free (key->fingerprint);

	G_OBJECT_CLASS (pk_repo_file_key_parent_class)->finalize (object);
}

static void
pk_repo_file_key_class_init (PkRepoFileKeyClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);

	object_class->finalize = pk_repo_file_key_finalize;
}

static void
pk_repo_file_key_init (PkRepoFileKey *key)
{}

/**
 * pk_repo_file_key_get_name:
 * @key: a signing key of a plan
 *
 * Gets the name of the key table that defines the key.
 *
 * Returns: the name of the key within its file
 **/
const gchar *
pk_repo_file_key_get_name (PkRepoFileKey *key)
{
	g_return_val_if_fail (PK_IS_REPO_FILE_KEY (key), NULL);
	return key->name;
}

/**
 * pk_repo_file_key_get_kind:
 * @key: a signing key of a plan
 *
 * Gets the kind of key, which is the value of `type` in the key table.
 *
 * Returns: the kind of key, e.g. "openpgp"
 **/
const gchar *
pk_repo_file_key_get_kind (PkRepoFileKey *key)
{
	g_return_val_if_fail (PK_IS_REPO_FILE_KEY (key), NULL);
	return key->kind;
}

/**
 * pk_repo_file_key_get_data:
 * @key: a signing key of a plan
 *
 * Gets the key material, exactly as it is written in the file.
 *
 * Returns: the key material
 **/
const gchar *
pk_repo_file_key_get_data (PkRepoFileKey *key)
{
	g_return_val_if_fail (PK_IS_REPO_FILE_KEY (key), NULL);
	return key->data;
}

/**
 * pk_repo_file_key_get_checksum:
 * @key: a signing key of a plan
 *
 * Gets the SHA-256 checksum of the key material. It covers everything that
 * pk_repo_file_key_get_data() returns.
 *
 * Returns: the checksum in lower-case hex
 **/
const gchar *
pk_repo_file_key_get_checksum (PkRepoFileKey *key)
{
	g_return_val_if_fail (PK_IS_REPO_FILE_KEY (key), NULL);
	return key->checksum;
}

/**
 * pk_repo_file_key_get_fingerprint:
 * @key: a signing key of a plan
 *
 * Gets the fingerprint of the key. It is only available if the key material
 * holds exactly one primary key of a known version.
 *
 * Returns: (nullable): the fingerprint in upper-case hex, or %NULL if it
 *	    could not be determined
 **/
const gchar *
pk_repo_file_key_get_fingerprint (PkRepoFileKey *key)
{
	g_return_val_if_fail (PK_IS_REPO_FILE_KEY (key), NULL);
	return key->fingerprint;
}

static void
pk_repo_file_plan_finalize (GObject *object)
{
	PkRepoFilePlan *plan = PK_REPO_FILE_PLAN (object);

	g_free (plan->selector);
	g_free (plan->url);
	g_free (plan->url_host);
	g_clear_pointer (&plan->keys, g_ptr_array_unref);
	g_clear_pointer (&plan->extra, g_variant_unref);

	G_OBJECT_CLASS (pk_repo_file_plan_parent_class)->finalize (object);
}

static void
pk_repo_file_plan_class_init (PkRepoFilePlanClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);

	object_class->finalize = pk_repo_file_plan_finalize;
}

static void
pk_repo_file_plan_init (PkRepoFilePlan *plan)
{
	plan->keys = g_ptr_array_new_with_free_func (g_object_unref);
}

/**
 * pk_repo_file_plan_get_selector:
 * @plan: a plan
 *
 * Gets the selector of the section that was chosen for the system.
 *
 * Returns: the selector in canonical form, e.g. "dnf.fedora.*"
 **/
const gchar *
pk_repo_file_plan_get_selector (PkRepoFilePlan *plan)
{
	g_return_val_if_fail (PK_IS_REPO_FILE_PLAN (plan), NULL);
	return plan->selector;
}

/**
 * pk_repo_file_plan_get_url:
 * @plan: a plan
 *
 * Gets the location of the repository, with all os-release variables replaced.
 *
 * Returns: an https URL
 **/
const gchar *
pk_repo_file_plan_get_url (PkRepoFilePlan *plan)
{
	g_return_val_if_fail (PK_IS_REPO_FILE_PLAN (plan), NULL);
	return plan->url;
}

/**
 * pk_repo_file_plan_get_url_host:
 * @plan: a plan
 *
 * Gets the host name from the repository URL. Unlike the names in the
 * [info] table of the file, the host is not just a claim.
 *
 * Returns: the host name
 **/
const gchar *
pk_repo_file_plan_get_url_host (PkRepoFilePlan *plan)
{
	g_return_val_if_fail (PK_IS_REPO_FILE_PLAN (plan), NULL);
	return plan->url_host;
}

/**
 * pk_repo_file_plan_get_keys:
 * @plan: a plan
 *
 * Gets the keys that the repository is signed with.
 *
 * Returns: (transfer none) (element-type PkRepoFileKey): the signing keys
 **/
GPtrArray *
pk_repo_file_plan_get_keys (PkRepoFilePlan *plan)
{
	g_return_val_if_fail (PK_IS_REPO_FILE_PLAN (plan), NULL);
	return plan->keys;
}

/**
 * pk_repo_file_plan_get_extra:
 * @plan: a plan
 *
 * Gets the keys of the section which are meant for the backend, with all
 * os-release variables replaced.
 *
 * Returns: (transfer none): an `a{sv}` dictionary
 **/
GVariant *
pk_repo_file_plan_get_extra (PkRepoFilePlan *plan)
{
	g_return_val_if_fail (PK_IS_REPO_FILE_PLAN (plan), NULL);
	return plan->extra;
}

/**
 * pk_repo_file_is_token:
 * @str: the text to check
 * @len: the number of bytes of @str to look at
 *
 * Checks for a name as used for backends and distributions in a selector:
 * lower-case letters, digits, '_' and '-', starting with a letter or digit.
 *
 * Returns: %TRUE if the first @len bytes of @str form such a name
 **/
static gboolean
pk_repo_file_is_token (const gchar *str, gsize len)
{
	if (len == 0)
		return FALSE;
	for (gsize i = 0; i < len; i++) {
		gchar c = str[i];

		if (g_ascii_islower (c) || g_ascii_isdigit (c))
			continue;
		if (i > 0 && (c == '_' || c == '-'))
			continue;
		return FALSE;
	}
	return TRUE;
}

/**
 * pk_repo_file_is_bare_name:
 * @str: the text to check
 * @len: the number of bytes of @str to look at
 * @max_len: the longest permitted name
 *
 * Checks for a name as used for keys and key tables: a lower-case letter,
 * followed by lower-case letters, digits and '-'.
 *
 * Returns: %TRUE if the first @len bytes of @str form such a name
 **/
static gboolean
pk_repo_file_is_bare_name (const gchar *str, gsize len, gsize max_len)
{
	if (len == 0 || len > max_len || !g_ascii_islower (str[0]))
		return FALSE;
	for (gsize i = 1; i < len; i++) {
		if (!g_ascii_islower (str[i]) && !g_ascii_isdigit (str[i]) && str[i] != '-')
			return FALSE;
	}
	return TRUE;
}

/**
 * pk_repo_file_is_release:
 * @str: the text to check
 *
 * Checks for a release name or number as used in a selector, e.g. "trixie"
 * or "26.04".
 *
 * Returns: %TRUE if @str can be the release part of a selector
 **/
static gboolean
pk_repo_file_is_release (const gchar *str)
{
	if (str[0] == '\0')
		return FALSE;
	for (const gchar *p = str; *p != '\0'; p++) {
		if (!g_ascii_isalnum (*p) && strchr ("._+-", *p) == NULL)
			return FALSE;
	}
	return TRUE;
}

/**
 * pk_repo_file_backend_canonical_name:
 * @backend: the name of a PackageKit backend, e.g. "dnf5"
 *
 * Maps the name of a backend to the name that repository files use for
 * it. The two only differ for the dnf5 backend, which is called "dnf".
 *
 * Returns: the name to use in selectors
 **/
const gchar *
pk_repo_file_backend_canonical_name (const gchar *backend)
{
	if (g_strcmp0 (backend, "dnf5") == 0)
		return "dnf";
	return backend;
}

/**
 * pk_repo_file_find_backend:
 * @backend: the canonical name of a backend
 *
 * Looks up the keys and variables that repository sections of a backend can use.
 *
 * Returns: (nullable): the description of the backend, or %NULL if repository
 *	    files are not supported for it
 **/
static const PkRepoFileBackendSpec *
pk_repo_file_find_backend (const gchar *backend)
{
	for (guint i = 0; i < G_N_ELEMENTS (pk_repo_file_backends); i++) {
		if (g_strcmp0 (pk_repo_file_backends[i].name, backend) == 0)
			return &pk_repo_file_backends[i];
	}
	return NULL;
}

/**
 * pk_repo_file_id_is_valid:
 * @id: (nullable): the text to check
 *
 * Checks for a valid repository ID. The ID is a lower-case reverse-DNS name
 * such as "org.example.product" with two to eight segments. Since each
 * segment starts with a letter or digit, the ID is safe to use as a file
 * name and never is hidden or a path.
 *
 * Returns: %TRUE if @id is a valid repository ID
 **/
gboolean
pk_repo_file_id_is_valid (const gchar *id)
{
	guint segments = 0;
	const gchar *start = id;

	if (id == NULL || strlen (id) > PK_REPO_FILE_MAX_ID_LEN)
		return FALSE;
	for (const gchar *p = id;; p++) {
		if (*p != '.' && *p != '\0')
			continue;
		if (!pk_repo_file_is_token (start, p - start))
			return FALSE;
		segments++;
		if (*p == '\0')
			break;
		start = p + 1;
	}
	return segments >= 2 && segments <= 8;
}

/**
 * pk_repo_file_table_lookup:
 * @table: the table to search
 * @key: the name of the key
 *
 * Finds a key in a table.
 *
 * Returns: (nullable): the key with its value, or %NULL if @table has no such key
 **/
static PkRepoFileEntry *
pk_repo_file_table_lookup (PkRepoFileTable *table, const gchar *key)
{
	for (guint i = 0; i < table->entries->len; i++) {
		PkRepoFileEntry *entry = g_ptr_array_index (table->entries, i);

		if (g_strcmp0 (entry->key, key) == 0)
			return entry;
	}
	return NULL;
}

/**
 * pk_repo_file_find_table:
 * @file: the repository file
 * @kind: the kind of table
 * @name: (nullable): the key name or canonical selector, %NULL for the unnamed kinds
 *
 * Finds a table of the file.
 *
 * Returns: (nullable): the table, or %NULL if the file has none like it
 **/
static PkRepoFileTable *
pk_repo_file_find_table (PkRepoFile *file, PkRepoFileTableKind kind, const gchar *name)
{
	for (guint i = 0; i < file->tables->len; i++) {
		PkRepoFileTable *table = g_ptr_array_index (file->tables, i);

		if (table->kind != kind)
			continue;
		if (kind == PK_REPO_FILE_TABLE_REPO) {
			if (g_strcmp0 (table->selector, name) == 0)
				return table;
		} else if (g_strcmp0 (table->name, name) == 0) {
			return table;
		}
	}
	return NULL;
}

/**
 * pk_repo_file_selector_parse:
 * @table: the table to store the parts of the selector in
 * @selector: the selector as written in the file
 * @error: a #GError, or %NULL
 *
 * Splits a selector into backend, distribution and release. The three
 * permitted forms are "backend.*", "backend.distro.*" and
 * "backend.distro.release". Since a release may contain dots itself, it is
 * everything that follows the second dot.
 *
 * Returns: %TRUE if @selector is well-formed
 **/
static gboolean
pk_repo_file_selector_parse (PkRepoFileTable *table, const gchar *selector, GError **error)
{
	const gchar *distro;
	const gchar *release;
	const gchar *sep;

	sep = strchr (selector, '.');
	if (sep == NULL || !pk_repo_file_is_token (selector, sep - selector))
		goto invalid;
	table->backend = g_strndup (selector, sep - selector);
	if (g_strcmp0 (table->backend, "dnf5") == 0) {
		g_free (table->backend);
		table->backend = g_strdup ("dnf");
	}

	distro = sep + 1;
	if (g_strcmp0 (distro, "*") == 0) {
		table->selector = g_strdup_printf ("%s.*", table->backend);
		return TRUE;
	}
	sep = strchr (distro, '.');
	if (sep == NULL || !pk_repo_file_is_token (distro, sep - distro))
		goto invalid;
	table->distro = g_strndup (distro, sep - distro);

	release = sep + 1;
	if (g_strcmp0 (release, "*") == 0) {
		table->selector = g_strdup_printf ("%s.%s.*", table->backend, table->distro);
		return TRUE;
	}
	if (!pk_repo_file_is_release (release))
		goto invalid;
	table->release = g_strdup (release);
	table->selector = g_strdup_printf ("%s.%s.%s",
					   table->backend,
					   table->distro,
					   table->release);
	return TRUE;

invalid:
	g_set_error (error,
		     PK_REPO_FILE_ERROR,
		     PK_REPO_FILE_ERROR_INVALID,
		     "line %u: '%s' is not a valid selector",
		     table->line,
		     selector);
	return FALSE;
}

/**
 * pk_repo_file_scan_variable:
 * @str: the text, starting at a '$'
 * @allow_os: whether "${NAME}" with an os-release variable is permitted
 * @allow_native: whether the variables of the package manager are permitted
 * @os_var: (out) (optional) (nullable): the os-release variable that was
 *	found, or %NULL for a variable of the package manager
 *
 * Reads the variable reference at the start of @str. Only two shapes exist:
 * "${NAME}" for one of the known os-release variables, and "$releasever" or
 * "$basearch", which must not be followed by a letter, digit, underscore or
 * an os-release reference, since the package manager would otherwise read a
 * different variable.
 *
 * Returns: the length of the reference in bytes, or 0 if there is none that is permitted
 **/
static gsize
pk_repo_file_scan_variable (const gchar *str,
			    gboolean allow_os,
			    gboolean allow_native,
			    const gchar **os_var)
{
	if (os_var != NULL)
		*os_var = NULL;

	if (str[1] == '{') {
		if (!allow_os)
			return 0;
		for (guint i = 0; pk_repo_file_os_vars[i] != NULL; i++) {
			gsize len = strlen (pk_repo_file_os_vars[i]);

			if (strncmp (str + 2, pk_repo_file_os_vars[i], len) != 0 ||
			    str[2 + len] != '}')
				continue;
			if (os_var != NULL)
				*os_var = pk_repo_file_os_vars[i];
			return len + 3;
		}
		return 0;
	}

	if (!allow_native)
		return 0;
	for (guint i = 0; pk_repo_file_native_vars[i] != NULL; i++) {
		gsize len = strlen (pk_repo_file_native_vars[i]);
		gchar next;

		if (strncmp (str + 1, pk_repo_file_native_vars[i], len) != 0)
			continue;
		next = str[1 + len];
		if (g_ascii_isalnum (next) || next == '_')
			continue;

		/* the inserted value would become part of the variable name */
		if (next == '$' && str[2 + len] == '{')
			continue;
		return len + 1;
	}
	return 0;
}

/**
 * pk_repo_file_check_value:
 * @str: the value to check
 * @allow_os: whether "${NAME}" references to os-release are permitted
 * @what: a description of the value for the error message
 * @line: the line of the table that holds the value
 * @error: a #GError, or %NULL
 *
 * Checks a string which is handed to a backend. The value must not be empty
 * and may only consist of characters that have no special meaning in the
 * configuration files of any package manager. In particular it can not
 * contain whitespace, commas or quotes, so that a value always remains a
 * single value in whichever file a backend writes it to.
 *
 * Returns: %TRUE if the value is safe to pass on
 **/
static gboolean
pk_repo_file_check_value (const gchar *str,
			  gboolean allow_os,
			  const gchar *what,
			  guint line,
			  GError **error)
{
	const gchar *p = str;

	if (str[0] == '\0')
		goto invalid;
	while (*p != '\0') {
		if (*p == '$') {
			gsize len = pk_repo_file_scan_variable (p, allow_os, FALSE, NULL);

			if (len == 0)
				goto invalid;
			p += len;
			continue;
		}
		if (!g_ascii_isalnum (*p) && strchr ("._+/:~-", *p) == NULL)
			goto invalid;
		p++;
	}
	return TRUE;

invalid:
	g_set_error (error,
		     PK_REPO_FILE_ERROR,
		     PK_REPO_FILE_ERROR_INVALID,
		     "table at line %u: '%s' is not a valid value for %s",
		     line,
		     str,
		     what);
	return FALSE;
}

/**
 * pk_repo_file_host_len:
 * @str: the text that follows "https://"
 *
 * Checks the host name of a URL. A host consists of at least two labels of
 * lower-case letters, digits and inner hyphens, and its last label starts
 * with a letter, as every top-level domain does. Together with the fact that
 * neither a colon nor an '@' can occur, IP addresses in any notation, ports
 * and user names are all ruled out.
 *
 * Returns: the length of the host name, or 0 if @str does not start with a valid one
 **/
static gsize
pk_repo_file_host_len (const gchar *str)
{
	gsize len = strspn (str, "abcdefghijklmnopqrstuvwxyz0123456789.-");
	guint labels = 0;
	gsize label_start = 0;
	gboolean last_is_name = FALSE;

	if (len == 0 || len > PK_REPO_FILE_MAX_HOST_LEN)
		return 0;
	for (gsize i = 0; i <= len; i++) {
		gsize label_len;

		if (i < len && str[i] != '.')
			continue;
		label_len = i - label_start;
		if (label_len == 0 || label_len > 63)
			return 0;
		if (str[label_start] == '-' || str[i - 1] == '-')
			return 0;
		last_is_name = g_ascii_islower (str[label_start]);
		labels++;
		label_start = i + 1;
	}
	if (labels < 2 || !last_is_name)
		return 0;
	return len;
}

/**
 * pk_repo_file_check_repo_url:
 * @url: the URL to check
 * @allow_os: whether "${NAME}" references to os-release are permitted
 * @allow_native: whether the variables of the package manager are permitted
 * @line: the line of the table that holds the URL
 * @error: a #GError, or %NULL
 *
 * Checks the URL of a repository. Only plain https URLs are accepted: a
 * literal host name, followed by a path of segments made of unreserved
 * characters. There is no port, user name, query, fragment, percent
 * encoding or relative segment, and variables can only occur in the path.
 *
 * Returns: %TRUE if @url is acceptable
 **/
static gboolean
pk_repo_file_check_repo_url (const gchar *url,
			     gboolean allow_os,
			     gboolean allow_native,
			     guint line,
			     GError **error)
{
	const gchar *p;
	const gchar *segment;
	gsize host_len;

	if (!g_str_has_prefix (url, "https://"))
		goto invalid;
	p = url + strlen ("https://");
	host_len = pk_repo_file_host_len (p);
	if (host_len == 0)
		goto invalid;
	p += host_len;
	if (*p == '\0')
		return TRUE;
	if (*p != '/')
		goto invalid;

	/* @p is at the slash in front of the segment that is looked at */
	while (*p == '/') {
		segment = ++p;
		while (*p != '\0' && *p != '/') {
			if (*p == '$') {
				gsize len = pk_repo_file_scan_variable (p,
									allow_os,
									allow_native,
									NULL);

				if (len == 0)
					goto invalid;
				p += len;
				continue;
			}
			if (!g_ascii_isalnum (*p) && strchr ("._~+-", *p) == NULL)
				goto invalid;
			p++;
		}

		/* only the last segment may be empty, for a trailing slash */
		if (p == segment && *p != '\0')
			goto invalid;
		if ((p - segment == 1 && segment[0] == '.') ||
		    (p - segment == 2 && segment[0] == '.' && segment[1] == '.'))
			goto invalid;
	}
	if (*p != '\0')
		goto invalid;
	return TRUE;

invalid:
	g_set_error (error,
		     PK_REPO_FILE_ERROR,
		     PK_REPO_FILE_ERROR_INVALID,
		     "table at line %u: '%s' is not an acceptable repository URL",
		     line,
		     url);
	return FALSE;
}

/**
 * pk_repo_file_check_info_url:
 * @url: the URL to check
 * @key: the key that holds the URL
 * @error: a #GError, or %NULL
 *
 * Checks a URL which is only shown to the user, such as the homepage of the
 * vendor. It must be an https URL with a literal host name; path, query and
 * fragment are limited to characters that are harmless to display.
 *
 * Returns: %TRUE if @url is acceptable
 **/
static gboolean
pk_repo_file_check_info_url (const gchar *url, const gchar *key, GError **error)
{
	const gchar *p;
	gsize host_len;

	if (!g_str_has_prefix (url, "https://"))
		goto invalid;
	p = url + strlen ("https://");
	host_len = pk_repo_file_host_len (p);
	if (host_len == 0)
		goto invalid;
	p += host_len;
	if (*p != '\0' && *p != '/' && *p != '?' && *p != '#')
		goto invalid;
	for (; *p != '\0'; p++) {
		if (!g_ascii_isalnum (*p) && strchr ("._~+%/=&;:@,!?#-", *p) == NULL)
			goto invalid;
	}
	return TRUE;

invalid:
	g_set_error (error,
		     PK_REPO_FILE_ERROR,
		     PK_REPO_FILE_ERROR_INVALID,
		     "'%s' is not an acceptable URL for %s",
		     url,
		     key);
	return FALSE;
}

/**
 * pk_repo_file_unichar_is_blank:
 * @c: a Unicode character
 *
 * Tells whether a character is displayed as nothing, without being a control
 * or format character by its Unicode category. These are fillers, the
 * braille pattern without dots, variation selectors and a few others.
 *
 * Returns: %TRUE if @c is invisible
 **/
static gboolean
pk_repo_file_unichar_is_blank (gunichar c)
{
	/* clang-format off */
	static const struct {
		gunichar first;
		gunichar last;
	} ranges[] = {
		{ 0x034f,  0x034f },	/* combining grapheme joiner */
		{ 0x115f,  0x1160 },	/* Hangul fillers */
		{ 0x17b4,  0x17b5 },	/* Khmer inherent vowels */
		{ 0x180b,  0x180f },	/* Mongolian variation selectors */
		{ 0x2800,  0x2800 },	/* braille pattern blank */
		{ 0x3164,  0x3164 },	/* Hangul filler */
		{ 0xfe00,  0xfe0f },	/* variation selectors */
		{ 0xffa0,  0xffa0 },	/* halfwidth Hangul filler */
		{ 0xfffc,  0xfffc },	/* object replacement character */
		{ 0x16fe4, 0x16fe4 },	/* Khitan small script filler */
		{ 0xe0100, 0xe01ef },	/* variation selectors supplement */
	};
	/* clang-format on */

	for (guint i = 0; i < G_N_ELEMENTS (ranges); i++) {
		if (c >= ranges[i].first && c <= ranges[i].last)
			return TRUE;
	}
	return FALSE;
}

/**
 * pk_repo_file_check_label:
 * @str: the text to check
 * @key: the key that holds the text
 * @error: a #GError, or %NULL
 *
 * Checks a text that is shown to the user verbatim, like the name of the
 * vendor. The text is short, has no markup characters and no odd spacing.
 * Unicode format characters, which include the bidirectional controls, are
 * refused, as they allow text to be displayed differently from how it is
 * stored. So are characters that are known to be invisible, and combining
 * marks without a character in front of them, so that a name can not look
 * empty.
 *
 * Returns: %TRUE if @str is safe to display
 **/
static gboolean
pk_repo_file_check_label (const gchar *str, const gchar *key, GError **error)
{
	glong chars = g_utf8_strlen (str, -1);
	gunichar previous = 0;

	if (chars == 0 || chars > PK_REPO_FILE_MAX_LABEL_CHARS)
		goto invalid;
	if (str[0] == ' ' || str[strlen (str) - 1] == ' ')
		goto invalid;
	for (const gchar *p = str; *p != '\0'; p = g_utf8_next_char (p)) {
		gunichar c = g_utf8_get_char (p);

		if (c == ' ') {
			if (previous == ' ')
				goto invalid;
		} else if (c == '<' || c == '>' || c == '&' || c == '$') {
			goto invalid;
		} else {
			switch (g_unichar_type (c)) {
			case G_UNICODE_CONTROL:
			case G_UNICODE_FORMAT:
			case G_UNICODE_UNASSIGNED:
			case G_UNICODE_PRIVATE_USE:
			case G_UNICODE_SURROGATE:
			case G_UNICODE_LINE_SEPARATOR:
			case G_UNICODE_PARAGRAPH_SEPARATOR:
			case G_UNICODE_SPACE_SEPARATOR:
				goto invalid;
			default:
				break;
			}
			if (pk_repo_file_unichar_is_blank (c))
				goto invalid;

			/* a combining mark needs a character to attach to */
			if (g_unichar_ismark (c) && (previous == 0 || previous == ' '))
				goto invalid;
		}
		previous = c;
	}
	return TRUE;

invalid:
	g_set_error (error,
		     PK_REPO_FILE_ERROR,
		     PK_REPO_FILE_ERROR_INVALID,
		     "the value of %s in [info] can not be used as a display text",
		     key);
	return FALSE;
}

/**
 * pk_repo_file_check_armor:
 * @data: the content of a key table
 * @table: the key table, for the error message
 * @error: a #GError, or %NULL
 *
 * Checks that the key material has the outer shape of exactly one
 * ASCII-armored OpenPGP public key block: the BEGIN line, optional armor
 * headers, one empty line, the base64 lines and the END line. Whether the
 * block holds a usable key is for the package manager to decide.
 *
 * The strict shape matters, since backends embed the block into their own
 * configuration files: a second block or a stray line could be read as
 * something else there.
 *
 * Returns: %TRUE if @data looks like one armored public key
 **/
static gboolean
pk_repo_file_check_armor (const gchar *data, PkRepoFileTable *table, GError **error)
{
	g_auto(GStrv) lines = g_strsplit (data, "\n", -1);
	guint n_lines = g_strv_length (lines);
	guint i = 1;
	guint body_lines = 0;

	/* the text ends in a newline, so the last element is empty */
	if (n_lines < 5 || lines[n_lines - 1][0] != '\0')
		goto invalid;
	if (g_strcmp0 (lines[0], PK_REPO_FILE_ARMOR_BEGIN) != 0 ||
	    g_strcmp0 (lines[n_lines - 2], PK_REPO_FILE_ARMOR_END) != 0)
		goto invalid;

	/* armor headers such as "Comment: text", up to the empty line */
	for (; i < n_lines - 2 && lines[i][0] != '\0'; i++) {
		gsize name_len = strspn (
		    lines[i],
		    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-");

		if (!g_ascii_isalpha (lines[i][0]) || !g_str_has_prefix (lines[i] + name_len, ": "))
			goto invalid;
	}
	if (i >= n_lines - 2)
		goto invalid;

	for (i++; i < n_lines - 2; i++) {
		gsize len = strlen (lines[i]);

		if (len == 0 || len > PK_REPO_FILE_MAX_ARMOR_LINE)
			goto invalid;
		if (strspn (lines[i],
			    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/=") !=
		    len)
			goto invalid;
		body_lines++;
	}
	if (body_lines == 0)
		goto invalid;
	return TRUE;

invalid:
	g_set_error (error,
		     PK_REPO_FILE_ERROR,
		     PK_REPO_FILE_ERROR_INVALID,
		     "the data of [key.%s] is not a single armored OpenPGP public key block",
		     table->name);
	return FALSE;
}

/**
 * pk_repo_file_entry_require:
 * @table: the table to search
 * @key: the name of the key
 * @type: the type the value must have
 * @table_name: the name of the table, for the error message
 * @error: a #GError, or %NULL
 *
 * Finds a key that a table must have, and checks the type of its value.
 *
 * Returns: (nullable): the key with its value, or %NULL with @error set
 **/
static PkRepoFileEntry *
pk_repo_file_entry_require (PkRepoFileTable *table,
			    const gchar *key,
			    PkRepoFileValueType type,
			    const gchar *table_name,
			    GError **error)
{
	PkRepoFileEntry *entry = pk_repo_file_table_lookup (table, key);

	if (entry == NULL) {
		g_set_error (error,
			     PK_REPO_FILE_ERROR,
			     PK_REPO_FILE_ERROR_INVALID,
			     "the table %s at line %u lacks the key '%s'",
			     table_name,
			     table->line,
			     key);
		return NULL;
	}
	if (entry->type != type) {
		g_set_error (error,
			     PK_REPO_FILE_ERROR,
			     PK_REPO_FILE_ERROR_INVALID,
			     "the key '%s' of the table %s at line %u has the wrong type",
			     key,
			     table_name,
			     table->line);
		return NULL;
	}
	return entry;
}

/**
 * pk_repo_file_validate_pkgrepo:
 * @file: the repository file
 * @table: the [pkgrepo] table
 * @error: a #GError, or %NULL
 *
 * Reads the format version of the file. A file of a version other than the
 * known ones is remembered as such, so that reading can go on up to the
 * [info] table, which tells the user where to find help.
 *
 * Returns: %TRUE if the table is acceptable
 **/
static gboolean
pk_repo_file_validate_pkgrepo (PkRepoFile *file, PkRepoFileTable *table, GError **error)
{
	PkRepoFileEntry *entry;

	entry = pk_repo_file_entry_require (table,
					    "format",
					    PK_REPO_FILE_VALUE_INTEGER,
					    "[pkgrepo]",
					    error);
	if (entry == NULL)
		return FALSE;

	/* there is no version 0, so such a file is as unknown as one of a later version */
	file->format = entry->integer;
	file->too_new = entry->integer == 0 || entry->integer > PK_REPO_FILE_FORMAT_VERSION;
	return TRUE;
}

/**
 * pk_repo_file_validate_info:
 * @file: the repository file
 * @table: the [info] table
 * @error: a #GError, or %NULL
 *
 * Checks the table that describes the repository and its vendor, and makes
 * its values available through the accessors of @file.
 *
 * Returns: %TRUE if the table is acceptable
 **/
static gboolean
pk_repo_file_validate_info (PkRepoFile *file, PkRepoFileTable *table, GError **error)
{
	PkRepoFileEntry *id;
	PkRepoFileEntry *name;
	PkRepoFileEntry *vendor;
	PkRepoFileEntry *homepage;
	PkRepoFileEntry *help_url;
	PkRepoFileEntry *suggested;

	id = pk_repo_file_entry_require (table, "id", PK_REPO_FILE_VALUE_STRING, "[info]", error);
	if (id == NULL)
		return FALSE;
	if (!pk_repo_file_id_is_valid (id->str)) {
		g_set_error (error,
			     PK_REPO_FILE_ERROR,
			     PK_REPO_FILE_ERROR_INVALID,
			     "'%s' is not a valid repository ID, a reverse-DNS name is required",
			     id->str);
		return FALSE;
	}

	name = pk_repo_file_entry_require (table,
					   "name",
					   PK_REPO_FILE_VALUE_STRING,
					   "[info]",
					   error);
	if (name == NULL || !pk_repo_file_check_label (name->str, "name", error))
		return FALSE;
	vendor = pk_repo_file_entry_require (table,
					     "vendor",
					     PK_REPO_FILE_VALUE_STRING,
					     "[info]",
					     error);
	if (vendor == NULL || !pk_repo_file_check_label (vendor->str, "vendor", error))
		return FALSE;

	homepage = pk_repo_file_entry_require (table,
					       "homepage",
					       PK_REPO_FILE_VALUE_STRING,
					       "[info]",
					       error);
	if (homepage == NULL || !pk_repo_file_check_info_url (homepage->str, "homepage", error))
		return FALSE;
	help_url = pk_repo_file_entry_require (table,
					       "help-url",
					       PK_REPO_FILE_VALUE_STRING,
					       "[info]",
					       error);
	if (help_url == NULL || !pk_repo_file_check_info_url (help_url->str, "help-url", error))
		return FALSE;

	suggested = pk_repo_file_table_lookup (table, "suggested-packages");
	if (suggested != NULL) {
		if (suggested->type != PK_REPO_FILE_VALUE_ARRAY ||
		    g_strv_length (suggested->array) > PK_REPO_FILE_MAX_SUGGESTED)
			goto invalid_suggested;
		for (guint i = 0; suggested->array[i] != NULL; i++) {
			const gchar *pkg = suggested->array[i];
			gsize len = strlen (pkg);

			if (len == 0 || len > 128 || !g_ascii_isalnum (pkg[0]))
				goto invalid_suggested;
			for (gsize j = 1; j < len; j++) {
				if (!g_ascii_isalnum (pkg[j]) && strchr (".+_-", pkg[j]) == NULL)
					goto invalid_suggested;
			}
		}
		file->suggested_packages = g_strdupv (suggested->array);
	} else {
		file->suggested_packages = g_new0 (gchar *, 1);
	}

	file->id = id->str;
	file->name = name->str;
	file->vendor = vendor->str;
	file->homepage = homepage->str;
	file->help_url = help_url->str;
	file->has_info = TRUE;
	return TRUE;

invalid_suggested:
	g_set_error_literal (error,
			     PK_REPO_FILE_ERROR,
			     PK_REPO_FILE_ERROR_INVALID,
			     "suggested-packages in [info] is not a list of package names");
	return FALSE;
}

/**
 * pk_repo_file_validate_key:
 * @table: a [key.NAME] table
 * @error: a #GError, or %NULL
 *
 * Checks a table that holds a signing key. A type that is not known is
 * accepted here; it only becomes an error once a section that refers to
 * the key is actually used.
 *
 * Returns: %TRUE if the table is acceptable
 **/
static gboolean
pk_repo_file_validate_key (PkRepoFileTable *table, GError **error)
{
	PkRepoFileEntry *type;
	PkRepoFileEntry *data;

	type = pk_repo_file_entry_require (table,
					   "type",
					   PK_REPO_FILE_VALUE_STRING,
					   "[key]",
					   error);
	if (type == NULL)
		return FALSE;
	if (!pk_repo_file_is_bare_name (type->str, strlen (type->str), PK_REPO_FILE_MAX_NAME_LEN)) {
		g_set_error (error,
			     PK_REPO_FILE_ERROR,
			     PK_REPO_FILE_ERROR_INVALID,
			     "'%s' is not a valid key type in [key.%s]",
			     type->str,
			     table->name);
		return FALSE;
	}
	data = pk_repo_file_entry_require (table, "data", PK_REPO_FILE_VALUE_TEXT, "[key]", error);
	if (data == NULL)
		return FALSE;
	if (g_strcmp0 (type->str, "openpgp") == 0)
		return pk_repo_file_check_armor (data->str, table, error);
	return TRUE;
}

/**
 * pk_repo_file_validate_repo_entry:
 * @table: a [repo."SELECTOR"] table
 * @entry: one key of @table that has no meaning to the daemon
 * @spec: the description of the backend the table is for
 * @error: a #GError, or %NULL
 *
 * Checks a key that is handed to the backend. Keys the backend is known to
 * use must have the expected type. Any other key is accepted as long as
 * its value is one a backend could safely write to a configuration file,
 * since later versions of a backend may define more keys.
 *
 * Returns: %TRUE if the key is acceptable
 **/
static gboolean
pk_repo_file_validate_repo_entry (PkRepoFileTable *table,
				  PkRepoFileEntry *entry,
				  const PkRepoFileBackendSpec *spec,
				  GError **error)
{
	gboolean is_apt = g_strcmp0 (spec->name, "apt") == 0;

	for (guint i = 0; spec->keys[i].name != NULL; i++) {
		if (g_strcmp0 (spec->keys[i].name, entry->key) != 0)
			continue;
		if (spec->keys[i].type != entry->type) {
			g_set_error (error,
				     PK_REPO_FILE_ERROR,
				     PK_REPO_FILE_ERROR_INVALID,
				     "table at line %u: the key '%s' has the wrong type",
				     table->line,
				     entry->key);
			return FALSE;
		}
		break;
	}

	switch (entry->type) {
	case PK_REPO_FILE_VALUE_STRING:
		return pk_repo_file_check_value (entry->str, TRUE, entry->key, table->line, error);
	case PK_REPO_FILE_VALUE_ARRAY: {
		guint n_items = g_strv_length (entry->array);
		gboolean is_architectures = is_apt && g_strcmp0 (entry->key, "architectures") == 0;
		gboolean is_suites = is_apt && g_strcmp0 (entry->key, "suites") == 0;

		if (n_items == 0 || n_items > PK_REPO_FILE_MAX_VALUE_ITEMS) {
			g_set_error (error,
				     PK_REPO_FILE_ERROR,
				     PK_REPO_FILE_ERROR_INVALID,
				     "table at line %u: the key '%s' must list 1 to %u values",
				     table->line,
				     entry->key,
				     PK_REPO_FILE_MAX_VALUE_ITEMS);
			return FALSE;
		}
		for (guint i = 0; i < n_items; i++) {
			const gchar *item = entry->array[i];

			/* an architecture is never derived from os-release */
			if (!pk_repo_file_check_value (item,
						       !is_architectures,
						       entry->key,
						       table->line,
						       error))
				return FALSE;

			if (is_architectures &&
			    (strlen (item) > PK_REPO_FILE_MAX_NAME_LEN ||
			     strspn (item, "abcdefghijklmnopqrstuvwxyz0123456789-") !=
				 strlen (item) ||
			     item[0] == '-')) {
				g_set_error (error,
					     PK_REPO_FILE_ERROR,
					     PK_REPO_FILE_ERROR_INVALID,
					     "table at line %u: '%s' is not an architecture name",
					     table->line,
					     item);
				return FALSE;
			}

			/* a suite that ends in a slash denotes a flat repository, which has no components */
			if (is_suites &&
			    (strstr (item, "..") != NULL || g_str_has_suffix (item, "/") ||
			     g_str_has_prefix (item, "/"))) {
				g_set_error (error,
					     PK_REPO_FILE_ERROR,
					     PK_REPO_FILE_ERROR_INVALID,
					     "table at line %u: '%s' is not a supported suite",
					     table->line,
					     item);
				return FALSE;
			}
		}
		return TRUE;
	}
	case PK_REPO_FILE_VALUE_BOOLEAN:
	case PK_REPO_FILE_VALUE_INTEGER:
		return TRUE;
	default:
		g_set_error (error,
			     PK_REPO_FILE_ERROR,
			     PK_REPO_FILE_ERROR_INVALID,
			     "table at line %u: the key '%s' has an unsupported type",
			     table->line,
			     entry->key);
		return FALSE;
	}
}

/**
 * pk_repo_file_validate_repo:
 * @table: a [repo."SELECTOR"] table
 * @error: a #GError, or %NULL
 *
 * Checks the section for one backend, distribution and release. A section
 * for a backend that is not known is left alone: it can never be selected,
 * and it must not make the file unusable on systems where it is irrelevant.
 *
 * Returns: %TRUE if the table is acceptable
 **/
static gboolean
pk_repo_file_validate_repo (PkRepoFileTable *table, GError **error)
{
	const PkRepoFileBackendSpec *spec = pk_repo_file_find_backend (table->backend);
	PkRepoFileEntry *keys;
	PkRepoFileEntry *url;
	PkRepoFileEntry *derivatives;
	guint n_keys;

	if (spec == NULL)
		return TRUE;

	keys = pk_repo_file_entry_require (table,
					   "keys",
					   PK_REPO_FILE_VALUE_ARRAY,
					   "[repo]",
					   error);
	if (keys == NULL)
		return FALSE;
	n_keys = g_strv_length (keys->array);
	if (n_keys == 0 || n_keys > PK_REPO_FILE_MAX_SIGNING_KEYS) {
		g_set_error (error,
			     PK_REPO_FILE_ERROR,
			     PK_REPO_FILE_ERROR_INVALID,
			     "table at line %u: 'keys' must name 1 to %u key tables",
			     table->line,
			     PK_REPO_FILE_MAX_SIGNING_KEYS);
		return FALSE;
	}
	for (guint i = 0; i < n_keys; i++) {
		const gchar *name = keys->array[i];

		if (!pk_repo_file_is_bare_name (name, strlen (name), PK_REPO_FILE_MAX_NAME_LEN) ||
		    g_strv_contains ((const gchar *const *) keys->array + i + 1, name)) {
			g_set_error (error,
				     PK_REPO_FILE_ERROR,
				     PK_REPO_FILE_ERROR_INVALID,
				     "table at line %u: '%s' can not be used in 'keys'",
				     table->line,
				     name);
			return FALSE;
		}
	}

	url = pk_repo_file_entry_require (table, "url", PK_REPO_FILE_VALUE_STRING, "[repo]", error);
	if (url == NULL)
		return FALSE;
	if (!pk_repo_file_check_repo_url (url->str, TRUE, spec->native_vars, table->line, error))
		return FALSE;

	derivatives = pk_repo_file_table_lookup (table, "derivatives");
	if (derivatives != NULL) {
		if (derivatives->type != PK_REPO_FILE_VALUE_BOOLEAN || table->distro == NULL ||
		    table->release != NULL) {
			g_set_error (
			    error,
			    PK_REPO_FILE_ERROR,
			    PK_REPO_FILE_ERROR_INVALID,
			    "table at line %u: 'derivatives' is a boolean for selectors of "
			    "the form 'backend.distro.*'",
			    table->line);
			return FALSE;
		}
	}

	for (guint i = 0; spec->keys[i].name != NULL; i++) {
		if (!spec->keys[i].mandatory)
			continue;
		if (pk_repo_file_entry_require (table,
						spec->keys[i].name,
						spec->keys[i].type,
						"[repo]",
						error) == NULL)
			return FALSE;
	}
	for (guint i = 0; i < table->entries->len; i++) {
		PkRepoFileEntry *entry = g_ptr_array_index (table->entries, i);

		if (entry == keys || entry == url || entry == derivatives)
			continue;
		if (!pk_repo_file_validate_repo_entry (table, entry, spec, error))
			return FALSE;
	}
	return TRUE;
}

/**
 * pk_repo_file_validate_table:
 * @file: the repository file
 * @table: (nullable): a table of which all keys have been read
 * @error: a #GError, or %NULL
 *
 * Checks the meaning of a table once it is complete. The first two tables
 * keep their meaning in every version of the format. The rules for all
 * others apply to the known format version only, so in a newer file they
 * are not looked at.
 *
 * Returns: %TRUE if the table is acceptable
 **/
static gboolean
pk_repo_file_validate_table (PkRepoFile *file, PkRepoFileTable *table, GError **error)
{
	if (table == NULL)
		return TRUE;

	switch (table->kind) {
	case PK_REPO_FILE_TABLE_PKGREPO:
		return pk_repo_file_validate_pkgrepo (file, table, error);
	case PK_REPO_FILE_TABLE_INFO:
		return pk_repo_file_validate_info (file, table, error);
	case PK_REPO_FILE_TABLE_KEY:
		if (file->too_new)
			return TRUE;
		return pk_repo_file_validate_key (table, error);
	case PK_REPO_FILE_TABLE_REPO:
		if (file->too_new)
			return TRUE;
		return pk_repo_file_validate_repo (table, error);
	default:
		g_assert_not_reached ();
	}
}

/**
 * pk_repo_file_validate_references:
 * @file: the repository file, of which all tables have been read
 * @error: a #GError, or %NULL
 *
 * Checks that every key a repository section refers to is defined by the
 * file. Key tables may follow the sections that use them, which is why the check
 * can only happen at the end.
 *
 * Returns: %TRUE if all references can be resolved
 **/
static gboolean
pk_repo_file_validate_references (PkRepoFile *file, GError **error)
{
	for (guint i = 0; i < file->tables->len; i++) {
		PkRepoFileTable *table = g_ptr_array_index (file->tables, i);
		PkRepoFileEntry *keys;

		if (table->kind != PK_REPO_FILE_TABLE_REPO ||
		    pk_repo_file_find_backend (table->backend) == NULL)
			continue;
		keys = pk_repo_file_table_lookup (table, "keys");
		if (keys == NULL || keys->type != PK_REPO_FILE_VALUE_ARRAY)
			continue;
		for (guint j = 0; keys->array[j] != NULL; j++) {
			if (pk_repo_file_find_table (file,
						     PK_REPO_FILE_TABLE_KEY,
						     keys->array[j]) != NULL)
				continue;
			g_set_error (error,
				     PK_REPO_FILE_ERROR,
				     PK_REPO_FILE_ERROR_INVALID,
				     "table at line %u: there is no [key.%s] table",
				     table->line,
				     keys->array[j]);
			return FALSE;
		}
	}
	return TRUE;
}

/**
 * pk_repo_file_skip_spaces:
 * @p: the current position
 * @eol: the end of the line
 *
 * Moves over spaces. The space is the only whitespace that the format has
 * within a line.
 *
 * Returns: the position of the next byte that is not a space, or @eol
 **/
static const gchar *
pk_repo_file_skip_spaces (const gchar *p, const gchar *eol)
{
	while (p < eol && *p == ' ')
		p++;
	return p;
}

/**
 * pk_repo_file_line_ends:
 * @p: the position behind the last thing that was read on the line
 * @eol: the end of the line
 *
 * Checks that nothing but spaces and an optional comment remains on a
 * line. A comment starts with '#' and consists of printable ASCII.
 *
 * Returns: %TRUE if the rest of the line is empty or a comment
 **/
static gboolean
pk_repo_file_line_ends (const gchar *p, const gchar *eol)
{
	p = pk_repo_file_skip_spaces (p, eol);
	if (p == eol)
		return TRUE;
	if (*p != '#')
		return FALSE;
	for (; p < eol; p++) {
		if (*p < 0x20 || *p > 0x7e)
			return FALSE;
	}
	return TRUE;
}

/**
 * pk_repo_file_read_string:
 * @pos: (inout): the position of the opening quote; on success the position
 *	behind the closing quote
 * @eol: the end of the line
 * @allow_unicode: whether characters outside of ASCII are permitted
 *
 * Reads a double-quoted string. It ends on the same line, and a backslash
 * can only stand in front of another backslash or a double quote.
 *
 * Returns: (transfer full) (nullable): the text of the string, or %NULL if it is malformed
 **/
static gchar *
pk_repo_file_read_string (const gchar **pos, const gchar *eol, gboolean allow_unicode)
{
	g_autoptr(GString) str = g_string_new (NULL);
	const gchar *p = *pos + 1;

	for (;;) {
		guchar c;

		if (p >= eol)
			return NULL;
		c = (guchar) *p;
		if (c == '"')
			break;
		if (c == '\\') {
			if (p + 1 >= eol || (p[1] != '\\' && p[1] != '"'))
				return NULL;
			p++;
			c = (guchar) *p;
		} else if (c < 0x20 || c == 0x7f || (c >= 0x80 && !allow_unicode)) {
			return NULL;
		}
		g_string_append_c (str, (gchar) c);
		if (str->len > PK_REPO_FILE_MAX_STRING_LEN)
			return NULL;
		p++;
	}
	*pos = p + 1;
	return g_string_free (g_steal_pointer (&str), FALSE);
}

/**
 * pk_repo_file_read_array:
 * @pos: (inout): the position of the opening bracket; on success the
 *	position behind the closing bracket
 * @eol: the end of the line
 *
 * Reads a list of strings, which is written on one line and has no
 * trailing comma.
 *
 * Returns: (transfer full) (nullable): the strings, or %NULL if the list is malformed
 **/
static gchar **
pk_repo_file_read_array (const gchar **pos, const gchar *eol)
{
	g_autoptr(GPtrArray) items = g_ptr_array_new_with_free_func (g_free);
	const gchar *p = pk_repo_file_skip_spaces (*pos + 1, eol);

	if (p < eol && *p == ']') {
		*pos = p + 1;
		return g_new0 (gchar *, 1);
	}
	for (;;) {
		gchar *item;

		if (p >= eol || *p != '"' || items->len >= PK_REPO_FILE_MAX_ARRAY_ITEMS)
			return NULL;
		item = pk_repo_file_read_string (&p, eol, FALSE);
		if (item == NULL)
			return NULL;
		g_ptr_array_add (items, item);

		p = pk_repo_file_skip_spaces (p, eol);
		if (p >= eol)
			return NULL;
		if (*p == ']')
			break;
		if (*p != ',')
			return NULL;
		p = pk_repo_file_skip_spaces (p + 1, eol);
	}
	*pos = p + 1;
	g_ptr_array_add (items, NULL);
	return (gchar **) g_ptr_array_free (g_steal_pointer (&items), FALSE);
}

/**
 * pk_repo_file_read_text:
 * @pos: (inout): the start of the line that follows the opening delimiter;
 *	on success the start of the line that follows the closing delimiter
 * @end: the end of the data
 * @line: (inout): the number of the line at @pos
 *
 * Reads the lines of a multi-line literal string, up to a line that starts
 * with the three apostrophes of the closing delimiter and holds nothing
 * else but an optional comment.
 *
 * TOML ends such a string at the first three apostrophes it finds, wherever
 * they are. So that no file can be read in two ways, the text itself must
 * not contain any apostrophe at all. Apart from that it is taken verbatim,
 * and must be printable ASCII.
 *
 * Returns: (transfer full) (nullable): the text including the final newline,
 *	    or %NULL if the string is malformed or does not end
 **/
static gchar *
pk_repo_file_read_text (const gchar **pos, const gchar *end, guint *line)
{
	g_autoptr(GString) text = g_string_new (NULL);
	const gchar *p = *pos;

	while (p < end) {
		const gchar *eol = memchr (p, '\n', end - p);

		if (eol == NULL)
			eol = end;
		if (eol - p >= 3 && strncmp (p, "'''", 3) == 0) {
			if (!pk_repo_file_line_ends (p + 3, eol))
				return NULL;
			*pos = eol < end ? eol + 1 : end;
			return g_string_free (g_steal_pointer (&text), FALSE);
		}

		/* without a newline the string can not be closed anymore */
		if (eol == end)
			return NULL;
		for (const gchar *c = p; c < eol; c++) {
			if (*c < 0x20 || *c > 0x7e || *c == '\'')
				return NULL;
		}
		g_string_append_len (text, p, eol - p + 1);
		if (text->len > PK_REPO_FILE_MAX_TEXT_LEN)
			return NULL;
		p = eol + 1;
		(*line)++;
	}
	return NULL;
}

/**
 * pk_repo_file_read_header:
 * @file: the repository file
 * @p: the position of the opening bracket
 * @eol: the end of the line
 * @line: the number of the line
 * @error: a #GError, or %NULL
 *
 * Reads a table header and adds the new, still empty table to @file. The
 * four kinds of header are [pkgrepo], [info], [key.NAME] and
 * [repo."SELECTOR"], and no spaces are permitted within the brackets.
 *
 * Returns: (transfer none) (nullable): the new table, or %NULL with @error set
 **/
static PkRepoFileTable *
pk_repo_file_read_header (PkRepoFile *file,
			  const gchar *p,
			  const gchar *eol,
			  guint line,
			  GError **error)
{
	g_autoptr(PkRepoFileTable) table = NULL;
	const gchar *close = memchr (p, ']', eol - p);
	gsize len;

	if (close == NULL || !pk_repo_file_line_ends (close + 1, eol))
		goto malformed;
	if (file->tables->len >= PK_REPO_FILE_MAX_TABLES) {
		g_set_error (error,
			     PK_REPO_FILE_ERROR,
			     PK_REPO_FILE_ERROR_INVALID,
			     "line %u: the file has more than %u tables",
			     line,
			     PK_REPO_FILE_MAX_TABLES);
		return NULL;
	}

	/* the text between the brackets */
	p++;
	len = close - p;

	table = g_new0 (PkRepoFileTable, 1);
	table->line = line;
	table->entries = g_ptr_array_new_with_free_func ((GDestroyNotify) pk_repo_file_entry_free);

	if (len == strlen ("pkgrepo") && strncmp (p, "pkgrepo", len) == 0) {
		table->kind = PK_REPO_FILE_TABLE_PKGREPO;
	} else if (len == strlen ("info") && strncmp (p, "info", len) == 0) {
		table->kind = PK_REPO_FILE_TABLE_INFO;
	} else if (len > strlen ("key.") && strncmp (p, "key.", strlen ("key.")) == 0) {
		p += strlen ("key.");
		len -= strlen ("key.");
		if (!pk_repo_file_is_bare_name (p, len, PK_REPO_FILE_MAX_NAME_LEN))
			goto malformed;
		table->kind = PK_REPO_FILE_TABLE_KEY;
		table->name = g_strndup (p, len);
	} else if (len > strlen ("repo.\"\"") && strncmp (p, "repo.\"", strlen ("repo.\"")) == 0 &&
		   close[-1] == '"') {
		p += strlen ("repo.\"");
		len -= strlen ("repo.\"\"");
		if (len > PK_REPO_FILE_MAX_SELECTOR_LEN)
			goto malformed;

		/* the character check also excludes quotes and backslashes */
		for (gsize i = 0; i < len; i++) {
			if (!g_ascii_isalnum (p[i]) && strchr ("._+*-", p[i]) == NULL)
				goto malformed;
		}
		table->kind = PK_REPO_FILE_TABLE_REPO;
		table->name = g_strndup (p, len);
		if (!pk_repo_file_selector_parse (table, table->name, error))
			return NULL;
	} else {
		goto malformed;
	}

	/* the first two tables are fixed, so that the start of a file reads the same in all versions */
	if ((file->tables->len == 0) != (table->kind == PK_REPO_FILE_TABLE_PKGREPO) ||
	    (file->tables->len == 1) != (table->kind == PK_REPO_FILE_TABLE_INFO)) {
		g_set_error (error,
			     PK_REPO_FILE_ERROR,
			     PK_REPO_FILE_ERROR_INVALID,
			     "line %u: the file must start with [pkgrepo], followed by [info], "
			     "and have each of them once",
			     line);
		return NULL;
	}
	if (table->kind == PK_REPO_FILE_TABLE_KEY || table->kind == PK_REPO_FILE_TABLE_REPO) {
		const gchar *name = table->kind == PK_REPO_FILE_TABLE_REPO ? table->selector
									   : table->name;

		if (pk_repo_file_find_table (file, table->kind, name) != NULL) {
			g_set_error (error,
				     PK_REPO_FILE_ERROR,
				     PK_REPO_FILE_ERROR_INVALID,
				     "line %u: the table '%s' is defined twice",
				     line,
				     name);
			return NULL;
		}
	}

	g_ptr_array_add (file->tables, table);
	return g_steal_pointer (&table);

malformed:
	g_set_error (error,
		     PK_REPO_FILE_ERROR,
		     PK_REPO_FILE_ERROR_INVALID,
		     "line %u: not a valid table header",
		     line);
	return NULL;
}

/**
 * pk_repo_file_read_entry:
 * @table: the table the key belongs to
 * @pos: (inout): the start of the key; on success the start of the next line
 * @end: the end of the data
 * @line: (inout): the number of the line at @pos; on success the number of
 *	the last line that was read
 * @error: a #GError, or %NULL
 *
 * Reads a "key = value" line and adds it to @table. The value is a string,
 * a multi-line literal string, a boolean, an integer or a list of strings.
 *
 * Returns: %TRUE if the line was read
 **/
static gboolean
pk_repo_file_read_entry (PkRepoFileTable *table,
			 const gchar **pos,
			 const gchar *end,
			 guint *line,
			 GError **error)
{
	g_autoptr(PkRepoFileEntry) entry = g_new0 (PkRepoFileEntry, 1);
	const gchar *p = *pos;
	const gchar *eol = memchr (p, '\n', end - p);
	const gchar *next;
	const gchar *key_end;
	const gchar *reason = "not a valid key and value";
	guint first_line = *line;

	if (eol == NULL)
		eol = end;
	next = eol < end ? eol + 1 : end;

	key_end = p;
	while (key_end < eol &&
	       (g_ascii_islower (*key_end) || g_ascii_isdigit (*key_end) || *key_end == '-'))
		key_end++;
	if (!pk_repo_file_is_bare_name (p, key_end - p, PK_REPO_FILE_MAX_KEY_LEN))
		goto malformed;
	entry->key = g_strndup (p, key_end - p);
	if (pk_repo_file_table_lookup (table, entry->key) != NULL) {
		reason = "the key is set twice";
		goto malformed;
	}
	if (table->entries->len >= PK_REPO_FILE_MAX_KEYS) {
		reason = "too many keys in one table";
		goto malformed;
	}

	p = pk_repo_file_skip_spaces (key_end, eol);
	if (p >= eol || *p != '=')
		goto malformed;
	p = pk_repo_file_skip_spaces (p + 1, eol);
	if (p >= eol)
		goto malformed;

	if (*p == '"') {
		/* only the two display texts may hold more than ASCII */
		gboolean allow_unicode = table->kind == PK_REPO_FILE_TABLE_INFO &&
					 (g_strcmp0 (entry->key, "name") == 0 ||
					  g_strcmp0 (entry->key, "vendor") == 0);

		entry->type = PK_REPO_FILE_VALUE_STRING;
		entry->str = pk_repo_file_read_string (&p, eol, allow_unicode);
		if (entry->str == NULL) {
			reason = "not a valid string";
			goto malformed;
		}
	} else if (eol - p >= 3 && strncmp (p, "'''", 3) == 0) {
		reason = "not a valid multi-line string";
		if (table->kind != PK_REPO_FILE_TABLE_KEY || g_strcmp0 (entry->key, "data") != 0) {
			reason = "a multi-line string is only permitted for 'data' in a key table";
			goto malformed;
		}

		/* the opening delimiter ends its line */
		if (p + 3 != eol || eol == end)
			goto malformed;
		(*line)++;
		entry->type = PK_REPO_FILE_VALUE_TEXT;
		entry->str = pk_repo_file_read_text (&next, end, line);
		if (entry->str == NULL)
			goto malformed;

		/* the closing line was checked already */
		p = eol;
	} else if (*p == '[') {
		entry->type = PK_REPO_FILE_VALUE_ARRAY;
		entry->array = pk_repo_file_read_array (&p, eol);
		if (entry->array == NULL) {
			reason = "not a valid list of strings";
			goto malformed;
		}
	} else if (eol - p >= 4 && strncmp (p, "true", 4) == 0) {
		entry->type = PK_REPO_FILE_VALUE_BOOLEAN;
		entry->boolean = TRUE;
		p += 4;
	} else if (eol - p >= 5 && strncmp (p, "false", 5) == 0) {
		entry->type = PK_REPO_FILE_VALUE_BOOLEAN;
		entry->boolean = FALSE;
		p += 5;
	} else if (g_ascii_isdigit (*p)) {
		const gchar *digits = p;

		/* at most nine digits, so the number always fits */
		while (p < eol && g_ascii_isdigit (*p)) {
			entry->integer = entry->integer * 10 + (guint) (*p - '0');
			p++;
		}
		if (p - digits > 9 || (digits[0] == '0' && p - digits > 1)) {
			reason = "not a valid number";
			goto malformed;
		}
		entry->type = PK_REPO_FILE_VALUE_INTEGER;
	} else {
		goto malformed;
	}

	if (entry->type != PK_REPO_FILE_VALUE_TEXT && !pk_repo_file_line_ends (p, eol))
		goto malformed;

	g_ptr_array_add (table->entries, g_steal_pointer (&entry));
	*pos = next;
	return TRUE;

malformed:
	g_set_error (error,
		     PK_REPO_FILE_ERROR,
		     PK_REPO_FILE_ERROR_INVALID,
		     "line %u: %s",
		     first_line,
		     reason);
	return FALSE;
}

/**
 * pk_repo_file_parse_data:
 * @file: the repository file to fill
 * @data: the text of the file
 * @len: the length of @data in bytes
 * @error: a #GError, or %NULL
 *
 * Reads all lines of a repository file.
 *
 * Returns: %TRUE if the whole file was read and found valid
 **/
static gboolean
pk_repo_file_parse_data (PkRepoFile *file, const gchar *data, gsize len, GError **error)
{
	const gchar *p = data;
	const gchar *end = data + len;
	PkRepoFileTable *table = NULL;
	guint line = 1;

	if (len > PK_REPO_FILE_MAX_SIZE) {
		g_set_error (error,
			     PK_REPO_FILE_ERROR,
			     PK_REPO_FILE_ERROR_INVALID,
			     "the file is larger than %u bytes",
			     (guint) PK_REPO_FILE_MAX_SIZE);
		return FALSE;
	}
	if (len < strlen (PK_REPO_FILE_MAGIC) ||
	    memcmp (data, PK_REPO_FILE_MAGIC, strlen (PK_REPO_FILE_MAGIC)) != 0) {
		g_set_error_literal (
		    error,
		    PK_REPO_FILE_ERROR,
		    PK_REPO_FILE_ERROR_INVALID,
		    "the data does not start with a [pkgrepo] line, so is not a repository file");
		return FALSE;
	}
	if (memchr (data, '\0', len) != NULL || memchr (data, '\r', len) != NULL ||
	    !g_utf8_validate (data, (gssize) len, NULL)) {
		g_set_error_literal (error,
				     PK_REPO_FILE_ERROR,
				     PK_REPO_FILE_ERROR_INVALID,
				     "the file is not UTF-8 text with Unix line endings");
		return FALSE;
	}

	while (p < end) {
		const gchar *eol = memchr (p, '\n', end - p);
		const gchar *start;

		if (eol == NULL)
			eol = end;
		start = pk_repo_file_skip_spaces (p, eol);

		if (start == eol || *start == '#') {
			if (!pk_repo_file_line_ends (start, eol)) {
				g_set_error (error,
					     PK_REPO_FILE_ERROR,
					     PK_REPO_FILE_ERROR_INVALID,
					     "line %u: not a valid comment",
					     line);
				return FALSE;
			}
			p = eol < end ? eol + 1 : end;
		} else if (*start == '[') {
			/* the previous table is complete now */
			if (!pk_repo_file_validate_table (file, table, error))
				return FALSE;
			table = pk_repo_file_read_header (file, start, eol, line, error);
			if (table == NULL)
				return FALSE;
			p = eol < end ? eol + 1 : end;
		} else {
			/* the first line is a header, so there always is a table */
			if (table == NULL) {
				g_set_error (error,
					     PK_REPO_FILE_ERROR,
					     PK_REPO_FILE_ERROR_INVALID,
					     "line %u: a key outside of a table",
					     line);
				return FALSE;
			}
			p = start;
			if (!pk_repo_file_read_entry (table, &p, end, &line, error))
				return FALSE;
		}
		line++;
	}
	if (!pk_repo_file_validate_table (file, table, error))
		return FALSE;

	if (!file->has_info) {
		g_set_error_literal (error,
				     PK_REPO_FILE_ERROR,
				     PK_REPO_FILE_ERROR_INVALID,
				     "the file has no [info] table");
		return FALSE;
	}
	if (file->too_new)
		return TRUE;
	return pk_repo_file_validate_references (file, error);
}

/**
 * pk_repo_file_parse:
 * @file: a repository file object that has not been used yet
 * @data: the text of the file
 * @len: the length of @data in bytes, or -1 if it is nul-terminated
 * @error: a #GError, or %NULL
 *
 * Reads and validates a repository file. Nothing about @data is assumed, it
 * may be arbitrary bytes.
 *
 * If the file can not be used, the reason often is of interest to the
 * vendor of the repository only, while the user is helped by the help URL of
 * the file. For that reason the [info] table remains available after an
 * error if it was read completely before the error occurred, which
 * pk_repo_file_has_info() tells.
 *
 * A file of a newer major format version yields
 * %PK_REPO_FILE_ERROR_TOO_NEW, any other problem
 * %PK_REPO_FILE_ERROR_INVALID.
 *
 * Returns: %TRUE if the file is valid and can be passed to pk_repo_file_resolve()
 **/
gboolean
pk_repo_file_parse (PkRepoFile *file, const gchar *data, gssize len, GError **error)
{
	g_autoptr(GError) error_local = NULL;
	gboolean ret;

	g_return_val_if_fail (PK_IS_REPO_FILE (file), FALSE);
	g_return_val_if_fail (data != NULL || len == 0, FALSE);
	g_return_val_if_fail (file->tables->len == 0, FALSE);

	/* an empty buffer may have no address */
	if (data == NULL)
		data = "";
	if (len < 0)
		len = (gssize) strlen (data);
	ret = pk_repo_file_parse_data (file, data, (gsize) len, &error_local);

	/* an unknown format version is reported before any other problem of the file */
	if (file->too_new && file->format == 0) {
		g_set_error_literal (error,
				     PK_REPO_FILE_ERROR,
				     PK_REPO_FILE_ERROR_INVALID,
				     "format version 0 does not exist");
		return FALSE;
	}
	if (file->too_new) {
		g_set_error (error,
			     PK_REPO_FILE_ERROR,
			     PK_REPO_FILE_ERROR_TOO_NEW,
			     "the file uses format version %u, but only version %u is supported; "
			     "a newer version of PackageKit is needed",
			     file->format,
			     (guint) PK_REPO_FILE_FORMAT_VERSION);
		return FALSE;
	}
	if (!ret) {
		g_propagate_error (error, g_steal_pointer (&error_local));
		return FALSE;
	}
	file->valid = TRUE;
	return TRUE;
}

/**
 * pk_repo_file_has_info:
 * @file: the repository file
 *
 * Tells whether the description of the repository is available, which can
 * be the case even if pk_repo_file_parse() failed.
 *
 * Returns: %TRUE if the accessors for the [info] table return values
 **/
gboolean
pk_repo_file_has_info (PkRepoFile *file)
{
	g_return_val_if_fail (PK_IS_REPO_FILE (file), FALSE);
	return file->has_info;
}

/**
 * pk_repo_file_get_id:
 * @file: the repository file
 *
 * Gets the ID under which the repository is registered.
 *
 * Returns: (nullable): the repository ID, e.g. "org.example.product"
 **/
const gchar *
pk_repo_file_get_id (PkRepoFile *file)
{
	g_return_val_if_fail (PK_IS_REPO_FILE (file), NULL);
	return file->id;
}

/**
 * pk_repo_file_get_name:
 * @file: the repository file
 *
 * Gets the name of the repository, as the file claims it.
 *
 * Returns: (nullable): the repository name
 **/
const gchar *
pk_repo_file_get_name (PkRepoFile *file)
{
	g_return_val_if_fail (PK_IS_REPO_FILE (file), NULL);
	return file->name;
}

/**
 * pk_repo_file_get_vendor:
 * @file: the repository file
 *
 * Gets the name of the vendor of the repository, as the file claims it.
 *
 * Returns: (nullable): the vendor name
 **/
const gchar *
pk_repo_file_get_vendor (PkRepoFile *file)
{
	g_return_val_if_fail (PK_IS_REPO_FILE (file), NULL);
	return file->vendor;
}

/**
 * pk_repo_file_get_homepage:
 * @file: the repository file
 *
 * Gets the URL of the website of the vendor.
 *
 * Returns: (nullable): an https URL
 **/
const gchar *
pk_repo_file_get_homepage (PkRepoFile *file)
{
	g_return_val_if_fail (PK_IS_REPO_FILE (file), NULL);
	return file->homepage;
}

/**
 * pk_repo_file_get_help_url:
 * @file: the repository file
 *
 * Gets the URL of a page which explains on which systems the repository
 * can be used.
 *
 * Returns: (nullable): an https URL
 **/
const gchar *
pk_repo_file_get_help_url (PkRepoFile *file)
{
	g_return_val_if_fail (PK_IS_REPO_FILE (file), NULL);
	return file->help_url;
}

/**
 * pk_repo_file_get_suggested_packages:
 * @file: the repository file
 *
 * Gets the names of the packages which the vendor suggests to install from
 * the repository. The list is a hint for frontends and may be empty.
 *
 * Returns: (nullable) (array zero-terminated=1): the package names
 **/
const gchar *const *
pk_repo_file_get_suggested_packages (PkRepoFile *file)
{
	g_return_val_if_fail (PK_IS_REPO_FILE (file), NULL);
	return (const gchar *const *) file->suggested_packages;
}

/**
 * pk_repo_file_get_selectors:
 * @file: the repository file
 *
 * Gets the selectors of all repository sections in the file, in canonical
 * form and in the order in which they are written.
 *
 * Returns: (transfer full) (array zero-terminated=1): the selectors
 **/
gchar **
pk_repo_file_get_selectors (PkRepoFile *file)
{
	g_autoptr(GPtrArray) selectors = g_ptr_array_new ();

	g_return_val_if_fail (PK_IS_REPO_FILE (file), NULL);

	for (guint i = 0; i < file->tables->len; i++) {
		PkRepoFileTable *table = g_ptr_array_index (file->tables, i);

		if (table->kind == PK_REPO_FILE_TABLE_REPO)
			g_ptr_array_add (selectors, g_strdup (table->selector));
	}
	g_ptr_array_add (selectors, NULL);
	return (gchar **) g_ptr_array_free (g_steal_pointer (&selectors), FALSE);
}

/**
 * pk_repo_file_json_append_string:
 * @json: the JSON text that is being built
 * @str: the string to add
 *
 * Appends a string in JSON notation.
 **/
static void
pk_repo_file_json_append_string (GString *json, const gchar *str)
{
	g_string_append_c (json, '"');
	for (const gchar *p = str; *p != '\0'; p++) {
		if (*p == '"' || *p == '\\')
			g_string_append_printf (json, "\\%c", *p);
		else if (*p == '\n')
			g_string_append (json, "\\n");
		else
			g_string_append_c (json, *p);
	}
	g_string_append_c (json, '"');
}

/**
 * pk_repo_file_json_append_table:
 * @json: the JSON text that is being built
 * @table: the table to add
 *
 * Appends the keys of a table as a JSON object.
 **/
static void
pk_repo_file_json_append_table (GString *json, PkRepoFileTable *table)
{
	g_string_append_c (json, '{');
	for (guint i = 0; i < table->entries->len; i++) {
		PkRepoFileEntry *entry = g_ptr_array_index (table->entries, i);

		if (i > 0)
			g_string_append_c (json, ',');
		pk_repo_file_json_append_string (json, entry->key);
		g_string_append_c (json, ':');
		switch (entry->type) {
		case PK_REPO_FILE_VALUE_STRING:
		case PK_REPO_FILE_VALUE_TEXT:
			pk_repo_file_json_append_string (json, entry->str);
			break;
		case PK_REPO_FILE_VALUE_BOOLEAN:
			g_string_append (json, entry->boolean ? "true" : "false");
			break;
		case PK_REPO_FILE_VALUE_INTEGER:
			g_string_append_printf (json, "%u", entry->integer);
			break;
		case PK_REPO_FILE_VALUE_ARRAY:
			g_string_append_c (json, '[');
			for (guint j = 0; entry->array[j] != NULL; j++) {
				if (j > 0)
					g_string_append_c (json, ',');
				pk_repo_file_json_append_string (json, entry->array[j]);
			}
			g_string_append_c (json, ']');
			break;
		default:
			g_assert_not_reached ();
		}
	}
	g_string_append_c (json, '}');
}

/**
 * pk_repo_file_json_append_group:
 * @json: the JSON text that is being built
 * @file: the repository file
 * @kind: the kind of tables to add
 * @name: the name of the JSON member
 *
 * Appends all tables of one kind as a JSON object that maps the name of a
 * table to its keys, unless the file has no such table.
 **/
static void
pk_repo_file_json_append_group (GString *json,
				PkRepoFile *file,
				PkRepoFileTableKind kind,
				const gchar *name)
{
	gboolean found = FALSE;

	for (guint i = 0; i < file->tables->len; i++) {
		PkRepoFileTable *table = g_ptr_array_index (file->tables, i);

		if (table->kind != kind)
			continue;
		if (!found) {
			g_string_append_c (json, ',');
			pk_repo_file_json_append_string (json, name);
			g_string_append (json, ":{");
		} else {
			g_string_append_c (json, ',');
		}
		found = TRUE;
		pk_repo_file_json_append_string (json, table->name);
		g_string_append_c (json, ':');
		pk_repo_file_json_append_table (json, table);
	}
	if (found)
		g_string_append_c (json, '}');
}

/**
 * pk_repo_file_to_json:
 * @file: the repository file
 *
 * Writes out everything that was read from the file as JSON, in the
 * structure that a TOML parser gives for the same text. This makes it
 * possible to compare the reader with other TOML implementations.
 *
 * Returns: (transfer full): the content of the file as a JSON document
 **/
gchar *
pk_repo_file_to_json (PkRepoFile *file)
{
	GString *json;

	g_return_val_if_fail (PK_IS_REPO_FILE (file), NULL);

	json = g_string_new ("{");

	for (guint i = 0; i < file->tables->len; i++) {
		PkRepoFileTable *table = g_ptr_array_index (file->tables, i);

		if (table->kind != PK_REPO_FILE_TABLE_PKGREPO &&
		    table->kind != PK_REPO_FILE_TABLE_INFO)
			continue;
		if (i > 0)
			g_string_append_c (json, ',');
		pk_repo_file_json_append_string (
		    json,
		    table->kind == PK_REPO_FILE_TABLE_INFO ? "info" : "pkgrepo");
		g_string_append_c (json, ':');
		pk_repo_file_json_append_table (json, table);
	}
	pk_repo_file_json_append_group (json, file, PK_REPO_FILE_TABLE_KEY, "key");
	pk_repo_file_json_append_group (json, file, PK_REPO_FILE_TABLE_REPO, "repo");
	g_string_append_c (json, '}');
	return g_string_free (json, FALSE);
}

/**
 * pk_repo_file_openpgp_packet:
 * @bin: the start of an OpenPGP packet
 * @len: the number of bytes available at @bin
 * @tag: (out): the kind of packet
 * @header_len: (out): the length of the packet header
 * @body_len: (out): the length of the packet body
 *
 * Reads the header of an OpenPGP packet, in the old or the new format.
 * Packets of undetermined or partial length are not understood, as keys do
 * not need them.
 *
 * Returns: %TRUE if the header was understood and the whole packet lies within @len
 **/
static gboolean
pk_repo_file_openpgp_packet (const guchar *bin,
			     gsize len,
			     guint *tag,
			     gsize *header_len,
			     gsize *body_len)
{
	if (len < 2 || (bin[0] & 0x80) == 0)
		return FALSE;

	if ((bin[0] & 0x40) != 0) {
		*tag = bin[0] & 0x3f;
		if (bin[1] < 192) {
			*header_len = 2;
			*body_len = bin[1];
		} else if (bin[1] < 224 && len >= 3) {
			*header_len = 3;
			*body_len = ((gsize) (bin[1] - 192) << 8) + bin[2] + 192;
		} else if (bin[1] == 255 && len >= 6) {
			*header_len = 6;
			*body_len = ((gsize) bin[2] << 24) | ((gsize) bin[3] << 16) |
				    ((gsize) bin[4] << 8) | bin[5];
		} else {
			return FALSE;
		}
	} else {
		*tag = (bin[0] >> 2) & 0x0f;
		switch (bin[0] & 0x03) {
		case 0:
			*header_len = 2;
			*body_len = bin[1];
			break;
		case 1:
			if (len < 3)
				return FALSE;
			*header_len = 3;
			*body_len = ((gsize) bin[1] << 8) | bin[2];
			break;
		case 2:
			if (len < 5)
				return FALSE;
			*header_len = 5;
			*body_len = ((gsize) bin[1] << 24) | ((gsize) bin[2] << 16) |
				    ((gsize) bin[3] << 8) | bin[4];
			break;
		default:
			return FALSE;
		}
	}
	return *body_len <= len - *header_len;
}

/**
 * pk_repo_file_openpgp_fingerprint:
 * @armor: an armored OpenPGP public key block that passed pk_repo_file_check_armor()
 * @is_public_key: (out): whether the block starts with a public key at all
 *
 * Computes the fingerprint of the primary key in an OpenPGP key block, so
 * that the user can be shown which key is about to be trusted.
 *
 * The key itself is not interpreted. The fingerprint of a version 4 or
 * version 6 key is a plain hash over the first packet of the block, so only
 * the packet headers have to be read. The block must consist of exactly one
 * primary key with whatever belongs to it: if a second primary key follows,
 * the fingerprint of the first would say nothing about what gets trusted.
 *
 * Anything unexpected about the key means that no fingerprint is available,
 * which is not an error, since the package manager is the one to judge the
 * key. Data that does not even start with a public key is another matter:
 * no package manager can use it, and it must not get as far as a backend.
 *
 * Returns: (transfer full) (nullable): the fingerprint in upper-case hex, or
 *	    %NULL if the block is not a single key of a known version
 **/
static gchar *
pk_repo_file_openpgp_fingerprint (const gchar *armor, gboolean *is_public_key)
{
	g_auto(GStrv) lines = g_strsplit (armor, "\n", -1);
	g_autoptr(GString) base64 = g_string_new (NULL);
	g_autoptr(GChecksum) checksum = NULL;
	g_autofree guchar *bin = NULL;
	gsize bin_len = 0;
	gsize header_len = 0;
	gsize body_len = 0;
	gsize offset;
	guint i = 1;
	guint tag = 0;
	guchar prefix[5];

	/* the base64 lines follow the empty line, and the checksum line starts with '=' */
	while (lines[i] != NULL && lines[i][0] != '\0')
		i++;
	for (; lines[i] != NULL; i++) {
		if (lines[i][0] == '-')
			break;
		if (lines[i][0] != '=')
			g_string_append (base64, lines[i]);
	}
	*is_public_key = FALSE;
	if (base64->len == 0)
		return NULL;
	bin = g_base64_decode (base64->str, &bin_len);
	if (bin == NULL)
		return NULL;

	/* the block starts with the public key packet of the primary key */
	if (!pk_repo_file_openpgp_packet (bin, bin_len, &tag, &header_len, &body_len))
		return NULL;
	if (tag != 6 || body_len == 0)
		return NULL;
	*is_public_key = TRUE;

	if (bin[header_len] == 4 && body_len <= G_MAXUINT16) {
		checksum = g_checksum_new (G_CHECKSUM_SHA1);
		prefix[0] = 0x99;
		prefix[1] = (guchar) (body_len >> 8);
		prefix[2] = (guchar) body_len;
		g_checksum_update (checksum, prefix, 3);
	} else if (bin[header_len] == 6) {
		checksum = g_checksum_new (G_CHECKSUM_SHA256);
		prefix[0] = 0x9b;
		prefix[1] = (guchar) (body_len >> 24);
		prefix[2] = (guchar) (body_len >> 16);
		prefix[3] = (guchar) (body_len >> 8);
		prefix[4] = (guchar) body_len;
		g_checksum_update (checksum, prefix, 5);
	} else {
		return NULL;
	}
	g_checksum_update (checksum, bin + header_len, (gssize) body_len);

	/* no other primary key, public or secret, may follow */
	offset = header_len + body_len;
	while (offset < bin_len) {
		if (!pk_repo_file_openpgp_packet (bin + offset,
						  bin_len - offset,
						  &tag,
						  &header_len,
						  &body_len))
			return NULL;
		if (tag == 6 || tag == 5)
			return NULL;
		offset += header_len + body_len;
	}
	return g_ascii_strup (g_checksum_get_string (checksum), -1);
}

/**
 * pk_repo_file_expand:
 * @str: a value that passed validation
 * @os_release: (element-type utf8 utf8): the os-release variables of the system
 * @unset: (out): set to %TRUE if a variable is not available on the system
 *
 * Replaces all "${NAME}" references in a value with the value of the
 * os-release variable. A variable only is available if its value consists
 * of letters, digits, '.', '_' and '-', has no dot at its start or end and
 * no two dots in a row. An inserted value can therefore never add a path
 * segment, form a "." or ".." segment, or change the structure of the text
 * around it in any other way.
 *
 * Returns: (transfer full): the value with all references replaced
 **/
static gchar *
pk_repo_file_expand (const gchar *str, GHashTable *os_release, gboolean *unset)
{
	GString *out = g_string_new (NULL);

	for (const gchar *p = str; *p != '\0';) {
		const gchar *os_var = NULL;
		const gchar *value;
		gsize len;

		if (*p != '$') {
			g_string_append_c (out, *p++);
			continue;
		}
		len = pk_repo_file_scan_variable (p, TRUE, TRUE, &os_var);
		if (os_var == NULL) {
			/* a variable of the package manager stays as it is */
			g_string_append_len (out, p, (gssize) MAX (len, 1));
			p += MAX (len, 1);
			continue;
		}
		value = g_hash_table_lookup (os_release, os_var);
		if (value == NULL || value[0] == '\0' ||
		    strspn (value,
			    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-") !=
			strlen (value) ||
		    value[0] == '.' || g_str_has_suffix (value, ".") ||
		    strstr (value, "..") != NULL)
			*unset = TRUE;
		else
			g_string_append (out, value);
		p += len;
	}
	return g_string_free (out, FALSE);
}

/**
 * pk_repo_file_plan_new:
 * @file: the repository file
 * @table: the repository section to use
 * @os_release: (element-type utf8 utf8): the os-release variables of the system
 * @unset: (out): set to %TRUE if the section needs a variable that the system lacks
 * @error: a #GError, or %NULL
 *
 * Turns a repository section into a plan for the given system.
 *
 * Returns: (transfer full) (nullable): the plan; %NULL with @unset set if
 *	    the section does not apply to the system, or %NULL with @error set
 **/
static PkRepoFilePlan *
pk_repo_file_plan_new (PkRepoFile *file,
		       PkRepoFileTable *table,
		       GHashTable *os_release,
		       gboolean *unset,
		       GError **error)
{
	const PkRepoFileBackendSpec *spec = pk_repo_file_find_backend (table->backend);
	g_autoptr(PkRepoFilePlan) plan = g_object_new (PK_TYPE_REPO_FILE_PLAN, NULL);
	g_auto(GVariantBuilder) extra = G_VARIANT_BUILDER_INIT (G_VARIANT_TYPE_VARDICT);
	g_autoptr(GError) key_error = NULL;

	*unset = FALSE;
	plan->selector = g_strdup (table->selector);

	for (guint i = 0; i < table->entries->len; i++) {
		PkRepoFileEntry *entry = g_ptr_array_index (table->entries, i);

		if (g_strcmp0 (entry->key, "derivatives") == 0)
			continue;
		if (g_strcmp0 (entry->key, "url") == 0) {
			plan->url = pk_repo_file_expand (entry->str, os_release, unset);
			continue;
		}
		if (g_strcmp0 (entry->key, "keys") == 0) {
			for (guint j = 0; entry->array[j] != NULL; j++) {
				PkRepoFileTable *key_table;
				PkRepoFileEntry *type = NULL;
				PkRepoFileEntry *data = NULL;
				PkRepoFileKey *key;
				gboolean is_public_key = FALSE;

				/* every key table that passed validation has both keys */
				key_table = pk_repo_file_find_table (file,
								     PK_REPO_FILE_TABLE_KEY,
								     entry->array[j]);
				if (key_table != NULL) {
					type = pk_repo_file_table_lookup (key_table, "type");
					data = pk_repo_file_table_lookup (key_table, "data");
				}
				if (type == NULL || data == NULL ||
				    g_strcmp0 (type->str, "openpgp") != 0) {
					/* only an error if the section applies to the system at all */
					if (key_error == NULL)
						g_set_error (
						    &key_error,
						    PK_REPO_FILE_ERROR,
						    PK_REPO_FILE_ERROR_INVALID,
						    "the key '%s' has the type '%s', which is "
						    "not supported",
						    entry->array[j],
						    type != NULL ? type->str : "unknown");
					continue;
				}
				key = g_object_new (PK_TYPE_REPO_FILE_KEY, NULL);
				key->name = g_strdup (key_table->name);
				key->kind = g_strdup (type->str);
				key->data = g_strdup (data->str);
				key->checksum = g_compute_checksum_for_string (G_CHECKSUM_SHA256,
									       key->data,
									       -1);
				key->fingerprint = pk_repo_file_openpgp_fingerprint (
				    key->data,
				    &is_public_key);
				g_ptr_array_add (plan->keys, key);
				if (!is_public_key && key_error == NULL)
					g_set_error (
					    &key_error,
					    PK_REPO_FILE_ERROR,
					    PK_REPO_FILE_ERROR_INVALID,
					    "the key '%s' does not hold an OpenPGP public key",
					    entry->array[j]);
			}
			continue;
		}

		switch (entry->type) {
		case PK_REPO_FILE_VALUE_STRING: {
			g_autofree gchar *value = pk_repo_file_expand (entry->str,
								       os_release,
								       unset);

			g_variant_builder_add (&extra,
					       "{sv}",
					       entry->key,
					       g_variant_new_string (value));
			break;
		}
		case PK_REPO_FILE_VALUE_ARRAY: {
			g_auto(GVariantBuilder)
				   items = G_VARIANT_BUILDER_INIT (G_VARIANT_TYPE_STRING_ARRAY);

			for (guint j = 0; entry->array[j] != NULL; j++) {
				g_autofree gchar *value = pk_repo_file_expand (entry->array[j],
									       os_release,
									       unset);

				g_variant_builder_add (&items, "s", value);
			}
			g_variant_builder_add (&extra,
					       "{sv}",
					       entry->key,
					       g_variant_builder_end (&items));
			break;
		}
		case PK_REPO_FILE_VALUE_BOOLEAN:
			g_variant_builder_add (&extra,
					       "{sv}",
					       entry->key,
					       g_variant_new_boolean (entry->boolean));
			break;
		case PK_REPO_FILE_VALUE_INTEGER:
			g_variant_builder_add (&extra,
					       "{sv}",
					       entry->key,
					       g_variant_new_uint32 (entry->integer));
			break;
		default:
			g_assert_not_reached ();
		}
	}
	if (*unset)
		return NULL;
	if (key_error != NULL) {
		g_propagate_error (error, g_steal_pointer (&key_error));
		return NULL;
	}

	/* the text of the file and the inserted values were checked separately, so check the result */
	if (!pk_repo_file_check_repo_url (plan->url, FALSE, spec->native_vars, table->line, error))
		return NULL;
	plan->url_host = g_strndup (plan->url + strlen ("https://"),
				    pk_repo_file_host_len (plan->url + strlen ("https://")));
	plan->extra = g_variant_ref_sink (g_variant_builder_end (&extra));
	return g_steal_pointer (&plan);
}

/**
 * pk_repo_file_find_section:
 * @file: the repository file
 * @backend: the canonical name of the backend
 * @distro: (nullable): the distribution, or %NULL for any
 * @release: (nullable): the release, or %NULL for any
 *
 * Finds the repository section with exactly the given selector.
 *
 * Returns: (nullable): the section, or %NULL if the file has none for the selector
 **/
static PkRepoFileTable *
pk_repo_file_find_section (PkRepoFile *file,
			   const gchar *backend,
			   const gchar *distro,
			   const gchar *release)
{
	for (guint i = 0; i < file->tables->len; i++) {
		PkRepoFileTable *table = g_ptr_array_index (file->tables, i);

		if (table->kind == PK_REPO_FILE_TABLE_REPO &&
		    g_strcmp0 (table->backend, backend) == 0 &&
		    g_strcmp0 (table->distro, distro) == 0 &&
		    g_strcmp0 (table->release, release) == 0)
			return table;
	}
	return NULL;
}

/**
 * pk_repo_file_resolve:
 * @file: a repository file that was parsed successfully
 * @backend: the name of the PackageKit backend in use
 * @os_release: (element-type utf8 utf8): the os-release variables of the
 *	system, see pk_os_release_load()
 * @error: a #GError, or %NULL
 *
 * Selects the section of the file that fits the system best and fills in
 * its variables.
 *
 * Sections for the distribution itself are tried from the most to the
 * least specific: the release by its code name, by its version, by its
 * version with trailing components removed ("15.6" also matches a section
 * for "15"), and the section for any release. After that come the sections
 * for the distributions the system is derived from, if they are declared
 * to apply to derivatives, and last the section for any distribution of
 * the backend.
 *
 * A section which needs an os-release variable that the system does not
 * set is passed over, so a less specific section can still apply.
 *
 * Returns: (transfer full) (nullable): the repository setup for the system, or
 *	    %NULL with @error set to %PK_REPO_FILE_ERROR_NOT_SUPPORTED if no
 *	    section applies
 **/
PkRepoFilePlan *
pk_repo_file_resolve (PkRepoFile *file,
		      const gchar *backend,
		      GHashTable *os_release,
		      GError **error)
{
	g_autoptr(GPtrArray) sections = g_ptr_array_new ();
	g_auto(GStrv) id_like = NULL;
	const gchar *id;
	const gchar *codename;
	const gchar *version_id;
	const gchar *value;

	g_return_val_if_fail (PK_IS_REPO_FILE (file), NULL);
	g_return_val_if_fail (file->valid, NULL);
	g_return_val_if_fail (backend != NULL, NULL);
	g_return_val_if_fail (os_release != NULL, NULL);

	backend = pk_repo_file_backend_canonical_name (backend);
	if (pk_repo_file_find_backend (backend) == NULL) {
		g_set_error (error,
			     PK_REPO_FILE_ERROR,
			     PK_REPO_FILE_ERROR_NOT_SUPPORTED,
			     "adding repositories is not supported with the '%s' backend",
			     backend);
		return NULL;
	}

	/* values that can not be part of a selector are treated as missing */
	id = g_hash_table_lookup (os_release, "ID");
	if (id == NULL)
		id = "linux";
	if (!pk_repo_file_is_token (id, strlen (id)))
		id = NULL;
	codename = g_hash_table_lookup (os_release, "VERSION_CODENAME");
	if (codename != NULL && !pk_repo_file_is_release (codename))
		codename = NULL;
	version_id = g_hash_table_lookup (os_release, "VERSION_ID");
	if (version_id != NULL && !pk_repo_file_is_release (version_id))
		version_id = NULL;

	/* collect the sections that apply, the best one first */
	if (id != NULL) {
		if (codename != NULL)
			g_ptr_array_add (sections,
					 pk_repo_file_find_section (file, backend, id, codename));
		if (version_id != NULL) {
			g_autofree gchar *version = g_strdup (version_id);

			for (;;) {
				gchar *dot;

				g_ptr_array_add (
				    sections,
				    pk_repo_file_find_section (file, backend, id, version));
				dot = strrchr (version, '.');
				if (dot == NULL)
					break;
				*dot = '\0';
			}
		}
		g_ptr_array_add (sections, pk_repo_file_find_section (file, backend, id, NULL));
	}

	value = g_hash_table_lookup (os_release, "ID_LIKE");
	id_like = g_strsplit (value != NULL ? value : "", " ", -1);
	for (guint i = 0; id_like[i] != NULL; i++) {
		PkRepoFileTable *table;
		PkRepoFileEntry *derivatives;

		if (!pk_repo_file_is_token (id_like[i], strlen (id_like[i])) ||
		    g_strcmp0 (id_like[i], id) == 0)
			continue;
		table = pk_repo_file_find_section (file, backend, id_like[i], NULL);
		if (table == NULL)
			continue;
		derivatives = pk_repo_file_table_lookup (table, "derivatives");
		if (derivatives != NULL && derivatives->boolean)
			g_ptr_array_add (sections, table);
	}
	g_ptr_array_add (sections, pk_repo_file_find_section (file, backend, NULL, NULL));

	for (guint i = 0; i < sections->len; i++) {
		PkRepoFileTable *table = g_ptr_array_index (sections, i);
		g_autoptr(GError) error_local = NULL;
		PkRepoFilePlan *plan;
		gboolean unset = FALSE;

		if (table == NULL)
			continue;
		plan = pk_repo_file_plan_new (file, table, os_release, &unset, &error_local);
		if (plan != NULL)
			return plan;
		if (error_local != NULL) {
			g_propagate_error (error, g_steal_pointer (&error_local));
			return NULL;
		}
	}

	if (version_id == NULL)
		version_id = codename;
	g_set_error (error,
		     PK_REPO_FILE_ERROR,
		     PK_REPO_FILE_ERROR_NOT_SUPPORTED,
		     "the repository does not support this system (%s%s%s with the '%s' backend)",
		     id != NULL ? id : "unknown",
		     version_id != NULL ? " " : "",
		     version_id != NULL ? version_id : "",
		     backend);
	return NULL;
}
