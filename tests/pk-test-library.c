/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 *
 * Copyright (C) 2007-2014 Richard Hughes <richard@hughsie.com>
 * Copyright (C) 2011-2014 Matthias Klumpp <matthias@tenstral.net>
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

#include <locale.h>
#include <unistd.h>
#include <glib-object.h>
#include <glib/gstdio.h>
#include <gio/gunixsocketaddress.h>

#include "pk-client-helper-private.h"
#include "pk-common.h"
#include "pk-common-private.h"
#include "pk-console-private.h"
#include "pk-control.h"
#include "pk-debug.h"
#include "pk-enum.h"
#include "pk-offline-update.h"
#include "pk-os-release-private.h"
#include "pk-package.h"
#include "pk-package-id.h"
#include "pk-package-ids.h"
#include "pk-package-sack.h"
#include "pk-progress-bar.h"
#include "pk-results.h"
#include "pk-task-text.h"
#include "pk-task-wrapper.h"
#include "pk-transaction-list.h"

static void
pk_test_bitfield_func (void)
{
	gchar *text;
	PkBitfield filter;
	gint value;
	PkBitfield values;

	/* check we can convert filter bitfield to text (none) */
	text = pk_filter_bitfield_to_string (pk_bitfield_value (PK_FILTER_ENUM_NONE));
	g_assert_cmpstr (text, ==, "none");
	g_free (text);

	/* check we can invert a bit 1 -> 0 */
	values = pk_bitfield_value (PK_FILTER_ENUM_NOT_DEVELOPMENT) |
		 pk_bitfield_value (PK_FILTER_ENUM_NOT_NEWEST);
	pk_bitfield_invert (values, PK_FILTER_ENUM_NOT_DEVELOPMENT);
	g_assert_cmpint (values, ==, pk_bitfield_value (PK_FILTER_ENUM_NOT_NEWEST));

	/* check we can invert a bit 0 -> 1 */
	values = 0;
	pk_bitfield_invert (values, PK_FILTER_ENUM_NOT_DEVELOPMENT);
	g_assert_cmpint (values, ==, pk_bitfield_value (PK_FILTER_ENUM_NOT_DEVELOPMENT));

	/* check we can convert filter bitfield to text (single) */
	text = pk_filter_bitfield_to_string (pk_bitfield_value (PK_FILTER_ENUM_NOT_DEVELOPMENT));
	g_assert_cmpstr (text, ==, "~devel");
	g_free (text);

	/* check we can convert filter bitfield to text (plural) */
	text = pk_filter_bitfield_to_string (pk_bitfield_value (PK_FILTER_ENUM_NOT_DEVELOPMENT) |
					     pk_bitfield_value (PK_FILTER_ENUM_APPLICATION) |
					     pk_bitfield_value (PK_FILTER_ENUM_NEWEST));
	g_assert_cmpstr (text, ==, "newest;~devel;application");
	g_free (text);

	/* check we can convert filter text to bitfield (none) */
	filter = pk_filter_bitfield_from_string ("none");
	g_assert_cmpint (filter, ==, pk_bitfield_value (PK_FILTER_ENUM_NONE));

	/* check we can convert filter text to bitfield (single) */
	filter = pk_filter_bitfield_from_string ("~devel");
	g_assert_cmpint (filter, ==, pk_bitfield_value (PK_FILTER_ENUM_NOT_DEVELOPMENT));

	/* check we can convert filter text to bitfield (plural) */
	filter = pk_filter_bitfield_from_string ("newest;~devel;application");
	g_assert_cmpint (filter,
			 ==,
			 (pk_bitfield_value (PK_FILTER_ENUM_NOT_DEVELOPMENT) |
			  pk_bitfield_value (PK_FILTER_ENUM_APPLICATION) |
			  pk_bitfield_value (PK_FILTER_ENUM_NEWEST)));

	/* check we can add / remove bitfield */
	filter = pk_bitfield_value (PK_FILTER_ENUM_NOT_DEVELOPMENT) |
		 pk_bitfield_value (PK_FILTER_ENUM_APPLICATION) |
		 pk_bitfield_value (PK_FILTER_ENUM_NEWEST);
	pk_bitfield_add (filter, PK_FILTER_ENUM_NOT_FREE);
	pk_bitfield_remove (filter, PK_FILTER_ENUM_NOT_DEVELOPMENT);
	text = pk_filter_bitfield_to_string (filter);
	g_assert_cmpstr (text, ==, "newest;application;~free");
	g_free (text);

	/* check we can test enum presence */
	filter = pk_bitfield_value (PK_FILTER_ENUM_NOT_DEVELOPMENT) |
		 pk_bitfield_value (PK_FILTER_ENUM_APPLICATION) |
		 pk_bitfield_value (PK_FILTER_ENUM_NEWEST);
	g_assert_true (pk_bitfield_contain (filter, PK_FILTER_ENUM_NOT_DEVELOPMENT));

	/* check we can test enum false-presence */
	g_assert_true (!pk_bitfield_contain (filter, PK_FILTER_ENUM_FREE));

	/* check we can add / remove bitfield to nothing */
	filter = pk_bitfield_value (PK_FILTER_ENUM_NOT_DEVELOPMENT);
	pk_bitfield_remove (filter, PK_FILTER_ENUM_NOT_DEVELOPMENT);
	text = pk_filter_bitfield_to_string (filter);
	g_assert_cmpstr (text, ==, "none");
	g_free (text);

	/* role bitfield from enums (unknown) */
	values = pk_bitfield_from_enums (PK_ROLE_ENUM_UNKNOWN, -1);
	g_assert_cmpint (values, ==, pk_bitfield_value (PK_ROLE_ENUM_UNKNOWN));

	/* role bitfield from enums (random) */
	values = pk_bitfield_from_enums (PK_ROLE_ENUM_SEARCH_GROUP,
					 PK_ROLE_ENUM_SEARCH_DETAILS,
					 -1);
	g_assert_cmpint (values,
			 ==,
			 (pk_bitfield_value (PK_ROLE_ENUM_SEARCH_DETAILS) |
			  pk_bitfield_value (PK_ROLE_ENUM_SEARCH_GROUP)));

	/* group bitfield from enums (unknown) */
	values = pk_bitfield_from_enums (PK_GROUP_ENUM_UNKNOWN, -1);
	g_assert_cmpint (values, ==, pk_bitfield_value (PK_GROUP_ENUM_UNKNOWN));

	/* group bitfield from enums (random) */
	values = pk_bitfield_from_enums (PK_GROUP_ENUM_ACCESSIBILITY, -1);
	g_assert_cmpint (values, ==, (pk_bitfield_value (PK_GROUP_ENUM_ACCESSIBILITY)));

	/* group bitfield to text (unknown) */
	values = pk_bitfield_from_enums (PK_GROUP_ENUM_UNKNOWN, -1);
	text = pk_group_bitfield_to_string (values);
	g_assert_cmpstr (text, ==, "unknown");
	g_free (text);

	/* group bitfield to text (first and last) */
	values = pk_bitfield_from_enums (PK_GROUP_ENUM_ACCESSIBILITY, PK_GROUP_ENUM_UNKNOWN, -1);
	text = pk_group_bitfield_to_string (values);
	g_assert_cmpstr (text, ==, "unknown;accessibility");
	g_free (text);

	/* group bitfield to text (random) */
	values = pk_bitfield_from_enums (PK_GROUP_ENUM_UNKNOWN, PK_GROUP_ENUM_REPOS, -1);
	text = pk_group_bitfield_to_string (values);
	g_assert_cmpstr (text, ==, "unknown;repos");
	g_free (text);

	/* priority check missing */
	values = pk_bitfield_value (PK_ROLE_ENUM_SEARCH_DETAILS) |
		 pk_bitfield_value (PK_ROLE_ENUM_SEARCH_GROUP);
	value = pk_bitfield_contain_priority (values, PK_ROLE_ENUM_SEARCH_FILE, -1);
	g_assert_cmpint (value, ==, -1);

	/* priority check first */
	value = pk_bitfield_contain_priority (values, PK_ROLE_ENUM_SEARCH_GROUP, -1);
	g_assert_cmpint (value, ==, PK_ROLE_ENUM_SEARCH_GROUP);

	/* priority check second, correct */
	value = pk_bitfield_contain_priority (values,
					      PK_ROLE_ENUM_SEARCH_FILE,
					      PK_ROLE_ENUM_SEARCH_GROUP,
					      -1);
	g_assert_cmpint (value, ==, PK_ROLE_ENUM_SEARCH_GROUP);
}

gchar *_tid = NULL;

static void
pk_test_os_rdns_func (void)
{
	const struct
	{
		const gchar *url;
		const gchar *suffix;
		const gchar *expected;
	} cases[] = {
		{ "https://www.debian.org/", "debian", "org.debian.debian" },
		{ "https://fedoraproject.org/", "fedora", "org.fedoraproject.fedora" },
		{ "http://www.ubuntu.com/", "ubuntu", "com.ubuntu.ubuntu" },
		{ "https://example.org/some/path", "x", "org.example.x" },
		{ "example.org", "x", "org.example.x" },
		{ "https://www.example.org/", NULL, "org.example" },
		{ "https://www.example.org/", "", "org.example" },
		{ "localhost", "os", "localhost.os" },
	};

	/* the same algorithm as as_utils_dns_to_rdns() in AppStream */
	for (guint i = 0; i < G_N_ELEMENTS (cases); i++) {
		g_autofree gchar *rdns = pk_os_dns_to_rdns (cases[i].url, cases[i].suffix);
		g_assert_cmpstr (rdns, ==, cases[i].expected);
	}
}

/**
 * pk_test_os_release_write:
 * @root: the fake root directory
 * @subdir: the directory below @root to hold the file, e.g. "etc"
 * @contents: the text of the os-release file
 *
 * Places an os-release file in a fake root.
 **/
static void
pk_test_os_release_write (const gchar *root, const gchar *subdir, const gchar *contents)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = g_build_filename (root, subdir, NULL);
	g_autofree gchar *filename = g_build_filename (dir, "os-release", NULL);

	g_assert_cmpint (g_mkdir_with_parents (dir, 0755), ==, 0);
	g_file_set_contents (filename, contents, -1, &error);
	g_assert_no_error (error);
}

static void
pk_test_os_release_func (void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GHashTable) vars = NULL;
	g_autofree gchar *root = NULL;
	g_autofree gchar *etc_file = NULL;

	root = g_dir_make_tmp ("pk-test-os-release-XXXXXX", &error);
	g_assert_no_error (error);

	/* no os-release at all */
	vars = pk_os_release_load (root, &error);
	g_assert_error (error, G_FILE_ERROR, G_FILE_ERROR_NOENT);
	g_assert_null (vars);
	g_clear_error (&error);

	/* the vendor copy is used when /etc has none */
	pk_test_os_release_write (root, "usr/lib", "ID=vendor\n");
	vars = pk_os_release_load (root, &error);
	g_assert_no_error (error);
	g_assert_cmpstr (g_hash_table_lookup (vars, "ID"), ==, "vendor");
	g_clear_pointer (&vars, g_hash_table_unref);

	/* a rolling release without VERSION_ID, plus lines to be skipped */
	pk_test_os_release_write (root,
				  "etc",
				  "# a comment\n"
				  "\n"
				  "ID=debian\n"
				  "  NAME=\"Debian GNU/Linux\"  \n"
				  "PRETTY_NAME='Debian \"forky\"'\n"
				  "VERSION_CODENAME=forky\n"
				  "ID_LIKE=\"one two\"\n"
				  "EMPTY=\n"
				  "lower=case\n"
				  "9DIGIT=first\n"
				  "NO_ASSIGNMENT\n"
				  "BROKEN=\"unterminated\n"
				  "TWICE=first\n"
				  "TWICE=second\n"
				  "GONE=value\n"
				  "GONE=\"\"\n"
				  "LAST=no-newline");
	vars = pk_os_release_load (root, &error);
	g_assert_no_error (error);
	g_assert_cmpstr (g_hash_table_lookup (vars, "ID"), ==, "debian");
	g_assert_cmpstr (g_hash_table_lookup (vars, "NAME"), ==, "Debian GNU/Linux");
	g_assert_cmpstr (g_hash_table_lookup (vars, "PRETTY_NAME"), ==, "Debian \"forky\"");
	g_assert_cmpstr (g_hash_table_lookup (vars, "VERSION_CODENAME"), ==, "forky");
	g_assert_cmpstr (g_hash_table_lookup (vars, "ID_LIKE"), ==, "one two");
	g_assert_cmpstr (g_hash_table_lookup (vars, "TWICE"), ==, "second");
	g_assert_cmpstr (g_hash_table_lookup (vars, "LAST"), ==, "no-newline");
	g_assert_null (g_hash_table_lookup (vars, "VERSION_ID"));
	g_assert_null (g_hash_table_lookup (vars, "EMPTY"));
	g_assert_null (g_hash_table_lookup (vars, "GONE"));
	g_assert_null (g_hash_table_lookup (vars, "lower"));
	g_assert_null (g_hash_table_lookup (vars, "9DIGIT"));
	g_assert_null (g_hash_table_lookup (vars, "NO_ASSIGNMENT"));
	g_assert_null (g_hash_table_lookup (vars, "BROKEN"));
	g_assert_cmpuint (g_hash_table_size (vars), ==, 7);

	/* clean up */
	etc_file = g_build_filename (root, "etc", "os-release", NULL);
	g_assert_cmpint (g_unlink (etc_file), ==, 0);
	g_clear_pointer (&etc_file, g_free);
	etc_file = g_build_filename (root, "usr", "lib", "os-release", NULL);
	g_assert_cmpint (g_unlink (etc_file), ==, 0);
	{
		g_autofree gchar *etc = g_build_filename (root, "etc", NULL);
		g_autofree gchar *usr_lib = g_build_filename (root, "usr", "lib", NULL);
		g_autofree gchar *usr = g_build_filename (root, "usr", NULL);
		g_assert_cmpint (g_rmdir (etc), ==, 0);
		g_assert_cmpint (g_rmdir (usr_lib), ==, 0);
		g_assert_cmpint (g_rmdir (usr), ==, 0);
		g_assert_cmpint (g_rmdir (root), ==, 0);
	}
}

static void
pk_test_common_func (void)
{
	gchar *present;
	GDate *date;

	present = pk_get_os_id ();
	g_assert_cmpstr (present, ==, "selftest;11.91;i686");
	g_free (present);

	/* AppStream component ID of the OS under test */
	present = pk_get_os_appstream_id (NULL);
	g_assert_cmpstr (present, ==, "org.selftest.selftest");
	g_free (present);

	/* get present iso8601 */
	present = pk_iso8601_present ();
	g_assert_true (present != NULL);
	g_free (present);

	/* zero length date */
	date = pk_iso8601_to_date ("");
	g_assert_true (date == NULL);

	/* no day specified */
	date = pk_iso8601_to_date ("2004-01");
	g_assert_true (date == NULL);

	/* date _and_ time specified */
	date = pk_iso8601_to_date ("2009-05-08 13:11:12");
	g_assert_cmpint (date->day, ==, 8);
	g_assert_cmpint (date->month, ==, 5);
	g_assert_cmpint (date->year, ==, 2009);
	g_date_free (date);

	/* correct date format */
	date = pk_iso8601_to_date ("2004-02-01");
	g_assert_cmpint (date->day, ==, 1);
	g_assert_cmpint (date->month, ==, 2);
	g_assert_cmpint (date->year, ==, 2004);
	g_date_free (date);
}

static void
pk_test_file_func (void)
{
	g_autoptr(PkFile) dir = pk_file_new_from_disk ("/");
	g_autoptr(PkFile) missing = pk_file_new_from_disk ("/does/not/exist");
	g_autoptr(PkFile) given = pk_file_new ("/x", PK_FILE_KIND_ENUM_SYMLINK);
	g_autoptr(PkFile) copy = pk_file_copy (given);

	g_assert_cmpint (pk_file_get_kind (dir), ==, PK_FILE_KIND_ENUM_DIRECTORY);
	g_assert_cmpint (pk_file_get_kind (missing), ==, PK_FILE_KIND_ENUM_UNKNOWN);
	g_assert_cmpstr (pk_file_get_path (copy), ==, "/x");
	g_assert_cmpint (pk_file_get_kind (copy), ==, PK_FILE_KIND_ENUM_SYMLINK);
}

static void
pk_test_enum_func (void)
{
	const gchar *string;
	PkRoleEnum role_value;

	/* find value */
	role_value = pk_role_enum_from_string ("search-file");
	g_assert_cmpint (role_value, ==, PK_ROLE_ENUM_SEARCH_FILE);

	/* find string */
	string = pk_role_enum_to_string (PK_ROLE_ENUM_SEARCH_FILE);
	g_assert_cmpstr (string, ==, "search-file");

	/* check we convert all the role bitfield */
	for (guint i = 1; i < PK_ROLE_ENUM_LAST; i++) {
		string = pk_role_enum_to_string (i);
		if (string == NULL) {
			/* so we get the value of i in the assert text */
			g_assert_cmpint (0, ==, i);
			break;
		}
	}

	/* check we convert all the status bitfield */
	for (guint i = 1; i < PK_STATUS_ENUM_LAST; i++) {
		string = pk_status_enum_to_string (i);
		if (string == NULL) {
			/* so we get the value of i in the assert text */
			g_assert_cmpint (0, ==, i);
			break;
		}
	}

	/* check we convert all the exit bitfield */
	for (guint i = 0; i < PK_EXIT_ENUM_LAST; i++) {
		string = pk_exit_enum_to_string (i);
		if (string == NULL) {
			/* so we get the value of i in the assert text */
			g_assert_cmpint (0, ==, i);
			break;
		}
	}

	/* check we convert all the filter bitfield */
	for (guint i = 0; i < PK_FILTER_ENUM_LAST; i++) {
		string = pk_filter_enum_to_string (i);
		if (string == NULL) {
			/* so we get the value of i in the assert text */
			g_assert_cmpint (0, ==, i);
			break;
		}
	}

	/* check we convert all the restart bitfield */
	for (guint i = 0; i < PK_RESTART_ENUM_LAST; i++) {
		string = pk_restart_enum_to_string (i);
		if (string == NULL) {
			/* so we get the value of i in the assert text */
			g_assert_cmpint (0, ==, i);
			break;
		}
	}

	/* check we convert all the error_code bitfield */
	for (guint i = 0; i < PK_ERROR_ENUM_LAST; i++) {
		string = pk_error_enum_to_string (i);
		if (string == NULL) {
			/* so we get the value of i in the assert text */
			g_assert_cmpint (0, ==, i);
			break;
		}
	}

	/* check we convert all the group bitfield */
	for (guint i = 1; i < PK_GROUP_ENUM_LAST; i++) {
		string = pk_group_enum_to_string (i);
		if (string == NULL) {
			/* so we get the value of i in the assert text */
			g_assert_cmpint (0, ==, i);
			break;
		}
	}

	/* check we convert all the info bitfield */
	for (guint i = 1; i < PK_INFO_ENUM_LAST; i++) {
		string = pk_info_enum_to_string (i);
		if (string == NULL) {
			/* so we get the value of i in the assert text */
			g_assert_cmpint (0, ==, i);
			break;
		}
	}

	/* check we convert all the severity bitfield */
	for (guint i = 1; i < PK_SEVERITY_ENUM_LAST; i++) {
		string = pk_severity_enum_to_string (i);
		if (string == NULL) {
			/* so we get the value of i in the assert text */
			g_assert_cmpint (0, ==, i);
			break;
		}
		g_assert_cmpint (pk_severity_enum_from_string (string), ==, i);
	}

	/* check we convert all the transaction flag bitfield */
	for (guint i = 0; i < PK_TRANSACTION_FLAG_ENUM_LAST; i++) {
		string = pk_transaction_flag_enum_to_string (i);
		if (string == NULL) {
			/* so we get the value of i in the assert text */
			g_assert_cmpint (0, ==, i);
			break;
		}
	}

	/* check we convert all the OS release kinds */
	for (guint i = 0; i < PK_RELEASE_KIND_ENUM_LAST; i++) {
		string = pk_release_kind_enum_to_string (i);
		if (string == NULL) {
			/* so we get the value of i in the assert text */
			g_assert_cmpint (0, ==, i);
			break;
		}
	}
}

static void
pk_test_string_safe_func (void)
{
	const gchar *valid[] = { "",
				 "richardhughes",
				 "Grüße aus Köln",
				 "/usr/bin/foo",
				 "font(:lang=de)",
				 "foo;1:2.36-9~rc1;x86_64;debian;",
				 NULL };
	const gchar *invalid[] = { "richard$\xffhughes",
				   "overlong\xc0\xaf",
				   "surrogate\xed\xa0\x80",
				   "evil\tsecond",
				   "evil\nsecond",
				   "evil\x1b[2J",
				   "evil\x7f",
				   "evil\xc2\x9b"
				   "2J", /* U+009B, the C1 CSI */
				   NULL };

	for (guint i = 0; valid[i] != NULL; i++)
		g_assert_true (pk_check_string_safe (valid[i], -1));
	for (guint i = 0; invalid[i] != NULL; i++)
		g_assert_false (pk_check_string_safe (invalid[i], -1));
	g_assert_false (pk_check_string_safe (NULL, -1));

	/* only the first @len bytes are checked, and they must not contain a nul byte */
	g_assert_true (pk_check_string_safe ("ok\nevil", 2));
	g_assert_false (pk_check_string_safe ("ok\nevil", 3));
	g_assert_false (pk_check_string_safe ("ok\0evil", 7));
	g_assert_true (pk_check_string_safe ("ok", 0));
}

static void
pk_test_package_id_func (void)
{
	gboolean ret;
	gchar *text;
	gchar **sections;

	/* check not valid - NULL */
	ret = pk_package_id_check (NULL);
	g_assert_true (!ret);

	/* check not valid - no name */
	ret = pk_package_id_check (";0.0.1;i386;fedora;");
	g_assert_true (!ret);

	/* check not valid - invalid */
	ret = pk_package_id_check ("moo;0.0.1;i386;");
	g_assert_true (!ret);

	/* check valid */
	ret = pk_package_id_check ("moo;0.0.1;i386;fedora;");
	g_assert_true (ret);

	/* check valid - epoch, tilde and a local path */
	ret = pk_package_id_check ("moo;1:0.0.1~rc1;i386;fedora;/tmp/moo.rpm");
	g_assert_true (ret);

	/* check not valid - control characters */
	ret = pk_package_id_check ("moo;0.0.1\n;i386;fedora;");
	g_assert_true (!ret);
	ret = pk_package_id_check ("moo;0.0.1;i386;fedora;\x1b[2J");
	g_assert_true (!ret);

	/* id build */
	text = pk_package_id_build ("moo", "0.0.1", "i386", "fedora", NULL);
	g_assert_cmpstr (text, ==, "moo;0.0.1;i386;fedora;");
	g_free (text);

	/* id build partial */
	text = pk_package_id_build ("moo", NULL, NULL, NULL, NULL);
	g_assert_cmpstr (text, ==, "moo;;;;");
	g_free (text);

	/* test printable */
	text = pk_package_id_to_printable ("moo;0.0.1;i386;fedora;");
	g_assert_cmpstr (text, ==, "moo_0.0.1.i386");
	g_free (text);

	/* test printable no arch */
	text = pk_package_id_to_printable ("moo;0.0.1;;;");
	g_assert_cmpstr (text, ==, "moo_0.0.1");
	g_free (text);

	/* test printable just name */
	text = pk_package_id_to_printable ("moo;;;;");
	g_assert_cmpstr (text, ==, "moo");
	g_free (text);

	/* test on real packageid */
	sections = pk_package_id_split (
	    "kde-i18n-csb;4:3.5.8~pre20071001-0ubuntu1;all;ubuntu-main;auto");
	g_assert_true (sections != NULL);
	g_assert_cmpstr (sections[0], ==, "kde-i18n-csb");
	g_assert_cmpstr (sections[1], ==, "4:3.5.8~pre20071001-0ubuntu1");
	g_assert_cmpstr (sections[2], ==, "all");
	g_assert_cmpstr (sections[3], ==, "ubuntu-main");
	g_assert_cmpstr (sections[4], ==, "auto");
	g_strfreev (sections);

	/* test on short packageid */
	sections = pk_package_id_split ("kde-i18n-csb;4:3.5.8~pre20071001-0ubuntu1;;;");
	g_assert_true (sections != NULL);
	g_assert_cmpstr (sections[0], ==, "kde-i18n-csb");
	g_assert_cmpstr (sections[1], ==, "4:3.5.8~pre20071001-0ubuntu1");
	g_assert_cmpstr (sections[2], ==, "");
	g_assert_cmpstr (sections[3], ==, "");
	g_assert_cmpstr (sections[4], ==, "");
	g_strfreev (sections);

	/* test fail under */
	sections = pk_package_id_split ("foo;moo");
	g_assert_true (sections == NULL);

	/* test fail over */
	sections = pk_package_id_split ("foo;moo;dave;clive;dan;rick");
	g_assert_true (sections == NULL);

	/* test fail missing first */
	sections = pk_package_id_split (";0.1.2;i386;data");
	g_assert_true (sections == NULL);
}

static void
pk_test_package_ids_func (void)
{
	gboolean ret;
	gchar *package_ids_blank[] = { NULL };
	gchar **package_ids;

	/* parse va_list */
	package_ids = pk_package_ids_from_string ("foo;0.0.1;i386;fedora;&bar;0.1.1;noarch;livna;");
	g_assert_true (package_ids != NULL);

	/* verify size */
	g_assert_cmpint (g_strv_length (package_ids), ==, 2);

	/* verify blank */
	ret = pk_package_ids_check (package_ids_blank);
	g_assert_true (!ret);

	/* verify */
	ret = pk_package_ids_check (package_ids);
	g_assert_true (ret);

	g_strfreev (package_ids);
}

static void
pk_test_results_func (void)
{
	gboolean ret;
	PkResults *results;
	PkExitEnum exit_enum;
	GPtrArray *packages;
	PkPackage *item;
	PkInfoEnum info;
	gchar *package_id;
	gchar *summary;
	GError *error = NULL;

	/* get results */
	results = pk_results_new ();
	g_assert_true (results != NULL);

	/* get exit code of unset results */
	exit_enum = pk_results_get_exit_code (results);
	g_assert_cmpint (exit_enum, ==, PK_EXIT_ENUM_UNKNOWN);

	/* get package list of unset results */
	packages = pk_results_get_package_array (results);
	g_assert_cmpint (packages->len, ==, 0);
	g_ptr_array_unref (packages);

	/* no restart was requested */
	g_assert_cmpint (pk_results_get_require_restart_worst (results), ==, PK_RESTART_ENUM_NONE);

	/* set valid exit code */
	ret = pk_results_set_exit_code (results, PK_EXIT_ENUM_CANCELLED);
	g_assert_true (ret);

	/* get exit code of set results */
	exit_enum = pk_results_get_exit_code (results);
	g_assert_cmpint (exit_enum, ==, PK_EXIT_ENUM_CANCELLED);

	/* add package */
	item = pk_package_new ();
	g_object_set (item,
		      "info",
		      PK_INFO_ENUM_AVAILABLE,
		      "summary",
		      "Power manager for GNOME",
		      NULL);
	ret = pk_package_set_id (item, "gnome-power-manager;0.1.2;i386;fedora;", &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	ret = pk_results_add_package (results, item);
	g_object_unref (item);
	g_assert_true (ret);

	/* get package list of set results */
	packages = pk_results_get_package_array (results);
	g_assert_cmpint (packages->len, ==, 1);

	/* check data */
	item = g_ptr_array_index (packages, 0);
	g_object_get (item, "info", &info, "package-id", &package_id, "summary", &summary, NULL);
	g_assert_cmpint (info, ==, PK_INFO_ENUM_AVAILABLE);
	g_assert_cmpstr ("gnome-power-manager;0.1.2;i386;fedora;", ==, package_id);
	g_assert_cmpstr ("Power manager for GNOME", ==, summary);
	g_object_ref (item);
	g_ptr_array_unref (packages);
	g_free (package_id);
	g_free (summary);

	/* check ref */
	g_object_get (item, "info", &info, "package-id", &package_id, "summary", &summary, NULL);
	g_assert_cmpint (info, ==, PK_INFO_ENUM_AVAILABLE);
	g_assert_cmpstr ("gnome-power-manager;0.1.2;i386;fedora;", ==, package_id);
	g_assert_cmpstr ("Power manager for GNOME", ==, summary);
	g_object_unref (item);
	g_free (package_id);
	g_free (summary);

	/* a later state of the same package replaces the earlier one in place */
	item = pk_package_new ();
	ret = pk_package_set_id (item, "powertop;1.8-1;i386;fedora;", &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	pk_results_add_package (results, item);
	g_object_unref (item);
	item = pk_package_new ();
	pk_package_set_info (item, PK_INFO_ENUM_INSTALLING);
	ret = pk_package_set_id (item, "gnome-power-manager;0.1.2;i386;fedora;", &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	pk_results_add_package (results, item);
	g_object_unref (item);
	packages = pk_results_get_package_array (results);
	g_assert_cmpint (packages->len, ==, 2);
	item = g_ptr_array_index (packages, 0);
	g_assert_cmpstr (pk_package_get_id (item), ==, "gnome-power-manager;0.1.2;i386;fedora;");
	g_assert_cmpint (pk_package_get_info (item), ==, PK_INFO_ENUM_INSTALLING);
	g_ptr_array_unref (packages);

	g_object_unref (results);
}

static void
pk_test_package_func (void)
{
	gboolean ret;
	PkPackage *package;
	const gchar *id;
	gchar *text;
	GError *error = NULL;

	/* get package */
	package = pk_package_new ();
	g_assert_true (package != NULL);

	/* get id of unset package */
	id = pk_package_get_id (package);
	g_assert_cmpstr (id, ==, NULL);

	/* get id of unset package */
	g_object_get (package, "package-id", &text, NULL);
	g_assert_cmpstr (text, ==, NULL);
	g_free (text);

	/* set invalid id */
	ret = pk_package_set_id (package, "gnome-power-manager", &error);
	g_assert_error (error, 1, 0);
	g_assert_true (!ret);
	g_clear_error (&error);

	/* set invalid id (sections) */
	ret = pk_package_set_id (package, "gnome-power-manager;0.1.2;i386", &error);
	g_assert_error (error, 1, 0);
	g_assert_true (!ret);
	g_clear_error (&error);

	/* set invalid id (sections) */
	ret = pk_package_set_id (package,
				 "gnome-power-manager;0.1.2;i386;fedora;auto;dave",
				 &error);
	g_assert_error (error, 1, 0);
	g_assert_true (!ret);
	g_clear_error (&error);

	/* set invalid name */
	ret = pk_package_set_id (package, ";0.1.2;i386;fedora;manual", &error);
	g_assert_error (error, 1, 0);
	g_assert_true (!ret);
	g_clear_error (&error);

	/* set valid name */
	ret = pk_package_set_id (package, "gnome-power-manager;0.1.2;i386;fedora;", &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	/* get id of set package */
	id = pk_package_get_id (package);
	g_assert_cmpstr (id, ==, "gnome-power-manager;0.1.2;i386;fedora;");

	/* get name of set package */
	g_object_get (package, "package-id", &text, NULL);
	g_assert_cmpstr (text, ==, "gnome-power-manager;0.1.2;i386;fedora;");
	g_free (text);

	/* check the split fields */
	g_assert_cmpstr (pk_package_get_name (package), ==, "gnome-power-manager");
	g_assert_cmpstr (pk_package_get_version (package), ==, "0.1.2");
	g_assert_cmpstr (pk_package_get_arch (package), ==, "i386");
	g_assert_cmpstr (pk_package_get_origin (package), ==, "fedora");
	g_assert_cmpstr (pk_package_get_data (package), ==, "");

	ret = pk_package_set_id (package, "gnome-power-manager;0.1.2;i386;fedora;manual", &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_cmpstr (pk_package_get_origin (package), ==, "fedora");
	g_assert_cmpstr (pk_package_get_data (package), ==, "manual");

	g_object_unref (package);
}

static PkPackage *
pk_test_package_new_for_id (const gchar *package_id)
{
	PkPackage *package = pk_package_new ();
	g_assert_true (pk_package_set_id (package, package_id, NULL));
	return package;
}

static void
pk_test_package_compare_func (void)
{
	g_autoptr(PkPackage) bash = pk_test_package_new_for_id ("bash;5.3;amd64;repo;");
	g_autoptr(PkPackage) bash_doc = pk_test_package_new_for_id ("bash-doc;5.3;all;repo;");
	g_autoptr(PkPackage) foo_19 = pk_test_package_new_for_id ("foo;1.9;amd64;repo;");
	g_autoptr(PkPackage) foo_110 = pk_test_package_new_for_id ("foo;1.10;amd64;repo;");
	g_autoptr(PkPackage) foo_110_i386 = pk_test_package_new_for_id ("foo;1.10;i386;repo;");
	g_autoptr(PkPackage) foo_110_other = pk_test_package_new_for_id ("foo;1.10;amd64;other;");
	g_autoptr(PkPackage) foo_109 = pk_test_package_new_for_id ("foo;1.09;amd64;repo;");
	g_autoptr(PkPackage) foo_1100 = pk_test_package_new_for_id ("foo;1.10.0;amd64;repo;");
	g_autoptr(PkPackage) foo_110a = pk_test_package_new_for_id ("foo;1.10a;amd64;repo;");
	g_autoptr(PkPackageSack) sack = pk_package_sack_new ();
	g_autoptr(GPtrArray) array = NULL;

	/* name first, a longer name with the same prefix sorts after */
	g_assert_cmpint (pk_package_compare (bash, bash_doc), <, 0);
	g_assert_cmpint (pk_package_compare (bash_doc, bash), >, 0);

	/* numbers in versions are compared by value */
	g_assert_cmpint (pk_package_compare (foo_19, foo_110), <, 0);
	g_assert_cmpint (pk_package_compare (foo_110, foo_19), >, 0);
	g_assert_cmpint (pk_package_compare (foo_109, foo_110), <, 0);

	/* leading zeros do not change the value, but still give a fixed order */
	g_assert_cmpint (pk_package_compare (foo_109, foo_19), <, 0);
	g_assert_cmpint (pk_package_compare (foo_19, foo_109), >, 0);

	/* a version sorts before the versions that extend it */
	g_assert_cmpint (pk_package_compare (foo_110, foo_1100), <, 0);
	g_assert_cmpint (pk_package_compare (foo_110, foo_110a), <, 0);
	g_assert_cmpint (pk_package_compare (foo_1100, foo_110a), <, 0);

	/* then the architecture, the origin does not matter */
	g_assert_cmpint (pk_package_compare (foo_110, foo_110_i386), <, 0);
	g_assert_cmpint (pk_package_compare (foo_110, foo_110_other), ==, 0);

	/* sorting a sack by name uses the same order */
	pk_package_sack_add_package (sack, foo_110_i386);
	pk_package_sack_add_package (sack, foo_110);
	pk_package_sack_add_package (sack, bash_doc);
	pk_package_sack_add_package (sack, foo_19);
	pk_package_sack_add_package (sack, bash);
	pk_package_sack_sort (sack, PK_PACKAGE_SACK_SORT_TYPE_NAME);
	array = pk_package_sack_get_array (sack);
	g_assert_cmpuint (array->len, ==, 5);
	g_assert_true (g_ptr_array_index (array, 0) == bash);
	g_assert_true (g_ptr_array_index (array, 1) == bash_doc);
	g_assert_true (g_ptr_array_index (array, 2) == foo_19);
	g_assert_true (g_ptr_array_index (array, 3) == foo_110);
	g_assert_true (g_ptr_array_index (array, 4) == foo_110_i386);
}

static void
pk_test_offline_enums_func (void)
{
	g_assert_cmpint (pk_offline_kind_from_string ("update"), ==, PK_OFFLINE_KIND_UPDATE);
	g_assert_cmpint (pk_offline_kind_from_string ("upgrade"), ==, PK_OFFLINE_KIND_UPGRADE);
	g_assert_cmpint (pk_offline_kind_from_string ("XXX"), ==, PK_OFFLINE_KIND_UNKNOWN);
	g_assert_cmpint (pk_offline_kind_from_string (NULL), ==, PK_OFFLINE_KIND_UNKNOWN);
	g_assert_cmpstr (pk_offline_kind_to_string (PK_OFFLINE_KIND_UPDATE), ==, "update");
	g_assert_cmpstr (pk_offline_kind_to_string (PK_OFFLINE_KIND_UPGRADE), ==, "upgrade");
	g_assert_null (pk_offline_kind_to_string (PK_OFFLINE_KIND_UNKNOWN));

	g_assert_cmpint (pk_offline_action_from_string ("reboot"), ==, PK_OFFLINE_ACTION_REBOOT);
	g_assert_cmpint (pk_offline_action_from_string ("power-off"),
			 ==,
			 PK_OFFLINE_ACTION_POWER_OFF);
	g_assert_cmpint (pk_offline_action_from_string ("XXX"), ==, PK_OFFLINE_ACTION_UNKNOWN);
	g_assert_cmpstr (pk_offline_action_to_string (PK_OFFLINE_ACTION_REBOOT), ==, "reboot");
	g_assert_cmpstr (pk_offline_action_to_string (PK_OFFLINE_ACTION_POWER_OFF),
			 ==,
			 "power-off");
	g_assert_null (pk_offline_action_to_string (PK_OFFLINE_ACTION_UNKNOWN));
}

static gboolean
pk_test_client_helper_timeout_cb (gpointer user_data)
{
	gboolean *timed_out = user_data;
	*timed_out = TRUE;
	return G_SOURCE_REMOVE;
}

/* Regression test for the main loop spinning at 100% CPU once the spawned
 * helper has exited: the GIOChannel watches used to be created with G_IO_IN
 * only, so a drained pipe reporting nothing but G_IO_HUP never dispatched its
 * callback - and therefore never removed its source - while poll() kept
 * returning instantly. */
static void
pk_test_client_helper_func (void)
{
	PkClientHelper *helper;
	g_autoptr(GMainContext) context = NULL;
	g_autoptr(GSource) timeout_source = NULL;
	g_autoptr(GSocket) listen_socket = NULL;
	g_autoptr(GSocket) client_socket = NULL;
	g_autoptr(GSocketAddress) address = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *tmp_dir = NULL;
	g_autofree gchar *socket_filename = NULL;
	g_autofree gchar *true_path = NULL;
	gchar *argv[] = { NULL, NULL };
	gboolean timed_out = FALSE;
	guint iterations = 0;
	gboolean ret;

	true_path = g_find_program_in_path ("true");
	g_assert_nonnull (true_path);
	argv[0] = true_path;

	tmp_dir = g_dir_make_tmp ("pk-self-test-XXXXXX", &error);
	g_assert_no_error (error);
	socket_filename = g_build_filename (tmp_dir, "helper.socket", NULL);

	/* run in a private context, so that counting main loop iterations is not
	 * confused by whatever the other tests left on the default context */
	context = g_main_context_new ();
	g_main_context_push_thread_default (context);

	/* the daemon creates and listens on the socket, the helper only accepts */
	listen_socket = g_socket_new (G_SOCKET_FAMILY_UNIX,
				      G_SOCKET_TYPE_STREAM,
				      G_SOCKET_PROTOCOL_DEFAULT,
				      &error);
	g_assert_no_error (error);
	address = g_unix_socket_address_new (socket_filename);
	g_assert_true (g_socket_bind (listen_socket, address, TRUE, &error));
	g_assert_true (g_socket_listen (listen_socket, &error));
	g_assert_no_error (error);

	helper = pk_client_helper_new ();
	ret = pk_client_helper_start (helper, listen_socket, argv, NULL, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	/* connecting makes the helper spawn `true`, which exits immediately and
	 * leaves its stdout and stderr pipes in a permanent hang-up; we keep our
	 * end of the socket open, so only those pipes can wake the main loop */
	client_socket = g_socket_new (G_SOCKET_FAMILY_UNIX,
				      G_SOCKET_TYPE_STREAM,
				      G_SOCKET_PROTOCOL_DEFAULT,
				      &error);
	g_assert_no_error (error);
	ret = g_socket_connect (client_socket, address, NULL, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	/* the watches have to notice the hang-up and remove themselves. If they do
	 * not, poll() returns immediately forever and this loop runs away, whereas
	 * a healthy run dispatches a handful of sources and then just waits. */
	timeout_source = g_timeout_source_new (500);
	g_source_set_callback (timeout_source, pk_test_client_helper_timeout_cb, &timed_out, NULL);
	g_source_attach (timeout_source, context);
	while (!timed_out) {
		g_main_context_iteration (context, TRUE);
		iterations++;
	}
	g_source_destroy (timeout_source);
	g_assert_cmpuint (iterations, <, 200);

	/* the helper has to consider the connection finished */
	g_assert_false (pk_client_helper_is_active (helper));

	/* the daemon shuts the socket down with the transaction: the helper has
	 * to stop listening instead of spinning on failed accepts, and the
	 * backend's connects are refused */
	g_assert_true (pk_client_helper_is_listening (helper));
#ifdef __linux__
	g_assert_true (g_socket_shutdown (listen_socket, TRUE, TRUE, &error));
	g_assert_no_error (error);
#else
	/* the BSDs refuse to shut down a listening socket */
	if (!g_socket_shutdown (listen_socket, TRUE, TRUE, &error)) {
		g_assert_error (error, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED);
		g_test_message ("cannot shut down a listening socket: %s", error->message);
		g_clear_error (&error);
		goto out;
	}
#endif
	for (guint i = 0; i < 10 && pk_client_helper_is_listening (helper); i++)
		g_main_context_iteration (context, FALSE);
	g_assert_false (pk_client_helper_is_listening (helper));
	g_clear_object (&client_socket);
	client_socket = g_socket_new (G_SOCKET_FAMILY_UNIX,
				      G_SOCKET_TYPE_STREAM,
				      G_SOCKET_PROTOCOL_DEFAULT,
				      &error);
	g_assert_no_error (error);
	g_assert_false (g_socket_connect (client_socket, address, NULL, &error));
	g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CONNECTION_REFUSED);
	g_clear_error (&error);

#ifndef __linux__
out:
#endif
	ret = pk_client_helper_stop (helper, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	g_object_unref (helper);
	g_main_context_pop_thread_default (context);
	g_unlink (socket_filename);
	g_rmdir (tmp_dir);
}

#define PK_TEST_TYPE(TYPE_NAME, CTOR_NAME)     \
	{                                      \
		TYPE_NAME *var = CTOR_NAME (); \
		g_assert_true (var != NULL);   \
		g_object_unref (var);          \
	}

/* Sanity test to check all object types in public API */
static void
pk_test_object_types_func (void)
{
	PK_TEST_TYPE (PkClient, pk_client_new);
	PK_TEST_TYPE (PkClientHelper, pk_client_helper_new);
	PK_TEST_TYPE (PkControl, pk_control_new);

	PK_TEST_TYPE (PkDetails, pk_details_new);
	PK_TEST_TYPE (PkSystemUpgrade, pk_system_upgrade_new);
	PK_TEST_TYPE (PkError, pk_error_new);
	PK_TEST_TYPE (PkEulaRequired, pk_eula_required_new);
	PK_TEST_TYPE (PkFiles, pk_files_new);

	PK_TEST_TYPE (PkItemProgress, pk_item_progress_new);
	PK_TEST_TYPE (PkPackage, pk_package_new);
	PK_TEST_TYPE (PkPackageSack, pk_package_sack_new);
	PK_TEST_TYPE (PkProgressBar, pk_progress_bar_new);

	PK_TEST_TYPE (PkProgress, pk_progress_new);
	PK_TEST_TYPE (PkRepoDetail, pk_repo_detail_new);
	PK_TEST_TYPE (PkSigningKeyRequired, pk_signing_key_required_new);
	PK_TEST_TYPE (PkRequireRestart, pk_require_restart_new);
	PK_TEST_TYPE (PkResults, pk_results_new);

	PK_TEST_TYPE (PkSource, pk_source_new);
	PK_TEST_TYPE (PkTask, pk_task_new);
	PK_TEST_TYPE (PkTaskText, pk_task_text_new);
	PK_TEST_TYPE (PkTaskWrapper, pk_task_wrapper_new);
	PK_TEST_TYPE (PkTransactionList, pk_transaction_list_new);

	PK_TEST_TYPE (PkHistoryItem, pk_history_item_new);
	PK_TEST_TYPE (PkUpdateDetail, pk_update_detail_new);
}

static void
pk_test_console_func (void)
{
	g_autofree gchar *old_locale = g_strdup (setlocale (LC_CTYPE, NULL));
	gchar *text;
	PkConsoleTable *table;

	/* the width calculations need a UTF-8 locale */
	if (setlocale (LC_CTYPE, "C.UTF-8") == NULL) {
		g_test_skip ("C.UTF-8 locale is not available");
		return;
	}

	/* columns are aligned, the last cell is not padded */
	table = pk_console_table_new (3);
	pk_console_table_set_header (table, "Name", "Version", "Summary");
	pk_console_table_set_flexible (table, 2);
	pk_console_table_add_row (table, "bash", "5.2", "GNU Bourne Again SHell");
	pk_console_table_add_row (table, "zsh", "5.9.1", "Z shell");
	text = pk_console_table_render (table, 100, FALSE);
	g_assert_cmpstr (text,
			 ==,
			 "Name  Version  Summary\n"
			 "bash  5.2      GNU Bourne Again SHell\n"
			 "zsh   5.9.1    Z shell\n");
	g_free (text);

	/* the flexible column is truncated to fit */
	text = pk_console_table_render (table, 30, FALSE);
	g_assert_cmpstr (text,
			 ==,
			 "Name  Version  Summary\n"
			 "bash  5.2      GNU Bourne A...\n"
			 "zsh   5.9.1    Z shell\n");
	g_free (text);

	/* colors do not affect the alignment */
	pk_console_table_set_color (table, 0, "\033[1m");
	text = pk_console_table_render (table, 100, TRUE);
	g_assert_cmpstr (text,
			 ==,
			 "\033[1mName  Version  Summary\033[0m\n"
			 "bash  5.2      GNU Bourne Again SHell\n"
			 "\033[1mzsh\033[0m   5.9.1    Z shell\n");
	g_free (text);
	pk_console_table_free (table);

	/* empty columns are left out, multibyte text is aligned by display width */
	table = pk_console_table_new (3);
	pk_console_table_set_header (table, "A", "B", "C");
	pk_console_table_set_indent (table, 2);
	pk_console_table_add_row (table, "über", NULL, "z");
	pk_console_table_add_row (table, "yy", "", "");
	text = pk_console_table_render (table, 100, FALSE);
	g_assert_cmpstr (text,
			 ==,
			 "  A     C\n"
			 "  über  z\n"
			 "  yy\n");
	g_free (text);

	/* text lines get the table indentation, blank ones stay empty */
	pk_console_table_add_text (table, "note\n\nend");
	text = pk_console_table_render (table, 100, FALSE);
	g_assert_cmpstr (text,
			 ==,
			 "  A     C\n"
			 "  über  z\n"
			 "  yy\n"
			 "  note\n"
			 "\n"
			 "  end\n");
	g_free (text);
	pk_console_table_free (table);

	/* long values in a capped column only push their own line, text lines
	 * do not affect the column widths, the spacing can be changed */
	table = pk_console_table_new (3);
	pk_console_table_set_spacing (table, 0, 1);
	pk_console_table_set_max_width (table, 1, 4);
	pk_console_table_add_row (table, "*", "a", "x");
	pk_console_table_add_text (table, "    a long line of text");
	pk_console_table_add_row (table, "*", "longname", "y");
	pk_console_table_add_row (table, "*", "bc", "z");
	text = pk_console_table_render (table, 100, FALSE);
	g_assert_cmpstr (text,
			 ==,
			 "* a     x\n"
			 "    a long line of text\n"
			 "* longname  y\n"
			 "* bc    z\n");
	g_free (text);
	pk_console_table_free (table);

	/* wrap long lines, keep short ones and existing line breaks */
	text = pk_console_text_wrap ("one two three four five six", 24, 4);
	g_assert_cmpstr (text, ==, "one two three four\n    five six");
	g_free (text);
	text = pk_console_text_wrap ("short\nlines", 80, 2);
	g_assert_cmpstr (text, ==, "short\n  lines");
	g_free (text);

	/* COLUMNS overrides the detected width */
	g_setenv ("COLUMNS", "42", TRUE);
	g_assert_cmpuint (pk_console_get_width (), ==, 42);
	g_unsetenv ("COLUMNS");
	if (!isatty (STDOUT_FILENO))
		g_assert_cmpuint (pk_console_get_width (), ==, PK_CONSOLE_DEFAULT_WIDTH);

	setlocale (LC_CTYPE, old_locale);
}

int
main (int argc, char **argv)
{
	g_test_init (&argc, &argv, NULL);

	pk_debug_set_verbose (TRUE);
	pk_debug_add_log_domain (G_LOG_DOMAIN);

	/* some libraries need to know */
	g_setenv ("PK_SELF_TEST", "1", TRUE);
	g_setenv ("PK_TEST_DATA_DIR", TESTDATADIR, TRUE);

	/* tests go here */
	g_test_add_func ("/libpackagekit/common", pk_test_common_func);
	g_test_add_func ("/libpackagekit/os-rdns", pk_test_os_rdns_func);
	g_test_add_func ("/libpackagekit/os-release", pk_test_os_release_func);
	g_test_add_func ("/libpackagekit/enum", pk_test_enum_func);
	g_test_add_func ("/libpackagekit/file", pk_test_file_func);
	g_test_add_func ("/libpackagekit/bitfield", pk_test_bitfield_func);
	g_test_add_func ("/libpackagekit/string-safe", pk_test_string_safe_func);
	g_test_add_func ("/libpackagekit/package-id", pk_test_package_id_func);
	g_test_add_func ("/libpackagekit/package-ids", pk_test_package_ids_func);
	g_test_add_func ("/libpackagekit/results", pk_test_results_func);
	g_test_add_func ("/libpackagekit/package", pk_test_package_func);
	g_test_add_func ("/libpackagekit/package-compare", pk_test_package_compare_func);
	g_test_add_func ("/libpackagekit/offline-enums", pk_test_offline_enums_func);
	g_test_add_func ("/libpackagekit/object-types", pk_test_object_types_func);
	g_test_add_func ("/libpackagekit/client-helper", pk_test_client_helper_func);
	g_test_add_func ("/libpackagekit/console", pk_test_console_func);

	return g_test_run ();
}
