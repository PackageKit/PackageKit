/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 *
 * Copyright (C) 2012-2021 Richard Hughes <richard@hughsie.com>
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

#include <config.h>

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <gio/gunixinputstream.h>
#include <gio/gunixoutputstream.h>
#include <glib.h>
#include <glib/gprintf.h>
#include <glib/gstdio.h>

#include <pk-results.h>

#include "pk-backend.h"
#include "pk-backend-job.h"
#include "pk-shared.h"

/**
 * PK_BACKEND_FINISHED_ERROR_TIMEOUT:
 *
 * The time in ms the backend has to call Finished() after ErrorCode()
 * If backends do not do this, they will be Finished() manually,
 * and a Message() will be sent to warn the developer
 */
#define PK_BACKEND_FINISHED_ERROR_TIMEOUT 2000 /* ms */

/**
 * PK_BACKEND_FINISHED_TIMEOUT_GRACE:
 *
 * The time in ms the backend waits after receiving Finished() before
 * propagating the signal to the other components.
 * This delay is required as some threads may take some time to cancel or a
 * spawned executable to disappear of the system bus.
 */
#define PK_BACKEND_FINISHED_TIMEOUT_GRACE 10 /* ms */

/**
 * PK_BACKEND_CANCEL_ACTION_TIMEOUT:
 *
 * The time in ms we cancel the transaction ourselves if the backend is ignoring
 * us. This means the backend will still be running, but results will not be
 * sent over the dbus interface.
 */
#define PK_BACKEND_CANCEL_ACTION_TIMEOUT 2000 /* ms */

typedef struct
{
	gboolean enabled;
	PkBackendJobVFunc vfunc;
	gpointer user_data;
} PkBackendJobVFuncItem;

struct _PkBackendJob
{
	GObject parent;

	gboolean finished;
	gboolean has_sent_package;
	gboolean set_error;
	gboolean set_eula;
	gboolean set_signature;
	gchar *cmdline;
	gchar *frontend_socket;
	GUnixFDList *file_fds;
	gchar **file_mime_types;
	gchar *staging_root;
	gchar *staging_dir;
	struct _PkBackendJobFile *files;
	gchar *locale;
	gchar *no_proxy;
	gchar *pac;
	gchar *proxy_ftp;
	gchar *proxy_http;
	gchar *proxy_https;
	gchar *proxy_socks;
	gpointer user_data;
	guint64 download_size_remaining;
	guint cache_age;
	guint download_files;
	guint percentage;
	guint64 speed;
	guint uid;
	GVariant *params;
	GCancellable *cancellable;
	PkBackend *backend;
	PkBackendJobVFuncItem vfunc_items[PK_BACKEND_SIGNAL_LAST];
	PkBitfield transaction_flags;
	GKeyFile *conf;
	PkExitEnum exit;
	gboolean allow_cancel;
	gboolean background;
	gboolean interactive;
	gboolean locked;
	GHashTable *emitted;
	PkRoleEnum role;
	PkStatusEnum status;
	GTimer *timer;
	gboolean started;
};

G_DEFINE_TYPE (PkBackendJob, pk_backend_job, G_TYPE_OBJECT)

void
pk_backend_job_disconnect_vfuncs (PkBackendJob *job)
{
	guint i;
	PkBackendJobVFuncItem *item;

	g_return_if_fail (PK_IS_BACKEND_JOB (job));

	/* reset the vfuncs */
	for (i = 0; i < PK_BACKEND_SIGNAL_LAST; i++) {
		item = &job->vfunc_items[i];
		item->enabled = FALSE;
		item->vfunc = NULL;
		item->user_data = NULL;
	}
}

/**
 * pk_backend_job_reset:
 *
 * Forgets what the stopped job did while it ran, so it can run once more.
 * Its parameters and hints are kept.
 **/
void
pk_backend_job_reset (PkBackendJob *job)
{
	g_return_if_fail (PK_IS_BACKEND_JOB (job));
	g_return_if_fail (!job->started);

	job->finished = FALSE;
	job->has_sent_package = FALSE;
	job->set_error = FALSE;
	job->set_eula = FALSE;
	job->set_signature = FALSE;
	job->download_size_remaining = 0;
	job->download_files = 0;
	job->percentage = 0;
	job->speed = 0;
	job->exit = PK_EXIT_ENUM_UNKNOWN;
	job->allow_cancel = TRUE;
	job->locked = FALSE;
	job->status = PK_STATUS_ENUM_UNKNOWN;
	g_hash_table_remove_all (job->emitted);
}

gboolean
pk_backend_job_get_vfunc_enabled (PkBackendJob *job, PkBackendJobSignal signal_kind)
{
	PkBackendJobVFuncItem *item;

	g_return_val_if_fail (PK_IS_BACKEND_JOB (job), FALSE);

	item = &job->vfunc_items[signal_kind];
	if (!item->enabled)
		return FALSE;
	if (item->vfunc == NULL)
		return FALSE;
	return TRUE;
}

/**
 * pk_backend_job_get_cancellable:
 *
 * Return value: (transfer none): a #GCancellable
 **/
GCancellable *
pk_backend_job_get_cancellable (PkBackendJob *job)
{
	g_return_val_if_fail (PK_IS_BACKEND_JOB (job), NULL);

	return job->cancellable;
}

/**
 * pk_backend_job_is_cancelled:
 *
 * Return value: (transfer none): a #GCancellable
 **/
gboolean
pk_backend_job_is_cancelled (PkBackendJob *job)
{
	g_return_val_if_fail (PK_IS_BACKEND_JOB (job), FALSE);

	return g_cancellable_is_cancelled (job->cancellable);
}

/**
 * pk_backend_job_get_backend:
 *
 * Return value: (transfer none): Associated PkBackend instance
 **/
gpointer
pk_backend_job_get_backend (PkBackendJob *job)
{
	g_return_val_if_fail (PK_IS_BACKEND_JOB (job), NULL);

	return job->backend;
}

void
pk_backend_job_set_backend (PkBackendJob *job, gpointer backend)
{
	g_return_if_fail (PK_IS_BACKEND_JOB (job));

	job->backend = backend;
}

/**
 * pk_backend_job_get_user_data:
 *
 * Return value: (transfer none): Job user data
 **/
gpointer
pk_backend_job_get_user_data (PkBackendJob *job)
{
	g_return_val_if_fail (PK_IS_BACKEND_JOB (job), NULL);

	return job->user_data;
}

PkBitfield
pk_backend_job_get_transaction_flags (PkBackendJob *job)
{
	g_return_val_if_fail (PK_IS_BACKEND_JOB (job), 0);

	return job->transaction_flags;
}

void
pk_backend_job_set_transaction_flags (PkBackendJob *job, PkBitfield transaction_flags)
{
	g_return_if_fail (PK_IS_BACKEND_JOB (job));

	job->transaction_flags = transaction_flags;
}

void
pk_backend_job_set_proxy (PkBackendJob *job,
			  const gchar *proxy_http,
			  const gchar *proxy_https,
			  const gchar *proxy_ftp,
			  const gchar *proxy_socks,
			  const gchar *no_proxy,
			  const gchar *pac)
{
	g_return_if_fail (PK_IS_BACKEND_JOB (job));

	g_free (job->proxy_http);
	job->proxy_http = g_strdup (proxy_http);

	g_free (job->proxy_https);
	job->proxy_https = g_strdup (proxy_https);

	g_free (job->proxy_ftp);
	job->proxy_ftp = g_strdup (proxy_ftp);

	g_free (job->proxy_socks);
	job->proxy_socks = g_strdup (proxy_socks);

	g_free (job->no_proxy);
	job->no_proxy = g_strdup (no_proxy);

	g_free (job->pac);
	job->pac = g_strdup (pac);
}

/**
 * pk_backend_job_get_proxy_http:
 *
 * Return value: proxy string in the form username:password@server:port
 **/
const gchar *
pk_backend_job_get_proxy_http (PkBackendJob *job)
{
	g_return_val_if_fail (PK_IS_BACKEND_JOB (job), NULL);

	return job->proxy_http;
}

/**
 * pk_backend_job_get_proxy_https:
 *
 * Return value: proxy string in the form username:password@server:port
 **/
const gchar *
pk_backend_job_get_proxy_https (PkBackendJob *job)
{
	g_return_val_if_fail (PK_IS_BACKEND_JOB (job), NULL);

	return job->proxy_https;
}

/**
 * pk_backend_job_get_proxy_ftp:
 *
 * Return value: proxy string in the form username:password@server:port
 **/
const gchar *
pk_backend_job_get_proxy_ftp (PkBackendJob *job)
{
	g_return_val_if_fail (PK_IS_BACKEND_JOB (job), NULL);

	return job->proxy_ftp;
}

/**
 * pk_backend_job_get_proxy_socks:
 *
 * Return value: proxy string in the form username:password@server:port
 **/
const gchar *
pk_backend_job_get_proxy_socks (PkBackendJob *job)
{
	g_return_val_if_fail (PK_IS_BACKEND_JOB (job), NULL);

	return job->proxy_socks;
}

/**
 * pk_backend_job_get_no_proxy:
 *
 * Return value: comma separated value of proxy exclude string
 **/
const gchar *
pk_backend_job_get_no_proxy (PkBackendJob *job)
{
	g_return_val_if_fail (PK_IS_BACKEND_JOB (job), NULL);
	return job->no_proxy;
}

/**
 * pk_backend_job_get_pac:
 *
 * Return value: proxy PAC filename
 **/
const gchar *
pk_backend_job_get_pac (PkBackendJob *job)
{
	g_return_val_if_fail (PK_IS_BACKEND_JOB (job), NULL);
	return job->pac;
}

void
pk_backend_job_set_cmdline (PkBackendJob *job, const gchar *cmdline)
{
	g_return_if_fail (PK_IS_BACKEND_JOB (job));

	g_free (job->cmdline);
	job->cmdline = g_strdup (cmdline);
	g_debug ("install cmdline now %s", job->cmdline);
}

const gchar *
pk_backend_job_get_cmdline (PkBackendJob *job)
{
	g_return_val_if_fail (PK_IS_BACKEND_JOB (job), NULL);
	return job->cmdline;
}

void
pk_backend_job_set_uid (PkBackendJob *job, guint uid)
{
	g_return_if_fail (PK_IS_BACKEND_JOB (job));

	if (job->uid == uid)
		return;

	job->uid = uid;
	g_debug ("install uid now %i", job->uid);
}

guint
pk_backend_job_get_uid (PkBackendJob *job)
{
	g_return_val_if_fail (PK_IS_BACKEND_JOB (job), FALSE);

	return job->uid;
}

/**
 * pk_backend_job_get_locale:
 *
 * Return value: session locale, e.g. en_GB
 **/
const gchar *
pk_backend_job_get_locale (PkBackendJob *job)
{
	g_return_val_if_fail (PK_IS_BACKEND_JOB (job), NULL);

	return job->locale;
}

void
pk_backend_job_set_locale (PkBackendJob *job, const gchar *code)
{
	g_return_if_fail (PK_IS_BACKEND_JOB (job));
	g_return_if_fail (code != NULL);

	if (g_strcmp0 (job->locale, code) == 0)
		return;

	g_debug ("locale changed to %s", code);
	g_free (job->locale);
	job->locale = g_strdup (code);
}

GVariant *
pk_backend_job_get_parameters (PkBackendJob *job)
{
	g_return_val_if_fail (PK_IS_BACKEND_JOB (job), NULL);

	return job->params;
}

void
pk_backend_job_set_parameters (PkBackendJob *job, GVariant *params)
{
	g_return_if_fail (PK_IS_BACKEND_JOB (job));
	g_return_if_fail (params != NULL);

	job->params = g_variant_ref_sink (params);
}

/**
 * pk_backend_job_get_frontend_socket:
 *
 * Return value: session frontend_socket, e.g. /tmp/socket.345
 **/
const gchar *
pk_backend_job_get_frontend_socket (PkBackendJob *job)
{
	g_return_val_if_fail (PK_IS_BACKEND_JOB (job), NULL);

	return job->frontend_socket;
}

void
pk_backend_job_set_frontend_socket (PkBackendJob *job, const gchar *frontend_socket)
{
	g_return_if_fail (PK_IS_BACKEND_JOB (job));

	if (g_strcmp0 (job->frontend_socket, frontend_socket) == 0)
		return;

	g_debug ("frontend_socket changed to %s", frontend_socket);
	g_free (job->frontend_socket);
	job->frontend_socket = g_strdup (frontend_socket);
}

/**
 * pk_backend_job_get_cache_age:
 *
 * Gets the maximum cache age in seconds.
 *
 * Return value: the cache age in seconds, or 0 for unset or %G_MAXUINT for 'infinity'
 **/
guint
pk_backend_job_get_cache_age (PkBackendJob *job)
{
	g_return_val_if_fail (PK_IS_BACKEND_JOB (job), 0);

	return job->cache_age;
}

struct _PkBackendJobFile
{
	gchar *path;
	gint fd;
};
typedef struct _PkBackendJobFile PkBackendJobFile;

/**
 * pk_backend_job_set_file_fds:
 * @fds: a read-only fd for each file the job works on, as sent by the client
 *
 * The daemon hands the files of an InstallFiles, GetDetailsLocal or
 * GetFilesLocal job to the backend this way. The backend asks for them with
 * pk_backend_job_get_file_fd() or pk_backend_job_get_file_path().
 **/
void
pk_backend_job_set_file_fds (PkBackendJob *job, GUnixFDList *fds)
{
	gint n_fds;
	g_autofree gchar *cache_dir = NULL;

	g_return_if_fail (PK_IS_BACKEND_JOB (job));
	g_return_if_fail (PK_IS_BACKEND (job->backend));
	g_return_if_fail (G_IS_UNIX_FD_LIST (fds));
	g_return_if_fail (job->file_fds == NULL);

	if (job->file_mime_types != NULL)
		g_clear_pointer (&job->file_mime_types, g_strfreev);
	if (job->staging_root != NULL)
		g_clear_pointer (&job->staging_root, g_free);
	if (job->files != NULL)
		g_clear_pointer (&job->files, g_free);

	job->file_fds = g_object_ref (fds);
	job->file_mime_types = pk_backend_get_mime_types (job->backend);
	cache_dir = pk_util_get_cache_dir (job->conf);
	job->staging_root = g_build_filename (cache_dir, "staging", NULL);
	n_fds = g_unix_fd_list_get_length (fds);
	job->files = g_new0 (PkBackendJobFile, n_fds + 1);
	for (gint i = 0; i < n_fds; i++)
		job->files[i].fd = -1;
}

/*
 * pk_backend_job_file_open:
 *
 * Look up the client's fd behind @handle. Only regular files are accepted.
 */
static gboolean
pk_backend_job_file_open (PkBackendJob *job, gint32 handle, gint *fd, GError **error)
{
	struct stat st;
	const gint *fds;
	gint n_fds = 0;

	if (job->file_fds != NULL)
		fds = g_unix_fd_list_peek_fds (job->file_fds, &n_fds);
	if (handle < 0 || handle >= n_fds) {
		g_set_error (error,
			     G_IO_ERROR,
			     G_IO_ERROR_NOT_FOUND,
			     "the job has no file with handle %d",
			     handle);
		return FALSE;
	}
	if (fstat (fds[handle], &st) != 0 || !S_ISREG (st.st_mode)) {
		g_set_error (error,
			     G_IO_ERROR,
			     G_IO_ERROR_NOT_REGULAR_FILE,
			     "file %d is not a regular file",
			     handle);
		return FALSE;
	}

	*fd = fds[handle];
	return TRUE;
}

/*
 * pk_backend_job_file_check_type:
 *
 * Sniff the content type of @fd and reject what the backend does not accept.
 * This is a filter on what the backend is handed, not a guarantee: the
 * backend has to cope with a malformed file either way.
 */
static gboolean
pk_backend_job_file_check_type (PkBackendJob *job, gint fd, const gchar *name, GError **error)
{
	guchar buf[4096];
	gssize len;
	g_autofree gchar *content_type = NULL;

	len = pread (fd, buf, sizeof (buf), 0);
	if (len < 0) {
		g_set_error (error,
			     G_IO_ERROR,
			     g_io_error_from_errno (errno),
			     "cannot read %s: %s",
			     name,
			     g_strerror (errno));
		return FALSE;
	}
	content_type = g_content_type_guess (name, buf, len, NULL);
	if (job->file_mime_types == NULL ||
	    !g_strv_contains ((const gchar *const *) job->file_mime_types, content_type)) {
		g_set_error (error,
			     G_IO_ERROR,
			     G_IO_ERROR_INVALID_DATA,
			     "%s: unsupported content type %s",
			     name,
			     content_type);
		return FALSE;
	}

	return TRUE;
}

/*
 * pk_backend_job_stage_file:
 *
 * Copy the client's fd behind @handle into a directory only root can reach
 * and check the copy is a package file the backend accepts. The check runs
 * on the copy, right before the backend reads it, so the backend reads
 * exactly the bytes that were checked. Reading the client's fd can block
 * for as long as the client likes, so this must not run on the main loop.
 */
static PkBackendJobFile *
pk_backend_job_stage_file (PkBackendJob *job, gint32 handle, GError **error)
{
	PkBackendJobFile *file;
	gint fd;
	gint out_fd;
	g_autofree gchar *name = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *path = NULL;
	g_autoptr(GInputStream) in = NULL;
	g_autoptr(GOutputStream) out = NULL;

	if (!pk_backend_job_file_open (job, handle, &fd, error))
		return NULL;
	file = &job->files[handle];
	if (file->path != NULL)
		return file;

	/* one private directory per job */
	if (job->staging_dir == NULL) {
		struct stat st;
		g_autofree gchar *template = g_build_filename (job->staging_root,
							       "job-XXXXXX",
							       NULL);

		/* the staging root must be ours and private */
		if (g_mkdir_with_parents (job->staging_root, 0700) != 0 ||
		    g_lstat (job->staging_root, &st) != 0) {
			g_set_error (error,
				     G_IO_ERROR,
				     g_io_error_from_errno (errno),
				     "cannot create %s: %s",
				     job->staging_root,
				     g_strerror (errno));
			return NULL;
		}
		if (!S_ISDIR (st.st_mode) || st.st_uid != geteuid () ||
		    (st.st_mode & (S_IWGRP | S_IWOTH)) != 0) {
			g_set_error (error,
				     G_IO_ERROR,
				     G_IO_ERROR_PERMISSION_DENIED,
				     "%s is not a private directory of ours",
				     job->staging_root);
			return NULL;
		}
		if (g_mkdtemp_full (template, 0700) == NULL) {
			g_set_error (error,
				     G_IO_ERROR,
				     g_io_error_from_errno (errno),
				     "cannot create %s: %s",
				     template,
				     g_strerror (errno));
			return NULL;
		}

		job->staging_dir = g_steal_pointer (&template);
	}

	/* keep the original basename: some package managers key off the suffix */
	name = pk_fd_get_basename (fd);
	dir = g_strdup_printf ("%s/%d", job->staging_dir, handle);
	path = g_build_filename (dir, name, NULL);
	if (g_mkdir (dir, 0700) != 0 ||
	    (out_fd = open (path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600)) < 0) {
		g_set_error (error,
			     G_IO_ERROR,
			     g_io_error_from_errno (errno),
			     "cannot create %s: %s",
			     path,
			     g_strerror (errno));
		return NULL;
	}

	/* copy file */
	in = g_unix_input_stream_new (fd, FALSE);
	out = g_unix_output_stream_new (out_fd, TRUE);
	if (lseek (fd, 0, SEEK_SET) < 0 ||
	    g_output_stream_splice (out, in, G_OUTPUT_STREAM_SPLICE_CLOSE_TARGET, NULL, error) <
		0) {
		g_prefix_error (error, "cannot copy %s: ", name);
		return NULL;
	}

	/* now the backend reads the checked copy, not the client's fd */
	file->fd = open (path, O_RDONLY | O_CLOEXEC);
	if (file->fd < 0) {
		g_set_error (error,
			     G_IO_ERROR,
			     g_io_error_from_errno (errno),
			     "cannot open %s: %s",
			     path,
			     g_strerror (errno));
		return NULL;
	}
	if (!pk_backend_job_file_check_type (job, file->fd, name, error))
		return NULL;

	file->path = g_steal_pointer (&path);
	return file;
}

/**
 * pk_backend_job_stage_files:
 *
 * Copy and check every file of the job, so that later calls to
 * pk_backend_job_get_file_path() cannot block. Meant for callers that have
 * to build the request on the main loop, like the spawn backend.
 *
 * Return value: %TRUE if every file is a package file the backend accepts
 **/
gboolean
pk_backend_job_stage_files (PkBackendJob *job, GError **error)
{
	gint n_fds = 0;

	g_return_val_if_fail (PK_IS_BACKEND_JOB (job), FALSE);

	if (job->file_fds != NULL)
		n_fds = g_unix_fd_list_get_length (job->file_fds);
	for (gint i = 0; i < n_fds; i++) {
		if (pk_backend_job_stage_file (job, i, error) == NULL)
			return FALSE;
	}

	return TRUE;
}

/**
 * pk_backend_job_get_file_fd:
 * @handle: an entry of the `ah` array in the job parameters
 *
 * The client's own fd, rewound to the start, after a check that it is a
 * regular file of a content type the backend accepts.
 *
 * Return value: a read-only fd owned by the job, or -1 with @error set
 **/
gint
pk_backend_job_get_file_fd (PkBackendJob *job, gint32 handle, GError **error)
{
	gint fd;
	g_autofree gchar *name = NULL;

	g_return_val_if_fail (PK_IS_BACKEND_JOB (job), -1);

	if (!pk_backend_job_file_open (job, handle, &fd, error))
		return -1;
	name = pk_fd_get_basename (fd);
	if (!pk_backend_job_file_check_type (job, fd, name, error))
		return -1;
	if (lseek (fd, 0, SEEK_SET) < 0) {
		g_set_error (error,
			     G_IO_ERROR,
			     g_io_error_from_errno (errno),
			     "cannot rewind %s: %s",
			     name,
			     g_strerror (errno));
		return -1;
	}

	return fd;
}

/**
 * pk_backend_job_get_file_path:
 * @handle: an entry of the `ah` array in the job parameters
 *
 * The path of a private copy of the file behind @handle, for backends that
 * cannot work on an fd. The copy is checked to be of a content type the
 * backend accepts, and cannot be changed by the client afterwards. It
 * belongs to the daemon and goes away with the job.
 *
 * Return value: a path owned by the job, or %NULL with @error set
 **/
const gchar *
pk_backend_job_get_file_path (PkBackendJob *job, gint32 handle, GError **error)
{
	PkBackendJobFile *file;

	g_return_val_if_fail (PK_IS_BACKEND_JOB (job), NULL);

	file = pk_backend_job_stage_file (job, handle, error);
	return file != NULL ? file->path : NULL;
}

/**
 * pk_backend_job_get_file_paths:
 * @handles: the `ah` array from the job parameters
 *
 * Return value: (transfer full): the path of every file in @handles, or
 * %NULL with @error set
 **/
gchar **
pk_backend_job_get_file_paths (PkBackendJob *job, GVariant *handles, GError **error)
{
	const gint32 *h;
	gsize n = 0;
	g_auto(GStrv) paths = NULL;

	g_return_val_if_fail (PK_IS_BACKEND_JOB (job), NULL);
	g_return_val_if_fail (handles != NULL, NULL);

	h = g_variant_get_fixed_array (handles, &n, sizeof (gint32));
	paths = g_new0 (gchar *, n + 1);
	for (gsize i = 0; i < n; i++) {
		paths[i] = g_strdup (pk_backend_job_get_file_path (job, h[i], error));
		if (paths[i] == NULL)
			return NULL;
	}

	return g_steal_pointer (&paths);
}

void
pk_backend_job_set_cache_age (PkBackendJob *job, guint cache_age)
{
	const guint cache_age_offset = 60 * 30;

	g_return_if_fail (PK_IS_BACKEND_JOB (job));

	/* We offset the cache age by 30 minutes if possible to
	 * account for the possible delay in running the transaction,
	 * for example:
	 *
	 * Update check set to once per 3 days
	 * GUI starts checking for updates on Monday at 12:00
	 * Update check completes on Monday at 12:01
	 * GUI starts checking for updates on Thursday at 12:00 (exactly 3 days later)
	 * Cache is 2 days 23 hours 59 minutes old
	 * Backend sees it's not 3 days old, does nothing
	 */
	if (cache_age != G_MAXUINT && cache_age > cache_age_offset)
		cache_age -= cache_age_offset;

	g_debug ("cache-age changed to %u seconds", cache_age);
	job->cache_age = cache_age;
}

void
pk_backend_job_set_user_data (PkBackendJob *job, gpointer user_data)
{
	g_return_if_fail (PK_IS_BACKEND_JOB (job));

	job->user_data = user_data;
}

gboolean
pk_backend_job_get_background (PkBackendJob *job)
{
	g_return_val_if_fail (PK_IS_BACKEND_JOB (job), FALSE);

	return job->background;
}

void
pk_backend_job_set_background (PkBackendJob *job, gboolean background)
{
	g_return_if_fail (PK_IS_BACKEND_JOB (job));

	job->background = background;
}

gboolean
pk_backend_job_get_interactive (PkBackendJob *job)
{
	g_return_val_if_fail (PK_IS_BACKEND_JOB (job), FALSE);

	return job->interactive;
}

void
pk_backend_job_set_interactive (PkBackendJob *job, gboolean interactive)
{
	g_return_if_fail (PK_IS_BACKEND_JOB (job));

	job->interactive = interactive;
}

PkRoleEnum
pk_backend_job_get_role (PkBackendJob *job)
{
	g_return_val_if_fail (PK_IS_BACKEND_JOB (job), PK_ROLE_ENUM_UNKNOWN);

	return job->role;
}

/**
 * pk_backend_job_get_runtime:
 *
 * Return value: time running in ms
 */
guint
pk_backend_job_get_runtime (PkBackendJob *job)
{
	g_return_val_if_fail (PK_IS_BACKEND_JOB (job), 0);

	return g_timer_elapsed (job->timer, NULL) * 1000;
}

gboolean
pk_backend_job_get_is_finished (PkBackendJob *job)
{
	g_return_val_if_fail (PK_IS_BACKEND_JOB (job), FALSE);

	return job->finished;
}

gboolean
pk_backend_job_get_is_error_set (PkBackendJob *job)
{
	g_return_val_if_fail (PK_IS_BACKEND_JOB (job), FALSE);

	return job->set_error;
}

/* used to call vfuncs in the main daemon thread */
typedef struct
{
	PkBackendJob *job;
	PkBackendJobSignal signal_kind;
	GObject *object;
	GDestroyNotify destroy_func;
} PkBackendJobVFuncHelper;

static const gchar *
pk_backend_job_signal_to_string (PkBackendJobSignal id)
{
	if (id == PK_BACKEND_SIGNAL_ALLOW_CANCEL)
		return "AllowCancel";
	if (id == PK_BACKEND_SIGNAL_DETAILS)
		return "Details";
	if (id == PK_BACKEND_SIGNAL_ERROR_CODE)
		return "ErrorCode";
	if (id == PK_BACKEND_SIGNAL_SYSTEM_UPGRADE)
		return "SystemUpgrade";
	if (id == PK_BACKEND_SIGNAL_FINISHED)
		return "Finished";
	if (id == PK_BACKEND_SIGNAL_PACKAGE)
		return "Package";
	if (id == PK_BACKEND_SIGNAL_PACKAGES)
		return "Packages";
	if (id == PK_BACKEND_SIGNAL_ITEM_PROGRESS)
		return "ItemProgress";
	if (id == PK_BACKEND_SIGNAL_FILES)
		return "Files";
	if (id == PK_BACKEND_SIGNAL_PERCENTAGE)
		return "Percentage";
	if (id == PK_BACKEND_SIGNAL_SPEED)
		return "Speed";
	if (id == PK_BACKEND_SIGNAL_DOWNLOAD_SIZE_REMAINING)
		return "DownloadSizeRemaining";
	if (id == PK_BACKEND_SIGNAL_REPO_DETAIL)
		return "RepoDetail";
	if (id == PK_BACKEND_SIGNAL_SIGNING_KEY_REQUIRED)
		return "SigningKeyRequired";
	if (id == PK_BACKEND_SIGNAL_EULA_REQUIRED)
		return "EulaRequired";
	if (id == PK_BACKEND_SIGNAL_REQUIRE_RESTART)
		return "RequireRestart";
	if (id == PK_BACKEND_SIGNAL_STATUS_CHANGED)
		return "StatusChanged";
	if (id == PK_BACKEND_SIGNAL_LOCKED_CHANGED)
		return "LockedChanged";
	if (id == PK_BACKEND_SIGNAL_UPDATE_DETAILS)
		return "UpdateDetails";
	return NULL;
}

static void
pk_backend_job_vfunc_event_free (PkBackendJobVFuncHelper *helper)
{
	if (helper->destroy_func != NULL)
		helper->destroy_func (helper->object);
	g_clear_object (&helper->job);
	g_free (helper);
}

static gboolean
pk_backend_job_call_vfunc_idle_cb (gpointer user_data)
{
	PkBackendJobVFuncHelper *helper = (PkBackendJobVFuncHelper *) user_data;
	PkBackendJobVFuncItem *item;

	/* call transaction vfunc on main thread */
	item = &helper->job->vfunc_items[helper->signal_kind];
	if (item != NULL && item->vfunc != NULL) {
		item->vfunc (helper->job, helper->object, item->user_data);
	} else {
		g_warning ("tried to do signal %s when no longer connected",
			   pk_backend_job_signal_to_string (helper->signal_kind));
	}
	return FALSE;
}

/**
 * pk_backend_job_call_vfunc:
 *
 * This method can be called in any thread, and the vfunc is guaranteed
 * to be called idle in the main thread.
 **/
static void
pk_backend_job_call_vfunc (PkBackendJob *job,
			   PkBackendJobSignal signal_kind,
			   gpointer object,
			   GDestroyNotify destroy_func)
{
	PkBackendJobVFuncHelper *helper;
	PkBackendJobVFuncItem *item;
	guint priority = G_PRIORITY_DEFAULT_IDLE;
	g_autoptr(GSource) source = NULL;

	/* call transaction vfunc if not disabled and set */
	item = &job->vfunc_items[signal_kind];
	if (!item->enabled || item->vfunc == NULL)
		return;

	/* order this last if others are still pending */
	if (signal_kind == PK_BACKEND_SIGNAL_FINISHED)
		priority = G_PRIORITY_LOW;

	/* emit idle */
	helper = g_new0 (PkBackendJobVFuncHelper, 1);
	helper->job = g_object_ref (job);
	helper->signal_kind = signal_kind;
	helper->object = object;
	helper->destroy_func = destroy_func;
	source = g_idle_source_new ();
	g_source_set_priority (source, priority);
	g_source_set_callback (source,
			       pk_backend_job_call_vfunc_idle_cb,
			       helper,
			       (GDestroyNotify) pk_backend_job_vfunc_event_free);
	g_source_set_name (source, "[PkBackendJob] idle_event_cb");
	g_source_attach (source, NULL);
}

/**
 * pk_backend_job_set_vfunc:
 * @job: A valid PkBackendJob
 * @signal_kind: Kind of the backend signal we want to connect
 * @vfunc: (scope call): The function we want to call
 * @user_data: User data we want to pass to the callback
 *
 * Connect backend
 **/
void
pk_backend_job_set_vfunc (PkBackendJob *job,
			  PkBackendJobSignal signal_kind,
			  PkBackendJobVFunc vfunc,
			  gpointer user_data)
{
	PkBackendJobVFuncItem *item;

	g_return_if_fail (PK_IS_BACKEND_JOB (job));

	item = &job->vfunc_items[signal_kind];
	item->enabled = TRUE;
	item->vfunc = vfunc;
	item->user_data = user_data;
}

void
pk_backend_job_set_role (PkBackendJob *job, PkRoleEnum role)
{
	/* Should only be called once... */
	if (job->role != PK_ROLE_ENUM_UNKNOWN && job->role != role) {
		g_warning ("cannot set role to %s, already %s",
			   pk_role_enum_to_string (role),
			   pk_role_enum_to_string (job->role));
	}

	g_timer_reset (job->timer);
	job->role = role;
	job->status = PK_STATUS_ENUM_WAIT;
	pk_backend_job_call_vfunc (job,
				   PK_BACKEND_SIGNAL_STATUS_CHANGED,
				   GUINT_TO_POINTER (job->status),
				   NULL);
}

/**
 * pk_backend_job_set_locked:
 *
 * Set if your backend job currently locks the cache, so no other tool will
 * have write  access on it. (read-only transactions will still be permitted)
 **/
void
pk_backend_job_set_locked (PkBackendJob *job, gboolean locked)
{
	g_return_if_fail (PK_IS_BACKEND_JOB (job));

	job->locked = locked;
	pk_backend_job_call_vfunc (job,
				   PK_BACKEND_SIGNAL_LOCKED_CHANGED,
				   GUINT_TO_POINTER (job->locked),
				   NULL);
}

gboolean
pk_backend_job_get_locked (PkBackendJob *job)
{
	g_return_val_if_fail (PK_IS_BACKEND_JOB (job), FALSE);
	return job->locked;
}

/* simple helper to work around the GThread one pointer limit */
typedef struct
{
	PkBackend *backend;
	PkBackendJob *job;
	PkBackendJobThreadFunc func;
	gpointer user_data;
	GDestroyNotify destroy_func;
} PkBackendJobThreadHelper;

static gpointer
pk_backend_job_thread_setup (gpointer thread_data)
{
	PkBackendJobThreadHelper *helper = (PkBackendJobThreadHelper *) thread_data;

	/* run original function with automatic locking */
	pk_backend_thread_start (helper->backend, helper->job, helper->func);
	helper->func (helper->job, helper->job->params, helper->user_data);
	pk_backend_job_finished (helper->job);
	pk_backend_thread_stop (helper->backend, helper->job, helper->func);

	/* set idle IO priority */
#ifdef PK_BUILD_DAEMON
	if (helper->job->background == TRUE) {
		g_debug ("setting ioprio class to idle");
		pk_ioprio_set_idle (0);
	}
#endif

	/* destroy helper */
	g_clear_object (&helper->job);
	if (helper->destroy_func != NULL)
		helper->destroy_func (helper->user_data);
	g_free (helper);

	/* no return value */
	return NULL;
}

/**
 * pk_backend_job_thread_create:
 * @func: (scope call):
 **/
gboolean
pk_backend_job_thread_create (PkBackendJob *job,
			      PkBackendJobThreadFunc func,
			      gpointer user_data,
			      GDestroyNotify destroy_func)
{
	PkBackendJobThreadHelper *helper = NULL;

	g_return_val_if_fail (PK_IS_BACKEND_JOB (job), FALSE);
	g_return_val_if_fail (func != NULL, FALSE);
	g_return_val_if_fail (pk_is_thread_default (), FALSE);

	/* create a helper object to allow us to call a _setup() function */
	helper = g_new0 (PkBackendJobThreadHelper, 1);
	helper->job = g_object_ref (job);
	helper->backend = job->backend;
	helper->func = func;
	helper->user_data = user_data;
	helper->destroy_func = destroy_func;

	/* create a thread and unref it immediately as we do not need to join()
	 * this at any stage */
	g_thread_unref (g_thread_new ("PK-Backend", pk_backend_job_thread_setup, helper));
	return TRUE;
}

void
pk_backend_job_set_percentage (PkBackendJob *job, guint percentage)
{
	g_return_if_fail (PK_IS_BACKEND_JOB (job));

	/* have we already set an error? */
	if (job->set_error) {
		g_warning ("already set error: percentage %i", percentage);
		return;
	}

	/* set the same twice? */
	if (job->percentage == percentage)
		return;

	/* check over */
	if (percentage > PK_BACKEND_PERCENTAGE_INVALID) {
		g_warning ("percentage value is invalid: %i", percentage);
		return;
	}

	/* check under */
	if (percentage < 100 && job->percentage < 100 && percentage < job->percentage) {
		g_warning ("percentage value is going down to %i from %i",
			   percentage,
			   job->percentage);
		return;
	}

	/* save in case we need this from coldplug */
	job->percentage = percentage;
	pk_backend_job_call_vfunc (job,
				   PK_BACKEND_SIGNAL_PERCENTAGE,
				   GUINT_TO_POINTER (percentage),
				   NULL);
}

/**
 * pk_backend_job_set_speed:
 * @job: a #PkBackendJob
 * @speed: the speed in bytes per second, or 0 if it is not known
 *
 * Sets the speed at which the job is currently downloading or copying data.
 **/
void
pk_backend_job_set_speed (PkBackendJob *job, guint64 speed)
{
	guint64 *tmp;
	g_return_if_fail (PK_IS_BACKEND_JOB (job));

	/* have we already set an error? */
	if (job->set_error) {
		g_warning ("already set error: speed %" G_GUINT64_FORMAT, speed);
		return;
	}

	/* set the same twice? */
	if (job->speed == speed)
		return;

	/* set new value */
	job->speed = speed;

	/* we can't squash a 64bit value into a pointer on a 32bit arch */
	tmp = g_new0 (guint64, 1);
	*tmp = speed;
	pk_backend_job_call_vfunc (job, PK_BACKEND_SIGNAL_SPEED, tmp, g_free);
}

void
pk_backend_job_set_download_size_remaining (PkBackendJob *job, guint64 download_size_remaining)
{
	guint64 *tmp;
	g_return_if_fail (PK_IS_BACKEND_JOB (job));

	/* have we already set an error? */
	if (job->set_error) {
		g_warning ("already set error: download-size-remaining");
		return;
	}

	/* set the same twice? */
	if (job->download_size_remaining == download_size_remaining)
		return;

	/* set new value */
	job->download_size_remaining = download_size_remaining;

	/* we can't squash a 64bit value into a pointer on a 32bit arch */
	tmp = g_new0 (guint64, 1);
	*tmp = download_size_remaining;
	pk_backend_job_call_vfunc (job, PK_BACKEND_SIGNAL_DOWNLOAD_SIZE_REMAINING, tmp, g_free);
}

void
pk_backend_job_set_item_progress (PkBackendJob *job,
				  const gchar *package_id,
				  PkStatusEnum status,
				  guint percentage)
{
	PkItemProgress *item;
	g_return_if_fail (PK_IS_BACKEND_JOB (job));

	/* have we already set an error? */
	if (job->set_error) {
		g_warning ("already set error: item-progress %i", percentage);
		return;
	}

	/* invalid number? */
	if (percentage > 100 && percentage != PK_BACKEND_PERCENTAGE_INVALID) {
		g_debug ("invalid number %i", percentage);
		return;
	}

	/* emit */
	item = g_object_new (PK_TYPE_ITEM_PROGRESS,
			     "package-id",
			     package_id,
			     "status",
			     status,
			     "percentage",
			     percentage,
			     NULL);
	pk_backend_job_call_vfunc (job,
				   PK_BACKEND_SIGNAL_ITEM_PROGRESS,
				   g_object_ref (item),
				   g_object_unref);
	g_object_unref (item);
}

void
pk_backend_job_set_status (PkBackendJob *job, PkStatusEnum status)
{
	g_return_if_fail (PK_IS_BACKEND_JOB (job));

	/* already this? */
	if (job->status == status)
		return;

	/* have we already set an error? */
	if (job->set_error && status != PK_STATUS_ENUM_FINISHED) {
		g_warning ("already set error: status %s", pk_status_enum_to_string (status));
		return;
	}

	/* backends don't do this */
	if (status == PK_STATUS_ENUM_WAIT) {
		g_warning ("backend tried to status WAIT");
		return;
	}

	/* do we have to enumerate a running call? */
	if (status != PK_STATUS_ENUM_RUNNING && status != PK_STATUS_ENUM_SETUP) {
		if (job->status == PK_STATUS_ENUM_SETUP) {
			/* emit */
			pk_backend_job_call_vfunc (job,
						   PK_BACKEND_SIGNAL_STATUS_CHANGED,
						   GUINT_TO_POINTER (PK_STATUS_ENUM_RUNNING),
						   NULL);
		}
	}

	job->status = status;

	/* don't emit some states when simulating */
	if (pk_bitfield_contain (job->transaction_flags, PK_TRANSACTION_FLAG_ENUM_SIMULATE)) {
		switch (status) {
		case PK_STATUS_ENUM_DOWNLOAD:
		case PK_STATUS_ENUM_UPDATE:
		case PK_STATUS_ENUM_INSTALL:
		case PK_STATUS_ENUM_REMOVE:
		case PK_STATUS_ENUM_CLEANUP:
		case PK_STATUS_ENUM_OBSOLETE:
			return;
		default:
			break;
		}
	}

	/* emit */
	pk_backend_job_call_vfunc (job,
				   PK_BACKEND_SIGNAL_STATUS_CHANGED,
				   GUINT_TO_POINTER (status),
				   NULL);
}

/**
 * pk_backend_default_update_severity:
 * @info: the #PkInfoEnum of a pending update
 *
 * Gets the severity that is assumed for an update of the given kind if the
 * backend does not know a better value. Backends can use this to assign a
 * severity to a blocked update, by passing the @info the update would have
 * had if it was not blocked.
 *
 * Returns: a #PkSeverityEnum, %PK_SEVERITY_ENUM_NONE if @info does not
 *   describe an update
 **/
PkSeverityEnum
pk_backend_default_update_severity (PkInfoEnum info)
{
	switch (info) {
	case PK_INFO_ENUM_UPDATE_ENHANCEMENT:
		return PK_SEVERITY_ENUM_LOW;
	case PK_INFO_ENUM_UPDATE_SECURITY:
		return PK_SEVERITY_ENUM_HIGH;
	case PK_INFO_ENUM_UPDATE:
		return PK_SEVERITY_ENUM_MEDIUM;
	default:
		return PK_SEVERITY_ENUM_NONE;
	}
}

/**
 * pk_backend_packages_add:
 * @packages: (element-type PkPackage): an array, to be reported with %pk_backend_job_packages()
 * @info: the #PkInfoEnum of the package
 * @package_id: the package-id
 * @summary: (nullable): the one-line package summary
 * @update_severity: the update severity, or %PK_SEVERITY_ENUM_NONE
 *
 * Adds a package to @packages. Packages with an invalid @package_id are
 * skipped with a warning.
 *
 * If @update_severity is %PK_SEVERITY_ENUM_NONE and @info describes an
 * update, the severity from %pk_backend_default_update_severity() is used.
 *
 * Returns: (transfer none) (nullable): the staged package, owned by
 *   @packages, or %NULL if @package_id is not valid
 **/
PkPackage *
pk_backend_packages_add (GPtrArray *packages,
			 PkInfoEnum info,
			 const gchar *package_id,
			 const gchar *summary,
			 PkSeverityEnum update_severity)
{
	g_autoptr(GError) error = NULL;
	PkPackage *package;

	g_return_val_if_fail (packages != NULL, NULL);
	g_return_val_if_fail (package_id != NULL, NULL);

	if (update_severity == PK_SEVERITY_ENUM_NONE)
		update_severity = pk_backend_default_update_severity (info);

	package = pk_package_new_full (info, package_id, summary, update_severity, &error);
	if (package == NULL) {
		g_warning ("package_id %s invalid and cannot be processed: %s",
			   package_id,
			   error->message);
		return NULL;
	}
	g_ptr_array_add (packages, package);

	return package;
}

/**
 * pk_backend_job_packages:
 * @job: A #PkBackendJob instance.
 * @packages: (element-type PkPackage): The packages.
 *
 * Report a set of packages, e.g. the results of a query. The array is copied,
 * so the caller may free or reuse it right away.
 */
void
pk_backend_job_packages (PkBackendJob *job, GPtrArray *packages)
{
	g_autoptr(GPtrArray) to_emit = NULL;

	g_return_if_fail (PK_IS_BACKEND_JOB (job));
	g_return_if_fail (packages != NULL);

	/* have we already set an error? */
	if (job->set_error) {
		g_warning ("already set error: packages");
		return;
	}

	/* the job is asynchronous, so the packages are copied into an array
	 * owned by the emission itself */
	to_emit = g_ptr_array_new_full (packages->len, g_object_unref);

	for (guint i = 0; i < packages->len; i++) {
		PkPackage *item = g_ptr_array_index (packages, i);
		PkInfoEnum info = pk_package_get_info (item);
		PkPackage *emitted_item;

		/* already emitted? */
		emitted_item = g_hash_table_lookup (job->emitted, pk_package_get_id (item));
		if (emitted_item != NULL && pk_package_equal (emitted_item, item))
			continue;

		/* update the emitted package table */
		g_hash_table_insert (job->emitted,
				     g_strdup (pk_package_get_id (item)),
				     g_object_ref (item));

		/* we automatically set the transaction status  */
		if (info == PK_INFO_ENUM_DOWNLOADING)
			pk_backend_job_set_status (job, PK_STATUS_ENUM_DOWNLOAD);
		else if (info == PK_INFO_ENUM_UPDATING)
			pk_backend_job_set_status (job, PK_STATUS_ENUM_UPDATE);
		else if (info == PK_INFO_ENUM_INSTALLING)
			pk_backend_job_set_status (job, PK_STATUS_ENUM_INSTALL);
		else if (info == PK_INFO_ENUM_REMOVING)
			pk_backend_job_set_status (job, PK_STATUS_ENUM_REMOVE);
		else if (info == PK_INFO_ENUM_CLEANUP)
			pk_backend_job_set_status (job, PK_STATUS_ENUM_CLEANUP);
		else if (info == PK_INFO_ENUM_OBSOLETING)
			pk_backend_job_set_status (job, PK_STATUS_ENUM_OBSOLETE);

		/* we've sent a package for this transaction */
		job->has_sent_package = TRUE;

		g_ptr_array_add (to_emit, g_object_ref (item));
	}

	/* emit */
	if (to_emit->len > 0)
		pk_backend_job_call_vfunc (job,
					   PK_BACKEND_SIGNAL_PACKAGES,
					   g_steal_pointer (&to_emit),
					   (GDestroyNotify) g_ptr_array_unref);
}

/**
 * pk_backend_job_package_status:
 * @job: A #PkBackendJob instance.
 * @package_id: the package-id
 * @info: the #PkInfoEnum describing what is happening to the package
 *
 * Report the status of a single package as it changes during a transaction,
 * e.g. downloading, installing, removing or finished.
 * Query results must be  collected with %pk_backend_packages_add() and reported with
 * %pk_backend_job_packages() instead.
 */
void
pk_backend_job_package_status (PkBackendJob *job, const gchar *package_id, PkInfoEnum info)
{
	PkPackage *emitted_item;
	g_autoptr(GError) error = NULL;
	g_autoptr(PkPackage) item = NULL;

	g_return_if_fail (PK_IS_BACKEND_JOB (job));
	g_return_if_fail (package_id != NULL);

	/* check we are valid */
	item = pk_package_new_full (info, package_id, NULL, PK_SEVERITY_ENUM_NONE, &error);
	if (item == NULL) {
		g_warning ("package_id %s invalid and cannot be processed: %s",
			   package_id,
			   error->message);
		return;
	}

	/* already emitted? */
	emitted_item = g_hash_table_lookup (job->emitted, pk_package_get_id (item));
	if (emitted_item != NULL && pk_package_equal (emitted_item, item))
		return;

	/* update the emitted package table */
	g_hash_table_insert (job->emitted,
			     g_strdup (pk_package_get_id (item)),
			     g_object_ref (item));

	/* have we already set an error? */
	if (job->set_error) {
		g_warning ("already set error: package %s", package_id);
		return;
	}

	/* we automatically set the transaction status  */
	if (info == PK_INFO_ENUM_DOWNLOADING)
		pk_backend_job_set_status (job, PK_STATUS_ENUM_DOWNLOAD);
	else if (info == PK_INFO_ENUM_UPDATING)
		pk_backend_job_set_status (job, PK_STATUS_ENUM_UPDATE);
	else if (info == PK_INFO_ENUM_INSTALLING)
		pk_backend_job_set_status (job, PK_STATUS_ENUM_INSTALL);
	else if (info == PK_INFO_ENUM_REMOVING)
		pk_backend_job_set_status (job, PK_STATUS_ENUM_REMOVE);
	else if (info == PK_INFO_ENUM_CLEANUP)
		pk_backend_job_set_status (job, PK_STATUS_ENUM_CLEANUP);
	else if (info == PK_INFO_ENUM_OBSOLETING)
		pk_backend_job_set_status (job, PK_STATUS_ENUM_OBSOLETE);

	/* we've sent a package for this transaction */
	job->has_sent_package = TRUE;

	/* emit */
	pk_backend_job_call_vfunc (job,
				   PK_BACKEND_SIGNAL_PACKAGE,
				   g_object_ref (item),
				   g_object_unref);
}

static void
pk_backend_job_update_detail_validate (PkUpdateDetail *item)
{
	const gchar *time_issued;
	GPtrArray *issues;

	/* drop issues without an absolute URL */
	issues = pk_update_detail_get_issues (item);
	if (issues != NULL) {
		g_autoptr(GPtrArray) valid = g_ptr_array_new_with_free_func (
		    (GDestroyNotify) pk_issue_free);

		for (guint i = 0; i < issues->len; i++) {
			PkIssue *issue = g_ptr_array_index (issues, i);
			const gchar *url = pk_issue_get_url (issue);
			const gchar *scheme = g_uri_peek_scheme (url);

			if (scheme == NULL || !g_str_has_prefix (scheme, "http")) {
				g_warning ("dropping issue with invalid URL '%s'", url);
				continue;
			}

			g_ptr_array_add (valid, pk_issue_copy (issue));
		}
		if (valid->len != issues->len)
			g_object_set (item, "issues", valid->len > 0 ? valid : NULL, NULL);
	}

	/* check the date is valid */
	time_issued = pk_update_detail_get_time_issued (item);
	if (time_issued != NULL && time_issued[0] == '\0') {
		g_object_set (item, "time-issued", NULL, NULL);
	} else if (time_issued != NULL) {
		g_autoptr(GDateTime) datetime = g_date_time_new_from_iso8601 (time_issued, NULL);
		if (datetime == NULL)
			g_warning ("failed to parse time-issued '%s'", time_issued);
	}
}

/**
 * pk_backend_job_update_details:
 * @job: A #PkBackendJob instance.
 * @update_details: (element-type PkUpdateDetail): The update details.
 *
 * Report update details, e.g. the results of GetUpdateDetail. The
 * @update_details array is copied, so the caller may free or reuse
 * it right away.
 */
void
pk_backend_job_update_details (PkBackendJob *job, GPtrArray *update_details)
{
	g_autoptr(GPtrArray) to_emit = NULL;

	g_return_if_fail (PK_IS_BACKEND_JOB (job));
	g_return_if_fail (update_details != NULL);

	/* have we already set an error? */
	if (job->set_error) {
		g_warning ("already set error: update_details");
		return;
	}

	/* The job is asynchronous, so the update details are copied into an
	 * array owned by the emission itself */
	to_emit = g_ptr_array_new_full (update_details->len, g_object_unref);
	for (guint i = 0; i < update_details->len; i++) {
		PkUpdateDetail *item = g_ptr_array_index (update_details, i);

		pk_backend_job_update_detail_validate (item);
		g_ptr_array_add (to_emit, g_object_ref (item));
	}

	/* emit */
	if (to_emit->len > 0)
		pk_backend_job_call_vfunc (job,
					   PK_BACKEND_SIGNAL_UPDATE_DETAILS,
					   g_steal_pointer (&to_emit),
					   (GDestroyNotify) g_ptr_array_unref);
}

void
pk_backend_job_require_restart (PkBackendJob *job, PkRestartEnum restart, const gchar *package_id)
{
	g_autoptr(PkRequireRestart) item = NULL;

	g_return_if_fail (PK_IS_BACKEND_JOB (job));

	/* have we already set an error? */
	if (job->set_error) {
		g_warning ("already set error: require-restart %s",
			   pk_restart_enum_to_string (restart));
		return;
	}

	/* check we are valid */
	if (!pk_package_id_check (package_id)) {
		g_warning ("package_id invalid and cannot be processed: %s", package_id);
		return;
	}

	/* form PkRequireRestart struct */
	item = pk_require_restart_new ();
	g_object_set (item, "restart", restart, "package-id", package_id, NULL);

	/* emit */
	pk_backend_job_call_vfunc (job,
				   PK_BACKEND_SIGNAL_REQUIRE_RESTART,
				   g_object_ref (item),
				   g_object_unref);
}

void
pk_backend_job_details (PkBackendJob *job,
			const gchar *package_id,
			const gchar *summary,
			const gchar *license,
			PkGroupEnum group,
			const gchar *description,
			const gchar *url,
			gulong size,
			guint64 download_size)
{
	g_autoptr(PkDetails) item = NULL;

	g_return_if_fail (PK_IS_BACKEND_JOB (job));
	g_return_if_fail (package_id != NULL);

	/* have we already set an error? */
	if (job->set_error) {
		g_warning ("already set error: details %s", package_id);
		return;
	}

	/* form PkDetails struct */
	item = pk_details_new ();
	g_object_set (item,
		      "package-id",
		      package_id,
		      "summary",
		      summary,
		      "license",
		      license,
		      "group",
		      group,
		      "description",
		      description,
		      "url",
		      url,
		      "size",
		      (guint64) size,
		      "download-size",
		      download_size,
		      NULL);

	/* emit */
	pk_backend_job_call_vfunc (job,
				   PK_BACKEND_SIGNAL_DETAILS,
				   g_object_ref (item),
				   g_object_unref);
}

/**
 * pk_backend_job_files:
 * @package_id: the package, or %NULL as a callback from DownloadPackages
 * @files: (element-type PkFile): the entries
 **/
void
pk_backend_job_files (PkBackendJob *job, const gchar *package_id, GPtrArray *files)
{
	g_autoptr(PkFiles) item = NULL;
	g_autoptr(GPtrArray) entries = NULL;

	g_return_if_fail (PK_IS_BACKEND_JOB (job));
	g_return_if_fail (files != NULL);

	/* have we already set an error? */
	if (job->set_error) {
		g_warning ("already set error: files %s", package_id);
		return;
	}

	/* check we are valid if specified */
	if (package_id != NULL) {
		if (!pk_package_id_check (package_id)) {
			g_warning ("package_id invalid and cannot be processed: %s", package_id);
			return;
		}
	}

	entries = g_ptr_array_new_full (files->len, (GDestroyNotify) pk_file_free);
	for (guint i = 0; i < files->len; i++) {
		PkFile *file = g_ptr_array_index (files, i);
		const gchar *path = pk_file_get_path (file);

		if (pk_file_get_kind (file) != PK_FILE_KIND_ENUM_UNKNOWN) {
			g_ptr_array_add (entries, pk_file_copy (file));
			continue;
		} else {
			gsize len = strlen (path);
			if (len > 1 && path[len - 1] == '/') {
				g_autofree gchar *stripped = g_strndup (path, len - 1);
				g_ptr_array_add (
				    entries,
				    pk_file_new (stripped, PK_FILE_KIND_ENUM_DIRECTORY));
				continue;
			}
		}

		g_ptr_array_add (entries, pk_file_copy (file));
	}

	/* form PkFiles struct */
	item = pk_files_new ();
	g_object_set (item, "package-id", package_id, "files", entries, NULL);

	/* emit */
	pk_backend_job_call_vfunc (job,
				   PK_BACKEND_SIGNAL_FILES,
				   g_object_ref (item),
				   g_object_unref);

	/* success */
	job->download_files++;
}

/**
 * pk_backend_job_system_upgrade:
 * @job: A #PkBackendJob instance.
 * @upgrade: One operating system release this system can be upgraded to.
 *
 * Report one result of GetSystemUpgrades. The upgrade must have an ID; all
 * other fields are optional.
 */
void
pk_backend_job_system_upgrade (PkBackendJob *job, PkSystemUpgrade *upgrade)
{
	const gchar *id;

	g_return_if_fail (PK_IS_BACKEND_JOB (job));
	g_return_if_fail (PK_IS_SYSTEM_UPGRADE (upgrade));

	id = pk_system_upgrade_get_id (upgrade);
	if (id == NULL || id[0] == '\0') {
		g_warning ("ignoring OS upgrade without an ID");
		return;
	}

	/* have we already set an error? */
	if (job->set_error) {
		g_warning ("already set error: system-upgrade");
		return;
	}

	/* emit */
	pk_backend_job_call_vfunc (job,
				   PK_BACKEND_SIGNAL_SYSTEM_UPGRADE,
				   g_object_ref (upgrade),
				   g_object_unref);
}

void
pk_backend_job_signing_key_required (PkBackendJob *job,
				     const gchar *package_id,
				     const gchar *repo_id,
				     const gchar *key_url,
				     const gchar *key_userid,
				     const gchar *key_id,
				     const gchar *key_fingerprint,
				     const gchar *key_timestamp)
{
	g_autoptr(PkSigningKeyRequired) item = NULL;

	g_return_if_fail (PK_IS_BACKEND_JOB (job));
	g_return_if_fail (repo_id != NULL);
	/* the key ID is what the client answers with, so it can not be left out */
	g_return_if_fail (key_id != NULL && key_id[0] != '\0');

	/* have we already set an error? */
	if (job->set_error) {
		g_warning ("already set error: signing-key-required");
		return;
	}

	/* check we don't do this more than once */
	if (job->set_signature) {
		g_warning ("already asked for a signature, cannot process");
		return;
	}

	/* form PkSigningKeyRequired struct */
	item = pk_signing_key_required_new ();
	g_object_set (item,
		      "package-id",
		      package_id,
		      "repo-id",
		      repo_id,
		      "key-url",
		      key_url,
		      "key-userid",
		      key_userid,
		      "key-id",
		      key_id,
		      "key-fingerprint",
		      key_fingerprint,
		      "key-timestamp",
		      key_timestamp,
		      NULL);

	/* emit */
	pk_backend_job_call_vfunc (job,
				   PK_BACKEND_SIGNAL_SIGNING_KEY_REQUIRED,
				   g_object_ref (item),
				   g_object_unref);

	/* success */
	job->set_signature = TRUE;
}

void
pk_backend_job_eula_required (PkBackendJob *job,
			      const gchar *eula_id,
			      const gchar *package_id,
			      const gchar *vendor_name,
			      const gchar *license_agreement)
{
	g_autoptr(PkEulaRequired) item = NULL;

	g_return_if_fail (PK_IS_BACKEND_JOB (job));
	g_return_if_fail (eula_id != NULL);
	g_return_if_fail (package_id != NULL);
	g_return_if_fail (vendor_name != NULL);
	g_return_if_fail (license_agreement != NULL);

	/* have we already set an error? */
	if (job->set_error) {
		g_warning ("already set error: eula required");
		return;
	}

	/* check we don't do this more than once */
	if (job->set_eula) {
		g_warning ("already asked for a signature, cannot process");
		return;
	}

	/* form PkEulaRequired struct */
	item = pk_eula_required_new ();
	g_object_set (item,
		      "eula-id",
		      eula_id,
		      "package-id",
		      package_id,
		      "vendor-name",
		      vendor_name,
		      "license-agreement",
		      license_agreement,
		      NULL);

	/* emit */
	pk_backend_job_call_vfunc (job,
				   PK_BACKEND_SIGNAL_EULA_REQUIRED,
				   g_object_ref (item),
				   g_object_unref);

	/* success */
	job->set_eula = TRUE;
}

void
pk_backend_job_repo_detail (PkBackendJob *job,
			    const gchar *repo_id,
			    const gchar *name,
			    gboolean enabled)
{
	g_autoptr(PkRepoDetail) item = NULL;

	g_return_if_fail (PK_IS_BACKEND_JOB (job));
	g_return_if_fail (repo_id != NULL);

	/* have we already set an error? */
	if (job->set_error) {
		g_warning ("already set error: repo-detail %s", repo_id);
		return;
	}

	/* form PkRepoDetail struct */
	item = pk_repo_detail_new ();
	g_object_set (item, "repo-id", repo_id, "name", name, "enabled", enabled, NULL);

	/* emit */
	pk_backend_job_call_vfunc (job,
				   PK_BACKEND_SIGNAL_REPO_DETAIL,
				   g_object_ref (item),
				   g_object_unref);
}

static gboolean
pk_backend_job_error_code_is_need_untrusted (PkErrorEnum error_code)
{
	gboolean ret = FALSE;
	switch (error_code) {
	case PK_ERROR_ENUM_GPG_FAILURE:
	case PK_ERROR_ENUM_BAD_GPG_SIGNATURE:
	case PK_ERROR_ENUM_MISSING_GPG_SIGNATURE:
	case PK_ERROR_ENUM_CANNOT_INSTALL_REPO_UNSIGNED:
	case PK_ERROR_ENUM_CANNOT_UPDATE_REPO_UNSIGNED:
		ret = TRUE;
		break;
	default:
		break;
	}
	return ret;
}

void
pk_backend_job_error_code (PkBackendJob *job, PkErrorEnum error_code, const gchar *format, ...)
{
	va_list args;
	gboolean need_untrusted;
	g_autofree gchar *buffer = NULL;
	g_autoptr(PkError) error = NULL;

	g_return_if_fail (PK_IS_BACKEND_JOB (job));

	va_start (args, format);
	buffer = g_strdup_vprintf (format, args);
	va_end (args);

	/* did we set a duplicate error? */
	if (job->set_error) {
		g_warning ("More than one error emitted! You tried to set '%s'", buffer);
		return;
	}
	job->set_error = TRUE;

	/* some error codes have a different exit code */
	need_untrusted = pk_backend_job_error_code_is_need_untrusted (error_code);

	/* a repository can not be added untrusted, so there is nothing to retry */
	if (job->role == PK_ROLE_ENUM_REPO_INSTALL)
		need_untrusted = FALSE;
	if (need_untrusted)
		pk_backend_job_set_exit_code (job, PK_EXIT_ENUM_NEED_UNTRUSTED);
	else if (error_code == PK_ERROR_ENUM_CANCELLED_PRIORITY)
		pk_backend_job_set_exit_code (job, PK_EXIT_ENUM_CANCELLED_PRIORITY);
	else if (job->exit == PK_EXIT_ENUM_UNKNOWN)
		pk_backend_job_set_exit_code (job, PK_EXIT_ENUM_FAILED);

	/* set the hint that RepairSystem is needed */
	if (error_code == PK_ERROR_ENUM_UNFINISHED_TRANSACTION) {
		pk_backend_job_set_exit_code (job, PK_EXIT_ENUM_REPAIR_REQUIRED);
	}

	/* form PkError struct */
	error = pk_error_new ();
	g_object_set (error, "code", error_code, "details", buffer, NULL);

	/* emit */
	pk_backend_job_call_vfunc (job,
				   PK_BACKEND_SIGNAL_ERROR_CODE,
				   g_object_ref (error),
				   g_object_unref);
}

gboolean
pk_backend_job_has_set_error_code (PkBackendJob *job)
{
	return job->set_error;
}

void
pk_backend_job_set_started (PkBackendJob *job, gboolean started)
{
	g_return_if_fail (PK_IS_BACKEND_JOB (job));
	job->started = started;
}

gboolean
pk_backend_job_get_started (PkBackendJob *job)
{
	return job->started;
}

void
pk_backend_job_set_allow_cancel (PkBackendJob *job, gboolean allow_cancel)
{
	g_return_if_fail (PK_IS_BACKEND_JOB (job));

	/* same as last state? */
	if (job->allow_cancel == allow_cancel)
		return;

	/* emit */
	job->allow_cancel = allow_cancel;
	pk_backend_job_call_vfunc (job,
				   PK_BACKEND_SIGNAL_ALLOW_CANCEL,
				   GUINT_TO_POINTER (allow_cancel),
				   NULL);
}

gboolean
pk_backend_job_get_allow_cancel (PkBackendJob *job)
{
	g_return_val_if_fail (PK_IS_BACKEND_JOB (job), FALSE);
	return job->allow_cancel;
}

/**
 * pk_backend_job_set_exit_code:
 *
 * Should only be used internally, or from PkRunner when setting CANCELLED.
 **/
void
pk_backend_job_set_exit_code (PkBackendJob *job, PkExitEnum exit_enum)
{
	g_return_if_fail (PK_IS_BACKEND_JOB (job));

	if (job->exit != PK_EXIT_ENUM_UNKNOWN) {
		g_warning ("already set exit status: old=%s, new=%s",
			   pk_exit_enum_to_string (job->exit),
			   pk_exit_enum_to_string (exit_enum));
		return;
	}

	/* new value */
	job->exit = exit_enum;
}

PkExitEnum
pk_backend_job_get_exit_code (PkBackendJob *job)
{
	g_return_val_if_fail (PK_IS_BACKEND_JOB (job), PK_EXIT_ENUM_UNKNOWN);
	return job->exit;
}

void
pk_backend_job_finished (PkBackendJob *job)
{
	const gchar *role_text;

	g_return_if_fail (PK_IS_BACKEND_JOB (job));

	/* check we have not already finished */
	if (job->finished) {
		g_warning ("already finished");
		return;
	}

	/* find out what we just did */
	role_text = pk_role_enum_to_string (job->role);

	/* ensure the same number of ::Files() were sent as packages for DownloadPackages */
	if (!job->set_error && job->role == PK_ROLE_ENUM_DOWNLOAD_PACKAGES &&
	    job->download_files == 0) {
		g_warning ("required multiple Files() for each package_id!");
	}

	/* check we sent at least one status calls */
	if (job->set_error == FALSE && job->status == PK_STATUS_ENUM_SETUP) {
		g_warning ("required status signals for %s!", role_text);
	}

	/* drop any inhibits */
	pk_backend_job_set_allow_cancel (job, TRUE);

	/* mark as finished for the UI that might only be watching status */
	pk_backend_job_set_status (job, PK_STATUS_ENUM_FINISHED);

	/* we can't ever be re-used */
	job->finished = TRUE;

	/* this wasn't set otherwise, assume success */
	if (job->exit == PK_EXIT_ENUM_UNKNOWN)
		pk_backend_job_set_exit_code (job, PK_EXIT_ENUM_SUCCESS);

	/* emit */
	pk_backend_job_call_vfunc (job,
				   PK_BACKEND_SIGNAL_FINISHED,
				   GUINT_TO_POINTER (job->exit),
				   NULL);
}

/**
 * pk_backend_job_remove_files:
 *
 * Close and delete the private copies of the client's files, in case
 * we are keeping any.
 */
static void
pk_backend_job_remove_files (PkBackendJob *job)
{
	gint n_fds = 0;

	if (job->file_fds != NULL)
		n_fds = g_unix_fd_list_get_length (job->file_fds);
	for (gint i = 0; i < n_fds; i++) {
		if (job->files[i].fd >= 0)
			close (job->files[i].fd);
		g_free (job->files[i].path);
	}
	g_clear_pointer (&job->files, g_free);
	if (job->staging_dir != NULL) {
		pk_directory_remove_contents (job->staging_dir);
		g_rmdir (job->staging_dir);
	}
	g_clear_pointer (&job->staging_dir, g_free);
	g_clear_pointer (&job->staging_root, g_free);
	g_clear_pointer (&job->file_mime_types, g_strfreev);
	g_clear_object (&job->file_fds);
}

static void
pk_backend_job_finalize (GObject *object)
{
	PkBackendJob *job = PK_BACKEND_JOB (object);

	g_return_if_fail (pk_is_thread_default ());

	if (pk_backend_job_get_started (job)) {
		g_warning ("finalized job without stopping it before");
		pk_backend_stop_job (job->backend, job);
	}

	g_clear_pointer (&job->proxy_http, g_free);
	g_clear_pointer (&job->proxy_https, g_free);
	g_clear_pointer (&job->proxy_ftp, g_free);
	g_clear_pointer (&job->proxy_socks, g_free);
	g_clear_pointer (&job->no_proxy, g_free);
	g_clear_pointer (&job->pac, g_free);
	g_clear_pointer (&job->cmdline, g_free);
	g_clear_pointer (&job->locale, g_free);
	g_clear_pointer (&job->frontend_socket, g_free);
	pk_backend_job_remove_files (job);
	g_clear_pointer (&job->emitted, g_hash_table_unref);
	g_clear_pointer (&job->params, g_variant_unref);
	g_clear_pointer (&job->timer, g_timer_destroy);
	g_clear_pointer (&job->conf, g_key_file_unref);
	g_clear_object (&job->cancellable);

	G_OBJECT_CLASS (pk_backend_job_parent_class)->finalize (object);
}

static void
pk_backend_job_class_init (PkBackendJobClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);
	object_class->finalize = pk_backend_job_finalize;
}

static void
pk_backend_job_init (PkBackendJob *job)
{
	job->timer = g_timer_new ();
	job->cancellable = g_cancellable_new ();
	job->locale = g_strdup ("C");
	job->cache_age = G_MAXUINT;
	job->allow_cancel = TRUE;
	job->exit = PK_EXIT_ENUM_UNKNOWN;
	job->role = PK_ROLE_ENUM_UNKNOWN;
	job->status = PK_STATUS_ENUM_UNKNOWN;
	job->emitted = g_hash_table_new_full (g_str_hash,
					      g_str_equal,
					      g_free,
					      (GDestroyNotify) g_object_unref);
}

/**
 * pk_backend_job_new:
 *
 * Return value: A new job class instance.
 **/
PkBackendJob *
pk_backend_job_new (GKeyFile *conf)
{
	PkBackendJob *job;
	job = g_object_new (PK_TYPE_BACKEND_JOB, NULL);
	job->conf = g_key_file_ref (conf);
	return PK_BACKEND_JOB (job);
}
