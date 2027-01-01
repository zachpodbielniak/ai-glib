/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <ai-glib.h>
#include <string.h>

static AiRenderedText *
render(const gchar *source)
{
	g_autoptr(AiViewBlock) block = ai_view_text_block_new();

	ai_view_text_block_append(AI_VIEW_TEXT_BLOCK(block), source);
	return ai_view_block_render(block, 0);
}

static void
test_markdown_hides_markers(void)
{
	g_autoptr(AiRenderedText) rendered = render("# Title\n\nUse **bold** and `code`.\n- item\n");
	const gchar *text = ai_rendered_text_get_text(rendered);
	const gchar *title = strstr(text, "Title");
	const gchar *bold = strstr(text, "bold");
	const gchar *code = strstr(text, "code");

	g_assert_nonnull(title);
	g_assert_null(strstr(text, "#"));
	g_assert_null(strstr(text, "**"));
	g_assert_null(strchr(text, '`'));
	g_assert_cmpint(ai_rendered_text_get_tag_at(rendered, (guint)(title - text)), ==, AI_STYLE_HEADING);
	g_assert_nonnull(bold);
	g_assert_cmpint(ai_rendered_text_get_tag_at(rendered, (guint)(bold - text)), ==, AI_STYLE_STRONG);
	g_assert_nonnull(code);
	g_assert_cmpint(ai_rendered_text_get_tag_at(rendered, (guint)(code - text)), ==, AI_STYLE_CODE);
	g_assert_nonnull(strstr(text, "• item"));
}

/* What a streamed answer looks like between the fence line and the first
 * line of code. It was drawn for ever. */
static void
test_fence_line_is_the_end(void)
{
	const gchar *cases[] = { "```python\n", "text\n~~~\n", "```c\nint x;\n```\n```c\n",
		"#+title: t\n#+BEGIN_SRC c\n", "```", "```c", "```\n",
		"```\nint x;", "#+title: t\n#+BEGIN_SRC\n", NULL };
	guint i;

	for (i = 0; cases[i] != NULL; i++)
	{
		g_autoptr(AiRenderedText) rendered = render(cases[i]);

		g_assert_nonnull(ai_rendered_text_get_text(rendered));
	}
}

static void
test_markdown_fence_is_highlighted(void)
{
	g_autoptr(AiRenderedText) rendered = render("```c\nint x;\n```\n");
	const gchar *text = ai_rendered_text_get_text(rendered);
	const gchar *keyword = strstr(text, "int");

	g_assert_nonnull(keyword);
	g_assert_null(strstr(text, "```"));
	g_assert_cmpint(ai_rendered_text_get_tag_at(rendered, (guint)(keyword - text)), ==, AI_STYLE_SYNTAX_KEYWORD);
}

static void
test_unclosed_bold_stays_literal(void)
{
	g_autoptr(AiRenderedText) rendered = render("**still typing");

	g_assert_cmpstr(ai_rendered_text_get_text(rendered), ==, "**still typing");
}

static void
test_org_hides_markers(void)
{
	g_autoptr(AiRenderedText) rendered = render(
		"* Heading\n*bold* and /slant/ and =code=\n"
		"#+BEGIN_SRC python\ndef f():\n    return 1\n#+END_SRC\n");
	const gchar *text = ai_rendered_text_get_text(rendered);
	const gchar *heading = strstr(text, "Heading");
	const gchar *bold = strstr(text, "bold");
	const gchar *code = strstr(text, "code");
	const gchar *keyword = strstr(text, "def");

	g_assert_nonnull(heading);
	g_assert_cmpint(ai_rendered_text_get_tag_at(rendered, (guint)(heading - text)), ==, AI_STYLE_HEADING);
	g_assert_nonnull(bold);
	g_assert_cmpint(ai_rendered_text_get_tag_at(rendered, (guint)(bold - text)), ==, AI_STYLE_STRONG);
	g_assert_nonnull(code);
	g_assert_cmpint(ai_rendered_text_get_tag_at(rendered, (guint)(code - text)), ==, AI_STYLE_CODE);
	g_assert_nonnull(keyword);
	g_assert_cmpint(ai_rendered_text_get_tag_at(rendered, (guint)(keyword - text)), ==, AI_STYLE_SYNTAX_KEYWORD);
	g_assert_null(strstr(text, "#+BEGIN"));
	g_assert_null(strstr(text, "*bold*"));
	g_assert_null(strstr(text, "/slant/"));
}

/* ================================================================
 * The same text at every width
 * ================================================================ */

static AiRenderedText *
render_at(const gchar *source, guint width)
{
	g_autoptr(AiMarkupDoc) doc = ai_markup_doc_new(source);

	return ai_markup_doc_render(doc, width);
}

static void
assert_rendered(const gchar *source, guint width, const gchar *expected)
{
	g_autoptr(AiRenderedText) rendered = render_at(source, width);

	g_assert_cmpstr(ai_rendered_text_get_text(rendered), ==, expected);
}

/* Sorted, apart, not empty, in range, and never through a character. */
static void
assert_spans(AiRenderedText *rendered)
{
	const gchar *text = ai_rendered_text_get_text(rendered);
	guint length = ai_rendered_text_get_length(rendered);
	guint end = 0;
	guint start;
	guint len;
	guint i;
	AiStyleTag tag;

	g_assert_true(g_utf8_validate(text, -1, NULL));
	g_assert_cmpuint(strlen(text), ==, length);
	for (i = 0; ai_rendered_text_get_span(rendered, i, &start, &len, &tag); i++)
	{
		g_assert_cmpuint(start, >=, end);
		g_assert_cmpuint(len, >, 0);
		g_assert_cmpuint(start + len, <=, length);
		g_assert_cmpint(tag, !=, AI_STYLE_DEFAULT);
		g_assert_cmpint(tag, <, AI_STYLE_N_TAGS);
		g_assert_cmpint(((guchar)text[start] & 0xc0), !=, 0x80);
		g_assert_cmpint(((guchar)text[start + len] & 0xc0), !=, 0x80);
		end = start + len;
	}
	end = 0;
	for (i = 0; ai_rendered_text_get_link(rendered, i, &start, &len, NULL); i++)
	{
		g_assert_cmpuint(start, >=, end);
		g_assert_cmpuint(len, >, 0);
		g_assert_cmpuint(start + len, <=, length);
		end = start + len;
	}
}

static void
assert_fits(AiRenderedText *rendered, guint width)
{
	g_auto(GStrv) lines = g_strsplit(ai_rendered_text_get_text(rendered), "\n", -1);
	guint i;

	for (i = 0; lines[i] != NULL; i++)
		if (ai_style_text_width(lines[i]) > width)
			g_error("%u columns in %u: \"%s\"", ai_style_text_width(lines[i]), width, lines[i]);
}

static AiStyleTag
tag_of(AiRenderedText *rendered, const gchar *needle)
{
	const gchar *text = ai_rendered_text_get_text(rendered);
	const gchar *at = strstr(text, needle);

	if (at == NULL)
		g_error("\"%s\" is not in \"%s\"", needle, text);
	return ai_rendered_text_get_tag_at(rendered, (guint)(at - text));
}

/* ================================================================
 * Tables
 * ================================================================ */

static void
test_table_columns(void)
{
	assert_rendered(
		"before\n\n| Name | Count |\n|:-----|------:|\n| one | 1 |\n| **seventeen** | 17 |\n\nafter\n", 0,
		"before\n\n"
		" Name      │ Count\n"
		"───────────┼───────\n"
		" one       │     1\n"
		" seventeen │    17\n"
		"\nafter\n");
}

static void
test_table_cells(void)
{
	g_autoptr(AiRenderedText) rendered = render_at(
		"a | b\n--|--\n`x\\|y` | [docs](https://example.org/a)\nline<br>two | \\*not\n", 0);

	g_assert_cmpstr(ai_rendered_text_get_text(rendered), ==,
		" a    │ b\n"
		"──────┼──────\n"
		" x|y  │ docs\n"
		" line │ *not\n"
		" two  │\n");
	g_assert_cmpint(tag_of(rendered, "x|y"), ==, AI_STYLE_CODE);
	g_assert_cmpint(tag_of(rendered, "docs"), ==, AI_STYLE_LINK);
	g_assert_cmpint(tag_of(rendered, "a "), ==, AI_STYLE_STRONG);
	g_assert_cmpint(tag_of(rendered, "line"), ==, AI_STYLE_GRID);
	g_assert_cmpint(tag_of(rendered, "┼"), ==, AI_STYLE_RULE);
}

static void
test_table_wide_characters(void)
{
	assert_rendered("| 名前 | x |\n|---|:-:|\n| 東京タワー | 🎉 |\n| é | ab |\n", 0,
		" 名前       │ x\n"
		"────────────┼────\n"
		" 東京タワー │ 🎉\n"
		" é          │ ab\n");
}

static void
test_table_fits(void)
{
	static const gchar source[] =
		"| Key | What it does |\n|---|---|\n"
		"| q | closes the window and everything that was open in it |\n"
		"| 名 | 東京タワーは高い建物です |\n";
	guint width;

	for (width = 1; width < 90; width++)
	{
		g_autoptr(AiRenderedText) rendered = render_at(source, width);

		assert_spans(rendered);
		if (width >= 2)
			assert_fits(rendered, width);
	}
	/* The narrow column stays whole and the wide one gives way. */
	assert_rendered("| Key | What |\n|---|---|\n| q | close the window now |\n", 20,
		" Key │ What\n"
		"─────┼──────────────\n"
		" q   │ close the\n"
		"     │ window now\n");
	/* Too narrow for two columns. */
	assert_rendered("| Key | What |\n|---|---|\n| q | close |\n| r | run |\n", 11,
		"Key: q\nWhat: close\n───────────\nKey: r\nWhat: run\n");
}

static void
test_table_org(void)
{
	g_autoptr(AiMarkupDoc) doc = ai_markup_doc_new(
		"#+title: t\n|------+---|\n| Name | N |\n|------+---|\n| a | 1 |\n| b | 22 |\n|------+---|\n| all | 23 |\n");
	g_autoptr(AiRenderedText) rendered = ai_markup_doc_render(doc, 0);

	g_assert_true(ai_markup_doc_is_org(doc));
	g_assert_cmpstr(ai_rendered_text_get_text(rendered), ==,
		"#+title: t\n"
		" Name │  N\n"
		"──────┼────\n"
		" a    │  1\n"
		" b    │ 22\n"
		"──────┼────\n"
		" all  │ 23\n");
}

/* A bar in a sentence is not a table, and a short row is not an error. */
static void
test_table_not(void)
{
	assert_rendered("either a | b\nor c\n", 0, "either a | b\nor c\n");
	assert_rendered("| a | b |\n|---|---|\n| 1 |\n| 1 | 2 | 3 |\n", 0,
		" a │ b │\n───┼───┼───\n 1 │   │\n 1 │ 2 │ 3\n");
}

static void
test_table_model(void)
{
	static const gchar source[] = "x\n\n| A | B |\n|:--|--:|\n| *one* | 2 |\n";
	g_autoptr(AiMarkupDoc) doc = ai_markup_doc_new(source);
	AiMarkupBlock *table = ai_markup_doc_get_block(doc, 1);
	g_autoptr(AiRenderedText) cell = NULL;
	g_autofree gchar *text = NULL;
	guint start = 0;
	guint len = 0;

	g_assert_cmpuint(ai_markup_doc_get_n_blocks(doc), ==, 2);
	g_assert_cmpint(ai_markup_block_get_kind(table), ==, AI_MARKUP_TABLE);
	g_assert_cmpuint(ai_markup_block_get_n_rows(table), ==, 2);
	g_assert_cmpuint(ai_markup_block_get_n_columns(table), ==, 2);
	g_assert_cmpuint(ai_markup_block_get_n_header_rows(table), ==, 1);
	g_assert_cmpint(ai_markup_block_get_align(table, 1), ==, AI_MARKUP_ALIGN_RIGHT);
	g_assert_true(ai_markup_block_get_cell_range(table, 1, 0, &start, &len));
	g_assert_cmpint(strncmp(source + start, "*one*", len), ==, 0);
	g_assert_cmpuint(len, ==, 5);
	g_assert_false(ai_markup_block_get_cell_range(table, 1, 2, NULL, NULL));
	cell = ai_markup_doc_render_cell(doc, 1, 1, 0);
	g_assert_cmpstr(ai_rendered_text_get_text(cell), ==, "one");
	g_assert_null(ai_markup_doc_render_cell(doc, 0, 0, 0));
	ai_markup_block_get_range(table, &start, &len);
	text = g_strndup(source + start, len);
	g_assert_cmpstr(text, ==, "| A | B |\n|:--|--:|\n| *one* | 2 |");
}

/* ================================================================
 * Prose
 * ================================================================ */

static void
test_lists(void)
{
	g_autoptr(AiRenderedText) rendered = NULL;

	assert_rendered("- one\n  - two\n    - three\n1. first\n10) tenth\n", 0,
		"• one\n  ◦ two\n    ▪ three\n1. first\n10) tenth\n");
	/* A long item continues under its text, a long quotation behind its bar. */
	assert_rendered("- alpha beta gamma\n", 12, "• alpha beta\n  gamma\n");
	assert_rendered("> alpha beta gamma\n", 12, "│ alpha beta\n│ gamma\n");
	assert_rendered("- a\n  b\n\n  c\n", 0, "• a\n  b\n\n  c\n");
	rendered = render_at("- [ ] open\n- [x] done\n- [link](x) not a task\n", 0);
	g_assert_cmpstr(ai_rendered_text_get_text(rendered), ==, "☐ open\n☑ done\n• link not a task\n");
	g_assert_cmpint(tag_of(rendered, "☑"), ==, AI_STYLE_TODO_DONE);
}

static void
test_quotes_and_rules(void)
{
	assert_rendered("> a\n>\n> > b\n\n---\n", 10, "│ a\n│\n│ │ b\n\n──────────\n");
	assert_rendered("> [!NOTE]\n> ```c\n> int x;\n> ```\n", 0, "│ NOTE\n│ int x;\n");
	assert_rendered("1. do\n   ```sh\n   ls -l\n     x\n   ```\n2. done\n", 0,
		"1. do\n   ls -l\n     x\n2. done\n");
}

static void
test_inline(void)
{
	g_autoptr(AiRenderedText) rendered = render_at(
		"~~gone~~ *slanted* ***both*** snake_case_name 2*3*4 \\*raw\\* a &lt; b ``x`y``\n", 0);

	g_assert_cmpstr(ai_rendered_text_get_text(rendered), ==,
		"gone slanted both snake_case_name 2*3*4 *raw* a < b x`y\n");
	g_assert_cmpint(tag_of(rendered, "gone"), ==, AI_STYLE_STRIKE);
	g_assert_cmpint(tag_of(rendered, "slanted"), ==, AI_STYLE_EMPHASIS);
	g_assert_cmpint(tag_of(rendered, "both"), ==, AI_STYLE_STRONG);
	g_assert_cmpint(tag_of(rendered, "snake"), ==, AI_STYLE_DEFAULT);
	g_assert_cmpint(tag_of(rendered, "x`y"), ==, AI_STYLE_CODE);
}

static void
test_headings(void)
{
	g_autoptr(AiMarkupDoc) doc = ai_markup_doc_new("Top\n===\n## Two `code` ##\n### Three\n#no\n");
	g_autoptr(AiRenderedText) rendered = ai_markup_doc_render(doc, 0);

	g_assert_cmpstr(ai_rendered_text_get_text(rendered), ==, "Top\nTwo code\nThree\n#no\n");
	g_assert_cmpint(tag_of(rendered, "Top"), ==, AI_STYLE_HEADING);
	g_assert_cmpint(tag_of(rendered, "Two"), ==, AI_STYLE_HEADING);
	g_assert_cmpint(tag_of(rendered, "Three"), ==, AI_STYLE_SUBHEADING);
	g_assert_cmpuint(ai_markup_block_get_level(ai_markup_doc_get_block(doc, 0)), ==, 1);
	g_assert_cmpuint(ai_markup_block_get_level(ai_markup_doc_get_block(doc, 2)), ==, 3);
}

static void
assert_link(AiRenderedText *rendered, const gchar *label, const gchar *target)
{
	const gchar *text = ai_rendered_text_get_text(rendered);
	const gchar *at = strstr(text, label);

	g_assert_nonnull(at);
	g_assert_cmpstr(ai_rendered_text_get_link_at(rendered, (guint)(at - text)), ==, target);
}

static void
test_links(void)
{
	g_autoptr(AiRenderedText) rendered = render_at(
		"See [the page](https://a.example/x_(y) \"title\"), https://b.example/q?a=1_2. "
		"<https://c.example> ![shot](s.png) [ref][R] note[^1] [no](bad url\n\n"
		"[r]: https://d.example/\n[^1]: the note\n", 0);

	assert_link(rendered, "the page", "https://a.example/x_(y)");
	assert_link(rendered, "https://b", "https://b.example/q?a=1_2");
	assert_link(rendered, "https://c", "https://c.example");
	assert_link(rendered, "shot", "s.png");
	assert_link(rendered, "ref", "https://d.example/");
	assert_link(rendered, "[1]", "#1");
	assert_link(rendered, "See", NULL);
	g_assert_nonnull(strstr(ai_rendered_text_get_text(rendered), "[no](bad url"));
	g_assert_nonnull(strstr(ai_rendered_text_get_text(rendered), "\n[1] the note\n"));
	/* Broken over two lines it still goes to one place. */
	g_clear_pointer(&rendered, ai_rendered_text_unref);
	rendered = render_at("[alpha beta gamma](https://a.example)", 11);
	assert_link(rendered, "alpha", "https://a.example");
	assert_link(rendered, "gamma", "https://a.example");
}

static void
test_org_blocks(void)
{
	g_autoptr(AiRenderedText) rendered = render_at(
		"#+title: T\n* TODO Write [[https://a.example][this]]\n:PROPERTIES:\n:ID: x\n:END:\n"
		"- [X] done\n- term :: what\n+gone+ _under_ /usr/bin\n#+begin_quote\nwise\n#+end_quote\n: literal\n", 0);

	g_assert_cmpstr(ai_rendered_text_get_text(rendered), ==,
		"#+title: T\nTODO Write this\n:PROPERTIES:\n:ID: x\n:END:\n"
		"☑ done\n• term: what\ngone under /usr/bin\n│ wise\nliteral\n");
	assert_link(rendered, "this", "https://a.example");
	g_assert_cmpint(tag_of(rendered, "TODO"), ==, AI_STYLE_TODO_ACTIVE);
	/* Org shown in a Markdown answer does not turn the answer into Org. */
	g_clear_pointer(&rendered, ai_rendered_text_unref);
	rendered = render_at("```org\n** Heading\n#+BEGIN_SRC c\n```\n**bold**\n", 0);
	g_assert_cmpstr(ai_rendered_text_get_text(rendered), ==, "** Heading\n#+BEGIN_SRC c\nbold\n");
}

static void
test_blocks(void)
{
	static const AiMarkupKind KINDS[] = {
		AI_MARKUP_HEADING, AI_MARKUP_PARAGRAPH, AI_MARKUP_LIST_ITEM, AI_MARKUP_CODE, AI_MARKUP_MATH,
		AI_MARKUP_DIAGRAM, AI_MARKUP_IMAGE, AI_MARKUP_RULE, AI_MARKUP_FOOTNOTE, AI_MARKUP_META, AI_MARKUP_CODE
	};
	static const gchar source[] =
		"# H\npara\n1. item\n   ```Python\n   x = 1\n     y\n   ```\n$$\nx^2\n$$\n```mermaid\ngraph TD\nA-->B\n```\n"
		"![a b](pic.png)\n***\n[^n]: note\n[r]: https://x.example\n```c\nint";
	g_autoptr(AiMarkupDoc) doc = ai_markup_doc_new(source);
	g_autolist(AiMarkupBlock) blocks = ai_markup_doc_dup_blocks(doc);
	g_autofree gchar *code = NULL;
	AiMarkupBlock *block;
	GList *l;
	guint i;

	g_assert_cmpuint(g_list_length(blocks), ==, G_N_ELEMENTS(KINDS));
	for (l = blocks, i = 0; l != NULL; l = l->next, i++)
		g_assert_cmpint(ai_markup_block_get_kind(l->data), ==, KINDS[i]);
	block = ai_markup_doc_get_block(doc, 3);
	code = ai_markup_block_dup_content(block);
	g_assert_cmpstr(code, ==, "x = 1\n  y");
	g_assert_cmpstr(ai_markup_block_get_language(block), ==, "python");
	g_assert_cmpuint(ai_markup_block_get_indent(block), ==, 3);
	g_assert_true(ai_markup_block_get_complete(block));
	g_assert_cmpstr(ai_markup_block_get_target(ai_markup_doc_get_block(doc, 6)), ==, "pic.png");
	g_assert_false(ai_markup_block_get_complete(ai_markup_doc_get_block(doc, 10)));
	g_assert_null(ai_markup_doc_get_block(doc, 11));
}

/* ================================================================
 * Formulas
 * ================================================================ */

static void
test_math(void)
{
	static const struct
	{
		const gchar *tex;
		const gchar *text;
	} CASES[] = {
		{ "E = mc^2", "E = mc²" },
		{ "\\frac{a+b}{2}", "(a + b)/2" },
		{ "\\frac{1}{\\sqrt{2\\pi}}", "1/√(2π)" },
		{ "x_{i+1} \\leq y^{n-1}", "xᵢ₊₁ ≤ yⁿ⁻¹" },
		{ "\\sum_{i=1}^{n} i^2", "∑ᵢ₌₁ⁿ i²" },
		{ "\\int_0^\\infty e^{-x} dx", "∫₀^∞ e⁻ˣ dx" },
		{ "\\alpha\\beta \\to \\Omega", "αβ → Ω" },
		{ "e^{i\\theta}", "eⁱᶿ" },
		{ "x^{q}", "x^q" },
		{ "x^{qq+1}", "x^(qq+1)" },
		{ "e^{i\\pi} + 1", "e^(iπ) + 1" },
		{ "\\hat{x} \\in \\mathbb{R}", "x\xcc\x82 ∈ ℝ" },
		{ "\\sin x + \\log_2 n", "sin x + log₂ n" },
		{ "90^\\circ", "90°" },
		{ "\\text{if } x > 0", "if x > 0" },
		{ "\\left( \\frac{a}{b} \\right)", "( a/b )" },
		{ "\\begin{pmatrix} a & b \\\\ c & d \\end{pmatrix}", "(a b; c d)" },
		{ "\\begin{aligned} a &= b \\\\ &= c \\end{aligned}", "a = b\n= c" },
		{ "f'(x) = -1", "f′(x) = -1" },
		{ "\\sqrt[3]{8}", "³√8" },
		{ "\\binom{n}{k}", "C(n, k)" },
		/* not known in full, so not at all */
		{ "\\weird{x}", NULL }, { "\\frac{a}", NULL }, { "x^", NULL }, { "{x", NULL },
		{ "\\vec{abc}", NULL }, { "\\", NULL }, { "a \\begin{tikz} x \\end{tikz}", NULL }, { "", NULL },
		{ "x}", NULL }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(CASES); i++)
	{
		g_autofree gchar *text = ai_markup_math_to_text(CASES[i].tex);

		if (g_strcmp0(text, CASES[i].text) != 0)
			g_error("%s: \"%s\", not \"%s\"", CASES[i].tex, text != NULL ? text : "(source)",
			        CASES[i].text != NULL ? CASES[i].text : "(source)");
	}
}

static void
test_math_in_text(void)
{
	g_autoptr(AiRenderedText) rendered = render_at("so $x^2$ and \\(y_1\\) but $5 and $10, $HOME/$USER\n", 0);
	g_autoptr(AiMarkupDoc) doc = NULL;
	g_autofree gchar *tex = NULL;

	g_assert_cmpstr(ai_rendered_text_get_text(rendered), ==, "so x² and y₁ but $5 and $10, $HOME/$USER\n");
	g_assert_cmpint(tag_of(rendered, "x²"), ==, AI_STYLE_MATH);
	assert_rendered("$$\n\\frac{a}{b}\n$$\n", 0, "  a/b\n");
	assert_rendered("\\[ x^2 \\]\n", 0, "  x²\n");
	/* What is not known is shown as it was written. */
	assert_rendered("$$\\weird{x}$$\n", 0, "\\weird{x}\n");
	assert_rendered("a $\\weird{x}$ b\n", 0, "a $\\weird{x}$ b\n");
	doc = ai_markup_doc_new("$$ a\n+ b $$\n");
	g_assert_cmpint(ai_markup_block_get_kind(ai_markup_doc_get_block(doc, 0)), ==, AI_MARKUP_MATH);
	tex = ai_markup_block_dup_content(ai_markup_doc_get_block(doc, 0));
	g_assert_cmpstr(tex, ==, " a\n+ b ");
}

/* ================================================================
 * Diagrams
 * ================================================================ */

static void
assert_drawn(const gchar *source, guint width, const gchar *expected)
{
	g_autoptr(AiRenderedText) drawn = ai_markup_mermaid_render(source, width);

	if (drawn == NULL)
		g_error("not drawn: %s", source);
	assert_spans(drawn);
	if (width > 0)
		assert_fits(drawn, width);
	if (g_strcmp0(ai_rendered_text_get_text(drawn), expected) != 0)
		g_error("%s\n----\n%s\n---- not\n%s", source, ai_rendered_text_get_text(drawn), expected);
}

static void
test_flowchart(void)
{
	assert_drawn("graph TD\nA[Start] --> B{Is it ok?}\nB -->|Yes| C(Done)\nB -->|No| D[Fix it]\nD --> B\n", 0,
		"        ┌───────┐\n"
		"        │ Start │\n"
		"        └───────┘\n"
		"            │\n"
		"            ▼\n"
		"      ╱───────────╲\n"
		"      │ Is it ok? │\n"
		"      ╲───────────╱\n"
		"            │ ▲\n"
		"    ┌───────┴┐│\n"
		"    │        │└───┐\n"
		"    │        │    │\n"
		"   Yes      No    │\n"
		"    │        │    │\n"
		"    │        └──┐ │\n"
		"    ▼           ▼ │\n"
		"╭──────╮   ┌────────┐\n"
		"│ Done │   │ Fix it │\n"
		"╰──────╯   └────────┘");
	assert_drawn("graph LR; A-->B & C; B-->D; C-->D", 0,
		"         ┌───┐\n"
		"      ┌─▶│ B │─┐\n"
		"┌───┐ │  └───┘ │  ┌───┐\n"
		"│ A │─┤        ├─▶│ D │\n"
		"└───┘ │  ┌───┐ │  └───┘\n"
		"      └─▶│ C │─┘\n"
		"         └───┘");
	assert_drawn("flowchart LR\nA[\"東京\"] == go ==> B((Two)):::big -.-> C[[Sub]]\nclassDef big fill:#f00\n", 0,
		"┌──────┐          ╭─────╮   ╔═════╗\n"
		"│ 東京 │━━━ go ━━▶│ Two │┈┈▶║ Sub ║\n"
		"└──────┘          ╰─────╯   ╚═════╝");
	assert_drawn("graph LR\nA[a long name] --> B[another one]", 20,
		"┌─────────────┐\n"
		"│ a long name │\n"
		"└─────────────┘\n"
		"       │\n"
		"       ▼\n"
		"┌─────────────┐\n"
		"│ another one │\n"
		"└─────────────┘");
	assert_drawn("graph TD\nA-->E\nA-->C\nB-->E\nC-->E\nC-->F", 0,
		"    ┌───┐   ┌───┐\n"
		"    │ A │   │ B │\n"
		"    └───┘   └───┘\n"
		"      │       │\n"
		"    ┌─┴───┐   │\n"
		"    ▼     │   │\n"
		"  ┌───┐   │   │\n"
		"  │ C │   │   │\n"
		"  └───┘   │   │\n"
		"    │     │   │\n"
		"    │     └──┬┘\n"
		"  ┌─┴──────┐ │\n"
		"  ▼        ▼ ▼\n"
		"┌───┐   ┌─────┐\n"
		"│ F │   │  E  │\n"
		"└───┘   └─────┘");
	assert_drawn("graph BT\nA --- B\nC --x B\nA<-->D", 0,
		"┌───┐   ┌─────┐\n"
		"│ D │   │  B  │\n"
		"└───┘   └─────┘\n"
		"  ▲        │ ×\n"
		"  └───┐    │ │\n"
		"    ┌─┼────┘ │\n"
		"    │ ▼      │\n"
		" ┌─────┐   ┌───┐\n"
		" │  A  │   │ C │\n"
		" └─────┘   └───┘");
}

static void
test_sequence(void)
{
	assert_drawn("sequenceDiagram\nparticipant A as Alice\nparticipant B as 鈴木\nA->>B: Hello there\nB-->>A: Hi\nloop every minute\nB->>B: think\nend\nNote over A,B: done\nNote right of B: x", 0,
		"┌───────┐      ┌──────┐\n"
		"│ Alice │      │ 鈴木 │\n"
		"└───┬───┘      └───┬──┘\n"
		"    │ Hello there  │\n"
		"    ├─────────────▶│\n"
		"    │      Hi      │\n"
		"    │◀┈┈┈┈┈┈┈┈┈┈┈┈┈┤\n"
		"┄┄ loop every minute ┄┄┄┄┄┄┄┄┄┄┄\n"
		"    │              ├───┐ think\n"
		"    │              │◀──┘\n"
		"┄┄ end ┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄\n"
		"  ╭──────────────────╮\n"
		"  │       done       │\n"
		"  ╰──────────────────╯\n"
		"    │              │ ╭───╮\n"
		"    │              │ │ x │\n"
		"    │              │ ╰───╯\n"
		"    │              │");
	assert_drawn("sequenceDiagram\nA->>C: far\nC-xB: lost<br>again\nB->A:", 0,
		"┌───┐  ┌───┐    ┌───┐\n"
		"│ A │  │ C │    │ B │\n"
		"└─┬─┘  └─┬─┘    └─┬─┘\n"
		"  │ far  │        │\n"
		"  ├─────▶│        │\n"
		"  │      │  lost  │\n"
		"  │      │ again  │\n"
		"  │      ├───────×│\n"
		"  ├──────┼────────┤\n"
		"  │      │        │");
}

/* Anything that could be drawn wrong is not drawn. */
static void
test_diagram_refused(void)
{
	static const gchar * const CASES[] = {
		"", "pie\n\"a\": 1", "graph TD\nsubgraph x\nA-->B\nend", "graph TD\nA-->A", "graph TD\nA[open",
		"graph XY\nA-->B", "graph TD\nA-->", "%%{init: {}}%%\ngraph TD\nA-->B", "sequenceDiagram\nwhat is this",
		"sequenceDiagram", "graph TD\nA@{ shape: cyl }", "graph", "graphTD\nA-->B", "graph TD\nA -- text",
		"stateDiagram-v2\na --> b", NULL
	};
	g_autoptr(GString) many = g_string_new("graph TD\n");
	guint i;

	for (i = 0; CASES[i] != NULL; i++)
		if (ai_markup_mermaid_render(CASES[i], 0) != NULL)
			g_error("drawn: %s", CASES[i]);
	for (i = 0; i < 500; i++)
		g_string_append_printf(many, "n%u --> n%u\n", i, i + 1);
	g_assert_null(ai_markup_mermaid_render(many->str, 0));
	/* Too wide either way. */
	g_assert_null(ai_markup_mermaid_render("graph LR\nA[a long name in a box] --> B", 10));
	/* In a document its source is shown instead. */
	assert_rendered("```mermaid\npie\n```\n", 0, "pie\n");
	assert_rendered("```mermaid\ngraph TD\nA[a long name] --> B\n```\n", 12, "graph TD\nA[a long\nname] --> B\n");
}

/* ================================================================
 * Where it came from
 * ================================================================ */

static void
test_source_range(void)
{
	static const gchar source[] = "a **bold** word\n\n```c\nint x;\n```\n- item two\n";
	g_autoptr(AiRenderedText) rendered = render_at(source, 9);
	const gchar *text = ai_rendered_text_get_text(rendered);
	guint start = 0;
	guint len = 0;

	g_assert_true(ai_rendered_text_get_source_range(rendered, (guint)(strstr(text, "old") - text), 3, &start, &len));
	g_assert_cmpint(strncmp(source + start, "old", 3), ==, 0);
	g_assert_cmpuint(len, ==, 3);
	g_assert_true(ai_rendered_text_get_source_range(rendered, 0, (guint)(strstr(text, "word") + 4 - text), &start, &len));
	g_assert_cmpuint(start, ==, 0);
	g_assert_cmpuint(len, ==, strlen("a **bold** word"));
	g_assert_true(ai_rendered_text_get_source_range(rendered, (guint)(strstr(text, "x;") - text), 2, &start, &len));
	g_assert_cmpint(strncmp(source + start, "x;", 2), ==, 0);
	g_assert_false(ai_rendered_text_get_source_range(rendered, (guint)(strstr(text, "•") - text), 3, &start, &len));
	g_assert_false(ai_rendered_text_get_source_range(rendered, 0, 0, NULL, NULL));
	g_assert_false(ai_rendered_text_get_source_range(rendered, 9999, 4, NULL, NULL));
}

/* ================================================================
 * Everything at once
 * ================================================================ */

static const gchar * const PIECES[] = {
	"| a | b |\n", "|---|:-:|\n", "| 名 | 🎉🎉 |\n", "**bold", "**", "*", "_", "`", "```\n", "```c\n", "~~", "[x](",
	")", "[", "]", "(", "$x^2$", "$$\n", "$", "\\", "\\[", "\\frac{1}{2}", "> ", "- ", "  - [ ] ", "1. ", "# ", "### ",
	"\n", "\n\n", " ", "word ", "日本語", "é", "👩‍👩‍👧", "https://x.example/a_b ", "<br>", "&lt;", "---\n", "===\n",
	"#+begin_src c\n", "#+end_src\n", "* ", "** h\n", "|", "|-", "```mermaid\ngraph LR\nA-->|y|B\n```\n", "[^1]: ", "[^1]",
	"![i](j.png)\n", "\t", "\r\n", "#+begin_quote\n", "#+end_quote\n", "    ", "int main(void) { return 0; }\n"
};

static gchar *
random_document(GRand *rand)
{
	g_autoptr(GString) out = g_string_new(NULL);
	guint n = (guint)g_rand_int_range(rand, 1, 60);

	while (n-- > 0)
		g_string_append(out, PIECES[g_rand_int_range(rand, 0, G_N_ELEMENTS(PIECES))]);
	return g_string_free(g_steal_pointer(&out), FALSE);
}

static void
test_fuzz(void)
{
	static const guint WIDTHS[] = { 0, 1, 2, 3, 7, 20, 80 };
	g_autoptr(GRand) rand = g_rand_new_with_seed(0x7e57);
	guint round;

	for (round = 0; round < 3000; round++)
	{
		g_autofree gchar *source = random_document(rand);
		g_autoptr(AiMarkupDoc) doc = ai_markup_doc_new(source);
		guint size = (guint)strlen(source);
		guint end = 0;
		guint i;

		for (i = 0; i < ai_markup_doc_get_n_blocks(doc); i++)
		{
			AiMarkupBlock *block = ai_markup_doc_get_block(doc, i);
			g_autofree gchar *content = ai_markup_block_dup_content(block);
			guint start = 0;
			guint len = 0;

			ai_markup_block_get_range(block, &start, &len);
			g_assert_cmpuint(start, >=, end);
			g_assert_cmpuint(start + len, <=, size);
			end = start + len;
			g_assert_true(g_utf8_validate(content, -1, NULL));
			ai_markup_block_get_content_range(block, &start, &len);
			g_assert_cmpuint(start + len, <=, size);
			g_assert_true(g_utf8_validate(source + start, len, NULL));
			{
				g_autoptr(AiRenderedText) one = ai_markup_doc_render_block(doc, i, 20);

				assert_spans(one);
			}
		}
		for (i = 0; i < G_N_ELEMENTS(WIDTHS); i++)
		{
			g_autoptr(AiRenderedText) rendered = ai_markup_doc_render(doc, WIDTHS[i]);
			guint length = ai_rendered_text_get_length(rendered);
			guint k;

			assert_spans(rendered);
			/* Two columns are needed for a wide character. */
			if (WIDTHS[i] >= 2)
				assert_fits(rendered, WIDTHS[i]);
			for (k = 0; k < length; k += 7)
			{
				guint start = 0;
				guint len = 0;

				if (!ai_rendered_text_get_source_range(rendered, k, 5, &start, &len))
					continue;
				g_assert_cmpuint(start + len, <=, size);
			}
		}
	}
}

/* An answer arrives a few bytes at a time and is drawn at each of them. */
static void
test_streaming(void)
{
	static const gchar source[] =
		"# Plan\n\nHere is a **table**:\n\n| Name | 名 |\n|---|--:|\n| one | 1 |\n\n- [x] done\n  - `in`\n\n"
		"```c\nint x; /* 日本 */\n```\n\n$$\nx^2\n$$\n\n```mermaid\ngraph LR\nA-->B\n```\n> bye\n";
	g_autoptr(AiRenderedText) whole = render_at(source, 30);
	AiViewTextBlock *block = AI_VIEW_TEXT_BLOCK(ai_view_text_block_new());
	g_autoptr(AiRenderedText) last = NULL;
	const gchar *p;
	guint tables = 0;

	for (p = source; *p != '\0'; p = g_utf8_next_char(p))
	{
		g_autofree gchar *piece = g_strndup(p, (gsize)(g_utf8_next_char(p) - p));
		const gchar *text;

		ai_view_text_block_append(block, piece);
		g_clear_pointer(&last, ai_rendered_text_unref);
		last = ai_view_block_render(AI_VIEW_BLOCK(block), 30);
		text = ai_rendered_text_get_text(last);
		assert_spans(last);
		assert_fits(last, 30);
		/* Once there is a second cell there is a table, and from then on
		 * no bar or dash of its source is seen again. */
		if (strstr(text, "│") != NULL)
			tables++;
		if (tables > 0)
			g_assert_null(strstr(text, "| "));
		g_assert_null(strstr(text, "|-"));
	}
	g_assert_cmpuint(tables, >, 0);
	g_assert_cmpstr(ai_rendered_text_get_text(last), ==, ai_rendered_text_get_text(whole));
	g_assert_cmpuint(ai_rendered_text_get_n_spans(last), ==, ai_rendered_text_get_n_spans(whole));
	g_object_unref(block);
}

/* A megabyte of anything, including what is there to be slow. */
static void
test_large(void)
{
	static const gchar * const UNITS[] = {
		"word **bold** and `code` with [a](https://x.example) link\n", "*a ", "`` ` ", "[", "[a](", "[a]: b\n", "$a ",
		"$$a\n", "\\[a\n", "| a | 名 | c |\n", "> ", "> x\n", "- x\n", "```\n", "_x_ ", "a|b\n", "(", "<", "\\",
		"\\begin{a}\n", "**a*", "日本", "&", "http://a", "[[a]", "~~x~", "a\n\n", "                                "
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(UNITS); i++)
	{
		g_autoptr(GString) source = g_string_sized_new(1100000);
		g_autoptr(AiRenderedText) rendered = NULL;
		gint64 began;
		gdouble took;

		while (source->len < 1000000)
			g_string_append(source, UNITS[i]);
		began = g_get_monotonic_time();
		rendered = render_at(source->str, 80);
		took = (gdouble)(g_get_monotonic_time() - began) / G_USEC_PER_SEC;
		g_test_message("%.3f s for a megabyte of \"%s\"", took, UNITS[i]);
		/* Far more than it takes, on a machine that is doing other things
		 * and under a sanitizer; a quadratic walk takes minutes. */
		g_assert_cmpfloat(took, <, 20.0);
	}
}

static void
test_not_utf8(void)
{
	g_autoptr(AiMarkupDoc) doc = ai_markup_doc_new("a \xff\xfe b\n| \xc3 |\n");
	g_autoptr(AiRenderedText) rendered = ai_markup_doc_render(doc, 10);
	g_autoptr(AiMarkupDoc) none = ai_markup_doc_new(NULL);

	assert_spans(rendered);
	g_assert_cmpuint(ai_markup_doc_get_n_blocks(none), ==, 0);
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/ai-glib/markup/markdown", test_markdown_hides_markers);
	g_test_add_func("/ai-glib/markup/fence", test_markdown_fence_is_highlighted);
	g_test_add_func("/ai-glib/markup/fence-line-is-the-end", test_fence_line_is_the_end);
	g_test_add_func("/ai-glib/markup/unclosed", test_unclosed_bold_stays_literal);
	g_test_add_func("/ai-glib/markup/org", test_org_hides_markers);
	g_test_add_func("/ai-glib/markup/table/columns", test_table_columns);
	g_test_add_func("/ai-glib/markup/table/cells", test_table_cells);
	g_test_add_func("/ai-glib/markup/table/wide-characters", test_table_wide_characters);
	g_test_add_func("/ai-glib/markup/table/fits", test_table_fits);
	g_test_add_func("/ai-glib/markup/table/org", test_table_org);
	g_test_add_func("/ai-glib/markup/table/not-a-table", test_table_not);
	g_test_add_func("/ai-glib/markup/table/model", test_table_model);
	g_test_add_func("/ai-glib/markup/lists", test_lists);
	g_test_add_func("/ai-glib/markup/quotes-and-rules", test_quotes_and_rules);
	g_test_add_func("/ai-glib/markup/inline", test_inline);
	g_test_add_func("/ai-glib/markup/headings", test_headings);
	g_test_add_func("/ai-glib/markup/links", test_links);
	g_test_add_func("/ai-glib/markup/org-blocks", test_org_blocks);
	g_test_add_func("/ai-glib/markup/blocks", test_blocks);
	g_test_add_func("/ai-glib/markup/math", test_math);
	g_test_add_func("/ai-glib/markup/math-in-text", test_math_in_text);
	g_test_add_func("/ai-glib/markup/diagram/flowchart", test_flowchart);
	g_test_add_func("/ai-glib/markup/diagram/sequence", test_sequence);
	g_test_add_func("/ai-glib/markup/diagram/refused", test_diagram_refused);
	g_test_add_func("/ai-glib/markup/source-range", test_source_range);
	g_test_add_func("/ai-glib/markup/fuzz", test_fuzz);
	g_test_add_func("/ai-glib/markup/streaming", test_streaming);
	g_test_add_func("/ai-glib/markup/large", test_large);
	g_test_add_func("/ai-glib/markup/not-utf8", test_not_utf8);
	return g_test_run();
}
