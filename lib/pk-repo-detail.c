/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 *
 * Copyright (C) 2009 Richard Hughes <richard@hughsie.com>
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

/**
 * PkRepoDetail:
 *
 * A package repository.
 *
 * This class describes one repository, as reported by a transaction.
 * For the repositories which are configured on the system, as listed by
 * GetRepoList, the ID, the name and whether the repository is enabled are
 * known. A backend may report more than that.
 *
 * A RepoInstall transaction reports the repository that a repository file
 * wants to add to this system. With the `simulate` transaction flag nothing
 * is changed, so that a frontend can show the user the repository before
 * asking for authorization. In this case the name, the vendor and the URLs
 * are unverified claims of whoever wrote the file.
 * The one fact about the origin of such a repository is the host it is fetched
 * from, see pk_repo_detail_get_url_host(), which a frontend should always show
 * next to the claims. If the file has no section for this system, the location
 * and the keys are missing, and pk_repo_detail_get_help_url() leads to a page
 * of the vendor that explains which systems are supported.
 *
 * These objects represent single items of data from the transaction, and are
 * often present in lists (#PkResults) or just refcounted in client programs.
 */

#include "config.h"

#include <glib-object.h>

#include "pk-repo-detail.h"

static void pk_repo_detail_finalize (GObject *object);

/**
 * PkRepoDetailPrivate:
 *
 * Private #PkRepoDetail data
 **/
struct _PkRepoDetailPrivate
{
	gchar *repo_id;
	gchar *name;
	gboolean enabled;
	gchar *vendor;
	gchar *homepage;
	gchar *help_url;
	gchar *url;
	gchar *url_host;
	gchar **suggested_packages;
	gchar **key_fingerprints;
	gchar **key_checksums;
};

enum {
	PROP_0,
	PROP_REPO_ID,
	PROP_NAME,
	PROP_ENABLED,
	PROP_VENDOR,
	PROP_HOMEPAGE,
	PROP_HELP_URL,
	PROP_URL,
	PROP_URL_HOST,
	PROP_SUGGESTED_PACKAGES,
	PROP_KEY_FINGERPRINTS,
	PROP_KEY_CHECKSUMS,
	PROP_LAST
};

static GParamSpec *obj_properties[PROP_LAST] = {
	NULL,
};

G_DEFINE_TYPE_WITH_PRIVATE (PkRepoDetail, pk_repo_detail, PK_TYPE_SOURCE)
#define GET_PRIVATE(o) (pk_repo_detail_get_instance_private (o))

/**
 * pk_repo_detail_get_id:
 * @repo_detail: a valid #PkRepoDetail instance
 *
 * Gets the repository ID.
 *
 * Return value: string ID, e.g. "fedora"
 *
 * Since: 0.9.1
 **/
const gchar *
pk_repo_detail_get_id (PkRepoDetail *repo_detail)
{
	PkRepoDetailPrivate *priv = GET_PRIVATE(repo_detail);

	g_return_val_if_fail (PK_IS_REPO_DETAIL (repo_detail), NULL);

	return priv->repo_id;
}

/**
 * pk_repo_detail_get_name:
 * @repo_detail: a valid #PkRepoDetail instance
 *
 * Gets the name of the repository, to be shown to the user.
 *
 * Return value: (nullable): the name, e.g. "Fedora 44 - x86_64"
 *
 * Since: 2.0.0
 **/
const gchar *
pk_repo_detail_get_name (PkRepoDetail *repo_detail)
{
	PkRepoDetailPrivate *priv = GET_PRIVATE(repo_detail);

	g_return_val_if_fail (PK_IS_REPO_DETAIL (repo_detail), NULL);

	return priv->name;
}

/**
 * pk_repo_detail_get_enabled:
 * @repo_detail: a valid #PkRepoDetail instance
 *
 * Gets the repository enabled status. A repository that is not configured
 * on the system, like the one of a simulated RepoInstall transaction, is
 * not enabled.
 *
 * Return value: %TRUE for enabled
 *
 * Since: 0.9.1
 **/
gboolean
pk_repo_detail_get_enabled (PkRepoDetail *repo_detail)
{
	PkRepoDetailPrivate *priv = GET_PRIVATE(repo_detail);

	g_return_val_if_fail (PK_IS_REPO_DETAIL (repo_detail), FALSE);

	return priv->enabled;
}

/**
 * pk_repo_detail_get_vendor:
 * @repo_detail: a valid #PkRepoDetail instance
 *
 * Gets the name of the organization that provides the repository.
 *
 * Return value: (nullable): the vendor name, or %NULL if it is not known
 *
 * Since: 2.0.0
 **/
const gchar *
pk_repo_detail_get_vendor (PkRepoDetail *repo_detail)
{
	PkRepoDetailPrivate *priv = GET_PRIVATE(repo_detail);

	g_return_val_if_fail (PK_IS_REPO_DETAIL (repo_detail), NULL);

	return priv->vendor;
}

/**
 * pk_repo_detail_get_homepage:
 * @repo_detail: a valid #PkRepoDetail instance
 *
 * Gets the website of the vendor of the repository.
 *
 * Return value: (nullable): a URL, or %NULL if it is not known
 *
 * Since: 2.0.0
 **/
const gchar *
pk_repo_detail_get_homepage (PkRepoDetail *repo_detail)
{
	PkRepoDetailPrivate *priv = GET_PRIVATE(repo_detail);

	g_return_val_if_fail (PK_IS_REPO_DETAIL (repo_detail), NULL);

	return priv->homepage;
}

/**
 * pk_repo_detail_get_help_url:
 * @repo_detail: a valid #PkRepoDetail instance
 *
 * Gets the page of the vendor that explains which systems the repository
 * supports. The user should be offered to open it if a RepoInstall
 * transaction was not able to add the repository.
 *
 * Return value: (nullable): a URL, or %NULL if it is not known
 *
 * Since: 2.0.0
 **/
const gchar *
pk_repo_detail_get_help_url (PkRepoDetail *repo_detail)
{
	PkRepoDetailPrivate *priv = GET_PRIVATE(repo_detail);

	g_return_val_if_fail (PK_IS_REPO_DETAIL (repo_detail), NULL);

	return priv->help_url;
}

/**
 * pk_repo_detail_get_url:
 * @repo_detail: a valid #PkRepoDetail instance
 *
 * Gets the location that the packages of the repository are fetched from.
 *
 * Return value: (nullable): a URL, or %NULL if it is not known
 *
 * Since: 2.0.0
 **/
const gchar *
pk_repo_detail_get_url (PkRepoDetail *repo_detail)
{
	PkRepoDetailPrivate *priv = GET_PRIVATE(repo_detail);

	g_return_val_if_fail (PK_IS_REPO_DETAIL (repo_detail), NULL);

	return priv->url;
}

/**
 * pk_repo_detail_get_url_host:
 * @repo_detail: a valid #PkRepoDetail instance
 *
 * Gets the host name of the location of the repository. Unlike the name
 * and the vendor of a repository from a repository file, the host can not
 * be made up: the packages really are fetched from there.
 *
 * Return value: (nullable): a host name, or %NULL if it is not known
 *
 * Since: 2.0.0
 **/
const gchar *
pk_repo_detail_get_url_host (PkRepoDetail *repo_detail)
{
	PkRepoDetailPrivate *priv = GET_PRIVATE(repo_detail);

	g_return_val_if_fail (PK_IS_REPO_DETAIL (repo_detail), NULL);

	return priv->url_host;
}

/**
 * pk_repo_detail_get_suggested_packages:
 * @repo_detail: a valid #PkRepoDetail instance
 *
 * Gets the names of the packages which the vendor suggests to install from
 * the repository. PackageKit does not install them; a frontend may offer
 * the user to do so once the repository has been added.
 *
 * Return value: (array zero-terminated=1) (transfer none) (nullable): the
 *		 package names, or %NULL if there are none
 *
 * Since: 2.0.0
 **/
const gchar *const *
pk_repo_detail_get_suggested_packages (PkRepoDetail *repo_detail)
{
	PkRepoDetailPrivate *priv = GET_PRIVATE(repo_detail);

	g_return_val_if_fail (PK_IS_REPO_DETAIL (repo_detail), NULL);

	return (const gchar *const *) priv->suggested_packages;
}

/**
 * pk_repo_detail_get_key_fingerprints:
 * @repo_detail: a valid #PkRepoDetail instance
 *
 * Gets the fingerprints of the signing keys that are trusted for the
 * repository, in upper-case hex. They should be shown to the user before a
 * repository is added.
 *
 * Return value: (array zero-terminated=1) (transfer none) (nullable): the
 *		 fingerprints, or %NULL if none are known
 *
 * Since: 2.0.0
 **/
const gchar *const *
pk_repo_detail_get_key_fingerprints (PkRepoDetail *repo_detail)
{
	PkRepoDetailPrivate *priv = GET_PRIVATE(repo_detail);

	g_return_val_if_fail (PK_IS_REPO_DETAIL (repo_detail), NULL);

	return (const gchar *const *) priv->key_fingerprints;
}

/**
 * pk_repo_detail_get_key_checksums:
 * @repo_detail: a valid #PkRepoDetail instance
 *
 * Gets the SHA-256 checksums of the data of those signing keys for which
 * no fingerprint could be determined. A checksum identifies the key data
 * as it is written in a repository file, and is not a fingerprint: it can
 * not be compared with the fingerprint that a vendor publishes.
 *
 * Return value: (array zero-terminated=1) (transfer none) (nullable): the
 *		 checksums, or %NULL if all keys have a fingerprint
 *
 * Since: 2.0.0
 **/
const gchar *const *
pk_repo_detail_get_key_checksums (PkRepoDetail *repo_detail)
{
	PkRepoDetailPrivate *priv = GET_PRIVATE(repo_detail);

	g_return_val_if_fail (PK_IS_REPO_DETAIL (repo_detail), NULL);

	return (const gchar *const *) priv->key_checksums;
}

/*
 * pk_repo_detail_get_property:
 **/
static void
pk_repo_detail_get_property (GObject *object, guint prop_id, GValue *value, GParamSpec *pspec)
{
	PkRepoDetail *repo_detail = PK_REPO_DETAIL (object);
	PkRepoDetailPrivate *priv = GET_PRIVATE(repo_detail);

	switch (prop_id) {
	case PROP_REPO_ID:
		g_value_set_string (value, priv->repo_id);
		break;
	case PROP_NAME:
		g_value_set_string (value, priv->name);
		break;
	case PROP_ENABLED:
		g_value_set_boolean (value, priv->enabled);
		break;
	case PROP_VENDOR:
		g_value_set_string (value, priv->vendor);
		break;
	case PROP_HOMEPAGE:
		g_value_set_string (value, priv->homepage);
		break;
	case PROP_HELP_URL:
		g_value_set_string (value, priv->help_url);
		break;
	case PROP_URL:
		g_value_set_string (value, priv->url);
		break;
	case PROP_URL_HOST:
		g_value_set_string (value, priv->url_host);
		break;
	case PROP_SUGGESTED_PACKAGES:
		g_value_set_boxed (value, priv->suggested_packages);
		break;
	case PROP_KEY_FINGERPRINTS:
		g_value_set_boxed (value, priv->key_fingerprints);
		break;
	case PROP_KEY_CHECKSUMS:
		g_value_set_boxed (value, priv->key_checksums);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
		break;
	}
}

/*
 * pk_repo_detail_set_string:
 *
 * Replaces a string of the private data with the string in @value.
 **/
static void
pk_repo_detail_set_string (gchar **dest, const GValue *value)
{
	g_free (*dest);
	*dest = g_value_dup_string (value);
}

/*
 * pk_repo_detail_set_property:
 **/
static void
pk_repo_detail_set_property (GObject *object, guint prop_id, const GValue *value, GParamSpec *pspec)
{
	PkRepoDetail *repo_detail = PK_REPO_DETAIL (object);
	PkRepoDetailPrivate *priv = GET_PRIVATE(repo_detail);

	switch (prop_id) {
	case PROP_REPO_ID:
		pk_repo_detail_set_string (&priv->repo_id, value);
		break;
	case PROP_NAME:
		pk_repo_detail_set_string (&priv->name, value);
		break;
	case PROP_ENABLED:
		priv->enabled = g_value_get_boolean (value);
		break;
	case PROP_VENDOR:
		pk_repo_detail_set_string (&priv->vendor, value);
		break;
	case PROP_HOMEPAGE:
		pk_repo_detail_set_string (&priv->homepage, value);
		break;
	case PROP_HELP_URL:
		pk_repo_detail_set_string (&priv->help_url, value);
		break;
	case PROP_URL:
		pk_repo_detail_set_string (&priv->url, value);
		break;
	case PROP_URL_HOST:
		pk_repo_detail_set_string (&priv->url_host, value);
		break;
	case PROP_SUGGESTED_PACKAGES:
		g_strfreev (priv->suggested_packages);
		priv->suggested_packages = g_value_dup_boxed (value);
		break;
	case PROP_KEY_FINGERPRINTS:
		g_strfreev (priv->key_fingerprints);
		priv->key_fingerprints = g_value_dup_boxed (value);
		break;
	case PROP_KEY_CHECKSUMS:
		g_strfreev (priv->key_checksums);
		priv->key_checksums = g_value_dup_boxed (value);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
		break;
	}
}

/*
 * pk_repo_detail_class_init:
 **/
static void
pk_repo_detail_class_init (PkRepoDetailClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);
	const GParamFlags flags = G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS;

	object_class->finalize = pk_repo_detail_finalize;
	object_class->get_property = pk_repo_detail_get_property;
	object_class->set_property = pk_repo_detail_set_property;

	/**
	 * PkRepoDetail:repo-id:
	 *
	 * Since: 0.5.4
	 */
	obj_properties[PROP_REPO_ID] = g_param_spec_string ("repo-id", NULL, NULL, NULL, flags);

	/**
	 * PkRepoDetail:name:
	 *
	 * The name of the repository, to be shown to the user.
	 *
	 * Since: 2.0.0
	 */
	obj_properties[PROP_NAME] = g_param_spec_string ("name", NULL, NULL, NULL, flags);

	/**
	 * PkRepoDetail:enabled:
	 *
	 * Since: 0.5.4
	 */
	obj_properties[PROP_ENABLED] = g_param_spec_boolean ("enabled", NULL, NULL, FALSE, flags);

	/**
	 * PkRepoDetail:vendor:
	 *
	 * The name of the organization that provides the repository.
	 *
	 * Since: 2.0.0
	 */
	obj_properties[PROP_VENDOR] = g_param_spec_string ("vendor", NULL, NULL, NULL, flags);

	/**
	 * PkRepoDetail:homepage:
	 *
	 * The website of the vendor of the repository.
	 *
	 * Since: 2.0.0
	 */
	obj_properties[PROP_HOMEPAGE] = g_param_spec_string ("homepage", NULL, NULL, NULL, flags);

	/**
	 * PkRepoDetail:help-url:
	 *
	 * A page of the vendor that explains which systems the repository
	 * supports.
	 *
	 * Since: 2.0.0
	 */
	obj_properties[PROP_HELP_URL] = g_param_spec_string ("help-url", NULL, NULL, NULL, flags);

	/**
	 * PkRepoDetail:url:
	 *
	 * The location that the packages of the repository are fetched from.
	 *
	 * Since: 2.0.0
	 */
	obj_properties[PROP_URL] = g_param_spec_string ("url", NULL, NULL, NULL, flags);

	/**
	 * PkRepoDetail:url-host:
	 *
	 * The host name of #PkRepoDetail:url.
	 *
	 * Since: 2.0.0
	 */
	obj_properties[PROP_URL_HOST] = g_param_spec_string ("url-host", NULL, NULL, NULL, flags);

	/**
	 * PkRepoDetail:suggested-packages:
	 *
	 * The names of the packages which the vendor suggests to install from
	 * the repository.
	 *
	 * Since: 2.0.0
	 */
	obj_properties[PROP_SUGGESTED_PACKAGES] = g_param_spec_boxed ("suggested-packages",
								      NULL,
								      NULL,
								      G_TYPE_STRV,
								      flags);

	/**
	 * PkRepoDetail:key-fingerprints:
	 *
	 * The fingerprints of the signing keys that are trusted for the
	 * repository.
	 *
	 * Since: 2.0.0
	 */
	obj_properties[PROP_KEY_FINGERPRINTS] = g_param_spec_boxed ("key-fingerprints",
								    NULL,
								    NULL,
								    G_TYPE_STRV,
								    flags);

	/**
	 * PkRepoDetail:key-checksums:
	 *
	 * The SHA-256 checksums of the data of the signing keys for which no
	 * fingerprint is known.
	 *
	 * Since: 2.0.0
	 */
	obj_properties[PROP_KEY_CHECKSUMS] = g_param_spec_boxed ("key-checksums",
								 NULL,
								 NULL,
								 G_TYPE_STRV,
								 flags);

	g_object_class_install_properties (object_class, PROP_LAST, obj_properties);
}

/*
 * pk_repo_detail_init:
 **/
static void
pk_repo_detail_init (PkRepoDetail *repo_detail)
{
	repo_detail->priv = GET_PRIVATE(repo_detail);
}

/*
 * pk_repo_detail_finalize:
 **/
static void
pk_repo_detail_finalize (GObject *object)
{
	PkRepoDetail *repo_detail = PK_REPO_DETAIL (object);
	PkRepoDetailPrivate *priv = GET_PRIVATE(repo_detail);

	g_clear_pointer (&priv->repo_id, g_free);
	g_clear_pointer (&priv->name, g_free);
	g_clear_pointer (&priv->vendor, g_free);
	g_clear_pointer (&priv->homepage, g_free);
	g_clear_pointer (&priv->help_url, g_free);
	g_clear_pointer (&priv->url, g_free);
	g_clear_pointer (&priv->url_host, g_free);
	g_clear_pointer (&priv->suggested_packages, g_strfreev);
	g_clear_pointer (&priv->key_fingerprints, g_strfreev);
	g_clear_pointer (&priv->key_checksums, g_strfreev);

	G_OBJECT_CLASS (pk_repo_detail_parent_class)->finalize (object);
}

/**
 * pk_repo_detail_new:
 *
 * Return value: a new #PkRepoDetail object.
 *
 * Since: 0.5.4
 **/
PkRepoDetail *
pk_repo_detail_new (void)
{
	PkRepoDetail *repo_detail;
	repo_detail = g_object_new (PK_TYPE_REPO_DETAIL, NULL);
	return PK_REPO_DETAIL (repo_detail);
}
