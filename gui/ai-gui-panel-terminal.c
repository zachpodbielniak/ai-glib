/*
 * ai-gui-panel-terminal.c - A shell in the project's folder
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Arguments: "run COMMAND" puts COMMAND on the prompt and does not press
 * Enter; "in DIRECTORY" starts there.  ai_gui_terminal_run() runs one
 * program in place of the shell, for an agent's sign-in.
 *
 * VTE for GTK 4 is optional.  Without it the panel says which package is
 * missing.
 */

#include "ai-gui-panel-kit.h"
#include "ai-gui-panel-model.h"
#include "ai-gui-panels.h"
#include "ai-gui-style.h"

#include "core/ai-theme.h"

#include <string.h>

#ifdef AI_HAVE_VTE
#include <vte/vte.h>

typedef struct
{
	AiGuiKit   *kit;
	GtkWidget  *terminal;
	GPid        pid;
	gchar      *typed;       /* to put on the prompt */
	gchar      *directory;
	gchar     **program;     /* in place of a shell, or NULL */
	gchar     **variables;
	gboolean    started;
	gboolean    over;
	gboolean    worked;      /* the program ended, and well */
} Terminal;

/* From ai_gui_terminal_run() to the panel it opens. */
typedef struct
{
	gchar **program;
	gchar **variables;
} Order;

static void
order_free(gpointer data)
{
	Order *order = data;

	g_strfreev(order->program);
	g_strfreev(order->variables);
	g_free(order);
}

static void
terminal_free(gpointer data)
{
	Terminal *self = data;

	g_free(self->typed);
	g_free(self->directory);
	g_strfreev(self->program);
	g_strfreev(self->variables);
	g_free(self);
}

static void
rgba_of(guint rgb, GdkRGBA *out)
{
	out->red = (gfloat)((rgb >> 16) & 255) / 255.0f;
	out->green = (gfloat)((rgb >> 8) & 255) / 255.0f;
	out->blue = (gfloat)(rgb & 255) / 255.0f;
	out->alpha = 1.0f;
}

/* The sixteen colours from the theme's own, and libadwaita's without one. */
static void
restyle(gpointer user_data)
{
	static const guint plain[16] = {
		0x1e1e1e, 0xc01c28, 0x26a269, 0xa2734c, 0x2a7bde, 0xa347ba, 0x2aa1b3, 0xd0cfcc,
		0x5e5c64, 0xe5484f, 0x33b17a, 0xc88800, 0x4a90e2, 0xc061cb, 0x33b3c7, 0xf6f5f4
	};
	Terminal *self = user_data;
	const AiTheme *theme = ai_theme_find(ai_gui_style_get_theme(), NULL);
	GdkRGBA page, text, accent, palette[16];
	guint i;

	ai_gui_page_colour(&page);
	ai_gui_accent_colour(&accent);
	gtk_widget_get_color(self->terminal, &text);
	for (i = 0; i < 16; i++)
		rgba_of(plain[i], &palette[i]);
	if (theme != NULL && !ai_theme_is_native(theme))
	{
		rgba_of(theme->text, &text);
		for (i = 0; i < 16; i += 8)
		{
			rgba_of(i == 0 ? theme->surface : theme->muted, &palette[i]);
			rgba_of(theme->red, &palette[i + 1]);
			rgba_of(theme->green, &palette[i + 2]);
			rgba_of(theme->yellow, &palette[i + 3]);
			rgba_of(theme->accent, &palette[i + 4]);
			rgba_of(theme->number, &palette[i + 5]);
			rgba_of(theme->cyan, &palette[i + 6]);
			rgba_of(i == 0 ? theme->muted : theme->text, &palette[i + 7]);
		}
	}
	vte_terminal_set_colors(VTE_TERMINAL(self->terminal), &text, &page, palette, 16);
	vte_terminal_set_color_cursor(VTE_TERMINAL(self->terminal), &accent);
}

static void
on_spawned(VteTerminal *terminal, GPid pid, GError *error, gpointer user_data)
{
	GWeakRef *ref = user_data;
	g_autoptr(AiGuiKit) kit = g_weak_ref_get(ref);
	Terminal *self = kit != NULL ? ai_gui_kit_state(kit) : NULL;

	g_weak_ref_clear(ref);
	g_free(ref);
	if (self == NULL)
		return;
	if (error != NULL)
	{
		ai_gui_kit_show_error(kit, error->message);
		return;
	}
	self->pid = pid;
	/* it asks, and the person is there to answer */
	if (self->program != NULL)
		gtk_widget_grab_focus(self->terminal);
	if (ai_gui_kit_dev_servers(kit) != NULL)
		ai_dev_servers_add_process(ai_gui_kit_dev_servers(kit), (gint)pid);
	if (self->typed != NULL)
	{
		/* On the prompt, without the Enter: the person reads it first. */
		g_autofree gchar *line = ai_gui_plain_line(self->typed);

		vte_terminal_feed_child(terminal, line, (gssize)strlen(line));
		g_clear_pointer(&self->typed, g_free);
	}
}

static void
start(Terminal *self)
{
	const gchar *directory = self->directory != NULL ? self->directory : ai_gui_kit_directory(self->kit);
	const gchar *session = ai_gui_kit_session_id(self->kit);
	g_autofree gchar *shell = vte_get_user_shell();
	gchar *argv[2] = { NULL, NULL };
	g_auto(GStrv) environ_ = g_get_environ();
	GWeakRef *ref;
	guint i;

	if (self->started || directory == NULL)
		return;
	self->started = TRUE;
	argv[0] = shell != NULL ? shell : (gchar *)"/bin/sh";
	if (session != NULL)
		environ_ = g_environ_setenv(environ_, "AI_GLIB_SESSION", session, TRUE);
	environ_ = g_environ_setenv(environ_, "TERM", "xterm-256color", TRUE);
	environ_ = g_environ_setenv(environ_, "COLORTERM", "truecolor", TRUE);
	ref = g_new0(GWeakRef, 1);
	g_weak_ref_init(ref, self->kit);
	for (i = 0; self->variables != NULL && self->variables[i] != NULL; i++)
	{
		g_auto(GStrv) parts = g_strsplit(self->variables[i], "=", 2);

		if (parts[1] != NULL)
			environ_ = g_environ_setenv(environ_, parts[0], parts[1], TRUE);
	}
	self->worked = FALSE;
	vte_terminal_spawn_async(VTE_TERMINAL(self->terminal), VTE_PTY_DEFAULT, directory, self->program != NULL ? self->program : argv,
	                         environ_, self->program != NULL ? G_SPAWN_SEARCH_PATH : G_SPAWN_DEFAULT,
	                         NULL, NULL, NULL, -1, ai_gui_kit_get_cancellable(self->kit), on_spawned, ref);
	{
		g_autofree gchar *name = g_path_get_basename(directory);

		ai_gui_kit_set_caption(self->kit, directory);
		if (ai_gui_kit_window(self->kit) != NULL)
			ai_gui_window_panel_changed(ai_gui_kit_window(self->kit), GTK_WIDGET(self->kit), name);
	}
	ai_gui_kit_show_content(self->kit);
}

static void
on_refresh(AiGuiKit *kit)
{
	Terminal *self = ai_gui_kit_state(kit);

	/* One shell for its life: another conversation does not move it. */
	if (!self->started && (self->directory != NULL || ai_gui_kit_need_session(kit)))
		start(self);
	else if (self->started)
		ai_gui_kit_show_content(kit);
}

static void
on_exited(VteTerminal *terminal, gint status, gpointer user_data)
{
	Terminal *self = user_data;

	self->over = TRUE;
	self->pid = 0;
	vte_terminal_feed(terminal, "\r\n\033[2m[ended; press R for a new shell]\033[0m\r\n", -1);
	if (self->program != NULL)
	{
		self->worked = status == 0;
		if (self->worked)
			ai_gui_kit_say(self->kit, _("It ended well. Send the message again to go on."));
		else
			ai_gui_kit_show_error(self->kit, _("It did not end well, so you may not be signed in. What it said is below."));
	}
	ai_gui_kit_update_acts(self->kit);
}

static void
act_restart(AiGuiKit *kit, AiGuiRow *row)
{
	Terminal *self = ai_gui_kit_state(kit);

	self->over = FALSE;
	self->started = FALSE;
	self->worked = FALSE;
	g_clear_pointer(&self->program, g_strfreev);
	g_clear_pointer(&self->variables, g_strfreev);
	vte_terminal_reset(VTE_TERMINAL(self->terminal), TRUE, TRUE);
	start(self);
	gtk_widget_grab_focus(self->terminal);
	ai_gui_kit_update_acts(kit);
}

static gchar *
why_restart(AiGuiKit *kit, AiGuiRow *row)
{
	return ((Terminal *)ai_gui_kit_state(kit))->over ? NULL : g_strdup("");
}

static void
act_retry(AiGuiKit *kit, AiGuiRow *row)
{
	if (ai_gui_kit_window(kit) != NULL)
		ai_actions_run(ai_gui_window_get_actions(ai_gui_kit_window(kit)), "retry");
}

static gchar *
why_retry(AiGuiKit *kit, AiGuiRow *row)
{
	return ((Terminal *)ai_gui_kit_state(kit))->worked ? NULL : g_strdup("");
}

static void
act_compose(AiGuiKit *kit, AiGuiRow *row)
{
	Terminal *self = ai_gui_kit_state(kit);
	g_autofree gchar *text = vte_terminal_get_text_selected(VTE_TERMINAL(self->terminal), VTE_FORMAT_TEXT);
	g_autofree gchar *plain = ai_gui_plain_text(text);
	g_autofree gchar *quoted = NULL;
	const gchar *fence = "```";

	g_strchomp(plain);
	if (*plain == '\0')
	{
		ai_gui_kit_say(kit, _("Select some of the output first"));
		return;
	}
	/* A fence that the text itself does not close. */
	if (strstr(plain, "```") != NULL)
		fence = "~~~~~~";
	quoted = g_strdup_printf("%s\n%s\n%s\n", fence, plain, fence);
	if (ai_gui_kit_window(kit) != NULL)
		ai_gui_window_compose(ai_gui_kit_window(kit), quoted);
}

static void
act_another(AiGuiKit *kit, AiGuiRow *row)
{
	g_autofree gchar *argument = NULL;

	if (ai_gui_kit_window(kit) == NULL || ai_gui_kit_directory(kit) == NULL)
		return;
	/* A different argument is what makes it another one. */
	argument = g_strdup_printf("in %s#%u", ai_gui_kit_directory(kit), g_random_int_range(1, 1000000));
	ai_gui_window_open_panel(ai_gui_kit_window(kit), "terminal", argument);
}

static void
zoom(Terminal *self, gdouble by)
{
	gdouble scale = vte_terminal_get_font_scale(VTE_TERMINAL(self->terminal));

	vte_terminal_set_font_scale(VTE_TERMINAL(self->terminal), by == 0.0 ? 1.0 : CLAMP(scale * by, 0.5, 3.0));
}

/* What belongs to the terminal even while a program in it has the keys. */
static gboolean
on_terminal_key(GtkEventControllerKey *controller, guint keyval, guint code, GdkModifierType state, gpointer user_data)
{
	Terminal *self = user_data;
	guint key = gdk_keyval_to_lower(keyval);
	GdkModifierType both = GDK_CONTROL_MASK | GDK_SHIFT_MASK;

	if (self->over && keyval == GDK_KEY_R)
	{
		act_restart(self->kit, NULL);
		return TRUE;
	}
	if ((state & both) == both && key == GDK_KEY_c)
		vte_terminal_copy_clipboard_format(VTE_TERMINAL(self->terminal), VTE_FORMAT_TEXT);
	else if ((state & both) == both && key == GDK_KEY_v)
		vte_terminal_paste_clipboard(VTE_TERMINAL(self->terminal));
	else if ((state & both) == both && key == GDK_KEY_e)
		act_compose(self->kit, NULL);
	else if ((state & GDK_CONTROL_MASK) && (keyval == GDK_KEY_plus || keyval == GDK_KEY_equal))
		zoom(self, 1.1);
	else if ((state & GDK_CONTROL_MASK) && keyval == GDK_KEY_minus)
		zoom(self, 1.0 / 1.1);
	else if ((state & GDK_CONTROL_MASK) && keyval == GDK_KEY_0)
		zoom(self, 0.0);
	else
		return FALSE;
	return TRUE;
}

static const AiGuiAct ACTS[] = {
	{ NULL, N_("Put the selection in the message (Ctrl+Shift+E)"), "mail-send-symbolic", AI_GUI_ACT_PANEL | AI_GUI_ACT_PRIMARY, act_compose, NULL },
	{ NULL, N_("Another terminal"), "tab-new-symbolic", AI_GUI_ACT_PANEL | AI_GUI_ACT_PRIMARY, act_another, NULL },
	{ "t", N_("Send the last message again"), "mail-forward-symbolic", AI_GUI_ACT_PANEL | AI_GUI_ACT_PRIMARY, act_retry, why_retry },
	{ "R", N_("A new shell"), "view-refresh-symbolic", AI_GUI_ACT_PANEL | AI_GUI_ACT_PRIMARY, act_restart, why_restart },
	{ NULL, NULL, NULL, 0, NULL, NULL }
};

static void
on_gone(gpointer data, GObject *where)
{
	ai_gui_style_remove_changed(restyle, data);
}

static GtkWidget *
terminal_create(AiGuiWindow *window, const gchar *argument)
{
	Terminal *self = g_new0(Terminal, 1);
	GtkWidget *panel = ai_gui_kit_new(window, ACTS, self, terminal_free);
	GtkWidget *scroll = gtk_scrolled_window_new();
	GtkEventController *keys = gtk_event_controller_key_new();

	self->kit = AI_GUI_KIT(panel);
	if (argument != NULL && g_str_has_prefix(argument, "run "))
		self->typed = g_strdup(argument + 4);
	else if (argument != NULL && g_str_has_prefix(argument, "in "))
	{
		gchar *mark;

		self->directory = g_strdup(argument + 3);
		mark = strrchr(self->directory, '#');
		if (mark != NULL)
			*mark = '\0';
	}
	else if (argument != NULL && g_str_has_prefix(argument, "program#") && window != NULL)
	{
		Order *order = g_object_steal_data(G_OBJECT(window), "ai-terminal-order");

		if (order != NULL)
		{
			self->program = g_steal_pointer(&order->program);
			self->variables = g_steal_pointer(&order->variables);
			order_free(order);
		}
	}
	self->terminal = vte_terminal_new();
	vte_terminal_set_scrollback_lines(VTE_TERMINAL(self->terminal), 10000);
	vte_terminal_set_scroll_on_output(VTE_TERMINAL(self->terminal), FALSE);
	vte_terminal_set_scroll_on_keystroke(VTE_TERMINAL(self->terminal), TRUE);
	vte_terminal_set_mouse_autohide(VTE_TERMINAL(self->terminal), TRUE);
	vte_terminal_set_audible_bell(VTE_TERMINAL(self->terminal), FALSE);
	vte_terminal_set_allow_hyperlink(VTE_TERMINAL(self->terminal), FALSE);
	vte_terminal_set_bold_is_bright(VTE_TERMINAL(self->terminal), FALSE);
	gtk_widget_add_css_class(self->terminal, "aip-terminal");
	/* Keys go to the program, not to the window's sequences. */
	g_object_set_data(G_OBJECT(self->terminal), "ai-gui-typing", GINT_TO_POINTER(TRUE));
	g_signal_connect(self->terminal, "child-exited", G_CALLBACK(on_exited), self);
	gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
	g_signal_connect(keys, "key-pressed", G_CALLBACK(on_terminal_key), self);
	gtk_widget_add_controller(self->terminal, keys);
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), self->terminal);
	ai_gui_kit_set_content(self->kit, scroll);
	ai_gui_style_add_changed(restyle, self);
	g_object_weak_ref(G_OBJECT(self->terminal), on_gone, self);
	restyle(self);
	ai_gui_kit_set_refresh(self->kit, on_refresh);
	ai_gui_kit_refresh(self->kit);
	return panel;
}

/* A key the terminal has is the terminal's. */
static gboolean
terminal_key(GtkWidget *panel, const gchar *key)
{
	Terminal *self = ai_gui_kit_state(AI_GUI_KIT(panel));

	return gtk_widget_has_focus(self->terminal) ? FALSE : ai_gui_kit_key(panel, key);
}

gboolean
ai_gui_terminal_is_built(void)
{
	return TRUE;
}

void
ai_gui_terminal_run(AiGuiWindow *window, const gchar * const *argv, const gchar * const *env)
{
	g_autofree gchar *argument = g_strdup_printf("program#%u", g_random_int_range(1, 1000000));
	Order *order = g_new0(Order, 1);

	order->program = g_strdupv((gchar **)argv);
	order->variables = g_strdupv((gchar **)env);
	g_object_set_data_full(G_OBJECT(window), "ai-terminal-order", order, order_free);
	ai_gui_window_open_panel(window, "terminal", argument);
}

#else

gboolean
ai_gui_terminal_is_built(void)
{
	return FALSE;
}

void
ai_gui_terminal_run(AiGuiWindow *window, const gchar * const *argv, const gchar * const *env)
{
}

static void
on_refresh(AiGuiKit *kit)
{
	ai_gui_kit_show_empty(kit, "utilities-terminal-symbolic", _("No terminal in this build"),
	                      _("ai-gui was built without VTE for GTK 4. On Fedora it is vte291-gtk4-devel."));
}

static GtkWidget *
terminal_create(AiGuiWindow *window, const gchar *argument)
{
	GtkWidget *panel = ai_gui_kit_new(window, NULL, NULL, NULL);

	ai_gui_kit_set_refresh(AI_GUI_KIT(panel), on_refresh);
	ai_gui_kit_refresh(AI_GUI_KIT(panel));
	return panel;
}

static gboolean
terminal_key(GtkWidget *panel, const gchar *key)
{
	return ai_gui_kit_key(panel, key);
}

#endif

const AiGuiPanelClass ai_gui_panel_terminal = {
	"terminal", N_("Terminal"), "utilities-terminal-symbolic", "terminal", TRUE,
	terminal_create, ai_gui_kit_set_session, terminal_key
};
