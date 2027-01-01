/*
 * ai-secret-scan.c - Is there a credential in this text?
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Run on what somebody is about to send, so the cost of being wrong is not
 * even: a question about every git hash teaches a person to press "send
 * anyway" without reading. Three things are looked for, each with a reason
 * beyond "this looks random": a token that says whose it is, a PEM header,
 * and a value that the text itself calls a secret. A long random string on
 * its own is never one. Hashes, UUIDs and base64 pictures are long random
 * strings on their own.
 *
 * One pass. Every look ahead or back is bounded.
 */

#include "config.h"

#include <math.h>
#include <string.h>

#include "core/ai-secret-scan.h"

#define MAX_VALUE (512)
#define MAX_KEY (64)
#define MAX_PEM (64 * 1024)

struct _AiSecretMatch
{
	AiSecretKind  kind;
	const gchar  *name;      /* static */
	guint         start;
	guint         len;
};

G_DEFINE_BOXED_TYPE(AiSecretMatch, ai_secret_match, ai_secret_match_copy, ai_secret_match_free)

typedef enum
{
	BODY_ALNUM = 0,     /* A-Z a-z 0-9 */
	BODY_WORD,          /* and _ */
	BODY_URL,           /* and _ and - */
	BODY_DOTTED,        /* and _ and - and . */
	BODY_UPPER,         /* A-Z 0-9 */
	BODY_HEX
} Body;

/*
 * Tokens with a beginning their issuer publishes. Lengths are the least a
 * real one has, so the ones in documentation, which are short or all x, are
 * left alone.
 */
static const struct
{
	const gchar *prefix;
	const gchar *name;
	Body         body;
	guint        least;
	guint        most;       /* 0 for no limit */
} TOKENS[] = {
	{ "github_pat_", "github-token", BODY_WORD, 50, 0 },
	{ "ghp_", "github-token", BODY_ALNUM, 36, 0 }, { "gho_", "github-token", BODY_ALNUM, 36, 0 },
	{ "ghu_", "github-token", BODY_ALNUM, 36, 0 }, { "ghs_", "github-token", BODY_ALNUM, 36, 0 },
	{ "ghr_", "github-token", BODY_ALNUM, 36, 0 },
	{ "glpat-", "gitlab-token", BODY_DOTTED, 20, 0 }, { "gldt-", "gitlab-token", BODY_URL, 20, 0 },
	{ "glrt-", "gitlab-token", BODY_DOTTED, 20, 0 },
	{ "sk-ant-", "anthropic-key", BODY_URL, 32, 0 }, { "sk-proj-", "openai-key", BODY_URL, 32, 0 },
	{ "sk-svcacct-", "openai-key", BODY_URL, 32, 0 }, { "sk-or-v1-", "openrouter-key", BODY_HEX, 40, 0 },
	{ "sk-", "api-key", BODY_ALNUM, 32, 0 },
	{ "xai-", "xai-key", BODY_ALNUM, 40, 0 }, { "gsk_", "groq-key", BODY_ALNUM, 40, 0 },
	{ "AIza", "google-key", BODY_URL, 35, 35 }, { "ya29.", "google-token", BODY_DOTTED, 40, 0 },
	{ "GOCSPX-", "google-secret", BODY_URL, 24, 0 },
	{ "AKIA", "aws-key-id", BODY_UPPER, 16, 16 }, { "ASIA", "aws-key-id", BODY_UPPER, 16, 16 },
	{ "xoxb-", "slack-token", BODY_URL, 24, 0 }, { "xoxp-", "slack-token", BODY_URL, 24, 0 },
	{ "xoxa-", "slack-token", BODY_URL, 24, 0 }, { "xoxr-", "slack-token", BODY_URL, 24, 0 },
	{ "xoxs-", "slack-token", BODY_URL, 24, 0 }, { "xapp-", "slack-token", BODY_URL, 24, 0 },
	{ "sk_live_", "stripe-key", BODY_ALNUM, 16, 0 }, { "rk_live_", "stripe-key", BODY_ALNUM, 16, 0 },
	{ "sk_test_", "stripe-key", BODY_ALNUM, 16, 0 }, { "whsec_", "stripe-secret", BODY_ALNUM, 24, 0 },
	{ "npm_", "npm-token", BODY_ALNUM, 36, 0 }, { "pypi-AgE", "pypi-token", BODY_URL, 50, 0 },
	{ "hf_", "huggingface-token", BODY_ALNUM, 30, 0 }, { "dckr_pat_", "docker-token", BODY_URL, 24, 0 },
	{ "dop_v1_", "digitalocean-token", BODY_HEX, 64, 64 }, { "shpat_", "shopify-token", BODY_HEX, 32, 32 },
	{ "SG.", "sendgrid-key", BODY_DOTTED, 60, 0 }, { "AGE-SECRET-KEY-1", "age-key", BODY_UPPER, 50, 0 },
	{ "dt0c01.", "dynatrace-token", BODY_DOTTED, 80, 0 }, { "dt0s16.", "dynatrace-token", BODY_DOTTED, 80, 0 }
};

static gboolean
in_body(gchar c, Body body)
{
	if (body == BODY_HEX)
		return g_ascii_isxdigit(c);
	if (body == BODY_UPPER)
		return g_ascii_isupper(c) || g_ascii_isdigit(c);
	return g_ascii_isalnum(c) || (body >= BODY_WORD && c == '_') || (body >= BODY_URL && c == '-') ||
		(body == BODY_DOTTED && c == '.');
}

static guint
distinct(const gchar *p, guint len)
{
	guint8 seen[256];
	guint count = 0;
	guint i;

	memset(seen, 0, sizeof(seen));
	for (i = 0; i < len; i++)
		if (seen[(guchar)p[i]]++ == 0)
			count++;
	return count;
}

/* Bits per character: about 4 for hexadecimal, near 5 for a token, under 3
 * for a word said twice. */
static gdouble
entropy(const gchar *p, guint len)
{
	guint count[256];
	gdouble sum = 0.0;
	guint i;

	memset(count, 0, sizeof(count));
	for (i = 0; i < len; i++)
		count[(guchar)p[i]]++;
	for (i = 0; i < 256; i++)
		if (count[i] > 0)
		{
			gdouble part = (gdouble)count[i] / len;

			sum -= part * log2(part);
		}
	return sum;
}

static gboolean
contains_word(const gchar *p, guint len, const gchar *word)
{
	gsize size = strlen(word);
	guint i;

	for (i = 0; i + size <= len; i++)
		if (g_ascii_strncasecmp(p + i, word, size) == 0)
			return TRUE;
	return FALSE;
}

/* What people write where a secret would go. */
static gboolean
is_placeholder(const gchar *p, guint len)
{
	static const gchar * const WORDS[] = {
		"example", "changeme", "change-me", "change_me", "placeholder", "your", "xxxx", "dummy", "redacted",
		"insert", "replace", "secret-here", "foobar", "123456789012", "......", "****", "todo"
	};
	guint i;

	if (len == 0 || p[0] == '$' || p[0] == '<' || p[0] == '%' || p[0] == '{' || p[0] == '*')
		return TRUE;
	for (i = 0; i < G_N_ELEMENTS(WORDS); i++)
		if (contains_word(p, len, WORDS[i]))
			return TRUE;
	return FALSE;
}

static gboolean
is_uuid(const gchar *p, guint len)
{
	guint i;

	if (len != 36)
		return FALSE;
	for (i = 0; i < 36; i++)
		if (i == 8 || i == 13 || i == 18 || i == 23 ? p[i] != '-' : !g_ascii_isxdigit(p[i]))
			return FALSE;
	return TRUE;
}

/* `settings.aws.secretKey2`: a place in a program where a secret is. */
static gboolean
is_member_access(const gchar *p, guint len)
{
	gboolean dot = FALSE;
	guint i;

	for (i = 0; i < len; i++)
	{
		gboolean first = i == 0 || p[i - 1] == '.';

		if (p[i] == '.')
		{
			if (first)
				return FALSE;
			dot = TRUE;
		}
		else if (!(g_ascii_isalpha(p[i]) || p[i] == '_' || (!first && g_ascii_isdigit(p[i]))))
			return FALSE;
	}
	return dot && p[len - 1] != '.';
}

/* `eyJ....eyJ....signature`: a JSON Web Token, both of whose first parts
 * begin with a brace and a quote. */
static guint
web_token(const gchar *p, guint left)
{
	guint dots = 0;
	guint part = 0;
	guint i;

	if (left < 40 || strncmp(p, "eyJ", 3) != 0)
		return 0;
	for (i = 0; i < left && in_body(p[i], BODY_DOTTED); i++)
	{
		if (p[i] != '.')
		{
			part++;
			continue;
		}
		if (part < 10 || ++dots > 2)
			break;
		if (dots == 1 && (left - i < 4 || strncmp(p + i + 1, "eyJ", 3) != 0))
			return 0;
		part = 0;
	}
	return dots == 2 && part >= 10 ? i : 0;
}

/* The token with a known beginning at @p, or 0. */
static guint
known_token(const gchar *p, guint left, gchar before, const gchar **name)
{
	guint i;

	/* Inside a longer word it is part of that word. */
	if (g_ascii_isalnum(before) || before == '_' || before == '-')
		return 0;
	if (strchr("gsxaAySGnphdwSe", p[0]) == NULL)
		return 0;
	i = web_token(p, left);
	if (i > 0)
	{
		*name = "web-token";
		return i;
	}
	for (i = 0; i < G_N_ELEMENTS(TOKENS); i++)
	{
		guint size = (guint)strlen(TOKENS[i].prefix);
		guint len = 0;

		if (left < size + TOKENS[i].least || strncmp(p, TOKENS[i].prefix, size) != 0)
			continue;
		/* These could be four letters in the middle of base64. */
		if (strpbrk(TOKENS[i].prefix, "-_.") == NULL && (before == '+' || before == '/' || before == '='))
			continue;
		while (size + len < left && in_body(p[size + len], TOKENS[i].body))
			len++;
		while (len > 0 && p[size + len - 1] == '.')
			len--;
		if (len < TOKENS[i].least || (TOKENS[i].most > 0 && len > TOKENS[i].most) ||
		    distinct(p + size, len) < MIN(8, TOKENS[i].least / 2) || is_placeholder(p + size, len))
			continue;
		*name = TOKENS[i].name;
		return size + len;
	}
	return 0;
}

/* ================================================================
 * key = value
 * ================================================================ */

typedef enum
{
	KEY_NOTHING = 0,
	KEY_PASSWORD,
	KEY_SECRET,
	KEY_TOKEN
} KeyClass;

/* What a name says about its value. */
static KeyClass
classify_key(const gchar *key, guint len)
{
	static const gchar * const NOT_A_VALUE[] = {
		"hash", "sha", "sha256", "digest", "id", "count", "limit", "name", "file", "path", "url", "uri", "length",
		"size", "type", "expiry", "ttl", "expires", "env", "tokens", "secrets", "keys", "policy", "field", "prefix",
		"header", "prompt", "ref", "version"
	};
	guint word = len;
	guint i;

	/* The last word: `token_count` is a number of tokens. */
	while (word > 0 && g_ascii_isalnum(key[word - 1]) &&
	       !(word < len && g_ascii_isupper(key[word]) && g_ascii_islower(key[word - 1])))
		word--;
	for (i = 0; i < G_N_ELEMENTS(NOT_A_VALUE); i++)
		if (len - word == strlen(NOT_A_VALUE[i]) && g_ascii_strncasecmp(key + word, NOT_A_VALUE[i], len - word) == 0)
			return KEY_NOTHING;
	if (contains_word(key, len, "password") || contains_word(key, len, "passwd") || contains_word(key, len, "passphrase"))
		return KEY_PASSWORD;
	if (contains_word(key, len, "secret"))
		return KEY_SECRET;
	if (contains_word(key, len, "token") || contains_word(key, len, "api_key") || contains_word(key, len, "apikey") ||
	    contains_word(key, len, "api-key") || contains_word(key, len, "access_key") || contains_word(key, len, "accesskey") ||
	    contains_word(key, len, "access-key") || contains_word(key, len, "private_key") || contains_word(key, len, "credential") ||
	    contains_word(key, len, "auth_key"))
		return KEY_TOKEN;
	return KEY_NOTHING;
}

static gboolean
in_value(gchar c)
{
	return g_ascii_isalnum(c) || (c != '\0' && strchr("+/=_.~!@#%^&*-:?", c) != NULL);
}

/*
 * The value after the `=` or `:` at @at, when what is before it names a
 * secret. Returns its length and puts its start in @out_start.
 */
static guint
assigned_value(const gchar *text, guint size, guint at, guint *out_start, const gchar **name, AiSecretKind *kind)
{
	guint end = at;
	guint start;
	guint value;
	guint len = 0;
	gchar quote = 0;
	KeyClass key;
	gboolean letter = FALSE;
	gboolean digit = FALSE;
	gboolean upper = FALSE;
	guint i;
	guint known;

	/* The second half of `==`, or of `!=`. */
	if (at > 0 && strchr("=!<>", text[at - 1]) != NULL)
		return 0;
	while (end > 0 && at - end < 4 && (text[end - 1] == ' ' || text[end - 1] == '\t'))
		end--;
	if (end > 0 && (text[end - 1] == '"' || text[end - 1] == '\''))
		end--;
	start = end;
	while (start > 0 && end - start < MAX_KEY &&
	       (g_ascii_isalnum(text[start - 1]) || text[start - 1] == '_' || text[start - 1] == '-'))
		start--;
	if (end == start)
		return 0;
	key = classify_key(text + start, end - start);
	if (key == KEY_NOTHING)
		return 0;
	value = at + 1;
	/* A comparison is not an assignment. */
	if (text[at] == '=' && value < size && text[value] == '=')
		return 0;
	/* `:=`, `=>` */
	if (value < size && (text[value] == '=' || text[value] == '>'))
		value++;
	while (value < size && value - at < 8 && (text[value] == ' ' || text[value] == '\t'))
		value++;
	if (value < size && (text[value] == '"' || text[value] == '\'' || text[value] == '`'))
		quote = text[value++];
	*out_start = value;
	known = value < size ? known_token(text + value, size - value, quote != 0 ? quote : ' ', name) : 0;
	if (known > 0)
	{
		*kind = AI_SECRET_TOKEN;
		return known;
	}
	while (value + len < size && len <= MAX_VALUE && in_value(text[value + len]))
		len++;
	if (len > MAX_VALUE)
		return 0;
	/* Whatever goes on in some other way is code, not a literal. */
	if (value + len < size)
	{
		gchar next = text[value + len];

		if (quote != 0 ? next != quote : !(g_ascii_isspace(next) || strchr(",;'\"|)}]", next) != NULL))
			return 0;
	}
	else if (quote != 0)
		return 0;
	while (quote == 0 && len > 0 && strchr(".,:?!", text[value + len - 1]) != NULL)
		len--;
	for (i = 0; i < len; i++)
	{
		letter |= g_ascii_isalpha(text[value + i]) != 0;
		upper |= g_ascii_isupper(text[value + i]) != 0;
		digit |= g_ascii_isdigit(text[value + i]) != 0;
	}
	if (is_placeholder(text + value, len))
		return 0;
	*kind = AI_SECRET_ASSIGNMENT;
	if (key == KEY_PASSWORD)
	{
		/* People make these up, so less is asked of them. */
		*name = "password";
		return len >= 8 && letter && digit && distinct(text + value, len) >= 6 &&
			memchr(text + value, '/', len) != text + value ? len : 0;
	}
	*name = key == KEY_SECRET ? "secret" : "key";
	if (len < 16 || !letter || !digit || (is_uuid(text + value, len) && key != KEY_SECRET))
		return 0;
	if (quote == 0 && is_member_access(text + value, len))
		return 0;
	/* A name with a number in it: my-token-provider-2. */
	if (!upper && (memchr(text + value, '-', len) != NULL || memchr(text + value, '.', len) != NULL ||
	               memchr(text + value, '_', len) != NULL || memchr(text + value, '/', len) != NULL) &&
	    entropy(text + value, len) < 4.0)
		return 0;
	/* A URL or a path is where a secret is got, not one. */
	if (contains_word(text + value, len, "://") || text[value] == '/' || text[value] == '.' || text[value] == '~')
		return 0;
	return entropy(text + value, len) >= 3.2 ? len : 0;
}

/* ================================================================
 * The pass
 * ================================================================ */

/* `://user:password@` at the colon. */
static guint
url_password(const gchar *text, guint size, guint at, guint *out_start)
{
	guint i;
	guint colon = 0;
	guint stop = MIN(size, at + 3 + MAX_VALUE);

	for (i = at + 3; i < stop; i++)
	{
		gchar c = text[i];

		if (c == '@')
			break;
		if (c == ':' && colon == 0)
			colon = i;
		else if (c == '/' || c == '?' || c == '#' || c == '"' || c == '\'' || c == '<' || c == '>' || g_ascii_isspace(c))
			return 0;
	}
	if (i >= stop || colon == 0 || i - colon < 4 || is_placeholder(text + colon + 1, i - colon - 1))
		return 0;
	*out_start = colon + 1;
	/* `USER:PASSWORD@host`, in capitals, is something to fill in. */
	for (stop = colon + 1; stop < i && (g_ascii_isupper(text[stop]) || text[stop] == '_'); stop++)
		;
	if (stop == i)
		return 0;
	/* `user:pass@host` is how the form is explained. */
	if (i - colon - 1 <= 8 && (g_ascii_strncasecmp(text + colon + 1, "pass", 4) == 0 ||
	                           g_ascii_strncasecmp(text + colon + 1, "pwd", 3) == 0))
		return 0;
	return i - colon - 1;
}

static guint
pem_key(const gchar *text, guint size, guint at)
{
	const gchar *line = memchr(text + at, '\n', MIN(size - at, 80));
	guint head = line != NULL ? (guint)(line - text) - at : MIN(size - at, 80);
	const gchar *end;
	const gchar *stop;

	if (g_strstr_len(text + at, (gssize)head, "PRIVATE KEY") == NULL)
		return 0;
	end = g_strstr_len(text + at + 11, (gssize)MIN(size - at - 11, MAX_PEM), "-----END ");
	if (end == NULL)
	{
		/* Cut off. What there is of it is still of it. */
		return size - at > head + 32 ? MIN(size - at, MAX_PEM) : 0;
	}
	/* A header with nothing in it is talk about keys. */
	if ((guint)(end - (text + at)) < head + 32)
		return 0;
	stop = g_strstr_len(end + 9, (gssize)MIN(size - (guint)(end + 9 - text), 60), "-----");
	return (guint)((stop != NULL ? stop + 5 : end + 9) - text) - at;
}

static guint
authorization(const gchar *text, guint size, guint at, guint *out_start)
{
	guint skip = g_ascii_strncasecmp(text + at, "bearer ", 7) == 0 ? 7 : 6;
	guint start = at + skip;
	guint len = 0;
	guint i;
	gboolean digit = FALSE;

	while (start < size && text[start] == ' ')
		start++;
	while (start + len < size && len <= MAX_VALUE * 4 && (g_ascii_isalnum(text[start + len]) ||
	       strchr("+/=_.~-", text[start + len]) != NULL))
		len++;
	for (i = 0; i < len; i++)
		digit |= g_ascii_isdigit(text[start + i]) != 0;
	if (len < 20 || !digit || is_placeholder(text + start, len) || entropy(text + start, MIN(len, MAX_VALUE)) < 3.5)
		return 0;
	*out_start = start;
	return len;
}

/**
 * ai_secret_scan:
 * @text: (nullable): UTF-8 text
 *
 * Looks for credentials: tokens with a beginning their issuer publishes,
 * PEM private keys, passwords in URLs, `Authorization` values, and values
 * that the text itself calls a password, a key, a token or a secret.
 *
 * Meant to be right when it says something rather than to find everything.
 * A commit id, a UUID, a checksum and base64 data are not secrets by being
 * random, and `token = os.environ["TOKEN"]` is not one either.
 *
 * Returns: (transfer full) (element-type AiSecretMatch): what was found, in
 *   order and not overlapping
 */
GList *
ai_secret_scan(const gchar *text)
{
	GList *found = NULL;
	guint size;
	guint at = 0;

	if (text == NULL)
		return NULL;
	size = (guint)MIN(strlen(text), G_MAXUINT / 2);
	while (at < size)
	{
		gchar c = text[at];
		guint start = at;
		guint len = 0;
		const gchar *name = NULL;
		AiSecretKind kind = AI_SECRET_TOKEN;

		if (c == '=' || c == ':')
		{
			if (c == ':' && size - at > 3 && text[at + 1] == '/' && text[at + 2] == '/')
			{
				len = url_password(text, size, at, &start);
				kind = AI_SECRET_URL_PASSWORD;
				name = "url-password";
			}
			else
				len = assigned_value(text, size, at, &start, &name, &kind);
		}
		else if (c == '-')
		{
			if (size - at > 11 && strncmp(text + at, "-----BEGIN ", 11) == 0)
			{
				len = pem_key(text, size, at);
				kind = AI_SECRET_PRIVATE_KEY;
				name = "private-key";
			}
		}
		else if (g_ascii_isalpha(c) && (at == 0 || !g_ascii_isalnum(text[at - 1])))
		{
			if ((c == 'B' || c == 'b') && size - at > 20 &&
			    (g_ascii_strncasecmp(text + at, "bearer ", 7) == 0 || strncmp(text + at, "Basic ", 6) == 0))
			{
				len = authorization(text, size, at, &start);
				kind = AI_SECRET_AUTHORIZATION;
				name = "authorization";
			}
			else
				len = known_token(text + at, size - at, at > 0 ? text[at - 1] : '\0', &name);
		}
		if (len > 0)
		{
			AiSecretMatch *match = g_new0(AiSecretMatch, 1);

			match->kind = kind;
			match->name = name;
			match->start = start;
			match->len = len;
			found = g_list_prepend(found, match);
			at = start + len;
		}
		else
			at++;
	}
	return g_list_reverse(found);
}

/**
 * ai_secret_redact:
 * @text: (nullable): UTF-8 text
 *
 * @text with everything ai_secret_scan() finds replaced by a note of what
 * it was: `[redacted github-token]`. For a log or an exported transcript.
 *
 * Returns: (transfer full): the text, "" for %NULL
 */
gchar *
ai_secret_redact(const gchar *text)
{
	g_autolist(AiSecretMatch) found = ai_secret_scan(text);
	g_autoptr(GString) out = NULL;
	guint at = 0;
	GList *l;

	if (text == NULL)
		return g_strdup("");
	out = g_string_new(NULL);
	for (l = found; l != NULL; l = l->next)
	{
		AiSecretMatch *match = l->data;

		g_string_append_len(out, text + at, match->start - at);
		g_string_append_printf(out, "[redacted %s]", match->name);
		at = match->start + match->len;
	}
	g_string_append(out, text + at);
	return g_string_free(g_steal_pointer(&out), FALSE);
}

/**
 * ai_secret_wipe:
 * @value: (transfer full) (nullable): a string that had a secret in it
 *
 * Overwrites @value and frees it.
 */
void
ai_secret_wipe(gchar *value)
{
	if (value == NULL)
		return;
	/* One the compiler may not leave out because nothing reads it. */
	explicit_bzero(value, strlen(value));
	g_free(value);
}

/**
 * ai_secret_match_copy:
 * @self: an #AiSecretMatch
 *
 * Returns: (transfer full): a copy
 */
AiSecretMatch *
ai_secret_match_copy(const AiSecretMatch *self)
{
	g_return_val_if_fail(self != NULL, NULL);

	return g_memdup2(self, sizeof(*self));
}

/**
 * ai_secret_match_free:
 * @self: (nullable): an #AiSecretMatch
 *
 * Frees @self.
 */
void
ai_secret_match_free(AiSecretMatch *self)
{
	g_free(self);
}

/**
 * ai_secret_match_get_kind:
 * @self: an #AiSecretMatch
 *
 * Returns: how it was recognised
 */
AiSecretKind
ai_secret_match_get_kind(const AiSecretMatch *self)
{
	g_return_val_if_fail(self != NULL, AI_SECRET_TOKEN);

	return self->kind;
}

/**
 * ai_secret_match_get_name:
 * @self: an #AiSecretMatch
 *
 * Returns: (transfer none): what it seems to be, in a word to show:
 *   "github-token", "password", "private-key"
 */
const gchar *
ai_secret_match_get_name(const AiSecretMatch *self)
{
	g_return_val_if_fail(self != NULL, "");

	return self->name;
}

/**
 * ai_secret_match_get_range:
 * @self: an #AiSecretMatch
 * @out_start: (out) (optional): byte offset in the text
 * @out_len: (out) (optional): length in bytes
 *
 * Where it is. The secret alone: not its name, nor the quotes round it.
 */
void
ai_secret_match_get_range(
	const AiSecretMatch *self,
	guint               *out_start,
	guint               *out_len
){
	g_return_if_fail(self != NULL);

	if (out_start != NULL) *out_start = self->start;
	if (out_len != NULL)   *out_len = self->len;
}
