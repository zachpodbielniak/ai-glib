#!/usr/bin/env python3
"""
test-gi-bindings.py -- end-to-end PyGObject smoke test for ai-glib

Validates that the .typelib produced by `make GIR=1` is actually usable
from Python: constructors work, properties round-trip, enums are typed,
new helpers (_with_name, register_callback, etc.) are exposed correctly.

Run via `make test-gi`, or directly:

    LD_LIBRARY_PATH=build/release \\
    GI_TYPELIB_PATH=build/release \\
        /usr/bin/python3 tests/test-gi-bindings.py

Requires python3-gobject (Fedora) / python3-gi (Debian).
"""
import os
import json
import sys
import tempfile


def main():
    try:
        import gi
    except ImportError:
        print("SKIP: python3-gobject not installed", file=sys.stderr)
        return 0

    # GLib caches HOME on first use. Redirect before importing the typelib so
    # a scan cannot see the developer's real ~/.claude or agent skills.
    gi_home = tempfile.TemporaryDirectory(prefix="ai-gi-")
    os.environ["HOME"] = gi_home.name
    os.environ["XDG_CONFIG_HOME"] = gi_home.name
    os.environ["XDG_STATE_HOME"] = gi_home.name

    gi.require_version("AiGlib", "1.0")
    from gi.repository import AiGlib, Gio, GLib  # noqa: E402
    gi_home  # keep the directory until process exit

    # Decision types, array annotations and interface dispatch need no weights.
    import json
    laya = AiGlib.LayaClient.new()
    laya.props.base_url = "http://127.0.0.1:8000"
    laya.props.timeout_ms = 1000
    assert isinstance(laya, AiGlib.Decider)
    request = AiGlib.DecisionRequest.new("Refund please")
    assert request.add_boolean("refund", "Is a refund requested?")
    assert request.add_choice("route", "Which team?", ["billing", "other"], ["Invoices", "Other"])
    assert request.add_score("urgency", "How urgent?", ["low", "high"])
    mock = AiGlib.MockDecider.new(json.dumps({"model": "fixture", "answers": {
        "refund": {"type": "noul", "noul": 0.93},
        "route": {"type": "choice", "choice": "billing", "probabilities": {"billing": 0.8, "other": 0.2}},
        "urgency": {"type": "score", "score": 0.6, "probabilities": {"0": 0.4, "1": 0.6}}
    }}))
    response = mock.decide(request, None)
    assert response.get_probability("refund", None) == 0.93
    assert response.get_choice("route") == "billing"
    assert response.get_score("urgency") == 0.6
    assert json.loads(response.dup_json())["model"] == "fixture"

    # OpenCode options remain usable through GIR, including exact file paths.
    opencode: AiGlib.OpenCodeClient = AiGlib.OpenCodeClient.new()
    opencode.props.command = "test"
    opencode.props.directory = "/remote/project"
    opencode.props.username = "fixture-user"
    opencode.props.password = "fixture-password"
    opencode.props.file_paths = ["a,b.txt", "two words.txt"]
    assert opencode.props.command == "test"
    assert opencode.props.directory == "/remote/project"
    assert opencode.props.username == "fixture-user"
    assert opencode.props.password == "fixture-password"
    assert opencode.props.file_paths == ["a,b.txt", "two words.txt"]

    compatible = AiGlib.OpenAICompatibleClient.new()
    compatible.props.base_url = "http://localhost:8000/v1"
    compatible.props.api_key = "local-token"
    compatible.props.model = "local-chat"
    compatible.props.image_model = "local-image"
    compatible.props.embedding_model = "local-embedding"
    assert compatible.props.base_url == "http://localhost:8000/v1"
    assert compatible.props.api_key == "local-token"
    assert compatible.props.model == "local-chat"
    assert compatible.props.image_model == "local-image"
    assert compatible.props.embedding_model == "local-embedding"
    assert isinstance(compatible, AiGlib.OpenAIClient)
    assert isinstance(compatible, AiGlib.ImageGenerator)
    assert isinstance(compatible, AiGlib.Embedder)
    assert compatible.get_provider_type() == AiGlib.ProviderType.OPENAI_COMPATIBLE

    # ----- ACP agent: the command as a property, argv through an array -----
    acp = AiGlib.AcpClient.new_for_command(["my agent", "--acp"])
    assert acp.get_provider_type() == AiGlib.ProviderType.ACP
    assert acp.dup_argv() == ["my agent", "--acp"]
    acp.props.command = "other --stdio"
    assert acp.props.command == "other --stdio"
    acp.props.skip_permissions = True
    acp.props.shutdown_timeout_ms = 250
    assert acp.props.client_fs is True
    assert acp.props.shutdown_timeout_ms == 250
    assert not acp.can_steer()

    # ----- Class construction -----
    client = AiGlib.ClaudeClient.new()
    assert isinstance(client, AiGlib.ClaudeClient)
    assert isinstance(client, AiGlib.Client)  # inheritance visible

    # ----- Property round-trip -----
    client.props.model = "claude-sonnet-4-5"
    assert client.props.model == "claude-sonnet-4-5", f"got {client.props.model!r}"
    client.props.max_tokens = 1024
    assert client.props.max_tokens == 1024
    client.props.temperature = 0.7
    assert abs(client.props.temperature - 0.7) < 1e-6
    client.props.system_prompt = "You are helpful."
    assert client.props.system_prompt == "You are helpful."

    # Native method form still works
    assert client.get_model() == "claude-sonnet-4-5"
    client.set_model("claude-opus-4-5")
    assert client.props.model == "claude-opus-4-5"

    # ----- AiConfig property -----
    cfg = AiGlib.Config.new()
    cfg.props.timeout = 90
    assert cfg.props.timeout == 90

    # ----- AiMessage constructors -----
    user_msg = AiGlib.Message.new_user("Hello, world!")
    assert user_msg.get_role() == AiGlib.Role.USER
    assert user_msg.get_text() == "Hello, world!"

    assistant_msg = AiGlib.Message.new_assistant("Hi there.")
    assert assistant_msg.get_role() == AiGlib.Role.ASSISTANT

    # The new constructor added with the HTTP tool-calling fix
    result_msg = AiGlib.Message.new_tool_result_with_name(
        "call_1", "get_weather", "sunny, 82F", False
    )
    assert result_msg.get_role() == AiGlib.Role.USER
    blocks = result_msg.get_content_blocks()
    assert len(blocks) == 1
    tr = blocks[0]
    assert isinstance(tr, AiGlib.ToolResult)
    assert tr.get_tool_use_id() == "call_1"
    assert tr.get_tool_name() == "get_weather"
    assert tr.get_content() == "sunny, 82F"
    assert tr.get_is_error() is False

    # ----- AiTool definition -----
    tool = AiGlib.Tool.new("get_weather", "Look up the weather")
    tool.add_parameter("city", "string", "City name", True)
    assert tool.get_name() == "get_weather"

    # ----- Enum round-trip (string <-> enum) -----
    assert AiGlib.role_from_string("user") == AiGlib.Role.USER
    assert AiGlib.role_to_string(AiGlib.Role.ASSISTANT) == "assistant"

    # ----- AiToolUse -----
    tu = AiGlib.ToolUse.new_from_json_string(
        "call_x", "calc", '{"a":13,"b":7}'
    )
    assert tu.get_id() == "call_x"
    assert tu.get_name() == "calc"
    assert tu.get_input_int("a", 0) == 13

    # ----- AiToolExecutor + register_callback (the callback that needed
    #       the scope/closure annotation fix) -----
    state = {"calls": 0, "last_query": None}

    def my_lookup(tool_use, cancellable, user_data):
        state["calls"] += 1
        state["last_query"] = tool_use.get_input_string("query")
        return f"looked up: {state['last_query']}"

    exec_ = AiGlib.ToolExecutor.new()
    custom_tool = AiGlib.Tool.new("my_lookup", "look something up")
    custom_tool.add_parameter("query", "string", "what to look up", True)
    exec_.register_callback(custom_tool, my_lookup, None)

    # Drive the callback by hand via the public execute() entry point.
    request = AiGlib.ToolUse.new_from_json_string(
        "call_42", "my_lookup", '{"query": "weather"}'
    )
    result = exec_.execute(request, None)
    assert result == "looked up: weather", f"got {result!r}"
    assert state["calls"] == 1
    assert state["last_query"] == "weather"

    # ----- CLI providers: AiGrokBuildClient -----
    # Every knob on this one is a real GObject property specifically so
    # bindings get native syntax, so exercise that path rather than the
    # C accessors.
    grok = AiGlib.GrokBuildClient.new()
    assert isinstance(grok, AiGlib.GrokBuildClient)
    assert isinstance(grok, AiGlib.CliClient)  # inheritance visible
    assert grok.props.model == "grok-4.7"

    plan_conversation = AiGlib.Conversation.new(grok)
    plan_conversation.props.plan_mode = True
    assert plan_conversation.get_plan_mode()
    assert grok.props.permission_mode == "plan"
    assert plan_conversation.set_plan_mode(False)
    assert grok.props.permission_mode is None

    grok.props.model = "grok-4.5"
    grok.props.effort_level = "xhigh"
    grok.props.skip_permissions = True
    grok.props.allowed_tools = "read_file,list_dir"
    grok.props.max_turns = 5
    grok.props.sandbox = "workspace"
    assert grok.props.model == "grok-4.5"
    assert grok.props.effort_level == "xhigh"
    assert grok.props.skip_permissions is True
    assert grok.props.allowed_tools == "read_file,list_dir"
    assert grok.props.max_turns == 5
    assert grok.props.sandbox == "workspace"

    # verbatim defaults on; total-cost is read-only and starts at zero
    assert grok.props.verbatim is True
    assert grok.props.total_cost == 0.0

    # The interfaces the provider claims are visible to introspection
    assert isinstance(grok, AiGlib.Provider)
    assert isinstance(grok, AiGlib.Streamable)
    assert grok.get_provider_type() == AiGlib.ProviderType.GROK_BUILD
    assert grok.get_name() == "Grok Build"
    # ImageGenerator also defines get_default_model; select the chat interface.
    assert AiGlib.Provider.get_default_model(grok) == "grok-4.7"

    # Provider name round-trip, including the one that must not collide
    # with the HTTP "grok" provider
    assert AiGlib.provider_type_from_string("grok-build") == \
        AiGlib.ProviderType.GROK_BUILD
    assert AiGlib.provider_type_from_string("grok") == AiGlib.ProviderType.GROK
    assert AiGlib.provider_type_to_string(
        AiGlib.ProviderType.GROK_BUILD) == "grok-build"

    agy = AiGlib.AntigravityClient.new()
    assert isinstance(agy, AiGlib.AntigravityClient)
    assert isinstance(agy, AiGlib.CliClient)
    assert agy.props.model == "gemini-4-neon-high"
    agy.props.skip_permissions = True
    agy.props.mode = "plan"
    agy.props.sandbox = True
    assert agy.props.skip_permissions is True
    assert agy.props.mode == "plan"
    assert agy.props.sandbox is True
    assert agy.props.disable_slash_commands is True
    assert isinstance(agy, AiGlib.Provider)
    assert isinstance(agy, AiGlib.Streamable)
    assert agy.get_provider_type() == AiGlib.ProviderType.ANTIGRAVITY
    assert agy.get_name() == "Antigravity"
    assert AiGlib.provider_type_from_string("antigravity") == \
        AiGlib.ProviderType.ANTIGRAVITY
    assert AiGlib.provider_type_from_string("agy") == \
        AiGlib.ProviderType.ANTIGRAVITY
    assert AiGlib.provider_type_to_string(
        AiGlib.ProviderType.ANTIGRAVITY) == "antigravity"

    cursor = AiGlib.CursorClient.new()
    assert isinstance(cursor, AiGlib.CursorClient)
    assert isinstance(cursor, AiGlib.CliClient)
    assert cursor.props.model == "auto"
    cursor.props.skip_permissions = True
    cursor.props.mode = "plan"
    cursor.props.sandbox = "disabled"
    cursor.props.trust = True
    assert cursor.props.skip_permissions is True
    assert cursor.props.mode == "plan"
    assert cursor.props.sandbox == "disabled"
    assert cursor.props.trust is True
    assert isinstance(cursor, AiGlib.Provider)
    assert isinstance(cursor, AiGlib.Streamable)
    assert cursor.get_provider_type() == AiGlib.ProviderType.CURSOR
    assert cursor.get_name() == "Cursor"
    assert AiGlib.provider_type_from_string("cursor") == \
        AiGlib.ProviderType.CURSOR
    assert AiGlib.provider_type_from_string("cursor-agent") == \
        AiGlib.ProviderType.CURSOR
    assert AiGlib.provider_type_to_string(
        AiGlib.ProviderType.CURSOR) == "cursor"

    # ----- Boxed type roundtrip -----
    usage = AiGlib.Usage.new(100, 50)
    assert usage.get_input_tokens() == 100
    assert usage.get_output_tokens() == 50
    assert usage.get_total_tokens() == 150

    # ----- The view layer, which is the Emacs path -----
    #
    # An Emacs front-end reaches all of this through introspection, exactly
    # as PyGObject does here. If a signature stops surviving the scanner,
    # this is where it shows up rather than in somebody's init.el.

    transcript = AiGlib.Transcript.new()
    assert isinstance(transcript, Gio.ListModel)
    assert transcript.get_n_items() == 0

    seen = {"added": 0, "changed": 0}

    def on_items_changed(model, position, removed, added):
        seen["added"] += added

    def on_block_changed(t, position, block):
        seen["changed"] += 1

    transcript.connect("items-changed", on_items_changed)
    transcript.connect("block-changed", on_block_changed)

    turn = AiGlib.ViewTurnBlock.new("hello from python")
    transcript.append(turn)
    assert transcript.get_n_blocks() == 1
    assert seen["added"] == 1
    assert turn.get_kind() == AiGlib.ViewBlockKind.TURN
    assert turn.get_id() > 0

    # A block mutating in place is neither an insertion nor a removal, and
    # ::block-changed is what tells a frontend to update one region.
    text_block = AiGlib.ViewTextBlock.new()
    transcript.append(text_block)
    text_block.append("streamed ")
    text_block.append("in pieces")
    assert seen["changed"] >= 2

    # ----- Rendering, and reading the spans back -----
    #
    # The out-parameter accessor exists precisely so this works: a GArray of
    # a plain struct would not survive the scanner.
    rendered = turn.render(0)
    assert rendered.get_text() == "> hello from python"
    assert rendered.get_n_spans() >= 1

    ok, start, length, tag = rendered.get_span(0)
    assert ok
    assert length > 0
    assert start + length <= rendered.get_length()

    # Offsets are byte offsets, which is what byte-to-position converts in
    # Emacs. Python slices bytes the same way.
    raw = rendered.get_text().encode("utf-8")
    assert len(raw[start:start + length]) == length

    # Style names are the frontend's mapping key -- ai-glib-face-<name>.
    assert AiGlib.style_tag_to_string(AiGlib.StyleTag.TOOL_NAME) == "tool-name"
    assert AiGlib.style_tag_from_string("tool-name") == AiGlib.StyleTag.TOOL_NAME

    # ----- The tool summary, from bindings -----
    tool_block = AiGlib.ViewToolBlock.new()
    for i, (name, args) in enumerate(
            [("Write", '{"file_path": "a.c", "content": "x\\ny"}'),
             ("Write", '{"file_path": "b.c", "content": "p"}')]):
        tu = AiGlib.ToolUse.new_from_json_string(f"t{i}", name, args)
        tool_block.add_call(tu)

    assert tool_block.get_n_calls() == 2
    assert tool_block.get_summary() == "Created 2 files  +3-0"

    # ----- A conversation, without sending anything -----
    conversation = AiGlib.Conversation.new(grok)
    assert conversation.get_transcript() is not None
    assert conversation.get_busy() is False
    conversation.set_system_prompt("be brief")
    assert conversation.get_system_prompt() == "be brief"

    queue = AiGlib.PromptQueue.new()
    assert queue.props.max_length == 32
    assert queue.props.coalesce is True
    assert queue.get_length() == 0
    assert queue.push("one", None, False)
    assert queue.push("two", None, False)
    assert queue.get_length() == 2
    batch = queue.pop()
    if isinstance(batch, tuple):
        batch = batch[0]
    assert batch == "one\n\ntwo"
    peeked = queue.peek()
    assert peeked[0] is None if isinstance(peeked, tuple) else peeked is None
    queue.props.coalesce = False
    queue.props.max_length = 1
    assert queue.push("kept", None, False)
    try:
        queue.push("rejected", None, False)
        raise AssertionError("a full queue must reject the extra submission")
    except Exception:
        pass

    queue.props.paused = True
    assert queue.get_paused() is True
    held = queue.pop()
    assert held[0] is None if isinstance(held, tuple) else held is None
    assert queue.replace(0, "edited", True)
    entry = queue.get(0)
    assert (entry[0] if isinstance(entry, tuple) else entry) == "edited"
    assert queue.remove(0) is True
    assert queue.remove(0) is False
    queue.set_paused(False)
    assert queue.props.paused is False

    other = AiGlib.GrokBuildClient.new()
    side = conversation.fork(other)
    assert side is not None
    assert side is not conversation
    shared = None
    try:
        shared = conversation.fork(grok)
    except Exception:
        shared = None
    assert shared is None

    # Idle: no activity, no elapsed. An Emacs frontend draws its own
    # spinner and takes the words from here.
    assert conversation.get_activity() is None
    assert conversation.get_activity_elapsed() == 0

    # local-tools is refused for a CLI wrapper, which runs its own.
    conversation.set_local_tools(True)
    assert conversation.get_local_tools() is False

    # ----- Events -----
    event = AiGlib.Event.new_text_delta("hello")
    assert event.get_kind() == AiGlib.EventKind.TEXT_DELTA
    assert event.get_text() == "hello"
    assert event.get_cost_micros() == -1
    assert AiGlib.event_kind_to_string(AiGlib.EventKind.TOOL_STARTED) == \
        "tool-started"
    assert isinstance(grok, AiGlib.EventSource)

    # ----- The harness layer -----
    #
    # This section is the standing check that an Emacs frontend can drive
    # the input pipeline: everything below goes through introspection, and
    # if any of it stops being reachable from Python it has stopped being
    # reachable from elisp too.
    with tempfile.TemporaryDirectory() as box:
        os.makedirs(os.path.join(box, ".claude", "commands"))
        with open(os.path.join(box, ".claude", "commands", "deploy.md"),
                  "w") as fp:
            fp.write("---\ndescription: Ship it\n"
                     "argument-hint: <env>\n---\nDeploy to $1.\n")
        with open(os.path.join(box, "hello.c"), "w") as fp:
            fp.write("int main(void) { return 0; }\n")

        registry = AiGlib.ResourceRegistry.new()
        registry.set_working_directory(box)

        # The scan reads $HOME too, which this process cannot redirect
        # after GLib has cached it -- so assert only on the project file.
        registry.scan()

        resource = registry.lookup(AiGlib.ResourceKind.COMMAND, "deploy")
        assert resource is not None
        assert resource.get_description() == "Ship it"
        assert resource.get_origin() == "claude"
        assert resource.get_meta("argument-hint") == "<env>"

        commands = AiGlib.CommandSet.new(registry)
        resolved = commands.resolve("/deploy staging", box, None)
        assert resolved.get_outcome() == AiGlib.CommandOutcome.PROMPT
        assert resolved.get_prompt() == "Deploy to staging.\n"

        # A built-in comes back for the frontend to act on.
        builtin = commands.resolve("/clear", box, None)
        assert builtin.get_outcome() == AiGlib.CommandOutcome.BUILTIN
        assert builtin.get_name() == "clear"

        # ----- Mentions -----
        mentions = AiGlib.mention_scan("explain @hello.c please")
        assert len(mentions) == 1
        assert mentions[0].path == "hello.c"
        # Byte offsets, the same convention AiStyleSpan uses.
        assert mentions[0].start == 8

        expanded = AiGlib.mention_expand("explain @hello.c", box, 0)
        assert "int main(void)" in expanded[0]

        # ----- Completion: the range is what completion-at-point wants -----
        ctx = AiGlib.CompletionContext.new(commands, box)

        result = ctx.query("@hel", 4)
        assert result.get_kind() == AiGlib.CompletionKind.PATH
        assert result.get_start() == 1
        assert result.get_end() == 4
        assert result.get_n_items() == 1

        ok, text, display, description, origin, is_dir = \
            result.get_item_fields(0)
        assert ok is True
        assert text == "hello.c"
        assert is_dir is False
        assert origin is None

        result = ctx.query("/dep", 4)
        assert result.get_kind() == AiGlib.CompletionKind.COMMAND
        assert result.get_start() == 1
        assert result.get_common_prefix() == "deploy"

    # ----- Todos -----
    todo = AiGlib.Todo.new("Add the parser", "Adding the parser",
                           AiGlib.TodoState.IN_PROGRESS)
    assert todo.get_label() == "Adding the parser"
    assert AiGlib.todo_state_to_string(AiGlib.TodoState.COMPLETED) == \
        "completed"

    todo_block = AiGlib.ViewTodoBlock.new()
    assert todo_block.get_n_todos() == 0
    assert todo_block.get_kind() == AiGlib.ViewBlockKind.TODO

    # ----- Background agents -----
    #
    # The same standing check for the agent layer: an Emacs frontend
    # spawns, watches and kills background agents through exactly these
    # calls. Nothing here contacts a provider -- the agent is never
    # started -- so this stays offline like the rest of the file.
    brigade = AiGlib.Brigade.new()
    worker = AiGlib.LocalWorker.new()
    brigade.set_worker(worker)
    brigade.set_max_concurrent(2)
    assert brigade.get_max_concurrent() == 2
    assert brigade.get_worker() is not None

    # Ids are minted by the brigade, so a frontend need not invent them.
    agent_id = brigade.generate_id("reviewer")
    assert agent_id.startswith("reviewer-")

    agent = AiGlib.Agent.new(agent_id, None)
    agent.set_description("read the diff")
    assert brigade.add(agent) is True
    assert brigade.get(agent_id) is agent
    assert len(brigade.list()) == 1
    assert brigade.count_live() == 0

    # AiAgent owns the ai_agent_ prefix, so the scanner files these under
    # the class rather than at namespace level. Asserted in the shape a
    # binding actually sees, which is the shape elisp will use.
    assert AiGlib.Agent.state_to_string(AiGlib.AgentState.RUNNING) == "running"
    assert AiGlib.Agent.state_is_live(AiGlib.AgentState.RUNNING) is True
    assert AiGlib.Agent.state_is_terminal(AiGlib.AgentState.DONE) is True

    # Cancelling is always allowed, and the state says what happened.
    agent.cancel()
    assert agent.get_state() == AiGlib.AgentState.CANCELLED

    # A finish is remembered until it is collected -- the mechanism a
    # frontend polls, and the one the model is notified through.
    assert brigade.take_finished() == agent_id
    assert brigade.take_finished() is None

    # Reaping returns whatever it produced and forgets the agent.
    reaped = brigade.reap(agent_id)
    assert reaped is not None
    assert brigade.get(agent_id) is None

    # The panel renders from live agents and keeps its rows afterwards.
    agent_block = AiGlib.ViewAgentBlock.new()
    assert agent_block.get_kind() == AiGlib.ViewBlockKind.AGENT
    assert agent_block.get_n_agents() == 0
    agent_block.set_agents([agent])
    assert agent_block.get_n_agents() == 1
    assert agent_block.get_n_live() == 0
    assert "read the diff" in agent_block.render(0).get_text()

    # And a conversation turns the whole thing on in one call, which is
    # what an embedder does when it wants the model to have the tools.
    assert conversation.get_brigade() is None
    installed = conversation.enable_background_agents(4)
    assert conversation.get_brigade() is installed

    # Native session import. The reader table and the digest have to be
    # reachable from bindings for the same reason the view layer does:
    # an Emacs frontend drives the provider switch and has to be able to
    # say what it carried.
    assert (AiGlib.NativeSession.kind_for_provider("claude-code")
            == AiGlib.NativeSessionKind.JSONL)
    assert (AiGlib.NativeSession.kind_for_provider("no-such-provider")
            == AiGlib.NativeSessionKind.UNSUPPORTED)

    with tempfile.TemporaryDirectory() as box:
        path = os.path.join(box, "s.jsonl")
        with open(path, "w") as handle:
            handle.write(
                '{"type":"user","message":{"role":"user","content":'
                '[{"type":"text","text":"remember amber"}]}}\n')

        session = AiGlib.NativeSession.read_file("claude-code", path, "sid")
        assert session.get_session_id() == "sid"
        assert session.get_compacted() is False
        assert len(session.get_messages()) == 1
        assert "amber" in session.to_context_text(0)

    # And the conversation half, as properties -- native GObject syntax
    # is what makes a new knob reachable without new plumbing.
    assert conversation.props.import_native_context is True
    assert conversation.props.carried_context is None
    conversation.props.native_context_limit = 4096
    assert conversation.get_native_context_limit() == 4096
    conversation.clear_carried_context()

    work = AiGlib.WorkSession()
    work.add_link_full("https://github.com/team/repo/issues/9", "assigned")
    conversation.props.work_session = work
    manifest = json.loads(conversation.props.work_session.dup_link_manifest())
    assert manifest[0]["repository"] == "team/repo"
    assert manifest[0]["relationship"] == "assigned"
    assert manifest[0]["id"] == "9"
    conversation.props.work_session = None

    # Loops and goals: the schedule, its vocabulary and the runner are
    # what an Emacs frontend would drive, so they have to survive the
    # scanner with their enums, out-parameters and signals intact.
    now = 1000 * 1000000
    schedule = AiGlib.LoopSchedule.new()
    goal_id = schedule.add_goal("the tests pass", 5, 0, now)
    assert len(goal_id) == 8
    index = schedule.find(goal_id)
    assert schedule.get_kind(index) == AiGlib.LoopKind.GOAL
    assert schedule.get_state(index) == AiGlib.LoopState.ACTIVE
    assert AiGlib.loop_state_to_string(AiGlib.LoopState.EXPIRED) == "expired"
    assert "turn 0/5" in schedule.dup_line(index, now)
    loop_id, notice = schedule.add_loop(5 * 60 * 1000000, "check the deploy", now)
    assert "every 5m" in notice
    assert schedule.pause(loop_id[:4])
    assert schedule.dup_summary(now) == "1 loop, 1 goal, next now"
    entries = json.loads(schedule.dup_json(now))
    assert [e["kind"] for e in entries] == ["goal", "loop"]
    assert entries[1]["state"] == "paused"
    try:
        schedule.resolve_id("zzz")
        assert False, "a typo must be an error"
    except GLib.Error as error:
        assert "Valid ids" in error.message
    assert AiGlib.loop_format_relative(4 * 60 * 1000000) == "in 4m"
    assert "Loops and goals" in AiGlib.loop_help_text()

    runner = AiGlib.LoopRunner.new()
    fired = []
    runner.connect("should-wait", lambda r: False)
    runner.connect("fire", lambda r, i, text, expand: fired.append(text) or True)
    assert runner.open(None, "gi-session", now)
    runner.command("goal", "the build is green --turns 2", now)
    assert runner.tick(now)
    assert "the build is green" in fired[0]
    runner.turn_finished("Done.\nGOAL_MET: green", None, now)
    assert not runner.has_pending_goal()
    assert AiGlib.loop_store_list_owners(None) == ["gi-session"]
    # A met goal is history: nothing is scheduled, so no summary.
    assert AiGlib.loop_store_dup_summary(None, "gi-session", now) is None
    runner.close()
    assert AiGlib.loop_store_remove(None, "gi-session")

    # Build provenance: what ai --version prints, readable from bindings.
    version = AiGlib.build_info_get_version()
    assert all(part.isdigit() for part in version.split(".")) and version.count(".") == 2
    summary = AiGlib.build_info_dup_summary()
    assert summary.startswith(AiGlib.build_info_get_version() + " (")
    assert AiGlib.build_info_get_date() in summary
    assert isinstance(AiGlib.build_info_get_dirty(), bool)
    commit = AiGlib.build_info_get_commit()
    assert (commit is None) == (AiGlib.build_info_get_describe() is None)
    if commit is not None:
        assert len(commit) == 40
    assert AiGlib.build_info_get_prefix()

    # The updates: config section is plain properties.
    cfg2 = AiGlib.Config()
    assert cfg2.props.update_check is False
    assert cfg2.props.update_interval == 4 * 60 * 60
    cfg2.props.update_upstream = "origin/main"
    assert cfg2.props.update_upstream == "origin/main"

    # Benchmarks: the whole loop from a binding -- build targets and a
    # labelled case, run, read samples and summaries back, render. This is
    # the standing check that Emacs/libreclaw can drive AiBenchmark.
    good = AiGlib.MockDecider.new(
        '{"model":"good","answers":{"q":{"type":"noul","noul":0.9}}}')
    bad = AiGlib.MockDecider.new(
        '{"model":"bad","answers":{"q":{"type":"noul","noul":0.2}}}')
    bench = AiGlib.Benchmark.new()
    bench.props.iterations = 2
    bench.props.warmup = 0
    assert bench.add_target(AiGlib.BenchmarkTarget.new_for_object(
        "good", AiGlib.BenchmarkKind.DECISION, good))
    assert bench.add_target(AiGlib.BenchmarkTarget.new_for_object(
        "bad", AiGlib.BenchmarkKind.DECISION, bad))
    request = AiGlib.DecisionRequest.new("Please refund me.")
    assert request.add_boolean("q", "Is a refund requested?")
    bench_case = AiGlib.BenchmarkCase.new_decision("refund", request)
    assert bench_case.expect_answer("q", "true")
    assert bench.add_case(bench_case)
    seen = []
    bench.connect("sample", lambda b, s: seen.append(s.get_target()))
    assert bench.run(None)
    assert seen == ["good", "bad", "good", "bad"]
    samples = bench.get_samples()
    assert len(samples) == 4
    assert samples[0].get_outcome() == AiGlib.BenchmarkOutcome.PASS
    assert samples[1].get_outcome() == AiGlib.BenchmarkOutcome.FAIL
    assert abs(samples[1].get_brier() - 0.64) < 1e-9
    summaries = bench.dup_summaries(False)
    assert [s.get_target() for s in summaries] == ["good", "bad"]
    assert summaries[0].get_accuracy() == 1.0
    assert summaries[1].get_accuracy() == 0.0
    assert bench.dup_csv().startswith("target,case,iteration,outcome,")
    assert '"summaries"' in bench.dup_json()
    assert AiGlib.benchmark_kind_to_string(AiGlib.BenchmarkKind.EMBEDDING) == "embedding"
    try:
        AiGlib.Benchmark.new_from_data(b"iteration: 3\n", None)
        raise AssertionError("an unknown suite key must raise")
    except GLib.Error as e:
        assert "unknown key 'iteration'" in e.message

    # A media job's result that is data, not a file, as a JsonNode.
    gi.require_version("Json", "1.0")
    from gi.repository import Json
    job = AiGlib.MediaJob.new("print-analyze:1", AiGlib.MediaJobState.DONE)
    assert job.get_output() is None
    job.set_output(Json.from_string('{"printability": {"status": "healthy"}}'))
    verdict = job.get_output().get_object().get_object_member("printability")
    assert verdict.get_string_member("status") == "healthy"
    job.set_output(None)
    assert job.get_output() is None

    # The model catalog, its boxed entries and its tri-state answers.
    catalog = AiGlib.ModelCatalog(installed_file=None, admin_file=None,
                                  user_file=None, cache_file=None)
    assert catalog.add_data("models:\n  - id: mine\n    providers: [ollama]\n"
                            "    context-window: 4096\n", -1)
    mine = catalog.lookup("ollama", "mine")
    assert mine.get_context_window() == 4096
    assert mine.get_listed() == AiGlib.TriState.UNSET
    assert mine.takes_input("image") == AiGlib.TriState.UNSET
    assert catalog.lookup("ollama", "nobody") is None
    opus = [m for m in catalog.list("claude-code", False) if "opus" in (m.get_aliases() or [])]
    assert len(opus) == 1 and "max" in opus[0].get_efforts()
    assert catalog.get_context_window("claude-code", "opus") == opus[0].get_context_window()

    # ACP presets are provider names; a registry document becomes presets.
    agent = AiGlib.provider_factory_new_with_model("fx", "m", None, None)
    assert AiGlib.provider_factory_dup_name(agent) == "fx"
    assert agent.dup_argv() == ["fx", "acp", "--model", "m"]
    found = AiGlib.acp_registry_parse(json.dumps({"agents": [
        {"id": "boxed", "name": "Boxed", "distribution": {"uvx": {"package": "boxed"}}}]}), -1)
    assert [p.get_id() for p in found] == ["boxed"]
    assert AiGlib.acp_presets_register(found[0])
    assert "boxed" in AiGlib.provider_factory_list_names()
    assert AiGlib.acp_presets_unregister("boxed")

    # A health check, awaited on the loop, and a setup plan fed with it.
    missing = AiGlib.PiClient(executable_path=os.path.join(gi_home.name, "no-pi"))
    loop = GLib.MainLoop()
    answers = []
    def checked(_source, result):
        answers.append(AiGlib.ProviderHealth.check_finish(result))
        loop.quit()
    AiGlib.ProviderHealth.check_async(missing, 1000, None, checked)
    loop.run()
    health = answers[0]
    assert health.get_state() == AiGlib.HealthState.ERROR
    assert health.get_installed() == AiGlib.TriState.FALSE
    assert health.get_fix_command()
    plan = AiGlib.SetupPlan.new(catalog)
    plan.set_health(answers)
    choices = plan.list_choices(AiGlib.SetupStep.PROVIDER)
    assert [c.get_value() for c in choices] == ["pi"]
    assert plan.choose(AiGlib.SetupStep.PROVIDER, "pi")
    assert "Provider: pi" in plan.dup_summary()

    # Keys: what Emacs drives the keymap, the minibuffer and the named
    # actions with. Callbacks in both directions, lists of boxed values.
    assert AiGlib.key_name("x", None, AiGlib.KeyModifiers.CTRL) == "C-x"
    assert AiGlib.key_sequence_normalize("C-S-p") == "C-P"
    assert AiGlib.key_sequence_describe("C-x C-f") == "Ctrl+X Ctrl+F"
    matched, score, positions = AiGlib.fuzzy_match("ss", "switch-session")
    assert matched and score > 0 and list(positions) == [0, 7]
    assert "switch-session" in AiGlib.action_list_names()
    assert AiGlib.action_from_slash("/model") == "switch-model"

    keymap = AiGlib.Keymap.new(AiGlib.KeymapProfile.DOOM, AiGlib.KeymapFrontend.TERMINAL)
    assert keymap.feed("C-x", True) == (AiGlib.KeyResult.PENDING, None)
    hints = {h.get_key(): h.get_action() for h in keymap.dup_continuations(True)}
    assert hints["C-f"] == "find-file"
    assert keymap.feed("C-f", True) == (AiGlib.KeyResult.ACTION, "find-file")
    assert keymap.set_user_bindings(["C-c t = next-theme", "nonsense"]) == \
        ["expected SEQUENCE = ACTION: nonsense"]
    assert keymap.where_is("find-file") == "C-x C-f"
    assert keymap.dup_conflicts() == []

    minibuffer = AiGlib.Minibuffer.new()
    answers: list[tuple] = []
    previews: list[str | None] = []

    def on_done(value, candidate):
        answers.append((value, candidate.get_label() if candidate else None,
                        [c.get_value() for c in minibuffer.dup_answers()]))

    def press(*pressed: str) -> None:
        for one in pressed:
            assert minibuffer.handle_key(one)

    themes = [AiGlib.Candidate.new(AiGlib.CandidateKind.SETTING, name, None, name.lower())
              for name in ("Nord", "Dracula", "Latte")]
    minibuffer.read("themes", "Theme:", None, themes, True, on_done)
    minibuffer.set_preview_func(lambda c: previews.append(c.get_value() if c else None))
    press("Down")
    assert minibuffer.get_match(minibuffer.get_selected()).get_label() == "Dracula"
    press("C-g")
    assert previews == ["dracula", None]
    assert answers == [(None, None, [])]
    minibuffer.read("themes", "Theme:", None, themes, True, on_done)
    minibuffer.set_multiple(True)
    press("C-SPC", "C-SPC", "RET")
    assert answers[-1] == ("nord", "Nord", ["nord", "dracula"])
    press_types = lambda text: [press(c) for c in text]
    minibuffer.read("themes", "Theme:", None, themes, True, on_done)
    press_types("lat")
    assert list(minibuffer.dup_match_positions(0, False)) == [0, 1, 2]
    press("RET")
    assert minibuffer.dup_history("themes") == ["Latte", "Nord"]

    # Candidates computed from the input, in Python, with the query it
    # should be matched by.
    def complete(text):
        return ([AiGlib.Candidate.new(AiGlib.CandidateKind.PLAIN, text.upper() + n, None, None)
                 for n in "12"], "")

    minibuffer.read(None, "Echo:", None, None, False, on_done)
    minibuffer.set_completer(complete)
    press_types("ab")
    assert minibuffer.get_n_matches() == 2
    press("Down", "RET")
    assert answers[-1][0] == "AB2"
    # or handed over when they arrive
    minibuffer.read(None, "Later:", None, None, False, on_done)
    minibuffer.set_candidates(themes, "")
    assert minibuffer.get_n_matches() == 3
    minibuffer.cancel()

    steps: list[tuple[str, int]] = []
    minibuffer.read_search("find", "Search:", None, on_done)
    minibuffer.set_search_func(lambda text, way: steps.append((text, way)))
    press("a", "C-s", "RET")
    assert steps == [("a", 0), ("a", 1)]

    actions = AiGlib.Actions.new(minibuffer, keymap)
    ran: list[tuple] = []
    actions.register("find-file", None, None, lambda a, argument: ran.append(("find-file", argument)))
    actions.register("stop", None, None, lambda a, argument: ran.append(("stop", argument)))
    actions.set_enabled_func(lambda a, name: "Nothing is running" if name == "stop" else None)
    for one in ("C-x", "C-f"):
        assert actions.handle_key(one, True)
    assert not actions.handle_key("a", True)
    assert actions.run("find-file notes.org")
    assert not actions.run("stop")
    assert minibuffer.get_message() == "Nothing is running"
    assert actions.is_enabled("stop") == (False, "Nothing is running")
    assert ran == [("find-file", None), ("find-file", "notes.org")]
    assert "git-push" in actions.dup_missing()
    by_name = {c.get_value(): c for c in actions.list()}
    assert by_name["find-file"].get_detail() == "Attach a file (C-x C-f)"
    assert by_name["stop"].get_disabled_reason() == "Nothing is running"

    config = AiGlib.Config.new_empty()
    config.props.keymap = "vim"
    config.props.bindings = ["normal: g h = help"]
    assert config.get_keymap("ai-tui") == "vim"
    assert config.dup_bindings("ai-tui") == ["normal: g h = help"]
    assert AiGlib.Keymap.new_from_config(config, None, AiGlib.KeymapFrontend.DESKTOP) \
        .lookup(AiGlib.KeymapState.NORMAL, "g h") == "help"

    print("PASS: all GI binding smoke checks succeeded")
    print(f"  PyGObject {gi.__version__}, AiGlib 1.0 loaded from"
          f" {AiGlib.__path__ if hasattr(AiGlib, '__path__') else '(typelib)'}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
