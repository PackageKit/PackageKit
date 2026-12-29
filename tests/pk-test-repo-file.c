/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 *
 * Copyright (C) 2026 Matthias Klumpp <matthias@tenstral.net>
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "config.h"

#include <glib.h>
#include <stdio.h>
#include <string.h>

#include "pk-repo-file-private.h"

/* the fingerprint of the key used by the files below tests/data/pkgrepo */
#define TEST_KEY_FINGERPRINT "51DC83D15C073ECF39148D0286EF591BC949F3D7"

/* the group of the table of invalid samples that holds the values of a valid file */
#define TEST_CASES_DEFAULTS "Defaults"

/**
 * pk_test_repo_file_cases_load:
 *
 * Loads the table of the samples that are variations of one template, see
 * tests/data/pkgrepo/invalid-cases.ini.
 *
 * Returns: (transfer full): the table, with one group per sample
 **/
static GKeyFile *
pk_test_repo_file_cases_load (void)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *filename = NULL;
	GKeyFile *cases = g_key_file_new ();

	filename = g_build_filename (TESTDATADIR, "pkgrepo", "invalid-cases.ini", NULL);
	g_key_file_load_from_file (cases, filename, G_KEY_FILE_NONE, &error);
	g_assert_no_error (error);
	return cases;
}

/**
 * pk_test_repo_file_case_render:
 * @cases: the table of samples
 * @name: (nullable): the sample to write, or %NULL for the valid file of the defaults
 *
 * Writes a sample from the template. Each line of the template that is a
 * variable gets the value the sample has for it, or else the default. A
 * variable without a value leaves no line behind.
 *
 * Returns: (transfer full): the text of the sample
 **/
static gchar *
pk_test_repo_file_case_render (GKeyFile *cases, const gchar *name)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GString) text = g_string_new (NULL);
	g_autofree gchar *filename = NULL;
	g_autofree gchar *template = NULL;
	g_auto(GStrv) lines = NULL;

	filename = g_build_filename (TESTDATADIR, "pkgrepo", "invalid.pkgrepo.in", NULL);
	g_file_get_contents (filename, &template, NULL, &error);
	g_assert_no_error (error);

	/* the template ends with a newline, so the last element is empty */
	lines = g_strsplit (template, "\n", -1);
	for (guint i = 0; lines[i] != NULL && lines[i + 1] != NULL; i++) {
		gsize len = strlen (lines[i]);
		g_autofree gchar *variable = NULL;
		g_autofree gchar *value = NULL;

		if (len < 3 || lines[i][0] != '@' || lines[i][len - 1] != '@') {
			g_string_append_printf (text, "%s\n", lines[i]);
			continue;
		}
		variable = g_strndup (lines[i] + 1, len - 2);
		if (name != NULL && g_key_file_has_key (cases, name, variable, NULL))
			value = g_key_file_get_string (cases, name, variable, &error);
		else
			value = g_key_file_get_string (cases,
						       TEST_CASES_DEFAULTS,
						       variable,
						       &error);
		g_assert_no_error (error);
		if (value[0] != '\0')
			g_string_append_printf (text, "%s\n", value);
	}
	return g_string_free (g_steal_pointer (&text), FALSE);
}

/**
 * pk_test_repo_file_load:
 * @subdir: the directory below the corpus, "valid" or "invalid"
 * @name: the name of the sample, which is the name of its file without extension
 * @len: (out): the size of the sample
 *
 * Reads a sample of the test corpus. An invalid sample that has no file is
 * written from the template.
 *
 * Returns: (transfer full): the content of the sample
 **/
static gchar *
pk_test_repo_file_load (const gchar *subdir, const gchar *name, gsize *len)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *basename = g_strconcat (name, ".pkgrepo", NULL);
	g_autofree gchar *filename = g_build_filename (TESTDATADIR,
						       "pkgrepo",
						       subdir,
						       basename,
						       NULL);
	gchar *data = NULL;

	if (g_strcmp0 (subdir, "invalid") == 0 && !g_file_test (filename, G_FILE_TEST_EXISTS)) {
		g_autoptr(GKeyFile) cases = pk_test_repo_file_cases_load ();

		g_assert_true (g_key_file_has_group (cases, name));
		data = pk_test_repo_file_case_render (cases, name);
		*len = strlen (data);
		return data;
	}

	g_file_get_contents (filename, &data, len, &error);
	g_assert_no_error (error);
	return data;
}

/**
 * pk_test_repo_file_list:
 * @subdir: the directory below the corpus, "valid" or "invalid"
 *
 * Lists the samples of one half of the test corpus. For the invalid half,
 * these are the files and the samples from the table.
 *
 * Returns: (transfer full) (element-type utf8): the names without extension, sorted
 **/
static GPtrArray *
pk_test_repo_file_list (const gchar *subdir)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = g_build_filename (TESTDATADIR, "pkgrepo", subdir, NULL);
	g_autoptr(GDir) dir = g_dir_open (path, 0, &error);
	GPtrArray *names = g_ptr_array_new_with_free_func (g_free);
	const gchar *name;

	g_assert_no_error (error);
	while ((name = g_dir_read_name (dir)) != NULL) {
		if (g_str_has_suffix (name, ".pkgrepo"))
			g_ptr_array_add (names,
					 g_strndup (name, strlen (name) - strlen (".pkgrepo")));
	}

	if (g_strcmp0 (subdir, "invalid") == 0) {
		g_autoptr(GKeyFile) cases = pk_test_repo_file_cases_load ();
		g_auto(GStrv) groups = g_key_file_get_groups (cases, NULL);

		for (guint i = 0; groups[i] != NULL; i++) {
			if (g_strcmp0 (groups[i], TEST_CASES_DEFAULTS) == 0)
				continue;

			/* a sample is either a file or an entry of the table */
			g_assert_false (
			    g_ptr_array_find_with_equal_func (names, groups[i], g_str_equal, NULL));
			g_ptr_array_add (names, g_strdup (groups[i]));
		}
	}

	g_ptr_array_sort_values (names, (GCompareFunc) g_strcmp0);
	return names;
}

/**
 * pk_test_repo_file_os_release:
 * @first_key: the name of the first variable
 * @...: the value of the first variable, followed by more pairs and %NULL
 *
 * Builds the os-release variables of an imaginary system.
 *
 * Returns: (transfer full): the variables by name
 **/
static GHashTable *
pk_test_repo_file_os_release (const gchar *first_key, ...)
{
	GHashTable *vars = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
	va_list args;

	va_start (args, first_key);
	for (const gchar *key = first_key; key != NULL; key = va_arg (args, const gchar *))
		g_hash_table_insert (vars, g_strdup (key), g_strdup (va_arg (args, const gchar *)));
	va_end (args);
	return vars;
}

/**
 * pk_test_repo_file_parse_valid:
 * @name: the name of a file in the "valid" half of the corpus
 *
 * Reads a file that must be accepted.
 *
 * Returns: (transfer full): the parsed file
 **/
static PkRepoFile *
pk_test_repo_file_parse_valid (const gchar *name)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *data = NULL;
	PkRepoFile *file = pk_repo_file_new ();
	gsize len = 0;
	gboolean ret;

	data = pk_test_repo_file_load ("valid", name, &len);
	ret = pk_repo_file_parse (file, data, (gssize) len, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	return file;
}

static void
pk_test_repo_file_valid_func (void)
{
	g_autoptr(GPtrArray) names = pk_test_repo_file_list ("valid");

	g_assert_cmpuint (names->len, >, 0);
	for (guint i = 0; i < names->len; i++) {
		const gchar *name = g_ptr_array_index (names, i);
		g_autoptr(PkRepoFile) file = NULL;
		g_autofree gchar *json = NULL;

		g_test_message ("valid: %s", name);
		file = pk_test_repo_file_parse_valid (name);
		g_assert_true (pk_repo_file_has_info (file));
		g_assert_cmpstr (pk_repo_file_get_id (file), ==, "org.example.product");
		json = pk_repo_file_to_json (file);
		g_assert_true (g_str_has_prefix (json, "{\"pkgrepo\":{\"format\":1"));
	}
}

static void
pk_test_repo_file_cases_func (void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GKeyFile) cases = pk_test_repo_file_cases_load ();
	g_autofree gchar *minimal = NULL;
	g_autofree gchar *rendered = NULL;
	g_auto(GStrv) groups = NULL;
	gsize len = 0;
	gsize n_groups = 0;

	/* with nothing changed, the template is the valid file it was made from */
	minimal = pk_test_repo_file_load ("valid", "minimal", &len);
	rendered = pk_test_repo_file_case_render (cases, NULL);
	g_assert_cmpstr (rendered, ==, minimal);

	/* every sample changes something, and only variables which exist */
	groups = g_key_file_get_groups (cases, &n_groups);
	g_assert_cmpuint (n_groups, >, 1);
	for (guint i = 0; groups[i] != NULL; i++) {
		g_auto(GStrv) keys = NULL;
		g_autofree gchar *sample = NULL;
		gsize n_keys = 0;

		if (g_strcmp0 (groups[i], TEST_CASES_DEFAULTS) == 0)
			continue;
		keys = g_key_file_get_keys (cases, groups[i], &n_keys, &error);
		g_assert_no_error (error);
		if (n_keys == 0)
			g_error ("the sample '%s' sets no variable", groups[i]);
		for (guint j = 0; keys[j] != NULL; j++) {
			if (!g_key_file_has_key (cases, TEST_CASES_DEFAULTS, keys[j], NULL))
				g_error ("the sample '%s' sets '%s', which is no variable of the "
					 "template",
					 groups[i],
					 keys[j]);
		}
		sample = pk_test_repo_file_case_render (cases, groups[i]);
		if (g_strcmp0 (sample, minimal) == 0)
			g_error ("the sample '%s' does not differ from the valid file", groups[i]);
	}
}

static void
pk_test_repo_file_invalid_func (void)
{
	g_autoptr(GPtrArray) names = pk_test_repo_file_list ("invalid");

	g_assert_cmpuint (names->len, >, 0);
	for (guint i = 0; i < names->len; i++) {
		const gchar *name = g_ptr_array_index (names, i);
		g_autoptr(GError) error = NULL;
		g_autoptr(PkRepoFile) file = pk_repo_file_new ();
		g_autofree gchar *data = NULL;
		gsize len = 0;
		gboolean ret;

		g_test_message ("invalid: %s", name);
		data = pk_test_repo_file_load ("invalid", name, &len);
		ret = pk_repo_file_parse (file, data, (gssize) len, &error);
		if (ret)
			g_error ("%s.pkgrepo was accepted, but must be rejected", name);
		g_assert_error (error, PK_REPO_FILE_ERROR, PK_REPO_FILE_ERROR_INVALID);
		g_assert_false (ret);
	}
}

static void
pk_test_repo_file_info_func (void)
{
	g_autoptr(PkRepoFile) file = pk_test_repo_file_parse_valid ("full");
	g_autoptr(PkRepoFile) spacing = pk_test_repo_file_parse_valid ("spacing");
	g_auto(GStrv) selectors = NULL;
	const gchar *const *suggested;

	g_assert_cmpstr (pk_repo_file_get_id (file), ==, "org.example.product");
	g_assert_cmpstr (pk_repo_file_get_name (file), ==, "Example Product");
	g_assert_cmpstr (pk_repo_file_get_vendor (file), ==, "Example Corp");
	g_assert_cmpstr (pk_repo_file_get_homepage (file), ==, "https://www.example.org/");
	g_assert_cmpstr (pk_repo_file_get_help_url (file),
			 ==,
			 "https://www.example.org/help/linux?topic=repo#install");
	suggested = pk_repo_file_get_suggested_packages (file);
	g_assert_cmpuint (g_strv_length ((gchar **) suggested), ==, 3);
	g_assert_cmpstr (suggested[0], ==, "example");
	g_assert_cmpstr (suggested[2], ==, "lib32+foo_bar.1");

	/* the selectors are in canonical form, so dnf5 reads dnf */
	selectors = pk_repo_file_get_selectors (file);
	g_assert_cmpuint (g_strv_length (selectors), ==, 7);
	g_assert_cmpstr (selectors[0], ==, "apt.*");
	g_assert_cmpstr (selectors[3], ==, "apt.ubuntu.26.04");
	g_assert_cmpstr (selectors[5], ==, "dnf.rhel.9");

	/* escapes, a '#' within a string and text outside of ASCII */
	g_assert_cmpstr (pk_repo_file_get_name (spacing),
			 ==,
			 "Example \"Quoted\" \\ Product # not a comment");
	g_assert_cmpstr (pk_repo_file_get_vendor (spacing),
			 ==,
			 "Exämple Çorp 株式会社 हिन्दी e\u0301");
	g_assert_cmpuint (g_strv_length ((gchar **) pk_repo_file_get_suggested_packages (spacing)),
			  ==,
			  0);
}

static void
pk_test_repo_file_partial_func (void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(PkRepoFile) file = pk_repo_file_new ();
	g_autoptr(PkRepoFile) file_early = pk_repo_file_new ();
	g_autoptr(PkRepoFile) file_new = pk_repo_file_new ();
	g_autoptr(PkRepoFile) file_zero = pk_repo_file_new ();
	g_autofree gchar *data = NULL;
	g_autofree gchar *data_new = NULL;
	g_auto(GStrv) parts = NULL;
	gsize len = 0;
	gboolean ret;

	/* an error after [info] leaves the description of the repository available */
	data = pk_test_repo_file_load ("invalid", "repo-url-http", &len);
	ret = pk_repo_file_parse (file, data, (gssize) len, &error);
	g_assert_error (error, PK_REPO_FILE_ERROR, PK_REPO_FILE_ERROR_INVALID);
	g_assert_false (ret);
	g_assert_true (pk_repo_file_has_info (file));
	g_assert_cmpstr (pk_repo_file_get_help_url (file),
			 ==,
			 "https://www.example.org/help/linux?topic=repo#install");
	g_clear_error (&error);

	/* an error within [info] does not */
	g_free (data);
	data = pk_test_repo_file_load ("invalid", "info-vendor-markup", &len);
	ret = pk_repo_file_parse (file_early, data, (gssize) len, &error);
	g_assert_error (error, PK_REPO_FILE_ERROR, PK_REPO_FILE_ERROR_INVALID);
	g_assert_false (ret);
	g_assert_false (pk_repo_file_has_info (file_early));
	g_assert_null (pk_repo_file_get_help_url (file_early));
	g_clear_error (&error);

	/* a file of a later format version reports the version before any other problem, and keeps [info] */
	g_free (data);
	data = pk_test_repo_file_load ("valid", "minimal", &len);
	parts = g_strsplit (data, "format = 1\n", 2);
	g_assert_cmpuint (g_strv_length (parts), ==, 2);
	data_new = g_strconcat (parts[0],
				"format = 2\n",
				parts[1],
				"[repo.\"dummy.x.*\"]\nurl = 12\n",
				NULL);
	ret = pk_repo_file_parse (file_new, data_new, -1, &error);
	g_assert_error (error, PK_REPO_FILE_ERROR, PK_REPO_FILE_ERROR_TOO_NEW);
	g_assert_false (ret);
	g_assert_true (pk_repo_file_has_info (file_new));
	g_assert_cmpstr (pk_repo_file_get_vendor (file_new), ==, "Example Corp");
	g_clear_error (&error);

	/* so does a file of version 0, which does not exist */
	g_free (data);
	data = pk_test_repo_file_load ("invalid", "format-zero-otherwise-valid", &len);
	ret = pk_repo_file_parse (file_zero, data, (gssize) len, &error);
	g_assert_error (error, PK_REPO_FILE_ERROR, PK_REPO_FILE_ERROR_INVALID);
	g_assert_false (ret);
	g_assert_true (pk_repo_file_has_info (file_zero));
	g_clear_error (&error);
}

static void
pk_test_repo_file_id_func (void)
{
	const gchar *valid[] = { "org.example",
				 "org.example.product",
				 "com.1password.stable",
				 "io.a-b.c_d",
				 "a.b.c.d.e.f.g.h" };
	const gchar *invalid[] = {
		NULL,
		"",
		"example",
		".",
		"org.",
		".org",
		"org..example",
		"Org.example",
		"org.example/x",
		"../x",
		"org.-x",
		"org._x",
		"org.ex ample",
		"a.b.c.d.e.f.g.h.i",
		"org.example.aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
	};

	for (guint i = 0; i < G_N_ELEMENTS (valid); i++)
		g_assert_true (pk_repo_file_id_is_valid (valid[i]));
	for (guint i = 0; i < G_N_ELEMENTS (invalid); i++)
		g_assert_false (pk_repo_file_id_is_valid (invalid[i]));

	g_assert_cmpstr (pk_repo_file_backend_canonical_name ("dnf5"), ==, "dnf");
	g_assert_cmpstr (pk_repo_file_backend_canonical_name ("dnf"), ==, "dnf");
	g_assert_cmpstr (pk_repo_file_backend_canonical_name ("apt"), ==, "apt");
}

/**
 * pk_test_repo_file_assert_selector:
 * @file: the parsed file
 * @backend: the backend to resolve for
 * @os_release: (transfer full): the os-release variables of the system
 * @selector: (nullable): the selector that must be chosen, or %NULL if none may apply
 * @url: (nullable): the URL that must result
 *
 * Checks which section of a file is chosen on a system.
 **/
static void
pk_test_repo_file_assert_selector (PkRepoFile *file,
				   const gchar *backend,
				   GHashTable *os_release,
				   const gchar *selector,
				   const gchar *url)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GHashTable) vars = os_release;
	g_autoptr(PkRepoFilePlan) plan = NULL;

	plan = pk_repo_file_resolve (file, backend, vars, &error);
	if (selector == NULL) {
		g_assert_error (error, PK_REPO_FILE_ERROR, PK_REPO_FILE_ERROR_NOT_SUPPORTED);
		g_assert_null (plan);
		return;
	}
	g_assert_no_error (error);
	g_assert_nonnull (plan);
	g_assert_cmpstr (pk_repo_file_plan_get_selector (plan), ==, selector);
	if (url != NULL)
		g_assert_cmpstr (pk_repo_file_plan_get_url (plan), ==, url);
}

static void
pk_test_repo_file_match_func (void)
{
	g_autoptr(PkRepoFile) file = pk_test_repo_file_parse_valid ("full");
	g_autoptr(PkRepoFile) minimal = pk_test_repo_file_parse_valid ("minimal");

	/* the code name wins over the version */
	pk_test_repo_file_assert_selector (file,
					   "apt",
					   pk_test_repo_file_os_release ("ID",
									 "ubuntu",
									 "VERSION_ID",
									 "26.04",
									 "VERSION_CODENAME",
									 "resolute",
									 "ID_LIKE",
									 "debian",
									 NULL),
					   "apt.ubuntu.resolute",
					   "https://packages.example.org/ubuntu");

	/* without a section for the code name, the version is used */
	pk_test_repo_file_assert_selector (file,
					   "apt",
					   pk_test_repo_file_os_release ("ID",
									 "ubuntu",
									 "VERSION_ID",
									 "26.04",
									 "VERSION_CODENAME",
									 "other",
									 "ID_LIKE",
									 "debian",
									 NULL),
					   "apt.ubuntu.26.04",
					   "https://packages.example.org/ubuntu-by-version");

	/* another Ubuntu release is a derivative of Debian */
	pk_test_repo_file_assert_selector (file,
					   "apt",
					   pk_test_repo_file_os_release ("ID",
									 "ubuntu",
									 "VERSION_ID",
									 "24.04",
									 "VERSION_CODENAME",
									 "noble",
									 "ID_LIKE",
									 "debian",
									 NULL),
					   "apt.debian.*",
					   "https://packages.example.org/debian/");

	/* Debian unstable has no VERSION_ID */
	pk_test_repo_file_assert_selector (
	    file,
	    "apt",
	    pk_test_repo_file_os_release ("ID", "debian", "VERSION_CODENAME", "forky", NULL),
	    "apt.debian.*",
	    NULL);

	/* a derivative without a section of its own, of which only Debian declares to cover derivatives */
	pk_test_repo_file_assert_selector (file,
					   "apt",
					   pk_test_repo_file_os_release ("ID",
									 "linuxmint",
									 "VERSION_ID",
									 "22",
									 "VERSION_CODENAME",
									 "wilma",
									 "ID_LIKE",
									 "ubuntu debian",
									 "UBUNTU_CODENAME",
									 "noble",
									 NULL),
					   "apt.debian.*",
					   NULL);

	/* an unrelated distribution gets the section for any, with its variables filled in */
	pk_test_repo_file_assert_selector (file,
					   "apt",
					   pk_test_repo_file_os_release ("ID",
									 "pureos",
									 "VERSION_ID",
									 "11",
									 "VERSION_CODENAME",
									 "crimson",
									 NULL),
					   "apt.*",
					   "https://packages.example.org/apt/pureos");

	/* the section for any needs a code name, which this system lacks */
	pk_test_repo_file_assert_selector (
	    file,
	    "apt",
	    pk_test_repo_file_os_release ("ID", "pureos", "VERSION_ID", "11", NULL),
	    NULL,
	    NULL);

	/* a value that would change the structure of the URL counts as unset */
	pk_test_repo_file_assert_selector (
	    file,
	    "apt",
	    pk_test_repo_file_os_release ("ID", "pureos", "VERSION_CODENAME", "a/../b", NULL),
	    NULL,
	    NULL);

	/* dnf5 uses the sections for dnf, and its own variables stay in the URL */
	pk_test_repo_file_assert_selector (
	    file,
	    "dnf5",
	    pk_test_repo_file_os_release ("ID", "fedora", "VERSION_ID", "46", NULL),
	    "dnf.fedora.*",
	    "https://packages.example.org/rpm/fedora/$releasever/$basearch");

	/* the version is shortened at the dots until a section fits */
	pk_test_repo_file_assert_selector (file,
					   "dnf5",
					   pk_test_repo_file_os_release ("ID",
									 "rhel",
									 "VERSION_ID",
									 "9.4.1",
									 "ID_LIKE",
									 "fedora",
									 NULL),
					   "dnf.rhel.9",
					   "https://packages.example.org/rpm/el/9.4.1/$basearch/");

	/* the section for Fedora does not apply to derivatives */
	pk_test_repo_file_assert_selector (file,
					   "dnf",
					   pk_test_repo_file_os_release ("ID",
									 "rocky",
									 "VERSION_ID",
									 "9.4",
									 "ID_LIKE",
									 "rhel centos fedora",
									 NULL),
					   NULL,
					   NULL);

	/* no selector can name an ID with a dot, so no section for a distribution applies */
	pk_test_repo_file_assert_selector (
	    file,
	    "zypp",
	    pk_test_repo_file_os_release ("ID", "opensuse.tumbleweed", NULL),
	    NULL,
	    NULL);
	pk_test_repo_file_assert_selector (file,
					   "zypp",
					   pk_test_repo_file_os_release ("ID",
									 "opensuse-tumbleweed",
									 "VERSION_ID",
									 "20261220",
									 NULL),
					   "zypp.opensuse-tumbleweed.*",
					   NULL);

	/* no section for the backend at all, and a backend that is not known */
	pk_test_repo_file_assert_selector (file,
					   "dummy",
					   pk_test_repo_file_os_release ("ID", "debian", NULL),
					   NULL,
					   NULL);
	pk_test_repo_file_assert_selector (file,
					   "alpm",
					   pk_test_repo_file_os_release ("ID", "arch", NULL),
					   NULL,
					   NULL);

	/* a system without any ID is "linux" */
	pk_test_repo_file_assert_selector (minimal,
					   "dummy",
					   pk_test_repo_file_os_release ("NAME", "Nothing", NULL),
					   "dummy.*",
					   "https://packages.example.org/generic");
}

static void
pk_test_repo_file_match_order_func (void)
{
	g_autoptr(PkRepoFile) file = pk_test_repo_file_parse_valid ("matching");

	/* the parents are tried in the order of ID_LIKE */
	pk_test_repo_file_assert_selector (file,
					   "dummy",
					   pk_test_repo_file_os_release ("ID",
									 "linuxmint",
									 "ID_LIKE",
									 "ubuntu debian",
									 "UBUNTU_CODENAME",
									 "noble",
									 NULL),
					   "dummy.ubuntu.*",
					   "https://packages.example.org/ubuntu/noble");
	pk_test_repo_file_assert_selector (file,
					   "dummy",
					   pk_test_repo_file_os_release ("ID",
									 "lmde",
									 "ID_LIKE",
									 "debian ubuntu",
									 "UBUNTU_CODENAME",
									 "noble",
									 NULL),
					   "dummy.debian.*",
					   NULL);

	/* a parent section that needs a variable the derivative lacks is passed over */
	pk_test_repo_file_assert_selector (
	    file,
	    "dummy",
	    pk_test_repo_file_os_release ("ID", "other", "ID_LIKE", "ubuntu debian", NULL),
	    "dummy.debian.*",
	    NULL);

	/* sections without the opt-in, or with it turned off, are not for derivatives */
	pk_test_repo_file_assert_selector (file,
					   "dummy",
					   pk_test_repo_file_os_release ("ID",
									 "rocky",
									 "VERSION_ID",
									 "9.4",
									 "ID_LIKE",
									 "rhel fedora",
									 NULL),
					   "dummy.*",
					   "https://packages.example.org/any/rocky");

	/* the distribution itself does not need the opt-in */
	pk_test_repo_file_assert_selector (
	    file,
	    "dummy",
	    pk_test_repo_file_os_release ("ID", "rhel", "VERSION_ID", "10.1", NULL),
	    "dummy.rhel.*",
	    NULL);

	/* the full version wins over a shortened one, and the ID may be listed in ID_LIKE */
	pk_test_repo_file_assert_selector (file,
					   "dummy",
					   pk_test_repo_file_os_release ("ID",
									 "rhel",
									 "VERSION_ID",
									 "9.4",
									 "ID_LIKE",
									 "rhel  fedora",
									 NULL),
					   "dummy.rhel.9.4",
					   NULL);
	pk_test_repo_file_assert_selector (
	    file,
	    "dummy",
	    pk_test_repo_file_os_release ("ID", "rhel", "VERSION_ID", "9.5.2", NULL),
	    "dummy.rhel.9",
	    NULL);

	/* a version that is no proper number is still shortened, but never matches by accident */
	pk_test_repo_file_assert_selector (
	    file,
	    "dummy",
	    pk_test_repo_file_os_release ("ID", "rhel", "VERSION_ID", ".9.", NULL),
	    "dummy.rhel.*",
	    NULL);

	/* an ID in upper case is not the distribution of the same name in lower case */
	pk_test_repo_file_assert_selector (file,
					   "dummy",
					   pk_test_repo_file_os_release ("ID", "Fedora", NULL),
					   "dummy.*",
					   "https://packages.example.org/any/Fedora");

	/* values with dots at the edges can not be inserted, so the section does not apply */
	pk_test_repo_file_assert_selector (
	    file,
	    "dummy",
	    pk_test_repo_file_os_release ("ID", "ubuntu", "UBUNTU_CODENAME", "..", NULL),
	    "dummy.*",
	    "https://packages.example.org/any/ubuntu");
	pk_test_repo_file_assert_selector (
	    file,
	    "dummy",
	    pk_test_repo_file_os_release ("ID", "ubuntu", "UBUNTU_CODENAME", "a..b", NULL),
	    "dummy.*",
	    NULL);
	pk_test_repo_file_assert_selector (
	    file,
	    "dummy",
	    pk_test_repo_file_os_release ("ID", "ubuntu", "UBUNTU_CODENAME", ".hidden", NULL),
	    "dummy.*",
	    NULL);

	/* a section with a key of an unknown type is passed over if it lacks a variable anyway */
	pk_test_repo_file_assert_selector (file,
					   "dummy",
					   pk_test_repo_file_os_release ("ID", "newkey", NULL),
					   "dummy.*",
					   "https://packages.example.org/any/newkey");
}

static void
pk_test_repo_file_fingerprint_func (void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(PkRepoFile) file = pk_repo_file_new ();
	g_autoptr(GHashTable) os_release = pk_test_repo_file_os_release ("ID", "debian", NULL);
	g_autoptr(PkRepoFilePlan) plan = NULL;
	g_autoptr(GString) text = g_string_new (NULL);
	g_autoptr(GString) base64 = g_string_new (NULL);
	g_autofree gchar *data = NULL;
	g_autofree gchar *encoded = NULL;
	g_autofree guchar *bin = NULL;
	g_autofree guchar *twice = NULL;
	g_auto(GStrv) lines = NULL;
	PkRepoFileKey *key;
	const gchar *begin;
	const gchar *end;
	gsize len = 0;
	gsize bin_len = 0;
	gboolean ret;

	/* take the key out of a valid file */
	data = pk_test_repo_file_load ("valid", "minimal", &len);
	begin = strstr (data, "-----BEGIN PGP PUBLIC KEY BLOCK-----\n\n");
	end = strstr (data, "-----END PGP PUBLIC KEY BLOCK-----\n");
	g_assert_nonnull (begin);
	g_assert_nonnull (end);
	begin += strlen ("-----BEGIN PGP PUBLIC KEY BLOCK-----\n\n");
	encoded = g_strndup (begin, end - begin);
	lines = g_strsplit (encoded, "\n", -1);
	for (guint i = 0; lines[i] != NULL; i++) {
		if (lines[i][0] != '=')
			g_string_append (base64, lines[i]);
	}
	bin = g_base64_decode (base64->str, &bin_len);
	g_assert_cmpuint (bin_len, >, 0);

	/* and put two copies of it into one block, which makes two primary keys */
	twice = g_malloc (bin_len * 2);
	memcpy (twice, bin, bin_len);
	memcpy (twice + bin_len, bin, bin_len);
	g_free (encoded);
	encoded = g_base64_encode (twice, bin_len * 2);
	g_string_append_len (text, data, begin - data);
	for (gsize pos = 0; pos < strlen (encoded); pos += 64) {
		g_string_append_len (text, encoded + pos, MIN (64, strlen (encoded) - pos));
		g_string_append_c (text, '\n');
	}
	g_string_append (text, end);

	/* the block is taken, since only the package manager can judge it, but gets no fingerprint */
	ret = pk_repo_file_parse (file, text->str, (gssize) text->len, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	plan = pk_repo_file_resolve (file, "dummy", os_release, &error);
	g_assert_no_error (error);
	g_assert_nonnull (plan);
	key = g_ptr_array_index (pk_repo_file_plan_get_keys (plan), 0);
	g_assert_null (pk_repo_file_key_get_fingerprint (key));
	g_assert_cmpuint (strlen (pk_repo_file_key_get_checksum (key)), ==, 64);
}

static void
pk_test_repo_file_key_content_func (void)
{
	const gchar *contents[] = {
		/* valid base64 that decodes to text */
		"dGhpcyBpcyBub3QgYSBrZXksIGJ1dCBpdCBsb29rcyBsaWtlIG9uZQ==\n",
		/* a secret key packet, which is no public key */
		"lFgEayh4/hYJKwYBBAHaRw8BAQdAorL4wJbbgzSnU7XG4gWlpKmr2wW1itS+ba9T\n",
		/* a packet that claims to be longer than the data */
		"mQINBGCRt7MBEADkYJHH\n",
		/* nothing that base64 could be decoded from */
		"====\n",
	};
	g_autoptr(GHashTable) os_release = pk_test_repo_file_os_release ("ID", "debian", NULL);
	g_autofree gchar *data = NULL;
	const gchar *begin;
	const gchar *end;
	gsize len = 0;

	data = pk_test_repo_file_load ("valid", "minimal", &len);
	begin = strstr (data, "-----BEGIN PGP PUBLIC KEY BLOCK-----\n\n");
	end = strstr (data, "-----END PGP PUBLIC KEY BLOCK-----\n");
	g_assert_nonnull (begin);
	g_assert_nonnull (end);
	begin += strlen ("-----BEGIN PGP PUBLIC KEY BLOCK-----\n\n");

	/* A block with the shape of a key is a valid file, as its content is for the
	 * package manager to judge. Data that is no public key at all is caught
	 * before a backend gets to see it, though. */
	for (guint i = 0; i < G_N_ELEMENTS (contents); i++) {
		g_autoptr(GError) error = NULL;
		g_autoptr(PkRepoFile) file = pk_repo_file_new ();
		g_autoptr(PkRepoFilePlan) plan = NULL;
		g_autoptr(GString) text = g_string_new (NULL);
		gboolean ret;

		g_string_append_len (text, data, begin - data);
		g_string_append (text, contents[i]);
		g_string_append (text, end);

		ret = pk_repo_file_parse (file, text->str, (gssize) text->len, &error);
		g_assert_no_error (error);
		g_assert_true (ret);
		plan = pk_repo_file_resolve (file, "dummy", os_release, &error);
		g_assert_error (error, PK_REPO_FILE_ERROR, PK_REPO_FILE_ERROR_INVALID);
		g_assert_null (plan);
	}
}

static void
pk_test_repo_file_plan_func (void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(PkRepoFile) file = pk_test_repo_file_parse_valid ("full");
	g_autoptr(PkRepoFile) unknown = pk_test_repo_file_parse_valid ("unknown-keys");
	g_autoptr(GHashTable) debian = NULL;
	g_autoptr(GHashTable) fedora = NULL;
	g_autoptr(GHashTable) future = NULL;
	g_autoptr(PkRepoFilePlan) plan = NULL;
	g_autoptr(PkRepoFilePlan) plan_dnf = NULL;
	g_autoptr(PkRepoFilePlan) plan_extra = NULL;
	g_autoptr(PkRepoFilePlan) plan_future = NULL;
	g_autofree const gchar **suites = NULL;
	g_autofree const gchar **channels = NULL;
	PkRepoFileKey *key;
	const gchar *str = NULL;
	gboolean flag = FALSE;
	guint32 number = 0;

	debian = pk_test_repo_file_os_release ("ID", "pureos", "VERSION_CODENAME", "crimson", NULL);
	plan = pk_repo_file_resolve (file, "apt", debian, &error);
	g_assert_no_error (error);
	g_assert_nonnull (plan);
	g_assert_cmpstr (pk_repo_file_plan_get_url_host (plan), ==, "packages.example.org");

	/* the keys of the backend, with variables filled in */
	g_assert_true (
	    g_variant_is_of_type (pk_repo_file_plan_get_extra (plan), G_VARIANT_TYPE_VARDICT));
	g_assert_true (
	    g_variant_lookup (pk_repo_file_plan_get_extra (plan), "suites", "^a&s", &suites));
	g_assert_cmpuint (g_strv_length ((gchar **) suites), ==, 2);
	g_assert_cmpstr (suites[0], ==, "crimson");
	g_assert_cmpstr (suites[1], ==, "crimson-updates");
	g_assert_false (g_variant_lookup (pk_repo_file_plan_get_extra (plan), "url", "&s", &str));
	g_assert_false (g_variant_lookup (pk_repo_file_plan_get_extra (plan), "keys", "&s", &str));

	/* the key with its checksum and fingerprint */
	g_assert_cmpuint (pk_repo_file_plan_get_keys (plan)->len, ==, 1);
	key = g_ptr_array_index (pk_repo_file_plan_get_keys (plan), 0);
	g_assert_cmpstr (pk_repo_file_key_get_name (key), ==, "main");
	g_assert_cmpstr (pk_repo_file_key_get_kind (key), ==, "openpgp");
	g_assert_true (g_str_has_prefix (pk_repo_file_key_get_data (key),
					 "-----BEGIN PGP PUBLIC KEY BLOCK-----\n\n"));
	g_assert_true (g_str_has_suffix (pk_repo_file_key_get_data (key),
					 "-----END PGP PUBLIC KEY BLOCK-----\n"));
	g_assert_cmpuint (strlen (pk_repo_file_key_get_checksum (key)), ==, 64);
	g_assert_cmpstr (pk_repo_file_key_get_fingerprint (key), ==, TEST_KEY_FINGERPRINT);

	/* two keys, of which the second has armor headers */
	fedora = pk_test_repo_file_os_release ("ID", "fedora", "VERSION_ID", "46", NULL);
	plan_dnf = pk_repo_file_resolve (file, "dnf5", fedora, &error);
	g_assert_no_error (error);
	g_assert_nonnull (plan_dnf);
	g_assert_cmpuint (pk_repo_file_plan_get_keys (plan_dnf)->len, ==, 2);
	key = g_ptr_array_index (pk_repo_file_plan_get_keys (plan_dnf), 1);
	g_assert_cmpstr (pk_repo_file_key_get_name (key), ==, "packages");
	g_assert_cmpstr (pk_repo_file_key_get_fingerprint (key), ==, TEST_KEY_FINGERPRINT);
	g_assert_true (g_variant_lookup (pk_repo_file_plan_get_extra (plan_dnf),
					 "signed-metadata",
					 "b",
					 &flag));
	g_assert_true (flag);

	/* keys that are not known are handed to the backend with their type */
	plan_extra = pk_repo_file_resolve (unknown, "dummy", debian, &error);
	g_assert_no_error (error);
	g_assert_nonnull (plan_extra);
	g_assert_cmpstr (pk_repo_file_plan_get_selector (plan_extra), ==, "dummy.*");
	g_assert_true (
	    g_variant_lookup (pk_repo_file_plan_get_extra (plan_extra), "priority", "u", &number));
	g_assert_cmpuint (number, ==, 100);
	g_assert_true (
	    g_variant_lookup (pk_repo_file_plan_get_extra (plan_extra), "flavor", "&s", &str));
	g_assert_cmpstr (str, ==, "stable/pureos");
	g_assert_true (g_variant_lookup (pk_repo_file_plan_get_extra (plan_extra),
					 "channels",
					 "^a&s",
					 &channels));
	g_assert_cmpuint (g_strv_length ((gchar **) channels), ==, 3);
	g_assert_true (
	    g_variant_lookup (pk_repo_file_plan_get_extra (plan_extra), "enabled", "b", &flag));

	/* a key of a type that is not known can not be used */
	future = pk_test_repo_file_os_release ("ID", "future", NULL);
	plan_future = pk_repo_file_resolve (unknown, "dummy", future, &error);
	g_assert_error (error, PK_REPO_FILE_ERROR, PK_REPO_FILE_ERROR_INVALID);
	g_assert_null (plan_future);
}

/**
 * pk_test_repo_file_mutate:
 * @rand: the random number generator
 * @data: the text to change
 *
 * Applies one random change to a text: a byte is replaced, removed,
 * inserted or duplicated, or the text is cut off.
 **/
static void
pk_test_repo_file_mutate (GRand *rand, GByteArray *data)
{
	const guint8 interesting[] = "\n\"'[]=#\\${}., \t\r*-_/:";
	guint pos;
	guint8 byte;

	if (data->len == 0)
		return;
	pos = (guint) g_rand_int_range (rand, 0, (gint32) data->len);
	if (g_rand_boolean (rand))
		byte = interesting[g_rand_int_range (rand, 0, sizeof (interesting))];
	else
		byte = (guint8) g_rand_int_range (rand, 0, 256);

	switch (g_rand_int_range (rand, 0, 5)) {
	case 0:
		data->data[pos] = byte;
		break;
	case 1:
		g_byte_array_remove_index (data, pos);
		break;
	case 2: {
		g_autoptr(GByteArray) tail = g_byte_array_new ();

		g_byte_array_append (tail, data->data + pos, data->len - pos);
		g_byte_array_set_size (data, pos);
		g_byte_array_append (data, &byte, 1);
		g_byte_array_append (data, tail->data, tail->len);
		break;
	}
	case 3: {
		guint end = MIN (data->len, pos + (guint) g_rand_int_range (rand, 1, 80));
		g_autoptr(GByteArray) chunk = g_byte_array_new ();

		g_byte_array_append (chunk, data->data + pos, end - pos);
		g_byte_array_append (data, chunk->data, chunk->len);
		break;
	}
	default:
		g_byte_array_set_size (data, pos);
		break;
	}
}

static void
pk_test_repo_file_mutation_func (void)
{
	g_autoptr(GPtrArray) names = pk_test_repo_file_list ("valid");
	g_autoptr(GRand) rand = g_rand_new_with_seed (20261221);
	g_autoptr(GHashTable) os_release = NULL;
	guint accepted = 0;

	os_release = pk_test_repo_file_os_release ("ID",
						   "debian",
						   "VERSION_ID",
						   "14",
						   "VERSION_CODENAME",
						   "forky",
						   NULL);

	/* whatever the input is, reading it either works or gives an error */
	for (guint i = 0; i < names->len; i++) {
		g_autofree gchar *orig = NULL;
		gsize orig_len = 0;

		orig = pk_test_repo_file_load ("valid", g_ptr_array_index (names, i), &orig_len);
		for (guint round = 0; round < 3000; round++) {
			g_autoptr(GError) error = NULL;
			g_autoptr(GByteArray) data = g_byte_array_new ();
			g_autoptr(PkRepoFile) file = pk_repo_file_new ();
			gint n_changes = g_rand_int_range (rand, 1, 4);

			g_byte_array_append (data, (const guint8 *) orig, (guint) orig_len);
			for (gint j = 0; j < n_changes; j++)
				pk_test_repo_file_mutate (rand, data);

			if (pk_repo_file_parse (file,
						(const gchar *) data->data,
						data->len,
						&error)) {
				g_autofree gchar *json = pk_repo_file_to_json (file);
				const gchar *backends[] = { "apt", "dnf5", "zypp", "dummy" };

				g_assert_no_error (error);
				g_assert_nonnull (json);
				accepted++;
				for (guint k = 0; k < G_N_ELEMENTS (backends); k++) {
					g_autoptr(PkRepoFilePlan) plan = NULL;

					plan = pk_repo_file_resolve (file,
								     backends[k],
								     os_release,
								     NULL);
					if (plan != NULL)
						g_assert_true (g_str_has_prefix (
						    pk_repo_file_plan_get_url (plan),
						    "https://"));
				}
			} else {
				g_assert_nonnull (error);
				g_assert_true (error->domain == PK_REPO_FILE_ERROR);
			}
		}
	}

	/* some changes, like one within a comment, leave a file valid */
	g_assert_cmpuint (accepted, >, 0);
}

/**
 * pk_test_repo_file_dump:
 *
 * Reads a repository file from the standard input and prints its content
 * as JSON, for comparison with other TOML parsers.
 *
 * Returns: the exit status: 0 if the file was accepted, 2 if it was rejected
 **/
static int
pk_test_repo_file_dump (void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GByteArray) data = g_byte_array_new ();
	g_autoptr(PkRepoFile) file = pk_repo_file_new ();
	g_autofree gchar *json = NULL;
	guint8 buf[4096];
	gsize n_read;

	while ((n_read = fread (buf, 1, sizeof (buf), stdin)) > 0) {
		g_byte_array_append (data, buf, (guint) n_read);
		if (data->len > 2 * PK_REPO_FILE_MAX_SIZE)
			break;
	}
	if (!pk_repo_file_parse (file, (const gchar *) data->data, data->len, &error)) {
		g_printerr ("%s\n", error->message);
		return 2;
	}
	json = pk_repo_file_to_json (file);
	g_print ("%s\n", json);
	return 0;
}

/**
 * pk_test_repo_file_write_cases:
 * @dirname: an existing directory
 *
 * Writes the invalid samples that come from the table as files, for tools
 * that want to read them like the samples which are files anyway.
 *
 * Returns: the exit status
 **/
static int
pk_test_repo_file_write_cases (const gchar *dirname)
{
	g_autoptr(GKeyFile) cases = pk_test_repo_file_cases_load ();
	g_auto(GStrv) groups = g_key_file_get_groups (cases, NULL);

	for (guint i = 0; groups[i] != NULL; i++) {
		g_autoptr(GError) error = NULL;
		g_autofree gchar *basename = NULL;
		g_autofree gchar *filename = NULL;
		g_autofree gchar *sample = NULL;

		if (g_strcmp0 (groups[i], TEST_CASES_DEFAULTS) == 0)
			continue;
		basename = g_strconcat (groups[i], ".pkgrepo", NULL);
		filename = g_build_filename (dirname, basename, NULL);
		sample = pk_test_repo_file_case_render (cases, groups[i]);
		if (!g_file_set_contents (filename, sample, -1, &error)) {
			g_printerr ("%s\n", error->message);
			return 1;
		}
	}
	return 0;
}

int
main (int argc, char **argv)
{
	if (argc >= 2 && g_strcmp0 (argv[1], "--dump") == 0)
		return pk_test_repo_file_dump ();
	if (argc >= 3 && g_strcmp0 (argv[1], "--write-invalid") == 0)
		return pk_test_repo_file_write_cases (argv[2]);

	g_test_init (&argc, &argv, NULL);

	g_test_add_func ("/repo-file/valid", pk_test_repo_file_valid_func);
	g_test_add_func ("/repo-file/cases", pk_test_repo_file_cases_func);
	g_test_add_func ("/repo-file/invalid", pk_test_repo_file_invalid_func);
	g_test_add_func ("/repo-file/info", pk_test_repo_file_info_func);
	g_test_add_func ("/repo-file/partial", pk_test_repo_file_partial_func);
	g_test_add_func ("/repo-file/id", pk_test_repo_file_id_func);
	g_test_add_func ("/repo-file/match", pk_test_repo_file_match_func);
	g_test_add_func ("/repo-file/match-order", pk_test_repo_file_match_order_func);
	g_test_add_func ("/repo-file/plan", pk_test_repo_file_plan_func);
	g_test_add_func ("/repo-file/fingerprint", pk_test_repo_file_fingerprint_func);
	g_test_add_func ("/repo-file/key-content", pk_test_repo_file_key_content_func);
	g_test_add_func ("/repo-file/mutation", pk_test_repo_file_mutation_func);

	return g_test_run ();
}
