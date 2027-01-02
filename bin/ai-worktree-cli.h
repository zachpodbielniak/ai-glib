/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * ai-worktree-cli.h - `ai worktree list|clean`
 *
 * Which worktrees there are and which may go is the library's decision
 * (src/vcs/ai-worktrees.c): one with work in it is never removed. This
 * prints what it found and removes nothing without --yes.
 */
#ifndef AI_WORKTREE_CLI_H
#define AI_WORKTREE_CLI_H

#include <string.h>

#include <ai-glib.h>

#include "ai-checkpoint-cli.h"

static gboolean worktree_opt_merged = FALSE;
static gboolean worktree_opt_idle = FALSE;
static gboolean worktree_opt_settled = FALSE;
static gboolean worktree_opt_yes = FALSE;
static gboolean worktree_opt_json = FALSE;
static gboolean worktree_opt_license = FALSE;

static GOptionEntry worktree_cli_entries[] = {
	{ "merged", 0, 0, G_OPTION_ARG_NONE, &worktree_opt_merged, "clean: ones whose work is in the base branch", NULL },
	{ "idle", 0, 0, G_OPTION_ARG_NONE, &worktree_opt_idle,
	  "clean: ones nobody used for worktrees.idle-days (14)", NULL },
	{ "settled", 0, 0, G_OPTION_ARG_NONE, &worktree_opt_settled, "clean: ones whose thread is settled", NULL },
	{ "yes", 'y', 0, G_OPTION_ARG_NONE, &worktree_opt_yes, "clean: remove them, not only say which", NULL },
	{ "json", 0, 0, G_OPTION_ARG_NONE, &worktree_opt_json, "Print JSON", NULL },
	{ "license", 0, 0, G_OPTION_ARG_NONE, &worktree_opt_license, "Print the licence", NULL },
	{ NULL, 0, 0, 0, NULL, NULL, NULL }
};

static const gchar WORKTREE_CLI_SUMMARY[] =
	"The git worktrees of a repository, and which of those ai-glib made can go.\n"
	"\n"
	"  list [DIR]     every worktree of the repository DIR is in (default: here)\n"
	"  clean [DIR]    which can be removed; with --yes, remove them\n"
	"\n"
	"Only worktrees that ai-glib made are ever removed, and none with uncommitted\n"
	"files, changes git was told to hide, ignored files people write such as .env,\n"
	"commits that are nowhere else, or a session working in it. Each is listed with\n"
	"the reason it is kept. Without\n"
	"--merged, --idle or --settled, clean uses worktrees.cleanup from the\n"
	"configuration, and merged and settled when that is not set.";

static const gchar WORKTREE_CLI_EXAMPLES[] =
	"Exit status: 0 done, 1 failed, 2 (clean) some can go and this needs --yes, 64 usage.\n"
	"\n"
	"Examples:\n"
	"  ai worktree list\n"
	"  ai worktree clean\n"
	"  ai worktree clean --idle ~/src/app\n"
	"  ai worktree clean --merged --yes\n"
	"  ai worktree list --json | yq '.worktrees[] | select(.managed) | .path'\n";

static AiWorktrees *
worktree_cli_open(const gchar *directory)
{
	g_autoptr(AiConfig) config = ai_config_new();
	g_autofree gchar   *location = ai_config_dup_worktree_location(config);

	return g_object_new(AI_TYPE_WORKTREES, "directory", directory, "root", location,
	                    "branch-prefix", ai_config_get_worktree_branch_prefix(config),
	                    "idle-days", ai_config_get_worktree_idle_days(config), NULL);
}

static gint
worktree_cli_list(const gchar *directory)
{
	g_autoptr(AiWorktrees)  trees = worktree_cli_open(directory);
	g_autoptr(GError)       error = NULL;
	g_autolist(AiWorktree)  list = ai_worktrees_list(trees, NULL, &error);
	JsonBuilder            *builder = NULL;
	GList                  *l;

	if (error != NULL)
		return automation_cli_fail(error);

	if (worktree_opt_json)
		builder = automation_cli_document("worktrees");

	for (l = list; l != NULL; l = l->next)
	{
		AiWorktree        *tree = l->data;
		g_autofree gchar  *path = automation_cli_shown(ai_worktree_get_path(tree));
		g_autofree gchar  *branch = automation_cli_shown(ai_worktree_get_branch(tree) != NULL
		                                                 ? ai_worktree_get_branch(tree) : "(no branch)");
		g_autoptr(GString) marks = g_string_new(NULL);

		if (builder != NULL)
		{
			json_builder_begin_object(builder);
			automation_cli_add_text(builder, "path", ai_worktree_get_path(tree));
			automation_cli_add_text(builder, "branch", ai_worktree_get_branch(tree));
			automation_cli_add_text(builder, "head", ai_worktree_get_head(tree));
			automation_cli_add_text(builder, "session", ai_worktree_get_session(tree));
			automation_cli_add_number(builder, "created_us", ai_worktree_get_created(tree));
			automation_cli_add_number(builder, "last_used_us", ai_worktree_get_last_used(tree));
			automation_cli_add_flag(builder, "main", ai_worktree_get_is_main(tree));
			automation_cli_add_flag(builder, "managed", ai_worktree_get_is_managed(tree));
			automation_cli_add_flag(builder, "locked", ai_worktree_get_is_locked(tree));
			automation_cli_add_flag(builder, "missing", ai_worktree_get_is_missing(tree));
			automation_cli_add_flag(builder, "settled", ai_worktree_get_is_settled(tree));
			json_builder_end_object(builder);
			continue;
		}

		if (ai_worktree_get_is_main(tree))
			g_string_append(marks, "  the repository itself");

		if (ai_worktree_get_is_managed(tree))
		{
			g_autofree gchar *used = automation_cli_time(ai_worktree_get_last_used(tree));

			g_string_append_printf(marks, "  made by ai-glib, used %s", used);
		}

		if (ai_worktree_get_is_settled(tree))
			g_string_append(marks, ", settled");

		if (ai_worktree_get_is_locked(tree))
			g_string_append(marks, "  locked");

		if (ai_worktree_get_is_missing(tree))
			g_string_append(marks, "  its directory is gone");

		g_print("%s  %s%s\n", path, branch, marks->str);
	}

	if (builder != NULL)
		automation_cli_document_end(builder);

	return AUTOMATION_EXIT_DONE;
}

static AiWorktreePolicy
worktree_cli_policy(void)
{
	static const struct { const gchar *word; AiWorktreePolicy flag; } WORDS[] = {
		{ "merged", AI_WORKTREE_POLICY_MERGED }, { "idle", AI_WORKTREE_POLICY_IDLE },
		{ "settled", AI_WORKTREE_POLICY_SETTLED }
	};
	AiWorktreePolicy policy = AI_WORKTREE_POLICY_NONE;
	guint            i;

	if (worktree_opt_merged)
		policy |= AI_WORKTREE_POLICY_MERGED;

	if (worktree_opt_idle)
		policy |= AI_WORKTREE_POLICY_IDLE;

	if (worktree_opt_settled)
		policy |= AI_WORKTREE_POLICY_SETTLED;

	if (policy == AI_WORKTREE_POLICY_NONE)
	{
		g_autoptr(AiConfig) config = ai_config_new();
		g_auto(GStrv)       words = ai_config_dup_worktree_cleanup(config);

		for (i = 0; i < G_N_ELEMENTS(WORDS); i++)
		{
			if (g_strv_contains((const gchar *const *)words, WORDS[i].word))
				policy |= WORDS[i].flag;
		}
	}

	return policy != AI_WORKTREE_POLICY_NONE ? policy : AI_WORKTREE_POLICY_MERGED | AI_WORKTREE_POLICY_SETTLED;
}

static gint
worktree_cli_clean(const gchar *directory)
{
	g_autoptr(AiWorktrees)      trees = worktree_cli_open(directory);
	g_autoptr(GError)           error = NULL;
	g_autolist(AiWorktreeCheck) checks = ai_worktrees_cleanup(trees, worktree_cli_policy(), !worktree_opt_yes, NULL, &error);
	JsonBuilder                *builder = NULL;
	guint                       can = 0;
	GList                      *l;

	if (error != NULL)
		return automation_cli_fail(error);

	if (worktree_opt_json)
		builder = automation_cli_document("worktrees");

	for (l = checks; l != NULL; l = l->next)
	{
		AiWorktreeCheck  *check = l->data;
		AiWorktree       *tree = ai_worktree_check_get_worktree(check);
		gboolean          removed = ai_worktree_check_get_was_removed(check);
		gboolean          can_go = !removed && ai_worktree_check_get_can_remove(check);
		g_autofree gchar *path = automation_cli_shown(ai_worktree_get_path(tree));
		g_autofree gchar *reason = automation_cli_shown(ai_worktree_check_get_reason(check));

		can += can_go;

		if (builder != NULL)
		{
			json_builder_begin_object(builder);
			automation_cli_add_text(builder, "path", ai_worktree_get_path(tree));
			automation_cli_add_text(builder, "branch", ai_worktree_get_branch(tree));
			automation_cli_add_flag(builder, "can_remove", can_go);
			automation_cli_add_flag(builder, "removed", removed);
			automation_cli_add_text(builder, "reason", ai_worktree_check_get_reason(check));
			automation_cli_add_flag(builder, "has_changes", ai_worktree_check_get_has_changes(check));
			automation_cli_add_number(builder, "ignored_files", ai_worktree_check_get_n_ignored(check));
			json_builder_end_object(builder);
			continue;
		}

		g_print("%-11s %s%s%s%s\n", removed ? "removed" : can_go ? "can go" : "kept", path, reason[0] != '\0' ? "  (" : "",
		        reason, reason[0] != '\0' ? ")" : "");

		/* Build output mostly: nothing keeps these, so it is said. */
		if ((removed || can_go) && ai_worktree_check_get_n_ignored(check) > 0)
			g_print("            %u ignored file%s %s with it\n", ai_worktree_check_get_n_ignored(check),
			        ai_worktree_check_get_n_ignored(check) == 1 ? "" : "s", removed ? "went" : can_go ? "go" : "");
	}

	if (builder != NULL)
		automation_cli_document_end(builder);
	else if (checks == NULL)
		g_print("ai-glib made no worktrees here.\n");

	if (worktree_opt_yes || can == 0)
		return AUTOMATION_EXIT_DONE;

	g_printerr("ai: nothing was removed. Add --yes to remove %s.\n", can == 1 ? "it" : "them");
	return AUTOMATION_EXIT_WAITING;
}

static gint
worktree_cli_main(gint argc, gchar **argv)
{
	g_autoptr(GOptionContext) context = g_option_context_new("COMMAND [DIR] - git worktrees of agents");
	g_autoptr(GError)         error = NULL;
	g_autofree gchar         *directory = NULL;
	const gchar              *verb;

	g_set_prgname("ai worktree");
	g_option_context_add_main_entries(context, worktree_cli_entries, NULL);
	g_option_context_set_summary(context, WORKTREE_CLI_SUMMARY);
	g_option_context_set_description(context, WORKTREE_CLI_EXAMPLES);

	if (!g_option_context_parse(context, &argc, &argv, &error))
		return automation_cli_usage(error->message);

	if (worktree_opt_license)
	{
		automation_cli_license();
		return AUTOMATION_EXIT_DONE;
	}

	if (argc > 3)
		return automation_cli_usage("one directory at a time");

	verb = argc > 1 ? argv[1] : "list";
	directory = g_canonicalize_filename(argc > 2 ? argv[2] : ".", NULL);

	if (g_str_equal(verb, "list"))
		return worktree_cli_list(directory);

	if (g_str_equal(verb, "clean"))
		return worktree_cli_clean(directory);

	g_printerr("ai: `ai worktree %s` is not a command. See `ai worktree --help`.\n", verb);
	return AUTOMATION_EXIT_USAGE;
}

#endif /* AI_WORKTREE_CLI_H */
