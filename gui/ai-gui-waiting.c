/*
 * ai-gui-waiting.c - Everything in the program that waits for an answer
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "ai-gui-waiting.h"
#include "ai-gui-i18n.h"

typedef struct
{
	AiInteraction *interaction;
	gpointer       owner;        /* weak */
	gint64         shown_us;     /* 0: nobody has seen it yet */
	gulong         resolved_id;
	GObject       *source;       /* who asked: watched, not held */
	AiGuiWaiting  *queue;
} WaitingEntry;

struct _AiGuiWaiting
{
	GObject parent_instance;

	GPtrArray *entries;          /* WaitingEntry, oldest first */
};

static void
waiting_list_model_init(GListModelInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(AiGuiWaiting, ai_gui_waiting, G_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(G_TYPE_LIST_MODEL, waiting_list_model_init))

enum
{
	SIGNAL_CHANGED,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

static void
on_source_gone(
	gpointer  user_data,
	GObject  *where_it_was
);

static void
waiting_entry_free(gpointer data)
{
	WaitingEntry *entry = data;

	if (entry->source != NULL)
		g_object_weak_unref(entry->source, on_source_gone, entry);
	g_clear_signal_handler(&entry->resolved_id, entry->interaction);
	g_clear_weak_pointer(&entry->owner);
	g_clear_object(&entry->interaction);
	g_free(entry);
}

static WaitingEntry *
waiting_find(
	AiGuiWaiting  *self,
	AiInteraction *interaction,
	guint         *position
){
	guint i;

	for (i = 0; i < self->entries->len; i++)
	{
		WaitingEntry *entry = g_ptr_array_index(self->entries, i);

		if (entry->interaction != interaction)
			continue;
		if (position != NULL)
			*position = i;
		return entry;
	}
	return NULL;
}

/* However it ends -- answered here, by a key elsewhere, withdrawn with the
 * turn -- this is the one place a request leaves the queue. */
static void
on_resolved(
	AiInteraction *interaction,
	gpointer       user_data
){
	AiGuiWaiting *self = user_data;
	guint position = 0;

	if (waiting_find(self, interaction, &position) == NULL)
		return;
	g_ptr_array_remove_index(self->entries, position);
	g_list_model_items_changed(G_LIST_MODEL(self), position, 1, 0);
	g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
}

/* Whoever asked is gone, and nobody would read the answer: it must not stay
 * in front of a person, least of all in another conversation. */
static void
on_source_gone(
	gpointer  user_data,
	GObject  *where_it_was
){
	WaitingEntry *entry = user_data;
	AiGuiWaiting *self = entry->queue;
	g_autoptr(AiInteraction) interaction = g_object_ref(entry->interaction);
	guint position = 0;

	entry->source = NULL;
	if (waiting_find(self, interaction, &position) == NULL)
		return;
	g_ptr_array_remove_index(self->entries, position);
	g_list_model_items_changed(G_LIST_MODEL(self), position, 1, 0);
	g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
	ai_interaction_dismiss(interaction);
}

typedef struct
{
	AiGuiWaiting *self;          /* weak */
	gpointer      owner;         /* weak */
} WaitingWatch;

static void
waiting_watch_free(
	gpointer  data,
	GClosure *closure
){
	WaitingWatch *watch = data;

	g_clear_weak_pointer(&watch->self);
	g_clear_weak_pointer(&watch->owner);
	g_free(watch);
}

static gboolean
on_interaction(
	AiInteractive *source,
	AiInteraction *interaction,
	gpointer       user_data
){
	WaitingWatch *watch = user_data;
	AiGuiWaiting *self = watch->self;
	WaitingEntry *entry;

	/* Nobody can show it: FALSE, and the engine is told no. */
	if (self == NULL || (watch->owner == NULL))
		return FALSE;
	if (waiting_find(self, interaction, NULL) != NULL)
		return TRUE;
	entry = g_new0(WaitingEntry, 1);
	entry->interaction = g_object_ref(interaction);
	g_set_weak_pointer(&entry->owner, watch->owner);
	entry->resolved_id = g_signal_connect(interaction, "resolved",
	                                      G_CALLBACK(on_resolved), self);
	entry->queue = self;
	entry->source = G_OBJECT(source);
	g_object_weak_ref(entry->source, on_source_gone, entry);
	g_ptr_array_add(self->entries, entry);
	g_list_model_items_changed(G_LIST_MODEL(self), self->entries->len - 1, 0, 1);
	g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
	return TRUE;
}

void
ai_gui_waiting_watch(
	AiGuiWaiting  *self,
	AiInteractive *source,
	GObject       *owner
){
	WaitingWatch *watch;

	g_return_if_fail(AI_GUI_IS_WAITING(self));
	g_return_if_fail(AI_IS_INTERACTIVE(source));
	g_return_if_fail(G_IS_OBJECT(owner));

	if (g_object_get_data(G_OBJECT(source), "ai-gui-waiting") == self)
		return;
	g_object_set_data(G_OBJECT(source), "ai-gui-waiting", self);
	watch = g_new0(WaitingWatch, 1);
	g_set_weak_pointer(&watch->self, self);
	g_set_weak_pointer(&watch->owner, owner);
	g_signal_connect_data(source, "interaction", G_CALLBACK(on_interaction),
	                      watch, waiting_watch_free, 0);
}

GObject *
ai_gui_waiting_get_owner(
	AiGuiWaiting  *self,
	AiInteraction *interaction
){
	WaitingEntry *entry;

	g_return_val_if_fail(AI_GUI_IS_WAITING(self), NULL);
	entry = waiting_find(self, interaction, NULL);
	return entry != NULL ? entry->owner : NULL;
}

AiInteraction *
ai_gui_waiting_get_oldest(
	AiGuiWaiting *self,
	GObject      *owner
){
	guint i;

	g_return_val_if_fail(AI_GUI_IS_WAITING(self), NULL);
	for (i = 0; i < self->entries->len; i++)
	{
		WaitingEntry *entry = g_ptr_array_index(self->entries, i);

		if (owner == NULL || entry->owner == (gpointer)owner)
			return entry->interaction;
	}
	return NULL;
}

guint
ai_gui_waiting_count(
	AiGuiWaiting *self,
	GObject      *owner
){
	guint count = 0;
	guint i;

	g_return_val_if_fail(AI_GUI_IS_WAITING(self), 0);
	for (i = 0; i < self->entries->len; i++)
	{
		WaitingEntry *entry = g_ptr_array_index(self->entries, i);

		if (owner == NULL || entry->owner == (gpointer)owner)
			count++;
	}
	return count;
}

void
ai_gui_waiting_shown(
	AiGuiWaiting  *self,
	AiInteraction *interaction,
	gint64         now_us
){
	WaitingEntry *entry;

	g_return_if_fail(AI_GUI_IS_WAITING(self));
	entry = waiting_find(self, interaction, NULL);
	if (entry != NULL && entry->shown_us == 0)
		entry->shown_us = now_us;
}

gboolean
ai_gui_waiting_may_answer(
	AiGuiWaiting  *self,
	AiInteraction *interaction,
	gint64         now_us
){
	WaitingEntry *entry;

	g_return_val_if_fail(AI_GUI_IS_WAITING(self), FALSE);
	entry = waiting_find(self, interaction, NULL);

	/* Never shown is never answered: a key cannot mean what nobody saw. */
	return entry != NULL && entry->shown_us != 0 &&
	       now_us - entry->shown_us >= AI_GUI_WAITING_GUARD_US;
}

AiApprovalRule *
ai_gui_stored_rule(
	AiInteraction *interaction,
	guint          option
){
	AiInteractionChoice choice = AI_INTERACTION_CHOICE_NONE;
	const gchar *label = NULL;
	const gchar *cwd;
	g_autoptr(AiApprovalRule) rule = NULL;
	g_autofree gchar *what = NULL;
	g_autofree gchar *says = NULL;

	g_return_val_if_fail(AI_IS_INTERACTION(interaction), NULL);

	if (!ai_interaction_get_option(interaction, option, &choice, &label) || label == NULL ||
	    (choice != AI_INTERACTION_CHOICE_ALLOW_SESSION && choice != AI_INTERACTION_CHOICE_ALLOW_ALWAYS))
		return NULL;

	/* Which project it is for is not part of what it says. */
	cwd = ai_interaction_get_cwd(interaction);
	rule = ai_approval_rule_new_for_interaction(interaction, cwd != NULL ? cwd : "/");
	if (rule == NULL)
		return NULL;
	what = ai_approval_rule_dup_description(rule);
	says = g_strdup_printf("%s: %s", choice == AI_INTERACTION_CHOICE_ALLOW_SESSION
		? _("Allow for this session") : _("Always allow"), what);
	return g_str_equal(label, says) ? g_steal_pointer(&rule) : NULL;
}

/* ================================================================
 * GListModel, GObject
 * ================================================================ */

static GType
waiting_get_item_type(GListModel *model)
{
	return AI_TYPE_INTERACTION;
}

static guint
waiting_get_n_items(GListModel *model)
{
	return AI_GUI_WAITING(model)->entries->len;
}

static gpointer
waiting_get_item(
	GListModel *model,
	guint       position
){
	AiGuiWaiting *self = AI_GUI_WAITING(model);

	if (position >= self->entries->len)
		return NULL;
	return g_object_ref(((WaitingEntry *)g_ptr_array_index(self->entries, position))->interaction);
}

static void
waiting_list_model_init(GListModelInterface *iface)
{
	iface->get_item_type = waiting_get_item_type;
	iface->get_n_items = waiting_get_n_items;
	iface->get_item = waiting_get_item;
}

static void
ai_gui_waiting_finalize(GObject *object)
{
	g_ptr_array_unref(AI_GUI_WAITING(object)->entries);
	G_OBJECT_CLASS(ai_gui_waiting_parent_class)->finalize(object);
}

static void
ai_gui_waiting_class_init(AiGuiWaitingClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = ai_gui_waiting_finalize;
	signals[SIGNAL_CHANGED] = g_signal_new("changed", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void
ai_gui_waiting_init(AiGuiWaiting *self)
{
	self->entries = g_ptr_array_new_with_free_func(waiting_entry_free);
}

AiGuiWaiting *
ai_gui_waiting_new(void)
{
	return g_object_new(AI_GUI_TYPE_WAITING, NULL);
}

AiGuiWaiting *
ai_gui_waiting_get_default(void)
{
	static AiGuiWaiting *waiting;

	if (waiting == NULL)
		waiting = ai_gui_waiting_new();
	return waiting;
}
