/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include "gs-msg.h"

static GsMsg *
msg_new (GsMsgType     type,
	 GsSourceId    source,
	 const GsGens *gens)
{
	GsMsg *msg = g_new0 (GsMsg, 1);

	g_atomic_ref_count_init (&msg->ref_count);
	msg->type = type;
	msg->source = source;
	if (gens != NULL)
		msg->gens = *gens;
	return msg;
}

/**
 * gs_msg_new_facts:
 * @source: the source the job read from
 * @gens: the generations the job was dispatched with
 * @facts: (transfer full) (element-type GsAppFacts): what it read
 *
 * Returns: (transfer full): a new message
 */
GsMsg *
gs_msg_new_facts (GsSourceId    source,
		  const GsGens *gens,
		  GPtrArray    *facts)
{
	GsMsg *msg = msg_new (GS_MSG_FACTS, source, gens);

	msg->facts.facts = facts;
	return msg;
}

/**
 * gs_msg_new_result:
 * @source: the source the job read from
 * @gens: the generations the job was dispatched with
 * @query: the query's canonical description
 * @keys: (transfer full) (element-type GRefString): the keys, in order
 * @installed: whether the query lists installed apps
 *
 * Returns: (transfer full): a new message
 */
GsMsg *
gs_msg_new_result (GsSourceId    source,
		   const GsGens *gens,
		   const gchar  *query,
		   GPtrArray    *keys,
		   gboolean      installed)
{
	GsMsg *msg = msg_new (GS_MSG_RESULT, source, gens);

	msg->result.query = g_strdup (query);
	msg->result.keys = keys;
	msg->result.installed = installed;
	return msg;
}

GsMsg *
gs_msg_new_source_changed (GsSourceId      source,
			   GsSourceChanged what)
{
	GsMsg *msg = msg_new (GS_MSG_SOURCE_CHANGED, source, NULL);

	msg->source_changed.what = what;
	return msg;
}

GsMsg *
gs_msg_ref (GsMsg *msg)
{
	g_atomic_ref_count_inc (&msg->ref_count);
	return msg;
}

void
gs_msg_unref (GsMsg *msg)
{
	if (!g_atomic_ref_count_dec (&msg->ref_count))
		return;

	switch (msg->type) {
	case GS_MSG_FACTS:
		g_clear_pointer (&msg->facts.facts, g_ptr_array_unref);
		break;
	case GS_MSG_RESULT:
		g_free (msg->result.query);
		g_clear_pointer (&msg->result.keys, g_ptr_array_unref);
		break;
	case GS_MSG_SOURCE_CHANGED:
	default:
		break;
	}
	g_free (msg);
}
