/*
 * ai-gui-panel-model.c - What the panels work out, without a toolkit
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "ai-gui-panel-model.h"
#include "ai-gui-content.h"
#include "ai-gui-i18n.h"

#include "vcs/ai-vcs-private.h"

#include <errno.h>
#include <fcntl.h>
#include <glib/gstdio.h>
#include <math.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define DOCUMENT_MAX   (8u * 1024 * 1024)
#define WALK_MAX_DEPTH (12)

/* ================================================================
 * Text from elsewhere
 * ================================================================ */

static gboolean
is_hidden_mark(gunichar c)
{
	return (c >= 0x80 && c < 0xa0) || (c >= 0x202a && c <= 0x202e) ||
		(c >= 0x2066 && c <= 0x2069) || c == 0x200e || c == 0x200f ||
		c == 0x061c || c == 0x2028 || c == 0x2029 || c == 0xfeff;
}

/* Control characters become a space on one line, and go otherwise. */
static gchar *
plain(const gchar *text, gboolean lines)
{
	g_autofree gchar *valid = NULL;
	GString *out = g_string_new(NULL);
	const gchar *p;
	gboolean space = FALSE;

	if (text == NULL)
		return g_string_free(out, FALSE);
	valid = g_utf8_make_valid(text, -1);
	for (p = valid; *p != '\0'; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);

		if (lines && (c == '\n' || c == '\t'))
		{
			g_string_append_c(out, (gchar)c);
			continue;
		}
		if (c < 32 || c == 127)
		{
			space = !lines && out->len > 0;
			continue;
		}
		if (is_hidden_mark(c))
			c = 0xfffd;
		if (space)
			g_string_append_c(out, ' ');
		space = FALSE;
		g_string_append_unichar(out, c);
	}
	return g_string_free(out, FALSE);
}

gchar *
ai_gui_plain_line(const gchar *text)
{
	return plain(text, FALSE);
}

gchar *
ai_gui_plain_text(const gchar *text)
{
	return plain(text, TRUE);
}

/* How many bytes at @p are one escape sequence; 0 when it is cut off. */
static gsize
escape_length(const gchar *p, gsize left)
{
	gsize i;

	if (left < 2)
		return 0;
	if (p[1] == '[')
	{
		for (i = 2; i < left; i++)
			if ((guchar)p[i] >= 0x40 && (guchar)p[i] <= 0x7e)
				return i + 1;
		return left > 128 ? 2 : 0;
	}
	if (p[1] == ']' || p[1] == 'P' || p[1] == '_' || p[1] == '^')
	{
		/* A title or a link: up to BEL or ESC \\. */
		for (i = 2; i < left; i++)
		{
			if (p[i] == '\a')
				return i + 1;
			if (p[i] == '\033' && i + 1 < left)
				return i + 2;
		}
		return left > 4096 ? 2 : 0;
	}
	if (p[1] == '(' || p[1] == ')')
		return left >= 3 ? 3 : 0;
	return 2;
}

gchar *
ai_gui_output_text(const gchar *data, gsize length, GByteArray *rest)
{
	g_autoptr(GString) out = g_string_new(NULL);
	g_autofree gchar *joined = NULL;
	const gchar *p, *end;
	gsize all = rest->len + length;

	joined = g_malloc(all + 1);
	if (rest->len > 0)
		memcpy(joined, rest->data, rest->len);
	if (length > 0)
		memcpy(joined + rest->len, data, length);
	joined[all] = '\0';
	g_byte_array_set_size(rest, 0);
	end = joined + all;
	for (p = joined; p < end; )
	{
		gunichar c;

		if (*p == '\033')
		{
			gsize skip = escape_length(p, (gsize)(end - p));

			if (skip == 0)
				break;
			p += skip;
			continue;
		}
		if (*p == '\r')
		{
			/* A progress line that draws itself again keeps its last look. */
			if (p + 1 == end)
				break;
			if (p[1] != '\n')
			{
				gchar *line = strrchr(out->str, '\n');

				g_string_truncate(out, line != NULL ? (gsize)(line - out->str) + 1 : 0);
			}
			p++;
			continue;
		}
		c = g_utf8_get_char_validated(p, end - p);
		if (c == (gunichar)-2)
			break;
		if (c == (gunichar)-1)
		{
			g_string_append_unichar(out, 0xfffd);
			p++;
			continue;
		}
		if (c == '\n' || c == '\t' || (c >= 32 && c != 127 && !is_hidden_mark(c)))
			g_string_append_unichar(out, c);
		p += MAX(g_utf8_next_char(p) - p, 1);
	}
	g_byte_array_append(rest, (const guint8 *)p, (guint)(end - p));
	return g_string_free(g_steal_pointer(&out), FALSE);
}

/* ================================================================
 * Numbers
 * ================================================================ */

gchar *
ai_gui_format_count(gint64 count)
{
	static const struct { gdouble size; const gchar *suffix; } units[] = {
		{ 1e12, "T" }, { 1e9, "B" }, { 1e6, "M" }, { 1e3, "k" }
	};
	guint i;

	if (count < 0)
		return g_strdup("unknown");
	for (i = 0; i < G_N_ELEMENTS(units); i++)
	{
		gdouble value = (gdouble)count / units[i].size;

		/* 999,950 rounds to a thousand of the unit: say one of the next. */
		if (value < 0.99995)
			continue;
		if (value < 9.95)
			return g_strdup_printf("%.1f%s", value, units[i].suffix);
		return g_strdup_printf("%.0f%s", value, units[i].suffix);
	}
	return g_strdup_printf("%" G_GINT64_FORMAT, count);
}

gchar *
ai_gui_format_cost(gint64 micros)
{
	gdouble dollars = (gdouble)micros / 1e6;

	if (micros < 0)
		return g_strdup("unknown");
	if (micros > 0 && dollars < 0.01)
		return g_strdup("<$0.01");
	if (dollars >= 999.995)
	{
		/* Thousands in groups: a large sum is read at a glance or not at all. */
		gint64 whole = (gint64)(dollars + 0.5);

		if (whole >= 1000000)
			return g_strdup_printf("$%" G_GINT64_FORMAT ",%03d,%03d", whole / 1000000,
			                       (gint)(whole / 1000 % 1000), (gint)(whole % 1000));
		return g_strdup_printf("$%" G_GINT64_FORMAT ",%03d", whole / 1000, (gint)(whole % 1000));
	}
	return g_strdup_printf("$%.2f", dollars);
}

gchar *
ai_gui_format_ms(gint64 ms)
{
	gint64 seconds = MAX(ms, 0) / 1000;

	if (seconds < 60)
		return g_strdup_printf("%ds", (gint)seconds);
	if (seconds < 3600)
		return seconds % 60 == 0 ? g_strdup_printf("%dm", (gint)(seconds / 60))
			: g_strdup_printf("%dm %ds", (gint)(seconds / 60), (gint)(seconds % 60));
	return seconds % 3600 < 60 ? g_strdup_printf("%" G_GINT64_FORMAT "h", seconds / 3600)
		: g_strdup_printf("%" G_GINT64_FORMAT "h %dm", seconds / 3600, (gint)(seconds % 3600 / 60));
}

gdouble
ai_gui_axis_step(gdouble max, guint wanted)
{
	gdouble rough, power, part;

	if (!(max > 0.0) || wanted == 0)
		return 1.0;
	rough = max / wanted;
	power = pow(10.0, floor(log10(rough)));
	part = rough / power;
	if (part <= 1.0)
		return power;
	if (part <= 2.0)
		return 2.0 * power;
	if (part <= 5.0)
		return 5.0 * power;
	return 10.0 * power;
}

/* ================================================================
 * Charts
 * ================================================================ */

static AiGuiChartData *
chart_data_new(void)
{
	AiGuiChartData *self = g_new0(AiGuiChartData, 1);

	self->labels = g_ptr_array_new_with_free_func(g_free);
	self->names = g_ptr_array_new_with_free_func(g_free);
	self->values = g_array_new(FALSE, TRUE, sizeof(gdouble));
	return self;
}

void
ai_gui_chart_data_free(AiGuiChartData *self)
{
	if (self == NULL)
		return;
	g_ptr_array_unref(self->labels);
	g_ptr_array_unref(self->names);
	g_array_unref(self->values);
	g_free(self);
}

gdouble
ai_gui_chart_data_get(const AiGuiChartData *self, guint series, guint index)
{
	guint at = series * self->labels->len + index;

	if (index >= self->labels->len || at >= self->values->len)
		return 0.0;
	return g_array_index(self->values, gdouble, at);
}

gdouble
ai_gui_chart_data_total(const AiGuiChartData *self, guint index)
{
	gdouble sum = 0.0;
	guint i;

	for (i = 0; i < self->names->len; i++)
		sum += ai_gui_chart_data_get(self, i, index);
	return sum;
}

/* What is drawn of a sum.  An unknown cost is nothing to draw; that it is
 * unknown is said in words beside the chart. */
static gdouble
summary_value(AiUsageSummary *summary, const gchar *kind)
{
	if (g_strcmp0(kind, "cost") == 0)
		return (gdouble)MAX(ai_usage_summary_get_cost_micros(summary), 0) / 1e6;
	if (g_strcmp0(kind, "tokens") == 0)
		return (gdouble)(ai_usage_summary_get_tokens(summary, "input") +
		                 ai_usage_summary_get_tokens(summary, "output") +
		                 ai_usage_summary_get_tokens(summary, "cache-read") +
		                 ai_usage_summary_get_tokens(summary, "cache-write") +
		                 ai_usage_summary_get_tokens(summary, "cache-write-long"));
	return (gdouble)ai_usage_summary_get_tokens(summary, kind);
}

static const gchar *
summary_label(AiUsageSummary *summary, AiUsageGroup group)
{
	const gchar *label = ai_usage_summary_get_label(summary, group);

	return label != NULL && *label != '\0' ? label : "(not recorded)";
}

typedef struct
{
	gchar   *name;
	gdouble  total;
} Named;

static void
named_free(gpointer data)
{
	g_free(((Named *)data)->name);
	g_free(data);
}

/* The largest first; equal ones by name, so that the order is stable. */
static gint
named_compare(gconstpointer a, gconstpointer b)
{
	const Named *x = *(Named *const *)a, *y = *(Named *const *)b;

	if (x->total != y->total)
		return x->total > y->total ? -1 : 1;
	return g_strcmp0(x->name, y->name);
}

static GPtrArray *
named_totals(GList *summaries, AiUsageGroup group, const gchar *kind)
{
	GPtrArray *list = g_ptr_array_new_with_free_func(named_free);
	g_autoptr(GHashTable) seen = g_hash_table_new(g_str_hash, g_str_equal);
	GList *l;

	for (l = summaries; l != NULL; l = l->next)
	{
		const gchar *name = summary_label(l->data, group);
		Named *item = g_hash_table_lookup(seen, name);

		if (item == NULL)
		{
			item = g_new0(Named, 1);
			item->name = g_strdup(name);
			g_ptr_array_add(list, item);
			g_hash_table_insert(seen, item->name, item);
		}
		item->total += summary_value(l->data, kind);
	}
	g_ptr_array_sort(list, named_compare);
	return list;
}

static gint
by_name(gconstpointer a, gconstpointer b)
{
	return g_strcmp0(*(const gchar *const *)a, *(const gchar *const *)b);
}

AiGuiChartData *
ai_gui_chart_data_by_day(GList *summaries, AiUsageGroup series, const gchar *kind)
{
	AiGuiChartData *self = chart_data_new();
	g_autoptr(GPtrArray) totals = NULL;
	g_autoptr(GDate) day = g_date_new(), last = g_date_new();
	g_autoptr(GHashTable) at = g_hash_table_new(g_str_hash, g_str_equal);
	g_autoptr(GHashTable) columns = g_hash_table_new(g_str_hash, g_str_equal);
	const gchar *low = NULL, *high = NULL;
	guint i, kept, days = 0;
	GList *l;

	self->money = g_strcmp0(kind, "cost") == 0;

	/* Every day has a place: a gap that is not drawn reads as no gap. */
	for (l = summaries; l != NULL; l = l->next)
	{
		const gchar *label = ai_usage_summary_get_label(l->data, AI_USAGE_GROUP_DAY);

		if (label == NULL || strlen(label) != 10)
			continue;
		if (low == NULL || strcmp(label, low) < 0)
			low = label;
		if (high == NULL || strcmp(label, high) > 0)
			high = label;
	}
	if (low == NULL)
		return self;
	g_date_set_parse(day, low);
	g_date_set_parse(last, high);
	while (g_date_valid(day) && g_date_valid(last) && g_date_compare(day, last) <= 0 && days++ < 3700)
	{
		gchar *label = g_new0(gchar, 11);

		g_date_strftime(label, 11, "%Y-%m-%d", day);
		g_hash_table_insert(columns, label, GUINT_TO_POINTER(self->labels->len + 1));
		g_ptr_array_add(self->labels, label);
		g_date_add_days(day, 1);
	}

	/*
	 * The largest few keep a colour of their own and the rest is one
	 * series.  Among those kept the order is by name: a colour belongs to
	 * a model and must not change because another was used more today.
	 */
	totals = named_totals(summaries, series, kind);
	/* One that has nothing to draw has no place in the key either. */
	while (totals->len > 1 && ((Named *)g_ptr_array_index(totals, totals->len - 1))->total <= 0.0)
		g_ptr_array_set_size(totals, (gint)totals->len - 1);
	self->other = totals->len > AI_GUI_CHART_MAX_SERIES;
	kept = self->other ? AI_GUI_CHART_MAX_SERIES - 1 : totals->len;
	for (i = 0; i < kept; i++)
		g_ptr_array_add(self->names, g_strdup(((Named *)g_ptr_array_index(totals, i))->name));
	g_ptr_array_sort(self->names, by_name);
	for (i = 0; i < kept; i++)
		g_hash_table_insert(at, g_ptr_array_index(self->names, i), GUINT_TO_POINTER(i + 1));
	if (self->other)
		g_ptr_array_add(self->names, g_strdup(_("Other")));

	g_array_set_size(self->values, self->names->len * self->labels->len);
	for (l = summaries; l != NULL; l = l->next)
	{
		const gchar *label = ai_usage_summary_get_label(l->data, AI_USAGE_GROUP_DAY);
		guint column = label != NULL ? GPOINTER_TO_UINT(g_hash_table_lookup(columns, label)) : 0;
		guint row = GPOINTER_TO_UINT(g_hash_table_lookup(at, summary_label(l->data, series)));

		if (column == 0)
			continue;
		if (row == 0 && !self->other)
			continue;
		if (row == 0)
			row = self->names->len;
		g_array_index(self->values, gdouble, (row - 1) * self->labels->len + column - 1) +=
			summary_value(l->data, kind);
	}
	return self;
}

AiGuiChartData *
ai_gui_chart_data_by_label(GList *summaries, AiUsageGroup group, const gchar *kind, guint limit)
{
	AiGuiChartData *self = chart_data_new();
	g_autoptr(GPtrArray) totals = named_totals(summaries, group, kind);
	gdouble rest = 0.0;
	guint i;

	self->money = g_strcmp0(kind, "cost") == 0;
	g_ptr_array_add(self->names, g_strdup(kind));
	for (i = 0; i < totals->len; i++)
	{
		Named *item = g_ptr_array_index(totals, i);

		if (item->total <= 0.0)
			continue;
		if (rest > 0.0 || (limit > 0 && self->labels->len + 1 >= limit && i + 1 < totals->len))
		{
			rest += item->total;
			continue;
		}
		g_ptr_array_add(self->labels, g_strdup(item->name));
		g_array_append_val(self->values, item->total);
	}
	if (rest > 0.0)
	{
		g_ptr_array_add(self->labels, g_strdup(_("Other")));
		g_array_append_val(self->values, rest);
		self->other = TRUE;
	}
	return self;
}

static gdouble
channel(guint value)
{
	gdouble part = (gdouble)value / 255.0;

	return part <= 0.03928 ? part / 12.92 : pow((part + 0.055) / 1.055, 2.4);
}

static gdouble
luminance(guint rgb)
{
	return 0.2126 * channel((rgb >> 16) & 255) + 0.7152 * channel((rgb >> 8) & 255) +
		0.0722 * channel(rgb & 255);
}

gdouble
ai_gui_contrast(guint a, guint b)
{
	gdouble x = luminance(a) + 0.05, y = luminance(b) + 0.05;

	return x > y ? x / y : y / x;
}

static guint
mix(guint from, guint to, gdouble part)
{
	guint out = 0;
	guint shift;

	for (shift = 0; shift <= 16; shift += 8)
	{
		gdouble a = (from >> shift) & 255, b = (to >> shift) & 255;

		out |= (guint)(a + (b - a) * part + 0.5) << shift;
	}
	return out;
}

/*
 * A fixed order checked for colour blindness in neighbours (blue, orange,
 * aqua, yellow, magenta, green), in a step for light pages and one for
 * dark.  A theme's own red, green and yellow are not used: they say how
 * something went, and here they would name a model.
 */
guint
ai_gui_chart_colour(guint index, gboolean other, guint background, guint text)
{
	static const guint on_light[] = { 0x257de0, 0xf47230, 0x00b894, 0xf2a600, 0xee7fac, 0x008a17 };
	static const guint on_dark[] = { 0x338ced, 0xe76624, 0x00a888, 0xd28e05, 0xe24d8b, 0x0aac23 };
	gboolean dark = luminance(background) < 0.18;
	guint colour, moved;
	guint i;

	if (other)
		colour = mix(background, text, 0.45);
	else
		colour = (dark ? on_dark : on_light)[index % G_N_ELEMENTS(on_dark)];

	/* A palette in between (nord, solarized) can be close to one of them:
	 * towards the text colour until it stands out. */
	moved = colour;
	for (i = 1; i <= 12 && ai_gui_contrast(moved, background) < 2.0; i++)
		moved = mix(colour, text, i * 0.05);
	return moved;
}

/* ================================================================
 * Files of a project
 * ================================================================ */

void
ai_gui_file_free(AiGuiFile *self)
{
	if (self == NULL)
		return;
	g_free(self->path);
	g_free(self->name);
	g_free(self);
}

static gint
file_compare(gconstpointer a, gconstpointer b)
{
	const AiGuiFile *x = *(AiGuiFile *const *)a, *y = *(AiGuiFile *const *)b;
	g_autofree gchar *left = NULL;
	g_autofree gchar *right = NULL;
	gint order;

	if (x->directory != y->directory)
		return x->directory ? -1 : 1;
	left = g_utf8_casefold(x->name, -1);
	right = g_utf8_casefold(y->name, -1);
	order = g_utf8_collate(left, right);
	return order != 0 ? order : strcmp(x->name, y->name);
}

static gboolean
is_below(const gchar *root, const gchar *path)
{
	gsize length = strlen(root);

	if (strcmp(root, "/") == 0)
		return TRUE;
	return strncmp(path, root, length) == 0 && (path[length] == '\0' || path[length] == '/');
}

static gchar *
real_path(const gchar *path)
{
	gchar *found = realpath(path, NULL);
	gchar *copy;

	if (found == NULL)
		return NULL;
	copy = g_strdup(found);
	free(found);
	return copy;
}

GPtrArray *
ai_gui_files_list(const gchar *root, const gchar *directory, GCancellable *cancellable, GError **error)
{
	g_autoptr(GPtrArray) list = g_ptr_array_new_with_free_func((GDestroyNotify)ai_gui_file_free);
	g_autofree gchar *full = g_build_filename(root, directory, NULL);
	g_autofree gchar *real_root = real_path(root);
	g_autofree gchar *real = real_path(full);
	g_autoptr(GDir) dir = NULL;
	const gchar *name;

	if (real_root == NULL || real == NULL)
	{
		gint code = errno;

		g_set_error(error, G_IO_ERROR, g_io_error_from_errno(code), _("This folder cannot be read: %s"),
		            g_strerror(code));
		return NULL;
	}
	if (!is_below(real_root, real))
	{
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
		                    _("This folder is outside the project"));
		return NULL;
	}
	dir = g_dir_open(full, 0, error);
	if (dir == NULL)
		return NULL;
	while ((name = g_dir_read_name(dir)) != NULL)
	{
		g_autofree gchar *path = g_build_filename(full, name, NULL);
		AiGuiFile *file;
		GStatBuf st;

		if (g_cancellable_set_error_if_cancelled(cancellable, error))
			return NULL;
		if (strcmp(name, ".git") == 0 || g_lstat(path, &st) != 0)
			continue;
		file = g_new0(AiGuiFile, 1);
		file->name = g_strdup(name);
		file->path = *directory == '\0' ? g_strdup(name) : g_build_filename(directory, name, NULL);
		file->size = (gint64)st.st_size;
		file->directory = S_ISDIR(st.st_mode);
		file->link = S_ISLNK(st.st_mode);
		if (file->link)
		{
			/* Shown with where it leads; a folder behind a link is not
			 * entered, so a loop cannot be walked. */
			g_autofree gchar *target = real_path(path);

			file->outside = target == NULL || !is_below(real_root, target);
		}
		g_ptr_array_add(list, file);
	}
	g_ptr_array_sort(list, file_compare);
	return g_steal_pointer(&list);
}

static void
walk(const gchar *root, const gchar *directory, guint depth, guint limit, GPtrArray *list, GCancellable *cancellable)
{
	g_autoptr(GPtrArray) entries = ai_gui_files_list(root, directory, cancellable, NULL);
	guint i;

	for (i = 0; entries != NULL && i < entries->len && list->len < limit; i++)
	{
		AiGuiFile *file = g_ptr_array_index(entries, i);

		if (file->name[0] == '.' || strcmp(file->name, "node_modules") == 0)
			continue;
		if (file->directory && depth < WALK_MAX_DEPTH)
			walk(root, file->path, depth + 1, limit, list, cancellable);
		else if (!file->directory)
			g_ptr_array_add(list, g_strdup(file->path));
	}
}

GPtrArray *
ai_gui_files_find(const gchar *root, guint limit, GCancellable *cancellable, GError **error)
{
	static const gchar *const args[] = {
		"ls-files", "-z", "--cached", "--others", "--exclude-standard", "--deduplicate", NULL
	};
	g_auto(AiVcsOutput) out = { 0 };
	g_autoptr(GError) problem = NULL;
	AiVcsRun run = { 0 };
	GPtrArray *list;

	run.cwd = root;
	if (ai_vcs_git(&run, args, cancellable, &out, &problem))
	{
		list = ai_vcs_split_nul(out.data);
		if (list->len > limit)
			g_ptr_array_set_size(list, (gint)limit);
		return list;
	}
	if (g_cancellable_set_error_if_cancelled(cancellable, error))
		return NULL;

	/* No repository, or no git: what is there. */
	list = g_ptr_array_new_with_free_func(g_free);
	walk(root, "", 0, limit, list, cancellable);
	return list;
}

GHashTable *
ai_gui_files_git_state(const gchar *root, GCancellable *cancellable)
{
	static const gchar *const args[] = {
		"status", "--porcelain=v1", "-z", "--no-renames", "--untracked-files=all", "--", ".", NULL
	};
	GHashTable *states = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	g_auto(AiVcsOutput) out = { 0 };
	g_autoptr(GPtrArray) lines = NULL;
	g_autofree gchar *prefix = NULL;
	AiVcsRun run = { 0 };
	guint i;

	/* Names come from the top of the repository, which may be above. */
	prefix = ai_vcs_git_line(root, cancellable, NULL, "rev-parse", "--show-prefix", NULL);
	run.cwd = root;
	if (prefix == NULL || !ai_vcs_git(&run, args, cancellable, &out, NULL))
		return states;
	lines = ai_vcs_split_nul(out.data);
	for (i = 0; i < lines->len; i++)
	{
		const gchar *line = g_ptr_array_index(lines, i);
		const gchar *path;
		gchar letter[2] = { 0 };
		gchar *slash;

		if (strlen(line) < 4)
			continue;
		path = line + 3;
		if (!g_str_has_prefix(path, prefix))
			continue;
		path += strlen(prefix);
		letter[0] = line[0] == 'U' || line[1] == 'U' ? 'U' : line[0] == '?' ? '?'
			: line[1] != ' ' ? line[1] : line[0];
		g_hash_table_insert(states, g_strdup(path), g_strdup(letter));

		/* A folder says that something under it changed. */
		for (slash = strchr(path, '/'); slash != NULL; slash = strchr(slash + 1, '/'))
		{
			gchar *above = g_strndup(path, (gsize)(slash - path));

			if (g_hash_table_contains(states, above))
				g_free(above);
			else
				g_hash_table_insert(states, above, g_strdup("."));
		}
	}
	return states;
}

void
ai_gui_document_free(AiGuiDocument *self)
{
	if (self == NULL)
		return;
	g_free(self->root);
	g_free(self->path);
	g_clear_pointer(&self->bytes, g_bytes_unref);
	g_free(self->digest);
	g_free(self);
}

/* A file below the root, every folder on the way opened without following a
 * link.  -1 in @root_fd's place when it cannot be had that way. */
static gint
open_folder(const gchar *root, const gchar *path, gchar **leaf, GError **error)
{
	gint root_fd = open(root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	gint fd;

	if (root_fd < 0)
	{
		gint code = errno;

		g_set_error(error, G_IO_ERROR, g_io_error_from_errno(code), _("The project's folder cannot be opened: %s"),
		            g_strerror(code));
		return -1;
	}
	fd = ai_vcs_open_parent(root_fd, path, FALSE, leaf, error);
	close(root_fd);
	return fd;
}

AiGuiDocument *
ai_gui_document_read(const gchar *root, const gchar *path, GCancellable *cancellable, GError **error)
{
	g_autofree gchar *real_root = real_path(root);
	g_autofree gchar *full = g_path_is_absolute(path) ? g_strdup(path) : g_build_filename(root, path, NULL);
	g_autofree gchar *real = real_path(full);
	g_autofree gchar *leaf = NULL;
	g_autoptr(GBytes) bytes = NULL;
	AiGuiDocument *self;
	const gchar *data;
	gsize size;
	gboolean outside, through_link;
	GStatBuf st;

	if (g_cancellable_set_error_if_cancelled(cancellable, error))
		return NULL;
	if (real == NULL || real_root == NULL)
	{
		gint code = errno;

		g_set_error(error, G_IO_ERROR, g_io_error_from_errno(code), "%s",
		            code == ENOENT ? _("This file does not exist (any more)") : g_strerror(code));
		return NULL;
	}
	outside = !is_below(real_root, real);
	if (outside)
		bytes = ai_vcs_read_regular(AT_FDCWD, real, DOCUMENT_MAX, error);
	else
	{
		/* By the real name, so a link inside the project opens what it
		 * names; that name is then resolved without following any. */
		gint fd = open_folder(real_root, real + strlen(real_root) + (real_root[1] != '\0'), &leaf, error);

		if (fd < 0)
			return NULL;
		bytes = ai_vcs_read_regular(fd, leaf, DOCUMENT_MAX, error);
		close(fd);
	}
	if (bytes == NULL)
		return NULL;

	self = g_new0(AiGuiDocument, 1);
	self->root = g_strdup(real_root);
	self->outside = outside;
	through_link = g_lstat(full, &st) == 0 && S_ISLNK(st.st_mode);
	self->path = outside ? g_strdup(real) : g_strdup(real + strlen(real_root) + (real_root[1] != '\0'));
	self->read_only = outside || g_access(real, W_OK) != 0 || (through_link && outside);
	self->mode = g_stat(real, &st) == 0 ? (guint)(st.st_mode & 0777) : 0644;
	self->digest = g_compute_checksum_for_bytes(G_CHECKSUM_SHA256, bytes);
	data = g_bytes_get_data(bytes, &size);
	if (ai_gui_content_sniff_image(data, size) != NULL)
		self->kind = AI_GUI_DOCUMENT_IMAGE;
	else if ((size > 0 && memchr(data, '\0', size) != NULL) || !g_utf8_validate(size > 0 ? data : "", (gssize)size, NULL))
		self->kind = AI_GUI_DOCUMENT_BINARY;
	else
		self->kind = AI_GUI_DOCUMENT_TEXT;
	if (self->kind != AI_GUI_DOCUMENT_TEXT)
		self->read_only = TRUE;
	else
		self->crlf = size > 0 && g_strstr_len(data, (gssize)size, "\r\n") != NULL;
	self->bytes = g_steal_pointer(&bytes);
	return self;
}

static gboolean
write_all(gint fd, const gchar *data, gsize size)
{
	while (size > 0)
	{
		gssize done = write(fd, data, size);

		if (done < 0 && errno == EINTR)
			continue;
		if (done <= 0)
			return FALSE;
		data += done;
		size -= (gsize)done;
	}
	return TRUE;
}

gboolean
ai_gui_document_write(AiGuiDocument *document, const gchar *text, gboolean force, GCancellable *cancellable, GError **error)
{
	g_autofree gchar *leaf = NULL;
	g_autofree gchar *temporary = NULL;
	g_autofree gchar *digest = NULL;
	g_autoptr(GBytes) now = NULL;
	g_autoptr(GError) problem = NULL;
	gint folder, fd;
	gint code = 0;

	if (document->outside || document->read_only)
	{
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_READ_ONLY,
		                    document->outside ? _("This file is outside the project and is only shown")
		                                      : _("This file cannot be written"));
		return FALSE;
	}
	if (g_cancellable_set_error_if_cancelled(cancellable, error))
		return FALSE;
	folder = open_folder(document->root, document->path, &leaf, error);
	if (folder < 0)
		return FALSE;

	/* What is there now has to be what was read.  A link that took the
	 * file's place since is not a regular file, and is refused here. */
	now = ai_vcs_read_regular(folder, leaf, DOCUMENT_MAX, &problem);
	if (now == NULL && !force)
	{
		close(folder);
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_WRONG_ETAG,
		            _("The file on disk is gone or is something else now (%s)"), problem->message);
		return FALSE;
	}
	digest = now != NULL ? g_compute_checksum_for_bytes(G_CHECKSUM_SHA256, now) : NULL;
	if (!force && g_strcmp0(digest, document->digest) != 0)
	{
		close(folder);
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_WRONG_ETAG,
		                    _("The file changed on disk since it was opened"));
		return FALSE;
	}

	/* A whole new file, then its name: nobody reads half of it. */
	temporary = g_strdup_printf(".%.100s.%08x.ai-gui", leaf, g_random_int());
	fd = openat(folder, temporary, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (fd < 0)
		code = errno;
	else
	{
		if (!write_all(fd, text, strlen(text)) || fchmod(fd, document->mode) != 0 || fsync(fd) != 0)
			code = errno != 0 ? errno : EIO;
		if (close(fd) != 0 && code == 0)
			code = errno;
		if (code == 0 && renameat(folder, temporary, folder, leaf) != 0)
			code = errno;
		if (code != 0)
			unlinkat(folder, temporary, 0);
	}
	close(folder);
	if (code != 0)
	{
		g_set_error(error, G_IO_ERROR, g_io_error_from_errno(code), _("The file was not saved: %s"), g_strerror(code));
		return FALSE;
	}
	g_clear_pointer(&document->bytes, g_bytes_unref);
	document->bytes = g_bytes_new(text, strlen(text));
	g_free(document->digest);
	document->digest = g_compute_checksum_for_bytes(G_CHECKSUM_SHA256, document->bytes);
	return TRUE;
}

/* ================================================================
 * A diff as rows
 * ================================================================ */

static void
diff_row_clear(gpointer data)
{
	g_clear_pointer(&((AiGuiDiffRow *)data)->text, g_free);
}

static void
add_row(GArray *rows, AiGuiDiffRowKind kind, guint file, guint row, gint old_line, gint new_line,
        const gchar *comment, gchar *text)
{
	AiGuiDiffRow item = { 0 };

	item.kind = kind;
	item.file = file;
	item.row = row;
	item.old_line = old_line;
	item.new_line = new_line;
	item.comment = comment;
	item.text = text;
	g_array_append_val(rows, item);
}

static void
add_comment(GArray *rows, guint file, AiReviewComment *comment, guint columns)
{
	g_autofree gchar *body = ai_gui_plain_text(ai_review_comment_get_body(comment));
	g_autoptr(AiRenderedText) text = ai_rendered_text_new();
	g_autoptr(AiRenderedText) wrapped = NULL;
	g_auto(GStrv) lines = NULL;
	guint start = ai_review_comment_get_start(comment), end = ai_review_comment_get_end(comment);
	guint i;

	if (ai_review_comment_get_is_outdated(comment))
		ai_rendered_text_append(text, _("Comment on lines that are gone"), AI_STYLE_DIM);
	else if (start == end)
		ai_rendered_text_append_printf(text, AI_STYLE_DIM, _("Comment on line %u"), start);
	else
		ai_rendered_text_append_printf(text, AI_STYLE_DIM, _("Comment on lines %u to %u"), start, end);
	ai_rendered_text_append(text, "\n", AI_STYLE_DEFAULT);
	ai_rendered_text_append(text, body, AI_STYLE_DEFAULT);
	wrapped = ai_rendered_text_wrap(text, columns > 8 ? columns - 4 : 0);
	lines = g_strsplit(ai_rendered_text_get_text(wrapped), "\n", -1);
	for (i = 0; lines[i] != NULL; i++)
		add_row(rows, AI_GUI_DIFF_COMMENT, file, i, -1, -1, ai_review_comment_get_id(comment), g_strdup(lines[i]));
}

/* Comments on this line of the file, in the order they were written. */
static void
add_comments_for(GArray *rows, AiReview *review, guint index, AiDiffFile *file, gint old_line, gint new_line,
                 guint columns, GHashTable *placed)
{
	guint i;

	for (i = 0; review != NULL && i < ai_review_get_n_comments(review); i++)
	{
		AiReviewComment *comment = ai_review_get_comment(review, i);
		gboolean old_side = ai_review_comment_get_side(comment) == AI_DIFF_SIDE_OLD;
		gint line = old_side ? old_line : new_line;
		guint old_number = 0, new_number = 0;

		if (line < 0 || g_hash_table_contains(placed, comment) || ai_review_comment_get_is_outdated(comment) ||
		    g_strcmp0(ai_review_comment_get_path(comment), ai_diff_file_get_path(file)) != 0)
			continue;
		ai_diff_file_get_line(file, (guint)line, NULL, &old_number, &new_number, NULL, NULL);
		if ((old_side ? old_number : new_number) != ai_review_comment_get_end(comment))
			continue;
		g_hash_table_add(placed, comment);
		add_comment(rows, index, comment, columns);
	}
}

GArray *
ai_gui_diff_rows(AiDiff *diff, GPtrArray *renderings, GHashTable *folded, AiReview *review, guint columns)
{
	GArray *rows = g_array_new(FALSE, FALSE, sizeof(AiGuiDiffRow));
	g_autoptr(GHashTable) placed = g_hash_table_new(NULL, NULL);
	guint n_comments = review != NULL ? ai_review_get_n_comments(review) : 0;
	guint i, k;

	g_array_set_clear_func(rows, diff_row_clear);
	for (i = 0; i < ai_diff_get_n_files(diff); i++)
	{
		AiDiffFile *file = ai_diff_get_file(diff, i);
		AiDiffRendering *drawn = i < renderings->len ? g_ptr_array_index(renderings, i) : NULL;
		guint commented = 0;
		gint old_line = -1, new_line = -1;

		add_row(rows, AI_GUI_DIFF_FILE, i, 0, -1, -1, NULL, NULL);
		if (g_hash_table_contains(folded, GUINT_TO_POINTER(i)))
			continue;
		for (k = 0; k < n_comments; k++)
			if (g_strcmp0(ai_review_comment_get_path(ai_review_get_comment(review, k)), ai_diff_file_get_path(file)) == 0)
				commented++;
		if (drawn == NULL)
		{
			add_row(rows, AI_GUI_DIFF_NOTE, i, 0, -1, -1, NULL, g_strdup(_("Reading…")));
			continue;
		}
		for (k = 0; k < ai_diff_rendering_get_n_rows(drawn); k++)
		{
			AiDiffRowKind kind;
			gint next_old, next_new;

			ai_diff_rendering_get_row(drawn, k, &kind, NULL, NULL, NULL, &next_old, &next_new);
			if (kind == AI_DIFF_ROW_FILE)
				continue;  /* drawn here, with the counts and the fold */
			/* After the last row of a wrapped line, not inside it. */
			if (commented > 0 && (old_line >= 0 || new_line >= 0) && (next_old != old_line || next_new != new_line))
				add_comments_for(rows, review, i, file, old_line, new_line, columns, placed);
			old_line = kind == AI_DIFF_ROW_LINE ? next_old : -1;
			new_line = kind == AI_DIFF_ROW_LINE ? next_new : -1;
			add_row(rows, kind == AI_DIFF_ROW_HUNK ? AI_GUI_DIFF_HUNK : kind == AI_DIFF_ROW_LINE ? AI_GUI_DIFF_LINE
			        : AI_GUI_DIFF_NOTE, i, k, next_old, next_new, NULL, NULL);
		}
		if (commented > 0 && (old_line >= 0 || new_line >= 0))
			add_comments_for(rows, review, i, file, old_line, new_line, columns, placed);
		/* What has lost its lines stays readable, under the file. */
		for (k = 0; k < n_comments && commented > 0; k++)
		{
			AiReviewComment *comment = ai_review_get_comment(review, k);

			if (g_strcmp0(ai_review_comment_get_path(comment), ai_diff_file_get_path(file)) == 0 &&
			    !g_hash_table_contains(placed, comment))
				add_comment(rows, i, comment, columns);
		}
	}
	return rows;
}

gchar *
ai_gui_diff_row_dup_text(AiDiff *diff, GPtrArray *renderings, const AiGuiDiffRow *row, guint *start)
{
	guint from = 0, length = 0;
	AiDiffRendering *drawn;

	if (start != NULL)
		*start = 0;
	if (row->kind == AI_GUI_DIFF_FILE)
	{
		g_autofree gchar *path = ai_diff_file_dup_display_path(ai_diff_get_file(diff, row->file));

		return ai_gui_plain_line(path);
	}
	if (row->text != NULL)
		return g_strdup(row->text);
	drawn = g_ptr_array_index(renderings, row->file);
	ai_diff_rendering_get_row(drawn, row->row, NULL, &from, &length, NULL, NULL, NULL);
	if (start != NULL)
		*start = from;
	return g_strndup(ai_rendered_text_get_text(ai_diff_rendering_get_text(drawn)) + from, length);
}

gint
ai_gui_diff_search(AiDiff *diff, GPtrArray *renderings, GArray *rows, const gchar *needle, gint from, gboolean backwards)
{
	g_autofree gchar *lower = NULL;
	g_autofree gchar *wanted = NULL;
	gboolean exact;
	guint i;

	if (needle == NULL || *needle == '\0' || rows->len == 0)
		return -1;
	lower = g_utf8_strdown(needle, -1);
	exact = strcmp(lower, needle) != 0;
	wanted = exact ? g_strdup(needle) : g_steal_pointer(&lower);
	for (i = 1; i <= rows->len; i++)
	{
		gint at = backwards ? from - (gint)i : from + (gint)i;
		g_autofree gchar *text = NULL;
		g_autofree gchar *folded = NULL;

		at = ((at % (gint)rows->len) + (gint)rows->len) % (gint)rows->len;
		text = ai_gui_diff_row_dup_text(diff, renderings, &g_array_index(rows, AiGuiDiffRow, at), NULL);
		if (!exact)
			folded = g_utf8_strdown(text, -1);
		if (strstr(exact ? text : folded, wanted) != NULL)
			return at;
	}
	return -1;
}

gboolean
ai_gui_diff_range(AiDiff *diff, GArray *rows, guint first, guint last, gboolean old_side,
                  AiDiffFile **file, AiDiffSide *side, guint *start, guint *end, const gchar **reason)
{
	guint pass, i;
	gint the_file = -1;

	*start = *end = 0;
	if (first > last)
	{
		guint swap = first;

		first = last;
		last = swap;
	}

	/*
	 * The new side unless the old one was asked for, or the lines are
	 * removed ones only: a comment belongs to lines that can be changed.
	 */
	for (pass = 0; pass < 2; pass++)
	{
		gboolean old_now = old_side != (pass == 1);

		for (i = first; i <= last && i < rows->len; i++)
		{
			const AiGuiDiffRow *row = &g_array_index(rows, AiGuiDiffRow, i);
			gint line = old_now ? row->old_line : row->new_line;
			guint old_number = 0, new_number = 0, number;

			if (row->kind != AI_GUI_DIFF_LINE)
				continue;
			if (the_file >= 0 && (guint)the_file != row->file)
			{
				*reason = _("A comment is about one file: the lines marked are in two");
				return FALSE;
			}
			the_file = (gint)row->file;
			if (line < 0)
				continue;
			ai_diff_file_get_line(ai_diff_get_file(diff, row->file), (guint)line, NULL, &old_number, &new_number, NULL, NULL);
			number = old_now ? old_number : new_number;
			if (number == 0)
				continue;
			*start = *start == 0 ? number : MIN(*start, number);
			*end = MAX(*end, number);
		}
		if (*start != 0)
		{
			*file = ai_diff_get_file(diff, (guint)the_file);
			*side = old_now ? AI_DIFF_SIDE_OLD : AI_DIFF_SIDE_NEW;
			return TRUE;
		}
	}
	*reason = _("Put the cursor on a line of the file first");
	return FALSE;
}

/* ================================================================
 * What fills the context
 * ================================================================ */

enum
{
	PART_SYSTEM,
	PART_CARRIED,
	PART_USER,
	PART_ASSISTANT,
	PART_CALLS,
	PART_RESULTS,
	PART_IMAGES,
	N_PARTS
};

static const gchar *const PART_NAMES[N_PARTS] = {
	N_("System prompt"), N_("Carried from another provider"), N_("What you said"), N_("What the model said"), N_("Tool calls"),
	N_("Tool results"), N_("Images and documents")
};

GArray *
ai_gui_context_parts(AiConversation *conversation)
{
	GArray *parts = g_array_new(FALSE, TRUE, sizeof(AiGuiContextPart));
	gint64 bytes[N_PARTS] = { 0 };
	guint counts[N_PARTS] = { 0 };
	const gchar *system = ai_conversation_get_system_prompt(conversation);
	const gchar *carried = ai_conversation_get_carried_context(conversation);
	GList *l, *b;
	guint i;

	if (system != NULL && *system != '\0')
	{
		bytes[PART_SYSTEM] = (gint64)strlen(system);
		counts[PART_SYSTEM] = 1;
	}
	if (carried != NULL && *carried != '\0')
	{
		bytes[PART_CARRIED] = (gint64)strlen(carried);
		counts[PART_CARRIED] = 1;
	}
	for (l = ai_conversation_get_messages(conversation); l != NULL; l = l->next)
	{
		gboolean user = ai_message_get_role(l->data) == AI_ROLE_USER;

		for (b = ai_message_get_content_blocks(l->data); b != NULL; b = b->next)
		{
			guint part = user ? PART_USER : PART_ASSISTANT;
			gint64 size = 0;

			if (AI_IS_TEXT_CONTENT(b->data))
			{
				const gchar *text = ai_text_content_get_text(b->data);

				size = text != NULL ? (gint64)strlen(text) : 0;
			}
			else if (AI_IS_TOOL_USE(b->data))
			{
				g_autofree gchar *input = NULL;
				JsonNode *node = ai_tool_use_get_input(b->data);

				part = PART_CALLS;
				input = node != NULL ? json_to_string(node, FALSE) : NULL;
				size = input != NULL ? (gint64)strlen(input) : 0;
			}
			else if (AI_IS_TOOL_RESULT(b->data))
			{
				const gchar *text = ai_tool_result_get_content(b->data);

				part = PART_RESULTS;
				size = text != NULL ? (gint64)strlen(text) : 0;
			}
			else
			{
				/* A picture is counted by area and not by its bytes; about
				 * this much for one that fills a provider's limit. */
				part = PART_IMAGES;
				size = 1600 * 4;
			}
			bytes[part] += size;
			counts[part]++;
		}
	}
	for (i = 0; i < N_PARTS; i++)
	{
		AiGuiContextPart part;

		if (counts[i] == 0)
			continue;
		part.name = PART_NAMES[i];
		part.count = counts[i];
		part.tokens = (bytes[i] + 3) / 4;
		g_array_append_val(parts, part);
	}
	return parts;
}
