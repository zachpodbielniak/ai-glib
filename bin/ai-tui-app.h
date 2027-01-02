/*
 * ai-tui-app.h - What ai-tui knows: the program, and each session in it
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Everything about one conversation is a Session; everything there is one
 * of is the App.  A callback that belongs to a conversation is given its
 * Session, never "the current one": turns run in sessions nobody is
 * looking at.  The other bin/ai-tui-*.h files are parts of ai-tui.c, each
 * with one job, and call each other through the declarations at the end.
 */

#pragma once

#include <ai-glib.h>

#include "ai-tui-core-ask.h"
#include "ai-tui-page-util.h"
#include "ai-tui-page-scripts.h"
#include "ai-tui-core-composer.h"
#include "ai-tui-core-input.h"
#include "ai-tui-core-list.h"
#include "ai-tui-core-mini.h"
#include "ai-tui-core-rows.h"
#include "ai-tui-core-text.h"
#include "ai-tui-page.h"
#include "ai-tui-herdr.h"
#include "core/ai-quota.h"
#include "core/ai-theme.h"
#include "mcp/ai-mcp-host.h"
#include "core/ai-updater.h"

typedef struct _App App;
typedef struct _Session Session;
typedef struct _Voice Voice;

/* A rectangle of the screen; h is 0 when it is not shown. */
typedef struct
{
	gint y;
	gint x;
	gint h;
	gint w;
} Rect;

/* A question on the program's one queue. */
typedef struct
{
	AiTuiAsk *ask;
	Session  *session;
	gulong    resolved_id;
	guint     scroll;
	gboolean  scrolled;       /* the person did, so stop following */
} Ask;

/* A page that is open, over the others or beside the conversation. */
typedef struct
{
	const AiTuiPageClass *klass;
	gpointer              page;
	App                  *app;
	guint                 scroll;
	guint                 cursor;
	gboolean              follow_cursor;
	AiRenderedText       *rendered;
} PageView;

struct _Session
{
	App             *app;
	gint             refs;           /* one of the App's, one for each answer awaited */
	gchar           *id;             /* the thread's, the work session's, the loops' */
	AiConversation  *conversation;

	/* what it is called and where it is recorded */
	AiWorkSession   *work;
	gint             lock_fd;
	gint             claim_fd;       /* the right to run its turns, or -1 */
	gboolean         claiming;
	gboolean         moving;         /* /cwd is finding out what is there; what is entered meanwhile waits */
	gboolean         registered;
	AiThread        *thread;
	gboolean         stored;         /* the store has it */
	guint            thread_blocks;  /* transcript blocks looked at so far */
	guint            thread_messages;
	guint            save_id;
	gboolean         saving;
	gboolean         save_again;
	gboolean         told_unsaved;
	gboolean         loading;
	gboolean         closing;

	/* somebody else's: ai-tui-watch.h */
	gboolean         watching;
	gboolean         held;           /* a process runs it at this moment */
	gchar           *holder;         /* the window that has it, or NULL */
	gchar           *watch_status;
	gchar           *watch_question;
	gboolean         looking;
	gboolean         look_again;
	gboolean         taking;

	/* harness: what /name and @path mean in its directory */
	AiResourceRegistry  *registry;
	AiCommandSet        *commands;
	AiCompletionContext *completion;
	AiCompletionResult  *candidates;
	guint                candidate;
	guint                candidate_first;
	gboolean             completion_dismissed;

	/* the screen's view of it */
	AiTuiRows       *rows;
	AiTurnIndex     *turns;
	gint             scroll;
	gboolean         follow;
	gint             selected;       /* block, or -1 */
	guint            row_count;
	guint            composer_first;

	/* what is being written, and what waits */
	AiTuiComposer    draft;
	GList           *attachments;    /* AiAttachment */
	gboolean         attaching;
	GCancellable    *attach_cancel;
	gchar           *secret_ok;      /* this text may go as it is */
	AiPromptQueue   *queue;
	gint             queue_edit;     /* entry in the composer, or -1 */
	gchar           *queue_draft;
	GList           *queue_attachments;
	guint            queue_cursor;

	/* the turn */
	gboolean         sending;
	gboolean         steering;
	gboolean         interrupting;   /* stopped to send something else */
	GCancellable    *cancellable;
	const gchar     *outcome;
	gint64           awaiting_since;
	gint64           seen_at;
	AiUsage         *usage;          /* of the turn, as last reported */
	gint64           cost;
	GList           *pending_images; /* to hang on the turn's block */
	gint             turn;
	AiCheckpointStore *checkpoints;
	gboolean         no_checkpoints;
	gchar           *held_line;      /* waits for the checkpoint */
	GList           *held_blocks;
	gboolean         held_expand;
	guint            held_timeout;
	gboolean         capturing;
	gboolean         turn_saved;
	GCancellable    *capture_cancel;
	gboolean         told_skipped;
	guint            blocks_before;  /* in the transcript when it was sent */
	gboolean         failed;
	gboolean         titled;

	AiMcpTools      *mcp;
	AiDevServers    *dev_servers;
	gchar           *system_prompt;  /* the person's own */
	AiLimitRecovery *limit;
	AiLoopRunner    *loops;
	gboolean         loop_builtin;
	AiFileAgentStore *agent_store;
	GPtrArray       *side_questions;
	GCancellable    *decision_cancel;
	gboolean         decision_pending;
	guint            decision_generation;

	guint            link_pending;
	guint            link_generation;
	guint            link_cursor;
	gint64           link_refreshed;
	guint            work_link;
};

struct _App
{
	GMainLoop       *loop;
	gboolean         running;
	gboolean         interactive;    /* a person is at a terminal */
	GMainLoop       *dump_loop;      /* one turn without a terminal */
	gboolean         dump_waiting_models;

	GPtrArray       *sessions;       /* Session*, in the order opened */
	Session         *s;              /* the one on screen */
	AiConfig        *config;
	AiSecretVault   *secrets;       /* NULL until something is put in it */
	AiThreadStore   *store;
	AiThreadIndex   *index;
	GCancellable    *search_cancel;
	GList           *threads;        /* AiThread, without their text */
	guint            threads_id;
	gboolean         threads_loading;
	GPtrArray       *items;          /* AiTuiListItem, as drawn */
	GArray          *item_lines;
	GHashTable      *elsewhere;      /* session id to status, others' processes */
	gboolean         elsewhere_loading;
	gboolean         opening;        /* a session is being read */
	gchar           *preview_id;     /* looked at from a list, not switched to */
	AiTuiRows       *preview_rows;
	gchar           *undo_id;        /* whose lifecycle "undo" takes back */
	AiModelCatalog  *catalog;
	AiApprovalStore *approvals;
	AiAttachmentStore *attachments;
	AiUsageLedger   *ledger;
	AiTextGenerator *generator;
	AiNotifier      *notifier;
	GCancellable    *cancel;         /* everything that belongs to no session */

	AiKeymap        *keymap;
	AiMinibuffer    *minibuffer;
	AiActions       *actions;
	gboolean         normal;         /* a modal profile, out of the draft */
	gboolean         mini_secret;
	GArray          *mini_rows;      /* screen row to match, in pairs */
	gint             mini_top;
	gchar           *search;         /* what is highlighted */
	gint             search_row;
	gint             search_origin;
	gboolean         search_followed;

	GPtrArray       *asks;           /* Ask*, oldest first, of every session */
	gboolean         ask_focus;
	guint            ask_page;

	GPtrArray       *pages;          /* PageView*, the top one last */
	gboolean         page_focus;
	AiTuiHost        host;

	/* the screen */
	AiTuiInput      *input;
	guint            settle_id;
	gboolean         tiny;
	Rect             sidebar;
	Rect             panel;
	Rect             page;
	Rect             transcript;
	Rect             map;
	Rect             ask;
	Rect             composer;
	Rect             status;
	gboolean         show_sidebar;
	gboolean         show_panel;
	guint            sidebar_scroll;
	gboolean         sidebar_scrolled;
	guint            redraw_id;
	guint            spinner_id;
	guint            spinner_frame;
	gint64           intro_started;
	gint64           feedback_until;
	gchar           *feedback;
	AiStyleTag       feedback_style;
	gboolean         focused;        /* the terminal says it has the keyboard */
	gboolean         suspended;      /* somebody else has the terminal */
	gint             link_first_row;
	gint             link_last_row;
	gint64           click_at;
	gint             click_y;
	gint             click_x;
	gboolean         click_twice;
	gboolean         selecting;
	gint             sel_anchor_row; /* -1: no region */
	gint             sel_anchor_col;
	gint             sel_row;
	gint             sel_col;
	gint             graphics;       /* AiTuiGraphics */
	GPtrArray       *placements;     /* pictures on the screen, and of the next frame */
	GPtrArray       *next_placements;
	gboolean         images_shown;
	const AiTheme   *theme;
	const AiTheme   *theme_before;   /* while one is only looked at */

	guint            interrupt_id;
	gchar           *dropped;        /* the draft the first ^C took */
	gboolean         approve_all;
	AiPermissionMode mode;           /* what new sessions begin with */
	AiMcpHost       *mcp_host;
	AiTuiHerdr      *herdr;
	AiQuota          usage;
	AiUpdater       *updater;
	GCancellable    *update_cancel;
	guint            update_pending;
	guint            busy_work;      /* answers the exit waits for */
	guint            alive;          /* sessions not freed yet */
	gboolean         gave_up;        /* the exit did not wait to the end */
	gchar           *config_path;

	/* the tmux dashboard */
	gboolean         dashboard;
	gchar           *work_directory;
	gchar           *work_notice;
	gchar           *original_pane_title;
	GPtrArray       *work_rows;
	guint            work_selected;
	guint            work_timer;
	guint            launch_pending;
	gboolean         title_pending;
	gchar           *tmux_socket;
	gchar           *tmux_pane;

	gboolean         by_arrow;       /* an arrow moves the selection, not C-n */
	gboolean         from_slash;     /* a command was typed, not a key */
	gchar           *pop_out;        /* goes to a tmux window when it is closed */

	Voice           *voice;          /* ai-tui-voice.h */
};

/* How many background agents may run at once: they are model calls being
 * billed, and a model that fans out twenty ways should meet a limit. */
#define AGENT_MAX_CONCURRENT (4)

/* Widths from which there is room for the side panes. */
#define PANEL_WIDTH (32)
#define PANEL_FROM (110)
#define SIDEBAR_WIDTH (28)
#define SIDEBAR_FROM (118)

/* ---- each part's way in ---- */

static void app_schedule_redraw(App *app);
static void app_quit(App *app);
static gboolean app_is_busy(Session *s);

/* A line of this program's own in the transcript. */
static void say(Session *s, const gchar *format, ...) G_GNUC_PRINTF(2, 3);
/* A word in the minibuffer, gone after a few seconds. */
static gchar *how_to(App *app, const gchar *action);
static void app_message(App *app, const gchar *format, ...) G_GNUC_PRINTF(2, 3);
static void ui_feedback(App *app, const gchar *text, AiStyleTag style);

/* An answer that comes later holds its session, and asks s->closing. */
static Session *session_ref(Session *s);
static void session_unref(Session *s);
static void session_switch(App *app, Session *s);
static Session *session_find(App *app, const gchar *id);
static void session_touch(Session *s);
static void session_save_soon(Session *s);
static void session_flush_thread(Session *s, gboolean all);
static void session_sync_settings(Session *s);
static void session_bind_harness(Session *s, const gchar *directory);
static void session_bind_checkpoints(Session *s);
static void session_start_mcp(Session *s);
static AiViewBlock *session_dup_block(AiThread *thread, guint index);
static void session_reopen(Session *s, const gchar *line);
static void session_start_made(App *app, AiProjectWorktree *made);
static void session_start_in_worktree(Session *s, const gchar *branch);
static void scripts_tell(Session *s, GList *runs, const gchar *notice);
static void scripts_settle(App *app, AiThread *thread);
static void session_take_draft(Session *s, const gchar *line);
static void watch_look(Session *s);
static void watch_submit(Session *s, const gchar *line);
static AiPermissionMode session_set_mode(Session *s, AiPermissionMode mode, gchar **reason);
static void session_claim(Session *s);
static gint claim_session(const gchar *directory, const gchar *id);
static void ask_add(App *app, Session *s, AiTuiAsk *card);
static void asks_drop_session(App *app, Session *s);
static void app_list_changed(App *app);
static void app_reload_threads(App *app);

static void completion_close(Session *s);
static void completion_refresh(Session *s);
static void completion_accept(Session *s);
static void composer_changed(Session *s);
static void session_submit(Session *s, gboolean other);
static void session_send_text(Session *s, const gchar *text, gboolean expand);
static gboolean session_flush_queue(Session *s);
static void session_queue_changed(Session *s);
static void session_stop(Session *s);
static void queue_edit_done(Session *s, gboolean save);

static void asks_drop_session(App *app, Session *s);
static Ask *asks_front(App *app, Session *s);
static guint asks_count(App *app, Session *s);
static void asks_show(App *app);

static gboolean page_open(App *app, const gchar *id, const gchar *argument);
static void page_close(App *app, gpointer page);
static PageView *page_top(App *app);

static void loop_after_turn(Session *s, const GError *error);
static gboolean loop_dump_continues(Session *s);
static void loop_open(Session *s);
static void loop_save(Session *s);

static void work_publish(Session *s);
static void work_claim_pane(App *app, Session *s);
static void work_toggle(App *app);
static void work_open_url(App *app, const gchar *url);
static void work_fetch_link(Session *s, const gchar *url, gboolean assign);

static GObject *build_provider_named(const gchar *name, const gchar *model, gboolean initial, GError **error);
static void apply_model(Session *s, const gchar *requested);
static void apply_provider(Session *s, const gchar *requested);
static void apply_effort(Session *s, const gchar *requested);
static void apply_mode(Session *s, AiPermissionMode mode);
static void apply_theme(App *app, const AiTheme *theme);
static void handle_builtin(Session *s, const gchar *name, const gchar *arguments);
