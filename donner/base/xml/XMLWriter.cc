#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "donner/base/xml/XMLEscape.h"
#include "donner/base/xml/XMLNodeTypeComponent.h"
#include "donner/base/xml/XMLQualifiedName.h"
#include "donner/base/xml/components/AttributesComponent.h"
#include "donner/base/xml/components/TreeComponent.h"
#include "donner/base/xml/components/XMLValueComponent.h"
#include "donner/base/xml/internal/XMLWriterEntity.h"

namespace donner::xml {
namespace {

using donner::components::AttributesComponent;
using donner::components::TreeComponent;

bool IsContinuationByte(char ch) {
  return (static_cast<unsigned char>(ch) & 0xC0) == 0x80;
}

bool DecodeUtf8TwoByte(std::string_view text, std::size_t& pos, std::uint32_t& out) {
  if (pos + 1 >= text.size() || !IsContinuationByte(text[pos + 1])) {
    return false;
  }
  const auto b0 = static_cast<unsigned char>(text[pos]);
  const auto b1 = static_cast<unsigned char>(text[pos + 1]);
  const std::uint32_t cp = ((b0 & 0x1Fu) << 6) | (b1 & 0x3Fu);
  if (cp < 0x80) {
    return false;
  }
  out = cp;
  pos += 2;
  return true;
}

bool DecodeUtf8ThreeByte(std::string_view text, std::size_t& pos, std::uint32_t& out) {
  if (pos + 2 >= text.size() || !IsContinuationByte(text[pos + 1]) ||
      !IsContinuationByte(text[pos + 2])) {
    return false;
  }
  const auto b0 = static_cast<unsigned char>(text[pos]);
  const auto b1 = static_cast<unsigned char>(text[pos + 1]);
  const auto b2 = static_cast<unsigned char>(text[pos + 2]);
  const std::uint32_t cp = ((b0 & 0x0Fu) << 12) | ((b1 & 0x3Fu) << 6) | (b2 & 0x3Fu);
  if (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF)) {
    return false;
  }
  out = cp;
  pos += 3;
  return true;
}

bool DecodeUtf8FourByte(std::string_view text, std::size_t& pos, std::uint32_t& out) {
  if (pos + 3 >= text.size() || !IsContinuationByte(text[pos + 1]) ||
      !IsContinuationByte(text[pos + 2]) || !IsContinuationByte(text[pos + 3])) {
    return false;
  }
  const auto b0 = static_cast<unsigned char>(text[pos]);
  const auto b1 = static_cast<unsigned char>(text[pos + 1]);
  const auto b2 = static_cast<unsigned char>(text[pos + 2]);
  const auto b3 = static_cast<unsigned char>(text[pos + 3]);
  const std::uint32_t cp =
      ((b0 & 0x07u) << 18) | ((b1 & 0x3Fu) << 12) | ((b2 & 0x3Fu) << 6) | (b3 & 0x3Fu);
  if (cp < 0x10000 || cp > 0x10FFFF) {
    return false;
  }
  out = cp;
  pos += 4;
  return true;
}

bool DecodeUtf8Scalar(std::string_view text, std::size_t& pos, std::uint32_t& out) {
  const auto b0 = static_cast<unsigned char>(text[pos]);
  if (b0 < 0x80) {
    out = b0;
    ++pos;
    return true;
  }
  if ((b0 & 0xE0) == 0xC0) {
    return DecodeUtf8TwoByte(text, pos, out);
  }
  if ((b0 & 0xF0) == 0xE0) {
    return DecodeUtf8ThreeByte(text, pos, out);
  }
  if ((b0 & 0xF8) == 0xF0) {
    return DecodeUtf8FourByte(text, pos, out);
  }
  return false;
}

bool IsAsciiNameStart(std::uint32_t cp) {
  return (cp >= 'A' && cp <= 'Z') || cp == '_' || (cp >= 'a' && cp <= 'z');
}

bool IsNameStartChar(std::uint32_t cp) {
  if (IsAsciiNameStart(cp)) {
    return true;
  }
  static constexpr std::array<std::pair<std::uint32_t, std::uint32_t>, 12> kRanges = {{
      {0xC0, 0xD6},
      {0xD8, 0xF6},
      {0xF8, 0x2FF},
      {0x370, 0x37D},
      {0x37F, 0x1FFF},
      {0x200C, 0x200D},
      {0x2070, 0x218F},
      {0x2C00, 0x2FEF},
      {0x3001, 0xD7FF},
      {0xF900, 0xFDCF},
      {0xFDF0, 0xFFFD},
      {0x10000, 0xEFFFF},
  }};
  for (const auto& [lo, hi] : kRanges) {
    if (cp >= lo && cp <= hi) {
      return true;
    }
  }
  return false;
}

bool IsNameChar(std::uint32_t cp) {
  return IsNameStartChar(cp) || cp == '-' || cp == '.' || (cp >= '0' && cp <= '9') || cp == 0xB7 ||
         (cp >= 0x0300 && cp <= 0x036F) || (cp >= 0x203F && cp <= 0x2040);
}

bool HasOnlyValidXmlCharacters(std::string_view text) {
  std::size_t pos = 0;
  while (pos < text.size()) {
    std::uint32_t cp = 0;
    if (!DecodeUtf8Scalar(text, pos, cp) || !IsValidXmlCharacter(cp)) {
      return false;
    }
  }
  return true;
}

bool IsReservedXmlPiTarget(std::string_view target) {
  if (target.size() != 3) {
    return false;
  }
  const auto lower = [](char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : c; };
  return lower(target[0]) == 'x' && lower(target[1]) == 'm' && lower(target[2]) == 'l';
}

std::optional<WriteError> ValidateQualifiedName(const XMLQualifiedNameRef& name,
                                                std::string_view label) {
  std::string_view prefix = name.namespacePrefix;
  std::string_view local = name.name;
  const bool hasExplicitPrefix = !prefix.empty();
  const std::size_t colon = hasExplicitPrefix ? std::string_view::npos : local.find(':');
  if (colon != std::string_view::npos) {
    prefix = local.substr(0, colon);
    local = local.substr(colon + 1);
  }
  if ((hasExplicitPrefix || colon != std::string_view::npos) &&
      !internal::IsValidXmlNCName(prefix)) {
    return WriteError{
        WriteErrorType::InvalidName,
        RcString(std::string("Invalid XML namespace prefix on ") + std::string(label))};
  }
  if (!internal::IsValidXmlNCName(local)) {
    return WriteError{WriteErrorType::InvalidName,
                      RcString(std::string("Invalid XML name on ") + std::string(label))};
  }
  return std::nullopt;
}

void AppendQualifiedName(std::string& out, const XMLQualifiedNameRef& name) {
  if (!name.namespacePrefix.empty()) {
    out.append(name.namespacePrefix);
    out.push_back(':');
  }
  out.append(name.name);
}

std::string_view EntityValue(const Registry& registry, Entity entity) {
  const auto* value = registry.try_get<components::XMLValueComponent>(entity);
  return value != nullptr ? std::string_view(value->value) : std::string_view();
}

XMLNodeType EntityNodeType(const Registry& registry, Entity entity) {
  const auto* kind = registry.try_get<components::XMLNodeTypeComponent>(entity);
  return kind != nullptr ? kind->type() : XMLNodeType::Element;
}

std::optional<WriteError> AppendAttributes(const Registry& registry, Entity entity,
                                           std::string& out) {
  const auto* attrs = registry.try_get<AttributesComponent>(entity);
  if (attrs == nullptr) {
    return std::nullopt;
  }
  for (const XMLQualifiedNameRef& attrName : attrs->attributes()) {
    if (std::optional<WriteError> err = ValidateQualifiedName(attrName, "attribute")) {
      return err;
    }
    const std::optional<RcString> value = attrs->getAttribute(attrName);
    if (!value.has_value()) {
      continue;
    }
    const std::optional<RcString> escaped = EscapeAttributeValue(*value, '"');
    if (!escaped.has_value()) {
      return WriteError{WriteErrorType::InvalidCharacter,
                        RcString("Attribute value contains characters forbidden in XML")};
    }
    out.push_back(' ');
    AppendQualifiedName(out, attrName);
    out.append("=\"");
    out.append(*escaped);
    out.push_back('"');
  }
  return std::nullopt;
}

std::optional<WriteError> AppendTextData(std::string_view value, std::string& out) {
  const std::optional<RcString> escaped = EscapeTextContent(value);
  if (!escaped.has_value()) {
    return WriteError{WriteErrorType::InvalidCharacter,
                      RcString("Text content contains characters forbidden in XML")};
  }
  for (const char ch : std::string_view(*escaped)) {
    if (ch == '\r') {
      out.append("&#13;");
    } else {
      out.push_back(ch);
    }
  }
  return std::nullopt;
}

std::optional<WriteError> WriteCData(std::string_view val, std::string& out) {
  if (!HasOnlyValidXmlCharacters(val)) {
    return WriteError{WriteErrorType::InvalidCharacter,
                      RcString("CDATA contains characters forbidden in XML")};
  }
  if (val.find("]]>") != std::string_view::npos) {  // NOLINT(banned_patterns: xml-scan xml-writer)
    return WriteError{WriteErrorType::InvalidCData, RcString("CDATA contains ']]>'")};
  }
  out.append("<![CDATA[");
  out.append(val);
  out.append("]]>");
  return std::nullopt;
}

std::optional<WriteError> WriteComment(std::string_view val, std::string& out) {
  if (!HasOnlyValidXmlCharacters(val)) {
    return WriteError{WriteErrorType::InvalidCharacter,
                      RcString("Comment contains characters forbidden in XML")};
  }
  if (val.find("--") != std::string_view::npos || (!val.empty() && val.back() == '-')) {
    return WriteError{WriteErrorType::InvalidComment,
                      RcString("Comment contains '--' or ends with '-'")};
  }
  out.append("<!--");
  out.append(val);
  out.append("-->");
  return std::nullopt;
}

std::optional<WriteError> WriteProcessingInstruction(const Registry& registry, Entity entity,
                                                     std::string_view val, std::string& out) {
  const XMLQualifiedName& target = registry.get<TreeComponent>(entity).tagName();
  if (!target.namespacePrefix.empty() ||
      std::string_view(target.name).find(':') != std::string_view::npos) {
    return WriteError{WriteErrorType::InvalidProcessingInstruction,
                      RcString("Processing instruction target must not contain ':'")};
  }
  if (std::optional<WriteError> err = ValidateQualifiedName(target, "processing instruction")) {
    return err;
  }
  if (IsReservedXmlPiTarget(target.name)) {
    return WriteError{WriteErrorType::InvalidProcessingInstruction,
                      RcString("Processing instruction target 'xml' is reserved")};
  }
  if (!HasOnlyValidXmlCharacters(val)) {
    return WriteError{WriteErrorType::InvalidCharacter,
                      RcString("Processing instruction contains forbidden XML characters")};
  }
  if (val.find("?>") != std::string_view::npos) {  // NOLINT(banned_patterns: xml-scan xml-writer)
    return WriteError{WriteErrorType::InvalidProcessingInstruction,
                      RcString("Processing instruction contains '?>'")};
  }
  out.append("<?");
  AppendQualifiedName(out, target);
  if (!val.empty()) {
    out.push_back(' ');
    out.append(val);
  }
  out.append("?>");
  return std::nullopt;
}

std::optional<WriteError> WriteNonElementNode(const Registry& registry, Entity entity,
                                              XMLNodeType type, std::string& out) {
  const std::string_view val = EntityValue(registry, entity);
  switch (type) {
    case XMLNodeType::Data: return AppendTextData(val, out);
    case XMLNodeType::CData: return WriteCData(val, out);
    case XMLNodeType::Comment: return WriteComment(val, out);
    case XMLNodeType::DocType:
      if (!HasOnlyValidXmlCharacters(val)) {
        return WriteError{WriteErrorType::InvalidCharacter,
                          RcString("DOCTYPE contains characters forbidden in XML")};
      }
      out.append("<!DOCTYPE ");
      out.append(val);
      out.push_back('>');
      return std::nullopt;
    case XMLNodeType::ProcessingInstruction:
      return WriteProcessingInstruction(registry, entity, val, out);
    case XMLNodeType::XMLDeclaration:
      out.append("<?xml");
      if (std::optional<WriteError> err = AppendAttributes(registry, entity, out)) {
        return err;
      }
      out.append("?>");
      return std::nullopt;
    case XMLNodeType::Document:
    case XMLNodeType::Element: break;
  }
  return std::nullopt;
}

constexpr std::size_t kMaxXmlWriteDepth = 512;

bool IsWritableChild(const Registry& registry, Entity child,
                     const internal::XmlEntityWriteOptions& options) {
  const bool isXmlNode = registry.all_of<components::XMLNodeTypeComponent>(child);
  const bool isExtraElement =
      options.isElementEntity != nullptr && options.isElementEntity(registry, child);
  if (!isXmlNode && !isExtraElement) {
    return false;
  }
  return options.skipEntity == nullptr || !options.skipEntity(registry, child);
}

bool HasWritableChild(const Registry& registry, const TreeComponent& tree,
                      const internal::XmlEntityWriteOptions& options) {
  for (Entity child = tree.firstChild(); child != entt::null;
       child = registry.get<TreeComponent>(child).nextSibling()) {
    if (IsWritableChild(registry, child, options)) {
      return true;
    }
  }
  return false;
}

std::optional<WriteError> WriteEntityRecursive(const Registry& registry, Entity entity,
                                               const internal::XmlEntityWriteOptions& options,
                                               bool isRoot, std::size_t depth, std::string& out);

std::optional<WriteError> WriteChildren(const Registry& registry, const TreeComponent& tree,
                                        const internal::XmlEntityWriteOptions& options,
                                        std::size_t depth, std::string& out) {
  for (Entity child = tree.firstChild(); child != entt::null;
       child = registry.get<TreeComponent>(child).nextSibling()) {
    if (!IsWritableChild(registry, child, options)) {
      continue;
    }
    if (std::optional<WriteError> err =
            WriteEntityRecursive(registry, child, options, false, depth + 1, out)) {
      return err;
    }
  }
  return std::nullopt;
}

std::optional<WriteError> WriteElementEntity(const Registry& registry, Entity entity,
                                             const internal::XmlEntityWriteOptions& options,
                                             bool isRoot, std::size_t depth, std::string& out) {
  const TreeComponent& tree = registry.get<TreeComponent>(entity);
  const XMLQualifiedName& tag = tree.tagName();
  if (std::optional<WriteError> err = ValidateQualifiedName(tag, "element")) {
    return err;
  }
  out.push_back('<');
  AppendQualifiedName(out, tag);
  if (isRoot && options.addSvgXmlnsIfMissing && tag.namespacePrefix.empty() && tag.name == "svg") {
    const auto* attrs = registry.try_get<AttributesComponent>(entity);
    if (attrs == nullptr || !attrs->hasAttribute(XMLQualifiedNameRef("xmlns"))) {
      out.append(R"( xmlns="http://www.w3.org/2000/svg")");
    }
  }
  if (std::optional<WriteError> err = AppendAttributes(registry, entity, out)) {
    return err;
  }

  if (!HasWritableChild(registry, tree, options)) {
    out.append("/>");
    return std::nullopt;
  }
  out.push_back('>');
  if (std::optional<WriteError> err = WriteChildren(registry, tree, options, depth, out)) {
    return err;
  }
  out.append("</");
  AppendQualifiedName(out, tag);
  out.push_back('>');
  return std::nullopt;
}

std::optional<WriteError> WriteEntityRecursive(const Registry& registry, Entity entity,
                                               const internal::XmlEntityWriteOptions& options,
                                               bool isRoot, std::size_t depth, std::string& out) {
  if (depth > kMaxXmlWriteDepth) {
    return WriteError{WriteErrorType::NestingLimitExceeded,
                      RcString("XML nesting depth exceeds writer limit")};
  }
  const XMLNodeType type = EntityNodeType(registry, entity);
  if (type == XMLNodeType::Document) {
    return WriteChildren(registry, registry.get<TreeComponent>(entity), options, depth, out);
  }
  if (type == XMLNodeType::Element) {
    return WriteElementEntity(registry, entity, options, isRoot, depth, out);
  }
  return WriteNonElementNode(registry, entity, type, out);
}

}  // namespace

namespace internal {

bool IsValidXmlNCName(std::string_view name) {
  if (name.empty()) {
    return false;
  }
  std::size_t pos = 0;
  std::uint32_t cp = 0;
  if (!DecodeUtf8Scalar(name, pos, cp) || !IsNameStartChar(cp)) {
    return false;
  }
  while (pos < name.size()) {
    if (!DecodeUtf8Scalar(name, pos, cp) || !IsNameChar(cp)) {
      return false;
    }
  }
  return true;
}

Expected<std::string, WriteError> WriteXmlEntity(EntityHandle root, XmlEntityWriteOptions options) {
  if (!root.registry() || !root.valid()) {
    return Unexpected(
        WriteError{WriteErrorType::InvalidName, RcString("Cannot serialize an invalid entity")});
  }
  std::string out;
  if (std::optional<WriteError> err =
          WriteEntityRecursive(*root.registry(), root.entity(), options, true, 0, out)) {
    return Unexpected(std::move(*err));
  }
  return out;
}

}  // namespace internal

}  // namespace donner::xml
