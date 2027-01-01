/*
 * test-provider-contract.c - The provider contract, for the CLI providers
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * See provider-contract.h for what a row means, and docs/testing.org for
 * how to add a provider.  claude-tmux is not here: it reads a transcript
 * through tmux rather than a stream, so none of this applies to it, and
 * tests/test-claude-tmux-client.c is its suite.
 */

#include "provider-contract.h"

/* Words several of them share: Claude Code's stream-json. */
#define ASSISTANT(content) \
	"send {'type':'assistant','message':{'role':'assistant','content':[" content "]}}\n"
#define USER(content) \
	"send {'type':'user','message':{'role':'user','content':[" content "]}}\n"
#define TEXT_BLOCK    "{'type':'text','text':'Hello'}"
#define TOOL_BLOCK(id) \
	"{'type':'tool_use','id':'" id "','name':'Bash','input':{'command':'ls " id "'}}"
#define RESULT_BLOCK(id) \
	"{'type':'tool_result','tool_use_id':'" id "','content':'done'}"
#define DELTA(body) \
	"send {'type':'stream_event','event':{'type':'content_block_delta','index':0,'delta':" body "}}\n"

/* Claude Code writes its own failures as a message nobody generated. */
#define CC_SYNTHETIC(text, error) \
	"eof\n" \
	"send {'type':'assistant','message':{'model':'<synthetic>','usage':{'input_tokens':0," \
	"'output_tokens':0},'content':[{'type':'text','text':'" text "'}]}" error "}\n" \
	"send {'type':'result','subtype':'success','is_error':true,'result':'" text "'," \
	"'session_id':'s'}\n" \
	"exit 1\n"

/* Codex's two transports and ACP talk before they answer. */
#define APP_TURN "{'id':'turn-1','items':[],'status':'inProgress'}"
#define APP_NOTE(method, body) \
	"send {'method':'" method "','params':{'threadId':'thr-1','turnId':'turn-1'," body "}}\n"
#define APP_OPEN \
	"read\nsend {'id':1,'result':{'userAgent':'codex/0'}}\nread\nread\n" \
	"send {'id':2,'result':{'thread':{'id':'thr-1','items':[]},'model':'gpt-6-astra'}}\n" \
	"read\nsend {'id':3,'result':{'turn':" APP_TURN "}}\n" \
	"send {'method':'turn/started','params':{'threadId':'thr-1','turn':" APP_TURN "}}\n"
#define APP_COMMAND(id, rest) \
	"'item':{'type':'commandExecution','id':'" id "','command':'ls " id "'" rest "}"
#define APP_FAILED(error) \
	APP_OPEN "send {'method':'turn/completed','params':{'threadId':'thr-1','turn':" \
	"{'id':'turn-1','items':[],'status':'failed','error':" error "}}}\neof\n"

#define ACP_OPEN \
	"read\nsend {'jsonrpc':'2.0','id':1,'result':{'protocolVersion':1,'agentCapabilities':{}," \
	"'authMethods':[]}}\n" \
	"read\nsend {'jsonrpc':'2.0','id':2,'result':{'sessionId':'sess-1'}}\nread\n"
#define ACP_UPDATE(body) \
	"send {'jsonrpc':'2.0','method':'session/update','params':{'sessionId':'sess-1'," \
	"'update':{" body "}}}\n"
#define ACP_FAILED(error) \
	ACP_OPEN "send {'jsonrpc':'2.0','id':3,'error':" error "}\neof\n"

#define OPENCODE(type, part) \
	"send {'type':'" type "','sessionID':'ses_1','part':" part "}\n"
#define OPENCODE_FAILED(name, text) \
	"eof\nsend {'type':'error','sessionID':'ses_1','error':{'name':'" name "','data':" \
	"{'message':'" text "'}}}\n"

#define AGY_STEP(body) "send {'event':'step_update','step_update':{" body "}}\n"
#define AGY_TOOL(index, state) \
	AGY_STEP("'step_index':" index ",'state':'" state "','step_type':'tool','tool_name':'run'," \
	         "'tool_info':{'name':'run','parameters':{'CommandLine':'ls'}}")
#define AGY_FAILED(text) \
	"eof\nsend {'event':'result','result':{'status':'ERROR','response':'','error':'" text "'}}\n"

#define CURSOR_TOOL(id, subtype, body) \
	"send {'type':'tool_call','subtype':'" subtype "','call_id':'" id "','tool_call':" \
	"{'shellToolCall':{" body "}}}\n"

#define CODEX_ITEM(phase, body) "send {'type':'item." phase "','item':{" body "}}\n"
#define CODEX_COMMAND(id, rest) \
	"'id':'" id "','type':'command_execution','command':'ls " id "'" rest
#define CODEX_FAILED(text) \
	"eof\nsend {'type':'thread.started','thread_id':'th'}\nsend {'type':'turn.started'}\n" \
	"send {'type':'turn.failed','error':{'message':'" text "'}}\n"

/* Pi's --mode json: the failure is on the message, and the exit status 0. */
#define PI_UPDATE(kind, text) \
	"send {'type':'message_update','message':{},'assistantMessageEvent':{'type':'" kind "'," \
	"'contentIndex':0,'delta':'" text "'}}\n"
#define PI_END(content, rest) \
	"send {'type':'message_end','message':{'role':'assistant','content':[" content "]" rest "}}\n"
#define PI_TOOL(id) \
	"send {'type':'tool_execution_start','toolCallId':'" id "','toolName':'bash'," \
	"'args':{'command':'ls " id "'}}\n"
#define PI_TOOL_DONE(id) \
	"send {'type':'tool_execution_end','toolCallId':'" id "','toolName':'bash'," \
	"'result':{'content':[{'type':'text','text':'done'}]},'isError':false}\n"
#define PI_FAILED(text) \
	"eof\nsend {'type':'agent_start'}\n" \
	PI_END("", ",'stopReason':'error','errorMessage':'" text "'") \
	"send {'type':'agent_end','messages':[]}\n"

static const ContractProvider providers[] = {
	{
		"claude-code", "claude-code", NULL,
		"eof\nsend {'type':'system','subtype':'init','session_id':'s'}\n",
		ASSISTANT(TEXT_BLOCK),
		ASSISTANT("{'type':'thinking','thinking':'Hmm'}"),
		{ NULL, NULL },
		ASSISTANT(TOOL_BLOCK("t1")), USER(RESULT_BLOCK("t1")),
		ASSISTANT(TOOL_BLOCK("t2")), USER(RESULT_BLOCK("t2")),
		"send {'type':'from_the_future','x':[1]}\nsend not json\n",
		"send {'type':'result','subtype':'success','is_error':false,'result':'Hello',"
		"'stop_reason':'end_turn','session_id':'s','usage':{'input_tokens':5,"
		"'output_tokens':7}}\n",
		NULL,
		"eof\nsend {'type':'result','subtype':'error_during_execution','is_error':true,"
		"'result':'the model broke','session_id':'s'}\n",
		CC_SYNTHETIC("Failed to authenticate", ",'error':'authentication_failed'"),
		NULL,
		CC_SYNTHETIC("You have hit your session limit", ",'error':'rate_limit'"),
		FALSE,
		{
			[CONTRACT_RATE_LIMIT] = { CONTRACT_NOT,
				"Claude Code reports a throttled request and a spent allowance with "
				"the same \"rate_limit\", and the library takes both for the session "
				"limit (CC_LIMIT_LINE_ERRORS)" }
		}
	},
	{
		"grok-build", "grok-build", NULL,
		"eof\nsend {'type':'system','subtype':'init','session_id':'s'}\n",
		DELTA("{'type':'text_delta','text':'Hel'}") DELTA("{'type':'text_delta','text':'lo'}"),
		DELTA("{'type':'thinking_delta','thinking':'Hmm'}"),
		{ NULL, NULL },
		"send {'type':'stream_event','event':{'type':'content_block_start','index':1,"
		"'content_block':{'type':'tool_use','id':'t1','name':'Bash','input':{}}}}\n"
		DELTA("{'type':'input_json_delta','partial_json':'{'}") ASSISTANT(TOOL_BLOCK("t1")),
		USER(RESULT_BLOCK("t1")),
		ASSISTANT(TOOL_BLOCK("t2")), USER(RESULT_BLOCK("t2")),
		"send {'type':'from_the_future','x':[1]}\nsend not json\n",
		"send {'type':'result','is_error':false,'result':'Hello','session_id':'s',"
		"'usage':{'input_tokens':5,'output_tokens':7}}\n",
		"eof\nsend {'text':'Hello','stopReason':'EndTurn','sessionId':'s'}\n",
		"eof\nsend {'type':'error','message':'the model broke'}\n",
		"eof\nsend {'type':'error','message':'Not logged in. Run `grok login`.'}\n",
		"eof\nsend {'type':'error','message':'You have hit the rate limit for your plan.'}\n",
		"eof\nsend {'type':'error','message':'You hit your weekly limit.'}\n",
		FALSE,
		{ { CONTRACT_MEETS, NULL } }
	},
	{
		"opencode", "opencode", NULL,
		"eof\n" OPENCODE("step_start", "{}"),
		OPENCODE("text", "{'text':'Hello'}"),
		NULL,
		{ NULL, NULL },
		OPENCODE("tool_use", "{'id':'p1','callID':'t1','tool':'bash','state':{'status':'running',"
		         "'input':{'command':'ls'}}}"),
		OPENCODE("tool_use", "{'id':'p1','callID':'t1','tool':'bash','state':{'status':'completed',"
		         "'input':{'command':'ls'},'output':'done'}}"),
		OPENCODE("tool_use", "{'id':'p2','callID':'t2','tool':'bash','state':{'status':'running',"
		         "'input':{'command':'ls'}}}"),
		OPENCODE("tool_use", "{'id':'p2','callID':'t2','tool':'bash','state':{'status':'completed',"
		         "'input':{'command':'ls'},'output':'done'}}"),
		"send {'type':'from_the_future','x':[1]}\nsend not json\n",
		OPENCODE("step_finish", "{'reason':'stop','tokens':{'input':5,'output':7}}"),
		NULL,
		OPENCODE_FAILED("APIError", "the model broke"),
		OPENCODE_FAILED("ProviderAuthError", "API key is missing"),
		OPENCODE_FAILED("APIError", "Too Many Requests"),
		OPENCODE_FAILED("APIError", "Usage limit reached. It will reset in 2 hours 5 minutes."),
		FALSE,
		{
			[CONTRACT_THINKING] = { CONTRACT_NOT,
				"opencode run --format json does not print reasoning unless asked "
				"with --thinking, and the library does not report it (docs/events.org)" }
		}
	},
	{
		"antigravity", "antigravity", NULL,
		"eof\nsend {'event':'init','conversation_id':'c1','init':{}}\n",
		AGY_STEP("'step_index':1,'state':'ACTIVE','step_type':'agent_response','text_delta':'Hel'")
		AGY_STEP("'step_index':1,'state':'DONE','step_type':'agent_response','text_delta':'lo'"),
		AGY_STEP("'step_index':1,'state':'ACTIVE','step_type':'agent_response',"
		         "'thinking_delta':'Hmm'"),
		{ "step-2", "step-3" },
		AGY_TOOL("2", "ACTIVE"), AGY_TOOL("2", "DONE"),
		AGY_TOOL("3", "ACTIVE"), AGY_TOOL("3", "DONE"),
		"send {'event':'from_the_future','x':[1]}\nsend not json\n",
		"send {'event':'result','result':{'conversation_id':'c1','status':'SUCCESS',"
		"'response':'Hello','usage':{'input_tokens':5,'output_tokens':7}}}\n",
		"eof\nsend {'conversation_id':'c1','status':'SUCCESS','response':'Hello',"
		"'usage':{'input_tokens':5,'output_tokens':7}}\n",
		AGY_FAILED("the model broke"),
		AGY_FAILED("authentication required. Run agy to log in, then retry."),
		AGY_FAILED("RESOURCE_EXHAUSTED (code 429): Too Many Requests"),
		AGY_FAILED("Resets in 2h.: RESOURCE_EXHAUSTED (code 429): Individual quota reached."),
		FALSE,
		{ { CONTRACT_MEETS, NULL } }
	},
	{
		"cursor", "cursor", NULL,
		"eof\nsend {'type':'system','subtype':'init','session_id':'s'}\n",
		"send {'type':'assistant','timestamp_ms':1,'message':{'content':[{'type':'text','text':'Hel'}]}}\n"
		"send {'type':'assistant','timestamp_ms':2,'message':{'content':[{'type':'text','text':'lo'}]}}\n"
		"send {'type':'assistant','timestamp_ms':3,'model_call_id':'m','message':{'content':["
		TEXT_BLOCK "]}}\n",
		NULL,
		{ NULL, NULL },
		CURSOR_TOOL("t1", "started", "'args':{'command':'ls'}"),
		CURSOR_TOOL("t1", "completed", "'args':{'command':'ls'},'result':{'success':{'stdout':'done'}}"),
		CURSOR_TOOL("t2", "started", "'args':{'command':'ls'}"),
		CURSOR_TOOL("t2", "completed", "'args':{'command':'ls'},'result':{'success':{'stdout':'done'}}"),
		"send {'type':'from_the_future','x':[1]}\nsend not json\n",
		"send {'type':'result','subtype':'success','is_error':false,'result':'Hello',"
		"'session_id':'s'}\n",
		NULL,
		"eof\nsend {'type':'result','is_error':true,'result':'the model broke'}\n",
		"eof\nstderr Error: Authentication required. Please run agent login first.\nexit 1\n",
		"eof\nstderr RetriableError: [resource_exhausted] Error\nexit 1\n",
		"eof\nstderr Error: You have hit your usage limit\nexit 1\n",
		FALSE,
		{
			[CONTRACT_THINKING] = { CONTRACT_NOT,
				"cursor-agent --print has no reasoning in its documented stream" },
			[CONTRACT_USAGE] = { CONTRACT_NOT,
				"cursor-agent reports no token counts; the event carries none" }
		}
	},
	{
		"codex-exec", "codex-cli", NULL,
		"eof\nsend {'type':'thread.started','thread_id':'th'}\nsend {'type':'turn.started'}\n",
		CODEX_ITEM("completed", "'id':'m','type':'agent_message','text':'Hello'"),
		CODEX_ITEM("completed", "'id':'r','type':'reasoning','text':'Hmm'"),
		{ NULL, NULL },
		CODEX_ITEM("started", CODEX_COMMAND("t1", ",'status':'in_progress'")),
		CODEX_ITEM("completed", CODEX_COMMAND("t1", ",'aggregated_output':'done','exit_code':0,"
		           "'status':'completed'")),
		CODEX_ITEM("started", CODEX_COMMAND("t2", ",'status':'in_progress'")),
		CODEX_ITEM("completed", CODEX_COMMAND("t2", ",'aggregated_output':'done','exit_code':0,"
		           "'status':'completed'")),
		"send {'type':'from_the_future','x':[1]}\n",
		"send {'type':'turn.completed','usage':{'input_tokens':5,'output_tokens':7}}\n",
		NULL,
		CODEX_FAILED("the model broke"),
		CODEX_FAILED("no Codex credentials were found"),
		CODEX_FAILED("exceeded retry limit, last status: 429 Too Many Requests"),
		CODEX_FAILED("You have hit your usage limit. Try again in 3h 20m."),
		FALSE,
		{ { CONTRACT_MEETS, NULL } }
	},
	{
		"codex-app-server", "codex-cli", "transport=app-server",
		APP_OPEN,
		APP_NOTE("item/agentMessage/delta", "'itemId':'m','delta':'Hel'")
		APP_NOTE("item/agentMessage/delta", "'itemId':'m','delta':'lo'")
		APP_NOTE("item/completed", "'item':{'type':'agentMessage','id':'m','text':'Hello'}"),
		APP_NOTE("item/reasoning/summaryTextDelta", "'itemId':'r','delta':'Hmm','summaryIndex':0"),
		{ NULL, NULL },
		APP_NOTE("item/started", APP_COMMAND("t1", ",'status':'inProgress'")),
		APP_NOTE("item/completed", APP_COMMAND("t1", ",'status':'completed',"
		         "'aggregatedOutput':'done','exitCode':0")),
		APP_NOTE("item/started", APP_COMMAND("t2", ",'status':'inProgress'")),
		APP_NOTE("item/completed", APP_COMMAND("t2", ",'status':'completed',"
		         "'aggregatedOutput':'done','exitCode':0")),
		APP_NOTE("from/theFuture", "'x':[1]"),
		APP_NOTE("thread/tokenUsage/updated", "'tokenUsage':{'last':{'inputTokens':5,"
		         "'outputTokens':7,'cachedInputTokens':0}}")
		"send {'method':'turn/completed','params':{'threadId':'thr-1','turn':{'id':'turn-1',"
		"'items':[],'status':'completed'}}}\neof\n",
		NULL,
		APP_FAILED("{'message':'the model broke'}"),
		APP_FAILED("{'message':'token gone','codexErrorInfo':'unauthorized'}"),
		APP_FAILED("{'message':'slow down','codexErrorInfo':'rateLimitExceeded'}"),
		APP_FAILED("{'message':'You have hit your usage limit. Try again in 3h 20m.'}"),
		FALSE,
		{ { CONTRACT_MEETS, NULL } }
	},
	{
		"acp", "acp", NULL,
		ACP_OPEN,
		ACP_UPDATE("'sessionUpdate':'agent_message_chunk','content':{'type':'text','text':'Hel'}")
		ACP_UPDATE("'sessionUpdate':'agent_message_chunk','content':{'type':'text','text':'lo'}"),
		ACP_UPDATE("'sessionUpdate':'agent_thought_chunk','content':{'type':'text','text':'Hmm'}"),
		{ NULL, NULL },
		ACP_UPDATE("'sessionUpdate':'tool_call','toolCallId':'t1','title':'List','kind':'execute',"
		           "'status':'pending','rawInput':{'command':'ls'}"),
		ACP_UPDATE("'sessionUpdate':'tool_call_update','toolCallId':'t1','status':'completed'"),
		ACP_UPDATE("'sessionUpdate':'tool_call','toolCallId':'t2','title':'List','kind':'execute',"
		           "'status':'pending','rawInput':{'command':'ls'}"),
		ACP_UPDATE("'sessionUpdate':'tool_call_update','toolCallId':'t2','status':'completed'"),
		ACP_UPDATE("'sessionUpdate':'from_the_future','x':[1]")
		"send {'jsonrpc':'2.0','method':'_from/the_future','params':{}}\n",
		"send {'jsonrpc':'2.0','id':3,'result':{'stopReason':'end_turn','usage':{"
		"'inputTokens':5,'outputTokens':7}}}\neof\n",
		NULL,
		ACP_FAILED("{'code':-32603,'message':'the model broke'}"),
		ACP_FAILED("{'code':-32000,'message':'Please run /login'}"),
		ACP_FAILED("{'code':-32603,'message':'Internal error','data':{'message':'429 Too Many Requests'}}"),
		ACP_FAILED("{'code':-32603,'message':'You have reached your usage limit. Try again in 2h.'}"),
		FALSE,
		{ { CONTRACT_MEETS, NULL } }
	},
	{
		"pi", "pi", NULL,
		"eof\nsend {'type':'session','version':3,'id':'s'}\nsend {'type':'agent_start'}\n",
		"send {'type':'message_start','message':{'role':'assistant'}}\n"
		PI_UPDATE("text_delta", "Hel") PI_UPDATE("text_delta", "lo")
		PI_END(TEXT_BLOCK, ",'stopReason':'stop'"),
		PI_UPDATE("thinking_delta", "Hmm"),
		{ NULL, NULL },
		PI_TOOL("t1"), PI_TOOL_DONE("t1"),
		PI_TOOL("t2"), PI_TOOL_DONE("t2"),
		"send {'type':'from_the_future','x':[1]}\nsend not json\n",
		PI_END("", ",'usage':{'input':5,'output':7},'stopReason':'stop'")
		"send {'type':'agent_end','messages':[]}\n",
		NULL,
		PI_FAILED("the model broke"),
		PI_FAILED("No API key found for anthropic."),
		PI_FAILED("429 rate_limit_error"),
		PI_FAILED("You have hit your usage limit. Try again in 3h 20m."),
		FALSE,
		{ { CONTRACT_MEETS, NULL } }
	}
};

static const ContractAsk asks[] = {
	{
		"claude-code",
		/* Its usual open waits for stdin to close, which now stays open. */
		"read\nsend {'type':'system','subtype':'init','session_id':'s'}\n",
		"send {'type':'control_request','request_id':'r','request':{'subtype':'can_use_tool',"
		"'tool_name':'Bash','input':{'command':'ls'},'tool_use_id':'t1'}}\n",
		"'behavior':'allow'", "'behavior':'deny'", "'interrupt':true"
	},
	{
		"codex-app-server",
		NULL,
		"send {'id':50,'method':'item/commandExecution/requestApproval','params':{"
		"'threadId':'thr-1','turnId':'turn-1','itemId':'t1','command':'ls','cwd':'/tmp'}}\n",
		"'decision':'accept'", "'decision':'decline'", "'decision':'cancel'"
	},
	{
		"acp",
		NULL,
		"send {'jsonrpc':'2.0','id':50,'method':'session/request_permission','params':{"
		"'sessionId':'sess-1','toolCall':{'toolCallId':'t1','title':'List','kind':'execute',"
		"'rawInput':{'command':'ls'}},'options':["
		"{'optionId':'yes','name':'Yes','kind':'allow_once'},"
		"{'optionId':'no','name':'No','kind':'reject_once'}]}}\n",
		"'optionId':'yes'", "'optionId':'no'", "{'outcome':'cancelled'}"
	}
};

int
main(int argc, char *argv[])
{
	contract_asks = asks;
	contract_n_asks = G_N_ELEMENTS(asks);
	return contract_main(&argc, &argv, providers, G_N_ELEMENTS(providers));
}
