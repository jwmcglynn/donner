# Donner Editor MCP Server

Headless native SVG2/CSS3 editor MCP server driving the real Donner document, CSS cascade, Pathfinder boolean engine, SMIL animation/skeletal IK authoring stack, and renderer over stdio—no browser automation, no screenshots for clicking, and no Python wrapper required.

## Quick Start

```bash
bazel build -c opt //tools/mcp-servers/editor-control:editor_control_mcp_server
bazel-bin/tools/mcp-servers/editor-control/editor_control_mcp_server --profile=agent
```

The server auto-detects both **newline-delimited JSON** (MCP stdio specification) and **`Content-Length`** headers, enforces a 4 MiB message ceiling and JSON nesting depth limit of 64, and negotiates MCP protocol versions `2024-11-05`, `2025-03-26`, and `2025-06-18`.

## Tool Profiles

- **`--profile=agent` (default)**: 5 compact tools (`document`, `inspect`, `mutate`, `animate`, `render`) designed for low schema-token overhead.
- **`--profile=full`**: all 5 agent tools plus the 21 granular editor-QA and `.rnr` replay tools.

See [`skills/donner-editor/SKILL.md`](../../../skills/donner-editor/SKILL.md) for the complete agent workflow guide.

## Verification & Benchmarks

```bash
bazel test //tools/mcp-servers/editor-control:editor_control_session_tests
bazel build --config=asan-fuzzer --config=text-full //tools/mcp-servers/editor-control:editor_control_mcp_fuzzer
bazel test //tools/mcp-servers/editor-control/benchmark:benchmark_tests
```

Run the Forma-style benchmark suite against an optimized build:

```bash
bazel build -c opt //tools/mcp-servers/editor-control:editor_control_mcp_server
python3 tools/mcp-servers/editor-control/benchmark/run_benchmark.py \
  --server bazel-bin/tools/mcp-servers/editor-control/editor_control_mcp_server \
  --runs 20
```
