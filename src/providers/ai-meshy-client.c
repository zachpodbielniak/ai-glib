/*
 * ai-meshy-client.c - Meshy 3D generation API
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Meshy is a hosted, closed, credit-billed service that turns text and
 * images into textured, rigged and animated 3D models.  Every operation
 * is a task: POST a JSON body to the operation's path, get the task
 * object back, GET `openapi/v2/tasks/<id>` until its status is terminal,
 * then fetch the signed URLs in its `output` from Meshy's CDN within
 * three days.  docs/providers/meshy.org records every fact this file
 * relies on, with the page it was checked against.
 *
 * Shape of the code:
 *
 * - One AiMediaGenerator job is one Meshy task, and the job id carries the
 *   operation (`<operation>:<task id>`) so a caller can tell what it was.
 * - Until 0.24.0 a `text-to-3d` job was two tasks, a preview and a refine,
 *   with the id `text-to-3d:<preview>:<refine>`.  Those ids still resume:
 *   v2 reads every task v1 made.
 * - v2 refuses a parameter it does not define, so ms_translate_v1() turns
 *   the v1 names that have an exact equivalent into it.
 * - The credential goes to the API origin and nowhere else, never follows
 *   a redirect, and never appears in an error (ms_error_new() redacts).
 *   Nothing is read from the environment.
 */

#include "config.h"

#include <errno.h>
#include <string.h>
#include <glib/gstdio.h>
#include <libsoup/soup.h>
#include <json-glib/json-glib.h>

#include "providers/ai-meshy-client.h"
#include "providers/ai-media-shared.h"
#include "core/ai-error.h"
#include "core/ai-http-redirect-private.h"
#include "core/ai-json-util.h"

/* Default whole-request timeout, in seconds. */
#define MS_DEFAULT_TIMEOUT (60)

/* Meshy task ids are UUIDs; this leaves room and refuses anything silly. */
#define MS_MAX_TASK_ID (64)

/* The job-id prefix for a Text to 3D task the caller staged themselves. */
#define MS_TEXT_TO_3D_STEP "text-to-3d.step"

/* Every task is read and deleted here, whichever operation made it. */
#define MS_TASKS_PATH "openapi/v2/tasks"

typedef struct
{
	const gchar *name;
	const gchar *path;
	gboolean     public_name;   /* may a caller ask for it by name */
} MsOperation;

static const MsOperation ms_operations[] = {
	{ AI_MESHY_OPERATION_TEXT_TO_3D,        "openapi/v2/text-to-3d",        TRUE  },
	{ MS_TEXT_TO_3D_STEP,                   "openapi/v2/text-to-3d",        FALSE },
	{ AI_MESHY_OPERATION_IMAGE_TO_3D,       "openapi/v2/image-to-3d",       TRUE  },
	{ AI_MESHY_OPERATION_MULTI_IMAGE_TO_3D, "openapi/v2/multi-image-to-3d", TRUE  },
	{ AI_MESHY_OPERATION_RETEXTURE,         "openapi/v2/retexture",         TRUE  },
	{ AI_MESHY_OPERATION_REMESH,            "openapi/v2/remesh",            TRUE  },
	{ AI_MESHY_OPERATION_CONVERT,           "openapi/v2/convert",           TRUE  },
	{ AI_MESHY_OPERATION_RESIZE,            "openapi/v2/resize",            TRUE  },
	{ AI_MESHY_OPERATION_RIG,               "openapi/v2/rigging",           TRUE  },
	{ AI_MESHY_OPERATION_ANIMATE,           "openapi/v2/animations",        TRUE  },
	{ AI_MESHY_OPERATION_UV_UNWRAP,         "openapi/v2/uv-unwrap",         TRUE  },
	{ AI_MESHY_OPERATION_MODEL_EDIT,        "openapi/v2/model-edit",        TRUE  },
	{ AI_MESHY_OPERATION_RIG_CHECK,         "openapi/v2/rigging/check",     TRUE  },
	{ AI_MESHY_OPERATION_TEXT_TO_MOTION,    "openapi/v2/text-to-motion",    TRUE  },
	{ AI_MESHY_OPERATION_VIDEO_TO_MOTION,   "openapi/v2/video-to-motion",   TRUE  },
	{ AI_MESHY_OPERATION_TEXT_TO_IMAGE,     "openapi/v2/text-to-image",     TRUE  },
	{ AI_MESHY_OPERATION_IMAGE_TO_IMAGE,    "openapi/v2/image-to-image",    TRUE  },
	{ AI_MESHY_OPERATION_PRINT_ANALYZE,     "openapi/v2/print/analyze",     TRUE  },
	{ AI_MESHY_OPERATION_PRINT_REPAIR,      "openapi/v2/print/repair",      TRUE  },
	{ AI_MESHY_OPERATION_PRINT_SPLIT,       "openapi/v2/print/split",       TRUE  },
	{ AI_MESHY_OPERATION_PRINT_MULTI_COLOR, "openapi/v2/print/multi-color", TRUE  },
	{ AI_MESHY_OPERATION_RELIEF,            "openapi/v2/relief",            TRUE  },
	{ NULL, NULL, FALSE }
};

struct _AiMeshyClient
{
	GObject parent_instance;

	gchar        *base_url;
	gchar        *api_key;
	guint         timeout;

	/* See the note in ai-higgsfield-client.c: a session belongs to its context. */
	SoupSession  *session;
	GMainContext *session_context;
};

static void media_generator_iface_init(AiMediaGeneratorInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(AiMeshyClient, ai_meshy_client, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(AI_TYPE_MEDIA_GENERATOR,
                                                    media_generator_iface_init))

enum
{
	PROP_0,
	PROP_BASE_URL,
	PROP_TIMEOUT,
	N_PROPS
};

static GParamSpec *properties[N_PROPS];

/* ---------------------------------------------------------------------- */
/* Errors                                                                 */
/* ---------------------------------------------------------------------- */

/* A GError from a message, with the API key removed on the way out. */
static GError *
ms_error_new(
	AiMeshyClient *self,
	gint           code,
	gchar         *message
){
	GError *error;

	message = ai_media_shared_redact(message, self->api_key);
	error = g_error_new_literal(AI_ERROR, code, message);
	g_free(message);

	return error;
}

/*
 * Maps a non-2xx status onto an AiError, naming what Meshy's
 * documentation says each one means.  @job_scoped says whether a 404 is
 * "no such task" (poll, cancel) rather than a bad request.
 */
static GError *
ms_status_error(
	AiMeshyClient *self,
	const gchar   *what,
	guint          status,
	GBytes        *body,
	SoupMessage   *message,
	gboolean       job_scoped
){
	g_autofree gchar *detail = ai_media_shared_error_detail(body);
	g_autofree gchar *why = NULL;
	g_autoptr(JsonObject) envelope = ai_media_shared_parse_object(body, &why);
	const gchar *error_code = ai_json_get_string(envelope, "code", NULL);
	const gchar *retry_after = NULL;
	const gchar *hint = "";
	gint code;

	if (SOUP_STATUS_IS_REDIRECTION(status))
	{
		return ms_error_new(self, AI_ERROR_INVALID_RESPONSE,
		                    g_strdup_printf("Meshy %s answered with a redirect (HTTP %u), "
		                                    "which is not followed so the API key stays on "
		                                    "the API origin", what, status));
	}

	switch (status)
	{
		case 400:
		case 422:
			code = AI_ERROR_INVALID_REQUEST;
			break;
		case 401:
			code = AI_ERROR_INVALID_API_KEY;
			break;
		case 402:
			code = AI_ERROR_INSUFFICIENT_QUOTA;
			hint = " -- not enough credits, or the plan does not allow this";
			break;
		case 403:
			code = AI_ERROR_PERMISSION_DENIED;
			break;
		case 404:
			code = AI_ERROR_INVALID_REQUEST;
			if (job_scoped)
			{
				hint = " -- no such task; Meshy deletes most tasks three days after they finish";
			}
			break;
		case 409:
			code = AI_ERROR_INVALID_REQUEST;
			hint = " -- the task is already IN_PROGRESS: Meshy does not delete a task "
			       "whose credits are spent, so it runs to the end";
			break;
		case 429:
			code = AI_ERROR_RATE_LIMITED;
			if (message != NULL)
			{
				retry_after = soup_message_headers_get_one(
					soup_message_get_response_headers(message), "Retry-After");
			}
			if (retry_after == NULL)
			{
				/* Documented: the concurrency cap's 429 has no Retry-After. */
				hint = " -- the account's limit on concurrent tasks is reached; "
				       "wait for one of its tasks to finish before creating another";
			}
			break;
		case 503:
			code = AI_ERROR_SERVICE_UNAVAILABLE;
			break;
		default:
			code = (status >= 500) ? AI_ERROR_SERVER_ERROR : AI_ERROR_UNKNOWN;
			break;
	}

	return ms_error_new(self, code,
	                    g_strdup_printf("Meshy %s failed (HTTP %u%s%s)%s%s%s%s%s%s",
	                                    what, status,
	                                    (error_code != NULL) ? ", " : "",
	                                    (error_code != NULL) ? error_code : "",
	                                    (detail != NULL) ? ": " : "",
	                                    (detail != NULL) ? detail : "",
	                                    hint,
	                                    (retry_after != NULL) ? " (rate limited; retry after " : "",
	                                    (retry_after != NULL) ? retry_after : "",
	                                    (retry_after != NULL) ? " s)" : ""));
}

/* Parses a 2xx body that must be a JSON object, or explains why not. */
static JsonObject *
ms_parse_object(
	AiMeshyClient  *self,
	const gchar    *what,
	GBytes         *body,
	GError        **error
){
	g_autofree gchar *why = NULL;
	JsonObject *object = ai_media_shared_parse_object(body, &why);

	if (object == NULL)
	{
		g_propagate_error(error,
		                  ms_error_new(self, AI_ERROR_INVALID_RESPONSE,
		                               g_strdup_printf("Meshy %s returned %s", what, why)));
	}
	return object;
}

/* ---------------------------------------------------------------------- */
/* Operations and job ids                                                 */
/* ---------------------------------------------------------------------- */

static const MsOperation *
ms_operation_lookup(
	const gchar *name,
	gboolean     internal_too
){
	guint i;

	if (name == NULL)
	{
		return NULL;
	}
	for (i = 0; ms_operations[i].name != NULL; i++)
	{
		if ((internal_too || ms_operations[i].public_name) &&
		    g_strcmp0(ms_operations[i].name, name) == 0)
		{
			return &ms_operations[i];
		}
	}
	return NULL;
}

/* The operation names a caller may use, for an error message. */
static gchar *
ms_operation_names(void)
{
	GString *out = g_string_new(NULL);
	guint i;

	for (i = 0; ms_operations[i].name != NULL; i++)
	{
		if (!ms_operations[i].public_name)
		{
			continue;
		}
		if (out->len > 0)
		{
			g_string_append(out, ", ");
		}
		g_string_append(out, ms_operations[i].name);
	}
	return g_string_free(out, FALSE);
}

/*
 * The request as a mutable JSON object, with the operation it names taken
 * out of it: the `operation` parameter if there is one, else the model.
 * `operation` is ai-glib's word, not Meshy's, so it never reaches the wire.
 */
static JsonObject *
ms_request_body(
	AiMediaRequest     *request,
	const MsOperation **operation,
	GError            **error
){
	g_autofree gchar *json = ai_media_request_to_json(request);
	g_autoptr(JsonObject) body = ai_media_shared_object_from_text(json);
	const gchar *name = NULL;

	if (body == NULL)
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		                    "The Meshy request could not be serialised as a JSON object");
		return NULL;
	}

	if (json_object_has_member(body, "operation"))
	{
		JsonNode *node = json_object_get_member(body, "operation");

		if (JSON_NODE_HOLDS_VALUE(node) && json_node_get_value_type(node) == G_TYPE_STRING)
		{
			name = json_node_get_string(node);
		}
	}
	else
	{
		name = ai_media_request_get_model(request);
	}

	*operation = ms_operation_lookup(name, FALSE);
	if (*operation == NULL)
	{
		g_autofree gchar *names = ms_operation_names();

		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		            "'%s' is not a Meshy operation; set the request's 'operation' "
		            "parameter (or its model) to one of: %s",
		            (name != NULL) ? name : "(none)", names);
		return NULL;
	}
	json_object_remove_member(body, "operation");

	return (JsonObject *)g_steal_pointer(&body);
}

/*
 * Splits `<operation>:<task>[:<refine>]` into its parts, checking every
 * one: the ids are spliced into URL paths.
 */
static gboolean
ms_parse_job_id(
	const gchar        *job_id,
	const MsOperation **operation,
	gchar             **task_id,
	gchar             **refine_id
){
	g_auto(GStrv) parts = NULL;
	guint n;

	if (job_id == NULL || strlen(job_id) > 3 * MS_MAX_TASK_ID)
	{
		return FALSE;
	}
	parts = g_strsplit(job_id, ":", 4);
	n = g_strv_length(parts);
	if (n < 2 || n > 3)
	{
		return FALSE;
	}

	*operation = ms_operation_lookup(parts[0], TRUE);
	if (*operation == NULL || !ai_media_shared_id_is_valid(parts[1], MS_MAX_TASK_ID))
	{
		return FALSE;
	}
	/* Only a Text to 3D job from before 0.24.0 has a second task. */
	if (n == 3 && (g_strcmp0((*operation)->name, AI_MESHY_OPERATION_TEXT_TO_3D) != 0 ||
	               !ai_media_shared_id_is_valid(parts[2], MS_MAX_TASK_ID)))
	{
		return FALSE;
	}

	*task_id = g_strdup(parts[1]);
	*refine_id = (n == 3) ? g_strdup(parts[2]) : NULL;
	return TRUE;
}

/* ---------------------------------------------------------------------- */
/* Sending                                                                */
/* ---------------------------------------------------------------------- */

typedef void (*MsReply)(GTask *task, guint status, GBytes *body);

typedef struct
{
	SoupSession       *session;
	SoupMessage       *message;
	MsReply            reply;
	const gchar       *what;        /* static: names the call in messages */

	const MsOperation *operation;
	gchar             *task_id;     /* the task the job id names first */
	gchar             *refine_id;   /* a pre-0.24 Text to 3D job's refine */
	JsonObject        *refine_task; /* the refine, while its preview is fetched */
} MsOp;

static void
ms_op_free(gpointer data)
{
	MsOp *op = data;

	g_clear_object(&op->session);
	g_clear_object(&op->message);
	g_free(op->task_id);
	g_free(op->refine_id);
	g_clear_pointer(&op->refine_task, json_object_unref);
	g_free(op);
}

/*
 * The session for an operation that started on @context, which is
 * thread-default here because every caller has just made its GTask.
 */
static SoupSession *
ms_session_for(
	AiMeshyClient *self,
	GMainContext  *context
){
	SoupSession *session;

	if (self->session != NULL && self->session_context == context)
	{
		return g_object_ref(self->session);
	}

	session = ai_http_session_new();
	g_object_set(session,
	             "timeout", self->timeout,
	             "user-agent", "ai-glib/" AI_GLIB_PACKAGE_VERSION,
	             NULL);
	if (self->session == NULL)
	{
		self->session = g_object_ref(session);
		self->session_context = g_main_context_ref(context);
	}
	return session;
}

static GTask *
ms_task_new(
	AiMeshyClient       *self,
	gpointer             tag,
	const gchar         *what,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	MsOp *op;

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, tag);
	g_task_set_static_name(task, what);

	op = g_new0(MsOp, 1);
	op->what = what;
	op->session = ms_session_for(self, g_task_get_context(task));
	g_task_set_task_data(task, op, ms_op_free);

	return task;
}

/*
 * An authenticated request to `<base-url>/<path>[?query]`.  The bearer
 * header is the only place the key is written, and the message never
 * follows a redirect.
 */
static SoupMessage *
ms_api_message(
	AiMeshyClient  *self,
	const gchar    *method,
	const gchar    *path,
	const gchar    *query,
	JsonObject     *json_body,
	GError        **error
){
	g_autofree gchar *url = NULL;
	g_autoptr(GUri) uri = NULL;
	gchar *authorization;
	SoupMessage *message;
	SoupMessageHeaders *headers;

	if (self->api_key == NULL)
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_API_KEY,
		                    "No Meshy API key: call ai_meshy_client_set_api_key() with a "
		                    "key from meshy.ai/developers/keys");
		return NULL;
	}

	url = ai_media_shared_join_url(self->base_url, path, query);
	uri = ai_media_shared_parse_http_uri(url);
	if (uri == NULL)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR,
		            "Meshy base URL '%s' is not an http or https URL", self->base_url);
		return NULL;
	}

	message = ai_http_message_new_from_uri(method, uri, AI_HTTP_CARRIES_CREDENTIALS);
	soup_message_add_flags(message, SOUP_MESSAGE_NO_REDIRECT);
	headers = soup_message_get_request_headers(message);

	authorization = g_strdup_printf("Bearer %s", self->api_key);
	soup_message_headers_replace(headers, "Authorization", authorization);
	ai_media_shared_wipe_free(authorization);
	soup_message_headers_replace(headers, "Accept", "application/json");

	if (json_body != NULL)
	{
		g_autoptr(JsonNode) root = json_node_new(JSON_NODE_OBJECT);
		g_autoptr(GBytes) bytes = NULL;
		gchar *text;

		json_node_set_object(root, json_body);
		text = json_to_string(root, FALSE);
		bytes = g_bytes_new_take(text, strlen(text));
		soup_message_set_request_body_from_bytes(message, "application/json", bytes);
	}

	return message;
}

static void
ms_send_cb(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = G_TASK(user_data);
	AiMeshyClient *self = g_task_get_source_object(task);
	MsOp *op = g_task_get_task_data(task);
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) body = NULL;

	body = soup_session_send_and_read_finish(SOUP_SESSION(source), result, &error);
	if (body == NULL)
	{
		if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		{
			g_task_return_error(task, (GError *)g_steal_pointer(&error));
			return;
		}
		g_task_return_error(task,
		                    ms_error_new(self,
		                                 g_error_matches(error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT)
		                                     ? AI_ERROR_TIMEOUT : AI_ERROR_NETWORK_ERROR,
		                                 g_strdup_printf("Meshy %s failed: %s",
		                                                 op->what, error->message)));
		return;
	}

	op->reply(task, soup_message_get_status(op->message), body);
}

/* Sends @message (transfer full) for @task; @reply gets the answer. */
static void
ms_send(
	GTask       *task,
	SoupMessage *message,
	MsReply      reply
){
	MsOp *op = g_task_get_task_data(task);

	g_set_object(&op->message, message);
	g_object_unref(message);
	op->reply = reply;

	g_debug("meshy: %s %s", soup_message_get_method(message), op->what);
	soup_session_send_and_read_async(op->session, op->message, G_PRIORITY_DEFAULT,
	                                 g_task_get_cancellable(task),
	                                 ms_send_cb, g_object_ref(task));
}

/* Builds and sends an API request, or returns the build error on @task. */
static void
ms_send_api(
	GTask       *task,
	const gchar *method,
	const gchar *path,
	const gchar *query,
	JsonObject  *json_body,
	MsReply      reply
){
	AiMeshyClient *self = g_task_get_source_object(task);
	g_autoptr(GError) error = NULL;
	SoupMessage *message;

	message = ms_api_message(self, method, path, query, json_body, &error);
	if (message == NULL)
	{
		g_task_return_error(task, (GError *)g_steal_pointer(&error));
		return;
	}
	ms_send(task, message, reply);
}

/* ---------------------------------------------------------------------- */
/* Request checks                                                         */
/* ---------------------------------------------------------------------- */

/* The decoded size of a base64 data URI, from its length alone. */
static gsize
ms_data_uri_size(const gchar *uri)
{
	const gchar *comma = strchr(uri, ',');
	gsize length;

	if (comma == NULL)
	{
		return 0;
	}
	length = strlen(comma + 1);
	return (length / 4) * 3;
}

/* Refuses an inline image larger than Meshy's 20 MB, before it is uploaded. */
static gboolean
ms_check_image_member(
	JsonObject   *body,
	const gchar  *member,
	GError      **error
){
	JsonNode *node = json_object_get_member(body, member);
	GList *items = NULL;
	GList *iter;
	gboolean ok = TRUE;

	if (node == NULL)
	{
		return TRUE;
	}
	if (JSON_NODE_HOLDS_ARRAY(node))
	{
		items = json_array_get_elements(json_node_get_array(node));
	}
	else
	{
		items = g_list_prepend(items, node);
	}

	for (iter = items; iter != NULL && ok; iter = iter->next)
	{
		JsonNode *item = iter->data;
		const gchar *value;

		if (!JSON_NODE_HOLDS_VALUE(item) || json_node_get_value_type(item) != G_TYPE_STRING)
		{
			continue;
		}
		value = json_node_get_string(item);
		if (g_str_has_prefix(value, "data:") && ms_data_uri_size(value) > AI_MESHY_MAX_IMAGE_BYTES)
		{
			g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
			            "Meshy's '%s' takes an image of at most 20 MB; this data URI holds "
			            "about %" G_GSIZE_FORMAT " bytes",
			            member, ms_data_uri_size(value));
			ok = FALSE;
		}
	}
	g_list_free(items);
	return ok;
}

static gboolean
ms_check_body(
	JsonObject  *body,
	GError     **error
){
	static const gchar * const members[] = {
		"image_url", "image_urls", "texture_image_url", "texture_image_urls",
		"image_style_url", "multiview_image_urls", "reference_image_urls", NULL
	};
	guint i;

	for (i = 0; members[i] != NULL; i++)
	{
		if (!ms_check_image_member(body, members[i], error))
		{
			return FALSE;
		}
	}
	return TRUE;
}

/* Moves @from to @to, unless the caller already sent @to as well. */
static void
ms_rename_member(
	JsonObject  *body,
	const gchar *from,
	const gchar *to
){
	if (json_object_has_member(body, from) && !json_object_has_member(body, to))
	{
		json_object_set_member(body, to, json_node_copy(json_object_get_member(body, from)));
		json_object_remove_member(body, from);
	}
}

/*
 * Replaces the boolean @from by `@to: @value` when it is true, and drops
 * it when it is not.  A caller's own @to wins.
 */
static void
ms_replace_flag(
	JsonObject  *body,
	const gchar *from,
	const gchar *to,
	const gchar *value
){
	if (ai_json_get_boolean(body, from, FALSE) && !json_object_has_member(body, to))
	{
		json_object_set_string_member(body, to, value);
	}
	json_object_remove_member(body, from);
}

/*
 * Rewrites the v1 parameters that have an exact v2 equivalent, because v2
 * answers 400 for a parameter it does not define where v1 ignored it.
 * The mapping is Meshy's own (docs.meshy.ai/api/migrate-to-v2/reference).
 * Only what cannot change a result is dropped; anything else v2 removed
 * (art_style, is_a_t_pose, Rigging's texture_image_url) goes through, and
 * Meshy's message says what to send instead.
 *
 * It also names the texture model, which v2 requires and v1 chose: the
 * same one v1 would have used.
 */
static gboolean
ms_translate_v1(
	JsonObject   *body,
	const gchar  *operation,
	GError      **error
){
	static const gchar * const no_effect[] = {
		"symmetry_mode", "negative_prompt", "texture_richness", "surface_mode", "name", NULL
	};
	static const gchar * const not_remesh[] = {
		"resize_height", "resize_longest_side", "origin_at", "auto_size",
		"convert_format_only", NULL
	};
	gboolean text = g_strcmp0(operation, AI_MESHY_OPERATION_TEXT_TO_3D) == 0;
	gboolean image = g_strcmp0(operation, AI_MESHY_OPERATION_IMAGE_TO_3D) == 0;
	gboolean multi = g_strcmp0(operation, AI_MESHY_OPERATION_MULTI_IMAGE_TO_3D) == 0;
	gboolean retexture = g_strcmp0(operation, AI_MESHY_OPERATION_RETEXTURE) == 0;
	guint i;

	if (g_strcmp0(operation, AI_MESHY_OPERATION_REMESH) == 0)
	{
		for (i = 0; not_remesh[i] != NULL; i++)
		{
			if (json_object_has_member(body, not_remesh[i]))
			{
				g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
				            "Meshy remesh no longer takes '%s': submit a '%s' request with "
				            "the finished task as input_task_id", not_remesh[i],
				            (i == 4) ? AI_MESHY_OPERATION_CONVERT : AI_MESHY_OPERATION_RESIZE);
				return FALSE;
			}
		}
		json_object_remove_member(body, "alpha_thumbnail");
		return TRUE;
	}

	/* A staged Text to 3D request keeps v1's rules until Meshy drops `mode`. */
	if ((!text && !image && !multi && !retexture) ||
	    (text && json_object_has_member(body, "mode")))
	{
		return TRUE;
	}

	for (i = 0; no_effect[i] != NULL; i++)
	{
		json_object_remove_member(body, no_effect[i]);
	}
	if (!text)
	{
		/* thumbnail_url is already a PNG with a transparent background. */
		json_object_remove_member(body, "alpha_thumbnail");
	}
	ms_replace_flag(body, "hd_texture", "texture_resolution", "4k");

	if (retexture)
	{
		const gchar *model = ai_json_get_string(body, "ai_model", NULL);

		ms_rename_member(body, "text_style_prompt", "texture_prompt");
		ms_rename_member(body, "image_style_url", "texture_image_url");
		if (json_object_has_member(body, "enable_original_uv"))
		{
			gboolean keep = ai_json_get_boolean(body, "enable_original_uv", FALSE);

			if (!json_object_has_member(body, "uv_mode"))
			{
				json_object_set_string_member(body, "uv_mode", keep ? "preserve" : "regenerate");
			}
			json_object_remove_member(body, "enable_original_uv");
		}
		if (g_strcmp0(model, "latest") == 0 || g_strcmp0(model, "meshy-standard-latest") == 0)
		{
			json_object_remove_member(body, "ai_model");
		}
		ms_rename_member(body, "ai_model", "texture_model");
		if (!json_object_has_member(body, "texture_model"))
		{
			json_object_set_string_member(body, "texture_model", "meshy-7");
		}
		return TRUE;
	}

	ms_replace_flag(body, "ultra_mode", "geometry_resolution", "2k");

	/* The mesh model alone picks Smart Topology now. */
	if (!multi)
	{
		if (g_strcmp0(ai_json_get_string(body, "model_type", NULL), "smart-topology") == 0 &&
		    !json_object_has_member(body, "ai_model"))
		{
			json_object_set_string_member(body, "ai_model", "meshy-smart-topology-latest");
		}
		json_object_remove_member(body, "model_type");
	}

	if (ai_json_get_boolean(body, "should_texture", TRUE) &&
	    !json_object_has_member(body, "texture_model"))
	{
		gboolean lite = !multi && g_strcmp0(ai_json_get_string(body, "ai_model", NULL),
		                                    "meshy-6-lite") == 0;

		json_object_set_string_member(body, "texture_model", lite ? "meshy-6-lite" : "meshy-7");
	}
	return TRUE;
}

/* ---------------------------------------------------------------------- */
/* Submit                                                                 */
/* ---------------------------------------------------------------------- */

static void
ms_submit_reply(
	GTask  *task,
	guint   status,
	GBytes *body
){
	AiMeshyClient *self = g_task_get_source_object(task);
	MsOp *op = g_task_get_task_data(task);
	g_autoptr(JsonObject) object = NULL;
	GError *error = NULL;
	const gchar *task_id;

	if (!SOUP_STATUS_IS_SUCCESSFUL(status))
	{
		g_task_return_error(task, ms_status_error(self, op->what, status, body,
		                                          op->message, FALSE));
		return;
	}

	object = ms_parse_object(self, op->what, body, &error);
	if (object == NULL)
	{
		g_task_return_error(task, error);
		return;
	}

	task_id = ai_json_get_string(object, "id", NULL);
	if (!ai_media_shared_id_is_valid(task_id, MS_MAX_TASK_ID))
	{
		g_task_return_error(task,
		                    ms_error_new(self, AI_ERROR_INVALID_RESPONSE,
		                                 g_strdup("Meshy submit returned no usable task id "
		                                          "in 'id'")));
		return;
	}

	g_task_return_pointer(task, g_strdup_printf("%s:%s", op->operation->name, task_id), g_free);
}

static void
ms_submit_async(
	AiMediaGenerator    *generator,
	AiMediaRequest      *request,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	AiMeshyClient *self = AI_MESHY_CLIENT(generator);
	g_autoptr(GTask) task = NULL;
	g_autoptr(JsonObject) body = NULL;
	g_autoptr(GError) error = NULL;
	const MsOperation *operation = NULL;
	MsOp *op;

	task = ms_task_new(self, ms_submit_async, "submit", cancellable, callback, user_data);

	/* Meshy registers webhooks per account, not per task, and keeps files 3 days. */
	if (ai_media_request_get_webhook_url(request) != NULL ||
	    ai_media_request_get_expires_after(request) != 0)
	{
		g_task_return_new_error(task, AI_ERROR, AI_ERROR_NOT_SUPPORTED,
		                        "Meshy takes no per-task webhook or retention: webhooks are "
		                        "registered on the account, and results are kept three days");
		return;
	}

	body = ms_request_body(request, &operation, &error);
	if (body == NULL || !ms_translate_v1(body, operation->name, &error) ||
	    !ms_check_body(body, &error))
	{
		g_task_return_error(task, (GError *)g_steal_pointer(&error));
		return;
	}

	/* A caller who stages Text to 3D with `mode` gets that one task. */
	op = g_task_get_task_data(task);
	op->operation = operation;
	if (g_strcmp0(operation->name, AI_MESHY_OPERATION_TEXT_TO_3D) == 0 &&
	    json_object_has_member(body, "mode"))
	{
		op->operation = ms_operation_lookup(MS_TEXT_TO_3D_STEP, TRUE);
	}

	ms_send_api(task, "POST", operation->path, NULL, body, ms_submit_reply);
}

static gchar *
ms_submit_finish(
	AiMediaGenerator  *generator,
	GAsyncResult      *result,
	GError           **error
){
	g_return_val_if_fail(g_task_is_valid(result, generator), NULL);

	return g_task_propagate_pointer(G_TASK(result), error);
}

/* ---------------------------------------------------------------------- */
/* Reading a task                                                         */
/* ---------------------------------------------------------------------- */

/*
 * Maps Meshy's status.  An unknown word is an error rather than a guess:
 * running would leave a waiter polling a finished task until its deadline,
 * finished would lose a result.
 */
static gboolean
ms_state_from_status(
	const gchar     *status,
	AiMediaJobState *state
){
	if (g_strcmp0(status, "PENDING") == 0)
		*state = AI_MEDIA_JOB_STATE_QUEUED;
	else if (g_strcmp0(status, "IN_PROGRESS") == 0)
		*state = AI_MEDIA_JOB_STATE_RUNNING;
	else if (g_strcmp0(status, "SUCCEEDED") == 0)
		*state = AI_MEDIA_JOB_STATE_DONE;
	else if (g_strcmp0(status, "FAILED") == 0)
		*state = AI_MEDIA_JOB_STATE_FAILED;
	else if (g_strcmp0(status, "CANCELED") == 0)
		*state = AI_MEDIA_JOB_STATE_CANCELLED;
	else
		return FALSE;

	return TRUE;
}

/* `object.member` if it is a non-empty string. */
static const gchar *
ms_string(
	JsonObject  *object,
	const gchar *member
){
	JsonNode *node;
	const gchar *value;

	if (object == NULL)
	{
		return NULL;
	}
	node = json_object_get_member(object, member);
	if (node == NULL || !JSON_NODE_HOLDS_VALUE(node) ||
	    json_node_get_value_type(node) != G_TYPE_STRING)
	{
		return NULL;
	}
	value = json_node_get_string(node);
	return (value != NULL && value[0] != '\0') ? value : NULL;
}

/* `object.member` if it is a JSON object. */
static JsonObject *
ms_object(
	JsonObject  *object,
	const gchar *member
){
	JsonNode *node;

	if (object == NULL)
	{
		return NULL;
	}
	node = json_object_get_member(object, member);
	return (node != NULL && JSON_NODE_HOLDS_OBJECT(node)) ? json_node_get_object(node) : NULL;
}

/* `object.member` as an integer, or -1 when absent or null. */
static gint64
ms_int(
	JsonObject  *object,
	const gchar *member
){
	JsonNode *node = (object != NULL) ? json_object_get_member(object, member) : NULL;

	if (node == NULL || !JSON_NODE_HOLDS_VALUE(node))
	{
		return -1;
	}
	if (json_node_get_value_type(node) == G_TYPE_INT64)
	{
		return json_node_get_int(node);
	}
	if (json_node_get_value_type(node) == G_TYPE_DOUBLE)
	{
		return (gint64)json_node_get_double(node);
	}
	return -1;
}

/* Adds every non-empty string member of @urls as `<prefix><member>`. */
static void
ms_add_members(
	AiMediaJob  *job,
	JsonObject  *urls,
	const gchar *prefix
){
	GList *names;
	GList *iter;

	if (urls == NULL)
	{
		return;
	}
	names = json_object_get_members(urls);
	for (iter = names; iter != NULL; iter = iter->next)
	{
		const gchar *member = iter->data;
		const gchar *url = ms_string(urls, member);

		if (url != NULL)
		{
			g_autofree gchar *name = g_strconcat(prefix, member, NULL);

			ai_media_job_add_named_result(job, name, url);
		}
	}
	g_list_free(names);
}

/*
 * The named outputs of a finished task, from its `output`.  Each family
 * of task names its files differently; the result names here are
 * ai-glib's, documented in docs/providers/meshy.org, so a caller asks for
 * "glb" or "rig:fbx" without knowing which family produced it.
 */
static void
ms_collect_results(
	AiMediaJob *job,
	JsonObject *output
){
	static const struct { const gchar *member; const gchar *name; } output_members[] = {
		{ "thumbnail_url", "thumbnail" },
		{ "alpha_thumbnail_url", "thumbnail:alpha" },
		/* Text and Video to Motion; Relief */
		{ "motion_url", "motion" },
		{ "depth_map_url", "depth_map" },
		/* Rigging */
		{ "rigged_character_glb_url", "rig:glb" },
		{ "rigged_character_fbx_url", "rig:fbx" },
		/* Animation */
		{ "animation_glb_url", "anim:glb" },
		{ "animation_fbx_url", "anim:fbx" },
		{ "processed_usdz_url", "anim:usdz" },
		{ "processed_armature_fbx_url", "anim:armature-fbx" },
		{ "processed_animation_fps_fbx_url", "anim:fps-fbx" },
		{ NULL, NULL }
	};
	static const struct { const gchar *member; const gchar *name; } basic_members[] = {
		{ "walking_glb_url", "anim:walking" },
		{ "walking_fbx_url", "anim:walking:fbx" },
		{ "walking_armature_glb_url", "anim:walking:armature" },
		{ "running_glb_url", "anim:running" },
		{ "running_fbx_url", "anim:running:fbx" },
		{ "running_armature_glb_url", "anim:running:armature" },
		{ NULL, NULL }
	};
	JsonObject *nested;
	JsonArray *sets;
	const gchar *url;
	guint i;

	if (output == NULL)
	{
		return;
	}

	ms_add_members(job, ai_json_get_object(output, "model_urls"), "");
	for (i = 0; output_members[i].member != NULL; i++)
	{
		if ((url = ms_string(output, output_members[i].member)) != NULL)
		{
			ai_media_job_add_named_result(job, output_members[i].name, url);
		}
	}
	/* front, right, back and left, when multi_view_thumbnails asked for them. */
	ms_add_members(job, ai_json_get_object(output, "thumbnail_urls"), "thumbnail:");

	/* add_low_poly's second model; its members are null if Meshy could not make it. */
	nested = ai_json_get_object(output, "low_poly");
	ms_add_members(job, ai_json_get_object(nested, "model_urls"), "low_poly:");
	if ((url = ms_string(nested, "thumbnail_url")) != NULL)
	{
		ai_media_job_add_named_result(job, "low_poly:thumbnail", url);
	}

	/* One texture set per material; the first is plain, the rest numbered. */
	sets = ai_json_get_array(output, "texture_urls");
	for (i = 0; sets != NULL && i < json_array_get_length(sets); i++)
	{
		JsonObject *set = ai_json_array_get_object(sets, i);
		GList *names;
		GList *iter;

		if (set == NULL)
		{
			continue;
		}
		names = json_object_get_members(set);
		for (iter = names; iter != NULL; iter = iter->next)
		{
			const gchar *kind = iter->data;
			g_autofree gchar *name = NULL;

			url = ms_string(set, kind);
			if (url == NULL)
			{
				continue;
			}
			name = (i == 0) ? g_strdup_printf("texture:%s", kind)
			                : g_strdup_printf("texture:%s:%u", kind, i);
			ai_media_job_add_named_result(job, name, url);
		}
		g_list_free(names);
	}

	/* Text and Image to Image: the first is plain, the rest numbered. */
	sets = ai_json_get_array(output, "image_urls");
	for (i = 0; sets != NULL && i < json_array_get_length(sets); i++)
	{
		JsonNode *node = json_array_get_element(sets, i);
		g_autofree gchar *name = NULL;

		if (!JSON_NODE_HOLDS_VALUE(node) || json_node_get_value_type(node) != G_TYPE_STRING)
		{
			continue;
		}
		name = (i == 0) ? g_strdup("image") : g_strdup_printf("image:%u", i);
		ai_media_job_add_named_result(job, name, json_node_get_string(node));
	}

	/* Rigging's two free clips. */
	nested = ai_json_get_object(output, "basic_animations");
	for (i = 0; nested != NULL && basic_members[i].member != NULL; i++)
	{
		if ((url = ms_string(nested, basic_members[i].member)) != NULL)
		{
			ai_media_job_add_named_result(job, basic_members[i].name, url);
		}
	}
}

/*
 * An AiMediaJob from one task object.  @stage ("preview", "refine" or
 * NULL) prefixes the provider status, so a caller can tell which half of
 * a pre-0.24 Text to 3D job a status word describes.
 */
static AiMediaJob *
ms_job_from_task(
	AiMeshyClient  *self,
	const gchar    *job_id,
	JsonObject     *task,
	const gchar    *stage,
	GError        **error
){
	g_autoptr(AiMediaJob) job = NULL;
	g_autofree gchar *provider_status = NULL;
	g_autofree gchar *expires = NULL;
	const gchar *status;
	AiMediaJobState state;
	JsonObject *task_error;
	JsonObject *output;
	gint64 credits;

	status = ms_string(task, "status");
	if (!ms_state_from_status(status, &state))
	{
		g_propagate_error(error,
		                  ms_error_new(self, AI_ERROR_INVALID_RESPONSE,
		                               g_strdup_printf("Meshy reported an unknown status '%s' "
		                                               "for job %s",
		                                               (status != NULL) ? status : "(none)",
		                                               job_id)));
		return NULL;
	}

	job = ai_media_job_new(job_id, state);
	provider_status = (stage != NULL) ? g_strdup_printf("%s:%s", stage, status) : g_strdup(status);
	ai_media_job_set_provider_status(job, provider_status);

	task_error = ms_object(task, "task_error");
	if (ms_string(task_error, "message") != NULL)
	{
		g_autofree gchar *clean = ai_media_shared_redact(g_strdup(ms_string(task_error, "message")),
		                                                 self->api_key);

		ai_media_job_set_error_message(job, clean);
	}

	expires = ai_media_shared_iso8601_from_unix_ms(ms_int(task, "expires_at"));
	ai_media_job_set_expires_at(job, expires);

	credits = ms_int(task, "consumed_credits");
	ai_media_job_set_credits(job, (credits >= 0) ? credits : AI_MEDIA_COST_UNKNOWN);

	output = ai_json_get_object(task, "output");
	ms_collect_results(job, output);
	if (output != NULL)
	{
		/* What no file says: a printability verdict, the low-poly model's id. */
		ai_media_job_set_output(job, json_object_get_member(task, "output"));
	}

	/* Meshy bills in credits; their price in money depends on the plan. */
	return (AiMediaJob *)g_steal_pointer(&job);
}

/* ---------------------------------------------------------------------- */
/* Poll                                                                   */
/* ---------------------------------------------------------------------- */

/* Parses a 2xx task body or returns the right error on @task. */
static JsonObject *
ms_reply_object(
	GTask  *task,
	guint   status,
	GBytes *body
){
	AiMeshyClient *self = g_task_get_source_object(task);
	MsOp *op = g_task_get_task_data(task);
	GError *error = NULL;
	JsonObject *object;

	if (!SOUP_STATUS_IS_SUCCESSFUL(status))
	{
		g_task_return_error(task, ms_status_error(self, op->what, status, body,
		                                          op->message, TRUE));
		return NULL;
	}
	object = ms_parse_object(self, op->what, body, &error);
	if (object == NULL)
	{
		g_task_return_error(task, error);
	}
	return object;
}

/* Returns a job built from @object, or its error, on @task. */
static void
ms_return_job(
	GTask       *task,
	const gchar *job_id,
	JsonObject  *object,
	const gchar *stage
){
	AiMeshyClient *self = g_task_get_source_object(task);
	GError *error = NULL;
	AiMediaJob *job = ms_job_from_task(self, job_id, object, stage, &error);

	if (job == NULL)
	{
		g_task_return_error(task, error);
		return;
	}
	g_task_return_pointer(task, job, g_object_unref);
}

/* One task, the whole job. */
static void
ms_poll_single_reply(
	GTask  *task,
	guint   status,
	GBytes *body
){
	AiMeshyClient *self = g_task_get_source_object(task);
	MsOp *op = g_task_get_task_data(task);
	g_autoptr(JsonObject) object = ms_reply_object(task, status, body);
	g_autofree gchar *job_id = NULL;
	const gchar *stage = NULL;

	if (object == NULL)
	{
		return;
	}

	/*
	 * A `text-to-3d` id can name the preview of a job submitted before
	 * 0.24.0 whose refine was never created.  Its mesh is not the textured
	 * model that was asked for, so it is not reported as that.
	 */
	if (g_strcmp0(op->operation->name, AI_MESHY_OPERATION_TEXT_TO_3D) == 0 &&
	    g_strcmp0(ms_string(object, "type"), "text-to-3d-preview") == 0)
	{
		if (g_strcmp0(ms_string(object, "status"), "SUCCEEDED") == 0)
		{
			g_task_return_error(task,
			                    ms_error_new(self, AI_ERROR_INVALID_REQUEST,
			                                 g_strdup_printf("Meshy task %s is the untextured "
			                                                 "preview of a job submitted before "
			                                                 "ai-glib 0.24.0; submit a retexture "
			                                                 "request with input_task_id '%s' to "
			                                                 "texture it, or poll '%s:%s' for "
			                                                 "the mesh alone",
			                                                 op->task_id, op->task_id,
			                                                 MS_TEXT_TO_3D_STEP, op->task_id)));
			return;
		}
		stage = "preview";
	}

	job_id = g_strdup_printf("%s:%s", op->operation->name, op->task_id);
	ms_return_job(task, job_id, object, stage);
}

/* The preview was fetched after its refine finished, for its credits. */
static void
ms_poll_preview_credits_reply(
	GTask  *task,
	guint   status,
	GBytes *body
){
	MsOp *op = g_task_get_task_data(task);
	g_autoptr(JsonObject) preview = ms_reply_object(task, status, body);
	g_autofree gchar *job_id = NULL;
	gint64 preview_credits;
	gint64 refine_credits;

	if (preview == NULL)
	{
		return;
	}

	/* The job cost both tasks; one unknown makes the sum unknown. */
	preview_credits = ai_json_get_int(preview, "consumed_credits", -1);
	refine_credits = ai_json_get_int(op->refine_task, "consumed_credits", -1);
	json_object_set_int_member(op->refine_task, "consumed_credits",
	                           (preview_credits >= 0 && refine_credits >= 0)
	                               ? preview_credits + refine_credits : -1);

	job_id = g_strdup_printf("%s:%s:%s", op->operation->name, op->task_id, op->refine_id);
	ms_return_job(task, job_id, op->refine_task, "refine");
}

/* The refine of a two-task job submitted before 0.24.0. */
static void
ms_poll_refine_reply(
	GTask  *task,
	guint   status,
	GBytes *body
){
	MsOp *op = g_task_get_task_data(task);
	g_autoptr(JsonObject) refine = ms_reply_object(task, status, body);
	g_autofree gchar *job_id = NULL;

	if (refine == NULL)
	{
		return;
	}

	if (g_strcmp0(ms_string(refine, "status"), "SUCCEEDED") == 0)
	{
		g_autofree gchar *path = g_strdup_printf("%s/%s", MS_TASKS_PATH, op->task_id);

		op->refine_task = json_object_ref(refine);
		ms_send_api(task, "GET", path, NULL, NULL, ms_poll_preview_credits_reply);
		return;
	}

	job_id = g_strdup_printf("%s:%s:%s", op->operation->name, op->task_id, op->refine_id);
	ms_return_job(task, job_id, refine, "refine");
}

static void
ms_poll_async(
	AiMediaGenerator    *generator,
	const gchar         *job_id,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	AiMeshyClient *self = AI_MESHY_CLIENT(generator);
	g_autoptr(GTask) task = NULL;
	g_autofree gchar *path = NULL;
	MsOp *op;

	task = ms_task_new(self, ms_poll_async, "status", cancellable, callback, user_data);
	op = g_task_get_task_data(task);

	if (!ms_parse_job_id(job_id, &op->operation, &op->task_id, &op->refine_id))
	{
		g_task_return_new_error(task, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		                        "'%s' is not a Meshy job id (operation:task)", job_id);
		return;
	}

	path = g_strdup_printf("%s/%s", MS_TASKS_PATH,
	                       (op->refine_id != NULL) ? op->refine_id : op->task_id);
	ms_send_api(task, "GET", path, NULL, NULL,
	            (op->refine_id != NULL) ? ms_poll_refine_reply : ms_poll_single_reply);
}

static AiMediaJob *
ms_poll_finish(
	AiMediaGenerator  *generator,
	GAsyncResult      *result,
	GError           **error
){
	g_return_val_if_fail(g_task_is_valid(result, generator), NULL);

	return g_task_propagate_pointer(G_TASK(result), error);
}

/* ---------------------------------------------------------------------- */
/* Download                                                               */
/* ---------------------------------------------------------------------- */

static void
ms_download_reply(
	GTask  *task,
	guint   status,
	GBytes *body
){
	AiMeshyClient *self = g_task_get_source_object(task);
	MsOp *op = g_task_get_task_data(task);

	if (!SOUP_STATUS_IS_SUCCESSFUL(status))
	{
		g_task_return_error(task, ms_status_error(self, op->what, status, body,
		                                          op->message, TRUE));
		return;
	}
	g_task_return_pointer(task, g_bytes_ref(body), (GDestroyNotify)g_bytes_unref);
}

static void
ms_download_async(
	AiMediaGenerator    *generator,
	const gchar         *url,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	AiMeshyClient *self = AI_MESHY_CLIENT(generator);
	g_autoptr(GTask) task = NULL;
	g_autoptr(GUri) uri = NULL;

	task = ms_task_new(self, ms_download_async, "download", cancellable, callback, user_data);

	if (url != NULL && g_str_has_prefix(url, "data:"))
	{
		GError *error = NULL;
		GBytes *bytes = ai_media_shared_decode_data_url(url, &error);

		if (bytes == NULL)
		{
			g_task_return_error(task, error);
			return;
		}
		g_task_return_pointer(task, bytes, (GDestroyNotify)g_bytes_unref);
		return;
	}

	uri = ai_media_shared_parse_http_uri(url);
	if (uri == NULL)
	{
		g_task_return_new_error(task, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		                        "Refusing to download '%s': not an http, https or data URL", url);
		return;
	}

	/* The CDN URLs are signed: no Authorization header, redirects allowed. */
	ms_send(task, ai_http_message_new_from_uri("GET", uri, AI_HTTP_PUBLIC_URL), ms_download_reply);
}

static GBytes *
ms_download_finish(
	AiMediaGenerator  *generator,
	GAsyncResult      *result,
	GError           **error
){
	g_return_val_if_fail(g_task_is_valid(result, generator), NULL);

	return g_task_propagate_pointer(G_TASK(result), error);
}

/* ---------------------------------------------------------------------- */
/* Estimate                                                               */
/* ---------------------------------------------------------------------- */

/* What a mesh model can do beyond its base price. */
typedef enum
{
	MS_MODEL_MULTI    = 1 << 0,   /* takes Multi-Image to 3D */
	MS_MODEL_ULTRA    = 1 << 1,   /* geometry_resolution 2k and 4k */
	MS_MODEL_ULTRA_4K_MULTI = 1 << 2,   /* 4k on Multi-Image too */
	MS_MODEL_LOW_POLY = 1 << 3    /* add_low_poly */
} MsModelFlags;

typedef struct
{
	const gchar  *name;
	gint64        mesh_credits;
	MsModelFlags  flags;
} MsModel;

#define MS_MODEL_NEWEST (MS_MODEL_MULTI | MS_MODEL_ULTRA | MS_MODEL_ULTRA_4K_MULTI | \
                         MS_MODEL_LOW_POLY)

/*
 * The mesh models and their prices (docs.meshy.ai/api/pricing, 2026-12-20).
 * This table is the registration: a model missing here still submits, it
 * only has no estimate.
 */
static const MsModel ms_models[] = {
	{ "latest",           20, MS_MODEL_NEWEST },
	{ "meshy-standard-latest", 20, MS_MODEL_NEWEST },
	{ "meshy-7.5",        20, MS_MODEL_NEWEST },
	{ "meshy-7.1",        20, MS_MODEL_MULTI | MS_MODEL_ULTRA },
	{ "meshy-7",          20, MS_MODEL_MULTI | MS_MODEL_ULTRA },   /* retires 2026-12-31 */
	{ "meshy-6",          20, MS_MODEL_MULTI },                    /* retires 2027-01-28 */
	{ "meshy-6-lite",      5, MS_MODEL_MULTI },
	{ "meshy-smart-topology-latest", 5, 0 },
	{ "meshy-t2",          5, 0 },
	{ "meshy-t2.5",        5, 0 },
	{ "meshy-t3-preview", 10, 0 },
	{ NULL, 0, 0 }
};

static const gchar *
ms_body_string(
	JsonObject  *body,
	const gchar *member,
	const gchar *fallback
){
	const gchar *value = ms_string(body, member);

	return (value != NULL) ? value : fallback;
}

static const MsModel *
ms_model_lookup(const gchar *name)
{
	guint i;

	for (i = 0; ms_models[i].name != NULL; i++)
	{
		if (g_strcmp0(ms_models[i].name, name) == 0)
		{
			return &ms_models[i];
		}
	}
	return NULL;
}

/* The operations whose price is one number. */
static const struct
{
	const gchar *operation;
	gint64       credits;
} ms_flat_prices[] = {
	{ AI_MESHY_OPERATION_REMESH,            5 },
	{ AI_MESHY_OPERATION_CONVERT,           1 },
	{ AI_MESHY_OPERATION_RESIZE,            1 },
	{ AI_MESHY_OPERATION_RIG,               5 },
	{ AI_MESHY_OPERATION_UV_UNWRAP,         5 },
	{ AI_MESHY_OPERATION_MODEL_EDIT,        20 },
	{ AI_MESHY_OPERATION_RIG_CHECK,         1 },
	{ AI_MESHY_OPERATION_PRINT_ANALYZE,     0 },    /* free, not unknown */
	{ AI_MESHY_OPERATION_PRINT_REPAIR,      10 },
	{ AI_MESHY_OPERATION_PRINT_SPLIT,       10 },
	{ AI_MESHY_OPERATION_PRINT_MULTI_COLOR, 10 },
	{ AI_MESHY_OPERATION_RELIEF,            20 },
	{ NULL, 0 }
};

/*
 * Text to Image and Image to Image, by image model.  The GPT Image models
 * share one price, the only one that depends on the direction.
 */
static gint64
ms_image_credits(
	JsonObject   *body,
	const gchar  *operation,
	GError      **error
){
	static const struct { const gchar *model; gint64 credits; } prices[] = {
		{ "nano-banana", 3 },
		{ "nano-banana-2", 6 },
		{ "nano-banana-2-lite", 3 },
		{ "nano-banana-2-1", 4 },
		{ "nano-banana-3", 4 },
		{ "nano-banana-pro", 9 },
		{ NULL, 0 }
	};
	const gchar *model = ms_body_string(body, "ai_model", "");
	guint i;

	for (i = 0; prices[i].model != NULL; i++)
	{
		if (g_strcmp0(prices[i].model, model) == 0)
		{
			return prices[i].credits;
		}
	}
	if (g_str_has_prefix(model, "gpt-image-"))
	{
		return (g_strcmp0(operation, AI_MESHY_OPERATION_TEXT_TO_IMAGE) == 0) ? 9 : 12;
	}

	g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
	            "Meshy %s has no price for ai_model '%s'", operation,
	            (model[0] != '\0') ? model : "(none; it is required)");
	return -1;
}

/* The mesh price, with the Ultra geometry and low-poly surcharges. */
static gboolean
ms_mesh_credits(
	JsonObject    *body,
	const MsModel *model,
	const gchar   *what,
	gboolean       multi,
	gint64        *credits,
	GError       **error
){
	const gchar *geometry = ms_body_string(body, "geometry_resolution", "standard");

	*credits = model->mesh_credits;
	if (g_strcmp0(geometry, "2k") == 0 || g_strcmp0(geometry, "4k") == 0)
	{
		if ((model->flags & MS_MODEL_ULTRA) == 0)
		{
			g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
			            "Meshy %s: Ultra geometry (geometry_resolution '%s') needs "
			            "ai_model meshy-7.5 or meshy-7.1", what, geometry);
			return FALSE;
		}
		if (multi && geometry[0] == '4' && (model->flags & MS_MODEL_ULTRA_4K_MULTI) == 0)
		{
			g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
			            "Meshy %s: geometry_resolution '4k' needs ai_model meshy-7.5", what);
			return FALSE;
		}
		*credits += 5;
	}
	else if (g_strcmp0(geometry, "standard") != 0)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		            "Meshy %s: geometry_resolution '%s' is not standard, 2k or 4k",
		            what, geometry);
		return FALSE;
	}

	if (ai_json_get_boolean(body, "add_low_poly", FALSE))
	{
		if ((model->flags & MS_MODEL_LOW_POLY) == 0)
		{
			g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
			            "Meshy %s: add_low_poly needs ai_model meshy-7.5", what);
			return FALSE;
		}
		*credits += 10;
	}
	return TRUE;
}

/*
 * Text, Image and Multi-Image to 3D: the mesh, plus -- when @textured --
 * texturing at the Retexture price (10, 15 at 8K), which is how Meshy's
 * tables add up for every pairing they list.  The pairs they mark "not
 * supported" are refused, so an estimate never prices a request Meshy
 * will reject.
 */
static gboolean
ms_generate_credits(
	JsonObject    *body,
	const gchar   *what,
	gboolean       multi,
	gboolean       textured,
	gint64        *credits,
	GError       **error
){
	const gchar *name = ms_body_string(body, "ai_model", "latest");
	const gchar *texture_model = ms_string(body, "texture_model");
	const MsModel *model = ms_model_lookup(name);
	const gchar *resolution;
	gboolean small;

	if (model == NULL || (multi && (model->flags & MS_MODEL_MULTI) == 0))
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		            "Meshy %s has no price for ai_model '%s'", what, name);
		return FALSE;
	}
	if (!ms_mesh_credits(body, model, what, multi, credits, error))
	{
		return FALSE;
	}
	if (!textured)
	{
		return TRUE;
	}

	resolution = ms_body_string(body, "texture_resolution", "2k");
	if (g_strcmp0(resolution, "2k") != 0 && g_strcmp0(resolution, "4k") != 0 &&
	    g_strcmp0(resolution, "8k") != 0)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		            "Meshy %s: texture_resolution '%s' is not 2k, 4k or 8k", what, resolution);
		return FALSE;
	}

	if (multi && g_strcmp0(texture_model, "meshy-6-lite") == 0)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		            "Meshy %s takes texture_model meshy-7 or meshy-n1, not meshy-6-lite", what);
		return FALSE;
	}

	/* meshy-n1 and meshy-6-lite: 2K only, and never beside a low-poly model. */
	small = g_strcmp0(texture_model, "meshy-n1") == 0 ||
	        g_strcmp0(texture_model, "meshy-6-lite") == 0;
	if (small && g_strcmp0(resolution, "2k") != 0)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		            "Meshy %s: %s textures at 2K only", what, texture_model);
		return FALSE;
	}
	if (small && ai_json_get_boolean(body, "add_low_poly", FALSE))
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		            "Meshy %s: add_low_poly on a textured model needs texture_model "
		            "meshy-7, not %s", what, texture_model);
		return FALSE;
	}

	*credits += (g_strcmp0(resolution, "8k") == 0) ? 15 : 10;
	return TRUE;
}

/**
 * ai_meshy_estimate_credits:
 * @operation: a Meshy operation, such as %AI_MESHY_OPERATION_IMAGE_TO_3D
 * @request: (nullable): the request, for the parameters that change the price
 * @error: return location for a #GError
 *
 * What a request will cost in Meshy credits, from the price table in
 * Meshy's documentation (checked 2026-12-20; see docs/providers/meshy.org).
 * Meshy has no estimate endpoint, so this is arithmetic, not a quote.
 *
 * - `text-to-3d`, `image-to-3d`, `multi-image-to-3d`: the mesh, 20
 *   (meshy-7.5, meshy-7.1, meshy-7, meshy-6), 10 (meshy-t3-preview) or 5
 *   (meshy-6-lite, meshy-t2, meshy-t2.5), plus 5 for Ultra geometry
 *   (`geometry_resolution` 2k or 4k), plus 10 for `add_low_poly`
 *   (meshy-7.5 only), plus the texture: 10, or 15 at an 8K
 *   `texture_resolution`.
 *   `should_texture` false leaves the texture out; `text-to-3d` with
 *   `mode` `preview` or `refine` prices that step alone.
 * - `retexture`: 10, or 15 at 8K.  `remesh`: 5.  `rig`: 5.  `convert`,
 *   `resize`: 1.
 * - `animate`: 3 per action (`action_ids`), or 3 for one `action_id` or
 *   `motion_task_id`.  `text-to-motion`: 10, or 3 in `swift` mode.
 * - `text-to-image`, `image-to-image`: 3 to 12 by `ai_model`.
 * - `uv-unwrap`: 5.  `model-edit`, `relief`: 20.  `rig-check`: 1.
 *   `print-repair`, `print-split`, `print-multi-color`: 10.
 *   `print-analyze`: 0, because it is free.
 * - `video-to-motion` costs 5 a second, and nothing in the request says
 *   how long the video is, so it is %AI_ERROR_NOT_SUPPORTED.
 *
 * Combinations Meshy marks as not supported are refused rather than
 * priced.
 *
 * Returns: the credits, or -1 with @error set
 */
gint64
ai_meshy_estimate_credits(
	const gchar     *operation,
	AiMediaRequest  *request,
	GError         **error
){
	g_autoptr(JsonObject) body = NULL;
	gint64 credits = 0;
	guint i;

	g_return_val_if_fail(operation != NULL, -1);
	g_return_val_if_fail(request == NULL || AI_IS_MEDIA_REQUEST(request), -1);

	if (request != NULL)
	{
		g_autofree gchar *json = ai_media_request_to_json(request);

		body = ai_media_shared_object_from_text(json);
	}
	if (body == NULL)
	{
		body = json_object_new();
	}
	if (!ms_translate_v1(body, operation, error))
	{
		return -1;
	}

	if (g_strcmp0(operation, AI_MESHY_OPERATION_TEXT_TO_3D) == 0 ||
	    g_strcmp0(operation, MS_TEXT_TO_3D_STEP) == 0)
	{
		const gchar *mode = ms_string(body, "mode");

		if (g_strcmp0(mode, "refine") == 0)
		{
			return (g_strcmp0(ms_string(body, "texture_resolution"), "8k") == 0) ? 15 : 10;
		}
		if (mode == NULL && g_strcmp0(ms_string(body, "ai_model"), "meshy-7") == 0)
		{
			g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
			                    "Meshy text-to-3d does not take ai_model meshy-7; send meshy-7.5");
			return -1;
		}
		return ms_generate_credits(body, "text-to-3d", FALSE,
		                           (mode == NULL) ? ai_json_get_boolean(body, "should_texture", TRUE)
		                                          : g_strcmp0(mode, "preview") != 0,
		                           &credits, error) ? credits : -1;
	}
	if (g_strcmp0(operation, AI_MESHY_OPERATION_IMAGE_TO_3D) == 0 ||
	    g_strcmp0(operation, AI_MESHY_OPERATION_MULTI_IMAGE_TO_3D) == 0)
	{
		gboolean multi = g_strcmp0(operation, AI_MESHY_OPERATION_MULTI_IMAGE_TO_3D) == 0;

		return ms_generate_credits(body, operation, multi,
		                           ai_json_get_boolean(body, "should_texture", TRUE),
		                           &credits, error) ? credits : -1;
	}
	if (g_strcmp0(operation, AI_MESHY_OPERATION_RETEXTURE) == 0)
	{
		return (g_strcmp0(ms_string(body, "texture_resolution"), "8k") == 0) ? 15 : 10;
	}
	for (i = 0; ms_flat_prices[i].operation != NULL; i++)
	{
		if (g_strcmp0(ms_flat_prices[i].operation, operation) == 0)
		{
			return ms_flat_prices[i].credits;
		}
	}
	if (g_strcmp0(operation, AI_MESHY_OPERATION_TEXT_TO_IMAGE) == 0 ||
	    g_strcmp0(operation, AI_MESHY_OPERATION_IMAGE_TO_IMAGE) == 0)
	{
		return ms_image_credits(body, operation, error);
	}
	if (g_strcmp0(operation, AI_MESHY_OPERATION_TEXT_TO_MOTION) == 0)
	{
		return (g_strcmp0(ms_string(body, "mode"), "swift") == 0) ? 3 : 10;
	}
	if (g_strcmp0(operation, AI_MESHY_OPERATION_VIDEO_TO_MOTION) == 0)
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_NOT_SUPPORTED,
		                    "Meshy video-to-motion costs 5 credits per second of video, and the "
		                    "request does not say how long the video is");
		return -1;
	}
	if (g_strcmp0(operation, AI_MESHY_OPERATION_ANIMATE) == 0)
	{
		JsonNode *ids = json_object_get_member(body, "action_ids");

		if (ids != NULL && JSON_NODE_HOLDS_ARRAY(ids))
		{
			guint n = json_array_get_length(json_node_get_array(ids));

			if (n < 1 || n > 10)
			{
				g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
				            "Meshy animate takes 1 to 10 action_ids, not %u", n);
				return -1;
			}
			return 3 * (gint64)n;
		}
		return 3;
	}

	{
		g_autofree gchar *names = ms_operation_names();

		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		            "'%s' is not a Meshy operation (one of: %s)", operation, names);
	}
	return -1;
}

typedef struct
{
	gint64 micro_usd;
} MsEstimate;

/*
 * The interface's estimate answers in money, which Meshy does not: a
 * credit's price depends on the plan.  So it checks the request against
 * the price table -- an unsupported combination is an error here, before
 * any credit is spent -- and answers %AI_MEDIA_COST_UNKNOWN.  The credit
 * figure is ai_meshy_estimate_credits().
 */
static void
ms_estimate_async(
	AiMediaGenerator    *generator,
	AiMediaRequest      *request,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	AiMeshyClient *self = AI_MESHY_CLIENT(generator);
	g_autoptr(GTask) task = NULL;
	g_autoptr(JsonObject) body = NULL;
	g_autoptr(GError) error = NULL;
	const MsOperation *operation = NULL;
	MsEstimate *estimate;

	task = ms_task_new(self, ms_estimate_async, "estimate", cancellable, callback, user_data);

	body = ms_request_body(request, &operation, &error);
	if (body == NULL ||
	    (ai_meshy_estimate_credits(operation->name, request, &error) < 0 &&
	     !g_error_matches(error, AI_ERROR, AI_ERROR_NOT_SUPPORTED)))
	{
		/* Not supported means the price is unknown, not that the request is wrong. */
		g_task_return_error(task, (GError *)g_steal_pointer(&error));
		return;
	}

	estimate = g_new0(MsEstimate, 1);
	estimate->micro_usd = AI_MEDIA_COST_UNKNOWN;
	g_task_return_pointer(task, estimate, g_free);
}

static gboolean
ms_estimate_finish(
	AiMediaGenerator  *generator,
	GAsyncResult      *result,
	gint64            *micro_usd,
	GError           **error
){
	g_autofree MsEstimate *estimate = NULL;

	g_return_val_if_fail(g_task_is_valid(result, generator), FALSE);

	estimate = g_task_propagate_pointer(G_TASK(result), error);
	if (estimate == NULL)
	{
		return FALSE;
	}
	*micro_usd = estimate->micro_usd;
	return TRUE;
}

/* ---------------------------------------------------------------------- */
/* Cancel                                                                 */
/* ---------------------------------------------------------------------- */

static void
ms_cancel_reply(
	GTask  *task,
	guint   status,
	GBytes *body
){
	AiMeshyClient *self = g_task_get_source_object(task);
	MsOp *op = g_task_get_task_data(task);

	if (!SOUP_STATUS_IS_SUCCESSFUL(status))
	{
		g_task_return_error(task, ms_status_error(self, op->what, status, body,
		                                          op->message, TRUE));
		return;
	}
	g_task_return_boolean(task, TRUE);
}

/*
 * Meshy's DELETE is its cancel: it removes a task that is still PENDING
 * and refunds it, and answers 409 for one that is IN_PROGRESS, because
 * the credits for started work are spent.  For a two-task Text to 3D job
 * from before 0.24.0 the refine is the one deleted.
 */
static void
ms_cancel_async(
	AiMediaGenerator    *generator,
	const gchar         *job_id,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	AiMeshyClient *self = AI_MESHY_CLIENT(generator);
	g_autoptr(GTask) task = NULL;
	g_autofree gchar *path = NULL;
	MsOp *op;

	task = ms_task_new(self, ms_cancel_async, "cancel", cancellable, callback, user_data);
	op = g_task_get_task_data(task);

	if (!ms_parse_job_id(job_id, &op->operation, &op->task_id, &op->refine_id))
	{
		g_task_return_new_error(task, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		                        "'%s' is not a Meshy job id (operation:task)", job_id);
		return;
	}

	path = g_strdup_printf("%s/%s", MS_TASKS_PATH,
	                       (op->refine_id != NULL) ? op->refine_id : op->task_id);
	ms_send_api(task, "DELETE", path, NULL, NULL, ms_cancel_reply);
}

static gboolean
ms_cancel_finish(
	AiMediaGenerator  *generator,
	GAsyncResult      *result,
	GError           **error
){
	g_return_val_if_fail(g_task_is_valid(result, generator), FALSE);

	return g_task_propagate_boolean(G_TASK(result), error);
}

static void
media_generator_iface_init(AiMediaGeneratorInterface *iface)
{
	iface->submit_async    = ms_submit_async;
	iface->submit_finish   = ms_submit_finish;
	iface->poll_async      = ms_poll_async;
	iface->poll_finish     = ms_poll_finish;
	iface->download_async  = ms_download_async;
	iface->download_finish = ms_download_finish;
	iface->estimate_async  = ms_estimate_async;
	iface->estimate_finish = ms_estimate_finish;
	iface->cancel_async    = ms_cancel_async;
	iface->cancel_finish   = ms_cancel_finish;
}

/* ---------------------------------------------------------------------- */
/* Balance and the animation library                                      */
/* ---------------------------------------------------------------------- */

typedef struct
{
	gint64 balance;
	gint64 monthly_credits;
	gint64 permanent_credits;
} MsBalance;

static void
ms_balance_reply(
	GTask  *task,
	guint   status,
	GBytes *body
){
	AiMeshyClient *self = g_task_get_source_object(task);
	MsOp *op = g_task_get_task_data(task);
	g_autoptr(JsonObject) object = NULL;
	GError *error = NULL;
	MsBalance *balance;

	if (!SOUP_STATUS_IS_SUCCESSFUL(status))
	{
		g_task_return_error(task, ms_status_error(self, op->what, status, body,
		                                          op->message, FALSE));
		return;
	}
	object = ms_parse_object(self, op->what, body, &error);
	if (object == NULL)
	{
		g_task_return_error(task, error);
		return;
	}
	if (ms_int(object, "balance") < 0)
	{
		g_task_return_error(task,
		                    ms_error_new(self, AI_ERROR_INVALID_RESPONSE,
		                                 g_strdup("Meshy balance returned no 'balance'")));
		return;
	}

	balance = g_new0(MsBalance, 1);
	balance->balance = ms_int(object, "balance");
	balance->monthly_credits = ms_int(object, "monthly_credits");
	balance->permanent_credits = ms_int(object, "permanent_credits");
	g_task_return_pointer(task, balance, g_free);
}

/**
 * ai_meshy_client_balance_async:
 * @self: an #AiMeshyClient
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called with the balance
 * @user_data: data for @callback
 *
 * Asks how many credits the account has left (`GET
 * /openapi/v2/balance`).
 */
void
ai_meshy_client_balance_async(
	AiMeshyClient       *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;

	g_return_if_fail(AI_IS_MESHY_CLIENT(self));

	task = ms_task_new(self, ai_meshy_client_balance_async, "balance",
	                   cancellable, callback, user_data);
	ms_send_api(task, "GET", "openapi/v2/balance", NULL, NULL, ms_balance_reply);
}

/**
 * ai_meshy_client_balance_finish:
 * @self: an #AiMeshyClient
 * @result: the #GAsyncResult
 * @balance: (out) (optional): the credits available now
 * @monthly_credits: (out) (optional): how many of them expire at the
 *   next monthly refresh, or -1 if not reported
 * @permanent_credits: (out) (optional): how many do not, or -1
 * @error: return location for a #GError
 *
 * Returns: %TRUE on success
 */
gboolean
ai_meshy_client_balance_finish(
	AiMeshyClient  *self,
	GAsyncResult   *result,
	gint64         *balance,
	gint64         *monthly_credits,
	gint64         *permanent_credits,
	GError        **error
){
	g_autofree MsBalance *answer = NULL;

	g_return_val_if_fail(AI_IS_MESHY_CLIENT(self), FALSE);
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);

	answer = g_task_propagate_pointer(G_TASK(result), error);
	if (answer == NULL)
	{
		return FALSE;
	}
	if (balance != NULL)
	{
		*balance = answer->balance;
	}
	if (monthly_credits != NULL)
	{
		*monthly_credits = answer->monthly_credits;
	}
	if (permanent_credits != NULL)
	{
		*permanent_credits = answer->permanent_credits;
	}
	return TRUE;
}

static void
ms_animations_reply(
	GTask  *task,
	guint   status,
	GBytes *body
){
	AiMeshyClient *self = g_task_get_source_object(task);
	MsOp *op = g_task_get_task_data(task);
	g_autoptr(JsonParser) parser = json_parser_new();
	gconstpointer data;
	gsize length = 0;
	JsonNode *root;

	if (!SOUP_STATUS_IS_SUCCESSFUL(status))
	{
		g_task_return_error(task, ms_status_error(self, op->what, status, body,
		                                          op->message, FALSE));
		return;
	}

	data = g_bytes_get_data(body, &length);
	if (length == 0 || !json_parser_load_from_data(parser, data, (gssize)length, NULL) ||
	    (root = json_parser_get_root(parser)) == NULL || !JSON_NODE_HOLDS_ARRAY(root))
	{
		g_task_return_error(task,
		                    ms_error_new(self, AI_ERROR_INVALID_RESPONSE,
		                                 g_strdup("Meshy animation library returned a body that "
		                                          "is not a JSON array")));
		return;
	}
	g_task_return_pointer(task, json_node_copy(root), (GDestroyNotify)json_node_unref);
}

/**
 * ai_meshy_client_list_animations_async:
 * @self: an #AiMeshyClient
 * @category: (nullable): a category such as "WalkAndRun", or %NULL for all
 * @search: (nullable): words to search the names for, or %NULL
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called with the library
 * @user_data: data for @callback
 *
 * Lists Meshy's animation library (`GET /openapi/v2/animations/library`):
 * the preset actions whose `action_id` an `animate` request takes.  The
 * ids are data, not constants: Meshy says they are stable but not
 * contiguous, so read them from here rather than hard-coding them.
 */
void
ai_meshy_client_list_animations_async(
	AiMeshyClient       *self,
	const gchar         *category,
	const gchar         *search,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	GString *query = g_string_new(NULL);
	g_autofree gchar *query_text = NULL;

	g_return_if_fail(AI_IS_MESHY_CLIENT(self));

	task = ms_task_new(self, ai_meshy_client_list_animations_async, "animation library",
	                   cancellable, callback, user_data);

	if (category != NULL && category[0] != '\0')
	{
		g_autofree gchar *escaped = g_uri_escape_string(category, NULL, FALSE);

		g_string_append_printf(query, "category=%s", escaped);
	}
	if (search != NULL && search[0] != '\0')
	{
		g_autofree gchar *escaped = g_uri_escape_string(search, NULL, FALSE);

		g_string_append_printf(query, "%ssearch=%s", (query->len > 0) ? "&" : "", escaped);
	}
	query_text = g_string_free(query, FALSE);

	ms_send_api(task, "GET", "openapi/v2/animations/library",
	            (query_text[0] != '\0') ? query_text : NULL, NULL, ms_animations_reply);
}

/**
 * ai_meshy_client_list_animations_finish:
 * @self: an #AiMeshyClient
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): a JSON array of objects with
 *   `action_id`, `name`, `key`, `category`, `sub_category`, `preview_url`
 *   and `rig_type`, or %NULL
 */
JsonNode *
ai_meshy_client_list_animations_finish(
	AiMeshyClient  *self,
	GAsyncResult   *result,
	GError        **error
){
	g_return_val_if_fail(AI_IS_MESHY_CLIENT(self), NULL);
	g_return_val_if_fail(g_task_is_valid(result, self), NULL);

	return g_task_propagate_pointer(G_TASK(result), error);
}

/* ---------------------------------------------------------------------- */
/* Input images                                                           */
/* ---------------------------------------------------------------------- */

/**
 * ai_meshy_image_data_uri:
 * @path: (type filename): a PNG, JPEG or WebP file
 * @error: return location for a #GError
 *
 * Reads an image into the base64 data URI Meshy accepts wherever it takes
 * an image URL (`image_url`, `image_urls`, `texture_image_url`, ...), for
 * a file that is not already public.  The format is read from the file's
 * own bytes, not its name, and a file over %AI_MESHY_MAX_IMAGE_BYTES is
 * refused before it is read.
 *
 * Returns: (transfer full) (nullable): `data:image/...;base64,...`, or
 *   %NULL with @error set
 */
gchar *
ai_meshy_image_data_uri(
	const gchar  *path,
	GError      **error
){
	GStatBuf info;
	g_autofree gchar *contents = NULL;
	gsize length = 0;
	const gchar *mime;

	g_return_val_if_fail(path != NULL, NULL);

	if (g_stat(path, &info) != 0)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		            "Cannot read image '%s': %s", path, g_strerror(errno));
		return NULL;
	}
	if ((guint64)info.st_size > AI_MESHY_MAX_IMAGE_BYTES)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		            "Image '%s' is %" G_GUINT64_FORMAT " bytes; Meshy takes at most 20 MB",
		            path, (guint64)info.st_size);
		return NULL;
	}
	if (!g_file_get_contents(path, &contents, &length, error))
	{
		return NULL;
	}
	if (length > AI_MESHY_MAX_IMAGE_BYTES)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		            "Image '%s' grew past 20 MB while it was read", path);
		return NULL;
	}

	mime = ai_media_shared_sniff_image(contents, length);
	if (mime == NULL)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		            "Image '%s' is not a PNG, JPEG or WebP file, the formats Meshy takes",
		            path);
		return NULL;
	}
	return ai_media_shared_data_url(mime, contents, length);
}

/* ---------------------------------------------------------------------- */
/* GObject                                                                */
/* ---------------------------------------------------------------------- */

static void
ai_meshy_client_finalize(GObject *object)
{
	AiMeshyClient *self = AI_MESHY_CLIENT(object);

	g_clear_object(&self->session);
	g_clear_pointer(&self->session_context, g_main_context_unref);
	g_free(self->base_url);
	ai_media_shared_wipe_free(self->api_key);

	G_OBJECT_CLASS(ai_meshy_client_parent_class)->finalize(object);
}

static void
ai_meshy_client_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	AiMeshyClient *self = AI_MESHY_CLIENT(object);

	switch (prop_id)
	{
		case PROP_BASE_URL:
			g_value_set_string(value, self->base_url);
			break;
		case PROP_TIMEOUT:
			g_value_set_uint(value, self->timeout);
			break;
		default:
			G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
ai_meshy_client_set_property(
	GObject      *object,
	guint         prop_id,
	const GValue *value,
	GParamSpec   *pspec
){
	AiMeshyClient *self = AI_MESHY_CLIENT(object);

	switch (prop_id)
	{
		case PROP_BASE_URL:
			ai_meshy_client_set_base_url(self, g_value_get_string(value));
			break;
		case PROP_TIMEOUT:
			ai_meshy_client_set_timeout(self, g_value_get_uint(value));
			break;
		default:
			G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
ai_meshy_client_class_init(AiMeshyClientClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->finalize     = ai_meshy_client_finalize;
	object_class->get_property = ai_meshy_client_get_property;
	object_class->set_property = ai_meshy_client_set_property;

	/**
	 * AiMeshyClient:base-url:
	 *
	 * The API's origin.  %NULL restores %AI_MESHY_DEFAULT_BASE_URL.  The
	 * API key is sent to this origin and no other.
	 */
	properties[PROP_BASE_URL] =
		g_param_spec_string("base-url", NULL, NULL, AI_MESHY_DEFAULT_BASE_URL,
		                    G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS |
		                    G_PARAM_EXPLICIT_NOTIFY);

	/**
	 * AiMeshyClient:timeout:
	 *
	 * Seconds any one HTTP request may take, downloads included; 0 for no
	 * limit.  It bounds a request, not a task: use the timeout of
	 * ai_media_generator_wait_async() for that, and give it an hour --
	 * Meshy says busy periods can hold a task for twenty minutes or more.
	 */
	properties[PROP_TIMEOUT] =
		g_param_spec_uint("timeout", NULL, NULL, 0, G_MAXUINT, MS_DEFAULT_TIMEOUT,
		                  G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS |
		                  G_PARAM_EXPLICIT_NOTIFY);

	g_object_class_install_properties(object_class, N_PROPS, properties);
}

static void
ai_meshy_client_init(AiMeshyClient *self)
{
	self->base_url = g_strdup(AI_MESHY_DEFAULT_BASE_URL);
	self->timeout = MS_DEFAULT_TIMEOUT;
}

/**
 * ai_meshy_client_new:
 *
 * Creates a client with no API key.  Nothing is read from the
 * environment: call ai_meshy_client_set_api_key() before any request, or
 * every request fails with %AI_ERROR_INVALID_API_KEY.
 *
 * Returns: (transfer full): a new #AiMeshyClient
 */
AiMeshyClient *
ai_meshy_client_new(void)
{
	g_autoptr(AiMeshyClient) self = g_object_new(AI_TYPE_MESHY_CLIENT, NULL);

	return (AiMeshyClient *)g_steal_pointer(&self);
}

/**
 * ai_meshy_client_new_with_api_key:
 * @api_key: a Meshy API key (`msy_...`)
 *
 * Returns: (transfer full): a new #AiMeshyClient holding @api_key
 */
AiMeshyClient *
ai_meshy_client_new_with_api_key(const gchar *api_key)
{
	g_autoptr(AiMeshyClient) self = ai_meshy_client_new();

	ai_meshy_client_set_api_key(self, api_key);
	return (AiMeshyClient *)g_steal_pointer(&self);
}

/**
 * ai_meshy_client_set_api_key:
 * @self: an #AiMeshyClient
 * @api_key: (nullable): the API key, or %NULL to clear it
 *
 * Sets the key sent as `Authorization: Bearer <key>`.  Deliberately not a
 * property, and there is no getter: a property is readable by anything
 * holding the object.  The old key is overwritten in memory before it is
 * freed.  A key containing a line break is refused (it would start a new
 * header) and leaves the client with none.
 */
void
ai_meshy_client_set_api_key(
	AiMeshyClient *self,
	const gchar   *api_key
){
	g_return_if_fail(AI_IS_MESHY_CLIENT(self));

	ai_media_shared_wipe_free(self->api_key);
	self->api_key = NULL;

	if (api_key == NULL || api_key[0] == '\0')
	{
		return;
	}
	if (!ai_media_shared_header_value_is_valid(api_key))
	{
		g_message("ai-glib: refusing a Meshy API key containing a line break");
		return;
	}
	self->api_key = g_strdup(api_key);
}

/**
 * ai_meshy_client_has_api_key:
 * @self: an #AiMeshyClient
 *
 * Returns: whether an API key is set
 */
gboolean
ai_meshy_client_has_api_key(AiMeshyClient *self)
{
	g_return_val_if_fail(AI_IS_MESHY_CLIENT(self), FALSE);

	return self->api_key != NULL;
}

/**
 * ai_meshy_client_get_base_url:
 * @self: an #AiMeshyClient
 *
 * Returns: (transfer none): the API origin
 */
const gchar *
ai_meshy_client_get_base_url(AiMeshyClient *self)
{
	g_return_val_if_fail(AI_IS_MESHY_CLIENT(self), NULL);

	return self->base_url;
}

/**
 * ai_meshy_client_set_base_url:
 * @self: an #AiMeshyClient
 * @base_url: (nullable): the API origin, or %NULL for the default
 *
 * Points the client at another origin -- a test server, a proxy.
 */
void
ai_meshy_client_set_base_url(
	AiMeshyClient *self,
	const gchar   *base_url
){
	g_return_if_fail(AI_IS_MESHY_CLIENT(self));

	if (base_url == NULL || base_url[0] == '\0')
	{
		base_url = AI_MESHY_DEFAULT_BASE_URL;
	}
	if (g_set_str(&self->base_url, base_url))
	{
		g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_BASE_URL]);
	}
}

/**
 * ai_meshy_client_get_timeout:
 * @self: an #AiMeshyClient
 *
 * Returns: the per-request timeout in seconds, 0 for none
 */
guint
ai_meshy_client_get_timeout(AiMeshyClient *self)
{
	g_return_val_if_fail(AI_IS_MESHY_CLIENT(self), 0);

	return self->timeout;
}

/**
 * ai_meshy_client_set_timeout:
 * @self: an #AiMeshyClient
 * @seconds: the per-request timeout, 0 for none
 *
 * Sets the per-request timeout for requests started afterwards.
 */
void
ai_meshy_client_set_timeout(
	AiMeshyClient *self,
	guint          seconds
){
	g_return_if_fail(AI_IS_MESHY_CLIENT(self));

	if (self->timeout == seconds)
	{
		return;
	}
	self->timeout = seconds;

	/* The cached session carries the old timeout; the next request makes a new one. */
	g_clear_object(&self->session);
	g_clear_pointer(&self->session_context, g_main_context_unref);
	g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_TIMEOUT]);
}
