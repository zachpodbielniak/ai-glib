/*
 * ai-http-body.c - Read one HTTP response body with a byte cap
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * soup_session_send_and_read() keeps the decoded body in one buffer with
 * no ceiling.  One answer measured in hundreds of mebibytes becomes
 * several times that in the process, and a pool of those answers is
 * enough to exhaust the machine.  The read here stops one byte past
 * AiClient:max-response-bytes.
 */

#include "config.h"

#include <string.h>

#include "core/ai-http-body-private.h"
#include "core/ai-http-error.h"

/* One read.  Large enough that a normal answer is a handful of rounds. */
#define AI_HTTP_READ_CHUNK ((gsize) 64 * 1024)

/*
 * How much of a non-success body is kept; the rest is not read.  It has to
 * hold the whole JSON of an error, or the provider's message cannot be taken
 * out of it: Gemini sends some kilobytes of details beside the message.
 */
#define AI_HTTP_ERROR_READ_CAP ((guint64) 64 * 1024)

/* The most a body may have with any setting: what a GByteArray holds with
 * room for one more read. */
#define AI_HTTP_BODY_MOST ((guint64) G_MAXINT)

static void
ai_http_body_too_large(GError  **error,
                       guint64   max_bytes)
{
    g_set_error(error, AI_ERROR, AI_ERROR_RESPONSE_TOO_LARGE,
                "Response exceeds AiClient:max-response-bytes "
                "(%" G_GUINT64_FORMAT " bytes)",
                max_bytes);
}

void
ai_http_message_hold(SoupMessage *message)
{
    g_return_if_fail(SOUP_IS_MESSAGE(message));

    soup_message_add_flags(message, SOUP_MESSAGE_NO_REDIRECT);
    soup_message_disable_feature(message, SOUP_TYPE_AUTH_MANAGER);
}

gboolean
ai_http_collected_ok(AiClient  *client,
                     gsize      used,
                     GError   **error)
{
    guint64 limit;

    limit = ai_client_get_max_response_bytes(client);

    if (limit == 0 || (guint64) used <= limit)
        return TRUE;

    g_set_error(error, AI_ERROR, AI_ERROR_RESPONSE_TOO_LARGE,
                "Collected response text exceeds AiClient:max-response-bytes "
                "(%" G_GUINT64_FORMAT " bytes)",
                limit);
    return FALSE;
}

/* ------------------------------------------------------------------ */
/* Limiting filter.  Reads stay on the base stream's async path so a  */
/* Soup body is never pulled from a worker thread.                    */
/* ------------------------------------------------------------------ */

typedef struct
{
    GFilterInputStream parent;
    guint64            limit;
    guint64            read_bytes;
    gboolean           overflow;
} AiHttpLimitStream;

typedef struct
{
    GFilterInputStreamClass parent_class;
} AiHttpLimitStreamClass;

G_DEFINE_TYPE(AiHttpLimitStream, ai_http_limit_stream, G_TYPE_FILTER_INPUT_STREAM)

static gssize
limit_apply(AiHttpLimitStream *self,
            gssize             n,
            GError           **error)
{
    guint64 prev;

    if (n < 0)
        return n;

    if (self->overflow)
    {
        ai_http_body_too_large(error, self->limit);
        return -1;
    }

    if (n == 0 || self->limit == 0)
        return n;

    prev = self->read_bytes;

    if (prev + (guint64) n > self->limit)
    {
        gsize keep = (gsize) (self->limit - prev);

        self->read_bytes = self->limit;
        self->overflow = TRUE;

        /*
         * The byte that passes the cap is not delivered.  A later read
         * fails, so a line reader cannot treat the oversized body as a
         * finished line.  Exactly @limit bytes may still be returned
         * from this call when the cap lands mid-buffer.
         */
        if (keep == 0)
        {
            ai_http_body_too_large(error, self->limit);
            return -1;
        }

        return (gssize) keep;
    }

    self->read_bytes = prev + (guint64) n;
    return n;
}

static gssize
limit_read(GInputStream *stream,
           void         *buffer,
           gsize         count,
           GCancellable *cancellable,
           GError      **error)
{
    AiHttpLimitStream *self = (AiHttpLimitStream *) stream;
    GInputStream *base;
    gssize n;

    if (self->overflow)
    {
        ai_http_body_too_large(error, self->limit);
        return -1;
    }

    base = g_filter_input_stream_get_base_stream(G_FILTER_INPUT_STREAM(stream));
    n = g_input_stream_read(base, buffer, count, cancellable, error);
    return limit_apply(self, n, error);
}

static void
limit_read_done(GObject      *source,
                GAsyncResult *result,
                gpointer      user_data)
{
    GTask *task = user_data;
    AiHttpLimitStream *self = (AiHttpLimitStream *) g_task_get_source_object(task);
    GError *error = NULL;
    gssize n;

    n = g_input_stream_read_finish(G_INPUT_STREAM(source), result, &error);

    if (n < 0)
    {
        g_task_return_error(task, error);
        g_object_unref(task);
        return;
    }

    n = limit_apply(self, n, &error);

    if (n < 0)
        g_task_return_error(task, error);
    else
        g_task_return_int(task, n);

    g_object_unref(task);
}

static void
limit_read_async(GInputStream       *stream,
                 void               *buffer,
                 gsize               count,
                 int                 io_priority,
                 GCancellable       *cancellable,
                 GAsyncReadyCallback callback,
                 gpointer            user_data)
{
    AiHttpLimitStream *self = (AiHttpLimitStream *) stream;
    GTask *task;
    GInputStream *base;

    task = g_task_new(stream, cancellable, callback, user_data);
    g_task_set_priority(task, io_priority);

    if (self->overflow)
    {
        GError *error = NULL;

        ai_http_body_too_large(&error, self->limit);
        g_task_return_error(task, error);
        g_object_unref(task);
        return;
    }

    /*
     * Delegate to the base stream's own async read.  The default
     * GInputStream read_async would run the sync read in a thread, and
     * a Soup body stream is tied to the session's context.
     */
    base = g_filter_input_stream_get_base_stream(G_FILTER_INPUT_STREAM(stream));
    g_input_stream_read_async(base, buffer, count, io_priority, cancellable,
                              limit_read_done, task);
}

static gssize
limit_read_finish(GInputStream *stream,
                  GAsyncResult *result,
                  GError      **error)
{
    (void) stream;
    return g_task_propagate_int(G_TASK(result), error);
}

static void
ai_http_limit_stream_init(AiHttpLimitStream *self)
{
    self->limit = 0;
    self->read_bytes = 0;
    self->overflow = FALSE;
}

static void
ai_http_limit_stream_class_init(AiHttpLimitStreamClass *klass)
{
    GInputStreamClass *stream_class = G_INPUT_STREAM_CLASS(klass);

    stream_class->read_fn = limit_read;
    stream_class->read_async = limit_read_async;
    stream_class->read_finish = limit_read_finish;
}

GInputStream *
ai_http_limit_stream_new(GInputStream *base,
                         guint64       max_bytes)
{
    AiHttpLimitStream *self;

    g_return_val_if_fail(G_IS_INPUT_STREAM(base), NULL);

    self = g_object_new(ai_http_limit_stream_get_type(),
                        "base-stream", base,
                        "close-base-stream", TRUE,
                        NULL);
    self->limit = max_bytes;
    return G_INPUT_STREAM(self);
}

/* ------------------------------------------------------------------ */
/* Whole-body read                                                     */
/* ------------------------------------------------------------------ */

typedef struct
{
    SoupMessage  *message;
    GInputStream *stream;
    GByteArray   *body;
    guint8       *chunk;
    guint64       limit;
    gboolean      error_status;
} ReadOp;

static void
read_op_free(gpointer data)
{
    ReadOp *op = data;

    g_clear_object(&op->message);
    g_clear_object(&op->stream);
    if (op->body != NULL)
        g_byte_array_free(op->body, TRUE);
    g_free(op->chunk);
    g_free(op);
}

/* The cap that a body is read with: 0 and what is too large to count up to
 * are the most there can be. */
static guint64
read_op_cap(guint64 max_bytes)
{
    return max_bytes == 0 ? AI_HTTP_BODY_MOST
                          : MIN(max_bytes, AI_HTTP_BODY_MOST);
}

static gsize
read_op_want(ReadOp *op)
{
    guint64 room;
    gsize want;

    want = AI_HTTP_READ_CHUNK;

    if (op->error_status)
    {
        if ((guint64) op->body->len >= AI_HTTP_ERROR_READ_CAP)
            return 0;

        room = AI_HTTP_ERROR_READ_CAP - (guint64) op->body->len;
    }
    else
    {
        /* One byte past the cap is enough to know it does not fit. */
        if ((guint64) op->body->len > op->limit)
            return 0;

        room = op->limit + 1 - (guint64) op->body->len;
    }

    if (room < (guint64) want)
        want = (gsize) room;

    return want;
}

static gboolean
read_op_consider(ReadOp  *op,
                 gssize   n,
                 GError **error)
{
    if (n < 0)
        return FALSE;

    if (n == 0)
        return TRUE;

    g_byte_array_append(op->body, op->chunk, (guint) n);

    if (op->error_status)
        return TRUE;

    if ((guint64) op->body->len > op->limit)
    {
        ai_http_body_too_large(error, op->limit);
        return FALSE;
    }

    return TRUE;
}

static void read_op_more(GTask *task);

static void
read_op_chunk_done(GObject      *source,
                   GAsyncResult *result,
                   gpointer      user_data)
{
    GTask *task = user_data;
    ReadOp *op = g_task_get_task_data(task);
    GError *error = NULL;
    gssize n;

    n = g_input_stream_read_finish(G_INPUT_STREAM(source), result, &error);

    if (!read_op_consider(op, n, &error))
    {
        g_task_return_error(task, error);
        g_object_unref(task);
        return;
    }

    if (n == 0 || read_op_want(op) == 0)
    {
        GBytes *bytes;

        bytes = g_byte_array_free_to_bytes(op->body);
        op->body = NULL;
        g_task_return_pointer(task, bytes, (GDestroyNotify) g_bytes_unref);
        g_object_unref(task);
        return;
    }

    read_op_more(task);
    g_object_unref(task);
}

static void
read_op_more(GTask *task)
{
    ReadOp *op = g_task_get_task_data(task);
    gsize want;

    want = read_op_want(op);

    if (want == 0)
    {
        GBytes *bytes;

        bytes = g_byte_array_free_to_bytes(op->body);
        op->body = NULL;
        g_task_return_pointer(task, bytes, (GDestroyNotify) g_bytes_unref);
        return;
    }

    g_input_stream_read_async(op->stream, op->chunk, want,
                              G_PRIORITY_DEFAULT,
                              g_task_get_cancellable(task),
                              read_op_chunk_done,
                              g_object_ref(task));
}

static void
read_op_sent(GObject      *source,
             GAsyncResult *result,
             gpointer      user_data)
{
    GTask *task = user_data;
    ReadOp *op = g_task_get_task_data(task);
    GError *error = NULL;

    op->stream = soup_session_send_finish(SOUP_SESSION(source), result, &error);

    if (op->stream == NULL)
    {
        g_task_return_error(task, error);
        g_object_unref(task);
        return;
    }

    op->error_status = !SOUP_STATUS_IS_SUCCESSFUL(
        soup_message_get_status(op->message));
    read_op_more(task);
    g_object_unref(task);
}

void
ai_http_read_bounded_async(SoupSession         *session,
                           SoupMessage         *message,
                           guint64              max_bytes,
                           GCancellable        *cancellable,
                           GAsyncReadyCallback  callback,
                           gpointer             user_data)
{
    GTask *task;
    ReadOp *op;

    g_return_if_fail(SOUP_IS_SESSION(session));
    g_return_if_fail(SOUP_IS_MESSAGE(message));

    ai_http_message_hold(message);

    task = g_task_new(session, cancellable, callback, user_data);
    op = g_new0(ReadOp, 1);
    op->message = g_object_ref(message);
    op->body = g_byte_array_new();
    op->chunk = g_malloc(AI_HTTP_READ_CHUNK);
    op->limit = read_op_cap(max_bytes);
    g_task_set_task_data(task, op, read_op_free);

    soup_session_send_async(session, message, G_PRIORITY_DEFAULT, cancellable,
                            read_op_sent, task);
}

GBytes *
ai_http_read_bounded_finish(GAsyncResult  *result,
                            GError       **error)
{
    /*
     * g_task_is_valid(result, NULL) means "the source object is NULL" on
     * GLib 2.88, and this task's source is the session.  G_IS_TASK is the
     * check that still holds.
     */
    g_return_val_if_fail(G_IS_TASK(result), NULL);

    return g_task_propagate_pointer(G_TASK(result), error);
}

GBytes *
ai_http_read_bounded_sync(SoupSession   *session,
                          SoupMessage   *message,
                          guint64        max_bytes,
                          GCancellable  *cancellable,
                          GError       **error)
{
    g_autoptr(GInputStream) stream = NULL;
    g_autoptr(GByteArray) body = NULL;
    g_autofree guint8 *chunk = NULL;
    ReadOp op;

    g_return_val_if_fail(SOUP_IS_SESSION(session), NULL);
    g_return_val_if_fail(SOUP_IS_MESSAGE(message), NULL);

    ai_http_message_hold(message);

    /*
     * Blocks the caller.  ai_client_chat_sync() is documented as the
     * synchronous call; the async providers do not come through here.
     */
    stream = soup_session_send(session, message, cancellable, error);

    if (stream == NULL)
        return NULL;

    memset(&op, 0, sizeof op);
    op.message = message;
    op.stream = stream;
    op.body = g_byte_array_new();
    op.chunk = g_malloc(AI_HTTP_READ_CHUNK);
    op.limit = read_op_cap(max_bytes);
    op.error_status = !SOUP_STATUS_IS_SUCCESSFUL(soup_message_get_status(message));
    body = op.body;
    chunk = op.chunk;

    for (;;)
    {
        gsize want;
        gssize n;

        want = read_op_want(&op);

        if (want == 0)
            break;

        n = g_input_stream_read(stream, op.chunk, want, cancellable, error);

        if (!read_op_consider(&op, n, error))
            return NULL;

        if (n == 0)
            break;
    }

    op.body = NULL;
    op.chunk = NULL;
    return g_byte_array_free_to_bytes(g_steal_pointer(&body));
}
