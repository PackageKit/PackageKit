/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 *
 * Copyright (C) 2012-2026 Matthias Klumpp <matthias@tenstral.net>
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
#include "pkgc-manage.h"

#include <glib.h>

#include "pkgc-util.h"

/**
 * pkgc_offline_update_is_registered:
 *
 * Returns: %TRUE if logind knows about an offline update it can apply when the
 * system is shut down. This may be the update of another tool.
 */
static gboolean
pkgc_offline_update_is_registered (void)
{
	const gchar *pending = NULL;
	g_autoptr(GDBusConnection) connection = NULL;
	g_autoptr(GVariant) reply = NULL;
	g_autoptr(GVariant) value = NULL;

	connection = g_bus_get_sync (G_BUS_TYPE_SYSTEM, NULL, NULL);
	if (connection == NULL)
		return FALSE;
	reply = g_dbus_connection_call_sync (
	    connection,
	    "org.freedesktop.login1",
	    "/org/freedesktop/login1",
	    "org.freedesktop.DBus.Properties",
	    "Get",
	    g_variant_new ("(ss)", "org.freedesktop.login1.Manager", "OfflineUpdatePending"),
	    G_VARIANT_TYPE ("(v)"),
	    G_DBUS_CALL_FLAGS_NONE,
	    -1,
	    NULL,
	    NULL);
	if (reply == NULL)
		return FALSE;
	g_variant_get (reply, "(v)", &value);
	if (!g_variant_is_of_type (value, G_VARIANT_TYPE_STRING))
		return FALSE;
	pending = g_variant_get_string (value, NULL);
	return g_strcmp0 (pending, "no") != 0;
}

/* Options for various management operations */
static gboolean opt_download_only = FALSE;
static gboolean opt_offline = FALSE;
static gboolean opt_allow_downgrade = FALSE;
static gboolean opt_allow_reinstall = FALSE;
static gboolean opt_allow_untrusted = FALSE;
static gboolean opt_no_autoremove = FALSE;
static gboolean opt_purge = FALSE;
static gint opt_cache_age = -1;

/* Each option is one record per line; clang-format would put every field
 * on a line of its own and make the table unreadable. */
/* clang-format off */
static const GOptionEntry option_download_only[] = {
	{ "download-only", 'd', 0, G_OPTION_ARG_NONE, &opt_download_only,
		/* TRANSLATORS: command line argument, do we just download or apply changes */
		N_("Only download the packages, do not change anything"), NULL },
	{ NULL, 0, 0, 0, NULL, NULL, NULL }
};

static const GOptionEntry option_offline[] = {
	{ "offline", 0, 0, G_OPTION_ARG_NONE, &opt_offline,
		/* TRANSLATORS: command line argument, apply the changes in the offline update mode */
		N_("Download everything and schedule it to be applied offline, while the system restarts"), NULL },
	{ NULL, 0, 0, 0, NULL, NULL, NULL }
};

static const GOptionEntry option_allow_downgrade[] = {
	{ "allow-downgrade", 0, 0, G_OPTION_ARG_NONE, &opt_allow_downgrade,
		/* TRANSLATORS: command line argument, do we allow package downgrades */
		N_("Allow package downgrades"), NULL },
	{ NULL, 0, 0, 0, NULL, NULL, NULL }
};

static const GOptionEntry option_allow_reinstall[] = {
	{ "allow-reinstall", 0, 0, G_OPTION_ARG_NONE, &opt_allow_reinstall,
		/* TRANSLATORS: command line argument, do we allow package re-installations */
		N_("Allow package re-installations"), NULL },
	{ NULL, 0, 0, 0, NULL, NULL, NULL }
};

static const GOptionEntry option_allow_untrusted[] = {
	{ "allow-untrusted", 0, 0, G_OPTION_ARG_NONE, &opt_allow_untrusted,
		/* TRANSLATORS: command line argument */
		N_("Allow installation of untrusted packages"), NULL },
	{ NULL, 0, 0, 0, NULL, NULL, NULL }
};

static const GOptionEntry option_no_autoremove[] = {
	{ "no-autoremove", 0, 0, G_OPTION_ARG_NONE, &opt_no_autoremove,
		/* TRANSLATORS: command line argument */
		N_("Do not automatically remove unused dependencies"), NULL },
	{ NULL, 0, 0, 0, NULL, NULL, NULL }
};

static const GOptionEntry option_purge[] = {
	{ "purge", 0, 0, G_OPTION_ARG_NONE, &opt_purge,
		/* TRANSLATORS: command line argument, remove configuration files too */
		N_("Also remove residual data (config files, databases, etc.) when removing packages"), NULL },
	{ NULL, 0, 0, 0, NULL, NULL, NULL }
};

static const GOptionEntry option_cache_age[] = {
	{ "cache-age", 'c', 0, G_OPTION_ARG_INT, &opt_cache_age,
		/* TRANSLATORS: command line argument */
		N_("Maximum metadata cache age in seconds (default: 3 days)"), N_("SECONDS") },
	{ NULL, 0, 0, 0, NULL, NULL, NULL }
};
/* clang-format on */

/**
 * pkgc_manage_reset_options:
 *
 * Reset all option flags to their default values.
 */
static void
pkgc_manage_reset_options (void)
{
	opt_download_only = FALSE;
	opt_offline = FALSE;
	opt_allow_downgrade = FALSE;
	opt_allow_reinstall = FALSE;
	opt_allow_untrusted = FALSE;
	opt_no_autoremove = FALSE;
	opt_purge = FALSE;
	opt_cache_age = PKGC_DEFAULT_CACHE_AGE_SEC;
}

/**
 * pkgc_manage_apply_options:
 * @ctx: a valid #PkgctlContext
 *
 * Apply the parsed option flags to the context.
 */
static void
pkgc_manage_apply_options (PkgcliContext *ctx)
{
	ctx->only_download = opt_download_only;
	ctx->schedule_offline = opt_offline;
	ctx->allow_downgrade = opt_allow_downgrade;
	ctx->allow_reinstall = opt_allow_reinstall;
	ctx->allow_untrusted = opt_allow_untrusted;
	ctx->purge = opt_purge;
	if (opt_cache_age == 0)
		ctx->cache_age = 1; /* shortest possible cache-age, 0 is not allowed */
	else
		ctx->cache_age = (opt_cache_age < 0) ? G_MAXUINT : (guint) opt_cache_age;

	pkgc_context_apply_settings (ctx);
}

/**
 * pkgc_manage_print_require_restart:
 *
 * Tell the user if a restart is needed to complete the changes.
 */
static void
pkgc_manage_print_require_restart (PkgcliContext *ctx, PkResults *results)
{
	PkRestartEnum restart = pk_results_get_require_restart_worst (results);

	if (restart <= PK_RESTART_ENUM_NONE)
		return;

	if (ctx->output_mode == PKGCLI_MODE_JSON) {
		g_autoptr(json_t) root = json_object ();
		json_object_set_new (root,
				     "restart",
				     json_string (pk_restart_enum_to_string (restart)));
		pkgc_print_json (root);
		return;
	}

	switch (restart) {
	case PK_RESTART_ENUM_SYSTEM:
		/* TRANSLATORS: shown after a transaction when the computer needs a reboot */
		pkgc_print_warning (ctx,
				    _("A system restart is required to complete the changes."));
		break;
	case PK_RESTART_ENUM_SESSION:
		/* TRANSLATORS: shown after a transaction when the user needs to log out and in again */
		pkgc_print_warning (ctx,
				    _("You need to log out and back in to complete the changes."));
		break;
	default:
		/* TRANSLATORS: shown after a transaction when running applications need a restart */
		pkgc_print_warning (
		    ctx,
		    _("Affected applications need to be restarted to complete the changes."));
		break;
	}
}

/**
 * pkgc_manage_on_task_finished_cb:
 */
static void
pkgc_manage_on_task_finished_cb (GObject *source_object, GAsyncResult *res, gpointer user_data)
{
	PkgcliContext *ctx = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(PkResults) results = NULL;
	g_autoptr(PkError) pk_error = NULL;

	ctx->exit_code = PKGC_EXIT_SUCCESS;
	results = pk_task_generic_finish (PK_TASK (source_object), res, &error);

	if (ctx->progressbar != NULL && ctx->is_tty)
		pk_progress_bar_end (ctx->progressbar);

	if (error) {
		pkgc_print_error (ctx, "%s", error->message);
		ctx->exit_code = PKGC_EXIT_TRANSACTION_FAILED;

		goto out;
	}

	if (results == NULL)
		return;

	/* check exit code from results */
	pk_error = pk_results_get_error_code (results);
	if (pk_error) {
		pkgc_print_error (ctx, "%s", pk_error_get_details (pk_error));
		ctx->exit_code = PKGC_EXIT_TRANSACTION_FAILED;
	} else {
		g_autoptr(GPtrArray) pkgs = NULL;
		g_autoptr(GPtrArray) tas = NULL;
		g_autoptr(GPtrArray) repos = NULL;

		/* show packages that were processed */
		pkgs = pk_results_get_package_array (results);
		pkgc_print_packages (ctx, pkgs, FALSE);

		/* show transactions */
		tas = pk_results_get_history_array (results);
		pkgc_print_transactions (ctx, tas, FALSE);

		/* repo_detail */
		repos = pk_results_get_repo_detail_array (results);
		if (pk_results_get_role (results) == PK_ROLE_ENUM_REFRESH_CACHE)
			pkgc_print_refreshed_repos (ctx, repos);
		else
			pkgc_print_repos (ctx, repos);

		pkgc_manage_print_require_restart (ctx, results);
	}

out:
	g_main_loop_quit (ctx->loop);
}

/**
 * pkgc_refresh:
 *
 * Refresh package metadata cache.
 */
static gint
pkgc_refresh (PkgcliContext *ctx, PkgcliCommand *cmd, gint argc, gchar **argv)
{
	gboolean force = FALSE;
	g_autoptr(GOptionContext) option_context = NULL;

	pkgc_manage_reset_options ();

	/* parse options */
	option_context = pkgc_option_context_for_command (
	    ctx,
	    cmd,
	    "[force]",
	    /* TRANSLATORS: Description for pkgcli refresh */
	    _("Refresh the package metadata cache."));
	g_option_context_add_main_entries (option_context, option_cache_age, NULL);

	if (!pkgc_parse_command_options (ctx, cmd, option_context, &argc, &argv, 1))
		return PKGC_EXIT_SYNTAX_ERROR;

	/* Check for force flag */
	if (argc >= 2 && strcmp (argv[1], "force") == 0) {
		force = TRUE;
	}

	/* Apply options to context */
	pkgc_manage_apply_options (ctx);

	/* Refresh cache */
	pk_task_refresh_cache_async (PK_TASK (ctx->task),
				     force,
				     ctx->cancellable,
				     pkgc_context_on_progress_cb,
				     ctx,
				     pkgc_manage_on_task_finished_cb,
				     ctx);

	g_main_loop_run (ctx->loop);

	if (ctx->exit_code == PKGC_EXIT_SUCCESS)
		pkgc_print_success (ctx, _("Package metadata refreshed"));

	return ctx->exit_code;
}

/**
 * pkgc_install:
 *
 * Install packages or local package files.
 */
static gint
pkgc_install (PkgcliContext *ctx, PkgcliCommand *cmd, gint argc, gchar **argv)
{
	gboolean has_files;
	g_autoptr(GError) error = NULL;
	g_autoptr(GOptionContext) option_context = NULL;

	pkgc_manage_reset_options ();

	/* parse options */
	option_context = pkgc_option_context_for_command (
	    ctx,
	    cmd,
	    "PACKAGE...",
	    /* TRANSLATORS: Description for pkgcli install */
	    _("Install one or more packages or local package files."));

	g_option_context_add_main_entries (option_context, option_download_only, NULL);
	g_option_context_add_main_entries (option_context, option_allow_downgrade, NULL);
	g_option_context_add_main_entries (option_context, option_allow_reinstall, NULL);
	g_option_context_add_main_entries (option_context, option_allow_untrusted, NULL);
	g_option_context_add_main_entries (option_context, option_no_autoremove, NULL);

	if (!pkgc_parse_command_options (ctx, cmd, option_context, &argc, &argv, 2))
		return PKGC_EXIT_SYNTAX_ERROR;

	/* apply options to context */
	pkgc_manage_apply_options (ctx);

	/* check if we have files or package names */
	has_files = FALSE;
	for (gint i = 1; i < argc; i++) {
		if (pkgc_is_local_package (argv[i])) {
			has_files = TRUE;
			break;
		}
	}

	if (has_files) {
		/* install local files */
		pk_task_install_files_async (PK_TASK (ctx->task),
					     argv + 1,
					     ctx->cancellable,
					     pkgc_context_on_progress_cb,
					     ctx,
					     pkgc_manage_on_task_finished_cb,
					     ctx);
	} else {
		/* install packages by name */
		g_auto(GStrv) package_ids = NULL;

		/* assume arch filter unless specified otherwise */
		if (!pk_bitfield_contain (ctx->filters, PK_FILTER_ENUM_ARCH) &&
		    !pk_bitfield_contain (ctx->filters, PK_FILTER_ENUM_NOT_ARCH))
			pk_bitfield_add (ctx->filters, PK_FILTER_ENUM_ARCH);

		/* assume non-source packages unless specified */
		if (!pk_bitfield_contain (ctx->filters, PK_FILTER_ENUM_SOURCE) &&
		    !pk_bitfield_contain (ctx->filters, PK_FILTER_ENUM_NOT_SOURCE))
			pk_bitfield_add (ctx->filters, PK_FILTER_ENUM_NOT_SOURCE);

		pk_bitfield_add (ctx->filters, PK_FILTER_ENUM_NEWEST);
		if (!opt_allow_reinstall)
			pk_bitfield_add (ctx->filters, PK_FILTER_ENUM_NOT_INSTALLED);

		/* resolve package names to IDs */
		package_ids = pkgc_resolve_packages (ctx, ctx->filters, argv + 1, &error);
		if (package_ids == NULL) {
			/* the the error was not "no package found", or we did allow reinstallations
			 * (and therefore didn't filter out already installed packages) we show the
			 * emitted error immediately. */
			if (g_error_matches (error, PKGC_ERROR, PK_ERROR_ENUM_PACKAGE_NOT_FOUND) ||
			    opt_allow_reinstall) {
				pkgc_print_error (
				    ctx,
				    /* TRANSLATORS: There was an error finding a package
							 * for installation. The detailed error follows. */
				    _("Could not find any available package: %s"), error->message);
				return PKGC_EXIT_NOT_FOUND;
			}

			/* If we are here, the package may exist, but may already be installed.
			 * Check for that to provide a better error */
			pk_bitfield_remove (ctx->filters, PK_FILTER_ENUM_NOT_INSTALLED);
			pk_bitfield_add (ctx->filters, PK_FILTER_ENUM_INSTALLED);
			package_ids = pkgc_resolve_packages (ctx, ctx->filters, argv + 1, NULL);
			if (package_ids == NULL) {
				/* the package does not exist at all */
				pkgc_print_error (
				    ctx,
				    /* TRANSLATORS: We were unable to find a package for installation. */
				    _("Could not find any available package: %s"), error->message);
				return PKGC_EXIT_NOT_FOUND;
			} else {
				/* the package exists, but is already installed */
				pkgc_print_info (ctx,
						 _("The selected package is already installed."));
				return PKGC_EXIT_SUCCESS;
			}

			return PKGC_EXIT_FAILURE;
		}

		/* install packages */
		pk_task_install_packages_async (PK_TASK (ctx->task),
						package_ids,
						ctx->cancellable,
						pkgc_context_on_progress_cb,
						ctx,
						pkgc_manage_on_task_finished_cb,
						ctx);
	}

	g_main_loop_run (ctx->loop);
	return ctx->exit_code;
}

/**
 * pkgc_remove_resolve_for_purge:
 *
 * Resolve names to installed packages, falling back to packages that only
 * have residual data left. Filters can not express "installed or residual",
 * so names the first lookup does not find get a second one.
 */
static gchar **
pkgc_remove_resolve_for_purge (PkgcliContext *ctx, gchar **packages, GError **error)
{
	g_autoptr(GPtrArray) array = g_ptr_array_new_with_free_func (g_free);
	PkBitfield residual_filters = ctx->filters;

	pk_bitfield_remove (residual_filters, PK_FILTER_ENUM_INSTALLED);
	pk_bitfield_add (residual_filters, PK_FILTER_ENUM_RESIDUAL);

	for (guint i = 0; packages[i] != NULL; i++) {
		g_autoptr(GError) error_local = NULL;
		gchar *package_id = pkgc_resolve_package (ctx,
							  ctx->filters,
							  packages[i],
							  &error_local);

		if (package_id == NULL &&
		    g_error_matches (error_local, PKGC_ERROR, PK_ERROR_ENUM_PACKAGE_NOT_FOUND)) {
			g_clear_error (&error_local);
			package_id = pkgc_resolve_package (ctx,
							   residual_filters,
							   packages[i],
							   &error_local);
		}
		if (package_id == NULL) {
			if (g_error_matches (error_local,
					     PKGC_ERROR,
					     PK_ERROR_ENUM_PACKAGE_NOT_FOUND)) {
				pkgc_print_warning (ctx, _("Package not found: %s"), packages[i]);
				continue;
			}
			g_propagate_error (error, g_steal_pointer (&error_local));
			return NULL;
		}
		g_ptr_array_add (array, package_id);
	}

	if (array->len == 0) {
		g_set_error_literal (error,
				     PKGC_ERROR,
				     PK_ERROR_ENUM_PACKAGE_NOT_FOUND,
				     "No packages were found");
		return NULL;
	}

	g_ptr_array_add (array, NULL);
	return g_strdupv ((gchar **) array->pdata);
}

/**
 * pkgc_remove:
 *
 * Remove packages from the system.
 */
static gint
pkgc_remove (PkgcliContext *ctx, PkgcliCommand *cmd, gint argc, gchar **argv)
{
	g_autoptr(GOptionContext) option_context = NULL;
	g_auto(GStrv) package_ids = NULL;
	g_autoptr(GError) error = NULL;

	pkgc_manage_reset_options ();

	/* parse options */
	option_context = pkgc_option_context_for_command (
	    ctx,
	    cmd,
	    "PACKAGE...",
	    /* TRANSLATORS: Description for pkgcli remove */
	    _("Remove one or more packages from the system."));
	g_option_context_add_main_entries (option_context, option_no_autoremove, NULL);
	g_option_context_add_main_entries (option_context, option_purge, NULL);

	if (!pkgc_parse_command_options (ctx, cmd, option_context, &argc, &argv, 2))
		return PKGC_EXIT_SYNTAX_ERROR;

	/* apply options to context */
	pkgc_manage_apply_options (ctx);

	/* only look at installed packages */
	pk_bitfield_add (ctx->filters, PK_FILTER_ENUM_INSTALLED);

	/* resolve package names to IDs */
	if (opt_purge)
		package_ids = pkgc_remove_resolve_for_purge (ctx, argv + 1, &error);
	else
		package_ids = pkgc_resolve_packages (ctx, ctx->filters, argv + 1, &error);
	if (package_ids == NULL) {
		if (error) {
			pkgc_print_error (ctx,
					  _("Could not find installed packages: %s"),
					    error->message);
		}
		return PKGC_EXIT_FAILURE;
	}

	/* remove packages */
	pk_task_remove_packages_async (PK_TASK (ctx->task),
				       package_ids,
				       TRUE,		   /* allow deps */
				       !opt_no_autoremove, /* autoremove */
				       ctx->cancellable,
				       pkgc_context_on_progress_cb,
				       ctx,
				       pkgc_manage_on_task_finished_cb,
				       ctx);

	g_main_loop_run (ctx->loop);
	return ctx->exit_code;
}

/**
 * pkgc_download:
 *
 * Download packages to the specified directory without installing.
 */
static gint
pkgc_download (PkgcliContext *ctx, PkgcliCommand *cmd, gint argc, gchar **argv)
{
	g_autoptr(GOptionContext) option_context = NULL;
	const char *directory = NULL;
	g_auto(GStrv) package_ids = NULL;
	g_autoptr(GError) error = NULL;

	pkgc_manage_reset_options ();

	/* parse options */
	option_context = pkgc_option_context_for_command (
	    ctx,
	    cmd,
	    "DIRECTORY PACKAGE...",
	    /* TRANSLATORS: Description for pkgcli download */
	    _("Download packages to the specified directory without installing."));
	if (!pkgc_parse_command_options (ctx, cmd, option_context, &argc, &argv, 3))
		return PKGC_EXIT_SYNTAX_ERROR;

	/* Apply options to context */
	pkgc_manage_apply_options (ctx);

	directory = argv[1];
	package_ids = pkgc_resolve_packages (ctx, ctx->filters, argv + 2, &error);
	if (package_ids == NULL) {
		if (error) {
			/* TRANSLATORS: There was an error getting the
			 * details about the package. The detailed error follows */
			pkgc_print_error (ctx, _("Could not find packages: %s"), error->message);
		}

		return PKGC_EXIT_FAILURE;
	}

	/* Check if directory exists */
	if (!g_file_test (directory, G_FILE_TEST_IS_DIR)) {
		pkgc_print_error (ctx, _("Directory does not exist: %s"), directory);
		return PKGC_EXIT_SYNTAX_ERROR;
	}

	/* Download packages */
	pk_task_download_packages_async (PK_TASK (ctx->task),
					 package_ids,
					 directory,
					 ctx->cancellable,
					 pkgc_context_on_progress_cb,
					 ctx,
					 pkgc_manage_on_task_finished_cb,
					 ctx);

	g_main_loop_run (ctx->loop);
	return ctx->exit_code;
}

static gboolean
pkgc_update_system_filter_helper (PkPackage *package, gpointer user_data)
{
	PkInfoEnum package_enum = pk_package_get_info (package);
	return package_enum != PK_INFO_ENUM_BLOCKED;
}

/**
 * pkgc_update:
 *
 * Update all packages or specific packages to their latest versions.
 */
static gint
pkgc_update (PkgcliContext *ctx, PkgcliCommand *cmd, gint argc, gchar **argv)
{
	g_autoptr(GOptionContext) option_context = NULL;
	g_autoptr(GError) error = NULL;

	pkgc_manage_reset_options ();

	/* parse options */
	option_context = pkgc_option_context_for_command (
	    ctx,
	    cmd,
	    "[PACKAGE...]",
	    /* TRANSLATORS: Description for pkgcli update */
	    _("Update all packages or specific packages to their latest versions."));
	g_option_context_add_main_entries (option_context, option_download_only, NULL);
	g_option_context_add_main_entries (option_context, option_allow_downgrade, NULL);
	g_option_context_add_main_entries (option_context, option_purge, NULL);

	if (!pkgc_parse_command_options (ctx, cmd, option_context, &argc, &argv, 1))
		return PKGC_EXIT_SYNTAX_ERROR;

	/* apply options to context */
	pkgc_manage_apply_options (ctx);

	if (argc >= 2) {
		/* update specific packages */
		g_auto(GStrv) package_ids = NULL;

		pk_bitfield_add (ctx->filters, PK_FILTER_ENUM_NOT_INSTALLED);
		pk_bitfield_add (ctx->filters, PK_FILTER_ENUM_NOT_SOURCE);
		pk_bitfield_add (ctx->filters, PK_FILTER_ENUM_NEWEST);

		package_ids = pkgc_resolve_packages (ctx, ctx->filters, argv + 1, &error);
		if (package_ids == NULL) {
			if (error)
				pkgc_print_error (ctx,
						  _("Could not find packages to update: %s"),
						    error->message);
			return PKGC_EXIT_FAILURE;
		}

		pk_task_update_packages_async (PK_TASK (ctx->task),
					       package_ids,
					       ctx->cancellable,
					       pkgc_context_on_progress_cb,
					       ctx,
					       pkgc_manage_on_task_finished_cb,
					       ctx);
	} else {
		/* update all packages - get updates first */
		g_autoptr(PkResults) results = NULL;
		g_autoptr(PkPackageSack) sack = NULL;
		g_auto(GStrv) package_ids = NULL;

		/* clear any previous error */
		g_clear_error (&error);

		/* get current updates */
		pk_bitfield_add (ctx->filters, PK_FILTER_ENUM_NEWEST);
		results = pk_task_get_updates_sync (PK_TASK (ctx->task),
						    ctx->filters,
						    ctx->cancellable,
						    pkgc_context_on_progress_cb,
						    ctx,
						    &error);
		if (results == NULL) {
			pkgc_print_error (ctx, _("Failed to get updates: %s"), error->message);
			ctx->exit_code = PKGC_EXIT_FAILURE;
			return ctx->exit_code;
		}

		/* drop blocked packages from the update set */
		sack = pk_results_get_package_sack (results);
		pk_package_sack_remove_by_filter (sack, &pkgc_update_system_filter_helper, NULL);

		package_ids = pk_package_sack_get_ids (sack);

		if (package_ids == NULL || g_strv_length (package_ids) == 0) {
			pkgc_print_info (ctx, _("No packages require updating"));
			return PKGC_EXIT_SUCCESS;
		}

		/* now update them */
		pk_task_update_packages_async (PK_TASK (ctx->task),
					       package_ids,
					       ctx->cancellable,
					       pkgc_context_on_progress_cb,
					       ctx,
					       pkgc_manage_on_task_finished_cb,
					       ctx);
	}

	g_main_loop_run (ctx->loop);
	return ctx->exit_code;
}

/**
 * pkgc_trigger_offline_update:
 *
 * Makes the next boot apply what is scheduled.
 */
static gint
pkgc_trigger_offline_update (PkgcliContext *ctx)
{
	gboolean ret;
	g_autoptr(GError) error = NULL;
	g_autoptr(PkOfflineUpdate) offline = NULL;

	offline = pk_offline_update_new ();
	ret = pk_offline_update_trigger (offline,
					 PK_OFFLINE_ACTION_REBOOT,
					 PK_OFFLINE_FLAGS_INTERACTIVE,
					 NULL,
					 &error);
	if (!ret) {
		if (g_error_matches (error, PK_OFFLINE_ERROR, PK_OFFLINE_ERROR_NO_DATA)) {
			pkgc_print_error (ctx, _("No offline update is scheduled."));
			return PKGC_EXIT_NOT_FOUND;
		}
		pkgc_print_error (ctx, _("Failed to trigger offline update: %s"), error->message);
		return PKGC_EXIT_FAILURE;
	}

	pkgc_print_success (ctx, _("Offline update triggered. It is applied on the next boot."));
	return PKGC_EXIT_SUCCESS;
}

/**
 * pkgc_offline_update_scheduled:
 *
 * To be called once a transaction has scheduled an offline update. If systemd
 * can apply it on request this tells how, otherwise the next boot is made to
 * apply it.
 */
static gint
pkgc_offline_update_scheduled (PkgcliContext *ctx)
{
	if (!pkgc_offline_update_is_registered ()) {
		gint exit_code = pkgc_trigger_offline_update (ctx);

		if (exit_code != PKGC_EXIT_SUCCESS)
			pkgc_print_info (
			    ctx,
			    /* TRANSLATORS: Do not translate "offline-update trigger" */
			    _("The offline update is scheduled, but the next boot does not apply it. "
					   "Run 'offline-update trigger' to change that."));
		return exit_code;
	}

	pkgc_print_success (ctx,
			    _("Offline update scheduled. To apply it, shut down or reboot "
			      "with the option to install updates, e.g. with "
			      "'systemctl reboot --apply-offline-update'."));
	return PKGC_EXIT_SUCCESS;
}

/**
 * pkgc_upgrade_os:
 *
 * Upgrade the operating system to the release with the given upgrade ID.
 */
static gint
pkgc_upgrade_os (PkgcliContext *ctx, PkgcliCommand *cmd, gint argc, gchar **argv)
{
	g_autoptr(GOptionContext) option_context = NULL;

	pkgc_manage_reset_options ();

	/* parse options */
	option_context = pkgc_option_context_for_command (
	    ctx,
	    cmd,
	    "ID",
	    /* TRANSLATORS: Description of pkgcli upgrade-os. Do not translate "list-os-upgrades"/"update" */
	    _("Upgrade the operating system to the release with the given upgrade ID.\n"
	      "The available upgrade IDs are shown by `list-os-upgrades`.\n"
	      "This command does not update packages within the current release, use `update` for that."));
	g_option_context_add_main_entries (option_context, option_download_only, NULL);
	g_option_context_add_main_entries (option_context, option_offline, NULL);

	if (!pkgc_parse_command_options (ctx, cmd, option_context, &argc, &argv, 2))
		return PKGC_EXIT_SYNTAX_ERROR;

	if (opt_download_only && opt_offline) {
		pkgc_print_error (
		    ctx,
		    /* TRANSLATORS: two command line options that exclude each other */
		    _("The options %s and %s can not be used together."),
		      "--download-only",
		      "--offline");
		return PKGC_EXIT_SYNTAX_ERROR;
	}

	/* Apply options to context */
	pkgc_manage_apply_options (ctx);

	pk_task_upgrade_system_async (PK_TASK (ctx->task),
				      argv[1],
				      ctx->cancellable,
				      pkgc_context_on_progress_cb,
				      ctx,
				      pkgc_manage_on_task_finished_cb,
				      ctx);

	g_main_loop_run (ctx->loop);

	if (opt_offline && ctx->exit_code == PKGC_EXIT_SUCCESS)
		return pkgc_offline_update_scheduled (ctx);
	return ctx->exit_code;
}

/**
 * pkgc_print_offline_update_status:
 *
 * Helper for pkgc_offline_update().
 */
static gint
pkgc_print_offline_update_status (PkgcliContext *ctx)
{
	PkResults *results;
	const gchar *const *package_ids;
	const gchar *upgrade_id;
	gboolean scheduled;
	g_autoptr(GError) error = NULL;
	g_autoptr(PkOfflineUpdate) offline = NULL;
	g_autoptr(PkError) pk_error = NULL;
	g_autoptr(GPtrArray) packages = NULL;

	offline = pk_offline_update_new ();
	if (!pk_offline_update_get_properties (offline, NULL, &error)) {
		pkgc_print_error (ctx,
				  _("Failed to read the offline update status: %s"),
				    error->message);
		return PKGC_EXIT_FAILURE;
	}

	/* Check if and how the update gets applied */
	scheduled = pk_offline_update_get_scheduled_kind (offline) != PK_OFFLINE_KIND_UNKNOWN;
	if (pk_offline_update_get_triggered (offline)) {
		if (ctx->output_mode != PKGCLI_MODE_JSON)
			g_print ("%s%s%s",
				 pkgc_get_ansi_color (ctx, PKGC_COLOR_YELLOW),
				 "⚠ ",
				 pkgc_get_ansi_color (ctx, PKGC_COLOR_RESET));
		pkgc_print_info (
		    ctx,
		    _("Offline update is triggered. Action after update: %s"),
		      pk_offline_action_to_string (pk_offline_update_get_action (offline)));
		g_print ("\n");
	} else if (scheduled && pkgc_offline_update_is_registered ()) {
		if (ctx->output_mode != PKGCLI_MODE_JSON)
			g_print ("%s%s%s",
				 pkgc_get_ansi_color (ctx, PKGC_COLOR_YELLOW),
				 "⚠ ",
				 pkgc_get_ansi_color (ctx, PKGC_COLOR_RESET));
		pkgc_print_info (ctx,
				 _("Offline update is scheduled. It is applied on request, when the system is shut down or rebooted."));
		g_print ("\n");
	} else if (scheduled) {
		if (ctx->output_mode != PKGCLI_MODE_JSON)
			g_print ("%s%s%s",
				 pkgc_get_ansi_color (ctx, PKGC_COLOR_BLUE),
				 "⏾ ",
				 pkgc_get_ansi_color (ctx, PKGC_COLOR_RESET));
		pkgc_print_info (ctx, _("Offline update is scheduled, but not triggered."));
		g_print ("\n");
	} else {
		pkgc_print_info (ctx, _("No offline update is scheduled."));
		g_print ("\n");
	}

	/* Show what is scheduled */
	package_ids = pk_offline_update_get_scheduled_package_ids (offline);
	if (package_ids != NULL) {
		/* TRANSLATORS: Packages that are scheduled for an offline update */
		pkgc_print_info (ctx, _("Scheduled packages:"));
		for (guint i = 0; package_ids[i] != NULL; i++) {
			g_autofree gchar *printable = pk_package_id_to_printable (package_ids[i]);
			if (ctx->output_mode == PKGCLI_MODE_JSON) {
				g_autoptr(json_t) root = json_object ();
				json_object_set_new (root, "pkid", json_string (package_ids[i]));
				pkgc_print_json (root);
			} else {
				g_print ("  %s\n", printable);
			}
		}
		g_print ("\n");
	}
	upgrade_id = pk_offline_update_get_scheduled_upgrade_id (offline);
	if (upgrade_id != NULL) {
		/* TRANSLATORS: A system upgrade that is scheduled, e.g. "fedora-42" */
		pkgc_print_info (ctx, _("Scheduled system upgrade: %s"), upgrade_id);
	}

	/* Check if there are results from last update */
	results = pk_offline_update_get_results (offline);
	if (results == NULL) {
		pkgc_print_info (ctx, _("No results from last offline update available."));
		return PKGC_EXIT_SUCCESS;
	}

	pk_error = pk_results_get_error_code (results);
	if (pk_error) {
		pkgc_print_error (ctx,
				  _("Last offline update failed: %s: %s"),
				    pk_error_enum_to_string (pk_error_get_code (pk_error)),
				    pk_error_get_details (pk_error));
		return PKGC_EXIT_TRANSACTION_FAILED;
	}

	packages = pk_results_get_package_array (results);
	pkgc_print_success (ctx, _("Last offline update completed successfully"));
	for (guint i = 0; i < packages->len; i++) {
		PkPackage *pkg = PK_PACKAGE (g_ptr_array_index (packages, i));
		g_autofree gchar *printable = pk_package_id_to_printable (pk_package_get_id (pkg));
		if (ctx->output_mode == PKGCLI_MODE_JSON) {
			g_autoptr(json_t) root = json_object ();
			json_object_set_new (root, "pkid", json_string (pk_package_get_id (pkg)));
			pkgc_print_json (root);
		} else {
			g_print ("  ");
			g_print (_("Updated: %s"), printable);
			g_print ("\n");
		}
	}

	return PKGC_EXIT_SUCCESS;
}

/**
 * pkgc_offline_update:
 *
 * Manage offline updates (for update installation on next (soft)reboot).
 */
static gint
pkgc_offline_update (PkgcliContext *ctx, PkgcliCommand *cmd, gint argc, gchar **argv)
{
	g_autoptr(GOptionContext) option_context = NULL;
	const gchar *cmd_description = NULL;
	const gchar *request = NULL;
	gboolean ret;
	g_autoptr(GError) error = NULL;

	/* TRANSLATORS: Description of the pkgcli offline-update command.
	 * The request values (trigger, prepare, etc.) are parameters and MUST NOT be translated. */
	cmd_description = _("Trigger & manage offline system updates.\n\n"
						"You can select one of these requests:\n"
						"  prepare - download all updates and schedule them as offline update (default)\n"
						"  trigger - make the next boot apply the scheduled offline update\n"
						"  cancel  - cancel the scheduled offline update\n"
						"  status  - show status information about a scheduled or finished offline update");

	/* parse options */
	option_context = pkgc_option_context_for_command (ctx, cmd, "[REQUEST]", cmd_description);
	if (!pkgc_parse_command_options (ctx, cmd, option_context, &argc, &argv, 1))
		return PKGC_EXIT_SYNTAX_ERROR;

	request = (argc >= 2) ? argv[1] : "prepare";

	if (g_strcmp0 (request, "trigger") == 0) {
		return pkgc_trigger_offline_update (ctx);
	}

	if (g_strcmp0 (request, "cancel") == 0) {
		g_autoptr(PkOfflineUpdate) offline = pk_offline_update_new ();

		ret = pk_offline_update_cancel (offline,
						PK_OFFLINE_FLAGS_INTERACTIVE,
						NULL,
						&error);
		if (!ret) {
			pkgc_print_error (ctx,
					  _("Failed to cancel offline update: %s"), error->message);
			return PKGC_EXIT_FAILURE;
		}

		pkgc_print_success (ctx, _("Offline update cancelled"));
		return PKGC_EXIT_SUCCESS;
	}

	if (g_strcmp0 (request, "status") == 0) {
		return pkgc_print_offline_update_status (ctx);
	}

	if (g_strcmp0 (request, "prepare") == 0) {
		/* Update all packages - get updates first */
		g_autoptr(PkResults) results = NULL;
		g_autoptr(PkPackageSack) sack = NULL;
		g_auto(GStrv) package_ids = NULL;

		/* nothing else can be combined with scheduling */
		ctx->schedule_offline = TRUE;
		ctx->only_download = FALSE;
		ctx->allow_downgrade = FALSE;
		ctx->allow_reinstall = FALSE;
		ctx->allow_untrusted = FALSE;
		ctx->purge = FALSE;
		pkgc_context_apply_settings (ctx);

		/* find all updates */
		results = pk_task_get_updates_sync (PK_TASK (ctx->task),
						    ctx->filters,
						    ctx->cancellable,
						    pkgc_context_on_progress_cb,
						    ctx,
						    &error);
		if (results == NULL) {
			pkgc_print_error (ctx, _("Failed to get updates: %s"), error->message);
			ctx->exit_code = PKGC_EXIT_FAILURE;
			return ctx->exit_code;
		}

		sack = pk_results_get_package_sack (results);
		package_ids = pk_package_sack_get_ids (sack);
		if (package_ids == NULL || g_strv_length (package_ids) == 0) {
			pkgc_print_info (ctx, _("No packages require updating"));
			return PKGC_EXIT_SUCCESS;
		}

		/* download the packages and schedule the update */
		pk_task_update_packages_async (PK_TASK (ctx->task),
					       package_ids,
					       ctx->cancellable,
					       pkgc_context_on_progress_cb,
					       ctx,
					       pkgc_manage_on_task_finished_cb,
					       ctx);
		g_main_loop_run (ctx->loop);

		/* nothing is scheduled if this has failed */
		if (ctx->exit_code != PKGC_EXIT_SUCCESS)
			return ctx->exit_code;

		return pkgc_offline_update_scheduled (ctx);
	}

	pkgc_print_error (ctx, _("Unknown offline-update request: %s"), request);
	return PKGC_EXIT_SYNTAX_ERROR;
}

/**
 * pkgc_trust_key:
 *
 * Trust a signing key, so packages signed with it can be verified.
 */
static gint
pkgc_trust_key (PkgcliContext *ctx, PkgcliCommand *cmd, gint argc, gchar **argv)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GOptionContext) option_context = NULL;

	/* parse options */
	option_context = pkgc_option_context_for_command (
	    ctx,
	    cmd,
	    "KEY_ID [REPO_ID]",
	    /* TRANSLATORS: Description for pkgcli trust-key */
	    _("Trust the signing key with the given ID for verifying packages."));

	if (!pkgc_parse_command_options (ctx, cmd, option_context, &argc, &argv, 2))
		return PKGC_EXIT_SYNTAX_ERROR;

	/* trust the key */
	pk_client_trust_signing_key_async (PK_CLIENT (ctx->task),
					   argv[1],		      /* key_id */
					   argc > 2 ? argv[2] : NULL, /* repo_id */
					   ctx->cancellable,
					   pkgc_context_on_progress_cb,
					   ctx,
					   pkgc_manage_on_task_finished_cb,
					   ctx);

	g_main_loop_run (ctx->loop);
	return ctx->exit_code;
}

/**
 * pkgc_repair:
 *
 * Repair broken package management.
 */
static gint
pkgc_repair (PkgcliContext *ctx, PkgcliCommand *cmd, gint argc, gchar **argv)
{
	g_autoptr(GOptionContext) option_context = NULL;

	/* parse options */
	option_context = pkgc_option_context_for_command (
	    ctx,
	    cmd,
	    NULL,
	    /* TRANSLATORS: Description for pkgcli repair */
	    _("Attempt to repair the package management system."));

	if (!pkgc_parse_command_options (ctx, cmd, option_context, &argc, &argv, 1))
		return PKGC_EXIT_SYNTAX_ERROR;

	/* repair system */
	pk_task_repair_system_async (PK_TASK (ctx->task),
				     ctx->cancellable,
				     pkgc_context_on_progress_cb,
				     ctx,
				     pkgc_manage_on_task_finished_cb,
				     ctx);

	g_main_loop_run (ctx->loop);

	if (ctx->exit_code == PKGC_EXIT_SUCCESS)
		pkgc_print_success (ctx, _("System repaired successfully"));

	return ctx->exit_code;
}

/**
 * pkgc_yield:
 *
 * Make the PackageKit daemon quit as soon as possible.
 */
static gint
pkgc_yield (PkgcliContext *ctx, PkgcliCommand *cmd, gint argc, gchar **argv)
{
	g_autoptr(GOptionContext) option_context = NULL;
	g_autoptr(GError) error = NULL;

	/* parse options */
	option_context = pkgc_option_context_for_command (
	    ctx,
	    cmd,
	    NULL,
	    /* TRANSLATORS: Description for pkgcli yield */
	    _("Cancel all queued package management tasks of all users and make the daemon quit as soon as the running tasks are done."));

	if (!pkgc_parse_command_options (ctx, cmd, option_context, &argc, &argv, 1))
		return PKGC_EXIT_SYNTAX_ERROR;

	if (!pk_control_daemon_yield (ctx->control,
				      ctx->noninteractive ? PK_CONTROL_FLAGS_NONE
							  : PK_CONTROL_FLAGS_INTERACTIVE,
				      ctx->cancellable,
				      &error)) {
		pkgc_print_error (ctx, _("Failed to make the daemon yield: %s"), error->message);
		return PKGC_EXIT_FAILURE;
	}

	return PKGC_EXIT_SUCCESS;
}

/**
 * pkgc_register_manage_commands:
 *
 * Register package management commands
 */
void
pkgc_register_manage_commands (PkgcliContext *ctx)
{
	pkgc_context_register_command (
	    ctx,
	    "refresh",
	    pkgc_refresh,
	    /* TRANSLATORS: Description for refresh command in pkgcli help */
	    _("Refresh package metadata"));

	pkgc_context_register_command (
	    ctx,
	    "install",
	    pkgc_install,
	    /* TRANSLATORS: Description for install command in pkgcli help */
	    _("Install packages"));

	pkgc_context_register_command (
	    ctx,
	    "remove",
	    pkgc_remove,
	    /* TRANSLATORS: Description for remove command in pkgcli help */
	    _("Remove packages"));

	pkgc_context_register_command (
	    ctx,
	    "update",
	    pkgc_update,
	    /* TRANSLATORS: Description for update command in pkgcli help */
	    _("Update packages"));

	pkgc_context_register_command (
	    ctx,
	    "upgrade-os",
	    pkgc_upgrade_os,
	    /* TRANSLATORS: Description for upgrade-os command in pkgcli help */
	    _("Upgrade the operating system to a new release"));

	pkgc_context_register_command (
	    ctx,
	    "download",
	    pkgc_download,
	    /* TRANSLATORS: Description for download command in pkgcli help */
	    _("Download packages"));

	pkgc_context_register_command (
	    ctx,
	    "offline-update",
	    pkgc_offline_update,
	    /* TRANSLATORS: Description for offline-update command in pkgcli help */
	    _("Manage offline system updates"));

	pkgc_context_register_command (
	    ctx,
	    "trust-key",
	    pkgc_trust_key,
	    /* TRANSLATORS: Description for trust-key command in pkgcli help */
	    _("Trust a package signing key"));

	pkgc_context_register_command (
	    ctx,
	    "repair",
	    pkgc_repair,
	    /* TRANSLATORS: Description for repair command in pkgcli help */
	    _("Repair package system"));

	pkgc_context_register_command (
	    ctx,
	    "yield",
	    pkgc_yield,
	    /* TRANSLATORS: Description for yield command in pkgcli help */
	    _("Stop all pending tasks and quit the daemon"));
}
