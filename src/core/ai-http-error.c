/*
 * ai-http-error.c - Mapping an HTTP failure onto a GError (private)
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "config.h"

#include <string.h>

#include <json-glib/json-glib.h>

#include "core/ai-http-error.h"
#include "core/ai-error.h"
#include "core/ai-json-util.h"

/*
 * At most %AI_HTTP_ERROR_EXCERPT bytes of @text, whitespace-stripped and
 * always valid UTF-8: the result goes into GError messages, JSON replies
 * and labels, none of which can hold half a character.  A cut steps back to
 * the start of the character it lands in; bytes that were never UTF-8 (a
 * proxy's Latin-1 page) become U+FFFD.
 */
static gchar *
ai_http_error__clip(const gchar *text, gsize length)
{
    gchar *valid;

    if (length > AI_HTTP_ERROR_EXCERPT)
    {
        guint back;

        length = AI_HTTP_ERROR_EXCERPT;
        for (back = 0;
             back < 3 && length > 0 && ((guchar) text[length] & 0xC0) == 0x80;
             back++)
            length--;
    }

    valid = g_utf8_make_valid(text, (gssize) length);
    return g_strstrip(valid);
}

/*
 * A bounded, whitespace-stripped copy of the raw body, used when the body
 * is not JSON or has no message in it. Returns NULL rather than an empty
 * string so callers have one thing to test.
 */
static gchar *
ai_http_error__excerpt(const gchar *body, gsize body_len)
{
    gchar *excerpt;

    if (body == NULL || body_len == 0)
        return NULL;

    excerpt = ai_http_error__clip(body, body_len);

    if (excerpt[0] == '\0')
    {
        g_free(excerpt);
        return NULL;
    }

    return excerpt;
}

gchar *
ai_http_error_extract_message(
    const gchar *body,
    gsize        body_len
){
    g_autoptr(JsonParser) parser = NULL;
    JsonObject           *obj;
    const gchar          *msg = NULL;

    if (body == NULL || body_len == 0)
        return NULL;

    parser = json_parser_new();
    if (!json_parser_load_from_data(parser, body, (gssize) body_len, NULL))
        return ai_http_error__excerpt(body, body_len);

    obj = ai_json_root_object(parser);
    if (obj == NULL)
        return ai_http_error__excerpt(body, body_len);

    /*
     * Presence, not shape, decides an error envelope: a server answering
     * {"error": "boom"} has still said it failed, and reading that as an
     * object to find out would be the critical this file exists to avoid.
     */
    if (json_object_has_member(obj, "error"))
    {
        JsonNode *err = json_object_get_member(obj, "error");

        /*
         * Two shapes under the same key. OpenAI, Grok, Gemini and
         * ollama's OpenAI-compatible endpoint nest an object with a
         * `message'; ollama's native endpoints put a bare string there.
         */
        if (JSON_NODE_HOLDS_OBJECT(err))
        {
            msg = ai_json_get_string(json_node_get_object(err),
                                     "message", NULL);
        }
        else if (JSON_NODE_HOLDS_VALUE(err) &&
                 json_node_get_value_type(err) == G_TYPE_STRING)
        {
            msg = json_node_get_string(err);
        }
    }

    /* Anthropic sends {"type":"error","error":{...}}, already handled
     * above; a few services put the message at the top level instead. */
    if (msg == NULL)
        msg = ai_json_get_string(obj, "message", NULL);

    if (msg == NULL || msg[0] == '\0')
        return ai_http_error__excerpt(body, body_len);

    /*
     * Bounded like the raw excerpt: a provider is free to return a
     * multi-kilobyte message and it should not become the error string.
     */
    {
        gchar *out = ai_http_error__clip(msg, strlen(msg));

        if (out[0] == '\0')
        {
            g_free(out);
            return ai_http_error__excerpt(body, body_len);
        }
        return out;
    }
}

void
ai_http_error_set(
    GError      **error,
    const gchar  *what,
    guint         status,
    const gchar  *body,
    gsize         body_len
){
    g_autofree gchar *detail = NULL;
    const gchar      *sep;
    const gchar      *text;

    detail = ai_http_error_extract_message(body, body_len);
    sep    = (detail != NULL) ? ": " : "";
    text   = (detail != NULL) ? detail : "";

    /*
     * The status picks the code, not the body. Callers switch on
     * AI_ERROR_INVALID_API_KEY to decide whether to re-prompt for a key,
     * and a provider wording its 401 unusually must not change that.
     */
    if (status == 401 || status == 403)
    {
        g_set_error(error, AI_ERROR, AI_ERROR_INVALID_API_KEY,
                    "Authentication failed (HTTP %u)%s%s", status, sep, text);
    }
    else if (status == 429)
    {
        g_set_error(error, AI_ERROR, AI_ERROR_RATE_LIMITED,
                    "Rate limited (HTTP %u)%s%s", status, sep, text);
    }
    else if (status >= 300 && status < 400)
    {
        /*
         * A 3xx reaches a caller only when the redirect guard refused it
         * (ai-http-redirect-private.h): libsoup follows every other one.
         * Saying so is the whole point -- "Request failed (HTTP 307)"
         * reads as a server fault when it is ai-glib declining to send a
         * key somewhere it was not configured to go.
         */
        g_set_error(error, AI_ERROR, AI_ERROR_NETWORK_ERROR,
                    "Redirect refused (HTTP %u): a request that carries "
                    "credentials is never redirected, and none leaves its "
                    "configured origin%s%s", status, sep, text);
    }
    else if (status >= 500)
    {
        g_set_error(error, AI_ERROR, AI_ERROR_SERVER_ERROR,
                    "%s (HTTP %u)%s%s",
                    what != NULL ? what : "Server error", status, sep, text);
    }
    else
    {
        g_set_error(error, AI_ERROR, AI_ERROR_NETWORK_ERROR,
                    "%s (HTTP %u)%s%s",
                    what != NULL ? what : "Request failed", status, sep, text);
    }
}

void
ai_http_error_set_from_bytes(
    GError      **error,
    const gchar  *what,
    guint         status,
    GBytes       *body
){
    gconstpointer data = NULL;
    gsize         len  = 0;

    if (body != NULL)
        data = g_bytes_get_data(body, &len);

    ai_http_error_set(error, what, status, (const gchar *) data, len);
}

/* A failed streaming request whose body is being read. */
typedef struct
{
    GTask       *task;
    SoupMessage *msg;
    guint        status;
    gchar        buf[AI_HTTP_ERROR_EXCERPT * 2];
} ErrorRead;

static void
on_error_body_read(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    ErrorRead         *read = user_data;
    g_autoptr(GError)  read_error = NULL;
    GError            *error = NULL;
    gssize             got;

    got = g_input_stream_read_finish(G_INPUT_STREAM(source), result,
                                     &read_error);

    if (g_error_matches(read_error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        error = g_steal_pointer(&read_error);
    else
        ai_http_error_set(&error, NULL, read->status,
                          got > 0 ? read->buf : NULL,
                          got > 0 ? (gsize) got : 0);

    g_task_return_error(read->task, error);
    g_object_unref(read->task);
    g_clear_object(&read->msg);
    g_free(read);
}

void
ai_http_error_return_from_stream(
    GTask         *task,
    guint          status,
    SoupMessage   *msg,
    GInputStream  *stream,
    GCancellable  *cancellable
){
    ErrorRead *read;

    if (stream == NULL)
    {
        GError *error = NULL;

        ai_http_error_set(&error, NULL, status, NULL, 0);
        g_task_return_error(task, error);
        return;
    }

    read = g_new0(ErrorRead, 1);
    read->task = g_object_ref(task);
    read->msg = msg != NULL ? g_object_ref(msg) : NULL;
    read->status = status;
    g_input_stream_read_async(stream, read->buf, sizeof read->buf,
                              G_PRIORITY_DEFAULT, cancellable,
                              on_error_body_read, read);
}

gboolean
ai_http_error_set_from_event(
    GError      **error,
    const gchar  *payload
){
    /* The statuses Anthropic documents for its error types. */
    static const struct { const gchar *type; guint status; } types[] = {
        { "invalid_request_error", 400 },
        { "authentication_error",  401 },
        { "permission_error",      403 },
        { "not_found_error",       404 },
        { "rate_limit_error",      429 },
        { "rate_limit_exceeded",   429 },
        { "overloaded_error",      529 },
    };
    g_autoptr(JsonParser) parser = NULL;
    JsonObject *envelope;
    JsonObject *detail;
    guint       status = 500;
    gint64      code;
    guint       i;

    if (payload == NULL || strstr(payload, "\"error\"") == NULL)
        return FALSE;

    parser = json_parser_new();
    if (!json_parser_load_from_data(parser, payload, -1, NULL))
        return FALSE;

    envelope = ai_json_root_object(parser);
    if (ai_json_get_node(envelope, "error") == NULL)
        return FALSE;

    detail = ai_json_get_object(envelope, "error");
    code = ai_json_get_int(detail, "code", 0);
    if (code >= 400 && code < 600)
    {
        status = (guint) code;
    }
    else
    {
        const gchar *type = ai_json_get_string(detail, "type", NULL);

        for (i = 0; i < G_N_ELEMENTS(types); i++)
        {
            if (g_strcmp0(type, types[i].type) == 0)
                status = types[i].status;
        }
    }

    ai_http_error_set(error, NULL, status, payload, strlen(payload));
    return TRUE;
}
