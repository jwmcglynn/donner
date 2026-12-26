#include "donner/svg/SVGDocument.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <initializer_list>
#include <limits>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "donner/base/Utils.h"
#include "donner/base/element/ElementTraversalGenerators.h"
#include "donner/base/xml/XMLEscape.h"
#include "donner/base/xml/XMLSourceStore.h"
#include "donner/base/xml/components/TreeComponent.h"
#include "donner/base/xml/components/TreeMutationContext.h"
#include "donner/base/xml/components/XMLDocumentContext.h"
#include "donner/base/xml/components/XMLNamespaceContext.h"
#include "donner/svg/ElementFactory.h"
#include "donner/svg/ElementText.h"
#include "donner/svg/FilterAttributes.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/SVGQuerySelector.h"
#include "donner/svg/SVGSVGElement.h"
#include "donner/svg/SVGTextElement.h"
#include "donner/svg/UseReference.h"
#include "donner/svg/components/ConditionalProcessingComponent.h"
#include "donner/svg/components/CurrentView.h"
#include "donner/svg/components/DescriptiveTextComponent.h"
#include "donner/svg/components/DirtyFlagsComponent.h"
#include "donner/svg/components/DocumentMedia.h"
#include "donner/svg/components/DocumentResourceFamilyBudget.h"
#include "donner/svg/components/ElementTypeComponent.h"
#include "donner/svg/components/FontPaintDependenciesComponent.h"
#include "donner/svg/components/FontResourceGraph.h"
#include "donner/svg/components/HyperlinkComponent.h"
#include "donner/svg/components/NodeLifetimeCollector.h"
#include "donner/svg/components/NodeLifetimeComponent.h"
#include "donner/svg/components/ParsedPayloadResourceBudget.h"
#include "donner/svg/components/RenderingBehaviorComponent.h"
#include "donner/svg/components/SVGDocumentContext.h"
#include "donner/svg/components/ScopedRenderInvalidationRestore.h"
#include "donner/svg/components/StylesheetComponent.h"
#include "donner/svg/components/TreeMutation.h"
#include "donner/svg/components/animation/AnimateMotionComponent.h"
#include "donner/svg/components/animation/AnimatedValuesComponent.h"
#include "donner/svg/components/animation/AnimationStateComponent.h"
#include "donner/svg/components/animation/AnimationSystem.h"
#include "donner/svg/components/animation/AnimationTimeline.h"
#include "donner/svg/components/animation/AnimationTimingComponent.h"
#include "donner/svg/components/animation/SetAnimationComponent.h"
#include "donner/svg/components/filter/FilterComponent.h"
#include "donner/svg/components/filter/FilterPrimitiveComponent.h"
#include "donner/svg/components/layout/LayoutSystem.h"
#include "donner/svg/components/layout/SizedElementComponent.h"
#include "donner/svg/components/layout/SymbolComponent.h"
#include "donner/svg/components/layout/TransformComponent.h"
#include "donner/svg/components/layout/ViewBoxComponent.h"
#include "donner/svg/components/paint/ClipPathComponent.h"
#include "donner/svg/components/paint/GradientComponent.h"
#include "donner/svg/components/paint/LinearGradientComponent.h"
#include "donner/svg/components/paint/MarkerComponent.h"
#include "donner/svg/components/paint/MaskComponent.h"
#include "donner/svg/components/paint/PatternComponent.h"
#include "donner/svg/components/paint/RadialGradientComponent.h"
#include "donner/svg/components/paint/StopComponent.h"
#include "donner/svg/components/resources/GifPlayback.h"
#include "donner/svg/components/resources/ImageComponent.h"
#include "donner/svg/components/resources/ResourceManagerContext.h"
#include "donner/svg/components/shadow/ComputedShadowTreeComponent.h"
#include "donner/svg/components/shadow/ShadowTreeSystem.h"
#include "donner/svg/components/shape/ComputedPathComponent.h"
#include "donner/svg/components/style/ComputedStyleComponent.h"
#include "donner/svg/components/style/SelectorContent.h"
#include "donner/svg/components/style/StyleComponent.h"
#include "donner/svg/components/style/StyleSystem.h"
#include "donner/svg/components/text/ComputedTextGeometryComponent.h"
#include "donner/svg/components/text/TextComponent.h"
#include "donner/svg/components/text/TextContentProjection.h"
#include "donner/svg/components/text/TextInvalidation.h"
#include "donner/svg/components/text/TextPathComponent.h"
#include "donner/svg/core/FontMetricsProvider.h"
#include "donner/svg/graph/Reference.h"
#include "donner/svg/properties/PropertyRegistry.h"
#include "donner/svg/renderer/RenderingContext.h"
#include "donner/svg/text/TextEngine.h"

namespace donner::svg {

namespace {

std::string_view EventTypeName(EventType type) {
  switch (type) {
    case EventType::Click: return "click";
    case EventType::DblClick: return "dblclick";
    case EventType::MouseDown: return "mousedown";
    case EventType::MouseUp: return "mouseup";
    case EventType::MouseMove: return "mousemove";
    case EventType::MouseEnter: return "mouseenter";
    case EventType::MouseLeave: return "mouseleave";
    case EventType::MouseOver: return "mouseover";
    case EventType::MouseOut: return "mouseout";
    case EventType::Wheel: return "wheel";
  }
  return "unknown";
}

SourceRange FallbackRange();

bool CheckedAddProjectionSize(std::size_t& total, std::size_t value) {
  if (value > std::numeric_limits<std::size_t>::max() - total) {
    return false;
  }
  total += value;
  return true;
}

std::optional<std::size_t> ProjectedContentBytes(std::size_t contentBytes, std::size_t chunkCount) {
  return components::ParsedPayloadResourceBudget::estimateProjectedContentBytes(contentBytes,
                                                                                chunkCount);
}

std::optional<std::size_t> AttributePayloadBytes(const xml::XMLNode& node) {
  std::size_t sourceBytes = 0;
  std::size_t attributeCount = 0;
  for (const xml::XMLQualifiedNameRef& name : node.attributes()) {
    const std::optional<RcString> value = node.getAttribute(name);
    if (!value.has_value() || !CheckedAddProjectionSize(sourceBytes, name.namespacePrefix.size()) ||
        !CheckedAddProjectionSize(sourceBytes, name.name.size()) ||
        !CheckedAddProjectionSize(sourceBytes, value->size())) {
      return std::nullopt;
    }
    ++attributeCount;
  }
  return components::ParsedPayloadResourceBudget::estimateAttributeBytes(sourceBytes,
                                                                         attributeCount);
}

std::optional<ParseDiagnostic> ReserveProjectedAttributes(EntityHandle handle,
                                                          const xml::XMLNode& node) {
  auto& budget = handle.registry()->ctx().get<components::ParsedPayloadResourceBudget>();
  const std::optional<std::size_t> bytes = AttributePayloadBytes(node);
  if (bytes.has_value() &&
      budget.reserve(handle.entity(), *bytes,
                     components::ParsedPayloadResourceBudget::Category::Attribute)) {
    return std::nullopt;
  }
  if (!bytes.has_value()) {
    budget.recordRejection();
  }
  return ParseDiagnostic::Error("Attributes exceed the document parsed-payload budget",
                                node.getNodeLocation().value_or(FallbackRange()));
}

std::optional<std::size_t> StylesheetPayloadBytes(std::size_t projectedSourceBytes,
                                                  const css::Stylesheet::SecurityStats& stats,
                                                  std::size_t selectorCacheBytes) {
  return components::ParsedPayloadResourceBudget::estimateStylesheetBytes(
      projectedSourceBytes, stats.componentValues, stats.declarations, stats.rules,
      selectorCacheBytes);
}

void MarkStylesheetChanged(EntityHandle handle);
std::optional<ParseDiagnostic> ProjectStyleContents(
    EntityHandle handle, const xml::XMLNode& node, std::span<const xml::XMLSourceDelta> deltas = {},
    bool* narrowed = nullptr);

SourceRange MutationRange(std::string_view source, const xml::XMLMutation& mutation) {
  if (!mutation.attributeName.name.empty()) {
    std::optional<SourceRange> attributeRange =
        mutation.node.getAttributeLocation(source, mutation.attributeName);
    if (attributeRange.has_value()) {
      return *attributeRange;
    }
  }

  return mutation.node.getNodeLocation().value_or(
      SourceRange{FileOffset::Offset(0), FileOffset::Offset(0)});
}

/// The element whose text a NodeValueChanged mutation edits: the mutated element itself, or the
/// parent element of a mutated text or CDATA node.
std::optional<xml::XMLNode> NodeValueMutationElement(const xml::XMLMutation& mutation) {
  if (mutation.node.type() == xml::XMLNode::Type::Element) {
    return mutation.node;
  }
  if (mutation.node.type() == xml::XMLNode::Type::Data ||
      mutation.node.type() == xml::XMLNode::Type::CData) {
    return mutation.node.parentElement();
  }
  return std::nullopt;
}

/// Whether \p handle is a `<title>`, `<desc>` or `<metadata>` element, whose text only the parser
/// projects.
bool IsDescriptiveElement(EntityHandle handle) {
  const auto* elementType = handle.try_get<components::ElementTypeComponent>();
  if (elementType == nullptr) {
    return false;
  }
  switch (elementType->type()) {
    case ElementType::Title:
    case ElementType::Desc:
    case ElementType::Metadata: return true;
    default: return false;
  }
}

/// Drop the XML text nodes of \p handle after \p result replaced all of its content with one text,
/// or with nothing if \p emptied.
/// @return Whether the mutations of \p result still have to be applied.
bool DropReplacedText(EntityHandle handle, const xml::ApplySourceEditResult& result, bool emptied) {
  const bool storesText =
      handle.all_of<components::TextComponent>() || IsDescriptiveElement(handle) ||
      handle.get<components::ElementTypeComponent>().type() == ElementType::Style;
  if (storesText) {
    if (result.applied && !result.diagnostic) {
      components::ResetSelectorTextContent(handle);
    }
    return true;
  }
  if (emptied && result.applied) {
    components::ResetSelectorTextContent(handle);
    components::TreeMutation::InvalidateTextContentStyles(handle);
  }
  return !emptied;
}

/// Whether \p node is a `<title>`, `<desc>` or `<metadata>` element whose text the parser that
/// built the document can parse again.
bool CanReparseDescriptiveText(const xml::XMLNode& node) {
  const EntityHandle handle = node.entityHandle();
  return handle && IsDescriptiveElement(handle) &&
         static_cast<bool>(handle.registry()
                               ->ctx()
                               .get<components::SVGDocumentContext>()
                               .parseEditedElementContents);
}

std::optional<EntityHandle> TextElementHandleForNodeValueMutation(
    const xml::XMLMutation& mutation) {
  if (std::optional<xml::XMLNode> element = NodeValueMutationElement(mutation)) {
    return element->entityHandle();
  }
  return std::nullopt;
}

std::optional<ParseDiagnostic> ProjectTextValue(EntityHandle handle, std::string_view source,
                                                const xml::XMLMutation& mutation) {
  const RcString& value = *mutation.value;
  const std::optional<std::size_t> projectedBytes = ProjectedContentBytes(value.size(), 1);
  auto& budget = handle.registry()->ctx().get<components::ParsedPayloadResourceBudget>();
  if (!projectedBytes.has_value() ||
      !budget.reserve(handle.entity(), *projectedBytes,
                      components::ParsedPayloadResourceBudget::Category::ProjectedText)) {
    if (!projectedBytes.has_value()) {
      budget.recordRejection();
    }
    return ParseDiagnostic::Error("Text content exceeds the document parsed-payload budget",
                                  MutationRange(source, mutation));
  }
  auto& text = handle.get<components::TextComponent>();
  text.text = value;
  text.textChunks.clear();
  text.textChunks.emplace_back(value);
  (void)components::InvalidateTextLayout(handle);
  return std::nullopt;
}

std::optional<ParseDiagnostic> ApplyStylesheetValueChanged(
    EntityHandle stylesheet, const xml::XMLNode& node,
    std::span<const xml::XMLSourceDelta> deltas) {
  bool narrowed = false;
  if (auto diagnostic = ProjectStyleContents(stylesheet, node, deltas, &narrowed)) {
    return diagnostic;
  }
  if (!narrowed) {
    MarkStylesheetChanged(stylesheet);
  }
  return std::nullopt;
}

std::optional<ParseDiagnostic> ProjectTextContents(EntityHandle handle, const xml::XMLNode& node);

std::optional<ParseDiagnostic> ApplyTextValueChanged(EntityHandle handle, std::string_view source,
                                                     const xml::XMLMutation& mutation) {
  if (mutation.node.type() == xml::XMLNode::Type::Element) {
    return ProjectTextValue(handle, source, mutation);
  }
  // The value covers one text node, and the element can have others.
  if (auto diagnostic = ProjectTextContents(handle, *mutation.node.parentElement())) {
    return diagnostic;
  }
  (void)components::InvalidateTextLayout(handle);
  return std::nullopt;
}

/// Whether \p handle has a stylesheet. A `<style>` that has none yet gets one, because the parser
/// stores nothing for an empty `<style>`. An `<svg>` has the user agent stylesheet.
bool EnsureStylesheet(EntityHandle handle) {
  const auto* type = handle.try_get<components::ElementTypeComponent>();
  if (type != nullptr && type->type() == ElementType::Style) {
    (void)components::GetOrCreateStylesheet(handle);
  }
  return handle.all_of<components::StylesheetComponent>();
}

std::optional<ParseDiagnostic> ApplyNodeValueChanged(std::string_view source,
                                                     const xml::XMLMutation& mutation,
                                                     std::span<const xml::XMLSourceDelta> deltas) {
  if (!mutation.value.has_value()) {
    return ParseDiagnostic::Error("XML NodeValueChanged mutation is missing a value",
                                  MutationRange(source, mutation));
  }

  std::optional<xml::XMLNode> targetNode;
  if (mutation.node.type() == xml::XMLNode::Type::Element) {
    targetNode = mutation.node;
  } else if (mutation.node.type() == xml::XMLNode::Type::Data ||
             mutation.node.type() == xml::XMLNode::Type::CData) {
    targetNode = mutation.node.parentElement();
  }

  std::optional<EntityHandle> targetHandle = TextElementHandleForNodeValueMutation(mutation);
  if (!targetHandle.has_value() || !*targetHandle) {
    return ParseDiagnostic::Error(
        "XML NodeValueChanged mutation target is not SVG text or style content",
        MutationRange(source, mutation));
  }

  if (targetHandle->all_of<components::TextComponent>()) {
    return ApplyTextValueChanged(*targetHandle, source, mutation);
  }

  if (EnsureStylesheet(*targetHandle) && targetNode.has_value()) {
    return ApplyStylesheetValueChanged(*targetHandle, *targetNode, deltas);
  }

  return ParseDiagnostic::Error(
      "XML NodeValueChanged mutation target is not SVG text or style content",
      MutationRange(source, mutation));
}

bool IsNamespaceDeclaration(const xml::XMLQualifiedNameRef& name) {
  return name.namespacePrefix == "xmlns" || name == xml::XMLQualifiedNameRef("xmlns");
}

bool HasPrefixedHrefAttribute(const donner::components::AttributesComponent& attributes,
                              std::string_view prefix) {
  return attributes.hasAttribute(xml::XMLQualifiedNameRef(RcString(prefix), "href"));
}

std::optional<RcString> EffectiveHrefAttribute(
    EntityHandle handle, const donner::components::AttributesComponent& attributes) {
  if (auto plain = attributes.getAttribute(xml::XMLQualifiedNameRef("href"))) {
    return plain;
  }
  return xml::components::FindXLinkAttribute(*handle.registry(), handle.entity(), attributes,
                                             "href");
}

void ReconcileImageComponentHref(EntityHandle handle, const std::optional<RcString>& href,
                                 bool removeWhenEmpty) {
  const auto* existing = handle.try_get<components::ImageComponent>();
  const RcString nextHref = href.value_or(RcString());
  const RcString prevHref = existing ? existing->href : RcString();
  if (removeWhenEmpty && nextHref.empty()) {
    if (existing) {
      handle.remove<components::ImageComponent, components::LoadedImageComponent,
                    components::LoadedSVGImageComponent>();
      components::LayoutSystem().invalidate(handle);
    }
    return;
  }
  if (!existing && nextHref.empty()) {
    return;
  }
  if (!existing || prevHref != nextHref) {
    handle.get_or_emplace<components::ImageComponent>().href = nextHref;
    handle.remove<components::LoadedImageComponent, components::LoadedSVGImageComponent>();
    components::LayoutSystem().invalidate(handle);
  }
}

void ReconcilePaintOrFilterHref(EntityHandle handle, ElementType type,
                                const std::optional<RcString>& nonEmptyHref) {
  if (type == ElementType::LinearGradient || type == ElementType::RadialGradient) {
    if (auto* gradient = handle.try_get<components::GradientComponent>()) {
      gradient->href = nonEmptyHref;
      components::ShadowTreeSystem().teardownInstances(handle);
      handle.remove<components::ComputedShadowTreeComponent>();
    }
    return;
  }
  if (type == ElementType::Filter) {
    if (auto* filter = handle.try_get<components::FilterComponent>()) {
      filter->href =
          nonEmptyHref ? std::optional<Reference>(Reference(*nonEmptyHref)) : std::nullopt;
      details::InvalidateComputedFilters(ElementAnchor(handle));
    }
    return;
  }
  if (type == ElementType::Pattern) {
    if (auto* pattern = handle.try_get<components::PatternComponent>()) {
      pattern->href = nonEmptyHref;
      components::ShadowTreeSystem().teardownInstances(handle);
      handle.remove<components::ComputedShadowTreeComponent>();
    }
  }
}

void ReconcileLinkOrTextHref(EntityHandle handle, ElementType type,
                             const std::optional<RcString>& href,
                             const std::optional<RcString>& nonEmptyHref) {
  if (type == ElementType::A) {
    if (auto* link = handle.try_get<components::HyperlinkComponent>()) {
      link->href = href.value_or(RcString());
    }
    return;
  }
  if (type == ElementType::TextPath) {
    if (auto* textPath = handle.try_get<components::TextPathComponent>()) {
      textPath->href = href.value_or(RcString());
      components::InvalidateTextLayout(handle);
    }
    return;
  }
  if (type == ElementType::MPath) {
    if (auto* mpath = handle.try_get<components::MPathComponent>()) {
      mpath->href = nonEmptyHref ? std::string(*nonEmptyHref) : std::string();
    }
  }
}

void ReconcileElementNamespaceHref(EntityHandle handle, std::string_view prefix) {
  const auto* type = handle.try_get<components::ElementTypeComponent>();
  const auto* attributes = handle.try_get<donner::components::AttributesComponent>();
  if (!type || !attributes || !HasPrefixedHrefAttribute(*attributes, prefix)) {
    return;
  }
  const std::optional<RcString> href = EffectiveHrefAttribute(handle, *attributes);
  const std::optional<RcString> nonEmptyHref = (href && !href->empty()) ? href : std::nullopt;
  const ElementType elementType = type->type();
  if (elementType == ElementType::Image) {
    ReconcileImageComponentHref(handle, href, /*removeWhenEmpty=*/false);
    return;
  }
  if (elementType == ElementType::FeImage) {
    if (auto* feImage = handle.try_get<components::FEImageComponent>()) {
      feImage->href = href.value_or(RcString());
    }
    ReconcileImageComponentHref(handle, href, /*removeWhenEmpty=*/true);
    details::InvalidateComputedFilters(ElementAnchor(handle));
    return;
  }
  if (elementType == ElementType::Use) {
    RetargetUseFromAttributes(handle);
    return;
  }
  ReconcilePaintOrFilterHref(handle, elementType, nonEmptyHref);
  ReconcileLinkOrTextHref(handle, elementType, href, nonEmptyHref);
}

void ReconcileSubtreeNamespaceHrefs(const xml::XMLNode& node, std::string_view prefix) {
  if (prefix.empty() || node.type() != xml::XMLNode::Type::Element) {
    return;
  }
  ReconcileElementNamespaceHref(node.entityHandle(), prefix);
  for (auto child = node.firstChild(); child; child = child->nextSibling()) {
    ReconcileSubtreeNamespaceHrefs(*child, prefix);
  }
}

/// Element type of a projected node, and whether this projection just built its SVG element.
struct ProjectedElement {
  ElementType type = ElementType::Unknown;  //!< Retained element type.
  bool builtTypedElement = false;           //!< True for a new or promoted element of a known type.
};

/**
 * Build the SVG element for \p node the way the parser does, or update an existing element's
 * namespace membership.
 *
 * A new node gets the element type its tag names in the SVG namespace, or an unknown element. An
 * existing unknown element is rebuilt in place as that type once its tag names one in the SVG
 * namespace, such as after an `xmlns` edit; its entity and XML node keep their identity. A typed
 * element keeps its type when it leaves the SVG namespace.
 *
 * @param handle Entity of \p node.
 * @param node XML element to project.
 */
ProjectedElement BuildProjectedElement(EntityHandle handle, const xml::XMLNode& node) {
  const xml::XMLQualifiedName tagName(node.tagName());
  const bool isSvgNamespace =
      node.getNamespaceUri(tagName.namespacePrefix) == "http://www.w3.org/2000/svg";
  if (auto* current = handle.try_get<components::ElementTypeComponent>();
      current != nullptr && current->parsedType() != ElementType::Unknown) {
    current->setInSvgNamespace(isSvgNamespace);
    return {.type = current->parsedType()};
  }

  if (isSvgNamespace) {
    ProjectedElement built;
    const bool experimentalElementsEnabled =
        handle.registry()->ctx().get<components::SVGDocumentContext>().experimentalElementsEnabled;
    if (details::ElementFactory::VisitType(
            std::string_view(tagName.name), experimentalElementsEnabled, [&]<typename ElementT>() {
              // Remove the unknown element's own components; the factory adds what its type needs.
              handle.remove<components::ElementTypeComponent, components::TransformComponent,
                            components::RenderingBehaviorComponent>();
              (void)details::ElementFactory::CreateOn<ElementT>(handle);
              built = {.type = ElementT::Type, .builtTypedElement = true};
            })) {
      return built;
    }
  }

  if (!handle.all_of<components::ElementTypeComponent>()) {
    (void)details::ElementFactory::CreateUnknownOn(handle, tagName);
  }
  handle.get<components::ElementTypeComponent>().setInSvgNamespace(isSvgNamespace);
  return {.type = ElementType::Unknown};
}

void UpdateNamespaceMembership(const xml::XMLNode& node) {
  if (node.type() != xml::XMLNode::Type::Element) {
    return;
  }
  if (auto* type = node.entityHandle().try_get<components::ElementTypeComponent>()) {
    const xml::XMLQualifiedName name(node.tagName());
    type->setInSvgNamespace(node.getNamespaceUri(name.namespacePrefix) ==
                            "http://www.w3.org/2000/svg");
  }
  for (auto child = node.firstChild(); child; child = child->nextSibling()) {
    UpdateNamespaceMembership(*child);
  }
}

ProjectedElement EnsureProjectedElementComponents(EntityHandle handle, const xml::XMLNode& node) {
  const ProjectedElement projected = BuildProjectedElement(handle, node);
  if (projected.type == ElementType::Style) {
    // The parser creates the stylesheet when it parses the contents; style projection updates it.
    [[maybe_unused]] auto& stylesheet = components::GetOrCreateStylesheet(handle);
  }
  return projected;
}

SourceRange AttributeRange(std::string_view source, const xml::XMLNode& node,
                           const xml::XMLQualifiedNameRef& name) {
  return node.getAttributeLocation(source, name)
      .value_or(node.getNodeLocation().value_or(
          SourceRange{FileOffset::Offset(0), FileOffset::Offset(0)}));
}

components::RenderTreeState& GetRenderTreeState(EntityHandle handle) {
  Registry& registry = *handle.registry();
  if (!registry.ctx().contains<components::RenderTreeState>()) {
    registry.ctx().emplace<components::RenderTreeState>();
  }
  return registry.ctx().get<components::RenderTreeState>();
}

void MarkStylesheetChanged(EntityHandle handle) {
  components::RenderTreeState& renderState = GetRenderTreeState(handle);
  renderState.needsFullRebuild = true;
  renderState.requestFullStyleRecompute();
}

bool PrecedesRootElement(const xml::XMLNode& documentNode, Entity piEntity, Entity rootSvgEntity) {
  for (auto sibling = documentNode.firstChild(); sibling; sibling = sibling->nextSibling()) {
    if (sibling->entityHandle().entity() == piEntity) {
      return true;
    }
    if (sibling->entityHandle().entity() == rootSvgEntity ||
        sibling->type() == xml::XMLNode::Type::Element) {
      return false;
    }
  }
  return false;
}

bool IsPrologXmlStylesheetNode(const xml::XMLNode& node, Entity rootSvgEntity) {
  if (node.type() != xml::XMLNode::Type::ProcessingInstruction ||
      node.tagName().name != "xml-stylesheet") {
    return false;
  }
  const EntityHandle handle = node.entityHandle();
  const auto* tree = handle.try_get<donner::components::TreeComponent>();
  if (tree == nullptr || tree->parent() == entt::null) {
    return false;
  }
  const auto parentNode = xml::XMLNode::TryCast(EntityHandle(*handle.registry(), tree->parent()));
  if (!parentNode.has_value() || parentNode->type() != xml::XMLNode::Type::Document) {
    return false;
  }
  return PrecedesRootElement(*parentNode, handle.entity(), rootSvgEntity);
}

void RemoveLinkedStylesheet(EntityHandle handle, EntityHandle rootSvgHandle) {
  if (!handle.valid()) {
    return;
  }
  if (const auto* existing = handle.try_get<components::StylesheetComponent>();
      existing != nullptr && existing->isDocumentLinkedStylesheet) {
    handle.remove<components::StylesheetComponent>();
    components::StyleSystem::discardComputedStyles(*handle.registry());
    MarkStylesheetChanged(rootSvgHandle);
  }
}

void SyncPrologXmlStylesheet(const xml::XMLNode& node, EntityHandle rootSvgHandle) {
  const EntityHandle handle = node.entityHandle();
  if (!handle.valid()) {
    return;
  }
  if (!IsPrologXmlStylesheetNode(node, rootSvgHandle.entity())) {
    RemoveLinkedStylesheet(handle, rootSvgHandle);
    return;
  }
  const std::optional<components::ExternalStylesheetSpec> spec =
      components::ParseXmlStylesheetPseudoAttributes(node.value().value_or(RcString()));
  if (!spec) {
    RemoveLinkedStylesheet(handle, rootSvgHandle);
    return;
  }
  components::AttachExternalStylesheet(handle, *spec,
                                       node.sourceStartOffset().value_or(FileOffset::Offset(0)));
  components::StyleSystem::discardComputedStyles(*handle.registry());
  MarkStylesheetChanged(rootSvgHandle);
}

void SyncDocumentPrologXmlStylesheets(const xml::XMLNode& documentNode,
                                      EntityHandle rootSvgHandle) {
  Registry& registry = *rootSvgHandle.registry();
  std::vector<Entity> staleLinked;
  for (auto view = registry.view<components::StylesheetComponent>(); const Entity entity : view) {
    const auto& sheet = view.get<components::StylesheetComponent>(entity);
    if (!sheet.isDocumentLinkedStylesheet ||
        registry.all_of<components::ElementTypeComponent>(entity)) {
      continue;
    }
    const auto node = xml::XMLNode::TryCast(EntityHandle(registry, entity));
    if (!node.has_value() || !IsPrologXmlStylesheetNode(*node, rootSvgHandle.entity())) {
      staleLinked.push_back(entity);
    }
  }
  for (const Entity entity : staleLinked) {
    RemoveLinkedStylesheet(EntityHandle(registry, entity), rootSvgHandle);
  }
  for (auto child = documentNode.firstChild(); child; child = child->nextSibling()) {
    if (child->type() == xml::XMLNode::Type::ProcessingInstruction) {
      SyncPrologXmlStylesheet(*child, rootSvgHandle);
    }
  }
}

void MarkSubtreeReplaced(EntityHandle handle) {
  components::RenderTreeState& renderState = GetRenderTreeState(handle);
  renderState.needsFullRebuild = true;
  renderState.requestFullStyleRecompute();

  if (handle.all_of<components::ElementTypeComponent>()) {
    handle.get_or_emplace<components::DirtyFlagsComponent>().mark(
        components::DirtyFlagsComponent::All);
  }

  donner::components::ForAllChildrenRecursive(handle, [&](EntityHandle descendant) {
    if (descendant.entity() != handle.entity() &&
        descendant.all_of<components::ElementTypeComponent>()) {
      descendant.get_or_emplace<components::DirtyFlagsComponent>().mark(
          components::DirtyFlagsComponent::All);
    }
  });
}

void MarkChildRemoved(EntityHandle parentHandle) {
  components::RenderTreeState& renderState = GetRenderTreeState(parentHandle);
  renderState.needsFullRebuild = true;
  // Removing a child changes structural selector matches (:nth-child, :empty, :first-child and
  // the sibling combinators) for the elements that remain. Per-entity dirty flags do not track
  // those non-local dependencies, so the whole tree has to be restyled.
  renderState.requestFullStyleRecompute();

  parentHandle.get_or_emplace<components::DirtyFlagsComponent>().mark(
      components::DirtyFlagsComponent::All);
}

void MarkDirtySubtree(EntityHandle handle, uint16_t flags) {
  handle.get_or_emplace<components::DirtyFlagsComponent>().mark(flags);

  donner::components::ForAllChildrenRecursive(handle, [flags](EntityHandle descendant) {
    descendant.get_or_emplace<components::DirtyFlagsComponent>().mark(flags);
  });
}

void MarkChildInserted(EntityHandle parentHandle, EntityHandle childHandle) {
  components::RenderTreeState& renderState = GetRenderTreeState(parentHandle);
  renderState.needsFullRebuild = true;
  renderState.requestFullStyleRecompute();

  parentHandle.get_or_emplace<components::DirtyFlagsComponent>().mark(
      components::DirtyFlagsComponent::All);
  MarkDirtySubtree(childHandle, components::DirtyFlagsComponent::All);
}

SourceRange FallbackRange() {
  return SourceRange{FileOffset::Offset(0), FileOffset::Offset(0)};
}

/// The direct text that \p element stores, split at its child elements, or std::nullopt if it does
/// not store any. An element that does not record where its text was returns one piece. The
/// function with this name in ElementClone.cc relies on what this returns for a copy.
std::optional<std::vector<RcString>> StoredDirectText(EntityHandle element) {
  if (const auto* text = element.try_get<components::TextComponent>()) {
    std::vector<RcString> pieces;
    std::size_t begin = 0;
    components::ForAllChildrenSplittingText(element, [&](EntityHandle child) {
      const std::size_t end = components::FirstChunkAfterChild(*text, child, begin);
      pieces.push_back(components::JoinTextChunks(*text, begin, end));
      begin = end;
    });
    pieces.push_back(components::JoinTextChunks(*text, begin, text->textChunks.size()));
    return pieces;
  }
  if (const auto* text = element.try_get<components::DescriptiveTextComponent>()) {
    return std::vector<RcString>{text->text};
  }
  if (const auto* style = element.try_get<components::StylesheetComponent>();
      style != nullptr && !style->isUserAgentStylesheet && style->isCssType()) {
    return std::vector<RcString>{style->text};
  }
  return std::nullopt;
}

/**
 * Add stored text to the XML tree of the detached element \p node and its descendants, so that an
 * insertion into the source writes it. Elements whose tree already holds their text keep it, see
 * \ref components::TreeHoldsText.
 *
 * @param node Detached element.
 * @param written Receives the text nodes that were added. Removing them restores the tree.
 */
void WriteDomTextToXML(xml::XMLNode node, std::vector<xml::XMLNode>& written) {
  if (const std::optional<std::vector<RcString>> stored = StoredDirectText(node.entityHandle());
      stored && !components::TreeHoldsText(node.entityHandle())) {
    std::vector<xml::XMLNode::DirectTextPiece> pieces;
    for (std::size_t i = 0; i < stored->size(); ++i) {
      // Text that XML cannot represent would make the whole insertion fail.
      if (!(*stored)[i].empty() && xml::EscapeTextContent((*stored)[i]).has_value()) {
        pieces.push_back({.value = (*stored)[i], .elementsBefore = i});
      }
    }
    const std::vector<xml::XMLNode> added = node.replaceDirectText(pieces);
    written.insert(written.end(), added.begin(), added.end());
  }

  for (std::optional<xml::XMLNode> child = node.firstChild(); child; child = child->nextSibling()) {
    if (child->type() == xml::XMLNode::Type::Element) {
      WriteDomTextToXML(*child, written);
    }
  }
}

/// The tree of \p node was read from the source and has all of its text. Projecting it can stop at
/// an error, so mark the whole subtree first.
void MarkTextInTree(const xml::XMLNode& node) {
  if (node.type() == xml::XMLNode::Type::Element) {
    node.entityHandle().emplace_or_replace<components::TextInTreeTag>();
  }
  for (std::optional<xml::XMLNode> child = node.firstChild(); child; child = child->nextSibling()) {
    MarkTextInTree(*child);
  }
}

/// The source and the text of an element before an edit that may leave both as they are.
struct ContentsBeforeEdit {
  std::string source;    ///< Source of the document.
  RcString textContent;  ///< Text of the element, which can differ from the source.

  /// Read the source \p documentSource and the text of \p element.
  ContentsBeforeEdit(std::string_view documentSource, const SVGElement& element)
      : source(documentSource), textContent(element.textContent()) {}
};

/// Whether \p intent replaces a part of \p source with the same bytes.
bool KeepsSource(std::string_view source, const xml::XMLEditIntent& intent) {
  const std::optional<std::size_t> start = intent.range.start.offset;
  const std::optional<std::size_t> end = intent.range.end.offset;
  return start && end && *start <= *end && *end <= source.size() &&
         source.substr(*start, *end - *start) == intent.replacement;
}

/// Whether no edit in \p edits changes the length of the text.
bool KeepLength(std::span<const xml::XMLTextSpanEdit> edits) {
  return std::ranges::all_of(edits, [](const xml::XMLTextSpanEdit& edit) {
    return edit.startOffset <= edit.endOffset &&
           edit.endOffset - edit.startOffset == edit.replacement.size();
  });
}

/// Whether a source edit inside \p element with \p result changed the document, which has the
/// source \p source now, also if the edit stopped halfway. An edit that keeps the source can still
/// replace text that is only in the document.
bool HasChangedContents(std::string_view source, const SVGElement& element,
                        const xml::ApplySourceEditResult& result,
                        const std::optional<ContentsBeforeEdit>& before) {
  if (result.sourceDeltas.empty()) {
    return false;
  }
  return !before || before->source != source || before->textContent != element.textContent();
}

/// In a document with entities or at a limit, deleting the last piece of text of an element in
/// the source is refused, so the element still stores its text. Record that the tree of \p node,
/// which has no text either, is newer.
void MarkTextDeletedInSource(const xml::ApplySourceEditResult& result,
                             const std::optional<xml::XMLNode>& node) {
  if (!result.applied || !result.diagnostic || !node ||
      node->type() != xml::XMLNode::Type::Element) {
    return;
  }
  const std::optional<SourceRange> text = node->getValueLocation();
  if (text && text->start.offset == text->end.offset) {
    node->entityHandle().emplace_or_replace<components::TextInTreeTag>();
  }
}

xml::XMLNode EnsureXMLSubtreeForSVGElement(xml::XMLDocument& document, const SVGElement& element) {
  std::optional<xml::XMLNode> node = xml::XMLNode::TryCast(element.entityHandle());
  const bool createMissingDescendants = !node.has_value();
  if (!node.has_value()) {
    node = xml::XMLNode::CreateElementNodeOn(document, element.entityHandle(), element.tagName());
  }

  for (std::optional<SVGElement> child = element.firstChild(); child.has_value();
       child = child->nextSibling()) {
    if (createMissingDescendants || xml::XMLNode::TryCast(child->entityHandle()).has_value()) {
      (void)EnsureXMLSubtreeForSVGElement(document, *child);
    }
  }

  return *node;
}

std::optional<ParseDiagnostic> ProjectTextContents(EntityHandle handle, const xml::XMLNode& node) {
  if (!handle.all_of<components::TextComponent>()) {
    return std::nullopt;
  }

  std::size_t contentBytes = 0;
  std::size_t chunkCount = 0;
  bool foundContentChild = false;
  const std::size_t maximumChunks =
      handle.registry()->ctx().get<components::SVGDocumentContext>().maximumContentProjectionChunks;
  for (std::optional<xml::XMLNode> child = node.firstChild(); child.has_value();
       child = child->nextSibling()) {
    if (child->type() == xml::XMLNode::Type::Data || child->type() == xml::XMLNode::Type::CData) {
      foundContentChild = true;
      ++chunkCount;
      if (const auto value = child->value();
          value && !CheckedAddProjectionSize(contentBytes, value->size())) {
        return ParseDiagnostic::Error("Text content size overflow",
                                      node.getNodeLocation().value_or(FallbackRange()));
      }
    } else if (child->type() == xml::XMLNode::Type::Element) {
      ++chunkCount;
    }
    if (chunkCount > maximumChunks) {
      return ParseDiagnostic::Error("Text content has too many chunks",
                                    node.getNodeLocation().value_or(FallbackRange()));
    }
  }
  if (!foundContentChild) {
    if (const std::optional<RcString> value = node.value(); value.has_value()) {
      contentBytes = value->size();
      if (!value->empty()) {
        ++chunkCount;
      }
    }
  }
  if (chunkCount > maximumChunks) {
    return ParseDiagnostic::Error("Text content has too many chunks",
                                  node.getNodeLocation().value_or(FallbackRange()));
  }

  const std::optional<std::size_t> projectedBytes = ProjectedContentBytes(contentBytes, chunkCount);
  auto& budget = handle.registry()->ctx().get<components::ParsedPayloadResourceBudget>();
  if (!projectedBytes.has_value() ||
      !budget.reserve(handle.entity(), *projectedBytes,
                      components::ParsedPayloadResourceBudget::Category::ProjectedText)) {
    if (!projectedBytes.has_value()) {
      budget.recordRejection();
    }
    return ParseDiagnostic::Error("Text content exceeds the document parsed-payload budget",
                                  node.getNodeLocation().value_or(FallbackRange()));
  }

  auto& text = handle.get<components::TextComponent>();
  components::ProjectDirectText(text, node, contentBytes);
  if (!foundContentChild) {
    const RcString value = node.value().value_or(RcString(""));
    text.text = value;
    if (!value.empty()) {
      text.appendToLastChunk(value);
    }
  }
  return std::nullopt;
}

std::optional<std::size_t> MapContiguousStyleEdit(const components::StylesheetSourceMap& map,
                                                  std::size_t documentOffset, std::size_t length) {
  for (const auto& segment : map.segments()) {
    if (!segment.documentStartOffset.offset ||
        documentOffset < *segment.documentStartOffset.offset) {
      continue;
    }
    const std::size_t relative = documentOffset - *segment.documentStartOffset.offset;
    const std::size_t segmentLength = segment.cssEndOffset - segment.cssStartOffset;
    if (relative <= segmentLength && length <= segmentLength - relative) {
      return segment.cssStartOffset + relative;
    }
  }
  return std::nullopt;
}

bool ProjectIncrementalStyleEdit(components::StylesheetComponent& projected,
                                 const components::StylesheetComponent& previous,
                                 std::string_view combined,
                                 const components::StylesheetSourceMap& sourceMap,
                                 std::span<const xml::XMLSourceDelta> deltas,
                                 css::EditedRuleWindow* changed) {
  if (deltas.size() != 1) {
    return false;
  }
  const auto& delta = deltas.front();
  const auto before = MapContiguousStyleEdit(previous.sourceMap, delta.offset, delta.removedLength);
  const auto after = MapContiguousStyleEdit(sourceMap, delta.offset, delta.insertedLength);
  if (!before || before != after) {
    return false;
  }
  const std::string_view oldText(previous.text);
  if (*before > oldText.size() || *after > combined.size() ||
      oldText.substr(*before, delta.removedLength).find('&') != std::string_view::npos ||
      combined.substr(*after, delta.insertedLength).find('&') != std::string_view::npos) {
    return false;
  }
  return projected.applyTextEdit(previous, combined, sourceMap, *before, delta.removedLength,
                                 delta.insertedLength, changed);
}

struct ProjectedStyleSize {
  std::size_t bytes;
  std::size_t chunks;
};

ParseResult<ProjectedStyleSize> CountStyleProjection(const xml::XMLNode& node,
                                                     std::size_t maximumChunks) {
  std::size_t contentBytes = 0;
  std::size_t chunkCount = 0;
  bool foundContentChild = false;
  for (std::optional<xml::XMLNode> child = node.firstChild(); child.has_value();
       child = child->nextSibling()) {
    if (child->type() == xml::XMLNode::Type::Data || child->type() == xml::XMLNode::Type::CData) {
      foundContentChild = true;
      ++chunkCount;
      if (const auto value = child->value();
          value && !CheckedAddProjectionSize(contentBytes, value->size())) {
        return ParseDiagnostic::Error("Stylesheet content size overflow", FileOffset::Offset(0));
      }
      if (chunkCount > maximumChunks) {
        return ParseDiagnostic::Error("Stylesheet has too many content chunks",
                                      FileOffset::Offset(0));
      }
    }
  }
  if (!foundContentChild) {
    if (const std::optional<RcString> value = node.value(); value.has_value()) {
      contentBytes = value->size();
      chunkCount = value->empty() ? 0 : 1;
    }
  }
  if (chunkCount > maximumChunks) {
    return ParseDiagnostic::Error("Stylesheet has too many content chunks",
                                  node.getNodeLocation().value_or(FallbackRange()));
  }

  return ProjectedStyleSize{contentBytes, chunkCount};
}

struct ProjectedStyleContents {
  std::string text;
  components::StylesheetSourceMap map;
  /// Estimated size of the text and its chunks in memory.
  std::size_t sourceBytes = 0;
};

ParseDiagnostic StylesheetBudgetError(const xml::XMLNode& node) {
  return ParseDiagnostic::Error("Stylesheet exceeds the document parsed-payload budget",
                                node.getNodeLocation().value_or(FallbackRange()));
}

void AddProjectedSourceSegment(components::StylesheetSourceMap& sourceMap,
                               const std::optional<SourceRange>& location, std::size_t cssStart,
                               std::size_t length) {
  if (location && location->start.offset && location->end.offset &&
      *location->end.offset >= *location->start.offset &&
      *location->end.offset - *location->start.offset == length) {
    sourceMap.addSegment(cssStart, cssStart + length, location->start);
  }
}

ParseResult<ProjectedStyleContents> ReadStyleProjection(const xml::XMLNode& node,
                                                        std::size_t contentBytes) {
  std::string combined;
  combined.reserve(contentBytes);
  components::StylesheetSourceMap sourceMap;
  bool foundTextChild = false;
  for (std::optional<xml::XMLNode> child = node.firstChild(); child.has_value();
       child = child->nextSibling()) {
    if (child->type() == xml::XMLNode::Type::Data || child->type() == xml::XMLNode::Type::CData) {
      foundTextChild = true;
      if (std::optional<RcString> value = child->value()) {
        const std::size_t cssStartOffset = combined.size();
        combined += *value;
        std::optional<SourceRange> childValueLocation = child->getValueLocation();
        if (!childValueLocation.has_value() && child->type() == xml::XMLNode::Type::Data) {
          childValueLocation = child->getNodeLocation();
        }

        AddProjectedSourceSegment(sourceMap, childValueLocation, cssStartOffset, value->size());
      }
    } else {
      return ParseDiagnostic::Error(
          "Unexpected <style> element contents",
          child->getNodeLocation().value_or(node.getNodeLocation().value_or(
              SourceRange{FileOffset::Offset(0), FileOffset::Offset(0)})));
    }
  }

  if (!foundTextChild) {
    combined = node.value().value_or(RcString(""));
    // SVG style projection stores its text on the element after the original XML Data children
    // have been consumed. A source edit therefore reparses the element value directly. Retain
    // that value's source span so style focus and reference ropes can still find its rules.
    AddProjectedSourceSegment(sourceMap, node.getValueLocation(), 0, combined.size());
  }
  sourceMap.setCssLength(combined.size());

  return ProjectedStyleContents{std::move(combined), std::move(sourceMap)};
}

std::optional<css::EditedRuleWindow> ParseProjectedStylesheet(
    components::StylesheetComponent& projected, const components::StylesheetComponent& previous,
    ProjectedStyleContents contents, std::span<const xml::XMLSourceDelta> deltas) {
  css::EditedRuleWindow changed{};
  if (ProjectIncrementalStyleEdit(projected, previous, contents.text, contents.map, deltas,
                                  &changed)) {
    projected.importGeneration = previous.importGeneration;
    return changed;
  }
  projected.parseStylesheet(std::string_view(contents.text), std::move(contents.map));
  return std::nullopt;
}

/**
 * Borrow the authored bytes of one parsed rule.
 * @param sheet Owning stylesheet. The returned view aliases `sheet.text` and remains valid only
 *   while that storage is alive and unchanged.
 * @param rule Rule whose local source range is mapped into the stylesheet text.
 * @return Borrowed rule bytes, or an empty view when the retained range is invalid.
 */
std::string_view RuleSourceText(const components::StylesheetComponent& sheet UTILS_LIFETIME_BOUND,
                                const css::SelectorRule& rule) {
  const std::string_view source(sheet.text);
  const auto start = rule.ruleSourceRange.start.offset;
  const auto end = rule.ruleSourceRange.end.offset;
  if (!start || !end || *end <= *start || *end > source.size()) {
    return {};
  }
  return source.substr(*start, *end - *start);
}

bool RuleRetainsSource(const css::SelectorRule& rule) {
  return std::ranges::any_of(rule.declarations, [](const auto& declaration) {
    const std::string_view name(declaration.name);
    return name.starts_with("--") ||
           declaration.variableReferences != css::VariableReferences::None ||
           PropertyRegistry::retainsDeclarationSource(name);
  });
}

/**
 * Trim text-identical rules from both ends of an edited rule window.
 * @param previous Owner of the first returned span.
 * @param projected Owner of the second returned span.
 * @param edit Old and new rule ranges produced by incremental stylesheet parsing.
 * @return Borrowed changed-rule spans. The first remains valid only while
 *   `previous.stylesheet` is alive and unchanged. The second remains valid only while
 *   `projected.stylesheet` is alive and unchanged.
 */
std::pair<std::span<const css::SelectorRule>, std::span<const css::SelectorRule>>
TrimUnchangedWindowRules(const components::StylesheetComponent& previous UTILS_LIFETIME_BOUND,
                         const components::StylesheetComponent& projected UTILS_LIFETIME_BOUND,
                         const css::EditedRuleWindow& edit) {
  auto removed = previous.stylesheet.rules().subspan(edit.oldBegin, edit.oldCount);
  auto added = projected.stylesheet.rules().subspan(edit.newBegin, edit.newCount);
  const auto sameText = [&](const css::SelectorRule& oldRule, const css::SelectorRule& newRule) {
    const auto oldText = RuleSourceText(previous, oldRule);
    return !oldText.empty() && oldText == RuleSourceText(projected, newRule) &&
           (oldRule.ruleSourceRange.start == newRule.ruleSourceRange.start ||
            !RuleRetainsSource(oldRule));
  };
  while (!removed.empty() && !added.empty() && sameText(removed.front(), added.front())) {
    removed = removed.subspan(1);
    added = added.subspan(1);
  }
  while (!removed.empty() && !added.empty() && sameText(removed.back(), added.back())) {
    removed = removed.first(removed.size() - 1);
    added = added.first(added.size() - 1);
  }
  return {removed, added};
}

bool TryNarrowStylesheetEdit(Registry& registry, const components::StylesheetComponent& previous,
                             const components::StylesheetComponent& projected,
                             const css::EditedRuleWindow& edit) {
  if (previous.dependencySummary.usesHas() || projected.dependencySummary.usesHas()) {
    return false;
  }
  // Retained deferred declarations can embed offsets into the original stylesheet.
  const auto oldRules = previous.stylesheet.rules();
  if (previous.text.size() != projected.text.size() &&
      std::ranges::any_of(oldRules.subspan(edit.oldBegin + edit.oldCount), RuleRetainsSource)) {
    return false;
  }
  const auto [removed, added] = TrimUnchangedWindowRules(previous, projected, edit);
  return components::StyleSystem::invalidateStylesheetRules(registry, removed, added,
                                                            components::ApplyLiveStyleUpdate);
}

/// The stylesheet of \p handle if its contents are CSS. The stylesheet of a `<style>` with another
/// type holds no contents, so its bytes are released.
components::StylesheetComponent* FindCssStylesheet(EntityHandle handle) {
  if (!handle.all_of<components::ElementTypeComponent>() ||
      handle.get<components::ElementTypeComponent>().type() != ElementType::Style) {
    return nullptr;
  }

  auto* stylesheet = handle.try_get<components::StylesheetComponent>();
  if (stylesheet != nullptr && !stylesheet->isCssType()) {
    (void)handle.registry()->ctx().get<components::ParsedPayloadResourceBudget>().reserve(
        handle.entity(), 0, components::ParsedPayloadResourceBudget::Category::Stylesheet);
    return nullptr;
  }
  return stylesheet;
}

/// Read the CSS text of \p node, if parsing it fits the limits of the document.
ParseResult<ProjectedStyleContents> ReadStyleWithinLimits(EntityHandle handle,
                                                          const xml::XMLNode& node) {
  auto& context = handle.registry()->ctx();
  auto& budget = context.get<components::ParsedPayloadResourceBudget>();
  const auto counts = CountStyleProjection(
      node, context.get<components::SVGDocumentContext>().maximumContentProjectionChunks);
  if (counts.hasError()) {
    return counts.error();
  }
  const auto [contentBytes, chunkCount] = counts.result();
  const std::optional<std::size_t> projectedSourceBytes =
      ProjectedContentBytes(contentBytes, chunkCount);
  const std::optional<std::size_t> preflightBytes =
      projectedSourceBytes.has_value()
          ? components::ParsedPayloadResourceBudget::estimateStylesheetPreflightBytes(
                contentBytes, *projectedSourceBytes)
          : std::nullopt;
  if (!preflightBytes.has_value() ||
      !budget.canReserve(handle.entity(), *preflightBytes,
                         components::ParsedPayloadResourceBudget::Category::Stylesheet)) {
    budget.recordRejection();
    return StylesheetBudgetError(node);
  }

  auto contents = ReadStyleProjection(node, contentBytes);
  if (contents.hasResult()) {
    contents.result().sourceBytes = *projectedSourceBytes;
  }
  return contents;
}

/// Reserve the bytes that \p projected, parsed from \p sourceBytes of \p node, keeps in memory.
/// They replace the bytes that \p handle had reserved for its stylesheet.
std::optional<ParseDiagnostic> ReserveStylesheet(EntityHandle handle, const xml::XMLNode& node,
                                                 std::size_t sourceBytes,
                                                 const components::StylesheetComponent& projected) {
  auto& budget = handle.registry()->ctx().get<components::ParsedPayloadResourceBudget>();
  const std::optional<std::size_t> retainedBytes = StylesheetPayloadBytes(
      sourceBytes, projected.stylesheet.securityStats(), projected.selectorCacheBytes());
  if (!retainedBytes.has_value()) {
    budget.recordRejection();
    return StylesheetBudgetError(node);
  }
  if (!budget.reserve(handle.entity(), *retainedBytes,
                      components::ParsedPayloadResourceBudget::Category::Stylesheet)) {
    return StylesheetBudgetError(node);
  }
  return std::nullopt;
}

/// Apply a source edit to the stylesheet of \p handle. Only the edited rules are parsed again if
/// \p deltas allow it.
std::optional<ParseDiagnostic> ProjectStyleContents(EntityHandle handle, const xml::XMLNode& node,
                                                    std::span<const xml::XMLSourceDelta> deltas,
                                                    bool* narrowed) {
  components::StylesheetComponent* stylesheet = FindCssStylesheet(handle);
  if (stylesheet == nullptr) {
    return std::nullopt;
  }
  auto contents = ReadStyleWithinLimits(handle, node);
  if (contents.hasError()) {
    return contents.error();
  }

  const std::size_t sourceBytes = contents.result().sourceBytes;
  components::StylesheetComponent projected = stylesheet->withoutContents();
  const auto changed =
      ParseProjectedStylesheet(projected, *stylesheet, std::move(contents.result()), deltas);
  // An edit elsewhere, such as a namespace declaration on an ancestor, can bring the same text
  // here.
  projected.disabled = stylesheet->disabled && projected.text == stylesheet->text;
  if (auto diagnostic = ReserveStylesheet(handle, node, sourceBytes, projected)) {
    return diagnostic;
  }
  // An edit enables a disabled stylesheet, which brings back every rule and not only the edited
  // ones.
  if (narrowed && changed && stylesheet->isActive() == projected.isActive()) {
    *narrowed = TryNarrowStylesheetEdit(*handle.registry(), *stylesheet, projected, *changed);
  }
  *stylesheet = std::move(projected);
  return std::nullopt;
}

/// Parse the whole stylesheet of \p handle, an element that was just built. Programs that never
/// edit the source also link this function, so it must not use the code that updates a stylesheet
/// after an edit.
std::optional<ParseDiagnostic> ParseNewStyleContents(EntityHandle handle,
                                                     const xml::XMLNode& node) {
  components::StylesheetComponent* stylesheet = FindCssStylesheet(handle);
  if (stylesheet == nullptr) {
    return std::nullopt;
  }
  auto contents = ReadStyleWithinLimits(handle, node);
  if (contents.hasError()) {
    return contents.error();
  }

  components::StylesheetComponent projected = stylesheet->withoutContents();
  projected.parseStylesheet(std::string_view(contents.result().text),
                            std::move(contents.result().map));
  if (auto diagnostic = ReserveStylesheet(handle, node, contents.result().sourceBytes, projected)) {
    return diagnostic;
  }
  *stylesheet = std::move(projected);
  return std::nullopt;
}

bool IsAttributeMutation(xml::XMLMutation::Kind kind) {
  return kind == xml::XMLMutation::Kind::AttributeSet ||
         kind == xml::XMLMutation::Kind::AttributeRemoved;
}

/// Keeps the removed nodes of a document while it exists.
struct RetainedNodes {
  explicit RetainedNodes(SVGDocumentHandle documentState)
      : state(std::move(documentState)), deferral(*state) {}

  SVGDocumentHandle state;
  DetachedNodeCollectionDeferral deferral;
};

void FreeRemovedNodes(DocumentState& state) {
  // This never waits. If another thread uses the document now, a later edit frees the nodes.
  if (const std::optional<DocumentWriteAccess> access = state.tryWrite()) {
    if (!state.detachedNodeState().detachedRoots.empty()) {
      components::NodeLifetimeCollector::Collect(state.registry());
    }
  }
}

void InstallRemovedNodeCallbacks(donner::components::TreeMutationContext& treeMutations,
                                 const std::weak_ptr<DocumentState>& weakState) {
  treeMutations.retainRemovedNodes = [weakState]() -> std::shared_ptr<void> {
    SVGDocumentHandle state = weakState.lock();
    return state ? std::make_shared<RetainedNodes>(std::move(state)) : nullptr;
  };
  treeMutations.freeRemovedNodes = [weakState]() {
    if (const SVGDocumentHandle state = weakState.lock()) {
      FreeRemovedNodes(*state);
    }
  };
}

}  // namespace

SVGDocument::SVGDocument(SVGDocumentHandle documentState, Settings settings,
                         EntityHandle ontoEntityHandle)
    : documentState_(std::move(documentState)) {
  Registry& registry = documentState_->registry();
  // A document built on an XML tree takes its source store holder from the XML context now, while
  // this thread is the only one that can reach the registry; see DocumentState::sourceStoreHolder.
  if (const auto* xmlContext = registry.ctx().find<xml::components::XMLDocumentContext>()) {
    documentState_->setSourceStoreHolder(xmlContext->sourceStoreHolder);
  }
  std::shared_ptr<components::DocumentResourceFamilyBudget> resourceFamily =
      settings.resourceFamilyBudget;
  if (!resourceFamily) {
    if (const auto* existing = registry.ctx().find<components::DocumentResourceFamilyContext>()) {
      resourceFamily = existing->budget;
    } else {
      resourceFamily = std::make_shared<components::DocumentResourceFamilyBudget>();
    }
  }
  if (!registry.ctx().contains<components::DocumentResourceFamilyContext>()) {
    registry.ctx().emplace<components::DocumentResourceFamilyContext>(resourceFamily);
  }
  if (!registry.ctx().contains<components::ParsedPayloadResourceBudget>()) {
    registry.ctx().emplace<components::ParsedPayloadResourceBudget>(
        components::ParsedPayloadResourceBudget::Limits{}, resourceFamily);
  }
  // TreeMutationContext is now always installed (XMLDocument's ctor installs the basic-XML
  // defaults when the registry is created via the XML path); on a fresh SVG-only registry we
  // install it here, then override the individual callbacks with the SVG-specific implementations
  // that layer invalidation and lifetime tracking on top of the tree mutations.
  if (!registry.ctx().contains<donner::components::TreeMutationContext>()) {
    registry.ctx().emplace<donner::components::TreeMutationContext>();
  }
  auto& treeMutations = registry.ctx().get<donner::components::TreeMutationContext>();
  treeMutations.insertBefore = components::TreeMutation::InsertBefore;
  treeMutations.appendChild = components::TreeMutation::AppendChild;
  treeMutations.replaceChild = components::TreeMutation::ReplaceChild;
  treeMutations.removeChild = components::TreeMutation::RemoveChild;
  treeMutations.remove = components::TreeMutation::Remove;
  treeMutations.setValue = components::TreeMutation::SetValue;
  InstallRemovedNodeCallbacks(treeMutations, documentState_);
  treeMutations.isRetainedWhenDetached = components::NodeLifetimeCollector::IsRetained;
  // The registry owns this callback, so it must not keep the document alive.
  treeMutations.directChange = [weakState = std::weak_ptr<DocumentState>(documentState_)](
                                   const std::function<void()>& change,
                                   const xml::XMLMutation& mutation) {
    if (SVGDocumentHandle state = weakState.lock()) {
      SVGDocument(std::move(state)).applyDirectXMLChange(change, mutation);
    } else {
      change();
    }
  };

  auto& ctx = registry.ctx().emplace<components::SVGDocumentContext>(
      components::SVGDocumentContext::InternalCtorTag{}, documentState_);
  if (ontoEntityHandle) {
    ctx.rootEntity = SVGSVGElement::CreateOn(ontoEntityHandle, settings.userAgentStylesheet)
                         .unsafeEntityHandle()
                         .entity();
  } else if (!settings.userAgentStylesheet.empty()) {
    DocumentMutationBatch mutation = SVGElement::CreateElementMutationBatch(*this);
    DocumentWriteAccess& access = mutation.access();
    ctx.rootEntity =
        SVGSVGElement::CreateOn(SVGElement::CreateEmptyEntity(access), settings.userAgentStylesheet)
            .unsafeEntityHandle()
            .entity();
  } else {
    ctx.rootEntity = SVGSVGElement::Create(*this).unsafeEntityHandle().entity();
  }
  registry.get_or_emplace<components::NodeLifetimeComponent>(ctx.rootEntity).markAttached();

  components::ResourceManagerContext& resourceCtx =
      registry.ctx().emplace<components::ResourceManagerContext>(registry);
  resourceCtx.setResourceLoader(std::move(settings.resourceLoader));
  resourceCtx.setProcessingMode(settings.processingMode);
  if (settings.svgParseCallback) {
    resourceCtx.setSvgParseCallback(std::move(settings.svgParseCallback));
  }

  registry.ctx().emplace<xml::components::XMLNamespaceContext>(registry);
}

std::optional<SVGDocument::ResourcePolicySnapshot> SVGDocument::resourcePolicySnapshot() const {
  return withReadAccess([&](DocumentReadAccess&) -> std::optional<ResourcePolicySnapshot> {
    const auto& contexts = registry().ctx();
    const auto* resources = contexts.find<components::ResourceManagerContext>();
    const auto* family = contexts.find<components::DocumentResourceFamilyContext>();
    const auto* payload = contexts.find<components::ParsedPayloadResourceBudget>();
    if (!resources || !family || !family->budget || !payload ||
        payload->familyBudget() != family->budget) {
      return std::nullopt;
    }
    return ResourcePolicySnapshot{resources->cacheGeneration(), family->budget,
                                  payload->maximumRetainedBytes()};
  });
}

SVGDocument::SVGDocument() : SVGDocument(Settings()) {}

SVGDocument::SVGDocument(Settings settings)
    : SVGDocument(std::make_shared<DocumentState>(), std::move(settings), EntityHandle()) {}

SVGDocumentMutation::SVGDocumentMutation(SVGDocument document, DocumentWriteAccess& access)
    : document_(std::move(document)), access_(&access) {}

DocumentWriteAccess& SVGDocumentMutation::access() const {
  return *access_;
}

void SVGDocumentMutation::setCanvasSize(int width, int height) {
  document_.setCanvasSize(width, height);
}

void SVGDocumentMutation::useAutomaticCanvasSize() {
  document_.useAutomaticCanvasSize();
}

Expected<void, DomError> SVGDocumentMutation::setAttribute(SVGElement element,
                                                           const xml::XMLQualifiedNameRef& name,
                                                           std::string_view value) {
  return element.setAttribute(name, value);
}

void SVGDocumentMutation::removeAttribute(SVGElement element,
                                          const xml::XMLQualifiedNameRef& name) {
  element.removeAttribute(name);
}

void SVGDocumentMutation::insertBefore(SVGElement parent, const SVGElement& newNode,
                                       std::optional<SVGElement> referenceNode) {
  parent.insertBefore(newNode, std::move(referenceNode));
}

void SVGDocumentMutation::appendChild(SVGElement parent, const SVGElement& child) {
  parent.appendChild(child);
}

void SVGDocumentMutation::replaceChild(SVGElement parent, const SVGElement& newChild,
                                       const SVGElement& oldChild) {
  parent.replaceChild(newChild, oldChild);
}

void SVGDocumentMutation::removeChild(SVGElement parent, const SVGElement& child) {
  parent.removeChild(child);
}

void SVGDocumentMutation::remove(SVGElement element) {
  element.remove();
}

EntityHandle SVGDocument::rootEntityHandle() const {
  DocumentReadAccess access = documentState_->read();
  Registry& registry = access.registry();
  return EntityHandle(registry, registry.ctx().get<components::SVGDocumentContext>().rootEntity);
}

SVGSVGElement SVGDocument::svgElement() const {
  return SVGSVGElement(rootEntityHandle());
}

namespace {

void PrepareRootSizingForCanvas(Registry& registry, bool includePendingFullRestyle = true);
bool HasAuthorStylesheet(const Registry& registry);

}  // namespace

void SVGDocument::setCanvasSize(int width, int height) {
  assert(width > 0 && height > 0);
  DocumentMutationBatch mutation(*documentState_, true);
  DocumentWriteAccess& access = mutation.access();
  Registry& registry = access.registry();
  auto& documentContext = registry.ctx().get<components::SVGDocumentContext>();
  if (documentContext.canvasSize == Vector2i(width, height)) {
    // No-op when the stored explicit canvas size is unchanged: do not
    // invalidate the render tree (that invalidation cascades into a full
    // restyle + render-tree rebuild + full recompose on the next rendered
    // frame) and do not commit a mutation revision. Callers (e.g. per-frame
    // viewport sync) cannot cheaply detect this themselves: the canvasSize()
    // getter returns the *derived* canvas-scaled document size, which does
    // not round-trip with the value stored here.
    PrepareRootSizingForCanvas(registry);
    mutation.cancel();
    return;
  }
  const auto* renderState = registry.ctx().find<components::RenderTreeState>();
  const bool hadPendingFullRestyle =
      renderState && renderState->needsFullStyleRecompute && !renderState->preRenderLayoutCurrent &&
      (HasAuthorStylesheet(registry) ||
       !registry.view<const components::ComputedStyleComponent>().empty());
  components::RenderingContext(registry).invalidateRenderTree();
  documentContext.canvasSize = Vector2i(width, height);
  const bool stylesheetsChanged = components::UpdateStylesheetMedia(registry);
  PrepareRootSizingForCanvas(registry, hadPendingFullRestyle || stylesheetsChanged);
}

namespace {

bool NeedsDeclarativeRenderTreeInvalidation(const Registry& registry) {
  const auto* renderState = registry.ctx().find<components::RenderTreeState>();
  if (renderState == nullptr || !renderState->hasBeenBuilt) {
    return true;
  }
  return components::HasAnimationState(registry);
}

/// Set the document time, so that the next draw decodes the animated image frames for it.
void SetDocumentTime(Registry& registry, double seconds) {
  registry.ctx().get<components::SVGDocumentContext>().documentTime = seconds;
  if (auto* renderState = registry.ctx().find<components::RenderTreeState>()) {
    renderState->imagesAdvancedAheadOfDraw = false;
  }
}

}  // namespace

void SVGDocument::setTime(double seconds) {
  if (!std::isfinite(seconds)) {
    return;
  }
  DocumentMutationBatch mutation(*documentState_, true);
  DocumentWriteAccess& access = mutation.access();
  Registry& registry = access.registry();
  if (registry.ctx().get<components::SVGDocumentContext>().documentTime == seconds) {
    // No-op when the time is unchanged: avoid a spurious render-tree invalidation and mutation
    // revision bump.
    mutation.cancel();
    return;
  }
  SetDocumentTime(registry, seconds);
  if (NeedsDeclarativeRenderTreeInvalidation(registry)) {
    components::RenderingContext(registry).invalidateRenderTree();
  } else {
    components::MarkAnimatedImagesAtTime(registry, seconds);
  }
}

bool SVGDocument::dispatchMouseEvent(EventType type, const SVGElement& target,
                                     std::span<const SVGElement> instancePath) {
  return dispatchAnimationEventImpl(EventTypeName(type), target, eventBubbles(type), instancePath);
}

bool SVGDocument::dispatchAnimationEvent(std::string_view name, const SVGElement& target,
                                         bool bubbles) {
  return dispatchAnimationEventImpl(name, target, bubbles, {});
}

bool SVGDocument::dispatchAnimationEventImpl(std::string_view name, const SVGElement& target,
                                             bool bubbles,
                                             std::span<const SVGElement> instancePath) {
  DocumentMutationBatch mutation(*documentState_, true);
  Registry& registry = mutation.access().registry();
  if (target.handle_.unsafeRegistry() != &registry || instancePath.size() > 128) {
    mutation.cancel();
    return false;
  }
  const EntityHandle handle = target.unsafeEntityHandle();
  if (!handle.valid() ||
      registry.get<components::NodeLifetimeComponent>(handle.entity()).treeState !=
          components::NodeLifetimeComponent::TreeState::Attached ||
      registry.ctx().get<components::ResourceManagerContext>().processingMode() !=
          ProcessingMode::DynamicInteractive) {
    mutation.cancel();
    return false;
  }
  SmallVector<Entity, 8> instanceEntities;
  for (const auto& element : instancePath) {
    if (element.handle_.unsafeRegistry() != &registry) {
      mutation.cancel();
      return false;
    }
    const auto source = element.unsafeEntityHandle();
    if (!source.valid() ||
        registry.get<components::NodeLifetimeComponent>(source.entity()).treeState !=
            components::NodeLifetimeComponent::TreeState::Attached) {
      mutation.cancel();
      return false;
    }
    instanceEntities.push_back(source.entity());
  }
  if (!components::AnimationSystem().dispatchEvent(
          registry, handle.entity(), name, bubbles,
          registry.ctx().get<components::SVGDocumentContext>().documentTime,
          std::span<const Entity>(instanceEntities.data(), instanceEntities.size()))) {
    mutation.cancel();
    return false;
  }
  components::RenderingContext(registry).invalidateRenderTree();
  return true;
}

bool SVGDocument::beginAnimation(const SVGElement& animation, double offset) {
  return scheduleAnimationBoundary(animation, offset, true);
}

bool SVGDocument::endAnimation(const SVGElement& animation, double offset) {
  return scheduleAnimationBoundary(animation, offset, false);
}

namespace {

/// Whether \p name is a `<line>` coordinate, which the generic attribute projection parses into
/// the line's typed state itself.
bool IsLineCoordinate(const SVGElement& element, const xml::XMLQualifiedNameRef& name) {
  return element.type() == ElementType::Line && name.namespacePrefix.empty() &&
         (name.name == "x1" || name.name == "y1" || name.name == "x2" || name.name == "y2");
}

bool IsSeparatedViewBoxElementType(ElementType type) {
  switch (type) {
    case ElementType::SVG:
    case ElementType::Symbol:
    case ElementType::Marker:
    case ElementType::Pattern:
    case ElementType::View: return true;
    default: return false;
  }
}

bool IsSeparatedGeometryElementType(ElementType type) {
  switch (type) {
    case ElementType::Circle:
    case ElementType::Ellipse:
    case ElementType::Rect:
    case ElementType::Line:
    case ElementType::Polyline:
    case ElementType::Polygon:
    case ElementType::Path: return true;
    default: return false;
  }
}

template <std::size_t N>
bool MatchesAttributeName(std::string_view name,
                          const std::array<std::string_view, N>& candidates) {
  return std::find(candidates.begin(), candidates.end(), name) != candidates.end();
}

bool IsSeparatedBoxLengthName(std::string_view name) {
  return MatchesAttributeName(name, std::array<std::string_view, 4>{"x", "y", "width", "height"});
}

bool IsSeparatedViewportOrGeometryAttribute(ElementType type, EntityHandle handle,
                                            std::string_view name) {
  if (name == "points") {
    return type == ElementType::Polygon || type == ElementType::Polyline;
  }
  if (name == "pathLength") {
    return IsSeparatedGeometryElementType(type);
  }
  if (name == "viewBox") {
    return IsSeparatedViewBoxElementType(type);
  }
  if (name == "preserveAspectRatio") {
    return IsSeparatedViewBoxElementType(type) || type == ElementType::Image ||
           type == ElementType::FeImage;
  }
  return IsSeparatedBoxLengthName(name) &&
         handle.any_of<components::SizedElementComponent, components::PatternComponent,
                       components::MaskComponent, components::FilterComponent>();
}

bool IsSeparatedGradientOrPaintAttribute(EntityHandle handle, std::string_view name) {
  if (handle.all_of<components::LinearGradientComponent>() &&
      MatchesAttributeName(name, std::array<std::string_view, 4>{"x1", "y1", "x2", "y2"})) {
    return true;
  }
  if (handle.all_of<components::RadialGradientComponent>() &&
      MatchesAttributeName(name,
                           std::array<std::string_view, 6>{"cx", "cy", "r", "fx", "fy", "fr"})) {
    return true;
  }
  if (handle.all_of<components::GradientComponent>() &&
      MatchesAttributeName(name,
                           std::array<std::string_view, 2>{"gradientUnits", "spreadMethod"})) {
    return true;
  }
  return (handle.all_of<components::StopComponent>() && name == "offset") ||
         (handle.all_of<components::ClipPathComponent>() && name == "clipPathUnits");
}

bool IsSeparatedContainerOrMarkerAttribute(EntityHandle handle, std::string_view name) {
  if (handle.all_of<components::PatternComponent>() &&
      MatchesAttributeName(
          name, std::array<std::string_view, 2>{"patternUnits", "patternContentUnits"})) {
    return true;
  }
  if (handle.all_of<components::MaskComponent>() &&
      MatchesAttributeName(name,
                           std::array<std::string_view, 2>{"maskUnits", "maskContentUnits"})) {
    return true;
  }
  if (handle.all_of<components::SymbolComponent>() &&
      MatchesAttributeName(name, std::array<std::string_view, 2>{"refX", "refY"})) {
    return true;
  }
  return handle.all_of<components::MarkerComponent>() &&
         MatchesAttributeName(name, std::array<std::string_view, 2>{"markerUnits", "orient"});
}

/// Whether \p handle has \p Component and \p name is one of \p names.
template <typename Component>
bool HasNamedParameter(EntityHandle handle, std::string_view name,
                       std::initializer_list<std::string_view> names) {
  return handle.all_of<Component>() && std::find(names.begin(), names.end(), name) != names.end();
}

/// Whether \p name is a parameter of a primitive that combines or maps colors that animation stores
/// separately.
bool IsSeparatedColorFilterParameter(EntityHandle handle, std::string_view name) {
  return HasNamedParameter<components::FEBlendComponent>(handle, name, {"mode"}) ||
         HasNamedParameter<components::FECompositeComponent>(
             handle, name, {"operator", "k1", "k2", "k3", "k4"}) ||
         HasNamedParameter<components::FEColorMatrixComponent>(handle, name, {"type", "values"}) ||
         HasNamedParameter<components::FEFuncComponent>(
             handle, name,
             {"type", "tableValues", "slope", "intercept", "amplitude", "exponent", "offset"}) ||
         HasNamedParameter<components::FEMergeNodeComponent>(handle, name, {"in"});
}

/// Whether \p name is a parameter of a primitive that moves, samples or generates pixels that
/// animation stores separately.
bool IsSeparatedSamplingFilterParameter(EntityHandle handle, std::string_view name) {
  return HasNamedParameter<components::FEGaussianBlurComponent>(handle, name,
                                                                {"stdDeviation", "edgeMode"}) ||
         HasNamedParameter<components::FEOffsetComponent>(handle, name, {"dx", "dy"}) ||
         HasNamedParameter<components::FEConvolveMatrixComponent>(
             handle, name,
             {"order", "kernelMatrix", "divisor", "bias", "targetX", "targetY", "edgeMode",
              "preserveAlpha"}) ||
         HasNamedParameter<components::FEDisplacementMapComponent>(
             handle, name, {"scale", "xChannelSelector", "yChannelSelector"}) ||
         HasNamedParameter<components::FEDropShadowComponent>(handle, name,
                                                              {"dx", "dy", "stdDeviation"}) ||
         HasNamedParameter<components::FEMorphologyComponent>(handle, name,
                                                              {"operator", "radius"}) ||
         HasNamedParameter<components::FETurbulenceComponent>(
             handle, name, {"type", "baseFrequency", "numOctaves", "seed", "stitchTiles"});
}

/// Whether \p name is a parameter of a lighting primitive or light source that animation stores
/// separately.
bool IsSeparatedLightingFilterParameter(EntityHandle handle, std::string_view name) {
  return HasNamedParameter<components::FEDiffuseLightingComponent>(
             handle, name, {"surfaceScale", "diffuseConstant"}) ||
         HasNamedParameter<components::FESpecularLightingComponent>(
             handle, name, {"surfaceScale", "specularConstant", "specularExponent"}) ||
         HasNamedParameter<components::LightSourceComponent>(
             handle, name,
             {"azimuth", "elevation", "x", "y", "z", "pointsAtX", "pointsAtY", "pointsAtZ",
              "specularExponent", "limitingConeAngle"});
}

bool IsSeparatedFilterAttribute(EntityHandle handle, std::string_view name) {
  if (handle.all_of<components::FilterComponent>() &&
      MatchesAttributeName(name,
                           std::array<std::string_view, 2>{"filterUnits", "primitiveUnits"})) {
    return true;
  }
  if (handle.all_of<components::FilterPrimitiveComponent>() &&
      MatchesAttributeName(name, std::array<std::string_view, 3>{"result", "in", "in2"})) {
    return true;
  }
  return IsSeparatedColorFilterParameter(handle, name) ||
         IsSeparatedSamplingFilterParameter(handle, name) ||
         IsSeparatedLightingFilterParameter(handle, name);
}

bool IsSeparatedTextAttribute(EntityHandle handle, std::string_view name) {
  if (handle.all_of<components::TextComponent>() && name == "lengthAdjust") {
    return true;
  }
  // Text on a path ignores the positioning attributes, so an animation of one stores no value.
  return handle.all_of<components::TextPathComponent>() &&
         MatchesAttributeName(name,
                              std::array<std::string_view, 5>{"x", "y", "dx", "dy", "rotate"});
}

/// Whether an active SMIL animation of \p name on \p element leaves the authored typed component
/// alone, because its override is stored in a dedicated presentation component or has no effect.
/// Edits during playback update the authored typed component immediately instead of waiting for
/// animation teardown. Attributes sampled for each use, such as a marker's `refX`, need no entry:
/// they are never stored as an override.
bool UsesSeparatedAnimationGeometry(const SVGElement& element,
                                    const xml::XMLQualifiedNameRef& name) {
  if (!name.namespacePrefix.empty()) {
    return false;
  }
  const EntityHandle handle = element.entityHandle();
  return IsSeparatedViewportOrGeometryAttribute(element.type(), handle, name.name) ||
         IsSeparatedGradientOrPaintAttribute(handle, name.name) ||
         IsSeparatedContainerOrMarkerAttribute(handle, name.name) ||
         IsSeparatedFilterAttribute(handle, name.name) ||
         IsSeparatedTextAttribute(handle, name.name);
}

/// Whether \p name changes how a `<textPath>` \p element places its text along the path.
bool IsTextPathGeometryAttribute(const SVGElement& element, const xml::XMLQualifiedNameRef& name) {
  return element.type() == ElementType::TextPath && name.namespacePrefix.empty() &&
         MatchesAttributeName(name.name,
                              std::array<std::string_view, 4>{"side", "method", "spacing", "path"});
}

/// Whether an edit of \p name may change typed state the generic attribute projection does not
/// derive. `id`, `class`, `style` and `<line>` coordinates are handled by that projection. While an
/// animation overrides an in-place attribute, the animation owns its typed state and applies the
/// edited value as the new base once the animation no longer overrides it. References and text path
/// attributes are the exception: every edit first restores the authored value, which the edited
/// value then replaces.
bool HasTypedStateToReapply(const SVGElement& element, const xml::XMLQualifiedNameRef& name) {
  if (name == xml::XMLQualifiedNameRef("id") || name == xml::XMLQualifiedNameRef("class") ||
      name == xml::XMLQualifiedNameRef("style") || IsLineCoordinate(element, name)) {
    return false;
  }
  if (UsesSeparatedAnimationGeometry(element, name) || name == xml::XMLQualifiedNameRef("href") ||
      name == xml::XMLQualifiedNameRef("xlink", "href") ||
      IsTextPathGeometryAttribute(element, name)) {
    return true;
  }
  const auto* animated = element.entityHandle().try_get<components::AnimatedValuesComponent>();
  return animated == nullptr || !animated->overrides.contains(name.toString());
}

/// Drops the computed graph of the filter that owns \p element and invalidates the render tree,
/// since a computed filter graph otherwise survives into later frames.
void DropComputedFilterGraph(Registry& registry, const SVGElement& element) {
  std::optional<SVGElement> owner = element;
  while (owner.has_value() && owner->type() != ElementType::Filter) {
    owner = owner->parentElement();
  }
  if (owner.has_value()) {
    owner->entityHandle().remove<components::ComputedFilterComponent>();
  }
  components::RenderingContext(registry).invalidateRenderTree();
}

/// Invokes the document's typed-attribute reapplier, falling back to the process-wide default
/// registered by `//donner/svg/parser` if the document was constructed before static registration
/// completed. Returns `std::nullopt` if no reapplier is registered.
std::optional<components::TypedAttributeEdit> InvokeTypedAttributeReapplier(
    const components::SVGDocumentContext& context, std::string_view source,
    const SVGElement& element, const xml::XMLQualifiedNameRef& name) {
  if (context.reapplyTypedAttribute) {
    return context.reapplyTypedAttribute(source, element, name);
  }
  if (const auto defaultReapply =
          components::SVGDocumentContext::DefaultTypedAttributeReapplier()) {
    return defaultReapply(source, element, name);
  }
  return std::nullopt;
}

/// Gives a `<pattern>` tile length edited while an animation overrides it the precedence of an
/// attribute, below author rules. The attribute parser stores it through the typed setter, whose
/// override precedence is meant for values set from C++.
void DemoteEditedPatternLength(EntityHandle handle, const xml::XMLQualifiedNameRef& name) {
  const auto* animated = handle.try_get<components::AnimatedValuesComponent>();
  auto* pattern = handle.try_get<components::PatternComponent>();
  if (!pattern || !animated || !animated->overrides.contains(name.toString())) {
    return;
  }
  using Properties = components::SizedElementProperties;
  for (const auto field :
       {&Properties::x, &Properties::y, &Properties::width, &Properties::height}) {
    auto& property = pattern->sizeProperties.*field;
    if (property.name == std::string_view(name.name)) {
      property.specificity = css::Specificity();
    }
  }
}

/**
 * Re-derives the typed state of an element's attribute after it was set or removed, with the same
 * per-element-type attribute parser that built the document, so that the element's type-specific
 * attributes, such as a marker's `refX` or a polyline's `points`, reach the next frame as the typed
 * setters do. The generic attribute projection stores these attributes without interpreting them.
 * For an attribute of a filter element, this also drops the owning filter's computed graph and
 * invalidates the render tree, since a computed filter graph otherwise survives into later frames.
 *
 * @param source Current document source.
 * @param element The edited element.
 * @param name The attribute that was set or removed.
 * @return The attribute's parse error or warning, if any.
 */
std::optional<ParseDiagnostic> ReapplyTypedAttribute(std::string_view source,
                                                     const SVGElement& element,
                                                     const xml::XMLQualifiedNameRef& name) {
  if (!HasTypedStateToReapply(element, name)) {
    return std::nullopt;
  }
  const bool filterFamily = IsFilterElementFamily(element.type());
  Registry& registry = *element.entityHandle().registry();
  const auto& documentContext = registry.ctx().get<components::SVGDocumentContext>();
  std::optional<components::TypedAttributeEdit> edit =
      InvokeTypedAttributeReapplier(documentContext, source, element, name);
  if (!edit.has_value()) {
    if (!filterFamily) {
      return std::nullopt;
    }
    return ParseDiagnostic::Warning(
        RcString("Attribute '" + name.toString() +
                 "' was stored but not applied: typed attribute reapplication requires the SVG "
                 "parser"),
        FileOffset::Offset(0));
  }
  if (!edit->typed) {
    return std::nullopt;
  }
  DemoteEditedPatternLength(element.entityHandle(), name);
  if (filterFamily) {
    DropComputedFilterGraph(registry, element);
  }
  return std::move(edit->diagnostic);
}

bool IsAttachedAnimation(EntityHandle handle) {
  return handle.valid() && handle.all_of<components::AnimationTimingComponent>() &&
         handle.get<components::NodeLifetimeComponent>().treeState ==
             components::NodeLifetimeComponent::TreeState::Attached;
}

bool RecordAnimationBoundary(components::AnimationStateComponent* state, bool begin, double time) {
  if (!state || !components::InsertAnimationInstance(
                    begin ? state->eventBeginTimes : state->eventEndTimes, time)) {
    return false;
  }
  // An end that ended no interval came before this begin, and must not end the new interval.
  if (begin && std::ranges::find(state->intervals, time, &components::AnimationInterval::end) ==
                   state->intervals.end()) {
    std::erase(state->eventEndTimes, time);
  }
  return true;
}

bool ValidAnimationRepeatStep(double index, double time, double previous, std::size_t steps) {
  return std::isfinite(index) && index < 9007199254740992.0 && time > previous && steps <= 4096;
}

class AnimationEventCollector {
public:
  AnimationEventCollector(double from, double to) : from_(from), to_(to) {}

  bool interval(const SVGElement& animation, const components::AnimationInterval& interval,
                double duration) {
    return add(animation, SVGAnimationEvent::Type::Begin, interval.begin) &&
           add(animation, SVGAnimationEvent::Type::End, interval.end) &&
           repeats(animation, interval, duration);
  }

  SVGAnimationEventBatch finish() {
    std::stable_sort(events_.begin(), events_.end(),
                     [](const auto& a, const auto& b) { return a.time < b.time; });
    return {std::move(events_), true};
  }

private:
  bool add(const SVGElement& animation, SVGAnimationEvent::Type type, double time,
           uint64_t repeat = 0) {
    if (time <= from_ || time > to_ || !std::isfinite(time)) {
      return true;
    }
    if (events_.size() >= 4096) {
      return false;
    }
    events_.push_back({animation, type, time, repeat});
    return true;
  }

  bool repeats(const SVGElement& animation, const components::AnimationInterval& interval,
               double duration) {
    if (!(duration > 0) || !std::isfinite(duration) || to_ <= interval.begin) {
      return true;
    }
    const double end = std::min(interval.end, interval.begin + interval.repeatDuration);
    if (from_ >= end) {
      return true;
    }
    double index = std::max(1.0, std::floor((from_ - interval.begin) / duration) + 1);
    if (!std::isfinite(index) || index >= 9007199254740992.0) {
      return false;
    }
    double previous = from_;
    std::size_t steps = 0;
    for (double time = interval.begin + index * duration; time <= to_ && time < end;
         time = interval.begin + (++index) * duration) {
      if (!ValidAnimationRepeatStep(index, time, previous, ++steps) ||
          !add(animation, SVGAnimationEvent::Type::Repeat, time, static_cast<uint64_t>(index))) {
        return false;
      }
      previous = time;
    }
    return true;
  }

  double from_;
  double to_;
  std::vector<SVGAnimationEvent> events_;
};

}  // namespace

bool SVGDocument::scheduleAnimationBoundary(const SVGElement& animation, double offset,
                                            bool begin) {
  DocumentMutationBatch mutation(*documentState_, true);
  Registry& registry = mutation.access().registry();
  if (!std::isfinite(offset) || animation.handle_.unsafeRegistry() != &registry ||
      registry.ctx().get<components::ResourceManagerContext>().processingMode() !=
          ProcessingMode::DynamicInteractive) {
    mutation.cancel();
    return false;
  }
  const EntityHandle handle = animation.unsafeEntityHandle();
  if (!IsAttachedAnimation(handle)) {
    mutation.cancel();
    return false;
  }
  const double time = registry.ctx().get<components::SVGDocumentContext>().documentTime;
  const auto animations = components::CollectAnimationEntities(
      registry, components::AnimationCollectionMode::DiscardExcludedState);
  if (std::find(animations.begin(), animations.end(), handle.entity()) == animations.end() ||
      !components::ResolveAnimationTimeline(registry, animations, time, time + offset)) {
    mutation.cancel();
    return false;
  }
  auto* state = registry.try_get<components::AnimationStateComponent>(handle.entity());
  if (!RecordAnimationBoundary(state, begin, time + offset)) {
    mutation.cancel();
    return false;
  }
  components::RenderingContext(registry).invalidateRenderTree();
  return true;
}

SVGAnimationEventBatch SVGDocument::animationEvents(double from, double to) {
  if (!std::isfinite(from) || !std::isfinite(to) || from > to) {
    return {{}, false};
  }
  DocumentWriteAccess access = documentState_->write();
  Registry& registry = access.registry();
  if (registry.ctx().get<components::ResourceManagerContext>().processingMode() ==
      ProcessingMode::SecureStatic) {
    return {};
  }
  const auto animations = components::CollectAnimationEntities(
      registry, components::AnimationCollectionMode::DiscardExcludedState);
  if (!components::ResolveAnimationTimeline(
          registry, animations, registry.ctx().get<components::SVGDocumentContext>().documentTime,
          to)) {
    return {{}, false};
  }
  AnimationEventCollector collector(from, to);
  for (Entity entity : animations) {
    const auto& state = registry.get<components::AnimationStateComponent>(entity);
    for (const auto& interval : state.intervals) {
      if (!collector.interval(SVGElement::CreateFromEntityHandle(EntityHandle(registry, entity)),
                              interval, state.simpleDuration)) {
        return {{}, false};
      }
    }
  }
  return collector.finish();
}

void SVGDocument::restartAnimations() {
  DocumentMutationBatch mutation(*documentState_, true);
  Registry& registry = mutation.access().registry();
  registry.clear<components::AnimationStateComponent>();
  SetDocumentTime(registry, 0.0);
  if (NeedsDeclarativeRenderTreeInvalidation(registry)) {
    components::RenderingContext(registry).invalidateRenderTree();
  } else {
    components::RestartAnimatedImages(registry);
  }
}

double SVGDocument::currentTime() const {
  DocumentReadAccess access = documentState_->read();
  return access.registry().ctx().get<components::SVGDocumentContext>().documentTime;
}

Transform2d SVGDocument::canvasFromDocumentTransform() const {
  DocumentReadAccess access = documentState_->read();
  return components::LayoutSystem().getCanvasFromDocumentTransform(access.registry());
}

void SVGDocument::setCurrentView(std::string_view id) {
  DocumentMutationBatch mutation(*documentState_, true);
  DocumentWriteAccess& access = mutation.access();
  Registry& registry = access.registry();
  auto& documentContext = registry.ctx().get<components::SVGDocumentContext>();
  if (documentContext.currentViewId == id) {
    mutation.cancel();
    return;
  }
  documentContext.currentViewId = RcString(id);
  components::UpdateCurrentView(registry, documentContext.currentViewId);
  components::LayoutSystem().invalidateCanvasTransform(registry);
}

RcString SVGDocument::currentView() const {
  DocumentReadAccess access = documentState_->read();
  return access.registry().ctx().get<components::SVGDocumentContext>().currentViewId;
}

void SVGDocument::setUserLanguages(std::vector<RcString> languages) {
  DocumentMutationBatch mutation(*documentState_, true);
  DocumentWriteAccess& access = mutation.access();
  Registry& registry = access.registry();
  auto& documentContext = registry.ctx().get<components::SVGDocumentContext>();
  if (documentContext.userLanguages == languages) {
    mutation.cancel();
    return;
  }
  // Changing the language list changes which conditional-processing branches render, so the render
  // tree (and any downstream text layout) must be rebuilt.
  components::RenderingContext(registry).invalidateRenderTree();
  documentContext.userLanguages = std::move(languages);
}

std::vector<RcString> SVGDocument::userLanguages() const {
  DocumentReadAccess access = documentState_->read();
  return access.registry().ctx().get<components::SVGDocumentContext>().userLanguages;
}

void SVGDocument::setSupportedExtensions(std::vector<RcString> extensions) {
  extensions = components::NormalizeSupportedExtensions(std::move(extensions));
  DocumentMutationBatch mutation(*documentState_, true);
  DocumentWriteAccess& access = mutation.access();
  Registry& registry = access.registry();
  auto& documentContext = registry.ctx().get<components::SVGDocumentContext>();
  if (documentContext.supportedExtensions == extensions) {
    mutation.cancel();
    return;
  }
  // Changing the declared extensions changes which conditional-processing branches render, the
  // same render-tree rebuild a language change needs.
  components::RenderingContext(registry).invalidateRenderTree();
  documentContext.supportedExtensions = std::move(extensions);
}

std::vector<RcString> SVGDocument::supportedExtensions() const {
  DocumentReadAccess access = documentState_->read();
  return access.registry().ctx().get<components::SVGDocumentContext>().supportedExtensions;
}

void SVGDocument::useAutomaticCanvasSize() {
  DocumentMutationBatch mutation(*documentState_, true);
  DocumentWriteAccess& access = mutation.access();
  Registry& registry = access.registry();
  components::RenderingContext(registry).invalidateRenderTree();
  registry.ctx().get<components::SVGDocumentContext>().canvasSize = std::nullopt;
  std::ignore = components::UpdateStylesheetMedia(registry);
}

void SVGDocument::setMediaSettings(const css::MediaSettings& settings) {
  DocumentMutationBatch mutation(*documentState_, true);
  Registry& registry = mutation.access().registry();
  const auto& documentContext = registry.ctx().get<components::SVGDocumentContext>();
  css::MediaSettings usedSettings = settings;
  if (!(usedSettings.resolution > 0.0)) {
    usedSettings.resolution = css::MediaSettings().resolution;
  }
  if (documentContext.mediaSettings == usedSettings) {
    mutation.cancel();
    return;
  }
  // The images and external documents drawn by this one can depend on the settings even if its own
  // stylesheets do not.
  components::RenderingContext renderingContext(registry);
  renderingContext.setMedia(usedSettings, documentContext.mediaViewport);
  renderingContext.invalidateRenderTree();
}

css::MediaSettings SVGDocument::mediaSettings() const {
  DocumentReadAccess access = documentState_->read();
  return access.registry().ctx().get<components::SVGDocumentContext>().mediaSettings;
}

namespace {

bool OptionalLengthNeedsRootStyle(const std::optional<Lengthd>& length) {
  if (!length.has_value()) {
    return false;
  }
  return length->usesFontMetricUnit() || length->unit == Lengthd::Unit::Em ||
         length->unit == Lengthd::Unit::Rem || length->hasMathExpr();
}

bool RootSvgNeedsFontMetrics(Registry& registry) {
  return components::LayoutSystem().rootSizeUsesFontMetricUnits(registry);
}

bool HasPendingRootLayout(const Registry& registry) {
  const auto* state = registry.ctx().find<components::RenderTreeState>();
  return state && state->needsFullStyleRecompute && !state->preRenderLayoutCurrent;
}

bool HasAuthorStylesheet(const Registry& registry) {
  for (const auto& stylesheet : registry.view<const components::StylesheetComponent>().each()) {
    if (!std::get<1>(stylesheet).isUserAgentStylesheet) {
      return true;
    }
  }
  return false;
}

bool PendingRootLayoutNeedsPreparation(const Registry& registry, bool includePendingFullRestyle) {
  return includePendingFullRestyle && HasPendingRootLayout(registry) &&
         (HasAuthorStylesheet(registry) ||
          !registry.view<const components::ComputedStyleComponent>().empty());
}

bool RootSvgNeedsStyleComputation(const Registry& registry, bool includePendingFullRestyle = true) {
  if (PendingRootLayoutNeedsPreparation(registry, includePendingFullRestyle)) {
    // A fixed canvas still fits the document's intrinsic aspect ratio.
    return true;
  }
  const auto& ctx = registry.ctx().get<components::SVGDocumentContext>();
  if (registry.all_of<components::ComputedStyleComponent>(ctx.rootEntity)) {
    return false;
  }
  if (const auto* style = registry.try_get<components::StyleComponent>(ctx.rootEntity)) {
    const auto& unparsed = style->properties().unparsedProperties;
    if (unparsed.contains(RcString("width")) || unparsed.contains(RcString("height"))) {
      return true;
    }
  }
  if (HasAuthorStylesheet(registry)) {
    return true;
  }
  if (!registry.all_of<components::SizedElementComponent>(ctx.rootEntity)) {
    return false;
  }
  const components::SizedElementProperties properties =
      components::PresentedSizedElementProperties(registry, ctx.rootEntity);
  return OptionalLengthNeedsRootStyle(properties.width.get()) ||
         OptionalLengthNeedsRootStyle(properties.height.get());
}

void PrepareRootSizingForCanvas(Registry& registry, bool includePendingFullRestyle) {
  if (RootSvgNeedsStyleComputation(registry, includePendingFullRestyle)) {
    if (includePendingFullRestyle) {
      components::LayoutSystem::preparePendingLayoutForPublicQuery(registry);
    }
    ParseWarningSink disabledSink = ParseWarningSink::Disabled();
    std::ignore = components::StyleSystem().computeStyle(
        EntityHandle(registry, registry.ctx().get<components::SVGDocumentContext>().rootEntity),
        disabledSink);
  }
  if (RootSvgNeedsFontMetrics(registry) && !registry.ctx().contains<FontMetricsProvider>()) {
    TextEngine::ensureDocumentFontsPrepared(registry);
  }
}

}  // namespace

Vector2i SVGDocument::canvasSize() const {
  DocumentReadAccess readAccess = documentState_->read();
  components::LayoutSystem layout;
  if (const auto cached = layout.cachedCanvasScaledDocumentSize(readAccess.registry())) {
    return *cached;
  }
  const bool needsStyle = RootSvgNeedsStyleComputation(readAccess.registry());
  const bool needsFontMetrics = !needsStyle && RootSvgNeedsFontMetrics(readAccess.registry()) &&
                                !readAccess.registry().ctx().contains<FontMetricsProvider>();
  if (needsStyle || needsFontMetrics) {
    if (auto writeAccess = readAccess.tryUpgrade()) {
      Registry& registry = writeAccess->registry();
      PrepareRootSizingForCanvas(registry);
      return layout.calculateCanvasScaledDocumentSize(
          registry, components::LayoutSystem::InvalidSizeBehavior::ReturnDefault,
          /*allowMutation=*/true);
    }
  }
  return layout.calculateCanvasScaledDocumentSize(
      readAccess.registry(), components::LayoutSystem::InvalidSizeBehavior::ReturnDefault,
      /*allowMutation=*/false);
}

std::optional<Vector2i> SVGDocument::canvasSizeOverride() const {
  DocumentReadAccess access = documentState_->read();
  return access.registry().ctx().get<components::SVGDocumentContext>().canvasSize;
}

bool SVGDocument::operator==(const SVGDocument& other) const {
  return documentState_ == other.documentState_;
}

bool SVGDocument::hasPendingRenderInvalidation() const {
  [[maybe_unused]] DocumentReadAccess access = readAccess();
  const Registry& registry = documentState_->registry();
  const auto* state = registry.ctx().find<components::RenderTreeState>();
  if (state == nullptr || !state->hasBeenBuilt) {
    return false;
  }

  const auto dirtyView = registry.view<const components::DirtyFlagsComponent>();
  if (dirtyView.begin() != dirtyView.end()) {
    return true;
  }
  return state->hasUnrenderedChanges || state->needsFullRebuild || state->needsFullStyleRecompute ||
         state->needsInstanceRebuild;
}

std::size_t SVGDocument::elementCount() const {
  return withReadAccess([](DocumentReadAccess& access) {
    return access.registry().storage<components::ElementTypeComponent>().size();
  });
}

namespace {

static_assert(components::kMaximumFontChildDocuments ==
              components::SubDocumentCache::Limits{}.maximumDocuments);

struct FontRefreshTraversal {
  std::unordered_set<const DocumentState*> active;
  std::unordered_map<const DocumentState*, bool> refreshed;
  components::FontResourceGraphCache cache;
  explicit FontRefreshTraversal(components::FontResourceGraphCache::Stats& stats) : cache(&stats) {}
};

bool RefreshDocumentFonts(SVGDocument& document, FontRefreshTraversal& traversal);

bool UpdateChildFontSnapshot(SVGDocument& nested, components::ChildFontPaintDependencies& child,
                             FontRefreshTraversal& traversal) {
  const auto childAccess = nested.readAccess();
  const auto childHandle = nested.handle();
  auto collection = traversal.cache.collect(childHandle, child.target);
  auto rendered = traversal.cache.collect(childHandle, child.target,
                                          components::FontResourceGraph::Purpose::RenderedFrame);
  const uint64_t revision = nested.fontResourceRevision();
  // A child registry may serve several different referenced subtrees. Its global revision
  // alone does not make every host's pixels stale; compare the faces that this target used.
  const bool changed = child.fontDependencies != collection.dependencies ||
                       child.needsRender != collection.needsRender ||
                       child.resourceLimit != collection.resourceLimit ||
                       child.renderedFontDependencies != rendered.dependencies ||
                       child.renderedNeedsRender != rendered.needsRender ||
                       child.renderedResourceLimit != rendered.resourceLimit;
  child.renderedFontDependencies = std::move(rendered.dependencies);
  child.renderedNeedsRender = rendered.needsRender;
  child.renderedResourceLimit = rendered.resourceLimit;
  child.fontDependencies = std::move(collection.dependencies);
  child.fontResourceRevision = revision;
  child.needsRender = collection.needsRender;
  child.resourceLimit = collection.resourceLimit;
  return changed;
}

bool RefreshChildFontResource(components::ChildFontPaintDependencies& child,
                              FontRefreshTraversal& traversal) {
  const auto childHandle = child.document.lock();
  if (!childHandle || traversal.active.contains(childHandle.get()) ||
      (!traversal.refreshed.contains(childHandle.get()) &&
       traversal.refreshed.size() + traversal.active.size() >=
           components::kMaximumFontChildDocuments + 1)) {
    const bool changed = !child.resourceLimit;
    child.resourceLimit = true;
    return changed;
  }
  SVGDocument nested = SVGDocument::CreateFromHandle(childHandle);
  if (!traversal.refreshed.contains(childHandle.get())) {
    RefreshDocumentFonts(nested, traversal);
  }
  if (!traversal.refreshed.at(childHandle.get())) {
    return false;
  }
  return UpdateChildFontSnapshot(nested, child, traversal);
}

std::vector<Entity> RefreshChildFontResources(Registry& registry, FontRefreshTraversal& traversal) {
  std::vector<Entity> changedOwners;
  // Child documents persist in the source cache; a fresh facade must not hide their pending
  // layouts. Resolve each shared child once, then update every parent rendering host that uses it.
  for (auto view = registry.view<components::FontPaintDependenciesComponent>();
       const Entity host : view) {
    auto& paint = view.get<components::FontPaintDependenciesComponent>(host);
    bool hostChanged = false;
    for (auto& child : paint.children) {
      hostChanged |= RefreshChildFontResource(child, traversal);
    }
    if (hostChanged) {
      registry.get_or_emplace<components::DirtyFlagsComponent>(host).mark(
          components::DirtyFlagsComponent::Paint | components::DirtyFlagsComponent::Filter |
          components::DirtyFlagsComponent::RenderInstance);
      changedOwners.push_back(host);
    }
  }
  return changedOwners;
}

bool RefreshOwnFontResources(Registry& registry, std::vector<Entity>& changedOwners) {
  bool readinessChanged = false;
  auto* engine = registry.ctx().find<TextEngine>();
  if (!changedOwners.empty() || (engine && engine->needsFontResourceRefresh())) {
    if (engine && engine->needsFontResourceRefresh()) {
      const auto* manager = registry.ctx().find<FontManager>();
      const auto before = manager ? manager->faceDependencies() : std::vector<FontFaceDependency>();
      auto changed = engine->refreshFontResources();
      changedOwners.insert(changedOwners.end(), changed.begin(), changed.end());
      readinessChanged = manager && before != manager->faceDependencies();
    }
    components::InvalidateFontResourcePreparation(registry);
  }
  return readinessChanged;
}

bool RefreshDocumentFonts(SVGDocument& document, FontRefreshTraversal& traversal) {
  const auto handle = document.handle();
  if (traversal.refreshed.contains(handle.get())) {
    return traversal.refreshed.at(handle.get());
  }
  traversal.active.insert(handle.get());
  const auto access = document.writeAccess();
  Registry& registry = access.registry();
  traversal.cache.preserveBeforeRefresh(handle);
  std::vector<Entity> changedOwners = RefreshChildFontResources(registry, traversal);
  const bool readinessChanged = RefreshOwnFontResources(registry, changedOwners);
  traversal.cache.finishRefresh(handle, changedOwners);
  traversal.active.erase(handle.get());
  const bool changed = !changedOwners.empty() || readinessChanged;
  traversal.refreshed.emplace(handle.get(), changed);
  return changed;
}

bool HasChildFontResourceLimit(const Registry& registry) {
  for (const auto& [entity, paint] :
       registry.view<const components::FontPaintDependenciesComponent>().each()) {
    if (paint.resourceLimit || std::any_of(paint.children.begin(), paint.children.end(),
                                           [](const auto& child) { return child.resourceLimit; })) {
      return true;
    }
  }
  return false;
}

bool HasPendingChildFonts(const Registry& registry) {
  for (const auto& [entity, paint] :
       registry.view<const components::FontPaintDependenciesComponent>().each()) {
    if (paint.resourceLimit) {
      return true;
    }
    for (const auto& child : paint.children) {
      if (child.resourceLimit || child.needsRender || child.document.expired() ||
          std::any_of(child.fontDependencies.begin(), child.fontDependencies.end(),
                      [](const auto& face) { return face.state != FontFaceLoadState::Loaded; })) {
        return true;
      }
    }
  }
  return false;
}

}  // namespace

bool SVGDocument::refreshFontResources() {
  // The caller owns the idle adoption boundary. This does not publish staged global bytes and
  // must not run concurrently with main-document or preview rendering.
  const auto access = writeAccess();
  auto& stats = access.registry().ctx().emplace<components::FontResourceGraphCache::Stats>();
  stats = {};
  FontRefreshTraversal traversal(stats);
  return RefreshDocumentFonts(*this, traversal);
}

uint64_t SVGDocument::fontResourceRevision() const {
  [[maybe_unused]] DocumentReadAccess access = readAccess();
  const auto* manager = documentState_->registry().ctx().find<FontManager>();
  return manager ? manager->fontResourceRevision() : 0;
}

bool SVGDocument::fontResourcesExceeded() const {
  [[maybe_unused]] DocumentReadAccess access = readAccess();
  const auto* manager = documentState_->registry().ctx().find<FontManager>();
  const auto* work =
      documentState_->registry().ctx().find<components::FontResourceGraphCache::Stats>();
  return (manager && manager->fontDependenciesOverflowed()) || (work && work->resourceLimit) ||
         HasChildFontResourceLimit(documentState_->registry());
}

bool SVGDocument::hasUnresolvedFontResources() const {
  [[maybe_unused]] DocumentReadAccess access = readAccess();
  const auto* manager = documentState_->registry().ctx().find<FontManager>();
  return (manager && manager->hasUnresolvedDependencies()) ||
         HasPendingChildFonts(documentState_->registry());
}

namespace {

bool IsLiveFontTarget(const Registry& registry, Entity entity, uint32_t generation) {
  if (!registry.valid(entity) || !registry.all_of<components::ElementTypeComponent>(entity)) {
    return false;
  }
  const auto* lifetime = registry.try_get<components::NodeLifetimeComponent>(entity);
  return lifetime && lifetime->generation == generation &&
         lifetime->treeState == components::NodeLifetimeComponent::TreeState::Attached;
}

FontResourcePreflight ClassifyFontPreflight(components::FontResourceGraph::Collection collection) {
  using Status = FontResourcePreflight::Status;
  Status status = Status::Ready;
  if (collection.resourceLimit) {
    status = Status::ResourceLimit;
  } else if (collection.needsRender) {
    status = Status::NeedsRender;
  } else {
    for (const auto& dependency : collection.dependencies) {
      if (dependency.state == FontFaceLoadState::Failed) {
        status = Status::Unavailable;
        break;
      }
      if (dependency.state != FontFaceLoadState::Loaded) {
        status = Status::PendingFonts;
      }
    }
  }
  return {.status = status, .dependencies = std::move(collection.dependencies)};
}

FontResourcePreflight PrepareFontResourcesForTarget(Registry& registry, Entity target) {
  components::ScopedRenderInvalidationRestore restoreInvalidation(registry);
  auto* context = registry.ctx().find<components::RenderingContext>();
  if (!context) {
    context = &registry.ctx().emplace<components::RenderingContext>(registry);
  }
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  context->instantiateRenderTree(false, warnings);
  auto collection = components::FontResourceGraph(registry).collect(registry, target);
  if (!collection.resourceLimit) {
    if (auto* engine = registry.ctx().find<TextEngine>()) {
      for (const Entity root : collection.textRoots) {
        (void)engine->ensureComputedTextGeometryComponent(EntityHandle(registry, root));
      }
      collection = components::FontResourceGraph(registry).collect(registry, target);
    }
  }
  return ClassifyFontPreflight(std::move(collection));
}

}  // namespace

FontResourcePreflight SVGDocument::renderedFontResources() const {
  [[maybe_unused]] DocumentReadAccess access = readAccess();
  const Registry& registry = documentState_->registry();
  const Entity root = registry.ctx().get<components::SVGDocumentContext>().rootEntity;
  auto collection = components::FontResourceGraph(registry).collect(
      registry, root, components::FontResourceGraph::Purpose::RenderedFrame);
  const auto* scope = registry.ctx().find<components::RenderedFontResourceScope>();
  collection.needsRender |= !scope || !scope->complete || hasPendingRenderInvalidation();
  const auto* work = registry.ctx().find<components::FontResourceGraphCache::Stats>();
  collection.resourceLimit |= work && work->resourceLimit;
  return ClassifyFontPreflight(std::move(collection));
}

std::vector<FontFaceDependency> SVGDocument::renderedFontDependencies() const {
  return renderedFontResources().dependencies;
}

std::vector<FontFaceDependency> SVGDocument::fontDependenciesForElement(
    const SVGElement& element) const {
  if (element.handle_.unsafeRegistry() != &documentState_->registry()) {
    return {};
  }
  [[maybe_unused]] DocumentReadAccess access = readAccess();
  const Registry& registry = documentState_->registry();
  const Entity target = element.handle_.entity();
  if (!IsLiveFontTarget(registry, target, element.handle_.generation())) {
    return {};
  }
  return components::FontResourceGraph(registry).collect(registry, target).dependencies;
}

FontResourcePreflight SVGDocument::preflightFontResourcesForElement(const SVGElement& element) {
  using Status = FontResourcePreflight::Status;
  if (element.handle_.unsafeRegistry() != &documentState_->registry()) {
    return {.status = Status::InvalidTarget};
  }
  const Entity target = element.handle_.entity();
  const uint32_t generation = element.handle_.generation();
  {
    [[maybe_unused]] DocumentReadAccess targetAccess = element.handle_.readAccess();
    if (!IsLiveFontTarget(documentState_->registry(), target, generation)) {
      return {.status = Status::InvalidTarget};
    }
  }
  [[maybe_unused]] DocumentWriteAccess access = writeAccess();
  Registry& registry = documentState_->registry();
  if (!IsLiveFontTarget(registry, target, generation)) {
    return {.status = Status::InvalidTarget};
  }
  if (const auto* state = registry.ctx().find<components::RenderTreeState>();
      state && state->hasBeenBuilt &&
      (state->hasUnrenderedChanges || state->needsFullRebuild || state->needsFullStyleRecompute ||
       state->needsInstanceRebuild ||
       !registry.view<const components::DirtyFlagsComponent>().empty())) {
    return {.status = Status::NeedsRender};
  }

  return PrepareFontResourcesForTarget(registry, target);
}

namespace {

/**
 * The store currently in \p state's source store holder, or null for a document without source
 * text. It reads the holder on every call, so it finds a store that xml::XMLDocument::setSource
 * installed after the document was built.
 *
 * @param state Document whose source store to find.
 */
const xml::XMLSourceStore* CurrentSourceStore(const DocumentState& state) {
  const std::shared_ptr<xml::components::XMLSourceStoreHolder>& holder = state.sourceStoreHolder();
  return holder != nullptr ? holder->store.get() : nullptr;
}

}  // namespace

// The three source accessors below read the store through DocumentState rather than the registry
// context, so a thread may read the source while another holds the document's write access.
bool SVGDocument::hasSourceStore() const {
  return CurrentSourceStore(*documentState_) != nullptr;
}

std::string_view SVGDocument::source() const {
  const xml::XMLSourceStore* store = CurrentSourceStore(*documentState_);
  return store != nullptr ? store->source() : std::string_view();
}

std::uint64_t SVGDocument::sourceVersion() const {
  const xml::XMLSourceStore* store = CurrentSourceStore(*documentState_);
  return store != nullptr ? store->sourceVersion() : 0;
}

xml::ApplySourceEditResult SVGDocument::applySourceEdit(const xml::XMLEditIntent& intent) {
  if (!documentState_->registry().ctx().contains<xml::components::XMLDocumentContext>()) {
    xml::ApplySourceEditResult result;
    result.diagnostic = ParseDiagnostic::Error(
        "Cannot apply source edit to SVGDocument without XML source text", intent.range);
    return result;
  }

  // §concurrent-dom: applySourceEdit drives a tree-shaped mutation (insertions, removes, attribute
  // changes) through `xmlDocument().applySourceEdit` and `applyXMLMutation`; acquire write access
  // up front so all of that runs under one guard under ThreadingMode::ConcurrentDom.
  DocumentMutationBatch mutation(*documentState_);

  xml::ApplySourceEditResult result;
  {
    // Defer detached-node collection across the reparse. ReplaceChildrenFromParsedNode removes
    // every child and then reuses the matching ones by re-appending, but each removeChild routes
    // through TreeMutation::RemoveChild, which collects detached nodes synchronously. Without the
    // deferral a child queued for reuse is destroyed mid-reparse and the reparse's still-live
    // XMLNode handle trips an entt "set does not contain entity" assert. Reused children are
    // re-attached by the subsequent appendChild; genuinely-removed children are swept by the
    // Collect below once the deferral ends.
    DetachedNodeCollectionDeferral collectionDeferral =
        documentState_->deferDetachedNodeCollection();
    std::optional<ContentsBeforeEdit> before;
    if (KeepsSource(source(), intent)) {
      before.emplace(source(), svgElement());
    }
    xml::XMLDocument document = xmlDocument();
    result = document.applySourceEdit(intent);
    if (const std::optional<std::size_t> offset = intent.range.start.offset;
        result.diagnostic && offset && intent.replacement.empty()) {
      // An edit elsewhere in the element, such as of an attribute, does not delete its text.
      const std::optional<xml::XMLNode> node = document.nodeAtSourceOffset(*offset);
      if (node && node->getValueLocation() && node->getValueLocation()->start.offset == offset) {
        MarkTextDeletedInSource(result, node);
      }
    }
    applyXMLMutations(result, true);
    if (HasChangedContents(source(), svgElement(), result, before)) {
      mutation.access().bumpMutationRevision();
    }
  }
  components::NodeLifetimeCollector::Collect(documentState_->registry());

  return result;
}

namespace {

/// The number of ancestors of \p handle up to and including \p ancestor, or `std::nullopt` if
/// \p handle is not below it.
std::optional<int> AncestorCount(EntityHandle handle, EntityHandle ancestor) {
  const Registry& registry = *handle.registry();
  int count = 0;
  for (Entity parent = handle.get<donner::components::TreeComponent>().parent();
       parent != entt::null;
       parent = registry.get<donner::components::TreeComponent>(parent).parent()) {
    ++count;
    if (parent == ancestor.entity()) {
      return count;
    }
  }
  return std::nullopt;
}

bool HasSourceLocation(EntityHandle handle) {
  const std::optional<xml::XMLNode> node = xml::XMLNode::TryCast(handle);
  return node && node->getNodeLocation().has_value();
}

/// Whether \p element is \p ancestor or inside it.
bool IsSameOrInside(const SVGElement& element, const SVGElement& ancestor) {
  return element == ancestor || AncestorCount(element.entityHandle(), ancestor.entityHandle());
}

/// Why \p element cannot become a child of \p parent before \p reference, or null if it can.
const char* InsertionError(const SVGElement& parent, const SVGElement& element,
                           const std::optional<SVGElement>& reference) {
  const Registry* registry = parent.unsafeEntityHandle().registry();
  if (!element.belongsToRegistry(registry)) {
    return "Cannot insert an element from another document";
  }
  if (IsSameOrInside(parent, element)) {
    return "Cannot move a node into its descendant";
  }
  if (reference &&
      (!reference->belongsToRegistry(registry) || reference->parentElement() != parent)) {
    return "Cannot insert before an element that is not a child of the parent";
  }
  return nullptr;
}

/// \p node, or the first sibling after it that is in the source.
std::optional<xml::XMLNode> FirstInSource(std::optional<xml::XMLNode> node) {
  while (node && !HasSourceLocation(node->entityHandle())) {
    node = node->nextSibling();
  }
  return node;
}

/// The elements of the subtree of \p root, which is at \p rootDepth, that have no SVG type, in
/// document order. Elements deeper than \p maximumDepth are left out.
std::vector<xml::XMLNode> CollectUntypedElements(EntityHandle root, int rootDepth,
                                                 int maximumDepth) {
  Registry& registry = *root.registry();
  const Registry& constRegistry = registry;
  std::vector<xml::XMLNode> untypedElements;
  std::vector<std::pair<Entity, int>> pending{{root.entity(), rootDepth}};
  while (!pending.empty()) {
    const auto [entity, depth] = pending.back();
    pending.pop_back();
    if (depth > maximumDepth) {
      continue;
    }

    const auto& tree = constRegistry.get<donner::components::TreeComponent>(entity);
    for (Entity child = tree.lastChild(); child != entt::null;
         child = constRegistry.get<donner::components::TreeComponent>(child).previousSibling()) {
      pending.emplace_back(child, depth + 1);
    }

    if (!constRegistry.all_of<components::ElementTypeComponent>(entity)) {
      if (std::optional<xml::XMLNode> node = xml::XMLNode::TryCast(EntityHandle(registry, entity));
          node && node->type() == xml::XMLNode::Type::Element) {
        untypedElements.push_back(*node);
      }
    }
  }
  return untypedElements;
}

}  // namespace

bool SVGDocument::IsInSource(EntityHandle handle) {
  return HasSourceLocation(handle);
}

bool SVGDocument::prepareInsertionOutsideSource(const SVGElement& parent, const SVGElement& element,
                                                const std::optional<SVGElement>& referenceElement) {
  if (!hasSourceStore() || !xml::XMLNode::TryCast(parent.handle_)) {
    return true;
  }
  if (InsertionError(parent, element, referenceElement) != nullptr) {
    return false;
  }
  if (IsInSource(element.handle_) && removeElement(element).diagnostic) {
    return false;
  }
  // Without the deferral, each handle to a child of a detached element would also search all of
  // that element.
  DetachedNodeCollectionDeferral collectionDeferral = documentState_->deferDetachedNodeCollection();
  xml::XMLDocument document = xmlDocument();
  (void)EnsureXMLSubtreeForSVGElement(document, element);
  return true;
}

xml::ApplySourceEditResult SVGDocument::setElementAttribute(const SVGElement& element,
                                                            const xml::XMLQualifiedNameRef& name,
                                                            std::string_view value) {
  // §concurrent-dom: this is a mutation entry point. Acquire write access up front so the implicit
  // `EntityHandle` conversions of `element.handle_` below (resolve() through the guarded path)
  // don't fire the scoped-access assert under ThreadingMode::ConcurrentDom.
  [[maybe_unused]] DocumentWriteAccess access = writeAccess();
  if (hasSourceStore()) {
    std::optional<xml::XMLNode> xmlNode = xml::XMLNode::TryCast(element.handle_);
    if (IsInSource(element.handle_)) {
      xml::ApplySourceEditResult result = xmlDocument().setAttribute(*xmlNode, name, value);
      applyXMLMutations(result);
      return result;
    }
  }

  xml::ApplySourceEditResult result;
  SVGElement mutableElement(element.handle_);
  result.diagnostic = setAttributeLikeParse(mutableElement, name, value);
  return result;
}

xml::ApplySourceEditResult SVGDocument::removeElementAttribute(
    const SVGElement& element, const xml::XMLQualifiedNameRef& name) {
  // §concurrent-dom: this is a mutation entry point. Acquire write access up front so the implicit
  // `EntityHandle` conversions of `element.handle_` below don't fire the scoped-access assert under
  // ThreadingMode::ConcurrentDom.
  [[maybe_unused]] DocumentWriteAccess access = writeAccess();
  if (hasSourceStore()) {
    std::optional<xml::XMLNode> xmlNode = xml::XMLNode::TryCast(element.handle_);
    if (IsInSource(element.handle_)) {
      xml::ApplySourceEditResult result = xmlDocument().removeAttribute(*xmlNode, name);
      applyXMLMutations(result);
      return result;
    }
  }

  SVGElement mutableElement(element.handle_);
  mutableElement.removeAttributeFromXMLMutation(name);
  xml::ApplySourceEditResult result;
  result.diagnostic = ReapplyTypedAttribute(source(), mutableElement, name);
  return result;
}

xml::ApplySourceEditResult SVGDocument::insertElement(const SVGElement& parent,
                                                      const SVGElement& element,
                                                      std::optional<SVGElement> referenceElement) {
  // §concurrent-dom: this is a mutation entry point. Acquire write access up front so the implicit
  // `EntityHandle` conversions of `parent.handle_`, `element.handle_`, and
  // `referenceElement->handle_` below don't fire the scoped-access assert under
  // ThreadingMode::ConcurrentDom.
  [[maybe_unused]] DocumentWriteAccess access = writeAccess();
  xml::ApplySourceEditResult result;
  if (!hasSourceStore()) {
    return result;
  }
  const std::optional<xml::XMLNode> parentNode = xml::XMLNode::TryCast(parent.handle_);
  if (!parentNode.has_value() || referenceElement == element) {
    return result;
  }

  std::optional<xml::XMLNode> referenceNode;
  if (referenceElement && referenceElement->belongsToRegistry(&documentState_->registry())) {
    referenceNode = xml::XMLNode::TryCast(referenceElement->handle_);
    if (!referenceNode.has_value()) {
      result.scope = xml::ReparseScope::ElementSubtree;
      result.diagnostic =
          ParseDiagnostic::Error("Cannot insert before an element without XML source identity",
                                 parentNode->getNodeLocation().value_or(FallbackRange()));
      return result;
    }
  }
  if (const char* error = InsertionError(parent, element, referenceElement)) {
    result.scope = xml::ReparseScope::ElementSubtree;
    result.diagnostic =
        ParseDiagnostic::Error(error, parentNode->getNodeLocation().value_or(FallbackRange()));
    return result;
  }

  xml::XMLDocument document = xmlDocument();
  const std::optional<SVGElement> oldParent = element.parentElement();
  {
    // The insertion reads the element's children after it detaches them. Without the deferral,
    // each handle to a child of a detached element would also search all of that element.
    DetachedNodeCollectionDeferral collectionDeferral =
        documentState_->deferDetachedNodeCollection();
    const xml::XMLNode insertedNode = EnsureXMLSubtreeForSVGElement(document, element);
    result = insertNodeIntoSource(*parentNode, insertedNode, referenceNode);
  }
  components::NodeLifetimeCollector::Collect(documentState_->registry());

  if (result.applied) {
    if (oldParent.has_value() && *oldParent != parent) {
      MarkChildRemoved(oldParent->entityHandle());
    }
    MarkChildInserted(parent.entityHandle(), element.entityHandle());
  }
  return result;
}

xml::ApplySourceEditResult SVGDocument::insertNodeIntoSource(
    const xml::XMLNode& parent, const xml::XMLNode& node,
    const std::optional<xml::XMLNode>& reference) {
  // The source has no position for a reference that is not in it, so insert before the next
  // element that is, and then correct the order in the tree.
  const std::optional<xml::XMLNode> sourceReference = FirstInSource(reference);

  // An element that is only in the tree is written to the source as a new element.
  const EntityHandle parentHandle = parent.entityHandle();
  const EntityHandle handle = node.entityHandle();
  const auto& tree = handle.get<donner::components::TreeComponent>();
  const Entity oldNextSibling = tree.nextSibling();
  const Entity treeOnlyParent =
      IsInSource(parentHandle) && !IsInSource(handle) ? tree.parent() : Entity(entt::null);

  if (treeOnlyParent != entt::null) {
    components::TreeMutation::Remove(handle);
  }
  std::vector<xml::XMLNode> writtenText;
  if (!IsInSource(handle)) {
    WriteDomTextToXML(node, writtenText);
  }
  xml::XMLDocument document = xmlDocument();
  xml::ApplySourceEditResult result = document.insertNode(parent, node, sourceReference);
  applyXMLMutations(result);
  // An applied insertion can still have a diagnostic, such as for an invalid attribute.
  const bool inserted = result.applied || !result.diagnostic;
  if (!inserted) {
    // Otherwise a later insertion would write this text instead of a newer one.
    std::ranges::for_each(writtenText, &xml::XMLNode::remove);
  }
  if (!inserted && treeOnlyParent != entt::null) {
    components::TreeMutation::UndoRemove(EntityHandle(*handle.registry(), treeOnlyParent), handle,
                                         EntityHandle(*handle.registry(), oldNextSibling));
  } else if (inserted && reference != sourceReference) {
    components::TreeMutation::InsertBefore(parentHandle, handle, reference->entityHandle());
  }
  return result;
}

xml::ApplySourceEditResult SVGDocument::removeElement(const SVGElement& element) {
  // §concurrent-dom: this is a mutation entry point. Acquire write access up front so the implicit
  // `EntityHandle` conversions of `element.handle_` and `parent.entityHandle()` below don't fire
  // the scoped-access assert under ThreadingMode::ConcurrentDom.
  [[maybe_unused]] DocumentWriteAccess access = writeAccess();
  // The document always has its root <svg>: layout, rendering and hit testing read the root's
  // components unconditionally, so removing it would leave every later frame on a dead entity.
  if (element == svgElement()) {
    xml::ApplySourceEditResult result;
    result.scope = xml::ReparseScope::ElementSubtree;
    const std::optional<xml::XMLNode> xmlNode = xml::XMLNode::TryCast(element.handle_);
    result.diagnostic = ParseDiagnostic::Error(
        "Cannot remove the document root element",
        xmlNode.has_value() ? xmlNode->getNodeLocation().value_or(FallbackRange())
                            : FallbackRange());
    return result;
  }

  const std::optional<SVGElement> parent = element.parentElement();

  if (hasSourceStore()) {
    std::optional<xml::XMLNode> xmlNode = xml::XMLNode::TryCast(element.handle_);
    if (IsInSource(element.handle_)) {
      xml::ApplySourceEditResult result = xmlDocument().removeNode(*xmlNode);
      applyXMLMutations(result);
      if (result.applied && parent.has_value()) {
        MarkChildRemoved(parent->entityHandle());
      }
      return result;
    }
  }

  if (parent.has_value()) {
    MarkChildRemoved(parent->entityHandle());
  }
  components::TreeMutation::Remove(element.handle_);
  return xml::ApplySourceEditResult();
}

namespace {

bool IsAttachedWithoutSelectedAncestor(const Registry& registry, Entity entity, Entity rootEntity,
                                       const std::unordered_set<Entity>& entities) {
  Entity current = registry.get<donner::components::TreeComponent>(entity).parent();
  while (current != entt::null) {
    if (entities.contains(current)) {
      return false;
    }
    if (current == rootEntity) {
      return true;
    }
    current = registry.get<donner::components::TreeComponent>(current).parent();
  }
  return false;
}

std::vector<SVGElement> FilterTopLevelRemovableElements(const Registry& reg, const SVGElement& root,
                                                        std::span<const SVGElement> elements) {
  std::vector<SVGElement> candidates;
  candidates.reserve(elements.size());
  std::unordered_set<Entity> candidateEntities;
  candidateEntities.reserve(elements.size());
  for (const SVGElement& element : elements) {
    if (!element.belongsToRegistry(&reg)) {
      continue;
    }
    const EntityHandle handle = element.entityHandle();
    if (!handle.valid() || element == root ||
        reg.get<donner::components::TreeComponent>(handle.entity()).parent() == entt::null) {
      continue;
    }
    if (candidateEntities.insert(handle.entity()).second) {
      candidates.push_back(element);
    }
  }

  std::vector<SVGElement> surviving;
  surviving.reserve(candidates.size());
  const Entity rootEntity = root.entityHandle().entity();
  for (const SVGElement& element : candidates) {
    if (IsAttachedWithoutSelectedAncestor(reg, element.entityHandle().entity(), rootEntity,
                                          candidateEntities)) {
      surviving.push_back(element);
    }
  }
  return surviving;
}

std::vector<EntityHandle> CollectUniqueParents(std::span<const SVGElement> elements) {
  std::vector<EntityHandle> parents;
  std::unordered_set<Entity> seen;
  for (const SVGElement& element : elements) {
    if (std::optional<SVGElement> parent = element.parentElement();
        parent.has_value() && seen.insert(parent->entityHandle().entity()).second) {
      parents.push_back(parent->entityHandle());
    }
  }
  return parents;
}

void MarkAffectedParentsRemoved(std::span<const EntityHandle> parents) {
  for (EntityHandle parent : parents) {
    if (parent.valid()) {
      MarkChildRemoved(parent);
    }
  }
}

/**
 * Project the direct contents of \p node.
 *
 * @param handle Entity of \p node.
 * @param node XML element to project.
 * @param textChanged False to keep the text that an element already has. The tree does not hold the
 *   text of a parsed element, so the text can only be read again after a reparse.
 */
std::optional<ParseDiagnostic> ProjectTextAndStyleContents(EntityHandle handle,
                                                           const xml::XMLNode& node,
                                                           bool textChanged) {
  if (textChanged) {
    if (std::optional<ParseDiagnostic> diagnostic = ProjectTextContents(handle, node)) {
      return diagnostic;
    }
  }
  return ProjectStyleContents(handle, node);
}

}  // namespace

xml::ApplySourceEditResult SVGDocument::removeElements(std::span<const SVGElement> elements) {
  DocumentWriteAccess access = writeAccess();
  xml::ApplySourceEditResult result;
  result.scope = xml::ReparseScope::ElementSubtree;
  if (elements.empty()) {
    return result;
  }

  const std::vector<SVGElement> surviving =
      FilterTopLevelRemovableElements(access.registry(), svgElement(), elements);
  if (surviving.empty()) {
    return result;
  }

  const std::vector<EntityHandle> affectedParents = CollectUniqueParents(surviving);
  if (hasSourceStore()) {
    std::vector<xml::XMLNode> xmlNodes;
    std::vector<SVGElement> treeOnlyElements;
    for (const SVGElement& element : surviving) {
      if (IsInSource(element.handle_)) {
        xmlNodes.push_back(xml::XMLNode::TryCast(element.handle_).value());
      } else {
        treeOnlyElements.push_back(element);
      }
    }

    if (!xmlNodes.empty()) {
      result = xmlDocument().removeNodes(xmlNodes);
      applyXMLMutations(result);
    }
    for (const SVGElement& element : treeOnlyElements) {
      components::TreeMutation::Remove(element.handle_);
    }
    if (result.applied || !treeOnlyElements.empty()) {
      MarkAffectedParentsRemoved(affectedParents);
    }
    return result;
  }

  MarkAffectedParentsRemoved(affectedParents);
  for (const SVGElement& element : surviving) {
    components::TreeMutation::Remove(element.handle_);
  }
  return result;
}

xml::ApplySourceEditResult SVGDocument::revertElementInsertions(
    std::span<const SVGElement> elements, std::span<const xml::XMLSourceDelta> insertions) {
  [[maybe_unused]] DocumentWriteAccess access = writeAccess();
  xml::ApplySourceEditResult result;
  result.scope = xml::ReparseScope::ElementSubtree;
  if (elements.size() != insertions.size() || !hasSourceStore()) {
    result.diagnostic = ParseDiagnostic::Error(
        "Cannot revert element insertions without matching source edits", FallbackRange());
    return result;
  }

  std::vector<xml::XMLDocument::NodeInsertion> nodes;
  std::vector<SVGElement> parents;
  nodes.reserve(elements.size());
  parents.reserve(elements.size());
  for (std::size_t i = 0; i < elements.size(); ++i) {
    std::optional<xml::XMLNode> node = xml::XMLNode::TryCast(elements[i].handle_);
    std::optional<SVGElement> parent = elements[i].parentElement();
    if (!node.has_value() || !parent.has_value()) {
      result.diagnostic = ParseDiagnostic::Error(
          "Cannot revert an element without XML source identity or a parent", FallbackRange());
      return result;
    }
    nodes.push_back(xml::XMLDocument::NodeInsertion{.node = *node, .insertion = insertions[i]});
    parents.push_back(*parent);
  }

  result = xmlDocument().revertNodeInsertions(nodes);
  applyXMLMutations(result);
  for (std::size_t i = 0; i < elements.size(); ++i) {
    if (!elements[i].parentElement().has_value()) {
      MarkChildRemoved(parents[i].entityHandle());
    }
  }
  return result;
}

xml::ApplySourceEditResult SVGDocument::setElementTextContent(const SVGElement& element,
                                                              std::string_view text) {
  // §concurrent-dom: this is a mutation entry point. Acquire write access up front so the implicit
  // `EntityHandle` conversions of `element.handle_` below don't fire the scoped-access assert
  // under ThreadingMode::ConcurrentDom.
  DocumentMutationBatch mutation(*documentState_);
  xml::ApplySourceEditResult result;
  result.scope = xml::ReparseScope::TextNode;
  if (!hasSourceStore()) {
    return result;
  }

  std::optional<xml::XMLNode> elementNode = xml::XMLNode::TryCast(element.handle_);
  if (!elementNode.has_value() || !IsInSource(element.handle_)) {
    result.diagnostic = ParseDiagnostic::Error(
        "Cannot set text content on an element without XML source identity", FallbackRange());
    return result;
  }

  const EntityHandle handle = elementNode->entityHandle();
  const bool hasChildElements = element.firstChild().has_value();
  if (hasChildElements) {
    // The edit removes the children, so refuse text that cannot take their place.
    if (std::optional<RcString> refusal = details::WhyTextCannotBeStored(handle, text.size())) {
      result.diagnostic = ParseDiagnostic::Error(
          std::move(*refusal), elementNode->getNodeLocation().value_or(FallbackRange()));
      return result;
    }
  }

  {
    DetachedNodeCollectionDeferral collectionDeferral =
        documentState_->deferDetachedNodeCollection();
    result = xmlDocument().replaceElementContent(*elementNode, text);
    if (DropReplacedText(handle, result, text.empty())) {
      applyXMLMutations(result);
    }
    if (result.applied) {
      mutation.access().bumpMutationRevision();
    }
  }
  components::NodeLifetimeCollector::Collect(documentState_->registry());
  return result;
}

xml::ApplySourceEditResult SVGDocument::replaceElementTextSpans(
    const SVGElement& element, std::span<const xml::XMLTextSpanEdit> edits) {
  DocumentMutationBatch mutation(*documentState_);
  xml::ApplySourceEditResult result;
  result.scope = xml::ReparseScope::TextNode;
  if (!hasSourceStore() || edits.empty()) {
    return result;
  }

  std::optional<xml::XMLNode> elementNode = xml::XMLNode::TryCast(element.handle_);
  if (!elementNode.has_value()) {
    result.diagnostic = ParseDiagnostic::Error(
        "Cannot replace text spans on an element without XML source identity", FallbackRange());
    return result;
  }

  {
    DetachedNodeCollectionDeferral collectionDeferral =
        documentState_->deferDetachedNodeCollection();
    std::optional<ContentsBeforeEdit> before;
    if (KeepLength(edits)) {
      before.emplace(source(), element);
    }
    result = xmlDocument().replaceElementTextSpans(*elementNode, edits);
    MarkTextDeletedInSource(result, elementNode);
    applyXMLMutations(result, /*sourceEdit=*/true);
    if (HasChangedContents(source(), element, result, before)) {
      mutation.access().bumpMutationRevision();
    }
  }
  components::NodeLifetimeCollector::Collect(documentState_->registry());
  return result;
}

std::optional<SVGElement> SVGDocument::resolveFragment(const RcString& href) const {
  const auto access = readAccess();
  Registry& registry = access.registry();
  if (const auto resolved = Reference(href).resolve(registry)) {
    return SVGElement(resolved->handle);
  }
  return std::nullopt;
}

std::optional<SVGElement> SVGDocument::querySelector(std::string_view str) {
  return tryQuerySelector(str).value_or(std::nullopt);
}

Expected<std::optional<SVGElement>, DomError> SVGDocument::tryQuerySelector(std::string_view str) {
  return details::SearchWithSelector(str, [this](const css::Selector& selector,
                                                 css::SelectorTraversalBudget& budget) {
    DocumentReadAccess access = documentState_->read();
    Registry& registry = access.registry();
    EntityHandle root(registry, registry.ctx().get<components::SVGDocumentContext>().rootEntity);
    return details::QuerySelectorSearch(selector, root, budget);
  });
}

std::vector<SVGElement> SVGDocument::querySelectorAll(std::string_view str) {
  return tryQuerySelectorAll(str).value_or(std::vector<SVGElement>());
}

Expected<std::vector<SVGElement>, DomError> SVGDocument::tryQuerySelectorAll(std::string_view str) {
  return details::SearchWithSelector(str, [this](const css::Selector& selector,
                                                 css::SelectorTraversalBudget& budget) {
    DocumentReadAccess access = documentState_->read();
    Registry& registry = access.registry();
    EntityHandle root(registry, registry.ctx().get<components::SVGDocumentContext>().rootEntity);
    return details::QuerySelectorAllSearch(selector, root, budget);
  });
}

std::optional<SVGElement> SVGDocument::getElementById(std::string_view id) const {
  const DocumentReadAccess access = readAccess();
  Registry& registry = access.registry();
  EntityHandle root(registry, registry.ctx().get<components::SVGDocumentContext>().rootEntity);
  return details::FindElementById(id, root);
}

xml::XMLDocument SVGDocument::xmlDocument() const {
  return xml::XMLDocument::CreateFromRegistry(documentState_->sharedRegistry());
}

void SVGDocument::applyXMLMutations(xml::ApplySourceEditResult& result, bool sourceEdit) {
  const std::span<const xml::XMLSourceDelta> deltas =
      sourceEdit ? std::span<const xml::XMLSourceDelta>(result.sourceDeltas)
                 : std::span<const xml::XMLSourceDelta>();
  std::unordered_set<Entity> projectedRoots;
  for (const xml::XMLMutation& mutation : result.mutations) {
    // Subtree projection already consumes the final child/value state in this XML edit batch.
    bool covered = false;
    for (std::optional<xml::XMLNode> node = mutation.node; node; node = node->parentElement()) {
      if (projectedRoots.contains(node->entityHandle().entity())) {
        covered = true;
        break;
      }
    }
    if (covered && mutation.kind == xml::XMLMutation::Kind::NodeValueChanged) {
      continue;
    }
    std::optional<ParseDiagnostic> projectionDiagnostic = applyXMLMutation(mutation, deltas);
    if (projectionDiagnostic.has_value() && !result.diagnostic.has_value()) {
      result.diagnostic = std::move(projectionDiagnostic);
    }
    if (mutation.kind == xml::XMLMutation::Kind::SubtreeReplaced) {
      projectedRoots.insert(mutation.node.entityHandle().entity());
    }
  }
}

namespace {

bool HasValidElementOrDocumentTarget(EntityHandle handle, const xml::XMLMutation& mutation) {
  if (!handle) {
    return false;
  }
  if (handle.all_of<components::ElementTypeComponent>()) {
    return true;
  }
  return mutation.kind == xml::XMLMutation::Kind::SubtreeReplaced &&
         mutation.node.type() == xml::XMLNode::Type::Document;
}

}  // namespace

std::optional<ParseDiagnostic> SVGDocument::applyXMLMutation(
    const xml::XMLMutation& mutation, std::span<const xml::XMLSourceDelta> deltas) {
  if (mutation.kind == xml::XMLMutation::Kind::SourceDiagnosticChanged) {
    // Never an edit failure: the wrapped XML result already carries this edit's own failure,
    // while this mutation also fires when an unrelated older span shifts under a successful
    // edit or finally clears. Propagating it would mark clean edits failed.
    return std::nullopt;
  }

  if (mutation.kind == xml::XMLMutation::Kind::NodeValueChanged) {
    return applyNodeValueXMLMutation(mutation, deltas);
  }

  if (mutation.kind == xml::XMLMutation::Kind::NodeRemoved) {
    RemoveLinkedStylesheet(mutation.node.entityHandle(), rootEntityHandle());
    MarkSubtreeReplaced(rootEntityHandle());
    return std::nullopt;
  }

  if (mutation.kind == xml::XMLMutation::Kind::NodeInserted) {
    MarkTextInTree(mutation.node);
    if (std::optional<ParseDiagnostic> diagnostic =
            projectXMLSubtree(mutation.node, /*contentsReparsed=*/true)) {
      return diagnostic;
    }
    MarkSubtreeReplaced(mutation.node.entityHandle());
    return std::nullopt;
  }

  const EntityHandle handle = mutation.node.entityHandle();
  if (!HasValidElementOrDocumentTarget(handle, mutation)) {
    return ParseDiagnostic::Error("XML mutation target is not an SVG element",
                                  MutationRange(source(), mutation));
  }

  if (IsAttributeMutation(mutation.kind)) {
    return applyAttributeXMLMutation(mutation, handle);
  }
  if (mutation.kind == xml::XMLMutation::Kind::SubtreeReplaced) {
    MarkTextInTree(mutation.node);
    if (std::optional<ParseDiagnostic> diagnostic =
            projectXMLSubtree(mutation.node, /*contentsReparsed=*/true)) {
      return diagnostic;
    }
    MarkSubtreeReplaced(handle);
    return std::nullopt;
  }

  UTILS_UNREACHABLE();
}

std::optional<ParseDiagnostic> SVGDocument::applyNodeValueXMLMutation(
    const xml::XMLMutation& mutation, std::span<const xml::XMLSourceDelta> deltas) {
  if (mutation.node.type() == xml::XMLNode::Type::ProcessingInstruction) {
    SyncPrologXmlStylesheet(mutation.node, rootEntityHandle());
    return std::nullopt;
  }
  const std::optional<xml::XMLNode> element = NodeValueMutationElement(mutation);
  std::optional<ParseDiagnostic> diagnostic;
  if (mutation.value.has_value() && element.has_value() && CanReparseDescriptiveText(*element)) {
    diagnostic = reparseDescriptiveText(*element);
  } else {
    diagnostic = ApplyNodeValueChanged(source(), mutation, deltas);
  }
  if (element) {
    if (diagnostic) {
      components::RejectSelectorContentProjection(element->entityHandle());
    } else {
      components::AcceptSelectorTextValueProjection(element->entityHandle());
      components::TreeMutation::InvalidateTextContentStyles(element->entityHandle());
    }
  }
  return diagnostic;
}

std::optional<ParseDiagnostic> SVGDocument::reparseDescriptiveText(const xml::XMLNode& node) {
  if (!CanReparseDescriptiveText(node)) {
    return std::nullopt;
  }
  return documentState_->registry()
      .ctx()
      .get<components::SVGDocumentContext>()
      .parseEditedElementContents(source(), SVGElement(node.entityHandle()), node);
}

std::optional<ParseDiagnostic> SVGDocument::setAttributeLikeParse(
    SVGElement& element, const xml::XMLQualifiedNameRef& name, std::string_view value,
    bool reportTypedDiagnostic) {
  bool consumedAsPresentationAttribute = false;
  std::optional<ParseDiagnostic> diagnostic =
      element.setAttributeFromXMLMutation(name, value, &consumedAsPresentationAttribute);
  if (!consumedAsPresentationAttribute) {
    std::optional<ParseDiagnostic> typedDiagnostic = ReapplyTypedAttribute(source(), element, name);
    if (reportTypedDiagnostic && !diagnostic.has_value()) {
      diagnostic = std::move(typedDiagnostic);
    }
  }
  return diagnostic;
}

std::optional<ParseDiagnostic> SVGDocument::applyAttributeXMLMutation(
    const xml::XMLMutation& mutation, EntityHandle handle) {
  if (IsNamespaceDeclaration(mutation.attributeName)) {
    UpdateNamespaceMembership(mutation.node);
    MarkSubtreeReplaced(handle);
    std::optional<ParseDiagnostic> diagnostic =
        projectXMLSubtree(mutation.node, /*contentsReparsed=*/false);
    if (mutation.attributeName.namespacePrefix == "xmlns") {
      ReconcileSubtreeNamespaceHrefs(mutation.node, mutation.attributeName.name);
    }
    return diagnostic;
  }
  SVGElement element(handle);
  if (mutation.kind == xml::XMLMutation::Kind::AttributeSet) {
    if (!mutation.value.has_value()) {
      return ParseDiagnostic::Error("XML AttributeSet mutation is missing a value",
                                    MutationRange(source(), mutation));
    }
    if (std::optional<ParseDiagnostic> diagnostic =
            ReserveProjectedAttributes(handle, mutation.node)) {
      diagnostic->range = MutationRange(source(), mutation);
      return diagnostic;
    }
    std::optional<ParseDiagnostic> diagnostic =
        setAttributeLikeParse(element, mutation.attributeName, *mutation.value);
    if (diagnostic.has_value()) {
      diagnostic->range = MutationRange(source(), mutation);
    }
    return diagnostic;
  }

  if (std::optional<ParseDiagnostic> diagnostic =
          ReserveProjectedAttributes(handle, mutation.node)) {
    diagnostic->range = MutationRange(source(), mutation);
    return diagnostic;
  }
  element.removeAttributeFromXMLMutation(mutation.attributeName);
  std::optional<ParseDiagnostic> diagnostic =
      ReapplyTypedAttribute(source(), element, mutation.attributeName);
  if (diagnostic.has_value()) {
    diagnostic->range = MutationRange(source(), mutation);
  }
  return diagnostic;
}

std::optional<ParseDiagnostic> SVGDocument::projectXMLAttributes(const xml::XMLNode& node,
                                                                 bool builtTypedElement) {
  const EntityHandle handle = node.entityHandle();
  SVGElement element(handle);
  // A newly built element needs what only the parser applies, such as an image's `href` or a
  // title's text; the generic pass below reports attribute diagnostics.
  const auto& parseBuiltElement =
      handle.registry()->ctx().get<components::SVGDocumentContext>().parseBuiltElement;
  std::optional<ParseDiagnostic> firstDiagnostic;
  if (builtTypedElement && parseBuiltElement) {
    firstDiagnostic = parseBuiltElement(source(), element, node);
  }

  for (const xml::XMLQualifiedNameRef& attributeName : node.attributes()) {
    std::optional<RcString> value = node.getAttribute(attributeName);
    if (!value.has_value()) {
      continue;
    }

    if (std::optional<ParseDiagnostic> diagnostic =
            setAttributeLikeParse(element, attributeName, *value,
                                  /*reportTypedDiagnostic=*/false)) {
      diagnostic->range = AttributeRange(source(), node, attributeName);
      if (!firstDiagnostic) {
        firstDiagnostic = std::move(diagnostic);
      }
    }
  }
  return firstDiagnostic;
}

void SVGDocument::applyDirectXMLChange(const std::function<void()>& change,
                                       const xml::XMLMutation& mutation) {
  // Hold the access until the elements are built, so that no reader sees them without a type.
  [[maybe_unused]] DocumentWriteAccess access = documentState_->write();
  change();
  if (mutation.kind == xml::XMLMutation::Kind::NodeInserted) {
    buildInsertedXMLElements(mutation.node.entityHandle());
  }
}

void SVGDocument::buildInsertedXMLElements(EntityHandle handle) {
  const auto* xmlContext = registry().ctx().find<xml::components::XMLDocumentContext>();
  if (xmlContext == nullptr || !handle.valid()) {
    return;
  }
  const std::optional<int> insertedDepth = AncestorCount(handle, rootEntityHandle());
  if (!insertedDepth) {
    return;
  }

  const std::vector<xml::XMLNode> untypedElements =
      CollectUntypedElements(handle, *insertedDepth + 1, xmlContext->maximumSourceEditTreeDepth);
  if (untypedElements.empty()) {
    return;
  }
  for (const xml::XMLNode& node : untypedElements) {
    buildXMLElement(node);
  }
  MarkSubtreeReplaced(handle);
}

void SVGDocument::buildXMLElement(const xml::XMLNode& node) {
  const EntityHandle handle = node.entityHandle();
  const ProjectedElement projected = EnsureProjectedElementComponents(handle, node);
  const bool attributesFit = !ReserveProjectedAttributes(handle, node).has_value();
  if (attributesFit) {
    SVGElement element(handle);
    for (const xml::XMLQualifiedNameRef& name : node.attributes()) {
      if (const std::optional<RcString> value = node.getAttribute(name)) {
        (void)element.setAttributeWithRouter(name, *value, nullptr, nullptr);
      }
    }
    // The parser also sets what depends on the element type. It stops at an error, so it is last.
    const auto& parseBuiltElement =
        handle.registry()->ctx().get<components::SVGDocumentContext>().parseBuiltElement;
    if (projected.builtTypedElement && parseBuiltElement) {
      (void)parseBuiltElement(source(), element, node);
    }
  }
  if (!attributesFit || ProjectTextContents(handle, node) || ParseNewStyleContents(handle, node)) {
    components::RejectSelectorContentProjection(handle);
  } else {
    components::CompleteSelectorContentProjection(handle, /*contentsReparsed=*/true);
  }
}

std::optional<ParseDiagnostic> SVGDocument::projectXMLSubtree(const xml::XMLNode& node,
                                                              bool contentsReparsed) {
  if (node.type() == xml::XMLNode::Type::ProcessingInstruction) {
    SyncPrologXmlStylesheet(node, rootEntityHandle());
    return std::nullopt;
  }
  if (node.type() == xml::XMLNode::Type::Document) {
    SyncDocumentPrologXmlStylesheets(node, rootEntityHandle());
    const auto rootXml = xml::XMLNode::TryCast(rootEntityHandle());
    return rootXml ? projectXMLSubtree(*rootXml, contentsReparsed) : std::nullopt;
  }
  std::optional<ParseDiagnostic> diagnostic = projectXMLSubtreeContents(node, contentsReparsed);
  if (diagnostic && contentsReparsed && node.type() == xml::XMLNode::Type::Element) {
    components::RejectSelectorContentProjection(node.entityHandle());
  }
  return diagnostic;
}

std::optional<ParseDiagnostic> SVGDocument::projectXMLSubtreeContents(const xml::XMLNode& node,
                                                                      bool contentsReparsed) {
  if (node.type() != xml::XMLNode::Type::Element) {
    return std::nullopt;
  }

  const EntityHandle handle = node.entityHandle();
  const ProjectedElement projected = EnsureProjectedElementComponents(handle, node);

  if (std::optional<ParseDiagnostic> diagnostic = ReserveProjectedAttributes(handle, node)) {
    return diagnostic;
  }

  if (std::optional<ParseDiagnostic> diagnostic =
          projectXMLAttributes(node, projected.builtTypedElement)) {
    return diagnostic;
  }
  // A subtree reparse syncs a kept element's children and value from source, so a kept descriptive
  // element parses its text again. Elsewhere, such as under an ancestor reprojected for an `xmlns`
  // edit, an existing element keeps the text its parse gave it.
  if (!projected.builtTypedElement && contentsReparsed) {
    if (std::optional<ParseDiagnostic> diagnostic = reparseDescriptiveText(node)) {
      return diagnostic;
    }
  }

  if (std::optional<ParseDiagnostic> diagnostic = ProjectTextAndStyleContents(
          handle, node, projected.builtTypedElement || contentsReparsed)) {
    return diagnostic;
  }

  components::CompleteSelectorContentProjection(handle, contentsReparsed);
  for (std::optional<xml::XMLNode> child = node.firstChild(); child.has_value();
       child = child->nextSibling()) {
    if (std::optional<ParseDiagnostic> diagnostic = projectXMLSubtree(*child, contentsReparsed)) {
      return diagnostic;
    }
  }

  return std::nullopt;
}

}  // namespace donner::svg
