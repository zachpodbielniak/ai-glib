/*
 * test-pixellab.c - AiPixellabClient
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Hermetic: every request goes to a loopback mock of PixelLab's v2 API on
 * its own thread (tests/media-mock.h).  The shapes it answers with are the
 * OpenAPI document's (api.pixellab.ai/v2/openapi.json, 2026-11-23): base64
 * images in synchronous replies, background job ids in asynchronous ones,
 * GET /background-jobs/{id}, the objects those jobs make, and the
 * documented 401, 402, 422, 423, 429 and 529 answers.  Nothing reaches
 * PixelLab.
 */

#include <string.h>

#include "ai-glib.h"
#include "media-mock.h"

#define TEST_KEY "pl-token-SHOULD-NEVER-APPEAR-5551234"
#define TEST_AUTH "Bearer " TEST_KEY

/* A 1x1 PNG. */
static const guchar tiny_png[] = {
	0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d,
	0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01,
	0x08, 0x06, 0x00, 0x00, 0x00, 0x1f, 0x15, 0xc4, 0x89, 0x00, 0x00, 0x00,
	0x0d, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9c, 0x63, 0x60, 0x00, 0x02, 0x00,
	0x00, 0x05, 0x00, 0x01, 0xe9, 0xfa, 0xdc, 0xd8, 0x00, 0x00, 0x00, 0x00,
	0x49, 0x45, 0x4e, 0x44, 0xae, 0x42, 0x60, 0x82
};

static gchar *tiny_png_b64;

/* ---------------------------------------------------------------------- */
/* The mock API                                                           */
/* ---------------------------------------------------------------------- */

static void
reply_json(
	SoupServerMessage *msg,
	guint              status,
	gchar             *body
){
	media_mock_reply(msg, status, body);
	g_free(body);
}

static gchar *
character_body(void)
{
	const gchar *b = media_mock->base_url;
	GString *out = g_string_new(NULL);
	static const gchar * const directions[] = {
		"south", "south-east", "east", "north-east", "north", "north-west", "west", "south-west", NULL
	};
	guint i;

	g_string_append(out, "{\"id\":\"char-1\",\"name\":\"knight\",\"prompt\":\"a knight\","
	                     "\"size\":{\"width\":48,\"height\":48},\"directions\":8,"
	                     "\"created_at\":\"2026-11-23T00:00:00Z\",\"animation_count\":1,"
	                     "\"template_id\":\"mannequin\",\"view\":\"low top-down\","
	                     "\"status\":\"completed\",\"rotation_urls\":{");
	for (i = 0; directions[i] != NULL; i++)
	{
		g_string_append_printf(out, "%s\"%s\":\"%s/storage/%s.png\"", (i > 0) ? "," : "",
		                       directions[i], b, directions[i]);
	}
	g_string_append_printf(out, "},\"animations\":[{\"animation_type\":\"walking\","
	                            "\"animation_group_id\":\"grp-1\",\"directions\":["
	                            "{\"direction\":\"south\",\"frame_count\":2,\"frames\":"
	                            "[\"%s/storage/s0.png\",\"%s/storage/s1.png\"]},"
	                            "{\"direction\":\"east\",\"frame_count\":1,\"frames\":"
	                            "[\"%s/storage/e0.png\"]}]},"
	                            "{\"animation_type\":\"idle\",\"animation_group_id\":\"grp-0\","
	                            "\"directions\":[{\"direction\":\"south\",\"frame_count\":1,"
	                            "\"frames\":[\"%s/storage/idle.png\"]}]}]}",
	                       b, b, b, b);
	return g_string_free(out, FALSE);
}

static void
pixellab_route(
	SoupServerMessage *msg,
	const gchar       *method,
	const gchar       *path,
	const gchar       *body,
	guint              hit
){
	SoupMessageHeaders *headers = soup_server_message_get_request_headers(msg);
	const gchar *auth = soup_message_headers_get_one(headers, "Authorization");

	/* Public storage and the spritesheet export: no token expected. */
	if (g_str_has_prefix(path, "/storage/") ||
	    (g_str_has_prefix(path, "/characters/") && g_str_has_suffix(path, "/spritesheet")))
	{
		soup_server_message_set_status(msg, 200, NULL);
		soup_server_message_set_response(msg, "application/zip", SOUP_MEMORY_STATIC,
		                                 "PK\x03\x04zip", 7);
		return;
	}

	if (g_strcmp0(auth, TEST_AUTH) != 0)
	{
		reply_json(msg, 401, g_strdup_printf("{\"detail\":\"Invalid API token: %s\"}",
		                                     auth != NULL ? auth : "(none)"));
		return;
	}

	if (g_strcmp0(method, "POST") == 0)
	{
		/* The description picks an error, as the OpenAPI document lists them. */
		if (strstr(body, "\"description\":\"broke\"") != NULL)
		{
			media_mock_reply(msg, 402, "{\"detail\":\"Insufficient credits\"}");
			return;
		}
		if (strstr(body, "\"description\":\"busy\"") != NULL)
		{
			soup_message_headers_replace(soup_server_message_get_response_headers(msg),
			                             "Retry-After", "3");
			media_mock_reply(msg, 429, "{\"detail\":\"Too many requests\"}");
			return;
		}
		if (strstr(body, "\"description\":\"flooded\"") != NULL)
		{
			media_mock_reply(msg, 529, "{\"detail\":\"Rate limit exceeded\"}");
			return;
		}
		if (strstr(body, "\"description\":\"invalid\"") != NULL)
		{
			media_mock_reply(msg, 422, "{\"detail\":[{\"loc\":[\"body\",\"image_size\",\"width\"],"
			                           "\"msg\":\"Input should be less than or equal to 400\","
			                           "\"type\":\"less_than_equal\"}]}");
			return;
		}

		if (g_strcmp0(path, "/create-image-pixflux") == 0 ||
		    g_strcmp0(path, "/create-image-bitforge") == 0 ||
		    g_strcmp0(path, "/rotate") == 0 || g_strcmp0(path, "/inpaint") == 0 ||
		    g_strcmp0(path, "/remove-background") == 0)
		{
			/* This one carries its own data: prefix. */
			reply_json(msg, 200, g_strdup_printf("{\"image\":{\"type\":\"base64\",\"base64\":"
			                                     "\"data:image/png;base64,%s\",\"format\":\"png\"},"
			                                     "\"usage\":{\"type\":\"usd\",\"usd\":0.007}}",
			                                     tiny_png_b64));
			return;
		}
		if (g_strcmp0(path, "/create-image-pixen") == 0)
		{
			/* A bare payload, billed to a subscription. */
			reply_json(msg, 200, g_strdup_printf("{\"image\":{\"type\":\"base64\",\"base64\":\"%s\","
			                                     "\"format\":\"png\"},\"usage\":{\"type\":"
			                                     "\"generations\",\"usd\":null,\"generations\":1}}",
			                                     tiny_png_b64));
			return;
		}
		if (g_strcmp0(path, "/animate-with-text") == 0)
		{
			reply_json(msg, 200, g_strdup_printf("{\"images\":[{\"type\":\"base64\",\"base64\":\"%s\"},"
			                                     "{\"type\":\"base64\",\"base64\":\"%s\"}],"
			                                     "\"usage\":{\"type\":\"usd\",\"usd\":0.01}}",
			                                     tiny_png_b64, tiny_png_b64));
			return;
		}
		/* Objects.  The reply to a state names the new object, not the source. */
		if (g_strcmp0(path, "/create-1-direction-object") == 0 ||
		    g_strcmp0(path, "/create-8-direction-object") == 0)
		{
			reply_json(msg, 200, g_strdup_printf("{\"background_job_id\":\"bg-a1\",\"object_id\":"
			                                     "\"%s\",\"status\":\"processing\",\"n_frames\":4}",
			                                     strstr(path, "8") != NULL ? "ob-8" : "ob-pack"));
			return;
		}
		if (g_strcmp0(path, "/objects/ob-8/states") == 0)
		{
			media_mock_reply(msg, 200, "{\"background_job_id\":\"bg-a1\",\"object_id\":\"ob-mossy\","
			                           "\"status\":\"processing\"}");
			return;
		}
		if (g_strcmp0(path, "/objects/ob-1/expand-rotations") == 0)
		{
			media_mock_reply(msg, 200, "{\"object_id\":\"ob-1\",\"background_job_id\":\"bg-a1\","
			                           "\"status\":\"expanding\",\"min_generations\":10}");
			return;
		}
		if (g_strcmp0(path, "/objects/ob-8/animations") == 0)
		{
			/* Three directions asked for, one of them refused a place in the queue. */
			media_mock_reply(msg, 200, "{\"animation_group_id\":\"og-1\",\"mode\":\"v3\","
			                           "\"object_id\":\"ob-8\",\"submissions\":["
			                           "{\"direction\":\"south\",\"status\":\"queued\","
			                           "\"background_job_id\":\"bg-a1\"},"
			                           "{\"direction\":\"west\",\"status\":\"rate_limited\","
			                           "\"background_job_id\":null},"
			                           "{\"direction\":\"east\",\"status\":\"queued\","
			                           "\"background_job_id\":\"bg-a2\"}]}");
			return;
		}
		if (g_strcmp0(path, "/objects/ob-pack/select-frames") == 0)
		{
			media_mock_reply(msg, 200, "{\"created_object_ids\":[\"ob-1\",\"ob-3\"],\"usage\":null}");
			return;
		}
		if (g_strcmp0(path, "/objects/ob-pack/dismiss-review") == 0)
		{
			media_mock_reply(msg, 200, "{\"usage\":null}");
			return;
		}
		if (g_strcmp0(path, "/animate-with-text-v3") == 0)
		{
			media_mock_reply(msg, 200, "{\"background_job_id\":\"bg-v3\",\"status\":\"processing\"}");
			return;
		}
		/* Audio: a song is two takes, a sound effect is one clip. */
		if (g_strcmp0(path, "/music") == 0 || g_strcmp0(path, "/music/song-1/loop") == 0)
		{
			gboolean loop = g_str_has_suffix(path, "/loop");

			reply_json(msg, 202, g_strdup_printf(
				"{\"background_job_id\":\"bg-%s\",\"status\":\"processing\",\"usage\":null,"
				"\"songs\":[{\"id\":\"%s-1\",\"status\":\"pending\"},{\"id\":\"%s-2\","
				"\"status\":\"pending\"}],\"quoted_generations\":10}",
				loop ? "loop" : "song", loop ? "loop" : "song", loop ? "loop" : "song"));
			return;
		}
		if (g_strcmp0(path, "/sound-effects") == 0)
		{
			media_mock_reply(msg, 202, "{\"background_job_id\":\"bg-sfx\",\"status\":\"processing\","
			                           "\"sound_effect\":{\"id\":\"sfx-1\",\"status\":\"pending\"},"
			                           "\"quoted_generations\":1,\"quoted_credits_usd\":0.0027}");
			return;
		}
		if (g_strcmp0(path, "/music/improve-style") == 0)
		{
			media_mock_reply(msg, 200, "{\"style\":\"Slow marimba over frogs.\",\"usage\":"
			                           "{\"type\":\"usd\",\"usd\":0.002}}");
			return;
		}
		if (g_strcmp0(path, "/music/lyrics") == 0)
		{
			media_mock_reply(msg, 200, "{\"lyrics\":[\"[Verse]\\nStand\",\"[Verse]\\nFall\"]}");
			return;
		}
		if (g_strcmp0(path, "/create-character-v3") == 0 ||
		    g_strcmp0(path, "/create-character-with-8-directions") == 0 ||
		    g_strcmp0(path, "/create-character-with-4-directions") == 0)
		{
			media_mock_reply(msg, 200, "{\"background_job_id\":\"bg-c8\",\"character_id\":\"char-1\","
			                           "\"status\":\"processing\",\"usage\":{\"type\":\"usd\","
			                           "\"usd\":0.02}}");
			return;
		}
		/* As CreateCharacterAnimationResponse has it: no character_id. */
		if (g_strcmp0(path, "/characters/animations") == 0)
		{
			media_mock_reply(msg, 200, "{\"background_job_ids\":[\"bg-a1\",\"bg-a2\"],"
			                           "\"directions\":[\"south\",\"east\"],"
			                           "\"animation_group_id\":\"grp-1\",\"status\":\"processing\"}");
			return;
		}
		if (g_strcmp0(path, "/create-tileset") == 0)
		{
			media_mock_reply(msg, 202, "{\"background_job_id\":\"bg-t\",\"tileset_id\":\"ts-1\","
			                           "\"status\":\"processing\"}");
			return;
		}
		if (g_strcmp0(path, "/create-isometric-tile") == 0)
		{
			media_mock_reply(msg, 202, "{\"background_job_id\":\"bg-i\",\"tile_id\":\"iso-1\","
			                           "\"status\":\"processing\"}");
			return;
		}
		if (g_strcmp0(path, "/map-objects") == 0)
		{
			media_mock_reply(msg, 200, "{\"background_job_id\":\"bg-m\",\"object_id\":\"obj-1\","
			                           "\"status\":\"processing\"}");
			return;
		}
	}

	if (g_strcmp0(method, "DELETE") == 0)
	{
		if (g_strcmp0(path, "/background-jobs/bg-run") == 0)
		{
			media_mock_reply(msg, 200, "{\"id\":\"bg-run\",\"status\":\"failed\","
			                           "\"message\":\"Cancelled\"}");
			return;
		}
		if (g_strcmp0(path, "/background-jobs/bg-done") == 0)
		{
			media_mock_reply(msg, 400, "{\"detail\":\"Job already completed\"}");
			return;
		}
	}

	if (g_strcmp0(method, "GET") == 0)
	{
		if (g_strcmp0(path, "/balance") == 0)
		{
			media_mock_reply(msg, 200, "{\"credits\":{\"type\":\"usd\",\"usd\":12.5},"
			                           "\"subscription\":{\"type\":\"generations\",\"status\":"
			                           "\"active\",\"plan\":\"tier 1\",\"generations\":180,"
			                           "\"total\":2000}}");
			return;
		}
		if (g_strcmp0(path, "/background-jobs/bg-c8") == 0)
		{
			if (hit == 1)
				media_mock_reply(msg, 200, "{\"id\":\"bg-c8\",\"status\":\"processing\","
				                           "\"created_at\":\"x\",\"last_response\":"
				                           "{\"queue_position\":2,\"estimated_wait_seconds\":30}}");
			else if (hit == 2)
				media_mock_reply(msg, 200, "{\"id\":\"bg-c8\",\"status\":\"processing\","
				                           "\"created_at\":\"x\",\"last_response\":{}}");
			else
				media_mock_reply(msg, 200, "{\"id\":\"bg-c8\",\"status\":\"completed\","
				                           "\"created_at\":\"x\",\"usage\":{\"type\":\"usd\","
				                           "\"usd\":0.02},\"last_response\":"
				                           "{\"character_id\":\"char-1\"}}");
			return;
		}
		/* Its frames are in the job, which is gone the third time it is asked for. */
		if (g_strcmp0(path, "/background-jobs/bg-v3") == 0 && hit <= 2)
		{
			if (hit == 1)
				media_mock_reply(msg, 200, "{\"id\":\"bg-v3\",\"status\":\"processing\",\"created_at\":\"x\"}");
			else
				reply_json(msg, 200, g_strdup_printf(
					"{\"id\":\"bg-v3\",\"status\":\"completed\",\"created_at\":\"x\",\"usage\":"
					"{\"type\":\"usd\",\"usd\":0.03},\"last_response\":{\"images\":["
					"{\"type\":\"base64\",\"base64\":\"%s\"},{\"type\":\"base64\",\"base64\":\"%s\"}]}}",
					tiny_png_b64, tiny_png_b64));
			return;
		}
		if (g_strcmp0(path, "/objects/ob-pack") == 0)
		{
			reply_json(msg, 200, g_strdup_printf(
				"{\"id\":\"ob-pack\",\"directions\":1,\"status\":\"review\",\"rotation_urls\":{},"
				"\"frame_urls\":[\"%s/storage/c0.png\",\"%s/storage/c1.png\"]}",
				media_mock->base_url, media_mock->base_url));
			return;
		}
		/* Expanding, then waiting for a decision; the object itself is unchanged. */
		if (g_strcmp0(path, "/objects/ob-1") == 0)
		{
			reply_json(msg, 200, g_strdup_printf(
				"{\"id\":\"ob-1\",\"directions\":1,\"status\":\"%s\",\"rotation_urls\":"
				"{\"south\":\"%s/storage/o.png\",\"east\":null},\"expansion_review\":%s}",
				(hit == 1) ? "expanding" : (hit == 2) ? "review-expansion" : "completed",
				media_mock->base_url,
				(hit == 2) ? "{\"existing_direction\":\"south\",\"rotation_urls\":{\"south\":"
				             "\"https://x/s.png\",\"east\":\"https://x/e.png\"}}" : "null"));
			return;
		}
		if (g_strcmp0(path, "/objects/ob-failed") == 0)
		{
			media_mock_reply(msg, 200, "{\"id\":\"ob-failed\",\"directions\":8,\"status\":\"failed\"}");
			return;
		}
		if (g_strcmp0(path, "/objects/ob-8") == 0 || g_strcmp0(path, "/objects/ob-mossy") == 0)
		{
			reply_json(msg, 200, g_strdup_printf(
				"{\"id\":\"%s\",\"directions\":8,\"status\":\"completed\",\"rotation_urls\":"
				"{\"south\":\"%s/storage/o-s.png\",\"north-west\":\"%s/storage/o-nw.png\"},"
				"\"animations\":[{\"animation_group_id\":\"og-1\",\"directions\":["
				"{\"direction\":\"south\",\"storage_urls\":{\"frames\":[\"https://x/s0.png\","
				"\"https://x/s1.png\"]}},{\"direction\":\"east\",\"storage_urls\":{\"frames\":"
				"[\"https://x/e0.png\"]}}]},{\"animation_group_id\":\"og-0\",\"directions\":["
				"{\"direction\":\"north\",\"storage_urls\":{\"frames\":[\"https://x/no.png\"]}}]}]}",
				path + 9, media_mock->base_url, media_mock->base_url));
			return;
		}
		/* Unlike a character's, behind the token: it got past the check above. */
		if (g_strcmp0(path, "/objects/ob-8/spritesheet") == 0)
		{
			soup_server_message_set_status(msg, 200, NULL);
			soup_server_message_set_response(msg, "application/zip", SOUP_MEMORY_STATIC,
			                                 "PK\x03\x04zip", 7);
			return;
		}
		if (g_strcmp0(path, "/background-jobs/bg-song") == 0)
		{
			media_mock_reply(msg, 200, (hit == 1)
				? "{\"id\":\"bg-song\",\"status\":\"processing\",\"created_at\":\"x\"}"
				: "{\"id\":\"bg-song\",\"status\":\"completed\",\"created_at\":\"x\","
				  "\"usage\":{\"type\":\"generations\",\"generations\":10}}");
			return;
		}
		/* A song is pending once after its job completes, then has its audio. */
		if (g_strcmp0(path, "/music/song-1") == 0 && hit == 1)
		{
			media_mock_reply(msg, 200, "{\"id\":\"song-1\",\"status\":\"running\",\"audio_url\":null}");
			return;
		}
		if (g_strcmp0(path, "/music/song-1") == 0 || g_strcmp0(path, "/music/song-2") == 0)
		{
			reply_json(msg, 200, g_strdup_printf(
				"{\"id\":\"%s\",\"status\":\"completed\",\"error\":null,\"audio_url\":"
				"\"%s/storage/%s.mp3\",\"duration_ms\":61000,\"loop_files_url\":null}",
				path + 7, media_mock->base_url, path + 7));
			return;
		}
		/* A loop whose first take failed. */
		if (g_strcmp0(path, "/music/loop-1") == 0 || g_strcmp0(path, "/music/bad") == 0)
		{
			media_mock_reply(msg, 200, "{\"id\":\"loop-1\",\"status\":\"failed\",\"error\":"
			                           "\"No seam found\",\"audio_url\":null}");
			return;
		}
		if (g_strcmp0(path, "/music/loop-2") == 0)
		{
			reply_json(msg, 200, g_strdup_printf(
				"{\"id\":\"loop-2\",\"status\":\"completed\",\"audio_url\":\"%s/storage/l.mp3\","
				"\"loop_start_s\":4.5,\"loop_end_s\":52.25,\"loop_files_url\":\"%s/storage/l.zip\"}",
				media_mock->base_url, media_mock->base_url));
			return;
		}
		if (g_strcmp0(path, "/sound-effects/sfx-1") == 0)
		{
			reply_json(msg, 200, g_strdup_printf(
				"{\"id\":\"sfx-1\",\"status\":\"completed\",\"audio_url\":\"%s/storage/s.wav\","
				"\"duration_ms\":1000,\"prompt\":\"a sword slash\",\"seconds\":1}",
				media_mock->base_url));
			return;
		}
		if (g_strcmp0(path, "/background-jobs/bg-loop") == 0 ||
		    g_strcmp0(path, "/background-jobs/bg-sfx") == 0 ||
		    g_strcmp0(path, "/background-jobs/bg-a1") == 0 ||
		    g_strcmp0(path, "/background-jobs/bg-t") == 0 ||
		    g_strcmp0(path, "/background-jobs/bg-i") == 0 ||
		    g_strcmp0(path, "/background-jobs/bg-m2") == 0)
		{
			media_mock_reply(msg, 200, "{\"id\":\"j\",\"status\":\"completed\",\"created_at\":\"x\"}");
			return;
		}
		if (g_strcmp0(path, "/background-jobs/bg-m") == 0)
		{
			media_mock_reply(msg, 200, "{\"id\":\"bg-m\",\"status\":\"failed\",\"created_at\":\"x\","
			                           "\"last_response\":{\"error\":\"Refused by moderation\"}}");
			return;
		}
		if (g_strcmp0(path, "/background-jobs/bg-weird") == 0)
		{
			media_mock_reply(msg, 200, "{\"id\":\"bg-weird\",\"status\":\"teleporting\","
			                           "\"created_at\":\"x\"}");
			return;
		}
		if (g_strcmp0(path, "/characters/char-1") == 0)
		{
			reply_json(msg, 200, character_body());
			return;
		}
		if (g_strcmp0(path, "/tilesets/ts-1") == 0)
		{
			reply_json(msg, 200, g_strdup_printf(
				"{\"tileset\":{\"total_tiles\":1,\"tile_size\":{\"width\":16,\"height\":16},"
				"\"terrain_types\":[\"lower\",\"upper\"],\"tiles\":[{\"id\":\"t1\",\"name\":\"none\","
				"\"image\":{\"type\":\"base64\",\"base64\":\"%s\"},\"corners\":{\"NW\":\"upper\","
				"\"NE\":\"upper\",\"SW\":\"upper\",\"SE\":\"upper\"}}]},\"metadata\":{},"
				"\"sheet\":{\"layout\":\"tileset15\",\"image\":{\"type\":\"base64\",\"base64\":\"%s\"},"
				"\"width\":64,\"height\":64}}", tiny_png_b64, tiny_png_b64));
			return;
		}
		if (g_strcmp0(path, "/isometric-tiles/iso-1") == 0)
		{
			if (hit == 1)
			{
				media_mock_reply(msg, 423, "{\"detail\":\"Still generating\"}");
				return;
			}
			reply_json(msg, 200, g_strdup_printf("{\"image\":{\"type\":\"base64\",\"base64\":\"%s\"}}",
			                                     tiny_png_b64));
			return;
		}
		if (g_strcmp0(path, "/map-objects/obj-2") == 0)
		{
			media_mock_reply(msg, 410, "{\"detail\":\"Generation failed permanently\"}");
			return;
		}
	}

	media_mock_reply(msg, 404, "{\"detail\":\"Not found\"}");
}

/* ---------------------------------------------------------------------- */
/* Helpers                                                                */
/* ---------------------------------------------------------------------- */

static AiPixellabClient *
new_client(void)
{
	AiPixellabClient *client = ai_pixellab_client_new_with_api_key(TEST_KEY);

	ai_pixellab_client_set_base_url(client, media_mock->base_url);
	ai_pixellab_client_set_timeout(client, 10);
	return client;
}

static void
assert_no_key(const gchar *text)
{
	g_assert_nonnull(text);
	g_assert_null(strstr(text, TEST_KEY));
}

static void
set_size(
	AiMediaRequest *request,
	gint            width,
	gint            height
){
	g_autofree gchar *json = g_strdup_printf("{\"width\":%d,\"height\":%d}", width, height);
	g_autoptr(JsonNode) size = json_from_string(json, NULL);

	/* set_param_json() copies the node. */
	ai_media_request_set_param_json(request, "image_size", size);
}

static AiMediaRequest *
request_for(
	const gchar *operation,
	const gchar *prompt,
	gint         width,
	gint         height
){
	AiMediaRequest *request = ai_media_request_new(operation, prompt);

	if (width > 0)
	{
		set_size(request, width, height);
	}
	return request;
}

/* ---------------------------------------------------------------------- */
/* Synchronous operations                                                 */
/* ---------------------------------------------------------------------- */

static void
test_sync_image(void)
{
	g_autoptr(AiPixellabClient) client = new_client();
	g_autoptr(AiMediaRequest) request = request_for("image", "a small red potion", 64, 64);
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonObject) body = NULL;
	g_autoptr(AiMediaJob) job = NULL;
	g_autoptr(GBytes) bytes = NULL;
	g_autofree gchar *job_id = NULL;
	const gchar *url;

	ai_media_request_set_param_string(request, "outline", "single color black outline");
	ai_media_request_set_param_boolean(request, "no_background", TRUE);

	job_id = media_submit(AI_MEDIA_GENERATOR(client), request, &error);
	g_assert_no_error(error);
	g_assert_true(g_str_has_prefix(job_id, "sync:"));

	/* The prompt is the endpoint's description; ai-glib's own words never go. */
	body = media_mock_body_object("POST /create-image-pixflux");
	g_assert_cmpstr(json_object_get_string_member(body, "description"), ==, "a small red potion");
	g_assert_false(json_object_has_member(body, "prompt"));
	g_assert_false(json_object_has_member(body, "operation"));
	g_assert_cmpstr(json_object_get_string_member(body, "outline"), ==, "single color black outline");
	g_assert_true(json_object_get_boolean_member(body, "no_background"));
	g_assert_cmpint(json_object_get_int_member(json_object_get_object_member(body, "image_size"),
	                                           "width"), ==, 64);

	/* Finished at submit: poll answers at once, without a request. */
	job = media_poll(AI_MEDIA_GENERATOR(client), job_id, &error);
	g_assert_no_error(error);
	g_assert_cmpint(ai_media_job_get_state(job), ==, AI_MEDIA_JOB_STATE_DONE);
	g_assert_cmpint(ai_media_job_get_cost_micro_usd(job), ==, 7000);
	g_assert_cmpint(ai_media_job_get_credits(job), ==, AI_MEDIA_COST_UNKNOWN);

	/* Its own "data:image/png;base64," prefix is not doubled. */
	url = ai_media_job_get_result_url(job, "image");
	g_assert_nonnull(url);
	g_assert_true(g_str_has_prefix(url, "data:image/png;base64,iVBOR"));
	g_assert_null(strstr(url + 5, "data:"));

	bytes = media_download(AI_MEDIA_GENERATOR(client), url, &error);
	g_assert_no_error(error);
	g_assert_cmpmem(g_bytes_get_data(bytes, NULL), g_bytes_get_size(bytes),
	                tiny_png, sizeof tiny_png);
}

static void
test_pixen(void)
{
	g_autoptr(AiPixellabClient) client = new_client();
	g_autoptr(GError) error = NULL;
	guint i;

	/* operation image + model pixen, and the model alone. */
	for (i = 0; i < 2; i++)
	{
		g_autoptr(AiMediaRequest) request = request_for(AI_PIXELLAB_MODEL_PIXEN, "cute dragon",
		                                                128, 128);
		g_autoptr(AiMediaJob) job = NULL;
		g_autoptr(GBytes) bytes = NULL;
		g_autofree gchar *job_id = NULL;

		if (i == 0)
		{
			ai_media_request_set_param_string(request, "operation", "image");
		}
		job_id = media_submit(AI_MEDIA_GENERATOR(client), request, &error);
		g_assert_no_error(error);
		g_assert_cmpuint(media_mock_hits("POST /create-image-pixen"), ==, i + 1);

		job = media_poll(AI_MEDIA_GENERATOR(client), job_id, &error);
		g_assert_no_error(error);
		/* Billed to the subscription: a generation, no dollar figure. */
		g_assert_cmpint(ai_media_job_get_credits(job), ==, 1);
		g_assert_cmpint(ai_media_job_get_cost_micro_usd(job), ==, AI_MEDIA_COST_UNKNOWN);

		/* A bare payload becomes a data URL too. */
		bytes = media_download(AI_MEDIA_GENERATOR(client),
		                       ai_media_job_get_result_url(job, "image"), &error);
		g_assert_no_error(error);
		g_assert_cmpuint(g_bytes_get_size(bytes), ==, sizeof tiny_png);
	}
}

static void
test_animate_frames(void)
{
	g_autoptr(AiPixellabClient) client = new_client();
	g_autoptr(AiMediaRequest) request = request_for("animate", "human mage", 64, 64);
	g_autoptr(GError) error = NULL;
	g_autoptr(AiMediaJob) job = NULL;
	g_autofree gchar *job_id = NULL;

	ai_media_request_set_param_string(request, "action", "walk");
	job_id = media_submit(AI_MEDIA_GENERATOR(client), request, &error);
	g_assert_no_error(error);

	job = media_poll(AI_MEDIA_GENERATOR(client), job_id, &error);
	g_assert_no_error(error);
	g_assert_nonnull(ai_media_job_get_result_url(job, "frame:0"));
	g_assert_nonnull(ai_media_job_get_result_url(job, "frame:1"));
	g_assert_null(ai_media_job_get_result_url(job, "frame:2"));
	g_assert_cmpint(ai_media_job_get_cost_micro_usd(job), ==, 10000);
}

/* ---------------------------------------------------------------------- */
/* Local refusals                                                         */
/* ---------------------------------------------------------------------- */

static void
test_size_limits(void)
{
	static const struct
	{
		const gchar *operation;
		gint         width;
		gint         height;
		const gchar *expect;
	} refused[] = {
		{ "image", 401, 64, "16 to 400" },
		{ "image", 8, 8, "16 to 400" },
		{ "pixen", 18, 18, "divisible by 4" },
		{ "pixen", 772, 64, "16 to 768" },
		{ "bitforge", 201, 32, "16 to 200" },
		{ "rotate", 300, 300, "16 to 200" },
		{ "inpaint", 15, 64, "16 to 200" },
		{ "animate", 32, 32, "only 64x64" },
		{ "character-4", 129, 64, "16 to 128" },
		{ "character-8", 64, 200, "16 to 128" },
		{ "isometric-tile", 65, 32, "16 to 64" },
		{ "map-object", 31, 64, "32 to 400" },
		{ "map-object", 401, 64, "32 to 400" },
		{ "image", 0, 0, "needs image_size" },
	};
	g_autoptr(AiPixellabClient) client = new_client();
	guint i;

	for (i = 0; i < G_N_ELEMENTS(refused); i++)
	{
		/* rotate takes no prompt, and would be refused for that first. */
		g_autoptr(AiMediaRequest) request = request_for(refused[i].operation,
		                                                g_strcmp0(refused[i].operation, "rotate") != 0
		                                                    ? "x" : NULL,
		                                                refused[i].width, refused[i].height);
		g_autoptr(GError) error = NULL;
		g_autofree gchar *job_id = NULL;

		job_id = media_submit(AI_MEDIA_GENERATOR(client), request, &error);
		g_assert_null(job_id);
		g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
		if (strstr(error->message, refused[i].expect) == NULL)
		{
			g_test_message("%s %dx%d: %s", refused[i].operation, refused[i].width,
			               refused[i].height, error->message);
		}
		g_assert_nonnull(strstr(error->message, refused[i].expect));
	}

	/* Nothing above was sent. */
	g_assert_cmpuint(media_mock_hits("POST /rotate"), ==, 0);
	g_assert_cmpuint(media_mock_hits("POST /create-isometric-tile"), ==, 0);
	g_assert_cmpuint(media_mock_hits("POST /map-objects"), ==, 0);

	/* A map object's size is optional; the limit applies only when it is given. */
	{
		g_autoptr(AiMediaRequest) request = request_for("map-object", "wooden chest", 0, 0);
		g_autoptr(GError) error = NULL;
		g_autofree gchar *job_id = media_submit(AI_MEDIA_GENERATOR(client), request, &error);

		g_assert_no_error(error);
		g_assert_cmpstr(job_id, ==, "map-object:obj-1:-:bg-m");
	}
}

static void
test_prompt_routing(void)
{
	g_autoptr(AiPixellabClient) client = new_client();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *job_id = NULL;

	/* rotate has no description: a prompt is refused, not dropped. */
	{
		g_autoptr(AiMediaRequest) request = request_for("rotate", "turn around", 64, 64);

		job_id = media_submit(AI_MEDIA_GENERATOR(client), request, &error);
		g_assert_null(job_id);
		g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
		g_assert_nonnull(strstr(error->message, "takes no prompt"));
		g_clear_error(&error);
	}

	/* character-animate: the prompt is the motion. */
	{
		g_autoptr(AiMediaRequest) request = request_for("character-animate", "swings a sword", 0, 0);
		g_autoptr(JsonObject) body = NULL;

		ai_media_request_set_param_string(request, "character_id", "char-1");
		job_id = media_submit(AI_MEDIA_GENERATOR(client), request, &error);
		g_assert_no_error(error);
		g_assert_cmpstr(job_id, ==, "character-animate:char-1:grp-1:bg-a1,bg-a2");
		body = media_mock_body_object("POST /characters/animations");
		g_assert_cmpstr(json_object_get_string_member(body, "action_description"), ==, "swings a sword");
		g_assert_cmpstr(json_object_get_string_member(body, "character_id"), ==, "char-1");
		g_assert_false(json_object_has_member(body, "prompt"));
		g_clear_pointer(&job_id, g_free);
	}

	/* An explicit description wins over the prompt. */
	{
		g_autoptr(AiMediaRequest) request = request_for("bitforge", "the prompt", 32, 32);
		g_autoptr(JsonObject) body = NULL;

		ai_media_request_set_param_string(request, "description", "the parameter");
		job_id = media_submit(AI_MEDIA_GENERATOR(client), request, &error);
		g_assert_no_error(error);
		body = media_mock_body_object("POST /create-image-bitforge");
		g_assert_cmpstr(json_object_get_string_member(body, "description"), ==, "the parameter");
	}
}

/* ---------------------------------------------------------------------- */
/* Background jobs                                                        */
/* ---------------------------------------------------------------------- */

static void
test_character(void)
{
	g_autoptr(AiPixellabClient) client = new_client();
	g_autoptr(AiMediaRequest) request = request_for("character-8", "a knight in plate", 48, 48);
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) zip = NULL;
	g_autofree gchar *job_id = NULL;
	g_autofree gchar *sheet = NULL;
	g_autofree gchar *auth = NULL;
	AiMediaJob *job;

	job_id = media_submit(AI_MEDIA_GENERATOR(client), request, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(job_id, ==, "character-8:char-1:-:bg-c8");

	/* Waiting for a GPU is queued; generating is running. */
	job = media_poll(AI_MEDIA_GENERATOR(client), job_id, &error);
	g_assert_no_error(error);
	g_assert_cmpint(ai_media_job_get_state(job), ==, AI_MEDIA_JOB_STATE_QUEUED);
	g_assert_cmpstr(ai_media_job_get_provider_status(job), ==, "processing");
	/* The submit's usage stands in until the job reports its own. */
	g_assert_cmpint(ai_media_job_get_cost_micro_usd(job), ==, 20000);
	g_clear_object(&job);

	job = media_poll(AI_MEDIA_GENERATOR(client), job_id, &error);
	g_assert_no_error(error);
	g_assert_cmpint(ai_media_job_get_state(job), ==, AI_MEDIA_JOB_STATE_RUNNING);
	g_clear_object(&job);

	job = media_poll(AI_MEDIA_GENERATOR(client), job_id, &error);
	g_assert_no_error(error);
	g_assert_cmpint(ai_media_job_get_state(job), ==, AI_MEDIA_JOB_STATE_DONE);
	g_assert_cmpint(ai_media_job_get_cost_micro_usd(job), ==, 20000);
	g_assert_nonnull(ai_media_job_get_result_url(job, "south"));
	g_assert_nonnull(ai_media_job_get_result_url(job, "north-west"));
	g_assert_nonnull(ai_media_job_get_result_url(job, "east"));
	sheet = g_strdup_printf("%s/characters/char-1/spritesheet", media_mock->base_url);
	g_assert_cmpstr(ai_media_job_get_result_url(job, "spritesheet"), ==, sheet);
	g_assert_cmpuint(ai_media_job_get_n_result_urls(job), ==, 9);

	/* The export is public by character id: fetched without the token. */
	zip = media_download(AI_MEDIA_GENERATOR(client), sheet, &error);
	g_assert_no_error(error);
	g_assert_cmpmem(g_bytes_get_data(zip, NULL), 4, "PK\x03\x04", 4);
	auth = media_mock_header("GET /characters/char-1/spritesheet", "authorization");
	g_assert_null(auth);
	g_clear_object(&job);
}

/* PixelLab's documented eight-direction endpoint; same character, same results. */
static void
test_character_v3(void)
{
	g_autoptr(AiPixellabClient) client = new_client();
	g_autoptr(AiMediaRequest) request = request_for("character-v3", "a knight in plate", 0, 0);
	g_autoptr(AiMediaRequest) tiny = request_for("character-v3", "a knight in plate", 16, 16);
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonObject) body = NULL;
	g_autofree gchar *job_id = NULL;

	job_id = media_submit(AI_MEDIA_GENERATOR(client), request, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(job_id, ==, "character-v3:char-1:-:bg-c8");
	body = media_mock_body_object("POST /create-character-v3");
	g_assert_cmpstr(json_object_get_string_member(body, "description"), ==, "a knight in plate");

	g_assert_null(media_submit(AI_MEDIA_GENERATOR(client), tiny, &error));
	g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
	g_assert_nonnull(strstr(error->message, "32 to 256"));
}

/* A song: two takes in one job, resumable, neither called a sound. */
static void
test_music(void)
{
	g_autoptr(AiPixellabClient) client = new_client();
	g_autoptr(AiPixellabClient) fresh = new_client();
	g_autoptr(AiMediaRequest) request = request_for("music", "slow marimba, a swamp at night", 0, 0);
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonObject) body = NULL;
	g_autoptr(GBytes) mp3 = NULL;
	g_autofree gchar *job_id = NULL;
	g_autofree gchar *auth = NULL;
	JsonArray *songs;
	AiMediaJob *job;

	ai_media_request_set_param_int(request, "bpm", 80);
	job_id = media_submit(AI_MEDIA_GENERATOR(client), request, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(job_id, ==, "music:song-1,song-2:-:bg-song");
	body = media_mock_body_object("POST /music");
	g_assert_cmpstr(json_object_get_string_member(body, "style"), ==, "slow marimba, a swamp at night");
	g_assert_cmpint(json_object_get_int_member(body, "bpm"), ==, 80);
	g_assert_false(json_object_has_member(body, "prompt"));

	job = media_poll(AI_MEDIA_GENERATOR(client), job_id, &error);
	g_assert_no_error(error);
	g_assert_cmpint(ai_media_job_get_state(job), ==, AI_MEDIA_JOB_STATE_RUNNING);
	g_clear_object(&job);

	/* The job is complete but a take is not stored yet: still running. */
	job = media_poll(AI_MEDIA_GENERATOR(client), job_id, &error);
	g_assert_no_error(error);
	g_assert_cmpint(ai_media_job_get_state(job), ==, AI_MEDIA_JOB_STATE_RUNNING);
	g_clear_object(&job);

	/* A fresh process has only the id. */
	job = media_poll(AI_MEDIA_GENERATOR(fresh), job_id, &error);
	g_assert_no_error(error);
	g_assert_cmpint(ai_media_job_get_state(job), ==, AI_MEDIA_JOB_STATE_DONE);
	g_assert_cmpint(ai_media_job_get_credits(job), ==, 10);
	g_assert_true(g_str_has_suffix(ai_media_job_get_result_url(job, AI_PIXELLAB_RESULT_MUSIC), "/song-1.mp3"));
	g_assert_true(g_str_has_suffix(ai_media_job_get_result_url(job, "music:1"), "/song-2.mp3"));
	g_assert_null(ai_media_job_get_result_url(job, AI_PIXELLAB_RESULT_SOUND));
	g_assert_null(ai_media_job_get_result_url(job, "loop-files"));
	songs = json_object_get_array_member(json_node_get_object(ai_media_job_get_output(job)), "songs");
	g_assert_cmpuint(json_array_get_length(songs), ==, 2);
	g_assert_cmpstr(json_object_get_string_member(json_array_get_object_element(songs, 1), "id"),
	                ==, "song-2");

	/* The audio is public: fetched without the token. */
	mp3 = media_download(AI_MEDIA_GENERATOR(client),
	                     ai_media_job_get_result_url(job, AI_PIXELLAB_RESULT_MUSIC), &error);
	g_assert_no_error(error);
	auth = media_mock_header("GET /storage/song-1.mp3", "authorization");
	g_assert_null(auth);
	g_clear_object(&job);
}

static void
test_music_loop(void)
{
	g_autoptr(AiPixellabClient) client = new_client();
	g_autoptr(AiMediaRequest) request = request_for("music-loop", NULL, 0, 0);
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonObject) body = NULL;
	g_autofree gchar *job_id = NULL;
	JsonObject *take;
	AiMediaJob *job;

	/* Without the song, with one that is a path, or with anything else. */
	g_assert_null(media_submit(AI_MEDIA_GENERATOR(client), request, &error));
	g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
	g_assert_nonnull(strstr(error->message, "song_id"));
	g_clear_error(&error);
	ai_media_request_set_param_string(request, "song_id", "../balance");
	g_assert_null(media_submit(AI_MEDIA_GENERATOR(client), request, &error));
	g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
	g_clear_error(&error);
	{
		g_autoptr(AiMediaRequest) extra = request_for("music-loop", NULL, 0, 0);

		ai_media_request_set_param_string(extra, "song_id", "song-1");
		ai_media_request_set_param_int(extra, "bpm", 90);
		g_assert_null(media_submit(AI_MEDIA_GENERATOR(client), extra, &error));
		g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
		g_clear_error(&error);
	}

	ai_media_request_set_param_string(request, "song_id", "song-1");
	job_id = media_submit(AI_MEDIA_GENERATOR(client), request, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(job_id, ==, "music-loop:loop-1,loop-2:-:bg-loop");
	body = media_mock_body_object("POST /music/song-1/loop");
	g_assert_cmpuint(json_object_get_size(body), ==, 0);

	/* One take failed: the other is the job, under its own number. */
	job = media_poll(AI_MEDIA_GENERATOR(client), job_id, &error);
	g_assert_no_error(error);
	g_assert_cmpint(ai_media_job_get_state(job), ==, AI_MEDIA_JOB_STATE_DONE);
	g_assert_null(ai_media_job_get_result_url(job, "music"));
	g_assert_nonnull(ai_media_job_get_result_url(job, "music:1"));
	g_assert_nonnull(ai_media_job_get_result_url(job, "loop-files:1"));
	take = json_node_get_object(ai_media_job_get_output(job));
	take = json_array_get_object_element(json_object_get_array_member(take, "songs"), 1);
	g_assert_cmpfloat(json_object_get_double_member(take, "loop_start_s"), ==, 4.5);
	g_assert_cmpfloat(json_object_get_double_member(take, "loop_end_s"), ==, 52.25);
	g_clear_object(&job);

	/* Both failed: so did the job, and it says why. */
	job = media_poll(AI_MEDIA_GENERATOR(client), "music:bad,loop-1:-:bg-loop", &error);
	g_assert_no_error(error);
	g_assert_cmpint(ai_media_job_get_state(job), ==, AI_MEDIA_JOB_STATE_FAILED);
	g_assert_cmpstr(ai_media_job_get_error_message(job), ==, "No seam found");
	g_clear_object(&job);
}

/* A sound effect: one clip, its own endpoint, its own result. */
static void
test_sound_effect(void)
{
	g_autoptr(AiPixellabClient) client = new_client();
	g_autoptr(AiMediaRequest) request = request_for("sound-effect", "a sword slash", 0, 0);
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonObject) body = NULL;
	g_autofree gchar *job_id = NULL;
	AiMediaJob *job;

	ai_media_request_set_param_int(request, "seconds", 1);
	job_id = media_submit(AI_MEDIA_GENERATOR(client), request, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(job_id, ==, "sound-effect:sfx-1:-:bg-sfx");
	/* The one endpoint whose own field is `prompt`. */
	body = media_mock_body_object("POST /sound-effects");
	g_assert_cmpstr(json_object_get_string_member(body, "prompt"), ==, "a sword slash");
	g_assert_cmpuint(json_object_get_size(body), ==, 2);

	job = media_poll(AI_MEDIA_GENERATOR(client), job_id, &error);
	g_assert_no_error(error);
	g_assert_cmpint(ai_media_job_get_state(job), ==, AI_MEDIA_JOB_STATE_DONE);
	g_assert_true(g_str_has_suffix(ai_media_job_get_result_url(job, AI_PIXELLAB_RESULT_SOUND), "/s.wav"));
	g_assert_null(ai_media_job_get_result_url(job, AI_PIXELLAB_RESULT_MUSIC));
	g_assert_cmpuint(ai_media_job_get_n_result_urls(job), ==, 1);
	g_assert_cmpint(json_object_get_int_member(json_node_get_object(ai_media_job_get_output(job)),
	                                           "duration_ms"), ==, 1000);
	g_clear_object(&job);

	/* Only music has two objects in its id. */
	job = media_poll(AI_MEDIA_GENERATOR(client), "sound-effect:sfx-1,sfx-2:-:bg-sfx", &error);
	g_assert_null(job);
	g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
}

static void
test_music_text(void)
{
	g_autoptr(AiPixellabClient) client = new_client();
	g_autoptr(AiMediaRequest) idea = request_for("music-style", "spooky swamp", 0, 0);
	g_autoptr(AiMediaRequest) topic = request_for("music-lyrics", "a knight's last stand", 0, 0);
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonObject) body = NULL;
	g_autoptr(GBytes) text = NULL;
	g_autofree gchar *style_id = NULL;
	g_autofree gchar *lyrics_id = NULL;
	AiMediaJob *job;

	style_id = media_submit(AI_MEDIA_GENERATOR(client), idea, &error);
	g_assert_no_error(error);
	job = media_poll(AI_MEDIA_GENERATOR(client), style_id, &error);
	g_assert_no_error(error);
	g_assert_cmpint(ai_media_job_get_cost_micro_usd(job), ==, 2000);
	text = media_download(AI_MEDIA_GENERATOR(client), ai_media_job_get_result_url(job, "style"), &error);
	g_assert_no_error(error);
	g_assert_cmpmem(g_bytes_get_data(text, NULL), g_bytes_get_size(text), "Slow marimba over frogs.", 24);
	g_clear_object(&job);

	lyrics_id = media_submit(AI_MEDIA_GENERATOR(client), topic, &error);
	g_assert_no_error(error);
	body = media_mock_body_object("POST /music/lyrics");
	g_assert_cmpstr(json_object_get_string_member(body, "topic"), ==, "a knight's last stand");
	job = media_poll(AI_MEDIA_GENERATOR(client), lyrics_id, &error);
	g_assert_no_error(error);
	g_assert_nonnull(ai_media_job_get_result_url(job, "lyrics"));
	g_assert_nonnull(ai_media_job_get_result_url(job, "lyrics:1"));
	g_assert_nonnull(ai_media_job_get_output(job));
	g_clear_object(&job);
}

/* Polls once and expects an answer. */
static AiMediaJob *
poll_ok(
	AiPixellabClient *client,
	const gchar      *job_id
){
	g_autoptr(GError) error = NULL;
	AiMediaJob *job = media_poll(AI_MEDIA_GENERATOR(client), job_id, &error);

	g_assert_no_error(error);
	return job;
}

/* Submits a request and expects this job id. */
static void
submit_ok(
	AiPixellabClient *client,
	AiMediaRequest   *request,
	const gchar      *expected
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *job_id = media_submit(AI_MEDIA_GENERATOR(client), request, &error);

	g_assert_no_error(error);
	g_assert_cmpstr(job_id, ==, expected);
}

/* Submits a request and expects it to be refused before it is sent. */
static void
submit_refused(
	AiPixellabClient *client,
	AiMediaRequest   *request,
	const gchar      *says
){
	g_autoptr(GError) error = NULL;

	g_assert_null(media_submit(AI_MEDIA_GENERATOR(client), request, &error));
	g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
	g_assert_nonnull(strstr(error->message, says));
}

static void
test_object_8(void)
{
	g_autoptr(AiPixellabClient) client = new_client();
	g_autoptr(AiMediaRequest) request = request_for("object-8", "an oak barrel", 0, 0);
	g_autoptr(AiMediaRequest) small = request_for("object-8", "an oak barrel", 0, 0);
	g_autoptr(AiMediaRequest) mossy = request_for("object-state", "covered in moss", 0, 0);
	g_autoptr(AiMediaRequest) nameless = request_for("object-state", "covered in moss", 0, 0);
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonObject) body = NULL;
	g_autoptr(JsonObject) state = NULL;
	g_autoptr(GBytes) zip = NULL;
	g_autofree gchar *auth = NULL;
	g_autofree gchar *elsewhere = NULL;
	AiMediaJob *job;

	ai_media_request_set_param_int(request, "size", 48);
	submit_ok(client, request, "object-8:ob-8:-:bg-a1");
	body = media_mock_body_object("POST /create-8-direction-object");
	g_assert_cmpstr(json_object_get_string_member(body, "description"), ==, "an oak barrel");
	g_assert_cmpint(json_object_get_int_member(body, "size"), ==, 48);

	job = poll_ok(client, "object-8:ob-8:-:bg-a1");
	g_assert_cmpint(ai_media_job_get_state(job), ==, AI_MEDIA_JOB_STATE_DONE);
	g_assert_cmpstr(ai_media_job_get_provider_status(job), ==, "completed");
	g_assert_nonnull(ai_media_job_get_result_url(job, "south"));
	g_assert_nonnull(ai_media_job_get_result_url(job, "north-west"));
	g_assert_null(ai_media_job_get_result_url(job, "image"));

	/* Its sheet is behind the token, which goes to that path and no other. */
	zip = media_download(AI_MEDIA_GENERATOR(client),
	                     ai_media_job_get_result_url(job, "spritesheet"), &error);
	g_assert_no_error(error);
	g_assert_cmpmem(g_bytes_get_data(zip, NULL), 4, "PK\x03\x04", 4);
	g_clear_object(&job);
	elsewhere = g_strdup_printf("%s/objects/a/../../storage/spritesheet", media_mock->base_url);
	g_clear_pointer(&zip, g_bytes_unref);
	zip = media_download(AI_MEDIA_GENERATOR(client), elsewhere, &error);
	auth = media_mock_header("GET /storage/spritesheet", "authorization");
	g_assert_null(auth);
	g_clear_error(&error);

	ai_media_request_set_param_int(small, "size", 16);
	submit_refused(client, small, "24 to 168");

	/* A state is a new object, made from one named in the path. */
	submit_refused(client, nameless, "object_id");
	ai_media_request_set_param_string(mossy, "object_id", "ob-8");
	submit_ok(client, mossy, "object-state:ob-mossy:-:bg-a1");
	state = media_mock_body_object("POST /objects/ob-8/states");
	g_assert_cmpstr(json_object_get_string_member(state, "edit_description"), ==, "covered in moss");
	g_assert_false(json_object_has_member(state, "object_id"));

	job = poll_ok(client, "object-8:ob-failed:-:bg-a1");
	g_assert_cmpint(ai_media_job_get_state(job), ==, AI_MEDIA_JOB_STATE_FAILED);
	g_clear_object(&job);
}

/* A one-direction object can be a pack to choose from. */
static void
test_object_review(void)
{
	g_autoptr(AiPixellabClient) client = new_client();
	g_autoptr(AiMediaRequest) request = request_for("object-1", "a potion", 0, 0);
	g_autoptr(AiMediaRequest) choose = request_for("object-select", NULL, 0, 0);
	g_autoptr(AiMediaRequest) dismiss = request_for("object-dismiss", NULL, 0, 0);
	g_autoptr(JsonNode) indices = json_from_string("[0,1]", NULL);
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonObject) body = NULL;
	g_autofree gchar *chosen = NULL;
	g_autofree gchar *dismissed = NULL;
	JsonArray *made;
	AiMediaJob *job;

	submit_ok(client, request, "object-1:ob-pack:-:bg-a1");
	job = poll_ok(client, "object-1:ob-pack:-:bg-a1");
	g_assert_cmpint(ai_media_job_get_state(job), ==, AI_MEDIA_JOB_STATE_DONE);
	g_assert_cmpstr(ai_media_job_get_provider_status(job), ==, "review");
	g_assert_nonnull(ai_media_job_get_result_url(job, "candidate:0"));
	g_assert_nonnull(ai_media_job_get_result_url(job, "candidate:1"));
	g_assert_null(ai_media_job_get_result_url(job, "image"));
	g_clear_object(&job);

	/* Keeping two makes two objects: the answer is their ids, not a file. */
	ai_media_request_set_param_string(choose, "object_id", "ob-pack");
	ai_media_request_set_param_json(choose, "indices", indices);
	chosen = media_submit(AI_MEDIA_GENERATOR(client), choose, &error);
	g_assert_no_error(error);
	body = media_mock_body_object("POST /objects/ob-pack/select-frames");
	g_assert_cmpuint(json_object_get_size(body), ==, 1);
	job = poll_ok(client, chosen);
	g_assert_cmpint(ai_media_job_get_state(job), ==, AI_MEDIA_JOB_STATE_DONE);
	g_assert_cmpuint(ai_media_job_get_n_result_urls(job), ==, 0);
	made = json_object_get_array_member(json_node_get_object(ai_media_job_get_output(job)),
	                                    "created_object_ids");
	g_assert_cmpstr(json_array_get_string_element(made, 1), ==, "ob-3");
	g_clear_object(&job);

	ai_media_request_set_param_string(dismiss, "object_id", "ob-pack");
	dismissed = media_submit(AI_MEDIA_GENERATOR(client), dismiss, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(media_mock_hits("POST /objects/ob-pack/dismiss-review"), ==, 1);

	/* Discarding takes no indices, so someone who sent some meant to keep them. */
	ai_media_request_set_param_json(dismiss, "indices", indices);
	submit_refused(client, dismiss, "no parameter but object_id");
	g_assert_cmpuint(media_mock_hits("POST /objects/ob-pack/dismiss-review"), ==, 1);
}

static void
test_object_expand(void)
{
	g_autoptr(AiPixellabClient) client = new_client();
	g_autoptr(AiMediaRequest) request = request_for("object-expand", NULL, 0, 0);
	const gchar *id = "object-expand:ob-1:-:bg-a1";
	AiMediaJob *job;

	ai_media_request_set_param_string(request, "object_id", "ob-1");
	ai_media_request_set_param_string(request, "existing_direction", "south");
	submit_ok(client, request, id);

	job = poll_ok(client, id);
	g_assert_cmpint(ai_media_job_get_state(job), ==, AI_MEDIA_JOB_STATE_RUNNING);
	g_clear_object(&job);

	/* The proposed directions, and a status that says they are only proposed. */
	job = poll_ok(client, id);
	g_assert_cmpint(ai_media_job_get_state(job), ==, AI_MEDIA_JOB_STATE_DONE);
	g_assert_cmpstr(ai_media_job_get_provider_status(job), ==, "review-expansion");
	g_assert_cmpstr(ai_media_job_get_result_url(job, "east"), ==, "https://x/e.png");
	g_clear_object(&job);

	/* Discarded: the object is what it was, one picture. */
	job = poll_ok(client, id);
	g_assert_cmpstr(ai_media_job_get_provider_status(job), ==, "completed");
	g_assert_nonnull(ai_media_job_get_result_url(job, "image"));
	g_assert_null(ai_media_job_get_result_url(job, "east"));
	g_clear_object(&job);
}

static void
test_object_animate(void)
{
	g_autoptr(AiPixellabClient) client = new_client();
	g_autoptr(AiMediaRequest) request = request_for("object-animate", "the lid rattles", 0, 0);
	g_autoptr(JsonObject) body = NULL;
	AiMediaJob *job;

	ai_media_request_set_param_string(request, "object_id", "ob-8");
	submit_ok(client, request, "object-animate:ob-8:og-1:bg-a1,bg-a2");
	body = media_mock_body_object("POST /objects/ob-8/animations");
	g_assert_cmpstr(json_object_get_string_member(body, "animation_description"), ==,
	                "the lid rattles");

	/* The two directions that were queued, and no other animation's frames. */
	job = poll_ok(client, "object-animate:ob-8:og-1:bg-a1,bg-a2");
	g_assert_cmpint(ai_media_job_get_state(job), ==, AI_MEDIA_JOB_STATE_DONE);
	g_assert_cmpstr(ai_media_job_get_result_url(job, "south:1"), ==, "https://x/s1.png");
	g_assert_cmpstr(ai_media_job_get_result_url(job, "east:0"), ==, "https://x/e0.png");
	g_assert_null(ai_media_job_get_result_url(job, "west:0"));
	g_assert_null(ai_media_job_get_result_url(job, "north:0"));
	g_clear_object(&job);
}

/* The frames are in the job alone, and PixelLab deletes the job. */
static void
test_animate_v3(void)
{
	g_autoptr(AiPixellabClient) client = new_client();
	g_autoptr(AiPixellabClient) late = new_client();
	g_autoptr(AiMediaRequest) request = request_for("animate-v3", "walking", 0, 0);
	g_autoptr(GBytes) png = g_bytes_new_static(tiny_png, sizeof tiny_png);
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) frame = ai_pixellab_image_node_new(png, &error);
	g_autoptr(JsonObject) body = NULL;
	const gchar *id = "animate-v3:-:-:bg-v3";
	AiMediaJob *job;

	g_assert_no_error(error);
	ai_media_request_set_param_json(request, "first_frame", frame);
	submit_ok(client, request, id);
	body = media_mock_body_object("POST /animate-with-text-v3");
	g_assert_cmpstr(json_object_get_string_member(body, "action"), ==, "walking");
	g_assert_true(json_object_has_member(body, "first_frame"));

	job = poll_ok(client, id);
	g_assert_cmpint(ai_media_job_get_state(job), ==, AI_MEDIA_JOB_STATE_RUNNING);
	g_clear_object(&job);
	job = poll_ok(client, id);
	g_assert_cmpint(ai_media_job_get_state(job), ==, AI_MEDIA_JOB_STATE_DONE);
	g_assert_cmpint(ai_media_job_get_cost_micro_usd(job), ==, 30000);
	g_assert_nonnull(ai_media_job_get_result_url(job, "frame:1"));
	g_clear_object(&job);

	/* The client that saw it done still has it; another is told it is gone. */
	job = poll_ok(client, id);
	g_assert_nonnull(ai_media_job_get_result_url(job, "frame:0"));
	g_clear_object(&job);
	job = media_poll(AI_MEDIA_GENERATOR(late), id, &error);
	g_assert_null(job);
	g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
	g_assert_nonnull(strstr(error->message, "no longer has"));
}

static void
test_remove_background(void)
{
	g_autoptr(AiPixellabClient) client = new_client();
	g_autoptr(AiMediaRequest) request = request_for("remove-background", "a knight", 400, 1);
	g_autoptr(AiMediaRequest) large = request_for("remove-background", NULL, 401, 64);
	g_autoptr(GBytes) png = g_bytes_new_static(tiny_png, sizeof tiny_png);
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) image = ai_pixellab_image_node_new(png, &error);
	g_autoptr(JsonObject) body = NULL;
	g_autofree gchar *job_id = NULL;
	AiMediaJob *job;

	g_assert_no_error(error);
	ai_media_request_set_param_json(request, "image", image);
	job_id = media_submit(AI_MEDIA_GENERATOR(client), request, &error);
	g_assert_no_error(error);
	/* The prompt is the hint about what to keep. */
	body = media_mock_body_object("POST /remove-background");
	g_assert_cmpstr(json_object_get_string_member(body, "text"), ==, "a knight");
	job = poll_ok(client, job_id);
	g_assert_nonnull(ai_media_job_get_result_url(job, "image"));
	g_clear_object(&job);

	submit_refused(client, large, "1 to 400");
}

static void
test_character_animate(void)
{
	g_autoptr(AiPixellabClient) client = new_client();
	g_autoptr(GError) error = NULL;
	g_autoptr(AiMediaJob) job = NULL;

	/*
	 * One job per direction; bg-a2 has been cleaned up (404), which is
	 * not a failure.  A fresh client resumes from the id alone.
	 */
	job = media_poll(AI_MEDIA_GENERATOR(client), "character-animate:char-1:grp-1:bg-a1,bg-a2",
	                 &error);
	g_assert_no_error(error);
	g_assert_cmpint(ai_media_job_get_state(job), ==, AI_MEDIA_JOB_STATE_DONE);
	g_assert_cmpuint(media_mock_hits("GET /background-jobs/bg-a2"), >=, 1);
	g_assert_nonnull(ai_media_job_get_result_url(job, "south:0"));
	g_assert_nonnull(ai_media_job_get_result_url(job, "south:1"));
	g_assert_nonnull(ai_media_job_get_result_url(job, "east:0"));
	/* Only this animation's group, not the idle one beside it. */
	g_assert_cmpuint(ai_media_job_get_n_result_urls(job), ==, 4);
	g_assert_nonnull(ai_media_job_get_result_url(job, "spritesheet"));
	g_clear_object(&job);

	/* Without a group, every animation, named by its type. */
	job = media_poll(AI_MEDIA_GENERATOR(client), "character-animate:char-1:-:bg-a1", &error);
	g_assert_no_error(error);
	g_assert_nonnull(ai_media_job_get_result_url(job, "walking:south:1"));
	g_assert_nonnull(ai_media_job_get_result_url(job, "idle:south:0"));
}

static void
test_tileset(void)
{
	g_autoptr(AiPixellabClient) client = new_client();
	g_autoptr(AiMediaRequest) request = ai_media_request_new("tileset-topdown", NULL);
	g_autoptr(GError) error = NULL;
	g_autoptr(AiMediaJob) job = NULL;
	g_autoptr(GBytes) data = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(GBytes) sheet = NULL;
	g_autofree gchar *job_id = NULL;
	g_autofree gchar *query = NULL;

	ai_media_request_set_param_string(request, "lower_description", "ocean");
	ai_media_request_set_param_string(request, "upper_description", "sand");
	job_id = media_submit(AI_MEDIA_GENERATOR(client), request, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(job_id, ==, "tileset-topdown:ts-1:-:bg-t");

	job = media_poll(AI_MEDIA_GENERATOR(client), job_id, &error);
	g_assert_no_error(error);
	g_assert_cmpint(ai_media_job_get_state(job), ==, AI_MEDIA_JOB_STATE_DONE);

	/* Asked with a layout, or the reply carries no sheet. */
	query = media_mock_query("GET /tilesets/ts-1");
	g_assert_cmpstr(query, ==, "layout=tileset15");

	sheet = media_download(AI_MEDIA_GENERATOR(client), ai_media_job_get_result_url(job, "sheet"),
	                       &error);
	g_assert_no_error(error);
	g_assert_cmpuint(g_bytes_get_size(sheet), ==, sizeof tiny_png);

	/* The tiles and their corners, as JSON, for placing them. */
	g_assert_true(g_str_has_prefix(ai_media_job_get_result_url(job, "tileset"),
	                               "data:application/json;base64,"));
	data = media_download(AI_MEDIA_GENERATOR(client), ai_media_job_get_result_url(job, "tileset"),
	                      &error);
	g_assert_no_error(error);
	g_assert_true(json_parser_load_from_data(parser, g_bytes_get_data(data, NULL),
	                                         (gssize)g_bytes_get_size(data), NULL));
	g_assert_true(json_object_has_member(json_node_get_object(json_parser_get_root(parser)),
	                                     "tileset"));
}

static void
test_isometric_locked(void)
{
	g_autoptr(AiPixellabClient) client = new_client();
	g_autoptr(GError) error = NULL;
	AiMediaJob *job;

	/* 423 while the tile is stored: running, not an error. */
	job = media_poll(AI_MEDIA_GENERATOR(client), "isometric-tile:iso-1:-:bg-i", &error);
	g_assert_no_error(error);
	g_assert_cmpint(ai_media_job_get_state(job), ==, AI_MEDIA_JOB_STATE_RUNNING);
	g_clear_object(&job);

	job = media_poll(AI_MEDIA_GENERATOR(client), "isometric-tile:iso-1:-:bg-i", &error);
	g_assert_no_error(error);
	g_assert_cmpint(ai_media_job_get_state(job), ==, AI_MEDIA_JOB_STATE_DONE);
	g_assert_nonnull(ai_media_job_get_result_url(job, "image"));
	g_clear_object(&job);
}

static void
test_failures(void)
{
	g_autoptr(AiPixellabClient) client = new_client();
	g_autoptr(GError) error = NULL;
	AiMediaJob *job;

	/* A failed background job is a failed job, with its reason. */
	job = media_poll(AI_MEDIA_GENERATOR(client), "map-object:obj-1:-:bg-m", &error);
	g_assert_no_error(error);
	g_assert_cmpint(ai_media_job_get_state(job), ==, AI_MEDIA_JOB_STATE_FAILED);
	g_assert_cmpstr(ai_media_job_get_error_message(job), ==, "Refused by moderation");
	g_clear_object(&job);

	/* 410 Gone from the object: failed for good. */
	job = media_poll(AI_MEDIA_GENERATOR(client), "map-object:obj-2:-:bg-m2", &error);
	g_assert_no_error(error);
	g_assert_cmpint(ai_media_job_get_state(job), ==, AI_MEDIA_JOB_STATE_FAILED);
	g_assert_cmpstr(ai_media_job_get_error_message(job), ==, "Generation failed permanently");
	g_clear_object(&job);

	/* An unknown word is an error, never a guess. */
	job = media_poll(AI_MEDIA_GENERATOR(client), "map-object:obj-1:-:bg-weird", &error);
	g_assert_null(job);
	g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_RESPONSE);
	g_assert_nonnull(strstr(error->message, "teleporting"));
}

/* ---------------------------------------------------------------------- */
/* Errors                                                                 */
/* ---------------------------------------------------------------------- */

static GError *
submit_described(
	AiPixellabClient *client,
	const gchar      *description
){
	g_autoptr(AiMediaRequest) request = request_for("image", description, 32, 32);
	g_autofree gchar *job_id = NULL;
	GError *error = NULL;

	job_id = media_submit(AI_MEDIA_GENERATOR(client), request, &error);
	g_assert_null(job_id);
	g_assert_nonnull(error);
	assert_no_key(error->message);
	return error;
}

static void
test_error_envelopes(void)
{
	g_autoptr(AiPixellabClient) client = new_client();
	g_autoptr(AiPixellabClient) wrong = ai_pixellab_client_new_with_api_key(TEST_KEY "-x");
	GError *error;

	error = submit_described(client, "broke");
	g_assert_error(error, AI_ERROR, AI_ERROR_INSUFFICIENT_QUOTA);
	g_assert_nonnull(strstr(error->message, "insufficient credits"));
	g_error_free(error);

	error = submit_described(client, "busy");
	g_assert_error(error, AI_ERROR, AI_ERROR_RATE_LIMITED);
	g_assert_nonnull(strstr(error->message, "HTTP 429"));
	g_assert_nonnull(strstr(error->message, "retry after 3 s"));
	g_error_free(error);

	error = submit_described(client, "flooded");
	g_assert_error(error, AI_ERROR, AI_ERROR_RATE_LIMITED);
	g_assert_nonnull(strstr(error->message, "HTTP 529"));
	g_assert_nonnull(strstr(error->message, "rate limit exceeded"));
	g_error_free(error);

	/* FastAPI's validation list, flattened to the field and the reason. */
	error = submit_described(client, "invalid");
	g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
	g_assert_nonnull(strstr(error->message, "width: Input should be less than or equal to 400"));
	g_error_free(error);

	/* A 401 that echoes the token: redacted. */
	ai_pixellab_client_set_base_url(wrong, media_mock->base_url);
	error = submit_described(wrong, "anything");
	g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_API_KEY);
	g_assert_nonnull(strstr(error->message, "[REDACTED]"));
	g_error_free(error);
}

static void
test_refused_locally(void)
{
	g_autoptr(AiPixellabClient) client = new_client();
	g_autoptr(AiPixellabClient) keyless = ai_pixellab_client_new();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *job_id = NULL;
	AiMediaJob *job;

	{
		g_autoptr(AiMediaRequest) request = request_for("ui-asset", "x", 32, 32);

		job_id = media_submit(AI_MEDIA_GENERATOR(client), request, &error);
		g_assert_null(job_id);
		g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
		g_assert_nonnull(strstr(error->message, "character-8"));
		g_clear_error(&error);
	}

	/* Ids are spliced into paths. */
	job = media_poll(AI_MEDIA_GENERATOR(client), "character-8:../balance:-:bg-c8", &error);
	g_assert_null(job);
	g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
	g_clear_error(&error);
	job = media_poll(AI_MEDIA_GENERATOR(client), "image:x:-:bg-c8", &error);
	g_assert_null(job);
	g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
	g_clear_error(&error);

	/* A synchronous job belongs to the client that made it. */
	job = media_poll(AI_MEDIA_GENERATOR(client), "sync:not-ours", &error);
	g_assert_null(job);
	g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
	g_clear_error(&error);

	{
		g_autoptr(AiMediaRequest) request = request_for("image", "x", 32, 32);

		ai_pixellab_client_set_base_url(keyless, media_mock->base_url);
		job_id = media_submit(AI_MEDIA_GENERATOR(keyless), request, &error);
		g_assert_null(job_id);
		g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_API_KEY);
		g_clear_error(&error);
	}

	/* No estimate endpoint for these operations. */
	g_assert_false(ai_media_generator_can_estimate(AI_MEDIA_GENERATOR(client)));
}

/* ---------------------------------------------------------------------- */
/* Cancel, balance, input images                                          */
/* ---------------------------------------------------------------------- */

static void
test_cancel(void)
{
	g_autoptr(AiPixellabClient) client = new_client();
	g_autoptr(AiMediaRequest) request = request_for("image", "x", 32, 32);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *sync_id = NULL;

	g_assert_true(media_cancel(AI_MEDIA_GENERATOR(client), "map-object:obj-9:-:bg-run", &error));
	g_assert_no_error(error);
	g_assert_cmpuint(media_mock_hits("DELETE /background-jobs/bg-run"), ==, 1);

	g_assert_false(media_cancel(AI_MEDIA_GENERATOR(client), "map-object:obj-9:-:bg-done", &error));
	g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
	g_assert_nonnull(strstr(error->message, "already finished"));
	g_clear_error(&error);

	sync_id = media_submit(AI_MEDIA_GENERATOR(client), request, &error);
	g_assert_no_error(error);
	g_assert_false(media_cancel(AI_MEDIA_GENERATOR(client), sync_id, &error));
	g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
	g_assert_nonnull(strstr(error->message, "nothing to cancel"));
}

static void
test_balance(void)
{
	g_autoptr(AiPixellabClient) client = new_client();
	g_autoptr(GAsyncResult) result = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *status = NULL;
	gint64 micro_usd = 0;
	gdouble generations = 0;
	gdouble total = 0;

	ai_pixellab_client_balance_async(client, NULL, media_store_result, &result);
	media_run_until(&result);
	g_assert_true(ai_pixellab_client_balance_finish(client, result, &micro_usd, &generations,
	                                                &total, &status, &error));
	g_assert_no_error(error);
	g_assert_cmpint(micro_usd, ==, 12500000);
	g_assert_cmpfloat(generations, ==, 180);
	g_assert_cmpfloat(total, ==, 2000);
	g_assert_cmpstr(status, ==, "active");
}

static void
test_image_node(void)
{
	g_autoptr(GBytes) png = g_bytes_new_static(tiny_png, sizeof tiny_png);
	g_autoptr(GBytes) text = g_bytes_new_static("plain text", 10);
	g_autoptr(JsonNode) node = NULL;
	g_autoptr(GError) error = NULL;
	JsonObject *image;

	node = ai_pixellab_image_node_new(png, &error);
	g_assert_no_error(error);
	image = json_node_get_object(node);
	g_assert_cmpstr(json_object_get_string_member(image, "type"), ==, "base64");
	g_assert_cmpstr(json_object_get_string_member(image, "format"), ==, "png");
	g_assert_cmpstr(json_object_get_string_member(image, "base64"), ==, tiny_png_b64);
	g_clear_pointer(&node, json_node_unref);

	node = ai_pixellab_image_node_new(text, &error);
	g_assert_null(node);
	g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
}

static void
test_logs_clean(void)
{
	g_assert_cmpuint(media_log_length(), >, 0);
	g_assert_true(media_log_contains("pixellab:"));
	g_assert_false(media_log_contains(TEST_KEY));
}

int
main(
	int    argc,
	char **argv
){
	int status;

	tiny_png_b64 = g_base64_encode(tiny_png, sizeof tiny_png);

	media_log_capture_begin();
	g_test_init(&argc, &argv, NULL);
	media_log_capture_handler();
	media_mock_start(pixellab_route);

	g_test_add_func("/pixellab/sync-image", test_sync_image);
	g_test_add_func("/pixellab/pixen", test_pixen);
	g_test_add_func("/pixellab/animate-frames", test_animate_frames);
	g_test_add_func("/pixellab/size-limits", test_size_limits);
	g_test_add_func("/pixellab/prompt-routing", test_prompt_routing);
	g_test_add_func("/pixellab/character", test_character);
	g_test_add_func("/pixellab/character-v3", test_character_v3);
	g_test_add_func("/pixellab/object-8", test_object_8);
	g_test_add_func("/pixellab/object-review", test_object_review);
	g_test_add_func("/pixellab/object-expand", test_object_expand);
	g_test_add_func("/pixellab/object-animate", test_object_animate);
	g_test_add_func("/pixellab/animate-v3", test_animate_v3);
	g_test_add_func("/pixellab/remove-background", test_remove_background);
	g_test_add_func("/pixellab/music", test_music);
	g_test_add_func("/pixellab/music-loop", test_music_loop);
	g_test_add_func("/pixellab/sound-effect", test_sound_effect);
	g_test_add_func("/pixellab/music-text", test_music_text);
	g_test_add_func("/pixellab/character-animate", test_character_animate);
	g_test_add_func("/pixellab/tileset", test_tileset);
	g_test_add_func("/pixellab/isometric-locked", test_isometric_locked);
	g_test_add_func("/pixellab/failures", test_failures);
	g_test_add_func("/pixellab/error-envelopes", test_error_envelopes);
	g_test_add_func("/pixellab/refused-locally", test_refused_locally);
	g_test_add_func("/pixellab/cancel", test_cancel);
	g_test_add_func("/pixellab/balance", test_balance);
	g_test_add_func("/pixellab/image-node", test_image_node);
	g_test_add_func("/pixellab/logs-clean", test_logs_clean);

	status = g_test_run();

	media_mock_stop();
	g_string_free(media_log_text, TRUE);
	g_free(tiny_png_b64);
	return status;
}
