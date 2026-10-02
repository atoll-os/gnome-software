/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include <gio/gio.h>

#include "gs-app-handle.h"
#include "gs-enums.h"

struct _GsAppHandle {
	GObject		 parent_instance;

	GRefString	*key;		/* (owned) */
	GsAppRecord	*record;	/* (owned) (nullable) */
	GRefString	*moved_to;	/* (owned) (nullable) */
	GsNeedEntry	*need;		/* (owned) (nullable) */

	/* the derived values, as last notified */
	GsAppState	 state;
	guint		 progress;
	GsAppActions	 actions;
};

G_DEFINE_TYPE (GsAppHandle, gs_app_handle, G_TYPE_OBJECT)

typedef enum {
	PROP_KEY = 1,
	PROP_NAME,
	PROP_SUMMARY,
	PROP_DESCRIPTION,
	PROP_LICENSE,
	PROP_DEVELOPER,
	PROP_ORIGIN_UI,
	PROP_ICONS,
	PROP_VERSION,
	PROP_UPDATE_VERSION,
	PROP_SIZE_INSTALLED,
	PROP_SIZE_DOWNLOAD,
	PROP_SIZE_USER_DATA,
	PROP_SIZE_CACHE_DATA,
	PROP_SIZE_DOWNLOAD_DEPENDENCIES,
	PROP_STATE,
	PROP_PROGRESS,
	PROP_ACTIONS,
	PROP_KIND,
	PROP_QUIRK,
	PROP_PERMISSIONS,
	PROP_RATING,
	PROP_RELATIONS,
	PROP_CONTENT_RATING,
	PROP_URLS,
	PROP_MOVED_TO,
	PROP_NEED,
} GsAppHandleProperty;

static GParamSpec *obj_props[PROP_NEED + 1] = { NULL, };

/* The string fields of the metadata part, compared by value on commit. */
static const struct {
	GsAppHandleProperty	 prop;
	gsize			 offset;
} meta_strings[] = {
	{ PROP_NAME, G_STRUCT_OFFSET (GsAppMeta, name) },
	{ PROP_SUMMARY, G_STRUCT_OFFSET (GsAppMeta, summary) },
	{ PROP_DESCRIPTION, G_STRUCT_OFFSET (GsAppMeta, description) },
	{ PROP_LICENSE, G_STRUCT_OFFSET (GsAppMeta, license) },
	{ PROP_DEVELOPER, G_STRUCT_OFFSET (GsAppMeta, developer) },
	{ PROP_ORIGIN_UI, G_STRUCT_OFFSET (GsAppMeta, origin_ui) },
};

static const GsAppMeta *
meta_of (const GsAppRecord *record)
{
	return (record != NULL) ? record->meta : NULL;
}

static const GsAppInstall *
install_of (const GsAppRecord *record)
{
	return (record != NULL) ? record->install : NULL;
}

static const gchar *
meta_string (const GsAppMeta *meta,
	     gsize            offset)
{
	if (meta == NULL)
		return NULL;
	return G_STRUCT_MEMBER (const gchar *, meta, offset);
}

static const gchar *
handle_meta_string (GsAppHandle         *self,
		    GsAppHandleProperty  prop)
{
	for (gsize i = 0; i < G_N_ELEMENTS (meta_strings); i++) {
		if (meta_strings[i].prop == prop)
			return meta_string (meta_of (self->record), meta_strings[i].offset);
	}
	g_return_val_if_reached (NULL);
}

static GRefString *
install_version (const GsAppInstall *install,
		 gboolean            update)
{
	if (install == NULL)
		return NULL;
	return update ? install->update_version : install->version;
}

static guint64
install_size (const GsAppInstall *install,
	      GsSizeKind          kind)
{
	if (install == NULL)
		return 0;
	switch (kind) {
	case GS_SIZE_KIND_DOWNLOAD:
		return install->size_download;
	case GS_SIZE_KIND_USER_DATA:
		return install->size_user_data;
	case GS_SIZE_KIND_CACHE_DATA:
		return install->size_cache_data;
	case GS_SIZE_KIND_INSTALLED:
	default:
		return install->size_installed;
	}
}

/* The download size of the dependencies, 0 unless it is known */
static GsSizeType
install_size_dependencies (const GsAppInstall *install,
			   guint64            *out_size)
{
	if (install == NULL || install->size_download_dependencies_type == GS_SIZE_TYPE_UNKNOWN) {
		*out_size = 0;
		return GS_SIZE_TYPE_UNKNOWN;
	}
	*out_size = install->size_download_dependencies;
	return install->size_download_dependencies_type;
}

static AsComponentKind
record_kind (const GsAppRecord *record)
{
	return (record != NULL) ? record->kind : AS_COMPONENT_KIND_UNKNOWN;
}

static gboolean
icons_equal (GPtrArray *a,
	     GPtrArray *b)
{
	if (a == b)
		return TRUE;
	if (a == NULL || b == NULL || a->len != b->len)
		return FALSE;
	for (guint i = 0; i < a->len; i++) {
		if (!g_icon_equal (g_ptr_array_index (a, i), g_ptr_array_index (b, i)))
			return FALSE;
	}
	return TRUE;
}

static void
notify (GsAppHandle         *self,
	GsAppHandleProperty  prop)
{
	g_object_notify_by_pspec (G_OBJECT (self), obj_props[prop]);
}

/* Notifies the metadata fields which differ between @old and @new. */
static void
notify_meta (GsAppHandle     *self,
	     const GsAppMeta *old,
	     const GsAppMeta *new)
{
	if (old == new)
		return;

	for (gsize i = 0; i < G_N_ELEMENTS (meta_strings); i++) {
		if (g_strcmp0 (meta_string (old, meta_strings[i].offset),
			       meta_string (new, meta_strings[i].offset)) != 0)
			notify (self, meta_strings[i].prop);
	}
	if (!icons_equal (old != NULL ? old->icons : NULL, new != NULL ? new->icons : NULL))
		notify (self, PROP_ICONS);

	if ((old != NULL ? old->quirk : 0) != (new != NULL ? new->quirk : 0))
		notify (self, PROP_QUIRK);

	/* the sealed permissions object is replaced, never modified in place
	 * (gs-app-record.c, meta_merge_into()), so a pointer compare is enough;
	 * so are the relations, the content rating and the URLs */
	if ((old != NULL ? old->permissions : NULL) != (new != NULL ? new->permissions : NULL))
		notify (self, PROP_PERMISSIONS);
	if ((old != NULL ? old->rating : -1) != (new != NULL ? new->rating : -1))
		notify (self, PROP_RATING);
	if ((old != NULL ? old->relations : NULL) != (new != NULL ? new->relations : NULL))
		notify (self, PROP_RELATIONS);
	if ((old != NULL ? old->content_rating : NULL) != (new != NULL ? new->content_rating : NULL))
		notify (self, PROP_CONTENT_RATING);
	if ((old != NULL ? old->urls : NULL) != (new != NULL ? new->urls : NULL))
		notify (self, PROP_URLS);
}

/* Notifies the install fields which differ between @old and @new. */
static void
notify_install (GsAppHandle        *self,
		const GsAppInstall *old,
		const GsAppInstall *new)
{
	if (old == new)
		return;

	if (g_strcmp0 (install_version (old, FALSE), install_version (new, FALSE)) != 0)
		notify (self, PROP_VERSION);
	if (g_strcmp0 (install_version (old, TRUE), install_version (new, TRUE)) != 0)
		notify (self, PROP_UPDATE_VERSION);
	if (install_size (old, GS_SIZE_KIND_INSTALLED) != install_size (new, GS_SIZE_KIND_INSTALLED))
		notify (self, PROP_SIZE_INSTALLED);
	if (install_size (old, GS_SIZE_KIND_DOWNLOAD) != install_size (new, GS_SIZE_KIND_DOWNLOAD))
		notify (self, PROP_SIZE_DOWNLOAD);
	if (install_size (old, GS_SIZE_KIND_USER_DATA) != install_size (new, GS_SIZE_KIND_USER_DATA))
		notify (self, PROP_SIZE_USER_DATA);
	if (install_size (old, GS_SIZE_KIND_CACHE_DATA) != install_size (new, GS_SIZE_KIND_CACHE_DATA))
		notify (self, PROP_SIZE_CACHE_DATA);
	{
		guint64 old_size, new_size;
		GsSizeType old_type = install_size_dependencies (old, &old_size);
		GsSizeType new_type = install_size_dependencies (new, &new_size);

		if (old_type != new_type || old_size != new_size)
			notify (self, PROP_SIZE_DOWNLOAD_DEPENDENCIES);
	}
}

static void
gs_app_handle_get_property (GObject    *object,
			    guint       prop_id,
			    GValue     *value,
			    GParamSpec *pspec)
{
	GsAppHandle *self = GS_APP_HANDLE (object);

	switch ((GsAppHandleProperty) prop_id) {
	case PROP_KEY:
		g_value_set_string (value, self->key);
		break;
	case PROP_NAME:
	case PROP_SUMMARY:
	case PROP_DESCRIPTION:
	case PROP_LICENSE:
	case PROP_DEVELOPER:
	case PROP_ORIGIN_UI:
		g_value_set_string (value, handle_meta_string (self, prop_id));
		break;
	case PROP_ICONS:
		g_value_set_boxed (value, gs_app_handle_get_icons (self));
		break;
	case PROP_VERSION:
		g_value_set_string (value, install_version (install_of (self->record), FALSE));
		break;
	case PROP_UPDATE_VERSION:
		g_value_set_string (value, install_version (install_of (self->record), TRUE));
		break;
	case PROP_SIZE_INSTALLED:
		g_value_set_uint64 (value, install_size (install_of (self->record), GS_SIZE_KIND_INSTALLED));
		break;
	case PROP_SIZE_DOWNLOAD:
		g_value_set_uint64 (value, install_size (install_of (self->record), GS_SIZE_KIND_DOWNLOAD));
		break;
	case PROP_SIZE_USER_DATA:
		g_value_set_uint64 (value, install_size (install_of (self->record), GS_SIZE_KIND_USER_DATA));
		break;
	case PROP_SIZE_CACHE_DATA:
		g_value_set_uint64 (value, install_size (install_of (self->record), GS_SIZE_KIND_CACHE_DATA));
		break;
	case PROP_SIZE_DOWNLOAD_DEPENDENCIES: {
		guint64 size;

		install_size_dependencies (install_of (self->record), &size);
		g_value_set_uint64 (value, size);
		break;
	}
	case PROP_STATE:
		g_value_set_enum (value, self->state);
		break;
	case PROP_PROGRESS:
		g_value_set_uint (value, self->progress);
		break;
	case PROP_ACTIONS:
		g_value_set_uint (value, self->actions);
		break;
	case PROP_KIND:
		g_value_set_uint (value, record_kind (self->record));
		break;
	case PROP_QUIRK:
		g_value_set_uint64 (value, meta_of (self->record) != NULL ? meta_of (self->record)->quirk : 0);
		break;
	case PROP_PERMISSIONS:
		g_value_set_object (value, meta_of (self->record) != NULL ? meta_of (self->record)->permissions : NULL);
		break;
	case PROP_RATING:
		g_value_set_int (value, meta_of (self->record) != NULL ? meta_of (self->record)->rating : -1);
		break;
	case PROP_RELATIONS:
		g_value_set_boxed (value, meta_of (self->record) != NULL ? meta_of (self->record)->relations : NULL);
		break;
	case PROP_CONTENT_RATING:
		g_value_set_object (value, meta_of (self->record) != NULL ? meta_of (self->record)->content_rating : NULL);
		break;
	case PROP_URLS:
		g_value_set_boxed (value, meta_of (self->record) != NULL ? meta_of (self->record)->urls : NULL);
		break;
	case PROP_MOVED_TO:
		g_value_set_string (value, self->moved_to);
		break;
	case PROP_NEED:
		g_value_set_pointer (value, self->need);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
		break;
	}
}

static void
gs_app_handle_finalize (GObject *object)
{
	GsAppHandle *self = GS_APP_HANDLE (object);

	g_clear_pointer (&self->key, g_ref_string_release);
	g_clear_pointer (&self->record, gs_app_record_unref);
	g_clear_pointer (&self->moved_to, g_ref_string_release);
	g_clear_pointer (&self->need, gs_request_unref);

	G_OBJECT_CLASS (gs_app_handle_parent_class)->finalize (object);
}

static GParamSpec *
string_property (const gchar *name)
{
	return g_param_spec_string (name, NULL, NULL, NULL,
				    G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);
}

static GParamSpec *
uint64_property (const gchar *name)
{
	return g_param_spec_uint64 (name, NULL, NULL, 0, G_MAXUINT64, 0,
				    G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);
}

static void
gs_app_handle_class_init (GsAppHandleClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);

	object_class->get_property = gs_app_handle_get_property;
	object_class->finalize = gs_app_handle_finalize;

	/**
	 * GsAppHandle:key:
	 *
	 * The key; it never changes.
	 */
	obj_props[PROP_KEY] = g_param_spec_string ("key", NULL, NULL, NULL,
						   G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

	/* the metadata part; %NULL until read */
	obj_props[PROP_NAME] = string_property ("name");
	obj_props[PROP_SUMMARY] = string_property ("summary");
	obj_props[PROP_DESCRIPTION] = string_property ("description");
	obj_props[PROP_LICENSE] = string_property ("license");
	obj_props[PROP_DEVELOPER] = string_property ("developer");
	obj_props[PROP_ORIGIN_UI] = string_property ("origin-ui");

	/**
	 * GsAppHandle:icons: (type GPtrArray(GIcon))
	 *
	 * The metadata part's icons: an array shared with the record, never
	 * modified. Reading the property takes a reference to the array;
	 * gs_app_handle_get_icons() borrows it. It also notifies when the
	 * icon downloader has the icons of the app on disk, so they can be
	 * drawn now (%GS_MSG_ICON_READY), although the array is the same.
	 */
	obj_props[PROP_ICONS] = g_param_spec_boxed ("icons", NULL, NULL,
						    G_TYPE_PTR_ARRAY,
						    G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);

	/* the install part; %NULL or 0 until something reported presence */
	obj_props[PROP_VERSION] = string_property ("version");
	obj_props[PROP_UPDATE_VERSION] = string_property ("update-version");
	obj_props[PROP_SIZE_INSTALLED] = uint64_property ("size-installed");
	obj_props[PROP_SIZE_DOWNLOAD] = uint64_property ("size-download");
	obj_props[PROP_SIZE_USER_DATA] = uint64_property ("size-user-data");
	obj_props[PROP_SIZE_CACHE_DATA] = uint64_property ("size-cache-data");

	/**
	 * GsAppHandle:size-download-dependencies:
	 *
	 * The download size of the runtime and related apps which are not
	 * installed, as #GsApp:size-download-dependencies has it; 0 also
	 * while it is unknown, see
	 * gs_app_handle_get_size_download_dependencies_or_app().
	 */
	obj_props[PROP_SIZE_DOWNLOAD_DEPENDENCIES] = uint64_property ("size-download-dependencies");

	/**
	 * GsAppHandle:state:
	 *
	 * The state the app shows, derived from the record and the active
	 * job (gs_compute_state()).
	 */
	obj_props[PROP_STATE] = g_param_spec_enum ("state", NULL, NULL,
						   GS_TYPE_APP_STATE, GS_APP_STATE_UNKNOWN,
						   G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);

	/**
	 * GsAppHandle:progress:
	 *
	 * The progress the app shows, 0–100 or %GS_OP_PROGRESS_UNKNOWN
	 * (gs_compute_progress()).
	 */
	obj_props[PROP_PROGRESS] = g_param_spec_uint ("progress", NULL, NULL,
						      0, G_MAXUINT, GS_OP_PROGRESS_UNKNOWN,
						      G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);

	/**
	 * GsAppHandle:actions:
	 *
	 * What the app offers, a #GsAppActions bitfield (gs_compute_actions()).
	 */
	obj_props[PROP_ACTIONS] = g_param_spec_uint ("actions", NULL, NULL,
						     0, G_MAXUINT, GS_APP_ACTIONS_NONE,
						     G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);

	/**
	 * GsAppHandle:kind:
	 *
	 * The #AsComponentKind, as #GsApp:kind has it.
	 */
	obj_props[PROP_KIND] = g_param_spec_uint ("kind", NULL, NULL,
						  AS_COMPONENT_KIND_UNKNOWN, AS_COMPONENT_KIND_LAST,
						  AS_COMPONENT_KIND_UNKNOWN,
						  G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);

	/**
	 * GsAppHandle:quirk:
	 *
	 * The metadata part's #GsAppQuirk bitmask, as #GsApp's own quirk field
	 * has it (added cheaply for gs-app-context-bar.c and
	 * gs-safety-context-dialog.c, which only ever read
	 * %GS_APP_QUIRK_PROVENANCE and %GS_APP_QUIRK_DEVELOPER_VERIFIED).
	 */
	obj_props[PROP_QUIRK] = uint64_property ("quirk");

	/**
	 * GsAppHandle:permissions: (nullable)
	 *
	 * The metadata part's sealed permissions object; already part of the
	 * record (gs-app-record.h), just not notified on its own until now.
	 */
	obj_props[PROP_PERMISSIONS] = g_param_spec_object ("permissions", NULL, NULL,
							   GS_TYPE_APP_PERMISSIONS,
							   G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);

	/**
	 * GsAppHandle:rating:
	 *
	 * The metadata part's rating, 0–100 from the review ratings, or -1 if
	 * unknown.
	 */
	obj_props[PROP_RATING] = g_param_spec_int ("rating", NULL, NULL,
						   -1, 100, -1,
						   G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);

	/**
	 * GsAppHandle:relations: (type GPtrArray(AsRelation))
	 *
	 * The metadata part's relations, as the hardware an app supports or
	 * requires; shared with the record, never modified.
	 */
	obj_props[PROP_RELATIONS] = g_param_spec_boxed ("relations", NULL, NULL,
							G_TYPE_PTR_ARRAY,
							G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);

	/**
	 * GsAppHandle:content-rating:
	 *
	 * The metadata part's content rating; never modified.
	 */
	obj_props[PROP_CONTENT_RATING] = g_param_spec_object ("content-rating", NULL, NULL,
							      AS_TYPE_CONTENT_RATING,
							      G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);

	/**
	 * GsAppHandle:urls: (type GPtrArray(utf8))
	 *
	 * The metadata part's URLs, %AS_URL_KIND_LAST of them by #AsUrlKind,
	 * each nullable, or %NULL without any; shared with the record, never
	 * modified. gs_app_handle_get_url_or_app() reads one.
	 */
	obj_props[PROP_URLS] = g_param_spec_boxed ("urls", NULL, NULL,
						   G_TYPE_PTR_ARRAY,
						   G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);

	/**
	 * GsAppHandle:moved-to: (nullable)
	 *
	 * The key the store's object of the handle's key moved to, as when a
	 * refine gave the app its origin (%GS_MSG_KEY_MOVED); %NULL if it did
	 * not. The handle keeps its key: a widget follows the move by taking
	 * the handle of its app's key again, gs_store_bind_handle(), which
	 * resolves the whole chain of moves.
	 */
	obj_props[PROP_MOVED_TO] = string_property ("moved-to");

	/**
	 * GsAppHandle:need: (type gpointer)
	 *
	 * What the needs of views know of the key (#GsNeedEntry), as of the
	 * last commit; notified when a commit replaced it. A view reads the
	 * status of the fields it needs with gs_app_handle_get_need_status().
	 */
	obj_props[PROP_NEED] = g_param_spec_pointer ("need", NULL, NULL,
						     G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);

	g_object_class_install_properties (object_class, G_N_ELEMENTS (obj_props), obj_props);
}

static void
gs_app_handle_init (GsAppHandle *self)
{
	self->state = GS_APP_STATE_UNKNOWN;
	self->progress = GS_OP_PROGRESS_UNKNOWN;
	self->actions = GS_APP_ACTIONS_NONE;
}

/**
 * gs_app_handle_new:
 * @key: the key
 * @record: (nullable): its current record
 * @job: (nullable): its active job
 * @op: (nullable): the job's operation on @key
 *
 * Creates a handle; only #GsStore does, see gs_store_get_handle(). Main
 * thread only.
 *
 * Returns: (transfer full): a new #GsAppHandle
 */
GsAppHandle *
gs_app_handle_new (GRefString        *key,
		   const GsAppRecord *record,
		   const GsJobRecord *job,
		   const GsOpState   *op)
{
	GsAppHandle *self;

	g_return_val_if_fail (key != NULL, NULL);

	self = g_object_new (GS_TYPE_APP_HANDLE, NULL);
	self->key = g_ref_string_acquire (key);
	if (record != NULL)
		self->record = gs_app_record_ref ((GsAppRecord *) record);
	self->state = gs_compute_state (record, job, op);
	self->progress = gs_compute_progress (job, op);
	self->actions = gs_compute_actions (record, job, op);
	return self;
}

/**
 * gs_app_handle_update:
 * @self: a #GsAppHandle
 * @record: (nullable): the key's record after a commit
 * @job: (nullable): its active job
 * @op: (nullable): the job's operation on the key
 *
 * Swaps the record, derives the values again and notifies each property
 * whose value changed, all in one freeze/thaw pair. Only #GsStore calls
 * this, on the main thread, for the keys a commit changed.
 */
void
gs_app_handle_update (GsAppHandle       *self,
		      const GsAppRecord *record,
		      const GsJobRecord *job,
		      const GsOpState   *op)
{
	g_autoptr(GsAppRecord) old = NULL;
	GsAppState state;
	guint progress;
	GsAppActions actions;

	g_return_if_fail (GS_IS_APP_HANDLE (self));
	g_assert (g_main_context_is_owner (g_main_context_default ()));

	old = g_steal_pointer (&self->record);
	if (record != NULL)
		self->record = gs_app_record_ref ((GsAppRecord *) record);

	state = gs_compute_state (record, job, op);
	progress = gs_compute_progress (job, op);
	actions = gs_compute_actions (record, job, op);

	g_object_freeze_notify (G_OBJECT (self));

	if (old != record) {
		notify_meta (self, meta_of (old), meta_of (record));
		notify_install (self, install_of (old), install_of (record));
		if (record_kind (old) != record_kind (record))
			notify (self, PROP_KIND);
	}
	if (state != self->state) {
		self->state = state;
		notify (self, PROP_STATE);
	}
	if (progress != self->progress) {
		self->progress = progress;
		notify (self, PROP_PROGRESS);
	}
	if (actions != self->actions) {
		self->actions = actions;
		notify (self, PROP_ACTIONS);
	}

	g_object_thaw_notify (G_OBJECT (self));
}

GRefString *
gs_app_handle_get_key (GsAppHandle *self)
{
	g_return_val_if_fail (GS_IS_APP_HANDLE (self), NULL);

	return self->key;
}

/**
 * gs_app_handle_get_moved_to:
 * @self: a #GsAppHandle
 *
 * Returns: (transfer none) (nullable): the value of #GsAppHandle:moved-to
 */
GRefString *
gs_app_handle_get_moved_to (GsAppHandle *self)
{
	g_return_val_if_fail (GS_IS_APP_HANDLE (self), NULL);

	return self->moved_to;
}

/**
 * gs_app_handle_set_moved_to:
 * @self: a #GsAppHandle
 * @moved_to: (nullable): the key the object of the handle's key moved to
 *
 * Sets #GsAppHandle:moved-to, notifying it if it changed. Only #GsStore
 * calls this, on the main thread, for the keys whose forward a commit
 * changed.
 */
void
gs_app_handle_set_moved_to (GsAppHandle *self,
			    GRefString  *moved_to)
{
	g_return_if_fail (GS_IS_APP_HANDLE (self));
	g_assert (g_main_context_is_owner (g_main_context_default ()));

	/* interned, so compared by pointer */
	if (self->moved_to == moved_to)
		return;
	g_clear_pointer (&self->moved_to, g_ref_string_release);
	if (moved_to != NULL)
		self->moved_to = g_ref_string_acquire (moved_to);
	notify (self, PROP_MOVED_TO);
}

/**
 * gs_app_handle_icons_ready:
 * @self: a #GsAppHandle
 *
 * Notifies #GsAppHandle:icons: the icons of the app can be drawn now. Only
 * #GsStore calls this, on the main thread, for the keys of the commit's
 * %GS_MSG_ICON_READY messages.
 */
void
gs_app_handle_icons_ready (GsAppHandle *self)
{
	g_return_if_fail (GS_IS_APP_HANDLE (self));
	g_assert (g_main_context_is_owner (g_main_context_default ()));

	notify (self, PROP_ICONS);
}

/**
 * gs_app_handle_set_need:
 * @self: a #GsAppHandle
 * @need: (nullable): what the needs know of the handle's key
 *
 * Sets #GsAppHandle:need, notifying it if it changed. Only #GsStore calls
 * this, on the main thread, for the keys a commit changed.
 */
void
gs_app_handle_set_need (GsAppHandle       *self,
			const GsNeedEntry *need)
{
	g_return_if_fail (GS_IS_APP_HANDLE (self));
	g_assert (g_main_context_is_owner (g_main_context_default ()));

	/* entries are replaced, never modified, so compared by pointer */
	if (self->need == need)
		return;
	g_clear_pointer (&self->need, gs_request_unref);
	if (need != NULL)
		self->need = gs_request_ref ((GsRequest *) need);
	notify (self, PROP_NEED);
}

/**
 * gs_app_handle_get_need_status:
 * @self: a #GsAppHandle
 * @flags: the fields a view needs of the app
 *
 * What the view shows of @flags (ARCHITECTURE.md, 6.6): a spinner only
 * while they are %GS_NEED_STATUS_LOADING. Notified as
 * #GsAppHandle:need.
 *
 * Returns: the status of @flags
 */
GsNeedStatus
gs_app_handle_get_need_status (GsAppHandle                *self,
			       GsPluginRefineRequireFlags  flags)
{
	g_return_val_if_fail (GS_IS_APP_HANDLE (self), GS_NEED_STATUS_NEVER);

	return gs_need_entry_get_status (self->need, flags);
}

/**
 * gs_app_handle_get_record:
 * @self: a #GsAppHandle
 *
 * Returns: (transfer none) (nullable): the key's current record, or %NULL
 *   if the store has none yet; valid until the next commit
 */
const GsAppRecord *
gs_app_handle_get_record (GsAppHandle *self)
{
	g_return_val_if_fail (GS_IS_APP_HANDLE (self), NULL);

	return self->record;
}

GsAppState
gs_app_handle_get_state (GsAppHandle *self)
{
	g_return_val_if_fail (GS_IS_APP_HANDLE (self), GS_APP_STATE_UNKNOWN);

	return self->state;
}

guint
gs_app_handle_get_progress (GsAppHandle *self)
{
	g_return_val_if_fail (GS_IS_APP_HANDLE (self), GS_OP_PROGRESS_UNKNOWN);

	return self->progress;
}

/**
 * gs_app_handle_is_known:
 * @self: (nullable): a #GsAppHandle
 *
 * Whether the store knows the handle's app: it has a record of it, or an
 * operation of it runs or waits.
 *
 * Returns: %TRUE if the handle's state is the one to show
 */
gboolean
gs_app_handle_is_known (GsAppHandle *self)
{
	return self != NULL &&
	       (self->record != NULL || (self->actions & GS_APP_ACTIONS_CANCEL));
}

/**
 * gs_app_handle_state_to_show:
 * @self: (nullable): the #GsAppHandle of @app
 * @app: a #GsApp
 *
 * The state a widget shows for @app: the one the store derived, so never a
 * transient state left behind (ARCHITECTURE.md, 8.4), or the object's own
 * while the store does not know the app yet.
 *
 * Returns: a #GsAppState
 */
GsAppState
gs_app_handle_state_to_show (GsAppHandle *self,
			     GsApp       *app)
{
	if (gs_app_handle_is_known (self))
		return self->state;
	return gs_app_get_state (app);
}

/**
 * gs_app_handle_progress_to_show:
 * @self: (nullable): the #GsAppHandle of @app
 * @app: a #GsApp
 *
 * The progress a widget shows for @app, as gs_app_handle_state_to_show().
 *
 * Returns: a percentage, or %GS_APP_PROGRESS_UNKNOWN
 */
guint
gs_app_handle_progress_to_show (GsAppHandle *self,
				GsApp       *app)
{
	if (gs_app_handle_is_known (self))
		return self->progress;
	return gs_app_get_progress (app);
}

GsAppActions
gs_app_handle_get_actions (GsAppHandle *self)
{
	g_return_val_if_fail (GS_IS_APP_HANDLE (self), GS_APP_ACTIONS_NONE);

	return self->actions;
}

/**
 * gs_app_handle_get_icons:
 * @self: a #GsAppHandle
 *
 * Returns: (transfer none) (nullable) (element-type GIcon): the icons of
 *   the metadata part, shared and never modified; valid until the next
 *   commit
 */
GPtrArray *
gs_app_handle_get_icons (GsAppHandle *self)
{
	const GsAppMeta *meta;

	g_return_val_if_fail (GS_IS_APP_HANDLE (self), NULL);

	meta = meta_of (self->record);
	return (meta != NULL) ? meta->icons : NULL;
}

/**
 * gs_app_handle_has_quirk_or_app:
 * @self: (nullable): the #GsAppHandle of @app
 * @app: a #GsApp
 * @quirk: the quirk to test for
 *
 * Whether @quirk is set, preferring the record's quirk bitmask once the
 * store has read the key's metadata, and @app's own otherwise
 * (ARCHITECTURE.md, 9.4): a record only install facts reached knows no
 * quirks.
 *
 * Returns: %TRUE if @quirk is set
 */
gboolean
gs_app_handle_has_quirk_or_app (GsAppHandle *self,
				GsApp       *app,
				GsAppQuirk   quirk)
{
	const GsAppMeta *meta = meta_of ((self != NULL) ? self->record : NULL);

	if (meta != NULL && !meta->unread)
		return (meta->quirk & quirk) != 0;
	return gs_app_has_quirk (app, quirk);
}

/**
 * gs_app_handle_get_size_or_app:
 * @self: (nullable): the #GsAppHandle of @app
 * @app: a #GsApp
 * @kind: which of the install part's four size fields to read
 * @out_size: (out): the size in bytes
 *
 * One of the install part's size fields, preferring the store's record once
 * it has a size in its install part, and @app's own otherwise
 * (ARCHITECTURE.md, 9.4) — including while the record exists but has no
 * install part yet (`install == NULL` until something reports presence).
 * The record holds only valid, non-zero sizes (0 is unknown), so a size
 * which is known to be 0, or unknowable, comes from @app.
 *
 * Returns: a #GsSizeType
 */
GsSizeType
gs_app_handle_get_size_or_app (GsAppHandle *self,
			       GsApp       *app,
			       GsSizeKind   kind,
			       guint64     *out_size)
{
	const GsAppInstall *install = install_of ((self != NULL) ? self->record : NULL);
	guint64 size = install_size (install, kind);

	if (size > 0) {
		*out_size = size;
		return GS_SIZE_TYPE_VALID;
	}
	switch (kind) {
	case GS_SIZE_KIND_DOWNLOAD:
		return gs_app_get_size_download (app, out_size);
	case GS_SIZE_KIND_USER_DATA:
		return gs_app_get_size_user_data (app, out_size);
	case GS_SIZE_KIND_CACHE_DATA:
		return gs_app_get_size_cache_data (app, out_size);
	case GS_SIZE_KIND_INSTALLED:
	default:
		return gs_app_get_size_installed (app, out_size);
	}
}

/**
 * gs_app_handle_get_size_download_dependencies_or_app:
 * @self: (nullable): the #GsAppHandle of @app
 * @app: a #GsApp
 * @out_size: (out): the size in bytes
 *
 * The download size of the runtime and related apps which are not
 * installed, from the store's record once a job which asked for sizes put
 * it there, and from @app otherwise (ARCHITECTURE.md, 9.4). Unlike the
 * other sizes, a valid size may be 0: nothing more to download.
 *
 * Returns: a #GsSizeType
 */
GsSizeType
gs_app_handle_get_size_download_dependencies_or_app (GsAppHandle *self,
						     GsApp       *app,
						     guint64     *out_size)
{
	const GsAppInstall *install = install_of ((self != NULL) ? self->record : NULL);
	GsSizeType type = install_size_dependencies (install, out_size);

	if (type != GS_SIZE_TYPE_UNKNOWN)
		return type;
	return gs_app_get_size_download_dependencies (app, out_size);
}

/**
 * gs_app_handle_dup_permissions_or_app:
 * @self: (nullable): the #GsAppHandle of @app
 * @app: a #GsApp
 *
 * The record's permissions, once the store has them, or @app's own
 * otherwise (ARCHITECTURE.md, 9.4). The record keeps only sealed
 * permissions, so a record without any does not say the app has none.
 *
 * Returns: (transfer full) (nullable): the permissions
 */
GsAppPermissions *
gs_app_handle_dup_permissions_or_app (GsAppHandle *self,
				      GsApp       *app)
{
	const GsAppMeta *meta = meta_of ((self != NULL) ? self->record : NULL);

	if (meta != NULL && meta->permissions != NULL)
		return g_object_ref (meta->permissions);
	return gs_app_dup_permissions (app);
}

/**
 * gs_app_handle_get_rating_or_app:
 * @self: (nullable): the #GsAppHandle of @app
 * @app: a #GsApp
 *
 * The record's rating, once the store has one, or @app's own otherwise
 * (ARCHITECTURE.md, 9.4).
 *
 * Returns: the rating, 0–100, or -1 if unknown
 */
gint
gs_app_handle_get_rating_or_app (GsAppHandle *self,
				 GsApp       *app)
{
	const GsAppMeta *meta = meta_of ((self != NULL) ? self->record : NULL);

	if (meta != NULL && meta->rating >= 0)
		return meta->rating;
	return gs_app_get_rating (app);
}

/**
 * gs_app_handle_dup_relations_or_app:
 * @self: (nullable): the #GsAppHandle of @app
 * @app: a #GsApp
 *
 * The record's relations, once the store has them, or @app's own
 * otherwise (ARCHITECTURE.md, 9.4).
 *
 * Returns: (transfer full) (nullable) (element-type AsRelation): the
 *   relations, never to be modified
 */
GPtrArray *
gs_app_handle_dup_relations_or_app (GsAppHandle *self,
				    GsApp       *app)
{
	const GsAppMeta *meta = meta_of ((self != NULL) ? self->record : NULL);

	if (meta != NULL && meta->relations != NULL)
		return g_ptr_array_ref (meta->relations);
	return gs_app_get_relations (app);
}

/**
 * gs_app_handle_dup_content_rating_or_app:
 * @self: (nullable): the #GsAppHandle of @app
 * @app: a #GsApp
 *
 * The record's content rating, once the store has it, or @app's own
 * otherwise (ARCHITECTURE.md, 9.4).
 *
 * Returns: (transfer full) (nullable): the content rating
 */
AsContentRating *
gs_app_handle_dup_content_rating_or_app (GsAppHandle *self,
					 GsApp       *app)
{
	const GsAppMeta *meta = meta_of ((self != NULL) ? self->record : NULL);

	if (meta != NULL && meta->content_rating != NULL)
		return g_object_ref (meta->content_rating);
	return gs_app_dup_content_rating (app);
}

/**
 * gs_app_handle_get_url_or_app:
 * @self: (nullable): the #GsAppHandle of @app
 * @app: a #GsApp
 * @kind: an #AsUrlKind
 *
 * The record's URL of @kind, once the store has read the app's URLs, or
 * @app's own otherwise (ARCHITECTURE.md, 9.4).
 *
 * Returns: (nullable): the URL
 */
const gchar *
gs_app_handle_get_url_or_app (GsAppHandle *self,
			      GsApp       *app,
			      AsUrlKind    kind)
{
	const GsAppRecord *record = (self != NULL) ? self->record : NULL;

	if (record != NULL && record->meta->urls != NULL)
		return gs_app_record_get_url (record, kind);
	return gs_app_get_url (app, kind);
}

/* A string field of the metadata part, once the store has read it, and
 * @app's own otherwise: a record whose metadata part says nothing of the
 * field (it came from an install-only fact, or the field was not asked
 * for) does not hide what the object knows. */
static const gchar *
meta_string_or_app (GsAppHandle  *self,
		    gsize         offset,
		    GsApp        *app,
		    const gchar *(*app_getter) (GsApp *app))
{
	const gchar *value = meta_string (meta_of ((self != NULL) ? self->record : NULL), offset);

	if (value != NULL)
		return value;
	return (app != NULL) ? app_getter (app) : NULL;
}

/**
 * gs_app_handle_get_name_or_app:
 * @self: (nullable): the #GsAppHandle of @app
 * @app: (nullable): a #GsApp
 *
 * The record's name once the store has read it, and @app's own otherwise
 * (ARCHITECTURE.md, 9.4).
 *
 * Returns: (nullable): the name, valid until the next commit
 */
const gchar *
gs_app_handle_get_name_or_app (GsAppHandle *self,
			       GsApp       *app)
{
	return meta_string_or_app (self, G_STRUCT_OFFSET (GsAppMeta, name), app, gs_app_get_name);
}

/**
 * gs_app_handle_get_summary_or_app:
 * @self: (nullable): the #GsAppHandle of @app
 * @app: (nullable): a #GsApp
 *
 * As gs_app_handle_get_name_or_app(), for the summary.
 *
 * Returns: (nullable): the summary, valid until the next commit
 */
const gchar *
gs_app_handle_get_summary_or_app (GsAppHandle *self,
				  GsApp       *app)
{
	return meta_string_or_app (self, G_STRUCT_OFFSET (GsAppMeta, summary), app, gs_app_get_summary);
}

/**
 * gs_app_handle_get_description_or_app:
 * @self: (nullable): the #GsAppHandle of @app
 * @app: (nullable): a #GsApp
 *
 * As gs_app_handle_get_name_or_app(), for the description.
 *
 * Returns: (nullable): the description, valid until the next commit
 */
const gchar *
gs_app_handle_get_description_or_app (GsAppHandle *self,
				      GsApp       *app)
{
	return meta_string_or_app (self, G_STRUCT_OFFSET (GsAppMeta, description), app, gs_app_get_description);
}

/**
 * gs_app_handle_get_developer_or_app:
 * @self: (nullable): the #GsAppHandle of @app
 * @app: (nullable): a #GsApp
 *
 * As gs_app_handle_get_name_or_app(), for the developer's name.
 *
 * Returns: (nullable): the developer's name, valid until the next commit
 */
const gchar *
gs_app_handle_get_developer_or_app (GsAppHandle *self,
				    GsApp       *app)
{
	return meta_string_or_app (self, G_STRUCT_OFFSET (GsAppMeta, developer), app, gs_app_get_developer_name);
}

/**
 * gs_app_handle_get_license_or_app:
 * @self: (nullable): the #GsAppHandle of @app
 * @app: (nullable): a #GsApp
 *
 * As gs_app_handle_get_name_or_app(), for the SPDX license.
 *
 * Returns: (nullable): the license, valid until the next commit
 */
const gchar *
gs_app_handle_get_license_or_app (GsAppHandle *self,
				  GsApp       *app)
{
	return meta_string_or_app (self, G_STRUCT_OFFSET (GsAppMeta, license), app, gs_app_get_license);
}

/**
 * gs_app_handle_get_license_is_free_or_app:
 * @self: (nullable): the #GsAppHandle of @app
 * @app: (nullable): a #GsApp
 *
 * Whether the license gs_app_handle_get_license_or_app() returns is free,
 * as gs_app_set_license() decides it.
 *
 * Returns: %TRUE if the license is known and free
 */
gboolean
gs_app_handle_get_license_is_free_or_app (GsAppHandle *self,
					  GsApp       *app)
{
	const gchar *license = meta_string (meta_of ((self != NULL) ? self->record : NULL),
					    G_STRUCT_OFFSET (GsAppMeta, license));

	if (license != NULL)
		return as_license_is_free_license (license);
	return (app != NULL) && gs_app_get_license_is_free (app);
}

/**
 * gs_app_handle_get_kind_or_app:
 * @self: (nullable): the #GsAppHandle of @app
 * @app: (nullable): a #GsApp
 *
 * The record's kind once the store knows it, and @app's own otherwise.
 *
 * Returns: an #AsComponentKind
 */
AsComponentKind
gs_app_handle_get_kind_or_app (GsAppHandle *self,
			       GsApp       *app)
{
	AsComponentKind kind = record_kind ((self != NULL) ? self->record : NULL);

	if (kind != AS_COMPONENT_KIND_UNKNOWN)
		return kind;
	return (app != NULL) ? gs_app_get_kind (app) : AS_COMPONENT_KIND_UNKNOWN;
}

/**
 * gs_app_handle_is_application_or_app:
 * @self: (nullable): the #GsAppHandle of @app
 * @app: (nullable): a #GsApp
 *
 * As gs_app_is_application(), from gs_app_handle_get_kind_or_app().
 *
 * Returns: %TRUE for an app rather than generic software
 */
gboolean
gs_app_handle_is_application_or_app (GsAppHandle *self,
				     GsApp       *app)
{
	switch (gs_app_handle_get_kind_or_app (self, app)) {
	case AS_COMPONENT_KIND_DESKTOP_APP:
	case AS_COMPONENT_KIND_CONSOLE_APP:
	case AS_COMPONENT_KIND_WEB_APP:
		return TRUE;
	default:
		return FALSE;
	}
}

/**
 * gs_app_handle_is_installed_or_app:
 * @self: (nullable): the #GsAppHandle of @app
 * @app: (nullable): a #GsApp
 *
 * As gs_app_is_installed(), from gs_app_handle_state_to_show().
 *
 * Returns: %TRUE if the app shows as installed
 */
gboolean
gs_app_handle_is_installed_or_app (GsAppHandle *self,
				   GsApp       *app)
{
	GsAppState state;

	if (!gs_app_handle_is_known (self) && app == NULL)
		return FALSE;
	state = gs_app_handle_state_to_show (self, app);
	return state == GS_APP_STATE_INSTALLED ||
	       state == GS_APP_STATE_UPDATABLE ||
	       state == GS_APP_STATE_UPDATABLE_LIVE ||
	       state == GS_APP_STATE_REMOVING;
}
