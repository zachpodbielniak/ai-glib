/*
 * ai-gui-uri.c - ai-glib:// links
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include <string.h>

#include "ai-gui-uri.h"
#include "ai-gui-i18n.h"

#define URI_SCHEME    "ai-glib"
#define URI_MAX_BYTES (64 * 1024)
/* A name or a path, not a place for a letter. */
#define URI_MAX_WORD  (4096)

static gboolean
is_hidden(gunichar c)
{
	if (c == '\n' || c == '\t')
		return FALSE;
	switch (g_unichar_type(c))
	{
		case G_UNICODE_CONTROL:
		case G_UNICODE_SURROGATE:
		case G_UNICODE_PRIVATE_USE:
		case G_UNICODE_UNASSIGNED:
		case G_UNICODE_LINE_SEPARATOR:
		case G_UNICODE_PARAGRAPH_SEPARATOR:
			return TRUE;
		case G_UNICODE_FORMAT:
			/* The two joiners are spelling in several scripts and in
			 * emoji; every other format character is not for a prompt:
			 * direction marks and overrides, word joiners, tags. */
			return c != 0x200c && c != 0x200d;
		default:
			break;
	}
	/* Selectors nobody types, which can carry a byte each; letters that
	 * draw nothing. */
	return (c >= 0xe0100 && c <= 0xe01ef) || (c >= 0xfe00 && c <= 0xfe0d) ||
		c == 0x034f || c == 0x115f || c == 0x1160 || c == 0x3164 || c == 0xffa0;
}

gchar *
ai_gui_uri_clean(const gchar *text, guint *out_removed)
{
	GString *out = g_string_new(NULL);
	const gchar *p;
	guint removed = 0;

	for (p = text != NULL ? text : ""; *p != '\0'; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);

		/* Windows line ends are only spelling */
		if (c == '\r')
			continue;
		if (is_hidden(c))
			removed++;
		else
			g_string_append_unichar(out, c);
	}
	if (out_removed != NULL)
		*out_removed = removed;
	return g_string_free(out, FALSE);
}

gboolean
ai_gui_uri_is_ours(const gchar *text)
{
	return text != NULL && g_ascii_strncasecmp(text, URI_SCHEME ":", strlen(URI_SCHEME) + 1) == 0;
}

/* A word: one line, nothing hidden, not long. NULL when there is none. */
static gchar *
take_word(GHashTable *params, const gchar *name)
{
	const gchar *value = g_hash_table_lookup(params, name);
	gchar *word;
	guint removed = 0;

	if (value == NULL || *value == '\0' || strlen(value) > URI_MAX_WORD)
		return NULL;
	word = ai_gui_uri_clean(value, &removed);
	if (removed > 0 || strpbrk(word, "\n\t") != NULL)
		g_clear_pointer(&word, g_free);
	return word;
}

AiGuiUri *
ai_gui_uri_parse(const gchar *text, GError **error)
{
	g_autoptr(GUri) uri = NULL;
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(AiGuiUri) self = NULL;
	const gchar *what;
	const gchar *prompt;

	g_return_val_if_fail(text != NULL, NULL);

	if (strlen(text) > URI_MAX_BYTES)
	{
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_MESSAGE_TOO_LARGE, _("That link is too long."));
		return NULL;
	}
	uri = g_uri_parse(text, G_URI_FLAGS_ENCODED_QUERY, error);
	if (uri == NULL)
		return NULL;
	/* ai-glib://new and ai-glib:new */
	what = g_uri_get_host(uri) != NULL && *g_uri_get_host(uri) != '\0' ? g_uri_get_host(uri) : g_uri_get_path(uri);
	if (g_ascii_strcasecmp(g_uri_get_scheme(uri), URI_SCHEME) != 0 || g_strcmp0(what, "new") != 0)
	{
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
			_("ai-gui opens links that begin with %s://new."), URI_SCHEME);
		return NULL;
	}
	params = g_uri_get_query(uri) != NULL
		? g_uri_parse_params(g_uri_get_query(uri), -1, "&", G_URI_PARAMS_WWW_FORM, error)
		: g_hash_table_new(g_str_hash, g_str_equal);
	if (params == NULL)
		return NULL;

	self = g_new0(AiGuiUri, 1);
	prompt = g_hash_table_lookup(params, "prompt");
	if (prompt != NULL && *prompt != '\0')
		self->prompt = ai_gui_uri_clean(prompt, &self->n_hidden);
	self->provider = take_word(params, "provider");
	self->model = take_word(params, "model");
	self->directory = take_word(params, "dir");
	if (g_hash_table_lookup(params, "dir") != NULL &&
		(self->directory == NULL || !g_path_is_absolute(self->directory)))
	{
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_FILENAME,
			_("That link names a directory that is not an absolute path."));
		return NULL;
	}
	return g_steal_pointer(&self);
}

static void
append_param(GString *out, const gchar *name, const gchar *value)
{
	g_autofree gchar *escaped = NULL;

	if (value == NULL || *value == '\0')
		return;
	escaped = g_uri_escape_string(value, NULL, FALSE);
	g_string_append_printf(out, "%c%s=%s", strchr(out->str, '?') != NULL ? '&' : '?', name, escaped);
}

gchar *
ai_gui_uri_format(const gchar *prompt, const gchar *provider, const gchar *model)
{
	GString *out = g_string_new(URI_SCHEME "://new");

	append_param(out, "prompt", prompt);
	append_param(out, "provider", provider);
	append_param(out, "model", model);
	return g_string_free(out, FALSE);
}

void
ai_gui_uri_free(AiGuiUri *self)
{
	if (self == NULL)
		return;
	g_free(self->prompt);
	g_free(self->provider);
	g_free(self->model);
	g_free(self->directory);
	g_free(self);
}
