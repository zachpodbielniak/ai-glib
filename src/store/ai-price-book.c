/*
 * ai-price-book.c - What a model's tokens cost
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Read from data/prices.yaml and then from the user's own file over it.
 * Everything a caller can be told is either a price somebody published or
 * "unknown": a model that is not listed, a cache rate that is not stated,
 * and a turn that may or may not have crossed a long-context threshold are
 * all -1, because a wrong figure and a missing one look the same in a sum.
 */

#include "config.h"

#include <math.h>
#include <string.h>

#include <yaml-glib.h>

#include "store/ai-price-book.h"
#include "store/ai-store-private.h"
#include "core/ai-build-info.h"
#include "core/ai-error.h"

#define BOOK_MAX_BYTES  ((gsize)(4 * 1024 * 1024))
#define BOOK_MAX_MODELS (20000)
/* Dollars per million tokens: anything above is a slipped decimal point. */
#define BOOK_MAX_RATE   (100000.0)

enum { RATE_INPUT, RATE_OUTPUT, RATE_CACHE_READ, RATE_CACHE_WRITE,
       RATE_CACHE_WRITE_LONG, N_RATES };

static const gchar *const rate_names[N_RATES] = {
	"input", "output", "cache-read", "cache-write", "cache-write-long"
};

/* One price of one model; NAN is a rate nobody stated. */
typedef struct
{
	gint64  from_us;
	gdouble rates[N_RATES];
	gint64  above;            /* 0 for no long tier */
	gdouble long_rates[N_RATES];
} Price;

struct _AiPriceBook
{
	GObject parent_instance;

	GHashTable *models;       /* id -> GArray of Price, by from_us */
	GHashTable *map;          /* id -> id */
	gchar      *updated;
};

/**
 * AiPriceBook:
 *
 * Published prices, and your own over them.
 */
G_DEFINE_FINAL_TYPE(AiPriceBook, ai_price_book, G_TYPE_OBJECT)

static void
ai_price_book_finalize(GObject *object)
{
	AiPriceBook *self = AI_PRICE_BOOK(object);

	g_hash_table_unref(self->models);
	g_hash_table_unref(self->map);
	g_free(self->updated);

	G_OBJECT_CLASS(ai_price_book_parent_class)->finalize(object);
}

static void
ai_price_book_class_init(AiPriceBookClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = ai_price_book_finalize;
}

static void
ai_price_book_init(AiPriceBook *self)
{
	self->models = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
	                                     (GDestroyNotify)g_array_unref);
	self->map = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
}

static gint
by_date(gconstpointer a, gconstpointer b)
{
	const Price *left = a;
	const Price *right = b;

	return left->from_us < right->from_us ? -1 : left->from_us > right->from_us;
}

/* @fresh: this file's first word on the model, which replaces what an
 * earlier file said of it, every date of it. */
static void
add_price(AiPriceBook *self, const gchar *model, const Price *price,
          GHashTable *fresh)
{
	g_autofree gchar *key = g_ascii_strdown(model, -1);
	GArray *prices = g_hash_table_lookup(self->models, key);
	gboolean first = fresh == NULL || g_hash_table_add(fresh, g_strdup(key));

	if (prices == NULL || first)
	{
		prices = g_array_new(FALSE, FALSE, sizeof(Price));
		g_hash_table_insert(self->models, g_steal_pointer(&key), prices);
	}

	g_array_append_vals(prices, price, 1);
	g_array_sort(prices, by_date);
}

/* ================================================================
 * Reading a file
 * ================================================================ */

static YamlNode *
member_of(YamlNode *node, const gchar *name)
{
	YamlNode *found = node != NULL
		&& yaml_node_get_node_type(node) == YAML_NODE_MAPPING
		? yaml_mapping_get_member(yaml_node_get_mapping(node), name) : NULL;

	return found != NULL && yaml_node_get_node_type(found) != YAML_NODE_NULL
		? found : NULL;
}

static const gchar *
scalar_of(YamlNode *node)
{
	return node != NULL && yaml_node_get_node_type(node) == YAML_NODE_SCALAR
		? yaml_node_get_scalar(node) : NULL;
}

/* A date alone: the first instant of it, UTC.  FALSE when it is not one. */
static gboolean
read_date(const gchar *text, gint64 *out)
{
	g_autofree gchar *full = g_strconcat(text, "T00:00:00Z", NULL);
	g_autoptr(GDateTime) when = strlen(text) == 10
		? g_date_time_new_from_iso8601(full, NULL) : NULL;

	if (when == NULL)
		return FALSE;

	*out = ai_store_time_to_us(when);
	return TRUE;
}

static gboolean
read_rates(YamlNode *node, gdouble *rates, const gchar *model, GError **error)
{
	guint i;

	for (i = 0; i < N_RATES; i++)
	{
		const gchar *text = scalar_of(member_of(node, rate_names[i]));
		gchar *end = NULL;

		rates[i] = NAN;

		if (text == NULL)
		{
			if (member_of(node, rate_names[i]) == NULL)
				continue;
			text = "";
		}

		rates[i] = g_ascii_strtod(text, &end);

		if (end == text || *end != '\0' || !isfinite(rates[i]) || rates[i] < 0
		    || rates[i] > BOOK_MAX_RATE)
		{
			g_set_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR,
			            "prices: %s: %s is not a price", model, rate_names[i]);
			return FALSE;
		}
	}

	if (isnan(rates[RATE_INPUT]) || isnan(rates[RATE_OUTPUT]))
	{
		g_set_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR,
		            "prices: %s needs both input and output", model);
		return FALSE;
	}

	return TRUE;
}

static gboolean
read_model(YamlNode *node, gchar **out_model, Price *price, GError **error)
{
	const gchar *model = scalar_of(member_of(node, "model"));
	const gchar *from = scalar_of(member_of(node, "from"));
	const gchar *above = scalar_of(member_of(node, "above"));

	memset(price, 0, sizeof *price);

	if (model == NULL || model[0] == '\0')
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR,
		                    "prices: an entry under models has no model");
		return FALSE;
	}

	if (from != NULL && !read_date(from, &price->from_us))
	{
		g_set_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR,
		            "prices: %s: from is not a date", model);
		return FALSE;
	}

	if (!read_rates(node, price->rates, model, error))
		return FALSE;

	if (above != NULL)
	{
		price->above = g_ascii_strtoll(above, NULL, 10);

		if (price->above <= 0
		    || !read_rates(member_of(node, "long"), price->long_rates, model, error))
		{
			if (error != NULL && *error == NULL)
				g_set_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR,
				            "prices: %s: above is not a number of tokens", model);
			return FALSE;
		}
	}

	*out_model = g_strdup(model);
	return TRUE;
}

typedef struct
{
	gchar *model;
	Price  price;
} Parsed;

static void
parsed_free(gpointer data)
{
	g_free(((Parsed *)data)->model);
	g_free(data);
}

/**
 * ai_price_book_load_file:
 * @self: a price book
 * @path: a file in the format of data/prices.yaml
 * @error: return location for a #GError
 *
 * Adds the prices and the mapping in @path. A model that is there already
 * gets this file's prices instead. A file with a mistake in it changes
 * nothing, and the error names the entry. Reads a small file; do it at
 * start or on a worker.
 *
 * Returns: whether the file was taken
 */
gboolean
ai_price_book_load_file(AiPriceBook *self, const gchar *path, GError **error)
{
	g_autoptr(YamlParser) parser = NULL;
	g_autoptr(GPtrArray) parsed = NULL;
	g_autoptr(GHashTable) fresh = NULL;
	g_autofree gchar *text = NULL;
	YamlNode *root;
	YamlNode *models;
	YamlNode *map;
	const gchar *updated;
	gsize length = 0;
	guint i;

	g_return_val_if_fail(AI_IS_PRICE_BOOK(self), FALSE);
	g_return_val_if_fail(path != NULL, FALSE);

	text = ai_store_read_file(path, BOOK_MAX_BYTES, &length, error);

	if (text == NULL)
		return FALSE;

	parser = yaml_parser_new();

	if (!g_utf8_validate(text, (gssize)length, NULL)
	    || !yaml_parser_load_from_data(parser, text, (gssize)length, error))
	{
		if (error != NULL && *error == NULL)
			g_set_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR,
			            "prices: %s is not UTF-8 text", path);
		return FALSE;
	}

	root = yaml_parser_get_root(parser);
	models = member_of(root, "models");
	map = member_of(root, "map");
	parsed = g_ptr_array_new_with_free_func(parsed_free);

	if (models != NULL && yaml_node_get_node_type(models) == YAML_NODE_SEQUENCE)
	{
		YamlSequence *list = yaml_node_get_sequence(models);

		for (i = 0; i < yaml_sequence_get_length(list) && i < BOOK_MAX_MODELS; i++)
		{
			Parsed *entry = g_new0(Parsed, 1);

			g_ptr_array_add(parsed, entry);

			if (!read_model(yaml_sequence_get_element(list, i), &entry->model,
			                &entry->price, error))
				return FALSE;
		}
	}
	else if (models != NULL)
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR,
		                    "prices: models is not a list");
		return FALSE;
	}

	fresh = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

	for (i = 0; i < parsed->len; i++)
	{
		Parsed *entry = g_ptr_array_index(parsed, i);

		add_price(self, entry->model, &entry->price, fresh);
	}

	if (map != NULL && yaml_node_get_node_type(map) == YAML_NODE_MAPPING)
	{
		YamlMapping *pairs = yaml_node_get_mapping(map);
		g_autoptr(GList) names = yaml_mapping_get_members(pairs);
		GList *iter;

		for (iter = names; iter != NULL; iter = iter->next)
		{
			const gchar *to = scalar_of(yaml_mapping_get_member(pairs, iter->data));

			if (to != NULL)
				ai_price_book_map_model(self, iter->data, to);
		}
	}

	updated = scalar_of(member_of(root, "updated"));

	if (updated != NULL)
	{
		g_free(self->updated);
		self->updated = g_strdup(updated);
	}

	return TRUE;
}

/* ================================================================
 * Looking up
 * ================================================================ */

/* A trailing -20251101. */
static gsize
date_suffix(const gchar *model)
{
	gsize length = strlen(model);
	gsize i;

	if (length < 10 || model[length - 9] != '-' || model[length - 8] != '2')
		return 0;

	for (i = length - 8; i < length; i++)
		if (!g_ascii_isdigit(model[i]))
			return 0;

	return 9;
}

/*
 * The id a model is listed under, or NULL.
 *
 * As it is, then mapped, then without what CLIs and gateways put around the
 * same model: the vendor's name in front, the context size in brackets and
 * the date behind.  Nothing looser: `-mini` and `-pro` are other models at
 * other prices.
 */
static const gchar *
find_model(AiPriceBook *self, const gchar *model)
{
	static const gchar *const vendors[] = {
		"anthropic/", "openai/", "google/", "x-ai/", "xai/"
	};
	g_autofree gchar *id = g_ascii_strdown(model, -1);
	gpointer key;
	guint step;
	guint i;

	for (step = 0; step < 4; step++)
	{
		const gchar *mapped = g_hash_table_lookup(self->map, id);

		if (mapped != NULL)
			return g_hash_table_lookup_extended(self->models, mapped, &key, NULL)
				? key : NULL;

		if (g_hash_table_lookup_extended(self->models, id, &key, NULL))
			return key;

		if (step == 0)
		{
			for (i = 0; i < G_N_ELEMENTS(vendors); i++)
				if (g_str_has_prefix(id, vendors[i]))
					memmove(id, id + strlen(vendors[i]),
					        strlen(id) - strlen(vendors[i]) + 1);
		}
		else if (step == 1)
		{
			gchar *bracket = strchr(id, '[');

			if (bracket != NULL && g_str_has_suffix(id, "]"))
				*bracket = '\0';
		}
		else if (step == 2)
		{
			id[strlen(id) - date_suffix(id)] = '\0';
		}
	}

	return NULL;
}

static const Price *
find_price(AiPriceBook *self, const gchar *model, gint64 when_us)
{
	const gchar *id = model != NULL ? find_model(self, model) : NULL;
	GArray *prices = id != NULL ? g_hash_table_lookup(self->models, id) : NULL;
	const Price *found = NULL;
	guint i;

	for (i = 0; prices != NULL && i < prices->len; i++)
	{
		const Price *price = &g_array_index(prices, Price, i);

		if (price->from_us <= when_us || when_us <= 0)
			found = price;
	}

	return found;
}

/**
 * ai_price_book_resolve_model:
 * @self: a price book
 * @model: a model id, as a provider or a CLI spells it
 *
 * Returns: (transfer full) (nullable): the id it is priced under, or %NULL
 *   when it has no price
 */
gchar *
ai_price_book_resolve_model(AiPriceBook *self, const gchar *model)
{
	g_return_val_if_fail(AI_IS_PRICE_BOOK(self), NULL);
	g_return_val_if_fail(model != NULL, NULL);

	return g_strdup(find_model(self, model));
}

/**
 * ai_price_book_lookup:
 * @self: a price book
 * @model: a model id
 * @when_us: when it was used, in microseconds since the epoch, or 0 for the
 *   latest price
 * @out_input: (out) (optional): dollars per million fresh input tokens
 * @out_output: (out) (optional): dollars per million output tokens
 * @out_cache_read: (out) (optional): dollars per million tokens read from a
 *   cache, or -1 when it is not stated
 * @out_cache_write: (out) (optional): dollars per million tokens written to
 *   one, or -1 when it is not stated
 *
 * The prices for a request below any long-context threshold.
 *
 * Returns: %FALSE when @model has no known price
 */
gboolean
ai_price_book_lookup(
	AiPriceBook *self,
	const gchar *model,
	gint64       when_us,
	gdouble     *out_input,
	gdouble     *out_output,
	gdouble     *out_cache_read,
	gdouble     *out_cache_write
){
	const Price *price;

	g_return_val_if_fail(AI_IS_PRICE_BOOK(self), FALSE);

	price = find_price(self, model, when_us);

	if (price == NULL)
		return FALSE;

	if (out_input != NULL)
		*out_input = price->rates[RATE_INPUT];
	if (out_output != NULL)
		*out_output = price->rates[RATE_OUTPUT];
	if (out_cache_read != NULL)
		*out_cache_read = isnan(price->rates[RATE_CACHE_READ])
			? -1 : price->rates[RATE_CACHE_READ];
	if (out_cache_write != NULL)
		*out_cache_write = isnan(price->rates[RATE_CACHE_WRITE])
			? -1 : price->rates[RATE_CACHE_WRITE];

	return TRUE;
}

/**
 * ai_price_book_cost_micros:
 * @self: a price book
 * @model: a model id
 * @when_us: when it was used, in microseconds since the epoch, or 0 for the
 *   latest price
 * @input: fresh input tokens, without any that came from a cache
 * @output: output tokens
 * @cache_read: tokens read from a cache
 * @cache_write: tokens written to one
 * @cache_write_long: tokens written to one at the longer lifetime
 * @one_request: whether the counts are one request's, not a sum
 *
 * What these tokens cost at the published price. A count below 0 is one the
 * provider did not state and is taken as none.
 *
 * Some models charge more for a whole request above a number of input
 * tokens. Counts that are a turn's sum over several requests may or may not
 * have crossed it; when they could have, the cost is unknown rather than
 * one of two figures.
 *
 * Returns: millionths of a dollar, or -1 when it is not known
 */
gint64
ai_price_book_cost_micros(
	AiPriceBook *self,
	const gchar *model,
	gint64       when_us,
	gint64       input,
	gint64       output,
	gint64       cache_read,
	gint64       cache_write,
	gint64       cache_write_long,
	gboolean     one_request
){
	const Price *price;
	const gdouble *rates;
	gint64 counts[N_RATES];
	gdouble micros = 0;
	guint i;

	g_return_val_if_fail(AI_IS_PRICE_BOOK(self), -1);

	price = find_price(self, model, when_us);

	if (price == NULL)
		return -1;

	counts[RATE_INPUT] = MAX(input, 0);
	counts[RATE_OUTPUT] = MAX(output, 0);
	counts[RATE_CACHE_READ] = MAX(cache_read, 0);
	counts[RATE_CACHE_WRITE] = MAX(cache_write, 0);
	counts[RATE_CACHE_WRITE_LONG] = MAX(cache_write_long, 0);
	rates = price->rates;

	if (price->above > 0 && (gdouble)counts[RATE_INPUT] + counts[RATE_CACHE_READ]
	    + counts[RATE_CACHE_WRITE] + counts[RATE_CACHE_WRITE_LONG] > price->above)
	{
		if (!one_request)
			return -1;
		rates = price->long_rates;
	}

	/* A million tokens at a dollar is a dollar: one is a millionth. */
	for (i = 0; i < N_RATES; i++)
	{
		if (counts[i] == 0)
			continue;
		if (isnan(rates[i]))
			return -1;
		micros += (gdouble)counts[i] * rates[i];
	}

	return micros < (gdouble)G_MAXINT64 / 2 ? (gint64)(micros + 0.5) : -1;
}

/**
 * ai_price_book_set_price:
 * @self: a price book
 * @model: a model id
 * @input: dollars per million fresh input tokens
 * @output: dollars per million output tokens
 * @cache_read: dollars per million tokens read from a cache, or -1 for
 *   unknown
 * @cache_write: dollars per million tokens written to one, or -1 for unknown
 *
 * Sets a price for this process, over anything loaded.
 */
void
ai_price_book_set_price(
	AiPriceBook *self,
	const gchar *model,
	gdouble      input,
	gdouble      output,
	gdouble      cache_read,
	gdouble      cache_write
){
	Price price = { 0 };

	g_return_if_fail(AI_IS_PRICE_BOOK(self));
	g_return_if_fail(model != NULL);
	g_return_if_fail(input >= 0 && output >= 0);

	price.rates[RATE_INPUT] = input;
	price.rates[RATE_OUTPUT] = output;
	price.rates[RATE_CACHE_READ] = cache_read < 0 ? NAN : cache_read;
	price.rates[RATE_CACHE_WRITE] = cache_write < 0 ? NAN : cache_write;
	price.rates[RATE_CACHE_WRITE_LONG] = NAN;
	add_price(self, model, &price, NULL);
}

/**
 * ai_price_book_map_model:
 * @self: a price book
 * @from: a model id that is not listed, such as a preview's or an alias
 * @to: the model it is billed as
 *
 * Prices one model as another.
 */
void
ai_price_book_map_model(AiPriceBook *self, const gchar *from, const gchar *to)
{
	g_return_if_fail(AI_IS_PRICE_BOOK(self));
	g_return_if_fail(from != NULL && to != NULL);

	g_hash_table_insert(self->map, g_ascii_strdown(from, -1),
	                    g_ascii_strdown(to, -1));
}

/**
 * ai_price_book_get_updated:
 * @self: a price book
 *
 * Returns: (transfer none) (nullable): the date the last file loaded says it
 *   is from, to show beside a cost
 */
const gchar *
ai_price_book_get_updated(AiPriceBook *self)
{
	g_return_val_if_fail(AI_IS_PRICE_BOOK(self), NULL);

	return self->updated;
}

/**
 * ai_price_book_get_n_models:
 * @self: a price book
 *
 * Returns: how many models have a price
 */
guint
ai_price_book_get_n_models(AiPriceBook *self)
{
	g_return_val_if_fail(AI_IS_PRICE_BOOK(self), 0);

	return g_hash_table_size(self->models);
}

/**
 * ai_price_book_to_table:
 * @self: a price book
 *
 * The latest input and output prices for #AiBudget and the agents, which
 * know no others. Cached input is not in it, so a cost from it is the most
 * a turn can have cost, not what it did.
 *
 * Returns: (transfer full): a price table
 */
AiPriceTable *
ai_price_book_to_table(AiPriceBook *self)
{
	AiPriceTable *table;
	GHashTableIter iter;
	gpointer model;

	g_return_val_if_fail(AI_IS_PRICE_BOOK(self), NULL);

	table = ai_price_table_new();
	g_hash_table_iter_init(&iter, self->models);

	while (g_hash_table_iter_next(&iter, &model, NULL))
	{
		const Price *price = find_price(self, model, g_get_real_time());

		if (price != NULL)
			ai_price_table_set(table, model, price->rates[RATE_INPUT],
			                   price->rates[RATE_OUTPUT]);
	}

	return table;
}

/**
 * ai_price_book_new:
 *
 * Returns: (transfer full): a price book with nothing in it
 */
AiPriceBook *
ai_price_book_new(void)
{
	return g_object_new(AI_TYPE_PRICE_BOOK, NULL);
}

/**
 * ai_price_book_dup_user_path:
 *
 * Returns: (transfer full): `$XDG_CONFIG_HOME/ai-glib/prices.yaml`, where a
 *   person corrects a price
 */
gchar *
ai_price_book_dup_user_path(void)
{
	return g_build_filename(g_get_user_config_dir(), "ai-glib", "prices.yaml",
	                        NULL);
}

/**
 * ai_price_book_new_default:
 *
 * The prices ai-glib ships, and the user's own over them. `AI_GLIB_PRICES`
 * names another file to ship. One that cannot be read is said on
 * stderr and left out; with neither, every cost is unknown.
 *
 * Returns: (transfer full): a price book
 */
AiPriceBook *
ai_price_book_new_default(void)
{
	AiPriceBook *self = ai_price_book_new();
	const gchar *named = g_getenv("AI_GLIB_PRICES");
	const gchar *source = ai_build_info_get_source_dir();
	g_autofree gchar *installed = g_build_filename(ai_build_info_get_prefix(),
		"share", "ai-glib", "prices.yaml", NULL);
	g_autofree gchar *in_tree = source != NULL
		? g_build_filename(source, "data", "prices.yaml", NULL) : NULL;
	g_autofree gchar *user = ai_price_book_dup_user_path();
	const gchar *shipped = named != NULL && named[0] != '\0' ? named
		: g_file_test(installed, G_FILE_TEST_IS_REGULAR) ? installed : in_tree;
	g_autoptr(GError) error = NULL;

	if (shipped == NULL || !ai_price_book_load_file(self, shipped, &error))
		g_message("No model prices: %s",
		          error != NULL ? error->message : "the file is not installed");

	g_clear_error(&error);

	if (g_file_test(user, G_FILE_TEST_EXISTS)
	    && !ai_price_book_load_file(self, user, &error))
		g_message("Your model prices were not read: %s", error->message);

	return self;
}
