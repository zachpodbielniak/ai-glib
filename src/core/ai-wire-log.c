/*
 * ai-wire-log.c - Recording what a provider said, for replay
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Two halves.  AiWireLog writes: the hooks of ai-wire-log-private.h copy
 * what went past and queue it, and the log thread splits it into lines,
 * redacts it and writes it.  AiWireRecording reads such a file back, for
 * `ai trace` and the replay tests.  The format is in docs/testing.org.
 *
 * Nothing reaches the disk unredacted.  That is why redaction is here,
 * between the queue and the only write(), and not in a tool that is run
 * over the file afterwards.
 */

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <gio/gio.h>
#include <glib/gstdio.h>
#include <json-glib/json-glib.h>

#include "core/ai-cli-client.h"
#include "core/ai-client.h"
#include "core/ai-config.h"
#include "core/ai-enums.h"
#include "core/ai-error.h"
#include "core/ai-json-util.h"
#include "core/ai-log-sink-private.h"
#include "core/ai-provider.h"
#include "core/ai-trace-private.h"
#include "core/ai-wire-log-private.h"
#include "core/ai-wire-log.h"

/* The version of the file format. */
#define WIRE_FORMAT (1)

#define WIRE_DEFAULT_MAX_BYTES  (G_GINT64_CONSTANT(16) * 1024 * 1024)
#define WIRE_DEFAULT_MAX_FILES  (500)

/* The most text one record keeps. */
#define WIRE_MAX_TEXT (256 * 1024)

/* Read past the cut, so a secret lying across it is seen whole. */
#define WIRE_CUT_MARGIN (4096)

/* The largest recording that is read back. */
#define WIRE_MAX_FILE (G_GINT64_CONSTANT(64) * 1024 * 1024)

#define REDACTED "[redacted]"

/* ------------------------------------------------------------------ */
/* Redaction                                                           */
/* ------------------------------------------------------------------ */

/* A member, flag, header or variable whose value is a credential. */
#define SECRET_WORDS \
	"(?:[\\w.-]*(?:api[_-]?key|apikey|secret|passw(?:or)?d|passphrase|" \
	"authori[sz]ation|cookie|credentials?|private[_-]?key|access[_-]?key|" \
	"session[_-]?key|[_-]token|authtoken|accesstoken|refreshtoken|idtoken|" \
	"bearertoken)|token|auth)"

typedef struct
{
	const gchar        *pattern;
	GRegexCompileFlags  flags;
	const gchar        *replacement;
} WireRule;

/*
 * Applied in order, after the literal strings this process knows to be
 * secret.  The JSON rules come first: they keep the quotes, so a redacted
 * line still parses.
 */
static const WireRule wire_rules[] = {
	/* "api_key": "..." */
	{ "\"(" SECRET_WORDS ")\"(\\s*:\\s*)\"(?:[^\"\\\\]|\\\\.)*\"",
	  G_REGEX_CASELESS, "\"\\1\"\\2\"" REDACTED "\"" },
	/* \"api_key\": \"...\", a JSON document inside a JSON string */
	{ "(\\\\+\")(" SECRET_WORDS ")\\1(\\s*:\\s*)\\1(?:(?!\\1).)*\\1",
	  G_REGEX_CASELESS, "\\1\\2\\1\\3\\1" REDACTED "\\1" },
	/* A PEM block, whatever its newlines turned into. */
	{ "-----BEGIN [A-Z ]*PRIVATE KEY-----.*?(?:-----END [A-Z ]*PRIVATE KEY-----|$)",
	  G_REGEX_DOTALL, REDACTED },
	/* Header lines, and KEY=value as a shell or a log prints it. */
	{ "\\b((?:proxy-)?authorization|x-api-key|x-goog-api-key|api-key|(?:set-)?cookie)"
	  "(\\s*[:=]\\s*)(?!\\s*\\\\*\")[^\"\\\\\\r\\n]+",
	  G_REGEX_CASELESS, "\\1\\2" REDACTED },
	{ "\\b(\\w*(?:API_?KEY|TOKEN|SECRET|PASSWORD|PASSWD|CREDENTIALS?))=[^\\s\"'\\\\&]+",
	  0, "\\1=" REDACTED },
	{ "\\b([\\w-]*(?:api[_-]?key|token|secret|password|passwd))=[^\\s\"'\\\\&]{6,}",
	  G_REGEX_CASELESS, "\\1=" REDACTED },
	{ "(--[\\w-]*(?:api-key|token|secret|password)[= ])[^\\s\"'\\\\]+",
	  G_REGEX_CASELESS, "\\1" REDACTED },
	{ "\\b(Bearer|Basic)\\s+[\\w.~+/=-]{8,}", G_REGEX_CASELESS, "\\1 " REDACTED },
	/* user:password@ and ?key= in a URL. */
	{ "://[^/\\s:@\"\\\\]+:[^/\\s@\"\\\\]+@", 0, "://" REDACTED "@" },
	{ "([?&](?:key|api[_-]?key|token|access_token|sig|signature|secret|password)=)[^&\\s\"\\\\]+",
	  G_REGEX_CASELESS, "\\1" REDACTED },
	/* Tokens that are recognisable on their own. */
	{ "\\b(?:sk|pk|rk|xai|gsk|hf|tgp|npm|r8)[-_][A-Za-z0-9_-]{16,}", 0, REDACTED },
	{ "\\bgh[pousr]_[A-Za-z0-9]{20,}", 0, REDACTED },
	{ "\\bgithub_pat_\\w{20,}", 0, REDACTED },
	{ "\\bgl(?:pat|dt|rt|cbt|ptt|ft|soat|imt|agent)-[\\w-]{16,}", 0, REDACTED },
	{ "\\bAIza[\\w-]{30,}", 0, REDACTED },
	{ "\\b(?:AKIA|ASIA)[0-9A-Z]{16}\\b", 0, REDACTED },
	{ "\\bxox[abeoprs]-[\\w-]{10,}", 0, REDACTED },
	{ "\\beyJ[\\w-]{8,}\\.[\\w-]{8,}(?:\\.[\\w-]*)?", 0, REDACTED },
	/* Who and where. */
	{ "[\\w.+-]+@[A-Za-z0-9](?:[A-Za-z0-9-]*[A-Za-z0-9])?(?:\\.[A-Za-z0-9-]+)+",
	  0, "user@example.com" },
	{ "(?:/var)?/(?:home|Users)/[^/\\s\"'\\\\:,;)]+", 0, "/home/user" }
};

static GRegex *wire_regexes[G_N_ELEMENTS(wire_rules)];

static void
wire_regexes_init(void)
{
	static gsize once = 0;

	if (g_once_init_enter(&once))
	{
		guint i;

		for (i = 0; i < G_N_ELEMENTS(wire_rules); i++)
		{
			g_autoptr(GError) error = NULL;

			wire_regexes[i] = g_regex_new(wire_rules[i].pattern,
			                              wire_rules[i].flags | G_REGEX_OPTIMIZE,
			                              0, &error);
			if (wire_regexes[i] == NULL)
				g_critical("ai-wire-log: rule %u: %s", i, error->message);
		}
		g_once_init_leave(&once, 1);
	}
}

/* Whether @name (a member, header or property) holds a credential. */
static gboolean
wire_name_is_secret(const gchar *name)
{
	static GRegex *regex = NULL;
	static gsize once = 0;

	if (g_once_init_enter(&once))
	{
		regex = g_regex_new("^" SECRET_WORDS "$",
		                    G_REGEX_CASELESS | G_REGEX_OPTIMIZE, 0, NULL);
		g_once_init_leave(&once, 1);
	}

	return name != NULL && g_regex_match(regex, name, 0, NULL);
}

typedef struct
{
	gchar    *from;
	gchar    *to;
	gboolean  word;    /* only as a whole word: a name, not a secret */
} WireLiteral;

static void
wire_literal_free(gpointer data)
{
	WireLiteral *literal = data;

	/* A credential is not left behind in freed memory. */
	memset(literal->from, 0, strlen(literal->from));
	g_free(literal->from);
	g_free(literal->to);
	g_free(literal);
}

static gint
wire_literal_compare(gconstpointer a, gconstpointer b)
{
	const WireLiteral *la = *(WireLiteral * const *)a;
	const WireLiteral *lb = *(WireLiteral * const *)b;
	gsize na = strlen(la->from);
	gsize nb = strlen(lb->from);

	/* Secrets before names; the longer string before one inside it. */
	if (la->word != lb->word)
		return la->word ? 1 : -1;
	return na > nb ? -1 : na < nb ? 1 : 0;
}

static void
wire_literals_add(
	GPtrArray   *literals,
	const gchar *from,
	const gchar *to,
	gboolean     word
){
	WireLiteral *literal;

	if (from == NULL || from[0] == '\0' || g_strcmp0(from, to) == 0)
		return;

	literal = g_new0(WireLiteral, 1);
	literal->from = g_strdup(from);
	literal->to = g_strdup(to);
	literal->word = word;
	g_ptr_array_add(literals, literal);
}

/* A secret as it is, as JSON writes it and as a URL writes it. */
static void
wire_literals_add_secret(GPtrArray *literals, const gchar *secret)
{
	g_autoptr(JsonNode) node = NULL;
	g_autofree gchar *json = NULL;
	g_autofree gchar *escaped = NULL;

	/* Something this short is not a credential, and would eat the text. */
	if (secret == NULL || strlen(secret) < 6)
		return;

	wire_literals_add(literals, secret, REDACTED, FALSE);

	if (!g_utf8_validate(secret, -1, NULL))
		return;

	node = json_node_init_string(json_node_alloc(), secret);
	json = json_to_string(node, FALSE);
	if (json != NULL && strlen(json) > 2)
	{
		json[strlen(json) - 1] = '\0';
		if (strcmp(json + 1, secret) != 0)
			wire_literals_add(literals, json + 1, REDACTED, FALSE);
	}

	escaped = g_uri_escape_string(secret, NULL, FALSE);
	if (strcmp(escaped, secret) != 0)
		wire_literals_add(literals, escaped, REDACTED, FALSE);
}

/*
 * A person's or a machine's name, unless it is a word the wire formats
 * themselves use: replacing "user" or "claude" everywhere would leave a
 * recording that no longer parses as what it was.
 */
static void
wire_literals_add_name(GPtrArray *literals, const gchar *name, const gchar *to)
{
	static const gchar *const words[] = {
		"user", "assistant", "system", "text", "tool", "result", "error",
		"message", "content", "host", "localhost", "root", "test", "type",
		"model", "claude", "codex", "grok", "gemini", "cursor", "admin",
		"unknown", "data", "name", "role", "session", "agent", "work", "home",
		NULL
	};
	guint i;

	if (name == NULL || strlen(name) < 3)
		return;
	for (i = 0; words[i] != NULL; i++)
		if (g_ascii_strcasecmp(words[i], name) == 0)
			return;

	wire_literals_add(literals, name, to, TRUE);
}

static void
wire_literals_add_environ(GPtrArray *literals, const gchar * const *environ_)
{
	guint i;

	for (i = 0; environ_ != NULL && environ_[i] != NULL; i++)
	{
		const gchar *equals = strchr(environ_[i], '=');
		g_autofree gchar *name = NULL;

		if (equals == NULL)
			continue;
		name = g_strndup(environ_[i], equals - environ_[i]);
		if (wire_name_is_secret(name) && strlen(equals + 1) >= 8)
			wire_literals_add_secret(literals, equals + 1);
	}
}

/* What this process knows about itself, its user and its credentials. */
static GPtrArray *
wire_literals_new(const gchar * const *secrets, const gchar *work_dir)
{
	GPtrArray *literals = g_ptr_array_new_with_free_func(wire_literal_free);
	g_auto(GStrv) environ_ = g_get_environ();
	const gchar *home = g_get_home_dir();
	const gchar *host = g_get_host_name();
	const gchar *real = g_get_real_name();
	guint i;

	for (i = 0; secrets != NULL && secrets[i] != NULL; i++)
		wire_literals_add_secret(literals, secrets[i]);
	wire_literals_add_environ(literals, (const gchar * const *)environ_);

	if (work_dir != NULL && strlen(work_dir) > 4 && g_strcmp0(work_dir, home) != 0)
		wire_literals_add(literals, work_dir, "/work", FALSE);
	if (home != NULL && strlen(home) > 4)
		wire_literals_add(literals, home, "/home/user", FALSE);

	wire_literals_add_name(literals, g_get_user_name(), "user");
	if (g_ascii_strcasecmp(real, "Unknown") != 0)
		wire_literals_add_name(literals, real, "A User");
	if (host != NULL)
	{
		g_autofree gchar *first = g_strndup(host, strcspn(host, "."));

		wire_literals_add_name(literals, host, "host");
		if (g_strcmp0(first, host) != 0)
			wire_literals_add_name(literals, first, "host");
	}

	return literals;
}

/* Replaces @literal in @text where it stands as a word of its own. */
static void
wire_replace_word(GString *text, const WireLiteral *literal)
{
	gsize length = strlen(literal->from);
	gsize at = 0;

	while (at + length <= text->len)
	{
		if (g_ascii_strncasecmp(text->str + at, literal->from, length) == 0 &&
		    (at == 0 || !g_ascii_isalnum(text->str[at - 1])) &&
		    !g_ascii_isalnum(text->str[at + length]))
		{
			/* "\nzach" in JSON: the n belongs to the escape. */
			g_string_erase(text, (gssize)at, (gssize)length);
			g_string_insert(text, (gssize)at, literal->to);
			at += strlen(literal->to);
			continue;
		}
		if (at > 1 && text->str[at - 2] == '\\' &&
		    strchr("nrt", text->str[at - 1]) != NULL &&
		    g_ascii_strncasecmp(text->str + at, literal->from, length) == 0 &&
		    !g_ascii_isalnum(text->str[at + length]))
		{
			g_string_erase(text, (gssize)at, (gssize)length);
			g_string_insert(text, (gssize)at, literal->to);
			at += strlen(literal->to);
			continue;
		}
		at++;
	}
}

/* @text with everything private replaced.  @text must be valid UTF-8. */
static gchar *
wire_redact(GPtrArray *literals, const gchar *text)
{
	GString *out;
	guint i;

	if (text == NULL)
		return NULL;

	wire_regexes_init();
	out = g_string_new(text);

	for (i = 0; i < literals->len; i++)
	{
		const WireLiteral *literal = g_ptr_array_index(literals, i);

		if (!literal->word)
			g_string_replace(out, literal->from, literal->to, 0);
	}

	for (i = 0; i < G_N_ELEMENTS(wire_rules); i++)
	{
		g_autoptr(GError) error = NULL;
		gchar *next;

		if (wire_regexes[i] == NULL)
			continue;
		next = g_regex_replace(wire_regexes[i], out->str, (gssize)out->len, 0,
		                       wire_rules[i].replacement, 0, &error);
		if (next == NULL)
		{
			/*
			 * The pattern gave up (a backtracking limit).  A text that
			 * could not be checked is not written.
			 */
			g_debug("ai-wire-log: %s", error->message);
			g_string_assign(out, REDACTED);
			continue;
		}
		g_string_assign(out, next);
		g_free(next);
	}

	for (i = 0; i < literals->len; i++)
	{
		const WireLiteral *literal = g_ptr_array_index(literals, i);

		if (literal->word)
			wire_replace_word(out, literal);
	}

	return g_string_free(out, FALSE);
}

/**
 * ai_wire_log_redact:
 * @text: the text to clean
 * @secrets: (nullable) (array zero-terminated=1): more strings to remove
 *
 * Applies the redaction a recording gets: credentials by shape and by the
 * name beside them, the values of this process's credential variables, the
 * home directory, the user's and the host's names, and e-mail addresses.
 *
 * A recogniser of shapes misses a secret that looks like an ordinary word,
 * which is what @secrets is for.
 *
 * Returns: (transfer full): @text with those replaced
 *
 * Since: 0.32.0
 */
gchar *
ai_wire_log_redact(
	const gchar         *text,
	const gchar * const *secrets
){
	g_autoptr(GPtrArray) literals = NULL;
	g_autofree gchar *valid = NULL;

	g_return_val_if_fail(text != NULL, NULL);

	literals = wire_literals_new(secrets, NULL);
	g_ptr_array_sort(literals, wire_literal_compare);
	valid = g_utf8_make_valid(text, -1);

	return wire_redact(literals, valid);
}

/* ------------------------------------------------------------------ */
/* On or off                                                           */
/* ------------------------------------------------------------------ */

gint ai_wire_state_flags = AI_WIRE_UNDECIDED;

static GMutex     wire_lock;
static AiWireLog *wire_default = NULL;    /* under wire_lock */

void
ai_wire_state_set(gint flag, gboolean on)
{
	/* Decided first, or a later decision would undo this one. */
	ai_wire_state_decide();

	if (on)
		g_atomic_int_or(&ai_wire_state_flags, flag);
	else
		g_atomic_int_and(&ai_wire_state_flags, ~flag);
}

gint
ai_wire_state_decide(void)
{
	static gsize once = 0;

	if (g_once_init_enter(&once))
	{
		const gchar *directory = g_getenv("AI_GLIB_WIRE_LOG");
		gint flags = 0;

		if (directory != NULL && directory[0] != '\0')
		{
			g_mutex_lock(&wire_lock);
			if (wire_default == NULL)
				wire_default = ai_wire_log_new(directory);
			g_mutex_unlock(&wire_lock);
			flags |= AI_WIRE_LOGGING;
		}
		if (ai_trace_init_from_environment())
			flags |= AI_WIRE_TRACING;

		g_atomic_int_or(&ai_wire_state_flags, flags);
		g_atomic_int_and(&ai_wire_state_flags, ~AI_WIRE_UNDECIDED);
		g_once_init_leave(&once, 1);
	}

	return g_atomic_int_get(&ai_wire_state_flags);
}

/* ------------------------------------------------------------------ */
/* AiWireLog                                                           */
/* ------------------------------------------------------------------ */

struct _AiWireLog
{
	GObject parent_instance;

	gchar  *directory;
	gchar  *file;
	gchar  *cli_version;
	gint64  max_bytes;
	guint   max_files;
};

/**
 * AiWireLog:
 *
 * Records what clients exchange with their programs and servers.
 */
G_DEFINE_TYPE(AiWireLog, ai_wire_log, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_DIRECTORY,
	PROP_FILE,
	PROP_CLI_VERSION,
	PROP_MAX_BYTES,
	PROP_MAX_FILES,
	N_PROPS
};

static GParamSpec *properties[N_PROPS];

/* One file being written. */
typedef struct
{
	gint       refs;
	gchar     *path;
	gboolean   counted;       /* a file of a directory, under max_files */
	guint      max_files;
	gint64     max_bytes;
	gint64     began;         /* monotonic */
	GPtrArray *literals;
	gint       exchanges;     /* atomic: the last number given out */
	gint       lost;          /* atomic: jobs the full queue refused */

	/* The log thread's own. */
	gint       fd;
	gboolean   closed;        /* could not be opened, or full */
	gint64     written;
} WireRecorder;

/* Which buffer of an exchange a piece of output belongs to. */
enum
{
	BUFFER_STDIN,
	BUFFER_STDOUT,
	BUFFER_STDERR,
	BUFFER_BODY,
	N_BUFFERS
};

static const AiWireKind buffer_kinds[N_BUFFERS] = {
	AI_WIRE_STDIN, AI_WIRE_STDOUT, AI_WIRE_STDERR, AI_WIRE_BODY
};

/* One process, or one request and its response. */
typedef struct
{
	gint          refs;
	WireRecorder *recorder;
	guint         number;
	gint          ended;      /* atomic */

	/* The log thread's own: a line not yet complete, per stream. */
	GString      *buffers[N_BUFFERS];
	gboolean      in_key[N_BUFFERS];   /* between the lines of a PEM key */
} WireExchange;

/* One thing to write, queued. */
typedef struct
{
	WireRecorder *recorder;
	WireExchange *exchange;   /* nullable */
	AiWireKind    kind;
	gint          buffer;     /* or -1: a record of its own */
	gint64        offset;
	GBytes       *bytes;      /* nullable: the text */
	JsonNode     *fields;     /* nullable: more members */
	gboolean      flush;      /* complete the unfinished line too */
} WireJob;

static GQuark
wire_log_quark(void)
{
	return g_quark_from_static_string("ai-wire-log");
}

static GQuark
wire_recorder_quark(void)
{
	return g_quark_from_static_string("ai-wire-recorder");
}

static GQuark
wire_exchange_quark(void)
{
	return g_quark_from_static_string("ai-wire-exchange");
}

static WireRecorder *
wire_recorder_ref(WireRecorder *recorder)
{
	g_atomic_int_inc(&recorder->refs);
	return recorder;
}

static void
wire_recorder_unref(gpointer data)
{
	WireRecorder *recorder = data;

	if (!g_atomic_int_dec_and_test(&recorder->refs))
		return;
	if (recorder->fd >= 0)
		close(recorder->fd);
	g_ptr_array_unref(recorder->literals);
	g_free(recorder->path);
	g_free(recorder);
}

static WireExchange *
wire_exchange_ref(WireExchange *exchange)
{
	g_atomic_int_inc(&exchange->refs);
	return exchange;
}

static void
wire_exchange_unref(gpointer data)
{
	WireExchange *exchange = data;
	guint i;

	if (!g_atomic_int_dec_and_test(&exchange->refs))
		return;
	for (i = 0; i < N_BUFFERS; i++)
		if (exchange->buffers[i] != NULL)
			g_string_free(exchange->buffers[i], TRUE);
	wire_recorder_unref(exchange->recorder);
	g_free(exchange);
}

static void
wire_job_free(gpointer data)
{
	WireJob *job = data;

	g_clear_pointer(&job->exchange, wire_exchange_unref);
	g_clear_pointer(&job->bytes, g_bytes_unref);
	g_clear_pointer(&job->fields, json_node_unref);
	wire_recorder_unref(job->recorder);
	g_free(job);
}

/* ── The log thread ───────────────────────────────────────────────── */

/* How many recordings @directory holds. */
static guint
wire_count_files(const gchar *directory)
{
	g_autoptr(GDir) dir = g_dir_open(directory, 0, NULL);
	const gchar *name;
	guint count = 0;

	while (dir != NULL && (name = g_dir_read_name(dir)) != NULL)
		if (g_str_has_prefix(name, "wire-") && g_str_has_suffix(name, ".jsonl"))
			count++;

	return count;
}

static gboolean
wire_recorder_open(WireRecorder *recorder)
{
	g_autofree gchar *directory = NULL;

	if (recorder->fd >= 0)
		return TRUE;
	if (recorder->closed)
		return FALSE;

	directory = g_path_get_dirname(recorder->path);
	if (g_mkdir_with_parents(directory, 0700) != 0)
	{
		g_message("ai-wire-log: cannot create %s: %s", directory,
		          g_strerror(errno));
		recorder->closed = TRUE;
		return FALSE;
	}
	if (recorder->counted && wire_count_files(directory) >= recorder->max_files)
	{
		g_message("ai-wire-log: %s already holds %u recordings; "
		          "nothing more is recorded until some are removed",
		          directory, recorder->max_files);
		recorder->closed = TRUE;
		return FALSE;
	}

	/* A new file of ours and nobody else's, never one that was there. */
	recorder->fd = open(recorder->path,
	                    O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
	                    0600);
	if (recorder->fd < 0)
	{
		g_message("ai-wire-log: cannot create %s: %s", recorder->path,
		          g_strerror(errno));
		recorder->closed = TRUE;
		return FALSE;
	}

	return TRUE;
}

static gboolean
wire_write_all(gint fd, const gchar *data, gsize length)
{
	while (length > 0)
	{
		gssize wrote = write(fd, data, length);

		if (wrote < 0)
		{
			if (errno == EINTR)
				continue;
			return FALSE;
		}
		data += wrote;
		length -= (gsize)wrote;
	}

	return TRUE;
}

/* Writes @object as one line, and the last line when the file is full. */
static void
wire_recorder_write(WireRecorder *recorder, JsonObject *object)
{
	g_autoptr(JsonNode) node = NULL;
	g_autofree gchar *line = NULL;
	g_autofree gchar *record = NULL;
	gsize length;

	if (!wire_recorder_open(recorder))
		return;

	node = json_node_init_object(json_node_alloc(), object);
	line = json_to_string(node, FALSE);
	record = g_strconcat(line, "\n", NULL);
	length = strlen(record);

	if (recorder->written + (gint64)length > recorder->max_bytes)
	{
		static const gchar full[] =
			"{\"kind\":\"dropped\",\"reason\":\"the recording reached its size limit\"}\n";

		wire_write_all(recorder->fd, full, sizeof full - 1);
		close(recorder->fd);
		recorder->fd = -1;
		recorder->closed = TRUE;
		return;
	}

	if (!wire_write_all(recorder->fd, record, length))
	{
		g_message("ai-wire-log: cannot write %s: %s", recorder->path,
		          g_strerror(errno));
		close(recorder->fd);
		recorder->fd = -1;
		recorder->closed = TRUE;
		return;
	}
	recorder->written += (gint64)length;
}

/*
 * Redacts every string below @node.  A member named like a credential
 * loses its value whatever it looks like.  Returns whether any changed.
 */
static gboolean
wire_redact_node(GPtrArray *literals, JsonNode *node)
{
	gboolean changed = FALSE;

	if (node == NULL)
		return FALSE;

	if (JSON_NODE_HOLDS_VALUE(node) &&
	    json_node_get_value_type(node) == G_TYPE_STRING)
	{
		const gchar *text = json_node_get_string(node);
		g_autofree gchar *clean = wire_redact(literals, text);

		if (g_strcmp0(text, clean) == 0)
			return FALSE;
		json_node_set_string(node, clean);
		return TRUE;
	}

	if (JSON_NODE_HOLDS_ARRAY(node))
	{
		JsonArray *array = json_node_get_array(node);
		guint i;

		for (i = 0; i < json_array_get_length(array); i++)
			changed |= wire_redact_node(literals, json_array_get_element(array, i));
		return changed;
	}

	if (JSON_NODE_HOLDS_OBJECT(node))
	{
		JsonObject *object = json_node_get_object(node);
		g_autoptr(GList) names = json_object_get_members(object);
		GList *l;

		for (l = names; l != NULL; l = l->next)
		{
			JsonNode *member = json_object_get_member(object, l->data);

			if (wire_name_is_secret(l->data) && JSON_NODE_HOLDS_VALUE(member) &&
			    json_node_get_value_type(member) == G_TYPE_STRING)
			{
				if (g_strcmp0(json_node_get_string(member), REDACTED) != 0)
				{
					json_object_set_string_member(object, l->data, REDACTED);
					changed = TRUE;
				}
			}
			else
				changed |= wire_redact_node(literals, member);
		}
	}

	return changed;
}

/* The start of a record: {"n":1,"t":1234,"kind":"stdout"}. */
static JsonObject *
wire_record_new(AiWireKind kind, guint exchange, gint64 offset)
{
	JsonObject *object = json_object_new();

	if (exchange > 0)
		json_object_set_int_member(object, "n", exchange);
	json_object_set_int_member(object, "t", offset);
	json_object_set_string_member(object, "kind", ai_wire_kind_to_string(kind));

	return object;
}

/* Puts @data into @object as "text": valid UTF-8, redacted, bounded. */
static void
wire_record_set_text(
	WireRecorder *recorder,
	JsonObject   *object,
	const gchar  *data,
	gsize         length
){
	g_autofree gchar *valid = NULL;
	g_autofree gchar *clean = NULL;
	gsize total = length;
	gsize keep = WIRE_MAX_TEXT;

	length = MIN(length, (gsize)WIRE_MAX_TEXT + WIRE_CUT_MARGIN);
	if (!g_utf8_validate(data, (gssize)length, NULL) && length == total)
		json_object_set_boolean_member(object, "lossy", TRUE);
	valid = g_utf8_make_valid(data, (gssize)length);
	clean = wire_redact(recorder->literals, valid);

	/* What was replaced made it shorter: the margin, where half a secret
	 * may lie, is then not past the cut but before it. */
	if (length < total)
		keep = MIN(keep, strlen(clean) > WIRE_CUT_MARGIN
			? strlen(clean) - WIRE_CUT_MARGIN : 0);

	if (strlen(clean) > keep)
	{
		gchar *cut = g_utf8_find_prev_char(clean, clean + keep + 1);

		if (cut != NULL)
			*cut = '\0';
		json_object_set_int_member(object, "cut", (gint64)total);
	}
	json_object_set_string_member(object, "text", clean);
}

static void
wire_write_text(WireJob *job, const gchar *data, gsize length, gboolean whole)
{
	g_autoptr(JsonObject) object = NULL;
	gboolean *in_key = &job->exchange->in_key[job->buffer];

	/*
	 * A private key that came as lines: a prompt on stdin, or what a
	 * program printed.  No rule can tell the lines inside it from other
	 * base64, so they go by the ones around them.
	 */
	if (*in_key)
	{
		*in_key = g_strstr_len(data, (gssize)length, "-----END ") == NULL;
		data = REDACTED;
		length = strlen(REDACTED);
	}
	else
	{
		const gchar *begin = g_strstr_len(data, (gssize)length, "-----BEGIN ");

		*in_key = begin != NULL &&
			g_strstr_len(begin, (gssize)length - (begin - data), "PRIVATE KEY-----") != NULL &&
			g_strstr_len(begin, (gssize)length - (begin - data), "-----END ") == NULL;
	}

	object = wire_record_new(job->kind, job->exchange->number, job->offset);
	wire_record_set_text(job->recorder, object, data, length);

	/* A stream that stopped inside a line: a replay must stop there too. */
	if (!whole)
		json_object_set_boolean_member(object, "partial", TRUE);
	wire_recorder_write(job->recorder, object);
}

/* Adds the job's bytes to its stream and writes each completed line. */
static void
wire_run_stream(WireJob *job)
{
	GString **slot = &job->exchange->buffers[job->buffer];
	GString *buffer;
	gsize start = 0;

	if (*slot == NULL)
		*slot = g_string_new(NULL);
	buffer = *slot;

	if (job->bytes != NULL)
	{
		gsize size = 0;
		const gchar *data = g_bytes_get_data(job->bytes, &size);

		if (data != NULL)
			g_string_append_len(buffer, data, (gssize)size);
	}

	while (start < buffer->len)
	{
		const gchar *newline = memchr(buffer->str + start, '\n',
		                              buffer->len - start);

		if (newline == NULL)
			break;
		wire_write_text(job, buffer->str + start,
		                (gsize)(newline - (buffer->str + start)), TRUE);
		start = (gsize)(newline - buffer->str) + 1;
	}
	g_string_erase(buffer, 0, (gssize)start);

	if (job->flush && buffer->len > 0)
	{
		wire_write_text(job, buffer->str, buffer->len, FALSE);
		g_string_truncate(buffer, 0);
	}
}

static void
wire_run_job(gpointer data)
{
	WireJob *job = data;
	g_autoptr(JsonObject) object = NULL;
	gint lost;

	if (job->recorder->closed)
	{
		wire_job_free(job);
		return;
	}

	/* A gap is written down where it is: a replay must not trust it. */
	lost = g_atomic_int_get(&job->recorder->lost);
	if (lost > 0)
	{
		g_autoptr(JsonObject) gap = wire_record_new(AI_WIRE_DROPPED, 0, job->offset);

		g_atomic_int_add(&job->recorder->lost, -lost);
		json_object_set_string_member(gap, "reason",
			"the disk fell behind; records are missing here");
		json_object_set_int_member(gap, "records", lost);
		wire_recorder_write(job->recorder, gap);
	}

	if (job->buffer >= 0)
	{
		wire_run_stream(job);
		wire_job_free(job);
		return;
	}

	if (job->exchange == NULL && job->kind == AI_WIRE_DROPPED)
	{
		/* The header: the one line that is not a record. */
		wire_redact_node(job->recorder->literals, job->fields);
		wire_recorder_write(job->recorder, json_node_get_object(job->fields));
		wire_job_free(job);
		return;
	}

	object = wire_record_new(job->kind,
	                         job->exchange != NULL ? job->exchange->number : 0,
	                         job->offset);
	if (job->fields != NULL)
	{
		JsonObject *fields = json_node_get_object(job->fields);
		g_autoptr(GList) names = json_object_get_members(fields);
		GList *l;

		wire_redact_node(job->recorder->literals, job->fields);
		for (l = names; l != NULL; l = l->next)
			json_object_set_member(object, l->data,
				json_node_copy(json_object_get_member(fields, l->data)));
	}
	if (job->bytes != NULL)
	{
		gsize size = 0;
		const gchar *text = g_bytes_get_data(job->bytes, &size);

		wire_record_set_text(job->recorder, object, text != NULL ? text : "", size);
	}
	wire_recorder_write(job->recorder, object);
	wire_job_free(job);
}

/* ── The caller's side ────────────────────────────────────────────── */

static void
wire_push(
	WireRecorder *recorder,
	WireExchange *exchange,
	AiWireKind    kind,
	gint          buffer,
	GBytes       *bytes,
	JsonObject   *fields,
	gboolean      flush
){
	WireJob *job = g_new0(WireJob, 1);

	job->recorder = wire_recorder_ref(recorder);
	job->exchange = exchange != NULL ? wire_exchange_ref(exchange) : NULL;
	job->kind = kind;
	job->buffer = buffer;
	job->offset = g_get_monotonic_time() - recorder->began;
	job->bytes = bytes;
	job->flush = flush;
	if (fields != NULL)
		job->fields = json_node_init_object(json_node_alloc(), fields);
	g_clear_pointer(&fields, json_object_unref);

	if (!ai_log_sink_push(ai_log_sink_get(AI_LOG_SINK_FILE), wire_run_job, job,
	                      wire_job_free,
	                      (bytes != NULL ? g_bytes_get_size(bytes) : 0) + 256))
		g_atomic_int_inc(&recorder->lost);
}

static void
wire_push_text(WireExchange *exchange, gint buffer, const gchar *text, gsize length)
{
	if (text == NULL || length == 0)
		return;
	wire_push(exchange->recorder, exchange, buffer_kinds[buffer], buffer,
	          g_bytes_new(text, length), NULL, FALSE);
}

static void
wire_push_flush(WireExchange *exchange, gint buffer)
{
	wire_push(exchange->recorder, exchange, buffer_kinds[buffer], buffer,
	          NULL, NULL, TRUE);
}

static const gchar *
wire_client_provider(GObject *client)
{
	if (!AI_IS_PROVIDER(client))
		return G_OBJECT_TYPE_NAME(client);
	return ai_provider_type_to_string(
		ai_provider_get_provider_type(AI_PROVIDER(client)));
}

/* A property of @client as text, or NULL for one that is not a scalar. */
static gchar *
wire_property_text(GObject *client, GParamSpec *pspec)
{
	g_auto(GValue) value = G_VALUE_INIT;
	GType type = G_PARAM_SPEC_VALUE_TYPE(pspec);

	g_value_init(&value, type);
	g_object_get_property(client, pspec->name, &value);
	if (g_param_value_defaults(pspec, &value))
		return NULL;

	switch (G_TYPE_FUNDAMENTAL(type))
	{
	case G_TYPE_STRING:
		return g_value_dup_string(&value);
	case G_TYPE_BOOLEAN:
		return g_strdup(g_value_get_boolean(&value) ? "true" : "false");
	case G_TYPE_INT:
		return g_strdup_printf("%d", g_value_get_int(&value));
	case G_TYPE_UINT:
		return g_strdup_printf("%u", g_value_get_uint(&value));
	case G_TYPE_INT64:
		return g_strdup_printf("%" G_GINT64_FORMAT, g_value_get_int64(&value));
	case G_TYPE_DOUBLE:
	{
		gchar number[G_ASCII_DTOSTR_BUF_SIZE];

		return g_strdup(g_ascii_dtostr(number, sizeof number,
		                               g_value_get_double(&value)));
	}
	case G_TYPE_ENUM:
	{
		g_autoptr(GTypeClass) klass = g_type_class_ref(type);
		GEnumValue *nick = g_enum_get_value((GEnumClass *)klass,
		                                    g_value_get_enum(&value));

		return nick != NULL ? g_strdup(nick->value_nick) : NULL;
	}
	default:
		return NULL;
	}
}

/*
 * The client's own settings: what differs from the default is what a
 * replay has to set again, and any credential among them is one more
 * string to remove from everything else.
 */
static JsonObject *
wire_client_settings(GObject *client, GPtrArray *secrets)
{
	/* Where things are on this machine, and what only it can use. */
	static const gchar *const local[] = {
		"executable-path", "working-directory", "config-dir", "mcp-config",
		"command", NULL
	};
	JsonObject *settings = json_object_new();
	g_autofree GParamSpec **specs = NULL;
	guint n = 0;
	guint i;

	specs = g_object_class_list_properties(G_OBJECT_GET_CLASS(client), &n);
	for (i = 0; i < n; i++)
	{
		g_autofree gchar *text = NULL;

		if ((specs[i]->flags & G_PARAM_READABLE) == 0)
			continue;
		text = wire_property_text(client, specs[i]);
		if (text == NULL)
			continue;
		if (wire_name_is_secret(specs[i]->name))
		{
			g_ptr_array_add(secrets, g_steal_pointer(&text));
			continue;
		}
		if ((specs[i]->flags & G_PARAM_WRITABLE) == 0 ||
		    (specs[i]->flags & G_PARAM_CONSTRUCT_ONLY) != 0 ||
		    g_strv_contains(local, specs[i]->name))
			continue;
		json_object_set_string_member(settings, specs[i]->name, text);
	}

	return settings;
}

/* The credentials @client was configured with, wherever they are kept. */
static void
wire_client_secrets(GObject *client, GPtrArray *secrets)
{
	AiConfig *config = NULL;
	const gchar *key;

	if (AI_IS_CLIENT(client))
		config = ai_client_get_config(AI_CLIENT(client));
	else if (AI_IS_CLI_CLIENT(client))
		config = ai_cli_client_get_config(AI_CLI_CLIENT(client));

	if (config != NULL && AI_IS_PROVIDER(client))
	{
		key = ai_config_get_api_key(config,
			ai_provider_get_provider_type(AI_PROVIDER(client)));
		if (key != NULL)
			g_ptr_array_add(secrets, g_strdup(key));
	}

	if (AI_IS_CLI_CLIENT(client))
	{
		GHashTable *overlay =
			ai_cli_client_get_environment(AI_CLI_CLIENT(client));
		const gchar * const *base =
			ai_cli_client_get_base_environ(AI_CLI_CLIENT(client));
		GHashTableIter iter;
		gpointer name;
		gpointer value;
		guint i;

		if (overlay != NULL)
		{
			g_hash_table_iter_init(&iter, overlay);
			while (g_hash_table_iter_next(&iter, &name, &value))
				if (value != NULL && wire_name_is_secret(name))
					g_ptr_array_add(secrets, g_strdup(value));
		}
		for (i = 0; base != NULL && base[i] != NULL; i++)
		{
			const gchar *equals = strchr(base[i], '=');
			g_autofree gchar *variable = NULL;

			if (equals == NULL)
				continue;
			variable = g_strndup(base[i], equals - base[i]);
			if (wire_name_is_secret(variable))
				g_ptr_array_add(secrets, g_strdup(equals + 1));
		}
	}
}

/* DIR/wire-20270101-120000-claude-code-1234-1.jsonl */
static gchar *
wire_recorder_name(AiWireLog *self, const gchar *provider)
{
	static gint serial = 0;
	gint n = g_atomic_int_add(&serial, 1) + 1;
	g_autoptr(GDateTime) now = g_date_time_new_now_utc();
	g_autofree gchar *when = g_date_time_format(now, "%Y%m%d-%H%M%S");
	g_autofree gchar *name = NULL;

	if (self->file != NULL)
		return g_strdup(self->file);

	name = g_strdup_printf("wire-%s-%s-%d-%d.jsonl", when, provider,
	                       (gint)getpid(), n);

	return g_build_filename(self->directory, name, NULL);
}

static WireRecorder *
wire_recorder_new(AiWireLog *self, GObject *client)
{
	WireRecorder *recorder = g_new0(WireRecorder, 1);
	g_autoptr(GPtrArray) secrets = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GDateTime) now = g_date_time_new_now_utc();
	g_autofree gchar *created = g_date_time_format_iso8601(now);
	g_autofree gchar *version = NULL;
	g_autofree gchar *work_dir = NULL;
	const gchar *provider = wire_client_provider(client);
	const gchar *model = NULL;
	JsonObject *header = json_object_new();
	JsonObject *settings;

	settings = wire_client_settings(client, secrets);
	wire_client_secrets(client, secrets);
	g_ptr_array_add(secrets, NULL);

	if (AI_IS_CLI_CLIENT(client))
	{
		work_dir = g_strdup(ai_cli_client_get_working_directory(AI_CLI_CLIENT(client)));
		model = ai_cli_client_get_model(AI_CLI_CLIENT(client));
	}
	else if (AI_IS_CLIENT(client))
		model = ai_client_get_model(AI_CLIENT(client));
	if (work_dir == NULL)
		work_dir = g_get_current_dir();

	recorder->refs = 1;
	recorder->fd = -1;
	recorder->path = wire_recorder_name(self, provider);
	recorder->counted = self->file == NULL;
	recorder->max_files = self->max_files;
	recorder->max_bytes = self->max_bytes;
	recorder->began = g_get_monotonic_time();
	recorder->literals = wire_literals_new((const gchar * const *)secrets->pdata,
	                                       work_dir);
	g_ptr_array_sort(recorder->literals, wire_literal_compare);

	version = g_strdup_printf("%d.%d.%d", AI_VERSION_MAJOR, AI_VERSION_MINOR,
	                          AI_VERSION_MICRO);
	json_object_set_int_member(header, "wire", WIRE_FORMAT);
	json_object_set_string_member(header, "provider", provider);
	json_object_set_string_member(header, "source", "captured");
	json_object_set_string_member(header, "ai_glib", version);
	if (self->cli_version != NULL)
		json_object_set_string_member(header, "cli_version", self->cli_version);
	if (model != NULL)
		json_object_set_string_member(header, "model", model);
	json_object_set_string_member(header, "created", created);
	json_object_set_object_member(header, "settings", settings);

	/* DROPPED with no exchange is how the thread knows the header. */
	wire_push(recorder, NULL, AI_WIRE_DROPPED, -1, NULL, header, FALSE);

	return recorder;
}

/* The file @client is recorded in; made on first use.  NULL: it is not. */
static WireRecorder *
wire_recorder_for(GObject *client)
{
	WireRecorder *recorder;
	AiWireLog *log;

	g_mutex_lock(&wire_lock);
	recorder = g_object_get_qdata(client, wire_recorder_quark());
	if (recorder == NULL)
	{
		log = g_object_get_qdata(client, wire_log_quark());
		if (log == NULL)
			log = wire_default;
		if (log != NULL)
		{
			recorder = wire_recorder_new(log, client);
			g_object_set_qdata_full(client, wire_recorder_quark(), recorder,
			                        wire_recorder_unref);
		}
	}
	if (recorder != NULL)
		wire_recorder_ref(recorder);
	g_mutex_unlock(&wire_lock);

	return recorder;
}

/* A new exchange of @client's, hung on @subject.  Borrowed; NULL: off. */
static WireExchange *
wire_exchange_begin(GObject *client, GObject *subject)
{
	WireRecorder *recorder = wire_recorder_for(client);
	WireExchange *exchange;

	if (recorder == NULL)
		return NULL;

	exchange = g_new0(WireExchange, 1);
	exchange->refs = 1;
	exchange->recorder = recorder;
	exchange->number = (guint)g_atomic_int_add(&recorder->exchanges, 1) + 1;
	g_object_set_qdata_full(subject, wire_exchange_quark(), exchange,
	                        wire_exchange_unref);

	return exchange;
}

static WireExchange *
wire_exchange_of(gpointer subject)
{
	if ((ai_wire_state() & AI_WIRE_LOGGING) == 0 || subject == NULL)
		return NULL;
	return g_object_get_qdata(G_OBJECT(subject), wire_exchange_quark());
}

/* ── A stream that copies what is read ────────────────────────────── */

#define AI_TYPE_WIRE_TEE (ai_wire_tee_get_type())
G_DECLARE_FINAL_TYPE(AiWireTee, ai_wire_tee, AI, WIRE_TEE, GFilterInputStream)

struct _AiWireTee
{
	GFilterInputStream parent_instance;

	WireExchange *exchange;   /* nullable: only tracing */
	gint          buffer;
	SoupMessage  *message;    /* nullable; its end is the stream's */
	gboolean      over;
};

G_DEFINE_TYPE(AiWireTee, ai_wire_tee, G_TYPE_FILTER_INPUT_STREAM)

/* @got as a read returned it: bytes, 0 at the end, -1 for an error. */
static void
ai_wire_tee_saw(AiWireTee *self, const void *buffer, gssize got)
{
	if (got > 0)
	{
		if (self->exchange != NULL)
			wire_push_text(self->exchange, self->buffer, buffer, (gsize)got);
		return;
	}
	if (self->over)
		return;

	self->over = TRUE;
	if (self->exchange != NULL)
	{
		wire_push_flush(self->exchange, self->buffer);
		if (self->message != NULL && got == 0)
			wire_push(self->exchange->recorder, self->exchange, AI_WIRE_END, -1,
			          NULL, NULL, FALSE);
	}
	if (self->message != NULL && (ai_wire_state() & AI_WIRE_TRACING) != 0)
		ai_trace_note_response(self->message, got == 0);
}

static gssize
ai_wire_tee_read(
	GInputStream  *stream,
	void          *buffer,
	gsize          count,
	GCancellable  *cancellable,
	GError       **error
){
	gssize got = g_input_stream_read(
		g_filter_input_stream_get_base_stream(G_FILTER_INPUT_STREAM(stream)),
		buffer, count, cancellable, error);

	ai_wire_tee_saw(AI_WIRE_TEE(stream), buffer, got);
	return got;
}

static void
on_tee_read(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(GTask) task = user_data;
	GError *error = NULL;
	gssize got = g_input_stream_read_finish(G_INPUT_STREAM(source), result, &error);

	ai_wire_tee_saw(AI_WIRE_TEE(g_task_get_source_object(task)),
	                g_task_get_task_data(task), got);
	if (got < 0)
		g_task_return_error(task, error);
	else
		g_task_return_int(task, got);
}

/* Passed on, or the default would read in a thread of its own. */
static void
ai_wire_tee_read_async(
	GInputStream        *stream,
	void                *buffer,
	gsize                count,
	gint                 io_priority,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task = g_task_new(stream, cancellable, callback, user_data);

	/* The base stream answers a cancellation; do not answer it twice. */
	g_task_set_check_cancellable(task, FALSE);
	g_task_set_task_data(task, buffer, NULL);
	g_input_stream_read_async(
		g_filter_input_stream_get_base_stream(G_FILTER_INPUT_STREAM(stream)),
		buffer, count, io_priority, cancellable, on_tee_read, task);
}

static gssize
ai_wire_tee_read_finish(GInputStream *stream, GAsyncResult *result, GError **error)
{
	(void)stream;
	return g_task_propagate_int(G_TASK(result), error);
}

static void
on_tee_closed(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(GTask) task = user_data;
	GError *error = NULL;

	if (g_input_stream_close_finish(G_INPUT_STREAM(source), result, &error))
		g_task_return_boolean(task, TRUE);
	else
		g_task_return_error(task, error);
}

static void
ai_wire_tee_close_async(
	GInputStream        *stream,
	gint                 io_priority,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task = g_task_new(stream, cancellable, callback, user_data);

	g_task_set_check_cancellable(task, FALSE);
	g_input_stream_close_async(
		g_filter_input_stream_get_base_stream(G_FILTER_INPUT_STREAM(stream)),
		io_priority, cancellable, on_tee_closed, task);
}

static gboolean
ai_wire_tee_close_finish(GInputStream *stream, GAsyncResult *result, GError **error)
{
	(void)stream;
	return g_task_propagate_boolean(G_TASK(result), error);
}

static void
ai_wire_tee_dispose(GObject *object)
{
	AiWireTee *self = AI_WIRE_TEE(object);

	/* Given up on before its end: cancelled, or the answer was complete. */
	ai_wire_tee_saw(self, NULL, -1);
	g_clear_pointer(&self->exchange, wire_exchange_unref);
	g_clear_object(&self->message);

	G_OBJECT_CLASS(ai_wire_tee_parent_class)->dispose(object);
}

static void
ai_wire_tee_class_init(AiWireTeeClass *klass)
{
	GInputStreamClass *stream = G_INPUT_STREAM_CLASS(klass);

	G_OBJECT_CLASS(klass)->dispose = ai_wire_tee_dispose;
	stream->read_fn = ai_wire_tee_read;
	stream->read_async = ai_wire_tee_read_async;
	stream->read_finish = ai_wire_tee_read_finish;
	stream->close_async = ai_wire_tee_close_async;
	stream->close_finish = ai_wire_tee_close_finish;
}

static void
ai_wire_tee_init(AiWireTee *self)
{
	self->buffer = BUFFER_STDOUT;
}

static GInputStream *
ai_wire_tee_new(
	GInputStream *base,
	WireExchange *exchange,
	gint          buffer,
	SoupMessage  *message
){
	AiWireTee *self = g_object_new(AI_TYPE_WIRE_TEE, "base-stream", base, NULL);

	self->exchange = exchange != NULL ? wire_exchange_ref(exchange) : NULL;
	self->buffer = buffer;
	self->message = message != NULL ? g_object_ref(message) : NULL;

	return G_INPUT_STREAM(self);
}

/* ------------------------------------------------------------------ */
/* Hooks                                                               */
/* ------------------------------------------------------------------ */

void
ai_wire_spawned(
	GObject             *client,
	GSubprocess         *process,
	const gchar * const *argv,
	gint64               began
){
	gint state = ai_wire_state();
	WireExchange *exchange;
	GOutputStream *input;
	JsonObject *fields;
	JsonArray *words;
	g_autofree gchar *program = NULL;
	gboolean secret = FALSE;
	guint i;

	if (G_LIKELY(state == 0) || argv == NULL || argv[0] == NULL)
		return;

	program = g_path_get_basename(argv[0]);
	if ((state & AI_WIRE_TRACING) != 0)
		ai_trace_note_spawned(client, process, program, began);
	if ((state & AI_WIRE_LOGGING) == 0 || process == NULL)
		return;

	exchange = wire_exchange_begin(client, G_OBJECT(process));
	if (exchange == NULL)
		return;
	input = g_subprocess_get_stdin_pipe(process);
	if (input != NULL)
		g_object_set_qdata_full(G_OBJECT(input), wire_exchange_quark(),
		                        wire_exchange_ref(exchange), wire_exchange_unref);

	/* The program by its name: where it is installed is nobody's business. */
	words = json_array_new();
	json_array_add_string_element(words, program);
	for (i = 1; argv[i] != NULL; i++)
	{
		const gchar *word = argv[i];

		json_array_add_string_element(words, secret ? REDACTED : word);
		while (*word == '-')
			word++;
		secret = word != argv[i] && wire_name_is_secret(word);
	}
	fields = json_object_new();
	json_object_set_array_member(fields, "argv", words);
	wire_push(exchange->recorder, exchange, AI_WIRE_SPAWN, -1, NULL, fields, FALSE);
}

/* The recording goes on: one exchange holds every turn of a process. */
void
ai_wire_reused(GObject *client)
{
	if (G_UNLIKELY((ai_wire_state() & AI_WIRE_TRACING) != 0))
		ai_trace_note_reused(client);
}

void
ai_wire_prompt(GSubprocess *process, const gchar *text)
{
	WireExchange *exchange = wire_exchange_of(process);

	if (G_LIKELY(exchange == NULL) || g_subprocess_get_stdin_pipe(process) == NULL)
		return;
	if (text != NULL)
		wire_push_text(exchange, BUFFER_STDIN, text, strlen(text));
	wire_push_flush(exchange, BUFFER_STDIN);
	wire_push(exchange->recorder, exchange, AI_WIRE_STDIN_EOF, -1, NULL, NULL, FALSE);
}

void
ai_wire_stdin(GOutputStream *pipe, const gchar *text)
{
	WireExchange *exchange = wire_exchange_of(pipe);

	if (G_UNLIKELY(exchange != NULL) && text != NULL)
		wire_push_text(exchange, BUFFER_STDIN, text, strlen(text));
}

void
ai_wire_stdin_eof(GOutputStream *pipe)
{
	WireExchange *exchange = wire_exchange_of(pipe);

	if (G_LIKELY(exchange == NULL))
		return;
	wire_push_flush(exchange, BUFFER_STDIN);
	wire_push(exchange->recorder, exchange, AI_WIRE_STDIN_EOF, -1, NULL, NULL, FALSE);
}

GInputStream *
ai_wire_stdout(GSubprocess *process, GInputStream *stream)
{
	WireExchange *exchange = wire_exchange_of(process);
	GInputStream *tee;

	if (G_LIKELY(exchange == NULL) || stream == NULL)
		return stream;

	tee = ai_wire_tee_new(stream, exchange, BUFFER_STDOUT, NULL);
	g_object_set_data_full(G_OBJECT(process), "ai-wire-tee", tee, g_object_unref);

	return tee;
}

void
ai_wire_stderr(GSubprocess *process, const gchar *data, gsize length)
{
	WireExchange *exchange = wire_exchange_of(process);

	if (G_UNLIKELY(exchange != NULL))
		wire_push_text(exchange, BUFFER_STDERR, data, length);
}

void
ai_wire_exited(
	GSubprocess *process,
	const gchar *stdout_text,
	const gchar *stderr_text
){
	WireExchange *exchange;
	JsonObject *fields;

	if (G_LIKELY(ai_wire_state() == 0))
		return;
	if ((ai_wire_state() & AI_WIRE_TRACING) != 0)
		ai_trace_note_exited(process, stdout_text != NULL);

	exchange = wire_exchange_of(process);
	if (exchange == NULL || !g_atomic_int_compare_and_exchange(&exchange->ended, 0, 1))
		return;

	if (stdout_text != NULL)
	{
		wire_push_text(exchange, BUFFER_STDOUT, stdout_text, strlen(stdout_text));
		wire_push_flush(exchange, BUFFER_STDOUT);
	}
	if (stderr_text != NULL)
		wire_push_text(exchange, BUFFER_STDERR, stderr_text, strlen(stderr_text));
	wire_push_flush(exchange, BUFFER_STDERR);

	fields = json_object_new();
	if (g_subprocess_get_if_signaled(process))
		json_object_set_int_member(fields, "signal", g_subprocess_get_term_sig(process));
	else if (g_subprocess_get_if_exited(process))
		json_object_set_int_member(fields, "status", g_subprocess_get_exit_status(process));
	wire_push(exchange->recorder, exchange, AI_WIRE_EXIT, -1, NULL, fields, FALSE);
}

void
ai_wire_stream_over(GObject *client, const GError *error)
{
	if (G_UNLIKELY((ai_wire_state() & AI_WIRE_TRACING) != 0))
		ai_trace_note_stream_over(client, error);
}

/*
 * The headers worth keeping.  Everything else is named and its value
 * dropped: a header nobody thought of is more likely to hold something
 * private than something a replay needs.
 */
static JsonObject *
wire_headers(SoupMessageHeaders *headers)
{
	static const gchar *const keep[] = {
		"content-type", "accept", "anthropic-version", "anthropic-beta",
		"retry-after", NULL
	};
	JsonObject *object = json_object_new();
	SoupMessageHeadersIter iter;
	const gchar *name;
	const gchar *value;

	soup_message_headers_iter_init(&iter, headers);
	while (soup_message_headers_iter_next(&iter, &name, &value))
	{
		g_autofree gchar *lower = g_ascii_strdown(name, -1);

		if (g_str_equal(lower, "host") || g_str_equal(lower, "date"))
			continue;
		json_object_set_string_member(object, lower,
			g_strv_contains(keep, lower) ? value : REDACTED);
	}

	return object;
}

void
ai_wire_http_request(GObject *client, SoupMessage *message, GBytes *body)
{
	gint state = ai_wire_state();
	WireExchange *exchange;
	JsonObject *fields;
	GUri *uri;

	if (G_LIKELY(state == 0) || message == NULL)
		return;
	if ((state & AI_WIRE_TRACING) != 0)
		ai_trace_note_request(client, message);
	if ((state & AI_WIRE_LOGGING) == 0)
		return;

	exchange = wire_exchange_begin(client, G_OBJECT(message));
	if (exchange == NULL)
		return;

	uri = soup_message_get_uri(message);
	fields = json_object_new();
	json_object_set_string_member(fields, "method", soup_message_get_method(message));
	/* The path only: the host may be somebody's own. */
	json_object_set_string_member(fields, "path", g_uri_get_path(uri));
	if (g_uri_get_query(uri) != NULL)
	{
		g_autofree gchar *query = g_strconcat("?", g_uri_get_query(uri), NULL);

		json_object_set_string_member(fields, "query", query);
	}
	json_object_set_object_member(fields, "headers",
		wire_headers(soup_message_get_request_headers(message)));
	wire_push(exchange->recorder, exchange, AI_WIRE_REQUEST, -1,
	          body != NULL ? g_bytes_ref(body) : NULL, fields, FALSE);
}

static void
wire_push_response(WireExchange *exchange, SoupMessage *message)
{
	JsonObject *fields = json_object_new();

	const gchar *type = soup_message_headers_get_one(
		soup_message_get_response_headers(message), "Content-Type");

	json_object_set_int_member(fields, "status", soup_message_get_status(message));
	if (type != NULL)
		json_object_set_string_member(fields, "content_type", type);
	json_object_set_object_member(fields, "headers",
		wire_headers(soup_message_get_response_headers(message)));
	wire_push(exchange->recorder, exchange, AI_WIRE_RESPONSE, -1, NULL, fields, FALSE);
}

void
ai_wire_http_response(SoupMessage *message, GBytes *body)
{
	WireExchange *exchange;

	if (G_LIKELY(ai_wire_state() == 0) || message == NULL)
		return;
	if ((ai_wire_state() & AI_WIRE_TRACING) != 0)
		ai_trace_note_response(message, body != NULL);

	exchange = wire_exchange_of(message);
	if (exchange == NULL || body == NULL)
		return;

	wire_push_response(exchange, message);
	wire_push(exchange->recorder, exchange, AI_WIRE_BODY, BUFFER_BODY,
	          g_bytes_ref(body), NULL, TRUE);
	wire_push(exchange->recorder, exchange, AI_WIRE_END, -1, NULL, NULL, FALSE);
}

void
ai_wire_http_stream(SoupMessage *message, GInputStream **stream)
{
	WireExchange *exchange;
	GInputStream *tee;

	if (G_LIKELY(ai_wire_state() == 0) || message == NULL)
		return;
	if (*stream == NULL)
	{
		if ((ai_wire_state() & AI_WIRE_TRACING) != 0)
			ai_trace_note_response(message, FALSE);
		return;
	}

	if ((ai_wire_state() & AI_WIRE_TRACING) != 0)
		ai_trace_note_status(message);
	exchange = wire_exchange_of(message);
	if (exchange != NULL)
		wire_push_response(exchange, message);
	tee = ai_wire_tee_new(*stream, exchange, BUFFER_BODY, message);
	g_object_unref(*stream);
	*stream = tee;
}

/* ------------------------------------------------------------------ */
/* AiWireLog: the object                                               */
/* ------------------------------------------------------------------ */

static void
ai_wire_log_finalize(GObject *object)
{
	AiWireLog *self = AI_WIRE_LOG(object);

	g_free(self->directory);
	g_free(self->file);
	g_free(self->cli_version);

	G_OBJECT_CLASS(ai_wire_log_parent_class)->finalize(object);
}

static void
ai_wire_log_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	AiWireLog *self = AI_WIRE_LOG(object);

	switch (prop_id)
	{
	case PROP_DIRECTORY:
		g_value_set_string(value, self->directory);
		break;
	case PROP_FILE:
		g_value_set_string(value, self->file);
		break;
	case PROP_CLI_VERSION:
		g_value_set_string(value, self->cli_version);
		break;
	case PROP_MAX_BYTES:
		g_value_set_int64(value, self->max_bytes);
		break;
	case PROP_MAX_FILES:
		g_value_set_uint(value, self->max_files);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
ai_wire_log_set_property(
	GObject      *object,
	guint         prop_id,
	const GValue *value,
	GParamSpec   *pspec
){
	AiWireLog *self = AI_WIRE_LOG(object);

	switch (prop_id)
	{
	case PROP_DIRECTORY:
		g_free(self->directory);
		self->directory = g_value_dup_string(value);
		break;
	case PROP_FILE:
		g_free(self->file);
		self->file = g_value_dup_string(value);
		break;
	case PROP_CLI_VERSION:
		g_free(self->cli_version);
		self->cli_version = g_value_dup_string(value);
		break;
	case PROP_MAX_BYTES:
		self->max_bytes = g_value_get_int64(value);
		break;
	case PROP_MAX_FILES:
		self->max_files = g_value_get_uint(value);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
ai_wire_log_class_init(AiWireLogClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->finalize = ai_wire_log_finalize;
	object_class->get_property = ai_wire_log_get_property;
	object_class->set_property = ai_wire_log_set_property;

	/**
	 * AiWireLog:directory:
	 *
	 * Where recordings go, one file per client.  Created with mode 0700
	 * if it does not exist; each file has mode 0600.
	 *
	 * Since: 0.32.0
	 */
	properties[PROP_DIRECTORY] =
		g_param_spec_string("directory", "Directory", "Where recordings go", NULL,
		                    G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY |
		                    G_PARAM_STATIC_STRINGS);
	/**
	 * AiWireLog:file:
	 *
	 * The one file to record to instead of a name in
	 * #AiWireLog:directory.  It must not exist yet.  Use it for a log
	 * attached to a single client.
	 *
	 * Since: 0.32.0
	 */
	properties[PROP_FILE] =
		g_param_spec_string("file", "File", "The one file to record to", NULL,
		                    G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY |
		                    G_PARAM_STATIC_STRINGS);
	/**
	 * AiWireLog:cli-version:
	 *
	 * The version of the CLI being recorded, for the header.  The log does
	 * not ask for it: that would be another process.
	 *
	 * Since: 0.32.0
	 */
	properties[PROP_CLI_VERSION] =
		g_param_spec_string("cli-version", "CLI version",
		                    "The version of the CLI being recorded", NULL,
		                    G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
	/**
	 * AiWireLog:max-bytes:
	 *
	 * The size at which one recording stops, with a last record that says
	 * so.
	 *
	 * Since: 0.32.0
	 */
	properties[PROP_MAX_BYTES] =
		g_param_spec_int64("max-bytes", "Max bytes",
		                   "The size at which one recording stops",
		                   1024, G_MAXINT64, WIRE_DEFAULT_MAX_BYTES,
		                   G_PARAM_READWRITE | G_PARAM_CONSTRUCT |
		                   G_PARAM_STATIC_STRINGS);
	/**
	 * AiWireLog:max-files:
	 *
	 * How many recordings #AiWireLog:directory may hold.  At that number
	 * nothing more is recorded: old recordings are somebody's evidence, so
	 * they are never removed to make room.
	 *
	 * Since: 0.32.0
	 */
	properties[PROP_MAX_FILES] =
		g_param_spec_uint("max-files", "Max files",
		                  "How many recordings the directory may hold",
		                  1, G_MAXUINT, WIRE_DEFAULT_MAX_FILES,
		                  G_PARAM_READWRITE | G_PARAM_CONSTRUCT |
		                  G_PARAM_STATIC_STRINGS);

	g_object_class_install_properties(object_class, N_PROPS, properties);
}

static void
ai_wire_log_init(AiWireLog *self)
{
	self->max_bytes = WIRE_DEFAULT_MAX_BYTES;
	self->max_files = WIRE_DEFAULT_MAX_FILES;
}

/**
 * ai_wire_log_new:
 * @directory: where recordings go
 *
 * Creates a log that records each client it is given to in a file of its
 * own in @directory.  Nothing is recorded until it is attached to a client
 * with ai_wire_log_attach() or made the default.
 *
 * Returns: (transfer full): a new #AiWireLog
 *
 * Since: 0.32.0
 */
AiWireLog *
ai_wire_log_new(const gchar *directory)
{
	g_return_val_if_fail(directory != NULL, NULL);

	return g_object_new(AI_TYPE_WIRE_LOG, "directory", directory, NULL);
}

/**
 * ai_wire_log_new_for_file:
 * @path: the file to create
 *
 * Creates a log for one client, recorded in @path.
 *
 * Returns: (transfer full): a new #AiWireLog
 *
 * Since: 0.32.0
 */
AiWireLog *
ai_wire_log_new_for_file(const gchar *path)
{
	g_return_val_if_fail(path != NULL, NULL);

	return g_object_new(AI_TYPE_WIRE_LOG, "file", path, NULL);
}

/**
 * ai_wire_log_get_default:
 *
 * Gets the log every client without one of its own is recorded in.  It is
 * %NULL unless the program set one or AI_GLIB_WIRE_LOG names a directory.
 *
 * Returns: (transfer none) (nullable): the default log
 *
 * Since: 0.32.0
 */
AiWireLog *
ai_wire_log_get_default(void)
{
	AiWireLog *log;

	ai_wire_state_decide();
	g_mutex_lock(&wire_lock);
	log = wire_default;
	g_mutex_unlock(&wire_lock);

	return log;
}

/* Whether a client was ever given a log of its own. */
static gint wire_attached = 0;

/**
 * ai_wire_log_set_default:
 * @self: (nullable): the log, or %NULL to record nothing by default
 *
 * Sets the log for every client without one of its own.  A client that has
 * begun recording goes on in the file it has.
 *
 * Since: 0.32.0
 */
void
ai_wire_log_set_default(AiWireLog *self)
{
	g_return_if_fail(self == NULL || AI_IS_WIRE_LOG(self));

	ai_wire_state_decide();
	g_mutex_lock(&wire_lock);
	g_set_object(&wire_default, self);
	g_mutex_unlock(&wire_lock);
	ai_wire_state_set(AI_WIRE_LOGGING,
	                  self != NULL || g_atomic_int_get(&wire_attached));
}

/**
 * ai_wire_log_attach:
 * @self: an #AiWireLog
 * @client: the provider to record
 *
 * Records everything @client exchanges from its next turn on.
 *
 * Since: 0.32.0
 */
void
ai_wire_log_attach(AiWireLog *self, GObject *client)
{
	g_return_if_fail(AI_IS_WIRE_LOG(self));
	g_return_if_fail(G_IS_OBJECT(client));

	g_mutex_lock(&wire_lock);
	g_object_set_qdata_full(client, wire_log_quark(), g_object_ref(self),
	                        g_object_unref);
	g_object_set_qdata(client, wire_recorder_quark(), NULL);
	g_mutex_unlock(&wire_lock);
	g_atomic_int_set(&wire_attached, 1);
	ai_wire_state_set(AI_WIRE_LOGGING, TRUE);
}

/**
 * ai_wire_log_get_directory:
 * @self: an #AiWireLog
 *
 * Gets where recordings go.
 *
 * Returns: (transfer none) (nullable): the directory
 *
 * Since: 0.32.0
 */
const gchar *
ai_wire_log_get_directory(AiWireLog *self)
{
	g_return_val_if_fail(AI_IS_WIRE_LOG(self), NULL);

	return self->directory;
}

/**
 * ai_wire_log_dup_path:
 * @self: an #AiWireLog
 * @client: a provider
 *
 * Gets the file @client is being recorded in.  It is chosen with the first
 * thing the client sends.
 *
 * Returns: (transfer full) (nullable): the path, or %NULL before that
 *
 * Since: 0.32.0
 */
gchar *
ai_wire_log_dup_path(AiWireLog *self, GObject *client)
{
	WireRecorder *recorder;
	gchar *path;

	g_return_val_if_fail(AI_IS_WIRE_LOG(self), NULL);
	g_return_val_if_fail(G_IS_OBJECT(client), NULL);

	g_mutex_lock(&wire_lock);
	recorder = g_object_get_qdata(client, wire_recorder_quark());
	path = recorder != NULL ? g_strdup(recorder->path) : NULL;
	g_mutex_unlock(&wire_lock);

	return path;
}

/**
 * ai_wire_log_note_turn:
 * @self: an #AiWireLog
 * @client: the provider about to be asked
 * @prompt: what it is asked
 * @system_prompt: (nullable): the system prompt
 * @streaming: whether the answer will be streamed
 *
 * Writes down what the caller asked for.  The wire holds only what a
 * provider made of it, so a recording without this can be read but its
 * requests cannot be checked when it is replayed.
 *
 * Since: 0.32.0
 */
void
ai_wire_log_note_turn(
	AiWireLog   *self,
	GObject     *client,
	const gchar *prompt,
	const gchar *system_prompt,
	gboolean     streaming
){
	WireRecorder *recorder;
	JsonObject *fields;

	g_return_if_fail(AI_IS_WIRE_LOG(self));
	g_return_if_fail(G_IS_OBJECT(client));
	g_return_if_fail(prompt != NULL);

	recorder = wire_recorder_for(client);
	if (recorder == NULL)
		return;

	fields = json_object_new();
	if (system_prompt != NULL)
		json_object_set_string_member(fields, "system", system_prompt);
	json_object_set_boolean_member(fields, "stream", streaming);
	wire_push(recorder, NULL, AI_WIRE_TURN, -1,
	          g_bytes_new(prompt, strlen(prompt)), fields, FALSE);
	wire_recorder_unref(recorder);
}

/**
 * ai_wire_log_flush:
 * @self: an #AiWireLog
 * @timeout_ms: how long to wait
 *
 * Waits until what was recorded so far is in its file.  Blocks, so it is
 * for a program about to read the file or exit, not for a main loop.
 *
 * Returns: %FALSE if it was not done in time
 *
 * Since: 0.32.0
 */
gboolean
ai_wire_log_flush(AiWireLog *self, guint timeout_ms)
{
	g_return_val_if_fail(AI_IS_WIRE_LOG(self), FALSE);

	return ai_log_sink_flush(ai_log_sink_get(AI_LOG_SINK_FILE), timeout_ms);
}

/* ------------------------------------------------------------------ */
/* Reading one back                                                    */
/* ------------------------------------------------------------------ */

static const gchar *const wire_kind_names[] = {
	"turn", "spawn", "stdin", "stdin-eof", "stdout", "stderr", "exit",
	"request", "response", "body", "end", "dropped"
};

/**
 * ai_wire_kind_to_string:
 * @kind: an #AiWireKind
 *
 * Gets the word a recording uses for @kind.
 *
 * Returns: (transfer none): the word
 *
 * Since: 0.32.0
 */
const gchar *
ai_wire_kind_to_string(AiWireKind kind)
{
	g_return_val_if_fail((guint)kind < G_N_ELEMENTS(wire_kind_names), "unknown");

	return wire_kind_names[kind];
}

typedef struct
{
	AiWireKind  kind;
	guint       exchange;
	gint64      offset;
	JsonNode   *node;
	gchar      *text;
} WireRecord;

struct _AiWireRecording
{
	GObject    parent_instance;

	JsonNode  *header;
	GPtrArray *records;      /* WireRecord */
	guint      exchanges;
};

/**
 * AiWireRecording:
 *
 * A recording that was read back.
 */
G_DEFINE_TYPE(AiWireRecording, ai_wire_recording, G_TYPE_OBJECT)

static void
wire_record_free(gpointer data)
{
	WireRecord *record = data;

	json_node_unref(record->node);
	g_free(record->text);
	g_free(record);
}

static void
ai_wire_recording_finalize(GObject *object)
{
	AiWireRecording *self = AI_WIRE_RECORDING(object);

	g_clear_pointer(&self->header, json_node_unref);
	g_ptr_array_unref(self->records);

	G_OBJECT_CLASS(ai_wire_recording_parent_class)->finalize(object);
}

static void
ai_wire_recording_class_init(AiWireRecordingClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = ai_wire_recording_finalize;
}

static void
ai_wire_recording_init(AiWireRecording *self)
{
	self->records = g_ptr_array_new_with_free_func(wire_record_free);
}

/* What a record says: its text, or for a spawn its command line. */
static gchar *
wire_record_text(AiWireKind kind, JsonObject *object)
{
	JsonArray *argv = ai_json_get_array(object, "argv");
	GString *line;
	guint i;

	if (kind != AI_WIRE_SPAWN || argv == NULL)
		return g_strdup(ai_json_get_string(object, "text", NULL));

	line = g_string_new(NULL);
	for (i = 0; i < json_array_get_length(argv); i++)
	{
		const gchar *word = ai_json_array_get_string(argv, i, NULL);
		g_autofree gchar *quoted = NULL;

		if (word == NULL)
			continue;
		if (word[0] != '\0' && strpbrk(word, " \t\n\"'\\$`*?[](){}<>|&;#~") == NULL)
			quoted = g_strdup(word);
		else
			quoted = g_shell_quote(word);
		g_string_append_printf(line, "%s%s", line->len > 0 ? " " : "", quoted);
	}

	return g_string_free(line, FALSE);
}

/* The bytes of @path: a regular file of a size worth reading. */
static gchar *
wire_read_file(const gchar *path, gsize *length, GError **error)
{
	g_autoptr(GMappedFile) mapped = NULL;
	struct stat info;
	gint fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
	GString *data;
	gchar chunk[16384];
	gssize got = 0;

	if (fd < 0 || fstat(fd, &info) != 0)
	{
		g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(errno),
		            "Cannot read %s: %s", path, g_strerror(errno));
		if (fd >= 0)
			close(fd);
		return NULL;
	}
	if (!S_ISREG(info.st_mode) || info.st_size > WIRE_MAX_FILE)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		            S_ISREG(info.st_mode) ? "%s is too large to be a recording"
		                                  : "%s is not a regular file", path);
		close(fd);
		return NULL;
	}

	data = g_string_new(NULL);
	while (data->len <= (gsize)WIRE_MAX_FILE)
	{
		got = read(fd, chunk, sizeof chunk);
		if (got < 0 && errno == EINTR)
			continue;
		if (got <= 0)
			break;
		g_string_append_len(data, chunk, got);
	}
	close(fd);
	*length = data->len;

	return g_string_free(data, FALSE);
}

/**
 * ai_wire_recording_new_from_file:
 * @path: a file an #AiWireLog wrote, or one written by hand
 * @error: return location for a #GError
 *
 * Reads a recording.  A line that is not a record is an error naming the
 * line, not something to step over: a replay of half a recording would
 * look like a provider that broke.
 *
 * Returns: (transfer full) (nullable): the recording
 *
 * Since: 0.32.0
 */
AiWireRecording *
ai_wire_recording_new_from_file(const gchar *path, GError **error)
{
	g_autoptr(AiWireRecording) self = NULL;
	g_autofree gchar *data = NULL;
	g_auto(GStrv) lines = NULL;
	gsize length = 0;
	guint i;

	g_return_val_if_fail(path != NULL, NULL);

	data = wire_read_file(path, &length, error);
	if (data == NULL)
		return NULL;
	if (!g_utf8_validate(data, (gssize)length, NULL))
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		            "%s is not a recording: it is not UTF-8 text", path);
		return NULL;
	}

	self = g_object_new(AI_TYPE_WIRE_RECORDING, NULL);
	lines = g_strsplit(data, "\n", -1);

	for (i = 0; lines[i] != NULL; i++)
	{
		g_autoptr(JsonParser) parser = NULL;
		JsonObject *object = NULL;
		const gchar *kind;
		WireRecord *record;
		guint k;

		if (lines[i][0] == '\0')
			continue;
		parser = json_parser_new();
		if (json_parser_load_from_data(parser, lines[i], -1, NULL))
			object = ai_json_root_object(parser);

		if (self->header == NULL)
		{
			if (object == NULL || ai_json_get_int(object, "wire", 0) < 1 ||
			    ai_json_get_string(object, "provider", NULL) == NULL)
			{
				g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
				            "%s is not a recording: line %u is not a header",
				            path, i + 1);
				return NULL;
			}
			if (ai_json_get_int(object, "wire", 0) > WIRE_FORMAT)
			{
				g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
				            "%s was written by a newer ai-glib (format %d, this is %d)",
				            path, (gint)ai_json_get_int(object, "wire", 0), WIRE_FORMAT);
				return NULL;
			}
			self->header = json_node_copy(json_parser_get_root(parser));
			continue;
		}

		kind = ai_json_get_string(object, "kind", NULL);
		for (k = 0; k < G_N_ELEMENTS(wire_kind_names); k++)
			if (g_strcmp0(kind, wire_kind_names[k]) == 0)
				break;
		if (k == G_N_ELEMENTS(wire_kind_names))
		{
			g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
			            "%s: line %u is not a record", path, i + 1);
			return NULL;
		}

		record = g_new0(WireRecord, 1);
		record->kind = (AiWireKind)k;
		record->exchange = (guint)CLAMP(ai_json_get_int(object, "n", 0), 0, G_MAXINT);
		record->offset = ai_json_get_int(object, "t", 0);
		record->node = json_node_copy(json_parser_get_root(parser));
		record->text = wire_record_text(record->kind, object);
		g_ptr_array_add(self->records, record);
		self->exchanges = MAX(self->exchanges, record->exchange);
	}

	if (self->header == NULL)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		            "%s is not a recording: it is empty", path);
		return NULL;
	}

	return (AiWireRecording *)g_steal_pointer(&self);
}

/**
 * ai_wire_recording_get_provider:
 * @self: an #AiWireRecording
 *
 * Gets the provider's canonical name, as ai_provider_factory_new_from_string()
 * takes it.
 *
 * Returns: (transfer none): the provider
 *
 * Since: 0.32.0
 */
const gchar *
ai_wire_recording_get_provider(AiWireRecording *self)
{
	return ai_wire_recording_get_header(self, "provider");
}

/**
 * ai_wire_recording_get_header:
 * @self: an #AiWireRecording
 * @name: a member of the header, such as `cli_version` or `source`
 *
 * Gets one string of the header.
 *
 * Returns: (transfer none) (nullable): its value
 *
 * Since: 0.32.0
 */
const gchar *
ai_wire_recording_get_header(AiWireRecording *self, const gchar *name)
{
	g_return_val_if_fail(AI_IS_WIRE_RECORDING(self), NULL);
	g_return_val_if_fail(name != NULL, NULL);

	return ai_json_get_string(json_node_get_object(self->header), name, NULL);
}

/**
 * ai_wire_recording_dup_settings:
 * @self: an #AiWireRecording
 *
 * Gets the client properties that were not at their default, each as
 * `NAME=VALUE`, which is what `ai --set` takes.
 *
 * Returns: (transfer full) (element-type utf8): the settings
 *
 * Since: 0.32.0
 */
GList *
ai_wire_recording_dup_settings(AiWireRecording *self)
{
	JsonObject *settings;
	g_autoptr(GList) names = NULL;
	GList *out = NULL;
	GList *l;

	g_return_val_if_fail(AI_IS_WIRE_RECORDING(self), NULL);

	settings = ai_json_get_object(json_node_get_object(self->header), "settings");
	if (settings == NULL)
		return NULL;

	names = json_object_get_members(settings);
	for (l = names; l != NULL; l = l->next)
	{
		const gchar *value = ai_json_get_string(settings, l->data, NULL);

		if (value != NULL)
			out = g_list_prepend(out, g_strdup_printf("%s=%s",
			                                         (const gchar *)l->data, value));
	}

	return g_list_reverse(out);
}

/**
 * ai_wire_recording_get_n_records:
 * @self: an #AiWireRecording
 *
 * Returns: how many records there are
 *
 * Since: 0.32.0
 */
guint
ai_wire_recording_get_n_records(AiWireRecording *self)
{
	g_return_val_if_fail(AI_IS_WIRE_RECORDING(self), 0);

	return self->records->len;
}

/**
 * ai_wire_recording_get_n_exchanges:
 * @self: an #AiWireRecording
 *
 * Returns: how many processes or requests there are
 *
 * Since: 0.32.0
 */
guint
ai_wire_recording_get_n_exchanges(AiWireRecording *self)
{
	g_return_val_if_fail(AI_IS_WIRE_RECORDING(self), 0);

	return self->exchanges;
}

/**
 * ai_wire_recording_get_record:
 * @self: an #AiWireRecording
 * @index: which record
 * @kind: (out) (optional): what it is
 * @exchange: (out) (optional): the process or request it belongs to, from
 *   1; 0 for one that belongs to none
 * @offset_us: (out) (optional): microseconds since the recording began
 * @text: (out) (optional) (nullable) (transfer none): the line, or for a
 *   spawn the command line
 *
 * Reads one record.
 *
 * Returns: %FALSE if there is no such record
 *
 * Since: 0.32.0
 */
gboolean
ai_wire_recording_get_record(
	AiWireRecording  *self,
	guint             index,
	AiWireKind       *kind,
	guint            *exchange,
	gint64           *offset_us,
	const gchar     **text
){
	WireRecord *record;

	g_return_val_if_fail(AI_IS_WIRE_RECORDING(self), FALSE);

	if (index >= self->records->len)
		return FALSE;
	record = g_ptr_array_index(self->records, index);
	if (kind != NULL)
		*kind = record->kind;
	if (exchange != NULL)
		*exchange = record->exchange;
	if (offset_us != NULL)
		*offset_us = record->offset;
	if (text != NULL)
		*text = record->text;

	return TRUE;
}

/**
 * ai_wire_recording_get_record_field:
 * @self: an #AiWireRecording
 * @index: which record
 * @name: a member of it, such as `method` or `system`
 *
 * Returns: (transfer none) (nullable): that member, when it is a string
 *
 * Since: 0.32.0
 */
const gchar *
ai_wire_recording_get_record_field(
	AiWireRecording *self,
	guint            index,
	const gchar     *name
){
	WireRecord *record;

	g_return_val_if_fail(AI_IS_WIRE_RECORDING(self), NULL);

	if (index >= self->records->len)
		return NULL;
	record = g_ptr_array_index(self->records, index);

	return ai_json_get_string(json_node_get_object(record->node), name, NULL);
}

/**
 * ai_wire_recording_get_record_number:
 * @self: an #AiWireRecording
 * @index: which record
 * @name: a member of it, such as `status`, `signal` or `stream`
 * @fallback: the answer when it has none
 *
 * Returns: that member; 1 and 0 for a boolean
 *
 * Since: 0.32.0
 */
gint64
ai_wire_recording_get_record_number(
	AiWireRecording *self,
	guint            index,
	const gchar     *name,
	gint64           fallback
){
	WireRecord *record;
	JsonObject *object;
	JsonNode *node;

	g_return_val_if_fail(AI_IS_WIRE_RECORDING(self), fallback);

	if (index >= self->records->len)
		return fallback;
	record = g_ptr_array_index(self->records, index);
	object = json_node_get_object(record->node);
	node = ai_json_get_node(object, name);
	if (node != NULL && JSON_NODE_HOLDS_VALUE(node) &&
	    json_node_get_value_type(node) == G_TYPE_BOOLEAN)
		return ai_json_get_boolean(object, name, FALSE) ? 1 : 0;

	return ai_json_get_int(object, name, fallback);
}

/**
 * ai_wire_recording_sanitize:
 * @self: an #AiWireRecording
 * @secrets: (nullable) (array zero-terminated=1): more strings to remove
 *
 * Redacts the recording again, in memory: with today's rules, and with
 * strings only its owner knows are private.  Use it on a recording made by
 * an older version or written by hand, before giving it to anybody.
 *
 * Returns: how many records changed, the header included
 *
 * Since: 0.32.0
 */
guint
ai_wire_recording_sanitize(
	AiWireRecording     *self,
	const gchar * const *secrets
){
	g_autoptr(GPtrArray) literals = NULL;
	guint changed = 0;
	guint i;

	g_return_val_if_fail(AI_IS_WIRE_RECORDING(self), 0);

	literals = wire_literals_new(secrets, NULL);
	g_ptr_array_sort(literals, wire_literal_compare);

	if (wire_redact_node(literals, self->header))
		changed++;
	for (i = 0; i < self->records->len; i++)
	{
		WireRecord *record = g_ptr_array_index(self->records, i);

		if (!wire_redact_node(literals, record->node))
			continue;
		changed++;
		g_free(record->text);
		record->text = wire_record_text(record->kind,
		                                json_node_get_object(record->node));
	}

	return changed;
}

/**
 * ai_wire_recording_save:
 * @self: an #AiWireRecording
 * @path: where to write it
 * @error: return location for a #GError
 *
 * Writes the recording, atomically and with mode 0600.
 *
 * Returns: %TRUE on success
 *
 * Since: 0.32.0
 */
gboolean
ai_wire_recording_save(
	AiWireRecording  *self,
	const gchar      *path,
	GError          **error
){
	g_autoptr(GString) out = NULL;
	guint i;

	g_return_val_if_fail(AI_IS_WIRE_RECORDING(self), FALSE);
	g_return_val_if_fail(path != NULL, FALSE);

	out = g_string_new(NULL);
	{
		g_autofree gchar *line = json_to_string(self->header, FALSE);

		g_string_append_printf(out, "%s\n", line);
	}
	for (i = 0; i < self->records->len; i++)
	{
		WireRecord *record = g_ptr_array_index(self->records, i);
		g_autofree gchar *line = json_to_string(record->node, FALSE);

		g_string_append_printf(out, "%s\n", line);
	}

	/* GLib gives the new file the mode of the one it replaces. */
	if (g_file_test(path, G_FILE_TEST_IS_REGULAR))
		g_chmod(path, 0600);

	return g_file_set_contents_full(path, out->str, (gssize)out->len,
	                                G_FILE_SET_CONTENTS_CONSISTENT, 0600, error);
}

/**
 * ai_wire_recording_dup_description:
 * @self: an #AiWireRecording
 *
 * Describes the recording for a person: the header, then a line per
 * record with its time, its process or request and its direction.
 *
 * Returns: (transfer full): the text
 *
 * Since: 0.32.0
 */
gchar *
ai_wire_recording_dup_description(AiWireRecording *self)
{
	static const struct { AiWireKind kind; const gchar *mark; } marks[] = {
		{ AI_WIRE_TURN, "turn" }, { AI_WIRE_SPAWN, "  $" },
		{ AI_WIRE_STDIN, "  >" }, { AI_WIRE_STDIN_EOF, "  > (closed)" },
		{ AI_WIRE_STDOUT, "  <" }, { AI_WIRE_STDERR, "  !" },
		{ AI_WIRE_EXIT, "  exit" }, { AI_WIRE_REQUEST, "  >" },
		{ AI_WIRE_RESPONSE, "  < HTTP" }, { AI_WIRE_BODY, "  <" },
		{ AI_WIRE_END, "  < (end)" }, { AI_WIRE_DROPPED, "  dropped" }
	};
	static const gchar *const names[] = {
		"provider", "source", "model", "cli_version", "ai_glib", "created", "note"
	};
	GString *out;
	guint i;

	g_return_val_if_fail(AI_IS_WIRE_RECORDING(self), NULL);

	out = g_string_new(NULL);
	for (i = 0; i < G_N_ELEMENTS(names); i++)
	{
		const gchar *value = ai_wire_recording_get_header(self, names[i]);

		if (value != NULL)
			g_string_append_printf(out, "%-12s %s\n", names[i], value);
	}
	g_string_append_c(out, '\n');

	for (i = 0; i < self->records->len; i++)
	{
		WireRecord *record = g_ptr_array_index(self->records, i);

		g_string_append_printf(out, "%9.3f  %u %s", record->offset / 1000000.0,
		                       record->exchange, marks[record->kind].mark);
		if (record->kind == AI_WIRE_REQUEST)
			g_string_append_printf(out, " %s %s\n             ",
				ai_wire_recording_get_record_field(self, i, "method"),
				ai_wire_recording_get_record_field(self, i, "path"));
		if (record->kind == AI_WIRE_RESPONSE || record->kind == AI_WIRE_EXIT)
			g_string_append_printf(out, " %d",
				(gint)ai_wire_recording_get_record_number(self, i, "status",
					-ai_wire_recording_get_record_number(self, i, "signal", 0)));
		if (record->kind == AI_WIRE_DROPPED)
			g_string_append_printf(out, ": %s",
				ai_wire_recording_get_record_field(self, i, "reason"));
		if (record->text != NULL)
			g_string_append_printf(out, " %s", record->text);
		g_string_append_c(out, '\n');
	}

	return g_string_free(out, FALSE);
}
