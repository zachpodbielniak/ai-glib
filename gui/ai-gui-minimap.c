/*
 * ai-gui-minimap.c - The turns of a conversation, small, beside it
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "ai-gui-minimap.h"
#include "ai-gui-i18n.h"

#define MARK_STEP  (12.0)
#define MARK_MIN   (5.0)
#define MARK_MAX   (16.0)

struct _AiGuiMinimap
{
	GtkWidget parent_instance;

	AiTurnIndex *turns;
	gint         current;
	gint         hover;
	gulong       items_id;
	gulong       turn_id;
};

G_DEFINE_FINAL_TYPE(AiGuiMinimap, ai_gui_minimap, GTK_TYPE_WIDGET)

enum
{
	SIGNAL_GOTO_TURN,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

/* Marks are spread evenly and stand in the middle; with more turns than
 * there is room they come closer, and then several share a pixel. */
static void
minimap_layout(
	AiGuiMinimap *self,
	gdouble      *out_top,
	gdouble      *out_step
){
	gint n = self->turns != NULL ? (gint)ai_turn_index_get_n_turns(self->turns) : 0;
	gdouble height = gtk_widget_get_height(GTK_WIDGET(self));

	*out_step = n > 0 ? MIN(MARK_STEP, height / n) : MARK_STEP;
	*out_top = (height - *out_step * n) / 2.0;
}

static gint
minimap_turn_at(
	AiGuiMinimap *self,
	gdouble       y
){
	gdouble top;
	gdouble step;
	gint n = self->turns != NULL ? (gint)ai_turn_index_get_n_turns(self->turns) : 0;
	gint at;

	if (n == 0)
		return -1;
	minimap_layout(self, &top, &step);
	at = (gint)((y - top) / step);
	return y < top || at >= n ? -1 : at;
}

static void
minimap_snapshot(
	GtkWidget   *widget,
	GtkSnapshot *snapshot
){
	AiGuiMinimap *self = AI_GUI_MINIMAP(widget);
	guint n = self->turns != NULL ? ai_turn_index_get_n_turns(self->turns) : 0;
	gdouble width = gtk_widget_get_width(widget);
	gdouble top;
	gdouble step;
	gdouble last = -10.0;
	GdkRGBA ink;
	GdkRGBA accent;
	guint i;

	minimap_layout(self, &top, &step);
	/* Its own colour is the accent (ai_gui_chat_css()), the theme's. */
	gtk_widget_get_color(widget, &accent);
	gtk_widget_get_color(gtk_widget_get_parent(widget), &ink);
	for (i = 0; i < n; i++)
	{
		AiTurn *turn = ai_turn_index_get_turn(self->turns, i);
		gdouble y = top + step * (i + 0.5);
		gdouble length = CLAMP(MARK_MIN + ai_turn_get_n_blocks(turn) * 1.5, MARK_MIN, MARK_MAX);
		gboolean here = (gint)i == self->current;
		gboolean failed = ai_turn_get_n_errors(turn) > 0;
		GdkRGBA colour = ink;

		if (y - last < 2.0 && !here && (gint)i != self->hover)
			continue;
		last = y;
		colour.alpha = (gint)i == self->hover ? 0.9f : failed ? 0.55f : 0.28f;
		if (here)
		{
			colour = accent;
			length = MARK_MAX;
		}
		if ((gint)i == self->hover)
			length = MARK_MAX + 2.0;
		gtk_snapshot_append_color(snapshot, &colour,
			&GRAPHENE_RECT_INIT((gfloat)(width - length - 2.0), (gfloat)(y - 1.0), (gfloat)length, 2.0f));
	}
}

static void
on_motion(
	GtkEventControllerMotion *controller,
	gdouble                   x,
	gdouble                   y,
	gpointer                  user_data
){
	AiGuiMinimap *self = user_data;
	gint hover = minimap_turn_at(self, y);

	if (hover == self->hover)
		return;
	self->hover = hover;
	gtk_widget_set_cursor_from_name(GTK_WIDGET(self), hover >= 0 ? "pointer" : NULL);
	gtk_widget_trigger_tooltip_query(GTK_WIDGET(self));
	gtk_widget_queue_draw(GTK_WIDGET(self));
}

static void
on_leave(
	GtkEventControllerMotion *controller,
	gpointer                  user_data
){
	AiGuiMinimap *self = user_data;

	self->hover = -1;
	gtk_widget_queue_draw(GTK_WIDGET(self));
}

static void
on_released(
	GtkGestureClick *gesture,
	gint             n_press,
	gdouble          x,
	gdouble          y,
	gpointer         user_data
){
	AiGuiMinimap *self = user_data;
	gint turn = minimap_turn_at(self, y);

	if (turn >= 0)
		g_signal_emit(self, signals[SIGNAL_GOTO_TURN], 0, (guint)turn);
}

/* What was asked, and what it took.  Plain labels: a tooltip's text would
 * be easy to hand to Pango as markup, and this is a person's own words
 * with a model's file names in them. */
static gboolean
on_query_tooltip(
	GtkWidget  *widget,
	gint        x,
	gint        y,
	gboolean    keyboard,
	GtkTooltip *tooltip,
	gpointer    user_data
){
	AiGuiMinimap *self = AI_GUI_MINIMAP(widget);
	gint at = minimap_turn_at(self, y);
	AiTurn *turn = at >= 0 ? ai_turn_index_get_turn(self->turns, (guint)at) : NULL;
	g_autofree gchar *facts = NULL;
	g_autofree gchar *when = NULL;
	g_autofree gchar *below = NULL;
	GtkWidget *box;
	GtkWidget *label;

	if (turn == NULL)
		return FALSE;
	facts = ai_turn_dup_summary(turn);
	when = ai_view_format_time(ai_turn_get_started_at(turn), 0);
	below = g_strdup_printf("%s%s%s", when, *when != '\0' && *facts != '\0' ? " \xc2\xb7 " : "", facts);
	box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	label = gtk_label_new(ai_turn_get_title(turn));
	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	gtk_label_set_max_width_chars(GTK_LABEL(label), 44);
	gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
	gtk_box_append(GTK_BOX(box), label);
	if (*below != '\0')
	{
		label = gtk_label_new(below);
		gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
		gtk_widget_add_css_class(label, "ai-tip-facts");
		gtk_box_append(GTK_BOX(box), label);
	}
	gtk_tooltip_set_custom(tooltip, box);
	return TRUE;
}

static void
on_turns_changed(
	GListModel *model,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	AiGuiMinimap *self = user_data;

	/* One turn is the whole conversation: nothing to find in it. */
	gtk_widget_set_visible(GTK_WIDGET(self), ai_turn_index_get_n_turns(self->turns) > 1);
	gtk_widget_queue_draw(GTK_WIDGET(self));
}

void
ai_gui_minimap_set_turns(
	AiGuiMinimap *self,
	AiTurnIndex  *turns
){
	g_return_if_fail(AI_GUI_IS_MINIMAP(self));

	if (self->turns == turns)
		return;
	if (self->turns != NULL)
	{
		g_clear_signal_handler(&self->items_id, self->turns);
		g_clear_signal_handler(&self->turn_id, self->turns);
	}
	g_set_object(&self->turns, turns);
	self->current = -1;
	self->hover = -1;
	if (turns == NULL)
	{
		gtk_widget_set_visible(GTK_WIDGET(self), FALSE);
		return;
	}
	self->items_id = g_signal_connect(turns, "items-changed", G_CALLBACK(on_turns_changed), self);
	self->turn_id = g_signal_connect_swapped(turns, "turn-changed", G_CALLBACK(gtk_widget_queue_draw), self);
	on_turns_changed(G_LIST_MODEL(turns), 0, 0, 0, self);
}

void
ai_gui_minimap_set_current(
	AiGuiMinimap *self,
	gint          turn
){
	g_return_if_fail(AI_GUI_IS_MINIMAP(self));

	if (self->current == turn)
		return;
	self->current = turn;
	gtk_widget_queue_draw(GTK_WIDGET(self));
}

static void
minimap_measure(
	GtkWidget      *widget,
	GtkOrientation  orientation,
	gint            for_size,
	gint           *minimum,
	gint           *natural,
	gint           *minimum_baseline,
	gint           *natural_baseline
){
	*minimum = *natural = orientation == GTK_ORIENTATION_HORIZONTAL ? 22 : 40;
}

static void
ai_gui_minimap_dispose(GObject *object)
{
	AiGuiMinimap *self = AI_GUI_MINIMAP(object);

	if (self->turns != NULL)
	{
		g_clear_signal_handler(&self->items_id, self->turns);
		g_clear_signal_handler(&self->turn_id, self->turns);
	}
	g_clear_object(&self->turns);
	G_OBJECT_CLASS(ai_gui_minimap_parent_class)->dispose(object);
}

static void
ai_gui_minimap_class_init(AiGuiMinimapClass *klass)
{
	GtkWidgetClass *widget_class = GTK_WIDGET_CLASS(klass);

	G_OBJECT_CLASS(klass)->dispose = ai_gui_minimap_dispose;
	widget_class->snapshot = minimap_snapshot;
	widget_class->measure = minimap_measure;
	gtk_widget_class_set_css_name(widget_class, "aiminimap");
	signals[SIGNAL_GOTO_TURN] = g_signal_new("goto-turn", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_UINT);
}

static void
ai_gui_minimap_init(AiGuiMinimap *self)
{
	GtkEventController *motion = gtk_event_controller_motion_new();
	GtkGesture *click = gtk_gesture_click_new();

	self->current = -1;
	self->hover = -1;
	g_signal_connect(motion, "motion", G_CALLBACK(on_motion), self);
	g_signal_connect(motion, "leave", G_CALLBACK(on_leave), self);
	gtk_widget_add_controller(GTK_WIDGET(self), motion);
	g_signal_connect(click, "released", G_CALLBACK(on_released), self);
	gtk_widget_add_controller(GTK_WIDGET(self), GTK_EVENT_CONTROLLER(click));
	gtk_widget_set_has_tooltip(GTK_WIDGET(self), TRUE);
	g_signal_connect(self, "query-tooltip", G_CALLBACK(on_query_tooltip), NULL);
	gtk_accessible_update_property(GTK_ACCESSIBLE(self), GTK_ACCESSIBLE_PROPERTY_LABEL,
		_("The turns of this conversation"), -1);
	gtk_widget_set_visible(GTK_WIDGET(self), FALSE);
}

GtkWidget *
ai_gui_minimap_new(void)
{
	return g_object_new(AI_GUI_TYPE_MINIMAP, NULL);
}
