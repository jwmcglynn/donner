#include "donner/svg/SVGStyleElement.h"

#include "donner/svg/SVGDocument.h"
#include "donner/svg/components/DocumentMedia.h"
#include "donner/svg/components/ParsedPayloadResourceBudget.h"
#include "donner/svg/components/StylesheetComponent.h"
#include "donner/svg/components/style/SelectorContent.h"
#include "donner/svg/renderer/RenderingContext.h"

namespace donner::svg {

namespace {

bool PreflightStylesheetBudget(components::ParsedPayloadResourceBudget& budget, Entity entity,
                               std::size_t sourceBytes,
                               std::optional<std::size_t> projectedSourceBytes) {
  const std::optional<std::size_t> preflightBytes =
      projectedSourceBytes.has_value()
          ? components::ParsedPayloadResourceBudget::estimateStylesheetPreflightBytes(
                sourceBytes, *projectedSourceBytes)
          : std::nullopt;
  if (!preflightBytes.has_value() ||
      !budget.canReserve(entity, *preflightBytes,
                         components::ParsedPayloadResourceBudget::Category::Stylesheet)) {
    budget.recordRejection();
    return false;
  }
  return true;
}

bool ReserveStylesheetBudget(components::ParsedPayloadResourceBudget& budget, Entity entity,
                             std::optional<std::size_t> projectedSourceBytes,
                             const components::StylesheetComponent& projected) {
  const auto& stats = projected.stylesheet.securityStats();
  const std::optional<std::size_t> retainedBytes =
      projectedSourceBytes.has_value()
          ? components::ParsedPayloadResourceBudget::estimateStylesheetBytes(
                *projectedSourceBytes, stats.componentValues, stats.declarations, stats.rules,
                projected.selectorCacheBytes())
          : std::nullopt;
  if (!retainedBytes.has_value()) {
    budget.recordRejection();
    return false;
  }
  return budget.reserve(entity, *retainedBytes,
                        components::ParsedPayloadResourceBudget::Category::Stylesheet);
}

}  // namespace

SVGStyleElement SVGStyleElement::CreateOn(EntityHandle handle) {
  CreateEntityOn(handle, Tag, Type);
  return SVGStyleElement(handle);
}

RcString SVGStyleElement::stylesheetType() const {
  [[maybe_unused]] DocumentReadAccess access = handle_.readAccess();
  const auto* stylesheetComponent = handle_.try_get<components::StylesheetComponent>();
  return stylesheetComponent != nullptr ? stylesheetComponent->type : RcString();
}

void SVGStyleElement::setType(const RcStringOrRef& type) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  auto& stylesheetComponent = components::GetOrCreateStylesheet(unsafeEntityHandle());
  stylesheetComponent.type = RcString(type);
  components::RenderingContext(*handle_.registry()).invalidateRenderTree();
}

void SVGStyleElement::setContents(std::string_view style) {
  DocumentWriteAccess contentsAccess = handle_.writeAccess();
  DocumentMutationBatch mutation(contentsAccess.documentState(), true);
  auto& stylesheetComponent = components::GetOrCreateStylesheet(unsafeEntityHandle());
  if (!stylesheetComponent.isCssType()) {
    mutation.cancel();
    return;
  }

  auto* budget = handle_.registry()->ctx().find<components::ParsedPayloadResourceBudget>();
  if (style.empty()) {
    components::ResetSelectorTextContent(unsafeEntityHandle());
    stylesheetComponent.parseStylesheet(style);
    stylesheetComponent.disabled = false;
    if (budget != nullptr) {
      (void)budget->reserve(handle_.entity(), 0,
                            components::ParsedPayloadResourceBudget::Category::Stylesheet);
    }
    components::RenderingContext(*handle_.registry()).invalidateRenderTree();
    return;
  }

  const std::optional<std::size_t> projectedSourceBytes =
      components::ParsedPayloadResourceBudget::estimateProjectedContentBytes(style.size(), 1);
  if (budget != nullptr &&
      !PreflightStylesheetBudget(*budget, handle_.entity(), style.size(), projectedSourceBytes)) {
    mutation.cancel();
    return;
  }

  components::StylesheetComponent projected = stylesheetComponent.withoutContents();
  projected.parseStylesheet(style);

  if (budget != nullptr &&
      !ReserveStylesheetBudget(*budget, handle_.entity(), projectedSourceBytes, projected)) {
    mutation.cancel();
    return;
  }

  components::ResetSelectorTextContent(unsafeEntityHandle());
  stylesheetComponent = std::move(projected);
  components::RenderingContext(*handle_.registry()).invalidateRenderTree();
}

RcString SVGStyleElement::textContent() const {
  // The raw CSS text is the authoritative DOM representation of the stylesheet, stored on the
  // StylesheetComponent when the text is parsed. The SVG element tree does not retain the source
  // `Data` child nodes that the XML parse tree carried, so this is the only live text source.
  [[maybe_unused]] DocumentReadAccess access = handle_.readAccess();
  const auto* stylesheetComponent = handle_.try_get<components::StylesheetComponent>();
  return stylesheetComponent != nullptr ? stylesheetComponent->text : RcString("");
}

void SVGStyleElement::setTextContent(std::string_view text) {
  // `setContents` reparses and stores the raw text on the StylesheetComponent, keeping the parsed
  // rules and `textContent()` coherent.
  setContents(text);
}

bool SVGStyleElement::visitSelectorIds(const std::function<bool(const SelectorId&)>& visit) const {
  [[maybe_unused]] DocumentReadAccess access = handle_.readAccess();
  const auto* stylesheetComponent = handle_.try_get<components::StylesheetComponent>();
  if (stylesheetComponent == nullptr || !stylesheetComponent->isCssType()) {
    return true;
  }
  const components::SelectorDependencySummary& summary = stylesheetComponent->dependencySummary;
  for (const components::SelectorDependencySummary::Entry& entry : summary.ids()) {
    if (!visit(SelectorId{.id = entry.name})) {
      return false;
    }
  }
  for (const components::SelectorDependencySummary::IdAttributeValue& value :
       summary.idAttributeValues()) {
    if (!visit(SelectorId{.id = value.value, .caseInsensitive = value.caseInsensitive})) {
      return false;
    }
  }
  return true;
}

bool SVGStyleElement::isCssType() const {
  const auto* stylesheetComponent = handle_.try_get<components::StylesheetComponent>();
  if (stylesheetComponent) {
    return stylesheetComponent->isCssType();
  } else {
    // If there is no StylesheetComponent, assume the type attribute is empty, which is by default
    // CSS.
    return true;
  }
}

RcString SVGStyleElement::media() const {
  return getAttribute("media").value_or(RcString());
}

void SVGStyleElement::setMedia(const RcStringOrRef& value) {
  (void)setAttributeFromXMLMutation("media", value);
}

RcString SVGStyleElement::title() const {
  return getAttribute("title").value_or(RcString());
}

void SVGStyleElement::setTitle(const RcStringOrRef& value) {
  (void)setAttributeFromXMLMutation("title", value);
}

bool SVGStyleElement::disabled() const {
  [[maybe_unused]] DocumentReadAccess access = handle_.readAccess();
  const auto* stylesheetComponent = handle_.try_get<components::StylesheetComponent>();
  return stylesheetComponent != nullptr && stylesheetComponent->isCssType() &&
         stylesheetComponent->disabled;
}

void SVGStyleElement::setDisabled(bool disabled) {
  DocumentWriteAccess disabledAccess = handle_.writeAccess();
  if (!isCssType() || disabled == this->disabled()) {
    return;
  }
  DocumentMutationBatch mutation = handle_.mutationBatch();
  DocumentWriteAccess& access = mutation.access();
  handle_.get_or_emplace<components::StylesheetComponent>(access).disabled = disabled;
  components::RenderingContext(*handle_.registry()).invalidateRenderTree();
}

}  // namespace donner::svg
