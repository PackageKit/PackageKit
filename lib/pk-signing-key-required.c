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
 * PkSigningKeyRequired:
 *
 * A signing key that has to be trusted
 *
 * This GObject represents a signing key that a transaction needs, but that
 * is not trusted yet.
 * These objects represent single items of data from the transaction, and are
 * often present in lists (#PkResults) or just refcounted in client programs.
 */

#include "config.h"

#include <glib-object.h>

#include "pk-signing-key-required.h"

static void pk_signing_key_required_finalize (GObject *object);

/**
 * PkSigningKeyRequiredPrivate:
 *
 * Private #PkSigningKeyRequired data
 **/
struct _PkSigningKeyRequiredPrivate
{
	gchar *package_id;
	gchar *repo_id;
	gchar *key_url;
	gchar *key_userid;
	gchar *key_id;
	gchar *key_fingerprint;
	gchar *key_timestamp;
};

enum {
	PROP_0,
	PROP_PACKAGE_ID,
	PROP_REPO_ID,
	PROP_KEY_URL,
	PROP_KEY_USERID,
	PROP_KEY_ID,
	PROP_KEY_FINGERPRINT,
	PROP_KEY_TIMESTAMP,
	PROP_LAST
};

G_DEFINE_TYPE_WITH_PRIVATE (PkSigningKeyRequired, pk_signing_key_required, PK_TYPE_SOURCE)
#define GET_PRIVATE(o) (pk_signing_key_required_get_instance_private (o))

/*
 * pk_signing_key_required_get_property:
 **/
static void
pk_signing_key_required_get_property (GObject *object,
				      guint prop_id,
				      GValue *value,
				      GParamSpec *pspec)
{
	PkSigningKeyRequired *signing_key_required = PK_SIGNING_KEY_REQUIRED (object);
	PkSigningKeyRequiredPrivate *priv = GET_PRIVATE(signing_key_required);

	switch (prop_id) {
	case PROP_PACKAGE_ID:
		g_value_set_string (value, priv->package_id);
		break;
	case PROP_REPO_ID:
		g_value_set_string (value, priv->repo_id);
		break;
	case PROP_KEY_URL:
		g_value_set_string (value, priv->key_url);
		break;
	case PROP_KEY_USERID:
		g_value_set_string (value, priv->key_userid);
		break;
	case PROP_KEY_ID:
		g_value_set_string (value, priv->key_id);
		break;
	case PROP_KEY_FINGERPRINT:
		g_value_set_string (value, priv->key_fingerprint);
		break;
	case PROP_KEY_TIMESTAMP:
		g_value_set_string (value, priv->key_timestamp);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
		break;
	}
}

/*
 * pk_signing_key_required_set_property:
 **/
static void
pk_signing_key_required_set_property (GObject *object,
				      guint prop_id,
				      const GValue *value,
				      GParamSpec *pspec)
{
	PkSigningKeyRequired *signing_key_required = PK_SIGNING_KEY_REQUIRED (object);
	PkSigningKeyRequiredPrivate *priv = GET_PRIVATE(signing_key_required);

	switch (prop_id) {
	case PROP_PACKAGE_ID:
		g_free (priv->package_id);
		priv->package_id = g_value_dup_string (value);
		break;
	case PROP_REPO_ID:
		g_free (priv->repo_id);
		priv->repo_id = g_value_dup_string (value);
		break;
	case PROP_KEY_URL:
		g_free (priv->key_url);
		priv->key_url = g_value_dup_string (value);
		break;
	case PROP_KEY_USERID:
		g_free (priv->key_userid);
		priv->key_userid = g_value_dup_string (value);
		break;
	case PROP_KEY_ID:
		g_free (priv->key_id);
		priv->key_id = g_value_dup_string (value);
		break;
	case PROP_KEY_FINGERPRINT:
		g_free (priv->key_fingerprint);
		priv->key_fingerprint = g_value_dup_string (value);
		break;
	case PROP_KEY_TIMESTAMP:
		g_free (priv->key_timestamp);
		priv->key_timestamp = g_value_dup_string (value);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
		break;
	}
}

/*
 * pk_signing_key_required_class_init:
 **/
static void
pk_signing_key_required_class_init (PkSigningKeyRequiredClass *klass)
{
	GParamSpec *pspec;
	GObjectClass *object_class = G_OBJECT_CLASS (klass);
	object_class->finalize = pk_signing_key_required_finalize;
	object_class->get_property = pk_signing_key_required_get_property;
	object_class->set_property = pk_signing_key_required_set_property;

	/**
	 * PkSigningKeyRequired:package-id:
	 *
	 * Since: 2.0.0
	 */
	pspec = g_param_spec_string ("package-id",
				     NULL,
				     NULL,
				     NULL,
				     G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
	g_object_class_install_property (object_class, PROP_PACKAGE_ID, pspec);

	/**
	 * PkSigningKeyRequired:repo-id:
	 *
	 * Since: 2.0.0
	 */
	pspec = g_param_spec_string ("repo-id",
				     NULL,
				     NULL,
				     NULL,
				     G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
	g_object_class_install_property (object_class, PROP_REPO_ID, pspec);

	/**
	 * PkSigningKeyRequired:key-url:
	 *
	 * Since: 2.0.0
	 */
	pspec = g_param_spec_string ("key-url",
				     NULL,
				     NULL,
				     NULL,
				     G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
	g_object_class_install_property (object_class, PROP_KEY_URL, pspec);

	/**
	 * PkSigningKeyRequired:key-userid:
	 *
	 * Since: 2.0.0
	 */
	pspec = g_param_spec_string ("key-userid",
				     NULL,
				     NULL,
				     NULL,
				     G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
	g_object_class_install_property (object_class, PROP_KEY_USERID, pspec);

	/**
	 * PkSigningKeyRequired:key-id:
	 *
	 * Since: 2.0.0
	 */
	pspec = g_param_spec_string ("key-id",
				     NULL,
				     NULL,
				     NULL,
				     G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
	g_object_class_install_property (object_class, PROP_KEY_ID, pspec);

	/**
	 * PkSigningKeyRequired:key-fingerprint:
	 *
	 * Since: 2.0.0
	 */
	pspec = g_param_spec_string ("key-fingerprint",
				     NULL,
				     NULL,
				     NULL,
				     G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
	g_object_class_install_property (object_class, PROP_KEY_FINGERPRINT, pspec);

	/**
	 * PkSigningKeyRequired:key-timestamp:
	 *
	 * Since: 2.0.0
	 */
	pspec = g_param_spec_string ("key-timestamp",
				     NULL,
				     NULL,
				     NULL,
				     G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
	g_object_class_install_property (object_class, PROP_KEY_TIMESTAMP, pspec);
}

/*
 * pk_signing_key_required_init:
 **/
static void
pk_signing_key_required_init (PkSigningKeyRequired *signing_key_required)
{
	signing_key_required->priv = GET_PRIVATE(signing_key_required);
}

/*
 * pk_signing_key_required_finalize:
 **/
static void
pk_signing_key_required_finalize (GObject *object)
{
	PkSigningKeyRequired *signing_key_required = PK_SIGNING_KEY_REQUIRED (object);
	PkSigningKeyRequiredPrivate *priv = GET_PRIVATE(signing_key_required);

	g_clear_pointer (&priv->package_id, g_free);
	g_clear_pointer (&priv->repo_id, g_free);
	g_clear_pointer (&priv->key_url, g_free);
	g_clear_pointer (&priv->key_userid, g_free);
	g_clear_pointer (&priv->key_id, g_free);
	g_clear_pointer (&priv->key_fingerprint, g_free);
	g_clear_pointer (&priv->key_timestamp, g_free);

	G_OBJECT_CLASS (pk_signing_key_required_parent_class)->finalize (object);
}

/**
 * pk_signing_key_required_new:
 *
 * Return value: a new #PkSigningKeyRequired object.
 *
 * Since: 2.0.0
 **/
PkSigningKeyRequired *
pk_signing_key_required_new (void)
{
	PkSigningKeyRequired *signing_key_required;
	signing_key_required = g_object_new (PK_TYPE_SIGNING_KEY_REQUIRED, NULL);
	return PK_SIGNING_KEY_REQUIRED (signing_key_required);
}
