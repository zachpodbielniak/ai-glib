/*
 * ai-usage-ledger.c - What was used, turn by turn
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * A directory of line files that are only ever added to: one per month of
 * what ai-glib's own turns used, and one per provider of what was read out
 * of a CLI's transcripts.  A line says what was used and, when the provider
 * said so itself, what it cost.  A cost from a price table is never written
 * down: it is worked out when it is asked for, so a corrected price or a
 * newly mapped model applies to what was used before.
 *
 * The same turn can be in both: ai-glib ran it, and the CLI wrote it in the
 * transcript that was imported later.  The transcript wins for the time it
 * covers, since it also has what the person did in that session without us.
 */

#include "config.h"

#include <string.h>
#include <sys/stat.h>

#include <glib/gstdio.h>

#include "store/ai-usage-ledger.h"
#include "store/ai-store-private.h"
#include "core/ai-client.h"
#include "core/ai-enums.h"
#include "core/ai-error.h"
#include "core/ai-json-util.h"
#include "core/ai-native-session.h"

#define LEDGER_MAX_BYTES     ((gsize)512 * 1024 * 1024)
#define TRANSCRIPT_MAX_BYTES ((gsize)512 * 1024 * 1024)

/* Kinds of token.  `input` is fresh input alone, whatever the provider's
 * own convention: see ai_usage_record_new_for_turn(). */
enum { TOK_INPUT, TOK_OUTPUT, TOK_CACHE_READ, TOK_CACHE_WRITE,
       TOK_CACHE_WRITE_LONG, TOK_REASONING, N_TOKENS };

static const gchar *const token_names[N_TOKENS] = {
	"input", "output", "cache-read", "cache-write", "cache-write-long",
	"reasoning"
};

/* ================================================================
 * One turn
 * ================================================================ */

enum { STR_PROVIDER, STR_MODEL, STR_ACCOUNT, STR_PROJECT, STR_THREAD,
       STR_NATIVE, N_STRINGS };

static const struct { const gchar *name; const gchar *blurb; } strings[] = {
	{ "provider", "The canonical provider name" },
	{ "model", "The model" },
	{ "account", "Which account, such as its config directory" },
	{ "project", "The project" },
	{ "thread", "The AiThread it was part of" },
	{ "native-session", "The wrapped CLI's session id" }
};

struct _AiUsageRecord
{
	GObject parent_instance;

	gchar  *strings[N_STRINGS];
	gint64  tokens[N_TOKENS];
	gint64  time_us;
	gint64  cost_micros;    /* stated by the provider, or -1 */
	guint   requests;       /* how many the counts are a sum of; 0 unknown */
	gchar  *key;            /* imports: what makes it the same turn */
};

/**
 * AiUsageRecord:
 *
 * What one turn or one request used.
 */
G_DEFINE_FINAL_TYPE(AiUsageRecord, ai_usage_record, G_TYPE_OBJECT)

enum
{
	RECORD_0,
	RECORD_STRINGS,
	RECORD_TOKENS = RECORD_STRINGS + N_STRINGS,
	RECORD_TIME = RECORD_TOKENS + N_TOKENS,
	RECORD_COST,
	RECORD_REQUESTS,
	N_RECORD_PROPS
};

static GParamSpec *record_properties[N_RECORD_PROPS];

static void
ai_usage_record_get_property(GObject *object, guint id, GValue *value,
                             GParamSpec *spec)
{
	AiUsageRecord *self = AI_USAGE_RECORD(object);

	if (id >= RECORD_STRINGS && id < RECORD_TOKENS)
		g_value_set_string(value, self->strings[id - RECORD_STRINGS]);
	else if (id >= RECORD_TOKENS && id < RECORD_TIME)
		g_value_set_int64(value, self->tokens[id - RECORD_TOKENS]);
	else if (id == RECORD_TIME)
		g_value_set_int64(value, self->time_us);
	else if (id == RECORD_COST)
		g_value_set_int64(value, self->cost_micros);
	else if (id == RECORD_REQUESTS)
		g_value_set_uint(value, self->requests);
	else
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, spec);
}

static void
set_text(gchar **field, const gchar *value)
{
	g_free(*field);
	*field = value != NULL && value[0] != '\0' ? g_utf8_make_valid(value, -1) : NULL;
}

static void
ai_usage_record_set_property(GObject *object, guint id, const GValue *value,
                             GParamSpec *spec)
{
	AiUsageRecord *self = AI_USAGE_RECORD(object);

	if (id >= RECORD_STRINGS && id < RECORD_TOKENS)
		set_text(&self->strings[id - RECORD_STRINGS], g_value_get_string(value));
	else if (id >= RECORD_TOKENS && id < RECORD_TIME)
		self->tokens[id - RECORD_TOKENS] = g_value_get_int64(value);
	else if (id == RECORD_TIME)
		self->time_us = g_value_get_int64(value);
	else if (id == RECORD_COST)
		self->cost_micros = g_value_get_int64(value);
	else if (id == RECORD_REQUESTS)
		self->requests = g_value_get_uint(value);
	else
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, spec);
}

static void
ai_usage_record_finalize(GObject *object)
{
	AiUsageRecord *self = AI_USAGE_RECORD(object);
	guint i;

	for (i = 0; i < N_STRINGS; i++)
		g_free(self->strings[i]);

	g_free(self->key);

	G_OBJECT_CLASS(ai_usage_record_parent_class)->finalize(object);
}

static void
ai_usage_record_class_init(AiUsageRecordClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);
	GParamFlags flags = G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS;
	guint i;

	object_class->get_property = ai_usage_record_get_property;
	object_class->set_property = ai_usage_record_set_property;
	object_class->finalize = ai_usage_record_finalize;

	for (i = 0; i < N_STRINGS; i++)
		record_properties[RECORD_STRINGS + i] = g_param_spec_string(
			strings[i].name, strings[i].name, strings[i].blurb, NULL, flags);

	for (i = 0; i < N_TOKENS; i++)
		record_properties[RECORD_TOKENS + i] = g_param_spec_int64(token_names[i],
			token_names[i], "Tokens of this kind, or -1 when not stated",
			-1, G_MAXINT64, -1, flags);

	record_properties[RECORD_TIME] = g_param_spec_int64("time", "time",
		"When, in microseconds since the epoch", 0, G_MAXINT64, 0, flags);
	record_properties[RECORD_COST] = g_param_spec_int64("cost-micros",
		"cost-micros", "What the provider said it cost in millionths of a "
		"dollar, or -1 when it did not say", -1, G_MAXINT64, -1, flags);
	record_properties[RECORD_REQUESTS] = g_param_spec_uint("requests",
		"requests", "How many requests the counts are a sum of, or 0 when not "
		"known", 0, G_MAXUINT, 0, flags);
	g_object_class_install_properties(object_class, N_RECORD_PROPS,
	                                  record_properties);
}

static void
ai_usage_record_init(AiUsageRecord *self)
{
	guint i;

	for (i = 0; i < N_TOKENS; i++)
		self->tokens[i] = -1;

	self->cost_micros = -1;
}

/**
 * ai_usage_record_new:
 * @provider: the canonical provider name
 * @model: (nullable): the model
 * @time_us: when, in microseconds since the epoch
 *
 * A record with nothing counted yet. Its properties are the rest of it. For
 * a turn #AiProvider ran, ai_usage_record_new_for_turn() fills them in.
 *
 * Returns: (transfer full): a new record
 */
AiUsageRecord *
ai_usage_record_new(const gchar *provider, const gchar *model, gint64 time_us)
{
	AiUsageRecord *self;

	g_return_val_if_fail(provider != NULL, NULL);

	self = g_object_new(AI_TYPE_USAGE_RECORD, NULL);
	set_text(&self->strings[STR_PROVIDER], provider);
	set_text(&self->strings[STR_MODEL], model);
	self->time_us = time_us;
	return self;
}

/* Whether a provider's input count includes what came from a cache.  Codex
 * says so; Anthropic's leaves it out.  The others that report a cache have
 * not said, and theirs is kept as it came. */
static gboolean
input_has_cached(const gchar *provider)
{
	return g_strcmp0(provider, "codex-cli") == 0;
}

/**
 * ai_usage_record_new_for_turn:
 * @provider: who the turn was with
 * @usage: (nullable): what ai_response_get_usage() says, or %NULL when
 *   nothing was reported
 * @cost_micros: what ai_response_get_cost_micros() says
 * @time_us: when the turn ended
 *
 * What one turn used. Providers do not agree on whether input tokens
 * include those that came from a cache; where a provider's are known to,
 * they are taken out, so that records of different providers add up. Set `thread` and `project` before
 * adding it.
 *
 * Returns: (transfer full): a new record
 */
AiUsageRecord *
ai_usage_record_new_for_turn(
	AiProvider *provider,
	AiUsage    *usage,
	gint64      cost_micros,
	gint64      time_us
){
	AiUsageRecord *self;
	const gchar *name;

	g_return_val_if_fail(AI_IS_PROVIDER(provider), NULL);

	name = ai_provider_type_to_string(ai_provider_get_provider_type(provider));
	self = ai_usage_record_new(name, NULL, time_us);
	self->cost_micros = MAX(cost_micros, -1);

	if (AI_IS_CLI_CLIENT(provider))
	{
		AiCliClient *cli = AI_CLI_CLIENT(provider);

		set_text(&self->strings[STR_MODEL], ai_cli_client_get_model(cli));
		set_text(&self->strings[STR_ACCOUNT], ai_cli_client_get_config_dir(cli));
		set_text(&self->strings[STR_NATIVE], ai_cli_client_get_session_id(cli));
	}
	else if (AI_IS_CLIENT(provider))
	{
		set_text(&self->strings[STR_MODEL],
		         ai_client_get_model(AI_CLIENT(provider)));
	}

	if (usage != NULL)
	{
		gint64 read = ai_usage_get_cache_read_tokens(usage);
		gint64 written = ai_usage_get_cache_write_tokens(usage);

		self->tokens[TOK_INPUT] = ai_usage_get_input_tokens(usage);
		self->tokens[TOK_OUTPUT] = ai_usage_get_output_tokens(usage);
		self->tokens[TOK_CACHE_READ] = read;
		self->tokens[TOK_CACHE_WRITE] = written;

		if (input_has_cached(name))
			self->tokens[TOK_INPUT] = MAX(self->tokens[TOK_INPUT]
				- MAX(read, 0) - MAX(written, 0), 0);
	}

	return self;
}

static gchar *
record_to_line(AiUsageRecord *self)
{
	g_autoptr(JsonNode) node = json_node_new(JSON_NODE_OBJECT);
	JsonObject *object = json_object_new();
	guint i;

	json_object_set_int_member(object, "time", self->time_us);

	for (i = 0; i < N_STRINGS; i++)
		ai_store_json_set_string(object, strings[i].name, self->strings[i]);

	for (i = 0; i < N_TOKENS; i++)
		if (self->tokens[i] >= 0)
			json_object_set_int_member(object, token_names[i], self->tokens[i]);

	if (self->cost_micros >= 0)
		json_object_set_int_member(object, "cost-micros", self->cost_micros);

	if (self->requests > 0)
		json_object_set_int_member(object, "requests", self->requests);

	ai_store_json_set_string(object, "key", self->key);
	json_node_take_object(node, object);
	return ai_store_json_text(node, FALSE);
}

static AiUsageRecord *
record_from_json(JsonObject *object)
{
	AiUsageRecord *self = g_object_new(AI_TYPE_USAGE_RECORD, NULL);
	guint i;

	self->time_us = ai_json_get_int(object, "time", 0);

	for (i = 0; i < N_STRINGS; i++)
		self->strings[i] = g_strdup(ai_json_get_string(object, strings[i].name,
		                                               NULL));

	for (i = 0; i < N_TOKENS; i++)
		self->tokens[i] = MAX(ai_json_get_int(object, token_names[i], -1), -1);

	self->cost_micros = MAX(ai_json_get_int(object, "cost-micros", -1), -1);
	self->requests = (guint)CLAMP(ai_json_get_int(object, "requests", 0), 0,
	                              G_MAXUINT);
	self->key = g_strdup(ai_json_get_string(object, "key", NULL));
	return self;
}

/* ================================================================
 * Sums
 * ================================================================ */

#define N_LABELS (6)

static const struct { AiUsageGroup group; const gchar *name; } labels[N_LABELS] = {
	{ AI_USAGE_GROUP_DAY, "day" }, { AI_USAGE_GROUP_PROVIDER, "provider" },
	{ AI_USAGE_GROUP_MODEL, "model" }, { AI_USAGE_GROUP_PROJECT, "project" },
	{ AI_USAGE_GROUP_ACCOUNT, "account" }, { AI_USAGE_GROUP_THREAD, "thread" }
};

struct _AiUsageSummary
{
	GObject parent_instance;

	gchar   *labels[N_LABELS];
	gint64   tokens[N_TOKENS];
	guint64  turns;
	guint64  unpriced;
	gint64   cost_micros;
	gint64   estimated_micros;
};

/**
 * AiUsageSummary:
 *
 * One sum.
 */
G_DEFINE_FINAL_TYPE(AiUsageSummary, ai_usage_summary, G_TYPE_OBJECT)

static void
ai_usage_summary_finalize(GObject *object)
{
	AiUsageSummary *self = AI_USAGE_SUMMARY(object);
	guint i;

	for (i = 0; i < N_LABELS; i++)
		g_free(self->labels[i]);

	G_OBJECT_CLASS(ai_usage_summary_parent_class)->finalize(object);
}

static void
ai_usage_summary_class_init(AiUsageSummaryClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = ai_usage_summary_finalize;
}

static void
ai_usage_summary_init(AiUsageSummary *self)
{
}

/**
 * ai_usage_summary_get_label:
 * @self: a sum
 * @group: one of the groups it was made by
 *
 * Returns: (transfer none) (nullable): the day as `2026-09-08`, or the
 *   provider, model and so on; %NULL when it was not recorded, or not
 *   grouped by
 */
const gchar *
ai_usage_summary_get_label(AiUsageSummary *self, AiUsageGroup group)
{
	guint i;

	g_return_val_if_fail(AI_IS_USAGE_SUMMARY(self), NULL);

	for (i = 0; i < N_LABELS; i++)
		if (labels[i].group == group)
			return self->labels[i];

	return NULL;
}

/**
 * ai_usage_summary_get_turns:
 * @self: a sum
 *
 * Returns: how many records are in it. ai-glib's own are one per turn; one
 *   read from a transcript is one request.
 */
guint64
ai_usage_summary_get_turns(AiUsageSummary *self)
{
	g_return_val_if_fail(AI_IS_USAGE_SUMMARY(self), 0);

	return self->turns;
}

/**
 * ai_usage_summary_get_tokens:
 * @self: a sum
 * @kind: `input` (fresh input alone), `output`, `cache-read`,
 *   `cache-write`, `cache-write-long`, or `reasoning`, which is part of
 *   `output`
 *
 * Returns: how many tokens of that kind were reported
 */
gint64
ai_usage_summary_get_tokens(AiUsageSummary *self, const gchar *kind)
{
	guint i;

	g_return_val_if_fail(AI_IS_USAGE_SUMMARY(self), 0);

	for (i = 0; i < N_TOKENS; i++)
		if (g_strcmp0(kind, token_names[i]) == 0)
			return self->tokens[i];

	g_return_val_if_reached(0);
}

/**
 * ai_usage_summary_get_cost_micros:
 * @self: a sum
 *
 * What it cost, as far as that is known: what providers stated, and the
 * published price of the rest. A turn that is part of a subscription is
 * counted at what the API would have charged. When
 * ai_usage_summary_get_unpriced() is not 0 the real figure is higher.
 *
 * Returns: millionths of a dollar, or -1 when no cost in it is known
 */
gint64
ai_usage_summary_get_cost_micros(AiUsageSummary *self)
{
	g_return_val_if_fail(AI_IS_USAGE_SUMMARY(self), -1);

	return self->unpriced == self->turns ? -1 : self->cost_micros;
}

/**
 * ai_usage_summary_get_estimated_micros:
 * @self: a sum
 *
 * Returns: how much of the cost comes from a price table and not from the
 *   provider, in millionths of a dollar
 */
gint64
ai_usage_summary_get_estimated_micros(AiUsageSummary *self)
{
	g_return_val_if_fail(AI_IS_USAGE_SUMMARY(self), 0);

	return self->estimated_micros;
}

/**
 * ai_usage_summary_get_unpriced:
 * @self: a sum
 *
 * Returns: how many of its turns have no known cost
 */
guint64
ai_usage_summary_get_unpriced(AiUsageSummary *self)
{
	g_return_val_if_fail(AI_IS_USAGE_SUMMARY(self), 0);

	return self->unpriced;
}

/*
 * One CSV field.  A name that starts like a formula is given a quote in
 * front: a spreadsheet would otherwise run it, and a branch or directory
 * name is not always the person's own.
 */
static void
add_field(GString *out, const gchar *text)
{
	const gchar *p;

	if (out->len > 0 && out->str[out->len - 1] != '\n')
		g_string_append_c(out, ',');

	g_string_append_c(out, '"');

	if (text != NULL && text[0] != '\0' && strchr("=+-@\t\r", text[0]) != NULL)
		g_string_append_c(out, '\'');

	for (p = text != NULL ? text : ""; *p != '\0'; p++)
	{
		if (*p == '"')
			g_string_append_c(out, '"');
		g_string_append_c(out, *p);
	}

	g_string_append_c(out, '"');
}

/* A number, or nothing for one that is not known. */
static void
add_number(GString *out, gint64 value)
{
	if (value >= 0)
		g_string_append_printf(out, ",%" G_GINT64_FORMAT, value);
	else
		g_string_append_c(out, ',');
}

static void
add_dollars(GString *out, gint64 micros)
{
	if (micros >= 0)
		g_string_append_printf(out, ",%" G_GINT64_FORMAT ".%06d",
		                       micros / 1000000, (gint)(micros % 1000000));
	else
		g_string_append_c(out, ',');
}

/**
 * ai_usage_summaries_to_csv:
 * @summaries: (element-type AiUsageSummary): sums
 * @groups: what they were grouped by
 *
 * A table with a header: the groups, `turns`, the kinds of token,
 * `cost_usd`, `estimated_usd` and `unpriced_turns`. A cost that is not
 * known is an empty field, never 0.
 *
 * Returns: (transfer full): the CSV
 */
gchar *
ai_usage_summaries_to_csv(GList *summaries, AiUsageGroup groups)
{
	GString *out = g_string_new(NULL);
	GList *iter;
	guint i;

	for (i = 0; i < N_LABELS; i++)
		if ((groups & labels[i].group) != 0)
			g_string_append_printf(out, "%s,", labels[i].name);

	g_string_append(out, "turns,input,output,cache_read,cache_write,"
		"cache_write_long,reasoning,cost_usd,estimated_usd,unpriced_turns\n");

	for (iter = summaries; iter != NULL; iter = iter->next)
	{
		AiUsageSummary *self = iter->data;
		gsize start = out->len;

		for (i = 0; i < N_LABELS; i++)
			if ((groups & labels[i].group) != 0)
				add_field(out, self->labels[i]);

		g_string_append_printf(out, "%s%" G_GUINT64_FORMAT,
		                       out->len > start ? "," : "", self->turns);

		for (i = 0; i < N_TOKENS; i++)
			add_number(out, self->tokens[i]);

		add_dollars(out, ai_usage_summary_get_cost_micros(self));
		add_dollars(out, self->estimated_micros);
		g_string_append_printf(out, ",%" G_GUINT64_FORMAT "\n", self->unpriced);
	}

	return g_string_free(out, FALSE);
}

/**
 * ai_usage_summaries_to_json:
 * @summaries: (element-type AiUsageSummary): sums
 * @groups: what they were grouped by
 *
 * The same as an array of objects. What is not known is null.
 *
 * Returns: (transfer full): the JSON
 */
gchar *
ai_usage_summaries_to_json(GList *summaries, AiUsageGroup groups)
{
	g_autoptr(JsonNode) node = json_node_new(JSON_NODE_ARRAY);
	JsonArray *array = json_array_new();
	GList *iter;
	guint i;

	for (iter = summaries; iter != NULL; iter = iter->next)
	{
		AiUsageSummary *self = iter->data;
		JsonObject *object = json_object_new();
		gint64 cost = ai_usage_summary_get_cost_micros(self);

		for (i = 0; i < N_LABELS; i++)
		{
			if ((groups & labels[i].group) == 0)
				continue;
			if (self->labels[i] != NULL)
				json_object_set_string_member(object, labels[i].name,
				                              self->labels[i]);
			else
				json_object_set_null_member(object, labels[i].name);
		}

		json_object_set_int_member(object, "turns", (gint64)self->turns);

		for (i = 0; i < N_TOKENS; i++)
		{
			g_autofree gchar *name = g_strdelimit(g_strdup(token_names[i]), "-", '_');

			json_object_set_int_member(object, name, self->tokens[i]);
		}

		if (cost >= 0)
			json_object_set_double_member(object, "cost_usd", cost / 1000000.0);
		else
			json_object_set_null_member(object, "cost_usd");

		json_object_set_double_member(object, "estimated_usd",
		                              self->estimated_micros / 1000000.0);
		json_object_set_int_member(object, "unpriced_turns", (gint64)self->unpriced);
		json_array_add_object_element(array, object);
	}

	json_node_take_array(node, array);
	return ai_store_json_text(node, TRUE);
}

/* ================================================================
 * The ledger
 * ================================================================ */

struct _AiUsageLedger
{
	GObject parent_instance;

	gchar *directory;
};

/**
 * AiUsageLedger:
 *
 * Every turn that was counted, and sums of them.
 */
G_DEFINE_FINAL_TYPE(AiUsageLedger, ai_usage_ledger, G_TYPE_OBJECT)

static void
ai_usage_ledger_finalize(GObject *object)
{
	g_free(AI_USAGE_LEDGER(object)->directory);

	G_OBJECT_CLASS(ai_usage_ledger_parent_class)->finalize(object);
}

static void
ai_usage_ledger_class_init(AiUsageLedgerClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = ai_usage_ledger_finalize;
}

static void
ai_usage_ledger_init(AiUsageLedger *self)
{
}

/**
 * ai_usage_ledger_new:
 * @directory: (nullable): where it is kept, or %NULL for
 *   `$XDG_STATE_HOME/ai-glib/usage`
 *
 * Returns: (transfer full): a ledger; nothing is touched until it is used
 */
AiUsageLedger *
ai_usage_ledger_new(const gchar *directory)
{
	AiUsageLedger *self = g_object_new(AI_TYPE_USAGE_LEDGER, NULL);

	self->directory = directory != NULL ? g_strdup(directory)
		: g_build_filename(g_get_user_state_dir(), "ai-glib", "usage", NULL);
	return self;
}

/**
 * ai_usage_ledger_get_directory:
 * @self: a ledger
 *
 * Returns: (transfer none): where it is kept
 */
const gchar *
ai_usage_ledger_get_directory(AiUsageLedger *self)
{
	g_return_val_if_fail(AI_IS_USAGE_LEDGER(self), NULL);

	return self->directory;
}

static gint
lock(const gchar *directory, gboolean exclusive, GCancellable *cancellable,
     GError **error)
{
	g_autofree gchar *path = g_build_filename(directory, ".lock", NULL);

	return ai_store_lock(path, exclusive, cancellable, error);
}

static gchar *
month_of(gint64 time_us)
{
	g_autoptr(GDateTime) when = ai_store_time_from_us(time_us, FALSE);

	return when != NULL ? g_date_time_format(when, "%Y-%m.jsonl")
		: g_strdup("0000-00.jsonl");
}

static gboolean
append_line(const gchar *directory, const gchar *name, const gchar *text,
            GCancellable *cancellable, GError **error)
{
	g_autofree gchar *path = g_build_filename(directory, name, NULL);
	gboolean ok;
	gint fd;

	if (!ai_store_make_directory(directory, error))
		return FALSE;

	fd = lock(directory, TRUE, cancellable, error);

	if (fd < 0)
		return FALSE;

	ok = ai_store_append_file(path, NULL, text, strlen(text), NULL, error);
	ai_store_unlock(fd);
	return ok;
}

static gchar *
record_line_for_file(AiUsageRecord *record, gchar **out_name)
{
	g_autofree gchar *line = record_to_line(record);

	*out_name = month_of(record->time_us);
	return g_strconcat(line, "\n", NULL);
}

/**
 * ai_usage_ledger_add:
 * @self: a ledger
 * @record: what one turn used
 * @cancellable: (nullable): a #GCancellable
 * @error: return location for a #GError
 *
 * Writes down a turn. Several processes may share a ledger. Blocks; a
 * program with a main loop uses ai_usage_ledger_add_async().
 *
 * Returns: whether it was written
 */
gboolean
ai_usage_ledger_add(
	AiUsageLedger  *self,
	AiUsageRecord  *record,
	GCancellable   *cancellable,
	GError        **error
){
	g_autofree gchar *name = NULL;
	g_autofree gchar *line = NULL;

	g_return_val_if_fail(AI_IS_USAGE_LEDGER(self), FALSE);
	g_return_val_if_fail(AI_IS_USAGE_RECORD(record), FALSE);

	line = record_line_for_file(record, &name);
	return append_line(self->directory, name, line, cancellable, error);
}

static void
add_worker(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	gchar **job = data;
	g_autoptr(GError) error = NULL;

	if (append_line(AI_USAGE_LEDGER(source)->directory, job[0], job[1],
	                cancellable, &error))
		g_task_return_boolean(task, TRUE);
	else
		g_task_return_error(task, g_steal_pointer(&error));
}

/**
 * ai_usage_ledger_add_async:
 * @self: a ledger
 * @record: what one turn used; read before this returns
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async) (nullable): called when done
 * @user_data: data for @callback
 *
 * As ai_usage_ledger_add(), without blocking.
 */
void
ai_usage_ledger_add_async(
	AiUsageLedger       *self,
	AiUsageRecord       *record,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	gchar **job;

	g_return_if_fail(AI_IS_USAGE_LEDGER(self));
	g_return_if_fail(AI_IS_USAGE_RECORD(record));

	job = g_new0(gchar *, 3);
	job[1] = record_line_for_file(record, &job[0]);
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, ai_usage_ledger_add_async);
	g_task_set_task_data(task, job, (GDestroyNotify)g_strfreev);
	g_task_run_in_thread(task, add_worker);
}

/**
 * ai_usage_ledger_add_finish:
 * @self: a ledger
 * @result: the result given to the callback
 * @error: return location for a #GError
 *
 * Returns: whether it was written
 */
gboolean
ai_usage_ledger_add_finish(
	AiUsageLedger  *self,
	GAsyncResult   *result,
	GError        **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);

	return g_task_propagate_boolean(G_TASK(result), error);
}

/* ================================================================
 * Reading it back
 * ================================================================ */

typedef gboolean (*LineFunc)(JsonObject *object, gpointer data);

static gboolean
each_line(const gchar *path, gsize limit, LineFunc func, gpointer data,
          GCancellable *cancellable, GError **error)
{
	g_autofree gchar *text = NULL;
	const gchar *line;
	const gchar *end;
	gsize length = 0;
	guint n = 0;

	text = ai_store_read_file(path, limit, &length, error);

	if (text == NULL)
		return FALSE;

	for (line = text, end = text + length; line < end;)
	{
		const gchar *newline = memchr(line, '\n', (gsize)(end - line));
		gsize size = (gsize)((newline != NULL ? newline : end) - line);
		g_autoptr(JsonParser) parser = NULL;
		JsonObject *object;

		if (n++ % 256 == 0
		    && g_cancellable_set_error_if_cancelled(cancellable, error))
			return FALSE;

		if (size > 0 && g_utf8_validate(line, (gssize)size, NULL))
		{
			parser = json_parser_new();

			if (json_parser_load_from_data(parser, line, (gssize)size, NULL)
			    && (object = ai_json_root_object(parser)) != NULL
			    && !func(object, data))
				return TRUE;
		}

		line += size + 1;
	}

	return TRUE;
}

static gboolean
take_record(JsonObject *object, gpointer data)
{
	g_ptr_array_add(data, record_from_json(object));
	return TRUE;
}

/*
 * Every record in the range, each turn once.
 *
 * An import is keyed, and of two lines with one key the later is the more
 * complete: a transcript can be read while its last answer is still being
 * written.  A live record is dropped when an import covers that moment of
 * that session.
 */
static GPtrArray *
read_records(const gchar *directory, gint64 since_us, gint64 until_us,
             GCancellable *cancellable, GError **error)
{
	g_autoptr(GPtrArray) all = g_ptr_array_new_with_free_func(g_object_unref);
	GPtrArray *kept;
	g_autoptr(GHashTable) ours = g_hash_table_new(g_str_hash, g_str_equal);
	g_autoptr(GHashTable) latest = g_hash_table_new(g_str_hash, g_str_equal);
	g_autoptr(GHashTable) covered = g_hash_table_new_full(g_str_hash, g_str_equal,
		NULL, g_free);
	g_autoptr(GDir) dir = g_dir_open(directory, 0, NULL);
	g_autofree gchar *first = since_us > 0 ? month_of(since_us) : NULL;
	g_autofree gchar *last = until_us > 0 ? month_of(until_us) : NULL;
	const gchar *name;
	guint i;

	while (dir != NULL && (name = g_dir_read_name(dir)) != NULL)
	{
		g_autofree gchar *path = NULL;
		gboolean imported = g_str_has_prefix(name, "import-");
		g_autoptr(GError) local = NULL;

		/* Months sort as text. */
		if (!g_str_has_suffix(name, ".jsonl")
		    || (!imported && first != NULL && strcmp(name, first) < 0)
		    || (!imported && last != NULL && strcmp(name, last) > 0))
			continue;

		path = g_build_filename(directory, name, NULL);

		if (!each_line(path, LEDGER_MAX_BYTES, take_record, all, cancellable,
		               &local))
		{
			if (g_cancellable_set_error_if_cancelled(cancellable, error))
				return NULL;
			g_debug("usage: skipping %s: %s", path, local->message);
		}
	}

	for (i = 0; i < all->len; i++)
	{
		AiUsageRecord *record = g_ptr_array_index(all, i);
		const gchar *session = record->strings[STR_NATIVE];
		gint64 *until;

		if (record->key == NULL)
			continue;

		g_hash_table_replace(latest, record->key, record);

		if (session == NULL)
			continue;

		until = g_hash_table_lookup(covered, session);

		if (until == NULL)
		{
			until = g_new0(gint64, 1);
			g_hash_table_insert(covered, (gpointer)session, until);
		}

		*until = MAX(*until, record->time_us);
	}

	/* A transcript does not know which thread its session is, or that a
	 * worktree belongs to a repository.  The turns we ran do. */
	for (i = 0; i < all->len; i++)
	{
		AiUsageRecord *record = g_ptr_array_index(all, i);

		if (record->key == NULL && record->strings[STR_NATIVE] != NULL)
			g_hash_table_replace(ours, record->strings[STR_NATIVE], record);
	}

	for (i = 0; i < all->len; i++)
	{
		AiUsageRecord *record = g_ptr_array_index(all, i);
		AiUsageRecord *live = record->key != NULL
			&& record->strings[STR_NATIVE] != NULL
			? g_hash_table_lookup(ours, record->strings[STR_NATIVE]) : NULL;

		if (live != NULL)
		{
			set_text(&record->strings[STR_THREAD], live->strings[STR_THREAD]);

			if (live->strings[STR_PROJECT] != NULL)
				set_text(&record->strings[STR_PROJECT],
				         live->strings[STR_PROJECT]);
		}
	}

	kept = g_ptr_array_new_with_free_func(g_object_unref);

	for (i = 0; i < all->len; i++)
	{
		AiUsageRecord *record = g_ptr_array_index(all, i);
		const gchar *session = record->strings[STR_NATIVE];
		gint64 *until = session != NULL
			? g_hash_table_lookup(covered, session) : NULL;

		if (record->time_us < since_us
		    || (until_us > 0 && record->time_us >= until_us)
		    || (record->key != NULL
		        && g_hash_table_lookup(latest, record->key) != record)
		    /* A turn is recorded when it ends, a little after its last
		     * request was. */
		    || (record->key == NULL && until != NULL
		        && record->time_us <= *until + 60 * G_USEC_PER_SEC))
			continue;

		g_ptr_array_add(kept, g_object_ref(record));
	}

	return kept;
}

/* What a record cost, and whether that is from @prices. */
static gint64
cost_of(AiUsageRecord *record, AiPriceBook *prices, gboolean *out_estimated)
{
	*out_estimated = FALSE;

	if (record->cost_micros >= 0)
		return record->cost_micros;

	/* Nothing counted is nothing known, not nothing used. */
	if (prices == NULL || record->strings[STR_MODEL] == NULL
	    || (record->tokens[TOK_INPUT] < 0 && record->tokens[TOK_OUTPUT] < 0))
		return -1;

	*out_estimated = TRUE;
	return ai_price_book_cost_micros(prices, record->strings[STR_MODEL],
		record->time_us, record->tokens[TOK_INPUT], record->tokens[TOK_OUTPUT],
		record->tokens[TOK_CACHE_READ], record->tokens[TOK_CACHE_WRITE],
		record->tokens[TOK_CACHE_WRITE_LONG], record->requests == 1);
}

static gint
by_label(gconstpointer a, gconstpointer b)
{
	const AiUsageSummary *left = a;
	const AiUsageSummary *right = b;
	guint i;

	for (i = 0; i < N_LABELS; i++)
	{
		gint order = g_strcmp0(left->labels[i], right->labels[i]);

		if (order != 0)
			return order;
	}

	return 0;
}

static GList *
summarise(const gchar *directory, AiPriceBook *prices, AiUsageGroup groups,
          gint64 since_us, gint64 until_us, GCancellable *cancellable,
          GError **error)
{
	g_autoptr(GPtrArray) records = read_records(directory, since_us, until_us,
		cancellable, error);
	g_autoptr(GHashTable) sums = NULL;
	GList *list = NULL;
	GHashTableIter iter;
	gpointer value;
	guint i;

	if (records == NULL)
		return NULL;

	sums = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);

	for (i = 0; i < records->len; i++)
	{
		AiUsageRecord *record = g_ptr_array_index(records, i);
		const gchar *model = record->strings[STR_MODEL];
		g_autofree gchar *day = NULL;
		g_autofree gchar *priced_as = NULL;
		g_autofree gchar *key = NULL;
		gchar *parts[N_LABELS + 1] = { NULL };
		AiUsageSummary *sum;
		gboolean estimated;
		gint64 cost;
		guint t;

		if ((groups & AI_USAGE_GROUP_DAY) != 0)
		{
			g_autoptr(GDateTime) when =
				ai_store_time_from_us(record->time_us, TRUE);

			day = when != NULL ? g_date_time_format(when, "%Y-%m-%d") : NULL;
		}

		if (model != NULL && prices != NULL)
			priced_as = ai_price_book_resolve_model(prices, model);

		parts[0] = day;
		parts[1] = record->strings[STR_PROVIDER];
		parts[2] = priced_as != NULL ? priced_as : (gchar *)model;
		parts[3] = record->strings[STR_PROJECT];
		parts[4] = record->strings[STR_ACCOUNT];
		parts[5] = record->strings[STR_THREAD];

		for (t = 0; t < N_LABELS; t++)
			if ((groups & labels[t].group) == 0)
				parts[t] = NULL;

		key = g_strdup_printf("%s\n%s\n%s\n%s\n%s\n%s",
			parts[0] != NULL ? parts[0] : "", parts[1] != NULL ? parts[1] : "",
			parts[2] != NULL ? parts[2] : "", parts[3] != NULL ? parts[3] : "",
			parts[4] != NULL ? parts[4] : "", parts[5] != NULL ? parts[5] : "");
		sum = g_hash_table_lookup(sums, key);

		if (sum == NULL)
		{
			sum = g_object_new(AI_TYPE_USAGE_SUMMARY, NULL);

			for (t = 0; t < N_LABELS; t++)
				sum->labels[t] = g_strdup(parts[t]);

			g_hash_table_insert(sums, g_steal_pointer(&key), sum);
		}

		sum->turns++;

		for (t = 0; t < N_TOKENS; t++)
			sum->tokens[t] += MAX(record->tokens[t], 0);

		cost = cost_of(record, prices, &estimated);

		if (cost < 0)
		{
			sum->unpriced++;
		}
		else
		{
			sum->cost_micros += cost;
			sum->estimated_micros += estimated ? cost : 0;
		}
	}

	g_hash_table_iter_init(&iter, sums);

	while (g_hash_table_iter_next(&iter, NULL, &value))
		list = g_list_prepend(list, g_object_ref(value));

	return g_list_sort(list, by_label);
}

/**
 * ai_usage_ledger_summarise:
 * @self: a ledger
 * @prices: (nullable): prices for turns whose cost the provider did not
 *   state, or %NULL to leave those unknown
 * @groups: what to sum by
 * @since_us: from this time, in microseconds since the epoch, or 0
 * @until_us: to before this time, or 0 for no end
 * @cancellable: (nullable): a #GCancellable
 * @error: return location for a #GError
 *
 * Adds up what was used. Blocks; see ai_usage_ledger_summarise_async().
 *
 * Returns: (transfer full) (element-type AiUsageSummary): one sum for each
 *   group, in the order of their labels
 */
GList *
ai_usage_ledger_summarise(
	AiUsageLedger  *self,
	AiPriceBook    *prices,
	AiUsageGroup    groups,
	gint64          since_us,
	gint64          until_us,
	GCancellable   *cancellable,
	GError        **error
){
	g_return_val_if_fail(AI_IS_USAGE_LEDGER(self), NULL);

	return summarise(self->directory, prices, groups, since_us, until_us,
	                 cancellable, error);
}

typedef struct
{
	AiPriceBook  *prices;
	AiUsageGroup  groups;
	gint64        since_us;
	gint64        until_us;
} SumJob;

static void
sum_job_free(gpointer data)
{
	g_clear_object(&((SumJob *)data)->prices);
	g_free(data);
}

static void
list_free(gpointer data)
{
	g_list_free_full(data, g_object_unref);
}

static void
sum_worker(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	SumJob *job = data;
	g_autoptr(GError) error = NULL;
	GList *list = summarise(AI_USAGE_LEDGER(source)->directory, job->prices,
		job->groups, job->since_us, job->until_us, cancellable, &error);

	if (error != NULL)
		g_task_return_error(task, g_steal_pointer(&error));
	else
		g_task_return_pointer(task, list, list_free);
}

/**
 * ai_usage_ledger_summarise_async:
 * @self: a ledger
 * @prices: (nullable): prices; do not change them until this has finished
 * @groups: what to sum by
 * @since_us: from this time, in microseconds since the epoch, or 0
 * @until_us: to before this time, or 0 for no end
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * As ai_usage_ledger_summarise(), without blocking.
 */
void
ai_usage_ledger_summarise_async(
	AiUsageLedger       *self,
	AiPriceBook         *prices,
	AiUsageGroup         groups,
	gint64               since_us,
	gint64               until_us,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	SumJob *job;

	g_return_if_fail(AI_IS_USAGE_LEDGER(self));

	job = g_new0(SumJob, 1);
	job->prices = prices != NULL ? g_object_ref(prices) : NULL;
	job->groups = groups;
	job->since_us = since_us;
	job->until_us = until_us;
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, ai_usage_ledger_summarise_async);
	g_task_set_task_data(task, job, sum_job_free);
	g_task_run_in_thread(task, sum_worker);
}

/**
 * ai_usage_ledger_summarise_finish:
 * @self: a ledger
 * @result: the result given to the callback
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (element-type AiUsageSummary): the sums
 */
GList *
ai_usage_ledger_summarise_finish(
	AiUsageLedger  *self,
	GAsyncResult   *result,
	GError        **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), NULL);

	return g_task_propagate_pointer(G_TASK(result), error);
}

static gint
by_time(gconstpointer a, gconstpointer b)
{
	const AiUsageRecord *left = *(AiUsageRecord * const *)a;
	const AiUsageRecord *right = *(AiUsageRecord * const *)b;

	return left->time_us < right->time_us ? -1 : left->time_us > right->time_us;
}

/**
 * ai_usage_ledger_export_csv:
 * @self: a ledger
 * @prices: (nullable): prices for turns whose cost was not stated
 * @since_us: from this time, in microseconds since the epoch, or 0
 * @until_us: to before this time, or 0 for no end
 * @cancellable: (nullable): a #GCancellable
 * @error: return location for a #GError
 *
 * Every turn as a row, oldest first, for a spreadsheet. `cost_source` is
 * `provider`, `estimate` or `unknown`, and what is not known is an empty
 * field. ai_usage_summaries_to_csv() is the table of sums. Blocks.
 *
 * Returns: (transfer full) (nullable): the CSV, or %NULL on error
 */
gchar *
ai_usage_ledger_export_csv(
	AiUsageLedger  *self,
	AiPriceBook    *prices,
	gint64          since_us,
	gint64          until_us,
	GCancellable   *cancellable,
	GError        **error
){
	g_autoptr(GPtrArray) records = NULL;
	GString *out;
	guint i;

	g_return_val_if_fail(AI_IS_USAGE_LEDGER(self), NULL);

	records = read_records(self->directory, since_us, until_us, cancellable, error);

	if (records == NULL)
		return NULL;

	g_ptr_array_sort(records, by_time);
	out = g_string_new("time,provider,model,account,project,thread,native_session,"
		"input,output,cache_read,cache_write,cache_write_long,reasoning,cost_usd,"
		"cost_source\n");

	for (i = 0; i < records->len; i++)
	{
		AiUsageRecord *record = g_ptr_array_index(records, i);
		g_autoptr(GDateTime) when =
			ai_store_time_from_us(record->time_us, FALSE);
		g_autofree gchar *stamp = when != NULL
			? g_date_time_format_iso8601(when) : NULL;
		gboolean estimated;
		gint64 cost = cost_of(record, prices, &estimated);
		guint t;

		add_field(out, stamp);

		for (t = 0; t < N_STRINGS; t++)
			add_field(out, record->strings[t]);

		for (t = 0; t < N_TOKENS; t++)
			add_number(out, record->tokens[t]);

		add_dollars(out, cost);
		g_string_append_printf(out, ",%s\n", cost < 0 ? "unknown"
			: estimated ? "estimate" : "provider");
	}

	return g_string_free(out, FALSE);
}

/* ================================================================
 * Out of a CLI's transcripts
 * ================================================================ */

typedef struct
{
	const gchar *account;
	GHashTable  *found;       /* key -> AiUsageRecord, of this file */
	GPtrArray   *order;       /* the keys, as they came */
	gchar       *session;
	gchar       *directory;
	gchar       *model;
	gint64       last_total[4];
} ImportFile;

static gint64
stamp_of(JsonObject *object)
{
	const gchar *text = ai_json_get_string(object, "timestamp", NULL);
	g_autoptr(GDateTime) when = text != NULL
		? g_date_time_new_from_iso8601(text, NULL) : NULL;

	return when != NULL ? ai_store_time_to_us(when) : 0;
}

static void
found_record(ImportFile *file, const gchar *key, AiUsageRecord *record)
{
	set_text(&record->strings[STR_ACCOUNT], file->account);
	set_text(&record->strings[STR_PROJECT], file->directory);
	record->key = g_strdup(key);
	record->requests = 1;

	if (!g_hash_table_contains(file->found, key))
		g_ptr_array_add(file->order, g_strdup(key));

	g_hash_table_replace(file->found, record->key, record);
}

/*
 * Claude Code writes a line for each block of an answer, each with the
 * usage of the whole request, so a request is its message id and the last
 * line of it is the one that counts.  A subagent's requests are in the file
 * too and were paid for like the others.
 */
static gboolean
claude_line(JsonObject *object, gpointer data)
{
	ImportFile *file = data;
	JsonObject *message = ai_json_get_object(object, "message");
	JsonObject *usage = ai_json_get_object(message, "usage");
	JsonObject *split = ai_json_get_object(usage, "cache_creation");
	const gchar *id = ai_json_get_string(message, "id", NULL);
	const gchar *model = ai_json_get_string(message, "model", NULL);
	const gchar *cwd = ai_json_get_string(object, "cwd", NULL);
	const gchar *session = ai_json_get_string(object, "sessionId", NULL);
	g_autofree gchar *key = NULL;
	AiUsageRecord *record;
	gint64 when = stamp_of(object);
	gint64 written;
	gint64 written_long;

	if (cwd != NULL)
		set_text(&file->directory, cwd);

	if (!g_str_equal(ai_json_get_string(object, "type", ""), "assistant")
	    || usage == NULL || id == NULL || when == 0
	    || g_strcmp0(model, "<synthetic>") == 0)
		return TRUE;

	record = ai_usage_record_new("claude-code", model, when);
	set_text(&record->strings[STR_NATIVE],
	         session != NULL ? session : file->session);
	written = ai_json_get_int(usage, "cache_creation_input_tokens", -1);
	written_long = ai_json_get_int(split, "ephemeral_1h_input_tokens", -1);
	record->tokens[TOK_INPUT] = ai_json_get_int(usage, "input_tokens", -1);
	record->tokens[TOK_OUTPUT] = ai_json_get_int(usage, "output_tokens", -1);
	record->tokens[TOK_CACHE_READ] =
		ai_json_get_int(usage, "cache_read_input_tokens", -1);
	record->tokens[TOK_CACHE_WRITE] = written_long > 0
		? MAX(written - written_long, 0) : written;
	record->tokens[TOK_CACHE_WRITE_LONG] = written_long;
	key = g_strconcat("claude:", id, NULL);
	found_record(file, key, record);
	return TRUE;
}

/*
 * Codex writes what the last request used and what the session has used in
 * all.  It repeats itself when only its rate limits have moved, which the
 * running total shows.  A forked session starts with a copy of its parent's
 * lines; keying both on the parent and the total makes the copies the same
 * requests.
 */
static gboolean
codex_line(JsonObject *object, gpointer data)
{
	static const gchar *const counts[] = {
		"input_tokens", "cached_input_tokens", "output_tokens",
		"reasoning_output_tokens"
	};
	ImportFile *file = data;
	const gchar *type = ai_json_get_string(object, "type", "");
	JsonObject *payload = ai_json_get_object(object, "payload");
	JsonObject *info;
	JsonObject *last;
	JsonObject *total;
	AiUsageRecord *record;
	g_autofree gchar *key = NULL;
	gint64 totals[4];
	gint64 cached;
	gint64 when;
	guint i;

	if (g_str_equal(type, "session_meta"))
	{
		const gchar *parent = ai_json_get_string(payload, "forked_from_id", NULL);

		/* The copy brings its parent's own first line along. */
		if (file->session == NULL)
			set_text(&file->session, parent != NULL ? parent
				: ai_json_get_string(payload, "id", NULL));
		set_text(&file->directory, ai_json_get_string(payload, "cwd", NULL));
		return TRUE;
	}

	if (g_str_equal(type, "turn_context"))
	{
		const gchar *model = ai_json_get_string(payload, "model", NULL);
		const gchar *cwd = ai_json_get_string(payload, "cwd", NULL);

		if (model != NULL)
			set_text(&file->model, model);
		if (cwd != NULL)
			set_text(&file->directory, cwd);
		return TRUE;
	}

	if (!g_str_equal(type, "event_msg")
	    || !g_str_equal(ai_json_get_string(payload, "type", ""), "token_count"))
		return TRUE;

	info = ai_json_get_object(payload, "info");
	last = ai_json_get_object(info, "last_token_usage");
	total = ai_json_get_object(info, "total_token_usage");
	when = stamp_of(object);

	if (last == NULL || total == NULL || when == 0)
		return TRUE;

	for (i = 0; i < 4; i++)
		totals[i] = ai_json_get_int(total, counts[i], 0);

	if (memcmp(totals, file->last_total, sizeof totals) == 0)
		return TRUE;

	memcpy(file->last_total, totals, sizeof totals);
	record = ai_usage_record_new("codex-cli", file->model, when);
	set_text(&record->strings[STR_NATIVE], file->session);
	cached = MAX(ai_json_get_int(last, "cached_input_tokens", 0), 0);
	record->tokens[TOK_INPUT] =
		MAX(ai_json_get_int(last, "input_tokens", 0) - cached, 0);
	record->tokens[TOK_CACHE_READ] = cached;
	record->tokens[TOK_OUTPUT] = ai_json_get_int(last, "output_tokens", -1);
	record->tokens[TOK_REASONING] =
		ai_json_get_int(last, "reasoning_output_tokens", -1);
	key = g_strdup_printf("codex:%s:%" G_GINT64_FORMAT ".%" G_GINT64_FORMAT ".%"
		G_GINT64_FORMAT, file->session != NULL ? file->session : "?", totals[0],
		totals[1], totals[2]);
	found_record(file, key, record);
	return TRUE;
}

static const struct
{
	const gchar *provider;
	LineFunc     line;
	const gchar *folder;
} importers[] = {
	{ "claude-code", claude_line, "projects" },
	{ "codex-cli", codex_line, "sessions" }
};

/* Every .jsonl below @directory: claude keeps subagents' in a folder of the
 * session, and codex files by date. */
static void
find_transcripts(const gchar *directory, guint depth, GPtrArray *paths)
{
	g_autoptr(GDir) dir = g_dir_open(directory, 0, NULL);
	const gchar *name;

	while (dir != NULL && (name = g_dir_read_name(dir)) != NULL)
	{
		g_autofree gchar *path = g_build_filename(directory, name, NULL);
		struct stat status;

		if (lstat(path, &status) != 0)
			continue;

		if (S_ISDIR(status.st_mode) && depth < 5)
			find_transcripts(path, depth + 1, paths);
		else if (S_ISREG(status.st_mode) && g_str_has_suffix(name, ".jsonl"))
			g_ptr_array_add(paths, g_steal_pointer(&path));
	}
}

static gboolean
note_key(JsonObject *object, gpointer data)
{
	const gchar *key = ai_json_get_string(object, "key", NULL);

	if (key != NULL)
	{
		gint64 *output = g_new(gint64, 1);

		*output = ai_json_get_int(object, "output", -1);
		g_hash_table_replace(data, g_strdup(key), output);
	}

	return TRUE;
}

static gint
import_usage(const gchar *directory, const gchar *provider, const gchar *root,
             const gchar *account, GCancellable *cancellable, GError **error)
{
	g_autoptr(GPtrArray) paths = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GHashTable) known = g_hash_table_new_full(g_str_hash, g_str_equal,
		g_free, g_free);
	g_autoptr(GString) text = g_string_new(NULL);
	g_autoptr(JsonNode) state = NULL;
	g_autofree gchar *name = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *state_path = NULL;
	g_autofree gchar *folder = NULL;
	LineFunc line = NULL;
	JsonObject *seen;
	gint added = 0;
	gint fd;
	guint i;
	gboolean ok = TRUE;

	if (g_strcmp0(provider, "codex") == 0)
		provider = "codex-cli";
	else if (g_strcmp0(provider, "claude-tmux") == 0)
		provider = "claude-code";

	for (i = 0; i < G_N_ELEMENTS(importers); i++)
	{
		if (g_strcmp0(provider, importers[i].provider) == 0)
		{
			line = importers[i].line;
			folder = g_build_filename(root, importers[i].folder, NULL);
		}
	}

	if (line == NULL)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_NOT_SUPPORTED,
		            "what %s used cannot be read from its transcripts", provider);
		return -1;
	}

	if (!ai_store_make_directory(directory, error))
		return -1;

	fd = lock(directory, TRUE, cancellable, error);

	if (fd < 0)
		return -1;

	name = g_strdup_printf("import-%s.jsonl", provider);
	path = g_build_filename(directory, name, NULL);
	state_path = g_build_filename(directory, "import-state.json", NULL);

	if (g_file_test(path, G_FILE_TEST_EXISTS)
	    && !each_line(path, LEDGER_MAX_BYTES, note_key, known, cancellable, error))
	{
		ai_store_unlock(fd);
		return -1;
	}

	state = ai_store_read_json(state_path, LEDGER_MAX_BYTES, NULL);

	/* No lines left means somebody deleted them: read everything again. */
	if (state == NULL || g_hash_table_size(known) == 0)
	{
		g_clear_pointer(&state, json_node_unref);
		state = json_node_new(JSON_NODE_OBJECT);
		json_node_take_object(state, json_object_new());
	}

	seen = json_node_get_object(state);
	find_transcripts(folder, 0, paths);

	for (i = 0; ok && i < paths->len; i++)
	{
		const gchar *transcript = g_ptr_array_index(paths, i);
		g_autofree gchar *stamp = NULL;
		g_autoptr(GError) local = NULL;
		struct stat status;
		ImportFile file = { 0 };
		guint j;

		if (lstat(transcript, &status) != 0)
			continue;

		stamp = g_strdup_printf("%" G_GINT64_FORMAT ".%" G_GINT64_FORMAT,
			(gint64)status.st_mtime, (gint64)status.st_size);

		if (!g_utf8_validate(transcript, -1, NULL)
		    || g_strcmp0(ai_json_get_string(seen, transcript, NULL), stamp) == 0)
			continue;

		file.account = account;
		file.found = g_hash_table_new_full(g_str_hash, g_str_equal, NULL,
		                                   g_object_unref);
		file.order = g_ptr_array_new_with_free_func(g_free);

		if (each_line(transcript, TRANSCRIPT_MAX_BYTES, line, &file, cancellable,
		              &local))
		{
			for (j = 0; j < file.order->len; j++)
			{
				AiUsageRecord *record = g_hash_table_lookup(file.found,
					g_ptr_array_index(file.order, j));
				gint64 *output = g_hash_table_lookup(known, record->key);
				g_autofree gchar *record_line = NULL;

				/* Read before, and no further along now. */
				if (output != NULL && *output >= record->tokens[TOK_OUTPUT])
					continue;

				record_line = record_to_line(record);
				g_string_append(text, record_line);
				g_string_append_c(text, '\n');

				if (output == NULL)
				{
					output = g_new(gint64, 1);
					g_hash_table_insert(known, g_strdup(record->key), output);
					added++;
				}

				*output = record->tokens[TOK_OUTPUT];
			}

			json_object_set_string_member(seen, transcript, stamp);
		}
		else if (g_cancellable_is_cancelled(cancellable))
		{
			g_propagate_error(error, g_steal_pointer(&local));
			ok = FALSE;
		}
		else
		{
			g_debug("usage: skipping %s: %s", transcript, local->message);
		}

		g_ptr_array_unref(file.order);
		g_hash_table_unref(file.found);
		g_free(file.session);
		g_free(file.directory);
		g_free(file.model);
	}

	/* What was read is kept, cancelled or not; the lines before the note of
	 * having read them, so that a crash between the two reads them again. */
	if (text->len > 0
	    && !ai_store_append_file(path, NULL, text->str, text->len, NULL,
	                             ok ? error : NULL))
	{
		ok = FALSE;
	}
	else
	{
		g_autofree gchar *state_text = ai_store_json_text(state, FALSE);

		if (!ai_store_write_file(state_path, state_text, -1, NULL))
			g_debug("usage: cannot write %s", state_path);
	}

	ai_store_unlock(fd);
	return ok ? added : -1;
}

/**
 * ai_usage_ledger_import:
 * @self: a ledger
 * @provider: `claude-code` or `codex-cli`
 * @root: the CLI's own directory, as ai_cli_client_dup_native_session_root()
 *   gives it
 * @account: (nullable): what to call the account these belong to
 * @cancellable: (nullable): a #GCancellable
 * @error: return location for a #GError
 *
 * Takes in what a CLI used when ai-glib was not the one running it, from
 * the transcripts it keeps. They are only read, and only when this is
 * called: whether to is the person's choice. Call it again whenever; a
 * transcript that has not changed is not read twice, a request is counted
 * once however often it is written down, and a turn that is in the ledger
 * already is not counted twice. Blocks, for some seconds the first time.
 *
 * Returns: how many requests were new, or -1 on error
 */
gint
ai_usage_ledger_import(
	AiUsageLedger  *self,
	const gchar    *provider,
	const gchar    *root,
	const gchar    *account,
	GCancellable   *cancellable,
	GError        **error
){
	g_return_val_if_fail(AI_IS_USAGE_LEDGER(self), -1);
	g_return_val_if_fail(provider != NULL && root != NULL, -1);

	return import_usage(self->directory, provider, root, account, cancellable,
	                    error);
}

static void
import_worker(GTask *task, gpointer source, gpointer data,
              GCancellable *cancellable)
{
	gchar **job = data;
	g_autoptr(GError) error = NULL;
	gint added = import_usage(AI_USAGE_LEDGER(source)->directory, job[0], job[1],
		job[2][0] != '\0' ? job[2] : NULL, cancellable, &error);

	if (error != NULL)
		g_task_return_error(task, g_steal_pointer(&error));
	else
		g_task_return_int(task, added);
}

/**
 * ai_usage_ledger_import_client_async:
 * @self: a ledger
 * @client: the CLI client whose transcripts to read; its account directory
 *   names the account
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async) (nullable): called when done
 * @user_data: data for @callback
 *
 * As ai_usage_ledger_import(), without blocking. End it with
 * ai_usage_ledger_import_client_finish().
 */
void
ai_usage_ledger_import_client_async(
	AiUsageLedger       *self,
	AiCliClient         *client,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	const gchar *account;
	gchar **job;

	g_return_if_fail(AI_IS_USAGE_LEDGER(self));
	g_return_if_fail(AI_IS_CLI_CLIENT(client));

	account = ai_cli_client_get_config_dir(client);
	job = g_new0(gchar *, 4);
	job[0] = g_strdup(ai_provider_type_to_string(
		ai_provider_get_provider_type(AI_PROVIDER(client))));
	job[1] = ai_cli_client_dup_native_session_root(client);
	job[2] = g_strdup(account != NULL ? account : "");

	if (job[1] == NULL)
		job[1] = g_strdup("");

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, ai_usage_ledger_import_client_async);
	g_task_set_task_data(task, job, (GDestroyNotify)g_strfreev);
	g_task_run_in_thread(task, import_worker);
}

/**
 * ai_usage_ledger_import_client_finish:
 * @self: a ledger
 * @result: the result given to the callback
 * @error: return location for a #GError
 *
 * Returns: how many requests were new, or -1 on error
 */
gint
ai_usage_ledger_import_client_finish(
	AiUsageLedger  *self,
	GAsyncResult   *result,
	GError        **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), -1);

	return (gint)g_task_propagate_int(G_TASK(result), error);
}
