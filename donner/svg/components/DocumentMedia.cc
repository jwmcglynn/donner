#include "donner/svg/components/DocumentMedia.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "donner/svg/components/SVGDocumentContext.h"

namespace donner::svg::components {
namespace {

bool IsXmlWhitespace(char ch) {
  return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n';
}

bool IsXmlPseudoAttrNameChar(char ch, bool first) {
  if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || ch == '_' || ch == ':') {
    return true;
  }
  return !first && ((ch >= '0' && ch <= '9') || ch == '-' || ch == '.');
}

void AppendUtf8CodePoint(std::string& out, std::uint32_t cp) {
  if (cp <= 0x7F) {
    out.push_back(static_cast<char>(cp));
  } else if (cp <= 0x7FF) {
    out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp <= 0xFFFF) {
    out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp <= 0x10FFFF) {
    out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  }
}

bool DecodeNamedXmlEntity(std::string_view entity, std::string& out) {
  static constexpr std::array<std::pair<std::string_view, char>, 5> kNamed = {{
      {"amp", '&'},
      {"lt", '<'},
      {"gt", '>'},
      {"quot", '"'},
      {"apos", '\''},
  }};
  for (const auto& [name, ch] : kNamed) {
    if (entity == name) {
      out.push_back(ch);
      return true;
    }
  }
  return false;
}

std::optional<std::uint32_t> ParseXmlDigit(char c, bool hex) {
  if (c >= '0' && c <= '9') {
    return static_cast<std::uint32_t>(c - '0');
  }
  if (hex && c >= 'a' && c <= 'f') {
    return static_cast<std::uint32_t>(10 + (c - 'a'));
  }
  if (hex && c >= 'A' && c <= 'F') {
    return static_cast<std::uint32_t>(10 + (c - 'A'));
  }
  return std::nullopt;
}

bool IsValidXmlCodePoint(std::uint32_t value) {
  return value == 0x9 || value == 0xA || value == 0xD || (value >= 0x20 && value <= 0xD7FF) ||
         (value >= 0xE000 && value <= 0xFFFD) || (value >= 0x10000 && value <= 0x10FFFF);
}

bool DecodeNumericXmlEntity(std::string_view digits, bool hex, std::string& out) {
  if (digits.empty()) {
    return false;
  }
  std::uint32_t value = 0;
  for (char c : digits) {
    const std::optional<std::uint32_t> digit = ParseXmlDigit(c, hex);
    if (!digit) {
      return false;
    }
    value = value * (hex ? 16u : 10u) + *digit;
    if (value > 0x10FFFFu) {
      return false;
    }
  }
  if (!IsValidXmlCodePoint(value)) {
    return false;
  }
  AppendUtf8CodePoint(out, value);
  return true;
}

bool DecodeXmlPseudoAttrEntity(std::string_view entity, std::string& out) {
  if (DecodeNamedXmlEntity(entity, out)) {
    return true;
  }
  if (entity.size() < 2 || entity[0] != '#') {
    return false;
  }
  const bool hex = entity[1] == 'x' || entity[1] == 'X';
  return DecodeNumericXmlEntity(entity.substr(hex ? 2 : 1), hex, out);
}

struct RawXmlStylesheetAttrs {
  std::vector<std::string_view> seenNames;
  std::optional<RcString> href;
  std::optional<RcString> type;
  std::optional<RcString> media;
  std::optional<RcString> alternate;
};

void SkipXmlWhitespace(std::string_view data, std::size_t& pos) {
  while (pos < data.size() && IsXmlWhitespace(data[pos])) {
    ++pos;
  }
}

std::optional<std::string_view> ParseXmlPseudoAttrName(std::string_view data, std::size_t& pos) {
  if (pos >= data.size() || !IsXmlPseudoAttrNameChar(data[pos], /*first=*/true)) {
    return std::nullopt;
  }
  const std::size_t start = pos++;
  while (pos < data.size() && IsXmlPseudoAttrNameChar(data[pos], /*first=*/false)) {
    ++pos;
  }
  return data.substr(start, pos - start);
}

bool ParseXmlEntityReference(std::string_view data, std::size_t& pos, std::string& out) {
  const std::size_t refStart = pos;
  while (pos < data.size() && data[pos] != ';') {
    ++pos;
  }
  if (pos >= data.size()) {
    return false;
  }
  const std::string_view entity = data.substr(refStart, pos - refStart);
  ++pos;  // consume ';'
  return DecodeXmlPseudoAttrEntity(entity, out);
}

std::optional<RcString> ParseXmlPseudoAttrValue(std::string_view data, std::size_t& pos) {
  if (pos >= data.size() || (data[pos] != '"' && data[pos] != '\'')) {
    return std::nullopt;
  }
  const char quote = data[pos++];
  std::string value;
  while (pos < data.size()) {
    const char c = data[pos++];
    if (c == quote) {
      return RcString(value);
    }
    if (c == '<') {
      return std::nullopt;
    }
    if (c == '&') {
      if (!ParseXmlEntityReference(data, pos, value)) {
        return std::nullopt;
      }
    } else {
      value.push_back(c);
    }
  }
  return std::nullopt;
}

/// Maximum pseudo-attributes admitted in a single `<?xml-stylesheet?>` PI. W3C defines 6
/// standard pseudo-attributes; bounding the count prevents quadratic duplicate checks on
/// untrusted inputs.
constexpr std::size_t kMaxXmlStylesheetPseudoAttrs = 64;

bool RecordXmlStylesheetAttr(RawXmlStylesheetAttrs& attrs, std::string_view name, RcString value) {
  if (attrs.seenNames.size() >= kMaxXmlStylesheetPseudoAttrs) {
    return false;
  }
  if (std::find(attrs.seenNames.begin(), attrs.seenNames.end(), name) != attrs.seenNames.end()) {
    return false;
  }
  attrs.seenNames.push_back(name);
  if (name == "href") {
    attrs.href = std::move(value);
  } else if (name == "type") {
    attrs.type = std::move(value);
  } else if (name == "media") {
    attrs.media = std::move(value);
  } else if (name == "alternate") {
    attrs.alternate = std::move(value);
  }
  return true;
}

std::optional<ExternalStylesheetSpec> ValidateXmlStylesheetAttrs(
    const RawXmlStylesheetAttrs& attrs) {
  if (!attrs.href || attrs.href->empty()) {
    return std::nullopt;
  }
  if (attrs.alternate && *attrs.alternate != "no") {
    return std::nullopt;
  }
  if (attrs.type && !attrs.type->empty() && !attrs.type->equalsIgnoreCase("text/css")) {
    return std::nullopt;
  }
  return ExternalStylesheetSpec{
      .href = *attrs.href,
      .type = attrs.type.value_or(RcString()),
      .media = attrs.media.value_or(RcString()),
  };
}

}  // namespace

std::optional<ExternalStylesheetSpec> ParseXmlStylesheetPseudoAttributes(std::string_view data) {
  RawXmlStylesheetAttrs attrs;
  std::size_t pos = 0;
  SkipXmlWhitespace(data, pos);
  while (pos < data.size()) {
    const std::optional<std::string_view> name = ParseXmlPseudoAttrName(data, pos);
    if (!name) {
      return std::nullopt;
    }
    SkipXmlWhitespace(data, pos);
    if (pos >= data.size() || data[pos] != '=') {
      return std::nullopt;
    }
    ++pos;
    SkipXmlWhitespace(data, pos);
    std::optional<RcString> value = ParseXmlPseudoAttrValue(data, pos);
    if (!value || !RecordXmlStylesheetAttr(attrs, *name, std::move(*value))) {
      return std::nullopt;
    }
    const std::size_t afterValue = pos;
    SkipXmlWhitespace(data, pos);
    if (pos < data.size() && pos == afterValue) {
      return std::nullopt;
    }
  }
  return ValidateXmlStylesheetAttrs(attrs);
}

void AttachExternalStylesheet(EntityHandle handle, const ExternalStylesheetSpec& spec,
                              FileOffset sourceOffset) {
  css::ImportRule importRule;
  importRule.url = spec.href;
  importRule.sourceOffset = sourceOffset;
  std::vector<css::ImportRule> imports;
  imports.push_back(std::move(importRule));
  css::Stylesheet::SecurityStats stats;
  stats.hasImportRule = true;

  auto& component = handle.emplace_or_replace<StylesheetComponent>();
  component.isDocumentLinkedStylesheet = true;
  component.type = spec.type;
  component.applyMediaEnvironment(DocumentMediaEnvironment(*handle.registry()));
  if (!spec.media.empty()) {
    std::ignore = component.setMedia(spec.media);
  }
  component.stylesheet = css::Stylesheet({}, {}, std::move(imports), stats);
}

css::MediaEnvironment DocumentMediaEnvironment(const Registry& registry) {
  css::MediaEnvironment result;
  if (const auto* context = registry.ctx().find<SVGDocumentContext>()) {
    result.settings = context->mediaSettings;
    if (context->mediaViewport) {
      result.viewportSize = *context->mediaViewport;
    } else if (context->canvasSize) {
      result.viewportSize = Vector2d(context->canvasSize->x, context->canvasSize->y);
    }
  }
  return result;
}

bool UpdateStylesheetMedia(Registry& registry) {
  const css::MediaEnvironment environment = DocumentMediaEnvironment(registry);
  bool changed = false;
  for (auto view = registry.view<StylesheetComponent>(); const Entity entity : view) {
    changed |= view.get<StylesheetComponent>(entity).applyMediaEnvironment(environment);
  }
  return changed;
}

StylesheetComponent& GetOrCreateStylesheet(EntityHandle handle) {
  if (auto* existing = handle.try_get<StylesheetComponent>()) {
    return *existing;
  }
  auto& created = handle.emplace<StylesheetComponent>();
  created.applyMediaEnvironment(DocumentMediaEnvironment(*handle.registry()));
  return created;
}

}  // namespace donner::svg::components
