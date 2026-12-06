#include <cstddef>
#include <cstdint>
#include <sstream>
#include <string>

#include "tools/mcp-servers/editor-control/EditorControlMcpProtocol.h"
#include "tools/mcp-servers/editor-control/EditorControlSession.h"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  if (size > 65536u) {
    return 0;
  }

  std::string input(reinterpret_cast<const char*>(data), size);
  std::istringstream in(input);
  std::ostringstream out;

  donner::editor::mcp::EditorControlSessionOptions options;
  options.allowFilesystemIo = false;
  donner::editor::mcp::EditorControlSession session(options);

  donner::editor::mcp::McpServerConfig config;
  config.profile = donner::editor::mcp::ToolProfile::Agent;
  config.maxMessageBytes = 65536u;
  config.maxJsonDepth = 32;

  donner::editor::mcp::ProcessMcpStream(in, out, session, config);
  return 0;
}
