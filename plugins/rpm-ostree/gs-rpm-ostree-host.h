/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <gnome-software.h>

G_BEGIN_DECLS

/* A package of a deployment, or the package owning a file, as the rpm tools
 * of the host print it. @evr is %NULL for the owner of a file. */
typedef struct {
	gchar	*name;
	gchar	*evr;
	gchar	*nevra;
} GsRpmOstreeHostPackage;

/* The header of an .rpm file, as `rpm -qp` of the host prints it */
typedef struct {
	gchar	*name;
	gchar	*summary;
	gchar	*description;
	gchar	*nevra;
	gchar	*evr;
	gchar	*license;
	guint64	 size;
} GsRpmOstreeHostRpmFile;

void		 gs_rpm_ostree_host_package_free	(GsRpmOstreeHostPackage	*package);
void		 gs_rpm_ostree_host_rpm_file_free	(GsRpmOstreeHostRpmFile	*rpm_file);

G_DEFINE_AUTOPTR_CLEANUP_FUNC (GsRpmOstreeHostPackage, gs_rpm_ostree_host_package_free)
G_DEFINE_AUTOPTR_CLEANUP_FUNC (GsRpmOstreeHostRpmFile, gs_rpm_ostree_host_rpm_file_free)

GsRpmOstreeHostPackage	*gs_rpm_ostree_host_package_new_from_nevra
							(const gchar		*nevra);
GPtrArray	*gs_rpm_ostree_host_parse_package_list	(const gchar		*output);
GHashTable	*gs_rpm_ostree_host_parse_file_owners	(const gchar		*output);
GsRpmOstreeHostRpmFile *gs_rpm_ostree_host_parse_rpm_file
							(const gchar		*output);

GPtrArray	*gs_rpm_ostree_host_list_packages	(const gchar		*checksum,
							 GCancellable		*cancellable,
							 GError			**error);
GHashTable	*gs_rpm_ostree_host_find_file_owners	(GPtrArray		*filenames,
							 GCancellable		*cancellable,
							 GError			**error);
GsRpmOstreeHostRpmFile *gs_rpm_ostree_host_read_rpm_file
							(const gchar		*filename,
							 GCancellable		*cancellable,
							 GError			**error);
GDBusConnection	*gs_rpm_ostree_host_connect_transaction	(const gchar		*address,
							 GCancellable		*cancellable,
							 GError			**error);

G_END_DECLS
