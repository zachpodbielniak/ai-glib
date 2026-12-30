/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "voice/ai-speech-service-private.h"
#include "core/ai-http-redirect-private.h"
#include "core/ai-json-util.h"
#include <json-glib/json-glib.h>
#include <string.h>

/**
 * ai_speech_protocol_get_type:
 *
 * Returns: the registered speech protocol enumeration type
 */
GType
ai_speech_protocol_get_type(void)
{
	static gsize type_id;
	if (g_once_init_enter(&type_id)) {
		static const GEnumValue values[] = {
			{AI_SPEECH_PROTOCOL_NATIVE, "AI_SPEECH_PROTOCOL_NATIVE", "native"},
			{AI_SPEECH_PROTOCOL_OPENAI, "AI_SPEECH_PROTOCOL_OPENAI", "openai"},
			{AI_SPEECH_PROTOCOL_XAI, "AI_SPEECH_PROTOCOL_XAI", "xai"},
			{0, NULL, NULL}};
		GType registered = g_enum_register_static("AiSpeechProtocol", values);
		g_once_init_leave(&type_id, registered);
	}
	return type_id;
}

gchar *
ai_speech_dup_key(const gchar *key)
{
	g_autofree gchar *copy = g_strstrip(g_strdup(key != NULL ? key : ""));
	return *copy != '\0' ? g_steal_pointer(&copy) : NULL;
}

SoupMessage *
ai_speech_message_new(const gchar *method, const gchar *url, const gchar *key,
					  const gchar *what, GError **error)
{
	g_autoptr(SoupMessage) message = NULL;
	const gchar *p;
	message = url != NULL ? ai_http_message_new(method, url,
												key != NULL ? AI_HTTP_CARRIES_CREDENTIALS
															: AI_HTTP_NO_CREDENTIALS)
						  : NULL;
	if (message == NULL) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Invalid %s URL", what);
		return NULL;
	}
	if (key != NULL) {
		g_autofree gchar *value = g_strdup_printf("Bearer %s", key);
		/* A key with a line break or a stray word in it would be a second
		 * header, or no header at all. */
		for (p = key; *p != '\0'; p++)
			if (!g_ascii_isgraph(*p)) {
				g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
							"The %s key has a character no key can have", what);
				return NULL;
			}
		soup_message_headers_replace(soup_message_get_request_headers(message),
									 "Authorization", value);
	}
	return g_steal_pointer(&message);
}

gchar *
ai_speech_redact(const gchar *text, const gchar *key)
{
	GString *out = g_string_new(text != NULL ? text : "");
	if (key != NULL && *key != '\0')
		g_string_replace(out, key, "[key]", 0);
	return g_string_free(out, FALSE);
}

gchar *
ai_speech_error_detail(const gchar *body, gsize length, const gchar *key)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar *line = NULL, *safe = NULL;
	JsonObject *object, *inner;
	const gchar *found = NULL;
	gchar *p;
	if (body == NULL || length == 0)
		return NULL;
	/* {"error": {"message": ""}}, {"error": ""}, {"message": ""}, {"detail": ""} */
	if (json_parser_load_from_data(parser, body, (gssize)length, NULL) &&
		(object = ai_json_root_object(parser)) != NULL) {
		inner = ai_json_get_object(object, "error");
		if (inner != NULL)
			found = ai_json_get_string(inner, "message", NULL);
		if (found == NULL)
			found = ai_json_get_string(object, "error", NULL);
		if (found == NULL)
			found = ai_json_get_string(object, "message", NULL);
		if (found == NULL)
			found = ai_json_get_string(object, "detail", NULL);
		line = g_strdup(found);
	} else if (g_utf8_validate(body, (gssize)length, NULL) &&
			   memchr(body, '<', length) == NULL) /* not an HTML page */
		line = g_strndup(body, length);
	if (line == NULL)
		return NULL;
	for (p = line; *p != '\0'; p++)
		if (g_ascii_iscntrl(*p))
			*p = ' ';
	g_strstrip(line);
	if (*line == '\0')
		return NULL;
	/* Before the cut, or half a key would survive it. */
	safe = ai_speech_redact(line, key);
	if (g_utf8_strlen(safe, -1) > 300)
		*g_utf8_offset_to_pointer(safe, 300) = '\0';
	return g_steal_pointer(&safe);
}

GError *
ai_speech_http_error(const gchar *what, guint status, const gchar *body, gsize length,
					 const gchar *key)
{
	g_autofree gchar *detail = ai_speech_error_detail(body, length, key);
	gint code = status == 401 || status == 403 ? G_IO_ERROR_PERMISSION_DENIED
											   : G_IO_ERROR_FAILED;
	return g_error_new(G_IO_ERROR, code, "%s HTTP status %u%s%s", what, status,
					   detail != NULL ? ": " : "", detail != NULL ? detail : "");
}
