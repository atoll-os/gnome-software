/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include "gs-app-record.h"

/**
 * gs_app_state_is_presence:
 * @state: a #GsAppState
 *
 * Whether @state says what is installed, and so can be stored as an app's
 * presence. The transient states (an operation running or queued) and
 * %GS_APP_STATE_UNKNOWN cannot: they are derived from the jobs, or say
 * nothing.
 *
 * Returns: %TRUE if @state is a presence
 */
gboolean
gs_app_state_is_presence (GsAppState state)
{
	switch (state) {
	case GS_APP_STATE_INSTALLED:
	case GS_APP_STATE_AVAILABLE:
	case GS_APP_STATE_AVAILABLE_LOCAL:
	case GS_APP_STATE_UPDATABLE:
	case GS_APP_STATE_UPDATABLE_LIVE:
	case GS_APP_STATE_UNAVAILABLE:
	case GS_APP_STATE_PURCHASABLE:
	case GS_APP_STATE_PENDING_INSTALL:
	case GS_APP_STATE_PENDING_REMOVE:
		return TRUE;
	case GS_APP_STATE_UNKNOWN:
	case GS_APP_STATE_QUEUED_FOR_INSTALL:
	case GS_APP_STATE_INSTALLING:
	case GS_APP_STATE_REMOVING:
	case GS_APP_STATE_PURCHASING:
	case GS_APP_STATE_DOWNLOADING:
	default:
		return FALSE;
	}
}

/* ------------------------------------------------------------------------ */
/* the install part */

GsAppInstall *
gs_app_install_new (guint32       gen,
		    GsProvenance  provenance,
		    GsAppState    presence)
{
	GsAppInstall *install;

	g_return_val_if_fail (gs_app_state_is_presence (presence), NULL);

	install = g_new0 (GsAppInstall, 1);
	g_atomic_ref_count_init (&install->ref_count);
	install->gen = gen;
	install->provenance = provenance;
	install->presence = presence;
	install->urgency = AS_URGENCY_KIND_UNKNOWN;
	return install;
}

GsAppInstall *
gs_app_install_ref (GsAppInstall *install)
{
	g_atomic_ref_count_inc (&install->ref_count);
	return install;
}

void
gs_app_install_unref (GsAppInstall *install)
{
	if (!g_atomic_ref_count_dec (&install->ref_count))
		return;
	g_clear_pointer (&install->version, g_ref_string_release);
	g_clear_pointer (&install->update_version, g_ref_string_release);
	g_free (install);
}

gboolean
gs_app_install_equal (const GsAppInstall *a,
		      const GsAppInstall *b)
{
	if (a == b)
		return TRUE;
	if (a == NULL || b == NULL)
		return FALSE;
	return a->gen == b->gen &&
	       a->provenance == b->provenance &&
	       a->presence == b->presence &&
	       g_strcmp0 (a->version, b->version) == 0 &&
	       g_strcmp0 (a->update_version, b->update_version) == 0 &&
	       a->urgency == b->urgency &&
	       a->size_installed == b->size_installed &&
	       a->size_download == b->size_download;
}

/* Whether @candidate replaces @old (ARCHITECTURE.md, 5.3): a carried
 * presence never replaces one that was looked up or reported by an
 * operation; otherwise the newer generation wins, and at the same
 * generation the higher provenance. */
static gboolean
install_replaces (const GsAppInstall *old,
		  const GsAppInstall *candidate)
{
	if (old == NULL)
		return TRUE;
	if (candidate->provenance == GS_PROVENANCE_CARRIED &&
	    old->provenance != GS_PROVENANCE_CARRIED)
		return FALSE;
	if (candidate->gen != old->gen)
		return candidate->gen > old->gen;
	return candidate->provenance >= old->provenance;
}

/* ------------------------------------------------------------------------ */
/* the metadata part */

GsAppMeta *
gs_app_meta_new (guint32 gen)
{
	GsAppMeta *meta = g_new0 (GsAppMeta, 1);

	g_atomic_ref_count_init (&meta->ref_count);
	meta->gen = gen;
	return meta;
}

GsAppMeta *
gs_app_meta_ref (GsAppMeta *meta)
{
	g_atomic_ref_count_inc (&meta->ref_count);
	return meta;
}

void
gs_app_meta_unref (GsAppMeta *meta)
{
	if (!g_atomic_ref_count_dec (&meta->ref_count))
		return;
	g_clear_pointer (&meta->name, g_ref_string_release);
	g_clear_pointer (&meta->summary, g_ref_string_release);
	g_clear_pointer (&meta->description, g_ref_string_release);
	g_clear_pointer (&meta->license, g_ref_string_release);
	g_clear_pointer (&meta->developer, g_ref_string_release);
	g_clear_pointer (&meta->origin_ui, g_ref_string_release);
	g_clear_pointer (&meta->icons, g_ptr_array_unref);
	g_clear_pointer (&meta->screenshots, g_ptr_array_unref);
	g_clear_object (&meta->permissions);
	g_clear_pointer (&meta->addons, g_ptr_array_unref);
	g_clear_pointer (&meta->related, g_ptr_array_unref);
	g_clear_pointer (&meta->runtime, g_ref_string_release);
	g_free (meta);
}

static gboolean
list_is_empty (const GPtrArray *list)
{
	return list == NULL || list->len == 0;
}

/* The merged value of a string with a quality, as GsApp's setters do it: a
 * value of the same or a higher quality replaces the one there. License
 * needs a strictly higher quality (gs_app_set_license()). */
static gboolean
quality_replaces (const gchar  *candidate,
		  GsAppQuality  candidate_quality,
		  GsAppQuality  old_quality,
		  gboolean      strictly)
{
	if (candidate == NULL)
		return FALSE;
	return strictly ? candidate_quality > old_quality : candidate_quality >= old_quality;
}

/* Merges the metadata candidate @c into @old; @old may be %NULL. Returns a
 * new reference to @old if nothing changes. */
static GsAppMeta *
meta_merge (GsAppMeta       *old,
	    const GsAppMeta *c)
{
	g_autoptr(GsAppMeta) m = NULL;
	gboolean changed = FALSE;

	if (old == NULL)
		old = m = gs_app_meta_new (c->gen);
	else
		m = gs_app_meta_new (MAX (old->gen, c->gen));

	changed = changed || (m->gen != old->gen) || (m == old);

#define MERGE_QUALITY(field, strictly) \
	if (quality_replaces (c->field, c->field##_quality, old->field##_quality, strictly) && \
	    (g_strcmp0 (c->field, old->field) != 0 || c->field##_quality != old->field##_quality)) { \
		changed = TRUE; \
		m->field = g_ref_string_acquire (c->field); \
		m->field##_quality = c->field##_quality; \
	} else if (m != old) { \
		m->field = old->field != NULL ? g_ref_string_acquire (old->field) : NULL; \
		m->field##_quality = old->field##_quality; \
	}

	if (m == old) {
		/* a new part for a key without one: take everything */
		m->name = c->name != NULL ? g_ref_string_acquire (c->name) : NULL;
		m->name_quality = c->name_quality;
		m->summary = c->summary != NULL ? g_ref_string_acquire (c->summary) : NULL;
		m->summary_quality = c->summary_quality;
		m->description = (c->description != NULL) ? g_ref_string_acquire (c->description) : NULL;
		m->description_quality = c->description_quality;
		m->license = c->license != NULL ? g_ref_string_acquire (c->license) : NULL;
		m->license_quality = c->license_quality;
		m->developer = c->developer != NULL ? g_ref_string_acquire (c->developer) : NULL;
		m->origin_ui = c->origin_ui != NULL ? g_ref_string_acquire (c->origin_ui) : NULL;
		m->icons = c->icons != NULL ? g_ptr_array_ref (c->icons) : NULL;
		m->screenshots = c->screenshots != NULL ? g_ptr_array_ref (c->screenshots) : NULL;
		m->permissions = c->permissions != NULL ? g_object_ref (c->permissions) : NULL;
		m->addons = c->addons != NULL ? g_ptr_array_ref (c->addons) : NULL;
		m->related = c->related != NULL ? g_ptr_array_ref (c->related) : NULL;
		m->runtime = c->runtime != NULL ? g_ref_string_acquire (c->runtime) : NULL;
		return g_steal_pointer (&m);
	}

	MERGE_QUALITY (name, FALSE)
	MERGE_QUALITY (summary, FALSE)
	MERGE_QUALITY (license, TRUE)
#undef MERGE_QUALITY

	/* the description is shared, not interned: compared by value */
	if (quality_replaces (c->description, c->description_quality, old->description_quality, FALSE) &&
	    (g_strcmp0 (c->description, old->description) != 0 || c->description_quality != old->description_quality)) {
		changed = TRUE;
		m->description = (c->description != NULL) ? g_ref_string_acquire (c->description) : NULL;
		m->description_quality = c->description_quality;
	} else {
		m->description = (old->description != NULL) ? g_ref_string_acquire (old->description) : NULL;
		m->description_quality = old->description_quality;
	}

	/* plain values: a reported value replaces the one there, as the
	 * setters do */
#define MERGE_LATEST_STR(field) \
	if (c->field != NULL && g_strcmp0 (c->field, old->field) != 0) { \
		changed = TRUE; \
		m->field = g_ref_string_acquire (c->field); \
	} else { \
		m->field = old->field != NULL ? g_ref_string_acquire (old->field) : NULL; \
	}
	MERGE_LATEST_STR (developer)
	MERGE_LATEST_STR (origin_ui)
	MERGE_LATEST_STR (runtime)
#undef MERGE_LATEST_STR

	if (c->permissions != NULL && c->permissions != old->permissions) {
		changed = TRUE;
		m->permissions = g_object_ref (c->permissions);
	} else {
		m->permissions = old->permissions != NULL ? g_object_ref (old->permissions) : NULL;
	}

	/* lists: the first one reported stays */
#define MERGE_FIRST_LIST(field) \
	if (list_is_empty (old->field) && !list_is_empty (c->field)) { \
		changed = TRUE; \
		m->field = g_ptr_array_ref (c->field); \
	} else { \
		m->field = old->field != NULL ? g_ptr_array_ref (old->field) : NULL; \
	}
	MERGE_FIRST_LIST (icons)
	MERGE_FIRST_LIST (screenshots)
	MERGE_FIRST_LIST (addons)
	MERGE_FIRST_LIST (related)
#undef MERGE_FIRST_LIST

	if (!changed)
		return gs_app_meta_ref (old);
	return g_steal_pointer (&m);
}

/* ------------------------------------------------------------------------ */
/* records and facts */

GsAppRecord *
gs_app_record_ref (GsAppRecord *record)
{
	g_atomic_ref_count_inc (&record->ref_count);
	return record;
}

void
gs_app_record_unref (GsAppRecord *record)
{
	if (!g_atomic_ref_count_dec (&record->ref_count))
		return;
	g_ref_string_release (record->key);
	gs_app_meta_unref (record->meta);
	g_clear_pointer (&record->install, gs_app_install_unref);
	g_free (record);
}

/**
 * gs_app_facts_new:
 * @key: the app's key
 * @kind: the app's kind, or %AS_COMPONENT_KIND_UNKNOWN
 * @have: which fields the facts carry
 * @meta: (transfer full) (nullable): the metadata candidate
 * @install: (transfer full) (nullable): the install candidate
 *
 * Returns: (transfer full): the facts
 */
GsAppFacts *
gs_app_facts_new (GRefString                  *key,
		  AsComponentKind              kind,
		  GsPluginRefineRequireFlags   have,
		  GsAppMeta                   *meta,
		  GsAppInstall                *install)
{
	GsAppFacts *facts = g_new0 (GsAppFacts, 1);

	facts->key = g_ref_string_acquire (key);
	facts->kind = kind;
	facts->have = have;
	facts->meta = meta;
	facts->install = install;
	return facts;
}

void
gs_app_facts_free (GsAppFacts *facts)
{
	g_ref_string_release (facts->key);
	g_clear_pointer (&facts->meta, gs_app_meta_unref);
	g_clear_pointer (&facts->install, gs_app_install_unref);
	g_free (facts);
}

/**
 * gs_app_record_merge:
 * @old: (nullable): the record of the key, if there is one
 * @facts: what a job read about the app
 * @current: the current generations of the source the job read from
 *
 * Merges @facts into @old (ARCHITECTURE.md, 5.2 and 5.3). A part of @facts
 * older than the source's current generation is dropped. The install part
 * follows the provenance rules, the metadata part GsApp's quality and
 * "first list wins" rules. A part the merge does not change is shared.
 *
 * Pure: reads its arguments only.
 *
 * Returns: (transfer full): the merged record, or a new reference to @old
 *   if nothing changed
 */
GsAppRecord *
gs_app_record_merge (const GsAppRecord *old,
		     const GsAppFacts  *facts,
		     const GsGens      *current)
{
	g_autoptr(GsAppMeta) meta = NULL;
	GsAppInstall *install;
	AsComponentKind kind;
	guint source;
	GsPluginRefineRequireFlags have;
	GsAppRecord *record;
	gboolean meta_fresh;

	g_return_val_if_fail (facts != NULL, NULL);
	g_return_val_if_fail (current != NULL, NULL);
	g_return_val_if_fail (old == NULL || old->key == facts->key, NULL);

	/* metadata */
	meta_fresh = facts->meta != NULL && facts->meta->gen >= current->meta;
	if (meta_fresh)
		meta = meta_merge (old != NULL ? old->meta : NULL, facts->meta);
	else if (old != NULL)
		meta = gs_app_meta_ref (old->meta);
	else
		meta = gs_app_meta_new (current->meta);

	/* install */
	install = (old != NULL) ? old->install : NULL;
	if (facts->install != NULL &&
	    facts->install->gen >= current->install &&
	    install_replaces (install, facts->install) &&
	    !gs_app_install_equal (install, facts->install))
		install = facts->install;

	/* the source of the install part the record keeps */
	source = (old != NULL) ? old->source : facts->source;
	if (install != NULL && install == facts->install)
		source = facts->source;

	kind = (old != NULL) ? old->kind : AS_COMPONENT_KIND_UNKNOWN;
	if (kind == AS_COMPONENT_KIND_UNKNOWN)
		kind = facts->kind;

	/* what was read at an older generation is not had any more */
	have = (old != NULL && old->meta->gen >= meta->gen) ? old->have : 0;
	if (meta_fresh)
		have |= facts->have;

	if (old != NULL &&
	    meta == old->meta &&
	    install == old->install &&
	    source == old->source &&
	    kind == old->kind &&
	    have == old->have)
		return gs_app_record_ref ((GsAppRecord *) old);

	record = g_new0 (GsAppRecord, 1);
	g_atomic_ref_count_init (&record->ref_count);
	record->key = g_ref_string_acquire (facts->key);
	record->kind = kind;
	record->source = source;
	record->have = have;
	record->meta = g_steal_pointer (&meta);
	record->install = (install != NULL) ? gs_app_install_ref (install) : NULL;
	return record;
}
