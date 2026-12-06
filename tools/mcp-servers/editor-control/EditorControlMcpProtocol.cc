#include "tools/mcp-servers/editor-control/EditorControlMcpProtocol.h"

#include <cstddef>
#include <limits>
#include <string>
#include <string_view>

#include "donner/base/StringUtils.h"

namespace donner::editor::mcp {
namespace {

using nlohmann::json;

bool ParseContentLength(std::string_view value, std::size_t maxBytes, std::size_t* out) {
  std::size_t result = 0;
  bool sawDigit = false;
  for (const char c : value) {
    if (StringUtils::IsAsciiWhitespace(c)) {
      continue;
    }
    if (c < '0' || c > '9') {
      return false;
    }
    sawDigit = true;
    const std::size_t digit = static_cast<std::size_t>(c - '0');
    if (result > (std::numeric_limits<std::size_t>::max() - digit) / 10u) {
      return false;
    }
    result = result * 10u + digit;
    if (result > maxBytes) {
      return false;
    }
  }
  if (!sawDigit || result == 0u) {
    return false;
  }
  *out = result;
  return true;
}

bool ReadStringMember(const json& object, std::string_view key, std::string* out) {
  if (!object.is_object()) {
    return false;
  }
  const auto it = object.find(std::string(key));
  if (it == object.end() || !it->is_string()) {
    return false;
  }
  *out = it->get<std::string>();
  return true;
}

const json* FindObjectMember(const json& object, std::string_view key) {
  if (!object.is_object()) {
    return nullptr;
  }
  const auto it = object.find(std::string(key));
  if (it == object.end() || !it->is_object()) {
    return nullptr;
  }
  return &*it;
}

const json* FindMember(const json& object, std::string_view key) {
  if (!object.is_object()) {
    return nullptr;
  }
  const auto it = object.find(std::string(key));
  return it == object.end() ? nullptr : &*it;
}

std::optional<json> ParseBoundedJson(std::string_view body, int maxJsonDepth) {
  bool depthExceeded = false;
  json::parser_callback_t callback = [maxJsonDepth, &depthExceeded](int depth, json::parse_event_t,
                                                                    json&) {
    if (depth > maxJsonDepth) {
      depthExceeded = true;
      return false;
    }
    return true;
  };
  json parsed = json::parse(body.begin(), body.end(), callback, false);
  if (depthExceeded || parsed.is_discarded()) {
    return std::nullopt;
  }
  return parsed;
}

bool ReadLineBounded(std::istream& in, std::size_t maxBytes, std::string* lineOut) {
  lineOut->clear();
  char ch = '\0';
  bool readAny = false;
  while (in.get(ch)) {
    readAny = true;
    if (ch == '\n') {
      break;
    }
    if (lineOut->size() >= maxBytes) {
      return false;
    }
    lineOut->push_back(ch);
  }
  if (!readAny) {
    return false;
  }
  if (!lineOut->empty() && lineOut->back() == '\r') {
    lineOut->pop_back();
  }
  return true;
}

std::optional<std::pair<json, FramingMode>> ReadContentLengthMessage(std::istream& in,
                                                                     const std::string& firstLine,
                                                                     std::size_t maxMessageBytes,
                                                                     int maxJsonDepth) {
  std::size_t contentLength = 0;
  auto processHeader = [&](const std::string& headerLine) -> bool {
    const std::size_t colon = headerLine.find(':');
    if (colon == std::string::npos) {
      return true;
    }
    const std::string key = StringUtils::ToLowerAscii(headerLine.substr(0, colon));
    if (key != "content-length") {
      return true;
    }
    return ParseContentLength(std::string_view(headerLine).substr(colon + 1), maxMessageBytes,
                              &contentLength);
  };

  if (!processHeader(firstLine)) {
    return std::nullopt;
  }
  std::string line;
  while (ReadLineBounded(in, 8192u, &line)) {
    if (line.empty()) {
      break;
    }
    if (!processHeader(line)) {
      return std::nullopt;
    }
  }
  if (contentLength == 0u || contentLength > maxMessageBytes) {
    return std::nullopt;
  }
  std::string body(contentLength, '\0');
  in.read(body.data(), static_cast<std::streamsize>(contentLength));
  if (static_cast<std::size_t>(in.gcount()) != contentLength) {
    return std::nullopt;
  }
  auto parsed = ParseBoundedJson(body, maxJsonDepth);
  if (!parsed) {
    return std::nullopt;
  }
  return std::make_pair(std::move(*parsed), FramingMode::ContentLength);
}

json ErrorResponse(const json& id, int code, const std::string& message) {
  return json{
      {"jsonrpc", "2.0"},
      {"id", id},
      {"error", {{"code", code}, {"message", message}}},
  };
}

json ToolResultToMcp(const ToolCallResult& result) {
  json content = json::array();
  content.push_back(json{
      {"type", "text"},
      {"text", result.body.dump()},
  });

  for (const EncodedImage& image : result.images) {
    content.push_back(json{
        {"type", "image"},
        {"data", image.dataBase64},
        {"mimeType", image.mimeType},
    });
  }

  json response{{"content", std::move(content)}};
  if (result.isError) {
    response["isError"] = true;
  }
  return response;
}

std::string NegotiateProtocolVersion(const json& request) {
  std::string requested;
  if (const json* params = FindObjectMember(request, "params")) {
    (void)ReadStringMember(*params, "protocolVersion", &requested);
  }
  if (requested == "2024-11-05" || requested == "2025-03-26" || requested == "2025-06-18") {
    return requested;
  }
  return "2025-03-26";
}

json HandleInitialize(const json& id, const json& request) {
  return json{
      {"jsonrpc", "2.0"},
      {"id", id},
      {"result",
       {
           {"protocolVersion", NegotiateProtocolVersion(request)},
           {"capabilities", {{"tools", json::object()}}},
           {"serverInfo", {{"name", "donner-editor"}, {"version", "0.9.0"}}},
           {"instructions",
            "Headless native SVG2/CSS3 editor: patch source with revision guards, query and "
            "mutate the live DOM (including Pathfinder booleans), author SMIL keyframes and "
            "portable skeletal IK rigs, and render frames with pixelmatch tile-attributed diffs."},
       }},
  };
}

json HandleToolCallRequest(EditorControlSession& session, const json& id, const json& request) {
  const json* params = FindObjectMember(request, "params");
  if (params == nullptr) {
    return ErrorResponse(id, -32602, "tools/call params must be an object");
  }
  std::string name;
  if (!ReadStringMember(*params, "name", &name)) {
    return ErrorResponse(id, -32602, "tools/call params.name must be a string");
  }
  json emptyArguments = json::object();
  const json* arguments = &emptyArguments;
  if (const json* argumentsMember = FindMember(*params, "arguments")) {
    if (!argumentsMember->is_object()) {
      return ErrorResponse(id, -32602, "tools/call params.arguments must be an object");
    }
    arguments = argumentsMember;
  }
  return json{
      {"jsonrpc", "2.0"},
      {"id", id},
      {"result", ToolResultToMcp(session.handleToolCall(name, *arguments))},
  };
}

template <typename GetSession>
json HandleMcpRequestImpl(GetSession&& getSession, const json& request, ToolProfile profile) {
  json id = nullptr;
  if (const json* requestId = FindMember(request, "id")) {
    id = *requestId;
  }

  std::string method;
  if (!ReadStringMember(request, "method", &method)) {
    return ErrorResponse(id, -32600, "request must contain a string method");
  }
  if (method == "initialize") {
    return HandleInitialize(id, request);
  }
  if (method == "ping") {
    return json{{"jsonrpc", "2.0"}, {"id", id}, {"result", json::object()}};
  }
  if (method == "tools/list") {
    return json{
        {"jsonrpc", "2.0"},
        {"id", id},
        {"result", {{"tools", EditorControlSession::toolList(profile)}}},
    };
  }
  if (method == "tools/call") {
    return HandleToolCallRequest(getSession(), id, request);
  }
  return ErrorResponse(id, -32601, "method not found: " + method);
}

template <typename SessionArg>
void ProcessMcpStreamImpl(std::istream& in, std::ostream& out, SessionArg& session,
                          const McpServerConfig& config) {
  while (true) {
    auto message = ReadMcpMessage(in, config.maxMessageBytes, config.maxJsonDepth);
    if (!message.has_value()) {
      break;
    }
    const json& request = message->first;
    const FramingMode framing = message->second;
    const bool hasId = request.is_object() && request.contains("id");
    std::string method;
    (void)ReadStringMember(request, "method", &method);
    if (method.rfind("notifications/", 0) == 0 || !hasId) {
      continue;
    }
    WriteMcpMessage(out, HandleMcpRequest(session, request, config.profile), framing);
  }
}

}  // namespace

std::optional<std::pair<json, FramingMode>> ReadMcpMessage(std::istream& in,
                                                           std::size_t maxMessageBytes,
                                                           int maxJsonDepth) {
  std::string line;
  while (ReadLineBounded(in, maxMessageBytes, &line)) {
    std::size_t firstNonWs = 0;
    while (firstNonWs < line.size() && StringUtils::IsAsciiWhitespace(line[firstNonWs])) {
      ++firstNonWs;
    }
    if (firstNonWs == line.size()) {
      continue;
    }
    if (line[firstNonWs] == '{') {
      auto parsed = ParseBoundedJson(std::string_view(line).substr(firstNonWs), maxJsonDepth);
      if (!parsed) {
        return std::nullopt;
      }
      return std::make_pair(std::move(*parsed), FramingMode::JsonLines);
    }
    return ReadContentLengthMessage(in, line, maxMessageBytes, maxJsonDepth);
  }
  return std::nullopt;
}

void WriteMcpMessage(std::ostream& out, const json& message, FramingMode framing) {
  const std::string body = message.dump();
  if (framing == FramingMode::JsonLines) {
    out << body << '\n';
  } else {
    out << "Content-Length: " << body.size() << "\r\n\r\n" << body;
  }
  out.flush();
}

json HandleMcpRequest(EditorControlSession& session, const json& request, ToolProfile profile) {
  return HandleMcpRequestImpl([&session]() -> EditorControlSession& { return session; }, request,
                              profile);
}

json HandleMcpRequest(std::optional<EditorControlSession>& session, const json& request,
                      ToolProfile profile) {
  return HandleMcpRequestImpl(
      [&session]() -> EditorControlSession& {
        if (!session.has_value()) {
          session.emplace();
        }
        return *session;
      },
      request, profile);
}

void ProcessMcpStream(std::istream& in, std::ostream& out, EditorControlSession& session,
                      const McpServerConfig& config) {
  ProcessMcpStreamImpl(in, out, session, config);
}

void ProcessMcpStream(std::istream& in, std::ostream& out,
                      std::optional<EditorControlSession>& session, const McpServerConfig& config) {
  ProcessMcpStreamImpl(in, out, session, config);
}

}  // namespace donner::editor::mcp
