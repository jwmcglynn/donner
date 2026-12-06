#pragma once
/// @file
/// Framed JSON-RPC 2.0 / MCP stdio transport for the Donner headless editor server.
/// Supports both newline-delimited JSON (MCP stdio spec) and `Content-Length` headers,
/// with strict message-byte and JSON-nesting depth limits.

#include <cstddef>
#include <cstdint>
#include <istream>
#include <optional>
#include <ostream>
#include <utility>

#include "nlohmann/json.hpp"
#include "tools/mcp-servers/editor-control/EditorControlSession.h"

namespace donner::editor::mcp {

/// Wire framing detected on an incoming MCP message and mirrored on its response.
enum class FramingMode : std::uint8_t {
  JsonLines,
  ContentLength,
};

/// Server transport and tool-profile configuration.
struct McpServerConfig {
  ToolProfile profile = ToolProfile::Agent;
  std::size_t maxMessageBytes = 4 * 1024 * 1024;
  int maxJsonDepth = 64;
};

/// Read and parse one framed JSON-RPC message from @p in, enforcing @p maxMessageBytes and
/// @p maxJsonDepth. Returns `std::nullopt` on EOF or malformed/oversized input.
std::optional<std::pair<nlohmann::json, FramingMode>> ReadMcpMessage(std::istream& in,
                                                                     std::size_t maxMessageBytes,
                                                                     int maxJsonDepth);

/// Write one JSON-RPC message to @p out using @p framing.
void WriteMcpMessage(std::ostream& out, const nlohmann::json& message, FramingMode framing);

/// Dispatch a single parsed JSON-RPC request against @p session.
nlohmann::json HandleMcpRequest(EditorControlSession& session, const nlohmann::json& request,
                                ToolProfile profile);

/// Dispatch a single parsed JSON-RPC request, constructing @p session lazily only for
/// `tools/call` requests.
nlohmann::json HandleMcpRequest(std::optional<EditorControlSession>& session,
                                const nlohmann::json& request, ToolProfile profile);

/// Process framed JSON-RPC requests from @p in and write responses to @p out until EOF.
void ProcessMcpStream(std::istream& in, std::ostream& out, EditorControlSession& session,
                      const McpServerConfig& config = {});

/// Process framed JSON-RPC requests from @p in and write responses to @p out until EOF,
/// constructing @p session lazily only when a `tools/call` request arrives.
void ProcessMcpStream(std::istream& in, std::ostream& out,
                      std::optional<EditorControlSession>& session,
                      const McpServerConfig& config = {});

}  // namespace donner::editor::mcp
