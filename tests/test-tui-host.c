/*
 * test-tui-host.c - The pages inside ai-tui: every one, narrow and wide
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * What a page shows is tested beside the page (test-tui-page-*.c).  Here it
 * is the host: a page opens from the palette, is drawn beside the
 * conversation or over it, gives the keyboard back, and the draft is as it
 * was.
 */

#include "tui-drive.h"
#include "ai-tui-page.h"

static void
test_every_page(gconstpointer data)
{
	guint columns = GPOINTER_TO_UINT(data);
	const AiTuiPageClass * const *page;
	g_autofree gchar *first = NULL;

	drive_begin();
	drive_git();
	drive_write("a.txt", "one\ntwo\n", 0600);
	drive_start_sized("a", columns, 40, NULL);
	drive_says("an answer");
	drive_send("a", "a question");
	drive_see("a", "an answer");
	drive_type("a", "half a thought");
	drive_see("a", "half a thought");
	first = drive_screen("a");
	for (page = ai_tui_page_list(); *page != NULL; page++)
	{
		g_auto(GStrv) actions = g_strsplit((*page)->action, "|", -1);
		g_autofree gchar *shot = g_strdup_printf("page-%s-%u", (*page)->id, columns);
		/* Its first hint: the word, as the key is written for the profile. */
		g_auto(GStrv) hints = g_strsplit((*page)->hints, " ", 3);

		g_test_message("%s by %s", (*page)->id, actions[0]);
		drive_run("a", actions[0]);
		if (g_str_equal((*page)->id, "rewind"))
			continue;
		drive_see("a", hints[1]);
		drive_gone("a", "Run:");
		g_usleep(150000);
		drive_shot("a", shot);
		/* Beside it when there is room. */
		if (columns >= 160)
			drive_see("a", "half a thought");
		drive_keys("a", "q");
		g_usleep(60000);
		drive_see("a", "half a thought");
		drive_see("a", "an answer");
	}
	/* Nothing a page took went into the draft. */
	drive_type("a", "!");
	drive_see("a", "half a thought!");
	drive_quit("a");
	drive_end();
}

/* A stack: one page over another, and back. */
static void
test_stack(void)
{
	drive_begin();
	drive_git();
	drive_start_sized("a", 160, 40, NULL);
	drive_run("a", "help");
	drive_see("a", "Keys and actions");
	drive_keys("a", "C-p");
	drive_see("a", "Run:");
	drive_type("a", "usage");
	g_usleep(100000);
	drive_keys("a", "Enter");
	drive_see("a", "Usage");
	drive_gone("a", "Keys and actions");
	drive_keys("a", "q");
	drive_see("a", "Keys and actions");
	drive_keys("a", "q");
	drive_gone("a", "Keys and actions");
	drive_type("a", "typed");
	drive_see("a", "typed");
	drive_quit("a");
	drive_end();
}

/* Typed, it is words in the conversation; that works without a terminal
 * as well. */
static void
test_words(void)
{
	drive_begin();
	drive_start_sized("a", 160, 50, NULL);
	drive_send("a", "/todos");
	drive_see("a", "No todos.");
	drive_quit("a");
	drive_end();
}

int
main(int argc, char *argv[])
{
	if (!drive_init(&argc, &argv))
		return 0;
	g_test_add_data_func("/tui/host/every-page-60", GUINT_TO_POINTER(60), test_every_page);
	g_test_add_data_func("/tui/host/every-page-160", GUINT_TO_POINTER(160), test_every_page);
	g_test_add_func("/tui/host/stack", test_stack);
	g_test_add_func("/tui/host/words", test_words);
	return drive_finish();
}
