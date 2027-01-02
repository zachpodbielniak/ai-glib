# Makefile - Main build file for ai-glib
#
# Copyright (C) 2025
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Usage:
#   make                 - Release build to build/release/
#   make DEBUG=1         - Debug build to build/debug/
#   make GIR=1           - Also build GObject introspection (.gir/.typelib)
#   make test            - Run tests
#   make install         - Install to PREFIX
#   make help            - Show all targets

# When clean and build targets appear together (e.g. make clean all -j),
# serialize them via sub-make so clean finishes before the build starts.
ifneq ($(filter clean clean-all distclean,$(MAKECMDGOALS)),)
ifneq ($(filter-out clean clean-all distclean,$(MAKECMDGOALS)),)

.PHONY: $(MAKECMDGOALS) __serialize
#
# `@:` rather than an empty `;` recipe.  make reports "Nothing to be done"
# for a target whose recipe is empty, so `make clean tests` printed the
# exact sentence that means nothing was compiled -- after compiling
# everything.  A successful build that signs off with the words for a
# failed one is worse than no message at all.
#
$(MAKECMDGOALS): __serialize
	@:
__serialize:
	$(MAKE) --no-print-directory $(filter clean clean-all distclean,$(MAKECMDGOALS))
	$(MAKE) --no-print-directory $(filter-out clean clean-all distclean,$(MAKECMDGOALS))

__MIXED := 1
endif
endif

ifndef __MIXED

include config.mk
include src/store/sqlite.mk

# Make `make` (no args) build everything. Without this, the first target
# defined by include rules.mk ($(OUTDIR):) would become the default goal.
.DEFAULT_GOAL := all

# Public headers (to be installed)
PUBLIC_HEADERS = \
	$(SRCDIR)/ai-glib.h \
	$(SRCDIR)/core/ai-decider.h \
	$(SRCDIR)/core/ai-wire-log.h \
	$(SRCDIR)/core/ai-trace.h \
	$(SRCDIR)/model/ai-decision.h \
	$(SRCDIR)/providers/ai-laya-client.h \
	$(SRCDIR)/providers/ai-higgsfield-client.h \
	$(SRCDIR)/providers/ai-comfyui-client.h \
	$(SRCDIR)/providers/ai-acestep-client.h \
	$(SRCDIR)/providers/ai-meshy-client.h \
	$(SRCDIR)/providers/ai-pixellab-client.h \
	$(SRCDIR)/providers/ai-typesafe-client.h \
	$(SRCDIR)/agent/ai-mock-decider.h \
	$(SRCDIR)/harness/ai-work-session.h \
	$(SRCDIR)/harness/ai-project.h \
	$(SRCDIR)/ai-types.h \
	$(SRCDIR)/core/ai-build-info.h \
	$(SRCDIR)/core/ai-error.h \
	$(SRCDIR)/core/ai-session-limit.h \
	$(SRCDIR)/core/ai-enums.h \
	$(SRCDIR)/core/ai-config.h \
	$(SRCDIR)/core/ai-provider.h \
	$(SRCDIR)/core/ai-streamable.h \
	$(SRCDIR)/core/ai-steerable.h \
	$(SRCDIR)/core/ai-plan.h \
	$(SRCDIR)/core/ai-permission-mode.h \
	$(SRCDIR)/core/ai-interaction.h \
	$(SRCDIR)/core/ai-interactive.h \
	$(SRCDIR)/core/ai-approval-store.h \
	$(SRCDIR)/core/ai-event.h \
	$(SRCDIR)/core/ai-event-source.h \
	$(SRCDIR)/core/ai-image-capabilities.h \
	$(SRCDIR)/core/ai-image-generator.h \
	$(SRCDIR)/core/ai-video-generator.h \
	$(SRCDIR)/core/ai-media-generator.h \
	$(SRCDIR)/core/ai-embedder.h \
	$(SRCDIR)/core/ai-client.h \
	$(SRCDIR)/core/ai-cli-client.h \
	$(SRCDIR)/core/ai-cli-report.h \
	$(SRCDIR)/core/ai-native-session.h \
	$(SRCDIR)/core/ai-tool-endpoint.h \
	$(SRCDIR)/core/ai-tool-endpoint-consumer.h \
	$(SRCDIR)/core/ai-mcp-config.h \
	$(SRCDIR)/mcp/ai-mcp-types.h \
	$(SRCDIR)/mcp/ai-mcp-app.h \
	$(SRCDIR)/mcp/ai-mcp-tools.h \
	$(SRCDIR)/mcp/ai-html-render.h \
	$(SRCDIR)/core/ai-prompt-scorer.h \
	$(SRCDIR)/core/ai-user-theme.h \
	$(SRCDIR)/model/ai-document-content.h \
	$(SRCDIR)/model/ai-attachment.h \
	$(SRCDIR)/core/ai-secret-scan.h \
	$(SRCDIR)/core/ai-secret-vault.h \
	$(SRCDIR)/view/ai-style.h \
	$(SRCDIR)/view/ai-markup-doc.h \
	$(SRCDIR)/view/ai-tool-call.h \
	$(SRCDIR)/view/ai-tool-style.h \
	$(SRCDIR)/view/ai-view-block.h \
	$(SRCDIR)/view/ai-view-blocks.h \
	$(SRCDIR)/view/ai-view-tool-block.h \
	$(SRCDIR)/view/ai-view-plan-block.h \
	$(SRCDIR)/view/ai-transcript.h \
	$(SRCDIR)/view/ai-turn-index.h \
	$(SRCDIR)/view/ai-quote.h \
	$(SRCDIR)/view/ai-context-meter.h \
	$(SRCDIR)/view/ai-conversation.h \
	$(SRCDIR)/view/ai-prompt-queue.h \
	$(SRCDIR)/model/ai-usage.h \
	$(SRCDIR)/model/ai-todo.h \
	$(SRCDIR)/model/ai-content-block.h \
	$(SRCDIR)/model/ai-text-content.h \
	$(SRCDIR)/model/ai-image-content.h \
	$(SRCDIR)/model/ai-tool.h \
	$(SRCDIR)/model/ai-tool-use.h \
	$(SRCDIR)/model/ai-tool-result.h \
	$(SRCDIR)/model/ai-message.h \
	$(SRCDIR)/model/ai-response.h \
	$(SRCDIR)/model/ai-image.h \
	$(SRCDIR)/model/ai-embedding.h \
	$(SRCDIR)/model/ai-image-request.h \
	$(SRCDIR)/model/ai-video-request.h \
	$(SRCDIR)/model/ai-video-response.h \
	$(SRCDIR)/model/ai-media-request.h \
	$(SRCDIR)/model/ai-media-job.h \
	$(SRCDIR)/model/ai-generated-image.h \
	$(SRCDIR)/model/ai-image-response.h \
	$(SRCDIR)/providers/ai-claude-client.h \
	$(SRCDIR)/providers/ai-openai-client.h \
	$(SRCDIR)/providers/ai-openai-compatible-client.h \
	$(SRCDIR)/providers/ai-grok-client.h \
	$(SRCDIR)/providers/ai-gemini-client.h \
	$(SRCDIR)/providers/ai-ollama-client.h \
	$(SRCDIR)/providers/ai-claude-code-client.h \
	$(SRCDIR)/providers/ai-claude-tmux-client.h \
	$(SRCDIR)/providers/ai-opencode-client.h \
	$(SRCDIR)/providers/ai-grok-build-client.h \
	$(SRCDIR)/providers/ai-antigravity-client.h \
	$(SRCDIR)/providers/ai-cursor-client.h \
	$(SRCDIR)/providers/ai-acp-client.h \
	$(SRCDIR)/providers/ai-acp-preset.h \
	$(SRCDIR)/providers/ai-pi-client.h \
	$(SRCDIR)/core/ai-model-info.h \
	$(SRCDIR)/core/ai-model-catalog.h \
	$(SRCDIR)/core/ai-provider-health.h \
	$(SRCDIR)/core/ai-setup-plan.h \
	$(SRCDIR)/providers/ai-codex-cli-client.h \
	$(SRCDIR)/convenience/ai-simple.h \
	$(SRCDIR)/convenience/ai-search-provider.h \
	$(SRCDIR)/convenience/ai-search-result.h \
	$(SRCDIR)/convenience/ai-search-options.h \
	$(SRCDIR)/convenience/ai-bing-search.h \
	$(SRCDIR)/convenience/ai-brave-search.h \
	$(SRCDIR)/convenience/ai-duckduckgo-search.h \
	$(SRCDIR)/convenience/ai-libresearch-search.h \
	$(SRCDIR)/convenience/ai-tool-executor.h \
	$(SRCDIR)/convenience/ai-provider-factory.h \
	$(SRCDIR)/agent/ai-agent-enums.h \
	$(SRCDIR)/agent/ai-budget.h \
	$(SRCDIR)/agent/ai-price-table.h \
	$(SRCDIR)/agent/ai-agent-worker.h \
	$(SRCDIR)/agent/ai-agent-host.h \
	$(SRCDIR)/agent/ai-agent-store.h \
	$(SRCDIR)/agent/ai-agent-isolation.h \
	$(SRCDIR)/agent/ai-agent.h \
	$(SRCDIR)/agent/ai-brigade.h \
	$(SRCDIR)/agent/ai-local-worker.h \
	$(SRCDIR)/agent/ai-json-schema.h \
	$(SRCDIR)/agent/ai-file-agent-store.h \
	$(SRCDIR)/agent/ai-agent-group.h \
	$(SRCDIR)/agent/ai-ssh-worker.h \
	$(SRCDIR)/agent/ai-ssh-machines.h \
	$(SRCDIR)/agent/ai-mock-provider.h \
	$(SRCDIR)/harness/ai-resource.h \
	$(SRCDIR)/harness/ai-resource-registry.h \
	$(SRCDIR)/harness/ai-mention.h \
	$(SRCDIR)/harness/ai-command.h \
	$(SRCDIR)/harness/ai-completion.h \
	$(SRCDIR)/harness/ai-limit-recovery.h \
	$(SRCDIR)/harness/ai-loop.h \
	$(SRCDIR)/harness/ai-loop-runner.h \
	$(SRCDIR)/keys/ai-action-table.h \
	$(SRCDIR)/keys/ai-key.h \
	$(SRCDIR)/keys/ai-keymap.h \
	$(SRCDIR)/keys/ai-minibuffer.h \
	$(SRCDIR)/keys/ai-actions.h \
	$(SRCDIR)/automation/ai-schedule.h \
	$(SRCDIR)/automation/ai-scheduler.h \
	$(SRCDIR)/automation/ai-thread-record.h \
	$(SRCDIR)/automation/ai-thread.h \
	$(SRCDIR)/automation/ai-thread-runner.h \
	$(SRCDIR)/automation/ai-watch.h \
	$(SRCDIR)/automation/ai-webhooks.h \
	$(SRCDIR)/automation/ai-notifier.h \
	$(SRCDIR)/bench/ai-benchmark-enums.h \
	$(SRCDIR)/bench/ai-benchmark-sample.h \
	$(SRCDIR)/bench/ai-benchmark-summary.h \
	$(SRCDIR)/bench/ai-benchmark-target.h \
	$(SRCDIR)/bench/ai-benchmark-case.h \
	$(SRCDIR)/bench/ai-benchmark.h

PUBLIC_HEADERS += $(filter-out %-private.h,$(wildcard $(SRCDIR)/vcs/*.h))

# Library source files
LIB_SOURCES = \
	$(SRCDIR)/core/ai-log-sink.c \
	$(SRCDIR)/core/ai-wire-log.c \
	$(SRCDIR)/core/ai-trace.c \
	$(SRCDIR)/core/ai-decider.c \
	$(SRCDIR)/model/ai-decision.c \
	$(SRCDIR)/providers/ai-laya-client.c \
	$(SRCDIR)/providers/ai-higgsfield-client.c \
	$(SRCDIR)/providers/ai-comfyui-client.c \
	$(SRCDIR)/providers/ai-acestep-client.c \
	$(SRCDIR)/providers/ai-meshy-client.c \
	$(SRCDIR)/providers/ai-pixellab-client.c \
	$(SRCDIR)/providers/ai-media-shared.c \
	$(SRCDIR)/providers/ai-typesafe-client.c \
	$(SRCDIR)/providers/ai-systemone.c \
	$(SRCDIR)/agent/ai-mock-decider.c \
	$(SRCDIR)/harness/ai-work-session.c \
	$(SRCDIR)/harness/ai-project.c \
	$(SRCDIR)/harness/ai-work-context.c \
	$(SRCDIR)/mcp/ai-mcp-host.c \
	$(SRCDIR)/mcp/ai-mcp-types.c \
	$(SRCDIR)/mcp/ai-mcp-link.c \
	$(SRCDIR)/mcp/ai-mcp-http.c \
	$(SRCDIR)/mcp/ai-mcp-result.c \
	$(SRCDIR)/mcp/ai-mcp-servers.c \
	$(SRCDIR)/mcp/ai-mcp-app.c \
	$(SRCDIR)/mcp/ai-mcp-tools.c \
	$(SRCDIR)/mcp/ai-html-render.c \
	$(SRCDIR)/core/ai-build-info.c \
	$(SRCDIR)/core/ai-updater.c \
	$(SRCDIR)/core/ai-error.c \
	$(SRCDIR)/core/ai-session-limit.c \
	$(SRCDIR)/core/ai-cli-limit.c \
	$(SRCDIR)/core/ai-cli-tools-off.c \
	$(SRCDIR)/core/ai-http-error.c \
	$(SRCDIR)/core/ai-http-redirect.c \
	$(SRCDIR)/core/ai-http-body.c \
	$(SRCDIR)/core/ai-enums.c \
	$(SRCDIR)/core/ai-config.c \
	$(SRCDIR)/core/ai-yaml-edit.c \
	$(SRCDIR)/core/ai-provider.c \
	$(SRCDIR)/core/ai-streamable.c \
	$(SRCDIR)/core/ai-steerable.c \
	$(SRCDIR)/core/ai-plan.c \
	$(SRCDIR)/core/ai-permission-mode.c \
	$(SRCDIR)/core/ai-interaction.c \
	$(SRCDIR)/core/ai-interactive.c \
	$(SRCDIR)/core/ai-approval-store.c \
	$(SRCDIR)/core/ai-event.c \
	$(SRCDIR)/core/ai-event-source.c \
	$(SRCDIR)/core/ai-image-capabilities.c \
	$(SRCDIR)/core/ai-image-generator.c \
	$(SRCDIR)/core/ai-video-generator.c \
	$(SRCDIR)/core/ai-media-generator.c \
	$(SRCDIR)/core/ai-embedder.c \
	$(SRCDIR)/core/ai-client.c \
	$(SRCDIR)/core/ai-subprocess-util.c \
	$(SRCDIR)/core/ai-cli-client.c \
	$(SRCDIR)/core/ai-cli-steer.c \
	$(SRCDIR)/core/ai-cli-kept.c \
	$(SRCDIR)/core/ai-cli-report.c \
	$(SRCDIR)/core/ai-native-session.c \
	$(SRCDIR)/core/ai-cli-report-native.c \
	$(SRCDIR)/core/ai-tool-endpoint.c \
	$(SRCDIR)/core/ai-tool-endpoint-consumer.c \
	$(SRCDIR)/core/ai-mcp-config.c \
	$(SRCDIR)/core/ai-config-text.c \
	$(SRCDIR)/core/ai-prompt-scorer.c \
	$(SRCDIR)/core/ai-user-theme.c \
	$(SRCDIR)/model/ai-document-content.c \
	$(SRCDIR)/model/ai-attachment.c \
	$(SRCDIR)/core/ai-secret-scan.c \
	$(SRCDIR)/core/ai-secret-vault.c \
	$(SRCDIR)/view/ai-style.c \
	$(SRCDIR)/view/ai-tool-call.c \
	$(SRCDIR)/view/ai-tool-style.c \
	$(SRCDIR)/view/ai-view-block.c \
	$(SRCDIR)/view/ai-view-blocks.c \
	$(SRCDIR)/view/ai-markup.c \
	$(SRCDIR)/view/ai-markup-code.c \
	$(SRCDIR)/view/ai-markup-doc.c \
	$(SRCDIR)/view/ai-markup-math.c \
	$(SRCDIR)/view/ai-markup-mermaid.c \
	$(SRCDIR)/view/ai-lsp.c \
	$(SRCDIR)/view/ai-view-tool-block.c \
	$(SRCDIR)/view/ai-view-plan-block.c \
	$(SRCDIR)/view/ai-interaction-desk.c \
	$(SRCDIR)/view/ai-tool-preview.c \
	$(SRCDIR)/view/ai-transcript.c \
	$(SRCDIR)/view/ai-turn-index.c \
	$(SRCDIR)/view/ai-quote.c \
	$(SRCDIR)/view/ai-context-meter.c \
	$(SRCDIR)/view/ai-conversation.c \
	$(SRCDIR)/view/ai-conversation-history.c \
	$(SRCDIR)/view/ai-prompt-queue.c \
	$(SRCDIR)/model/ai-usage.c \
	$(SRCDIR)/model/ai-todo.c \
	$(SRCDIR)/model/ai-content-block.c \
	$(SRCDIR)/model/ai-text-content.c \
	$(SRCDIR)/model/ai-image-content.c \
	$(SRCDIR)/model/ai-tool.c \
	$(SRCDIR)/model/ai-tool-use.c \
	$(SRCDIR)/model/ai-tool-result.c \
	$(SRCDIR)/model/ai-message.c \
	$(SRCDIR)/model/ai-response.c \
	$(SRCDIR)/model/ai-image.c \
	$(SRCDIR)/model/ai-embedding.c \
	$(SRCDIR)/model/ai-image-request.c \
	$(SRCDIR)/model/ai-video-request.c \
	$(SRCDIR)/model/ai-video-response.c \
	$(SRCDIR)/model/ai-media-request.c \
	$(SRCDIR)/model/ai-media-job.c \
	$(SRCDIR)/model/ai-generated-image.c \
	$(SRCDIR)/model/ai-image-response.c \
	$(SRCDIR)/providers/ai-image-shared.c \
	$(SRCDIR)/providers/ai-grok-video.c \
	$(SRCDIR)/providers/ai-grok-media.c \
	$(SRCDIR)/providers/ai-embedding-shared.c \
	$(SRCDIR)/providers/ai-openai-shared.c \
	$(SRCDIR)/providers/ai-claude-launch.c \
	$(SRCDIR)/providers/ai-claude-client.c \
	$(SRCDIR)/providers/ai-openai-client.c \
	$(SRCDIR)/providers/ai-openai-compatible-client.c \
	$(SRCDIR)/providers/ai-grok-client.c \
	$(SRCDIR)/providers/ai-gemini-client.c \
	$(SRCDIR)/providers/ai-ollama-client.c \
	$(SRCDIR)/providers/ai-claude-code-client.c \
	$(SRCDIR)/providers/ai-claude-interact.c \
	$(SRCDIR)/providers/ai-claude-tmux-client.c \
	$(SRCDIR)/providers/ai-opencode-client.c \
	$(SRCDIR)/providers/ai-grok-build-client.c \
	$(SRCDIR)/providers/ai-antigravity-client.c \
	$(SRCDIR)/providers/ai-cursor-client.c \
	$(SRCDIR)/providers/ai-acp-client.c \
	$(SRCDIR)/providers/ai-acp-preset.c \
	$(SRCDIR)/providers/ai-pi-client.c \
	$(SRCDIR)/core/ai-probe.c \
	$(SRCDIR)/core/ai-model-info.c \
	$(SRCDIR)/core/ai-model-live.c \
	$(SRCDIR)/core/ai-model-catalog.c \
	$(SRCDIR)/core/ai-provider-health.c \
	$(SRCDIR)/core/ai-setup-plan.c \
	$(SRCDIR)/providers/ai-codex-cli-client.c \
	$(SRCDIR)/providers/ai-grok-home-overlay.c \
	$(SRCDIR)/convenience/ai-simple.c \
	$(SRCDIR)/convenience/ai-search-provider.c \
	$(SRCDIR)/convenience/ai-search-result.c \
	$(SRCDIR)/convenience/ai-search-options.c \
	$(SRCDIR)/convenience/ai-search-http.c \
	$(SRCDIR)/convenience/ai-bing-search.c \
	$(SRCDIR)/convenience/ai-brave-search.c \
	$(SRCDIR)/convenience/ai-duckduckgo-search.c \
	$(SRCDIR)/convenience/ai-libresearch-search.c \
	$(SRCDIR)/convenience/ai-tool-executor.c \
	$(SRCDIR)/convenience/ai-provider-factory.c \
	$(SRCDIR)/agent/ai-agent-enums.c \
	$(SRCDIR)/agent/ai-budget.c \
	$(SRCDIR)/agent/ai-price-table.c \
	$(SRCDIR)/agent/ai-agent-worker.c \
	$(SRCDIR)/agent/ai-agent-host.c \
	$(SRCDIR)/agent/ai-agent-store.c \
	$(SRCDIR)/agent/ai-agent-isolation.c \
	$(SRCDIR)/agent/ai-agent.c \
	$(SRCDIR)/agent/ai-brigade.c \
	$(SRCDIR)/agent/ai-local-worker.c \
	$(SRCDIR)/agent/ai-json-schema.c \
	$(SRCDIR)/agent/ai-file-agent-store.c \
	$(SRCDIR)/agent/ai-agent-record.c \
	$(SRCDIR)/agent/ai-agent-store-writer.c \
	$(SRCDIR)/agent/ai-transcript-folder.c \
	$(SRCDIR)/agent/ai-agent-group.c \
	$(SRCDIR)/agent/ai-ssh-worker.c \
	$(SRCDIR)/agent/ai-ssh-machines.c \
	$(SRCDIR)/agent/ai-mock-provider.c \
	$(SRCDIR)/harness/ai-resource.c \
	$(SRCDIR)/harness/ai-resource-registry.c \
	$(SRCDIR)/harness/ai-mention.c \
	$(SRCDIR)/harness/ai-command.c \
	$(SRCDIR)/harness/ai-completion.c \
	$(SRCDIR)/harness/ai-limit-recovery.c \
	$(SRCDIR)/harness/ai-loop.c \
	$(SRCDIR)/harness/ai-loop-runner.c \
	$(SRCDIR)/keys/ai-action-table.c \
	$(SRCDIR)/keys/ai-key.c \
	$(SRCDIR)/keys/ai-keymap.c \
	$(SRCDIR)/keys/ai-minibuffer.c \
	$(SRCDIR)/keys/ai-actions.c \
	$(SRCDIR)/automation/ai-automation.c \
	$(SRCDIR)/automation/ai-schedule.c \
	$(SRCDIR)/automation/ai-scheduler.c \
	$(SRCDIR)/automation/ai-schedule-units.c \
	$(SRCDIR)/automation/ai-thread-record.c \
	$(SRCDIR)/automation/ai-thread.c \
	$(SRCDIR)/automation/ai-thread-answer.c \
	$(SRCDIR)/automation/ai-thread-runner.c \
	$(SRCDIR)/automation/ai-watch.c \
	$(SRCDIR)/automation/ai-watch-forge.c \
	$(SRCDIR)/automation/ai-webhooks.c \
	$(SRCDIR)/automation/ai-notifier.c \
	$(SRCDIR)/bench/ai-benchmark-enums.c \
	$(SRCDIR)/bench/ai-benchmark-sample.c \
	$(SRCDIR)/bench/ai-benchmark-summary.c \
	$(SRCDIR)/bench/ai-benchmark-target.c \
	$(SRCDIR)/bench/ai-benchmark-case.c \
	$(SRCDIR)/bench/ai-benchmark.c \
	$(SRCDIR)/bench/ai-benchmark-suite.c \
	$(SRCDIR)/bench/ai-benchmark-output.c

PUBLIC_HEADERS += $(filter-out %-private.h,$(wildcard $(SRCDIR)/store/*.h))
LIB_SOURCES += $(wildcard $(SRCDIR)/store/*.c)
PUBLIC_HEADERS += $(filter-out %-private.h,$(wildcard $(SRCDIR)/voice/*.h))
LIB_SOURCES += $(wildcard $(SRCDIR)/voice/*.c)
LIB_SOURCES += $(wildcard $(SRCDIR)/vcs/*.c)

VAD_SOURCES = $(wildcard deps/webrtc-vad/src/*.c deps/webrtc-vad/src/vad/*.c deps/webrtc-vad/src/signal_processing/*.c)
VAD_OBJECTS = $(patsubst deps/webrtc-vad/%.c,$(OBJDIR)/webrtc-vad/%.o,$(VAD_SOURCES))

$(OBJDIR)/webrtc-vad/%.o: deps/webrtc-vad/%.c $(BUILD_FLAGS_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -fvisibility=hidden $(DEPFLAGS) -Ideps/webrtc-vad/src -c $< -o $@

# Object files
LIB_OBJECTS = $(patsubst $(SRCDIR)/%.c,$(OBJDIR)/%.o,$(LIB_SOURCES)) $(VAD_OBJECTS)

# Test files
TEST_SOURCES = $(wildcard $(TESTDIR)/test-*.c)
TEST_HEADERS = $(wildcard $(TESTDIR)/*.h)
TEST_BINARIES = $(patsubst $(TESTDIR)/%.c,$(OUTDIR)/tests/%,$(TEST_SOURCES))

# Example files
EXAMPLE_SOURCES = $(wildcard $(EXAMPLEDIR)/*.c)
EXAMPLE_BINARIES = $(patsubst $(EXAMPLEDIR)/%.c,$(OUTDIR)/examples/%,$(EXAMPLE_SOURCES))

# Installable CLI binaries (e.g. the `ai` front-end)
BIN_SOURCES = $(wildcard $(BINDIR)/*.c)

# ai-tui needs ncursesw; without it, drop it rather than fail the build.
ifneq ($(HAVE_NCURSES),1)
BIN_SOURCES := $(filter-out $(BINDIR)/ai-tui.c,$(BIN_SOURCES))
$(info Note: ncursesw not found, skipping ai-tui. Install ncurses-devel to build it.)
endif

# ai-voiceprint-server runs a speaker model in process; without onnxruntime
# there is nothing for it to serve.
ifneq ($(HAVE_ONNXRUNTIME),1)
BIN_SOURCES := $(filter-out $(BINDIR)/ai-voiceprint-server.c,$(BIN_SOURCES))
$(info Note: onnxruntime not found, skipping ai-voiceprint-server and in-process voiceprints. Install onnxruntime-devel to build them.)
endif

BIN_BINARIES = $(patsubst $(BINDIR)/%.c,$(OUTDIR)/bin/%,$(BIN_SOURCES))

# The GTK4 desktop client.
#
# Dropped -- loudly, once -- when gtk4/libadwaita are absent, the same
# way ai-tui is dropped without ncursesw. Everything else here is
# headless and still useful on a machine with no desktop toolkit.
GUI_SOURCES = $(wildcard $(GUIDIR)/*.c)
GUI_HEADERS = $(wildcard $(GUIDIR)/*.h)
GUI_OBJECTS = $(patsubst $(GUIDIR)/%.c,$(OBJDIR)/gui/%.o,$(GUI_SOURCES))
GUI_DEPS    = $(GUI_OBJECTS:.o=.d)
GUI_BINARY  = $(OUTDIR)/bin/ai-gui

# VTE for GTK 4 (a terminal panel) and GtkSourceView 5 (the editor's
# colours).  Optional each: without one the panel says what is missing, or
# edits in a plain text view.  HAVE_VTE=0 and HAVE_GTKSOURCE=0 build
# without them even where they are installed.
HAVE_VTE ?= $(shell $(PKG_CONFIG) --exists vte-2.91-gtk4 && echo 1 || echo 0)
HAVE_GTKSOURCE ?= $(shell $(PKG_CONFIG) --exists gtksourceview-5 && echo 1 || echo 0)
ifeq ($(HAVE_GTK),1)
ifeq ($(HAVE_VTE),1)
GTK_CFLAGS += $(shell $(PKG_CONFIG) --cflags vte-2.91-gtk4) -DAI_HAVE_VTE
GTK_LIBS   += $(shell $(PKG_CONFIG) --libs vte-2.91-gtk4)
endif
ifeq ($(HAVE_GTKSOURCE),1)
GTK_CFLAGS += $(shell $(PKG_CONFIG) --cflags gtksourceview-5) -DAI_HAVE_GTKSOURCE
GTK_LIBS   += $(shell $(PKG_CONFIG) --libs gtksourceview-5)
endif
endif

# The GTK-free half of gui/: the session model, its store and the
# helpers. tests/test-ai-gui-session.c links these directly, which is
# only possible because none of them includes a toolkit header -- and is
# the reason none of them does. A test that needed a display would pass
# or fail by whose machine ran it.
GUI_MODEL_SOURCES = \
	$(GUIDIR)/ai-gui-claim.c \
	$(GUIDIR)/ai-gui-content.c \
	$(GUIDIR)/ai-gui-draft.c \
	$(GUIDIR)/ai-gui-waiting.c \
	$(GUIDIR)/ai-gui-settings.c \
	$(GUIDIR)/ai-gui-session.c \
	$(GUIDIR)/ai-gui-session-store.c \
	$(GUIDIR)/ai-gui-work.c \
	$(GUIDIR)/ai-gui-hub.c \
	$(GUIDIR)/ai-gui-sidebar-model.c \
	$(GUIDIR)/ai-gui-uri.c \
	$(GUIDIR)/ai-gui-util.c

ifneq ($(HAVE_GTK),1)
GUI_BINARY :=
$(info Note: gtk4/libadwaita not found, skipping ai-gui. Fedora: layer gtk4-devel and libadwaita-devel into the image.)
endif

# The pages of ai-tui (tui/*.c): no ncurses in them, so tests link them
# without a terminal.
TUI_SOURCES = $(wildcard tui/*.c)
TUI_HEADERS = $(wildcard tui/*.h)
TUI_OBJECTS = $(patsubst tui/%.c,$(OBJDIR)/tui/%.o,$(TUI_SOURCES))
-include $(TUI_OBJECTS:.o=.d)
$(OBJDIR)/tui/%.o: tui/%.c $(BUILD_FLAGS_STAMP) | $(OUTDIR)/config.h $(OUTDIR)/ai-version.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -I$(SRCDIR) -Itui $(DEPFLAGS) -c $< -o $@
$(OUTDIR)/bin/ai-tui: $(TUI_OBJECTS)
$(OUTDIR)/bin/ai-tui: EXTRA_LINK_OBJECTS += $(TUI_OBJECTS)
$(OUTDIR)/bin/ai-tui: CFLAGS += -Itui
TUI_PAGE_TESTS = $(patsubst $(TESTDIR)/%.c,$(OUTDIR)/tests/%,$(wildcard $(TESTDIR)/test-tui-page-*.c))
$(TUI_PAGE_TESTS): $(TUI_OBJECTS) $(wildcard $(TESTDIR)/tui-page-test.h)
$(TUI_PAGE_TESTS): EXTRA_LINK_OBJECTS = $(TUI_OBJECTS)
$(TUI_PAGE_TESTS): CFLAGS += -Itui
$(OUTDIR)/examples/tui-page-viewer: $(TUI_OBJECTS)
$(OUTDIR)/examples/tui-page-viewer: CFLAGS += -Itui
$(OUTDIR)/examples/tui-page-viewer: EXTRA_LINK_OBJECTS = $(TUI_OBJECTS)

# The parts of ai-tui that need no terminal, tested without one.
TUI_CORE_TESTS = $(patsubst $(TESTDIR)/%.c,$(OUTDIR)/tests/%,$(wildcard $(TESTDIR)/test-tui-core-*.c) $(TESTDIR)/test-tui-host.c)
$(TUI_CORE_TESTS): $(TUI_OBJECTS)
$(TUI_CORE_TESTS): EXTRA_LINK_OBJECTS += $(TUI_OBJECTS)
$(TUI_CORE_TESTS): CFLAGS += -Itui

# Target-specific, so only the one binary that needs a terminal library
# links against one.
$(OUTDIR)/bin/ai-tui: CFLAGS += $(NCURSES_CFLAGS) $(PIXBUF_CFLAGS)
$(OUTDIR)/bin/ai-tui: LDFLAGS += $(NCURSES_LIBS) $(PIXBUF_LIBS) -lsqlite3
$(OUTDIR)/tests/test-ai-defaults: LDFLAGS += -lsqlite3
ifeq ($(HAVE_NCURSES),1)
$(OUTDIR)/tests/test-tui-images: CFLAGS += $(NCURSES_CFLAGS) $(PIXBUF_CFLAGS) -Itui
$(OUTDIR)/tests/test-tui-images: LDFLAGS += $(NCURSES_LIBS) $(PIXBUF_LIBS) -lsqlite3
$(OUTDIR)/tests/test-tui-images: EXTRA_LINK_OBJECTS += $(TUI_OBJECTS)
$(OUTDIR)/tests/test-tui-images: $(TUI_OBJECTS)
$(OUTDIR)/tests/test-ai-tui-panel: CFLAGS += $(NCURSES_CFLAGS)
$(OUTDIR)/tests/test-ai-tui-panel: LDFLAGS += $(NCURSES_LIBS)
$(OUTDIR)/tests/test-ai-tui-panel: bin/ai-tui-panel.h
else
TEST_SOURCES := $(filter-out $(TESTDIR)/test-ai-tui-panel.c $(TESTDIR)/test-tui-images.c,$(TEST_SOURCES))
endif

# test-cursor-jansson links jansson; without it, skip that one test.
ifneq ($(HAVE_JANSSON),1)
TEST_SOURCES := $(filter-out $(TESTDIR)/test-cursor-jansson.c,$(TEST_SOURCES))
$(info Note: jansson not found, skipping test-cursor-jansson. Install jansson-devel to build it.)
endif

# Include common rules
include rules.mk

# Build bundled yaml-glib static library.
# Recent yaml-glib refactored its build to split output by type
# (build/release/, build/debug/) and consolidated lib-static + lib-shared
# into a single `lib` target. We only consume the static archive but pay
# for the shared lib too — acceptable since yaml-glib is small.
$(MCP_GLIB_STATIC): $(wildcard $(MCP_GLIB_DIR)/src/*.c $(MCP_GLIB_DIR)/src/*.h)
	$(MAKE) -C $(MCP_GLIB_DIR) build/libmcp-glib-1.0.a

$(YAML_GLIB_STATIC):
	@echo "Building yaml-glib..."
	$(MAKE) -C $(YAML_GLIB_DIR) lib DEBUG=0 ASAN=0 UBSAN=0

# Default target
.PHONY: all
all: $(OUTDIR)/config.h $(OUTDIR)/ai-version.h shared static $(PROJECT_NAME)-1.0.pc gir binaries gui

# Generate config.h from template.  config.mk is a prerequisite because the
# version lives there: without it a bump leaves the old number compiled in.
$(OUTDIR)/config.h: $(SRCDIR)/config.h.in config.mk | $(OUTDIR)
	@echo "Generating config.h..."
	@sed -e 's/@VERSION_MAJOR@/$(VERSION_MAJOR)/g' \
	     -e 's/@VERSION_MINOR@/$(VERSION_MINOR)/g' \
	     -e 's/@VERSION_MICRO@/$(VERSION_MICRO)/g' \
	     -e 's/@PACKAGE_NAME@/$(PROJECT_NAME)/g' \
	     -e 's/@PACKAGE_VERSION@/$(VERSION)/g' \
	     -e 's|@PACKAGE_BUGREPORT@|$(PACKAGE_BUGREPORT)|g' \
	     -e 's|@PREFIX@|$(PREFIX)|g' \
	     -e 's|@LIBDIR@|$(LIBDIR)|g' \
	     -e 's|@INCLUDEDIR@|$(INCLUDEDIR)|g' \
	     $< > $@

# Generate ai-version.h from template (config.mk: see config.h above)
$(OUTDIR)/ai-version.h: $(SRCDIR)/ai-version.h.in config.mk | $(OUTDIR)
	@echo "Generating ai-version.h..."
	@sed -e 's/@AI_GLIB_MAJOR_VERSION@/$(VERSION_MAJOR)/g' \
	     -e 's/@AI_GLIB_MINOR_VERSION@/$(VERSION_MINOR)/g' \
	     -e 's/@AI_GLIB_MICRO_VERSION@/$(VERSION_MICRO)/g' \
	     -e 's/@AI_GLIB_VERSION@/$(VERSION)/g' \
	     $< > $@

# Build provenance: commit, dirty flag, date, source directory, install
# paths.  FORCE runs the generator on every invocation; it rewrites the
# header only when its content changed, so a commit (or a first edit
# after one) recompiles ai-build-info.o and nothing else.  A dependency
# on .git/HEAD would miss a commit on the current branch and a worktree,
# whose HEAD is not under .git at all.
$(OUTDIR)/ai-build-stamp.h: FORCE | $(OUTDIR)
	@sh build-aux/gen-build-stamp.sh $@ "$(CURDIR)" "$(VERSION)" \
		"$(PREFIX)" "$(LIBDIR)" "$(INCLUDEDIR)" "$(BUILD_TYPE)"

$(OBJDIR)/core/ai-build-info.o: $(OUTDIR)/ai-build-stamp.h

# data/models.yaml as a C string, so the model table is there without an
# installed file.  gnu89 promises literals of 509 bytes only, but gcc has
# no such limit and -pedantic is not used.
$(OUTDIR)/ai-models-data.h: $(DATADIR)/models.yaml | $(OUTDIR)
	@echo "Generating ai-models-data.h..."
	@{ echo '/* Generated from data/models.yaml. */'; \
	   echo 'static const gchar ai_models_yaml[] ='; \
	   sed -e 's/\\/\\\\/g' -e 's/"/\\"/g' -e 's/^/"/' -e 's/$$/\\n"/' $<; \
	   echo ';'; } > $@.tmp && mv -f $@.tmp $@

$(OBJDIR)/core/ai-model-catalog.o: $(OUTDIR)/ai-models-data.h

# Shared library
.PHONY: shared
shared: $(LIB_SHARED)

$(LIB_SHARED): $(LIB_OBJECTS) | $(OUTDIR)
	@echo "Linking shared library..."
	$(CC) -shared -Wl,-soname,$(LIB_SONAME) -o $@ $(LIB_OBJECTS) $(LDFLAGS)
	@cd $(OUTDIR) && ln -sf $(notdir $(LIB_SHARED)) $(LIB_SONAME) 2>/dev/null || true
	@cd $(OUTDIR) && ln -sf $(LIB_SONAME) $(LIB_NAME).so 2>/dev/null || true

# Static library
.PHONY: static
static: $(LIB_STATIC)

$(LIB_STATIC): $(LIB_OBJECTS) | $(OUTDIR)
	@echo "Creating static library..."
	$(AR) rcs $@ $(LIB_OBJECTS)

# Ensure config.h, ai-version.h, and yaml-glib exist before compiling
$(LIB_OBJECTS): $(OUTDIR)/config.h $(OUTDIR)/ai-version.h $(YAML_GLIB_STATIC) $(MCP_GLIB_STATIC)

# pkg-config file (stays at project root — moving it under $(OUTDIR) would
# silently break consumers that run `pkg-config --variable pcfiledir`).
# config.mk is a prerequisite because PREFIX lives there: without it a
# .pc generated once at the default prefix stays newer than its only
# prerequisite for ever, so `make install PREFIX=elsewhere` ships a file
# naming the old one.  The `pkgconfig` target below forces the rebuild
# for the case no prerequisite can see -- PREFIX arriving on the command
# line, which changes no file at all.
$(PROJECT_NAME)-1.0.pc: $(PROJECT_NAME)-1.0.pc.in config.mk
	@echo "Generating pkg-config file..."
	@sed -e 's|@PREFIX@|$(PREFIX)|g' \
	     -e 's|@LIBDIR@|$(LIBDIR)|g' \
	     -e 's|@INCLUDEDIR@|$(INCLUDEDIR)|g' \
	     -e 's|@VERSION@|$(VERSION)|g' \
	     -e 's|@REQUIRES_PRIVATE@|$(if $(filter 1,$(HAVE_ONNXRUNTIME)),$(ONNXRUNTIME_DEPS)) $(if $(filter 1,$(HAVE_SQLITE)),$(SQLITE_DEPS))|g' \
	     $< > $@

# Tests
# test-voice-onnx drives ai-voiceprint-server when onnxruntime builds it.
$(OUTDIR)/tests/test-voice-onnx: | $(filter %/ai-voiceprint-server,$(BIN_BINARIES))

# test-voice-sherpa opens a stand-in for sherpa-onnx, never the real one.
$(OUTDIR)/tests/libfake-sherpa.so: $(TESTDIR)/fake-sherpa.c deps/sherpa-onnx-c-api/c-api.h $(BUILD_FLAGS_STAMP) | $(OUTDIR)/tests
	$(CC) $(CFLAGS) -shared -o $@ $< $(PKG_LIBS)
$(OUTDIR)/tests/test-voice-sherpa $(OUTDIR)/tests/test-voice-responder: $(OUTDIR)/tests/libfake-sherpa.so
$(OUTDIR)/tests/test-voice-sherpa $(OUTDIR)/tests/test-voice-responder: LDFLAGS += -ldl
# Where a packaged sherpa-onnx is looked for.
$(OBJDIR)/voice/ai-sherpa.o: CFLAGS += -DAI_GLIB_LIBDIR='"$(LIBDIR)"'

# The CLI report tests execute the hermetic native-protocol fixture.
$(OUTDIR)/tests/test-ai-cli: $(OUTDIR)/tests/test-cli-report
# tests/test-ai-cli.c spawns the installed-shaped `ai` binary, so the test
# run needs it built even when the caller only asked for tests.
.PHONY: test
# Every header <ai-glib.h> includes is in PUBLIC_HEADERS.
#
# PUBLIC_HEADERS is what `install` ships and what the GIR scanner reads,
# so a header the umbrella includes and that list omits is one an
# installed ai-glib cannot compile through -- which is exactly what
# happened to view/ and harness/.  The install derives its directories
# from PUBLIC_HEADERS now, so this is the one seam left that can drift,
# and it drifts silently: an in-tree build reads src/ directly and never
# notices.
.PHONY: check-headers
check-headers:
	@missing=0; \
	for inc in $$(sed -n 's|^\#include "\(.*\)"|\1|p' $(SRCDIR)/ai-glib.h); do \
		case "$$inc" in ai-version.h) continue ;; esac; \
		echo "$(PUBLIC_HEADERS)" | tr ' ' '\n' \
			| grep -qx "$(SRCDIR)/$$inc" || { \
			echo "check-headers: <ai-glib.h> includes $$inc, which is not in PUBLIC_HEADERS"; \
			missing=1; }; \
	done; \
	if [ $$missing -ne 0 ]; then \
		echo "check-headers: an installed ai-glib would not compile through its own umbrella header"; \
		exit 1; \
	fi; \
	echo "check-headers: OK"

#
# Builds the suite without running it: the zero-warning check.
#
# There was no such target, so `make clean tests` answered "Nothing to be
# done for 'tests'" and exited 0 -- a documented check for warnings that
# compiled nothing and passed.  Same gap clawtilla found in its own
# Makefile, one directory down.
#
.PHONY: tests
tests: check-headers $(TEST_BINARIES) $(BIN_BINARIES)
	@:

# Linked as a program that also links jansson: the static library, then
# jansson ahead of json-glib. The linker binds any json_object_iter_next in
# the archive to jansson's, the first library that defines the name. The
# shared library is not exposed, since json-glib versions its symbols.
$(OUTDIR)/tests/test-cursor-jansson: $(TESTDIR)/test-cursor-jansson.c $(TEST_HEADERS) $(LIB_STATIC) | $(OUTDIR)/tests
	$(CC) $(CFLAGS) $(DEPFLAGS) -MF $@.d -I$(SRCDIR) $< -o $@ $(LIB_STATIC) $(JANSSON_LIBS) $(LDFLAGS)

# Compiled with the model sources rather than through the generic test
# rule, which only knows about one translation unit.
$(OUTDIR)/tests/test-ai-gui-session: $(TESTDIR)/test-ai-gui-session.c $(GUI_MODEL_SOURCES) $(GUI_HEADERS) $(LIB_SHARED) | $(OUTDIR)/tests
	$(CC) $(CFLAGS) $(DEPFLAGS) -MF $@.d -I$(SRCDIR) -I$(GUIDIR) \
		$(TESTDIR)/test-ai-gui-session.c $(GUI_MODEL_SOURCES) -o $@ \
		-L$(OUTDIR) -l$(PROJECT_NAME)-1.0 $(LDFLAGS) -Wl,-rpath,'$$ORIGIN/..'

$(OUTDIR)/tests/test-ai-gui-shell: $(TESTDIR)/test-ai-gui-shell.c $(GUI_MODEL_SOURCES) $(GUI_HEADERS) $(LIB_SHARED) | $(OUTDIR)/tests
	$(CC) $(CFLAGS) $(DEPFLAGS) -MF $@.d -I$(SRCDIR) -I$(GUIDIR) \
		$(TESTDIR)/test-ai-gui-shell.c $(GUI_MODEL_SOURCES) -o $@ \
		-L$(OUTDIR) -l$(PROJECT_NAME)-1.0 $(LDFLAGS) -Wl,-rpath,'$$ORIGIN/..'

$(OUTDIR)/tests/test-ai-gui-loops: $(TESTDIR)/test-ai-gui-loops.c $(GUI_MODEL_SOURCES) $(GUI_HEADERS) $(LIB_SHARED) | $(OUTDIR)/tests
	$(CC) $(CFLAGS) $(DEPFLAGS) -MF $@.d -I$(SRCDIR) -I$(GUIDIR) \
		$(TESTDIR)/test-ai-gui-loops.c $(GUI_MODEL_SOURCES) -o $@ \
		-L$(OUTDIR) -l$(PROJECT_NAME)-1.0 $(LDFLAGS) -Wl,-rpath,'$$ORIGIN/..'

$(OUTDIR)/tests/test-ai-gui-panel-model: $(TESTDIR)/test-ai-gui-panel-model.c $(GUIDIR)/ai-gui-panel-model.c $(GUIDIR)/ai-gui-content.c $(GUI_HEADERS) $(LIB_SHARED) | $(OUTDIR)/tests
	$(CC) $(CFLAGS) $(DEPFLAGS) -MF $@.d -I$(SRCDIR) -I$(GUIDIR) \
		$(TESTDIR)/test-ai-gui-panel-model.c $(GUIDIR)/ai-gui-panel-model.c $(GUIDIR)/ai-gui-content.c -o $@ \
		-L$(OUTDIR) -l$(PROJECT_NAME)-1.0 $(LDFLAGS) -Wl,-rpath,'$$ORIGIN/..'

$(OUTDIR)/tests/test-ai-gui-content: $(TESTDIR)/test-ai-gui-content.c $(GUIDIR)/ai-gui-content.c $(GUI_HEADERS) $(LIB_SHARED) | $(OUTDIR)/tests
	$(CC) $(CFLAGS) $(DEPFLAGS) -MF $@.d -I$(SRCDIR) -I$(GUIDIR) \
		$(TESTDIR)/test-ai-gui-content.c $(GUIDIR)/ai-gui-content.c -o $@ \
		-L$(OUTDIR) -l$(PROJECT_NAME)-1.0 $(LDFLAGS) -Wl,-rpath,'$$ORIGIN/..'

$(OUTDIR)/tests/test-ai-gui-theme: $(TESTDIR)/test-ai-gui-theme.c $(GUIDIR)/ai-gui-settings.c $(GUIDIR)/ai-gui-palette.c $(GUI_HEADERS) $(SRCDIR)/core/ai-theme.h $(LIB_SHARED) | $(OUTDIR)/tests
	$(CC) $(CFLAGS) $(DEPFLAGS) -MF $@.d -I$(SRCDIR) -I$(GUIDIR) \
		$(TESTDIR)/test-ai-gui-theme.c $(GUIDIR)/ai-gui-settings.c $(GUIDIR)/ai-gui-palette.c -o $@ \
		-L$(OUTDIR) -l$(PROJECT_NAME)-1.0 $(LDFLAGS) -Wl,-rpath,'$$ORIGIN/..'

$(OUTDIR)/tests/test-ai-gui-work: $(TESTDIR)/test-ai-gui-work.c $(GUIDIR)/ai-gui-work.c $(GUI_HEADERS) $(LIB_SHARED) | $(OUTDIR)/tests
	$(CC) $(CFLAGS) $(DEPFLAGS) -MF $@.d -I$(SRCDIR) -I$(GUIDIR) \
		$(TESTDIR)/test-ai-gui-work.c $(GUIDIR)/ai-gui-work.c -o $@ \
		-L$(OUTDIR) -l$(PROJECT_NAME)-1.0 $(LDFLAGS) -Wl,-rpath,'$$ORIGIN/..'

$(OUTDIR)/tests/test-ai-gui-update: $(TESTDIR)/test-ai-gui-update.c $(GUIDIR)/ai-gui-update.c $(GUI_HEADERS) $(LIB_SHARED) | $(OUTDIR)/tests
	$(CC) $(CFLAGS) $(DEPFLAGS) -MF $@.d -I$(SRCDIR) -I$(GUIDIR) \
		$(TESTDIR)/test-ai-gui-update.c $(GUIDIR)/ai-gui-update.c -o $@ \
		-L$(OUTDIR) -l$(PROJECT_NAME)-1.0 $(LDFLAGS) -Wl,-rpath,'$$ORIGIN/..'

# The conversation's halves that decide without drawing.
$(OUTDIR)/tests/test-ai-gui-draft: $(TESTDIR)/test-ai-gui-draft.c $(GUIDIR)/ai-gui-draft.c $(GUIDIR)/ai-gui-waiting.c $(GUI_HEADERS) $(LIB_SHARED) | $(OUTDIR)/tests
	$(CC) $(CFLAGS) $(DEPFLAGS) -MF $@.d -I$(SRCDIR) -I$(GUIDIR) \
		$(TESTDIR)/test-ai-gui-draft.c $(GUIDIR)/ai-gui-draft.c $(GUIDIR)/ai-gui-waiting.c -o $@ \
		-L$(OUTDIR) -l$(PROJECT_NAME)-1.0 $(LDFLAGS) -Wl,-rpath,'$$ORIGIN/..'

ifeq ($(HAVE_GTK),1)
$(OUTDIR)/tests/test-ai-gui-panels: $(TESTDIR)/test-ai-gui-panels.c $(filter-out $(OBJDIR)/gui/main.o,$(GUI_OBJECTS)) $(GUI_HEADERS) $(LIB_SHARED) | $(OUTDIR)/tests
	$(CC) $(CFLAGS) $(GTK_CFLAGS) -DAI_TEST_GTK $(DEPFLAGS) -MF $@.d -I$(SRCDIR) -I$(GUIDIR) \
		$(TESTDIR)/test-ai-gui-panels.c $(filter-out $(OBJDIR)/gui/main.o,$(GUI_OBJECTS)) -o $@ \
		-L$(OUTDIR) -l$(PROJECT_NAME)-1.0 $(GTK_LIBS) $(LDFLAGS) -Wl,-rpath,'$$ORIGIN/..'

$(OUTDIR)/tests/test-ai-gui-workspace-ui: $(TESTDIR)/test-ai-gui-workspace-ui.c $(filter-out $(OBJDIR)/gui/main.o,$(GUI_OBJECTS)) $(GUI_HEADERS) $(LIB_SHARED) | $(OUTDIR)/tests
	$(CC) $(CFLAGS) $(GTK_CFLAGS) -DAI_TEST_GTK $(DEPFLAGS) -MF $@.d -I$(SRCDIR) -I$(GUIDIR) \
		$(TESTDIR)/test-ai-gui-workspace-ui.c $(filter-out $(OBJDIR)/gui/main.o,$(GUI_OBJECTS)) -o $@ \
		-L$(OUTDIR) -l$(PROJECT_NAME)-1.0 $(GTK_LIBS) $(LDFLAGS) -Wl,-rpath,'$$ORIGIN/..'

$(OUTDIR)/tests/test-ai-gui-conversation: $(TESTDIR)/test-ai-gui-conversation.c $(filter-out $(OBJDIR)/gui/main.o,$(GUI_OBJECTS)) $(GUI_HEADERS) $(LIB_SHARED) | $(OUTDIR)/tests
	$(CC) $(CFLAGS) $(GTK_CFLAGS) -DAI_TEST_GTK $(DEPFLAGS) -MF $@.d -I$(SRCDIR) -I$(GUIDIR) \
		$(TESTDIR)/test-ai-gui-conversation.c $(filter-out $(OBJDIR)/gui/main.o,$(GUI_OBJECTS)) -o $@ \
		-L$(OUTDIR) -l$(PROJECT_NAME)-1.0 $(GTK_LIBS) $(LDFLAGS) -Wl,-rpath,'$$ORIGIN/..'
endif

$(OUTDIR)/tests/test-openai-compatible: $(BIN_BINARIES)
$(OUTDIR)/tests/test-antigravity-image: $(BIN_BINARIES)
$(OUTDIR)/tests/test-tui-dashboard: $(BIN_BINARIES)
$(OUTDIR)/tests/test-ai-tui-herdr: $(BIN_BINARIES)
$(OUTDIR)/tests/test-mcp-cli: $(BIN_BINARIES)
$(OUTDIR)/tests/test-decision-cli: $(BIN_BINARIES)
$(OUTDIR)/tests/test-benchmark-cli: $(BIN_BINARIES)
$(OUTDIR)/tests/test-trace-cli: $(BIN_BINARIES)
$(OUTDIR)/tests/test-linked-work-tui: $(BIN_BINARIES)
$(OUTDIR)/tests/test-ai-cli-update: $(BIN_BINARIES)
$(OUTDIR)/tests/test-ai-tui-update: $(BIN_BINARIES)
$(OUTDIR)/tests/test-ai-loop-cli: $(BIN_BINARIES)
$(OUTDIR)/tests/test-thread-cli: $(BIN_BINARIES)

#
# Every SoupMessage is built by ai_http_message_new*() and every
# SoupSession by ai_http_session_new() (core/ai-http-redirect-private.h),
# so each request has declared whether it may follow a redirect.  v0.11.0
# guarded some sessions and left twenty-odd bare constructors behind; the
# self-test proves the check still catches a bare one before it is
# trusted to pass the tree.
#
# The same checks as `test`, with the binaries side by side.  The GIR check
# comes after them: it relinks the library they load.
.PHONY: test-parallel
test-parallel: check-headers check-http-constructors check-gui-strings check-docs $(TEST_BINARIES) $(BIN_BINARIES)
	@build-aux/run-tests.bash $(TEST_BINARIES)
	@$(MAKE) --no-print-directory test-gir-clean
	@$(MAKE) --no-print-directory check-install
	@$(MAKE) --no-print-directory test-version
	@echo "All tests passed!"

# The links, names, commands and environment variables in the documents,
# against the tree and the --help of what was built.
# `make install` and `make uninstall` in a temporary directory.  After the
# tests, never beside them: install depends on all, which may relink the
# library they have loaded.
.PHONY: check-install
check-install:
	@tests/check-install.bash

.PHONY: check-docs
check-docs: $(BIN_BINARIES)
	@tests/check-docs.bash --self-test $(OUTDIR)/bin
	@tests/check-docs.bash $(OUTDIR)/bin

# Words that ai-gui draws and no translation can find.  Without python3 it is
# left out.
.PHONY: check-gui-strings
check-gui-strings:
	@if command -v python3 >/dev/null 2>&1; then \
		python3 -I $(TESTDIR)/check-gui-strings.py --self-test; \
	else \
		echo "SKIP: check-gui-strings needs python3"; \
	fi

.PHONY: check-http-constructors
check-http-constructors:
	@bash tests/check-http-constructors.sh --self-test
	@bash tests/check-http-constructors.sh

# G_MESSAGES_DEBUG=all makes GLib write debug lines to a child's stdout
# (info and debug go to stdout, not stderr). Tests that read JSON from
# that pipe then fail. Drop it for every binary, with CLAUDE_CONFIG_DIR.
test: check-headers check-http-constructors check-gui-strings check-docs $(TEST_BINARIES) $(BIN_BINARIES)
	@echo "Running tests..."
	@for test in $(TEST_BINARIES); do \
		echo "Running $$test..."; \
		env -u CLAUDE_CONFIG_DIR -u G_MESSAGES_DEBUG $$test || exit 1; \
	done
	@$(MAKE) --no-print-directory test-gir-clean
	@$(MAKE) --no-print-directory check-install
	@$(MAKE) --no-print-directory test-version
	@echo "All tests passed!"

# Write tests/replay/golden/ again from what the providers do now.  Never
# part of a test run: read the diff before committing it.
.PHONY: replay-update
replay-update: $(OUTDIR)/tests/test-replay
	AI_REPLAY_UPDATE=1 $(OUTDIR)/tests/test-replay -p /replay/golden

# The newest heading in CHANGELOG.org must name the version in config.mk.
# Catches a bump without its entry, and an entry without its bump.
.PHONY: test-version
test-version:
	@TOP=$$(sed -n 's/^\* \([0-9][0-9]*\.[0-9][0-9]*\.[0-9][0-9]*\).*/\1/p' CHANGELOG.org | head -n 1); \
	if [ "$$TOP" != "$(VERSION)" ]; then \
		echo "FAIL: config.mk says $(VERSION) but the newest CHANGELOG.org heading says '$$TOP'" >&2; \
		echo "      Bump both together; see docs/contributing.org, Versioning." >&2; \
		exit 1; \
	fi; \
	echo "PASS: version $(VERSION) matches CHANGELOG.org"

.PHONY: test-verbose
test-verbose: $(TEST_BINARIES) $(BIN_BINARIES)
	@echo "Running tests (verbose)..."
	@for test in $(TEST_BINARIES); do \
		echo "Running $$test..."; \
		G_TEST_VERBOSE=1 $$test || exit 1; \
	done
	@echo "All tests passed!"

# Run the Python GI binding smoke test. Skips cleanly when PyGObject is
# not installed on the host.
.PHONY: test-gi
test-gi:
	@if ! /usr/bin/python3 -c "import gi" >/dev/null 2>&1; then \
		echo "SKIP: python3-gobject not installed (Fedora: python3-gobject, Debian: python3-gi)"; \
		exit 0; \
	fi
	@if [ ! -f $(TYPELIB_FILE) ]; then \
		echo "Building typelib (GIR=1)..."; \
		$(MAKE) GIR=1 gir; \
	fi
	@echo "Running PyGObject smoke test..."
	LD_LIBRARY_PATH=$(OUTDIR) GI_TYPELIB_PATH=$(OUTDIR) \
		/usr/bin/python3 $(TESTDIR)/test-gi-bindings.py

# Assert the g-ir-scanner output is warning-free. CI gate that catches any
# regression that re-introduces annotation noise. Skips cleanly when
# gobject-introspection-devel is not installed on the host.
.PHONY: test-gir-clean
test-gir-clean:
	@if ! command -v $(GIR_SCANNER) >/dev/null 2>&1; then \
		echo "SKIP: $(GIR_SCANNER) not on PATH (install gobject-introspection-devel)"; \
	else \
		echo "Checking for GIR scanner warnings..."; \
		rm -f $(GIR_FILE) $(TYPELIB_FILE); \
		OUTPUT=$$($(MAKE) GIR=1 gir 2>&1) || { \
			echo "FAIL: GIR build failed:" >&2; \
			echo "$$OUTPUT" >&2; \
			exit 1; \
		}; \
		WARN=$$(echo "$$OUTPUT" | grep -c "Warning:" || true); \
		if [ "$$WARN" != "0" ]; then \
			echo "FAIL: $$WARN GIR scanner warning(s):"; \
			echo "$$OUTPUT" | grep "Warning:" >&2; \
			exit 1; \
		fi; \
		echo "PASS: GIR scanner is clean (0 warnings)"; \
	fi

# Examples
.PHONY: examples
examples: $(EXAMPLE_BINARIES)

# Installable CLI binaries (the `ai` front-end). Built as part of `all`.
.PHONY: binaries
binaries: $(BIN_BINARIES)

# The GTK4 desktop client. Built as part of `all` when the toolkit is
# present, and a notice rather than a failure when it is not.
.PHONY: gui
ifeq ($(HAVE_GTK),1)
gui: $(GUI_BINARY)
else
gui:
	@echo "Skipping ai-gui: $(GTK_PKG_DEPS) not found by pkg-config."
	@echo "  Fedora: layer gtk4-devel and libadwaita-devel into the image."
endif

# Editing a gui/ header rebuilds everything in gui/ that included it.
# The generated .d files cover this once a build has run; this covers
# the first one, on a clean tree.
$(GUI_OBJECTS): $(GUI_HEADERS)

# GObject introspection (opt-in: pass GIR=1).  Defaults off so hosts that
# lack gobject-introspection-devel can build without setting any flags.
ifeq ($(GIR),1)

.PHONY: gir
gir: $(TYPELIB_FILE)

# g-ir-scanner builds and runs a small program against the library to
# dump its types. Against an ASAN=1 library that program has the runtime
# loaded second, which ASan refuses unless told the order is fine -- and
# leak checking there would report the scanner's leaks, not ours. The
# warnings gate itself is unchanged.
ifeq ($(ASAN),1)
GIR_SCANNER_ENV = ASAN_OPTIONS=verify_asan_link_order=0:detect_leaks=0
endif

$(GIR_FILE): $(LIB_SHARED) $(PUBLIC_HEADERS) | $(OUTDIR)
	@echo "Generating GObject introspection data..."
	$(GIR_SCANNER_ENV) $(GIR_SCANNER) --namespace=$(GIR_NAMESPACE) \
		--nsversion=$(GIR_VERSION) \
		--identifier-prefix=Ai \
		--symbol-prefix=ai \
		--warn-all \
		--include=GLib-2.0 \
		--include=GObject-2.0 \
		--include=Gio-2.0 \
		--include=Soup-3.0 \
		--include=Json-1.0 \
		--pkg=glib-2.0 \
		--pkg=gobject-2.0 \
		--pkg=gio-2.0 \
		--pkg=libsoup-3.0 \
		--pkg=json-glib-1.0 \
		--library=$(PROJECT_NAME)-1.0 \
		--library-path=$(OUTDIR) \
		-I$(SRCDIR) \
		-I$(OUTDIR) \
		--output=$@ \
		$(PUBLIC_HEADERS) $(LIB_SOURCES)

$(TYPELIB_FILE): $(GIR_FILE)
	$(GIR_COMPILER) $< -o $@

# Install .gir and .typelib into standard GI search paths
.PHONY: install-gir
install-gir: gir
	install -d $(DESTDIR)$(LIBDIR)/girepository-1.0
	install -m 644 $(TYPELIB_FILE) \
		$(DESTDIR)$(LIBDIR)/girepository-1.0/$(GIR_NAMESPACE)-$(GIR_VERSION).typelib
	install -d $(DESTDIR)$(PREFIX)/share/gir-1.0
	install -m 644 $(GIR_FILE) \
		$(DESTDIR)$(PREFIX)/share/gir-1.0/$(GIR_NAMESPACE)-$(GIR_VERSION).gir

else

.PHONY: gir install-gir
gir install-gir:
	@echo "GIR disabled (GIR=0). Re-build with GIR=1 to produce .gir/.typelib."

endif

# ai-gui on a headless compositor with real keys (tests/gui/): needs
# mutter, dbus-run-session and PyGObject, and says so when they are not
# there.  Not part of `test`, like `soak`: it takes a few minutes.
GUI_SEED = $(OUTDIR)/tests/gui/ai-gui-seed

$(GUI_SEED): $(TESTDIR)/gui/seed.c $(LIB_SHARED)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(DEPFLAGS) -MF $@.d -I$(SRCDIR) $< -o $@ \
		-L$(OUTDIR) -l$(PROJECT_NAME)-1.0 $(LDFLAGS) -Wl,-rpath,'$$ORIGIN/../..'

.PHONY: gui-smoke
gui-smoke: $(GUI_BINARY) $(GUI_SEED)
	@status=0; \
	tools/ai-gui-headless.sh --size 1600x1000 python3 -I -B $(TESTDIR)/gui/smoke.py $(abspath $(GUI_BINARY)) $(abspath $(GUI_SEED)) || status=$$?; \
	if [ $$status -eq 77 ]; then echo "gui-smoke: skipped"; else exit $$status; fi

# The conversation with real keys and a real pointer, against the scripted
# ACP agent of tests/fixtures: no model and no network.
.PHONY: gui-conversation
gui-conversation: $(GUI_BINARY)
	@status=0; \
	tools/ai-gui-headless.sh python3 -I $(TESTDIR)/gui/conversation.py $(abspath $(OUTDIR)) || status=$$?; \
	if [ $$status -eq 77 ]; then echo "gui-conversation: skipped"; else exit $$status; fi

.PHONY: gui-shots
gui-shots: $(GUI_BINARY) $(GUI_SEED)
	@AI_GUI_TIMEOUT=900 tools/ai-gui-headless.sh --size 2560x1440 \
		python3 -I -B $(TESTDIR)/gui/shots.py $(abspath $(GUI_BINARY)) $(abspath $(GUI_SEED)) $(abspath $(OUTDIR)/shots)

# The strings of ai-gui: po/ai-gui.pot, and a catalogue for each po/*.po.
# Nothing else needs them; without gettext's tools ai-gui is in English.
PO_FILES = $(wildcard po/*.po)

.PHONY: pot translations install-translations
pot:
	xgettext --from-code=UTF-8 --language=C --keyword=_ --keyword=N_ --keyword=ngettext_gui:1,2 \
		--package-name=ai-gui --copyright-holder='ai-glib contributors' --sort-by-file \
		--flag=g_strdup_printf:1:c-format -o po/ai-gui.pot $(sort $(GUI_SOURCES) $(wildcard $(GUIDIR)/*.h))

translations:
	@for po in $(PO_FILES); do \
		lang=$$(basename "$$po" .po); \
		mkdir -p $(OUTDIR)/locale/$$lang/LC_MESSAGES; \
		msgfmt --check -o $(OUTDIR)/locale/$$lang/LC_MESSAGES/ai-gui.mo "$$po" || exit 1; \
	done

install-translations: translations
	@for po in $(PO_FILES); do \
		lang=$$(basename "$$po" .po); \
		install -d $(DESTDIR)$(PREFIX)/share/locale/$$lang/LC_MESSAGES; \
		install -m 644 $(OUTDIR)/locale/$$lang/LC_MESSAGES/ai-gui.mo \
			$(DESTDIR)$(PREFIX)/share/locale/$$lang/LC_MESSAGES/; \
	done

# Installation
.PHONY: install
# Forces the .pc to be regenerated for this PREFIX before it is copied.
# PREFIX usually arrives on the command line, which changes no file, so
# no prerequisite can notice it -- and the .pc that is already on disk
# is newer than everything it depends on.
.PHONY: pkgconfig
pkgconfig:
	@rm -f $(PROJECT_NAME)-1.0.pc
	@$(MAKE) --no-print-directory $(PROJECT_NAME)-1.0.pc

install: all install-gir pkgconfig
	@echo "Installing to $(PREFIX)..."
	install -d $(DESTDIR)$(PREFIX)/bin
	@for b in $(BIN_BINARIES) $(GUI_BINARY); do \
		echo "  install $$b"; \
		install -m 755 $$b $(DESTDIR)$(PREFIX)/bin/; \
	done
#
# The desktop file follows the binary, not whatever pkg-config can
# see at install time. HAVE_GTK is a shell probe of the machine that
# happens to be running make, so an install of a tree already built
# with gtk4 -- the immutablue-deps container, a DESTDIR stage, a
# second make that lost the devel packages -- would ship ai-gui and
# leave it out of every launcher. The built binary is the fact.
#
ifneq ($(wildcard $(OUTDIR)/bin/ai-gui),)
	install -d $(DESTDIR)$(PREFIX)/share/applications
	install -m 644 $(DATADIR)/org.copyleft.AiGlib.Gui.desktop \
		$(DESTDIR)$(PREFIX)/share/applications/
endif
	install -d $(DESTDIR)$(PREFIX)/share/$(PROJECT_NAME)
	install -m 644 $(DATADIR)/prices.yaml $(DESTDIR)$(PREFIX)/share/$(PROJECT_NAME)/
	install -d $(DESTDIR)$(PREFIX)/share/$(PROJECT_NAME)/themes
	install -m 644 $(wildcard $(DATADIR)/themes/*.yaml) $(DESTDIR)$(PREFIX)/share/$(PROJECT_NAME)/themes/
	install -d $(DESTDIR)$(LIBDIR)
	install -d $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0
	install -d $(DESTDIR)$(PKGCONFIGDIR)
	install -m 644 $(LIB_SHARED) $(DESTDIR)$(LIBDIR)/
	install -m 644 $(LIB_STATIC) $(DESTDIR)$(LIBDIR)/
	cd $(DESTDIR)$(LIBDIR) && ln -sf $(notdir $(LIB_SHARED)) $(LIB_SONAME)
	cd $(DESTDIR)$(LIBDIR) && ln -sf $(LIB_SONAME) $(LIB_NAME).so
	install -d $(DESTDIR)$(PREFIX)/share/ai-glib
	install -m 644 $(DATADIR)/models.yaml $(DESTDIR)$(PREFIX)/share/ai-glib/
	install -m 644 $(OUTDIR)/ai-version.h $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/
#
# Every header in PUBLIC_HEADERS, in the subdirectory it already names,
# rather than a list of subdirectories written out beside it.
#
# That list was five long: core, model, providers, convenience and
# agent.  PUBLIC_HEADERS names seven -- view and harness were missing --
# and <ai-glib.h> includes all seven, so an installed ai-glib could not
# compile through its own umbrella header.  It failed on
# view/ai-style.h, which is only the *first* of the two; fixing the one
# in the error message would have left harness to be found the same way
# a second time.  Deriving the directories is what stops a third.
#
	@for header in $(PUBLIC_HEADERS); do \
		dir=$$(dirname "$${header#$(SRCDIR)/}"); \
		install -d $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/$$dir; \
		install -m 644 "$$header" \
			$(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/$$dir/; \
	done
	install -m 644 $(PROJECT_NAME)-1.0.pc $(DESTDIR)$(PKGCONFIGDIR)/
	@echo "Installation complete!"

# Only what `install` put there.  The directories are shared: a distribution
# keeps its config.yaml in share/ai-glib and anybody may add a theme, so a
# directory goes only once it is empty.  Every program this tree can build is
# named, whether or not this machine could build it.
#
INSTALLED_PROGRAMS = $(notdir $(basename $(wildcard $(BINDIR)/*.c))) ai-gui

.PHONY: uninstall
uninstall:
	@echo "Uninstalling from $(PREFIX)..."
	rm -f $(addprefix $(DESTDIR)$(PREFIX)/bin/,$(INSTALLED_PROGRAMS))
	rm -f $(DESTDIR)$(LIBDIR)/$(LIB_NAME).so*
	rm -f $(DESTDIR)$(LIBDIR)/$(LIB_NAME).a
	rm -rf $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0
	rm -f $(DESTDIR)$(PKGCONFIGDIR)/$(PROJECT_NAME)-1.0.pc
	rm -f $(addprefix $(DESTDIR)$(PREFIX)/share/$(PROJECT_NAME)/themes/,$(notdir $(wildcard $(DATADIR)/themes/*.yaml)))
	rm -f $(addprefix $(DESTDIR)$(PREFIX)/share/$(PROJECT_NAME)/,prices.yaml models.yaml)
	@rmdir $(DESTDIR)$(PREFIX)/share/$(PROJECT_NAME)/themes 2>/dev/null || true
	@rmdir $(DESTDIR)$(PREFIX)/share/$(PROJECT_NAME) 2>/dev/null || true
	rm -f $(DESTDIR)$(PREFIX)/share/applications/org.copyleft.AiGlib.Gui.desktop
	rm -f $(DESTDIR)$(LIBDIR)/girepository-1.0/$(GIR_NAMESPACE)-$(GIR_VERSION).typelib
	rm -f $(DESTDIR)$(PREFIX)/share/gir-1.0/$(GIR_NAMESPACE)-$(GIR_VERSION).gir
	@echo "Uninstallation complete!"

# Print variables (for debugging)
.PHONY: vars
vars:
	@echo "PROJECT_NAME  = $(PROJECT_NAME)"
	@echo "VERSION       = $(VERSION)"
	@echo "BUILD_TYPE    = $(BUILD_TYPE)"
	@echo "OUTDIR        = $(OUTDIR)"
	@echo "OBJDIR        = $(OBJDIR)"
	@echo "GIR           = $(GIR)"
	@echo "CC            = $(CC)"
	@echo "CFLAGS        = $(CFLAGS)"
	@echo "LDFLAGS       = $(LDFLAGS)"
	@echo "PREFIX        = $(PREFIX)"
	@echo "LIB_SOURCES   = $(LIB_SOURCES)"
	@echo "LIB_OBJECTS   = $(LIB_OBJECTS)"

endif # ifndef __MIXED

# Matrix-only configuration stays outside the library and its GIR.
# Order-only deps on config.h and ai-version.h: these objects include
# ai-glib.h, and under `make -j all` they otherwise race the header
# generation (same guard as the pattern rules in rules.mk).
CALL_CONFIG_OBJECT = $(OBJDIR)/bin/ai-call-config.o
$(CALL_CONFIG_OBJECT): bin/call/ai-call-config.c bin/call/ai-call-config.h | $(OUTDIR)/config.h $(OUTDIR)/ai-version.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(DEPFLAGS) -c $< -o $@
$(OUTDIR)/bin/ai-call $(OUTDIR)/tests/test-voice-matrix $(OUTDIR)/tests/test-call-config: EXTRA_LINK_OBJECTS = $(CALL_CONFIG_OBJECT)
$(OUTDIR)/bin/ai-call $(OUTDIR)/tests/test-voice-matrix $(OUTDIR)/tests/test-call-config: $(CALL_CONFIG_OBJECT)
CALL_SPEECH_CACHE_OBJECT = $(OBJDIR)/bin/ai-call-speech-cache.o
$(CALL_SPEECH_CACHE_OBJECT): bin/call/ai-call-speech-cache.c bin/call/ai-call-speech-cache.h | $(OUTDIR)/config.h $(OUTDIR)/ai-version.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(DEPFLAGS) -c $< -o $@
$(OUTDIR)/bin/ai-call $(OUTDIR)/tests/test-voice-matrix: EXTRA_LINK_OBJECTS += $(CALL_SPEECH_CACHE_OBJECT)
$(OUTDIR)/bin/ai-call $(OUTDIR)/tests/test-voice-matrix $(OUTDIR)/tests/test-call-speech-cache: $(CALL_SPEECH_CACHE_OBJECT)
$(OUTDIR)/tests/test-call-speech-cache: EXTRA_LINK_OBJECTS = $(CALL_SPEECH_CACHE_OBJECT)
CALL_TRANSCRIPT_OBJECT = $(OBJDIR)/bin/ai-call-transcript.o
$(CALL_TRANSCRIPT_OBJECT): bin/call/ai-call-transcript.c bin/call/ai-call-transcript.h | $(OUTDIR)/config.h $(OUTDIR)/ai-version.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(DEPFLAGS) -c $< -o $@
$(OUTDIR)/bin/ai-call $(OUTDIR)/tests/test-voice-matrix: EXTRA_LINK_OBJECTS += $(CALL_TRANSCRIPT_OBJECT)
$(OUTDIR)/bin/ai-call $(OUTDIR)/tests/test-voice-matrix $(OUTDIR)/tests/test-call-transcript: $(CALL_TRANSCRIPT_OBJECT)
$(OUTDIR)/tests/test-call-transcript: EXTRA_LINK_OBJECTS = $(CALL_TRANSCRIPT_OBJECT)
-include $(CALL_CONFIG_OBJECT:.o=.d) $(CALL_SPEECH_CACHE_OBJECT:.o=.d) $(CALL_TRANSCRIPT_OBJECT:.o=.d)

# Real-media validation is opt-in; callers supply the installed plugin search path.
.PHONY: soak test-voice-endurance
soak: $(OUTDIR)/tests/test-voice-livekit
	AI_VOICE_LIVEKIT_TEST=1 AI_VOICE_SOAK_SECONDS=900 $<

test-voice-endurance: $(OUTDIR)/tests/test-voice-livekit
	AI_VOICE_LIVEKIT_TEST=1 AI_VOICE_ENDURANCE_TEST=1 $<
