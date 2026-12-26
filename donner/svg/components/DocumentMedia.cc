#include "donner/svg/components/DocumentMedia.h"

#include <utility>
#include <vector>

#include "donner/base/xml/XMLParser.h"
#include "donner/svg/components/SVGDocumentContext.h"

namespace donner::svg::components {
namespace {

/// Maximum pseudo-attributes admitted in a single `<?xml-stylesheet?>` PI. W3C defines 6
/// standard pseudo-attributes; bounding the count prevents quadratic duplicate checks on
/// untrusted inputs.
constexpr std::size_t kMaxXmlStylesheetPseudoAttrs = 64;

struct RawXmlStylesheetAttrs {
  std::optional<RcString> href;
  std::optional<RcString> type;
  std::optional<RcString> media;
  std::optional<RcString> alternate;
};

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
  const std::optional<std::vector<xml::XMLParser::XMLPseudoAttribute>> parsed =
      xml::XMLParser::ParsePseudoAttributes(data, kMaxXmlStylesheetPseudoAttrs);
  if (!parsed) {
    return std::nullopt;
  }

  RawXmlStylesheetAttrs attrs;
  for (const xml::XMLParser::XMLPseudoAttribute& entry : *parsed) {
    if (entry.name == "href") {
      attrs.href = entry.value;
    } else if (entry.name == "type") {
      attrs.type = entry.value;
    } else if (entry.name == "media") {
      attrs.media = entry.value;
    } else if (entry.name == "alternate") {
      attrs.alternate = entry.value;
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
