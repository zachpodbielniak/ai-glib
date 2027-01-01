/*
 * ai-markup-math.c - A formula written with the characters a terminal has
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * A subset of TeX, turned into one line of Unicode (or one per row, for the
 * environments that have rows). All or nothing: a formula with a command
 * that is not here is not translated at all, because half a formula reads
 * as a different formula. The caller shows the source instead.
 */

#include "config.h"

#include <string.h>

#include "view/ai-markup-doc.h"

#define MATH_MAX_DEPTH (32)
#define MATH_MAX_SOURCE (8192)

typedef enum
{
	SYMBOL_ORDINARY = 0,
	SYMBOL_OPERATOR,        /* a space on each side */
	SYMBOL_FUNCTION,        /* a space before a letter that follows */
	SYMBOL_LARGE            /* a sum or an integral */
} SymbolClass;

typedef struct
{
	const gchar *name;
	const gchar *text;
	SymbolClass  kind;
} Symbol;

/* Sorted by nothing: about two hundred entries, looked up in a hash. */
static const Symbol SYMBOLS[] = {
	{ "alpha", "α", 0 }, { "beta", "β", 0 }, { "gamma", "γ", 0 }, { "delta", "δ", 0 },
	{ "epsilon", "ϵ", 0 }, { "varepsilon", "ε", 0 }, { "zeta", "ζ", 0 }, { "eta", "η", 0 },
	{ "theta", "θ", 0 }, { "vartheta", "ϑ", 0 }, { "iota", "ι", 0 }, { "kappa", "κ", 0 },
	{ "lambda", "λ", 0 }, { "mu", "μ", 0 }, { "nu", "ν", 0 }, { "xi", "ξ", 0 },
	{ "omicron", "ο", 0 }, { "pi", "π", 0 }, { "varpi", "ϖ", 0 }, { "rho", "ρ", 0 },
	{ "varrho", "ϱ", 0 }, { "sigma", "σ", 0 }, { "varsigma", "ς", 0 }, { "tau", "τ", 0 },
	{ "upsilon", "υ", 0 }, { "phi", "ϕ", 0 }, { "varphi", "φ", 0 }, { "chi", "χ", 0 },
	{ "psi", "ψ", 0 }, { "omega", "ω", 0 },
	{ "Gamma", "Γ", 0 }, { "Delta", "Δ", 0 }, { "Theta", "Θ", 0 }, { "Lambda", "Λ", 0 },
	{ "Xi", "Ξ", 0 }, { "Pi", "Π", 0 }, { "Sigma", "Σ", 0 }, { "Upsilon", "Υ", 0 },
	{ "Phi", "Φ", 0 }, { "Psi", "Ψ", 0 }, { "Omega", "Ω", 0 },
	{ "times", "×", SYMBOL_OPERATOR }, { "div", "÷", SYMBOL_OPERATOR },
	{ "cdot", "·", SYMBOL_OPERATOR }, { "pm", "±", SYMBOL_OPERATOR }, { "mp", "∓", SYMBOL_OPERATOR },
	{ "ast", "∗", SYMBOL_OPERATOR }, { "star", "⋆", SYMBOL_OPERATOR }, { "circ", "∘", SYMBOL_OPERATOR },
	{ "bullet", "∙", SYMBOL_OPERATOR }, { "oplus", "⊕", SYMBOL_OPERATOR },
	{ "ominus", "⊖", SYMBOL_OPERATOR }, { "otimes", "⊗", SYMBOL_OPERATOR },
	{ "odot", "⊙", SYMBOL_OPERATOR }, { "cap", "∩", SYMBOL_OPERATOR }, { "cup", "∪", SYMBOL_OPERATOR },
	{ "setminus", "∖", SYMBOL_OPERATOR }, { "wedge", "∧", SYMBOL_OPERATOR },
	{ "land", "∧", SYMBOL_OPERATOR }, { "vee", "∨", SYMBOL_OPERATOR }, { "lor", "∨", SYMBOL_OPERATOR },
	{ "leq", "≤", SYMBOL_OPERATOR }, { "le", "≤", SYMBOL_OPERATOR }, { "geq", "≥", SYMBOL_OPERATOR },
	{ "ge", "≥", SYMBOL_OPERATOR }, { "neq", "≠", SYMBOL_OPERATOR }, { "ne", "≠", SYMBOL_OPERATOR },
	{ "ll", "≪", SYMBOL_OPERATOR }, { "gg", "≫", SYMBOL_OPERATOR }, { "lt", "<", SYMBOL_OPERATOR },
	{ "gt", ">", SYMBOL_OPERATOR }, { "approx", "≈", SYMBOL_OPERATOR }, { "sim", "∼", SYMBOL_OPERATOR },
	{ "simeq", "≃", SYMBOL_OPERATOR }, { "cong", "≅", SYMBOL_OPERATOR }, { "equiv", "≡", SYMBOL_OPERATOR },
	{ "propto", "∝", SYMBOL_OPERATOR }, { "in", "∈", SYMBOL_OPERATOR }, { "notin", "∉", SYMBOL_OPERATOR },
	{ "ni", "∋", SYMBOL_OPERATOR }, { "subset", "⊂", SYMBOL_OPERATOR }, { "supset", "⊃", SYMBOL_OPERATOR },
	{ "subseteq", "⊆", SYMBOL_OPERATOR }, { "supseteq", "⊇", SYMBOL_OPERATOR },
	{ "perp", "⊥", SYMBOL_OPERATOR }, { "parallel", "∥", SYMBOL_OPERATOR }, { "mid", "|", SYMBOL_OPERATOR },
	{ "vdash", "⊢", SYMBOL_OPERATOR }, { "models", "⊨", SYMBOL_OPERATOR },
	{ "to", "→", SYMBOL_OPERATOR }, { "rightarrow", "→", SYMBOL_OPERATOR },
	{ "longrightarrow", "⟶", SYMBOL_OPERATOR }, { "leftarrow", "←", SYMBOL_OPERATOR },
	{ "gets", "←", SYMBOL_OPERATOR }, { "leftrightarrow", "↔", SYMBOL_OPERATOR },
	{ "Rightarrow", "⇒", SYMBOL_OPERATOR }, { "implies", "⟹", SYMBOL_OPERATOR },
	{ "Leftarrow", "⇐", SYMBOL_OPERATOR }, { "Leftrightarrow", "⇔", SYMBOL_OPERATOR },
	{ "iff", "⟺", SYMBOL_OPERATOR }, { "mapsto", "↦", SYMBOL_OPERATOR },
	{ "uparrow", "↑", 0 }, { "downarrow", "↓", 0 }, { "coloneqq", "≔", SYMBOL_OPERATOR },
	{ "infty", "∞", 0 }, { "partial", "∂", 0 }, { "nabla", "∇", 0 }, { "forall", "∀", 0 },
	{ "exists", "∃", 0 }, { "nexists", "∄", 0 }, { "emptyset", "∅", 0 }, { "varnothing", "∅", 0 },
	{ "neg", "¬", 0 }, { "lnot", "¬", 0 }, { "hbar", "ℏ", 0 }, { "ell", "ℓ", 0 }, { "Re", "ℜ", 0 },
	{ "Im", "ℑ", 0 }, { "aleph", "ℵ", 0 }, { "angle", "∠", 0 }, { "triangle", "△", 0 },
	{ "prime", "′", 0 }, { "dagger", "†", 0 }, { "degree", "°", 0 }, { "top", "⊤", 0 }, { "bot", "⊥", 0 },
	{ "therefore", "∴", SYMBOL_OPERATOR }, { "because", "∵", SYMBOL_OPERATOR },
	{ "ldots", "…", 0 }, { "dots", "…", 0 }, { "cdots", "⋯", 0 }, { "vdots", "⋮", 0 }, { "ddots", "⋱", 0 },
	{ "dotsc", "…", 0 }, { "dotsb", "⋯", 0 },
	{ "langle", "⟨", 0 }, { "rangle", "⟩", 0 }, { "lfloor", "⌊", 0 }, { "rfloor", "⌋", 0 },
	{ "lceil", "⌈", 0 }, { "rceil", "⌉", 0 }, { "lvert", "|", 0 }, { "rvert", "|", 0 },
	{ "vert", "|", 0 }, { "lVert", "‖", 0 }, { "rVert", "‖", 0 }, { "Vert", "‖", 0 },
	{ "lbrace", "{", 0 }, { "rbrace", "}", 0 }, { "lbrack", "[", 0 }, { "rbrack", "]", 0 },
	{ "backslash", "\\", 0 }, { "checkmark", "✓", 0 },
	{ "sum", "∑", SYMBOL_LARGE }, { "prod", "∏", SYMBOL_LARGE }, { "coprod", "∐", SYMBOL_LARGE },
	{ "int", "∫", SYMBOL_LARGE }, { "iint", "∬", SYMBOL_LARGE }, { "iiint", "∭", SYMBOL_LARGE },
	{ "oint", "∮", SYMBOL_LARGE }, { "bigcup", "⋃", SYMBOL_LARGE }, { "bigcap", "⋂", SYMBOL_LARGE },
	{ "bigoplus", "⨁", SYMBOL_LARGE }, { "bigotimes", "⨂", SYMBOL_LARGE },
	{ "sin", "sin", SYMBOL_FUNCTION }, { "cos", "cos", SYMBOL_FUNCTION }, { "tan", "tan", SYMBOL_FUNCTION },
	{ "cot", "cot", SYMBOL_FUNCTION }, { "sec", "sec", SYMBOL_FUNCTION }, { "csc", "csc", SYMBOL_FUNCTION },
	{ "arcsin", "arcsin", SYMBOL_FUNCTION }, { "arccos", "arccos", SYMBOL_FUNCTION },
	{ "arctan", "arctan", SYMBOL_FUNCTION }, { "sinh", "sinh", SYMBOL_FUNCTION },
	{ "cosh", "cosh", SYMBOL_FUNCTION }, { "tanh", "tanh", SYMBOL_FUNCTION },
	{ "log", "log", SYMBOL_FUNCTION }, { "ln", "ln", SYMBOL_FUNCTION }, { "lg", "lg", SYMBOL_FUNCTION },
	{ "exp", "exp", SYMBOL_FUNCTION }, { "min", "min", SYMBOL_FUNCTION }, { "max", "max", SYMBOL_FUNCTION },
	{ "sup", "sup", SYMBOL_FUNCTION }, { "inf", "inf", SYMBOL_FUNCTION }, { "lim", "lim", SYMBOL_FUNCTION },
	{ "limsup", "lim sup", SYMBOL_FUNCTION }, { "liminf", "lim inf", SYMBOL_FUNCTION },
	{ "det", "det", SYMBOL_FUNCTION }, { "dim", "dim", SYMBOL_FUNCTION }, { "ker", "ker", SYMBOL_FUNCTION },
	{ "deg", "deg", SYMBOL_FUNCTION }, { "gcd", "gcd", SYMBOL_FUNCTION }, { "arg", "arg", SYMBOL_FUNCTION },
	{ "Pr", "Pr", SYMBOL_FUNCTION }, { "hom", "hom", SYMBOL_FUNCTION },
	{ "argmin", "argmin", SYMBOL_FUNCTION }, { "argmax", "argmax", SYMBOL_FUNCTION },
	{ "bmod", "mod", SYMBOL_OPERATOR },
	{ "quad", "  ", 0 }, { "qquad", "    ", 0 }
};

/* Said and meaning nothing here: sizes, styles and placement. */
static const gchar * const IGNORED[] = {
	"displaystyle", "textstyle", "scriptstyle", "limits", "nolimits", "nonumber", "notag",
	"big", "Big", "bigg", "Bigg", "bigl", "bigr", "Bigl", "Bigr", "biggl", "biggr", "Biggl", "Biggr",
	"bigm", "Bigm", "rm", "bf", "it", "centering", NULL
};

static const gchar * const TEXT_COMMANDS[] = {
	"text", "textrm", "textbf", "textit", "textsf", "texttt", "mbox", "operatorname", NULL
};

static const gchar * const LETTER_COMMANDS[] = {
	"mathrm", "mathbf", "mathit", "mathsf", "mathtt", "mathcal", "mathscr", "mathfrak",
	"boldsymbol", "bm", "boxed", "pmb", "ensuremath", "mathop", "mathbin", "mathrel", NULL
};

static const struct
{
	const gchar *name;
	const gchar *mark;
} ACCENTS[] = {
	{ "hat", "\xcc\x82" }, { "widehat", "\xcc\x82" }, { "bar", "\xcc\x84" }, { "overline", "\xcc\x85" },
	{ "tilde", "\xcc\x83" }, { "widetilde", "\xcc\x83" }, { "vec", "\xe2\x83\x97" }, { "dot", "\xcc\x87" },
	{ "ddot", "\xcc\x88" }, { "check", "\xcc\x8c" }, { "breve", "\xcc\x86" }, { "underline", "\xcc\xb2" }
};

static const gchar SUPER_FROM[] = "0123456789+-−=()abcdefghijklmnoprstuvwxyzABDEGHIJKLMNOPRTUVWβγδθϕφχ′*∗⊤∘°";
static const gchar SUPER_TO[] = "⁰¹²³⁴⁵⁶⁷⁸⁹⁺⁻⁻⁼⁽⁾ᵃᵇᶜᵈᵉᶠᵍʰⁱʲᵏˡᵐⁿᵒᵖʳˢᵗᵘᵛʷˣʸᶻᴬᴮᴰᴱᴳᴴᴵᴶᴷᴸᴹᴺᴼᴾᴿᵀᵁⱽᵂᵝᵞᵟᶿᶲᵠᵡ′**ᵀ°°";
static const gchar SUB_FROM[] = "0123456789+-−=()aehijklmnoprstuvxβγρφχ";
static const gchar SUB_TO[] = "₀₁₂₃₄₅₆₇₈₉₊₋₋₌₍₎ₐₑₕᵢⱼₖₗₘₙₒₚᵣₛₜᵤᵥₓᵦᵧᵨᵩᵪ";

typedef struct
{
	const gchar *p;
	const gchar *end;
	guint        depth;
	guint        compact;   /* inside a script: no spaces round operators */
	gboolean     failed;
} Math;

static void
parse_list(Math *math, GString *out, gchar stop, const gchar *environment);

static const Symbol *
find_symbol(const gchar *name)
{
	static gsize once = 0;
	static GHashTable *table = NULL;

	if (g_once_init_enter(&once))
	{
		guint i;

		table = g_hash_table_new(g_str_hash, g_str_equal);
		for (i = 0; i < G_N_ELEMENTS(SYMBOLS); i++)
			g_hash_table_insert(table, (gpointer)SYMBOLS[i].name, (gpointer)&SYMBOLS[i]);
		g_once_init_leave(&once, 1);
	}
	return g_hash_table_lookup(table, name);
}

/* @text with every character taken from one alphabet to another, or NULL
 * when one of them is not there. */
static gchar *
translate(const gchar *text, const gchar *from, const gchar *to)
{
	g_autoptr(GString) out = g_string_new(NULL);
	const gchar *p;

	for (p = text; *p != '\0'; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);
		const gchar *f = from;
		const gchar *t = to;

		if (c == ' ')
			continue;
		while (*f != '\0' && g_utf8_get_char(f) != c)
		{
			f = g_utf8_next_char(f);
			t = g_utf8_next_char(t);
		}
		if (*f == '\0')
			return NULL;
		g_string_append_unichar(out, g_utf8_get_char(t));
	}
	return g_string_free(g_steal_pointer(&out), FALSE);
}

static gboolean
is_simple(const gchar *text)
{
	const gchar *p;
	const gchar *last = NULL;
	gint level = 0;

	/* A root has brackets of its own when it needs them. */
	if (g_str_has_prefix(text, "√"))
		text += strlen("√");
	for (p = text; *p != '\0'; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);

		if (!g_unichar_isalnum(c) && !g_unichar_ismark(c) && c != '.' && c != 0x2032 &&
		    c != 0x221e && c != 0x2202 && c != 0x2207)
			break;
	}
	if (*p == '\0')
		return TRUE;
	/* Already inside one pair of brackets. */
	if (text[0] != '(')
		return FALSE;
	for (p = text; *p != '\0'; p++)
	{
		if (*p == '(')
			level++;
		else if (*p == ')' && --level == 0 && last == NULL)
			last = p;
	}
	return last != NULL && last[1] == '\0';
}

static void
append_grouped(GString *out, const gchar *text)
{
	if (is_simple(text))
		g_string_append(out, text);
	else
		g_string_append_printf(out, "(%s)", text);
}

static gboolean
ends_in_space(GString *out)
{
	return out->len == 0 || out->str[out->len - 1] == ' ' || out->str[out->len - 1] == '\n';
}

static void
append_operator(Math *math, GString *out, const gchar *text)
{
	gboolean unary = out->len == 0;

	if (out->len > 0)
	{
		const gchar *last = g_utf8_find_prev_char(out->str, out->str + out->len);
		gunichar c = last != NULL ? g_utf8_get_char(last) : 0;

		/* A minus after a bracket or another operator belongs to what
		 * follows it. */
		unary = c == '(' || c == '[' || c == '{' || c == '|' || c == ',' || c == '\n' ||
			(c == ' ' && out->len > 1 && strchr("-+=<>,", out->str[out->len - 2]) != NULL);
	}
	if (math->compact > 0 || (unary && (text[0] == '+' || text[0] == '-')))
	{
		g_string_append(out, text);
		return;
	}
	if (!ends_in_space(out))
		g_string_append_c(out, ' ');
	g_string_append(out, text);
	g_string_append_c(out, ' ');
}

static void
skip_space(Math *math)
{
	while (math->p < math->end && g_ascii_isspace(*math->p))
		math->p++;
}

/* The name after a backslash: letters, or one other character. */
static gchar *
read_command(Math *math)
{
	const gchar *start = math->p;

	while (math->p < math->end && g_ascii_isalpha(*math->p))
		math->p++;
	if (math->p == start && math->p < math->end)
		math->p = g_utf8_next_char(math->p);
	else if (math->p < math->end && *math->p == '*')
		math->p++;
	return g_strndup(start, (gsize)(math->p - start));
}

/* The braces after a command, unread: \text{...}, \begin{...}. */
static gchar *
read_braced(Math *math)
{
	const gchar *start;
	guint level = 1;

	skip_space(math);
	if (math->p >= math->end || *math->p != '{')
	{
		math->failed = TRUE;
		return g_strdup("");
	}
	start = ++math->p;
	while (math->p < math->end)
	{
		if (*math->p == '{')
			level++;
		else if (*math->p == '}' && --level == 0)
		{
			gchar *text = g_strndup(start, (gsize)(math->p - start));

			math->p++;
			return text;
		}
		math->p++;
	}
	math->failed = TRUE;
	return g_strdup("");
}

static void
parse_one(Math *math, GString *out);

/* One argument: a group, a command, or one character. */
static gchar *
parse_argument(Math *math)
{
	g_autoptr(GString) out = g_string_new(NULL);

	skip_space(math);
	if (math->p >= math->end || *math->p == '}' || *math->p == '&')
		math->failed = TRUE;
	else if (*math->p == '{')
	{
		math->p++;
		parse_list(math, out, '}', NULL);
	}
	else
		parse_one(math, out);
	while (out->len > 0 && out->str[out->len - 1] == ' ')
		g_string_truncate(out, out->len - 1);
	return g_string_free(g_steal_pointer(&out), FALSE);
}

static void
parse_script(Math *math, GString *out, gboolean above)
{
	g_autofree gchar *argument = NULL;
	g_autofree gchar *small = NULL;

	math->compact++;
	argument = parse_argument(math);
	math->compact--;
	while (out->len > 0 && out->str[out->len - 1] == ' ')
		g_string_truncate(out, out->len - 1);
	small = above ? translate(argument, SUPER_FROM, SUPER_TO) : translate(argument, SUB_FROM, SUB_TO);
	if (small != NULL)
	{
		g_string_append(out, small);
		return;
	}
	/* `e^(iπ)`, not `e^iπ`, which is something else. */
	g_string_append_c(out, above ? '^' : '_');
	if (g_utf8_strlen(argument, -1) == 1 || argument[0] == '(')
		append_grouped(out, argument);
	else
		g_string_append_printf(out, "(%s)", argument);
}

static void
parse_environment(Math *math, GString *out)
{
	static const gchar * const ROWS[] = {
		"aligned", "align", "align*", "gather", "gather*", "gathered", "equation", "equation*",
		"split", "multline", "multline*", "cases", NULL
	};
	static const struct
	{
		const gchar *name;
		const gchar *open;
		const gchar *close;
	} MATRICES[] = {
		{ "matrix", "", "" }, { "pmatrix", "(", ")" }, { "bmatrix", "[", "]" },
		{ "Bmatrix", "{", "}" }, { "vmatrix", "|", "|" }, { "Vmatrix", "‖", "‖" },
		{ "smallmatrix", "", "" }
	};
	g_autofree gchar *name = read_braced(math);
	g_autoptr(GString) body = g_string_new(NULL);
	guint i;

	if (math->failed)
		return;
	parse_list(math, body, '\0', name);
	while (body->len > 0 && g_ascii_isspace(body->str[body->len - 1]))
		g_string_truncate(body, body->len - 1);
	if (g_strv_contains(ROWS, name))
	{
		if (g_str_equal(name, "cases"))
		{
			g_auto(GStrv) lines = g_strsplit(body->str, "\n", -1);

			g_string_append(out, "{ ");
			for (i = 0; lines[i] != NULL; i++)
				g_string_append_printf(out, "%s%s", i > 0 ? "; " : "", g_strstrip(lines[i]));
			g_string_append(out, " }");
			return;
		}
		g_string_append(out, body->str);
		return;
	}
	for (i = 0; i < G_N_ELEMENTS(MATRICES); i++)
		if (g_str_equal(name, MATRICES[i].name))
		{
			g_auto(GStrv) lines = g_strsplit(body->str, "\n", -1);
			guint j;

			g_string_append(out, MATRICES[i].open);
			for (j = 0; lines[j] != NULL; j++)
				g_string_append_printf(out, "%s%s", j > 0 ? "; " : "", g_strstrip(lines[j]));
			g_string_append(out, MATRICES[i].close);
			return;
		}
	math->failed = TRUE;
}

static void
append_double_struck(GString *out, const gchar *text)
{
	static const gchar FROM[] = "CHNPQRZ";
	static const gunichar TO[] = { 0x2102, 0x210d, 0x2115, 0x2119, 0x211a, 0x211d, 0x2124 };
	const gchar *p;

	for (p = text; *p != '\0'; p++)
	{
		const gchar *at = strchr(FROM, *p);

		if (at != NULL)
			g_string_append_unichar(out, TO[at - FROM]);
		else if (g_ascii_isupper(*p))
			g_string_append_unichar(out, 0x1d538 + (gunichar)(*p - 'A'));
		else
			g_string_append_c(out, *p);
	}
}

static void
parse_command(Math *math, GString *out)
{
	g_autofree gchar *name = read_command(math);
	const Symbol *symbol;
	guint i;

	if (name[0] == '\0')
	{
		math->failed = TRUE;
		return;
	}
	if (!g_ascii_isalpha(name[0]))
	{
		if (strchr(",;: ", name[0]) != NULL)
		{
			if (!ends_in_space(out) && math->compact == 0)
				g_string_append_c(out, ' ');
		}
		else if (name[0] == '\\')
			g_string_append_c(out, '\n');
		else if (name[0] == '|')
			g_string_append(out, "‖");
		else if (strchr("{}%$#&_", name[0]) != NULL)
			g_string_append(out, name);
		else if (name[0] != '!')
			math->failed = TRUE;
		return;
	}
	symbol = find_symbol(name);
	if (symbol != NULL)
	{
		if (symbol->kind == SYMBOL_OPERATOR)
			append_operator(math, out, symbol->text);
		else if (symbol->kind == SYMBOL_ORDINARY)
			g_string_append(out, symbol->text);
		else
		{
			if (symbol->kind == SYMBOL_FUNCTION && out->len > 0 &&
			    g_unichar_isalnum(g_utf8_get_char(g_utf8_find_prev_char(out->str, out->str + out->len))))
				g_string_append_c(out, ' ');
			g_string_append(out, symbol->text);
			/* Its own scripts first, then a space before what it acts on. */
			skip_space(math);
			while (math->p < math->end && (*math->p == '_' || *math->p == '^') && !math->failed)
			{
				gboolean above = *math->p++ == '^';

				parse_script(math, out, above);
				skip_space(math);
			}
			if (math->p < math->end && strchr("()[]{}|,.^_&", *math->p) == NULL && math->compact == 0)
				g_string_append_c(out, ' ');
		}
		return;
	}
	if (g_strv_contains(IGNORED, name))
		return;
	if (g_str_equal(name, "left") || g_str_equal(name, "right") || g_str_equal(name, "middle"))
	{
		/* An invisible bracket. */
		skip_space(math);
		if (math->p < math->end && *math->p == '.')
			math->p++;
		return;
	}
	if (g_strv_contains(TEXT_COMMANDS, name) || g_str_equal(name, "operatorname*"))
	{
		g_autofree gchar *text = read_braced(math);

		if (strchr(text, '\\') != NULL || strchr(text, '$') != NULL)
			math->failed = TRUE;
		g_string_append(out, text);
		if (g_str_has_prefix(name, "operatorname") && math->p < math->end && g_ascii_isspace(*math->p))
			g_string_append_c(out, ' ');
		return;
	}
	if (g_strv_contains(LETTER_COMMANDS, name))
	{
		g_autofree gchar *text = parse_argument(math);

		g_string_append(out, text);
		return;
	}
	if (g_str_equal(name, "mathbb") || g_str_equal(name, "mathds"))
	{
		g_autofree gchar *text = parse_argument(math);

		append_double_struck(out, text);
		return;
	}
	if (g_str_equal(name, "frac") || g_str_equal(name, "dfrac") || g_str_equal(name, "tfrac") ||
	    g_str_equal(name, "cfrac"))
	{
		g_autofree gchar *over = parse_argument(math);
		g_autofree gchar *under = math->failed ? g_strdup("") : parse_argument(math);

		append_grouped(out, over);
		g_string_append_c(out, '/');
		append_grouped(out, under);
		if (math->p < math->end && g_ascii_isalnum(*math->p) && math->compact == 0)
			g_string_append_c(out, ' ');
		return;
	}
	if (g_str_equal(name, "binom") || g_str_equal(name, "dbinom") || g_str_equal(name, "tbinom"))
	{
		g_autofree gchar *over = parse_argument(math);
		g_autofree gchar *under = math->failed ? g_strdup("") : parse_argument(math);

		g_string_append_printf(out, "C(%s, %s)", over, under);
		return;
	}
	if (g_str_equal(name, "sqrt"))
	{
		g_autofree gchar *index = NULL;
		g_autofree gchar *body = NULL;

		skip_space(math);
		if (math->p < math->end && *math->p == '[')
		{
			g_autoptr(GString) inner = g_string_new(NULL);

			math->p++;
			math->compact++;
			parse_list(math, inner, ']', NULL);
			math->compact--;
			index = translate(inner->str, SUPER_FROM, SUPER_TO);
			if (index == NULL)
				math->failed = TRUE;
		}
		if (math->failed)
			return;
		body = parse_argument(math);
		g_string_append_printf(out, "%s√", index != NULL ? index : "");
		if (g_utf8_strlen(body, -1) > 1 && is_simple(body) && body[0] != '(' &&
		    strspn(body, "0123456789.") != strlen(body))
			g_string_append_printf(out, "(%s)", body);
		else
			append_grouped(out, body);
		return;
	}
	if (g_str_equal(name, "pmod"))
	{
		g_autofree gchar *body = parse_argument(math);

		g_string_append_printf(out, "%s(mod %s)", ends_in_space(out) ? "" : " ", body);
		return;
	}
	if (g_str_equal(name, "tag") || g_str_equal(name, "label"))
	{
		g_autofree gchar *body = read_braced(math);

		if (name[0] == 't')
			g_string_append_printf(out, "  (%s)", body);
		return;
	}
	if (g_str_equal(name, "not"))
	{
		g_autofree gchar *body = parse_argument(math);

		g_strstrip(body);
		if (g_utf8_strlen(body, -1) != 1)
			math->failed = TRUE;
		g_string_append_printf(out, "%s%s\xcc\xb8 ", ends_in_space(out) ? "" : " ", body);
		return;
	}
	if (g_str_equal(name, "begin"))
	{
		parse_environment(math, out);
		return;
	}
	for (i = 0; i < G_N_ELEMENTS(ACCENTS); i++)
		if (g_str_equal(name, ACCENTS[i].name))
		{
			g_autofree gchar *body = parse_argument(math);
			glong length = g_utf8_strlen(body, -1);
			const gchar *p;

			/* Over a word only a line can be drawn letter by letter. */
			if (length < 1 || (length > 1 && !g_str_has_suffix(name, "line")))
			{
				math->failed = TRUE;
				return;
			}
			for (p = body; *p != '\0'; p = g_utf8_next_char(p))
			{
				g_string_append_len(out, p, g_utf8_next_char(p) - p);
				g_string_append(out, ACCENTS[i].mark);
			}
			return;
		}
	math->failed = TRUE;
}

static void
parse_one(Math *math, GString *out)
{
	gchar c = *math->p;

	if (++math->depth > MATH_MAX_DEPTH)
	{
		math->failed = TRUE;
		math->depth--;
		return;
	}
	if (c == '\\')
	{
		math->p++;
		parse_command(math, out);
	}
	else if (c == '{')
	{
		math->p++;
		parse_list(math, out, '}', NULL);
	}
	else if (c == '^' || c == '_')
	{
		math->p++;
		parse_script(math, out, c == '^');
	}
	else if (c == '\'')
	{
		math->p++;
		g_string_append(out, "′");
	}
	else if (strchr("=<>+-", c) != NULL && c != '\0')
	{
		gchar text[2];

		text[0] = c;
		text[1] = '\0';
		math->p++;
		append_operator(math, out, text);
	}
	else if (c == '~' || g_ascii_isspace(c))
	{
		math->p++;
		if (!ends_in_space(out) && math->compact == 0)
			g_string_append_c(out, ' ');
	}
	else if (c == '&')
	{
		math->p++;
		if (!ends_in_space(out))
			g_string_append_c(out, ' ');
	}
	else if (c == '%' || c == '#' || c == '$' || c == '}')
		math->failed = TRUE;
	else
	{
		const gchar *next = g_utf8_next_char(math->p);

		g_string_append_len(out, math->p, next - math->p);
		if (c == ',' && math->compact == 0)
			g_string_append_c(out, ' ');
		math->p = next;
	}
	math->depth--;
}

/* Everything up to @stop, or up to \end{@environment}, or the end. */
static void
parse_list(Math *math, GString *out, gchar stop, const gchar *environment)
{
	while (math->p < math->end && !math->failed)
	{
		if (stop != '\0' && *math->p == stop)
		{
			math->p++;
			return;
		}
		if (environment != NULL && math->end - math->p >= 5 && strncmp(math->p, "\\end{", 5) == 0)
		{
			g_autofree gchar *name = NULL;

			math->p += 4;
			name = read_braced(math);
			if (g_strcmp0(name, environment) != 0)
				math->failed = TRUE;
			return;
		}
		parse_one(math, out);
	}
	if (stop != '\0' || environment != NULL)
		math->failed = TRUE;
}

/**
 * ai_markup_math_to_text:
 * @tex: TeX source, without the dollar signs round it
 *
 * Writes a formula with Unicode characters: Greek letters, operators,
 * fractions as `a/b`, superscripts and subscripts, roots, sums, and the
 * environments with rows, one line per row.
 *
 * %NULL is the answer for anything it does not know in full, so a formula is
 * either shown right or shown as its source.
 *
 * Returns: (transfer full) (nullable): the text, or %NULL
 */
gchar *
ai_markup_math_to_text(const gchar *tex)
{
	g_autoptr(GString) out = NULL;
	g_auto(GStrv) lines = NULL;
	Math math = { NULL, NULL, 0, 0, FALSE };
	guint i;

	g_return_val_if_fail(tex != NULL, NULL);

	if (strlen(tex) > MATH_MAX_SOURCE || !g_utf8_validate(tex, -1, NULL))
		return NULL;
	out = g_string_new(NULL);
	math.p = tex;
	math.end = tex + strlen(tex);
	parse_list(&math, out, '\0', NULL);
	if (math.failed)
		return NULL;
	/* One space where there were several, none at either end of a row. */
	lines = g_strsplit(out->str, "\n", -1);
	g_string_truncate(out, 0);
	for (i = 0; lines[i] != NULL; i++)
	{
		g_strstrip(lines[i]);
		if (lines[i][0] == '\0')
			continue;
		if (out->len > 0)
			g_string_append_c(out, '\n');
		g_string_append(out, lines[i]);
	}
	if (out->len == 0)
		return NULL;
	return g_string_free(g_steal_pointer(&out), FALSE);
}
