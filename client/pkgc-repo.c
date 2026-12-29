/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 *
 * Copyright (C) 2012-2025 Matthias Klumpp <matthias@tenstral.net>
 * Copyright (C) 2007-2014 Richard Hughes <richard@hughsie.com>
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

#include "config.h"
#include "pkgc-repo.h"

#include <glib.h>

#include "pk-console-private.h"
#include "pk-repo-file-private.h"
#include "pkgc-util.h"

/**
 * pkgc_repo_on_task_finished_cb:
 */
static void
pkgc_repo_on_task_finished_cb (GObject *source_object, GAsyncResult *res, gpointer user_data)
{
	PkgcliContext *ctx = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(PkResults) results = NULL;

	results = pk_task_generic_finish (PK_TASK (source_object), res, &error);

	if (ctx->progressbar != NULL && ctx->is_tty)
		pk_progress_bar_end (ctx->progressbar);

	if (error) {
		pkgc_print_error (ctx, "%s", error->message);
		ctx->exit_code = PKGC_EXIT_FAILURE;

		goto out;
	}

	if (results) {
		g_autoptr(GPtrArray) array = NULL;

		/* Process repo details */
		array = pk_results_get_repo_detail_array (results);
		pkgc_print_repos (ctx, array);
	}

out:
	g_main_loop_quit (ctx->loop);
}

/**
 * pkgc_repo_list:
 *
 * List configured repositories.
 */
static gint
pkgc_repo_list (PkgcliContext *ctx, PkgcliCommand *cmd, gint argc, gchar **argv)
{
	g_autoptr(GOptionContext) option_context = NULL;

	/* parse options */
	option_context = pkgc_option_context_for_command (
	    ctx,
	    cmd,
	    NULL,
	    /* TRANSLATORS: Description for pkgcli repo-list */
	    _("List all configured package repositories."));
	if (!pkgc_parse_command_options (ctx, cmd, option_context, &argc, &argv, 1))
		return PKGC_EXIT_SYNTAX_ERROR;

	/* run */
	pk_task_get_repo_list_async (PK_TASK (ctx->task),
				     ctx->filters,
				     ctx->cancellable,
				     pkgc_context_on_progress_cb,
				     ctx,
				     pkgc_repo_on_task_finished_cb,
				     ctx);

	g_main_loop_run (ctx->loop);
	return ctx->exit_code;
}

/**
 * pkgc_repo_enable:
 *
 * Enable a repository
 */
static gint
pkgc_repo_enable (PkgcliContext *ctx, PkgcliCommand *cmd, gint argc, gchar **argv)
{
	g_autoptr(GOptionContext) option_context = NULL;
	const gchar *repo_id;

	/* parse options */
	option_context = pkgc_option_context_for_command (
	    ctx,
	    cmd,
	    "REPO-ID",
	    /* TRANSLATORS: Description for pkgcli repo-enable */
	    _("Enable the specified repository."));
	if (!pkgc_parse_command_options (ctx, cmd, option_context, &argc, &argv, 2))
		return PKGC_EXIT_SYNTAX_ERROR;

	repo_id = argv[1];

	/* Enable repository */
	pk_task_repo_enable_async (PK_TASK (ctx->task),
				   repo_id,
				   TRUE, /* enable */
				   ctx->cancellable,
				   pkgc_context_on_progress_cb,
				   ctx,
				   pkgc_repo_on_task_finished_cb,
				   ctx);

	g_main_loop_run (ctx->loop);

	if (ctx->exit_code == PKGC_EXIT_SUCCESS)
		pkgc_print_success (ctx, _("Repository '%s' enabled"), repo_id);

	return ctx->exit_code;
}

/**
 * pkgc_repo_disable:
 *
 * Disable a repository
 */
static gint
pkgc_repo_disable (PkgcliContext *ctx, PkgcliCommand *cmd, gint argc, gchar **argv)
{
	g_autoptr(GOptionContext) option_context = NULL;
	const gchar *repo_id;

	/* parse options */
	option_context = pkgc_option_context_for_command (
	    ctx,
	    cmd,
	    "REPO-ID",
	    /* TRANSLATORS: Description for pkgcli repo-disable */
	    _("Disable the specified repository."));
	if (!pkgc_parse_command_options (ctx, cmd, option_context, &argc, &argv, 2))
		return PKGC_EXIT_SYNTAX_ERROR;

	repo_id = argv[1];

	/* Disable repository */
	pk_task_repo_enable_async (PK_TASK (ctx->task),
				   repo_id,
				   FALSE, /* disable */
				   ctx->cancellable,
				   pkgc_context_on_progress_cb,
				   ctx,
				   pkgc_repo_on_task_finished_cb,
				   ctx);

	g_main_loop_run (ctx->loop);

	if (ctx->exit_code == PKGC_EXIT_SUCCESS)
		pkgc_print_success (ctx, _("Repository '%s' disabled"), repo_id);

	return ctx->exit_code;
}

/**
 * pkgc_repo_on_client_finished_cb:
 */
static void
pkgc_repo_on_client_finished_cb (GObject *source_object, GAsyncResult *res, gpointer user_data)
{
	PkgcliContext *ctx = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(PkResults) results = NULL;

	results = pk_client_generic_finish (PK_CLIENT (source_object), res, &error);
	pkgc_context_stop_progress_bar (ctx);

	if (error != NULL) {
		pkgc_print_error (ctx, "%s", error->message);
		ctx->exit_code = PKGC_EXIT_FAILURE;
	}
	g_main_loop_quit (ctx->loop);
}

/**
 * pkgc_repo_remove:
 *
 * Remove a repository
 */
static gint
pkgc_repo_remove (PkgcliContext *ctx, PkgcliCommand *cmd, gint argc, gchar **argv)
{
	gboolean autoremove = FALSE;
	g_autoptr(GOptionContext) option_context = NULL;

	/* Each option is one record per line; clang-format would put every field
 * on a line of its own and make the table unreadable. */
	/* clang-format off */
	const GOptionEntry options[] = {
		{ "autoremove",
		  0,		  0,
		  G_OPTION_ARG_NONE,	  &autoremove,
		  N_ ("Automatically remove orphaned packages"),
		  NULL	},
		{ NULL,	0, 0, 0, NULL, NULL,NULL }
	};
	/* clang-format on */

	/* parse options */
	option_context = pkgc_option_context_for_command (
	    ctx,
	    cmd,
	    "REPO-ID",
	    /* TRANSLATORS: Description for pkgcli repo-remove */
	    _("Remove the specified repository."));
	g_option_context_add_main_entries (option_context, options, NULL);

	if (!pkgc_parse_command_options (ctx, cmd, option_context, &argc, &argv, 2))
		return PKGC_EXIT_SYNTAX_ERROR;

	/* Remove repository */
	pk_client_repo_remove_async (PK_CLIENT (ctx->task),
				     0,	      /* transaction_flags */
				     argv[1], /* repo_id */
				     autoremove,
				     ctx->cancellable,
				     pkgc_context_on_progress_cb,
				     ctx,
				     pkgc_repo_on_client_finished_cb,
				     ctx);

	g_main_loop_run (ctx->loop);

	if (ctx->exit_code == PKGC_EXIT_SUCCESS)
		pkgc_print_success (ctx, _("Repository '%s' removed"), argv[1]);

	return ctx->exit_code;
}

/**
 * PkgcRepoInstallData:
 *
 * State of one RepoInstall transaction of the repo-install command.
 */
typedef struct
{
	PkgcliContext *ctx;
	PkRepoDetail *details; /* (nullable) (owned) */
	PkErrorEnum error_code;
} PkgcRepoInstallData;

/**
 * pkgc_repo_install_on_progress_cb:
 *
 * Keep the repository of the file once the daemon reports it. A failed
 * transaction returns no results, so the progress is the only place to get
 * it from then.
 */
static void
pkgc_repo_install_on_progress_cb (PkProgress *progress, PkProgressType type, gpointer user_data)
{
	PkgcRepoInstallData *data = user_data;

	if (type == PK_PROGRESS_TYPE_REPO_DETAIL)
		g_set_object (&data->details, pk_progress_get_repo_detail (progress));
	pkgc_context_on_progress_cb (progress, type, data->ctx);
}

/**
 * pkgc_repo_install_on_finished_cb:
 */
static void
pkgc_repo_install_on_finished_cb (GObject *source_object, GAsyncResult *res, gpointer user_data)
{
	PkgcRepoInstallData *data = user_data;
	PkgcliContext *ctx = data->ctx;
	g_autoptr(GError) error = NULL;
	g_autoptr(PkResults) results = NULL;

	/* the transaction was started on the client, not as a task */
	results = pk_client_generic_finish (PK_CLIENT (source_object), res, &error);
	pkgc_context_stop_progress_bar (ctx);

	if (error != NULL) {
		if (error->domain == PK_CLIENT_ERROR && error->code > 0xFF &&
		    error->code < 0xFF + PK_ERROR_ENUM_LAST)
			data->error_code = error->code - 0xFF;
		pkgc_print_error (ctx, "%s", error->message);
		ctx->exit_code = PKGC_EXIT_FAILURE;
	}
	g_main_loop_quit (ctx->loop);
}

/**
 * pkgc_repo_install_run:
 * @data: the state of the command
 * @transaction_flags: whether to simulate
 * @content: the text of the repository file
 *
 * Run one RepoInstall transaction and wait for it.
 */
static void
pkgc_repo_install_run (PkgcRepoInstallData *data,
		       PkBitfield transaction_flags,
		       const gchar *content)
{
	pk_client_repo_install_async (PK_CLIENT (data->ctx->task),
				      transaction_flags,
				      content,
				      data->ctx->cancellable,
				      pkgc_repo_install_on_progress_cb,
				      data,
				      pkgc_repo_install_on_finished_cb,
				      data);
	g_main_loop_run (data->ctx->loop);
}

/**
 * pkgc_repo_file_load:
 * @ctx: a valid #PkgcliContext
 * @filename: the repository file to read
 *
 * Read a repository file, which must be of a sane size.
 *
 * Returns: (transfer full) (nullable): the text of the file, or %NULL after an error was printed
 */
static gchar *
pkgc_repo_file_load (PkgcliContext *ctx, const gchar *filename)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GFile) file = g_file_new_for_commandline_arg (filename);
	g_autoptr(GFileInfo) info = NULL;
	gchar *content = NULL;
	gsize len = 0;

	/* only a regular file has a size that says how much there is to read */
	info = g_file_query_info (file,
				  G_FILE_ATTRIBUTE_STANDARD_TYPE "," G_FILE_ATTRIBUTE_STANDARD_SIZE,
				  G_FILE_QUERY_INFO_NONE,
				  ctx->cancellable,
				  &error);
	if (info == NULL) {
		pkgc_print_error (ctx, "%s", error->message);
		return NULL;
	}
	if (g_file_info_get_file_type (info) != G_FILE_TYPE_REGULAR) {
		pkgc_print_error (
		    ctx,
		    /* TRANSLATORS: the file given to repo-install or repo-check is a directory, a device or the like */
		    _("'%s' is not a repository file"), filename);
		return NULL;
	}
	if (g_file_info_get_size (info) > PK_REPO_FILE_MAX_SIZE) {
		pkgc_print_error (
		    ctx,
		    /* TRANSLATORS: the file given to repo-install or repo-check is too big */
		    _("'%s' is too large to be a repository file"), filename);
		return NULL;
	}
	if (!g_file_load_contents (file, ctx->cancellable, &content, &len, NULL, &error)) {
		pkgc_print_error (ctx, "%s", error->message);
		return NULL;
	}

	/* the text is passed on as a string */
	if (strlen (content) != len || !g_utf8_validate (content, (gssize) len, NULL)) {
		pkgc_print_error (
		    ctx,
		    /* TRANSLATORS: the file given to repo-install or repo-check is not text */
		    _("'%s' is not a repository file"), filename);
		g_free (content);
		return NULL;
	}
	return content;
}

/**
 * pkgc_repo_install:
 *
 * Add the repository that a repository file describes
 */
static gint
pkgc_repo_install (PkgcliContext *ctx, PkgcliCommand *cmd, gint argc, gchar **argv)
{
	PkgcRepoInstallData data = { ctx, NULL, PK_ERROR_ENUM_UNKNOWN };
	g_autoptr(GOptionContext) option_context = NULL;
	g_autofree gchar *content = NULL;
	const gchar *help_url = NULL;

	option_context = pkgc_option_context_for_command (
	    ctx,
	    cmd,
	    "FILE",
	    /* TRANSLATORS: Description for pkgcli repo-install */
	    _("Add the software repository that a repository file (.pkgrepo) describes."));

	if (!pkgc_parse_command_options (ctx, cmd, option_context, &argc, &argv, 2))
		return PKGC_EXIT_SYNTAX_ERROR;

	content = pkgc_repo_file_load (ctx, argv[1]);
	if (content == NULL)
		return PKGC_EXIT_FAILURE;

	/* let the daemon report the repository the file describes for this system;
	 * nothing is changed yet */
	pkgc_repo_install_run (&data,
			       pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_SIMULATE),
			       content);
	pkgc_print_repo_file_detail (ctx, data.details);
	if (ctx->exit_code != PKGC_EXIT_SUCCESS)
		goto out;

	if (!ctx->noninteractive) {
		pkgc_print_warning (
		    ctx,
		    /* TRANSLATORS: shown before a software repository is added to the system */
		    _("Software from this repository is trusted like the software of "
		      "the operating system."));

		/* TRANSLATORS: question to confirm that a software repository is added */
		if (!pk_console_get_prompt (_("Add this repository?"), FALSE)) {
			/* TRANSLATORS: the user did not want to add the repository */
			pkgc_print_info (ctx, _("The repository was not added."));
			ctx->exit_code = PKGC_EXIT_FAILURE;
			g_clear_object (&data.details);
			return ctx->exit_code;
		}
	}

	pkgc_repo_install_run (&data, 0, content);
	if (ctx->exit_code == PKGC_EXIT_SUCCESS) {
		pkgc_print_success (ctx,
				    /* TRANSLATORS: a software repository was added, %s is its ID */
				    _("Repository '%s' added"),
				      pk_repo_detail_get_id (data.details));
		g_clear_object (&data.details);
		return ctx->exit_code;
	}

out:
	if (data.error_code == PK_ERROR_ENUM_REPO_INSTALL_REFRESH_FAILED) {
		pkgc_print_warning (
		    ctx,
		    /* TRANSLATORS: a repository was added, but could not be refreshed */
		    _("The repository was added, but its package list could not be "
				      "loaded yet. Refresh the package lists to try again."));
	} else if (data.error_code == PK_ERROR_ENUM_REPO_NOT_SUPPORTED_ON_OS &&
		   data.details != NULL) {
		help_url = pk_repo_detail_get_help_url (data.details);
	}
	if (help_url != NULL) {
		pkgc_print_info (
		    ctx,
		    /* TRANSLATORS: %s is the URL of a help page of the vendor of a repository */
		    _("The vendor explains which systems are supported at %s"), help_url);
	}
	g_clear_object (&data.details);
	return ctx->exit_code;
}

/**
 * pkgc_repo_check:
 *
 * Validate a repository file without the daemon
 */
static gint
pkgc_repo_check (PkgcliContext *ctx, PkgcliCommand *cmd, gint argc, gchar **argv)
{
	g_autoptr(GOptionContext) option_context = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(PkRepoFile) file = NULL;
	g_autofree gchar *content = NULL;
	g_auto(GStrv) selectors = NULL;

	option_context = pkgc_option_context_for_command (
	    ctx,
	    cmd,
	    "FILE",
	    /* TRANSLATORS: Description for pkgcli repo-check */
	    _("Check a repository file (.pkgrepo) for errors, and list the systems it has "
	      "sections for."));

	if (!pkgc_parse_command_options (ctx, cmd, option_context, &argc, &argv, 2))
		return PKGC_EXIT_SYNTAX_ERROR;

	content = pkgc_repo_file_load (ctx, argv[1]);
	if (content == NULL)
		return PKGC_EXIT_FAILURE;

	file = pk_repo_file_new ();
	if (!pk_repo_file_parse (file, content, -1, &error)) {
		pkgc_print_error (ctx, "%s", error->message);
		return PKGC_EXIT_FAILURE;
	}

	selectors = pk_repo_file_get_selectors (file);
	if (ctx->output_mode == PKGCLI_MODE_JSON) {
		g_autoptr(json_t) root = json_object ();
		json_t *array = json_array ();

		json_object_set_new (root, "id", json_string (pk_repo_file_get_id (file)));
		for (guint i = 0; selectors[i] != NULL; i++)
			json_array_append_new (array, json_string (selectors[i]));
		json_object_set_new (root, "selectors", array);
		pkgc_print_json (root);
		return PKGC_EXIT_SUCCESS;
	}

	for (guint i = 0; selectors[i] != NULL; i++)
		g_print ("%s\n", selectors[i]);
	pkgc_print_success (
	    ctx,
	    /* TRANSLATORS: a repository file is valid, %s is the ID of its repository */
	    _("The repository file for '%s' is valid"), pk_repo_file_get_id (file));
	return PKGC_EXIT_SUCCESS;
}

/**
 * pkgc_register_repo_commands:
 *
 * Register repository commands
 */
void
pkgc_register_repo_commands (PkgcliContext *ctx)
{
	pkgc_context_register_command (
	    ctx,
	    "repo-list",
	    pkgc_repo_list,
	    /* TRANSLATORS: Description for repo-list command in pkgcli help */
	    _("List repositories"));

	pkgc_context_register_command (
	    ctx,
	    "repo-enable",
	    pkgc_repo_enable,
	    /* TRANSLATORS: Description for repo-enable command in pkgcli help */
	    _("Enable a repository"));

	pkgc_context_register_command (
	    ctx,
	    "repo-disable",
	    pkgc_repo_disable,
	    /* TRANSLATORS: Description for repo-disable command in pkgcli help */
	    _("Disable a repository"));

	pkgc_context_register_command (
	    ctx,
	    "repo-install",
	    pkgc_repo_install,
	    /* TRANSLATORS: Description for repo-install command in pkgcli help */
	    _("Add a repository from a repository file"));

	pkgc_context_register_command (
	    ctx,
	    "repo-check",
	    pkgc_repo_check,
	    /* TRANSLATORS: Description for repo-check command in pkgcli help */
	    _("Check a repository file"));

	pkgc_context_register_command (
	    ctx,
	    "repo-remove",
	    pkgc_repo_remove,
	    /* TRANSLATORS: Description for repo-remove command in pkgcli help */
	    _("Remove a repository"));
}
