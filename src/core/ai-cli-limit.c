/*
 * ai-cli-limit.c - Classifying what a wrapped CLI says when it is
 *                  limited, throttled or signed out
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include <string.h>

#include "core/ai-cli-limit-private.h"
#include "core/ai-session-limit.h"

/* How much of the CLI's own message an error repeats. */
#define AI_CLI_LIMIT_EXCERPT (400)

typedef struct
{
    const gchar             *cli_name;
    const AiCliLimitPattern *patterns;
} Registration;

static GQuark
registration_quark(void)
{
    return g_quark_from_static_string("ai-cli-limit-patterns");
}

void
ai_cli_limit_register(GType                    type,
                      const gchar             *cli_name,
                      const AiCliLimitPattern *patterns)
{
    Registration *reg;

    g_return_if_fail(g_type_is_a(type, AI_TYPE_CLI_CLIENT));
    g_return_if_fail(patterns != NULL);

    /*
     * Leaked on purpose: a class datum lives as long as the type, and a
     * GType is never unregistered.  class_init runs once per type, so
     * this is one allocation per CLI for the life of the process.
     */
    reg = g_new0(Registration, 1);
    reg->cli_name = cli_name;
    reg->patterns = patterns;
    g_type_set_qdata(type, registration_quark(), reg);
}

/* The nearest registration up @type's parent chain. */
static const Registration *
registration_for(GType type)
{
    for (; type != 0 && type != G_TYPE_OBJECT; type = g_type_parent(type)) {
        const Registration *reg = g_type_get_qdata(type, registration_quark());

        if (reg != NULL)
            return reg;
    }

    return NULL;
}

/* Case-insensitive strstr, ASCII only: every needle is ASCII. */
static gboolean
contains_ci(const gchar *haystack, const gchar *needle)
{
    gsize len = strlen(needle);

    if (len == 0)
        return FALSE;

    for (; *haystack != '\0'; haystack++)
        if (g_ascii_strncasecmp(haystack, needle, len) == 0)
            return TRUE;

    return FALSE;
}

/*
 * The CLI's words on one line and bounded.  Logs and the supervisor
 * read errors a line at a time, and a CLI that dumps a whole HTTP body
 * should not become a kilobyte of error string.
 */
static gchar *
excerpt(const gchar *text)
{
    gchar *out = g_strndup(text, AI_CLI_LIMIT_EXCERPT);
    gchar *p;

    for (p = out; *p != '\0'; p++)
        if (*p == '\n' || *p == '\r' || *p == '\t')
            *p = ' ';

    /* g_strndup may have cut a UTF-8 sequence in half. */
    if (!g_utf8_validate(out, -1, (const gchar **)&p))
        *p = '\0';

    return g_strstrip(out);
}

gboolean
ai_cli_limit_classify(const AiCliLimitPattern  *patterns,
                      const gchar              *cli_name,
                      const gchar              *text,
                      gint64                    now,
                      GError                  **error)
{
    const AiCliLimitPattern *p;
    g_autofree gchar *said = NULL;
    const gchar *who;
    gint64 reset = 0;
    gboolean has_reset;

    if (patterns == NULL || text == NULL || *text == '\0')
        return FALSE;

    for (p = patterns; p->needle != NULL; p++)
        if (contains_ci(text, p->needle))
            break;

    if (p->needle == NULL)
        return FALSE;

    who = cli_name != NULL ? cli_name : "the CLI";
    said = excerpt(text);
    has_reset = ai_session_limit_parse_reset(text, now, &reset) && reset > 0;

    switch (p->code) {
    case AI_ERROR_SESSION_LIMIT:
        {
            /*
             * claude-code's shape exactly: the sentence, then the
             * notice.  Whatever already matches that error -- a
             * supervisor reading the notice, a person reading the
             * sentence -- reads this one the same way.  The CLI's own
             * words follow, because "resets at 18:50" is ours and the
             * plan name in theirs is the thing a person acts on.
             */
            g_autofree gchar *why = ai_session_limit_format(has_reset ? reset : 0);
            g_autofree gchar *notice = ai_session_limit_notice_new(has_reset ? reset : 0);

            g_set_error(error, AI_ERROR, AI_ERROR_SESSION_LIMIT,
                        "%s %s (%s: %s)", why, notice, who, said);
            break;
        }

    case AI_ERROR_RATE_LIMITED:
        if (has_reset) {
            /*
             * A stated retry time is a pause like a session limit's, and
             * the notice lets the same supervisor wait it out instead of
             * retrying into the same refusal.
             */
            g_autofree gchar *notice = ai_session_limit_notice_new(reset);

            g_set_error(error, AI_ERROR, AI_ERROR_RATE_LIMITED,
                        "%s is rate limited %s (%s: %s)",
                        who, notice, who, said);
        } else {
            g_set_error(error, AI_ERROR, AI_ERROR_RATE_LIMITED,
                        "%s is rate limited (%s: %s)", who, who, said);
        }
        break;

    case AI_ERROR_INVALID_API_KEY:
        g_set_error(error, AI_ERROR, AI_ERROR_INVALID_API_KEY,
                    "%s is not signed in, or its credentials were refused "
                    "(%s: %s)", who, who, said);
        break;

    case AI_ERROR_INSUFFICIENT_QUOTA:
        g_set_error(error, AI_ERROR, AI_ERROR_INSUFFICIENT_QUOTA,
                    "%s has no quota or credits left (%s: %s)",
                    who, who, said);
        break;

    default:
        g_set_error(error, AI_ERROR, (gint)p->code, "%s: %s", who, said);
        break;
    }

    return TRUE;
}

/* What a line says once the id, the quotes and the colours are out of it. */
static const gchar * const session_gone_phrases[] = {
    "no session found", "no saved session found", "no conversation found",
    "no chat found", "no thread found", "no rollout found",
    "session not found", "conversation not found", "chat not found",
    "thread not found", "rollout not found",
    "session does not exist", "conversation does not exist",
    "chat does not exist", "thread does not exist",
    "no session with id", "no conversation with id", "no chat with id",
    "no thread with id", "no such session", "no such conversation",
    "no such chat", "no such thread", "unknown session",
    "unknown conversation", "unknown chat", "unknown thread",
    NULL
};

/*
 * How a CLI refuses what it was told to resume when it is not even an id
 * of its own -- another CLI's, most often.  Whole enough to be nobody
 * else's words, so what follows on the line does not matter, but the line
 * begins with them: grok 1.0.116 and claude 2.1.355.
 */
static const gchar * const session_refused_phrases[] = {
    "session does not exist: no session id or title matched",
    "--resume requires a valid session id",
    NULL
};

/*
 * @line with @session_id, terminal escapes and quoting left out and each
 * run of whitespace one space, so "Session `x-1` not found" and "session
 * not found" are the same words.  @id_at gets where each id was.
 */
static gchar *
bare_words(const gchar *line, const gchar *session_id, GArray *id_at)
{
    GString *out = g_string_new(NULL);
    gsize id_len = strlen(session_id);
    const gchar *p = line;

    while (*p != '\0') {
        if (strncmp(p, session_id, id_len) == 0) {
            g_array_append_val(id_at, out->len);
            p += id_len;
            continue;
        }

        if (p[0] == '\033' && p[1] == '[') {
            p += 2;
            while (*p != '\0' && !g_ascii_isalpha(*p))
                p++;
            if (*p != '\0')
                p++;
            continue;
        }

        if (g_ascii_isspace(*p)) {
            if (out->len > 0 && out->str[out->len - 1] != ' ')
                g_string_append_c(out, ' ');
        } else if (strchr("'\"`", *p) == NULL) {
            g_string_append_c(out, g_ascii_tolower(*p));
        }

        p++;
    }

    return g_string_free(out, FALSE);
}

/*
 * Whether one of the ids at @id_at is what the phrase at @start to @end
 * of @words is about: inside it, just before it, or after it with only a
 * few words of the kind " with session id: " between.  Being on the same
 * line is not enough.  A stream-json line carries the session's id
 * whatever it says, a tool's "chat not found" included, and a run that
 * dies with nothing on stderr is reported by the last lines it printed.
 */
static gboolean
phrase_is_about(const gchar *words, gsize start, gsize end,
                const GArray *id_at)
{
    guint i;

    for (i = 0; i < id_at->len; i++) {
        gsize at = g_array_index(id_at, gsize, i);
        gsize from = MIN(at, end);

        if (at > start && at < end)
            return TRUE;

        if (at <= start) {
            if (strspn(words + at, ": ") >= start - at)
                return TRUE;
            continue;
        }

        if (at - from <= 32 &&
            strspn(words + from, "abcdefghijklmnopqrstuvwxyz :#=_-")
                >= at - from)
            return TRUE;
    }

    return FALSE;
}

/* What follows @phrase when @words begins with it, or with what a CLI or
 * this library puts in front of an error; else %NULL. */
static const gchar *
after_leading_phrase(const gchar *words, const gchar *phrase)
{
    const gchar *said = strstr(words, phrase);
    const gchar *p = words;

    if (said == NULL)
        return NULL;

    if (g_str_has_prefix(p, "cli failed (exit ")) {
        const gchar *tail = strstr(p, "stderr: ");

        if (tail == NULL || tail > said)
            return NULL;
        p = tail + strlen("stderr: ");
    } else if (g_str_has_prefix(p, "cli error: ")) {
        p += strlen("cli error: ");
    }

    while (p < said) {
        gsize word = strcspn(p, " :");

        if (word < 5 || strncmp(p + word - 5, "error", 5) != 0 ||
            strncmp(p + word, ": ", 2) != 0)
            return NULL;
        p += word + 2;
    }

    return p == said ? said + strlen(phrase) : NULL;
}

/*
 * Whether @words is @phrase and nothing more: "error: " or
 * "notfounderror: ", which a CLI leads with, a full stop, and our own
 * "cli failed (exit 1; stderr: ...)" around it or " (exit 1; ...)" after
 * it are not more.  Anything else in front, "search: ", is somebody
 * else's session.
 */
static gboolean
is_only_phrase(const gchar *words, const gchar *phrase)
{
    const gchar *rest = after_leading_phrase(words, phrase);

    /* Chats and threads are what tools talk about too: name yours. */
    if (rest == NULL || (strstr(phrase, "session") == NULL &&
                         strstr(phrase, "conversation") == NULL) ||
        contains_ci(words, "mcp"))
        return FALSE;

    if (g_str_has_prefix(rest, " (exit "))
        return TRUE;

    return rest[strspn(rest, ".:) ")] == '\0';
}

gboolean
ai_cli_limit_is_session_gone(const gchar *text,
                             const gchar *session_id)
{
    g_auto(GStrv) lines = NULL;
    guint i;
    guint j;

    if (text == NULL || session_id == NULL || *session_id == '\0')
        return FALSE;

    lines = g_strsplit(text, "\n", -1);

    for (i = 0; lines[i] != NULL; i++) {
        g_autoptr(GArray) id_at = g_array_new(FALSE, FALSE, sizeof(gsize));
        g_autofree gchar *words = bare_words(lines[i], session_id, id_at);

        for (j = 0; session_refused_phrases[j] != NULL; j++)
            if (after_leading_phrase(words, session_refused_phrases[j]) != NULL)
                return TRUE;

        for (j = 0; session_gone_phrases[j] != NULL; j++) {
            const gchar *phrase = session_gone_phrases[j];
            const gchar *said;

            if (id_at->len == 0) {
                if (is_only_phrase(words, phrase))
                    return TRUE;
                continue;
            }

            for (said = strstr(words, phrase); said != NULL;
                 said = strstr(said + 1, phrase))
                if (phrase_is_about(words, said - words,
                                    said - words + strlen(phrase), id_at))
                    return TRUE;
        }
    }

    return FALSE;
}

void
ai_cli_limit_reclassify(AiCliClient  *self,
                        GError      **error)
{
    const Registration *reg;
    GError *replacement = NULL;
    gint64 now;

    if (error == NULL || *error == NULL || self == NULL)
        return;

    if ((*error)->domain != AI_ERROR ||
        ((*error)->code != AI_ERROR_CLI_EXECUTION &&
         (*error)->code != AI_ERROR_CLI_PARSE_ERROR))
        return;

    reg = registration_for(G_TYPE_FROM_INSTANCE(self));

    if (ai_cli_limit_is_session_gone((*error)->message,
                                     ai_cli_client_get_session_id(self))) {
        const gchar *who = reg != NULL && reg->cli_name != NULL
                           ? reg->cli_name : "the CLI";
        g_autofree gchar *said = excerpt((*error)->message);

        g_clear_error(error);
        g_set_error(error, AI_ERROR, AI_ERROR_SESSION_NOT_FOUND,
                    "%s does not have the conversation it was asked to "
                    "resume (%s: %s)", who, who, said);
        return;
    }

    if (reg == NULL)
        return;

    now = g_get_real_time() / G_USEC_PER_SEC;

    if (!ai_cli_limit_classify(reg->patterns, reg->cli_name,
                               (*error)->message, now, &replacement))
        return;

    g_clear_error(error);
    *error = replacement;
}
