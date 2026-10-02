/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

/*
 * flow-replay TRACE
 *
 * Replays the store's message log from a flow's trace (the "commit" lines
 * gs-ui-trace.c writes) through gs_reduce(), outside the application
 * (ARCHITECTURE.md, stage 2):
 *
 *  - one message at a time, checking after each the invariants of the
 *    records: no transient or unknown presence, no install part newer than
 *    its source, and no looked-up or operation presence replaced by a
 *    carried one;
 *  - one commit at a time, as the application does, and checks that both
 *    replays end in the same records: a batch reduces as if each of its
 *    messages were applied alone.
 *
 * Prints "replay: OK ..." or the first failures, and exits 1 on a failure.
 */

#include "config.h"

#include <json-glib/json-glib.h>
#include <string.h>

#include "gnome-software-private.h"
#include "gs-msg.h"
#include "gs-state.h"

static guint n_failures = 0;

static void
fail (const gchar *format, ...) G_GNUC_PRINTF (1, 2);

static void
fail (const gchar *format, ...)
{
	g_autofree gchar *message = NULL;
	va_list args;

	if (n_failures++ >= 10)
		return;
	va_start (args, format);
	message = g_strdup_vprintf (format, args);
	va_end (args);
	g_print ("replay: FAIL %s\n", message);
}

static GsAppState
state_from_string (const gchar *str)
{
	for (GsAppState state = GS_APP_STATE_UNKNOWN; state < GS_APP_STATE_LAST; state++) {
		if (g_strcmp0 (gs_app_state_to_string (state), str) == 0)
			return state;
	}
	return GS_APP_STATE_UNKNOWN;
}

static GsMsg *
msg_from_json (JsonObject *obj)
{
	const gchar *type = json_object_get_string_member (obj, "type");
	JsonArray *gens_array = json_object_get_array_member (obj, "gens");
	GsSourceId source = json_object_get_int_member (obj, "source");
	GsGens gens;

	gens.meta = json_array_get_int_element (gens_array, 0);
	gens.install = json_array_get_int_element (gens_array, 1);

	if (g_strcmp0 (type, "facts") == 0) {
		JsonArray *array = json_object_get_array_member (obj, "facts");
		GPtrArray *facts = g_ptr_array_new_with_free_func ((GDestroyNotify) gs_app_facts_free);

		for (guint i = 0; i < json_array_get_length (array); i++) {
			JsonObject *f = json_array_get_object_element (array, i);
			g_autoptr(GRefString) key = g_ref_string_new_intern (json_object_get_string_member (f, "key"));
			GsAppInstall *install = NULL;
			GsAppMeta *meta = NULL;

			if (json_object_has_member (f, "presence"))
				install = gs_app_install_new (json_object_get_int_member (f, "gen"),
							      json_object_get_int_member (f, "provenance"),
							      state_from_string (json_object_get_string_member (f, "presence")));
			if (json_object_has_member (f, "meta_gen"))
				meta = gs_app_meta_new (json_object_get_int_member (f, "meta_gen"));
			g_ptr_array_add (facts, gs_app_facts_new (key, AS_COMPONENT_KIND_UNKNOWN, 0, meta, install));
			/* the plugin loader posts the facts of one source per message */
			((GsAppFacts *) g_ptr_array_index (facts, facts->len - 1))->source = source;
		}
		return gs_msg_new_facts (source, &gens, facts);
	}
	if (g_strcmp0 (type, "result") == 0) {
		JsonArray *array = json_object_get_array_member (obj, "keys");
		GPtrArray *keys = g_ptr_array_new_with_free_func ((GDestroyNotify) g_ref_string_release);

		for (guint i = 0; i < json_array_get_length (array); i++)
			g_ptr_array_add (keys, g_ref_string_new_intern (json_array_get_string_element (array, i)));
		if (json_object_has_member (obj, "size_peak"))
			return gs_msg_new_result_truncated (source, &gens,
							    json_object_get_string_member (obj, "query"), keys,
							    json_object_get_boolean_member (obj, "installed"),
							    json_object_get_int_member (obj, "size_peak"));
		return gs_msg_new_result (source, &gens,
					  json_object_get_string_member (obj, "query"), keys,
					  json_object_get_boolean_member (obj, "installed"));
	}
	if (g_strcmp0 (type, "result-started") == 0)
		return gs_msg_new_result_started (json_object_get_string_member (obj, "query"),
						  json_object_get_boolean_member (obj, "installed"));
	if (g_strcmp0 (type, "result-failed") == 0)
		return gs_msg_new_result_failed (json_object_get_string_member (obj, "query"));
	if (g_strcmp0 (type, "intent") == 0) {
		JsonArray *array = json_object_get_array_member (obj, "keys");
		GPtrArray *keys = g_ptr_array_new_with_free_func ((GDestroyNotify) g_ref_string_release);

		for (guint i = 0; i < json_array_get_length (array); i++)
			g_ptr_array_add (keys, g_ref_string_new_intern (json_array_get_string_element (array, i)));
		return gs_msg_new_intent (json_object_get_int_member (obj, "kind"),
					  keys->len > 0 ? keys : NULL,
					  json_object_get_int_member (obj, "job"));
	}
	if (g_str_has_prefix (type, "job-")) {
		guint64 job_id = json_object_get_int_member (obj, "job");
		g_autoptr(GRefString) key = NULL;

		if (json_object_has_member (obj, "key"))
			key = g_ref_string_new_intern (json_object_get_string_member (obj, "key"));

		if (g_strcmp0 (type, "job-op-started") == 0)
			return gs_msg_new_job_op_started (job_id, key, json_object_get_int_member (obj, "op_type"));
		if (g_strcmp0 (type, "job-progress") == 0)
			return gs_msg_new_job_progress (job_id, key,
							json_object_get_int_member (obj, "progress"),
							json_object_get_boolean_member (obj, "allow_cancel"));
		if (g_strcmp0 (type, "job-op-done") == 0) {
			GsAppFacts *facts = NULL;

			/* the reducer rebuilds the install part at the operation's generation */
			if (json_object_has_member (obj, "presence"))
				facts = gs_app_facts_new (key, AS_COMPONENT_KIND_UNKNOWN, 0, NULL,
							  gs_app_install_new (0, GS_PROVENANCE_OPERATION,
									      state_from_string (json_object_get_string_member (obj, "presence"))));
			return gs_msg_new_job_op_done (job_id, key, facts);
		}
		if (g_strcmp0 (type, "job-op-failed") == 0)
			return gs_msg_new_job_op_failed (job_id, key);
		if (g_strcmp0 (type, "job-finished") == 0)
			return gs_msg_new_job_finished (job_id, json_object_get_int_member_with_default (obj, "serial", 0));
		return NULL;
	}
	if (g_strcmp0 (type, "refresh-started") == 0)
		return gs_msg_new_refresh_started ();
	if (g_strcmp0 (type, "environment") == 0)
		return gs_msg_new_environment (json_object_get_boolean_member (obj, "online"),
					       json_object_get_boolean_member_with_default (obj, "metered", FALSE));
	if (g_strcmp0 (type, "need") == 0) {
		g_autoptr(GRefString) key = g_ref_string_new_intern (json_object_get_string_member (obj, "key"));
		GsNeedOp op = json_object_get_int_member_with_default (obj, "op", GS_NEED_OP_NEED);

		if (op == GS_NEED_OP_DONE) {
			g_autoptr(GRefString) moved_to = NULL;

			if (json_object_has_member (obj, "moved_to"))
				moved_to = g_ref_string_new_intern (json_object_get_string_member (obj, "moved_to"));
			return gs_msg_new_need_done (key, json_object_get_int_member (obj, "serial"),
						     json_object_get_int_member (obj, "outcome"), moved_to);
		}
		if (op == GS_NEED_OP_WATCH || op == GS_NEED_OP_UNWATCH)
			return gs_msg_new_need_watch (op, key, json_object_get_int_member (obj, "flags"),
						      json_object_get_boolean_member (obj, "lookup_state"),
						      json_object_get_int_member (obj, "priority"));
		return gs_msg_new_need (key, json_object_get_int_member (obj, "flags"),
					json_object_get_boolean_member (obj, "lookup_state"),
					json_object_get_int_member (obj, "priority"));
	}
	if (g_strcmp0 (type, "watch") == 0)
		return gs_msg_new_watch (json_object_get_string_member (obj, "query"),
					 json_object_get_boolean_member (obj, "installed"),
					 json_object_get_int_member (obj, "priority"));
	if (g_strcmp0 (type, "unwatch") == 0)
		return gs_msg_new_unwatch (json_object_get_string_member (obj, "query"),
					   json_object_get_int_member (obj, "priority"));
	if (g_strcmp0 (type, "load") == 0) {
		g_autoptr(GRefString) subject = NULL;

		if (json_object_has_member (obj, "subject"))
			subject = g_ref_string_new_intern (json_object_get_string_member (obj, "subject"));
		return gs_msg_new_load (json_object_get_int_member (obj, "op"),
					json_object_get_string_member (obj, "key"),
					json_object_get_int_member (obj, "deps"),
					subject,
					json_object_get_boolean_member (obj, "flag"));
	}
	if (g_strcmp0 (type, "key-moved") == 0) {
		g_autoptr(GRefString) from = g_ref_string_new_intern (json_object_get_string_member (obj, "key"));
		g_autoptr(GRefString) to = NULL;

		if (json_object_has_member (obj, "to"))
			to = g_ref_string_new_intern (json_object_get_string_member (obj, "to"));
		return gs_msg_new_key_moved (from, to);
	}
	if (g_strcmp0 (type, "icon-ready") == 0) {
		g_autoptr(GRefString) key = g_ref_string_new_intern (json_object_get_string_member (obj, "key"));

		return gs_msg_new_icon_ready (key);
	}
	if (g_strcmp0 (type, "source-changed") == 0)
		return gs_msg_new_source_changed_by (source, json_object_get_int_member (obj, "what"),
						     json_object_get_int_member_with_default (obj, "cause", source),
						     json_object_get_int_member_with_default (obj, "serial", 0));

	return NULL;
}

/* Checks the invariants after @msg was applied alone to @state; @before
 * holds the install parts of @msg's keys before it. */
static void
check_after_msg (const GsState *state,
		 const GsMsg   *msg,
		 GHashTable    *before,
		 guint          n_msg)
{
	GsGens gens;

	if (msg->type != GS_MSG_FACTS)
		return;

	for (guint i = 0; i < msg->facts.facts->len; i++) {
		const GsAppFacts *facts = g_ptr_array_index (msg->facts.facts, i);
		const GsAppRecord *record = gs_state_lookup_record (state, facts->key);
		const GsAppInstall *old = g_hash_table_lookup (before, facts->key);

		if (record == NULL || record->install == NULL)
			continue;
		/* the install part may come from another source than this
		 * message, such as an operation's */
		gs_state_get_gens (state, record->source, &gens);
		if (!gs_app_state_is_presence (record->install->presence))
			fail ("message %u: %s has presence %s", n_msg, facts->key,
			      gs_app_state_to_string (record->install->presence));
		if (record->install->gen > gens.install)
			fail ("message %u: %s is at install generation %u, its source at %u",
			      n_msg, facts->key, record->install->gen, gens.install);
		if (old != NULL && old->provenance != GS_PROVENANCE_CARRIED &&
		    record->install->provenance == GS_PROVENANCE_CARRIED)
			fail ("message %u: a carried presence replaced the looked-up one of %s",
			      n_msg, facts->key);
	}
}

typedef struct {
	const GsState *other;
	guint n_diff;
} CompareData;

static void
compare_record_cb (gpointer key, gpointer value, gpointer user_data)
{
	CompareData *data = user_data;
	const GsAppRecord *a = value;
	const GsAppRecord *b = gs_state_lookup_record (data->other, key);

	if (b == NULL || !gs_app_install_equal (a->install, b->install)) {
		if (data->n_diff++ == 0)
			fail ("the per-message and per-commit replays differ for %s", (const gchar *) key);
	}
}

int
main (int argc, char **argv)
{
	g_autoptr(GsState) single = gs_state_new ();
	g_autoptr(GsState) batched = gs_state_new ();
	g_autoptr(GsPatch) patch = gs_patch_new ();
	g_autofree gchar *contents = NULL;
	g_auto(GStrv) lines = NULL;
	g_autoptr(GError) error = NULL;
	guint n_commits = 0, n_msgs = 0;
	CompareData compare = { NULL, 0 };

	if (argc != 2) {
		g_printerr ("usage: %s TRACE\n", argv[0]);
		return 2;
	}
	if (!g_file_get_contents (argv[1], &contents, NULL, &error)) {
		g_printerr ("%s\n", error->message);
		return 2;
	}

	lines = g_strsplit (contents, "\n", -1);
	for (guint l = 0; lines[l] != NULL; l++) {
		g_autoptr(JsonParser) parser = json_parser_new ();
		JsonObject *obj;
		JsonArray *msgs;

		if (lines[l][0] == '\0' || strstr (lines[l], "\"k\":\"commit\"") == NULL)
			continue;
		if (!json_parser_load_from_data (parser, lines[l], -1, NULL))
			continue;
		obj = json_node_get_object (json_parser_get_root (parser));
		msgs = json_object_get_array_member (obj, "msgs");

		for (guint i = 0; i < json_array_get_length (msgs); i++) {
			g_autoptr(GsMsg) msg = msg_from_json (json_array_get_object_element (msgs, i));
			g_autoptr(GsPatch) alone = gs_patch_new ();
			g_autoptr(GHashTable) before = g_hash_table_new_full (g_direct_hash, g_direct_equal, NULL,
									     (GDestroyNotify) gs_app_install_unref);
			g_autoptr(GsChangeset) changes = NULL;

			if (msg == NULL)
				continue;
			n_msgs++;

			/* one message at a time, with the invariants after each */
			if (msg->type == GS_MSG_FACTS) {
				for (guint j = 0; j < msg->facts.facts->len; j++) {
					const GsAppFacts *facts = g_ptr_array_index (msg->facts.facts, j);
					const GsAppRecord *record = gs_state_lookup_record (single, facts->key);

					if (record != NULL && record->install != NULL)
						g_hash_table_replace (before, facts->key, gs_app_install_ref (record->install));
				}
			}
			gs_reduce (single, msg, alone);
			changes = gs_state_apply (single, alone);
			check_after_msg (single, msg, before, n_msgs);

			/* one commit at a time */
			gs_reduce (batched, msg, patch);
		}
		gs_changeset_free (gs_state_apply (batched, patch));
		g_ptr_array_set_size (gs_patch_get_commands (patch), 0);
		n_commits++;
	}

	compare.other = batched;
	gs_state_foreach_record (single, compare_record_cb, &compare);
	if (gs_state_get_n_records (single) != gs_state_get_n_records (batched))
		fail ("the replays hold %u and %u records",
		      gs_state_get_n_records (single), gs_state_get_n_records (batched));

	if (n_failures > 0) {
		g_print ("replay: %u failures in %u commits, %u messages\n", n_failures, n_commits, n_msgs);
		return 1;
	}
	g_print ("replay: OK, %u commits, %u messages, %u records\n",
		 n_commits, n_msgs, gs_state_get_n_records (single));
	return 0;
}
