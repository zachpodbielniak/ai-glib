/*
 * ai-gui-claim.c - Who runs the turns of a conversation
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include <unistd.h>

#include "ai-gui-claim.h"
#include "ai-gui-i18n.h"

typedef struct
{
	gchar         *store;
	gchar         *id;
	gboolean       stop;
	guint          wait_ms;
	AiInteraction *interaction;
} ClaimJob;

static void
claim_job_free(gpointer data)
{
	ClaimJob *job = data;

	g_free(job->store);
	g_free(job->id);
	g_clear_object(&job->interaction);
	g_free(job);
}

void
ai_gui_claim_free(AiGuiClaim *claim)
{
	if (claim == NULL)
		return;
	if (claim->fd >= 0)
		close(claim->fd);
	g_free(claim->holder);
	g_free(claim->error);
	g_free(claim);
}

gint
ai_gui_claim_steal_fd(AiGuiClaim *claim)
{
	gint fd = claim->fd;

	claim->fd = -1;
	return fd;
}

gchar *
ai_gui_claim_dup_reason(const AiGuiClaim *claim)
{
	if (claim->fd >= 0)
		return NULL;
	if (claim->error != NULL)
		return g_strdup(claim->error);
	if (claim->asks)
		return g_strdup(_("Running headless: it stopped to ask you something, and goes on from your answer."));
	if (claim->holder != NULL)
		return g_strdup_printf(_("Running in %s. You can read along; it can be used here once it is closed there."),
			claim->holder);
	return g_strdup(_("Running headless. You can read along, or stop it and take over."));
}

/* What a thread without a window stopped for, dropped: whoever takes it
 * over does not answer it. On a worker, with the claim held. */
static gboolean
drop_question(const ClaimJob *job, AiThreadRecord *record, GError **error)
{
	ai_thread_record_set_state(record, AI_THREAD_STATE_STOPPED, "taken over in ai-gui", g_get_real_time());
	return ai_thread_record_save(record, job->store, error);
}

static void
claim_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	const ClaimJob *job = data;
	AiGuiClaim *claim = g_new0(AiGuiClaim, 1);
	gint64 deadline = g_get_monotonic_time() + (gint64)job->wait_ms * 1000;
	g_autoptr(GError) error = NULL;
	g_autoptr(AiThreadRecord) record = NULL;

	claim->fd = -1;
	if (job->stop && ai_thread_is_running(job->store, job->id) &&
		!ai_thread_post(job->store, job->id, AI_THREAD_POST_STOP, NULL, g_get_real_time(), &error))
	{
		claim->error = g_strdup(error->message);
		g_task_return_pointer(task, claim, (GDestroyNotify)ai_gui_claim_free);
		return;
	}
	/* in short waits, so that closing the window is not held up by it */
	do
	{
		g_clear_error(&error);
		claim->fd = ai_thread_claim(job->store, job->id, MIN(job->wait_ms, 250), &error);
	}
	while (claim->fd < 0 && g_error_matches(error, G_IO_ERROR, G_IO_ERROR_BUSY) &&
		g_get_monotonic_time() < deadline && !g_cancellable_is_cancelled(cancellable));

	if (claim->fd < 0 && g_error_matches(error, G_IO_ERROR, G_IO_ERROR_BUSY))
		claim->holder = ai_thread_dup_holder(job->store, job->id);
	else if (claim->fd < 0)
		claim->error = g_strdup(error->message);
	/* One that nobody wrote yet has no record. */
	if (claim->fd >= 0 && (record = ai_thread_record_load(job->store, job->id, NULL)) != NULL &&
		ai_thread_record_get_state(record) == AI_THREAD_STATE_WAITING)
	{
		g_clear_error(&error);
		if (!job->stop)
			claim->asks = TRUE;
		else if (!drop_question(job, record, &error))
			claim->error = g_strdup(error->message);
		if (claim->asks || claim->error != NULL)
			close(ai_gui_claim_steal_fd(claim));
	}
	g_task_return_pointer(task, claim, (GDestroyNotify)ai_gui_claim_free);
}

void
ai_gui_claim_async(const gchar *store, const gchar *id, gboolean stop, guint wait_ms, GCancellable *cancellable, GAsyncReadyCallback callback, gpointer user_data)
{
	g_autoptr(GTask) task = g_task_new(NULL, cancellable, callback, user_data);
	ClaimJob *job = g_new0(ClaimJob, 1);

	job->store = g_strdup(store);
	job->id = g_strdup(id);
	job->stop = stop;
	job->wait_ms = wait_ms;
	g_task_set_task_data(task, job, claim_job_free);
	g_task_run_in_thread(task, claim_thread);
}

AiGuiClaim *
ai_gui_claim_finish(GAsyncResult *result, GError **error)
{
	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
answer_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	const ClaimJob *job = data;
	GError *error = NULL;

	if (ai_thread_answer(job->store, job->id, job->interaction, g_get_real_time(), &error) &&
		ai_thread_launch(job->store, job->id, NULL, &error))
		g_task_return_boolean(task, TRUE);
	else
		g_task_return_error(task, error);
}

void
ai_gui_claim_answer_async(const gchar *store, const gchar *id, AiInteraction *interaction, GCancellable *cancellable, GAsyncReadyCallback callback, gpointer user_data)
{
	g_autoptr(GTask) task = g_task_new(NULL, cancellable, callback, user_data);
	ClaimJob *job = g_new0(ClaimJob, 1);

	job->store = g_strdup(store);
	job->id = g_strdup(id);
	job->interaction = g_object_ref(interaction);
	g_task_set_task_data(task, job, claim_job_free);
	g_task_run_in_thread(task, answer_thread);
}

gboolean
ai_gui_claim_answer_finish(GAsyncResult *result, GError **error)
{
	return g_task_propagate_boolean(G_TASK(result), error);
}
