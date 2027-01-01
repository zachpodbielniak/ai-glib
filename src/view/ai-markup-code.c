/*
 * ai-markup-code.c - Colours for a code block, from its words alone
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * A lexer for a handful of languages: enough to tell a keyword from a
 * string. A language server does better and replaces it when there is one.
 */

#include "config.h"

#include <string.h>

#include "view/ai-markup.h"
#include "view/ai-style-private.h"

typedef struct
{
	const gchar *names;
	const gchar *keywords;
	guint        flags;
} Language;

#define COMMENT_C (1)
#define COMMENT_HASH (2)
#define COMMENT_SEMI (4)
#define PYTHON_QUOTES (8)

static const Language LANGUAGES[] = {
	{ "c h cpp cc cxx", "auto break case const continue default do else enum extern for goto if inline return sizeof static struct switch typedef union unsigned signed volatile while int void char", COMMENT_C },
	{ "js javascript jsx ts typescript tsx", "async await break case catch class const continue default else export extends false finally for from function if import in let new null of return static super switch this throw true try typeof undefined var void while yield", COMMENT_C },
	{ "rs rust", "as async await break const continue else enum false fn for if impl in let loop match mod mut pub ref return self struct true type use where while", COMMENT_C },
	{ "go", "break case chan const continue default defer else fallthrough false for func go goto if import interface map nil package range return select struct switch true type var", COMMENT_C },
	{ "py python", "and as assert async await break class continue def del elif else except False finally for from global if import in is lambda None nonlocal not or pass raise return True try while with yield", COMMENT_HASH | PYTHON_QUOTES },
	{ "sh bash zsh shell", "case do done elif else esac export fi for function if in local return then until while", COMMENT_HASH },
	{ "el elisp lisp", "defun defmacro defvar let lambda if when unless cond progn quote setq nil t", COMMENT_SEMI }
};

static gboolean
word_in(const gchar *words, const gchar *word)
{
	const gchar *p = words;
	gsize        len = strlen(word);

	while (len > 0 && (p = strstr(p, word)) != NULL)
	{
		if ((p == words || p[-1] == ' ') && (p[len] == '\0' || p[len] == ' '))
			return TRUE;
		p++;
	}
	return FALSE;
}

static const Language *
language_for(const gchar *name)
{
	guint i;

	if (name == NULL || name[0] == '\0')
		return NULL;
	for (i = 0; i < G_N_ELEMENTS(LANGUAGES); i++)
		if (word_in(LANGUAGES[i].names, name))
			return &LANGUAGES[i];
	return NULL;
}

void
ai_markup_emit_code_internal(
	AiRenderedText *out,
	const gchar    *text,
	gsize           length,
	const gchar    *language
)
{
	const Language *lang = language_for(language);
	g_autofree gchar *slice = g_strndup(text, length);
	const gchar *p = slice;
	gboolean comment = FALSE;
	gchar quote = 0;
	gboolean triple = FALSE;
	guint flags = lang != NULL ? lang->flags : 0;

	while (*p != '\0')
	{
		const gchar *start = p;
		AiStyleTag tag = lang != NULL ? AI_STYLE_DEFAULT : AI_STYLE_CODE;

		if (lang == NULL)
			p += strlen(p);
		else if (quote == 0 && (comment || ((flags & COMMENT_C) && g_str_has_prefix(p, "/*"))))
		{
			const gchar *close;

			if (!comment)
				p += 2;
			close = strstr(p, "*/");
			comment = close == NULL;
			p = close != NULL ? close + 2 : p + strlen(p);
			tag = AI_STYLE_SYNTAX_COMMENT;
		}
		else if (quote == 0 && (((flags & COMMENT_C) && g_str_has_prefix(p, "//")) ||
		         ((flags & COMMENT_HASH) && *p == '#' && (p == slice || g_ascii_isspace(p[-1]))) ||
		         ((flags & COMMENT_SEMI) && *p == ';')))
		{
			const gchar *nl = strchr(p, '\n');

			p = nl != NULL ? nl : p + strlen(p);
			tag = AI_STYLE_SYNTAX_COMMENT;
		}
		else if (quote != 0 || *p == '"' || *p == '\'' || *p == '`')
		{
			if (quote == 0)
			{
				quote = *p++;
				triple = (flags & PYTHON_QUOTES) && p[0] == quote && p[1] == quote;
				if (triple)
					p += 2;
			}
			while (*p != '\0')
			{
				if (*p == '\\' && p[1] != '\0')
				{
					p = g_utf8_next_char(p + 1);
					continue;
				}
				if (*p == quote && (!triple || (p[1] == quote && p[2] == quote)))
				{
					p += triple ? 3 : 1;
					quote = 0;
					break;
				}
				p = g_utf8_next_char(p);
			}
			tag = AI_STYLE_SYNTAX_STRING;
		}
		else if (g_ascii_isdigit(*p))
		{
			while (g_ascii_isalnum(*p) || *p == '.' || *p == '_')
				p++;
			tag = AI_STYLE_SYNTAX_NUMBER;
		}
		else if (g_ascii_isalpha(*p) || *p == '_' || ((flags & COMMENT_C) && *p == '#'))
		{
			g_autofree gchar *word = NULL;
			const gchar *next;

			p++;
			while (g_ascii_isalnum(*p) || *p == '_')
				p++;
			word = g_strndup(start, (gsize)(p - start));
			next = p;
			while (g_ascii_isspace(*next))
				next++;
			if (*start == '#' || word_in(lang->keywords, word))
				tag = AI_STYLE_SYNTAX_KEYWORD;
			else if (g_ascii_isupper(*start))
				tag = AI_STYLE_SYNTAX_TYPE;
			else if (*next == '(')
				tag = AI_STYLE_SYNTAX_FUNCTION;
		}
		else
			p = g_utf8_next_char(p);
		if (p > start)
			ai_rendered_text_append_len_internal(out, start, (gsize)(p - start), tag);
	}
}
