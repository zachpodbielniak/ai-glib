/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * ai-checkpoint-cli.h - `ai checkpoint list|diff|restore|prune`
 *
 * The snapshots ai-tui and ai-gui take around each turn, from a shell.
 * What a restore would do, and every check before it, is the library's
 * (src/vcs/ai-checkpoint-store.c); this prints the plan and does nothing
 * without --yes.
 */
#ifndef AI_CHECKPOINT_CLI_H
#define AI_CHECKPOINT_CLI_H

#include <string.h>

#include <ai-glib.h>

#include "ai-thread-cli.h"

#define CHECKPOINT_REFS "refs/ai-glib/checkpoints/"

static gchar   *checkpoint_opt_directory = NULL;
static gchar   *checkpoint_opt_session = NULL;
static gboolean checkpoint_opt_yes = FALSE;
static gboolean checkpoint_opt_shared = FALSE;
static gboolean checkpoint_opt_stat = FALSE;
static gboolean checkpoint_opt_json = FALSE;
static gint     checkpoint_opt_keep = -1;
static gint     checkpoint_opt_keep_days = -1;
static gboolean checkpoint_opt_license = FALSE;

static GOptionEntry checkpoint_cli_entries[] = {
	{ "cwd", 'C', 0, G_OPTION_ARG_FILENAME, &checkpoint_opt_directory, "A directory of the worktree (default: here)", "DIR" },
	{ "session", 's', 0, G_OPTION_ARG_STRING, &checkpoint_opt_session,
	  "Whose checkpoints, by id or the start of one (default: the newest session's)", "ID" },
	{ "stat", 0, 0, G_OPTION_ARG_NONE, &checkpoint_opt_stat, "diff: the files and counts only", NULL },
	{ "yes", 'y', 0, G_OPTION_ARG_NONE, &checkpoint_opt_yes, "restore, prune: do it, not only say what it would do", NULL },
	{ "shared", 0, 0, G_OPTION_ARG_NONE, &checkpoint_opt_shared,
	  "restore: although another session works in this worktree", NULL },
	{ "keep", 0, 0, G_OPTION_ARG_INT, &checkpoint_opt_keep,
	  "prune: how many of each session (default: checkpoints.keep, 200; 0 for all)", "N" },
	{ "keep-days", 0, 0, G_OPTION_ARG_INT, &checkpoint_opt_keep_days,
	  "prune: for how many days (default: checkpoints.keep-days, 30; 0 for ever)", "DAYS" },
	{ "json", 0, 0, G_OPTION_ARG_NONE, &checkpoint_opt_json, "Print JSON", NULL },
	{ "license", 0, 0, G_OPTION_ARG_NONE, &checkpoint_opt_license, "Print the licence", NULL },
	{ NULL, 0, 0, 0, NULL, NULL, NULL }
};

static const gchar CHECKPOINT_CLI_SUMMARY[] =
	"Lists and restores the snapshots of a git worktree that sessions take before and\n"
	"after each turn. Your index, branches and stash are never touched.\n"
	"\n"
	"  list               every checkpoint, by session, the newest last\n"
	"  diff N [M]         what changed from checkpoint N to M, or to now\n"
	"  restore N          what going back to N would do; with --yes, do it\n"
	"  prune              which old ones would go, of every session; with --yes, delete them\n"
	"\n"
	"A restore first saves what is there now as a checkpoint of its own, so it can be\n"
	"undone. It deletes a file only when N proves that it did not exist then. Pruning\n"
	"never takes a session's newest checkpoint, nor the one that undoes its last restore.";

static const gchar CHECKPOINT_CLI_EXAMPLES[] =
	"Exit status: 0 done, 1 failed, 2 (restore, prune) this needs --yes, 64 usage.\n"
	"\n"
	"Examples:\n"
	"  ai checkpoint list\n"
	"  ai checkpoint diff 4\n"
	"  ai checkpoint diff 4 5 --stat\n"
	"  ai checkpoint restore 4\n"
	"  ai checkpoint restore 4 --yes\n"
	"  ai checkpoint prune --keep 50 --yes\n"
	"  ai checkpoint list --session 3f2a --json | yq '.checkpoints[].number'\n";

static JsonBuilder *
automation_cli_document(const gchar *name)
{
	JsonBuilder *builder = json_builder_new();

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "schema_version");
	json_builder_add_int_value(builder, 1);
	json_builder_set_member_name(builder, name);
	json_builder_begin_array(builder);
	return builder;
}

/* Takes @builder, whose array and object are open. */
static void
automation_cli_document_end(JsonBuilder *builder)
{
	g_autoptr(JsonNode) root = NULL;
	g_autofree gchar   *text = NULL;

	json_builder_end_array(builder);
	json_builder_end_object(builder);
	root = json_builder_get_root(builder);
	text = json_to_string(root, FALSE);
	automation_cli_print_json(text);
	g_object_unref(builder);
}

static void
automation_cli_add_text(JsonBuilder *builder, const gchar *name, const gchar *value)
{
	g_autofree gchar *valid = value != NULL ? g_utf8_make_valid(value, -1) : NULL;

	json_builder_set_member_name(builder, name);

	if (valid != NULL)
		json_builder_add_string_value(builder, valid);
	else
		json_builder_add_null_value(builder);
}

static void
automation_cli_add_number(JsonBuilder *builder, const gchar *name, gint64 value)
{
	json_builder_set_member_name(builder, name);
	json_builder_add_int_value(builder, value);
}

static void
automation_cli_add_flag(JsonBuilder *builder, const gchar *name, gboolean value)
{
	json_builder_set_member_name(builder, name);
	json_builder_add_boolean_value(builder, value);
}

/* A file name or a word of somebody else's, fit for a terminal. */
static gchar *
automation_cli_shown(const gchar *text)
{
	g_autofree gchar *valid = g_utf8_make_valid(text != NULL ? text : "", -1);
	gchar            *cursor;

	for (cursor = valid; *cursor != '\0'; cursor = g_utf8_next_char(cursor))
	{
		/* Only the one-byte controls, so the length stays. */
		if (g_ascii_iscntrl(*cursor))
			*cursor = '?';
	}

	return g_steal_pointer(&valid);
}

static gchar *
automation_cli_time(gint64 time_us)
{
	g_autoptr(GDateTime) when = g_date_time_new_from_unix_local(time_us / G_USEC_PER_SEC);

	return when != NULL ? g_date_time_format(when, "%Y-%m-%d %H:%M") : g_strdup("-");
}

/* The sessions with checkpoints here, the one with the newest first. */
static gchar **
checkpoint_cli_sessions(const gchar *directory, GError **error)
{
	g_autoptr(GSubprocess) git = NULL;
	g_autoptr(GPtrArray)   sessions = g_ptr_array_new();
	g_autoptr(GHashTable)  seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	g_auto(GStrv)          lines = NULL;
	g_autofree gchar      *out = NULL;
	g_autofree gchar      *err = NULL;
	guint                  i;

	git = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE, error, "git", "-C", directory,
	                       "for-each-ref", "--sort=-creatordate", "--format=%(refname)", CHECKPOINT_REFS, NULL);

	if (git == NULL || !g_subprocess_communicate_utf8(git, NULL, NULL, &out, &err, error))
		return NULL;

	if (!g_subprocess_get_successful(git))
	{
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "%s is not in a git repository", directory);
		return NULL;
	}

	lines = g_strsplit(out, "\n", -1);

	for (i = 0; lines[i] != NULL; i++)
	{
		const gchar *session = g_str_has_prefix(lines[i], CHECKPOINT_REFS) ? lines[i] + strlen(CHECKPOINT_REFS) : NULL;
		const gchar *slash = session != NULL ? strrchr(session, '/') : NULL;
		gchar       *name = slash != NULL ? g_strndup(session, (gsize)(slash - session)) : NULL;

		if (name != NULL && g_hash_table_add(seen, name))
			g_ptr_array_add(sessions, g_strdup(name));
	}

	g_ptr_array_add(sessions, NULL);
	return (gchar **)g_ptr_array_steal(sessions, NULL);
}

/* The sessions --session means; all of them, or the newest, without it. */
static gchar **
checkpoint_cli_choose(const gchar *directory, gboolean all, GError **error)
{
	g_auto(GStrv)        sessions = checkpoint_cli_sessions(directory, error);
	g_autoptr(GPtrArray) chosen = g_ptr_array_new();
	guint                i;

	if (sessions == NULL)
		return NULL;

	for (i = 0; sessions[i] != NULL; i++)
	{
		if (checkpoint_opt_session != NULL ? g_str_has_prefix(sessions[i], checkpoint_opt_session) : all || i == 0)
			g_ptr_array_add(chosen, g_strdup(sessions[i]));
	}

	g_ptr_array_add(chosen, NULL);

	if (!all && chosen->len == 1)
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "there are no checkpoints%s%s here",
		            checkpoint_opt_session != NULL ? " of session " : "",
		            checkpoint_opt_session != NULL ? checkpoint_opt_session : "");
	else if (!all && chosen->len > 2)
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "'%s' is the start of more than one session",
		            checkpoint_opt_session);
	else
		return (gchar **)g_ptr_array_steal(chosen, NULL);

	g_strfreev((gchar **)g_ptr_array_steal(chosen, NULL));
	return NULL;
}

static const gchar *
checkpoint_cli_phase(AiCheckpoint *checkpoint)
{
	switch (ai_checkpoint_get_phase(checkpoint))
	{
	case AI_CHECKPOINT_BEFORE_TURN:
		return "before";
	case AI_CHECKPOINT_AFTER_TURN:
		return "after";
	case AI_CHECKPOINT_SAFETY:
		return "safety";
	default:
		return "manual";
	}
}

static gint
checkpoint_cli_list(const gchar *directory)
{
	g_autoptr(GError) error = NULL;
	g_auto(GStrv)     sessions = checkpoint_cli_choose(directory, TRUE, &error);
	JsonBuilder      *builder = NULL;
	guint             n = 0;
	guint             i;

	if (sessions == NULL)
		return automation_cli_fail(error);

	if (checkpoint_opt_json)
		builder = automation_cli_document("checkpoints");

	for (i = 0; sessions[i] != NULL; i++)
	{
		g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(directory, sessions[i]);
		g_autolist(AiCheckpoint)     list = ai_checkpoint_store_list(store, NULL, NULL);
		GList                       *l;

		if (builder == NULL)
			g_print("%sSession %s\n", i > 0 ? "\n" : "", sessions[i]);

		for (l = list; l != NULL; l = l->next, n++)
		{
			AiCheckpoint     *checkpoint = l->data;
			g_autofree gchar *when = automation_cli_time(ai_checkpoint_get_time(checkpoint));
			g_autofree gchar *label = automation_cli_shown(ai_checkpoint_get_label(checkpoint));
			g_autofree gchar *branch = automation_cli_shown(ai_checkpoint_get_branch(checkpoint));

			if (builder == NULL)
			{
				g_autofree gchar *turn = ai_checkpoint_get_turn(checkpoint) >= 0
					? g_strdup_printf("turn %d", ai_checkpoint_get_turn(checkpoint)) : g_strdup("");

				g_print("  %4u  %s  %-6s %-8s  %s  %s\n", ai_checkpoint_get_number(checkpoint), when,
				        checkpoint_cli_phase(checkpoint), turn, branch, label);

				if (ai_checkpoint_get_n_skipped(checkpoint) > 0)
					g_print("        %u file%s not stored\n", ai_checkpoint_get_n_skipped(checkpoint),
					        ai_checkpoint_get_n_skipped(checkpoint) == 1 ? "" : "s");

				continue;
			}

			json_builder_begin_object(builder);
			automation_cli_add_text(builder, "session", sessions[i]);
			automation_cli_add_number(builder, "number", ai_checkpoint_get_number(checkpoint));
			automation_cli_add_text(builder, "phase", checkpoint_cli_phase(checkpoint));
			automation_cli_add_number(builder, "turn", ai_checkpoint_get_turn(checkpoint));
			automation_cli_add_number(builder, "time_us", ai_checkpoint_get_time(checkpoint));
			automation_cli_add_text(builder, "label", ai_checkpoint_get_label(checkpoint));
			automation_cli_add_text(builder, "branch", ai_checkpoint_get_branch(checkpoint));
			automation_cli_add_text(builder, "head", ai_checkpoint_get_head(checkpoint));
			automation_cli_add_text(builder, "tree", ai_checkpoint_get_tree(checkpoint));
			automation_cli_add_number(builder, "skipped", ai_checkpoint_get_n_skipped(checkpoint));
			json_builder_end_object(builder);
		}
	}

	if (builder != NULL)
		automation_cli_document_end(builder);
	else if (n == 0)
		g_print("No checkpoints here. ai-tui and ai-gui take them around each turn in a git worktree.\n");

	return AUTOMATION_EXIT_DONE;
}

static AiCheckpoint *
checkpoint_cli_get(AiCheckpointStore *store, const gchar *text, GError **error)
{
	guint64 number;

	if (!g_ascii_string_to_unsigned(text, 10, 1, G_MAXUINT, &number, NULL))
	{
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "'%s' is not a checkpoint's number", text);
		return NULL;
	}

	return ai_checkpoint_store_get(store, (guint)number, NULL, error);
}

static gint
checkpoint_cli_diff(const gchar *directory, gint argc, gchar **argv)
{
	g_autoptr(GError)            error = NULL;
	g_auto(GStrv)                sessions = NULL;
	g_autoptr(AiCheckpointStore) store = NULL;
	g_autoptr(AiCheckpoint)      from = NULL;
	g_autoptr(AiCheckpoint)      to = NULL;
	g_autoptr(AiDiffSource)      source = NULL;
	g_autoptr(AiDiff)            diff = NULL;
	g_autofree gchar            *summary = NULL;
	guint                        i;

	if (argc < 1 || argc > 2)
		return automation_cli_usage("diff takes one or two numbers");

	sessions = checkpoint_cli_choose(directory, FALSE, &error);

	if (sessions == NULL)
		return automation_cli_fail(error);

	store = ai_checkpoint_store_new(directory, sessions[0]);
	from = checkpoint_cli_get(store, argv[0], &error);

	if (from == NULL || (argc == 2 && (to = checkpoint_cli_get(store, argv[1], &error)) == NULL))
		return automation_cli_fail(error);

	source = ai_diff_source_new(directory, sessions[0]);
	diff = ai_diff_source_between(source, ai_checkpoint_get_tree(from), to != NULL ? ai_checkpoint_get_tree(to) : NULL,
	                              NULL, NULL, &error);

	if (diff == NULL)
		return automation_cli_fail(error);

	summary = ai_diff_dup_summary(diff);

	if (checkpoint_opt_json)
	{
		JsonBuilder *builder = automation_cli_document("files");

		for (i = 0; i < ai_diff_get_n_files(diff); i++)
		{
			AiDiffFile       *file = ai_diff_get_file(diff, i);
			g_autofree gchar *path = ai_diff_file_dup_display_path(file);

			json_builder_begin_object(builder);
			automation_cli_add_text(builder, "path", path);
			automation_cli_add_number(builder, "additions", ai_diff_file_get_additions(file));
			automation_cli_add_number(builder, "deletions", ai_diff_file_get_deletions(file));
			json_builder_end_object(builder);
		}

		automation_cli_document_end(builder);
		return AUTOMATION_EXIT_DONE;
	}

	g_print("%s\n", summary);

	if (!checkpoint_opt_stat)
	{
		g_autoptr(AiDiffRendering) rendering = NULL;

		if (!ai_diff_load_all(diff, 0, NULL, &error))
			return automation_cli_fail(error);

		rendering = ai_diff_render(diff, AI_DIFF_LAYOUT_UNIFIED, 0);
		g_print("%s\n", ai_rendered_text_get_text(ai_diff_rendering_get_text(rendering)));
		return AUTOMATION_EXIT_DONE;
	}

	for (i = 0; i < ai_diff_get_n_files(diff); i++)
	{
		AiDiffFile       *file = ai_diff_get_file(diff, i);
		g_autofree gchar *path = ai_diff_file_dup_display_path(file);

		g_print("  +%d -%d  %s\n", (gint)ai_diff_file_get_additions(file), (gint)ai_diff_file_get_deletions(file), path);
	}

	return AUTOMATION_EXIT_DONE;
}

/* Its own session still runs in a window: it would be changing the same
 * files while we do. The store knows about every session but this one. */
static gboolean
checkpoint_cli_is_live(const gchar *session)
{
	g_autofree gchar         *registry = ai_work_session_default_directory();
	g_autolist(AiWorkSession) rows = ai_work_session_list(registry, NULL);
	GList                    *l;

	for (l = rows; l != NULL; l = l->next)
	{
		if (g_str_equal(ai_work_session_get_id(l->data), session))
			return g_strcmp0(ai_work_session_get_field(l->data, "status"), "DISCONNECTED") != 0;
	}

	return FALSE;
}

/* What the checkpoint does not have, and so leaves as it is. */
static void
checkpoint_cli_print_skipped(AiCheckpoint *target)
{
	guint        n = ai_checkpoint_get_n_skipped(target);
	const gchar *path;
	const gchar *reason;
	guint        i;

	if (n == 0)
		return;

	g_print("Not stored in checkpoint %u, so left as they are and never deleted:\n", ai_checkpoint_get_number(target));

	for (i = 0; i < n && i < 20 && ai_checkpoint_get_skipped(target, i, &path, &reason, NULL); i++)
	{
		g_autofree gchar *shown = automation_cli_shown(path);
		g_autofree gchar *why = automation_cli_shown(reason);

		g_print("  %s  (%s)\n", shown, why);
	}

	if (n > i)
		g_print("  and %u more\n", n - i);
}

static void
checkpoint_cli_print_plan(AiCheckpointPlan *plan, gboolean done)
{
	static const gchar *const ACTIONS[] = { "create", "overwrite", "delete", "keep" };
	g_autofree gchar         *summary = ai_checkpoint_plan_dup_summary(plan);
	const gchar              *path;
	const gchar              *detail;
	AiCheckpointAction        action;
	gboolean                  was_done;
	guint                     i;

	if (checkpoint_opt_json)
	{
		JsonBuilder *builder = automation_cli_document("changes");

		for (i = 0; ai_checkpoint_plan_get_change(plan, i, &path, &action, &detail, &was_done); i++)
		{
			json_builder_begin_object(builder);
			automation_cli_add_text(builder, "path", path);
			automation_cli_add_text(builder, "action", ACTIONS[action]);
			automation_cli_add_text(builder, "detail", detail);
			automation_cli_add_flag(builder, "done", done && was_done);
			json_builder_end_object(builder);
		}

		automation_cli_document_end(builder);
		return;
	}

	for (i = 0; ai_checkpoint_plan_get_change(plan, i, &path, &action, &detail, &was_done); i++)
	{
		g_autofree gchar *shown = automation_cli_shown(path);
		g_autofree gchar *why = automation_cli_shown(detail);

		if (!done)
			g_print("  %-9s  %s%s%s\n", ACTIONS[action], shown, why[0] != '\0' ? "  " : "", why);
		else if (!was_done && action != AI_CHECKPOINT_ACTION_KEEP)
			g_print("  not done   %s%s%s\n", shown, why[0] != '\0' ? "  " : "", why);
	}

	g_print("%s\n", summary);

	if (!done)
		checkpoint_cli_print_skipped(ai_checkpoint_plan_get_target(plan));
}

static gint
checkpoint_cli_restore(const gchar *directory, gint argc, gchar **argv)
{
	g_autoptr(GError)            error = NULL;
	g_auto(GStrv)                sessions = NULL;
	g_autoptr(AiCheckpointStore) store = NULL;
	g_autoptr(AiCheckpoint)      target = NULL;
	g_autoptr(AiCheckpointPlan)  plan = NULL;
	g_autoptr(AiCheckpointPlan)  result = NULL;
	g_auto(GStrv)                others = NULL;
	gboolean                     in_use;

	if (argc != 1)
		return automation_cli_usage("restore takes one number");

	sessions = checkpoint_cli_choose(directory, FALSE, &error);

	if (sessions == NULL)
		return automation_cli_fail(error);

	store = ai_checkpoint_store_new(directory, sessions[0]);
	target = checkpoint_cli_get(store, argv[0], &error);
	plan = target != NULL ? ai_checkpoint_store_plan_restore(store, target, NULL, &error) : NULL;

	if (plan == NULL)
		return automation_cli_fail(error);

	/* One document: the plan, or with --yes what became of it. */
	if (!checkpoint_opt_json || !checkpoint_opt_yes)
		checkpoint_cli_print_plan(plan, FALSE);

	others = ai_checkpoint_plan_dup_other_sessions(plan);
	in_use = checkpoint_cli_is_live(sessions[0]) || (others != NULL && others[0] != NULL);

	if (in_use)
		g_printerr("A session is working in this worktree. Its changes would go too.\n");

	if (ai_checkpoint_plan_get_n_changes(plan) == ai_checkpoint_plan_count(plan, AI_CHECKPOINT_ACTION_KEEP))
		return AUTOMATION_EXIT_DONE;

	if (!checkpoint_opt_yes)
	{
		g_printerr("ai: nothing was changed. Add --yes%s to do it.\n", in_use ? " --shared" : "");
		return AUTOMATION_EXIT_WAITING;
	}

	if (in_use && !checkpoint_opt_shared)
	{
		g_printerr("ai: nothing was changed. Close that session first, or add --shared.\n");
		return AUTOMATION_EXIT_FAILED;
	}

	result = ai_checkpoint_store_restore(store, plan, checkpoint_opt_shared ? AI_CHECKPOINT_RESTORE_SHARED
	                                     : AI_CHECKPOINT_RESTORE_NONE, NULL, &error);

	if (result == NULL)
		return automation_cli_fail(error);

	checkpoint_cli_print_plan(result, TRUE);

	if (ai_checkpoint_plan_get_safety(result) != NULL)
		g_printerr("To undo it: ai checkpoint restore %u --session %.8s --yes\n",
		        ai_checkpoint_get_number(ai_checkpoint_plan_get_safety(result)), sessions[0]);

	return ai_checkpoint_plan_get_n_failed(result) > 0 ? AUTOMATION_EXIT_FAILED : AUTOMATION_EXIT_DONE;
}

/* Of every session here, since each keeps its own count. */
static gint
checkpoint_cli_prune(const gchar *directory)
{
	g_autoptr(GError)   error = NULL;
	g_autoptr(AiConfig) config = ai_config_new();
	g_auto(GStrv)       sessions = NULL;
	JsonBuilder        *builder = NULL;
	guint               n = 0;
	guint               i;

	if (checkpoint_opt_keep < -1 || checkpoint_opt_keep_days < -1 || checkpoint_opt_keep_days > 36500)
		return automation_cli_usage("--keep and --keep-days take 0 or more");

	sessions = checkpoint_cli_choose(directory, TRUE, &error);

	if (sessions == NULL)
		return automation_cli_fail(error);

	if (checkpoint_opt_json)
		builder = automation_cli_document("checkpoints");

	for (i = 0; sessions[i] != NULL && error == NULL; i++)
	{
		g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(directory, sessions[i]);
		g_autolist(AiCheckpoint)     old = NULL;
		gint                         removed = 0;
		GList                       *l;

		ai_checkpoint_store_apply_config(store, config);

		if (checkpoint_opt_keep >= 0)
			g_object_set(store, "max-count", (guint)checkpoint_opt_keep, NULL);

		if (checkpoint_opt_keep_days >= 0)
			g_object_set(store, "max-age-days", (guint)checkpoint_opt_keep_days, NULL);

		old = ai_checkpoint_store_plan_prune(store, NULL, &error);

		if (old != NULL && checkpoint_opt_yes)
			removed = ai_checkpoint_store_prune(store, NULL, &error);

		if (error != NULL)
			break;

		n += checkpoint_opt_yes ? (guint)removed : g_list_length(old);

		for (l = old; l != NULL && builder != NULL; l = l->next)
		{
			json_builder_begin_object(builder);
			automation_cli_add_text(builder, "session", sessions[i]);
			automation_cli_add_number(builder, "number", ai_checkpoint_get_number(l->data));
			automation_cli_add_text(builder, "phase", checkpoint_cli_phase(l->data));
			automation_cli_add_number(builder, "time_us", ai_checkpoint_get_time(l->data));
			automation_cli_add_flag(builder, "removed", checkpoint_opt_yes);
			json_builder_end_object(builder);
		}

		if (builder == NULL && old != NULL)
		{
			AiCheckpoint     *last = g_list_last(old)->data;
			g_autofree gchar *from = automation_cli_time(ai_checkpoint_get_time(old->data));
			g_autofree gchar *to = automation_cli_time(ai_checkpoint_get_time(last));

			g_print("Session %s: %u, from number %u (%s) to %u (%s)\n", sessions[i], g_list_length(old),
			        ai_checkpoint_get_number(old->data), from, ai_checkpoint_get_number(last), to);
		}
	}

	if (builder != NULL)
		automation_cli_document_end(builder);

	if (error != NULL)
		return automation_cli_fail(error);

	if (builder == NULL && n == 0)
		g_print("Nothing to prune.\n");

	if (n > 0 && !checkpoint_opt_yes)
	{
		g_printerr("ai: nothing was deleted. Add --yes to delete %u checkpoint%s; none of them can be restored then.\n",
		           n, n == 1 ? "" : "s");
		return AUTOMATION_EXIT_WAITING;
	}

	if (builder == NULL && n > 0)
		g_print("Deleted %u. Git frees the space at its next gc.\n", n);

	return AUTOMATION_EXIT_DONE;
}

static gint
checkpoint_cli_main(gint argc, gchar **argv)
{
	g_autoptr(GOptionContext) context = g_option_context_new("COMMAND - the snapshots around each turn");
	g_autoptr(GError)         error = NULL;
	g_autofree gchar         *directory = NULL;
	const gchar              *verb;

	g_set_prgname("ai checkpoint");
	g_option_context_add_main_entries(context, checkpoint_cli_entries, NULL);
	g_option_context_set_summary(context, CHECKPOINT_CLI_SUMMARY);
	g_option_context_set_description(context, CHECKPOINT_CLI_EXAMPLES);

	if (!g_option_context_parse(context, &argc, &argv, &error))
		return automation_cli_usage(error->message);

	if (checkpoint_opt_license)
	{
		automation_cli_license();
		return AUTOMATION_EXIT_DONE;
	}

	directory = g_canonicalize_filename(checkpoint_opt_directory != NULL ? checkpoint_opt_directory : ".", NULL);
	verb = argc > 1 ? argv[1] : "list";

	if (g_str_equal(verb, "list"))
		return argc > 2 ? automation_cli_usage("list takes no argument") : checkpoint_cli_list(directory);

	if (g_str_equal(verb, "diff"))
		return checkpoint_cli_diff(directory, argc - 2, argv + 2);

	if (g_str_equal(verb, "restore"))
		return checkpoint_cli_restore(directory, argc - 2, argv + 2);

	if (g_str_equal(verb, "prune"))
		return argc > 2 ? automation_cli_usage("prune takes no argument") : checkpoint_cli_prune(directory);

	g_printerr("ai: `ai checkpoint %s` is not a command. See `ai checkpoint --help`.\n", verb);
	return AUTOMATION_EXIT_USAGE;
}

#endif /* AI_CHECKPOINT_CLI_H */
