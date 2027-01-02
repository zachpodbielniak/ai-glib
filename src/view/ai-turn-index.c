/*
 * ai-turn-index.c - The turns of a transcript: what was asked, when, and what it took
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * A turn is a block the user wrote and every block up to the next one. The
 * index is derived from the transcript and never told anything by the
 * conversation: a restored session, which has blocks and no conversation
 * behind them, has the same index.
 *
 * A turn object lives as long as its block does. A frontend keeps rows for
 * them, and the one being answered is the one somebody is looking at.
 */

#include "config.h"

#include <string.h>

#include "view/ai-turn-index.h"
#include "view/ai-style-private.h"
#include "view/ai-view-blocks.h"
#include "view/ai-view-tool-block.h"

#define TITLE_MAX (120)

/* ================================================================
 * AiTurn
 * ================================================================ */

typedef struct
{
	guint    position;
	guint    n_blocks;
	gint64   started_at;
	gint64   ended_at;
	gboolean running;
	guint    n_tools;
	guint    n_failed;
	guint    n_errors;
	guint    added;
	guint    removed;
} TurnFacts;

struct _AiTurn
{
	GObject    parent_instance;
	guint64    block_id;
	gchar     *title;
	TurnFacts  facts;
};

/**
 * AiTurn:
 *
 * One turn: what was asked, its tools, its lines, its time.
 */
G_DEFINE_TYPE(AiTurn, ai_turn, G_TYPE_OBJECT)

enum
{
	TURN_PROP_0,
	TURN_PROP_TITLE,
	TURN_PROP_POSITION,
	TURN_PROP_STARTED_AT,
	TURN_PROP_DURATION_US,
	TURN_PROP_RUNNING,
	TURN_PROP_N_TOOLS,
	TURN_PROP_N_FAILED,
	TURN_PROP_N_ERRORS,
	TURN_PROP_LINES_ADDED,
	TURN_PROP_LINES_REMOVED,
	N_TURN_PROPS
};

static GParamSpec *turn_properties[N_TURN_PROPS];

static void
ai_turn_finalize(GObject *object)
{
	g_free(AI_TURN(object)->title);
	G_OBJECT_CLASS(ai_turn_parent_class)->finalize(object);
}

static void
ai_turn_get_property(GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
	AiTurn *self = AI_TURN(object);

	switch (id)
	{
		case TURN_PROP_TITLE:         g_value_set_string(value, self->title); break;
		case TURN_PROP_POSITION:      g_value_set_uint(value, self->facts.position); break;
		case TURN_PROP_STARTED_AT:    g_value_set_int64(value, self->facts.started_at); break;
		case TURN_PROP_DURATION_US:   g_value_set_int64(value, ai_turn_get_duration_us(self)); break;
		case TURN_PROP_RUNNING:       g_value_set_boolean(value, self->facts.running); break;
		case TURN_PROP_N_TOOLS:       g_value_set_uint(value, self->facts.n_tools); break;
		case TURN_PROP_N_FAILED:      g_value_set_uint(value, self->facts.n_failed); break;
		case TURN_PROP_N_ERRORS:      g_value_set_uint(value, self->facts.n_errors); break;
		case TURN_PROP_LINES_ADDED:   g_value_set_uint(value, self->facts.added); break;
		case TURN_PROP_LINES_REMOVED: g_value_set_uint(value, self->facts.removed); break;
		default: G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec); break;
	}
}

static void
ai_turn_class_init(AiTurnClass *klass)
{
	const GParamFlags flags = G_PARAM_READABLE | G_PARAM_STATIC_STRINGS;
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->finalize = ai_turn_finalize;
	object_class->get_property = ai_turn_get_property;
	/**
	 * AiTurn:title:
	 *
	 * The first line of what was asked.
	 */
	turn_properties[TURN_PROP_TITLE] = g_param_spec_string("title", "Title", "The first line of what was asked", NULL, flags);
	/**
	 * AiTurn:position:
	 *
	 * Where the turn begins in the transcript.
	 */
	turn_properties[TURN_PROP_POSITION] = g_param_spec_uint("position", "Position", "The first block of the turn", 0, G_MAXUINT, 0, flags);
	/**
	 * AiTurn:started-at:
	 *
	 * When it was asked, in microseconds since the Unix epoch; 0 unknown.
	 */
	turn_properties[TURN_PROP_STARTED_AT] = g_param_spec_int64("started-at", "Started at", "When it was asked", 0, G_MAXINT64, 0, flags);
	/**
	 * AiTurn:duration-us:
	 *
	 * How long the turn took, in microseconds; -1 unknown. Not notified as
	 * time passes while the turn is running.
	 */
	turn_properties[TURN_PROP_DURATION_US] = g_param_spec_int64("duration-us", "Duration", "How long the turn took", -1, G_MAXINT64, -1, flags);
	/**
	 * AiTurn:running:
	 *
	 * Whether the turn is the one being answered.
	 */
	turn_properties[TURN_PROP_RUNNING] = g_param_spec_boolean("running", "Running", "Whether it is being answered", FALSE, flags);
	/**
	 * AiTurn:n-tools:
	 *
	 * How many tools were called.
	 */
	turn_properties[TURN_PROP_N_TOOLS] = g_param_spec_uint("n-tools", "Tools", "How many tools were called", 0, G_MAXUINT, 0, flags);
	/**
	 * AiTurn:n-failed:
	 *
	 * How many of those calls failed or were refused.
	 */
	turn_properties[TURN_PROP_N_FAILED] = g_param_spec_uint("n-failed", "Failed", "How many calls failed", 0, G_MAXUINT, 0, flags);
	/**
	 * AiTurn:n-errors:
	 *
	 * How many errors the turn itself ended with.
	 */
	turn_properties[TURN_PROP_N_ERRORS] = g_param_spec_uint("n-errors", "Errors", "How many errors there were", 0, G_MAXUINT, 0, flags);
	/**
	 * AiTurn:lines-added:
	 *
	 * Lines added to files.
	 */
	turn_properties[TURN_PROP_LINES_ADDED] = g_param_spec_uint("lines-added", "Lines added", "Lines added to files", 0, G_MAXUINT, 0, flags);
	/**
	 * AiTurn:lines-removed:
	 *
	 * Lines removed from files.
	 */
	turn_properties[TURN_PROP_LINES_REMOVED] = g_param_spec_uint("lines-removed", "Lines removed", "Lines removed from files", 0, G_MAXUINT, 0, flags);
	g_object_class_install_properties(object_class, N_TURN_PROPS, turn_properties);
}

static void
ai_turn_init(AiTurn *self)
{
	(void)self;
}

/* The first line with words in it, without the marks of a heading or a
 * quotation, at most TITLE_MAX characters. */
static gchar *
title_of(const gchar *text)
{
	const gchar *p = text != NULL ? text : "";
	g_autoptr(GString) out = g_string_new(NULL);
	guint count = 0;

	while (*p != '\0' && (g_ascii_isspace(*p) || *p == '#' || *p == '>'))
		p++;
	while (*p != '\0' && *p != '\n')
	{
		gunichar c = g_utf8_get_char(p);

		if (count == TITLE_MAX)
		{
			g_string_append(out, "…");
			break;
		}
		if (g_unichar_isspace(c))
		{
			if (out->len > 0 && out->str[out->len - 1] != ' ')
				g_string_append_c(out, ' ');
		}
		else if (!g_unichar_iscntrl(c))
			g_string_append_unichar(out, c);
		count++;
		p = g_utf8_next_char(p);
	}
	g_strchomp(out->str);
	return g_strdup(out->str);
}

/**
 * ai_turn_get_block_id:
 * @self: an #AiTurn
 *
 * Returns: the id of the block that began the turn; see
 *   ai_view_block_get_id()
 */
guint64
ai_turn_get_block_id(AiTurn *self)
{
	g_return_val_if_fail(AI_IS_TURN(self), 0);
	return self->block_id;
}

/**
 * ai_turn_get_title:
 * @self: an #AiTurn
 *
 * Returns: (transfer none): the first line of what was asked, "" when the
 *   turn has no words
 */
const gchar *
ai_turn_get_title(AiTurn *self)
{
	g_return_val_if_fail(AI_IS_TURN(self), "");
	return self->title;
}

/**
 * ai_turn_get_position:
 * @self: an #AiTurn
 *
 * Returns: where the turn begins in the transcript
 */
guint
ai_turn_get_position(AiTurn *self)
{
	g_return_val_if_fail(AI_IS_TURN(self), 0);
	return self->facts.position;
}

/**
 * ai_turn_get_n_blocks:
 * @self: an #AiTurn
 *
 * Returns: how many blocks the turn has, the question among them
 */
guint
ai_turn_get_n_blocks(AiTurn *self)
{
	g_return_val_if_fail(AI_IS_TURN(self), 0);
	return self->facts.n_blocks;
}

/**
 * ai_turn_get_started_at:
 * @self: an #AiTurn
 *
 * Returns: when it was asked, in microseconds since the Unix epoch, or 0
 *   when that is not known
 */
gint64
ai_turn_get_started_at(AiTurn *self)
{
	g_return_val_if_fail(AI_IS_TURN(self), 0);
	return self->facts.started_at;
}

/**
 * ai_turn_get_duration_us:
 * @self: an #AiTurn
 *
 * From the question to the last thing that happened in the turn, or to now
 * while it is being answered.
 *
 * Returns: microseconds, or -1 when it is not known
 */
gint64
ai_turn_get_duration_us(AiTurn *self)
{
	gint64 end;

	g_return_val_if_fail(AI_IS_TURN(self), -1);

	if (self->facts.started_at == 0)
		return -1;
	end = self->facts.running ? g_get_real_time() : self->facts.ended_at;
	/* A question by itself has not been answered in no time at all. */
	if (!self->facts.running && self->facts.n_blocks < 2)
		return -1;
	return MAX(end - self->facts.started_at, 0);
}

/**
 * ai_turn_get_running:
 * @self: an #AiTurn
 *
 * Returns: whether the turn is being answered; see
 *   ai_turn_index_set_busy()
 */
gboolean
ai_turn_get_running(AiTurn *self)
{
	g_return_val_if_fail(AI_IS_TURN(self), FALSE);
	return self->facts.running;
}

/**
 * ai_turn_get_n_tools:
 * @self: an #AiTurn
 *
 * Returns: how many tools were called
 */
guint
ai_turn_get_n_tools(AiTurn *self)
{
	g_return_val_if_fail(AI_IS_TURN(self), 0);
	return self->facts.n_tools;
}

/**
 * ai_turn_get_n_failed:
 * @self: an #AiTurn
 *
 * Returns: how many of the calls failed or were refused
 */
guint
ai_turn_get_n_failed(AiTurn *self)
{
	g_return_val_if_fail(AI_IS_TURN(self), 0);
	return self->facts.n_failed;
}

/**
 * ai_turn_get_n_errors:
 * @self: an #AiTurn
 *
 * Returns: how many errors were reported in the turn, outside a tool call
 */
guint
ai_turn_get_n_errors(AiTurn *self)
{
	g_return_val_if_fail(AI_IS_TURN(self), 0);
	return self->facts.n_errors;
}

/**
 * ai_turn_get_lines_added:
 * @self: an #AiTurn
 *
 * Returns: lines added to files
 */
guint
ai_turn_get_lines_added(AiTurn *self)
{
	g_return_val_if_fail(AI_IS_TURN(self), 0);
	return self->facts.added;
}

/**
 * ai_turn_get_lines_removed:
 * @self: an #AiTurn
 *
 * Returns: lines removed from files
 */
guint
ai_turn_get_lines_removed(AiTurn *self)
{
	g_return_val_if_fail(AI_IS_TURN(self), 0);
	return self->facts.removed;
}

static void
append_facts(AiTurn *self, AiRenderedText *out)
{
	gint64 duration = ai_turn_get_duration_us(self);
	guint start = ai_rendered_text_get_length(out);

	if (self->facts.n_tools > 0)
		ai_rendered_text_append_printf(out, AI_STYLE_DIM, "%u tool%s", self->facts.n_tools,
		                               self->facts.n_tools == 1 ? "" : "s");
	if (self->facts.n_failed > 0)
	{
		ai_rendered_text_append(out, ", ", AI_STYLE_DIM);
		ai_rendered_text_append_printf(out, AI_STYLE_TOOL_FAILED, "%u failed", self->facts.n_failed);
	}
	if (self->facts.added > 0 || self->facts.removed > 0)
	{
		if (ai_rendered_text_get_length(out) > start)
			ai_rendered_text_append(out, "  ", AI_STYLE_DEFAULT);
		ai_rendered_text_append_printf(out, AI_STYLE_ADDED, "+%u", self->facts.added);
		ai_rendered_text_append_printf(out, AI_STYLE_REMOVED, "-%u", self->facts.removed);
	}
	if (self->facts.n_errors > 0)
	{
		if (ai_rendered_text_get_length(out) > start)
			ai_rendered_text_append(out, "  ", AI_STYLE_DEFAULT);
		ai_rendered_text_append(out, "error", AI_STYLE_ERROR);
	}
	if (duration >= 0)
	{
		g_autofree gchar *text = ai_view_format_duration(duration);

		if (ai_rendered_text_get_length(out) > start)
			ai_rendered_text_append(out, "  ", AI_STYLE_DEFAULT);
		ai_rendered_text_append(out, text, self->facts.running ? AI_STYLE_TOOL_PENDING : AI_STYLE_DIM);
	}
}

/**
 * ai_turn_dup_summary:
 * @self: an #AiTurn
 *
 * What the turn took: "3 tools, 1 failed  +21-6  12s". Only what there is
 * to say; "" when there is nothing.
 *
 * Returns: (transfer full): the text
 */
gchar *
ai_turn_dup_summary(AiTurn *self)
{
	g_autoptr(AiRenderedText) out = NULL;

	g_return_val_if_fail(AI_IS_TURN(self), g_strdup(""));

	out = ai_rendered_text_new();
	append_facts(self, out);
	return g_strdup(ai_rendered_text_get_text(out));
}

/* ================================================================
 * AiTurnIndex
 * ================================================================ */

struct _AiTurnIndex
{
	GObject       parent_instance;
	AiTranscript *transcript;
	GPtrArray    *turns;
	gboolean      busy;
};

static void
turn_index_list_model_init(GListModelInterface *iface);

/**
 * AiTurnIndex:
 *
 * The turns of an #AiTranscript, as a `GListModel` that follows it.
 */
G_DEFINE_TYPE_WITH_CODE(AiTurnIndex, ai_turn_index, G_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(G_TYPE_LIST_MODEL, turn_index_list_model_init))

enum
{
	PROP_0,
	PROP_TRANSCRIPT,
	PROP_BUSY,
	N_PROPERTIES
};

static GParamSpec *properties[N_PROPERTIES];

enum
{
	SIGNAL_TURN_CHANGED,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

static AiTurn *
turn_at(AiTurnIndex *self, guint index)
{
	return g_ptr_array_index(self->turns, index);
}

/* The turn that holds block @position, or -1 before the first. */
static gint
find_turn(AiTurnIndex *self, guint position)
{
	guint low = 0;
	guint high = self->turns->len;

	while (low < high)
	{
		guint middle = low + (high - low) / 2;

		if (turn_at(self, middle)->facts.position <= position)
			low = middle + 1;
		else
			high = middle;
	}
	return (gint)low - 1;
}

/* Read the turn's blocks again, and say what is different. */
static gboolean
refresh_turn(AiTurnIndex *self, guint index)
{
	AiTurn *turn = turn_at(self, index);
	TurnFacts facts;
	guint end = index + 1 < self->turns->len ? turn_at(self, index + 1)->facts.position
		: ai_transcript_get_n_blocks(self->transcript);
	gboolean changed = FALSE;
	guint i;

	memset(&facts, 0, sizeof(facts));
	facts.position = turn->facts.position;
	facts.n_blocks = end - facts.position;
	facts.running = self->busy && index + 1 == self->turns->len;
	for (i = facts.position; i < end; i++)
	{
		AiViewBlock *block = ai_transcript_get_block(self->transcript, i);
		gint64 created = ai_view_block_get_created_at(block);

		if (i == facts.position)
			facts.started_at = created;
		facts.ended_at = MAX(facts.ended_at, MAX(created, ai_view_block_get_finished_at(block)));
		if (AI_IS_VIEW_TOOL_BLOCK(block))
		{
			AiViewToolBlock *tools = AI_VIEW_TOOL_BLOCK(block);
			guint n = ai_view_tool_block_get_n_calls(tools);
			guint k;

			facts.n_tools += n;
			facts.added += ai_view_tool_block_get_lines_added(tools);
			facts.removed += ai_view_tool_block_get_lines_removed(tools);
			for (k = 0; k < n; k++)
			{
				AiToolCall *call = ai_view_tool_block_get_call(tools, k);
				AiToolCallState state = ai_tool_call_get_state(call);

				if (state == AI_TOOL_CALL_FAILED || state == AI_TOOL_CALL_DENIED)
					facts.n_failed++;
				if (created > 0)
					facts.ended_at = MAX(facts.ended_at, created + MAX(ai_tool_call_get_duration_us(call), 0));
			}
		}
		else if (AI_IS_VIEW_STATUS_BLOCK(block) &&
		         ai_view_status_block_get_status_kind(AI_VIEW_STATUS_BLOCK(block)) == AI_VIEW_STATUS_ERROR)
			facts.n_errors++;
	}

#define TURN_CHANGED(field, property) \
	if (turn->facts.field != facts.field) \
	{ \
		turn->facts.field = facts.field; \
		changed = TRUE; \
		g_object_notify_by_pspec(G_OBJECT(turn), turn_properties[property]); \
	}

	g_object_freeze_notify(G_OBJECT(turn));
	TURN_CHANGED(started_at, TURN_PROP_STARTED_AT)
	TURN_CHANGED(running, TURN_PROP_RUNNING)
	TURN_CHANGED(ended_at, TURN_PROP_DURATION_US)
	TURN_CHANGED(n_blocks, TURN_PROP_DURATION_US)
	TURN_CHANGED(n_tools, TURN_PROP_N_TOOLS)
	TURN_CHANGED(n_failed, TURN_PROP_N_FAILED)
	TURN_CHANGED(n_errors, TURN_PROP_N_ERRORS)
	TURN_CHANGED(added, TURN_PROP_LINES_ADDED)
	TURN_CHANGED(removed, TURN_PROP_LINES_REMOVED)
	g_object_thaw_notify(G_OBJECT(turn));

#undef TURN_CHANGED

	return changed;
}

static void
refresh_and_tell(AiTurnIndex *self, guint index)
{
	if (refresh_turn(self, index))
		g_signal_emit(self, signals[SIGNAL_TURN_CHANGED], 0, index, turn_at(self, index));
}

static void
on_items_changed(GListModel *model, guint position, guint removed, guint added, gpointer user_data)
{
	AiTurnIndex *self = user_data;
	gint before = position > 0 ? find_turn(self, position - 1) : -1;
	guint first = (guint)(before + 1);
	guint gone = 0;
	guint come = 0;
	guint i;

	(void)model;
	/* Turns whose own block went. */
	while (first + gone < self->turns->len && turn_at(self, first + gone)->facts.position < position + removed)
		gone++;
	if (gone > 0)
		g_ptr_array_remove_range(self->turns, first, gone);
	for (i = first; i < self->turns->len; i++)
	{
		AiTurn *turn = turn_at(self, i);

		if (removed != added)
		{
			turn->facts.position = turn->facts.position - removed + added;
			g_object_notify_by_pspec(G_OBJECT(turn), turn_properties[TURN_PROP_POSITION]);
		}
	}
	for (i = position; i < position + added; i++)
	{
		AiViewBlock *block = ai_transcript_get_block(self->transcript, i);
		AiTurn *turn;

		if (block == NULL || !AI_IS_VIEW_TURN_BLOCK(block))
			continue;
		turn = g_object_new(AI_TYPE_TURN, NULL);
		turn->block_id = ai_view_block_get_id(block);
		turn->title = title_of(ai_view_turn_block_get_text(AI_VIEW_TURN_BLOCK(block)));
		turn->facts.position = i;
		g_ptr_array_insert(self->turns, (gint)(first + come), turn);
		come++;
	}
	/* Filled in before anybody hears of them. */
	for (i = first; i < first + come; i++)
		refresh_turn(self, i);
	if (gone > 0 || come > 0)
		g_list_model_items_changed(G_LIST_MODEL(self), first, gone, come);
	if (before >= 0 && (guint)before < self->turns->len)
		refresh_and_tell(self, (guint)before);
}

static void
on_block_changed(AiTranscript *transcript, guint position, AiViewBlock *block, gpointer user_data)
{
	AiTurnIndex *self = user_data;
	gint index = find_turn(self, position);

	(void)transcript;
	(void)block;
	if (index >= 0)
		refresh_and_tell(self, (guint)index);
}

static GType
turn_index_get_item_type(GListModel *model)
{
	(void)model;
	return AI_TYPE_TURN;
}

static guint
turn_index_get_n_items(GListModel *model)
{
	return AI_TURN_INDEX(model)->turns->len;
}

static gpointer
turn_index_get_item(GListModel *model, guint position)
{
	AiTurnIndex *self = AI_TURN_INDEX(model);

	return position < self->turns->len ? g_object_ref(turn_at(self, position)) : NULL;
}

static void
turn_index_list_model_init(GListModelInterface *iface)
{
	iface->get_item_type = turn_index_get_item_type;
	iface->get_n_items = turn_index_get_n_items;
	iface->get_item = turn_index_get_item;
}

static void
ai_turn_index_dispose(GObject *object)
{
	AiTurnIndex *self = AI_TURN_INDEX(object);

	if (self->transcript != NULL)
	{
		g_signal_handlers_disconnect_by_data(self->transcript, self);
		g_clear_object(&self->transcript);
	}
	G_OBJECT_CLASS(ai_turn_index_parent_class)->dispose(object);
}

static void
ai_turn_index_finalize(GObject *object)
{
	g_ptr_array_unref(AI_TURN_INDEX(object)->turns);
	G_OBJECT_CLASS(ai_turn_index_parent_class)->finalize(object);
}

static void
ai_turn_index_constructed(GObject *object)
{
	AiTurnIndex *self = AI_TURN_INDEX(object);

	G_OBJECT_CLASS(ai_turn_index_parent_class)->constructed(object);
	if (self->transcript == NULL)
		self->transcript = ai_transcript_new();
	on_items_changed(G_LIST_MODEL(self->transcript), 0, 0, ai_transcript_get_n_blocks(self->transcript), self);
	g_signal_connect(self->transcript, "items-changed", G_CALLBACK(on_items_changed), self);
	g_signal_connect(self->transcript, "block-changed", G_CALLBACK(on_block_changed), self);
}

static void
ai_turn_index_get_property(GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
	AiTurnIndex *self = AI_TURN_INDEX(object);

	switch (id)
	{
		case PROP_TRANSCRIPT: g_value_set_object(value, self->transcript); break;
		case PROP_BUSY:       g_value_set_boolean(value, self->busy); break;
		default: G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec); break;
	}
}

static void
ai_turn_index_set_property(GObject *object, guint id, const GValue *value, GParamSpec *pspec)
{
	AiTurnIndex *self = AI_TURN_INDEX(object);

	switch (id)
	{
		case PROP_TRANSCRIPT: self->transcript = g_value_dup_object(value); break;
		case PROP_BUSY:       ai_turn_index_set_busy(self, g_value_get_boolean(value)); break;
		default: G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec); break;
	}
}

static void
ai_turn_index_class_init(AiTurnIndexClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->constructed = ai_turn_index_constructed;
	object_class->dispose = ai_turn_index_dispose;
	object_class->finalize = ai_turn_index_finalize;
	object_class->get_property = ai_turn_index_get_property;
	object_class->set_property = ai_turn_index_set_property;
	/**
	 * AiTurnIndex:transcript:
	 *
	 * The transcript the turns are those of.
	 */
	properties[PROP_TRANSCRIPT] = g_param_spec_object("transcript", "Transcript", "The transcript the turns are those of",
		AI_TYPE_TRANSCRIPT, G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS);
	/**
	 * AiTurnIndex:busy:
	 *
	 * Whether the last turn is being answered. A transcript cannot tell ---
	 * between two tools nothing in it is unfinished --- so a frontend binds
	 * this to #AiConversation:busy.
	 */
	properties[PROP_BUSY] = g_param_spec_boolean("busy", "Busy", "Whether the last turn is being answered",
		FALSE, G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);
	g_object_class_install_properties(object_class, N_PROPERTIES, properties);
	/**
	 * AiTurnIndex::turn-changed:
	 * @self: the index
	 * @index_: which turn
	 * @turn: the turn
	 *
	 * Something about a turn is different: a tool finished, lines were
	 * added, it ended. #GListModel::items-changed is for turns that come
	 * and go. Each change is also notified on the #AiTurn itself.
	 */
	signals[SIGNAL_TURN_CHANGED] = g_signal_new("turn-changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
		0, NULL, NULL, NULL, G_TYPE_NONE, 2, G_TYPE_UINT, AI_TYPE_TURN);
}

static void
ai_turn_index_init(AiTurnIndex *self)
{
	self->turns = g_ptr_array_new_with_free_func(g_object_unref);
}

/**
 * ai_turn_index_new:
 * @transcript: (transfer none): a transcript
 *
 * The turns of @transcript, as a #GListModel of #AiTurn that follows it.
 *
 * Returns: (transfer full): a new #AiTurnIndex
 */
AiTurnIndex *
ai_turn_index_new(AiTranscript *transcript)
{
	g_return_val_if_fail(AI_IS_TRANSCRIPT(transcript), NULL);

	return g_object_new(AI_TYPE_TURN_INDEX, "transcript", transcript, NULL);
}

/**
 * ai_turn_index_get_transcript:
 * @self: an #AiTurnIndex
 *
 * Returns: (transfer none): the transcript
 */
AiTranscript *
ai_turn_index_get_transcript(AiTurnIndex *self)
{
	g_return_val_if_fail(AI_IS_TURN_INDEX(self), NULL);
	return self->transcript;
}

/**
 * ai_turn_index_get_n_turns:
 * @self: an #AiTurnIndex
 *
 * Returns: how many turns there are
 */
guint
ai_turn_index_get_n_turns(AiTurnIndex *self)
{
	g_return_val_if_fail(AI_IS_TURN_INDEX(self), 0);
	return self->turns->len;
}

/**
 * ai_turn_index_get_turn:
 * @self: an #AiTurnIndex
 * @index_: which turn
 *
 * Returns: (transfer none) (nullable): the turn, or %NULL past the end
 */
AiTurn *
ai_turn_index_get_turn(
	AiTurnIndex *self,
	guint        index_
){
	g_return_val_if_fail(AI_IS_TURN_INDEX(self), NULL);
	return index_ < self->turns->len ? turn_at(self, index_) : NULL;
}

/**
 * ai_turn_index_find:
 * @self: an #AiTurnIndex
 * @position: a block's position in the transcript
 *
 * Returns: the turn that block belongs to, or -1 when it comes before the
 *   first
 */
gint
ai_turn_index_find(
	AiTurnIndex *self,
	guint        position
){
	g_return_val_if_fail(AI_IS_TURN_INDEX(self), -1);
	return find_turn(self, position);
}

/**
 * ai_turn_index_next:
 * @self: an #AiTurnIndex
 * @position: a block's position in the transcript
 *
 * Returns: the position the next turn begins at, or -1 after the last
 */
gint
ai_turn_index_next(
	AiTurnIndex *self,
	guint        position
){
	guint index;

	g_return_val_if_fail(AI_IS_TURN_INDEX(self), -1);
	index = (guint)(find_turn(self, position) + 1);
	return index < self->turns->len ? (gint)turn_at(self, index)->facts.position : -1;
}

/**
 * ai_turn_index_previous:
 * @self: an #AiTurnIndex
 * @position: a block's position in the transcript
 *
 * From inside a turn this is its own beginning, and from there the turn
 * before, which is how "up" works in an editor.
 *
 * Returns: a position, or -1 when there is no turn before
 */
gint
ai_turn_index_previous(
	AiTurnIndex *self,
	guint        position
){
	g_return_val_if_fail(AI_IS_TURN_INDEX(self), -1);
	if (position == 0)
		return -1;
	{
		gint index = find_turn(self, position - 1);

		return index >= 0 ? (gint)turn_at(self, (guint)index)->facts.position : -1;
	}
}

/**
 * ai_turn_index_get_busy:
 * @self: an #AiTurnIndex
 *
 * Returns: whether the last turn is being answered
 */
gboolean
ai_turn_index_get_busy(AiTurnIndex *self)
{
	g_return_val_if_fail(AI_IS_TURN_INDEX(self), FALSE);
	return self->busy;
}

/**
 * ai_turn_index_set_busy:
 * @self: an #AiTurnIndex
 * @busy: whether the last turn is being answered
 *
 * Sets #AiTurnIndex:busy.
 */
void
ai_turn_index_set_busy(
	AiTurnIndex *self,
	gboolean     busy
){
	g_return_if_fail(AI_IS_TURN_INDEX(self));

	busy = busy != FALSE;
	if (self->busy == busy)
		return;
	self->busy = busy;
	g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_BUSY]);
	if (self->turns->len > 0)
		refresh_and_tell(self, self->turns->len - 1);
}

/* @text cut to @width columns, with an ellipsis when something went. */
static gchar *
fit_text(const gchar *text, guint width)
{
	const gchar *p = text;
	guint used = 0;

	if (ai_style_text_width(text) <= width)
		return g_strdup(text);
	while (*p != '\0')
	{
		guint cells = ai_style_char_width(g_utf8_get_char(p));

		if (used + cells + 1 > width)
			break;
		used += cells;
		p = g_utf8_next_char(p);
	}
	{
		g_autofree gchar *kept = g_strndup(text, (gsize)(p - text));

		return width > 0 ? g_strconcat(kept, "…", NULL) : g_strdup("");
	}
}

/**
 * ai_turn_index_render:
 * @self: an #AiTurnIndex
 * @width: the columns there are, or 0 for as many as it takes
 * @height: the lines there are, or 0 for all turns
 * @position: the block the reader is at
 * @out_first: (out) (optional): the turn on the first line
 *
 * The turns as a narrow list for the side of a transcript: one line each,
 * the one that holds @position marked, and beside the title what the turn
 * took when there is room for it. With more turns than lines it shows those
 * around the marked one.
 *
 * Line n is turn @out_first + n, which is all a frontend needs to make the
 * lines something to click on.
 *
 * Returns: (transfer full): the lines
 */
AiRenderedText *
ai_turn_index_render(
	AiTurnIndex *self,
	guint        width,
	guint        height,
	guint        position,
	guint       *out_first
){
	AiRenderedText *out;
	gint current;
	guint first = 0;
	guint count;
	guint i;

	g_return_val_if_fail(AI_IS_TURN_INDEX(self), NULL);

	out = ai_rendered_text_new();
	current = find_turn(self, position);
	count = self->turns->len;
	if (height > 0 && count > height)
	{
		first = current > (gint)(height / 2) ? (guint)current - height / 2 : 0;
		first = MIN(first, count - height);
		count = height;
	}
	if (out_first != NULL)
		*out_first = first;
	for (i = first; i < first + count; i++)
	{
		AiTurn *turn = turn_at(self, i);
		g_autoptr(AiRenderedText) facts = ai_rendered_text_new();
		g_autofree gchar *title = NULL;
		gboolean here = (gint)i == current;
		guint room;
		guint taken;

		if (i > first)
			ai_rendered_text_append(out, "\n", AI_STYLE_DEFAULT);
		append_facts(turn, facts);
		taken = ai_style_text_width(ai_rendered_text_get_text(facts));
		room = width == 0 ? G_MAXUINT : width > 2 ? width - 2 : 0;
		/* The title comes first; the figures need twenty columns of it
		 * left, or the whole of a shorter one. */
		if (width > 0 && taken > 0 &&
		    room < taken + 2 + MIN(ai_style_text_width(turn->title), 20))
			taken = 0;
		if (taken > 0 && width > 0)
			room -= taken + 2;
		title = fit_text(turn->title[0] != '\0' ? turn->title : "…", room);
		if (width != 1)
			ai_rendered_text_append(out, here ? "▸ " : "  ", here ? AI_STYLE_MARKER : AI_STYLE_DEFAULT);
		else
			ai_rendered_text_append(out, here ? "▸" : "·", AI_STYLE_MARKER);
		ai_rendered_text_append(out, title, here ? AI_STYLE_STRONG
			: turn->facts.n_errors > 0 ? AI_STYLE_ERROR : AI_STYLE_DEFAULT);
		if (taken > 0)
		{
			guint pad = width > 0 ? room - ai_style_text_width(title) + 2 : 2;

			while (pad-- > 0)
				ai_rendered_text_append(out, " ", AI_STYLE_DEFAULT);
			ai_rendered_text_append_rendered(out, facts);
		}
	}
	return out;
}
