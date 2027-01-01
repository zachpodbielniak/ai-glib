/*
 * ai-markup-mermaid.c - Mermaid diagrams as box-drawing text
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Two kinds: flowcharts and sequence diagrams, and of those the part that
 * can be drawn without being wrong. Text in, text out; no program is run.
 * Everything else --- another kind of diagram, a subgraph, a line whose
 * route would run over another one, more columns than there are --- is
 * %NULL, and the caller shows the source.
 *
 * A flowchart is laid out in layers, the usual way: cycles are broken by
 * turning back edges round, every node gets a rank, an edge that spans
 * several ranks is given a stop in each, and a label is a stop of its own
 * (which is what keeps two labels from landing on each other). Lines
 * between two ranks run on tracks. Lines are drawn as directions in a cell
 * and only then become characters, so a fork, a corner and a crossing need
 * no case each.
 *
 * "Main" is the direction the chart flows in and "cross" the other one.
 * Only plot() knows which of them is a column.
 */

#include "config.h"

#include <string.h>

#include "view/ai-markup-doc.h"
#include "view/ai-style-private.h"

#define MAX_SOURCE (16 * 1024)
#define MAX_NODES (80)
#define MAX_EDGES (160)
#define MAX_PLACED (800)
#define MAX_COLUMNS (400)
#define MAX_ROWS (800)
#define MAX_LABEL_LINES (6)
#define MAX_LABEL_COLUMNS (60)
#define MAX_PARTICIPANTS (16)
#define MAX_STEPS (200)

#define LINE_UP (1)
#define LINE_DOWN (2)
#define LINE_LEFT (4)
#define LINE_RIGHT (8)
#define LINE_DOTTED (16)
#define LINE_THICK (32)

/* ================================================================
 * The canvas
 * ================================================================ */

typedef struct
{
	gunichar ch;        /* 0 for nothing here, 1 for the second half of a wide one */
	guint8   line;
	guint8   tag;
} Cell;

typedef struct
{
	guint  width;
	guint  height;
	Cell  *cells;
} Canvas;

static Canvas *
canvas_new(guint width, guint height)
{
	Canvas *canvas = g_new0(Canvas, 1);

	canvas->width = width;
	canvas->height = height;
	canvas->cells = g_new0(Cell, (gsize)width * height);
	return canvas;
}

static void
canvas_free(Canvas *canvas)
{
	g_free(canvas->cells);
	g_free(canvas);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(Canvas, canvas_free)

static Cell *
canvas_at(Canvas *canvas, gint x, gint y)
{
	static Cell outside;

	if (x < 0 || y < 0 || (guint)x >= canvas->width || (guint)y >= canvas->height)
	{
		memset(&outside, 0, sizeof(outside));
		return &outside;
	}
	return &canvas->cells[(gsize)y * canvas->width + (guint)x];
}

static void
canvas_put(Canvas *canvas, gint x, gint y, gunichar ch, AiStyleTag tag)
{
	Cell *cell = canvas_at(canvas, x, y);

	cell->ch = ch;
	cell->tag = (guint8)tag;
}

static void
canvas_text(Canvas *canvas, gint x, gint y, const gchar *text, AiStyleTag tag)
{
	const gchar *p;

	for (p = text; *p != '\0'; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);
		guint cells = ai_style_char_width(c);

		if (cells == 0)
			continue;
		canvas_put(canvas, x, y, c, tag);
		if (cells == 2)
			canvas_put(canvas, x + 1, y, 1, tag);
		x += (gint)cells;
	}
}

static void
canvas_line(Canvas *canvas, gint x, gint y, guint directions)
{
	canvas_at(canvas, x, y)->line |= (guint8)directions;
}

static gunichar
line_char(guint8 line)
{
	static const gunichar PLAIN[16] = {
		' ', 0x2575, 0x2577, 0x2502, 0x2574, 0x2518, 0x2510, 0x2524,
		0x2576, 0x2514, 0x250c, 0x251c, 0x2500, 0x2534, 0x252c, 0x253c
	};
	guint directions = line & 15;

	if (directions == (LINE_UP | LINE_DOWN))
	{
		if (line & LINE_THICK) return 0x2503;
		if (line & LINE_DOTTED) return 0x250a;
	}
	if (directions == (LINE_LEFT | LINE_RIGHT))
	{
		if (line & LINE_THICK) return 0x2501;
		if (line & LINE_DOTTED) return 0x2508;
	}
	return PLAIN[directions];
}

static AiRenderedText *
canvas_render(Canvas *canvas)
{
	AiRenderedText *out = ai_rendered_text_new();
	guint x;
	guint y;

	for (y = 0; y < canvas->height; y++)
	{
		guint last = 0;

		for (x = 0; x < canvas->width; x++)
		{
			Cell *cell = canvas_at(canvas, (gint)x, (gint)y);

			if (cell->ch > ' ' || cell->line != 0)
				last = x + 1;
		}
		for (x = 0; x < last; x++)
		{
			Cell *cell = canvas_at(canvas, (gint)x, (gint)y);
			gchar utf8[8];
			gint length;

			if (cell->ch == 1)
				continue;
			length = g_unichar_to_utf8(cell->ch != 0 ? cell->ch : line_char(cell->line), utf8);
			ai_rendered_text_append_len_internal(out, utf8, (gsize)length,
				cell->ch != 0 ? (AiStyleTag)cell->tag
				: cell->line != 0 ? AI_STYLE_RULE : AI_STYLE_GRID);
		}
		if (y + 1 < canvas->height)
			ai_rendered_text_append(out, "\n", AI_STYLE_DEFAULT);
	}
	return out;
}

/* ================================================================
 * Labels
 * ================================================================ */

/* The lines of a label: quotes off, <br> a line break, entities decoded.
 * NULL when it is more than fits in a box. */
static gchar **
label_lines(const gchar *text)
{
	g_autoptr(GString) clean = g_string_new(NULL);
	g_autofree gchar *copy = g_strstrip(g_strdup(text));
	g_auto(GStrv) lines = NULL;
	gsize length = strlen(copy);
	const gchar *p = copy;
	guint i;

	if (length >= 2 && copy[0] == '"' && copy[length - 1] == '"')
	{
		copy[length - 1] = '\0';
		p = copy + 1;
	}
	while (*p != '\0')
	{
		if (g_ascii_strncasecmp(p, "<br", 3) == 0)
		{
			const gchar *end = strchr(p, '>');

			if (end != NULL && end - p <= 5)
			{
				g_string_append_c(clean, '\n');
				p = end + 1;
				continue;
			}
		}
		if (p[0] == '\\' && p[1] == 'n')
		{
			g_string_append_c(clean, '\n');
			p += 2;
		}
		else if (g_str_has_prefix(p, "#quot;") || g_str_has_prefix(p, "&quot;"))
		{
			g_string_append_c(clean, '"');
			p += 6;
		}
		else if (g_str_has_prefix(p, "&lt;") || g_str_has_prefix(p, "&gt;"))
		{
			g_string_append_c(clean, p[1] == 'l' ? '<' : '>');
			p += 4;
		}
		else if (g_str_has_prefix(p, "&amp;"))
		{
			g_string_append_c(clean, '&');
			p += 5;
		}
		else
		{
			const gchar *next = g_utf8_next_char(p);

			if (*p == '\t')
				g_string_append_c(clean, ' ');
			else if (!g_ascii_iscntrl(*p) || *p == '\n')
				g_string_append_len(clean, p, next - p);
			p = next;
		}
	}
	lines = g_strsplit(clean->str, "\n", -1);
	for (i = 0; lines[i] != NULL; i++)
	{
		g_strstrip(lines[i]);
		if (ai_style_text_width(lines[i]) > MAX_LABEL_COLUMNS)
			return NULL;
	}
	if (i > MAX_LABEL_LINES)
		return NULL;
	return g_steal_pointer(&lines);
}

static guint
lines_width(gchar **lines)
{
	guint width = 0;
	guint i;

	for (i = 0; lines != NULL && lines[i] != NULL; i++)
		width = MAX(width, ai_style_text_width(lines[i]));
	return width;
}

/* ================================================================
 * Flowchart: what it says
 * ================================================================ */

typedef enum
{
	SHAPE_BOX = 0,
	SHAPE_ROUND,
	SHAPE_DIAMOND,
	SHAPE_DOUBLE,
	PLACE_LABEL,
	PLACE_STOP
} Shape;

typedef struct
{
	gchar  *id;
	gchar **lines;
	Shape   shape;
	gint    rank;
	gint    state;       /* while looking for cycles */
	guint   order;
	gdouble weight;
	gint    main_at;
	gint    main_size;
	gint    cross_at;
	gint    cross_size;
	gboolean marked_out; /* has a line that starts with a mark */
	gboolean plain_out;  /* and one that does not */
	gint     ports;      /* how many places lines come in at */
} Node;

typedef struct
{
	guint   from;
	guint   to;
	gchar **label;
	gunichar start_mark; /* 0, '<', 'o' or 'x' */
	gunichar end_mark;   /* 0, '>', 'o' or 'x' */
	guint8  style;
	gint    track;
	gint    port_from;
	gint    port_to;
	gint    group;       /* lines that come in together; see group_edges() */
} Edge;

typedef struct
{
	GPtrArray  *nodes;
	GArray     *edges;
	GHashTable *by_id;
	gchar       direction;   /* 'D', 'U', 'R', 'L' */
} Chart;

static void
node_free(gpointer data)
{
	Node *node = data;

	g_free(node->id);
	g_strfreev(node->lines);
	g_free(node);
}

static void
edge_clear(gpointer data)
{
	Edge *edge = data;

	g_clear_pointer(&edge->label, g_strfreev);
}

static void
chart_free(Chart *chart)
{
	g_ptr_array_unref(chart->nodes);
	g_array_unref(chart->edges);
	g_hash_table_unref(chart->by_id);
	g_free(chart);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(Chart, chart_free)

static Node *
chart_node(Chart *chart, guint index)
{
	return g_ptr_array_index(chart->nodes, index);
}

static guint
chart_add_node(Chart *chart, const gchar *id, gchar **lines, Shape shape)
{
	Node *node = g_new0(Node, 1);

	node->id = g_strdup(id);
	node->lines = lines;
	node->shape = shape;
	g_ptr_array_add(chart->nodes, node);
	if (id != NULL)
		g_hash_table_insert(chart->by_id, node->id, GUINT_TO_POINTER(chart->nodes->len));
	return chart->nodes->len - 1;
}

static void
skip_blank(const gchar **p)
{
	while (**p == ' ' || **p == '\t')
		(*p)++;
}

/* One node: an id and, the first time at least, its shape and text. */
static gboolean
parse_node(Chart *chart, const gchar **p, guint *out_index)
{
	static const struct
	{
		const gchar *open;
		const gchar *close;
		Shape        shape;
	} SHAPES[] = {
		{ "(((", ")))", SHAPE_ROUND }, { "((", "))", SHAPE_ROUND }, { "([", "])", SHAPE_ROUND },
		{ "[[", "]]", SHAPE_DOUBLE }, { "[(", ")]", SHAPE_DOUBLE }, { "{{", "}}", SHAPE_DIAMOND },
		{ "[/", "/]", SHAPE_BOX }, { "[/", "\\]", SHAPE_BOX }, { "[\\", "\\]", SHAPE_BOX },
		{ "[\\", "/]", SHAPE_BOX }, { "(", ")", SHAPE_ROUND }, { "[", "]", SHAPE_BOX },
		{ "{", "}", SHAPE_DIAMOND }, { ">", "]", SHAPE_BOX }
	};
	const gchar *start;
	g_autofree gchar *id = NULL;
	gpointer known;
	guint i;

	skip_blank(p);
	start = *p;
	while (**p != '\0')
	{
		gunichar c = g_utf8_get_char(*p);

		if (!g_unichar_isalnum(c) && c != '_' &&
		    !(c == '-' && *p > start && (g_ascii_isalnum((*p)[1]) || (*p)[1] == '_') &&
		      (*p)[-1] != '-'))
			break;
		*p = g_utf8_next_char(*p);
	}
	if (*p == start)
		return FALSE;
	id = g_strndup(start, (gsize)(*p - start));
	if (g_str_equal(id, "subgraph") || g_str_equal(id, "end") || g_str_equal(id, "direction"))
		return FALSE;
	known = g_hash_table_lookup(chart->by_id, id);
	*out_index = known != NULL ? GPOINTER_TO_UINT(known) - 1 : chart_add_node(chart, id, NULL, SHAPE_BOX);
	if (chart->nodes->len > MAX_NODES)
		return FALSE;
	for (i = 0; i < G_N_ELEMENTS(SHAPES); i++)
	{
		const gchar *body;
		const gchar *close = NULL;
		gchar **lines;
		g_autofree gchar *text = NULL;
		Node *node;

		if (!g_str_has_prefix(*p, SHAPES[i].open))
			continue;
		body = *p + strlen(SHAPES[i].open);
		if (*body == '"')
		{
			const gchar *quote = strchr(body + 1, '"');

			if (quote != NULL && g_str_has_prefix(quote + 1, SHAPES[i].close))
				close = quote + 1;
		}
		else
			close = strstr(body, SHAPES[i].close);
		if (close == NULL)
			continue;
		text = g_strndup(body, (gsize)(close - body));
		lines = label_lines(text);
		if (lines == NULL)
			return FALSE;
		node = chart_node(chart, *out_index);
		g_strfreev(node->lines);
		node->lines = lines;
		node->shape = SHAPES[i].shape;
		*p = close + strlen(SHAPES[i].close);
		break;
	}
	if (i == G_N_ELEMENTS(SHAPES) && **p != '\0' && strchr("[({@", **p) != NULL)
		return FALSE;
	if (g_str_has_prefix(*p, ":::"))
	{
		*p += 3;
		while (g_ascii_isalnum(**p) || **p == '_' || **p == '-')
		{
			if (**p == '-' && (*p)[1] == '-')
				break;
			(*p)++;
		}
	}
	return TRUE;
}

static gboolean
parse_group(Chart *chart, const gchar **p, GArray *out)
{
	g_array_set_size(out, 0);
	do
	{
		guint index = 0;

		if (**p == '&')
			(*p)++;
		if (!parse_node(chart, p, &index))
			return FALSE;
		g_array_append_val(out, index);
		skip_blank(p);
	} while (**p == '&');
	return TRUE;
}

/*
 * The line between two nodes. Three spellings of each kind: plain
 * (`-->`), with the text inside (`-- yes -->`), and with it after
 * (`-->|yes|`).
 */
static gboolean
parse_link(const gchar **p, Edge *edge)
{
	const gchar *s = *p;
	g_autofree gchar *text = NULL;
	gchar stroke;
	guint run = 0;

	if (*s == '<' || ((*s == 'o' || *s == 'x') && (s[1] == '-' || s[1] == '=')))
		edge->start_mark = (gunichar)*s++;
	stroke = *s;
	if (stroke != '-' && stroke != '=')
		return FALSE;
	if (s[0] == '-' && s[1] == '.')
	{
		edge->style = LINE_DOTTED;
		s += 2;
		while (*s == '.')
			s++;
		if (*s != '-')
		{
			const gchar *close = strstr(s, ".-");

			if (close == NULL)
				return FALSE;
			text = g_strndup(s, (gsize)(close - s));
			s = close + 1;
		}
		while (*s == '-')
			s++;
	}
	else
	{
		gchar twice[3];

		twice[0] = stroke;
		twice[1] = stroke;
		twice[2] = '\0';
		edge->style = stroke == '=' ? LINE_THICK : 0;
		while (s[run] == stroke)
			run++;
		if (run < 2)
			return FALSE;
		s += run;
		if (run == 2 && *s != '>' && !((*s == 'o' || *s == 'x') && (s[1] == ' ' || s[1] == '|')))
		{
			const gchar *close = strstr(s, twice);

			if (close == NULL)
				return FALSE;
			text = g_strndup(s, (gsize)(close - s));
			s = close;
			while (*s == stroke)
				s++;
		}
	}
	if (*s == '>' || ((*s == 'o' || *s == 'x') && (s[1] == ' ' || s[1] == '|' || s[1] == '\0')))
		edge->end_mark = (gunichar)*s++;
	skip_blank(&s);
	if (*s == '|')
	{
		const gchar *close = strchr(s + 1, '|');

		if (close == NULL || text != NULL)
			return FALSE;
		text = g_strndup(s + 1, (gsize)(close - s - 1));
		s = close + 1;
	}
	if (text != NULL && g_strstrip(text)[0] != '\0')
	{
		edge->label = label_lines(text);
		if (edge->label == NULL)
			return FALSE;
	}
	*p = s;
	return TRUE;
}

static gboolean
parse_statement(Chart *chart, const gchar *line)
{
	g_autoptr(GArray) from = g_array_new(FALSE, FALSE, sizeof(guint));
	g_autoptr(GArray) to = g_array_new(FALSE, FALSE, sizeof(guint));
	const gchar *p = line;

	if (!parse_group(chart, &p, from))
		return FALSE;
	skip_blank(&p);
	while (*p != '\0')
	{
		Edge edge = { 0 };
		g_auto(GStrv) label = NULL;
		guint i;
		guint j;

		if (!parse_link(&p, &edge))
		{
			edge_clear(&edge);
			return FALSE;
		}
		label = edge.label;
		if (!parse_group(chart, &p, to))
			return FALSE;
		for (i = 0; i < from->len; i++)
			for (j = 0; j < to->len; j++)
			{
				Edge copy = edge;

				copy.from = g_array_index(from, guint, i);
				copy.to = g_array_index(to, guint, j);
				copy.label = g_strdupv(label);
				/* A line from a node to itself has nowhere to go here. */
				if (copy.from == copy.to || chart->edges->len >= MAX_EDGES)
				{
					edge_clear(&copy);
					return FALSE;
				}
				g_array_append_val(chart->edges, copy);
			}
		{
			GArray *swap = from;

			from = to;
			to = swap;
		}
		skip_blank(&p);
	}
	return TRUE;
}

static Chart *
parse_chart(gchar **lines, guint at, const gchar *direction)
{
	static const gchar * const STYLING[] = { "classDef ", "class ", "style ", "linkStyle ", "click ", "accTitle", "accDescr", NULL };
	g_autoptr(Chart) chart = g_new0(Chart, 1);
	guint i;

	chart->nodes = g_ptr_array_new_with_free_func(node_free);
	chart->edges = g_array_new(FALSE, TRUE, sizeof(Edge));
	g_array_set_clear_func(chart->edges, edge_clear);
	chart->by_id = g_hash_table_new(g_str_hash, g_str_equal);
	if (direction[0] == '\0' || g_str_equal(direction, "TD") || g_str_equal(direction, "TB"))
		chart->direction = 'D';
	else if (g_str_equal(direction, "BT"))
		chart->direction = 'U';
	else if (g_str_equal(direction, "LR"))
		chart->direction = 'R';
	else if (g_str_equal(direction, "RL"))
		chart->direction = 'L';
	else
		return NULL;
	for (i = at; lines[i] != NULL; i++)
	{
		gchar *line = lines[i];
		gsize length;
		guint k;

		if (line[0] == '\0')
			continue;
		length = strlen(line);
		if (line[length - 1] == ';')
			line[length - 1] = '\0';
		for (k = 0; STYLING[k] != NULL; k++)
			if (g_str_has_prefix(line, STYLING[k]))
				break;
		if (STYLING[k] == NULL && !parse_statement(chart, g_strstrip(line)))
			return NULL;
	}
	if (chart->nodes->len == 0)
		return NULL;
	for (i = 0; i < chart->nodes->len; i++)
	{
		Node *node = chart_node(chart, i);

		if (node->lines == NULL)
			node->lines = g_strsplit(node->id, "\n", 1);
	}
	return g_steal_pointer(&chart);
}

/* ================================================================
 * Flowchart: where it goes
 * ================================================================ */

/* Turn the edges that close a cycle round. @state: 0 new, 1 open, 2 done. */
static void
break_cycles(Chart *chart, guint index)
{
	Node *node = chart_node(chart, index);
	guint i;

	node->state = 1;
	for (i = 0; i < chart->edges->len; i++)
	{
		Edge *edge = &g_array_index(chart->edges, Edge, i);

		if (edge->from != index)
			continue;
		if (chart_node(chart, edge->to)->state == 1)
		{
			gunichar mark = edge->start_mark;

			edge->from = edge->to;
			edge->to = index;
			edge->start_mark = edge->end_mark;
			edge->end_mark = mark;
		}
		else if (chart_node(chart, edge->to)->state == 0)
			break_cycles(chart, edge->to);
	}
	node->state = 2;
}

static void
rank_nodes(Chart *chart)
{
	gboolean moved = TRUE;
	guint round;
	guint i;

	for (i = 0; i < chart->nodes->len; i++)
		if (chart_node(chart, i)->state == 0)
			break_cycles(chart, i);
	for (round = 0; moved && round <= 2 * chart->nodes->len; round++)
	{
		moved = FALSE;
		for (i = 0; i < chart->edges->len; i++)
		{
			Edge *edge = &g_array_index(chart->edges, Edge, i);
			gint least = chart_node(chart, edge->from)->rank + (edge->label != NULL ? 2 : 1);

			if (chart_node(chart, edge->to)->rank < least)
			{
				chart_node(chart, edge->to)->rank = least;
				moved = TRUE;
			}
		}
	}
}

/* Give every edge a stop in each rank it passes, the label being one. */
static gboolean
split_edges(Chart *chart)
{
	g_autoptr(GArray) whole = g_steal_pointer(&chart->edges);
	guint i;

	chart->edges = g_array_new(FALSE, TRUE, sizeof(Edge));
	g_array_set_clear_func(chart->edges, edge_clear);
	for (i = 0; i < whole->len; i++)
	{
		Edge *edge = &g_array_index(whole, Edge, i);
		gint first = chart_node(chart, edge->from)->rank;
		gint last = chart_node(chart, edge->to)->rank;
		gint middle = (first + last) / 2;
		guint from = edge->from;
		gint rank;

		for (rank = first + 1; rank <= last; rank++)
		{
			Edge part = { 0 };

			part.from = from;
			part.style = edge->style;
			if (rank == last)
			{
				part.to = edge->to;
				part.end_mark = edge->end_mark;
			}
			else
			{
				gboolean label = edge->label != NULL && rank == middle;

				part.to = chart_add_node(chart, NULL,
					label ? g_steal_pointer(&edge->label) : NULL,
					label ? PLACE_LABEL : PLACE_STOP);
				chart_node(chart, part.to)->rank = rank;
			}
			if (rank == first + 1)
				part.start_mark = edge->start_mark;
			from = part.to;
			g_array_append_val(chart->edges, part);
			if (chart->nodes->len > MAX_PLACED)
				return FALSE;
		}
	}
	return TRUE;
}

static gint
compare_weight(gconstpointer a, gconstpointer b)
{
	const Node *left = *(Node * const *)a;
	const Node *right = *(Node * const *)b;

	if (left->weight < right->weight)
		return -1;
	if (left->weight > right->weight)
		return 1;
	return left->order < right->order ? -1 : left->order > right->order;
}

static gint
node_center(const Node *node)
{
	return node->cross_at + node->cross_size / 2;
}

/* The mean of what a node is joined to in the rank before or after it. */
static gboolean
neighbour_mean(Chart *chart, Node *node, gboolean before, gboolean order, gdouble *out)
{
	gdouble sum = 0.0;
	guint count = 0;
	guint i;

	for (i = 0; i < chart->edges->len; i++)
	{
		Edge *edge = &g_array_index(chart->edges, Edge, i);
		Node *other;

		if (chart_node(chart, before ? edge->to : edge->from) != node)
			continue;
		other = chart_node(chart, before ? edge->from : edge->to);
		sum += order ? (gdouble)other->order : (gdouble)node_center(other);
		count++;
	}
	if (count == 0)
		return FALSE;
	*out = sum / count;
	return TRUE;
}

/*
 * Put one rank's nodes as near to where they want to be as their order and
 * sizes allow: nodes that would overlap are pooled and share the mean of
 * their wishes.
 */
static void
place_rank(Chart *chart, GPtrArray *rank, gint gap, gboolean before)
{
	g_autofree gdouble *value = g_new0(gdouble, rank->len + 1);
	g_autofree guint *count = g_new0(guint, rank->len + 1);
	gint offset = 0;
	guint pools = 0;
	guint at = 0;
	guint i;
	guint j;

	for (i = 0; i < rank->len; i++)
	{
		Node *node = g_ptr_array_index(rank, i);
		gdouble wish = node_center(node);

		neighbour_mean(chart, node, before, FALSE, &wish);
		value[pools] = wish - node->cross_size / 2 - offset;
		count[pools] = 1;
		pools++;
		while (pools > 1 && value[pools - 2] > value[pools - 1])
		{
			value[pools - 2] = (value[pools - 2] * count[pools - 2] + value[pools - 1] * count[pools - 1]) /
				(count[pools - 2] + count[pools - 1]);
			count[pools - 2] += count[pools - 1];
			pools--;
		}
		offset += node->cross_size + gap;
	}
	offset = 0;
	for (i = 0; i < pools; i++)
	{
		gint start = value[i] < 0 ? -(gint)(0.5 - value[i]) : (gint)(value[i] + 0.5);

		for (j = 0; j < count[i]; j++)
		{
			Node *node = g_ptr_array_index(rank, at++);

			node->cross_at = start + offset;
			offset += node->cross_size + gap;
		}
	}
}

/* Do two edges leave their node at the same place? */
static gboolean
same_exit(const Edge *a, const Edge *b)
{
	return a->from == b->from && (a->start_mark != 0) == (b->start_mark != 0);
}

/*
 * Which lines may come into a node together.
 *
 * Lines that go nowhere else may: whichever of them is followed, it ends
 * here. A line that forked on the way may not, or the others would seem to
 * lead to its other end too; it gets a way in of its own. So does a line
 * without a mark, which would seem to have its neighbour's.
 */
static void
group_edges(Chart *chart)
{
	guint i;
	guint j;

	for (i = 0; i < chart->edges->len; i++)
	{
		Edge *edge = &g_array_index(chart->edges, Edge, i);
		gint group = edge->end_mark != 0 ? -1 : -2;
		gboolean known = FALSE;

		for (j = 0; j < chart->edges->len; j++)
			if (j != i && same_exit(edge, &g_array_index(chart->edges, Edge, j)))
				group = (gint)edge->from * 2 + (edge->start_mark != 0);
		edge->group = group;
		for (j = 0; j < i && !known; j++)
		{
			Edge *other = &g_array_index(chart->edges, Edge, j);

			known = other->to == edge->to && other->group == group;
		}
		if (!known)
			chart_node(chart, edge->to)->ports++;
	}
}

/* The furthest way in from the middle of a node, in steps. */
static gint
last_port(gint ports)
{
	return MAX(ports - 1, 0) - MAX(ports - 1, 0) / 2;
}

/* Where each line comes in, in the order of where they come from. */
static void
place_ports(Chart *chart, gint step)
{
	guint i;
	guint j;

	for (i = 0; i < chart->edges->len; i++)
	{
		Edge *edge = &g_array_index(chart->edges, Edge, i);
		Node *to = chart_node(chart, edge->to);
		gint before = 0;
		gdouble mine = 0.0;
		guint count = 0;
		guint k;

		for (j = 0; j < chart->edges->len; j++)
		{
			Edge *other = &g_array_index(chart->edges, Edge, j);

			if (other->to != edge->to || other->group != edge->group)
				continue;
			mine += node_center(chart_node(chart, other->from));
			count++;
		}
		mine /= count;
		for (j = 0; j < chart->edges->len; j++)
		{
			Edge *other = &g_array_index(chart->edges, Edge, j);
			gdouble place = 0.0;
			gboolean first = TRUE;

			if (other->to != edge->to || other->group == edge->group)
				continue;
			count = 0;
			for (k = 0; k < chart->edges->len; k++)
			{
				Edge *same = &g_array_index(chart->edges, Edge, k);

				if (same->to != edge->to || same->group != other->group)
					continue;
				if (k < j)
					first = FALSE;
				place += node_center(chart_node(chart, same->from));
				count++;
			}
			if (!first)
				continue;
			place /= count;
			if (place < mine || (place <= mine && other->group < edge->group))
				before++;
		}
		edge->port_to = node_center(to) + step * (before - (to->ports - 1) / 2);
	}
}

/* The group of edges that leave one port, and so share one track. */
typedef struct
{
	gint     port;
	gint     low;
	gint     high;
	gint     track;
	gint     target;     /* the one port it goes to, or -1 for several */
	gboolean straight;
} Bundle;

static Bundle *
find_bundle(GArray *bundles, gint port)
{
	guint i;

	for (i = 0; i < bundles->len; i++)
		if (g_array_index(bundles, Bundle, i).port == port)
			return &g_array_index(bundles, Bundle, i);
	return NULL;
}

/*
 * Give each bundle between @rank and the next a track of its own, so no
 * line runs along another. Returns the number of tracks, or -1 when there
 * is no order in which that works.
 */
static gint
assign_tracks(Chart *chart, gint rank)
{
	g_autoptr(GArray) bundles = g_array_new(FALSE, TRUE, sizeof(Bundle));
	gint tracks = 0;
	guint left = 0;
	guint i;
	guint j;

	for (i = 0; i < chart->edges->len; i++)
	{
		Edge *edge = &g_array_index(chart->edges, Edge, i);
		Bundle *bundle;

		if (chart_node(chart, edge->from)->rank != rank)
			continue;
		bundle = find_bundle(bundles, edge->port_from);
		if (bundle == NULL)
		{
			Bundle fresh;

			fresh.port = fresh.low = fresh.high = edge->port_from;
			fresh.track = 0;
			fresh.target = edge->port_to;
			fresh.straight = TRUE;
			g_array_append_val(bundles, fresh);
			bundle = &g_array_index(bundles, Bundle, bundles->len - 1);
		}
		if (bundle->target != edge->port_to)
			bundle->target = -1;
		bundle->low = MIN(bundle->low, edge->port_to);
		bundle->high = MAX(bundle->high, edge->port_to);
		if (edge->port_to != edge->port_from)
			bundle->straight = FALSE;
	}
	for (i = 0; i < bundles->len; i++)
		if (!g_array_index(bundles, Bundle, i).straight)
			left++;
	while (left > 0)
	{
		gboolean placed = FALSE;

		for (i = 0; i < bundles->len; i++)
		{
			Bundle *bundle = &g_array_index(bundles, Bundle, i);
			gint track = 1;
			gboolean wait = FALSE;

			if (bundle->straight || bundle->track != 0)
				continue;
			/* What starts where one of these lines ends has to have
			 * turned off before it gets there. */
			for (j = 0; j < chart->edges->len && !wait; j++)
			{
				Edge *edge = &g_array_index(chart->edges, Edge, j);
				Bundle *other;
				guint k;
				gboolean joined = FALSE;

				if (chart_node(chart, edge->from)->rank != rank || edge->port_from != bundle->port)
					continue;
				other = find_bundle(bundles, edge->port_to);
				if (other == NULL || other == bundle)
					continue;
				/* Unless it goes straight to the same node, and the two
				 * are meant to meet. */
				for (k = 0; k < chart->edges->len; k++)
				{
					Edge *same = &g_array_index(chart->edges, Edge, k);

					if (chart_node(chart, same->from)->rank == rank && same->port_from == other->port &&
					    same->port_to == edge->port_to)
						joined = TRUE;
				}
				if (joined)
					continue;
				if (other->straight)
					return -1;
				if (other->track == 0)
					wait = TRUE;
				else
					track = MAX(track, other->track + 1);
			}
			if (wait)
				continue;
			for (j = 0; j < bundles->len; j++)
			{
				Bundle *other = &g_array_index(bundles, Bundle, j);

				/* Two that go to the same place may meet on the way. */
				if (other->track == track && (other->target < 0 || other->target != bundle->target) &&
				    other->low <= bundle->high + 1 && other->high + 1 >= bundle->low)
				{
					track++;
					j = G_MAXUINT;   /* look at all of them again */
				}
			}
			bundle->track = track;
			tracks = MAX(tracks, track);
			placed = TRUE;
			left--;
		}
		if (!placed)
			return -1;
	}
	for (i = 0; i < chart->edges->len; i++)
	{
		Edge *edge = &g_array_index(chart->edges, Edge, i);

		if (chart_node(chart, edge->from)->rank == rank)
			edge->track = find_bundle(bundles, edge->port_from)->track;
	}
	return tracks;
}

typedef struct
{
	Canvas  *canvas;
	gboolean sideways;      /* the chart flows along a row */
	gboolean reversed;
	gint     main_total;
} Plot;

/* One cell of a line. Directions are given for a chart that flows down. */
static void
plot_line(Plot *plot, gint along, gint across, guint directions, guint8 style)
{
	guint turned = 0;

	if (plot->reversed)
	{
		along = plot->main_total - 1 - along;
		turned = directions & (LINE_LEFT | LINE_RIGHT);
		if (directions & LINE_UP) turned |= LINE_DOWN;
		if (directions & LINE_DOWN) turned |= LINE_UP;
		directions = turned;
	}
	if (!plot->sideways)
	{
		canvas_line(plot->canvas, across, along, directions | style);
		return;
	}
	turned = 0;
	if (directions & LINE_UP) turned |= LINE_LEFT;
	if (directions & LINE_DOWN) turned |= LINE_RIGHT;
	if (directions & LINE_LEFT) turned |= LINE_UP;
	if (directions & LINE_RIGHT) turned |= LINE_DOWN;
	canvas_line(plot->canvas, along, across, turned | style);
}

/* The mark at an end of a line; @forward when it points with the flow. */
static void
plot_mark(Plot *plot, gint along, gint across, gunichar mark, gboolean forward)
{
	gunichar ch;

	if (mark == 'o')
		ch = 0x25cb;
	else if (mark == 'x')
		ch = 0x00d7;
	else if (plot->sideways)
		ch = forward != plot->reversed ? 0x25b6 : 0x25c0;
	else
		ch = forward != plot->reversed ? 0x25bc : 0x25b2;
	if (plot->reversed)
		along = plot->main_total - 1 - along;
	canvas_put(plot->canvas, plot->sideways ? along : across, plot->sideways ? across : along, ch, AI_STYLE_RULE);
}

static void
plot_node(Plot *plot, Node *node)
{
	static const gunichar CORNERS[4][6] = {
		{ 0x250c, 0x2510, 0x2514, 0x2518, 0x2500, 0x2502 },
		{ 0x256d, 0x256e, 0x2570, 0x256f, 0x2500, 0x2502 },
		{ 0x2571, 0x2572, 0x2572, 0x2571, 0x2500, 0x2502 },
		{ 0x2554, 0x2557, 0x255a, 0x255d, 0x2550, 0x2551 }
	};
	const gunichar *corner = node->shape <= SHAPE_DOUBLE ? CORNERS[node->shape] : CORNERS[0];
	gint along = plot->reversed ? plot->main_total - node->main_at - node->main_size : node->main_at;
	gint x = plot->sideways ? along : node->cross_at;
	gint y = plot->sideways ? node->cross_at : along;
	gint width = plot->sideways ? node->main_size : node->cross_size;
	gint height = plot->sideways ? node->cross_size : node->main_size;
	gint count = (gint)g_strv_length(node->lines);
	gint top = y + (height - count) / 2;
	gint i;

	if (node->shape != PLACE_LABEL)
	{
		for (i = 1; i < width - 1; i++)
		{
			canvas_put(plot->canvas, x + i, y, corner[4], AI_STYLE_RULE);
			canvas_put(plot->canvas, x + i, y + height - 1, corner[4], AI_STYLE_RULE);
		}
		for (i = 1; i < height - 1; i++)
		{
			canvas_put(plot->canvas, x, y + i, corner[5], AI_STYLE_RULE);
			canvas_put(plot->canvas, x + width - 1, y + i, corner[5], AI_STYLE_RULE);
		}
		canvas_put(plot->canvas, x, y, corner[0], AI_STYLE_RULE);
		canvas_put(plot->canvas, x + width - 1, y, corner[1], AI_STYLE_RULE);
		canvas_put(plot->canvas, x, y + height - 1, corner[2], AI_STYLE_RULE);
		canvas_put(plot->canvas, x + width - 1, y + height - 1, corner[3], AI_STYLE_RULE);
	}
	for (i = 0; i < count; i++)
	{
		gint length = (gint)ai_style_text_width(node->lines[i]);
		gint indent = (width - length) / 2;

		if (node->shape == PLACE_LABEL)
		{
			/* Blank the line the words sit on, one cell either side. */
			if (indent > 0)
				canvas_put(plot->canvas, x + indent - 1, top + i, ' ', AI_STYLE_DIM);
			if (indent + length < width)
				canvas_put(plot->canvas, x + indent + length, top + i, ' ', AI_STYLE_DIM);
		}
		canvas_text(plot->canvas, x + indent, top + i, node->lines[i],
		            node->shape == PLACE_LABEL ? AI_STYLE_DIM : AI_STYLE_GRID);
	}
}

static void
plot_edge(Plot *plot, Edge *edge, gint begin, gint end, gint gap_start)
{
	gint turn = edge->track > 0 && edge->port_from != edge->port_to ? gap_start + edge->track : -1;
	gint low = MIN(edge->port_from, edge->port_to);
	gint high = MAX(edge->port_from, edge->port_to);
	gint i;

	for (i = begin; i < end; i++)
	{
		if (turn < 0)
			plot_line(plot, i, edge->port_from, LINE_UP | LINE_DOWN, edge->style);
		else if (i < turn)
			plot_line(plot, i, edge->port_from, LINE_UP | LINE_DOWN, edge->style);
		else if (i > turn)
			plot_line(plot, i, edge->port_to, LINE_UP | LINE_DOWN, edge->style);
	}
	if (turn < 0)
		return;
	plot_line(plot, turn, edge->port_from,
	          LINE_UP | (edge->port_to > edge->port_from ? LINE_RIGHT : LINE_LEFT), edge->style);
	plot_line(plot, turn, edge->port_to,
	          LINE_DOWN | (edge->port_to > edge->port_from ? LINE_LEFT : LINE_RIGHT), edge->style);
	for (i = low + 1; i < high; i++)
		plot_line(plot, turn, i, LINE_LEFT | LINE_RIGHT, edge->style);
}

/* Lay a parsed chart out. Changes @chart; it is good for one drawing. */
static AiRenderedText *
draw_chart(Chart *chart, guint width)
{
	g_autoptr(GPtrArray) ranks = g_ptr_array_new_with_free_func((GDestroyNotify)g_ptr_array_unref);
	g_autoptr(GArray) starts = g_array_new(FALSE, TRUE, sizeof(gint));
	g_autoptr(GArray) ends = g_array_new(FALSE, TRUE, sizeof(gint));
	g_autoptr(Canvas) canvas = NULL;
	gboolean sideways = chart->direction == 'R' || chart->direction == 'L';
	gint gap = sideways ? 1 : 3;
	gint step = sideways ? 1 : 2;
	gint n_ranks = 0;
	gint at = 0;
	gint low = G_MAXINT;
	gint high = 0;
	Plot plot;
	guint i;
	guint j;
	gint r;

	rank_nodes(chart);
	if (!split_edges(chart))
		return NULL;

	group_edges(chart);
	for (i = 0; i < chart->edges->len; i++)
	{
		Edge *edge = &g_array_index(chart->edges, Edge, i);

		if (edge->start_mark != 0)
			chart_node(chart, edge->from)->marked_out = TRUE;
		else
			chart_node(chart, edge->from)->plain_out = TRUE;
	}
	for (i = 0; i < chart->nodes->len; i++)
	{
		Node *node = chart_node(chart, i);
		gint text = (gint)lines_width(node->lines);
		gint rows = node->lines != NULL ? (gint)g_strv_length(node->lines) : 1;
		gint columns = node->shape == PLACE_STOP ? 1 : text + (node->shape == PLACE_LABEL ? 2 : 4);

		if (node->shape < PLACE_LABEL)
		{
			gint reach = MAX(last_port(node->ports), node->marked_out && node->plain_out ? 1 : 0);

			rows += 2;
			if (sideways)
				rows = MAX(rows, 2 * reach + 3);
			else
				columns = MAX(columns, 4 * reach + 3);
		}
		node->main_size = sideways ? columns : rows;
		node->cross_size = sideways ? rows : columns;
		n_ranks = MAX(n_ranks, node->rank + 1);
	}

	/* The order in each rank, then the place of each node in it. */
	for (r = 0; r < n_ranks; r++)
		g_ptr_array_add(ranks, g_ptr_array_new());
	for (i = 0; i < chart->nodes->len; i++)
	{
		GPtrArray *rank = g_ptr_array_index(ranks, chart_node(chart, i)->rank);

		chart_node(chart, i)->order = rank->len;
		g_ptr_array_add(rank, chart_node(chart, i));
	}
	for (i = 0; i < 6; i++)
	{
		gboolean before = i % 2 == 0;

		for (r = 1; r < n_ranks; r++)
		{
			GPtrArray *rank = g_ptr_array_index(ranks, before ? r : n_ranks - 1 - r);

			for (j = 0; j < rank->len; j++)
			{
				Node *node = g_ptr_array_index(rank, j);

				node->weight = node->order;
				neighbour_mean(chart, node, before, TRUE, &node->weight);
			}
			g_ptr_array_sort(rank, compare_weight);
			for (j = 0; j < rank->len; j++)
				((Node *)g_ptr_array_index(rank, j))->order = j;
		}
	}
	for (i = 0; i < 8; i++)
	{
		gboolean before = i % 2 == 0;

		for (r = 0; r < n_ranks; r++)
			place_rank(chart, g_ptr_array_index(ranks, before ? r : n_ranks - 1 - r), gap, before);
	}
	for (i = 0; i < chart->nodes->len; i++)
		low = MIN(low, chart_node(chart, i)->cross_at);
	for (i = 0; i < chart->nodes->len; i++)
	{
		Node *node = chart_node(chart, i);

		node->cross_at -= low;
		high = MAX(high, node->cross_at + node->cross_size);
	}
	for (i = 0; i < chart->edges->len; i++)
	{
		Edge *edge = &g_array_index(chart->edges, Edge, i);
		Node *from = chart_node(chart, edge->from);

		edge->port_from = node_center(from);
		if (edge->start_mark != 0 && from->plain_out)
			edge->port_from += step;
	}
	place_ports(chart, step);

	/* Along the flow: each rank as deep as its deepest node, and between
	 * two of them a stub, the tracks, and the mark. */
	for (r = 0; r < n_ranks; r++)
	{
		GPtrArray *rank = g_ptr_array_index(ranks, r);
		gint deepest = 1;
		gint tracks;
		gint end;

		for (j = 0; j < rank->len; j++)
		{
			Node *node = g_ptr_array_index(rank, j);

			node->main_at = at;
			deepest = MAX(deepest, node->main_size);
		}
		end = at + deepest;
		g_array_append_val(starts, at);
		g_array_append_val(ends, end);
		tracks = assign_tracks(chart, r);
		if (tracks < 0)
			return NULL;
		at = r + 1 < n_ranks ? end + tracks + (sideways ? 3 : 2) : end;
		if (at > MAX_ROWS)
			return NULL;
	}
	if ((guint)(sideways ? at : high) > (width > 0 ? MIN(width, MAX_COLUMNS) : MAX_COLUMNS) || high > MAX_ROWS)
		return NULL;

	canvas = sideways ? canvas_new((guint)at, (guint)high) : canvas_new((guint)high, (guint)at);
	plot.canvas = canvas;
	plot.sideways = sideways;
	plot.reversed = chart->direction == 'U' || chart->direction == 'L';
	plot.main_total = at;
	for (i = 0; i < chart->edges->len; i++)
	{
		Edge *edge = &g_array_index(chart->edges, Edge, i);
		Node *from = chart_node(chart, edge->from);
		gint end = g_array_index(starts, gint, (guint)chart_node(chart, edge->to)->rank);
		gint gap_start = g_array_index(ends, gint, (guint)from->rank);
		gint begin = from->shape == PLACE_STOP ? from->main_at : from->main_at + from->main_size;

		plot_edge(&plot, edge, begin, end, gap_start);
		if (edge->start_mark != 0)
			plot_mark(&plot, begin, edge->port_from, edge->start_mark, FALSE);
		if (edge->end_mark != 0)
			plot_mark(&plot, end - 1, edge->port_to, edge->end_mark, TRUE);
	}
	for (i = 0; i < chart->nodes->len; i++)
		if (chart_node(chart, i)->shape != PLACE_STOP)
			plot_node(&plot, chart_node(chart, i));
	return canvas_render(canvas);
}

/* ================================================================
 * Sequence diagram
 * ================================================================ */

typedef enum
{
	STEP_MESSAGE = 0,
	STEP_NOTE,
	STEP_FRAME
} StepKind;

typedef struct
{
	StepKind  kind;
	guint     from;
	guint     to;
	gchar   **lines;
	gboolean  dotted;
	gunichar  mark;
	gint      side;      /* of a note: -1 left, 0 over, 1 right */
} Step;

typedef struct
{
	GPtrArray  *names;     /* gchar **, the lines of each title */
	GHashTable *by_id;
	GPtrArray  *steps;
} Sequence;

static void
step_free(gpointer data)
{
	Step *step = data;

	g_strfreev(step->lines);
	g_free(step);
}

static void
sequence_free(Sequence *sequence)
{
	g_ptr_array_unref(sequence->names);
	g_hash_table_unref(sequence->by_id);
	g_ptr_array_unref(sequence->steps);
	g_free(sequence);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(Sequence, sequence_free)

/* The participant called @id, in order of first mention. */
static gboolean
sequence_who(Sequence *sequence, const gchar *id, const gchar *title, guint *out)
{
	g_autofree gchar *key = g_strstrip(g_strdup(id));
	gpointer known;
	gchar **lines;

	if (key[0] == '\0')
		return FALSE;
	known = g_hash_table_lookup(sequence->by_id, key);
	if (known != NULL && title == NULL)
	{
		*out = GPOINTER_TO_UINT(known) - 1;
		return TRUE;
	}
	if (known != NULL || sequence->names->len >= MAX_PARTICIPANTS)
		return FALSE;
	lines = label_lines(title != NULL ? title : key);
	if (lines == NULL)
		return FALSE;
	g_ptr_array_add(sequence->names, lines);
	*out = sequence->names->len - 1;
	g_hash_table_insert(sequence->by_id, g_steal_pointer(&key), GUINT_TO_POINTER(*out + 1));
	return TRUE;
}

static gboolean
sequence_add(Sequence *sequence, StepKind kind, guint from, guint to, const gchar *text, Step **out)
{
	Step *step;
	gchar **lines = label_lines(text);

	if (lines == NULL || sequence->steps->len >= MAX_STEPS)
	{
		g_strfreev(lines);
		return FALSE;
	}
	step = g_new0(Step, 1);
	step->kind = kind;
	step->from = from;
	step->to = to;
	step->lines = lines;
	g_ptr_array_add(sequence->steps, step);
	if (out != NULL)
		*out = step;
	return TRUE;
}

static gboolean
parse_sequence_line(Sequence *sequence, const gchar *line)
{
	static const gchar * const SILENT[] = { "activate ", "deactivate ", "autonumber", "accTitle", "accDescr", NULL };
	static const gchar * const FRAMES[] = { "loop", "alt", "else", "opt", "par", "and", "critical", "option", "break", "end", "rect", NULL };
	static const struct
	{
		const gchar *text;
		gboolean     dotted;
		gunichar     mark;
	} ARROWS[] = {
		{ "-->>", TRUE, '>' }, { "->>", FALSE, '>' }, { "--x", TRUE, 'x' }, { "-x", FALSE, 'x' },
		{ "--)", TRUE, '>' }, { "-)", FALSE, '>' }, { "-->", TRUE, 0 }, { "->", FALSE, 0 }
	};
	g_autofree gchar *word = NULL;
	const gchar *rest = strpbrk(line, " \t");
	guint from = 0;
	guint to = 0;
	guint i;
	Step *step = NULL;

	word = rest != NULL ? g_strndup(line, (gsize)(rest - line)) : g_strdup(line);
	rest = rest != NULL ? rest : "";
	for (i = 0; SILENT[i] != NULL; i++)
		if (g_str_has_prefix(line, SILENT[i]))
			return TRUE;
	if (g_str_equal(word, "participant") || g_str_equal(word, "actor"))
	{
		const gchar *as = strstr(rest, " as ");
		g_autofree gchar *id = as != NULL ? g_strndup(rest, (gsize)(as - rest)) : g_strdup(rest);

		if (strchr(rest, '@') != NULL)
			return FALSE;
		return sequence_who(sequence, id, as != NULL ? as + 4 : g_strstrip(id), &from);
	}
	if (g_str_equal(word, "title") || g_str_equal(word, "title:"))
		return sequence_add(sequence, STEP_FRAME, 0, 0, rest, NULL);
	for (i = 0; FRAMES[i] != NULL; i++)
		if (g_str_equal(word, FRAMES[i]))
		{
			if (g_str_equal(word, "rect"))
				return sequence_add(sequence, STEP_FRAME, 0, 0, "", NULL);
			return sequence_add(sequence, STEP_FRAME, 0, 0, line, NULL);
		}
	if (g_ascii_strcasecmp(word, "note") == 0)
	{
		const gchar *colon = strchr(rest, ':');
		g_autofree gchar *who = NULL;
		const gchar *names;
		gchar *comma;
		gint side = 0;

		if (colon == NULL)
			return FALSE;
		who = g_strstrip(g_strndup(rest, (gsize)(colon - rest)));
		if (g_str_has_prefix(who, "over "))
			names = who + 5;
		else if (g_str_has_prefix(who, "left of "))
		{
			names = who + 8;
			side = -1;
		}
		else if (g_str_has_prefix(who, "right of "))
		{
			names = who + 9;
			side = 1;
		}
		else
			return FALSE;
		comma = strchr(names, ',');
		if (comma != NULL)
			*comma = '\0';
		if (!sequence_who(sequence, names, NULL, &from) ||
		    !sequence_who(sequence, comma != NULL ? comma + 1 : names, NULL, &to))
			return FALSE;
		if (!sequence_add(sequence, STEP_NOTE, MIN(from, to), MAX(from, to), colon + 1, &step))
			return FALSE;
		step->side = side;
		return TRUE;
	}
	/* The earliest arrow, and the longest of those that start there. */
	{
		const gchar *best = NULL;
		guint which = 0;

		for (i = 0; i < G_N_ELEMENTS(ARROWS); i++)
		{
			const gchar *at = strstr(line, ARROWS[i].text);

			if (at != NULL && (best == NULL || at < best))
			{
				best = at;
				which = i;
			}
		}
		if (best != NULL)
		{
			g_autofree gchar *left = g_strndup(line, (gsize)(best - line));
			const gchar *after = best + strlen(ARROWS[which].text);
			const gchar *colon = strchr(after, ':');
			g_autofree gchar *right = NULL;

			while (*after == '+' || *after == '-' || *after == ' ')
				after++;
			right = colon != NULL && colon >= after ? g_strndup(after, (gsize)(colon - after)) : g_strdup(after);
			if (!sequence_who(sequence, left, NULL, &from) || !sequence_who(sequence, right, NULL, &to) ||
			    !sequence_add(sequence, STEP_MESSAGE, from, to, colon != NULL ? colon + 1 : "", &step))
				return FALSE;
			step->dotted = ARROWS[which].dotted;
			step->mark = ARROWS[which].mark;
			return TRUE;
		}
	}
	return FALSE;
}

/* Make the columns from @from to @to at least @need apart. */
static void
widen(gint *gaps, guint from, guint to, gint need)
{
	gint have = 0;
	guint i;

	for (i = from; i < to; i++)
		have += gaps[i];
	while (have < need)
		for (i = from; i < to && have < need; i++)
		{
			gaps[i]++;
			have++;
		}
}

static AiRenderedText *
draw_sequence(Sequence *sequence, guint width)
{
	guint n = sequence->names->len;
	g_autofree gint *gaps = g_new0(gint, n + 1);
	g_autofree gint *column = g_new0(gint, n + 1);
	g_autoptr(Canvas) canvas = NULL;
	gint left = 0;
	gint right = 0;
	gint title_rows = 1;
	gint rows;
	gint total;
	gint y;
	guint i;
	guint j;

	if (n == 0)
		return NULL;
	for (i = 0; i < n; i++)
	{
		gchar **lines = g_ptr_array_index(sequence->names, i);

		title_rows = MAX(title_rows, (gint)g_strv_length(lines));
		if (i + 1 < n)
			gaps[i] = ((gint)lines_width(lines) + 4) / 2 +
				((gint)lines_width(g_ptr_array_index(sequence->names, i + 1)) + 5) / 2 + 2;
	}
	left = ((gint)lines_width(g_ptr_array_index(sequence->names, 0)) + 4) / 2;
	right = ((gint)lines_width(g_ptr_array_index(sequence->names, n - 1)) + 5) / 2;
	rows = title_rows + 2;
	for (i = 0; i < sequence->steps->len; i++)
	{
		Step *step = g_ptr_array_index(sequence->steps, i);
		gint text = (gint)lines_width(step->lines);
		gint count = (gint)g_strv_length(step->lines);

		if (step->kind == STEP_MESSAGE && step->from != step->to)
		{
			widen(gaps, MIN(step->from, step->to), MAX(step->from, step->to), text + 4);
			rows += (text > 0 ? count : 0) + 1;
		}
		else if (step->kind == STEP_MESSAGE)
		{
			/* To itself: a hook on the right, its words beside it. */
			if (step->from + 1 < n)
				widen(gaps, step->from, step->from + 1, text + 8);
			else
				right = MAX(right, text + 7);
			rows += MAX(count, 1) + 1;
		}
		else if (step->kind == STEP_NOTE)
		{
			gint box = text + 4;

			if (step->side < 0)
			{
				if (step->from > 0)
					widen(gaps, step->from - 1, step->from, box + 3);
				else
					left = MAX(left, box + 2);
			}
			else if (step->side > 0)
			{
				if (step->to + 1 < n)
					widen(gaps, step->to, step->to + 1, box + 3);
				else
					right = MAX(right, box + 2);
			}
			else if (step->from != step->to)
				widen(gaps, step->from, step->to, box - 4);
			else
			{
				if (step->from > 0)
					widen(gaps, step->from - 1, step->from, box / 2 + 3);
				else
					left = MAX(left, box / 2 + 1);
				if (step->to + 1 < n)
					widen(gaps, step->to, step->to + 1, box / 2 + 3);
				else
					right = MAX(right, box / 2 + 1);
			}
			rows += count + 2;
		}
		else
			rows += 1;
	}
	column[0] = left;
	for (i = 1; i < n; i++)
		column[i] = column[i - 1] + gaps[i - 1];
	total = column[n - 1] + right + 1;
	for (i = 0; i < sequence->steps->len; i++)
	{
		Step *step = g_ptr_array_index(sequence->steps, i);

		if (step->kind == STEP_FRAME)
			total = MAX(total, (gint)lines_width(step->lines) + 6);
	}
	rows += 1;
	if ((guint)total > (width > 0 ? MIN(width, MAX_COLUMNS) : MAX_COLUMNS) || rows > MAX_ROWS)
		return NULL;

	canvas = canvas_new((guint)total, (guint)rows);
	for (i = 0; i < n; i++)
	{
		gchar **lines = g_ptr_array_index(sequence->names, i);
		gint inner = (gint)lines_width(lines) + 2;
		gint x = column[i] - (inner + 2) / 2;
		gint k;

		for (k = 1; k <= inner; k++)
		{
			canvas_line(canvas, x + k, 0, LINE_LEFT | LINE_RIGHT);
			canvas_line(canvas, x + k, title_rows + 1, LINE_LEFT | LINE_RIGHT);
		}
		for (k = 1; k <= title_rows; k++)
		{
			canvas_line(canvas, x, k, LINE_UP | LINE_DOWN);
			canvas_line(canvas, x + inner + 1, k, LINE_UP | LINE_DOWN);
		}
		canvas_line(canvas, x, 0, LINE_DOWN | LINE_RIGHT);
		canvas_line(canvas, x + inner + 1, 0, LINE_DOWN | LINE_LEFT);
		canvas_line(canvas, x, title_rows + 1, LINE_UP | LINE_RIGHT);
		canvas_line(canvas, x + inner + 1, title_rows + 1, LINE_UP | LINE_LEFT);
		for (j = 0; lines[j] != NULL; j++)
			canvas_text(canvas, x + 1 + (inner - (gint)ai_style_text_width(lines[j])) / 2, 1 + (gint)j, lines[j], AI_STYLE_GRID);
		canvas_line(canvas, column[i], title_rows + 1, LINE_DOWN);
		for (k = title_rows + 2; k < rows; k++)
			canvas_line(canvas, column[i], k, LINE_UP | LINE_DOWN);
	}
	y = title_rows + 2;
	for (i = 0; i < sequence->steps->len; i++)
	{
		Step *step = g_ptr_array_index(sequence->steps, i);
		gint text = (gint)lines_width(step->lines);
		gint count = (gint)g_strv_length(step->lines);
		gint a = column[step->from];
		gint b = column[step->to];
		guint8 style = step->dotted ? LINE_DOTTED : 0;
		gint k;

		if (step->kind == STEP_FRAME)
		{
			for (k = 0; k < total; k++)
				canvas_put(canvas, k, y, 0x2504, AI_STYLE_RULE);
			if (text > 0)
			{
				canvas_put(canvas, 2, y, ' ', AI_STYLE_DIM);
				canvas_text(canvas, 3, y, step->lines[0], AI_STYLE_DIM);
				canvas_put(canvas, 3 + (gint)ai_style_text_width(step->lines[0]), y, ' ', AI_STYLE_DIM);
			}
			y++;
			continue;
		}
		if (step->kind == STEP_NOTE)
		{
			gint x = step->side < 0 ? a - text - 5 : step->side > 0 ? b + 2
				: (a + b) / 2 - (text + 4) / 2;
			gint outer = text + 4;

			if (step->side == 0 && step->from != step->to)
			{
				x = MIN(x, a - 2);
				outer = MAX(outer, b + 3 - x);
			}
			for (k = 1; k < outer - 1; k++)
			{
				canvas_put(canvas, x + k, y, 0x2500, AI_STYLE_RULE);
				canvas_put(canvas, x + k, y + count + 1, 0x2500, AI_STYLE_RULE);
			}
			canvas_put(canvas, x, y, 0x256d, AI_STYLE_RULE);
			canvas_put(canvas, x + outer - 1, y, 0x256e, AI_STYLE_RULE);
			canvas_put(canvas, x, y + count + 1, 0x2570, AI_STYLE_RULE);
			canvas_put(canvas, x + outer - 1, y + count + 1, 0x256f, AI_STYLE_RULE);
			for (j = 0; j < (guint)count; j++)
			{
				for (k = 1; k < outer - 1; k++)
					canvas_put(canvas, x + k, y + 1 + (gint)j, ' ', AI_STYLE_GRID);
				canvas_put(canvas, x, y + 1 + (gint)j, 0x2502, AI_STYLE_RULE);
				canvas_put(canvas, x + outer - 1, y + 1 + (gint)j, 0x2502, AI_STYLE_RULE);
				canvas_text(canvas, x + (outer - (gint)ai_style_text_width(step->lines[j])) / 2, y + 1 + (gint)j, step->lines[j], AI_STYLE_GRID);
			}
			y += count + 2;
			continue;
		}
		if (step->from == step->to)
		{
			for (j = 0; j < (guint)count; j++)
				canvas_text(canvas, a + 6, y + (gint)j, step->lines[j], AI_STYLE_GRID);
			count = MAX(count, 1);
			for (k = a + 1; k < a + 4; k++)
			{
				canvas_line(canvas, k, y, LINE_LEFT | LINE_RIGHT | style);
				canvas_line(canvas, k, y + count, LINE_LEFT | LINE_RIGHT | style);
			}
			canvas_line(canvas, a, y, LINE_RIGHT);
			canvas_line(canvas, a + 4, y, LINE_LEFT | LINE_DOWN);
			for (k = y + 1; k < y + count; k++)
				canvas_line(canvas, a + 4, k, LINE_UP | LINE_DOWN);
			canvas_line(canvas, a + 4, y + count, LINE_LEFT | LINE_UP);
			if (step->mark != 0)
				canvas_put(canvas, a + 1, y + count, step->mark == 'x' ? 0x00d7 : 0x25c0, AI_STYLE_RULE);
			y += count + 1;
			continue;
		}
		if (text > 0)
			for (j = 0; j < (guint)count; j++, y++)
			{
				gint length = (gint)ai_style_text_width(step->lines[j]);

				canvas_text(canvas, MIN(a, b) + 1 + (ABS(b - a) - 1 - length) / 2, y, step->lines[j], AI_STYLE_GRID);
			}
		for (k = MIN(a, b) + 1; k < MAX(a, b); k++)
			canvas_line(canvas, k, y, LINE_LEFT | LINE_RIGHT | style);
		canvas_line(canvas, a, y, a < b ? LINE_RIGHT : LINE_LEFT);
		if (step->mark != 0)
			canvas_put(canvas, a < b ? b - 1 : b + 1, y,
			           step->mark == 'x' ? 0x00d7 : a < b ? 0x25b6 : 0x25c0, AI_STYLE_RULE);
		else
			canvas_line(canvas, b, y, a < b ? LINE_LEFT : LINE_RIGHT);
		y++;
	}
	return canvas_render(canvas);
}

static Sequence *
parse_sequence(gchar **lines, guint at)
{
	g_autoptr(Sequence) sequence = g_new0(Sequence, 1);
	guint i;

	sequence->names = g_ptr_array_new_with_free_func((GDestroyNotify)g_strfreev);
	sequence->by_id = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	sequence->steps = g_ptr_array_new_with_free_func(step_free);
	for (i = at; lines[i] != NULL; i++)
		if (lines[i][0] != '\0' && !parse_sequence_line(sequence, lines[i]))
			return NULL;
	return g_steal_pointer(&sequence);
}

/**
 * ai_markup_mermaid_render:
 * @source: Mermaid source, without the fence round it
 * @width: the columns there are, or 0 for as many as it takes
 *
 * Draws a diagram with box-drawing characters.
 *
 * Flowcharts (`graph` and `flowchart`, any direction, the usual shapes and
 * lines, labels, `A --> B & C`) and sequence diagrams (participants,
 * messages, notes, and loops and alternatives as a line across). One that
 * flows sideways and does not fit in @width is drawn downwards instead.
 *
 * %NULL for anything else, and for a drawing that would not fit or would
 * have one line running over another: a diagram that is nearly right is
 * worse than its source. The size of what is accepted is bounded, and no
 * other program is involved.
 *
 * Returns: (transfer full) (nullable): the drawing
 */
AiRenderedText *
ai_markup_mermaid_render(
	const gchar *source,
	guint        width
){
	g_auto(GStrv) lines = NULL;
	g_autoptr(GString) split = NULL;
	guint first = 0;
	guint i;

	g_return_val_if_fail(source != NULL, NULL);

	if (strlen(source) > MAX_SOURCE || !g_utf8_validate(source, -1, NULL))
		return NULL;
	lines = g_strsplit(source, "\n", -1);
	for (i = 0; lines[i] != NULL; i++)
	{
		gchar *comment = strstr(lines[i], "%%");

		if (comment != NULL)
		{
			/* A directive changes what the rest means. */
			if (g_str_has_prefix(comment, "%%{"))
				return NULL;
			*comment = '\0';
		}
		g_strstrip(lines[i]);
	}
	while (lines[first] != NULL && lines[first][0] == '\0')
		first++;
	if (lines[first] == NULL)
		return NULL;
	if (g_str_equal(lines[first], "sequenceDiagram"))
	{
		g_autoptr(Sequence) sequence = parse_sequence(lines, first + 1);

		return sequence != NULL ? draw_sequence(sequence, width) : NULL;
	}
	if (g_str_has_prefix(lines[first], "graph") || g_str_has_prefix(lines[first], "flowchart"))
	{
		gchar *direction = lines[first] + (lines[first][0] == 'g' ? 5 : 9);
		gchar *rest = strchr(lines[first], ';');
		g_autoptr(Chart) chart = NULL;
		AiRenderedText *drawn;

		/* `graph TD; A-->B; B-->C` on one line. */
		if (rest != NULL)
		{
			g_auto(GStrv) parts = NULL;
			g_autofree gchar *joined = NULL;

			*rest = '\0';
			parts = g_strsplit(rest + 1, ";", -1);
			joined = g_strjoinv("\n", parts);
			if (g_strstrip(joined)[0] != '\0')
			{
				g_autofree gchar *again = g_strconcat(lines[first], "\n", joined, NULL);

				split = g_string_new(again);
				for (i = first + 1; lines[i] != NULL; i++)
					g_string_append_printf(split, "\n%s", lines[i]);
				return ai_markup_mermaid_render(split->str, width);
			}
		}
		if (*direction != '\0' && *direction != ' ' && *direction != '\t')
			return NULL;
		g_strstrip(direction);
		chart = parse_chart(lines, first + 1, direction);
		if (chart == NULL)
			return NULL;
		drawn = draw_chart(chart, width);
		if (drawn == NULL && (chart->direction == 'R' || chart->direction == 'L'))
		{
			g_autoptr(Chart) upright = parse_chart(lines, first + 1, chart->direction == 'R' ? "TD" : "BT");

			if (upright != NULL)
				drawn = draw_chart(upright, width);
		}
		return drawn;
	}
	return NULL;
}
