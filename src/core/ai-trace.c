/*
 * ai-trace.c - Where a turn's time went
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * A span is a name, a start, a length and a few numbers and words.  The
 * library opens and closes them from hooks it already has; a program may
 * add its own.  A finished span is one line of a local file, and when an
 * endpoint is configured also an OTLP/HTTP JSON export.
 *
 * No content, ever: a span says that a tool named Bash ran for two
 * seconds and that the turn failed with ai-error-quark:5.  It does not say
 * what was asked, answered, run or printed.  The error's message is left
 * out for the same reason: it can quote any of those.
 */

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <gio/gio.h>
#include <glib/gstdio.h>
#include <json-glib/json-glib.h>
#include <libsoup/soup.h>

#include "core/ai-cli-client.h"
#include "core/ai-client.h"
#include "core/ai-enums.h"
#include "core/ai-error.h"
#include "core/ai-http-redirect-private.h"
#include "core/ai-json-util.h"
#include "core/ai-log-sink-private.h"
#include "core/ai-provider.h"
#include "core/ai-trace-private.h"

#define TRACE_DEFAULT_MAX_BYTES (G_GINT64_CONSTANT(8) * 1024 * 1024)
#define TRACE_DEFAULT_STALL_MS  (250)

/* Spans sent in one export, and how long one may take. */
#define OTLP_BATCH   (64)
#define OTLP_TIMEOUT (10)

/* The most spans left open at once: a leak in a caller stays bounded. */
#define TRACE_MAX_OPEN (4096)

/* The longest attribute text. */
#define TRACE_MAX_TEXT (256)

typedef struct
{
	gchar   *name;
	gchar   *text;      /* NULL: a number */
	gint64   number;
} TraceAttribute;

typedef struct
{
	guint64    id;
	guint64    parent;
	guint64    trace_high;
	guint64    trace_low;
	gchar     *name;
	gint64     started;       /* wall clock, microseconds */
	gint64     began;         /* monotonic */
	gint64     length;        /* microseconds, once ended */
	GPtrArray *attributes;
	gchar     *failure;       /* NULL: it worked */
} TraceSpan;

/* A periodic source on a loop, to see when the loop was not looking. */
typedef struct
{
	guint    id;
	GSource *source;          /* owns the WatchTick */
} TraceWatch;

/* What its callback works with, freed with the source and not before. */
typedef struct
{
	AiTrace *trace;           /* strong, until the watch is ended */
	gint64   expected;
} WatchTick;

/*
 * Where finished spans go.  Shared with the log thread, which may write
 * the last ones after the AiTrace itself is gone.
 */
typedef struct
{
	gint       refs;
	gchar     *path;
	gint64     max_bytes;
	gchar     *endpoint;      /* NULL: no export */
	gchar     *service;

	/* The file thread's own. */
	gint       fd;
	gboolean   failed;

	/* The network thread's own. */
	GPtrArray *batch;         /* JsonNode, OTLP spans */
	gboolean   complained;

	gint       unsent;        /* atomic: export jobs still queued */
} TraceOutput;

struct _AiTrace
{
	GObject      parent_instance;

	gchar       *path;
	gchar       *endpoint;
	gchar       *service;
	gint64       max_bytes;
	guint        stall_ms;

	GMutex       lock;
	TraceOutput *output;      /* made with the first span */
	GHashTable  *open;        /* id -> TraceSpan */
	GHashTable  *tools;       /* tool call id -> ToolCall */
	GPtrArray   *watches;     /* TraceWatch */
	guint        next_watch;
};

/**
 * AiTrace:
 *
 * Spans for turns, requests, tools and stalls; never their content.
 */
G_DEFINE_TYPE(AiTrace, ai_trace, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_PATH,
	PROP_MAX_BYTES,
	PROP_STALL_THRESHOLD_MS,
	PROP_OTLP_ENDPOINT,
	PROP_SERVICE_NAME,
	N_PROPS
};

static GParamSpec *properties[N_PROPS];

static GMutex   default_lock;
static AiTrace *default_trace = NULL;    /* under default_lock */

/* ------------------------------------------------------------------ */
/* Spans                                                               */
/* ------------------------------------------------------------------ */

static void
trace_attribute_free(gpointer data)
{
	TraceAttribute *attribute = data;

	g_free(attribute->name);
	g_free(attribute->text);
	g_free(attribute);
}

static void
trace_span_free(gpointer data)
{
	TraceSpan *span = data;

	g_ptr_array_unref(span->attributes);
	g_free(span->name);
	g_free(span->failure);
	g_free(span);
}

static guint64
trace_random(void)
{
	guint64 value;

	do
		value = ((guint64)g_random_int() << 32) | g_random_int();
	while (value == 0);

	return value;
}

static void
trace_span_set(TraceSpan *span, const gchar *name, const gchar *text, gint64 number)
{
	TraceAttribute *attribute = NULL;
	guint i;

	for (i = 0; i < span->attributes->len; i++)
	{
		TraceAttribute *other = g_ptr_array_index(span->attributes, i);

		if (g_str_equal(other->name, name))
			attribute = other;
	}
	if (attribute == NULL)
	{
		attribute = g_new0(TraceAttribute, 1);
		attribute->name = g_strdup(name);
		g_ptr_array_add(span->attributes, attribute);
	}

	g_free(attribute->text);
	attribute->text = NULL;
	attribute->number = number;
	if (text != NULL)
	{
		g_autofree gchar *valid = g_utf8_make_valid(text, -1);

		attribute->text = g_utf8_substring(valid, 0,
			MIN(g_utf8_strlen(valid, -1), TRACE_MAX_TEXT));
	}
}

/* The line of the file. */
static gchar *
trace_span_to_line(const TraceSpan *span)
{
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autoptr(JsonNode) root = NULL;
	g_autofree gchar *json = NULL;
	gchar trace_id[33];
	gchar id[17];
	guint i;

	g_snprintf(trace_id, sizeof trace_id,
	           "%016" G_GINT64_MODIFIER "x%016" G_GINT64_MODIFIER "x",
	           span->trace_high, span->trace_low);
	g_snprintf(id, sizeof id, "%016" G_GINT64_MODIFIER "x", span->id);

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "trace");
	json_builder_add_string_value(builder, trace_id);
	json_builder_set_member_name(builder, "span");
	json_builder_add_string_value(builder, id);
	if (span->parent != 0)
	{
		g_snprintf(id, sizeof id, "%016" G_GINT64_MODIFIER "x", span->parent);
		json_builder_set_member_name(builder, "parent");
		json_builder_add_string_value(builder, id);
	}
	json_builder_set_member_name(builder, "name");
	json_builder_add_string_value(builder, span->name);
	json_builder_set_member_name(builder, "start");
	json_builder_add_int_value(builder, span->started);
	json_builder_set_member_name(builder, "dur");
	json_builder_add_int_value(builder, span->length);
	json_builder_set_member_name(builder, "pid");
	json_builder_add_int_value(builder, (gint64)getpid());
	if (span->failure != NULL)
	{
		json_builder_set_member_name(builder, "error");
		json_builder_add_string_value(builder, span->failure);
	}
	if (span->attributes->len > 0)
	{
		json_builder_set_member_name(builder, "attrs");
		json_builder_begin_object(builder);
		for (i = 0; i < span->attributes->len; i++)
		{
			TraceAttribute *attribute = g_ptr_array_index(span->attributes, i);

			json_builder_set_member_name(builder, attribute->name);
			if (attribute->text != NULL)
				json_builder_add_string_value(builder, attribute->text);
			else
				json_builder_add_int_value(builder, attribute->number);
		}
		json_builder_end_object(builder);
	}
	json_builder_end_object(builder);

	root = json_builder_get_root(builder);
	json = json_to_string(root, FALSE);

	return g_strconcat(json, "\n", NULL);
}

/* ── OTLP ─────────────────────────────────────────────────────────── */

static void
otlp_add_attribute(
	JsonBuilder *builder,
	const gchar *name,
	const gchar *text,
	gint64       number
){
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "key");
	json_builder_add_string_value(builder, name);
	json_builder_set_member_name(builder, "value");
	json_builder_begin_object(builder);
	if (text != NULL)
	{
		json_builder_set_member_name(builder, "stringValue");
		json_builder_add_string_value(builder, text);
	}
	else
	{
		gchar digits[32];

		/* 64-bit integers are strings in OTLP's JSON. */
		g_snprintf(digits, sizeof digits, "%" G_GINT64_FORMAT, number);
		json_builder_set_member_name(builder, "intValue");
		json_builder_add_string_value(builder, digits);
	}
	json_builder_end_object(builder);
	json_builder_end_object(builder);
}

static void
otlp_add_id(JsonBuilder *builder, const gchar *name, guint64 high, guint64 low)
{
	gchar text[33];

	if (high != 0)
		g_snprintf(text, sizeof text,
		           "%016" G_GINT64_MODIFIER "x%016" G_GINT64_MODIFIER "x", high, low);
	else
		g_snprintf(text, sizeof text, "%016" G_GINT64_MODIFIER "x", low);
	json_builder_set_member_name(builder, name);
	json_builder_add_string_value(builder, text);
}

static void
otlp_add_nanos(JsonBuilder *builder, const gchar *name, gint64 micros)
{
	gchar text[32];

	g_snprintf(text, sizeof text, "%" G_GINT64_FORMAT "000", micros);
	json_builder_set_member_name(builder, name);
	json_builder_add_string_value(builder, text);
}

static JsonNode *
trace_span_to_otlp(const TraceSpan *span)
{
	g_autoptr(JsonBuilder) builder = json_builder_new();
	guint i;

	json_builder_begin_object(builder);
	otlp_add_id(builder, "traceId", span->trace_high, span->trace_low);
	otlp_add_id(builder, "spanId", 0, span->id);
	if (span->parent != 0)
		otlp_add_id(builder, "parentSpanId", 0, span->parent);
	json_builder_set_member_name(builder, "name");
	json_builder_add_string_value(builder, span->name);
	json_builder_set_member_name(builder, "kind");
	/* SPAN_KIND_CLIENT for what leaves the process, else INTERNAL. */
	json_builder_add_int_value(builder, g_str_equal(span->name, "request") ? 3 : 1);
	otlp_add_nanos(builder, "startTimeUnixNano", span->started);
	otlp_add_nanos(builder, "endTimeUnixNano", span->started + span->length);
	json_builder_set_member_name(builder, "attributes");
	json_builder_begin_array(builder);
	for (i = 0; i < span->attributes->len; i++)
	{
		TraceAttribute *attribute = g_ptr_array_index(span->attributes, i);

		otlp_add_attribute(builder, attribute->name, attribute->text,
		                   attribute->number);
	}
	json_builder_end_array(builder);
	json_builder_set_member_name(builder, "status");
	json_builder_begin_object(builder);
	if (span->failure != NULL)
	{
		json_builder_set_member_name(builder, "code");
		json_builder_add_int_value(builder, 2);
		json_builder_set_member_name(builder, "message");
		json_builder_add_string_value(builder, span->failure);
	}
	json_builder_end_object(builder);
	json_builder_end_object(builder);

	return json_builder_get_root(builder);
}

static TraceOutput *
trace_output_ref(TraceOutput *output)
{
	g_atomic_int_inc(&output->refs);
	return output;
}

static void
trace_output_unref(TraceOutput *output)
{
	if (!g_atomic_int_dec_and_test(&output->refs))
		return;
	if (output->fd >= 0)
		close(output->fd);
	g_ptr_array_unref(output->batch);
	g_free(output->path);
	g_free(output->endpoint);
	g_free(output->service);
	g_free(output);
}

/* The whole export document for what has been collected. */
static gchar *
otlp_document(TraceOutput *output)
{
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autoptr(JsonNode) root = NULL;
	g_autofree gchar *version = NULL;
	guint i;

	version = g_strdup_printf("%d.%d.%d", AI_VERSION_MAJOR, AI_VERSION_MINOR,
	                          AI_VERSION_MICRO);

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "resourceSpans");
	json_builder_begin_array(builder);
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "resource");
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "attributes");
	json_builder_begin_array(builder);
	otlp_add_attribute(builder, "service.name", output->service, 0);
	json_builder_end_array(builder);
	json_builder_end_object(builder);
	json_builder_set_member_name(builder, "scopeSpans");
	json_builder_begin_array(builder);
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "scope");
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "name");
	json_builder_add_string_value(builder, "ai-glib");
	json_builder_set_member_name(builder, "version");
	json_builder_add_string_value(builder, version);
	json_builder_end_object(builder);
	json_builder_set_member_name(builder, "spans");
	json_builder_begin_array(builder);
	for (i = 0; i < output->batch->len; i++)
		json_builder_add_value(builder,
			json_node_copy(g_ptr_array_index(output->batch, i)));
	json_builder_end_array(builder);
	json_builder_end_object(builder);
	json_builder_end_array(builder);
	json_builder_end_object(builder);
	json_builder_end_array(builder);
	json_builder_end_object(builder);

	root = json_builder_get_root(builder);

	return json_to_string(root, FALSE);
}

/*
 * Sends the batch.  On the network thread, so synchronously; the session
 * is made here because libsoup's belong to the context they are made in.
 * A collector that is away costs the spans and one message.
 */
static void
otlp_send(TraceOutput *output)
{
	g_autoptr(GMainContext) context = NULL;
	g_autoptr(SoupSession) session = NULL;
	g_autoptr(SoupMessage) message = NULL;
	g_autoptr(GBytes) body = NULL;
	g_autoptr(GBytes) answer = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *uri = NULL;
	gchar *document;
	guint status = 0;

	if (output->batch->len == 0)
		return;

	document = otlp_document(output);
	g_ptr_array_set_size(output->batch, 0);
	body = g_bytes_new_take(document, strlen(document));
	uri = g_strconcat(output->endpoint,
	                  g_str_has_suffix(output->endpoint, "/") ? "" : "/",
	                  "v1/traces", NULL);

	context = g_main_context_new();
	g_main_context_push_thread_default(context);
	session = ai_http_session_new();
	g_object_set(session, "timeout", OTLP_TIMEOUT, NULL);
	message = ai_http_message_new("POST", uri, AI_HTTP_NO_CREDENTIALS);
	if (message != NULL)
	{
		soup_message_set_request_body_from_bytes(message, "application/json", body);
		answer = soup_session_send_and_read(session, message, NULL, &error);
		status = soup_message_get_status(message);
	}
	if ((answer == NULL || !SOUP_STATUS_IS_SUCCESSFUL(status)) && !output->complained)
	{
		output->complained = TRUE;
		g_message("ai-trace: cannot export to %s: %s", output->endpoint,
		          error != NULL ? error->message
		          : message == NULL ? "not a URL" : "the collector refused it");
	}
	g_clear_object(&message);
	g_clear_object(&session);
	g_main_context_pop_thread_default(context);
}

typedef struct
{
	TraceOutput *output;
	TraceSpan   *span;
} TraceJob;

static void
trace_job_free(gpointer data)
{
	TraceJob *job = data;

	g_clear_pointer(&job->span, trace_span_free);
	trace_output_unref(job->output);
	g_free(job);
}

static void
trace_run_export(gpointer data)
{
	TraceJob *job = data;

	g_ptr_array_add(job->output->batch, trace_span_to_otlp(job->span));

	/* Nothing more is waiting, or enough has gathered. */
	if (g_atomic_int_dec_and_test(&job->output->unsent) ||
	    job->output->batch->len >= OTLP_BATCH)
		otlp_send(job->output);
	trace_job_free(job);
}

/* ── The file ─────────────────────────────────────────────────────── */

/*
 * Opens the file this process is to append to.  Several processes write
 * one file: each line is a single write() at its end, and turning the
 * file over is done under a lock by whoever finds it full.
 */
static gboolean
trace_output_open(TraceOutput *output)
{
	struct stat ours;
	struct stat there;

	if (output->failed)
		return FALSE;

	/* Somebody else turned the file over: ours is the old one now. */
	if (output->fd >= 0 &&
	    (fstat(output->fd, &ours) != 0 || stat(output->path, &there) != 0 ||
	     ours.st_ino != there.st_ino || ours.st_dev != there.st_dev))
	{
		close(output->fd);
		output->fd = -1;
	}

	if (output->fd < 0)
	{
		g_autofree gchar *directory = g_path_get_dirname(output->path);

		g_mkdir_with_parents(directory, 0700);
		output->fd = open(output->path,
		                  O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW | O_CLOEXEC |
		                  O_NONBLOCK, 0600);
		if (output->fd < 0 || fstat(output->fd, &ours) != 0 ||
		    !S_ISREG(ours.st_mode))
		{
			g_message("ai-trace: cannot write %s: %s", output->path,
			          output->fd < 0 ? g_strerror(errno) : "not a regular file");
			if (output->fd >= 0)
				close(output->fd);
			output->fd = -1;
			output->failed = TRUE;
			return FALSE;
		}
	}

	return TRUE;
}

/*
 * The ring: PATH holds the newest half and PATH.1 the half before it, so
 * the two together never exceed max-bytes by more than a line.
 */
static void
trace_output_write(TraceOutput *output, const gchar *line)
{
	struct stat info;
	gsize length = strlen(line);

	if (!trace_output_open(output))
		return;

	flock(output->fd, LOCK_EX);
	if (fstat(output->fd, &info) == 0 && info.st_size > 0 &&
	    info.st_size + (gint64)length > output->max_bytes / 2)
	{
		g_autofree gchar *older = g_strconcat(output->path, ".1", NULL);
		struct stat there;

		/* Only the file that is still PATH: not one turned over already. */
		if (stat(output->path, &there) == 0 && there.st_ino == info.st_ino &&
		    there.st_dev == info.st_dev)
			g_rename(output->path, older);
		flock(output->fd, LOCK_UN);
		close(output->fd);
		output->fd = -1;
		if (!trace_output_open(output))
			return;
		flock(output->fd, LOCK_EX);
	}
	if (write(output->fd, line, length) != (gssize)length)
		g_debug("ai-trace: short write to %s", output->path);
	flock(output->fd, LOCK_UN);
}

static void
trace_run_write(gpointer data)
{
	TraceJob *job = data;
	g_autofree gchar *line = trace_span_to_line(job->span);

	trace_output_write(job->output, line);

	if (job->output->endpoint != NULL)
	{
		g_atomic_int_inc(&job->output->unsent);
		if (!ai_log_sink_push(ai_log_sink_get(AI_LOG_SINK_NETWORK),
		                      trace_run_export, job, NULL, 1024))
		{
			g_atomic_int_add(&job->output->unsent, -1);
			trace_job_free(job);
		}
		return;
	}
	trace_job_free(job);
}

/* ------------------------------------------------------------------ */
/* AiTrace                                                             */
/* ------------------------------------------------------------------ */

/* A tool call that has started; whoever ran it reports on another object. */
typedef struct
{
	guint64  span;
	gpointer source;     /* identity only, never dereferenced */
} ToolCall;

static void
trace_watch_free(gpointer data)
{
	TraceWatch *watch = data;

	g_source_destroy(watch->source);
	g_source_unref(watch->source);
	g_free(watch);
}

static void
ai_trace_finalize(GObject *object)
{
	AiTrace *self = AI_TRACE(object);

	g_ptr_array_unref(self->watches);
	g_hash_table_unref(self->open);
	g_hash_table_unref(self->tools);
	g_clear_pointer(&self->output, trace_output_unref);
	g_free(self->path);
	g_free(self->endpoint);
	g_free(self->service);
	g_mutex_clear(&self->lock);

	G_OBJECT_CLASS(ai_trace_parent_class)->finalize(object);
}

static void
ai_trace_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	AiTrace *self = AI_TRACE(object);

	switch (prop_id)
	{
	case PROP_PATH:
		g_value_set_string(value, self->path);
		break;
	case PROP_MAX_BYTES:
		g_value_set_int64(value, self->max_bytes);
		break;
	case PROP_STALL_THRESHOLD_MS:
		g_value_set_uint(value, self->stall_ms);
		break;
	case PROP_OTLP_ENDPOINT:
		g_value_set_string(value, self->endpoint);
		break;
	case PROP_SERVICE_NAME:
		g_value_set_string(value, self->service);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
ai_trace_set_property(
	GObject      *object,
	guint         prop_id,
	const GValue *value,
	GParamSpec   *pspec
){
	AiTrace *self = AI_TRACE(object);

	switch (prop_id)
	{
	case PROP_PATH:
		self->path = g_value_dup_string(value);
		break;
	case PROP_MAX_BYTES:
		self->max_bytes = g_value_get_int64(value);
		break;
	case PROP_STALL_THRESHOLD_MS:
		self->stall_ms = g_value_get_uint(value);
		break;
	case PROP_OTLP_ENDPOINT:
		self->endpoint = g_value_dup_string(value);
		if (self->endpoint != NULL && self->endpoint[0] == '\0')
			g_clear_pointer(&self->endpoint, g_free);
		break;
	case PROP_SERVICE_NAME:
		self->service = g_value_dup_string(value);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
ai_trace_class_init(AiTraceClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);
	GParamFlags fixed = G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY |
	                    G_PARAM_STATIC_STRINGS;

	object_class->finalize = ai_trace_finalize;
	object_class->get_property = ai_trace_get_property;
	object_class->set_property = ai_trace_set_property;

	/**
	 * AiTrace:path:
	 *
	 * The file finished spans are appended to.
	 *
	 * Since: 0.32.0
	 */
	properties[PROP_PATH] =
		g_param_spec_string("path", "Path", "The file of spans", NULL, fixed);
	/**
	 * AiTrace:max-bytes:
	 *
	 * The most the file and the one before it hold together.
	 *
	 * Since: 0.32.0
	 */
	properties[PROP_MAX_BYTES] =
		g_param_spec_int64("max-bytes", "Max bytes",
		                   "The most the two files hold together",
		                   1024, G_MAXINT64, TRACE_DEFAULT_MAX_BYTES, fixed);
	/**
	 * AiTrace:stall-threshold-ms:
	 *
	 * How long a watched main loop may go without running before that is a
	 * span of its own; 0 never watches.
	 *
	 * Since: 0.32.0
	 */
	properties[PROP_STALL_THRESHOLD_MS] =
		g_param_spec_uint("stall-threshold-ms", "Stall threshold",
		                  "How long a loop may go without running",
		                  0, G_MAXINT, TRACE_DEFAULT_STALL_MS, fixed);
	/**
	 * AiTrace:otlp-endpoint:
	 *
	 * The base URL of an OTLP/HTTP collector, such as
	 * `http://127.0.0.1:4318`.  `/v1/traces` is added.  %NULL, the default,
	 * exports nothing.
	 *
	 * Since: 0.32.0
	 */
	properties[PROP_OTLP_ENDPOINT] =
		g_param_spec_string("otlp-endpoint", "OTLP endpoint",
		                    "The collector to export to", NULL, fixed);
	/**
	 * AiTrace:service-name:
	 *
	 * The `service.name` an export carries.
	 *
	 * Since: 0.32.0
	 */
	properties[PROP_SERVICE_NAME] =
		g_param_spec_string("service-name", "Service name",
		                    "The service.name of an export", "ai-glib", fixed);

	g_object_class_install_properties(object_class, N_PROPS, properties);
}

static void
ai_trace_init(AiTrace *self)
{
	g_mutex_init(&self->lock);
	self->open = g_hash_table_new_full(g_int64_hash, g_int64_equal, NULL,
	                                   trace_span_free);
	self->tools = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	self->watches = g_ptr_array_new_with_free_func(trace_watch_free);
}

/**
 * ai_trace_new:
 * @path: the file to append finished spans to
 *
 * Creates a trace.  The library reports to it once it is the default; see
 * ai_trace_set_default().
 *
 * Returns: (transfer full): a new #AiTrace
 *
 * Since: 0.32.0
 */
AiTrace *
ai_trace_new(const gchar *path)
{
	g_return_val_if_fail(path != NULL, NULL);

	return g_object_new(AI_TYPE_TRACE, "path", path, NULL);
}

/**
 * ai_trace_default_path:
 *
 * Gets where AI_GLIB_TRACE=1 writes and `ai trace show` looks:
 * `ai-glib/trace/trace.jsonl` under the user's state directory.
 *
 * Returns: (transfer full): the path
 *
 * Since: 0.32.0
 */
gchar *
ai_trace_default_path(void)
{
	return g_build_filename(g_get_user_state_dir(), "ai-glib", "trace",
	                        "trace.jsonl", NULL);
}

gboolean
ai_trace_init_from_environment(void)
{
	const gchar *where = g_getenv("AI_GLIB_TRACE");
	const gchar *endpoint = g_getenv("AI_GLIB_OTLP_ENDPOINT");
	g_autofree gchar *path = NULL;

	if (where == NULL || where[0] == '\0' || g_str_equal(where, "0"))
		return FALSE;

	path = g_str_equal(where, "1") ? ai_trace_default_path() : g_strdup(where);
	g_mutex_lock(&default_lock);
	if (default_trace == NULL)
		default_trace = g_object_new(AI_TYPE_TRACE, "path", path,
		                             "otlp-endpoint", endpoint, NULL);
	g_mutex_unlock(&default_lock);

	return TRUE;
}

/**
 * ai_trace_get_default:
 *
 * Gets the trace the library reports to.  It is %NULL unless the program
 * set one or AI_GLIB_TRACE is set.
 *
 * Returns: (transfer none) (nullable): the default trace
 *
 * Since: 0.32.0
 */
AiTrace *
ai_trace_get_default(void)
{
	AiTrace *trace;

	ai_wire_state_decide();
	g_mutex_lock(&default_lock);
	trace = default_trace;
	g_mutex_unlock(&default_lock);

	return trace;
}

/**
 * ai_trace_set_default:
 * @self: (nullable): the trace, or %NULL to turn tracing off
 *
 * Sets the trace the library reports to.  Call it on the main thread, and
 * not in the middle of a turn: a span open in the old trace is lost.
 *
 * Since: 0.32.0
 */
void
ai_trace_set_default(AiTrace *self)
{
	AiTrace *old;

	g_return_if_fail(self == NULL || AI_IS_TRACE(self));

	ai_wire_state_decide();
	g_mutex_lock(&default_lock);
	old = default_trace;
	default_trace = self != NULL ? g_object_ref(self) : NULL;
	g_mutex_unlock(&default_lock);
	ai_wire_state_set(AI_WIRE_TRACING, self != NULL);
	g_clear_object(&old);
}

/* The default, held; NULL when tracing is off. */
static AiTrace *
trace_current(void)
{
	AiTrace *trace;

	if (G_LIKELY((ai_wire_state() & AI_WIRE_TRACING) == 0))
		return NULL;

	g_mutex_lock(&default_lock);
	trace = default_trace != NULL ? g_object_ref(default_trace) : NULL;
	g_mutex_unlock(&default_lock);

	return trace;
}

/**
 * ai_trace_get_path:
 * @self: an #AiTrace
 *
 * Returns: (transfer none): the file of spans
 *
 * Since: 0.32.0
 */
const gchar *
ai_trace_get_path(AiTrace *self)
{
	g_return_val_if_fail(AI_IS_TRACE(self), NULL);

	return self->path;
}

/* Opens a span that began at @began (monotonic). */
static guint64
trace_begin_at(AiTrace *self, const gchar *name, guint64 parent, gint64 began)
{
	TraceSpan *span = g_new0(TraceSpan, 1);
	TraceSpan *above;
	gint64 now = g_get_monotonic_time();
	guint64 id;

	span->id = trace_random();
	span->name = g_strdup(name);
	span->began = began > 0 ? began : now;
	span->started = g_get_real_time() - (now - span->began);
	span->attributes = g_ptr_array_new_with_free_func(trace_attribute_free);

	g_mutex_lock(&self->lock);
	above = parent != 0 ? g_hash_table_lookup(self->open, &parent) : NULL;
	if (above != NULL)
	{
		span->parent = parent;
		span->trace_high = above->trace_high;
		span->trace_low = above->trace_low;
	}
	else
	{
		span->trace_high = trace_random();
		span->trace_low = trace_random();
	}
	id = span->id;
	if (g_hash_table_size(self->open) >= TRACE_MAX_OPEN)
	{
		trace_span_free(span);
		id = 0;
	}
	else
		g_hash_table_replace(self->open, &span->id, span);
	g_mutex_unlock(&self->lock);

	return id;
}

/**
 * ai_trace_begin:
 * @self: an #AiTrace
 * @name: what is starting; a word, not a sentence, and never content
 * @parent: the span it is part of, or 0
 *
 * Opens a span.
 *
 * Returns: its number, for the other calls
 *
 * Since: 0.32.0
 */
guint64
ai_trace_begin(AiTrace *self, const gchar *name, guint64 parent)
{
	g_return_val_if_fail(AI_IS_TRACE(self), 0);
	g_return_val_if_fail(name != NULL, 0);

	return trace_begin_at(self, name, parent, 0);
}

static void
trace_set(AiTrace *self, guint64 id, const gchar *name, const gchar *text, gint64 number)
{
	TraceSpan *span;

	if (id == 0)
		return;
	g_mutex_lock(&self->lock);
	span = g_hash_table_lookup(self->open, &id);
	if (span != NULL)
		trace_span_set(span, name, text, number);
	g_mutex_unlock(&self->lock);
}

/**
 * ai_trace_set_text:
 * @self: an #AiTrace
 * @span: a span that is open
 * @name: the attribute
 * @value: (nullable): its value, cut at 256 characters; %NULL does nothing
 *
 * Says something about a span: a model, a tool's name.  Not what was asked
 * or answered; spans leave the machine when an export is configured.
 *
 * Since: 0.32.0
 */
void
ai_trace_set_text(
	AiTrace     *self,
	guint64      span,
	const gchar *name,
	const gchar *value
){
	g_return_if_fail(AI_IS_TRACE(self));
	g_return_if_fail(name != NULL);

	if (value != NULL)
		trace_set(self, span, name, value, 0);
}

/**
 * ai_trace_set_number:
 * @self: an #AiTrace
 * @span: a span that is open
 * @name: the attribute
 * @value: its value
 *
 * Says a number about a span.
 *
 * Since: 0.32.0
 */
void
ai_trace_set_number(
	AiTrace     *self,
	guint64      span,
	const gchar *name,
	gint64       value
){
	g_return_if_fail(AI_IS_TRACE(self));
	g_return_if_fail(name != NULL);

	trace_set(self, span, name, NULL, value);
}

/**
 * ai_trace_end:
 * @self: an #AiTrace
 * @span: the span, or 0 to do nothing
 * @failure: (nullable): a short name for how it failed, or %NULL
 *
 * Closes a span and queues it for the file.  A span closed twice was
 * closed the first time.
 *
 * Since: 0.32.0
 */
void
ai_trace_end(AiTrace *self, guint64 span, const gchar *failure)
{
	TraceSpan *ended;
	TraceOutput *output;
	TraceJob *job;

	g_return_if_fail(AI_IS_TRACE(self));

	if (span == 0)
		return;

	g_mutex_lock(&self->lock);
	ended = g_hash_table_lookup(self->open, &span);
	if (ended == NULL)
	{
		g_mutex_unlock(&self->lock);
		return;
	}
	g_hash_table_steal(self->open, &span);
	if (self->output == NULL)
	{
		self->output = g_new0(TraceOutput, 1);
		self->output->refs = 1;
		self->output->fd = -1;
		self->output->path = g_strdup(self->path);
		self->output->max_bytes = self->max_bytes;
		self->output->endpoint = g_strdup(self->endpoint);
		self->output->service = g_strdup(self->service);
		self->output->batch =
			g_ptr_array_new_with_free_func((GDestroyNotify)json_node_unref);
	}
	output = trace_output_ref(self->output);
	g_mutex_unlock(&self->lock);

	ended->length = g_get_monotonic_time() - ended->began;
	ended->failure = g_strdup(failure);

	job = g_new0(TraceJob, 1);
	job->output = output;
	job->span = ended;
	ai_log_sink_push(ai_log_sink_get(AI_LOG_SINK_FILE), trace_run_write, job,
	                 trace_job_free, 1024);
}

/**
 * ai_trace_flush:
 * @self: an #AiTrace
 * @timeout_ms: how long to wait
 *
 * Waits until the spans closed so far are in the file and exported.
 * Blocks: for a program about to exit, never for a main loop.
 *
 * Returns: %FALSE if it was not done in time
 *
 * Since: 0.32.0
 */
gboolean
ai_trace_flush(AiTrace *self, guint timeout_ms)
{
	gint64 until = g_get_monotonic_time() + (gint64)timeout_ms * 1000;

	g_return_val_if_fail(AI_IS_TRACE(self), FALSE);

	if (!ai_log_sink_flush(ai_log_sink_get(AI_LOG_SINK_FILE), timeout_ms))
		return FALSE;

	return ai_log_sink_flush(ai_log_sink_get(AI_LOG_SINK_NETWORK),
	                         (guint)MAX(0, (until - g_get_monotonic_time()) / 1000));
}

/* ── Stalls ───────────────────────────────────────────────────────── */

/*
 * Runs several times per threshold.  A loop that kept something else
 * running meanwhile calls this late, and how late is the stall.
 */
static gboolean
on_trace_tick(gpointer user_data)
{
	WatchTick *watch = user_data;
	AiTrace *self = watch->trace;
	gint64 now = g_get_monotonic_time();
	gint64 late = now - watch->expected;

	if (late >= (gint64)self->stall_ms * 1000)
	{
		guint64 span = trace_begin_at(self, "stall", 0, watch->expected);

		ai_trace_end(self, span, NULL);
	}
	watch->expected = now + (gint64)MAX(self->stall_ms / 4, 1) * 1000;

	return G_SOURCE_CONTINUE;
}

static void
watch_tick_free(gpointer data)
{
	WatchTick *tick = data;

	g_object_unref(tick->trace);
	g_free(tick);
}

/**
 * ai_trace_watch_loop:
 * @self: an #AiTrace
 * @context: (nullable): the loop's context, or %NULL for the default one
 *
 * Reports as a `stall` span every time @context goes longer than
 * #AiTrace:stall-threshold-ms without dispatching.  It costs a wake-up
 * every quarter of that, so it is for a frontend's own loop while tracing
 * is on.  During a turn the library watches the loop the turn runs on
 * without being asked.  @self lives until the watch is ended.
 *
 * Returns: a number for ai_trace_unwatch_loop(), or 0 when the threshold
 *   is 0
 *
 * Since: 0.32.0
 */
guint
ai_trace_watch_loop(AiTrace *self, GMainContext *context)
{
	TraceWatch *watch;
	WatchTick *tick;
	GSource *source;
	guint interval;
	guint id;

	g_return_val_if_fail(AI_IS_TRACE(self), 0);

	if (self->stall_ms == 0)
		return 0;

	interval = MAX(self->stall_ms / 4, 1);
	watch = g_new0(TraceWatch, 1);
	tick = g_new0(WatchTick, 1);
	tick->trace = g_object_ref(self);
	tick->expected = g_get_monotonic_time() + (gint64)interval * 1000;
	source = g_timeout_source_new(interval);
	g_source_set_static_name(source, "ai-trace stall watch");
	g_source_set_callback(source, on_trace_tick, tick, watch_tick_free);
	watch->source = source;

	g_mutex_lock(&self->lock);
	id = ++self->next_watch;
	watch->id = id;
	g_ptr_array_add(self->watches, watch);
	g_mutex_unlock(&self->lock);

	/* Last: from here the other loop may already be running it. */
	g_source_attach(source, context);

	return id;
}

/**
 * ai_trace_unwatch_loop:
 * @self: an #AiTrace
 * @watch: what ai_trace_watch_loop() returned; 0 does nothing
 *
 * Stops watching.
 *
 * Since: 0.32.0
 */
void
ai_trace_unwatch_loop(AiTrace *self, guint watch)
{
	TraceWatch *found = NULL;
	guint i;

	g_return_if_fail(AI_IS_TRACE(self));

	g_mutex_lock(&self->lock);
	for (i = 0; watch != 0 && i < self->watches->len && found == NULL; i++)
	{
		TraceWatch *other = g_ptr_array_index(self->watches, i);

		if (other->id == watch)
			found = g_ptr_array_steal_index_fast(self->watches, i);
	}
	g_mutex_unlock(&self->lock);

	if (found != NULL)
		trace_watch_free(found);
}

/* ------------------------------------------------------------------ */
/* What the library reports                                            */
/* ------------------------------------------------------------------ */

/*
 * What is open for one object: a conversation's turn, a client's request,
 * a process.  Hung on the object, so one that is dropped mid-way closes
 * its span as abandoned rather than leaving it open for ever.
 */
typedef struct
{
	AiTrace *trace;
	guint64  span;
	guint64  first;        /* waiting for the first token; 0: seen */
	guint    watch;
	gboolean http;
} TraceState;

static GQuark
trace_state_quark(void)
{
	return g_quark_from_static_string("ai-trace-state");
}

/* The turn a provider or an executor is working for. */
static GQuark
trace_turn_quark(void)
{
	return g_quark_from_static_string("ai-trace-turn");
}

static void
trace_state_close(TraceState *state, const gchar *failure)
{
	ai_trace_end(state->trace, state->first, failure != NULL ? failure : "none");
	state->first = 0;
	ai_trace_end(state->trace, state->span, failure);
	state->span = 0;
	ai_trace_unwatch_loop(state->trace, state->watch);
	state->watch = 0;
}

static void
trace_state_free(gpointer data)
{
	TraceState *state = data;

	trace_state_close(state, "abandoned");
	g_object_unref(state->trace);
	g_free(state);
}

static TraceState *
trace_state_of(gpointer object)
{
	return object != NULL
		? g_object_get_qdata(G_OBJECT(object), trace_state_quark()) : NULL;
}

/* Opens @name for @object.  Takes @trace. */
static TraceState *
trace_state_new(
	GObject     *object,
	AiTrace     *trace,
	const gchar *name,
	guint64      parent,
	gint64       began
){
	TraceState *state = g_new0(TraceState, 1);

	state->trace = trace;
	state->span = trace_begin_at(trace, name, parent, began);
	g_object_set_qdata_full(object, trace_state_quark(), state, trace_state_free);

	return state;
}

/* Attributes are read here, on the loop, while the client is at hand. */
static void
trace_describe_client(AiTrace *trace, guint64 span, GObject *client)
{
	if (AI_IS_PROVIDER(client))
		ai_trace_set_text(trace, span, "provider", ai_provider_type_to_string(
			ai_provider_get_provider_type(AI_PROVIDER(client))));
	if (AI_IS_CLI_CLIENT(client))
		ai_trace_set_text(trace, span, "model",
		                  ai_cli_client_get_model(AI_CLI_CLIENT(client)));
	else if (AI_IS_CLIENT(client))
		ai_trace_set_text(trace, span, "model",
		                  ai_client_get_model(AI_CLIENT(client)));
}

/*
 * The client an exchange is for.  Weak: a CLI kept running between turns
 * belongs to its client, and a reference back would keep both for ever.
 */
static void
trace_client_ref_free(gpointer data)
{
	g_weak_ref_clear(data);
	g_free(data);
}

static void
trace_set_client(gpointer subject, GObject *client)
{
	GWeakRef *ref = g_new0(GWeakRef, 1);

	g_weak_ref_init(ref, client);
	g_object_set_data_full(G_OBJECT(subject), "ai-trace-client", ref,
	                       trace_client_ref_free);
}

static GObject *
trace_dup_client(gpointer subject)
{
	GWeakRef *ref = g_object_get_data(G_OBJECT(subject), "ai-trace-client");

	return ref != NULL ? g_weak_ref_get(ref) : NULL;
}

static guint64
trace_turn_of(GObject *object)
{
	guint64 *turn = g_object_get_qdata(object, trace_turn_quark());

	return turn != NULL ? *turn : 0;
}

static void
trace_set_turn(GObject *object, guint64 turn)
{
	guint64 *slot;

	if (object == NULL)
		return;
	if (turn == 0)
	{
		g_object_set_qdata(object, trace_turn_quark(), NULL);
		return;
	}
	slot = g_new(guint64, 1);
	*slot = turn;
	g_object_set_qdata_full(object, trace_turn_quark(), slot, g_free);
}

void
ai_trace_note_turn_started(
	GObject *conversation,
	GObject *provider,
	GObject *executor
){
	AiTrace *trace = trace_current();
	TraceState *state;

	if (G_LIKELY(trace == NULL))
		return;

	state = trace_state_new(conversation, trace, "turn", 0, 0);
	if (provider != NULL)
		trace_describe_client(trace, state->span, provider);
	state->watch = ai_trace_watch_loop(trace, g_main_context_get_thread_default());
	trace_set_turn(provider, state->span);
	trace_set_turn(executor, state->span);
}

static gchar *
trace_failure(const GError *error)
{
	return error != NULL
		? g_strdup_printf("%s:%d", g_quark_to_string(error->domain), error->code)
		: NULL;
}

/*
 * Closes the calls nobody reported on: @source's own when it is given,
 * else those that belong to the turn @turn, which is ending.
 */
static void
trace_close_tools(AiTrace *trace, GObject *source, guint64 turn)
{
	g_autoptr(GPtrArray) spans = g_ptr_array_new_with_free_func(g_free);
	GHashTableIter iter;
	gpointer value;
	guint i;

	g_mutex_lock(&trace->lock);
	g_hash_table_iter_init(&iter, trace->tools);
	while (g_hash_table_iter_next(&iter, NULL, &value))
	{
		ToolCall *call = value;
		TraceSpan *open = g_hash_table_lookup(trace->open, &call->span);

		if (source != NULL ? call->source != source
		                   : open != NULL && open->parent != turn)
			continue;
		g_ptr_array_add(spans, g_memdup2(&call->span, sizeof call->span));
		g_hash_table_iter_remove(&iter);
	}
	g_mutex_unlock(&trace->lock);

	for (i = 0; i < spans->len; i++)
		ai_trace_end(trace, *(guint64 *)g_ptr_array_index(spans, i), "unfinished");
}

void
ai_trace_note_turn_ended(GObject *conversation, const GError *error)
{
	TraceState *state;
	g_autofree gchar *failure = NULL;

	if (G_LIKELY((ai_wire_state() & AI_WIRE_TRACING) == 0))
		return;
	state = trace_state_of(conversation);
	if (state == NULL)
		return;

	failure = trace_failure(error);
	trace_close_tools(state->trace, NULL, state->span);
	trace_state_close(state, failure);
	g_object_set_qdata(conversation, trace_state_quark(), NULL);
}

/* The request a client has open, begun now if its CLI was kept running. */
static TraceState *
trace_request_open(AiTrace *trace, GObject *client, gint64 began)
{
	TraceState *state = trace_state_of(client);
	guint64 turn;

	if (state != NULL)
		return state;

	turn = trace_turn_of(client);
	state = trace_state_new(client, g_object_ref(trace), "request", turn, began);
	trace_describe_client(trace, state->span, client);
	state->first = trace_begin_at(trace, "first token", state->span, began);
	if (turn == 0)
		state->watch = ai_trace_watch_loop(trace,
		                                   g_main_context_get_thread_default());

	return state;
}

static void
trace_note_first(TraceState *state)
{
	if (state == NULL || state->first == 0)
		return;
	ai_trace_end(state->trace, state->first, NULL);
	state->first = 0;
}

static void
trace_note_tool(AiTrace *trace, GObject *source, AiEvent *event, TraceState *state)
{
	AiToolUse *tool = ai_event_get_tool_use(event);
	const gchar *id = ai_event_get_tool_use_id(event);
	gboolean started = ai_event_get_kind(event) == AI_EVENT_TOOL_STARTED;
	ToolCall *call;
	guint64 span;

	if (id == NULL || id[0] == '\0')
		return;

	g_mutex_lock(&trace->lock);
	call = g_hash_table_lookup(trace->tools, id);
	span = call != NULL ? call->span : 0;
	/*
	 * The model names a call and somebody else may run it: from then on
	 * the time is the tool's, not that of the arguments still arriving.
	 */
	if (started && call != NULL && call->source != source)
	{
		TraceSpan *open = g_hash_table_lookup(trace->open, &span);

		call->source = source;
		if (open != NULL)
		{
			gint64 now = g_get_monotonic_time();

			open->started += now - open->began;
			open->began = now;
		}
	}
	g_mutex_unlock(&trace->lock);

	if (started && span == 0)
	{
		guint64 parent = trace_turn_of(source);

		if (parent == 0 && state != NULL)
			parent = state->span;
		span = trace_begin_at(trace, "tool", parent, 0);
		ai_trace_set_text(trace, span, "tool",
		                  tool != NULL ? ai_tool_use_get_name(tool) : NULL);
		call = g_new0(ToolCall, 1);
		call->span = span;
		call->source = source;
		g_mutex_lock(&trace->lock);
		g_hash_table_replace(trace->tools, g_strdup(id), call);
		g_mutex_unlock(&trace->lock);
	}
	else if (!started && span != 0)
	{
		AiToolResult *result = ai_event_get_tool_result(event);

		g_mutex_lock(&trace->lock);
		g_hash_table_remove(trace->tools, id);
		g_mutex_unlock(&trace->lock);
		ai_trace_end(trace, span,
		             result != NULL && ai_tool_result_get_is_error(result)
		             ? "tool-error" : NULL);
	}
}

void
ai_trace_note_event(GObject *source, AiEvent *event)
{
	AiTrace *trace = trace_current();
	g_autoptr(AiTrace) hold = trace;
	TraceState *state;
	AiUsage *usage;

	if (G_LIKELY(trace == NULL))
		return;

	state = trace_state_of(source);

	switch (ai_event_get_kind(event))
	{
	case AI_EVENT_STREAM_START:
		if (AI_IS_PROVIDER(source))
			trace_request_open(trace, source, 0);
		break;
	case AI_EVENT_TEXT_DELTA:
	case AI_EVENT_THINKING_DELTA:
	case AI_EVENT_TOOL_INPUT_DELTA:
		trace_note_first(state);
		break;
	case AI_EVENT_TOOL_STARTED:
	case AI_EVENT_TOOL_FINISHED:
		trace_note_first(state);
		trace_note_tool(trace, source, event, state);
		break;
	case AI_EVENT_USAGE:
		usage = ai_event_get_usage(event);
		if (state != NULL && usage != NULL)
		{
			ai_trace_set_number(trace, state->span, "input_tokens",
			                    ai_usage_get_input_tokens(usage));
			ai_trace_set_number(trace, state->span, "output_tokens",
			                    ai_usage_get_output_tokens(usage));
		}
		break;
	case AI_EVENT_ERROR:
	case AI_EVENT_STREAM_END:
		if (state != NULL)
		{
			g_autofree gchar *failure = trace_failure(ai_event_get_error(event));

			trace_state_close(state, failure);
			g_object_set_qdata(source, trace_state_quark(), NULL);
			/* In a turn somebody else may yet run what was asked for. */
			if (trace_turn_of(source) == 0)
				trace_close_tools(trace, source, 0);
		}
		break;
	default:
		break;
	}
}

guint64
ai_trace_note_approval_asked(GObject *executor, const gchar *tool)
{
	g_autoptr(AiTrace) trace = trace_current();
	guint64 span;

	if (G_LIKELY(trace == NULL))
		return 0;

	span = trace_begin_at(trace, "approval", trace_turn_of(executor), 0);
	ai_trace_set_text(trace, span, "tool", tool);

	return span;
}

void
ai_trace_note_approval_answered(guint64 span, const gchar *answer)
{
	g_autoptr(AiTrace) trace = span != 0 ? trace_current() : NULL;

	if (G_LIKELY(trace == NULL))
		return;
	ai_trace_set_text(trace, span, "answer", answer);
	ai_trace_end(trace, span, NULL);
}

void
ai_trace_note_spawned(
	GObject     *client,
	GSubprocess *process,
	const gchar *program,
	gint64       began
){
	AiTrace *trace = trace_current();
	g_autoptr(AiTrace) hold = trace;
	TraceState *request;
	TraceState *running;
	guint64 span;

	if (trace == NULL)
		return;

	/* A request left over from a run that said nothing at its end. */
	if (trace_state_of(client) != NULL)
		g_object_set_qdata(client, trace_state_quark(), NULL);
	request = trace_request_open(trace, client, began);

	span = trace_begin_at(trace, "spawn", request->span, began);
	ai_trace_set_text(trace, span, "program", program);
	ai_trace_end(trace, span, process == NULL ? "spawn-failed" : NULL);
	if (process == NULL)
	{
		g_object_set_qdata(client, trace_state_quark(), NULL);
		return;
	}

	running = trace_state_new(G_OBJECT(process), g_object_ref(trace), "process",
	                          request->span, 0);
	ai_trace_set_text(trace, running->span, "program", program);
	/* Whose request ends with this process, if nothing else ends it. */
	trace_set_client(process, client);
}

void
ai_trace_note_reused(GObject *client)
{
	g_autoptr(AiTrace) trace = trace_current();

	if (trace == NULL)
		return;
	if (trace_state_of(client) != NULL)
		g_object_set_qdata(client, trace_state_quark(), NULL);
	trace_request_open(trace, client, g_get_monotonic_time());
}

void
ai_trace_note_stream_over(GObject *client, const GError *error)
{
	TraceState *state = trace_state_of(client);
	g_autofree gchar *failure = trace_failure(error);
	g_autoptr(AiTrace) trace = NULL;

	/* An answer's own STREAM_END was here first. */
	if (state == NULL || state->http)
		return;
	trace = g_object_ref(state->trace);
	trace_state_close(state, failure);
	g_object_set_qdata(client, trace_state_quark(), NULL);
	if (trace_turn_of(client) == 0)
		trace_close_tools(trace, client, 0);
}

void
ai_trace_note_exited(GSubprocess *process, gboolean collected)
{
	TraceState *running = trace_state_of(process);
	g_autoptr(GObject) client = trace_dup_client(process);
	g_autofree gchar *failure = NULL;

	if (running == NULL)
		return;

	if (g_subprocess_get_if_signaled(process))
		failure = g_strdup_printf("signal:%d", g_subprocess_get_term_sig(process));
	else if (g_subprocess_get_if_exited(process))
	{
		gint status = g_subprocess_get_exit_status(process);

		ai_trace_set_number(running->trace, running->span, "status", status);
		if (status != 0)
			failure = g_strdup_printf("exit:%d", status);
	}
	trace_state_close(running, failure);
	g_object_set_qdata(G_OBJECT(process), trace_state_quark(), NULL);

	/*
	 * A run that is not streamed publishes no events to end it.  One that
	 * is may have lines left to read, and ends when they have been.
	 */
	if (client != NULL && collected)
	{
		TraceState *request = trace_state_of(client);

		if (request != NULL && !request->http)
		{
			trace_state_close(request, failure);
			g_object_set_qdata(client, trace_state_quark(), NULL);
		}
	}
	g_object_set_data(G_OBJECT(process), "ai-trace-client", NULL);
}

void
ai_trace_note_request(GObject *client, SoupMessage *message)
{
	AiTrace *trace = trace_current();
	g_autoptr(AiTrace) hold = trace;
	TraceState *state;

	if (trace == NULL)
		return;

	if (trace_state_of(client) != NULL)
		g_object_set_qdata(client, trace_state_quark(), NULL);
	state = trace_request_open(trace, client, 0);
	state->http = TRUE;
	trace_set_client(message, client);
}

void
ai_trace_note_status(SoupMessage *message)
{
	g_autoptr(GObject) client = trace_dup_client(message);
	TraceState *state = trace_state_of(client);

	if (state != NULL && state->http)
		ai_trace_set_number(state->trace, state->span, "status",
		                    soup_message_get_status(message));
}

void
ai_trace_note_response(SoupMessage *message, gboolean complete)
{
	g_autoptr(GObject) client = trace_dup_client(message);
	TraceState *state = trace_state_of(client);
	guint status = soup_message_get_status(message);
	g_autofree gchar *failure = NULL;

	if (client == NULL)
		return;

	if (state != NULL && state->http)
	{
		ai_trace_set_number(state->trace, state->span, "status", status);
		if (!complete)
			failure = g_strdup("incomplete");
		else if (!SOUP_STATUS_IS_SUCCESSFUL(status))
			failure = g_strdup_printf("http:%u", status);
		trace_state_close(state, failure);
		g_object_set_qdata(client, trace_state_quark(), NULL);
	}
	g_object_set_data(G_OBJECT(message), "ai-trace-client", NULL);
}

/* ------------------------------------------------------------------ */
/* Reading it back                                                     */
/* ------------------------------------------------------------------ */

typedef struct
{
	gchar  *trace;
	gchar  *id;
	gchar  *parent;
	gchar  *name;
	gchar  *detail;
	gchar  *error;
	gint64  start;
	gint64  length;
} SeenSpan;

static void
seen_span_free(gpointer data)
{
	SeenSpan *span = data;

	g_free(span->trace);
	g_free(span->id);
	g_free(span->parent);
	g_free(span->name);
	g_free(span->detail);
	g_free(span->error);
	g_free(span);
}

/* The attributes as "name=value", for the right-hand column. */
static gchar *
seen_detail(JsonObject *attributes)
{
	g_autoptr(GList) names = NULL;
	GString *out = g_string_new(NULL);
	GList *l;

	if (attributes != NULL)
		names = json_object_get_members(attributes);
	for (l = names; l != NULL; l = l->next)
	{
		const gchar *text = ai_json_get_string(attributes, l->data, NULL);

		g_string_append_printf(out, "%s%s=", out->len > 0 ? " " : "",
		                       (const gchar *)l->data);
		if (text != NULL)
			g_string_append(out, text);
		else
			g_string_append_printf(out, "%" G_GINT64_FORMAT,
			                       ai_json_get_int(attributes, l->data, 0));
	}

	return g_string_free(out, FALSE);
}

/* A line that is not a span is skipped: two processes may share a file. */
static void
seen_read_file(const gchar *path, GPtrArray *spans)
{
	g_autofree gchar *data = NULL;
	g_auto(GStrv) lines = NULL;
	guint i;

	if (!g_file_get_contents(path, &data, NULL, NULL))
		return;

	lines = g_strsplit(data, "\n", -1);
	for (i = 0; lines[i] != NULL; i++)
	{
		g_autoptr(JsonParser) parser = json_parser_new();
		JsonObject *object;
		SeenSpan *span;

		if (lines[i][0] == '\0' || !g_utf8_validate(lines[i], -1, NULL) ||
		    !json_parser_load_from_data(parser, lines[i], -1, NULL))
			continue;
		object = ai_json_root_object(parser);
		if (ai_json_get_string(object, "span", NULL) == NULL ||
		    ai_json_get_string(object, "trace", NULL) == NULL)
			continue;

		span = g_new0(SeenSpan, 1);
		span->trace = g_strdup(ai_json_get_string(object, "trace", ""));
		span->id = g_strdup(ai_json_get_string(object, "span", ""));
		span->parent = g_strdup(ai_json_get_string(object, "parent", NULL));
		span->name = g_strdup(ai_json_get_string(object, "name", "?"));
		span->error = g_strdup(ai_json_get_string(object, "error", NULL));
		span->start = ai_json_get_int(object, "start", 0);
		span->length = MAX(0, ai_json_get_int(object, "dur", 0));
		span->detail = seen_detail(ai_json_get_object(object, "attrs"));
		g_ptr_array_add(spans, span);
	}
}

static gint
seen_span_compare(gconstpointer a, gconstpointer b)
{
	const SeenSpan *sa = *(SeenSpan * const *)a;
	const SeenSpan *sb = *(SeenSpan * const *)b;

	if (sa->start != sb->start)
		return sa->start < sb->start ? -1 : 1;
	/* What contains the other comes first. */
	return sa->length > sb->length ? -1 : sa->length < sb->length ? 1 : 0;
}

static void
seen_append_span(
	GString         *out,
	GPtrArray       *spans,
	const SeenSpan  *span,
	guint            depth,
	gint64           from,
	gint64           whole,
	guint            width
){
	guint start = (guint)((span->start - from) * width / whole);
	guint cells = (guint)((span->length * width + whole - 1) / whole);
	g_autofree gchar *label = NULL;
	guint i;

	start = MIN(start, width - 1);
	cells = CLAMP(cells, 1, width - start);
	label = g_strdup_printf("%*s%s", (gint)(depth * 2), "", span->name);

	g_string_append_printf(out, "  %-18s |", label);
	for (i = 0; i < width; i++)
		g_string_append_c(out, i < start || i >= start + cells ? ' ' : '#');
	g_string_append_printf(out, "| %8.1f ms  %s", span->length / 1000.0, span->detail);
	if (span->error != NULL)
		g_string_append_printf(out, "%s[%s]", span->detail[0] != '\0' ? " " : "",
		                       span->error);
	g_string_append_c(out, '\n');

	/* A file written by another program could name a span its own parent. */
	if (depth >= 16)
		return;
	for (i = 0; i < spans->len; i++)
	{
		const SeenSpan *child = g_ptr_array_index(spans, i);

		if (child != span && g_strcmp0(child->trace, span->trace) == 0 &&
		    g_strcmp0(child->parent, span->id) == 0)
			seen_append_span(out, spans, child, depth + 1, from, whole, width);
	}
}

/**
 * ai_trace_dup_waterfall:
 * @path: a file an #AiTrace wrote
 * @max_traces: how many of the newest traces to show; 0 for all
 * @width: columns for the bars; 0 for 40
 * @error: return location for a #GError
 *
 * Draws the newest traces as text: one line per span, indented under the
 * span it is part of, with a bar for when it ran and how long.
 *
 * Returns: (transfer full) (nullable): the text
 *
 * Since: 0.32.0
 */
gchar *
ai_trace_dup_waterfall(
	const gchar  *path,
	guint         max_traces,
	guint         width,
	GError      **error
){
	g_autoptr(GPtrArray) spans = NULL;
	g_autoptr(GPtrArray) roots = NULL;
	g_autoptr(GHashTable) ids = NULL;
	g_autofree gchar *older = NULL;
	GString *out;
	guint i;
	guint j;

	g_return_val_if_fail(path != NULL, NULL);

	width = CLAMP(width == 0 ? 40 : width, 10, 400);
	if (!g_file_test(path, G_FILE_TEST_IS_REGULAR))
	{
		g_set_error(error, G_FILE_ERROR, G_FILE_ERROR_NOENT,
		            "There is no trace at %s", path);
		return NULL;
	}

	spans = g_ptr_array_new_with_free_func(seen_span_free);
	older = g_strconcat(path, ".1", NULL);
	seen_read_file(older, spans);
	seen_read_file(path, spans);
	g_ptr_array_sort(spans, seen_span_compare);

	/* A root, or one whose parent the ring has dropped or is still open. */
	ids = g_hash_table_new(g_str_hash, g_str_equal);
	for (i = 0; i < spans->len; i++)
		g_hash_table_add(ids, ((SeenSpan *)g_ptr_array_index(spans, i))->id);
	roots = g_ptr_array_new();
	for (i = 0; i < spans->len; i++)
	{
		SeenSpan *span = g_ptr_array_index(spans, i);

		if (span->parent == NULL || !g_hash_table_contains(ids, span->parent))
			g_ptr_array_add(roots, span);
	}

	out = g_string_new(NULL);
	i = max_traces > 0 && roots->len > max_traces ? roots->len - max_traces : 0;
	for (; i < roots->len; i++)
	{
		SeenSpan *root = g_ptr_array_index(roots, i);
		g_autoptr(GDateTime) when = NULL;
		g_autofree gchar *stamp = NULL;
		gint64 end = root->start + root->length;

		for (j = 0; j < spans->len; j++)
		{
			SeenSpan *span = g_ptr_array_index(spans, j);

			/* A process outlives the turn that started it. */
			if (g_strcmp0(span->trace, root->trace) == 0)
				end = MAX(end, span->start + span->length);
		}

		when = g_date_time_new_from_unix_local(root->start / G_USEC_PER_SEC);
		stamp = when != NULL ? g_date_time_format(when, "%Y-%m-%d %H:%M:%S") : NULL;
		g_string_append_printf(out, "%s%s  %.8s\n", out->len > 0 ? "\n" : "",
		                       stamp != NULL ? stamp : "?", root->trace);
		seen_append_span(out, spans, root, 0, root->start,
		                 MAX(end - root->start, 1), width);
	}

	return g_string_free(out, FALSE);
}
