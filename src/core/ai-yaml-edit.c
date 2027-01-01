/*
 * ai-yaml-edit.c - Change one key of a YAML file a person wrote
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * A YAML document has no place for comments, blank lines or the quotes
 * somebody chose, so a file that is parsed and written again loses them.
 * Here the parser only says where things are: the bytes of one value are
 * replaced, or one line is added, and every other byte stays.
 *
 * Nobody can think of every way YAML can be written, so nothing relies on
 * having done so. The result is parsed again and compared with what was
 * there: unless exactly the one key differs, the edit is refused with the
 * reason and the caller writes nothing.
 *
 * The caller has checked @text already (one document, no cycles, a bounded
 * depth, no repeated keys): the walks below are recursive.
 */

#include "config.h"

#include <string.h>
#include <yaml.h>

#include "core/ai-error.h"
#include "core/ai-yaml-edit-private.h"

/* Aliases make a small file a large tree; past this many steps give up. */
#define MAX_COMPARED (100000)

typedef struct _Node Node;

struct _Node
{
	yaml_event_type_t  type;      /* SCALAR, ALIAS, SEQUENCE_START, MAPPING_START */
	gsize              start;     /* in bytes, and including an anchor and a tag */
	gsize              end;
	gchar             *text;      /* a scalar's value, or the name an alias means */
	gchar             *anchor;
	gchar             *tag;
	yaml_scalar_style_t style;
	gboolean           flow;      /* a [] or {} collection */
	GPtrArray         *children;  /* a mapping's are key, value, key, value */
};

typedef struct
{
	const gchar   *text;
	gsize          length;
	gsize         *offsets;     /* byte offset of each character; NULL: the same */
	gsize          n_offsets;
	gsize          bom;
	yaml_parser_t  parser;
	GHashTable    *anchors;     /* name -> Node, the latest of that name */
	GHashTable    *targets;     /* alias Node -> Node it means */
	gboolean       explicit_end;
	Node          *root;        /* NULL: nothing but comments */
} Tree;

static void
node_free(gpointer data)
{
	Node *node = data;

	if (node == NULL)
		return;
	g_free(node->text);
	g_free(node->anchor);
	g_free(node->tag);
	g_clear_pointer(&node->children, g_ptr_array_unref);
	g_free(node);
}

static void
tree_free(Tree *tree)
{
	node_free(tree->root);
	g_hash_table_unref(tree->anchors);
	g_hash_table_unref(tree->targets);
	g_free(tree->offsets);
	yaml_parser_delete(&tree->parser);
	g_free(tree);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(Tree, tree_free)

/* ── Reading ─────────────────────────────────────────────────────── */

/* libyaml counts characters, and not the byte order mark. */
static gsize
byte_of(Tree *tree, const yaml_mark_t *mark)
{
	gsize index = mark->index;

	if (tree->offsets != NULL)
		return index < tree->n_offsets ? tree->offsets[index] : tree->length;
	return MIN(tree->bom + index, tree->length);
}

static void
index_characters(Tree *tree)
{
	const gchar *p;
	gsize i;

	for (i = tree->bom; i < tree->length; i++)
		if ((guchar)tree->text[i] >= 0x80)
			break;
	if (i >= tree->length)
		return;
	tree->offsets = g_new(gsize, tree->length + 1);
	for (p = tree->text + tree->bom; p < tree->text + tree->length; p = g_utf8_next_char(p))
		tree->offsets[tree->n_offsets++] = (gsize)(p - tree->text);
}

/* The node that @event, which is consumed, begins; NULL when the text ends. */
static Node *
read_node(Tree *tree, yaml_event_t *event)
{
	Node *node = g_new0(Node, 1);
	yaml_event_t next;
	gboolean sequence;

	node->type = event->type;
	node->start = byte_of(tree, &event->start_mark);
	node->end = byte_of(tree, &event->end_mark);
	if (event->type == YAML_ALIAS_EVENT)
	{
		node->text = g_strdup((const gchar *)event->data.alias.anchor);
		g_hash_table_insert(tree->targets, node,
		                    g_hash_table_lookup(tree->anchors, node->text));
		yaml_event_delete(event);
		return node;
	}
	if (event->type == YAML_SCALAR_EVENT)
	{
		node->text = g_strndup((const gchar *)event->data.scalar.value, event->data.scalar.length);
		node->anchor = g_strdup((const gchar *)event->data.scalar.anchor);
		node->tag = g_strdup((const gchar *)event->data.scalar.tag);
		node->style = event->data.scalar.style;
		if (node->anchor != NULL)
			g_hash_table_insert(tree->anchors, g_strdup(node->anchor), node);
		yaml_event_delete(event);
		return node;
	}

	sequence = event->type == YAML_SEQUENCE_START_EVENT;
	node->children = g_ptr_array_new_with_free_func(node_free);
	if (sequence)
	{
		node->anchor = g_strdup((const gchar *)event->data.sequence_start.anchor);
		node->tag = g_strdup((const gchar *)event->data.sequence_start.tag);
		node->flow = event->data.sequence_start.style == YAML_FLOW_SEQUENCE_STYLE;
	}
	else
	{
		node->anchor = g_strdup((const gchar *)event->data.mapping_start.anchor);
		node->tag = g_strdup((const gchar *)event->data.mapping_start.tag);
		node->flow = event->data.mapping_start.style == YAML_FLOW_MAPPING_STYLE;
	}
	if (node->anchor != NULL)
		g_hash_table_insert(tree->anchors, g_strdup(node->anchor), node);
	yaml_event_delete(event);
	for (;;)
	{
		Node *child;

		if (!yaml_parser_parse(&tree->parser, &next))
			break;
		if (next.type == YAML_SEQUENCE_END_EVENT || next.type == YAML_MAPPING_END_EVENT)
		{
			/* A block collection is said to end where the next thing begins,
			 * past the comments between: its last child knows better. */
			if (node->flow)
				node->end = byte_of(tree, &next.end_mark);
			else if (node->children->len > 0)
				node->end = ((Node *)g_ptr_array_index(node->children, node->children->len - 1))->end;
			yaml_event_delete(&next);
			return node;
		}
		child = read_node(tree, &next);
		if (child == NULL)
			break;
		g_ptr_array_add(node->children, child);
	}
	node_free(node);
	return NULL;
}

static gboolean
is_null(const Node *node)
{
	return node->type == YAML_SCALAR_EVENT && node->style == YAML_PLAIN_SCALAR_STYLE &&
	       (node->text[0] == '\0' || g_str_equal(node->text, "~") ||
	        g_ascii_strcasecmp(node->text, "null") == 0);
}

static Tree *
tree_new(const gchar *text, GError **error)
{
	g_autoptr(Tree) tree = g_new0(Tree, 1);
	gboolean done = FALSE;

	tree->text = text;
	tree->length = strlen(text);
	tree->bom = g_str_has_prefix(text, "\xef\xbb\xbf") ? 3 : 0;
	tree->anchors = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	tree->targets = g_hash_table_new(NULL, NULL);
	index_characters(tree);
	if (!yaml_parser_initialize(&tree->parser))
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR, "Cannot initialize YAML parser");
		return NULL;
	}
	yaml_parser_set_input_string(&tree->parser, (const unsigned char *)text, tree->length);
	while (!done)
	{
		yaml_event_t event;

		if (!yaml_parser_parse(&tree->parser, &event))
			break;
		switch (event.type)
		{
			case YAML_STREAM_END_EVENT:
				done = TRUE;
				yaml_event_delete(&event);
				break;
			case YAML_DOCUMENT_END_EVENT:
				tree->explicit_end = !event.data.document_end.implicit;
				yaml_event_delete(&event);
				break;
			case YAML_ALIAS_EVENT:
			case YAML_SCALAR_EVENT:
			case YAML_SEQUENCE_START_EVENT:
			case YAML_MAPPING_START_EVENT:
				node_free(tree->root);
				tree->root = read_node(tree, &event);
				if (tree->root == NULL)
					goto failed;
				break;
			default:
				yaml_event_delete(&event);
				break;
		}
	}
	if (done)
	{
		/* "---" and no more is an empty file too. */
		if (tree->root != NULL && is_null(tree->root) && tree->root->start == tree->root->end)
			g_clear_pointer(&tree->root, node_free);
		return (Tree *)g_steal_pointer(&tree);
	}
failed:
	g_set_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR, "line %" G_GSIZE_FORMAT ": %s",
	            tree->parser.problem_mark.line + 1,
	            tree->parser.problem != NULL ? tree->parser.problem : "cannot be read");
	return NULL;
}

/* What an alias means, and any other node itself. */
static const Node *
resolve(Tree *tree, const Node *node)
{
	guint i;

	for (i = 0; node != NULL && node->type == YAML_ALIAS_EVENT && i < 128; i++)
		node = g_hash_table_lookup(tree->targets, node);
	return node;
}

/* The value of @key in a mapping, or NULL. */
static Node *
member(const Node *mapping, const gchar *key)
{
	guint i;

	for (i = 0; mapping != NULL && i + 1 < mapping->children->len; i += 2)
	{
		Node *name = g_ptr_array_index(mapping->children, i);

		if (name->type == YAML_SCALAR_EVENT && g_str_equal(name->text, key))
			return g_ptr_array_index(mapping->children, i + 1);
	}
	return NULL;
}

/* The key in front of a mapping's @value. */
static Node *
key_of(const Node *mapping, const Node *value)
{
	guint i;

	for (i = 1; i < mapping->children->len; i += 2)
		if (g_ptr_array_index(mapping->children, i) == value)
			return g_ptr_array_index(mapping->children, i - 1);
	return NULL;
}

/* Whether some alias means @node. */
static gboolean
is_shared(Tree *tree, const Node *node)
{
	GHashTableIter iter;
	gpointer target;

	g_hash_table_iter_init(&iter, tree->targets);
	while (g_hash_table_iter_next(&iter, NULL, &target))
		if (target == node)
			return TRUE;
	return FALSE;
}

/* ── Comparing ───────────────────────────────────────────────────── */

/* Whether quotes would change what a plain word means to some reader. */
static gboolean
is_typed(const gchar *text)
{
	static const gchar *const words[] = {
		"", "~", "null", "true", "false", "yes", "no", "on", "off", "y", "n", NULL
	};
	guint i;

	if (g_ascii_isdigit(text[0]) || (text[0] != '\0' && strchr("+-.<=", text[0]) != NULL))
		return TRUE;
	for (i = 0; words[i] != NULL; i++)
		if (g_ascii_strcasecmp(text, words[i]) == 0)
			return TRUE;
	return FALSE;
}

static gboolean
same(Tree *a_tree, const Node *a, Tree *b_tree, const Node *b, guint *budget)
{
	guint i;

	if (*budget == 0)
		return FALSE;
	(*budget)--;
	/* The same alias on both sides: what it means is compared where it is
	 * written, and following it here could take for ever. */
	if (a->type == YAML_ALIAS_EVENT && b->type == YAML_ALIAS_EVENT)
		return g_str_equal(a->text, b->text);
	a = resolve(a_tree, a);
	b = resolve(b_tree, b);
	if (a == NULL || b == NULL || a->type != b->type || g_strcmp0(a->tag, b->tag) != 0)
		return FALSE;
	if (a->type == YAML_SCALAR_EVENT)
		return g_str_equal(a->text, b->text) &&
		       ((a->style == YAML_PLAIN_SCALAR_STYLE) == (b->style == YAML_PLAIN_SCALAR_STYLE) ||
		        !is_typed(a->text));
	if (a->children->len != b->children->len)
		return FALSE;
	for (i = 0; i < a->children->len; i++)
		if (!same(a_tree, g_ptr_array_index(a->children, i), b_tree, g_ptr_array_index(b->children, i), budget))
			return FALSE;
	return TRUE;
}

static gboolean
is_scalar(const Node *node, const gchar *text, gboolean literal)
{
	return node->type == YAML_SCALAR_EVENT && g_str_equal(node->text, text) &&
	       (literal || !is_null(node));
}

static gboolean
is_value(const Node *node, const AiYamlValue *value)
{
	guint i;

	if (node == NULL)
		return FALSE;
	if (value->scalar != NULL)
		return is_scalar(node, value->scalar, value->literal);
	if (node->type != YAML_SEQUENCE_START_EVENT)
		return FALSE;
	for (i = 0; i < node->children->len; i++)
		if (value->list[i] == NULL ||
		    !is_scalar(g_ptr_array_index(node->children, i), value->list[i], value->literal))
			return FALSE;
	return value->list[i] == NULL;
}

/* Whether @after is @before with @value at @path and nothing else changed. */
static gboolean
only_this_changed(
	Tree               *before_tree,
	const Node         *before,
	Tree               *after_tree,
	const Node         *after,
	const gchar *const *path,
	const AiYamlValue  *value,
	guint              *budget
){
	const Node *was;
	const Node *is;
	guint i;
	guint n = 0;

	before = before != NULL ? resolve(before_tree, before) : NULL;
	if (before != NULL && is_null(before))
		before = NULL;
	if (after == NULL || after->type != YAML_MAPPING_START_EVENT ||
	    (before != NULL && before->type != YAML_MAPPING_START_EVENT))
		return FALSE;
	was = member(before, path[0]);
	is = member(after, path[0]);
	if (is == NULL)
		return FALSE;
	for (i = 0; before != NULL && i + 1 < before->children->len; i += 2)
	{
		const Node *name = g_ptr_array_index(before->children, i);
		const Node *child = g_ptr_array_index(before->children, i + 1);
		const Node *now;

		n++;
		if (child == was)
			continue;
		if (name->type != YAML_SCALAR_EVENT)
			return FALSE;
		now = member(after, name->text);
		if (now == NULL || !same(before_tree, child, after_tree, now, budget))
			return FALSE;
	}
	if (after->children->len / 2 != n + (was == NULL ? 1 : 0))
		return FALSE;
	if (path[1] == NULL)
		return is_value(resolve(after_tree, is), value);
	return only_this_changed(before_tree, was, after_tree, is, path + 1, value, budget);
}

/* ── Writing ─────────────────────────────────────────────────────── */

/* A word that means the same text with and without quotes, anywhere. */
static gboolean
is_plain_word(const gchar *text)
{
	const gchar *p;

	if (!g_ascii_isalpha(text[0]) || is_typed(text))
		return FALSE;
	for (p = text; *p != '\0'; p++)
		if (!g_ascii_isalnum(*p) && strchr("_-./", *p) == NULL)
			return FALSE;
	return TRUE;
}

/* @text in double quotes, with everything escaped that YAML would fold,
 * refuse or show as nothing. */
static void
append_quoted(GString *out, const gchar *text)
{
	const gchar *p;

	g_string_append_c(out, '"');
	for (p = text; *p != '\0'; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);

		if (c == '"' || c == '\\')
			g_string_append_printf(out, "\\%c", (gchar)c);
		else if (c == '\n')
			g_string_append(out, "\\n");
		else if (c == '\t')
			g_string_append(out, "\\t");
		else if (c < 0x20 || (c >= 0x7f && c <= 0xa0) || c == 0x2028 || c == 0x2029 || c == 0xfeff)
			g_string_append_printf(out, "\\u%04X", c);
		else
			g_string_append_unichar(out, c);
	}
	g_string_append_c(out, '"');
}

static gboolean
fits_single_quotes(const gchar *text)
{
	const gchar *p;

	for (p = text; *p != '\0'; p = g_utf8_next_char(p))
		if (!g_unichar_isprint(g_utf8_get_char(p)))
			return FALSE;
	return TRUE;
}

/* @text as a scalar, in the quotes @old had where they can hold it. */
static void
append_scalar(GString *out, const gchar *text, gboolean literal, const Node *old)
{
	if (literal)
		g_string_append(out, text);
	else if (old != NULL && old->type == YAML_SCALAR_EVENT &&
	         old->style == YAML_SINGLE_QUOTED_SCALAR_STYLE && fits_single_quotes(text))
	{
		g_auto(GStrv) parts = g_strsplit(text, "'", -1);
		g_autofree gchar *doubled = g_strjoinv("''", parts);

		g_string_append_printf(out, "'%s'", doubled);
	}
	else if (is_plain_word(text) &&
	         (old == NULL || old->type != YAML_SCALAR_EVENT || old->style != YAML_DOUBLE_QUOTED_SCALAR_STYLE))
		g_string_append(out, text);
	else
		append_quoted(out, text);
}

static void
append_flow_value(GString *out, const AiYamlValue *value)
{
	guint i;

	if (value->scalar != NULL)
	{
		append_scalar(out, value->scalar, value->literal, NULL);
		return;
	}
	g_string_append_c(out, '[');
	for (i = 0; value->list[i] != NULL; i++)
	{
		if (i > 0)
			g_string_append(out, ", ");
		append_scalar(out, value->list[i], value->literal, NULL);
	}
	g_string_append_c(out, ']');
}

/* "ai: {ui: {keymap: doom}}" */
static void
append_flow_pair(GString *out, const gchar *const *path, const AiYamlValue *value)
{
	g_string_append_printf(out, "%s: ", path[0]);
	if (path[1] == NULL)
	{
		append_flow_value(out, value);
		return;
	}
	g_string_append_c(out, '{');
	append_flow_pair(out, path + 1, value);
	g_string_append_c(out, '}');
}

static void
append_items(GString *out, const AiYamlValue *value, guint from, guint to, const gchar *indent, const gchar *eol)
{
	guint i;

	for (i = from; i < to; i++)
	{
		g_string_append_printf(out, "%s- ", indent);
		append_scalar(out, value->list[i], value->literal, NULL);
		g_string_append(out, eol);
	}
}

/* The same as lines, each with its end, the first one at @indent. */
static void
append_block_pair(GString *out, const gchar *const *path, const AiYamlValue *value,
                  const gchar *indent, const gchar *eol)
{
	g_autofree gchar *deeper = g_strconcat(indent, "  ", NULL);

	g_string_append_printf(out, "%s%s:", indent, path[0]);
	if (path[1] != NULL)
	{
		g_string_append(out, eol);
		append_block_pair(out, path + 1, value, deeper, eol);
	}
	else if (value->scalar == NULL && value->list[0] != NULL)
	{
		g_string_append(out, eol);
		append_items(out, value, 0, g_strv_length((gchar **)value->list), deeper, eol);
	}
	else
	{
		g_string_append_c(out, ' ');
		append_flow_value(out, value);
		g_string_append(out, eol);
	}
}

/* The line end this file uses. */
static const gchar *
eol_of(const gchar *text)
{
	const gchar *newline = strchr(text, '\n');

	return newline != NULL && newline > text && newline[-1] == '\r' ? "\r\n" : "\n";
}

static gsize
line_start(Tree *tree, gsize at)
{
	while (at > tree->bom && tree->text[at - 1] != '\n' && tree->text[at - 1] != '\r')
		at--;
	return at;
}

/* Past the end of the line @at is on; @at itself when a line begins there. */
static gsize
line_after(Tree *tree, gsize at)
{
	if (at > tree->bom && (tree->text[at - 1] == '\n' || tree->text[at - 1] == '\r'))
		return at;
	while (at < tree->length && tree->text[at] != '\n' && tree->text[at] != '\r')
		at++;
	if (at < tree->length && tree->text[at] == '\r')
		at++;
	if (at < tree->length && tree->text[at] == '\n')
		at++;
	return at;
}

/* The spaces before @at, or NULL when something else is there. */
static gchar *
indent_at(Tree *tree, gsize at)
{
	gsize start = line_start(tree, at);
	gsize i;

	for (i = start; i < at; i++)
		if (tree->text[i] != ' ')
			return NULL;
	return g_strndup(tree->text + start, at - start);
}

/* @lines put between two lines of the text. */
static void
insert_lines(Tree *tree, GString *out, gsize at, const gchar *lines)
{
	gsize lead = at > tree->bom && tree->text[at - 1] != '\n' && tree->text[at - 1] != '\r' ? 1 : 0;

	g_string_insert(out, (gssize)at, lines);
	if (lead)
		g_string_insert(out, (gssize)at, eol_of(tree->text));
}

static gboolean
refuse(GError **error, const gchar *key, const gchar *why)
{
	g_set_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR,
	            "'%s' cannot be changed without touching something else: %s. Change it by hand.", key, why);
	return FALSE;
}

/* A new key in @mapping, which has children when it is not flow. */
static gboolean
add_pair(Tree *tree, GString *out, const Node *mapping, const gchar *const *path,
         const AiYamlValue *value, GError **error)
{
	g_autoptr(GString) added = g_string_new(NULL);
	g_autofree gchar *indent = NULL;
	const Node *last;
	gsize at;

	if (mapping->flow)
	{
		append_flow_pair(added, path, value);
		if (mapping->children->len > 0)
		{
			last = g_ptr_array_index(mapping->children, mapping->children->len - 1);
			g_string_prepend(added, ", ");
			g_string_insert(out, (gssize)last->end, added->str);
		}
		else
			g_string_insert(out, (gssize)mapping->end - 1, added->str);
		return TRUE;
	}
	indent = indent_at(tree, ((Node *)g_ptr_array_index(mapping->children, 0))->start);
	if (indent == NULL)
		return refuse(error, path[0], "its section does not begin on a line of its own");
	append_block_pair(added, path, value, indent, eol_of(tree->text));
	last = g_ptr_array_index(mapping->children, mapping->children->len - 1);
	/* A new section goes to the end of the file, below the comments there. */
	at = mapping == tree->root && !tree->explicit_end ? tree->length : line_after(tree, last->end);
	insert_lines(tree, out, at, added->str);
	return TRUE;
}

/* Lines for below the key of an empty value (nothing, null, {} or []), whose
 * own text goes. */
static gboolean
fill_empty(Tree *tree, GString *out, const Node *key, const Node *empty, const gchar *lines, GError **error)
{
	gsize from = empty->start;

	if (line_start(tree, key->start) != line_start(tree, empty->start) ||
	    line_start(tree, empty->start) != line_start(tree, empty->end))
		return refuse(error, key->text, "its value is not on the same line");
	insert_lines(tree, out, line_after(tree, empty->end), lines);
	/* ... and the space before it, when nothing follows. */
	if (empty->end > from && strchr("\r\n", tree->text[empty->end]) != NULL)
		while (from > key->end && tree->text[from - 1] == ' ')
			from--;
	g_string_erase(out, (gssize)from, (gssize)(empty->end - from));
	return TRUE;
}

/* A block list, item by item, so that the comments of those that stay do. */
static gboolean
change_items(Tree *tree, GString *out, const Node *key, const Node *list, const AiYamlValue *value, GError **error)
{
	g_autoptr(GString) lines = g_string_new(NULL);
	g_autofree gchar *indent = NULL;
	guint n_new = g_strv_length((gchar **)value->list);
	guint n_old = list->children->len;
	guint head = 0;
	guint tail = 0;
	guint i;
	gsize from;
	gsize to;
	gsize dash = list->start;

	/* With an anchor or a tag, the list begins at that. */
	if (list->anchor != NULL || list->tag != NULL)
		return refuse(error, key->text, "its list has an anchor or a tag");
	indent = indent_at(tree, dash);
	if (indent == NULL)
		return refuse(error, key->text, "its list does not begin on a line of its own");
	for (i = 0; i < n_old; i++)
		if (((Node *)g_ptr_array_index(list->children, i))->type != YAML_SCALAR_EVENT)
			return refuse(error, key->text, "its list holds more than words");
	while (head < n_old && head < n_new &&
	       is_scalar(g_ptr_array_index(list->children, head), value->list[head], value->literal))
		head++;
	while (tail < n_old - head && tail < n_new - head &&
	       is_scalar(g_ptr_array_index(list->children, n_old - 1 - tail), value->list[n_new - 1 - tail], value->literal))
		tail++;
	/* the lines of the old items between */
	if (head < n_old)
		from = line_start(tree, ((Node *)g_ptr_array_index(list->children, head))->start);
	else
		from = line_after(tree, list->end);
	to = head + tail < n_old
		? line_after(tree, ((Node *)g_ptr_array_index(list->children, n_old - 1 - tail))->end) : from;
	g_string_erase(out, (gssize)from, (gssize)(to - from));
	append_items(lines, value, head, n_new - tail, indent, eol_of(tree->text));
	if (lines->len > 0)
		insert_lines(tree, out, from, lines->str);
	if (n_new == 0)
	{
		const gchar *colon = memchr(tree->text + key->end, ':', dash - key->end);

		if (colon == NULL)
			return refuse(error, key->text, "its key is written in an unusual way");
		g_string_insert(out, (gssize)(colon + 1 - tree->text), " []");
	}
	return TRUE;
}

static gboolean
replace_value(Tree *tree, GString *out, const Node *mapping, const Node *key, const Node *old,
              gboolean in_flow, const AiYamlValue *value, GError **error)
{
	g_autoptr(GString) text = g_string_new(NULL);
	gboolean collection = old->children != NULL;
	gboolean empty = is_null(old) || (collection && old->flow && old->children->len == 0);

	if (collection && !old->flow)
	{
		if (value->scalar == NULL && old->type == YAML_SEQUENCE_START_EVENT)
			return change_items(tree, out, key, old, value, error);
		return refuse(error, key->text, "its value is a section or a list");
	}
	if (value->scalar == NULL && value->list[0] != NULL && !in_flow && empty && old->anchor == NULL)
	{
		g_autofree gchar *indent =
			indent_at(tree, ((Node *)g_ptr_array_index(mapping->children, 0))->start);
		g_autofree gchar *deeper = NULL;

		if (indent == NULL)
			return refuse(error, key->text, "its section does not begin on a line of its own");
		deeper = g_strconcat(indent, "  ", NULL);
		append_items(text, value, 0, g_strv_length((gchar **)value->list), deeper, eol_of(tree->text));
		return fill_empty(tree, out, key, old, text->str, error);
	}
	if (value->scalar != NULL)
		append_scalar(text, value->scalar, value->literal, old);
	else
		append_flow_value(text, value);
	/* "key:" and nothing: the value is where the colon ends. */
	if (old->start > tree->bom && strchr(" \t\r\n[{,", tree->text[old->start - 1]) == NULL)
		g_string_prepend_c(text, ' ');
	/* A block scalar ends with its last line. */
	if (old->end > old->start && strchr("\r\n", tree->text[old->end - 1]) != NULL)
		g_string_append(text, eol_of(tree->text));
	g_string_erase(out, (gssize)old->start, (gssize)(old->end - old->start));
	g_string_insert(out, (gssize)old->start, text->str);
	return TRUE;
}

/* @node written out on one line, for an alias that has to become a copy. */
static gboolean
append_copy(Tree *tree, GString *out, const Node *node, guint *budget)
{
	guint i;

	node = resolve(tree, node);
	if (node == NULL || node->tag != NULL || *budget == 0)
		return FALSE;
	(*budget)--;
	if (node->type == YAML_SCALAR_EVENT)
	{
		const gchar *p;

		if (node->style == YAML_PLAIN_SCALAR_STYLE)
		{
			for (p = node->text; g_ascii_isalnum(*p) || (*p != '\0' && strchr("_-./+~", *p) != NULL); p++)
				;
			if (*p == '\0')
			{
				g_string_append(out, node->text);
				return TRUE;
			}
		}
		append_quoted(out, node->text);
		return TRUE;
	}
	g_string_append_c(out, node->type == YAML_MAPPING_START_EVENT ? '{' : '[');
	for (i = 0; i < node->children->len; i++)
	{
		if (i > 0)
			g_string_append(out, node->type == YAML_MAPPING_START_EVENT && i % 2 == 1 ? ": " : ", ");
		if (!append_copy(tree, out, g_ptr_array_index(node->children, i), budget))
			return FALSE;
	}
	g_string_append_c(out, node->type == YAML_MAPPING_START_EVENT ? '}' : ']');
	return TRUE;
}

/*
 * One edit of @tree's text into @out. *@again is set when the text was only
 * made ready (an alias became a copy) and the edit itself is still to do.
 */
static gboolean
edit(Tree *tree, GString *out, const gchar *const *path, const AiYamlValue *value, gboolean *again, GError **error)
{
	const Node *node = tree->root;
	gboolean in_flow = FALSE;
	guint i;

	*again = FALSE;
	if (node == NULL || (node->children != NULL && node->children->len == 0 && node->flow &&
	                     node->anchor == NULL && node->tag == NULL && line_start(tree, node->start) == node->start))
	{
		g_autoptr(GString) lines = g_string_new(NULL);

		append_block_pair(lines, path, value, "", eol_of(tree->text));
		if (node == NULL)
		{
			insert_lines(tree, out, tree->length, lines->str);
			return TRUE;
		}
		/* "{}" becomes the first lines; what follows it stays. */
		if (tree->text[node->end] != '\0')
			g_string_truncate(lines, lines->len - strlen(eol_of(tree->text)));
		g_string_erase(out, (gssize)node->start, (gssize)(node->end - node->start));
		g_string_insert(out, (gssize)node->start, lines->str);
		return TRUE;
	}
	if (node->type != YAML_MAPPING_START_EVENT)
		return refuse(error, path[0], "the file is not a mapping");

	for (i = 0; path[i] != NULL; i++)
	{
		const Node *child = member(node, path[i]);
		const Node *key;

		in_flow = in_flow || node->flow;
		if (child == NULL)
			return add_pair(tree, out, node, path + i, value, error);
		key = key_of(node, child);
		if (path[i + 1] == NULL && is_value(resolve(tree, child), value))
			return TRUE;
		if (is_shared(tree, child))
		{
			g_autofree gchar *why = g_strdup_printf("*%s repeats it elsewhere in the file", child->anchor);

			return refuse(error, path[i], why);
		}
		if (path[i + 1] == NULL)
			return replace_value(tree, out, node, key, child, in_flow, value, error);
		if (child->type == YAML_ALIAS_EVENT)
		{
			g_autoptr(GString) copy = g_string_new(NULL);
			guint budget = MAX_COMPARED;

			if (!append_copy(tree, copy, child, &budget))
				return refuse(error, path[i], "what its alias means cannot be written out");
			g_string_erase(out, (gssize)child->start, (gssize)(child->end - child->start));
			g_string_insert(out, (gssize)child->start, copy->str);
			*again = TRUE;
			return TRUE;
		}
		if (!in_flow && child->anchor == NULL &&
		    (is_null(child) || (child->type == YAML_MAPPING_START_EVENT && child->flow && child->children->len == 0)))
		{
			g_autoptr(GString) lines = g_string_new(NULL);
			g_autofree gchar *indent =
				indent_at(tree, ((Node *)g_ptr_array_index(node->children, 0))->start);
			g_autofree gchar *deeper = NULL;

			if (indent == NULL)
				return refuse(error, path[i], "its section does not begin on a line of its own");
			deeper = g_strconcat(indent, "  ", NULL);
			append_block_pair(lines, path + i + 1, value, deeper, eol_of(tree->text));
			return fill_empty(tree, out, key, child, lines->str, error);
		}
		if (child->type != YAML_MAPPING_START_EVENT)
			return refuse(error, path[i], "it is not a section");
		node = child;
	}
	return FALSE;
}

/**
 * ai_yaml_edit_set: (skip)
 * @text: a YAML document that is a mapping, or empty; already checked
 * @path: the keys down to the one to set, which are plain words
 * @value: what to put there
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the text with that one key changed,
 *   the same text when it has that value already, or %NULL when it cannot be
 *   done without changing something else
 */
gchar *
ai_yaml_edit_set(const gchar *text, const gchar *const *path, const AiYamlValue *value, GError **error)
{
	g_autoptr(Tree) before = NULL;
	g_autoptr(Tree) after = NULL;
	g_autoptr(GString) out = NULL;
	g_autoptr(GError) local = NULL;
	gboolean again = TRUE;
	guint i;
	guint budget = MAX_COMPARED;

	g_return_val_if_fail(text != NULL && path != NULL && path[0] != NULL, NULL);
	g_return_val_if_fail(value != NULL && (value->scalar != NULL || value->list != NULL), NULL);

	before = tree_new(text, error);
	if (before == NULL)
		return NULL;
	out = g_string_new(text);
	/* A level for each alias on the way, and then the edit. */
	for (i = 0; again && i < 8; i++)
	{
		g_autoptr(Tree) tree = NULL;
		g_autofree gchar *now = g_strdup(out->str);

		tree = tree_new(now, error);
		if (tree == NULL)
			return NULL;
		if (!edit(tree, out, path, value, &again, error))
			return NULL;
	}
	after = tree_new(out->str, &local);
	if (after == NULL ||
	    !only_this_changed(before, before->root, after, after->root, path, value, &budget))
	{
		g_autofree gchar *name = g_strjoinv(".", (gchar **)path);

		refuse(error, name, after == NULL ? local->message : "the file is written in a way this does not know");
		return NULL;
	}
	return g_string_free((GString *)g_steal_pointer(&out), FALSE);
}
