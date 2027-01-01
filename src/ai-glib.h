/*
 * ai-glib.h - Main umbrella header for ai-glib
 *
 * Copyright (C) 2025
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Include this header to use all ai-glib functionality:
 *   #include <ai-glib.h>
 */

#pragma once

#define AI_GLIB_INSIDE

/* Version information */
#include "ai-version.h"
#include "core/ai-build-info.h"

/* Forward type declarations */
#include "ai-types.h"

/* Core infrastructure */
#include "core/ai-error.h"
#include "core/ai-session-limit.h"
#include "core/ai-enums.h"
#include "core/ai-config.h"
#include "core/ai-provider.h"
#include "core/ai-streamable.h"
#include "core/ai-steerable.h"
#include "core/ai-event.h"
#include "core/ai-event-source.h"
#include "core/ai-image-capabilities.h"
#include "core/ai-embedder.h"
#include "core/ai-decider.h"
#include "core/ai-wire-log.h"
#include "core/ai-trace.h"
#include "model/ai-decision.h"
#include "providers/ai-laya-client.h"
#include "providers/ai-higgsfield-client.h"
#include "providers/ai-comfyui-client.h"
#include "providers/ai-acestep-client.h"
#include "providers/ai-meshy-client.h"
#include "providers/ai-pixellab-client.h"
#include "providers/ai-typesafe-client.h"
#include "agent/ai-mock-decider.h"
#include "core/ai-image-generator.h"
#include "core/ai-video-generator.h"
#include "core/ai-media-generator.h"
#include "core/ai-client.h"
#include "core/ai-tool-endpoint.h"
#include "core/ai-tool-endpoint-consumer.h"
#include "core/ai-mcp-config.h"
#include "core/ai-cli-client.h"
#include "core/ai-cli-report.h"
#include "core/ai-native-session.h"
#include "core/ai-prompt-scorer.h"

/* View layer: a UI-agnostic model of a conversation */
#include "view/ai-style.h"
#include "view/ai-tool-call.h"
#include "view/ai-tool-style.h"
#include "view/ai-view-block.h"
#include "view/ai-view-blocks.h"
#include "view/ai-view-tool-block.h"
#include "view/ai-transcript.h"
#include "view/ai-conversation.h"
#include "view/ai-prompt-queue.h"

/* Model classes */
#include "model/ai-usage.h"
#include "model/ai-todo.h"
#include "model/ai-content-block.h"
#include "model/ai-text-content.h"
#include "model/ai-tool.h"
#include "model/ai-tool-use.h"
#include "model/ai-tool-result.h"
#include "model/ai-message.h"
#include "model/ai-response.h"
#include "model/ai-image.h"
#include "model/ai-image-content.h"
#include "model/ai-embedding.h"
#include "model/ai-image-request.h"
#include "model/ai-video-request.h"
#include "model/ai-video-response.h"
#include "model/ai-media-request.h"
#include "model/ai-media-job.h"
#include "model/ai-generated-image.h"
#include "model/ai-image-response.h"

/* Provider implementations (HTTP API) */
#include "providers/ai-claude-client.h"
#include "providers/ai-openai-client.h"
#include "providers/ai-openai-compatible-client.h"
#include "providers/ai-grok-client.h"
#include "providers/ai-gemini-client.h"
#include "providers/ai-ollama-client.h"

/* Provider implementations (CLI wrappers) */
#include "providers/ai-claude-code-client.h"
#include "providers/ai-claude-tmux-client.h"
#include "providers/ai-opencode-client.h"
#include "providers/ai-grok-build-client.h"
#include "providers/ai-antigravity-client.h"
#include "providers/ai-cursor-client.h"
#include "providers/ai-acp-client.h"
#include "providers/ai-codex-cli-client.h"

/* Convenience API */
#include "convenience/ai-simple.h"
#include "convenience/ai-search-result.h"
#include "convenience/ai-search-options.h"
#include "convenience/ai-search-provider.h"
#include "convenience/ai-bing-search.h"
#include "convenience/ai-brave-search.h"
#include "convenience/ai-duckduckgo-search.h"
#include "convenience/ai-libresearch-search.h"
#include "convenience/ai-tool-executor.h"
#include "convenience/ai-provider-factory.h"

/* Agent orchestration */
#include "agent/ai-agent-enums.h"
#include "agent/ai-budget.h"
#include "agent/ai-price-table.h"
#include "agent/ai-agent-worker.h"
#include "agent/ai-agent-host.h"
#include "agent/ai-agent-store.h"
#include "agent/ai-agent-isolation.h"
#include "agent/ai-agent.h"
#include "agent/ai-brigade.h"
#include "agent/ai-local-worker.h"
#include "agent/ai-json-schema.h"
#include "agent/ai-file-agent-store.h"
#include "agent/ai-agent-group.h"
#include "agent/ai-ssh-worker.h"
#include "agent/ai-mock-provider.h"

/* MCP servers as tools, their apps, and pages an agent made */
#include "mcp/ai-mcp-types.h"
#include "mcp/ai-mcp-app.h"
#include "mcp/ai-mcp-tools.h"
#include "mcp/ai-html-render.h"

/* Harness layer - commands, skills and agents on disk */
#include "harness/ai-work-session.h"
#include "harness/ai-project.h"
#include "harness/ai-resource.h"
#include "harness/ai-resource-registry.h"
#include "harness/ai-mention.h"
#include "harness/ai-command.h"
#include "harness/ai-completion.h"
#include "harness/ai-loop.h"
#include "harness/ai-loop-runner.h"
#include "keys/ai-action-table.h"
#include "keys/ai-key.h"
#include "keys/ai-keymap.h"
#include "keys/ai-minibuffer.h"
#include "keys/ai-actions.h"

/* Version control - checkpoints, diffs, worktrees, forges */
#include "vcs/ai-checkpoint-store.h"
#include "vcs/ai-diff.h"
#include "vcs/ai-diff-source.h"
#include "vcs/ai-diff-render.h"
#include "vcs/ai-review.h"
#include "vcs/ai-worktrees.h"
#include "vcs/ai-worktree-isolation.h"
#include "vcs/ai-project-file.h"
#include "vcs/ai-forge.h"
#include "vcs/ai-issue-tracker.h"
#include "vcs/ai-jira-tracker.h"
#include "vcs/ai-linear-tracker.h"
#include "vcs/ai-bitbucket-tracker.h"
#include "vcs/ai-repository-set.h"
#include "vcs/ai-dev-servers.h"

/* Benchmarks - measure and compare providers, models and features */
#include "bench/ai-benchmark-enums.h"
#include "bench/ai-benchmark-sample.h"
#include "bench/ai-benchmark-summary.h"
#include "bench/ai-benchmark-target.h"
#include "bench/ai-benchmark-case.h"
#include "bench/ai-benchmark.h"

#include "voice/ai-audio-transport.h"
#include "voice/ai-speech-recognizer.h"
#include "voice/ai-speech-synthesizer.h"
#include "voice/ai-voice-activity.h"
#include "voice/ai-voiceprint.h"
#include "voice/ai-speaker-match.h"
#include "voice/ai-speaker-identifier.h"
#include "voice/ai-speaker-embedder.h"
#include "voice/ai-http-speaker-embedder.h"
#include "voice/ai-onnx-speaker-embedder.h"
#include "voice/ai-voiceprint-store.h"
#include "voice/ai-file-voiceprint-store.h"
#include "voice/ai-address-detector.h"
#include "voice/ai-relevance-judge.h"
#include "voice/ai-voice-room.h"

#include "voice/ai-speech-service.h"
#include "voice/ai-websocket-recognizer.h"
#include "voice/ai-http-recognizer.h"
#include "voice/ai-sherpa-recognizer.h"
#include "voice/ai-sherpa-synthesizer.h"
#include "voice/ai-http-synthesizer.h"
#include "voice/ai-webrtc-voice-activity.h"
#include "voice/ai-voice-responder.h"
#include "voice/ai-conversation-responder.h"
#include "voice/ai-voice-session.h"
#include "voice/ai-realtime-voice.h"
#include "voice/ai-livekit-transport.h"
#include "voice/ai-local-audio-transport.h"
#include "voice/ai-voiceprint-identifier.h"
#undef AI_GLIB_INSIDE
