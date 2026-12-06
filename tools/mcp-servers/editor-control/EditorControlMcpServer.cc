#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>

#include "donner/svg/text/TextTier.h"
#include "tools/mcp-servers/editor-control/EditorControlMcpProtocol.h"
#include "tools/mcp-servers/editor-control/EditorControlSession.h"

namespace {

bool ParseCliArgs(int argc, char** argv, donner::editor::mcp::McpServerConfig* config,
                  bool* showHelp) {
  for (int i = 1; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg == "--help" || arg == "-h") {
      *showHelp = true;
      return true;
    }
    if (arg == "--profile=agent") {
      config->profile = donner::editor::mcp::ToolProfile::Agent;
    } else if (arg == "--profile=full") {
      config->profile = donner::editor::mcp::ToolProfile::Full;
    } else if (arg == "--profile" && i + 1 < argc) {
      const std::string_view val(argv[++i]);
      if (val == "agent") {
        config->profile = donner::editor::mcp::ToolProfile::Agent;
      } else if (val == "full") {
        config->profile = donner::editor::mcp::ToolProfile::Full;
      } else {
        std::cerr << "Unknown profile: " << val << " (expected 'agent' or 'full')\n";
        return false;
      }
    } else {
      std::cerr << "Unknown argument: " << arg << "\n";
      return false;
    }
  }
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  donner::editor::mcp::McpServerConfig config;
  bool showHelp = false;
  if (!ParseCliArgs(argc, argv, &config, &showHelp)) {
    return 2;
  }
  if (showHelp) {
    std::cout << "Usage: editor_control_mcp_server [--profile=agent|full]\n"
              << "  --profile=agent  Compact 5-tool agent schema (default)\n"
              << "  --profile=full   Full 25-tool schema including QA/RNR replay tools\n";
    return 0;
  }

  if (const char* bwd = std::getenv("BUILD_WORKING_DIRECTORY")) {
    std::filesystem::current_path(bwd);
  }

  std::string resourceError;
  if (!donner::svg::PrepareTextResources(&resourceError)) {
    std::cerr << "Packaged resources unavailable: " << resourceError << "\n";
    return 1;
  }

  std::optional<donner::editor::mcp::EditorControlSession> session;
  donner::editor::mcp::ProcessMcpStream(std::cin, std::cout, session, config);
  return 0;
}
