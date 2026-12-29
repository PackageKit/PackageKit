/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 *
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

#include <gmodule.h>
#include <glib.h>
#include <string.h>
#include <stdlib.h>
#include <gio/gio.h>
#include <gio/gunixsocketaddress.h>

#include <pk-backend.h>
#include <pk-backend-job.h>

typedef struct
{
	gboolean has_signature;
	gboolean repo_enabled_devel;
	gboolean repo_enabled_fedora;
	gboolean repo_enabled_livna;
	gboolean repo_enabled_local;
	gboolean updated_gtkhtml;
	gboolean updated_kernel;
	gboolean updated_powertop;
	gboolean use_blocked;
	gboolean use_system_upgrade;
	gboolean use_eula;
	gboolean use_gpg;
	gboolean use_trusted;
	gchar **package_ids;
	gchar **values;
	PkBitfield filters;
	gboolean fake_db_locked;
	GHashTable *added_repos; /* (element-type utf8 PkBackendDummyRepo) */
} PkBackendDummyPrivate;

/* a repository that was added with RepoInstall */
typedef struct
{
	gchar *name;
	gchar *url;
	gboolean enabled;
} PkBackendDummyRepo;

typedef struct
{
	guint progress_percentage;
	GSocket *socket;
	guint socket_listen_id;
	GCancellable *cancellable;
	gulong signal_timeout;
	gchar **package_ids;
	gchar **values;
} PkBackendDummyJobData;

static PkBackendDummyPrivate *priv;

/**
 * pk_backend_dummy_repo_free:
 *
 * Frees a repository that was added with RepoInstall.
 **/
static void
pk_backend_dummy_repo_free (PkBackendDummyRepo *repo)
{
	g_free (repo->name);
	g_free (repo->url);
	g_free (repo);
}

void
pk_backend_initialize (GKeyFile *conf, PkBackend *backend)
{
	/* create private area */
	priv = g_new0 (PkBackendDummyPrivate, 1);
	priv->repo_enabled_fedora = TRUE;
	priv->repo_enabled_devel = TRUE;
	priv->repo_enabled_livna = TRUE;
	priv->use_trusted = TRUE;
	priv->added_repos = g_hash_table_new_full (g_str_hash,
						   g_str_equal,
						   g_free,
						   (GDestroyNotify) pk_backend_dummy_repo_free);
}

void
pk_backend_destroy (PkBackend *backend)
{
	g_hash_table_unref (priv->added_repos);
	g_free (priv);
}

PkBitfield
pk_backend_get_groups (PkBackend *backend)
{
	return pk_bitfield_from_enums (PK_GROUP_ENUM_ACCESSIBILITY,
				       PK_GROUP_ENUM_GAMES,
				       PK_GROUP_ENUM_SYSTEM,
				       -1);
}

PkBitfield
pk_backend_get_filters (PkBackend *backend)
{
	return pk_bitfield_from_enums (PK_FILTER_ENUM_APPLICATION,
				       PK_FILTER_ENUM_INSTALLED,
				       PK_FILTER_ENUM_DEVELOPMENT,
				       -1);
}

gchar **
pk_backend_get_mime_types (PkBackend *backend)
{
	const gchar *mime_types[] = { "application/x-rpm", "application/x-deb", NULL };
	return g_strdupv ((gchar **) mime_types);
}

static gboolean
pk_backend_cancel_timeout (gpointer data)
{
	PkBackendJob *job = (PkBackendJob *) data;
	PkBackendDummyJobData *job_data = pk_backend_job_get_user_data (job);

	/* we can now cancel again */
	job_data->signal_timeout = 0;

	/* now mark as finished */
	pk_backend_job_error_code (job,
				   PK_ERROR_ENUM_TRANSACTION_CANCELLED,
				   "The task was stopped successfully");
	pk_backend_job_finished (job);
	return FALSE;
}

void
pk_backend_cancel (PkBackend *backend, PkBackendJob *job)
{
	PkBackendDummyJobData *job_data = pk_backend_job_get_user_data (job);

	/* try to cancel the transaction */
	g_debug ("cancelling transaction");
	g_cancellable_cancel (job_data->cancellable);
	if (job_data->signal_timeout != 0) {
		g_source_remove (job_data->signal_timeout);

		/* emulate that it takes us a few ms to cancel */
		g_timeout_add (1500, pk_backend_cancel_timeout, job);
	}
}

static void
backend_get_dependencies (PkBackend *backend,
			  PkBackendJob *job,
			  PkBitfield filters,
			  gchar **package_ids,
			  gboolean recursive)
{
	g_autoptr(GPtrArray) packages = g_ptr_array_new_with_free_func (g_object_unref);

	pk_backend_job_set_status (job, PK_STATUS_ENUM_QUERY);

	if (g_strcmp0 (package_ids[0], "scribus;1.3.4-1.fc8;i386;fedora;") == 0) {
		pk_backend_packages_add (packages,
					 PK_INFO_ENUM_AVAILABLE,
					 "scribus-clipart;1.3.4-1.fc8;i386;fedora;",
					 "Clipart for scribus",
					 PK_SEVERITY_ENUM_NONE);
	} else {
		pk_backend_packages_add (packages,
					 PK_INFO_ENUM_INSTALLED,
					 "glib2;2.14.0;i386;fedora;",
					 "The GLib library",
					 PK_SEVERITY_ENUM_NONE);
		pk_backend_packages_add (packages,
					 PK_INFO_ENUM_AVAILABLE,
					 "gtk2;gtk2-2.11.6-6.fc8;i386;fedora;",
					 "GTK+ Libraries for GIMP",
					 PK_SEVERITY_ENUM_NONE);
	}
	pk_backend_job_packages (job, packages);
	pk_backend_job_finished (job);
}

static void
backend_get_details_local (PkBackend *backend, PkBackendJob *job)
{
	g_autoptr(GError) error = NULL;

	if (pk_backend_job_get_file_path (job, 0, &error) == NULL) {
		pk_backend_job_error_code (job,
					   PK_ERROR_ENUM_INVALID_PACKAGE_FILE,
					   "%s",
					   error->message);
		pk_backend_job_finished (job);
		return;
	}
	pk_backend_job_set_status (job, PK_STATUS_ENUM_QUERY);
	pk_backend_job_set_percentage (job, 0);
	pk_backend_job_details (
	    job,
	    "powertop;1.8-1.fc8;i386;fedora;",
	    "Power consumption monitor",
	    "GPL2",
	    PK_GROUP_ENUM_PROGRAMMING,
	    "PowerTOP is a tool that finds the software component(s) that make your "
	    "computer use more power than necessary while it is idle.",
	    "http://live.gnome.org/powertop",
	    101 * 1024,
	    0);
	pk_backend_job_set_percentage (job, 100);
	pk_backend_job_finished (job);
}

static void
backend_get_files_local (PkBackend *backend, PkBackendJob *job)
{
	const gchar *path;
	g_autofree gchar *package_id = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) files = g_ptr_array_new_with_free_func ((GDestroyNotify) pk_file_free);

	/* report the staged file as the package data, so tests can see what the backend was given */
	path = pk_backend_job_get_file_path (job, 0, &error);
	if (path == NULL) {
		pk_backend_job_error_code (job,
					   PK_ERROR_ENUM_INVALID_PACKAGE_FILE,
					   "%s",
					   error->message);
		pk_backend_job_finished (job);
		return;
	}
	package_id = pk_package_id_build ("test", "0.01", "i386", "local", path);
	g_ptr_array_add (files, pk_file_new ("/usr/share/man/man1", PK_FILE_KIND_ENUM_DIRECTORY));
	g_ptr_array_add (
	    files,
	    pk_file_new ("/usr/share/applications/dave.desktop", PK_FILE_KIND_ENUM_REGULAR));
	g_ptr_array_add (files,
			 pk_file_new ("/etc/yum.repos.d/dave.repo", PK_FILE_KIND_ENUM_REGULAR));
	pk_backend_job_set_status (job, PK_STATUS_ENUM_QUERY);
	pk_backend_job_set_percentage (job, 0);
	pk_backend_job_files (job, package_id, files);
	pk_backend_job_set_percentage (job, 100);
	pk_backend_job_finished (job);
}

static void
backend_get_details (PkBackend *backend, PkBackendJob *job, gchar **package_ids)
{
	guint i;
	guint len;
	const gchar *package_id;

	pk_backend_job_set_status (job, PK_STATUS_ENUM_QUERY);
	pk_backend_job_set_percentage (job, 0);

	/* each one has a different detail for testing */
	len = g_strv_length (package_ids);
	for (i = 0; i < len; i++) {
		package_id = package_ids[i];
		if (g_strcmp0 (package_id, "powertop;1.8-1.fc8;i386;fedora;") == 0) {
			pk_backend_job_details (
			    job,
			    "powertop;1.8-1.fc8;i386;fedora;",
			    "Power consumption monitor",
			    "GPL2",
			    PK_GROUP_ENUM_PROGRAMMING,
			    "PowerTOP is a tool that finds the software component(s) that make "
			    "your "
			    "computer use more power than necessary while it is idle.",
			    "http://live.gnome.org/powertop",
			    101 * 1024,
			    G_MAXUINT64);
		} else if (g_strcmp0 (package_id,
				      "kernel;2.6.23-0.115.rc3.git1.fc8;i386;;installed") == 0) {
			pk_backend_job_details (
			    job,
			    "kernel;2.6.23-0.115.rc3.git1.fc8;i386;;installed",
			    "The Linux kernel (the core of the Linux operating system)",
			    "GPL2",
			    PK_GROUP_ENUM_PROGRAMMING,
			    "The kernel package contains the Linux kernel (vmlinuz), the core of "
			    "any "
			    "Linux operating system.  The kernel handles the basic functions of "
			    "the "
			    "operating system: memory allocation, process allocation, device input "
			    "and output, etc.",
			    "http://www.kernel.org",
			    33 * 1024 * 1024,
			    G_MAXUINT64);
		} else if (g_strcmp0 (package_id, "gtkhtml2;2.19.1-4.fc8;i386;fedora;") == 0) {
			pk_backend_job_details (job,
						"gtkhtml2;2.19.1-4.fc8;i386;fedora;",
						"An HTML widget for GTK+ 2.0",
						"GPL2",
						PK_GROUP_ENUM_PROGRAMMING,
						"GtkHTML2 (sometimes called libgtkhtml) is a "
						"widget for displaying html "
						"pages.",
						"http://live.gnome.org/gtkhtml",
						133 * 1024,
						G_MAXUINT64);
		} else if (g_strcmp0 (package_id, "vino;2.24.2.fc9;i386;fedora;") == 0) {
			pk_backend_job_details (
			    job,
			    "vino;2.24.2.fc9;i386;fedora;",
			    "Remote desktop server for the desktop",
			    "GPL2",
			    PK_GROUP_ENUM_PROGRAMMING,
			    "Vino is a VNC server for GNOME. It allows remote users to "
			    "connect to a running GNOME session using VNC.",
			    "http://live.gnome.org/powertop",
			    3 * 1024 * 1024,
			    G_MAXUINT64);
		} else if (g_strcmp0 (package_id, "gnome-power-manager;2.6.19;i386;fedora;") == 0) {
			pk_backend_job_details (
			    job,
			    "gnome-power-manager;2.6.19;i386;fedora;",
			    "GNOME power management service",
			    "GPL2",
			    PK_GROUP_ENUM_PROGRAMMING,
			    "GNOME Power Manager uses the information and facilities provided by "
			    "HAL "
			    "displaying icons and handling user callbacks in an interactive GNOME "
			    "session.\n"
			    "GNOME Power Preferences allows authorised users to set policy and "
			    "change preferences.",
			    "http://projects.gnome.org/gnome-power-manager/",
			    13 * 1024 * 1024,
			    G_MAXUINT64);
			//TODO: add other packages
		} else {
			pk_backend_job_details (
			    job,
			    "scribus;1.3.4-1.fc8;i386;fedora;",
			    "Scribus is an desktop open source page layout program",
			    "GPL2",
			    PK_GROUP_ENUM_PROGRAMMING,
			    "Scribus is an desktop *open source* page layöut program with "
			    "the aim of producing commercial grade output in **PDF** and "
			    "**Postscript**, primarily, though not exclusively for Linux.\n"
			    "\n"
			    "While the goals of the program are for ease of use and simple easy to "
			    "understand tools, Scribus offers support for professional publishing "
			    "features, such as CMYK color, easy PDF creation, Encapsulated "
			    "Postscript "
			    "import/export and creation of color separations.",
			    "http://live.gnome.org/scribus",
			    44 * 1024 * 1024,
			    G_MAXUINT64);
		}
	}
	pk_backend_job_set_percentage (job, 100);
	pk_backend_job_finished (job);
}

static void
backend_get_system_upgrades (PkBackend *backend, PkBackendJob *job)
{
	g_autoptr(PkSystemUpgrade) stable = NULL;
	g_autoptr(PkSystemUpgrade) beta = NULL;

	pk_backend_job_set_status (job, PK_STATUS_ENUM_QUERY);
	if (!priv->use_system_upgrade)
		goto out;
	stable = pk_system_upgrade_new_full ("fedora-42",
					     "org.fedoraproject.fedora",
					     "42",
					     "Fedora 42",
					     "The latest stable Fedora release",
					     PK_RELEASE_KIND_ENUM_STABLE,
					     1500000000,
					     "https://fedoraproject.org/wiki/Releases/42");
	pk_backend_job_system_upgrade (job, stable);
	/* no os-id on purpose: the daemon fills in the running OS */
	beta = pk_system_upgrade_new_full ("fedora-43-beta",
					   NULL,
					   "43",
					   "Fedora 43 Beta",
					   NULL,
					   PK_RELEASE_KIND_ENUM_DEVELOPMENT,
					   0,
					   NULL);
	pk_backend_job_system_upgrade (job, beta);
out:
	pk_backend_job_finished (job);
}

static void
backend_get_files (PkBackend *backend, PkBackendJob *job, gchar **package_ids)
{
	guint i;
	guint len;
	const gchar *package_id;
	const gchar *to_strv[4];

	pk_backend_job_set_status (job, PK_STATUS_ENUM_QUERY);

	len = g_strv_length (package_ids);
	for (i = 0; i < len; i++) {
		g_autoptr(GPtrArray) files = g_ptr_array_new_with_free_func (
		    (GDestroyNotify) pk_file_free);
		package_id = package_ids[i];
		if (g_strcmp0 (package_id, "powertop;1.8-1.fc8;i386;fedora;") == 0) {
			to_strv[0] = "/usr/share/man/man1/boo";
			to_strv[1] = "/usr/bin/xchat-gnome";
			to_strv[2] = NULL;
		} else if (g_strcmp0 (package_id,
				      "kernel;2.6.23-0.115.rc3.git1.fc8;i386;;installed") == 0) {
			to_strv[0] = "/usr/share/man/man1/";
			to_strv[1] = "/usr/share/man/man1/gnome-power-manager.1.gz";
			to_strv[2] = "/usr/lib/firefox-3.5.7/firefox";
			to_strv[3] = NULL;
		} else if (g_strcmp0 (package_id, "gtkhtml2;2.19.1-4.fc8;i386;fedora;") == 0) {
			to_strv[0] = "/usr/share/man/man1/";
			to_strv[1] = "/usr/bin/ck-xinit-session";
			to_strv[2] = "/lib/libselinux.so.1";
			to_strv[3] = NULL;
		} else {
			to_strv[0] = "/usr/share/gnome-power-manager/";
			to_strv[1] = "/usr/bin/ck-xinit-session";
			to_strv[2] = NULL;
		}
		/* a trailing slash marks the directories */
		for (guint j = 0; to_strv[j] != NULL; j++)
			g_ptr_array_add (files,
					 pk_file_new (to_strv[j], PK_FILE_KIND_ENUM_UNKNOWN));
		pk_backend_job_files (job, package_id, files);
	}
	pk_backend_job_finished (job);
}

static void
backend_get_dependents (PkBackend *backend,
			PkBackendJob *job,
			PkBitfield filters,
			gchar **package_ids,
			gboolean recursive)
{
	g_autoptr(GPtrArray) packages = g_ptr_array_new_with_free_func (g_object_unref);

	pk_backend_job_set_status (job, PK_STATUS_ENUM_QUERY);
	pk_backend_packages_add (packages,
				 PK_INFO_ENUM_INSTALLED,
				 "glib2;2.14.0;i386;fedora;",
				 "The GLib library",
				 PK_SEVERITY_ENUM_NONE);
	pk_backend_packages_add (packages,
				 PK_INFO_ENUM_INSTALLED,
				 "gtk2;gtk2-2.11.6-6.fc8;i386;fedora;",
				 "GTK+ Libraries for GIMP",
				 PK_SEVERITY_ENUM_NONE);
	pk_backend_job_packages (job, packages);
	pk_backend_job_finished (job);
}

/* helper to stage an update detail for pk_backend_job_update_details() */
static void
pk_backend_stage_update_detail (GPtrArray *update_details,
				const gchar *package_id,
				gchar **updates,
				gchar **obsoletes,
				GPtrArray *issues,
				PkRestartEnum restart,
				const gchar *update_text,
				const gchar *changelog,
				PkUpdateStateEnum state,
				const gchar *time_issued)
{
	g_ptr_array_add (update_details,
			 pk_update_detail_new_full (package_id,
						    updates,
						    obsoletes,
						    issues,
						    restart,
						    update_text,
						    changelog,
						    state,
						    time_issued));
}

static gboolean
pk_backend_get_update_detail_timeout (gpointer data)
{
	guint i;
	guint len;
	const gchar *package_id;
	PkBackendJob *job = (PkBackendJob *) data;
	const gchar *changelog;
	PkBackendDummyJobData *job_data = pk_backend_job_get_user_data (job);
	g_autoptr(GPtrArray) update_details = g_ptr_array_new_with_free_func (g_object_unref);

	/* dummy */
	changelog =
	    "**Thu Mar 12 2009** Adam Jackson <ajax@redhat.com> 1.6.0-13\n"
	    "- xselinux-1.6.0-selinux-nlfd.patch: Acquire the netlink socket from selinux,\n"
	    "  check it ourselves rather than having libselinux bang on it all the time.\n"
	    "\n"
	    "**Wed Mar 11 2009** Adam Jackson <ajax@redhat.com> 1.6.0-10\n"
	    "- xserver-1.6.0-selinux-less.patch: Don't init selinux unless the policy\n"
	    "  says to be an object manager.\n"
	    "\n"
	    "**Wed Mar 11 2009** Adam Jackson <ajax@redhat.com> 1.6.0-11\n"
	    "- xserver-1.6.0-less-acpi-brokenness.patch: Don't build the (broken)\n"
	    "  ACPI code.\n"
	    "\n"
	    "**Wed Mar 11 2009** Adam Jackson <ajax@redhat.com> 1.6.0-12\n"
	    "- Requires: pixman >= 0.14.0\n"
	    "\n"
	    "**Fri Mar  6 2009** Adam Jackson <ajax@redhat.com> 1.6.0-8\n"
	    "- xserver-1.6.0-primary.patch: Really, only look at VGA devices. (#488869)\n";

	/* each one has a different detail for testing */
	pk_backend_job_set_percentage (job, 0);
	len = g_strv_length (priv->package_ids);
	for (i = 0; i < len; i++) {
		const gchar *to_array1[] = { NULL, NULL, NULL };
		g_autoptr(GPtrArray) issues = g_ptr_array_new_with_free_func (
		    (GDestroyNotify) pk_issue_free);
		package_id = priv->package_ids[i];
		if (g_strcmp0 (package_id, "powertop;1.8-1.fc8;i386;fedora;") == 0) {
			to_array1[0] = "powertop;1.7-1.fc8;i386;;installed";
			g_ptr_array_add (issues,
					 pk_issue_new (PK_ISSUE_KIND_ENUM_ADVISORY,
						       "http://www.distro-update.org/page?moo",
						       NULL,
						       NULL));
			g_ptr_array_add (issues,
					 pk_issue_new (PK_ISSUE_KIND_ENUM_GENERIC,
						       "http://bgzilla.fd.org/result.php?#12344",
						       "12344",
						       "crash on startup"));
			pk_backend_stage_update_detail (update_details,
							package_id,
							(gchar **) to_array1,
							NULL,
							issues,
							PK_RESTART_ENUM_NONE,
							"Update to newest upstream source",
							changelog,
							PK_UPDATE_STATE_ENUM_STABLE,
							"2009-11-17T09:19:00");
		} else if (g_strcmp0 (package_id,
				      "kernel;2.6.23-0.115.rc3.git1.fc8;i386;;installed") == 0) {
			to_array1[0] = "kernel;2.6.22-0.104.rc3.git6.fc8;i386;;installed";
			to_array1[1] = "kernel;2.6.22-0.105.rc3.git7.fc8;i386;;installed";
			g_ptr_array_add (issues,
					 pk_issue_new (PK_ISSUE_KIND_ENUM_ADVISORY,
						       "http://www.distro-update.org/page?moo",
						       NULL,
						       NULL));
			g_ptr_array_add (issues,
					 pk_issue_new (PK_ISSUE_KIND_ENUM_GENERIC,
						       "http://bgzilla.fd.org/result.php?#12344",
						       "12344",
						       "crash on startup"));
			g_ptr_array_add (issues,
					 pk_issue_new (PK_ISSUE_KIND_ENUM_GENERIC,
						       "http://bgzilla.gnome.org/result.php?#9876",
						       "9876",
						       NULL));
			g_ptr_array_add (
			    issues,
			    pk_issue_new (PK_ISSUE_KIND_ENUM_CVE,
					  "http://nvd.nist.gov/nvd.cfm?cvename=CVE-2007-3381",
					  "CVE-2007-3381",
					  NULL));
			pk_backend_stage_update_detail (
			    update_details,
			    package_id,
			    (gchar **) to_array1,
			    NULL,
			    issues,
			    PK_RESTART_ENUM_SYSTEM,
			    "Update to newest upstream version.\n"
			    "* This should fix many driver bugs when using nouveau\n"
			    " * This also introduces the new `frobnicator` driver for *vibrating* "
			    "rabbit hardware.",
			    changelog,
			    PK_UPDATE_STATE_ENUM_UNSTABLE,
			    "2008-06-28T09:19:00");
		} else if (g_strcmp0 (package_id, "gtkhtml2;2.19.1-4.fc8;i386;fedora;") == 0) {
			to_array1[0] = "gtkhtml2;2.18.1-22.fc8;i386;;installed";
			g_ptr_array_add (issues,
					 pk_issue_new (PK_ISSUE_KIND_ENUM_ADVISORY,
						       "http://www.distro-update.org/page?moo",
						       NULL,
						       NULL));
			g_ptr_array_add (issues,
					 pk_issue_new (PK_ISSUE_KIND_ENUM_GENERIC,
						       "http://bgzilla.gnome.org/result.php?#9876",
						       "9876",
						       NULL));
			pk_backend_stage_update_detail (
			    update_details,
			    package_id,
			    (gchar **) to_array1,
			    NULL,
			    issues,
			    PK_RESTART_ENUM_SESSION,
			    "Update to latest *whizz* **bang** version\n"
			    "* support this new thing\n"
			    "* something else\n"
			    "- and that new thing",
			    changelog,
			    PK_UPDATE_STATE_ENUM_UNKNOWN,
			    "2008-07-25T09:19:00");

		} else if (g_strcmp0 (package_id, "vino;2.24.2.fc9;i386;fedora;") == 0) {
			to_array1[0] = "vino;2.24.1.fc9;i386;fedora;";
			pk_backend_stage_update_detail (
			    update_details,
			    package_id,
			    (gchar **) to_array1,
			    NULL,
			    issues,
			    PK_RESTART_ENUM_NONE,
			    "Cannot get update as update conflics with vncviewer",
			    changelog,
			    PK_UPDATE_STATE_ENUM_UNKNOWN,
			    "2008-07-25");
		} else {
			/* signal to UI */
			pk_backend_job_error_code (job,
						   PK_ERROR_ENUM_INTERNAL_ERROR,
						   "the package update detail was not found for %s",
						   package_id);
		}
	}
	pk_backend_job_update_details (job, update_details);
	pk_backend_job_set_percentage (job, 100);
	pk_backend_job_finished (job);
	job_data->signal_timeout = 0;
	return FALSE;
}

static void
backend_get_update_detail (PkBackend *backend, PkBackendJob *job, gchar **package_ids)
{
	PkBackendDummyJobData *job_data = pk_backend_job_get_user_data (job);
	pk_backend_job_set_status (job, PK_STATUS_ENUM_QUERY);
	priv->package_ids = package_ids;
	job_data->signal_timeout = g_timeout_add (500, pk_backend_get_update_detail_timeout, job);
}

static gboolean
pk_backend_get_updates_timeout (gpointer data)
{
	PkBackendJob *job = (PkBackendJob *) data;
	PkBackendDummyJobData *job_data = pk_backend_job_get_user_data (job);
	g_autoptr(GPtrArray) packages = g_ptr_array_new_with_free_func (g_object_unref);

	if (priv->use_blocked) {
		if (!priv->updated_powertop && !priv->updated_kernel && !priv->updated_gtkhtml) {
			pk_backend_packages_add (
			    packages,
			    PK_INFO_ENUM_BLOCKED,
			    "vino;2.24.2.fc9;i386;fedora;",
			    "Remote desktop server for the desktop",
			    /* a blocked security update */
			    pk_backend_default_update_severity (PK_INFO_ENUM_UPDATE_SECURITY));
		}
	}
	if (!priv->updated_powertop) {
		pk_backend_packages_add (packages,
					 PK_INFO_ENUM_UPDATE,
					 "powertop;1.8-1.fc8;i386;fedora;",
					 "Power consumption monitor",
					 PK_SEVERITY_ENUM_LOW);
	}
	if (!priv->updated_kernel) {
		pk_backend_packages_add (
		    packages,
		    PK_INFO_ENUM_UPDATE,
		    "kernel;2.6.23-0.115.rc3.git1.fc8;i386;;installed",
		    "The Linux kernel (the core of the Linux operating system)",
		    PK_SEVERITY_ENUM_NONE);
	}
	if (!priv->updated_gtkhtml) {
		pk_backend_packages_add (packages,
					 PK_INFO_ENUM_UPDATE_SECURITY,
					 "gtkhtml2;2.19.1-4.fc8;i386;fedora;",
					 "An HTML widget for GTK+ 2.0",
					 PK_SEVERITY_ENUM_CRITICAL);
	}
	pk_backend_job_packages (job, packages);
	pk_backend_job_finished (job);
	job_data->signal_timeout = 0;
	return FALSE;
}

static void
backend_get_updates (PkBackend *backend, PkBackendJob *job, PkBitfield filters)
{
	PkBackendDummyJobData *job_data = pk_backend_job_get_user_data (job);
	pk_backend_job_set_status (job, PK_STATUS_ENUM_QUERY);
	pk_backend_job_set_percentage (job, PK_BACKEND_PERCENTAGE_INVALID);
	job_data->signal_timeout = g_timeout_add (1000, pk_backend_get_updates_timeout, job);
}

static void
pk_backend_install_thread (PkBackendJob *job, GVariant *params, gpointer user_data)
{
	PkBitfield transaction_flags;
	PkBackendDummyJobData *job_data = pk_backend_job_get_user_data (job);
	g_autofree gchar **package_ids = NULL;

	g_variant_get (params, "(t^a&s)", &transaction_flags, &package_ids);

	while (TRUE) {

		/* check cancelled */
		if (g_cancellable_is_cancelled (job_data->cancellable)) {
			pk_backend_job_error_code (job,
						   PK_ERROR_ENUM_TRANSACTION_CANCELLED,
						   "The task was stopped successfully");
			break;
		}

		if (job_data->progress_percentage == 100)
			break;

		if (job_data->progress_percentage == 30) {
			pk_backend_job_set_allow_cancel (job, FALSE);
			pk_backend_job_package_status (job,
						       "gtkhtml2;2.19.1-4.fc8;i386;fedora;",
						       PK_INFO_ENUM_INSTALLING);
			pk_backend_job_set_status (job, PK_STATUS_ENUM_INSTALL);
		}

		if (job_data->progress_percentage == 50) {
			pk_backend_job_package_status (job,
						       "gtkhtml2-devel;2.19.1-0.fc8;i386;fedora;",
						       PK_INFO_ENUM_INSTALLING);
			/* this duplicate package should be ignored */
			pk_backend_job_package_status (job,
						       "gtkhtml2-devel;2.19.1-0.fc8;i386;fedora;",
						       PK_INFO_ENUM_INSTALLING);
			pk_backend_job_set_status (job, PK_STATUS_ENUM_INSTALL);
		}

		job_data->progress_percentage += 1;
		pk_backend_job_set_percentage (job, job_data->progress_percentage);

		/* sleep 100 milliseconds */
		g_usleep (100000);
	}

	/* unlock backend again */
	priv->fake_db_locked = FALSE;
	pk_backend_job_set_locked (job, FALSE);
}

static void
backend_install_packages (PkBackend *backend,
			  PkBackendJob *job,
			  PkBitfield transaction_flags,
			  gchar **package_ids)
{
	const gchar *license_agreement;
	const gchar *eula_id;
	gboolean has_eula;
	PkBackendDummyJobData *job_data = pk_backend_job_get_user_data (job);

	/* simulate */
	if (pk_bitfield_contain (transaction_flags, PK_TRANSACTION_FLAG_ENUM_SIMULATE)) {
		g_autoptr(GPtrArray) packages = g_ptr_array_new_with_free_func (g_object_unref);

		pk_backend_job_set_status (job, PK_STATUS_ENUM_DEP_RESOLVE);

		pk_backend_packages_add (packages,
					 PK_INFO_ENUM_REMOVE,
					 "powertop;1.8-1.fc8;i386;fedora;",
					 "Power consumption monitor",
					 PK_SEVERITY_ENUM_NONE);

		pk_backend_packages_add (packages,
					 PK_INFO_ENUM_INSTALL,
					 "gtk2;2.11.6-6.fc8;i386;fedora;",
					 "GTK+ Libraries for GIMP",
					 PK_SEVERITY_ENUM_NONE);

		pk_backend_packages_add (packages,
					 PK_INFO_ENUM_UPDATE,
					 "lib7;7.0.1-6.fc13;i386;fedora;",
					 "C Libraries",
					 PK_SEVERITY_ENUM_NONE);

		pk_backend_packages_add (packages,
					 PK_INFO_ENUM_REINSTALL,
					 "libssl;3.5.7-2.fc13;i386;fedora;",
					 "SSL Libraries",
					 PK_SEVERITY_ENUM_NONE);

		pk_backend_packages_add (
		    packages,
		    PK_INFO_ENUM_DOWNGRADE,
		    "kernel;2.6.23-0.115.rc3.git1.fc8;i386;;installed",
		    "The Linux kernel (the core of the Linux operating system)",
		    PK_SEVERITY_ENUM_NONE);

		pk_backend_packages_add (packages,
					 PK_INFO_ENUM_UPDATE,
					 "gtkhtml2;2.19.1-4.fc8;i386;fedora;",
					 "An HTML widget for GTK+ 2.0",
					 PK_SEVERITY_ENUM_NONE);

		pk_backend_job_packages (job, packages);
		pk_backend_job_finished (job);
		return;
	}

	if (g_strcmp0 (package_ids[0], "vips-doc;7.12.4-2.fc8;noarch;linva;") == 0) {
		if (priv->use_gpg && !priv->has_signature) {
			pk_backend_job_signing_key_required (
			    job,
			    package_ids[0],
			    "updates",
			    "http://example.com/gpgkey",
			    "Test Key (Fedora) fedora@example.com",
			    "BB7576AC",
			    "D8CC 06C2 77EC 9C53 372F C199 B1EE 1799 F24F 1B08",
			    "2007-10-04");
			pk_backend_job_error_code (job,
						   PK_ERROR_ENUM_GPG_FAILURE,
						   "GPG signed package could not be verified");
			pk_backend_job_finished (job);
			return;
		}
		eula_id = "eula_hughsie_dot_com";
		has_eula = pk_backend_is_eula_valid (backend, eula_id);
		if (priv->use_eula && !has_eula) {
			license_agreement = "Narrator: In A.D. 2101, war was beginning.\n"
					    "Captain: What happen ?\n"
					    "Mechanic: Somebody set up us the bomb.\n\n"
					    "Operator: We get signal.\n"
					    "Captain: What !\n"
					    "Operator: Main screen turn on.\n"
					    "Captain: It's you !!\n"
					    "CATS: How are you gentlemen !!\n"
					    "CATS: All your base are belong to us.\n"
					    "CATS: You are on the way to destruction.\n\n"
					    "Captain: What you say !!\n"
					    "CATS: You have no chance to survive make your time.\n"
					    "CATS: Ha Ha Ha Ha ....\n\n"
					    "Operator: Captain!! *\n"
					    "Captain: Take off every 'ZIG' !!\n"
					    "Captain: You know what you doing.\n"
					    "Captain: Move 'ZIG'.\n"
					    "Captain: For great justice.\n";
			pk_backend_job_eula_required (job,
						      eula_id,
						      package_ids[0],
						      "CATS Inc.",
						      license_agreement);
			pk_backend_job_error_code (job,
						   PK_ERROR_ENUM_NO_LICENSE_AGREEMENT,
						   "licence not installed so cannot install");
			pk_backend_job_finished (job);
			return;
		}
	}

	if ((g_strcmp0 (package_ids[0], "foobar;1.1.0;i386;debian;") != 0) &&
	    (g_strcmp0 (package_ids[0], "libawesome;42;i386;debian;") != 0)) {
		if (priv->use_trusted &&
		    !pk_bitfield_contain (transaction_flags,
					  PK_TRANSACTION_FLAG_ENUM_ALLOW_UNTRUSTED)) {
			pk_backend_job_error_code (job,
						   PK_ERROR_ENUM_CANNOT_INSTALL_REPO_UNSIGNED,
						   "Can't install as untrusted");
			pk_backend_job_finished (job);
			return;
		}
	}

	/* check if something else locked the "fake-db" */
	if (priv->fake_db_locked) {
		pk_backend_job_error_code (job, PK_ERROR_ENUM_LOCK_REQUIRED, "we require lock");
		pk_backend_job_finished (job);
		return;
	}

	/* we're now locked */
	priv->fake_db_locked = TRUE;
	pk_backend_job_set_locked (job, TRUE);

	pk_backend_job_set_allow_cancel (job, TRUE);
	job_data->progress_percentage = 0;
	pk_backend_job_package_status (job,
				       "gtkhtml2;2.19.1-4.fc8;i386;fedora;",
				       PK_INFO_ENUM_DOWNLOADING);

	pk_backend_job_thread_create (job, pk_backend_install_thread, NULL, NULL);
}

static void
backend_trust_signing_key (PkBackend *backend, PkBackendJob *job, const gchar *key_id)
{
	pk_backend_job_set_status (job, PK_STATUS_ENUM_INSTALL);
	if (g_strcmp0 (key_id, "BB7576AC") == 0) {
		g_debug ("installed signature %s", key_id);
		priv->has_signature = TRUE;
	} else {
		pk_backend_job_error_code (job,
					   PK_ERROR_ENUM_GPG_FAILURE,
					   "GPG key %s not recognised",
					   key_id);
	}
	pk_backend_job_finished (job);
}

static gboolean
pk_backend_install_files_timeout (gpointer data)
{
	PkBackendJob *job = (PkBackendJob *) data;
	pk_backend_job_finished (job);
	return FALSE;
}

static void
backend_install_files (PkBackend *backend, PkBackendJob *job, PkBitfield transaction_flags)
{
	PkBackendDummyJobData *job_data = pk_backend_job_get_user_data (job);
	g_autoptr(GError) error = NULL;

	if (!pk_backend_job_stage_files (job, &error)) {
		pk_backend_job_error_code (job,
					   PK_ERROR_ENUM_INVALID_PACKAGE_FILE,
					   "%s",
					   error->message);
		pk_backend_job_finished (job);
		return;
	}
	pk_backend_job_set_status (job, PK_STATUS_ENUM_INSTALL);
	pk_backend_job_set_percentage (job, 101);
	job_data->signal_timeout = g_timeout_add (2000, pk_backend_install_files_timeout, job);
}

static void
pk_backend_refresh_cache_thread (PkBackendJob *job, GVariant *params, gpointer user_data)
{
	gboolean force;
	PkBackendDummyJobData *job_data = pk_backend_job_get_user_data (job);

	g_variant_get (params, "(b)", &force);

	while (TRUE) {

		/* check cancelled */
		if (g_cancellable_is_cancelled (job_data->cancellable)) {
			pk_backend_job_error_code (job,
						   PK_ERROR_ENUM_TRANSACTION_CANCELLED,
						   "The task was stopped successfully");
			break;
		}

		if (job_data->progress_percentage == 100) {
			/* we pretend that there is always something new */
			PkBackend *backend = pk_backend_job_get_backend (job);
			pk_backend_invalidate_offline (backend);
			break;
		}

		if (job_data->progress_percentage == 80)
			pk_backend_job_set_allow_cancel (job, FALSE);
		job_data->progress_percentage += 10;
		pk_backend_job_set_percentage (job, job_data->progress_percentage);

		/* sleep 500 milliseconds */
		g_usleep (500000);
	}

	/* unlock backend again */
	priv->fake_db_locked = FALSE;
	pk_backend_job_set_locked (job, FALSE);
}

static void
backend_refresh_cache (PkBackend *backend, PkBackendJob *job, gboolean force)
{
	PkBackendDummyJobData *job_data = pk_backend_job_get_user_data (job);
	job_data->progress_percentage = 0;

	/* reset */
	priv->updated_gtkhtml = FALSE;
	priv->updated_kernel = FALSE;
	priv->updated_powertop = FALSE;

	pk_backend_job_set_allow_cancel (job, TRUE);
	pk_backend_job_set_status (job, PK_STATUS_ENUM_REFRESH_CACHE);

	/* check if some other action has lock */
	if (priv->fake_db_locked) {
		pk_backend_job_error_code (job, PK_ERROR_ENUM_LOCK_REQUIRED, "we require lock");
		pk_backend_job_finished (job);
		return;
	}

	/* we're now locked */
	priv->fake_db_locked = TRUE;
	pk_backend_job_set_locked (job, TRUE);

	pk_backend_job_thread_create (job, pk_backend_refresh_cache_thread, NULL, NULL);
}

static void
pk_backend_resolve_thread (PkBackendJob *job, GVariant *params, gpointer user_data)
{
	guint i;
	guint len;
	PkBitfield filters;
	g_autofree gchar **search = NULL;
	g_autoptr(GPtrArray) packages = g_ptr_array_new_with_free_func (g_object_unref);

	g_variant_get (params, "(t^a&s)", &filters, &search);

	pk_backend_job_set_status (job, PK_STATUS_ENUM_QUERY);
	pk_backend_job_set_percentage (job, 0);

	/* each one has a different detail for testing */
	len = g_strv_length (search);
	for (i = 0; i < len; i++) {
		if (g_strcmp0 (search[i], "vips-doc") == 0 ||
		    g_strcmp0 (search[i], "vips-doc;7.12.4-2.fc8;noarch;linva;") == 0) {
			if (!pk_bitfield_contain (filters, PK_FILTER_ENUM_INSTALLED)) {
				pk_backend_packages_add (packages,
							 PK_INFO_ENUM_AVAILABLE,
							 "vips-doc;7.12.4-2.fc8;noarch;linva;",
							 "The vips documentation package.",
							 PK_SEVERITY_ENUM_NONE);
			}
		} else if (g_strcmp0 (search[i], "glib2") == 0 ||
			   g_strcmp0 (search[i], "glib2;2.14.0;i386;fedora;") == 0) {
			if (!pk_bitfield_contain (filters, PK_FILTER_ENUM_NOT_INSTALLED)) {
				pk_backend_packages_add (packages,
							 PK_INFO_ENUM_INSTALLED,
							 "glib2;2.14.0;i386;fedora;",
							 "The GLib library",
							 PK_SEVERITY_ENUM_NONE);
			}
		} else if (g_strcmp0 (search[i], "powertop") == 0 ||
			   g_strcmp0 (search[i], "powertop;1.8-1.fc8;i386;fedora;") == 0)
			pk_backend_packages_add (packages,
						 PK_INFO_ENUM_INSTALLED,
						 "powertop;1.8-1.fc8;i386;fedora;",
						 "Power consumption monitor",
						 PK_SEVERITY_ENUM_NONE);
		else if (g_strcmp0 (search[i], "kernel") == 0 ||
			 g_strcmp0 (search[i],
				    "kernel;2.6.23-0.115.rc3.git1.fc8;i386;;installed") == 0)
			pk_backend_packages_add (
			    packages,
			    PK_INFO_ENUM_INSTALLED,
			    "kernel;2.6.23-0.115.rc3.git1.fc8;i386;;installed",
			    "The Linux kernel (the core of the Linux operating system)",
			    PK_SEVERITY_ENUM_NONE);
		else if (g_strcmp0 (search[i], "gtkhtml2") == 0 ||
			 g_strcmp0 (search[i], "gtkhtml2;2.19.1-4.fc8;i386;fedora;") == 0)
			pk_backend_packages_add (packages,
						 PK_INFO_ENUM_INSTALLED,
						 "gtkhtml2;2.19.1-4.fc8;i386;fedora;",
						 "An HTML widget for GTK+ 2.0",
						 PK_SEVERITY_ENUM_NONE);
		else if (g_strcmp0 (search[i], "foobar") == 0 ||
			 g_strcmp0 (search[i], "foobar;1.1.0;i386;debian;") == 0) {
			if (!pk_bitfield_contain (filters, PK_FILTER_ENUM_INSTALLED)) {
				pk_backend_packages_add (packages,
							 PK_INFO_ENUM_AVAILABLE,
							 "foobar;1.1.0;i386;debian;",
							 "The awesome FooBar application",
							 PK_SEVERITY_ENUM_NONE);
			}
		} else if (g_strcmp0 (search[i], "libawesome") == 0 ||
			   g_strcmp0 (search[i], "libawesome;42;i386;debian;") == 0) {
			if (!pk_bitfield_contain (filters, PK_FILTER_ENUM_INSTALLED)) {
				pk_backend_packages_add (packages,
							 PK_INFO_ENUM_AVAILABLE,
							 "libawesome;42;i386;debian;",
							 "Simple library for warping reality",
							 PK_SEVERITY_ENUM_NONE);
			}
		}
	}
	pk_backend_job_packages (job, packages);
	pk_backend_job_set_percentage (job, 100);
}

static void
backend_resolve (PkBackend *backend, PkBackendJob *job, PkBitfield filters, gchar **packages)
{
	pk_backend_job_thread_create (job, pk_backend_resolve_thread, NULL, NULL);
}

static void
backend_remove_packages (PkBackend *backend,
			 PkBackendJob *job,
			 PkBitfield transaction_flags,
			 gchar **package_ids)
{
	/* check if something else locked the "fake-db" */
	if (priv->fake_db_locked) {
		pk_backend_job_error_code (job, PK_ERROR_ENUM_LOCK_REQUIRED, "we require lock");
		pk_backend_job_finished (job);
		return;
	}

	/* we're now locked */
	priv->fake_db_locked = TRUE;
	pk_backend_job_set_locked (job, TRUE);

	pk_backend_job_set_status (job, PK_STATUS_ENUM_REMOVE);
	pk_backend_job_error_code (job,
				   PK_ERROR_ENUM_NO_NETWORK,
				   "No network connection available");
	pk_backend_job_finished (job);

	/* unlock backend again */
	priv->fake_db_locked = FALSE;
	pk_backend_job_set_locked (job, FALSE);
}

static void
pk_backend_search_details_thread (PkBackendJob *job, GVariant *params, gpointer user_data)
{
	g_autoptr(GPtrArray) packages = g_ptr_array_new_with_free_func (g_object_unref);

	pk_backend_job_set_status (job, PK_STATUS_ENUM_QUERY);
	pk_backend_job_set_allow_cancel (job, TRUE);
	pk_backend_packages_add (packages,
				 PK_INFO_ENUM_AVAILABLE,
				 "vips-doc;7.12.4-2.fc8;noarch;linva;",
				 "The vips \"documentation\" package.",
				 PK_SEVERITY_ENUM_NONE);
	pk_backend_job_packages (job, packages);
}

static void
backend_search_details (PkBackend *backend, PkBackendJob *job, PkBitfield filters, gchar **values)
{
	pk_backend_job_thread_create (job, pk_backend_search_details_thread, NULL, NULL);
}

static void
backend_search_files (PkBackend *backend, PkBackendJob *job, PkBitfield filters, gchar **values)
{
	g_autoptr(GPtrArray) packages = g_ptr_array_new_with_free_func (g_object_unref);

	pk_backend_job_set_status (job, PK_STATUS_ENUM_QUERY);
	pk_backend_job_set_allow_cancel (job, TRUE);
	if (!pk_bitfield_contain (filters, PK_FILTER_ENUM_INSTALLED))
		pk_backend_packages_add (packages,
					 PK_INFO_ENUM_AVAILABLE,
					 "vips-doc;7.12.4-2.fc8;noarch;linva;",
					 "The vips documentation package",
					 PK_SEVERITY_ENUM_NONE);
	else
		pk_backend_packages_add (packages,
					 PK_INFO_ENUM_INSTALLED,
					 "vips-doc;7.12.4-2.fc8;noarch;linva;",
					 "The vips documentation package",
					 PK_SEVERITY_ENUM_NONE);
	pk_backend_job_packages (job, packages);
	pk_backend_job_finished (job);
}

static void
backend_search_groups (PkBackend *backend, PkBackendJob *job, PkBitfield filters, gchar **values)
{
	g_autoptr(GPtrArray) packages = g_ptr_array_new_with_free_func (g_object_unref);

	pk_backend_job_set_status (job, PK_STATUS_ENUM_QUERY);
	pk_backend_job_set_allow_cancel (job, TRUE);
	pk_backend_packages_add (packages,
				 PK_INFO_ENUM_AVAILABLE,
				 "vips-doc;7.12.4-2.fc8;noarch;linva;",
				 "The vips documentation package.",
				 PK_SEVERITY_ENUM_NONE);
	pk_backend_packages_add (packages,
				 PK_INFO_ENUM_AVAILABLE,
				 "bǣwulf-utf8;0.1;noarch;hughsie;data",
				 "The bǣwulf server test name.",
				 PK_SEVERITY_ENUM_NONE);
	pk_backend_job_packages (job, packages);
	pk_backend_job_finished (job);
}

static void
pk_backend_search_names_thread (PkBackendJob *job, GVariant *params, gpointer user_data)
{
	guint i;
	const gchar *locale;
	PkRoleEnum role;
	PkBitfield filters;
	PkBackendDummyJobData *job_data = pk_backend_job_get_user_data (job);
	g_autofree gchar **search = NULL;
	g_autoptr(GPtrArray) packages = g_ptr_array_new_with_free_func (g_object_unref);

	role = pk_backend_job_get_role (job);
	if (role == PK_ROLE_ENUM_GET_PACKAGES) {
		g_variant_get (params, "(t)", &filters);
	} else {
		g_variant_get (params, "(t^a&s)", &filters, &search);
	}

	/* delay, checking cancelled */
	for (i = 0; i < 1000; i++) {
		if (g_cancellable_is_cancelled (job_data->cancellable)) {
			pk_backend_job_error_code (job,
						   PK_ERROR_ENUM_TRANSACTION_CANCELLED,
						   "The task was stopped successfully");
			return;
		}
		g_usleep (2000);
	}

	locale = pk_backend_job_get_locale (job);
	if (g_strcmp0 (locale, "en_GB.utf8") != 0) {
		pk_backend_packages_add (packages,
					 PK_INFO_ENUM_INSTALLED,
					 "evince;0.9.3-5.fc8;i386;;installed",
					 "PDF Dokument Ƥrŏgrȃɱ",
					 PK_SEVERITY_ENUM_NONE);
	} else {
		pk_backend_packages_add (packages,
					 PK_INFO_ENUM_INSTALLED,
					 "evince;0.9.3-5.fc8;i386;;installed",
					 "PDF Document viewer",
					 PK_SEVERITY_ENUM_NONE);
	}
	pk_backend_packages_add (packages,
				 PK_INFO_ENUM_INSTALLED,
				 "tetex;3.0-41.fc8;i386;fedora;",
				 "TeTeX is an implementation of TeX for Linux or UNIX systems.",
				 PK_SEVERITY_ENUM_NONE);
	pk_backend_packages_add (packages,
				 PK_INFO_ENUM_AVAILABLE,
				 "scribus;1.3.4-1.fc8;i386;fedora;",
				 "Scribus is an desktop open source page layout program",
				 PK_SEVERITY_ENUM_NONE);
	pk_backend_packages_add (packages,
				 PK_INFO_ENUM_AVAILABLE,
				 "vips-doc;7.12.4-2.fc8;noarch;linva;",
				 "The vips documentation package.",
				 PK_SEVERITY_ENUM_NONE);
	pk_backend_job_packages (job, packages);
}

static void
backend_search_names (PkBackend *backend, PkBackendJob *job, PkBitfield filters, gchar **values)
{
	pk_backend_job_set_percentage (job, PK_BACKEND_PERCENTAGE_INVALID);
	pk_backend_job_set_allow_cancel (job, TRUE);
	pk_backend_job_set_status (job, PK_STATUS_ENUM_QUERY);

	pk_backend_job_thread_create (job, pk_backend_search_names_thread, NULL, NULL);
}

static void
pk_backend_update_packages_download_thread (PkBackendJob *job, GVariant *params, gpointer user_data)
{
	PkBitfield transaction_flags;
	PkBackendDummyJobData *job_data = pk_backend_job_get_user_data (job);
	g_autofree gchar **package_ids = NULL;

	g_variant_get (params, "(t^a&s)", &transaction_flags, &package_ids);

	while (TRUE) {

		/* check cancelled */
		if (g_cancellable_is_cancelled (job_data->cancellable)) {
			pk_backend_job_error_code (job,
						   PK_ERROR_ENUM_TRANSACTION_CANCELLED,
						   "The task was stopped successfully");
			break;
		}

		if (job_data->progress_percentage == 100) {
			if (priv->use_blocked) {
				pk_backend_job_package_status (job,
							       "gtkhtml2;2.19.1-4.fc8;i386;fedora;",
							       PK_INFO_ENUM_BLOCKED);
				priv->updated_gtkhtml = FALSE;
			}
			break;
		}
		if (job_data->progress_percentage == 0 && !priv->updated_powertop) {
			pk_backend_job_package_status (job,
						       "powertop;1.8-1.fc8;i386;fedora;",
						       PK_INFO_ENUM_DOWNLOADING);
			pk_backend_job_set_item_progress (job,
							  "powertop;1.8-1.fc8;i386;fedora;",
							  PK_STATUS_ENUM_DOWNLOAD,
							  0);
		}
		if (job_data->progress_percentage == 20 && !priv->updated_kernel) {
			pk_backend_job_package_status (
			    job,
			    "kernel;2.6.23-0.115.rc3.git1.fc8;i386;;installed",
			    PK_INFO_ENUM_DOWNLOADING);
			pk_backend_job_set_item_progress (
			    job,
			    "kernel;2.6.23-0.115.rc3.git1.fc8;i386;;installed",
			    PK_STATUS_ENUM_DOWNLOAD,
			    0);
		}
		if (job_data->progress_percentage == 30 && !priv->updated_gtkhtml) {
			if (!priv->use_blocked) {
				pk_backend_job_package_status (job,
							       "gtkhtml2;2.19.1-4.fc8;i386;fedora;",
							       PK_INFO_ENUM_INSTALLING);
				priv->updated_gtkhtml = TRUE;
			}
			pk_backend_job_set_item_progress (job,
							  "gtkhtml2;2.19.1-4.fc8;i386;fedora;",
							  PK_STATUS_ENUM_DOWNLOAD,
							  0);
		}
		if (job_data->progress_percentage == 40 && !priv->updated_powertop) {
			pk_backend_job_set_status (job, PK_STATUS_ENUM_UPDATE);
			pk_backend_job_set_allow_cancel (job, FALSE);
			pk_backend_job_package_status (job,
						       "powertop;1.8-1.fc8;i386;fedora;",
						       PK_INFO_ENUM_INSTALLING);
			pk_backend_job_set_item_progress (job,
							  "powertop;1.8-1.fc8;i386;fedora;",
							  PK_STATUS_ENUM_DOWNLOAD,
							  0);
			priv->updated_powertop = TRUE;
		}
		if (job_data->progress_percentage == 60 && !priv->updated_kernel) {
			pk_backend_job_package_status (
			    job,
			    "kernel;2.6.23-0.115.rc3.git1.fc8;i386;;installed",
			    PK_INFO_ENUM_UPDATING);
			pk_backend_job_set_item_progress (
			    job,
			    "kernel;2.6.23-0.115.rc3.git1.fc8;i386;;installed",
			    PK_STATUS_ENUM_DOWNLOAD,
			    0);
			priv->updated_kernel = TRUE;
			pk_backend_job_set_item_progress (
			    job,
			    "kernel;2.6.23-0.115.rc3.git1.fc8;i386;;installed",
			    PK_STATUS_ENUM_DOWNLOAD,
			    0);
		}
		if (job_data->progress_percentage == 80 && !priv->updated_kernel) {
			pk_backend_job_package_status (
			    job,
			    "kernel;2.6.23-0.115.rc3.git1.fc8;i386;;installed",
			    PK_INFO_ENUM_CLEANUP);
			pk_backend_job_set_item_progress (
			    job,
			    "kernel;2.6.23-0.115.rc3.git1.fc8;i386;;installed",
			    PK_STATUS_ENUM_DOWNLOAD,
			    0);
		}
		job_data->progress_percentage += 1;
		pk_backend_job_set_percentage (job, job_data->progress_percentage);

		/* sleep 200 milliseconds */
		g_usleep (200000);
	}

	/* unlock backend again */
	priv->fake_db_locked = FALSE;
	pk_backend_job_set_locked (job, FALSE);
}

static void
pk_backend_update_system_thread (PkBackendJob *job, GVariant *params, gpointer user_data)
{
	PkBackendDummyJobData *job_data = pk_backend_job_get_user_data (job);

	job_data->progress_percentage = 0;
	while (TRUE) {

		if (job_data->progress_percentage == 100) {

			/* cleanup socket stuff */
			if (job_data->socket != NULL)
				g_object_unref (job_data->socket);
			if (job_data->socket_listen_id != 0)
				g_source_remove (job_data->socket_listen_id);

			break;
		}
		if (job_data->progress_percentage == 0 && !priv->updated_powertop) {
			pk_backend_job_package_status (job,
						       "powertop;1.8-1.fc8;i386;fedora;",
						       PK_INFO_ENUM_DOWNLOADING);
		}
		if (job_data->progress_percentage == 20 && !priv->updated_kernel) {
			pk_backend_job_package_status (
			    job,
			    "kernel;2.6.23-0.115.rc3.git1.fc8;i386;;installed",
			    PK_INFO_ENUM_DOWNLOADING);
		}
		if (job_data->progress_percentage == 30 && !priv->updated_gtkhtml) {
			if (priv->use_blocked) {
				pk_backend_job_package_status (job,
							       "gtkhtml2;2.19.1-4.fc8;i386;fedora;",
							       PK_INFO_ENUM_BLOCKED);
				priv->updated_gtkhtml = FALSE;
			} else {
				pk_backend_job_package_status (job,
							       "gtkhtml2;2.19.1-4.fc8;i386;fedora;",
							       PK_INFO_ENUM_INSTALLING);
				priv->updated_gtkhtml = TRUE;
			}
		}
		if (job_data->progress_percentage == 40 && !priv->updated_powertop) {
			pk_backend_job_set_status (job, PK_STATUS_ENUM_UPDATE);
			pk_backend_job_set_allow_cancel (job, FALSE);
			pk_backend_job_package_status (job,
						       "powertop;1.8-1.fc8;i386;fedora;",
						       PK_INFO_ENUM_INSTALLING);
			priv->updated_powertop = TRUE;
		}
		if (job_data->progress_percentage == 60 && !priv->updated_kernel) {
			pk_backend_job_package_status (
			    job,
			    "kernel;2.6.23-0.115.rc3.git1.fc8;i386;;installed",
			    PK_INFO_ENUM_UPDATING);
			priv->updated_kernel = TRUE;
		}
		if (job_data->progress_percentage == 80 && !priv->updated_kernel) {
			pk_backend_job_package_status (
			    job,
			    "kernel;2.6.23-0.115.rc3.git1.fc8;i386;;installed",
			    PK_INFO_ENUM_CLEANUP);
		}
		job_data->progress_percentage += 1;
		pk_backend_job_set_percentage (job, job_data->progress_percentage);

		g_usleep (1000);
	}
}

static gboolean
pk_backend_socket_has_data_cb (GSocket *socket, GIOCondition condition, PkBackendJob *job)
{
	gsize len;
	gchar buffer[1024];
	gint wrote = 0;
	PkBackendDummyJobData *job_data = pk_backend_job_get_user_data (job);
	g_autoptr(GError) error = NULL;

	/* the helper process exited */
	if ((condition & G_IO_HUP) > 0) {
		pk_backend_job_error_code (job,
					   PK_ERROR_ENUM_INTERNAL_ERROR,
					   "socket was disconnected");
		pk_backend_job_finished (job);
		return FALSE;
	}

	/* there is data */
	if ((condition & G_IO_IN) > 0) {
		len = g_socket_receive (socket, buffer, 1024, NULL, &error);
		if (error != NULL) {
			pk_backend_job_error_code (job,
						   PK_ERROR_ENUM_INTERNAL_ERROR,
						   "failed to read: %s",
						   error->message);
			pk_backend_job_finished (job);
			return FALSE;
		}
		if (len == 0)
			return TRUE;
		buffer[len] = '\0';
		if (g_strcmp0 (buffer, "pong\n") == 0) {
			/* send a marker package so we can verify in the self checks */
			pk_backend_job_package_status (job,
						       "testsocket-pong;0.1;i386;fedora;",
						       PK_INFO_ENUM_INSTALLING);

			/* verify we can write into the socket */
			wrote = g_socket_send (job_data->socket, "invalid\n", 8, NULL, &error);
			if (error != NULL) {
				pk_backend_job_error_code (job,
							   PK_ERROR_ENUM_INTERNAL_ERROR,
							   "failed to write to socket: %s",
							   error->message);
				pk_backend_job_finished (job);
				return FALSE;
			}
			if (wrote != 8) {
				pk_backend_job_error_code (job,
							   PK_ERROR_ENUM_INTERNAL_ERROR,
							   "failed to write, only %i bytes",
							   wrote);
				pk_backend_job_finished (job);
				return FALSE;
			}
		} else if (g_strcmp0 (buffer, "you said to me: invalid\n") == 0) {
			g_debug ("ignoring invalid data (one is good)");
		} else {
			pk_backend_job_error_code (job,
						   PK_ERROR_ENUM_INTERNAL_ERROR,
						   "unexpected data: %s",
						   buffer);
			g_source_remove (job_data->signal_timeout);
			pk_backend_job_finished (job);
			return FALSE;
		}
	}
	return TRUE;
}

static void
backend_update_packages (PkBackend *backend,
			 PkBackendJob *job,
			 PkBitfield transaction_flags,
			 gchar **package_ids)
{
	const gchar *eula_id;
	const gchar *license_agreement;
	gboolean has_eula;
	gboolean ret;
	gsize wrote;
	GSource *source;
	PkBackendDummyJobData *job_data = pk_backend_job_get_user_data (job);
	PkRoleEnum role;
	g_autoptr(GError) error = NULL;
	const gchar *frontend_socket = NULL;
	g_autoptr(GSocketAddress) address = NULL;

	/* FIXME: support allow_untrusted */
	role = pk_backend_job_get_role (job);
	if (role == PK_ROLE_ENUM_UPDATE_PACKAGES && priv->use_gpg && !priv->has_signature) {
		pk_backend_job_signing_key_required (
		    job,
		    package_ids[0],
		    "updates",
		    "http://example.com/gpgkey",
		    "Test Key (Fedora) fedora@example.com",
		    "BB7576AC",
		    "D8CC 06C2 77EC 9C53 372F C199 B1EE 1799 F24F 1B08",
		    "2007-10-04");
		pk_backend_job_error_code (job,
					   PK_ERROR_ENUM_GPG_FAILURE,
					   "GPG signed package could not be verified");
		pk_backend_job_finished (job);
		return;
	}
	eula_id = "eula_hughsie_dot_com";
	has_eula = pk_backend_is_eula_valid (backend, eula_id);
	if (role == PK_ROLE_ENUM_UPDATE_PACKAGES && priv->use_eula && !has_eula) {
		license_agreement = "Narrator: In A.D. 2101, war was beginning.\n"
				    "Captain: What happen ?\n"
				    "Mechanic: Somebody set up us the bomb.\n\n"
				    "Operator: We get signal.\n"
				    "Captain: What !\n"
				    "Operator: Main screen turn on.\n"
				    "Captain: It's you !!\n"
				    "CATS: How are you gentlemen !!\n"
				    "CATS: All your base are belong to us.\n"
				    "CATS: You are on the way to destruction.\n\n"
				    "Captain: What you say !!\n"
				    "CATS: You have no chance to survive make your time.\n"
				    "CATS: Ha Ha Ha Ha ....\n\n"
				    "Operator: Captain!! *\n"
				    "Captain: Take off every 'ZIG' !!\n"
				    "Captain: You know what you doing.\n"
				    "Captain: Move 'ZIG'.\n"
				    "Captain: For great justice.\n";
		pk_backend_job_eula_required (job,
					      eula_id,
					      package_ids[0],
					      "CATS Inc.",
					      license_agreement);
		pk_backend_job_error_code (job,
					   PK_ERROR_ENUM_NO_LICENSE_AGREEMENT,
					   "licence not installed so cannot install");
		pk_backend_job_finished (job);
		return;
	}

	/* handle the socket test */
	if (g_strcmp0 (package_ids[0], "testsocket;0.1;i386;fedora;") == 0) {
		job_data->socket = NULL;
		job_data->socket_listen_id = 0;

		/* make sure we can contact the frontend */
		frontend_socket = pk_backend_job_get_frontend_socket (job);
		if (frontend_socket == NULL) {
			pk_backend_job_error_code (job,
						   PK_ERROR_ENUM_INTERNAL_ERROR,
						   "failed to get frontend socket");
			pk_backend_job_finished (job);
			return;
		}

		/* create socket */
		job_data->socket = g_socket_new (G_SOCKET_FAMILY_UNIX,
						 G_SOCKET_TYPE_STREAM,
						 G_SOCKET_PROTOCOL_DEFAULT,
						 &error);
		if (job_data->socket == NULL) {
			pk_backend_job_error_code (job,
						   PK_ERROR_ENUM_INTERNAL_ERROR,
						   "failed to create socket: %s",
						   error->message);
			pk_backend_job_finished (job);
			return;
		}
		g_socket_set_blocking (job_data->socket, FALSE);
		g_socket_set_keepalive (job_data->socket, TRUE);

		/* connect to it */
		address = g_unix_socket_address_new (frontend_socket);
		ret = g_socket_connect (job_data->socket, address, NULL, &error);
		if (!ret) {
			pk_backend_job_error_code (job,
						   PK_ERROR_ENUM_INTERNAL_ERROR,
						   "failed to open socket: %s",
						   error->message);
			pk_backend_job_finished (job);
			return;
		}

		/* socket has data */
		source = g_socket_create_source (job_data->socket,
						 G_IO_IN | G_IO_ERR | G_IO_HUP | G_IO_NVAL,
						 NULL);
		g_source_set_callback (source,
				       G_SOURCE_FUNC (pk_backend_socket_has_data_cb),
				       job,
				       NULL);
		job_data->socket_listen_id = g_source_attach (source, NULL);

		/* send some data */
		wrote = g_socket_send (job_data->socket, "ping\n", 5, NULL, &error);
		if (wrote != 5) {
			pk_backend_job_error_code (job,
						   PK_ERROR_ENUM_INTERNAL_ERROR,
						   "failed to write, only %i bytes",
						   (gint) wrote);
			pk_backend_job_finished (job);
			return;
		}

		/* FIXME: support allow_untrusted */
		pk_backend_job_require_restart (job,
						PK_RESTART_ENUM_SYSTEM,
						"kernel;2.6.23-0.115.rc3.git1.fc8;i386;;installed");
		pk_backend_job_thread_create (job, pk_backend_update_system_thread, NULL, NULL);
		return;
	}

	/* check if something else locked the "fake-db" */
	if (priv->fake_db_locked) {
		pk_backend_job_error_code (job, PK_ERROR_ENUM_LOCK_REQUIRED, "we require lock");
		pk_backend_job_finished (job);
		return;
	}

	/* we're now locked */
	priv->fake_db_locked = TRUE;
	pk_backend_job_set_locked (job, TRUE);

	priv->package_ids = package_ids;
	job_data->progress_percentage = 0;
	pk_backend_job_set_allow_cancel (job, TRUE);
	pk_backend_job_set_percentage (job, 0);
	pk_backend_job_set_status (job, PK_STATUS_ENUM_DOWNLOAD);

	pk_backend_job_thread_create (job, pk_backend_update_packages_download_thread, NULL, NULL);
}

static void
backend_get_repo_list (PkBackend *backend, PkBackendJob *job, PkBitfield filters)
{
	GHashTableIter iter;
	gpointer key;
	gpointer value;

	pk_backend_job_set_status (job, PK_STATUS_ENUM_QUERY);
	pk_backend_job_repo_detail (job, "fedora", "Fedora - 9", priv->repo_enabled_fedora);
	if (!pk_bitfield_contain (filters, PK_FILTER_ENUM_NOT_DEVELOPMENT)) {
		pk_backend_job_repo_detail (job,
					    "development",
					    "Fedora - Development",
					    priv->repo_enabled_devel);
	}
	pk_backend_job_repo_detail (job,
				    "livna-development",
				    "Livna for Fedora Core 8 - i386 - Development Tree",
				    priv->repo_enabled_livna);
	g_hash_table_iter_init (&iter, priv->added_repos);
	while (g_hash_table_iter_next (&iter, &key, &value)) {
		PkBackendDummyRepo *repo = value;

		pk_backend_job_repo_detail (job, key, repo->name, repo->enabled);
	}
	pk_backend_job_finished (job);
}

static void
backend_repo_enable (PkBackend *backend, PkBackendJob *job, const gchar *rid, gboolean enabled)
{
	PkBackendDummyRepo *repo = g_hash_table_lookup (priv->added_repos, rid);

	pk_backend_job_set_status (job, PK_STATUS_ENUM_REQUEST);

	if (repo != NULL) {
		g_debug ("%s repo: %i", rid, enabled);
		repo->enabled = enabled;
	} else if (g_strcmp0 (rid, "local") == 0) {
		g_debug ("local repo: %i", enabled);
		priv->repo_enabled_local = enabled;
	} else if (g_strcmp0 (rid, "development") == 0) {
		g_debug ("devel repo: %i", enabled);
		priv->repo_enabled_devel = enabled;
	} else if (g_strcmp0 (rid, "fedora") == 0) {
		g_debug ("fedora repo: %i", enabled);
		priv->repo_enabled_fedora = enabled;
	} else if (g_strcmp0 (rid, "livna-development") == 0) {
		g_debug ("livna repo: %i", enabled);
		priv->repo_enabled_livna = enabled;
	} else {
		g_warning ("unknown repo: %s", rid);
	}
	pk_backend_job_finished (job);
}

/**
 * backend_repo_install:
 *
 * Adds a repository as RepoInstall asks for it. Since there is nothing to
 * fetch, a file can say how the first refresh is meant to go: the option
 * `test-refresh` makes it fail for the lack of a network ("network"), or
 * because the metadata does not match the keys ("signature").
 **/
static void
backend_repo_install (PkBackend *backend, PkBackendJob *job, GVariant *params)
{
	g_autoptr(PkBackendRepoSpec) spec = pk_backend_repo_spec_new (params);
	PkBackendDummyRepo *repo;
	GHashTableIter iter;
	gpointer value;
	const gchar *refresh = NULL;

	pk_backend_job_set_status (job, PK_STATUS_ENUM_REQUEST);

	/* nothing is ever replaced */
	if (g_hash_table_contains (priv->added_repos, spec->id) ||
	    g_strcmp0 (spec->id, "fedora") == 0 || g_strcmp0 (spec->id, "development") == 0 ||
	    g_strcmp0 (spec->id, "livna-development") == 0) {
		pk_backend_job_error_code (job,
					   PK_ERROR_ENUM_REPO_ALREADY_EXISTS,
					   "a repository with the ID '%s' exists already",
					   spec->id);
		pk_backend_job_finished (job);
		return;
	}
	g_hash_table_iter_init (&iter, priv->added_repos);
	while (g_hash_table_iter_next (&iter, NULL, &value)) {
		if (g_strcmp0 (((PkBackendDummyRepo *) value)->url, spec->url) != 0)
			continue;
		pk_backend_job_error_code (job,
					   PK_ERROR_ENUM_REPO_ALREADY_EXISTS,
					   "the repository at %s is configured already",
					   spec->url);
		pk_backend_job_finished (job);
		return;
	}

	/* a real backend lets the package manager judge the keys */
	for (guint i = 0; i < spec->keys->len; i++) {
		PkBackendRepoKey *key = g_ptr_array_index (spec->keys, i);

		if (g_strcmp0 (key->kind, "openpgp") == 0)
			continue;
		pk_backend_job_error_code (job,
					   PK_ERROR_ENUM_REPO_FILE_INVALID,
					   "keys of the kind '%s' are not supported",
					   key->kind);
		pk_backend_job_finished (job);
		return;
	}

	pk_backend_job_set_status (job, PK_STATUS_ENUM_REFRESH_CACHE);
	g_variant_lookup (spec->options, "test-refresh", "&s", &refresh);

	/* the metadata was fetched and rejected, so the repository is not kept */
	if (g_strcmp0 (refresh, "signature") == 0) {
		pk_backend_job_error_code (job,
					   PK_ERROR_ENUM_BAD_GPG_SIGNATURE,
					   "the metadata of %s is not signed by a key of the "
					   "repository file",
					   spec->url);
		pk_backend_job_finished (job);
		return;
	}

	repo = g_new0 (PkBackendDummyRepo, 1);
	repo->name = g_strdup (spec->name);
	repo->url = g_strdup (spec->url);
	repo->enabled = TRUE;
	g_hash_table_insert (priv->added_repos, g_strdup (spec->id), repo);

	/* a failure that may go away leaves the repository in place */
	if (g_strcmp0 (refresh, "network") == 0) {
		pk_backend_job_error_code (job,
					   PK_ERROR_ENUM_REPO_INSTALL_REFRESH_FAILED,
					   "the repository was added, but %s could not be reached",
					   spec->url);
	}
	pk_backend_job_finished (job);
}

/**
 * backend_repo_remove:
 *
 * Removes a repository again that was added with RepoInstall.
 **/
static void
backend_repo_remove (PkBackend *backend,
		     PkBackendJob *job,
		     PkBitfield transaction_flags,
		     const gchar *rid)
{
	pk_backend_job_set_status (job, PK_STATUS_ENUM_REQUEST);

	if (!g_hash_table_contains (priv->added_repos, rid)) {
		pk_backend_job_error_code (job,
					   PK_ERROR_ENUM_REPO_NOT_FOUND,
					   "there is no repository '%s' that could be removed",
					   rid);
	} else if (!pk_bitfield_contain (transaction_flags, PK_TRANSACTION_FLAG_ENUM_SIMULATE)) {
		g_hash_table_remove (priv->added_repos, rid);
	}
	pk_backend_job_finished (job);
}

static void
backend_repo_set_data (PkBackend *backend,
		       PkBackendJob *job,
		       const gchar *rid,
		       const gchar *parameter,
		       const gchar *value)
{
	pk_backend_job_set_status (job, PK_STATUS_ENUM_REQUEST);
	g_warning ("REPO '%s' PARAMETER '%s' TO '%s'", rid, parameter, value);

	if (g_strcmp0 (parameter, "use-blocked") == 0)
		priv->use_blocked = atoi (value);
	else if (g_strcmp0 (parameter, "use-eula") == 0)
		priv->use_eula = atoi (value);
	else if (g_strcmp0 (parameter, "use-gpg") == 0)
		priv->use_gpg = atoi (value);
	else if (g_strcmp0 (parameter, "use-trusted") == 0)
		priv->use_trusted = atoi (value);
	else if (g_strcmp0 (parameter, "use-system-upgrade") == 0)
		priv->use_system_upgrade = atoi (value);
	pk_backend_job_finished (job);
}

static gboolean
pk_backend_what_provides_timeout (gpointer data)
{
	PkBackendJob *job = (PkBackendJob *) data;
	PkBackendDummyJobData *job_data = pk_backend_job_get_user_data (job);

	if (job_data->progress_percentage == 100) {
		g_autoptr(GPtrArray) packages = g_ptr_array_new_with_free_func (g_object_unref);

		if (g_strcmp0 (priv->values[0],
			       "gstreamer0.10(decoder-audio/x-wma)(wmaversion=3)") == 0) {
			pk_backend_packages_add (
			    packages,
			    PK_INFO_ENUM_AVAILABLE,
			    "gstreamer-plugins-bad;0.10.3-5.lvn;i386;livna;",
			    "GStreamer streaming media framework \"bad\" plug-ins",
			    PK_SEVERITY_ENUM_NONE);
		} else if (g_strcmp0 (priv->values[0],
				      "gstreamer0.10(decoder-video/x-wma)(wmaversion=3)") == 0) {
			pk_backend_packages_add (
			    packages,
			    PK_INFO_ENUM_AVAILABLE,
			    "gstreamer-plugins-flumpegdemux;0.10.15-5.lvn;i386;livna;",
			    "MPEG demuxer for GStreamer",
			    PK_SEVERITY_ENUM_NONE);
		} else {
			/* pkcon install vips-doc says it's installed cause evince is INSTALLED */
			if (g_strcmp0 (priv->values[0], "vips-doc") != 0) {
				if (!pk_bitfield_contain (priv->filters,
							  PK_FILTER_ENUM_NOT_INSTALLED)) {
					pk_backend_packages_add (
					    packages,
					    PK_INFO_ENUM_INSTALLED,
					    "evince;0.9.3-5.fc8;i386;;installed",
					    "PDF Document viewer",
					    PK_SEVERITY_ENUM_NONE);
				}
				if (!pk_bitfield_contain (priv->filters,
							  PK_FILTER_ENUM_INSTALLED)) {
					pk_backend_packages_add (
					    packages,
					    PK_INFO_ENUM_AVAILABLE,
					    "scribus;1.3.4-1.fc8;i386;fedora;",
					    "Scribus is an desktop open source "
					    "page layout program",
					    PK_SEVERITY_ENUM_NONE);
				}
			}
		}
		pk_backend_job_packages (job, packages);
		pk_backend_job_finished (job);
		return FALSE;
	}
	job_data->progress_percentage += 10;
	pk_backend_job_set_percentage (job, job_data->progress_percentage);
	return TRUE;
}

static void
backend_what_provides (PkBackend *backend, PkBackendJob *job, PkBitfield filters, gchar **values)
{
	PkBackendDummyJobData *job_data = pk_backend_job_get_user_data (job);
	priv->values = values;
	job_data->signal_timeout = g_timeout_add (200, pk_backend_what_provides_timeout, job);
	priv->filters = filters;
	pk_backend_job_set_status (job, PK_STATUS_ENUM_REQUEST);
	pk_backend_job_set_allow_cancel (job, TRUE);
	pk_backend_job_set_percentage (job, 0);
}

static void
backend_get_packages (PkBackend *backend, PkBackendJob *job, PkBitfield filters)
{
	g_autoptr(GPtrArray) packages = g_ptr_array_new_with_free_func (g_object_unref);

	pk_backend_job_set_status (job, PK_STATUS_ENUM_REQUEST);
	pk_backend_packages_add (packages,
				 PK_INFO_ENUM_INSTALLED,
				 "update1;2.19.1-4.fc8;i386;fedora;",
				 "The first update",
				 PK_SEVERITY_ENUM_NONE);
	pk_backend_job_packages (job, packages);
	pk_backend_job_finished (job);
}

static void
backend_download_packages (PkBackend *backend,
			   PkBackendJob *job,
			   gchar **package_ids,
			   const gchar *directory)
{
	gchar *filename;
	g_autoptr(GPtrArray) files = NULL;

	pk_backend_job_set_status (job, PK_STATUS_ENUM_DOWNLOAD);

	/* first package */
	filename = g_build_filename (directory, "powertop-1.8-1.fc8.rpm", NULL);
	g_file_set_contents (filename, "powertop data", -1, NULL);
	pk_backend_job_package_status (job,
				       "powertop;1.8-1.fc8;i386;fedora;",
				       PK_INFO_ENUM_DOWNLOADING);
	files = g_ptr_array_new_with_free_func ((GDestroyNotify) pk_file_free);
	g_ptr_array_add (files, pk_file_new (filename, PK_FILE_KIND_ENUM_REGULAR));
	pk_backend_job_files (job, "powertop;1.8-1.fc8;i386;fedora;", files);
	g_free (filename);

	/* second package */
	filename = g_build_filename (directory, "powertop-common-1.8-1.fc8.rpm", NULL);
	g_file_set_contents (filename, "powertop-common data", -1, NULL);
	pk_backend_job_package_status (job,
				       "powertop-common;1.8-1.fc8;i386;fedora;",
				       PK_INFO_ENUM_DOWNLOADING);
	g_clear_pointer (&files, g_ptr_array_unref);
	files = g_ptr_array_new_with_free_func ((GDestroyNotify) pk_file_free);
	g_ptr_array_add (files, pk_file_new (filename, PK_FILE_KIND_ENUM_REGULAR));
	pk_backend_job_files (job, "powertop-common;1.8-1.fc8;i386;fedora;", files);
	g_free (filename);

	pk_backend_job_finished (job);
}

static gboolean
pk_backend_upgrade_system_timeout (gpointer data)
{
	PkBackendJob *job = (PkBackendJob *) data;
	PkBackendDummyJobData *job_data = pk_backend_job_get_user_data (job);
	PkBitfield transaction_flags;

	transaction_flags = pk_backend_job_get_transaction_flags (job);
	if (pk_bitfield_contain (transaction_flags, PK_TRANSACTION_FLAG_ENUM_SIMULATE)) {
		g_autoptr(GPtrArray) packages = g_ptr_array_new_with_free_func (g_object_unref);

		pk_backend_packages_add (packages,
					 PK_INFO_ENUM_INSTALL,
					 "gtk2;2.11.6-6.fc8;i386;fedora;",
					 "GTK+ Libraries for GIMP",
					 PK_SEVERITY_ENUM_NONE);
		pk_backend_packages_add (packages,
					 PK_INFO_ENUM_REMOVE,
					 "gnome-software;2.18.2.fc24;i386;fedora;",
					 "Software center for GNOME",
					 PK_SEVERITY_ENUM_NONE);
		pk_backend_packages_add (packages,
					 PK_INFO_ENUM_UPDATE,
					 "lib7;7.0.1-6.fc13;i386;fedora;",
					 "C Libraries",
					 PK_SEVERITY_ENUM_NONE);
		pk_backend_job_packages (job, packages);
		pk_backend_job_finished (job);
		return FALSE;
	}

	if (job_data->progress_percentage == 100) {
		pk_backend_job_finished (job);
		return FALSE;
	}
	if (job_data->progress_percentage == 0) {
		pk_backend_job_set_status (job, PK_STATUS_ENUM_DOWNLOAD_UPDATEINFO);
	}
	if (job_data->progress_percentage == 20) {
		pk_backend_job_package_status (job,
					       "kernel;2.6.23-0.115.rc3.git1.fc8;i386;;installed",
					       PK_INFO_ENUM_DOWNLOADING);
	}
	if (job_data->progress_percentage == 30) {
		pk_backend_job_package_status (job,
					       "gtkhtml2;2.19.1-4.fc8;i386;fedora;",
					       PK_INFO_ENUM_DOWNLOADING);
	}
	if (job_data->progress_percentage == 40) {
		pk_backend_job_set_allow_cancel (job, FALSE);
		pk_backend_job_package_status (job,
					       "powertop;1.8-1.fc8;i386;fedora;",
					       PK_INFO_ENUM_DOWNLOADING);
	}
	if (job_data->progress_percentage == 60) {
		pk_backend_job_set_allow_cancel (job, TRUE);
		pk_backend_job_package_status (job,
					       "kernel;2.6.23-0.115.rc3.git1.fc8;i386;;installed",
					       PK_INFO_ENUM_DOWNLOADING);
	}
	if (job_data->progress_percentage == 80) {
		pk_backend_job_package_status (job,
					       "powertop;1.8-1.fc8;i386;fedora;",
					       PK_INFO_ENUM_DOWNLOADING);
	}
	job_data->progress_percentage += 1;
	pk_backend_job_set_percentage (job, job_data->progress_percentage);
	return TRUE;
}

static void
backend_upgrade_system (PkBackend *backend,
			PkBackendJob *job,
			PkBitfield transaction_flags,
			const gchar *upgrade_id)
{
	PkBackendDummyJobData *job_data = pk_backend_job_get_user_data (job);
	pk_backend_job_set_status (job, PK_STATUS_ENUM_DOWNLOAD);
	pk_backend_job_set_allow_cancel (job, TRUE);
	job_data->signal_timeout = g_timeout_add (100, pk_backend_upgrade_system_timeout, job);
}

static void
backend_repair_system (PkBackend *backend, PkBackendJob *job, PkBitfield transaction_flags)
{
	pk_backend_job_finished (job);
}

void
pk_backend_run_job (PkBackend *backend, PkBackendJob *job)
{
	PkBackendDummyJobData *job_data = pk_backend_job_get_user_data (job);
	GVariant *params = pk_backend_job_get_parameters (job);
	PkRoleEnum role = pk_backend_job_get_role (job);

	switch (role) {
	case PK_ROLE_ENUM_GET_DEPENDENCIES: {
		PkBitfield filters;
		g_autofree gchar **package_ids = NULL;
		gboolean recursive;

		g_variant_get (params, "(t^a&sb)", &filters, &package_ids, &recursive);
		backend_get_dependencies (backend, job, filters, package_ids, recursive);
		break;
	}
	case PK_ROLE_ENUM_GET_DETAILS_LOCAL:
		backend_get_details_local (backend, job);
		break;
	case PK_ROLE_ENUM_GET_FILES_LOCAL:
		backend_get_files_local (backend, job);
		break;
	case PK_ROLE_ENUM_GET_DETAILS: {
		g_autofree gchar **package_ids = NULL;

		g_variant_get (params, "(^a&s)", &package_ids);
		backend_get_details (backend, job, package_ids);
		break;
	}
	case PK_ROLE_ENUM_GET_SYSTEM_UPGRADES:
		backend_get_system_upgrades (backend, job);
		break;
	case PK_ROLE_ENUM_GET_FILES: {
		g_autofree gchar **package_ids = NULL;

		g_variant_get (params, "(^a&s)", &package_ids);
		backend_get_files (backend, job, package_ids);
		break;
	}
	case PK_ROLE_ENUM_GET_DEPENDENTS: {
		PkBitfield filters;
		g_autofree gchar **package_ids = NULL;
		gboolean recursive;

		g_variant_get (params, "(t^a&sb)", &filters, &package_ids, &recursive);
		backend_get_dependents (backend, job, filters, package_ids, recursive);
		break;
	}
	case PK_ROLE_ENUM_GET_UPDATE_DETAIL:
		g_variant_get (params, "(^a&s)", &job_data->package_ids);
		backend_get_update_detail (backend, job, job_data->package_ids);
		break;
	case PK_ROLE_ENUM_GET_UPDATES: {
		PkBitfield filters;

		g_variant_get (params, "(t)", &filters);
		backend_get_updates (backend, job, filters);
		break;
	}
	case PK_ROLE_ENUM_INSTALL_PACKAGES: {
		PkBitfield transaction_flags;
		g_autofree gchar **package_ids = NULL;

		g_variant_get (params, "(t^a&s)", &transaction_flags, &package_ids);
		backend_install_packages (backend, job, transaction_flags, package_ids);
		break;
	}
	case PK_ROLE_ENUM_TRUST_SIGNING_KEY: {
		const gchar *key_id;

		g_variant_get (params, "(&sm&s)", &key_id, NULL);
		backend_trust_signing_key (backend, job, key_id);
		break;
	}
	case PK_ROLE_ENUM_INSTALL_FILES: {
		PkBitfield transaction_flags;
		g_variant_get (params, "(t*)", &transaction_flags, NULL);
		backend_install_files (backend, job, transaction_flags);
		break;
	}
	case PK_ROLE_ENUM_REFRESH_CACHE: {
		gboolean force;

		g_variant_get (params, "(b)", &force);
		backend_refresh_cache (backend, job, force);
		break;
	}
	case PK_ROLE_ENUM_RESOLVE: {
		PkBitfield filters;
		g_autofree gchar **packages = NULL;

		g_variant_get (params, "(t^a&s)", &filters, &packages);
		backend_resolve (backend, job, filters, packages);
		break;
	}
	case PK_ROLE_ENUM_REMOVE_PACKAGES: {
		PkBitfield transaction_flags;
		g_autofree gchar **package_ids = NULL;

		g_variant_get (params, "(t^a&s)", &transaction_flags, &package_ids);
		backend_remove_packages (backend, job, transaction_flags, package_ids);
		break;
	}
	case PK_ROLE_ENUM_SEARCH_DETAILS: {
		PkBitfield filters;
		g_autofree gchar **values = NULL;

		g_variant_get (params, "(t^a&s)", &filters, &values);
		backend_search_details (backend, job, filters, values);
		break;
	}
	case PK_ROLE_ENUM_SEARCH_FILE: {
		PkBitfield filters;
		g_autofree gchar **values = NULL;

		g_variant_get (params, "(t^a&s)", &filters, &values);
		backend_search_files (backend, job, filters, values);
		break;
	}
	case PK_ROLE_ENUM_SEARCH_GROUP: {
		PkBitfield filters;
		g_autofree gchar **values = NULL;

		g_variant_get (params, "(t^a&s)", &filters, &values);
		backend_search_groups (backend, job, filters, values);
		break;
	}
	case PK_ROLE_ENUM_SEARCH_NAME: {
		PkBitfield filters;
		g_autofree gchar **values = NULL;

		g_variant_get (params, "(t^a&s)", &filters, &values);
		backend_search_names (backend, job, filters, values);
		break;
	}
	case PK_ROLE_ENUM_UPDATE_PACKAGES: {
		PkBitfield transaction_flags;

		g_variant_get (params, "(t^a&s)", &transaction_flags, &job_data->package_ids);
		backend_update_packages (backend, job, transaction_flags, job_data->package_ids);
		break;
	}
	case PK_ROLE_ENUM_GET_REPO_LIST: {
		PkBitfield filters;

		g_variant_get (params, "(t)", &filters);
		backend_get_repo_list (backend, job, filters);
		break;
	}
	case PK_ROLE_ENUM_REPO_ENABLE: {
		const gchar *rid;
		gboolean enabled;

		g_variant_get (params, "(&sb)", &rid, &enabled);
		backend_repo_enable (backend, job, rid, enabled);
		break;
	}
	case PK_ROLE_ENUM_REPO_SET_DATA: {
		const gchar *rid;
		const gchar *parameter;
		const gchar *value;

		g_variant_get (params, "(&s&s&s)", &rid, &parameter, &value);
		backend_repo_set_data (backend, job, rid, parameter, value);
		break;
	}
	case PK_ROLE_ENUM_REPO_INSTALL:
		backend_repo_install (backend, job, params);
		break;
	case PK_ROLE_ENUM_REPO_REMOVE: {
		PkBitfield transaction_flags;
		const gchar *rid;
		gboolean autoremove;

		g_variant_get (params, "(t&sb)", &transaction_flags, &rid, &autoremove);
		backend_repo_remove (backend, job, transaction_flags, rid);
		break;
	}
	case PK_ROLE_ENUM_WHAT_PROVIDES: {
		PkBitfield filters;

		g_variant_get (params, "(t^a&s)", &filters, &job_data->values);
		backend_what_provides (backend, job, filters, job_data->values);
		break;
	}
	case PK_ROLE_ENUM_GET_PACKAGES: {
		PkBitfield filters;

		g_variant_get (params, "(t)", &filters);
		backend_get_packages (backend, job, filters);
		break;
	}
	case PK_ROLE_ENUM_DOWNLOAD_PACKAGES: {
		g_autofree gchar **package_ids = NULL;
		const gchar *directory;

		g_variant_get (params, "(^a&s&s)", &package_ids, &directory);
		backend_download_packages (backend, job, package_ids, directory);
		break;
	}
	case PK_ROLE_ENUM_UPGRADE_SYSTEM: {
		PkBitfield transaction_flags;
		const gchar *upgrade_id;

		g_variant_get (params, "(t&s)", &transaction_flags, &upgrade_id);
		backend_upgrade_system (backend, job, transaction_flags, upgrade_id);
		break;
	}
	case PK_ROLE_ENUM_REPAIR_SYSTEM: {
		PkBitfield transaction_flags;

		g_variant_get (params, "(t)", &transaction_flags);
		backend_repair_system (backend, job, transaction_flags);
		break;
	}
	default:
		pk_backend_job_error_code (job,
					   PK_ERROR_ENUM_NOT_SUPPORTED,
					   "role %s is not supported",
					   pk_role_enum_to_string (role));
		pk_backend_job_finished (job);
		break;
	}
}

PkBitfield
pk_backend_get_transaction_flags (PkBackend *backend)
{
	/* we never install anything, so nothing to do for the last two */
	return PK_BACKEND_TRANSACTION_FLAGS_COMMON |
	       pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_ONLY_DOWNLOAD) |
	       pk_bitfield_value (PK_TRANSACTION_FLAG_ENUM_SCHEDULE_OFFLINE);
}

PkBitfield
pk_backend_get_roles (PkBackend *backend)
{
	return pk_bitfield_from_enums (PK_ROLE_ENUM_CANCEL,
				       PK_ROLE_ENUM_GET_DEPENDENCIES,
				       PK_ROLE_ENUM_GET_DETAILS_LOCAL,
				       PK_ROLE_ENUM_GET_FILES_LOCAL,
				       PK_ROLE_ENUM_GET_DETAILS,
				       PK_ROLE_ENUM_GET_SYSTEM_UPGRADES,
				       PK_ROLE_ENUM_GET_FILES,
				       PK_ROLE_ENUM_GET_DEPENDENTS,
				       PK_ROLE_ENUM_GET_UPDATE_DETAIL,
				       PK_ROLE_ENUM_GET_UPDATES,
				       PK_ROLE_ENUM_INSTALL_PACKAGES,
				       PK_ROLE_ENUM_TRUST_SIGNING_KEY,
				       PK_ROLE_ENUM_INSTALL_FILES,
				       PK_ROLE_ENUM_REFRESH_CACHE,
				       PK_ROLE_ENUM_RESOLVE,
				       PK_ROLE_ENUM_REMOVE_PACKAGES,
				       PK_ROLE_ENUM_SEARCH_DETAILS,
				       PK_ROLE_ENUM_SEARCH_FILE,
				       PK_ROLE_ENUM_SEARCH_GROUP,
				       PK_ROLE_ENUM_SEARCH_NAME,
				       PK_ROLE_ENUM_UPDATE_PACKAGES,
				       PK_ROLE_ENUM_GET_REPO_LIST,
				       PK_ROLE_ENUM_REPO_ENABLE,
				       PK_ROLE_ENUM_REPO_SET_DATA,
				       PK_ROLE_ENUM_REPO_INSTALL,
				       PK_ROLE_ENUM_REPO_REMOVE,
				       PK_ROLE_ENUM_WHAT_PROVIDES,
				       PK_ROLE_ENUM_GET_PACKAGES,
				       PK_ROLE_ENUM_DOWNLOAD_PACKAGES,
				       PK_ROLE_ENUM_UPGRADE_SYSTEM,
				       PK_ROLE_ENUM_REPAIR_SYSTEM,
				       -1);
}

void
pk_backend_start_job (PkBackend *backend, PkBackendJob *job)
{
	PkBackendDummyJobData *job_data;

	/* create private state for this job */
	job_data = g_new0 (PkBackendDummyJobData, 1);
	job_data->progress_percentage = 0;
	job_data->cancellable = g_cancellable_new ();

	/* you can use pk_backend_job_error_code() here too */
	pk_backend_job_set_user_data (job, job_data);
}

void
pk_backend_stop_job (PkBackend *backend, PkBackendJob *job)
{
	PkBackendDummyJobData *job_data = pk_backend_job_get_user_data (job);

	/* you *cannot* use pk_backend_job_error_code() here,
	 * unless pk_backend_get_is_error_set() returns FALSE, and
	 * even then it's probably just best to clean up silently */

	/* you cannot do pk_backend_job_finished() here as well as this is
	 * needed to fire the job_stop() vfunc */
	g_object_unref (job_data->cancellable);

	/* destroy state for this job */
	g_free (job_data->package_ids);
	g_free (job_data->values);
	g_free (job_data);
}

gboolean
pk_backend_supports_parallelization (PkBackend *backend)
{
	return TRUE;
}

gboolean
pk_backend_supports_frontend_socket (PkBackend *backend)
{
	return TRUE;
}

const gchar *
pk_backend_get_description (PkBackend *backend)
{
	return "Dummy";
}

const gchar *
pk_backend_get_author (PkBackend *backend)
{
	return "Richard Hughes <richard@hughsie.com>";
}
