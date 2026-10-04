/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include "gnome-software-private.h"
#include "gs-app-key.h"
#include "gs-app-record.h"

static GRefString *
test_key (void)
{
	return gs_app_key_new (AS_COMPONENT_SCOPE_SYSTEM, AS_BUNDLE_KIND_FLATPAK,
			       "flathub", "org.example.App", "stable");
}

static GsAppFacts *
install_facts (GsProvenance provenance, guint32 gen, GsAppState presence)
{
	g_autoptr(GRefString) key = test_key ();

	return gs_app_facts_new (key, AS_COMPONENT_KIND_DESKTOP_APP, 0, NULL,
				 gs_app_install_new (gen, provenance, presence));
}

static void
test_key_interned (void)
{
	g_autoptr(GRefString) a = test_key ();
	g_autoptr(GRefString) b = test_key ();
	g_autoptr(GRefString) other = gs_app_key_new (AS_COMPONENT_SCOPE_USER, AS_BUNDLE_KIND_FLATPAK,
						      "flathub", "org.example.App", "stable");

	g_assert_true (a == b);
	g_assert_false (a == other);
}

static void
test_key_for_app (void)
{
	g_autoptr(GsApp) app = gs_app_new ("org.example.App");
	g_autoptr(GsApp) wildcard = gs_app_new ("org.example.App");
	g_autoptr(GRefString) key = NULL;
	g_autoptr(GRefString) expected = NULL;

	gs_app_set_scope (app, AS_COMPONENT_SCOPE_SYSTEM);
	gs_app_set_bundle_kind (app, AS_BUNDLE_KIND_FLATPAK);
	gs_app_set_origin (app, "flathub");
	gs_app_set_branch (app, "stable");
	key = gs_app_key_for_app (app);
	expected = test_key ();
	g_assert_true (key == expected);

	gs_app_add_quirk (wildcard, GS_APP_QUIRK_IS_WILDCARD);
	g_assert_null (gs_app_key_for_app (wildcard));
}

static void
test_presence (void)
{
	g_assert_true (gs_app_state_is_presence (GS_APP_STATE_INSTALLED));
	g_assert_true (gs_app_state_is_presence (GS_APP_STATE_AVAILABLE));
	g_assert_true (gs_app_state_is_presence (GS_APP_STATE_UPDATABLE_LIVE));
	g_assert_false (gs_app_state_is_presence (GS_APP_STATE_UNKNOWN));
	g_assert_false (gs_app_state_is_presence (GS_APP_STATE_INSTALLING));
	g_assert_false (gs_app_state_is_presence (GS_APP_STATE_REMOVING));
	g_assert_false (gs_app_state_is_presence (GS_APP_STATE_QUEUED_FOR_INSTALL));
	g_assert_false (gs_app_state_is_presence (GS_APP_STATE_DOWNLOADING));
}

/* The install part's precedence (ARCHITECTURE.md, 5.3), one row per case:
 * a record holding (old provenance, old generation, INSTALLED) receives
 * (new provenance, new generation, AVAILABLE) while the source is at
 * generation @current. */
typedef struct {
	const gchar	*name;
	GsProvenance	 old_provenance;
	guint32		 old_gen;
	GsProvenance	 new_provenance;
	guint32		 new_gen;
	guint32		 current;
	gboolean	 replaced;
} PrecedenceRow;

static const PrecedenceRow precedence_rows[] = {
	{ "older than the source is dropped", GS_PROVENANCE_CARRIED, 1, GS_PROVENANCE_OPERATION, 1, 2, FALSE },
	{ "carried replaces carried, same gen", GS_PROVENANCE_CARRIED, 1, GS_PROVENANCE_CARRIED, 1, 1, TRUE },
	{ "carried replaces carried, newer gen", GS_PROVENANCE_CARRIED, 1, GS_PROVENANCE_CARRIED, 2, 2, TRUE },
	{ "carried never replaces a lookup", GS_PROVENANCE_LOOKUP, 1, GS_PROVENANCE_CARRIED, 1, 1, FALSE },
	{ "carried never replaces a lookup, even newer", GS_PROVENANCE_LOOKUP, 1, GS_PROVENANCE_CARRIED, 5, 5, FALSE },
	{ "carried never replaces an operation, even newer", GS_PROVENANCE_OPERATION, 1, GS_PROVENANCE_CARRIED, 5, 5, FALSE },
	{ "lookup replaces carried", GS_PROVENANCE_CARRIED, 1, GS_PROVENANCE_LOOKUP, 1, 1, TRUE },
	{ "lookup does not replace an operation, same gen", GS_PROVENANCE_OPERATION, 1, GS_PROVENANCE_LOOKUP, 1, 1, FALSE },
	{ "lookup replaces an operation, newer gen", GS_PROVENANCE_OPERATION, 1, GS_PROVENANCE_LOOKUP, 2, 2, TRUE },
	{ "operation replaces a lookup, same gen", GS_PROVENANCE_LOOKUP, 1, GS_PROVENANCE_OPERATION, 1, 1, TRUE },
	{ "an older gen does not replace a newer one", GS_PROVENANCE_OPERATION, 3, GS_PROVENANCE_OPERATION, 2, 2, FALSE },
};

static void
test_install_precedence (void)
{
	for (gsize i = 0; i < G_N_ELEMENTS (precedence_rows); i++) {
		const PrecedenceRow *row = &precedence_rows[i];
		g_autoptr(GsAppFacts) first = install_facts (row->old_provenance, row->old_gen, GS_APP_STATE_INSTALLED);
		g_autoptr(GsAppFacts) second = install_facts (row->new_provenance, row->new_gen, GS_APP_STATE_AVAILABLE);
		GsGens gens_first = { 0, 0 };
		GsGens gens_second = { 0, row->current };
		g_autoptr(GsAppRecord) old = gs_app_record_merge (NULL, first, &gens_first);
		g_autoptr(GsAppRecord) merged = gs_app_record_merge (old, second, &gens_second);

		g_test_message ("%s", row->name);
		g_assert_nonnull (merged->install);
		g_assert_cmpint (merged->install->presence, ==,
				 row->replaced ? GS_APP_STATE_AVAILABLE : GS_APP_STATE_INSTALLED);
		if (!row->replaced)
			g_assert_true (merged == old);
	}
}

/* What a lookup the store asked for found installed, not knowing about
 * updates, is refined by an update a list of updates read at its
 * generation or a newer one; a lookup which knows (an operation's end) is
 * not, nor by an older list, nor by another list's object, which may be
 * stale */
static void
test_update_refines_unknown (void)
{
	const struct {
		const gchar	*name;
		gboolean	 unknown;
		gboolean	 listed;
		guint32		 old_gen;
		guint32		 new_gen;
		GsAppState	 expected;
	} rows[] = {
		{ "same gen", TRUE, TRUE, 1, 1, GS_APP_STATE_UPDATABLE_LIVE },
		{ "newer gen", TRUE, TRUE, 1, 2, GS_APP_STATE_UPDATABLE_LIVE },
		{ "older gen", TRUE, TRUE, 2, 1, GS_APP_STATE_INSTALLED },
		{ "a lookup which knows, same gen", FALSE, TRUE, 1, 1, GS_APP_STATE_INSTALLED },
		{ "another list's object, same gen", TRUE, FALSE, 1, 1, GS_APP_STATE_INSTALLED },
	};

	for (gsize i = 0; i < G_N_ELEMENTS (rows); i++) {
		g_autoptr(GsAppFacts) first = install_facts (GS_PROVENANCE_LOOKUP, rows[i].old_gen, GS_APP_STATE_INSTALLED);
		g_autoptr(GsAppFacts) second = install_facts (GS_PROVENANCE_CARRIED, rows[i].new_gen, GS_APP_STATE_UPDATABLE_LIVE);
		GsGens gens_first = { 0, 0 };
		GsGens gens_second = { 0, MIN (rows[i].old_gen, rows[i].new_gen) };
		g_autoptr(GsAppRecord) old = NULL;
		g_autoptr(GsAppRecord) merged = NULL;

		first->install->update_unknown = rows[i].unknown;
		second->install->from_update_list = rows[i].listed;
		old = gs_app_record_merge (NULL, first, &gens_first);
		merged = gs_app_record_merge (old, second, &gens_second);
		g_test_message ("%s", rows[i].name);
		g_assert_cmpint (merged->install->presence, ==, rows[i].expected);
	}
}

static void
test_unchanged_is_same_record (void)
{
	g_autoptr(GsAppFacts) facts = install_facts (GS_PROVENANCE_LOOKUP, 1, GS_APP_STATE_INSTALLED);
	g_autoptr(GsAppFacts) again = install_facts (GS_PROVENANCE_LOOKUP, 1, GS_APP_STATE_INSTALLED);
	GsGens gens = { 0, 1 };
	g_autoptr(GsAppRecord) old = gs_app_record_merge (NULL, facts, &gens);
	g_autoptr(GsAppRecord) merged = gs_app_record_merge (old, again, &gens);

	g_assert_true (merged == old);
}

static GsAppFacts *
meta_facts (guint32 gen, const gchar *name, GsAppQuality name_quality,
	    const gchar *license, GsAppQuality license_quality, GPtrArray *icons)
{
	g_autoptr(GRefString) key = test_key ();
	GsAppMeta *meta = gs_app_meta_new (gen);

	if (name != NULL)
		meta->name = g_ref_string_new (name);
	meta->name_quality = name_quality;
	if (license != NULL)
		meta->license = g_ref_string_new (license);
	meta->license_quality = license_quality;
	meta->icons = icons != NULL ? g_ptr_array_ref (icons) : NULL;
	return gs_app_facts_new (key, AS_COMPONENT_KIND_DESKTOP_APP,
				 GS_PLUGIN_REFINE_REQUIRE_FLAGS_ICON, meta, NULL);
}

static void
test_meta_quality (void)
{
	GsGens gens = { 1, 0 };
	g_autoptr(GsAppFacts) first = meta_facts (1, "First", GS_APP_QUALITY_NORMAL, "MIT", GS_APP_QUALITY_NORMAL, NULL);
	g_autoptr(GsAppFacts) same = meta_facts (1, "Same", GS_APP_QUALITY_NORMAL, "GPL", GS_APP_QUALITY_NORMAL, NULL);
	g_autoptr(GsAppFacts) lower = meta_facts (1, "Lower", GS_APP_QUALITY_LOWEST, "LGPL", GS_APP_QUALITY_HIGHEST, NULL);
	g_autoptr(GsAppRecord) r1 = gs_app_record_merge (NULL, first, &gens);
	g_autoptr(GsAppRecord) r2 = gs_app_record_merge (r1, same, &gens);
	g_autoptr(GsAppRecord) r3 = gs_app_record_merge (r2, lower, &gens);

	/* the same quality replaces a name, but not a license */
	g_assert_cmpstr (r2->meta->name, ==, "Same");
	g_assert_cmpstr (r2->meta->license, ==, "MIT");
	/* a lower quality never replaces; a higher one does */
	g_assert_cmpstr (r3->meta->name, ==, "Same");
	g_assert_cmpstr (r3->meta->license, ==, "LGPL");
}

static void
test_meta_first_list_wins (void)
{
	GsGens gens = { 1, 0 };
	g_autoptr(GPtrArray) icons_a = g_ptr_array_new ();
	g_autoptr(GPtrArray) icons_b = g_ptr_array_new ();
	g_autoptr(GsAppFacts) a = NULL;
	g_autoptr(GsAppFacts) b = NULL;
	g_autoptr(GsAppRecord) r1 = NULL;
	g_autoptr(GsAppRecord) r2 = NULL;

	g_ptr_array_add (icons_a, (gpointer) "a");
	g_ptr_array_add (icons_b, (gpointer) "b");
	a = meta_facts (1, NULL, GS_APP_QUALITY_UNKNOWN, NULL, GS_APP_QUALITY_UNKNOWN, icons_a);
	b = meta_facts (1, NULL, GS_APP_QUALITY_UNKNOWN, NULL, GS_APP_QUALITY_UNKNOWN, icons_b);
	r1 = gs_app_record_merge (NULL, a, &gens);
	r2 = gs_app_record_merge (r1, b, &gens);

	g_assert_true (r2->meta->icons == icons_a);
	g_assert_true (r2 == r1);
}

static void
test_meta_stale_dropped (void)
{
	GsGens gens1 = { 1, 0 };
	GsGens gens2 = { 2, 0 };
	g_autoptr(GsAppFacts) first = meta_facts (1, "Old", GS_APP_QUALITY_NORMAL, NULL, GS_APP_QUALITY_UNKNOWN, NULL);
	g_autoptr(GsAppFacts) stale = meta_facts (1, "Stale", GS_APP_QUALITY_HIGHEST, NULL, GS_APP_QUALITY_UNKNOWN, NULL);
	g_autoptr(GsAppRecord) r1 = gs_app_record_merge (NULL, first, &gens1);
	g_autoptr(GsAppRecord) r2 = gs_app_record_merge (r1, stale, &gens2);

	/* read at generation 1 while the source is at 2 */
	g_assert_true (r2 == r1);
	g_assert_cmpstr (r2->meta->name, ==, "Old");
}

static void
test_parts_shared (void)
{
	GsGens gens = { 1, 1 };
	g_autoptr(GsAppFacts) meta = meta_facts (1, "App", GS_APP_QUALITY_NORMAL, NULL, GS_APP_QUALITY_UNKNOWN, NULL);
	g_autoptr(GsAppFacts) installed = install_facts (GS_PROVENANCE_OPERATION, 1, GS_APP_STATE_INSTALLED);
	g_autoptr(GsAppFacts) removed = install_facts (GS_PROVENANCE_OPERATION, 2, GS_APP_STATE_AVAILABLE);
	GsGens gens2 = { 1, 2 };
	g_autoptr(GsAppRecord) r1 = gs_app_record_merge (NULL, meta, &gens);
	g_autoptr(GsAppRecord) r2 = gs_app_record_merge (r1, installed, &gens);
	g_autoptr(GsAppRecord) r3 = gs_app_record_merge (r2, removed, &gens2);

	/* a key's first metadata part is the one the facts had */
	g_assert_true (r1->meta == meta->meta);
	/* an install change shares the metadata part */
	g_assert_true (r2 != r1);
	g_assert_true (r2->meta == r1->meta);
	g_assert_true (r3->meta == r1->meta);
	g_assert_cmpint (r3->install->presence, ==, GS_APP_STATE_AVAILABLE);
	/* the old record is untouched */
	g_assert_cmpint (r2->install->presence, ==, GS_APP_STATE_INSTALLED);
	g_assert_null (r1->install);
}

static GsAppFacts *
view_facts (guint32           gen,
	    AsComponentKind   kind,
	    const gchar      *id,
	    const gchar      *name,
	    guint64           release_date,
	    GsAppSpecialKind  special_kind,
	    guint64           quirk)
{
	g_autoptr(GRefString) key = test_key ();
	GsAppMeta *meta = gs_app_meta_new (gen);

	if (id != NULL)
		meta->id = g_ref_string_new_intern (id);
	if (name != NULL)
		meta->name = g_ref_string_new (name);
	meta->name_quality = GS_APP_QUALITY_NORMAL;
	meta->release_date = release_date;
	meta->special_kind = special_kind;
	meta->quirk = quirk;
	return gs_app_facts_new (key, kind, 0, meta, NULL);
}

/* The fields the pages sort and section by: an ID or a release date
 * reported replaces the one there, an unset one keeps it */
static void
test_meta_view_fields (void)
{
	GsGens gens = { 1, 0 };
	g_autoptr(GsAppFacts) first = view_facts (1, AS_COMPONENT_KIND_DESKTOP_APP, "org.example.App", "App",
						  100, GS_APP_SPECIAL_KIND_NONE, GS_APP_QUIRK_COMPULSORY);
	g_autoptr(GsAppFacts) unset = view_facts (1, AS_COMPONENT_KIND_DESKTOP_APP, NULL, "App",
						  0, GS_APP_SPECIAL_KIND_NONE, GS_APP_QUIRK_COMPULSORY);
	g_autoptr(GsAppFacts) newer = view_facts (1, AS_COMPONENT_KIND_DESKTOP_APP, "org.example.App", "App",
						  200, GS_APP_SPECIAL_KIND_OS_UPDATE, GS_APP_QUIRK_COMPULSORY);
	g_autoptr(GsAppRecord) r1 = gs_app_record_merge (NULL, first, &gens);
	g_autoptr(GsAppRecord) r2 = gs_app_record_merge (r1, unset, &gens);
	g_autoptr(GsAppRecord) r3 = gs_app_record_merge (r2, newer, &gens);
	g_autoptr(GRefString) id = g_ref_string_new_intern ("org.example.App");

	/* the ID is interned, so it compares by pointer */
	g_assert_true (r1->meta->id == id);
	g_assert_cmpuint (r1->meta->release_date, ==, 100);
	g_assert_true (gs_app_record_has_quirk (r1, GS_APP_QUIRK_COMPULSORY));
	g_assert_false (gs_app_record_has_quirk (r1, GS_APP_QUIRK_NEEDS_REBOOT));

	/* nothing reported: the same record */
	g_assert_true (r2 == r1);

	g_assert_true (r3 != r2);
	g_assert_true (r3->meta->id == id);
	g_assert_cmpuint (r3->meta->release_date, ==, 200);
	g_assert_cmpint (r3->meta->special_kind, ==, GS_APP_SPECIAL_KIND_OS_UPDATE);
}

static GsAppFacts *
dialog_facts (GPtrArray       *relations,
	      AsContentRating *content_rating,
	      const gchar     *homepage)
{
	g_autoptr(GRefString) key = test_key ();
	GsAppMeta *meta = gs_app_meta_new (1);

	if (relations != NULL)
		meta->relations = g_ptr_array_ref (relations);
	if (content_rating != NULL)
		meta->content_rating = g_object_ref (content_rating);
	if (homepage != NULL) {
		meta->urls = gs_app_urls_new ();
		g_ptr_array_index (meta->urls, AS_URL_KIND_HOMEPAGE) = g_ref_string_new (homepage);
	}
	return gs_app_facts_new (key, AS_COMPONENT_KIND_DESKTOP_APP, 0, meta, NULL);
}

/* The fields the context dialogs show: relations, a content rating and URLs
 * a plugin reported replace the ones there, unset ones keep them, and the
 * same ones again change nothing */
static void
test_meta_dialog_fields (void)
{
	GsGens gens = { 1, 0 };
	g_autoptr(GPtrArray) relations = g_ptr_array_new_with_free_func (g_object_unref);
	g_autoptr(GPtrArray) same_relations = NULL;
	g_autoptr(AsContentRating) content_rating = as_content_rating_new ();
	g_autoptr(GsAppFacts) first = NULL;
	g_autoptr(GsAppFacts) unset = NULL;
	g_autoptr(GsAppFacts) again = NULL;
	g_autoptr(GsAppFacts) other_url = NULL;
	g_autoptr(GsAppRecord) r1 = NULL;
	g_autoptr(GsAppRecord) r2 = NULL;
	g_autoptr(GsAppRecord) r3 = NULL;
	g_autoptr(GsAppRecord) r4 = NULL;

	g_ptr_array_add (relations, as_relation_new ());
	/* a snapshot copies the app's list, of the same relations */
	same_relations = g_ptr_array_copy (relations, (GCopyFunc) (void (*)(void)) g_object_ref, NULL);
	g_ptr_array_set_free_func (same_relations, g_object_unref);

	first = dialog_facts (relations, content_rating, "https://example.org");
	unset = dialog_facts (NULL, NULL, NULL);
	again = dialog_facts (same_relations, content_rating, "https://example.org");
	other_url = dialog_facts (NULL, NULL, "https://example.com");

	r1 = gs_app_record_merge (NULL, first, &gens);
	g_assert_true (r1->meta->relations == relations);
	g_assert_true (r1->meta->content_rating == content_rating);
	g_assert_cmpstr (gs_app_record_get_url (r1, AS_URL_KIND_HOMEPAGE), ==, "https://example.org");
	g_assert_null (gs_app_record_get_url (r1, AS_URL_KIND_BUGTRACKER));

	r2 = gs_app_record_merge (r1, unset, &gens);
	g_assert_true (r2 == r1);
	r3 = gs_app_record_merge (r2, again, &gens);
	g_assert_true (r3 == r1);

	r4 = gs_app_record_merge (r3, other_url, &gens);
	g_assert_true (r4 != r3);
	g_assert_cmpstr (gs_app_record_get_url (r4, AS_URL_KIND_HOMEPAGE), ==, "https://example.com");
	/* the other fields are shared */
	g_assert_true (r4->meta->relations == relations);
	g_assert_true (r4->meta->content_rating == content_rating);
}

/* A snapshot takes the app's relations, content rating and URLs, and a
 * relation the app gets later does not change it */
static void
test_snapshot_dialog_fields (void)
{
	g_autoptr(GsApp) app = gs_app_new ("org.example.App");
	g_autoptr(AsContentRating) content_rating = as_content_rating_new ();
	g_autoptr(AsRelation) relation = as_relation_new ();
	g_autoptr(AsRelation) later = as_relation_new ();
	g_autoptr(GPtrArray) relations = g_ptr_array_new ();
	g_autoptr(GsAppFacts) facts = NULL;
	GsGens gens = { 1, 0 };

	gs_app_set_scope (app, AS_COMPONENT_SCOPE_SYSTEM);
	gs_app_set_bundle_kind (app, AS_BUNDLE_KIND_FLATPAK);
	gs_app_set_origin (app, "flathub");
	gs_app_set_branch (app, "stable");
	gs_app_set_content_rating (app, content_rating);
	g_ptr_array_add (relations, relation);
	gs_app_set_relations (app, relations);
	gs_app_set_url (app, AS_URL_KIND_DONATION, "https://example.org/donate");

	facts = gs_app_snapshot_facts (app, GS_PLUGIN_REFINE_REQUIRE_FLAGS_URL, &gens,
				       GS_PROVENANCE_CARRIED, TRUE);
	g_assert_nonnull (facts);
	g_assert_true (facts->have & GS_PLUGIN_REFINE_REQUIRE_FLAGS_URL);
	g_assert_true (facts->meta->content_rating == content_rating);
	g_assert_cmpuint (facts->meta->relations->len, ==, 1);
	g_assert_cmpstr (g_ptr_array_index (facts->meta->urls, AS_URL_KIND_DONATION), ==, "https://example.org/donate");

	g_ptr_array_add (relations, later);
	gs_app_set_relations (app, relations);
	g_assert_cmpuint (facts->meta->relations->len, ==, 1);
}

static void
test_kind_rank (void)
{
	GsGens gens = { 1, 0 };
	g_autoptr(GsAppFacts) app = view_facts (1, AS_COMPONENT_KIND_DESKTOP_APP, NULL, NULL, 0, GS_APP_SPECIAL_KIND_NONE, 0);
	g_autoptr(GsAppFacts) font = view_facts (1, AS_COMPONENT_KIND_FONT, NULL, NULL, 0, GS_APP_SPECIAL_KIND_NONE, 0);
	g_autoptr(GsAppFacts) codec = view_facts (1, AS_COMPONENT_KIND_CODEC, NULL, NULL, 0, GS_APP_SPECIAL_KIND_NONE, 0);
	g_autoptr(GsAppFacts) os_update = view_facts (1, AS_COMPONENT_KIND_GENERIC, NULL, NULL, 0, GS_APP_SPECIAL_KIND_OS_UPDATE, 0);
	g_autoptr(GsAppFacts) generic = view_facts (1, AS_COMPONENT_KIND_GENERIC, NULL, NULL, 0, GS_APP_SPECIAL_KIND_NONE, 0);
	g_autoptr(GsAppRecord) r_app = gs_app_record_merge (NULL, app, &gens);
	g_autoptr(GsAppRecord) r_font = gs_app_record_merge (NULL, font, &gens);
	g_autoptr(GsAppRecord) r_codec = gs_app_record_merge (NULL, codec, &gens);
	g_autoptr(GsAppRecord) r_os_update = gs_app_record_merge (NULL, os_update, &gens);
	g_autoptr(GsAppRecord) r_generic = gs_app_record_merge (NULL, generic, &gens);

	g_assert_cmpint (gs_app_record_kind_rank (r_os_update), <, gs_app_record_kind_rank (r_app));
	g_assert_cmpint (gs_app_record_kind_rank (r_app), <, gs_app_record_kind_rank (r_font));
	g_assert_cmpint (gs_app_record_kind_rank (r_font), ==, gs_app_record_kind_rank (r_codec));
	g_assert_cmpint (gs_app_record_kind_rank (r_font), <, gs_app_record_kind_rank (r_generic));
}

/* A collation key is made once per name: a new record with the same name,
 * even in another string, finds it; a new name makes a new one */
static void
test_sort_keys_memoised (void)
{
	GsGens gens = { 1, 0 };
	GsGens gens2 = { 2, 0 };
	g_autoptr(GsSortKeys) sort_keys = gs_sort_keys_new ();
	g_autoptr(GsAppFacts) first = view_facts (1, AS_COMPONENT_KIND_DESKTOP_APP, NULL, "Écrire", 0, GS_APP_SPECIAL_KIND_NONE, 0);
	g_autoptr(GsAppFacts) same = view_facts (2, AS_COMPONENT_KIND_DESKTOP_APP, "org.example.App", "Écrire", 0, GS_APP_SPECIAL_KIND_NONE, 0);
	g_autoptr(GsAppFacts) renamed = view_facts (2, AS_COMPONENT_KIND_DESKTOP_APP, NULL, "Zebra", 0, GS_APP_SPECIAL_KIND_NONE, 0);
	g_autoptr(GsAppFacts) unnamed = view_facts (1, AS_COMPONENT_KIND_DESKTOP_APP, NULL, NULL, 0, GS_APP_SPECIAL_KIND_NONE, 0);
	g_autoptr(GsAppRecord) r1 = gs_app_record_merge (NULL, first, &gens);
	/* the same key, read again into a record of its own */
	g_autoptr(GsAppRecord) r2 = gs_app_record_merge (NULL, same, &gens2);
	g_autoptr(GsAppRecord) r3 = gs_app_record_merge (r2, renamed, &gens2);
	g_autoptr(GsAppRecord) r_unnamed = gs_app_record_merge (NULL, unnamed, &gens);
	g_autoptr(GHashTable) keep = g_hash_table_new (g_direct_hash, g_direct_equal);
	g_autofree gchar *expected = gs_utils_sort_key ("Écrire");
	g_autofree gchar *zebra = gs_utils_sort_key ("Zebra");
	const gchar *k1;

	k1 = gs_sort_keys_lookup (sort_keys, r1);
	g_assert_cmpstr (k1, ==, expected);
	g_assert_true (gs_sort_keys_lookup (sort_keys, r1) == k1);

	/* another record and another string of the same name */
	g_assert_true (r2->meta->name != r1->meta->name);
	g_assert_true (gs_sort_keys_lookup (sort_keys, r2) == k1);

	/* a new name */
	g_assert_cmpstr (r3->meta->name, ==, "Zebra");
	g_assert_cmpstr (gs_sort_keys_lookup (sort_keys, r3), ==, zebra);

	g_assert_null (gs_sort_keys_lookup (sort_keys, r_unnamed));

	/* a pruned key is collated again */
	gs_sort_keys_prune (sort_keys, keep);
	g_assert_cmpstr (gs_sort_keys_lookup (sort_keys, r3), ==, zebra);
}

static void
test_sort_keys_compare_kind (void)
{
	GsGens gens = { 1, 0 };
	g_autoptr(GsSortKeys) sort_keys = gs_sort_keys_new ();
	g_autoptr(GRefString) key_b = gs_app_key_new (AS_COMPONENT_SCOPE_SYSTEM, AS_BUNDLE_KIND_FLATPAK,
						      "flathub", "org.example.Other", "stable");
	g_autoptr(GRefString) key_c = gs_app_key_new (AS_COMPONENT_SCOPE_SYSTEM, AS_BUNDLE_KIND_FLATPAK,
						      "flathub", "org.example.Runtime", "stable");
	g_autoptr(GsAppFacts) a = view_facts (1, AS_COMPONENT_KIND_DESKTOP_APP, NULL, "beta", 0, GS_APP_SPECIAL_KIND_NONE, 0);
	g_autoptr(GsAppFacts) b = gs_app_facts_new (key_b, AS_COMPONENT_KIND_DESKTOP_APP, 0, gs_app_meta_new (1), NULL);
	g_autoptr(GsAppFacts) c = gs_app_facts_new (key_c, AS_COMPONENT_KIND_RUNTIME, 0, gs_app_meta_new (1), NULL);
	g_autoptr(GsAppRecord) r_a = NULL;
	g_autoptr(GsAppRecord) r_b = NULL;
	g_autoptr(GsAppRecord) r_c = NULL;

	b->meta->name = g_ref_string_new ("Alpha");
	c->meta->name = g_ref_string_new ("Aardvark");
	r_a = gs_app_record_merge (NULL, a, &gens);
	r_b = gs_app_record_merge (NULL, b, &gens);
	r_c = gs_app_record_merge (NULL, c, &gens);

	/* by name within a kind, ignoring case */
	g_assert_cmpint (gs_sort_keys_compare_kind (sort_keys, r_b, r_a), <, 0);
	g_assert_cmpint (gs_sort_keys_compare_kind (sort_keys, r_a, r_b), >, 0);
	/* the kind first */
	g_assert_cmpint (gs_sort_keys_compare_kind (sort_keys, r_a, r_c), <, 0);
}

int
main (int argc, char **argv)
{
	g_test_init (&argc, &argv, NULL);

	g_test_add_func ("/app-record/key/interned", test_key_interned);
	g_test_add_func ("/app-record/key/for-app", test_key_for_app);
	g_test_add_func ("/app-record/presence", test_presence);
	g_test_add_func ("/app-record/update-refines-unknown", test_update_refines_unknown);
	g_test_add_func ("/app-record/install/precedence", test_install_precedence);
	g_test_add_func ("/app-record/unchanged-is-same-record", test_unchanged_is_same_record);
	g_test_add_func ("/app-record/meta/quality", test_meta_quality);
	g_test_add_func ("/app-record/meta/first-list-wins", test_meta_first_list_wins);
	g_test_add_func ("/app-record/meta/stale-dropped", test_meta_stale_dropped);
	g_test_add_func ("/app-record/parts-shared", test_parts_shared);
	g_test_add_func ("/app-record/meta/view-fields", test_meta_view_fields);
	g_test_add_func ("/app-record/meta/dialog-fields", test_meta_dialog_fields);
	g_test_add_func ("/app-record/snapshot/dialog-fields", test_snapshot_dialog_fields);
	g_test_add_func ("/app-record/kind-rank", test_kind_rank);
	g_test_add_func ("/app-record/sort-keys/memoised", test_sort_keys_memoised);
	g_test_add_func ("/app-record/sort-keys/compare-kind", test_sort_keys_compare_kind);

	return g_test_run ();
}
