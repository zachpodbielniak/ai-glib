/*
 * ai-http-body-private.h - Read one HTTP response body with a byte cap
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#pragma once

#if !defined(AI_GLIB_COMPILATION)
#error "ai-http-body-private.h is an internal header"
#endif

#include <gio/gio.h>
#include <libsoup/soup.h>

#include "core/ai-client.h"
#include "core/ai-error.h"

G_BEGIN_DECLS

/*
 * Chat providers carry an API key and none of them redirects an API call.
 * Before libsoup 3.8, soup_session_send() reads the whole body of a
 * redirect it is about to follow, and of any 401 or 421, before it
 * returns.  NO_REDIRECT makes a 3xx finish as that status.  Disabling
 * the auth manager keeps a 401's body out of libsoup: the key is a
 * header of our own, not a challenge libsoup should answer.
 *
 * Call it before the message is queued.
 */
void ai_http_message_hold(SoupMessage *message);

/*
 * soup_session_send_async(), then the decoded body in 64 KiB reads into
 * a GByteArray.  A success body longer than @max_bytes (0: 2 GiB) fails
 * with AI_ERROR_RESPONSE_TOO_LARGE once one byte past the cap has been
 * seen, and the message names AiClient:max-response-bytes.  The count is
 * after Content-Encoding, because the session's decoder sits on the
 * stream.  A non-success status is not a too-large error: only the first
 * 64 KiB are kept, so the caller's existing status text (a 401 in
 * particular) stays what it was.
 *
 * Finish with ai_http_read_bounded_finish().  The GBytes is the body.
 */
void ai_http_read_bounded_async(SoupSession         *session,
                                SoupMessage         *message,
                                guint64              max_bytes,
                                GCancellable        *cancellable,
                                GAsyncReadyCallback  callback,
                                gpointer             user_data);

GBytes *ai_http_read_bounded_finish(GAsyncResult  *result,
                                    GError       **error);

/*
 * The blocking form of ai_http_read_bounded_async().  ai_client_chat_sync()
 * is a synchronous API and already waited on the socket; this does too.
 * Async callers use the _async pair so the main loop is not stalled.
 */
GBytes *ai_http_read_bounded_sync(SoupSession   *session,
                                  SoupMessage   *message,
                                  guint64        max_bytes,
                                  GCancellable  *cancellable,
                                  GError       **error);

/*
 * A stream that returns at most @max_bytes (0: the base stream as-is,
 * still wrapped) and then fails with AI_ERROR_RESPONSE_TOO_LARGE.  The
 * failing read is the one that would pass the cap, so a line reader
 * cannot assemble a line longer than the cap.  Bytes are whatever the
 * base stream yields, which for a SoupSession is the decoded body.
 */
GInputStream *ai_http_limit_stream_new(GInputStream *base,
                                       guint64       max_bytes);

/*
 * Collected assistant text (and a tool-argument buffer the caller counts
 * the same way) uses the same cap as the body.  0 is no cap.
 */
gboolean ai_http_collected_ok(AiClient  *client,
                              gsize      used,
                              GError   **error);

G_END_DECLS
