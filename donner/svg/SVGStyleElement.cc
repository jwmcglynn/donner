#include "donner/svg/SVGStyleElement.h"

#include "donner/base/xml/XMLNode.h"
#include "donner/base/xml/internal/XMLDocumentRegistry.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/components/DocumentMedia.h"
#include "donner/svg/components/ParsedPayloadResourceBudget.h"
#include "donner/svg/components/SVGDocumentContext.h"
#include "donner/svg/components/StylesheetComponent.h"
#include "donner/svg/components/TreeMutation.h"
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

bool TryReserveNonCssStyleText(components::ParsedPayloadResourceBudget* budget, Entity entity,
                               std::string_view style) {
  if (budget == nullptr) {
    return true;
  }
  const std::optional<std::size_t> projectedSourceBytes =
      style.empty()
          ? std::optional<std::size_t>(0)
          : components::ParsedPayloadResourceBudget::estimateProjectedContentBytes(style.size(), 1);
  if (!projectedSourceBytes.has_value()) {
    budget->recordRejection();
    return false;
  }
  return budget->reserve(entity, *projectedSourceBytes,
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
  (void)setAttribute("type", type);
}

void AppendStyleDataNode(EntityHandle handle, std::string_view style) {
  if (style.empty()) {
    return;
  }
  xml::XMLDocument xmlDoc = xml::internal::EnsureXMLDocumentFromRegistry(
      handle.registry()->ctx().get<components::SVGDocumentContext>().sharedRegistry());
  xml::XMLNode data = xml::XMLNode::CreateDataNode(xmlDoc, style);
  components::TreeMutation::AppendChild(handle, data.entityHandle());
}

void SVGStyleElement::setContents(std::string_view style) {
  DocumentWriteAccess contentsAccess = handle_.writeAccess();
  DocumentMutationBatch mutation(contentsAccess.documentState(), true);
  auto& stylesheetComponent = components::GetOrCreateStylesheet(unsafeEntityHandle());
  auto* budget = handle_.registry()->ctx().find<components::ParsedPayloadResourceBudget>();
  if (!stylesheetComponent.isCssType()) {
    if (!TryReserveNonCssStyleText(budget, handle_.entity(), style)) {
      mutation.cancel();
      return;
    }
    components::ResetSelectorTextContent(unsafeEntityHandle());
    AppendStyleDataNode(unsafeEntityHandle(), style);
    stylesheetComponent = stylesheetComponent.withoutContents();
    stylesheetComponent.text = RcString(style);
    components::RenderingContext(*handle_.registry()).invalidateRenderTree();
    return;
  }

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
  AppendStyleDataNode(unsafeEntityHandle(), style);
  stylesheetComponent = std::move(projected);
  components::RenderingContext(*handle_.registry()).invalidateRenderTree();
}

RcString SVGStyleElement::contents() const {
  [[maybe_unused]] DocumentReadAccess access = handle_.readAccess();
  const auto* stylesheetComponent = handle_.try_get<components::StylesheetComponent>();
  return stylesheetComponent != nullptr && stylesheetComponent->isCssType()
             ? stylesheetComponent->text
             : RcString();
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
  (void)setAttribute("media", value);
}

RcString SVGStyleElement::title() const {
  return getAttribute("title").value_or(RcString());
}

void SVGStyleElement::setTitle(const RcStringOrRef& value) {
  (void)setAttribute("title", value);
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
  components::GetOrCreateStylesheet(unsafeEntityHandle()).disabled = disabled;
  components::RenderingContext(*handle_.registry()).invalidateRenderTree();
}

}  // namespace donner::svg
