/*
 * test-provider-contract-http.c - The provider contract, over HTTP
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * See provider-contract.h for what a row means, and docs/testing.org for
 * how to add a provider.
 */

#include "provider-contract.h"

/* Anthropic's events. */
#define CLAUDE(type, rest) \
	"event: " type "\ndata: {'type':'" type "'" rest "}\n\n"
#define CLAUDE_BLOCK(index, start, deltas) \
	CLAUDE("content_block_start", ",'index':" index ",'content_block':" start) deltas \
	CLAUDE("content_block_stop", ",'index':" index)
#define CLAUDE_DELTA(index, body) \
	CLAUDE("content_block_delta", ",'index':" index ",'delta':{" body "}")
#define CLAUDE_TOOL(index, id) \
	CLAUDE_BLOCK(index, "{'type':'tool_use','id':'" id "','name':'shell','input':{}}", \
		CLAUDE_DELTA(index, "'type':'input_json_delta','partial_json':'{\\'command\\':'") \
		CLAUDE_DELTA(index, "'type':'input_json_delta','partial_json':'\\'ls\\'}'"))

/* OpenAI's chunks, which Grok and every compatible server speak. */
#define CHUNK(delta, finish) \
	"data: {'id':'c','model':'m','choices':[{'index':0,'delta':" delta "," \
	"'finish_reason':" finish "}]}\n\n"
#define CHUNK_TOOL(index, id) \
	CHUNK("{'tool_calls':[{'index':" index ",'id':'" id "','type':'function','function':" \
	      "{'name':'shell','arguments':'{\\'command\\':'}}]}", "null") \
	CHUNK("{'tool_calls':[{'index':" index ",'function':{'arguments':'\\'ls\\'}'}}]}", "null")
#define CHUNK_CLOSE \
	CHUNK("{}", "'stop'") \
	"data: {'id':'c','model':'m','choices':[],'usage':{'prompt_tokens':5," \
	"'completion_tokens':7}}\n\n" \
	"data: [DONE]\n\n"
#define CHUNK_TEXT CHUNK("{'content':'Hel'}", "null") CHUNK("{'content':'lo'}", "null")
#define CHUNK_CHAT \
	"{'id':'c','model':'m','choices':[{'index':0,'message':{'role':'assistant'," \
	"'content':'Hello'},'finish_reason':'stop'}],'usage':{'prompt_tokens':5," \
	"'completion_tokens':7}}"

#define CANDIDATE(part) \
	"data: {'candidates':[{'content':{'role':'model','parts':[" part "]}}]}\n\n"

#define OLLAMA(message, rest) \
	"{'model':'m','done':false,'message':{'role':'assistant'," message "}" rest "}\n"

static const gchar no_limit[] =
	"an API key has a rate and a balance, not a session allowance with a reset";
static const gchar no_events[] =
	"its streamed tool calls are in the response and publish no events, as the "
	"table in docs/events.org says";
static const gchar no_thinking[] =
	"its reasoning is not reported, as the table in docs/events.org says";
static const gchar eof_is_an_end[] =
	"the last line is only a full stop: the one before it already said how the "
	"answer finished, so cutting the last line loses nothing of it";

static const ContractProvider providers[] = {
	{
		"claude", "claude", NULL,
		CLAUDE("message_start", ",'message':{'id':'m','model':'m','usage':{'input_tokens':5}}"),
		CLAUDE_BLOCK("1", "{'type':'text','text':''}",
			CLAUDE_DELTA("1", "'type':'text_delta','text':'Hel'")
			CLAUDE_DELTA("1", "'type':'text_delta','text':'lo'")),
		CLAUDE_BLOCK("0", "{'type':'thinking','thinking':''}",
			CLAUDE_DELTA("0", "'type':'thinking_delta','thinking':'Hmm'")
			CLAUDE_DELTA("0", "'type':'signature_delta','signature':'x'")),
		{ NULL, NULL },
		CLAUDE_TOOL("2", "t1"), NULL, CLAUDE_TOOL("3", "t2"), NULL,
		CLAUDE("from_the_future", ",'x':[1]") "data: not json\n\n: a comment\n\n",
		CLAUDE("message_delta", ",'delta':{'stop_reason':'end_turn'},'usage':{'output_tokens':7}")
		CLAUDE("message_stop", ""),
		"{'id':'m','model':'m','type':'message','role':'assistant','content':[{'type':'text',"
		"'text':'Hello'}],'stop_reason':'end_turn','usage':{'input_tokens':5,'output_tokens':7}}",
		"event: error\ndata: {'type':'error','error':{'type':'api_error','message':'the model broke'}}\n\n",
		"401 {'type':'error','error':{'type':'authentication_error','message':'bad key'}}",
		"429 {'type':'error','error':{'type':'rate_limit_error','message':'slow down'}}",
		NULL, TRUE,
		{
			[CONTRACT_SESSION_LIMIT] = { CONTRACT_NOT, no_limit },
			[CONTRACT_CUT_LINE] = { CONTRACT_NOT, eof_is_an_end }
		}
	},
	{
		"openai", "openai", NULL,
		CHUNK("{'role':'assistant'}", "null"), CHUNK_TEXT, NULL,
		{ NULL, NULL },
		CHUNK_TOOL("0", "t1"), NULL, CHUNK_TOOL("1", "t2"), NULL,
		"data: {'object':'from.the.future','x':[1]}\n\ndata: not json\n\n: a comment\n\n",
		CHUNK_CLOSE, CHUNK_CHAT,
		"data: {'error':{'message':'the model broke','type':'server_error'}}\n\n",
		"401 {'error':{'message':'bad key','code':'invalid_api_key'}}",
		"429 {'error':{'message':'slow down','code':'rate_limit_exceeded'}}",
		NULL, TRUE,
		{
			[CONTRACT_SESSION_LIMIT] = { CONTRACT_NOT, no_limit },
			[CONTRACT_TOOL] = { CONTRACT_NOT, no_events },
			[CONTRACT_PARALLEL_TOOLS] = { CONTRACT_NOT, no_events },
			[CONTRACT_THINKING] = { CONTRACT_NOT, no_thinking },
			[CONTRACT_CUT_LINE] = { CONTRACT_NOT, eof_is_an_end }
		}
	},
	{
		"grok", "grok", NULL,
		CHUNK("{'role':'assistant'}", "null"), CHUNK_TEXT, NULL,
		{ NULL, NULL },
		CHUNK_TOOL("0", "t1"), NULL, CHUNK_TOOL("1", "t2"), NULL,
		"data: {'object':'from.the.future','x':[1]}\n\ndata: not json\n\n: a comment\n\n",
		CHUNK_CLOSE, CHUNK_CHAT,
		"data: {'error':{'message':'the model broke','type':'server_error'}}\n\n",
		"401 {'error':'bad key'}",
		"429 {'error':{'message':'slow down'}}",
		NULL, TRUE,
		{
			[CONTRACT_SESSION_LIMIT] = { CONTRACT_NOT, no_limit },
			[CONTRACT_TOOL] = { CONTRACT_NOT, no_events },
			[CONTRACT_PARALLEL_TOOLS] = { CONTRACT_NOT, no_events },
			[CONTRACT_THINKING] = { CONTRACT_NOT, no_thinking },
			[CONTRACT_CUT_LINE] = { CONTRACT_NOT, eof_is_an_end }
		}
	},
	{
		"gemini", "gemini", NULL,
		"", CANDIDATE("{'text':'Hel'}") CANDIDATE("{'text':'lo'}"), NULL,
		{ NULL, NULL },
		CANDIDATE("{'functionCall':{'name':'shell','args':{'command':'ls'}}}"), NULL,
		CANDIDATE("{'functionCall':{'name':'shell','args':{'command':'ls'}}}"), NULL,
		"data: {'fromTheFuture':[1]}\n\ndata: not json\n\n: a comment\n\n",
		"data: {'candidates':[{'content':{'role':'model','parts':[]},'finishReason':'STOP'}],"
		"'usageMetadata':{'promptTokenCount':5,'candidatesTokenCount':7}}\n\n",
		"{'candidates':[{'content':{'role':'model','parts':[{'text':'Hello'}]},"
		"'finishReason':'STOP'}],'usageMetadata':{'promptTokenCount':5,'candidatesTokenCount':7}}",
		"data: {'error':{'code':500,'message':'the model broke','status':'INTERNAL'}}\n\n",
		"401 {'error':{'code':401,'message':'bad key','status':'UNAUTHENTICATED'}}",
		"429 {'error':{'code':429,'message':'slow down','status':'RESOURCE_EXHAUSTED'}}",
		NULL, TRUE,
		{
			[CONTRACT_SESSION_LIMIT] = { CONTRACT_NOT, no_limit },
			[CONTRACT_TOOL] = { CONTRACT_NOT, no_events },
			[CONTRACT_PARALLEL_TOOLS] = { CONTRACT_NOT, no_events },
			[CONTRACT_THINKING] = { CONTRACT_NOT, no_thinking }
		}
	},
	{
		"ollama", "ollama", NULL,
		"", OLLAMA("'content':'Hel'", "") OLLAMA("'content':'lo'", ""), NULL,
		{ NULL, NULL },
		OLLAMA("'content':'','tool_calls':[{'id':'t1','function':{'name':'shell',"
		       "'arguments':{'command':'ls'}}}]", ""), NULL,
		OLLAMA("'content':'','tool_calls':[{'id':'t2','function':{'name':'shell',"
		       "'arguments':{'command':'ls'}}}]", ""), NULL,
		"{'from_the_future':[1]}\nnot json\n",
		"{'model':'m','done':true,'done_reason':'stop','message':{'role':'assistant',"
		"'content':''},'prompt_eval_count':5,'eval_count':7}\n",
		"{'model':'m','done':true,'done_reason':'stop','message':{'role':'assistant',"
		"'content':'Hello'},'prompt_eval_count':5,'eval_count':7}",
		"{'error':'the model broke'}\n",
		"401 {'error':'unauthorized'}",
		"429 {'error':'too many requests'}",
		NULL, TRUE,
		{
			[CONTRACT_SESSION_LIMIT] = { CONTRACT_NOT, no_limit },
			[CONTRACT_TOOL] = { CONTRACT_NOT, no_events },
			[CONTRACT_PARALLEL_TOOLS] = { CONTRACT_NOT, no_events },
			[CONTRACT_THINKING] = { CONTRACT_NOT, no_thinking }
		}
	}
};

int
main(int argc, char *argv[])
{
	return contract_main(&argc, &argv, providers, G_N_ELEMENTS(providers));
}
