#include "donner/svg/components/style/StyleSystem.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <numeric>
#include <span>
#include <thread>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include "donner/base/EcsRegistry.h"
#include "donner/base/Mutex.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/base/VectorMap.h"
#include "donner/base/xml/XMLNode.h"
#include "donner/base/xml/XMLNodeTypeComponent.h"
#include "donner/base/xml/XMLQualifiedName.h"
#include "donner/base/xml/XMLSourceStore.h"
#include "donner/base/xml/components/AttributesComponent.h"
#include "donner/base/xml/components/TreeComponent.h"
#include "donner/base/xml/components/XMLDocumentContext.h"
#include "donner/base/xml/components/XMLNamespaceContext.h"
#include "donner/base/xml/components/XMLValueComponent.h"
#include "donner/css/CSS.h"
#include "donner/css/Declaration.h"
#include "donner/css/VariableGraph.h"
#include "donner/css/parser/DeclarationListParser.h"
#include "donner/svg/components/ClassComponent.h"
#include "donner/svg/components/ConditionalProcessingComponent.h"
#include "donner/svg/components/DescriptiveTextComponent.h"
#include "donner/svg/components/DirtyFlagsComponent.h"
#include "donner/svg/components/ElementTypeComponent.h"
#include "donner/svg/components/IdComponent.h"
#include "donner/svg/components/PreserveAspectRatioComponent.h"
#include "donner/svg/components/SVGDocumentContext.h"
#include "donner/svg/components/StylesheetComponent.h"
#include "donner/svg/components/animation/AnimatedValuesComponent.h"
#include "donner/svg/components/animation/AnimationResourceBudget.h"
#include "donner/svg/components/animation/AnimationValueSampler.h"
#include "donner/svg/components/filter/FilterPrimitiveComponent.h"
#include "donner/svg/components/layout/RootSizeResolution.h"
#include "donner/svg/components/layout/SizedElementComponent.h"
#include "donner/svg/components/layout/TransformComponent.h"
#include "donner/svg/components/layout/ViewBoxComponent.h"
#include "donner/svg/components/paint/StopComponent.h"
#include "donner/svg/components/resources/ImageComponent.h"
#include "donner/svg/components/resources/ResourceManagerContext.h"
#include "donner/svg/components/shadow/ShadowEntityComponent.h"
#include "donner/svg/components/shadow/ShadowTreeSystem.h"
#include "donner/svg/components/style/ComputedStyleComponent.h"
#include "donner/svg/components/style/CustomPropertyMap.h"
#include "donner/svg/components/style/DoNotInheritFillOrStrokeTag.h"
#include "donner/svg/components/style/DocumentLayerOrder.h"
#include "donner/svg/components/style/ExternalUseStyleContext.h"
#include "donner/svg/components/style/MatchedPropertiesCache.h"
#include "donner/svg/components/style/OwnerMeasuredViewportContext.h"
#include "donner/svg/components/style/PaintAnimationStyle.h"
#include "donner/svg/components/style/RuleIndex.h"
#include "donner/svg/components/style/ScalarAnimationStyle.h"
#include "donner/svg/components/style/SelectorContent.h"
#include "donner/svg/components/style/StyleAncestorFilter.h"
#include "donner/svg/components/style/StyleCascadeMetrics.h"
#include "donner/svg/components/style/StyleComponent.h"
#include "donner/svg/components/style/StyleElementView.h"
#include "donner/svg/components/style/StylePassScheduler.h"
#include "donner/svg/components/text/TextComponent.h"
#include "donner/svg/components/text/TextContentProjection.h"
#include "donner/svg/components/text/TextPathComponent.h"
#include "donner/svg/components/text/TextPositioningComponent.h"
#include "donner/svg/components/text/TextRootComponent.h"
#include "donner/svg/core/FontMetricsProvider.h"
#include "donner/svg/parser/LengthPercentageParser.h"
#include "donner/svg/properties/PropertyParsing.h"

#if defined(__clang__) && defined(__APPLE__) && defined(__OPTIMIZE__)
#if !__has_feature(address_sanitizer) && !__has_feature(thread_sanitizer) && \
    !__has_feature(undefined_behavior_sanitizer)
#define DONNER_APPLE_STYLE_SYSTEM_MINSIZE 1
#endif
#endif

#if defined(DONNER_APPLE_STYLE_SYSTEM_MINSIZE)
#pragma clang attribute push(__attribute__((minsize)), apply_to = function)
#endif

namespace donner::svg::components {

namespace {

/**
 * Root computed font size for rem lengths resolved before descendants inherit them.
 * @param registry Registry containing the document.
 * @param entity Entity whose style is being computed.
 * @param properties Its computed properties with resolved fonts, used when it is the root.
 */
double ComputedRootFontSize(const Registry& registry, Entity entity,
                            const PropertyRegistry& properties) {
  const auto* context = registry.ctx().find<SVGDocumentContext>();
  if (context && registry.valid(context->rootEntity)) {
    if (context->rootEntity == entity) {
      return properties.fontSize.get().value().value;
    }
    // Installed root properties avoid re-entering style computation for root-owned rem.
    if (const auto* root = registry.try_get<ComputedStyleComponent>(context->rootEntity);
        root && root->properties()) {
      return root->properties()->fontSize.get().value().value;
    }
  }
  return FontMetrics().rootFontSize;
}

/// Whether \p stylesheet has author rules that map to the document source, applied or not.
bool IsSourceMappedAuthorStylesheet(const Registry& registry, Entity entity,
                                    const StylesheetComponent& stylesheet) {
  return HasSvgNamespace(registry, entity) && stylesheet.isCssType() &&
         !stylesheet.isUserAgentStylesheet && !stylesheet.sourceMap.empty();
}

css::Specificity CascadeSpecificity(css::Specificity specificity, bool userAgent) {
  return userAgent ? specificity.toUserAgentSpecificity() : specificity;
}

bool IsApplicableStylesheet(const Registry& registry, const StylesheetComponent& stylesheet,
                            Entity stylesheetEntity, Entity dataEntity) {
  if ((!stylesheet.isDocumentLinkedStylesheet && !HasSvgNamespace(registry, stylesheetEntity)) ||
      !stylesheet.isActive() || !IsSelectorElement(registry, dataEntity)) {
    return false;
  }
  if (!stylesheet.isUserAgentStylesheet) {
    return true;
  }
  // The built-in sheet has an SVG default namespace; authored namespace handling is separate.
  const auto* type = registry.try_get<ElementTypeComponent>(dataEntity);
  return type && type->inSvgNamespace();
}

std::optional<RcString> ResolveElementNamespaceUri(const Registry& registry, Entity entity,
                                                   const xml::XMLQualifiedName& tagName) {
  if (const auto* nsCtx = registry.ctx().find<xml::components::XMLNamespaceContext>()) {
    if (auto uri = nsCtx->getNamespaceUri(registry, entity, tagName.namespacePrefix)) {
      return uri;
    }
  }
  if (tagName.namespacePrefix.empty()) {
    if (const auto* type = registry.try_get<ElementTypeComponent>(entity);
        type != nullptr && type->inSvgNamespace()) {
      return RcString(xml::components::kSvgNamespaceUri);
    }
  }
  return std::nullopt;
}

template <typename Visitor>
void VisitCascadeStylesheets(const Registry& registry, const DocumentLayerOrder* layers,
                             Visitor visit) {
  const auto view = registry.view<const StylesheetComponent>();
  const auto visitRange = [&](const auto& range) {
    for (Entity entity : range) {
      if (!visit(view.get<const StylesheetComponent>(entity), entity)) {
        break;
      }
    }
  };
  if (layers) {
    visitRange(layers->stylesheets());
  } else {
    visitRange(view);
  }
}

class RuleLayerRanks {
public:
  RuleLayerRanks(const DocumentLayerOrder* layers, bool userAgent, const css::Stylesheet& sheet)
      : ranks_(layers && layers->hasRanks() && !userAgent ? std::optional(layers->ranksFor(sheet))
                                                          : std::nullopt) {}

  std::optional<std::uint16_t> rank(css::LayerId layer) const {
    if (!ranks_) {
      return layer == css::kUnlayered ? std::optional<std::uint16_t>(0) : std::nullopt;
    }
    const auto rank = ranks_->forLayer(layer);
    return rank == 0 ? std::nullopt : std::optional(rank);
  }

private:
  std::optional<DocumentLayerOrder::SheetRanks> ranks_;
};

template <typename Visitor>
bool VisitCascadeImports(const StylesheetComponent& stylesheet, const DocumentLayerOrder* layers,
                         Visitor visit) {
  if (layers && !stylesheet.importedStylesheets.empty() &&
      !layers->allowsImportsOf(stylesheet.stylesheet)) {
    return true;
  }
  // Imported rules precede the importing sheet's own rules in the cascade.
  UTILS_RELEASE_ASSERT(stylesheet.importedRuleIndexes.size() ==
                       stylesheet.importedStylesheets.size());
  for (std::size_t i = 0; i < stylesheet.importedStylesheets.size(); ++i) {
    if (!visit(stylesheet.contentRevision(), i, stylesheet.importedStylesheets[i],
               stylesheet.importedRuleIndexes[i], stylesheet.isUserAgentStylesheet)) {
      return false;
    }
  }
  return true;
}

StyleResourceBudget& GetStyleResourceBudget(Registry& registry) {
  if (registry.ctx().contains<StyleResourceBudget>()) {
    auto& budget = registry.ctx().get<StyleResourceBudget>();
    const auto* occurrence = registry.ctx().find<ExternalUseStyleContext>();
    budget.setAggregateWorkBudget(occurrence ? occurrence->work.get() : nullptr);
    return budget;
  }

  std::shared_ptr<DocumentResourceFamilyBudget> family;
  if (const auto* context = registry.ctx().find<DocumentResourceFamilyContext>()) {
    family = context->budget;
  }
  auto& budget = registry.ctx().emplace<StyleResourceBudget>(std::move(family));
  const auto* occurrence = registry.ctx().find<ExternalUseStyleContext>();
  budget.setAggregateWorkBudget(occurrence ? occurrence->work.get() : nullptr);
  return budget;
}

StyleCascadeMetrics& GetStyleCascadeMetrics(Registry& registry) {
  if (auto* metrics = registry.ctx().find<StyleCascadeMetrics>()) {
    return *metrics;
  }
  return registry.ctx().emplace<StyleCascadeMetrics>();
}

MatchedPropertiesCache& GetMatchedPropertiesCache(Registry& registry) {
  if (auto* cache = registry.ctx().find<MatchedPropertiesCache>()) {
    return *cache;
  }
  return registry.ctx().emplace<MatchedPropertiesCache>();
}

MatchedOpacityInput OpacityInput(const Property<double>& property) {
  return MatchedOpacityInput{
      .state = property.state,
      .value = property.get(),
      .specificity = property.specificity,
  };
}

MatchedOpacityInput StopOpacityInput(const Registry& registry, Entity dataEntity) {
  static const StopProperties defaults;
  if (const auto* stop = registry.try_get<StopComponent>(dataEntity)) {
    return OpacityInput(stop->properties.stopOpacity);
  }
  return OpacityInput(defaults.stopOpacity);
}

MatchedOpacityInput FloodOpacityInput(const Registry& registry, Entity dataEntity) {
  static const FEFloodComponent defaults;
  if (const auto* flood = registry.try_get<FEFloodComponent>(dataEntity)) {
    return OpacityInput(flood->floodOpacity);
  }
  if (const auto* shadow = registry.try_get<FEDropShadowComponent>(dataEntity)) {
    return OpacityInput(shadow->floodOpacity);
  }
  return OpacityInput(defaults.floodOpacity);
}

std::array<const css::Declaration*, 2> ResourceOpacityDeclarations(
    const PropertyRegistry& properties) {
  std::array<const css::Declaration*, 2> result{};
  if (const auto stop = properties.unparsedProperties.find(RcString("stop-opacity"));
      stop != properties.unparsedProperties.end()) {
    result[0] = &stop->second.declaration;
  }
  if (const auto flood = properties.unparsedProperties.find(RcString("flood-opacity"));
      flood != properties.unparsedProperties.end()) {
    result[1] = &flood->second.declaration;
  }
  return result;
}

bool ChargeCachedResourceOpacityWork(const PropertyRegistry& properties,
                                     StyleResourceBudget& budget, StyleCascadeCounters& counters) {
  const auto declarations = ResourceOpacityDeclarations(properties);
  std::size_t applications = 0;
  std::size_t componentWork = 0;
  std::size_t byteWork = 0;
  for (const css::Declaration* declaration : declarations) {
    if (declaration) {
      ++applications;
      componentWork += declaration->values.size();
      byteWork += declaration->sourceByteSize;
    }
  }
  if (!budget.canReserveDeclarationWork(applications, componentWork, byteWork)) {
    return false;
  }
  for (const css::Declaration* declaration : declarations) {
    if (!declaration) {
      continue;
    }
    const bool admitted = budget.reserveDeclarationApplication(declaration->values.size(),
                                                               declaration->sourceByteSize);
    UTILS_RELEASE_ASSERT(admitted);
    ++counters.declarationParsesSkipped;
  }
  return true;
}

/// Adds the duration of the outermost timed style call on a registry to its style time.
class StyleTimeScope {
public:
  explicit StyleTimeScope(StyleCascadeMetrics& metrics)
      : metrics_(metrics), outermost_(metrics.activeTimedCalls++ == 0) {
    if (outermost_) {
      start_ = std::chrono::steady_clock::now();
    }
  }
  ~StyleTimeScope() {
    --metrics_.activeTimedCalls;
    if (outermost_) {
      metrics_.styleTime += std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now() - start_);
    }
  }
  StyleTimeScope(const StyleTimeScope&) = delete;
  StyleTimeScope& operator=(const StyleTimeScope&) = delete;

private:
  StyleCascadeMetrics& metrics_;
  bool outermost_;
  std::chrono::steady_clock::time_point start_;
};

/// Adds the whole-registry copies of the outermost element cascade on a registry to its counters;
/// a parent cascaded on demand inside it is counted with it.
class RegistryCopyCount {
public:
  explicit RegistryCopyCount(StyleSystem::CascadePass& pass)
      : pass_(pass),
        outermost_(pass.activeCascades++ == 0),
        start_(outermost_ ? details::PropertyRegistryCopyCount() : 0) {}
  ~RegistryCopyCount() {
    --pass_.activeCascades;
    if (outermost_) {
      pass_.counters.registryCopies += details::PropertyRegistryCopyCount() - start_;
    }
  }
  RegistryCopyCount(const RegistryCopyCount&) = delete;
  RegistryCopyCount& operator=(const RegistryCopyCount&) = delete;

private:
  StyleSystem::CascadePass& pass_;
  bool outermost_;
  std::uint64_t start_;
};

/// Counts a style pass that ends, from any return path, with its budget refusing work.
class PassRejectionCount {
public:
  PassRejectionCount(const StyleResourceBudget& budget, StyleCascadeCounters& counters)
      : budget_(budget), counters_(counters) {}
  ~PassRejectionCount() {
    if (budget_.rejected()) {
      ++counters_.budgetRejections;
    }
  }
  PassRejectionCount(const PassRejectionCount&) = delete;
  PassRejectionCount& operator=(const PassRejectionCount&) = delete;

private:
  const StyleResourceBudget& budget_;
  StyleCascadeCounters& counters_;
};

/// The ancestor filter of one style pass, or none while the registry holds
/// \ref UnfilteredCascadeForTesting. Adds the filter's disables to the counters when the pass
/// ends, from any return path.
class PassAncestorFilter {
public:
  PassAncestorFilter(const Registry& registry, StyleCascadeCounters& counters, bool enabled)
      : counters_(counters) {
    if (enabled && !registry.ctx().contains<UnfilteredCascadeForTesting>() &&
        !registry.ctx().contains<CascadeAncestorFilters>()) {
      filter_.emplace(registry);
    }
  }
  ~PassAncestorFilter() {
    if (filter_) {
      counters_.ancestorFilterSaturations += filter_->saturationDisables();
      counters_.ancestorFilterKeyLimits += filter_->keyLimitDisables();
    }
  }
  PassAncestorFilter(const PassAncestorFilter&) = delete;
  PassAncestorFilter& operator=(const PassAncestorFilter&) = delete;

  /// The filter, or null for an unfiltered pass.
  StyleAncestorFilter* get() { return filter_ ? &*filter_ : nullptr; }

private:
  StyleCascadeCounters& counters_;
  std::optional<StyleAncestorFilter> filter_;
};

/// Consults a pass's ancestor filter about the candidate rules of one element and counts its
/// answers. The filter is synchronized to the element on the first candidate with ancestor keys,
/// so an element without one costs no synchronization.
class AncestorFilterCheck {
public:
  AncestorFilterCheck(StyleAncestorFilter* filter, Entity treeEntity,
                      StyleCascadeCounters& counters)
      : filter_(filter), treeEntity_(treeEntity), counters_(counters) {}

  /// True, counting a rejection, if every selector-list entry of the rule at \p position needs
  /// an ancestor key no ancestor has, so the rule cannot match.
  bool rejects(const RuleIndex& index, std::uint32_t position) {
    groups_ = filter_ ? index.ancestorHashes(position) : Groups();
    if (groups_.empty() || groups_.size() > remainingGroups_) {
      groups_ = Groups();
      return false;
    }
    if (!synchronized_) {
      filter_->synchronizeTo(treeEntity_);
      synchronized_ = true;
    }
    if (!filter_->enabled()) {
      groups_ = Groups();
      return false;
    }
    remainingGroups_ -= groups_.size();
    const bool rejected =
        std::ranges::all_of(groups_, [&](const RuleIndex::AncestorHashGroup& group) {
          return std::ranges::any_of(
              group, [&](std::uint32_t hash) { return !filter_->mayContain(BloomHash(hash)); });
        });
    counters_.ancestorFilterRejections += rejected ? 1 : 0;
    return rejected;
  }

  /// Use the selector matcher only for a candidate the filter cannot rule out.
  template <typename Match>
  auto evaluate(const RuleIndex& index, std::uint32_t position, const Match& match) {
    if (rejects(index, position)) {
      return decltype(match()){};
    }
    auto result = match();
    if (!result && !groups_.empty()) {
      ++counters_.ancestorFilterFalsePositives;
    }
    return result;
  }

  bool synchronized() const { return synchronized_; }

private:
  using Groups = std::span<const RuleIndex::AncestorHashGroup>;
  // Bound probes across all candidates of an element, independent of selector-list length.
  static constexpr std::size_t kMaximumGroupsPerElement = 256;

  StyleAncestorFilter* filter_;
  Entity treeEntity_;
  StyleCascadeCounters& counters_;
  Groups groups_;
  std::size_t remainingGroups_ = kMaximumGroupsPerElement;
  bool synchronized_ = false;
};

bool InheritsExternalPaint(PropertyState state) {
  return state == PropertyState::NotSet || state == PropertyState::Inherit ||
         state == PropertyState::ExplicitUnset;
}

/// Inherit an external-use parent's value in place when the local declaration defers to it.
template <typename T, PropertyCascade cascade>
void InheritExternalProperty(Property<T, cascade>& property, const Property<T, cascade>& parent) {
  const bool inherited = cascade != PropertyCascade::None;
  if (property.state != PropertyState::Inherit &&
      !(inherited && InheritsExternalPaint(property.state))) {
    return;
  }
  property.value = parent.get();
  if constexpr (std::is_same_v<T, LineHeight>) {
    if (property.value.has_value() &&
        (property.value->isLength() ||
         (property.value->isNumber() && !property.value->number.isConstant())) &&
        property.value->ancestorHops < std::numeric_limits<uint16_t>::max()) {
      ++property.value->ancestorHops;
    }
  }
  property.state = PropertyState::Set;
  property.specificity = css::Specificity().toUserAgentSpecificity();
}

/// Local declaration states that decide whether an inherited external-use resource is refused,
/// read before inheritance replaces them.
struct LocalResourceStates {
  explicit LocalResourceStates(const PropertyRegistry& local)
      : markerStart(local.markerStart.state),
        markerMid(local.markerMid.state),
        markerEnd(local.markerEnd.state),
        mask(local.mask.state),
        clipPath(local.clipPath.state),
        filter(local.filter.state),
        cursor(local.cursor.state) {}

  PropertyState markerStart;
  PropertyState markerMid;
  PropertyState markerEnd;
  PropertyState mask;
  PropertyState clipPath;
  PropertyState filter;
  PropertyState cursor;
};

template <PropertyCascade cascade>
bool BlockExternalReference(Property<Reference, cascade>& property, PropertyState local) {
  const bool inherits = cascade == PropertyCascade::None ? local == PropertyState::Inherit
                                                         : InheritsExternalPaint(local);
  const auto reference = property.get();
  if (!inherits || !reference || reference->href.empty()) {
    return false;
  }
  property.set(PropertyState::ExplicitInitial, css::Specificity());
  return true;
}

bool BlockExternalClipPath(PropertyRegistry& properties, PropertyState local) {
  const ClipPath* clip = properties.clipPath.getStoredValue();
  if (local != PropertyState::Inherit || !clip) {
    return false;
  }
  const auto* reference = std::get_if<Reference>(&clip->value);
  if (!reference || reference->href.empty()) {
    return false;
  }
  properties.clipPath.set(PropertyState::ExplicitInitial, css::Specificity());
  return true;
}

bool BlockExternalResources(PropertyRegistry& properties, const LocalResourceStates& local) {
  bool rejected = BlockExternalReference(properties.markerStart, local.markerStart);
  rejected |= BlockExternalReference(properties.markerMid, local.markerMid);
  rejected |= BlockExternalReference(properties.markerEnd, local.markerEnd);
  rejected |= BlockExternalReference(properties.mask, local.mask);
  rejected |= BlockExternalClipPath(properties, local.clipPath);
  if (local.filter == PropertyState::Inherit) {
    const auto* effects = properties.filter.getStoredValue();
    if (effects && std::any_of(effects->begin(), effects->end(), [](const FilterEffect& effect) {
          return effect.is<FilterEffect::ElementReference>();
        })) {
      properties.filter.set(PropertyState::ExplicitInitial, css::Specificity());
      rejected = true;
    }
  }
  if (InheritsExternalPaint(local.cursor) && !properties.cursor.get().value().images.empty()) {
    properties.cursor.set(PropertyState::ExplicitInitial, css::Specificity());
    rejected = true;
  }
  return rejected;
}

const ExternalUseStyleContext* ExternalRootContext(const Registry& registry, Entity entity) {
  const auto* occurrence = registry.ctx().find<ExternalUseStyleContext>();
  return occurrence && occurrence->root == entity ? occurrence : nullptr;
}

bool IsDirectUseInstanceRoot(entt::basic_handle<const Registry> handle) {
  if (ExternalRootContext(*handle.registry(), handle.entity())) {
    return true;
  }
  const auto* root = handle.try_get<ShadowTreeRootComponent>();
  if (!root || !handle.all_of<ShadowEntityComponent>()) {
    return false;
  }
  Entity source = root->sourceEntity;
  if (const auto* shadow = handle.registry()->try_get<ShadowEntityComponent>(source)) {
    source = shadow->lightEntity;
  }
  const auto* type = handle.registry()->try_get<ElementTypeComponent>(source);
  return type && type->type() == ElementType::Use;
}

void ApplySymbolInstanceDisplay(entt::basic_handle<const Registry> handle, Entity dataEntity,
                                PropertyRegistry& properties) {
  const auto* type = handle.registry()->try_get<ElementTypeComponent>(dataEntity);
  if (!type || type->type() != ElementType::Symbol || !IsDirectUseInstanceRoot(handle)) {
    return;
  }
  const css::Specificity priority =
      css::Specificity::Important(css::Specificity::FromABC(0, 0, 1).toUserAgentSpecificity());
  if (properties.display.specificity <= priority) {
    properties.display.set(Display::Inline, priority);
  }
}

void ApplyUserAgentRootColor(const Registry& registry, Entity treeEntity,
                             PropertyRegistry& properties) {
  const auto* uaRootColor = registry.ctx().find<UserAgentRootColorContext>();
  if (!uaRootColor) {
    return;
  }
  const auto* document = registry.ctx().find<SVGDocumentContext>();
  if (!document || document->rootEntity != treeEntity) {
    return;
  }
  const css::Specificity priority = css::Specificity::FromABC(0, 1, 0).toUserAgentSpecificity();
  if (!properties.color.isSpecified() || properties.color.specificity <= priority) {
    properties.color.set(css::Color(uaRootColor->color), priority);
  }
}

bool ExternalPaintOrigin(PropertyState local, bool root, const ComputedStyleComponent* parent,
                         bool stroke, bool allowPaint) {
  if (!allowPaint || !InheritsExternalPaint(local)) {
    return false;
  }
  return root || (parent && (stroke ? parent->externalStroke : parent->externalFill));
}

void ApplyAnimatedStyle(const Registry& registry, Entity dataEntity, PropertyRegistry& properties) {
  if (const auto* animationStyle = registry.ctx().find<AnimationStyleContext>();
      animationStyle && animationStyle->enabled) {
    if (const auto* animated = registry.try_get<AnimatedValuesComponent>(dataEntity)) {
      for (const auto& [name, value] : animated->overrides) {
        std::ignore = properties.parsePresentationAttribute(name, value, EntityHandle(),
                                                            css::Specificity::Animation());
      }
    }
  }
}

std::optional<Lengthd> ResolveFontOperand(std::string_view value, double parentSize) {
  PropertyRegistry parsed;
  const auto result = parsed.parsePresentationAttribute("font-size", value, EntityHandle(),
                                                        css::Specificity::Animation());
  if (result.hasError() || !result.result()) {
    return std::nullopt;
  }
  if (parsed.fontSize.state == PropertyState::Inherit ||
      parsed.fontSize.state == PropertyState::ExplicitUnset) {
    parsed.fontSize.set(Lengthd(parentSize, Lengthd::Unit::Px), css::Specificity::Animation());
  }
  parsed.resolveFontSize(parentSize);
  const Lengthd resolved = parsed.fontSize.get().value();
  return std::isfinite(resolved.value) && resolved.value >= 0 ? std::optional(resolved)
                                                              : std::nullopt;
}

std::optional<Lengthd> ResolveFontDelta(std::string_view value, double parentSize) {
  const auto params = parser::PropertyParseFnParams::CreateForAttribute(value);
  const auto parsed = parser::ParseLengthPercentage(params.components(), params.allowUserUnits());
  if (!parsed.hasResult()) {
    return ResolveFontOperand(value, parentSize);
  }
  const Lengthd& length = parsed.result();
  if (length.hasMathExpr()) {
    FontMetrics metrics = FontMetrics::DefaultsWithFontSize(parentSize);
    metrics.rootFontSize = 12.0;
    const CssMathExprPtr bound =
        length.mathExpr->bindDeclaringLengths(parentSize, metrics.rootFontSize, parentSize);
    const double resolved = bound->evaluate(Box2d(), metrics, LengthExtent::Mixed);
    return std::isfinite(resolved) ? std::optional(Lengthd(resolved, Lengthd::Unit::Px))
                                   : std::nullopt;
  }
  if (!std::isfinite(length.value)) {
    return std::nullopt;
  }
  if (length.value < 0) {
    PropertyRegistry resolvedRegistry;
    resolvedRegistry.fontSize.set(Lengthd(-length.value, length.unit),
                                  css::Specificity::Animation());
    resolvedRegistry.resolveFontSize(parentSize);
    const Lengthd resolved = resolvedRegistry.fontSize.get().value();
    return std::isfinite(resolved.value) && resolved.value >= 0
               ? std::optional(Lengthd(-resolved.value, resolved.unit))
               : std::nullopt;
  }
  return ResolveFontOperand(value, parentSize);
}

bool NormalizeFontOperand(std::optional<std::string>& value, double parentSize,
                          bool delta = false) {
  if (!value) {
    return true;
  }
  const auto resolved =
      delta ? ResolveFontDelta(*value, parentSize) : ResolveFontOperand(*value, parentSize);
  if (!resolved) {
    return false;
  }
  value = resolved->toRcString().str();
  return true;
}

bool NormalizeFontDeclaration(AnimateValueComponent& declaration, double parentSize) {
  const bool toOnly = declaration.values.empty() && !declaration.from && declaration.to;
  const bool delta = declaration.additive && !toOnly;
  if (declaration.values.empty()) {
    if (declaration.to) {
      return NormalizeFontOperand(declaration.from, parentSize, delta) &&
             NormalizeFontOperand(declaration.to, parentSize, delta);
    }
    return NormalizeFontOperand(declaration.from, parentSize, delta) &&
           NormalizeFontOperand(declaration.by, parentSize, true);
  }
  for (auto& value : declaration.values) {
    const auto resolved =
        delta ? ResolveFontDelta(value, parentSize) : ResolveFontOperand(value, parentSize);
    if (!resolved) {
      return false;
    }
    value = resolved->toRcString().str();
  }
  return true;
}

std::optional<Lengthd> SampleFontLength(const ContextualLengthSample& sample, Lengthd underlying,
                                        double parentSize) {
  ContextualLengthSample normalized = sample;
  const bool valid = std::visit(
      [&](auto& declaration) {
        if constexpr (std::is_same_v<std::decay_t<decltype(declaration)>, AnimateValueComponent>) {
          return NormalizeFontDeclaration(declaration, parentSize);
        } else {
          return NormalizeFontOperand(declaration.to, parentSize);
        }
      },
      normalized.declaration);
  if (!valid) {
    return std::nullopt;
  }
  const auto sampled =
      SampleAnimationValue(sample.progress, sample.iteration,
                           std::get_if<SetAnimationComponent>(&normalized.declaration),
                           std::get_if<AnimateValueComponent>(&normalized.declaration), nullptr,
                           underlying.toRcString().str(), AnimationValueContext());
  return sampled ? ResolveFontOperand(sampled->second, parentSize) : std::nullopt;
}

Lengthd BaseFontLength(const PropertyRegistry& properties, double parentSize) {
  switch (properties.fontSize.state) {
    case PropertyState::NotSet:
    case PropertyState::PendingSubstitution:
    case PropertyState::Inherit:
    case PropertyState::ExplicitUnset: return Lengthd(parentSize, Lengthd::Unit::Px);
    default:
      return ResolveFontOperand(properties.fontSize.get().value().toRcString().str(), parentSize)
          .value_or(Lengthd(12, Lengthd::Unit::Px));
  }
}

void ApplyContextualFontSize(const Registry& registry, AnimationResourceBudget* animationBudget,
                             Entity dataEntity, const ComputedStyleComponent* parentStyle,
                             PropertyRegistry& properties) {
  const auto* animationStyle = registry.ctx().find<AnimationStyleContext>();
  const auto* animated = registry.try_get<AnimatedValuesComponent>(dataEntity);
  if (!animationStyle || !animationStyle->enabled || !animated) {
    return;
  }
  const auto recipe = animated->contextualLengths.find("font-size");
  if (recipe == animated->contextualLengths.end()) {
    return;
  }
  UTILS_RELEASE_ASSERT(animationBudget);
  if (!animationBudget->reserveContextualWork(recipe->second->evaluationWork)) {
    return;
  }
  double parentSize = 12;
  if (parentStyle && parentStyle->properties()) {
    parentSize = parentStyle->properties()->fontSize.get().value().value;
  }
  Lengthd underlying = BaseFontLength(properties, parentSize);
  const auto result = SampleContextualAnimationRecipe(
      *recipe->second, underlying, [&](const ContextualLengthSample& sample, Lengthd lower) {
        return SampleFontLength(sample, lower, parentSize);
      });
  if (result) {
    std::ignore = properties.parsePresentationAttribute(
        "font-size", result->toRcString().str(), EntityHandle(), css::Specificity::Animation());
  }
}

struct ShadowedElementAdapter {
  ShadowedElementAdapter(const Registry& registry, Entity treeEntity, Entity dataEntity,
                         bool* subjectOnly = nullptr, bool* tagOnly = nullptr)
      : registry_(registry),
        treeEntity_(treeEntity),
        dataEntity_(dataEntity),
        subjectOnly_(subjectOnly),
        tagOnly_(tagOnly) {}

  bool operator==(const ShadowedElementAdapter& other) const {
    observeOccurrence();
    return treeEntity_ == other.treeEntity_;
  }

  Entity entity() const { return treeEntity_; }

  bool isShadowTreeRoot() const {
    observeOccurrence();
    return isShadowTreeRoot(treeEntity_);
  }

  std::optional<ShadowedElementAdapter> parentElement() const {
    observeOccurrence();
    if (isShadowTreeRoot(treeEntity_)) {
      return std::nullopt;
    }
    const Entity target = StyleParentElement(registry_.get(), treeEntity_);
    return target != entt::null ? std::make_optional(create(target)) : std::nullopt;
  }

  std::optional<ShadowedElementAdapter> firstChild(
      css::SelectorTraversalBudget* budget = nullptr) const {
    observeOccurrence();
    const Entity target =
        registry_.get().get<donner::components::TreeComponent>(treeEntity_).firstChild();
    return findElementSibling(target, true, budget);
  }

  std::optional<ShadowedElementAdapter> lastChild(
      css::SelectorTraversalBudget* budget = nullptr) const {
    observeOccurrence();
    const Entity target =
        registry_.get().get<donner::components::TreeComponent>(treeEntity_).lastChild();
    return findElementSibling(target, false, budget);
  }

  std::optional<ShadowedElementAdapter> previousSibling(
      css::SelectorTraversalBudget* budget = nullptr) const {
    observeOccurrence();
    if (isShadowTreeRoot(treeEntity_)) {
      return std::nullopt;
    }
    const Entity target =
        registry_.get().get<donner::components::TreeComponent>(treeEntity_).previousSibling();
    return findElementSibling(target, false, budget);
  }

  std::optional<ShadowedElementAdapter> nextSibling(
      css::SelectorTraversalBudget* budget = nullptr) const {
    observeOccurrence();
    if (isShadowTreeRoot(treeEntity_)) {
      return std::nullopt;
    }
    const Entity target =
        registry_.get().get<donner::components::TreeComponent>(treeEntity_).nextSibling();
    return findElementSibling(target, true, budget);
  }

  xml::XMLQualifiedName tagName() const {
    return registry_.get().get<donner::components::TreeComponent>(treeEntity_).tagName();
  }

  std::optional<RcString> namespaceUri() const {
    return ResolveElementNamespaceUri(registry_.get(), dataEntity_, tagName());
  }

  std::optional<RcString> attributeNamespaceUri(const xml::XMLQualifiedNameRef& name) const {
    observeOtherKey();
    if (name.namespacePrefix.empty()) {
      return std::nullopt;
    }
    const auto* nsCtx = registry_.get().ctx().find<xml::components::XMLNamespaceContext>();
    if (!nsCtx) {
      return std::nullopt;
    }
    return nsCtx->getNamespaceUri(registry_.get(), dataEntity_, RcString(name.namespacePrefix));
  }

  bool isEmptyForSelector(css::SelectorTraversalBudget* budget) const {
    observeOccurrence();
    return IsSelectorEmpty(registry_.get(), dataEntity_, budget);
  }

  bool isKnownType() const {
    // XML elements without an SVG element type are matched too.
    const auto* type = registry_.get().try_get<ElementTypeComponent>(dataEntity_);
    return type != nullptr && type->type() != svg::ElementType::Unknown;
  }

  bool isLink() const {
    observeOtherKey();
    if (!tagName().name.equalsLowercase("a")) {
      return false;
    }
    if (hasAttribute(xml::XMLQualifiedNameRef("href"))) {
      return true;
    }
    const auto* attributes =
        registry_.get().try_get<donner::components::AttributesComponent>(dataEntity_);
    return attributes != nullptr && xml::components::FindXLinkAttributeName(
                                        registry_.get(), dataEntity_, *attributes, "href")
                                        .has_value();
  }

  bool isVisited() const {
    observeOtherKey();
    const auto* state = registry_.get().try_get<PseudoClassStateComponent>(dataEntity_);
    return state != nullptr && state->visited;
  }

  bool isHovered() const {
    observeOtherKey();
    const auto* state = registry_.get().try_get<PseudoClassStateComponent>(dataEntity_);
    return state != nullptr && state->hovered;
  }

  bool isActive() const {
    observeOtherKey();
    const auto* state = registry_.get().try_get<PseudoClassStateComponent>(dataEntity_);
    return state != nullptr && state->active;
  }

  bool isFocused() const {
    observeOtherKey();
    const auto* state = registry_.get().try_get<PseudoClassStateComponent>(dataEntity_);
    return state != nullptr && state->focused;
  }

  bool isFocusVisible() const {
    observeOtherKey();
    const auto* state = registry_.get().try_get<PseudoClassStateComponent>(dataEntity_);
    return state != nullptr && state->focusVisible;
  }

  bool isFocusWithin(css::SelectorTraversalBudget* budget = nullptr) const {
    observeOccurrence();
    for (const auto [entity, state] :
         registry_.get().view<const PseudoClassStateComponent>().each()) {
      if (budget != nullptr && !budget->consume()) {
        return false;
      }
      if (!state.focused) {
        continue;
      }
      for (Entity current = entity; current != entt::null;
           current = StyleParentElement(registry_.get(), current)) {
        if (budget != nullptr && !budget->consume()) {
          return false;
        }
        if (current == treeEntity_) {
          return true;
        }
      }
    }
    return false;
  }

  RcString id() const {
    observeOtherKey();
    if (const auto* component = registry_.get().try_get<IdComponent>(dataEntity_)) {
      return component->id();
    } else {
      return "";
    }
  }

  RcString className() const {
    observeOtherKey();
    if (const auto* component = registry_.get().try_get<ClassComponent>(dataEntity_)) {
      return component->className;
    } else {
      return "";
    }
  }

  bool hasAttribute(const xml::XMLQualifiedNameRef& name) const {
    observeOtherKey();
    if (const auto* component =
            registry_.get().try_get<donner::components::AttributesComponent>(dataEntity_)) {
      return component->hasAttribute(name);
    } else {
      return false;
    }
  }

  std::optional<RcString> getAttribute(const xml::XMLQualifiedNameRef& name) const {
    observeOtherKey();
    if (const auto* component =
            registry_.get().try_get<donner::components::AttributesComponent>(dataEntity_)) {
      return component->getAttribute(name);
    } else {
      return std::nullopt;
    }
  }

  SmallVector<xml::XMLQualifiedNameRef, 1> findMatchingAttributes(
      const xml::XMLQualifiedNameRef& matcher) const {
    observeOtherKey();
    if (const auto* component =
            registry_.get().try_get<donner::components::AttributesComponent>(dataEntity_)) {
      return component->findMatchingAttributes(matcher);
    } else {
      return {};
    }
  }

private:
  void observeOtherKey() const {
    if (tagOnly_) {
      *tagOnly_ = false;
    }
  }
  void observeOccurrence() const {
    observeOtherKey();
    if (subjectOnly_) {
      *subjectOnly_ = false;
    }
  }

  /**
   * Whether \p treeEntity is the root of an instantiated shadow tree (a `<use>` instance root, an
   * offscreen `<pattern>`/`<mask>` shadow root, or an external-`<use>` shadow root). A shadow root
   * is never a child or sibling of the elements around it, has no parent or siblings of its own,
   * and never matches `:root`.
   */
  bool isShadowTreeRoot(Entity treeEntity) const {
    return registry_.get().all_of<ShadowTreeRootComponent>(treeEntity) ||
           ExternalRootContext(registry_.get(), treeEntity) != nullptr;
  }

  /// The first element at or after \p target in the given direction, skipping shadow roots.
  std::optional<ShadowedElementAdapter> findElementSibling(
      Entity target, bool forward, css::SelectorTraversalBudget* budget) const {
    for (; target != entt::null;
         target = forward
                      ? registry_.get().get<donner::components::TreeComponent>(target).nextSibling()
                      : registry_.get()
                            .get<donner::components::TreeComponent>(target)
                            .previousSibling()) {
      if (!isShadowTreeRoot(target) && IsSelectorElement(registry_.get(), resolveData(target))) {
        return create(target);
      }
      if (budget != nullptr && !budget->consume()) {
        return std::nullopt;
      }
    }
    return std::nullopt;
  }

  /// Resolve a tree entity to its data entity: shadow entities proxy their light entity.
  Entity resolveData(Entity treeEntity) const {
    return StyleDataEntity(registry_.get(), treeEntity);
  }

  ShadowedElementAdapter create(Entity newTreeEntity) const {
    return ShadowedElementAdapter(registry_.get(), newTreeEntity, resolveData(newTreeEntity),
                                  subjectOnly_, tagOnly_);
  }

  std::reference_wrapper<const Registry> registry_;
  Entity treeEntity_;
  Entity dataEntity_;
  bool* subjectOnly_;
  bool* tagOnly_;
};

/**
 * Replace \p candidates with the positions of the rules of \p rules to test against an element:
 * the index's candidates, or every rule when the unindexed cascade is requested for testing.
 */
void CollectCandidateRules(std::span<const css::SelectorRule> rules, const RuleIndex& index,
                           const RuleIndexElementView& element, bool unindexed,
                           std::vector<std::uint32_t>& candidates) {
  UTILS_RELEASE_ASSERT_MSG(index.ruleCount() == rules.size(),
                           "Rule index is stale: rebuild it when its stylesheet changes");
  if (unindexed) {
    candidates.resize(rules.size());
    std::iota(candidates.begin(), candidates.end(), std::uint32_t{0});
  } else {
    index.collectCandidates(element, candidates);
  }
}

/// The calling thread's candidate list, reused across elements to avoid an allocation per
/// cascade; nothing cascades another element while it is in use.
std::vector<std::uint32_t>& CandidateList() {
  thread_local std::vector<std::uint32_t> candidates;
  return candidates;
}

/// The candidate list for one element's cascade. On release it frees the list if the cascade grew
/// it past \ref StyleSystem::kRetainedCandidateCapacity, so the thread keeps at most that many
/// entries between cascades.
class CandidateListScope {
public:
  CandidateListScope() : list_(CandidateList()) {}
  ~CandidateListScope() {
    if (list_.capacity() > StyleSystem::kRetainedCandidateCapacity) {
      std::vector<std::uint32_t>().swap(list_);
    }
  }
  CandidateListScope(const CandidateListScope&) = delete;
  CandidateListScope& operator=(const CandidateListScope&) = delete;

  std::vector<std::uint32_t>& list() { return list_; }

private:
  std::vector<std::uint32_t>& list_;
};

struct MatchedSelectorEntry {
  std::size_t selectorEntryIndex = 0;
  css::Specificity specificity;
};

std::optional<MatchedSelectorEntry> MatchSelectorRule(const css::SelectorRule& rule,
                                                      const ShadowedElementAdapter& adapter,
                                                      css::SelectorTraversalBudget* budget,
                                                      const RuleIndex* index = nullptr,
                                                      std::uint32_t position = 0) {
  css::SelectorMatchOptions<ShadowedElementAdapter> options;
  options.traversalBudget = budget;
  std::optional<MatchedSelectorEntry> bestMatch;
  for (std::size_t i = 0; i < rule.selector.entries.size(); ++i) {
    if (budget != nullptr && budget->rejected()) {
      return std::nullopt;
    }
    const auto& entry = rule.selector.entries[i];
    const bool matched = entry.matchesPattern(adapter, options);
    if (budget != nullptr && budget->rejected()) {
      return std::nullopt;
    }
    if (matched) {
      const css::Specificity specificity(index ? index->specificity(position, i)
                                               : entry.computeSpecificity());
      if (!bestMatch.has_value() || specificity > bestMatch->specificity) {
        bestMatch = MatchedSelectorEntry{
            .selectorEntryIndex = i,
            .specificity = specificity,
        };
      }
    }
  }

  return bestMatch;
}

std::optional<MatchedSelectorEntry> MatchCascadeCandidate(const css::SelectorRule& rule,
                                                          const ShadowedElementAdapter& element,
                                                          css::SelectorTraversalBudget& traversal,
                                                          CascadeAncestorFilter* filter,
                                                          const RuleIndex& index,
                                                          std::uint32_t position, bool unindexed) {
  if (filter && filter->rejects(element.entity(), index, position)) {
    return std::nullopt;
  }
  return MatchSelectorRule(rule, element, &traversal, unindexed ? nullptr : &index, position);
}

std::optional<std::size_t> ResolveOffset(const SourceRange& range, std::string_view source,
                                         bool end) {
  const FileOffset resolved = (end ? range.end : range.start).resolveOffset(source);
  return resolved.offset;
}

bool LocalRangeContainsOffset(const SourceRange& range, std::size_t localOffset) {
  const std::optional<std::size_t> start = ResolveOffset(range, std::string_view(), false);
  const std::optional<std::size_t> end = ResolveOffset(range, std::string_view(), true);
  return start.has_value() && end.has_value() && *start <= localOffset && localOffset < *end;
}

template <typename Visitor>
void AdmitRuleDeclarations(const css::SelectorRule& rule, css::Specificity specificity,
                           StyleResourceBudget& styleBudget, StyleCascadeCounters& counters,
                           Visitor&& visitor) {
  for (const auto& declaration : rule.declarations) {
    if (!styleBudget.reserveDeclarationApplication(declaration.values.size(),
                                                   declaration.sourceByteSize)) {
      return;
    }
    ++counters.declarationsApplied;
    visitor(declaration, specificity);
  }
}

void ParseRuleDeclaration(const css::Declaration& declaration, css::Specificity specificity,
                          PropertyRegistry& properties, ParseWarningSink& warningSink) {
  if (auto error = properties.parseProperty(declaration, specificity)) {
    constexpr std::size_t kMaximumStyleDiagnosticBytes = 4096;
    if (error->reason.size() > kMaximumStyleDiagnosticBytes) {
      error->reason =
          RcString(std::string_view(error->reason).substr(0, kMaximumStyleDiagnosticBytes));
    }
    warningSink.add(std::move(*error));
  }
}

const ComputedStyleComponent* FindRootStyle(const Registry& registry,
                                            const SVGDocumentContext* document) {
  if (document && registry.valid(document->rootEntity)) {
    return registry.try_get<ComputedStyleComponent>(document->rootEntity);
  }
  return nullptr;
}

const ComputedStyleComponent* FindParentStyle(const Registry& registry,
                                              const ExternalUseStyleContext* occurrence,
                                              Entity parent) {
  if (occurrence) {
    return &occurrence->parent;
  }
  return parent == entt::null ? nullptr : registry.try_get<ComputedStyleComponent>(parent);
}

bool RootStyleReady(const MatchedPropertiesKey& key, const SVGDocumentContext* document,
                    const Registry& registry, const ComputedStyleComponent* rootStyle) {
  return key.documentRoot || !document || !registry.valid(document->rootEntity) ||
         (rootStyle && rootStyle->style);
}

bool ParentStyleReady(const ExternalUseStyleContext* occurrence, Entity parent,
                      const ComputedStyleComponent* parentStyle) {
  return occurrence || parent == entt::null || (parentStyle && parentStyle->style);
}

void PopulateMatchedPropertiesKey(const Registry& registry,
                                  entt::basic_handle<const Registry> handle, Entity dataEntity,
                                  Entity parent, const StyleComponent* local,
                                  MatchedPropertiesKey& key) {
  const auto* type = registry.try_get<ElementTypeComponent>(dataEntity);
  key.localStyle = local;
  key.elementType = type ? std::optional(type->type()) : std::nullopt;
  key.noInheritPaint = parent != entt::null && registry.all_of<DoNotInheritFillOrStrokeTag>(parent);
  key.instanceSymbol =
      type && type->type() == ElementType::Symbol && IsDirectUseInstanceRoot(handle);
  key.stop = StopOpacityInput(registry, dataEntity);
  key.flood = FloodOpacityInput(registry, dataEntity);
  const auto* document = registry.ctx().find<SVGDocumentContext>();
  key.documentRoot = document && document->rootEntity == handle.entity();
  if (key.documentRoot) {
    if (const auto* uaRootColor = registry.ctx().find<UserAgentRootColorContext>()) {
      key.userAgentRootColor = uaRootColor->color;
    }
  }
}

struct MatchedCacheState {
  const SVGDocumentContext* document = nullptr;
  const ComputedStyleComponent* rootStyle = nullptr;
  const ComputedStyleComponent* parentStyle = nullptr;
  bool parentReady = false;
  bool rootReady = false;
  bool cacheEnabled = false;
  bool initiallyCacheable = false;
  bool countedCacheMiss = false;
};

void SetMatchedKeyRecords(MatchedPropertiesKey& key, const MatchedCacheState& state) {
  key.parent = state.parentStyle ? state.parentStyle->style : nullptr;
  key.root = nullptr;
  if (!key.documentRoot && state.rootStyle) {
    key.root = state.rootStyle->style;
  }
}

/// External roots inherit the host paint; other elements respect the parent paint barrier.
bool CanInheritPaint(const Registry& registry, Entity parent,
                     const ExternalUseStyleContext* occurrence = nullptr) {
  return occurrence || parent == entt::null ||
         !registry.all_of<DoNotInheritFillOrStrokeTag>(parent);
}

// Authored custom names sort before the supported element-specific property names.
bool HasLocalCustomProperties(const PropertyRegistry& properties) {
  const auto& deferred = properties.unparsedProperties;
  return !deferred.empty() && std::string_view(deferred.begin()->first).starts_with("--");
}

CustomPropertyMap::Action CustomPropertyAction(const css::Declaration& declaration) {
  using Action = CustomPropertyMap::Action;
  const auto params = parser::PropertyParseFnParams::Create(declaration, css::Specificity(),
                                                            parser::PropertyParseBehavior::Default);
  switch (params.explicitState) {
    case PropertyState::ExplicitInitial: return Action::Initial;
    case PropertyState::Inherit: return Action::Inherit;
    case PropertyState::ExplicitUnset: return Action::Unset;
    default: return Action::Set;
  }
}

using CustomTokens = std::span<const css::ComponentValue>;

std::optional<CustomTokens> InheritedVariable(const ComputedStyle& record, std::string_view name) {
  const auto* value = record.customProperties ? record.customProperties->find(name) : nullptr;
  return value ? std::optional(value->tokens()) : std::nullopt;
}

// Definitions borrow the winning declarations until the graph has published all its results.
// Each retained sequence is admitted immediately, before any subsequent expansion can reference it.
class CustomVariableOverlay {
public:
  void collect(const RcString& name, const css::Declaration& decl) {
    const auto action = CustomPropertyAction(decl);
    if (action == CustomPropertyMap::Action::Inherit ||
        action == CustomPropertyMap::Action::Unset) {
      return;
    }
    const bool initial = action == CustomPropertyMap::Action::Initial;
    definitions_.push_back({std::string_view(name),
                            initial ? std::nullopt : std::optional(CustomTokens(decl.values))});
    changes_.push_back({name, CustomPropertyMap::Action::Initial, nullptr});
    hasReferences_ |= !initial && decl.variableReferences != css::VariableReferences::None;
  }

  bool apply(ComputedStyle& record, StyleSystem::CascadePass& pass, ParseWarningSink& warnings) {
    const auto& account = pass.budget.retainedStyleBytes();
    if (hasReferences_) {
      if (!resolve(record, pass, warnings)) {
        return false;
      }
    } else {
      for (std::size_t i = 0; i < definitions_.size(); ++i) {
        if (definitions_[i].value && !store(i, *definitions_[i].value, account)) {
          return false;
        }
      }
    }
    auto next = CustomPropertyMap::Overlay(account, record.customProperties, changes_);
    if (!next) {
      return false;
    }
    record.customProperties = std::move(*next);
    return true;
  }

private:
  bool store(std::size_t i, CustomTokens value,
             const std::shared_ptr<RetainedStyleBytes>& account) {
    changes_[i].value = TokenSequence::Create(account, value);
    changes_[i].action = CustomPropertyMap::Action::Set;
    return bool(changes_[i].value);
  }

  bool resolve(const ComputedStyle& record, StyleSystem::CascadePass& pass,
               ParseWarningSink& warnings) {
    const css::VariableOutputs outputs{
        [&](std::size_t i) -> std::optional<CustomTokens> {
          return changes_[i].value ? std::optional(changes_[i].value->tokens()) : std::nullopt;
        },
        [&](std::size_t i, css::VariableSubstitutionResult value) {
          if (value.status == css::VariableSubstitutionStatus::LimitExceeded &&
              pass.budget.reportVariableLimitWarning()) {
            warnings.add(ParseDiagnostic::Error("CSS variable substitution limit exceeded",
                                                FileOffset::Offset(0)));
          }
          return value.status != css::VariableSubstitutionStatus::Resolved ||
                 store(i, value.values, pass.budget.retainedStyleBytes());
        }};
    return css::ResolveVariableDefinitions(
        definitions_, [&](std::string_view name) { return InheritedVariable(record, name); },
        outputs, {},
        [&](std::size_t components, std::size_t bytes) {
          return pass.budget.reserveGeneratedDeclarationWork(components, bytes);
        });
  }

  std::vector<css::VariableDefinition> definitions_;
  std::vector<CustomPropertyMap::Change> changes_;
  bool hasReferences_ = false;
};

[[gnu::noinline]] void ResolveCustomProperties(ComputedStyle& record,
                                               StyleSystem::CascadePass& pass,
                                               ParseWarningSink& warnings) {
  auto& deferred = record.properties.unparsedProperties;
  auto firstOrdinary = deferred.begin();
  CustomVariableOverlay overlay;
  while (firstOrdinary != deferred.end() &&
         std::string_view(firstOrdinary->first).starts_with("--")) {
    overlay.collect(firstOrdinary->first, firstOrdinary->second.declaration);
    ++firstOrdinary;
  }
  const bool accepted = !pass.budget.rejected() && overlay.apply(record, pass, warnings);
  deferred.erase(deferred.begin(), firstOrdinary);
  if (!accepted) {
    // A refused override must not expose the inherited value it replaced.
    record.customProperties.reset();
    pass.cache.clear();
    pass.budget.noteRetainedCustomPropertyRefusal();
  }
}

void RetainComputedRecord(StyleSystem::CascadePass& pass, ComputedStyle& record,
                          ComputedStyleComponent& computedStyle,
                          const ComputedResourceOpacities& resourceOpacities) {
  if (pass.staging) {
    record.resourceOpacities = resourceOpacities;
    return;
  }
  const std::size_t retainedBytes = record.properties.complexPropertyBytes();
  if (!pass.budget.canRetainComputedStyle(retainedBytes)) {
    pass.cache.clear();
  }
  if (pass.budget.retainComputedStyle(record, retainedBytes)) {
    record.resourceOpacities = resourceOpacities;
  } else {
    // Once the aggregate retained-byte budget is exhausted, use bounded initial styles for the
    // remainder of the pass instead of retaining attacker-sized local or inherited vectors.
    computedStyle.externalFill = false;
    computedStyle.externalStroke = false;
    record.properties = PropertyRegistry();
    record.customProperties.reset();
    record.resourceOpacities = ComputedResourceOpacities();
  }
}

bool FindAndInstallMatchedStyle(const Registry& registry, MatchedPropertiesCache& cache,
                                Entity parent, MatchedPropertiesKey& key,
                                std::size_t matchedDeclarationParsesSkipped,
                                StyleResourceBudget& styleBudget, StyleCascadeCounters& counters,
                                ComputedStyleComponent& computed, MatchedCacheState& state) {
  const auto* parentRecord = state.parentStyle ? state.parentStyle->style.get() : nullptr;
  const auto* rootRecord =
      !key.documentRoot && state.rootStyle ? state.rootStyle->style.get() : nullptr;
  const MatchedPropertiesEntry* entry = cache.find(key, parentRecord, rootRecord);
  if (!entry || !ChargeCachedResourceOpacityWork(entry->style->properties, styleBudget, counters)) {
    return false;
  }
  const bool allowPaint = CanInheritPaint(registry, parent);
  computed.externalFill =
      ExternalPaintOrigin(entry->fillState, false, state.parentStyle, false, allowPaint);
  computed.externalStroke =
      ExternalPaintOrigin(entry->strokeState, false, state.parentStyle, true, allowPaint);
  computed.style = entry->style;
  ++counters.matchedPropertiesCacheHits;
  counters.declarationParsesSkipped += matchedDeclarationParsesSkipped;
  return true;
}

MatchedCacheState PrepareMatchedCacheState(const Registry& registry, Entity dataEntity,
                                           Entity parent, const ExternalUseStyleContext* occurrence,
                                           bool declarationsStreamed,
                                           const MatchedPropertiesKey& key,
                                           const StyleResourceBudget& styleBudget) {
  MatchedCacheState state;
  state.document = registry.ctx().find<SVGDocumentContext>();
  state.rootStyle = FindRootStyle(registry, state.document);
  state.parentStyle = FindParentStyle(registry, occurrence, parent);
  state.rootReady = RootStyleReady(key, state.document, registry, state.rootStyle);
  state.parentReady = ParentStyleReady(occurrence, parent, state.parentStyle);
  state.cacheEnabled = !registry.ctx().contains<DisableMatchedPropertiesCacheForTesting>();
  const bool intrinsicallyCacheable = !declarationsStreamed && !occurrence &&
                                      !registry.all_of<AnimatedValuesComponent>(dataEntity) &&
                                      !styleBudget.rejected() && key.cacheable();
  state.initiallyCacheable = state.cacheEnabled && intrinsicallyCacheable;
  return state;
}

bool TryInstallMatchedStyle(const Registry& registry, MatchedPropertiesCache& cache, Entity parent,
                            MatchedPropertiesKey& key, std::size_t deferredDeclarations,
                            StyleResourceBudget& styleBudget, StyleCascadeCounters& counters,
                            ComputedStyleComponent& computed, MatchedCacheState& state) {
  if (!state.initiallyCacheable || !state.parentReady || !state.rootReady) {
    if (state.initiallyCacheable) {
      ++counters.matchedPropertiesCacheMisses;
      state.countedCacheMiss = true;
    } else if (state.cacheEnabled) {
      ++counters.matchedPropertiesCacheUncacheable;
    }
    return false;
  }
  if (!FindAndInstallMatchedStyle(registry, cache, parent, key, deferredDeclarations, styleBudget,
                                  counters, computed, state)) {
    ++counters.matchedPropertiesCacheMisses;
    state.countedCacheMiss = true;
    return false;
  }
  return true;
}

bool TryInstallLateMatchedStyle(const Registry& registry, MatchedPropertiesCache& cache,
                                Entity parent, MatchedPropertiesKey& key, bool warningBeforeParent,
                                StyleResourceBudget& styleBudget, StyleCascadeCounters& counters,
                                ComputedStyleComponent& computed, MatchedCacheState& state) {
  if (!state.initiallyCacheable || warningBeforeParent || styleBudget.rejected()) {
    return false;
  }
  state.rootStyle = FindRootStyle(registry, state.document);
  state.rootReady = RootStyleReady(key, state.document, registry, state.rootStyle);
  if (!state.rootReady || !FindAndInstallMatchedStyle(registry, cache, parent, key, 0, styleBudget,
                                                      counters, computed, state)) {
    return false;
  }
  if (state.countedCacheMiss) {
    --counters.matchedPropertiesCacheMisses;
    state.countedCacheMiss = false;
  }
  return true;
}

bool FinishMatchedCacheMiss(const Registry& registry, MatchedPropertiesCache& cache,
                            MatchedPropertiesKey& key, PropertyState fillState,
                            PropertyState strokeState, bool warningBeforeParent,
                            std::size_t warningAttemptsAfterParent, ParseWarningSink& warningSink,
                            StyleResourceBudget& styleBudget, StyleCascadeCounters& counters,
                            ComputedStyleComponent& computed, MatchedCacheState& state) {
  const bool warningAfterParent = warningSink.warningAttempts() != warningAttemptsAfterParent;
  if (state.countedCacheMiss &&
      (styleBudget.rejected() || warningBeforeParent || warningAfterParent)) {
    --counters.matchedPropertiesCacheMisses;
    ++counters.matchedPropertiesCacheUncacheable;
    state.countedCacheMiss = false;
  }
  if (!state.initiallyCacheable || styleBudget.rejected() || warningBeforeParent ||
      warningAfterParent) {
    return false;
  }
  state.rootStyle = FindRootStyle(registry, state.document);
  SetMatchedKeyRecords(key, state);
  return cache.insert(key, MatchedPropertiesEntry{computed.style, fillState, strokeState});
}

}  // namespace

std::shared_ptr<AnimationContextualWorkBudget>
StyleResourceBudget::contextualAnimationWorkBudget() {
  if (!contextualAnimationWork_) {
    contextualAnimationWork_ = std::make_shared<AnimationContextualWorkBudget>();
  }
  return contextualAnimationWork_;
}

void StyleResourceBudget::resetContextualAnimationWork() {
  if (contextualAnimationWork_) {
    contextualAnimationWork_->reset();
  }
}

StyleResourceBudget::ActiveRegistryScope::ActiveRegistryScope(StyleResourceBudget& budget,
                                                              Registry& registry)
    : budget_(budget), registry_(&registry), inserted_(budget.activeRegistries_.insert(&registry)) {
  if (!inserted_) {
    return;
  }
  boundContextualWork_ = budget_.contextualAnimationWorkBudget();
  auto* context = registry.ctx().find<AnimationContextualWorkContext>();
  hadContext_ = context != nullptr;
  if (context) {
    previousContext_ = std::exchange(context->budget, boundContextualWork_);
  } else {
    registry.ctx().emplace<AnimationContextualWorkContext>(
        AnimationContextualWorkContext{boundContextualWork_});
  }
  if (auto* animationBudget = registry.ctx().find<AnimationResourceBudget>()) {
    previousBudget_ = animationBudget->contextualWorkBudget();
    animationBudget->resetContextualWork();
    animationBudget->setContextualWorkBudget(boundContextualWork_);
  }
}

StyleResourceBudget::ActiveRegistryScope::~ActiveRegistryScope() {
  if (!inserted_) {
    return;
  }
  if (auto* context = registry_->ctx().find<AnimationContextualWorkContext>();
      context && context->budget == boundContextualWork_) {
    if (hadContext_) {
      context->budget = previousContext_;
    } else {
      registry_->ctx().erase<AnimationContextualWorkContext>();
    }
  }
  if (auto* animationBudget = registry_->ctx().find<AnimationResourceBudget>();
      animationBudget && animationBudget->contextualWorkBudget() == boundContextualWork_) {
    animationBudget->setContextualWorkBudget(previousBudget_);
  }
  budget_.activeRegistries_.erase(registry_);
}

namespace {

constexpr std::size_t kWorkerWarningBytes = 256 * 1024;
constexpr std::size_t kPhaseReasonBytes = 32 * 1024;
constexpr std::size_t kPhaseWarningCount = 64;

struct WarningRange {
  std::size_t first = 0, count = 0, attempts = 0;
};

struct WarningPage;
struct ElementDiagnostics {
  const WarningPage* page = nullptr;
  WarningRange before, after;
};

/// One fixed allocation. Text is copied directly from the parser's temporary diagnostic.
struct WarningPage {
  struct Entry {
    DiagnosticSeverity severity;
    SourceRange range{FileOffset::Offset(0), FileOffset::Offset(0)};
    std::uint32_t offset, length;
  };

  explicit WarningPage(std::shared_ptr<const StyleSystem::PreparationLease> reservation)
      : lease(std::move(reservation)) {}

  bool append(const ParseDiagnostic& diagnostic) {
    const auto length = diagnostic.reason.size();
    if (count == entries.size() || length > text.size() - used) {
      return false;
    }
    auto& entry = entries[count++];
    entry = {diagnostic.severity, diagnostic.range, static_cast<std::uint32_t>(used),
             static_cast<std::uint32_t>(length)};
    std::copy_n(diagnostic.reason.data(), length, text.data() + used);
    used += length;
    return true;
  }

  bool matches(const WarningRange& range, const ParseWarningSink& result) const {
    if (result.resourceLimitExceeded() || result.warningAttempts() != range.attempts ||
        result.warnings().size() != range.count) {
      return false;
    }
    for (std::size_t i = 0; i < range.count; ++i) {
      const auto& saved = entries[range.first + i];
      const auto& actual = result.warnings()[i];
      if (saved.severity != actual.severity || saved.range != actual.range ||
          std::string_view(text.data() + saved.offset, saved.length) !=
              std::string_view(actual.reason)) {
        return false;
      }
    }
    return true;
  }

  bool commit(ParseWarningSink& destination, ParseWarningSink& canonical,
              const WarningRange& range) const {
    if (!matches(range, canonical)) {
      destination.merge(std::move(canonical));
      return false;
    }
    destination.mergeRecorded(range.count, range.attempts, false, [&](std::size_t i) {
      const auto& entry = entries[range.first + i];
      return ParseDiagnostic{entry.severity,
                             RcString(std::string_view(text.data() + entry.offset, entry.length)),
                             entry.range};
    });
    return range.attempts != 0;
  }

  std::shared_ptr<const StyleSystem::PreparationLease> lease;
  std::array<char, 64 * 1024> text;
  std::array<Entry, 256> entries;
  std::array<ElementDiagnostics, 32> groups;
  std::size_t used = 0, count = 0, groupCount = 0;
};

static_assert(sizeof(WarningPage) <= kWorkerWarningBytes);

/// Flush the first phase before serial parent recursion and the second on every return path.
class OrderedElementWarnings {
public:
  OrderedElementWarnings(ParseWarningSink& sink, const ElementDiagnostics* staged,
                         ParseWarningSink* workerAfter, std::size_t* used)
      : sink_(sink), staged_(staged), workerAfter_(workerAfter), used_(used) {
    if (staged) {
      canonical_.emplace(sink.remainingAllowance());
    }
  }

  ParseWarningSink& before() { return canonical_ ? *canonical_ : sink_; }
  ParseWarningSink& after() {
    if (staged_) {
      canonical_.emplace(sink_.remainingAllowance());
      return *canonical_;
    }
    return workerAfter_ ? *workerAfter_ : sink_;
  }
  void beforeParent() {
    if (staged_ && !flushed_) {
      *used_ += staged_->page->commit(sink_, *canonical_, staged_->before);
      canonical_.reset();
      flushed_ = true;
    }
  }
  ~OrderedElementWarnings() {
    if (staged_) {
      beforeParent();
      if (canonical_) {
        *used_ += staged_->page->commit(sink_, *canonical_, staged_->after);
      }
    }
  }

private:
  ParseWarningSink& sink_;
  const ElementDiagnostics* staged_;
  ParseWarningSink* workerAfter_;
  std::size_t* used_;
  std::optional<ParseWarningSink> canonical_;
  bool flushed_ = false;
};

}  // namespace

/// A bounded match transcript borrows immutable rules until the pass owner rejoins.
struct StyleSystem::RuleTrace {
  struct Match {
    std::uint64_t revision;
    std::size_t ordinal;
    std::uint32_t position;
    const css::SelectorRule* rule;
    css::Specificity specificity;
  };

  // A prior full-key hit or successful insertion already set the clock bit. An insertion
  // can move bucket entries even without evicting one, so retain the installed slot instead.
  struct CacheHit {
    const ComputedStyleComponent* installed = nullptr;
    const ComputedStyle* parent = nullptr;
    const ComputedStyle* root = nullptr;
    std::uint64_t epoch = 0;
  };

  CacheHit* hit = nullptr;
  const ComputedStyleComponent* parentSlot = nullptr;
  Entity parentEntity = entt::null;
  const ComputedStyleComponent* rootSlot = nullptr;
  bool needsRoot = false;
  bool needsParent = false;

  bool canonicalContextMatches(const ComputedStyleComponent* parent, const CacheHit& saved) const {
    const auto* parentRecord = parent ? parent->style.get() : nullptr;
    const auto* rootRecord = rootSlot ? rootSlot->style.get() : nullptr;
    return (!needsParent || parentRecord) && (!needsRoot || rootRecord) &&
           parentRecord == saved.parent && rootRecord == saved.root &&
           (!parent || (!parent->externalFill && !parent->externalStroke));
  }

  bool canUsePriorHit(const StyleSystem::CascadePass& pass,
                      const ComputedStyleComponent* parent) const {
    return hit && hit->installed && pass.cache.evictionEpoch() == hit->epoch &&
           canonicalContextMatches(parent, *hit);
  }

  static bool mayDeferMaterialization(const RuleTrace* trace, const MatchedCacheState& state) {
    return trace && trace->replayed && !trace->diagnostics && !state.parentReady &&
           state.initiallyCacheable;
  }

  void replayAncestorWork(StyleAncestorFilter* filter, Entity entity,
                          StyleCascadeCounters& counters) const {
    if (filterSynchronized) {
      UTILS_RELEASE_ASSERT(filter);
      filter->synchronizeTo(entity);
      counters.ancestorFilterRejections += filterRejections;
      counters.ancestorFilterFalsePositives += filterFalsePositives;
    }
  }

  bool usePriorHit(StyleSystem::CascadePass& pass, Entity entity) {
    if (!canUsePriorHit(pass, parentSlot) ||
        !pass.budget.tryReplayCacheHit(work.rules, work.applications, work.components, work.bytes,
                                       work.traversal)) {
      return false;
    }
    replayAncestorWork(pass.ancestorFilter, entity, pass.counters);
    installPriorHit(pass.counters);
    return true;
  }

  void installPriorHit(StyleCascadeCounters& counters) {
    *slot = *hit->installed;
    priorHitReused = true;
    ++counters.elementsCascaded;
    counters.rulesTested += work.rules;
    counters.rulesMatched += count;
    counters.declarationsApplied += work.applications;
    ++counters.matchedPropertiesCacheHits;
    counters.declarationParsesSkipped += work.applications;
    replayed = true;
  }

  static void rememberHit(RuleTrace* trace, const MatchedPropertiesCache& cache) {
    if (!trace || !trace->hit || trace->slot->externalFill || trace->slot->externalStroke ||
        !trace->slot->properties()->unparsedProperties.empty()) {
      return;
    }
    *trace->hit = {trace->slot, trace->parentSlot ? trace->parentSlot->style.get() : nullptr,
                   trace->rootSlot ? trace->rootSlot->style.get() : nullptr, cache.evictionEpoch()};
  }

  static void rememberCacheOutcome(RuleTrace* capture, RuleTrace* replay,
                                   const MatchedPropertiesCache& cache) {
    rememberHit(replay, cache);
    if (capture) {
      capture->cacheableStyle = true;
    }
  }

  static OrderedElementWarnings diagnosticsFor(RuleTrace* replay, ParseWarningSink& sink,
                                               ParseWarningSink* after) {
    return OrderedElementWarnings(sink, replay ? replay->diagnostics.get() : nullptr, after,
                                  replay ? &replay->reusedWarningPhases : nullptr);
  }

  static void bindPreparedInputs(RuleTrace* capture, const Registry& registry, Entity parent,
                                 const MatchedPropertiesKey& key, const MatchedCacheState& state) {
    if (capture) {
      capture->parentSlot = state.parentStyle;
      capture->parentEntity = parent;
      capture->needsParent = parent != entt::null;
      capture->needsRoot =
          !key.documentRoot && state.document && registry.valid(state.document->rootEntity);
      capture->rootSlot = capture->needsRoot ? state.rootStyle : nullptr;
    }
    UTILS_RELEASE_ASSERT_MSG(state.parentReady, "prepared style parent must be published");
    UTILS_RELEASE_ASSERT_MSG(state.rootReady || (capture && capture->rootPrefix),
                             "prepared style root must be published");
  }

  struct Work {
    std::size_t rules, applications, components, bytes, traversal;

    static Work read(const StyleResourceBudget& budget) {
      return {budget.ruleElementMatches(), budget.declarationApplications(),
              budget.declarationComponentWork(), budget.declarationByteWork(),
              budget.selectorTraversal().steps()};
    }
    Work operator-(const Work& before) const {
      return {rules - before.rules, applications - before.applications,
              components - before.components, bytes - before.bytes, traversal - before.traversal};
    }

    bool tryChargeTogether(const Work& other, StyleResourceBudget& budget) const {
      constexpr auto maximum = std::numeric_limits<std::size_t>::max();
      if (other.rules > maximum - rules || other.applications > maximum - applications ||
          other.components > maximum - components || other.bytes > maximum - bytes ||
          other.traversal > maximum - traversal) {
        return false;
      }
      return budget.tryReplayCacheHit(rules + other.rules, applications + other.applications,
                                      components + other.components, bytes + other.bytes,
                                      traversal + other.traversal);
    }
  };

  struct Capture {
    RuleTrace* trace;
    const StyleResourceBudget& budget;
    Work before;
    const AncestorFilterCheck& filter;
    const StyleCascadeCounters& counters;
    std::uint64_t rejections;
    std::uint64_t falsePositives;
    Capture(RuleTrace* trace, const StyleResourceBudget& budget, const AncestorFilterCheck& filter,
            const StyleCascadeCounters& counters)
        : trace(trace),
          budget(budget),
          before(trace ? Work::read(budget) : Work{}),
          filter(filter),
          counters(counters),
          rejections(counters.ancestorFilterRejections),
          falsePositives(counters.ancestorFilterFalsePositives) {}
    void append(Match match) const {
      if (trace) {
        trace->append(match);
      }
    }
    ~Capture() {
      if (trace) {
        trace->work = Work::read(budget) - before;
        trace->filterSynchronized = filter.synchronized();
        trace->filterRejections = counters.ancestorFilterRejections - rejections;
        trace->filterFalsePositives = counters.ancestorFilterFalsePositives - falsePositives;
        trace->complete = !budget.rejected() && trace->count <= trace->matches.size();
      }
    }
  };

  template <typename Accept>
  bool reuseTagMatches(StyleResourceBudget& budget, StyleCascadeCounters& counters,
                       Accept&& accept) {
    const auto* witness = tagWitness;
    if (!witness ||
        !budget.canReserveDeclarationWork(witness->work.applications, witness->work.components,
                                          witness->work.bytes) ||
        !budget.tryReplaySelectorWork(witness->work.rules, witness->work.traversal)) {
      return false;
    }
    work = witness->work;
    borrowedMatches = witness->recordedMatches();
    count = witness->count;
    complete = true;
    counters.rulesTested += work.rules;
    for (std::size_t i = 0; i < count; ++i) {
      accept(recordedMatches()[i]);
    }
    return true;
  }

  template <typename Accept>
  static bool reuseSelectorWork(RuleTrace* capture, RuleTrace* replay, Entity treeEntity,
                                StyleResourceBudget& budget, StyleCascadeCounters& counters,
                                StyleAncestorFilter* filter, const Accept& accept) {
    if (replay && replay->replayMatches(budget, counters, accept)) {
      replay->replayAncestorWork(filter, treeEntity, counters);
      return true;
    }
    return capture && capture->reuseTagMatches(budget, counters, accept);
  }

  static std::pair<bool*, bool*> observation(RuleTrace* capture) {
    if (!capture) {
      return {};
    }
    return {capture->subjectOnly ? &capture->subjectOnly : nullptr,
            capture->tagOnly ? &capture->tagOnly : nullptr};
  }

  void append(Match match) {
    if (count < matches.size()) {
      matches[count++] = match;
    } else {
      count = matches.size() + 1;
    }
  }

  bool tryCharge(StyleResourceBudget& budget) {
    replayed = complete &&
               budget.canReserveDeclarationWork(work.applications, work.components, work.bytes) &&
               budget.tryReplaySelectorWork(work.rules, work.traversal);
    return replayed;
  }

  template <typename Accept>
  bool replayMatches(StyleResourceBudget& budget, StyleCascadeCounters& counters, Accept&& accept) {
    if (!tryCharge(budget)) {
      return false;
    }
    counters.rulesTested += work.rules;
    for (std::size_t i = 0; i < count; ++i) {
      accept(recordedMatches()[i]);
    }
    return true;
  }

  std::array<Match, 4> matches{};
  // Both traces stay in this batch until owner replay finishes.
  const Match* borrowedMatches = nullptr;

  const Match* recordedMatches() const {
    return borrowedMatches ? borrowedMatches : matches.data();
  }
  std::size_t count = 0;
  Work work{};
  ComputedStyleComponent* slot = nullptr;
  bool originalExternalFill = false;
  bool originalExternalStroke = false;

  void restoreOriginalSlot() const {
    slot->style.reset();
    slot->externalFill = originalExternalFill;
    slot->externalStroke = originalExternalStroke;
  }
  bool complete = false;
  bool replayed = false;
  bool priorHitReused = false;
  bool rootPrefix = false;
  static constexpr std::uint32_t kNoBorrowedStyle = std::numeric_limits<std::uint32_t>::max();
  std::uint32_t borrowedStyle = kNoBorrowedStyle;
  bool publishSlot = true;
  bool subjectOnly = false;
  bool cacheableStyle = false;
  bool tagOnly = false;
  const RuleTrace* tagWitness = nullptr;
  const xml::XMLQualifiedName* tag = nullptr;
  std::optional<RcString> tagNamespaceUri;
  ElementType tagElementType = ElementType::Unknown;
  bool svgNamespace = false;
  bool defaultTagStyle = false;
  bool filterSynchronized = false;
  std::uint64_t filterRejections = 0;
  std::uint64_t filterFalsePositives = 0;
  std::shared_ptr<const ElementDiagnostics> diagnostics;
  std::size_t reusedWarningPhases = 0;
};

/// Each entity's work has one dense slot. Both arrays are frozen while workers are running.
struct StyleSystem::RuleTraces {
  entt::sparse_set ownedIndex;
  const entt::sparse_set* preparedIndex = nullptr;
  const entt::sparse_set& entities() const { return preparedIndex ? *preparedIndex : ownedIndex; }
  std::vector<RuleTrace> entries;

  bool collectRootChain(const Registry& view, Entity entity, std::vector<Entity>& chain) {
    while (entity != entt::null) {
      const auto* slot = view.try_get<ComputedStyleComponent>(entity);
      if (slot && slot->style) {
        break;
      }
      auto* trace = find(entity);
      if (!trace || trace->rootPrefix) {
        return false;
      }
      trace->rootPrefix = true;
      chain.push_back(entity);
      entity = view.get<donner::components::TreeComponent>(entity).parent();
    }
    return true;
  }

  void clear() {
    entries.clear();
    ownedIndex.clear();
  }

  RuleTrace* find(Entity entity) {
    const auto& index = entities();
    return index.contains(entity) ? &entries[index.index(entity)] : nullptr;
  }
};

namespace {
std::unique_ptr<CascadeAncestorFilter> MakeAncestorFilter(const Registry& registry,
                                                          StyleCascadeCounters& counters) {
  const auto* provider = registry.ctx().find<CascadeAncestorFilters>();
  return provider && provider->create ? provider->create(registry, counters) : nullptr;
}
}  // namespace

/// Owns the serial-only operations for one synchronous cascade, including missing parents.
class StyleSystem::SerialCascade {
public:
  SerialCascade(Registry& registry, ParseWarningSink& warnings, RuleTraces* traces = nullptr,
                bool enableFilter = false, bool enableTestFilter = false,
                const std::unique_ptr<DocumentLayerOrder>* preparedLayers = nullptr)
      : registry_(registry),
        warnings_(warnings),
        traces_(traces),
        layers_(preparedLayers ? nullptr : DocumentLayerOrder::Build(registry)),
        pass_{GetStyleResourceBudget(registry), GetStyleCascadeMetrics(registry).counters,
              GetMatchedPropertiesCache(registry)},
        ancestorFilter_(registry, pass_.counters, enableFilter) {
    pass_.layers = preparedLayers ? preparedLayers->get() : layers_.get();
    if (pass_.layers) {
      pass_.layers->reportRefusal(warnings);
    }
    pass_.ancestorFilter = ancestorFilter_.get();
    if (enableTestFilter) {
      testFilter_ = MakeAncestorFilter(registry, pass_.counters);
      pass_.testFilter = testFilter_.get();
    }
  }

  const ComputedStyleComponent& compute(Entity entity) {
    auto* trace = traces_ ? traces_->find(entity) : nullptr;
    auto& slot = trace ? *trace->slot : registry_.get_or_emplace<ComputedStyleComponent>(entity);
    if (slot.style) {
      return slot;
    }
    if (!trace || !(trace->usePriorHit(pass_, entity) || usePriorHitsWithParent(*trace, entity))) {
      computePropertiesInto(registry_, entity, slot, pass_, warnings_, this, nullptr, nullptr,
                            trace);
    }
    if (trace) {
      countTrace(*trace);
    }
    return slot;
  }

  std::size_t countRecordedWork(StyleCascadeMetrics& metrics) const {
    metrics.preparedWarningPhases += reusedWarningPhases_;
    metrics.reusedCanonicalHits += reusedCanonicalHits_;
    return acceptedTraces_;
  }

  static void publishMissingParent(SerialCascade* serial, Entity parent, MatchedCacheState& state) {
    if (!state.parentReady) {
      UTILS_RELEASE_ASSERT(serial);
      state.parentStyle = &serial->compute(parent);
    }
  }

  AnimationResourceBudget* animationBudget() {
    return registry_.ctx().find<AnimationResourceBudget>();
  }

  void rejectExternalResource() { StyleSystem::rejectExternalHostResource(registry_); }

private:
  void countTrace(const RuleTrace& trace) {
    acceptedTraces_ += trace.replayed;
    reusedWarningPhases_ += trace.reusedWarningPhases;
    reusedCanonicalHits_ += trace.priorHitReused;
  }

  bool usePriorHitsWithParent(RuleTrace& child, Entity entity) {
    if (!child.hit || !child.hit->installed || !child.parentSlot || child.parentSlot->style) {
      return false;
    }
    auto* parent = traces_->find(child.parentEntity);
    if (!parent || !parent->canUsePriorHit(pass_, parent->parentSlot) ||
        !child.canUsePriorHit(pass_, parent->hit->installed) ||
        !child.work.tryChargeTogether(parent->work, pass_.budget)) {
      return false;
    }
    // The child has already paid the work that precedes parent recursion. Both probes would
    // hit marked entries and leave the clock untouched, so install the parent before the child.
    child.replayAncestorWork(pass_.ancestorFilter, entity, pass_.counters);
    parent->replayAncestorWork(pass_.ancestorFilter, child.parentEntity, pass_.counters);
    parent->installPriorHit(pass_.counters);
    countTrace(*parent);
    child.installPriorHit(pass_.counters);
    return true;
  }

  Registry& registry_;
  ParseWarningSink& warnings_;
  RuleTraces* traces_;
  std::unique_ptr<DocumentLayerOrder> layers_;
  CascadePass pass_;
  PassAncestorFilter ancestorFilter_;
  std::unique_ptr<CascadeAncestorFilter> testFilter_;
  std::size_t acceptedTraces_ = 0;
  std::size_t reusedWarningPhases_ = 0;
  std::size_t reusedCanonicalHits_ = 0;
};

class StyleSystem::PreparationLease {
public:
  PreparationLease(std::shared_ptr<RetainedStyleBytes> account, std::size_t bytes)
      : account_(std::move(account)), bytes_(bytes) {}
  ~PreparationLease() { account_->releasePreparation(bytes_); }
  PreparationLease(const PreparationLease&) = delete;
  PreparationLease& operator=(const PreparationLease&) = delete;

private:
  std::shared_ptr<RetainedStyleBytes> account_;
  std::size_t bytes_;
};

namespace {
struct ShadowStyleWitness {
  Entity data = entt::null;
  const xml::XMLQualifiedName* tag = nullptr;
  const ComputedStyle* parent = nullptr;
  bool noInheritPaint = false;
};
struct ShadowParentWitness {
  Entity entity = entt::null;
  const ComputedStyleComponent* style = nullptr;
  bool noInheritPaint = false;
};

constexpr std::size_t kShadowStyleWitnesses = 64;
}  // namespace

std::size_t StyleSystem::PreparedBatch::workerReservationBytes() {
  return StagedRecords::kMaximumBytes + MatchedPropertiesCache::workerMetadataBytes() +
         sizeof(WarningPage) + sizeof(ShadowParentWitness) +
         kShadowStyleWitnesses * (sizeof(ShadowStyleWitness) + 2 * sizeof(void*));
}

class StyleSystem::PreparedBatch::Worker {
public:
  friend class PreparedBatch;
  Worker(const PreparedBatch* owner, const Registry& registry, const StyleResourceBudget& logical,
         StyleResourceBudget::Limits share, std::shared_ptr<const PreparationLease> lease,
         bool enableFilter, std::uint32_t firstRecord, const DocumentLayerOrder* layers)
      : lease_(std::move(lease)),
        owner_(owner),
        budget_(logical, share),
        cache_(MatchedPropertiesCache::Scope::Worker),
        records_(lease_, firstRecord),
        pass_{budget_, counters_, cache_, 0, &records_},
        ancestorFilter_(registry, counters_, enableFilter),
        testFilter_(MakeAncestorFilter(registry, counters_)),
        recordMemoEnabled_(!testFilter_ &&
                           !registry.ctx().contains<DisableMatchedPropertiesCacheForTesting>()) {
    pass_.ancestorFilter = ancestorFilter_.get();
    pass_.testFilter = testFilter_.get();
    pass_.layers = layers;
  }

private:
  std::shared_ptr<const PreparationLease> lease_;
  const PreparedBatch* owner_;
  StyleResourceBudget budget_;
  StyleCascadeCounters counters_;
  MatchedPropertiesCache cache_;
  StagedRecords records_;
  CascadePass pass_;
  PassAncestorFilter ancestorFilter_;
  std::unique_ptr<CascadeAncestorFilter> testFilter_;
  std::shared_ptr<WarningPage> warnings_;
  const bool recordMemoEnabled_;

  struct ShadowMemo {
    ShadowStyleWitness key;
    const RuleTrace* trace = nullptr;
  };
  std::array<ShadowMemo, kShadowStyleWitnesses> shadowStyles_;

  std::array<const RuleTrace*, kShadowStyleWitnesses> tagWitnesses_{};

  static std::size_t tagBucket(const xml::XMLQualifiedName& tag) {
    return std::hash<std::string_view>{}(std::string_view(tag.name)) % kShadowStyleWitnesses;
  }

  static bool defaultStyleInputs(const Registry& registry, Entity entity,
                                 const StyleComponent* local) {
    return (!local || local->hasEmptyDeclarations()) &&
           !registry.any_of<StopComponent, FEFloodComponent, FEDropShadowComponent>(entity);
  }

  static bool sameParentStyle(const ComputedStyleComponent* parent, const RuleTrace& witness) {
    const auto* previous = witness.parentSlot;
    return parent && parent->style && previous && parent->style.get() == previous->style.get() &&
           parent->externalFill == previous->externalFill &&
           parent->externalStroke == previous->externalStroke;
  }

  bool reuseTagStyle(const Registry& registry, Entity entity, const StyleComponent* local,
                     RuleTrace& trace) {
    const auto* witness = trace.tagWitness;
    if (!recordMemoEnabled_ || !witness || !witness->defaultTagStyle || !witness->needsRoot ||
        !defaultStyleInputs(registry, entity, local)) {
      return false;
    }
    const Entity parentEntity = registry.get<donner::components::TreeComponent>(entity).parent();
    const auto* parent = registry.try_get<ComputedStyleComponent>(parentEntity);
    if (!sameParentStyle(parent, *witness) ||
        registry.all_of<DoNotInheritFillOrStrokeTag>(parentEntity) !=
            registry.all_of<DoNotInheritFillOrStrokeTag>(witness->parentEntity)) {
      return false;
    }
    const auto* document = registry.ctx().find<SVGDocumentContext>();
    return document && document->rootEntity != entity &&
           installWitness(*witness, parentEntity, *parent, trace);
  }

  void setupTagWitness(const Registry& registry, Entity entity, RuleTrace& trace) {
    if (testFilter_) {
      return;
    }
    const auto* type = registry.try_get<ElementTypeComponent>(entity);
    if (!type) {
      return;
    }
    const xml::XMLQualifiedName& tag =
        registry.get<donner::components::TreeComponent>(entity).tagName();
    trace.tag = &tag;
    trace.tagNamespaceUri = ResolveElementNamespaceUri(registry, entity, tag);
    trace.tagElementType = type->type();
    trace.svgNamespace = type->inSvgNamespace();
    trace.tagOnly = true;
    const auto* candidate = tagWitnesses_[tagBucket(*trace.tag)];
    if (candidate && candidate->tagElementType == trace.tagElementType &&
        candidate->svgNamespace == trace.svgNamespace && *candidate->tag == *trace.tag &&
        candidate->tagNamespaceUri == trace.tagNamespaceUri) {
      trace.tagWitness = candidate;
    }
  }

  void rememberTagWitness(const Registry& registry, Entity entity, const StyleComponent* local,
                          RuleTrace& trace) {
    if (trace.tagOnly && trace.complete && !trace.filterSynchronized && !trace.tagWitness) {
      trace.defaultTagStyle = recordMemoEnabled_ && trace.cacheableStyle && !trace.diagnostics &&
                              trace.slot->style &&
                              trace.slot->properties()->unparsedProperties.empty() &&
                              defaultStyleInputs(registry, entity, local);
      tagWitnesses_[tagBucket(*trace.tag)] = &trace;
    }
  }

  bool installShadowStyle(const ShadowStyleWitness& key, Entity parentEntity,
                          const ComputedStyleComponent& parent, RuleTrace& trace) {
    auto& entry = shadowStyles_[static_cast<std::uint32_t>(key.data) % shadowStyles_.size()];
    const auto* previous = entry.trace;
    if (!previous || entry.key.data != key.data || *entry.key.tag != *key.tag ||
        entry.key.parent != key.parent || entry.key.noInheritPaint != key.noInheritPaint) {
      return false;
    }
    return installWitness(*previous, parentEntity, parent, trace);
  }

  bool installWitness(const RuleTrace& previous, Entity parentEntity,
                      const ComputedStyleComponent& parent, RuleTrace& trace) {
    const auto& work = previous.work;
    if (!budget_.tryReplayCacheHit(work.rules, work.applications, work.components, work.bytes,
                                   work.traversal)) {
      return false;
    }
    trace.parentSlot = &parent;
    trace.parentEntity = parentEntity;
    trace.rootSlot = previous.rootSlot;
    trace.needsRoot = previous.needsRoot;
    trace.needsParent = true;
    trace.work = work;
    trace.borrowedMatches = previous.recordedMatches();
    trace.count = previous.count;
    trace.complete = true;
    if (trace.publishSlot) {
      *trace.slot = *previous.slot;
    } else {
      trace.borrowedStyle = previous.slot->style->cachePlacement;
    }
    ++counters_.elementsCascaded;
    counters_.rulesTested += work.rules;
    counters_.rulesMatched += trace.count;
    counters_.declarationsApplied += work.applications;
    ++counters_.matchedPropertiesCacheHits;
    counters_.declarationParsesSkipped += work.applications;
    return true;
  }

  ShadowParentWitness lastParent_;

  const ShadowParentWitness* readyShadowParent(const Registry& registry, Entity entity) {
    if (lastParent_.style && lastParent_.entity == entity) {
      return &lastParent_;
    }
    const auto* style = registry.try_get<ComputedStyleComponent>(entity);
    if (!style || !style->style || style->externalFill || style->externalStroke) {
      return nullptr;
    }
    lastParent_ = {entity, style, registry.all_of<DoNotInheritFillOrStrokeTag>(entity)};
    return &lastParent_;
  }

  bool reuseShadowStyle(const Registry& registry, Entity entity, Entity data, RuleTrace& trace) {
    if (!recordMemoEnabled_ || registry.all_of<ShadowTreeRootComponent>(entity)) {
      return false;
    }
    const auto& tree = registry.get<donner::components::TreeComponent>(entity);
    const auto* parent = readyShadowParent(registry, tree.parent());
    if (!parent) {
      return false;
    }
    trace.subjectOnly = true;
    return installShadowStyle(
        {data, &tree.tagName(), parent->style->style.get(), parent->noInheritPaint}, parent->entity,
        *parent->style, trace);
  }

  void rememberShadowStyle(const Registry& registry, Entity entity, Entity data,
                           const RuleTrace& trace) {
    if (!trace.subjectOnly || !trace.cacheableStyle || !trace.complete || trace.diagnostics ||
        trace.filterSynchronized || !trace.slot->style ||
        !trace.slot->properties()->unparsedProperties.empty()) {
      return;
    }
    const auto& tree = registry.get<donner::components::TreeComponent>(entity);
    auto& entry = shadowStyles_[static_cast<std::uint32_t>(data) % shadowStyles_.size()];
    entry = {{data, &tree.tagName(), trace.parentSlot->style.get(),
              registry.all_of<DoNotInheritFillOrStrokeTag>(tree.parent())},
             &trace};
  }

  bool hasAdmittedShadowInput(Entity data) const {
    const auto& memo = shadowStyles_[static_cast<std::uint32_t>(data) % shadowStyles_.size()];
    // This entry was recorded after local preflight. The light entity and its declaration
    // component are immutable for this batch, so its local proof applies to another clone.
    return memo.trace && memo.key.data == data;
  }

  const StyleComponent* localStyleForPreflight(const Registry& registry, Entity entity,
                                               const ShadowEntityComponent* shadow) const {
    if (!shadow) {
      return registry.try_get<StyleComponent>(entity);
    }
    const Entity data = shadow->lightEntity;
    // If reuse fails, ordinary style computation resolves its own local component.
    return hasAdmittedShadowInput(data) ? nullptr : registry.try_get<StyleComponent>(data);
  }

  bool tryReuseStyle(const Registry& registry, Entity entity, const ShadowEntityComponent* shadow,
                     const StyleComponent* local, RuleTrace& trace) {
    // A root-prefix record may have been computed without the document root's font context.
    if (trace.rootPrefix) {
      return false;
    }
    if (shadow) {
      return reuseShadowStyle(registry, entity, shadow->lightEntity, trace);
    }
    setupTagWitness(registry, entity, trace);
    return reuseTagStyle(registry, entity, local, trace);
  }

  void rememberStyle(const Registry& registry, Entity entity, const ShadowEntityComponent* shadow,
                     const StyleComponent* local, RuleTrace& trace) {
    if (trace.rootPrefix) {
      return;
    }
    if (shadow) {
      rememberShadowStyle(registry, entity, shadow->lightEntity, trace);
    } else {
      rememberTagWitness(registry, entity, local, trace);
    }
  }

  WarningPage& warningPage() {
    if (!warnings_) {
      // A retained weak observer may outlive the page and its reservation.
      warnings_ = std::shared_ptr<WarningPage>(new WarningPage(lease_));
    }
    return *warnings_;
  }

  ParseWarningSink sink(bool enabled) {
    if (!enabled) {
      return ParseWarningSink::Disabled();
    }
    return ParseWarningSink::Streaming(
        kPhaseWarningCount, kPhaseReasonBytes, this,
        [](void* worker, const ParseDiagnostic& value) {
          return static_cast<Worker*>(worker)->warningPage().append(value);
        });
  }

  bool keepWarnings(RuleTrace& trace, std::size_t first, const ParseWarningSink& early,
                    const ParseWarningSink& late) {
    if (early.resourceLimitExceeded() || late.resourceLimitExceeded()) {
      return false;
    }
    if (!early.warningAttempts() && !late.warningAttempts()) {
      return true;
    }
    auto& page = warningPage();
    if (page.groupCount == page.groups.size()) {
      return false;
    }
    auto& saved = page.groups[page.groupCount++];
    saved = {&page,
             {first, early.retainedCount(), early.warningAttempts()},
             {first + early.retainedCount(), late.retainedCount(), late.warningAttempts()}};
    trace.diagnostics = std::shared_ptr<const ElementDiagnostics>(warnings_, &saved);
    return true;
  }
};

struct StyleSystem::PreparedBatch::Impl {
  Impl(Registry& registry, std::size_t contexts)
      : registry(registry),
        logical(GetStyleResourceBudget(registry)),
        layers(DocumentLayerOrder::Build(registry)),
        contexts(contexts),
        share(logical.remainingWorkLimits(logical.limits())) {
    UTILS_RELEASE_ASSERT(contexts > 0);
    share.ruleElementMatches /= contexts;
    share.declarationApplications /= contexts;
    share.declarationComponentWork /= contexts;
    share.declarationByteWork /= contexts;
    share.selectorTraversalSteps /= contexts;
  }

  Registry& registry;
  const StyleResourceBudget& logical;
  const std::unique_ptr<DocumentLayerOrder> layers;
  const std::size_t contexts;
  StyleResourceBudget::Limits share;
  Mutex workerMutex;
  VectorMap<std::thread::id, std::unique_ptr<Worker>> workers;
  std::atomic<bool> abandoned = false;
  RuleTraces traces;
  std::size_t reservationBytes() const {
    const auto* filters = std::as_const(registry).ctx().find<CascadeAncestorFilters>();
    const auto base =
        workerReservationBytes() +
        (enableFilter && !filters && !registry.ctx().contains<UnfilteredCascadeForTesting>()
             ? StyleAncestorFilter::maximumRetainedBytes()
             : 0);
    if (!filters || !filters->create) {
      return base;
    }
    if (filters->maximumBytesPerWorker > std::numeric_limits<std::size_t>::max() - base) {
      return std::numeric_limits<std::size_t>::max();
    }
    return base + filters->maximumBytesPerWorker;
  }

  bool collectWarnings = true;
  bool enableFilter = false;
  bool finished = false;

  void restoreSlots(std::span<RuleTrace::CacheHit> hits = {}) {
    for (auto& trace : traces.entries) {
      const auto& style = trace.slot->style;
      const auto index = style ? style->cachePlacement : trace.borrowedStyle;
      if (!hits.empty() && trace.complete && !trace.diagnostics &&
          index != RuleTrace::kNoBorrowedStyle) {
        UTILS_RELEASE_ASSERT(index < hits.size());
        trace.hit = &hits[index];
      }
      if (style) {
        trace.restoreOriginalSlot();
      }
    }
  }
};

namespace {
template <typename... Types>
void WarmCascadeTypes() {
  static const bool ready = [] {
    (static_cast<void>(entt::type_id<Types>()), ...);
    return true;
  }();
  static_cast<void>(ready);
}
}  // namespace

StyleSystem::PreparedBatch::PreparedBatch(Registry& registry, std::span<const Entity> entities,
                                          std::size_t contexts, bool collectWarnings,
                                          bool enableFilter, const entt::sparse_set* preparedIndex)
    : impl_(std::make_unique<Impl>(registry, contexts)) {
  impl_->collectWarnings = collectWarnings;
  impl_->enableFilter = enableFilter;
  UTILS_RELEASE_ASSERT(entities.size() <= kMaximumElements);
  UTILS_RELEASE_ASSERT(!registry.ctx().contains<ExternalUseStyleContext>());
  UTILS_RELEASE_ASSERT(std::as_const(registry).view<const AnimatedValuesComponent>().empty());
  // Type IDs can be lazily numbered even when a lookup finds no context entry.
  WarmCascadeTypes<
      donner::components::TreeComponent, donner::components::AttributesComponent,
      ElementTypeComponent, IdComponent, ClassComponent, StyleComponent, StylesheetComponent,
      ShadowEntityComponent, ShadowTreeRootComponent, xml::components::XMLNodeTypeComponent,
      xml::components::XMLValueComponent, StopComponent, FEFloodComponent, FEDropShadowComponent,
      FEDiffuseLightingComponent, FESpecularLightingComponent, DoNotInheritFillOrStrokeTag,
      DescriptiveTextComponent, TextComponent, ProjectedNonWhitespaceTextTag,
      SelectorRawTextAuthorityTag, SelectorRejectedTextTag, ComputedStyleComponent,
      AnimatedValuesComponent, SVGDocumentContext, AnimationStyleContext,
      DisableMatchedPropertiesCacheForTesting, UnindexedCascadeForTesting, ExternalUseStyleContext,
      StyleResourceBudget, StyleCascadeMetrics, MatchedPropertiesCache, CascadeAncestorFilters,
      UnfilteredCascadeForTesting>();
  auto& traces = impl_->traces;
  traces.preparedIndex = preparedIndex;
  if (preparedIndex) {
    UTILS_RELEASE_ASSERT(preparedIndex->data() == entities.data() &&
                         preparedIndex->size() == entities.size());
  } else {
    traces.ownedIndex.reserve(entities.size());
  }
  traces.entries.reserve(entities.size());
  for (Entity entity : entities) {
    auto& slot = registry.get_or_emplace<ComputedStyleComponent>(entity);
    UTILS_RELEASE_ASSERT(!slot.style);
    if (!preparedIndex) {
      UTILS_RELEASE_ASSERT(!traces.ownedIndex.contains(entity));
      std::ignore = traces.ownedIndex.push(entity);
    }
    auto& trace = traces.entries.emplace_back();
    trace.slot = &slot;
    trace.originalExternalFill = slot.externalFill;
    trace.originalExternalStroke = slot.externalStroke;
  }
}

StyleSystem::PreparedBatch::~PreparedBatch() {
  if (!impl_->finished) {
    impl_->restoreSlots();
  }
}

StyleSystem::PreparedBatch::Worker* StyleSystem::PreparedBatch::bindWorker() {
  const std::lock_guard lock(impl_->workerMutex);
  const auto id = std::this_thread::get_id();
  if (const auto* it = impl_->workers.find(id); it != impl_->workers.end()) {
    return it->second.get();
  }
  const auto bytes = impl_->reservationBytes();
  if (impl_->workers.size() == impl_->contexts || impl_->logical.rejected() ||
      !impl_->logical.retainedStyleBytes()->tryReservePreparation(bytes)) {
    impl_->abandoned.store(true, std::memory_order_relaxed);
    return nullptr;
  }
  auto worker = std::make_unique<Worker>(
      this, std::as_const(impl_->registry), impl_->logical, impl_->share,
      std::make_shared<PreparationLease>(impl_->logical.retainedStyleBytes(), bytes),
      impl_->enableFilter,
      static_cast<std::uint32_t>(impl_->workers.size() * StagedRecords::kMaximumRecords),
      impl_->layers.get());
  auto [it, inserted] = impl_->workers.tryEmplace(id, std::move(worker));
  return it->second.get();
}

bool StyleSystem::PreparedBatch::prepareDocumentRoot() {
  const Registry& view = impl_->registry;
  const auto* document = view.ctx().find<SVGDocumentContext>();
  if (!document || !view.valid(document->rootEntity)) {
    return true;
  }
  std::vector<Entity> chain;
  if (!impl_->traces.collectRootChain(view, document->rootEntity, chain)) {
    return false;
  }
  if (chain.empty()) {
    return true;
  }
  auto* worker = bindWorker();
  if (!worker) {
    return false;
  }
  for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
    if (!compute(*it, *worker)) {
      return false;
    }
  }
  return true;
}

bool StyleSystem::PreparedBatch::compute(Entity entity, Worker& worker) {
  UTILS_RELEASE_ASSERT(impl_->traces.entities().contains(entity));
  return computeAt(impl_->traces.entities().index(entity), entity, worker);
}

namespace {
bool HasShallowLocalStyle(const StyleComponent* local) {
  return !kNativeStyleStackAdmission || !local ||
         std::ranges::all_of(local->properties().unparsedProperties, [](const auto& item) {
           return RuleIndex::IsDeclarationShallowForParallelCascade(
               item.second.sourceDeclaration());
         });
}
}  // namespace

bool StyleSystem::PreparedBatch::computeAt(std::size_t index, Entity entity, Worker& worker,
                                           bool publishSlot) {
  UTILS_RELEASE_ASSERT(!impl_->finished && worker.owner_ == this);
  if (impl_->abandoned.load(std::memory_order_relaxed)) {
    return false;
  }
  const Registry& registry = impl_->registry;
  const auto* shadow = registry.try_get<ShadowEntityComponent>(entity);
  const auto* local = worker.localStyleForPreflight(registry, entity, shadow);
  if (!HasShallowLocalStyle(local)) {
    // Decline before copying a deep local CSS tree.
    impl_->abandoned.store(true, std::memory_order_relaxed);
    return false;
  }
  UTILS_RELEASE_ASSERT(index < impl_->traces.entries.size());
  // The constructor validated the slots before the workers received this immutable index.
  UTILS_RELEASE_ASSERT(impl_->traces.entities().data()[index] == entity);
  auto& trace = impl_->traces.entries[index];
  // The root prefix can reach an element before traversal visits it.
  if (trace.slot->style) {
    return true;
  }
  trace.publishSlot = publishSlot;
  if (worker.tryReuseStyle(registry, entity, shadow, local, trace)) {
    return true;
  }
  const auto firstWarning = worker.warnings_ ? worker.warnings_->count : 0;
  auto early = worker.sink(impl_->collectWarnings);
  auto late = worker.sink(impl_->collectWarnings);
  computePropertiesInto(std::as_const(impl_->registry), entity, *trace.slot, worker.pass_, early,
                        nullptr, &trace, &late);
  if (worker.budget_.rejected() || worker.records_.declined() ||
      !worker.keepWarnings(trace, firstWarning, early, late)) {
    trace.restoreOriginalSlot();
    impl_->abandoned.store(true, std::memory_order_relaxed);
    return false;
  }
  worker.rememberStyle(registry, entity, shadow, local, trace);
  return true;
}

std::size_t StyleSystem::PreparedBatch::commit(std::span<const Entity> requests,
                                               ParseWarningSink& warnings, bool useTraces) {
  UTILS_RELEASE_ASSERT(!impl_->finished);
  // Sharing one provisional record proves the workers compared the complete local key and
  // ordered rule list. A canonical hit additionally requires the rebound parent/root pair.
  // A provider can maintain additional work counters. The owner evaluates it in serial order.
  const bool replay = useTraces && !impl_->registry.ctx().contains<CascadeAncestorFilters>() &&
                      !impl_->abandoned.load(std::memory_order_relaxed);
  std::vector<RuleTrace::CacheHit> hits(
      replay ? impl_->workers.size() * StagedRecords::kMaximumRecords : 0);
  impl_->restoreSlots(hits);
  auto& counters = GetStyleCascadeMetrics(impl_->registry).counters;
  for (const auto& [id, worker] : impl_->workers) {
    counters.registryCopies += worker->counters_.registryCopies;
    counters.matchedPropertiesCacheHits += worker->counters_.matchedPropertiesCacheHits;
    counters.matchedPropertiesCacheMisses += worker->counters_.matchedPropertiesCacheMisses;
    counters.declarationParsesSkipped += worker->counters_.declarationParsesSkipped;
  }
  impl_->workers.clear();
  if (!replay) {
    for (auto& trace : impl_->traces.entries) {
      trace.diagnostics.reset();
    }
  }
  SerialCascade cascade(impl_->registry, warnings, replay ? &impl_->traces : nullptr,
                        impl_->enableFilter, true, &impl_->layers);
  for (Entity entity : requests) {
    cascade.compute(entity);
  }
  impl_->finished = true;
  impl_->traces.clear();
  return cascade.countRecordedWork(GetStyleCascadeMetrics(impl_->registry));
}

// All slots share the storage's ownership block. A cache eviction cannot uncharge a record
// still reachable from an element or from another worker's inherited cache key.
struct StyleSystem::StagedRecords::Storage {
  static constexpr std::size_t kPerPage = 16;
  using Page = std::array<std::optional<ComputedStyle>, kPerPage>;
  std::shared_ptr<const PreparationLease> lease;
  std::array<std::unique_ptr<Page>, kMaximumRecords / kPerPage> pages;
  std::size_t count = 0;
  std::size_t storageBytes = sizeof(Storage);
};

std::size_t StyleSystem::StagedRecords::retainedBytes() const {
  return storage_ ? storage_->storageBytes : 0;
}

namespace {

template <typename T>
bool HasBoundedStagedValue(const std::optional<T>& value) {
  if (!value) {
    return true;
  }
  if constexpr (std::is_same_v<T, PaintServer>) {
    return std::visit(
        [](const auto& paint) {
          return std::is_trivially_copyable_v<std::decay_t<decltype(paint)>>;
        },
        value->value);
  } else if constexpr (std::is_same_v<T, Lengthd>) {
    return !value->hasMathExpr();
  } else if constexpr (std::is_same_v<T, LineHeight>) {
    return !value->hasMathExpr();
  } else if constexpr (std::is_same_v<T, TransformOrigin>) {
    return !value->x.hasMathExpr() && !value->y.hasMathExpr();
  } else if constexpr (std::is_same_v<T, TextDecorationThickness>) {
    return !value->value.hasMathExpr();
  } else if constexpr (std::is_same_v<T, StrokeDasharray>) {
    return std::ranges::none_of(*value, [](const Lengthd& item) { return item.hasMathExpr(); });
  } else {
    return std::is_trivially_copyable_v<T>;
  }
}

std::optional<std::size_t> StagedPayloadBytes(const PropertyRegistry& properties) {
  if (!properties.unparsedProperties.empty() ||
      !std::apply(
          [](const auto&... property) { return (HasBoundedStagedValue(property.value) && ...); },
          properties.allProperties())) {
    return std::nullopt;
  }
  const auto& dashes = properties.strokeDasharray.value;
  if (!dashes) {
    return 0;
  }
  if (dashes->capacity() > StyleSystem::StagedRecords::kMaximumBytes / sizeof(Lengthd)) {
    return std::nullopt;
  }
  return dashes->capacity() * sizeof(Lengthd);
}

}  // namespace

std::shared_ptr<const ComputedStyle> StyleSystem::StagedRecords::retain(ComputedStyle& record) {
  static_assert(sizeof(Storage) + kMaximumRecords / Storage::kPerPage * sizeof(Storage::Page) <
                kMaximumBytes);
  const auto count = storage_ ? storage_->count : 0;
  const std::size_t available = kMaximumBytes - (storage_ ? retainedBytes() : sizeof(Storage));
  const std::size_t pageBytes = count % Storage::kPerPage == 0 ? sizeof(Storage::Page) : 0;
  const auto payload = StagedPayloadBytes(record.properties);
  if (count == kMaximumRecords || !payload || pageBytes > available ||
      *payload > available - pageBytes) {
    declined_ = true;
    return nullptr;
  }
  if (!storage_) {
    // Deallocate the record pages with their lease even if a weak observer survives.
    storage_ = std::shared_ptr<Storage>(new Storage());
    storage_->lease = lease_;
  }
  auto& page = storage_->pages[count / Storage::kPerPage];
  if (!page) {
    page = std::make_unique<Storage::Page>();
  }
  auto& staged = (*page)[count % Storage::kPerPage].emplace();
  staged.cachePlacement = firstRecord_ + static_cast<std::uint32_t>(count);
  staged.properties = std::move(record.properties);
  staged.customProperties = std::move(record.customProperties);
  staged.resourceOpacities = record.resourceOpacities;
  ++storage_->count;
  storage_->storageBytes += pageBytes + *payload;
  return std::shared_ptr<const ComputedStyle>(storage_, &staged);
}

const ComputedStyleComponent& StyleSystem::computeStyle(EntityHandle handle,
                                                        ParseWarningSink& warningSink) {
  if (auto* existing = handle.try_get<ComputedStyleComponent>(); existing && existing->style) {
    return *existing;
  }
  if (!handle.registry()->ctx().contains<FontMetricFontSizeState>()) {
    handle.registry()->ctx().emplace<FontMetricFontSizeState>();
  }
  if (!handle.registry()->ctx().contains<ViewportFontSizeState>()) {
    handle.registry()->ctx().emplace<ViewportFontSizeState>();
  }
  const ComputedStyleComponent& result =
      SerialCascade(*handle.registry(), warningSink, nullptr, false).compute(handle.entity());
  if (const auto* type = handle.try_get<ElementTypeComponent>();
      type && type->type() == ElementType::Text && result.style) {
    computeTextPseudoStylesForEntity(*handle.registry(), handle.entity(), warningSink);
  }
  return result;
}

void StyleSystem::computePreparedStyle(const Registry& registry, Entity entity,
                                       ComputedStyleComponent& output, CascadePass& pass,
                                       ParseWarningSink& warnings) {
  UTILS_RELEASE_ASSERT_MSG(registry.try_get<ComputedStyleComponent>(entity) == &output,
                           "prepared output slot belongs to another entity");
  UTILS_RELEASE_ASSERT(!registry.ctx().contains<ExternalUseStyleContext>());
  UTILS_RELEASE_ASSERT(registry.view<const AnimatedValuesComponent>().empty());
  if (pass.staging && (pass.staging->declined() || pass.budget.rejected())) {
    pass.staging->declined_ = true;
    return;
  }
  computePropertiesInto(registry, entity, output, pass, warnings, nullptr);
  if (pass.staging && pass.budget.rejected()) {
    pass.staging->declined_ = true;
    output = {};
  }
}

namespace {

void RefreshInlineCustomPropertyLocations(PropertyRegistry& properties,
                                          std::span<const css::Declaration> declarations) {
  for (const auto& declaration : declarations) {
    if (!std::string_view(declaration.name).starts_with("--") ||
        declaration.variableReferences == css::VariableReferences::Invalid) {
      continue;
    }
    const auto winner = properties.unparsedProperties.find(declaration.name);
    if (winner != properties.unparsedProperties.end() &&
        winner->second.specificity.isStyleAttribute() &&
        winner->second.declaration.important == declaration.important) {
      // The last matching declaration at the selected importance owns the authored name.
      winner->second.declaration.sourceOffset = declaration.sourceOffset;
      winner->second.declaration.nameSourceByteLength = declaration.nameSourceByteLength;
    }
  }
}

}  // namespace

bool StyleSystem::updateStyle(EntityHandle handle, std::string_view style,
                              bool invalidateCachedStyle) {
  auto& styleComponent = handle.get_or_emplace<StyleComponent>();
  StyleComponent candidate = styleComponent;

  // Merge the new style string with the existing style attribute.
  auto& attributes = handle.get_or_emplace<donner::components::AttributesComponent>();
  const std::optional<RcString> existingStyleValue =
      attributes.getAttribute(xml::XMLQualifiedNameRef("style"));
  const std::string_view existingStyle =
      existingStyleValue.has_value() ? std::string_view(*existingStyleValue) : std::string_view();

  std::vector<std::string_view> existingSpellings, updateSpellings;
  css::parser::DeclarationListParser::SecurityStats existingStats;
  css::parser::DeclarationListParser::SecurityStats updateStats;
  const std::vector<css::Declaration> existingDeclarations =
      css::parser::DeclarationListParser::ParseOnlyDeclarations(existingStyle, &existingStats,
                                                                &existingSpellings);
  const std::vector<css::Declaration> updateDeclarations =
      css::parser::DeclarationListParser::ParseOnlyDeclarations(style, &updateStats,
                                                                &updateSpellings);
  if (existingStats.rejected || updateStats.rejected) {
    return false;
  }
  const std::string mergedStyle = css::mergeStyleDeclarations(
      existingDeclarations, updateDeclarations, existingSpellings, updateSpellings);
  // Apply the update in authored order so a later invalid value cannot displace a valid
  // predecessor. The merged attribute supplies source offsets, not another cascade pass.
  if (!candidate.updateStyle(style)) {
    return false;
  }
  css::parser::DeclarationListParser::SecurityStats mergedStats;
  const auto mergedDeclarations =
      css::parser::DeclarationListParser::ParseOnlyDeclarations(mergedStyle, &mergedStats);
  if (mergedStats.rejected) {
    return false;
  }
  candidate.editProperties([&](PropertyRegistry& properties) {
    RefreshInlineCustomPropertyLocations(properties, mergedDeclarations);
  });

  attributes.setAttribute(*handle.registry(), xml::XMLQualifiedName("style"),
                          RcString(mergedStyle));
  styleComponent = std::move(candidate);

  if (invalidateCachedStyle) {
    invalidateComputed(handle);
  }
  return true;
}

std::size_t StyleSystem::CandidateListCapacityForTesting() {
  return CandidateList().capacity();
}

/// Hold only references while a cache hit is possible. Once the list is full, replay its
/// admitted prefix and parse later declarations directly into a heap-allocated record.
struct StyleSystem::PendingStyleDeclarations {
  struct Pending {
    const css::Declaration* declaration;
    css::Specificity specificity;
  };

  static std::shared_ptr<ComputedStyle> makeRecord(const StyleComponent* local) {
    return local ? std::make_shared<ComputedStyle>(local->properties())
                 : std::make_shared<ComputedStyle>();
  }

  std::shared_ptr<ComputedStyle> materialize(const StyleComponent* local, ParseWarningSink& sink) {
    if (streamed) {
      return std::move(streamed);
    }
    auto record = makeRecord(local);
    for (const auto& pending : entries) {
      ParseRuleDeclaration(*pending.declaration, pending.specificity, record->properties, sink);
    }
    return record;
  }

  std::shared_ptr<ComputedStyle> materializeWhenRequested(const StyleComponent* local,
                                                          ParseWarningSink& sink, bool defer) {
    return defer ? nullptr : materialize(local, sink);
  }

  std::shared_ptr<ComputedStyle> finishMaterialization(const StyleComponent* local,
                                                       ParseWarningSink& sink,
                                                       std::shared_ptr<ComputedStyle> record) {
    if (record) {
      return record;
    }
    const auto attempts = sink.warningAttempts();
    record = materialize(local, sink);
    UTILS_RELEASE_ASSERT(sink.warningAttempts() == attempts);
    return record;
  }

  void admit(const css::Declaration& declaration, css::Specificity specificity,
             const StyleComponent* local, ParseWarningSink& sink) {
    hasVariableInputs |= declaration.variableReferences == css::VariableReferences::Valid;
    constexpr std::size_t kMaximumDeferredDeclarations = 4096;
    if (!streamed && entries.size() == kMaximumDeferredDeclarations) {
      streamed = materialize(local, sink);
      entries.clear();
    }
    if (streamed) {
      ParseRuleDeclaration(declaration, specificity, streamed->properties, sink);
    } else {
      entries.push_back({&declaration, specificity});
    }
  }

  SmallVector<Pending, 4> entries;
  std::shared_ptr<ComputedStyle> streamed;
  bool hasVariableInputs = false;

  bool requiresPrivateResolution() const { return streamed || hasVariableInputs; }
};

void StyleSystem::applyStylesheetRules(const Registry& registry, Entity treeEntity,
                                       Entity dataEntity, StyleResourceBudget& styleBudget,
                                       StyleCascadeCounters& counters,
                                       MatchedPropertiesKey& cacheKey, const StyleComponent* local,
                                       ParseWarningSink& warningSink,
                                       PendingStyleDeclarations& declarations, RuleTrace* capture,
                                       RuleTrace* replay, StyleAncestorFilter* ancestorFilter,
                                       CascadeAncestorFilter* testFilter,
                                       const DocumentLayerOrder* layers) {
  const auto admitMatch = [&](const RuleTrace::Match& match) {
    ++counters.rulesMatched;
    cacheKey.addRule(match.revision, match.ordinal, match.position, match.specificity);
    AdmitRuleDeclarations(*match.rule, match.specificity, styleBudget, counters,
                          [&](const css::Declaration& declaration, css::Specificity specificity) {
                            declarations.admit(declaration, specificity, local, warningSink);
                          });
  };
  if (RuleTrace::reuseSelectorWork(capture, replay, treeEntity, styleBudget, counters,
                                   ancestorFilter, admitMatch)) {
    return;
  }
  AncestorFilterCheck filterCheck(ancestorFilter, treeEntity, counters);
  const RuleTrace::Capture recording(capture, styleBudget, filterCheck, counters);
  const auto [subjectOnly, tagOnly] = RuleTrace::observation(capture);
  const ShadowedElementAdapter adapter(registry, treeEntity, dataEntity, subjectOnly, tagOnly);
  const RuleIndexElementView elementKeys(registry, treeEntity, dataEntity, tagOnly);
  const bool unindexed = registry.ctx().contains<UnindexedCascadeForTesting>();
  CandidateListScope candidateScope;
  std::vector<std::uint32_t>& candidates = candidateScope.list();
  // Apply one sheet's candidate rules in rule order; returns false once the style budget is
  // exhausted. Rules that cannot match are not candidates and cost nothing.
  const auto applyRules = [&](std::uint64_t sheetRevision, std::size_t sheetOrdinal,
                              const css::Stylesheet& sheet, const RuleIndex& index,
                              bool isUserAgentStylesheet) {
    const RuleLayerRanks ranks(layers, isUserAgentStylesheet, sheet);
    const std::span<const css::SelectorRule> rules = sheet.rules();
    CollectCandidateRules(rules, index, elementKeys, unindexed, candidates);
    for (const std::uint32_t position : candidates) {
      const css::SelectorRule& rule = rules[position];
      const auto rank = ranks.rank(rule.layer);
      if (!rank) {
        continue;
      }
      if (!styleBudget.reserveRuleElementMatch()) {
        return false;
      }
      ++counters.rulesTested;
      const auto match = filterCheck.evaluate(index, position, [&] {
        return MatchCascadeCandidate(rule, adapter, styleBudget.selectorTraversal(), testFilter,
                                     index, position, unindexed);
      });
      if (!match) {
        continue;
      }
      const auto specificity =
          CascadeSpecificity(match->specificity.withLayerRank(*rank), isUserAgentStylesheet);
      const RuleTrace::Match matched{sheetRevision, sheetOrdinal, position, &rule, specificity};
      recording.append(matched);
      admitMatch(matched);
    }
    return true;
  };

  const auto applyStylesheet = [&](const StylesheetComponent& stylesheet, Entity stylesheetEntity) {
    if (!IsApplicableStylesheet(registry, stylesheet, stylesheetEntity, dataEntity)) {
      return true;
    }
    if (!VisitCascadeImports(stylesheet, layers, applyRules)) {
      return false;
    }
    return applyRules(stylesheet.contentRevision(), stylesheet.importedStylesheets.size(),
                      stylesheet.stylesheet, stylesheet.ruleIndex,
                      stylesheet.isUserAgentStylesheet);
  };
  VisitCascadeStylesheets(registry, layers, applyStylesheet);
}

ResolvedPaintServer StyleSystem::externalHostPaint(Registry& registry, bool stroke) {
  const auto* occurrence = registry.ctx().find<ExternalUseStyleContext>();
  if (!occurrence) {
    return PaintServer::None();
  }
  return stroke ? occurrence->stroke : occurrence->fill;
}

void StyleSystem::rejectExternalHostResource(Registry& registry) {
  if (auto* occurrence = registry.ctx().find<ExternalUseStyleContext>()) {
    occurrence->unsupportedResource = true;
  }
}

std::optional<PaintServer> StyleSystem::localPaintForInstantiation(
    const ComputedStyleComponent& style, bool stroke) {
  if (stroke ? style.externalStroke : style.externalFill) {
    return std::nullopt;
  }
  return stroke ? style.properties()->stroke.get() : style.properties()->fill.get();
}

void StyleSystem::inheritComputedParent(const Registry& registry, Entity entity, Entity parent,
                                        PropertyRegistry& properties,
                                        ComputedStyleComponent& computed,
                                        ParseWarningSink& warningSink, SerialCascade* serial) {
  const auto* occurrence = ExternalRootContext(registry, entity);
  const PropertyState fillState = properties.fill.state;
  const PropertyState strokeState = properties.stroke.state;
  if (occurrence) {
    const LocalResourceStates local(properties);
    inheritExternalParent(properties, *occurrence->parent.properties());
    if (BlockExternalResources(properties, local)) {
      UTILS_RELEASE_ASSERT(serial);
      serial->rejectExternalResource();
      warningSink.add(ParseDiagnostic::Error("External-use inherited URL resources are unsupported",
                                             FileOffset::Offset(0)));
    }
  } else {
    inheritProperties(registry, parent, properties);
  }
  const auto* parentStyle =
      parent != entt::null ? registry.try_get<ComputedStyleComponent>(parent) : nullptr;
  const bool allowPaint = CanInheritPaint(registry, parent, occurrence);
  computed.externalFill =
      ExternalPaintOrigin(fillState, occurrence != nullptr, parentStyle, false, allowPaint);
  computed.externalStroke =
      ExternalPaintOrigin(strokeState, occurrence != nullptr, parentStyle, true, allowPaint);
}

namespace {

double ResolvedRootFontSizePx(const Registry& registry, const SVGDocumentContext* document,
                              Entity entity) {
  if (!document || !registry.valid(document->rootEntity) || document->rootEntity == entity) {
    return 12.0;
  }
  const auto* root = registry.try_get<ComputedStyleComponent>(document->rootEntity);
  return (root && root->properties()) ? root->properties()->fontSize.get().value().value : 12.0;
}

bool IsVerticalWritingMode(const PropertyRegistry* properties) {
  if (!properties) {
    return false;
  }
  const WritingMode wm = properties->writingMode.get().value();
  return wm == WritingMode::VerticalRl || wm == WritingMode::VerticalLr;
}

Entity WalkStyleAncestorHops(const Registry& registry, Entity start, uint16_t hops) {
  Entity current = start;
  for (uint16_t hop = 0; hop < hops; ++hop) {
    const auto* tree = registry.try_get<donner::components::TreeComponent>(current);
    if (!tree || tree->parent() == entt::null || !registry.valid(tree->parent())) {
      break;
    }
    current = tree->parent();
  }
  return current;
}

std::optional<double> ComputeLineHeightPxForProperties(const PropertyRegistry* properties,
                                                       const Box2d& viewportBox,
                                                       double rootFontSizePx,
                                                       std::optional<double> parentLineHeightPx,
                                                       std::optional<double> rootLineHeightPx,
                                                       bool rootVertical) {
  if (!properties) {
    return std::nullopt;
  }
  const double fontSizePx = properties->fontSize.get().value().value;
  const LineHeight lh = properties->lineHeight.get().value();
  if (lh.isNormal()) {
    return 1.2 * fontSizePx;
  }
  FontMetrics metrics = FontMetrics::DefaultsWithFontSize(fontSizePx);
  metrics.rootFontSize = rootFontSizePx;
  metrics.lhPx = parentLineHeightPx;
  metrics.rootLhPx = rootLineHeightPx;
  metrics.rootVerticalWritingMode = rootVertical;
  if (lh.isLength()) {
    const double px = lh.length.toPixels(viewportBox, metrics, Lengthd::Extent::Y);
    return (std::isfinite(px) && px >= 0.0) ? std::optional<double>(px) : std::nullopt;
  }
  const double mult = lh.number.evaluate(viewportBox, metrics, LengthExtent::Y);
  return (std::isfinite(mult) && mult >= 0.0) ? std::optional<double>(mult * fontSizePx)
                                              : std::nullopt;
}

std::optional<double> ComputeEntityLineHeightPx(const Registry& registry, Entity target,
                                                const Box2d& viewportBox, double rootFontSizePx,
                                                std::optional<double> rootLineHeightPx,
                                                bool rootVertical, int depth = 0);

std::optional<double> ResolveInheritedEntityLineHeightPx(
    const Registry& registry, Entity target, const PropertyRegistry& props, const LineHeight& lh,
    const Box2d& viewportBox, double rootFontSizePx, std::optional<double> rootLineHeightPx,
    bool rootVertical, int depth) {
  const Entity declarer = WalkStyleAncestorHops(registry, target, lh.ancestorHops);
  if (declarer == target) {
    return std::nullopt;
  }
  if (lh.isLength()) {
    return ComputeEntityLineHeightPx(registry, declarer, viewportBox, rootFontSizePx,
                                     rootLineHeightPx, rootVertical, depth + 1);
  }
  if (!lh.isNumber() || lh.number.isConstant()) {
    return std::nullopt;
  }
  const auto* decStyle = registry.try_get<ComputedStyleComponent>(declarer);
  const PropertyRegistry* decProps = decStyle ? decStyle->properties() : nullptr;
  if (!decProps) {
    return std::nullopt;
  }
  const double decFs = decProps->fontSize.get().value().value;
  const auto decLh = ComputeEntityLineHeightPx(registry, declarer, viewportBox, rootFontSizePx,
                                               rootLineHeightPx, rootVertical, depth + 1);
  if (!decLh.has_value() || decFs <= 0.0) {
    return std::nullopt;
  }
  return (*decLh / decFs) * props.fontSize.get().value().value;
}

bool LineHeightNeedsParentContext(const LineHeight& lh) {
  if (lh.isLength()) {
    return lh.length.unit == Lengthd::Unit::Lh || lh.length.hasMathExpr();
  }
  return lh.isNumber() && !lh.number.isConstant();
}

std::optional<double> ComputeEntityLineHeightPx(const Registry& registry, Entity target,
                                                const Box2d& viewportBox, double rootFontSizePx,
                                                std::optional<double> rootLineHeightPx,
                                                bool rootVertical, int depth) {
  if (depth > 256 || target == entt::null || !registry.valid(target)) {
    return std::nullopt;
  }
  const auto* style = registry.try_get<ComputedStyleComponent>(target);
  const PropertyRegistry* props = style ? style->properties() : nullptr;
  if (!props) {
    return std::nullopt;
  }
  const LineHeight lh = props->lineHeight.get().value();
  if (lh.ancestorHops > 0) {
    if (const auto inherited = ResolveInheritedEntityLineHeightPx(
            registry, target, *props, lh, viewportBox, rootFontSizePx, rootLineHeightPx,
            rootVertical, depth)) {
      return inherited;
    }
  }
  std::optional<double> parentLh;
  if (LineHeightNeedsParentContext(lh)) {
    if (const auto* tree = registry.try_get<donner::components::TreeComponent>(target)) {
      parentLh = ComputeEntityLineHeightPx(registry, tree->parent(), viewportBox, rootFontSizePx,
                                           rootLineHeightPx, rootVertical, depth + 1);
    }
  }
  return ComputeLineHeightPxForProperties(props, viewportBox, rootFontSizePx, parentLh,
                                          rootLineHeightPx, rootVertical);
}

void ApplyRootSizeDeclarations(const PropertyRegistry& properties, SizedElementProperties& size) {
  for (const auto& [name, property] : properties.unparsedProperties) {
    Property<Lengthd>* destination = name == "width"    ? &size.width
                                     : name == "height" ? &size.height
                                                        : nullptr;
    if (!destination) {
      continue;
    }
    const auto params =
        parser::PropertyParseFnParams::Create(property, parser::PropertyParseBehavior::Default);
    if (property.variableFromPresentation) {
      std::ignore = Parse(
          params,
          [](const parser::PropertyParseFnParams& input) {
            return parser::ParseLengthPercentage(input.components(), input.allowUserUnits());
          },
          destination);
    } else {
      std::ignore = Parse(
          params,
          [](const parser::PropertyParseFnParams& input) {
            return parser::ParseLengthPercentageOrAuto(input.components(), input.allowUserUnits());
          },
          destination);
    }
  }
}

const PropertyRegistry* ReadOnlyRootProperties(const Registry& registry, Entity root) {
  if (const auto* computed = registry.try_get<ComputedStyleComponent>(root);
      computed && computed->properties()) {
    return computed->properties();
  }
  if (const auto* local = registry.try_get<StyleComponent>(root)) {
    return &local->properties();
  }
  return nullptr;
}

FontMetrics ReadOnlyRootSizingMetrics(const PropertyRegistry* properties,
                                      const Box2d& defaultCanvas) {
  FontMetrics metrics;
  if (!properties) {
    return metrics;
  }
  const Lengthd size = properties->fontSize.get().value();
  const double fontSizePx = size.toPixels(defaultCanvas, metrics, Lengthd::Extent::Mixed);
  if (std::isfinite(fontSizePx) && fontSizePx >= 0.0) {
    metrics.fontSize = fontSizePx;
    metrics.rootFontSize = fontSizePx;
  }
  const bool vertical = IsVerticalWritingMode(properties);
  metrics.lhPx =
      ComputeLineHeightPxForProperties(properties, defaultCanvas, metrics.fontSize,
                                       1.2 * metrics.fontSize, 1.2 * metrics.fontSize, vertical);
  metrics.rootLhPx = metrics.lhPx;
  metrics.rootVerticalWritingMode = vertical;
  return metrics;
}

std::optional<double> ReadOnlyRootAspect(const Registry& registry, Entity root) {
  const std::optional<Box2d> viewBox = PresentedViewBox(registry, root);
  return viewBox && !viewBox->isEmpty() ? std::make_optional(viewBox->width() / viewBox->height())
                                        : std::nullopt;
}

std::optional<Vector2d> PublishedAutomaticViewportSize(const Registry& registry, Entity root) {
  const auto* state = registry.ctx().find<RenderTreeState>();
  if (!state || !state->hasBeenBuilt || state->hasUnrenderedChanges || state->needsFullRebuild ||
      state->needsFullStyleRecompute || !registry.view<const DirtyFlagsComponent>().empty()) {
    return std::nullopt;
  }
  const auto* computed = registry.try_get<ComputedSizedElementComponent>(root);
  if (!computed || computed->bounds.width() <= 0.0 || computed->bounds.height() <= 0.0) {
    return std::nullopt;
  }
  return computed->bounds.size();
}

std::optional<Vector2d> ResolveAutomaticViewportSize(const Registry& registry,
                                                     const SVGDocumentContext* document) {
  if (!document || !registry.valid(document->rootEntity) ||
      !registry.all_of<SizedElementComponent>(document->rootEntity)) {
    return std::nullopt;
  }
  const Entity root = document->rootEntity;
  if (const auto published = PublishedAutomaticViewportSize(registry, root)) {
    return published;
  }
  SizedElementProperties size = PresentedSizedElementProperties(registry, root);
  const PropertyRegistry* properties = ReadOnlyRootProperties(registry, root);
  if (properties) {
    ApplyRootSizeDeclarations(*properties, size);
  }
  const Box2d canvas = Box2d::WithSize(Vector2i(512, 512));
  const FontMetrics metrics = ReadOnlyRootSizingMetrics(properties, canvas);
  return ResolveDefiniteRootSize(size, canvas, metrics, ReadOnlyRootAspect(registry, root),
                                 PresentedPreserveAspectRatio(registry, root));
}

struct RootFontEvalContext {
  Box2d viewportBox;
  double rootFontSizePx = 12.0;
  bool isRootElement = false;
  bool rootVertical = false;
  std::optional<double> rootLineHeightPx;
};

RootFontEvalContext BuildRootFontEvalContext(const Registry& registry,
                                             const SVGDocumentContext* document, Entity entity,
                                             const PropertyRegistry& properties) {
  RootFontEvalContext ctx;
  if (const auto viewport = StyleSystem::resolveAutomaticViewportSize(registry)) {
    ctx.viewportBox = Box2d(Vector2d::Zero(), *viewport);
  }
  ctx.rootFontSizePx = ResolvedRootFontSizePx(registry, document, entity);
  ctx.isRootElement = (document != nullptr && document->rootEntity == entity);
  ctx.rootVertical = ctx.isRootElement && IsVerticalWritingMode(&properties);
  if (document && document->rootEntity != entt::null && !ctx.isRootElement) {
    if (const auto* rootStyle = registry.try_get<ComputedStyleComponent>(document->rootEntity)) {
      ctx.rootVertical = IsVerticalWritingMode(rootStyle->properties());
      ctx.rootLineHeightPx =
          ComputeEntityLineHeightPx(registry, document->rootEntity, ctx.viewportBox,
                                    ctx.rootFontSizePx, std::nullopt, ctx.rootVertical);
    }
  }
  return ctx;
}

std::optional<FontMetrics> TryResolveFontMetricParentContext(const Registry& registry,
                                                             const SVGDocumentContext* document,
                                                             Entity entity, Entity parent,
                                                             const PropertyRegistry& properties,
                                                             const RootFontEvalContext& rootCtx) {
  const Lengthd fontSize = properties.fontSize.get().value();
  if (fontSize.usesViewportUnit()) {
    if (const auto* state = registry.ctx().find<ViewportFontSizeState>()) {
      state->present.store(true, std::memory_order_relaxed);
      if (!registry.ctx().contains<OwnerMeasuredViewportContext>()) {
        state->needsOwnerReplay.store(true, std::memory_order_relaxed);
      }
    }
  }
  if (!fontSize.usesFontMetricUnit()) {
    return std::nullopt;
  }
  if (const auto* fsState = registry.ctx().find<FontMetricFontSizeState>()) {
    fsState->present.store(true, std::memory_order_relaxed);
  }
  // The root's font-relative font-size is based on the initial font metrics, not on the face that
  // the root declaration itself selects.
  if (rootCtx.isRootElement) {
    return std::nullopt;
  }
  const auto* provider = registry.ctx().find<FontMetricsProvider>();
  if (!provider || !provider->resolveReadOnly) {
    return std::nullopt;
  }
  const Entity metricTarget =
      (parent != entt::null) ? parent : (document ? document->rootEntity : entity);
  FontMetrics resolved = provider->resolveReadOnly(registry, metricTarget, rootCtx.viewportBox);
  return resolved;
}

bool HasFontMetricInheritedLengths(const PropertyRegistry& properties) {
  const auto hasMetric = [](const auto& prop) {
    const Lengthd* stored = prop.getStoredValue();
    return stored && stored->usesFontMetricUnit();
  };
  if (hasMetric(properties.strokeWidth) || hasMetric(properties.strokeDashoffset) ||
      hasMetric(properties.letterSpacing) || hasMetric(properties.wordSpacing)) {
    return true;
  }
  if (const StrokeDasharray* dashes = properties.strokeDasharray.getStoredValue()) {
    return std::any_of(dashes->begin(), dashes->end(),
                       [](const Lengthd& dash) { return dash.usesFontMetricUnit(); });
  }
  return false;
}

Lengthd ResolveFontMetricLength(const Lengthd& length, const FontMetrics& metrics) {
  if (!length.usesFontMetricUnit()) {
    return length;
  }
  if (length.hasMathExpr()) {
    if (!length.mathExpr->usesPercentage() && !length.mathExpr->usesViewportUnit()) {
      return Lengthd(length.mathExpr->evaluate(Box2d(), metrics), Lengthd::Unit::Px);
    }
    return length;
  }
  return Lengthd(length.toPixels(Box2d(), metrics, Lengthd::Extent::Mixed), Lengthd::Unit::Px);
}

void ResolveFontMetricInheritedLengths(PropertyRegistry& properties, const FontMetrics& metrics) {
  const auto resolveProp = [&](auto& prop) {
    if (const Lengthd* stored = prop.getStoredValue(); stored && stored->usesFontMetricUnit()) {
      prop.value = ResolveFontMetricLength(*stored, metrics);
    }
  };
  resolveProp(properties.strokeWidth);
  resolveProp(properties.strokeDashoffset);
  resolveProp(properties.letterSpacing);
  resolveProp(properties.wordSpacing);
  if (properties.strokeDasharray.value.has_value()) {
    for (Lengthd& dash : *properties.strokeDasharray.value) {
      dash = ResolveFontMetricLength(dash, metrics);
    }
  }
}

void ResolveFontMetricInheritedLengthsIfPresent(
    const Registry& registry, Entity entity, bool isSerial,
    const std::shared_ptr<ComputedStyle>& mutableRecord) {
  if (!isSerial || !mutableRecord || !HasFontMetricInheritedLengths(mutableRecord->properties)) {
    return;
  }
  if (const auto* fsState = registry.ctx().find<FontMetricFontSizeState>()) {
    fsState->present.store(true, std::memory_order_relaxed);
  }
  if (const auto* provider = registry.ctx().find<FontMetricsProvider>();
      provider && provider->resolveReadOnly) {
    const auto* document = registry.ctx().find<SVGDocumentContext>();
    const RootFontEvalContext rootCtx =
        BuildRootFontEvalContext(registry, document, entity, mutableRecord->properties);
    const FontMetrics resolved = provider->resolveReadOnly(registry, entity, rootCtx.viewportBox);
    ResolveFontMetricInheritedLengths(mutableRecord->properties, resolved);
  }
}

}  // namespace

std::optional<Vector2d> StyleSystem::resolveAutomaticViewportSize(const Registry& registry) {
  if (const auto* measured = registry.ctx().find<OwnerMeasuredViewportContext>()) {
    return measured->viewport;
  }
  const auto* document = registry.ctx().find<SVGDocumentContext>();
  if (document && document->canvasSize) {
    return Vector2d(*document->canvasSize);
  }
  return ResolveAutomaticViewportSize(registry, document);
}

bool StyleSystem::recomputeViewportFontSizes(Registry& registry, Vector2d viewport,
                                             ParseWarningSink& warningSink) {
  const auto* state = registry.ctx().find<ViewportFontSizeState>();
  if (!state || !state->present.load(std::memory_order_relaxed) ||
      !state->needsOwnerReplay.load(std::memory_order_relaxed)) {
    return false;
  }
  OwnerMeasuredViewportScope measuredViewportScope(registry);
  registry.ctx().insert_or_assign<OwnerMeasuredViewportContext>(
      OwnerMeasuredViewportContext{viewport});
  if (auto* renderState = registry.ctx().find<RenderTreeState>()) {
    renderState->requestFullStyleRecompute();
  }
  discardComputedStyles(registry);
  StyleSystem().computeAllStyles(registry, warningSink, FullRestyle::ComputeMissing);
  state->needsOwnerReplay.store(false, std::memory_order_relaxed);
  return true;
}

void StyleSystem::resolveComputedParentFonts(const Registry& registry, Entity entity, Entity parent,
                                             PropertyRegistry& properties, StagedRecords* staging) {
  if (staging && (properties.fontSize.get().value().usesFontMetricUnit() ||
                  HasFontMetricInheritedLengths(properties))) {
    // Font backends and dependency recording are document-owner operations. Replay this record on
    // the serial owner instead of resolving font-table units from a speculative worker.
    staging->declined_ = true;
    return;
  }
  const auto* document = registry.ctx().find<SVGDocumentContext>();
  const RootFontEvalContext rootCtx =
      BuildRootFontEvalContext(registry, document, entity, properties);
  const std::optional<FontMetrics> resolvedParentMetrics =
      TryResolveFontMetricParentContext(registry, document, entity, parent, properties, rootCtx);
  const FontMetrics* resolvedPtr = resolvedParentMetrics ? &*resolvedParentMetrics : nullptr;
  if (const auto* occurrence = ExternalRootContext(registry, entity)) {
    const PropertyRegistry& host = *occurrence->parent.properties();
    const auto hostLineHeightPx = ComputeLineHeightPxForProperties(
        &host, rootCtx.viewportBox, rootCtx.rootFontSizePx, std::nullopt, rootCtx.rootLineHeightPx,
        rootCtx.rootVertical);
    properties.resolveFontSize(host.fontSize.get().value().value, rootCtx.rootFontSizePx,
                               rootCtx.viewportBox, /*isRootElement=*/false, hostLineHeightPx,
                               rootCtx.rootLineHeightPx, rootCtx.rootVertical, resolvedPtr);
    properties.resolveFontWeight(host.fontWeight.get().value());
    properties.resolveFontStretch(host.fontStretch.get().value());
    return;
  }
  double parentFontSizePx = 12.0;
  int parentFontWeight = 400;
  int parentFontStretch = static_cast<int>(FontStretch::Normal);
  std::optional<double> parentLineHeightPx;
  if (parent != entt::null) {
    if (const PropertyRegistry* parentProperties =
            registry.get<ComputedStyleComponent>(parent).properties()) {
      parentFontSizePx = parentProperties->fontSize.get().value().value;
      parentFontWeight = parentProperties->fontWeight.get().value();
      parentFontStretch = parentProperties->fontStretch.get().value();
      parentLineHeightPx =
          ComputeEntityLineHeightPx(registry, parent, rootCtx.viewportBox, rootCtx.rootFontSizePx,
                                    rootCtx.rootLineHeightPx, rootCtx.rootVertical);
    }
  }
  properties.resolveFontSize(parentFontSizePx, rootCtx.rootFontSizePx, rootCtx.viewportBox,
                             rootCtx.isRootElement, parentLineHeightPx, rootCtx.rootLineHeightPx,
                             rootCtx.rootVertical, resolvedPtr);
  properties.resolveFontWeight(parentFontWeight);
  properties.resolveFontStretch(parentFontStretch);
}

void StyleSystem::inheritExternalParent(PropertyRegistry& properties,
                                        const PropertyRegistry& parent) {
  const bool inheritsClipPath = properties.clipPath.state == PropertyState::Inherit;
  const bool inheritsTextIndent = properties.textIndent.state == PropertyState::Inherit ||
                                  InheritsExternalPaint(properties.textIndent.state);
  auto destination = properties.allPropertiesMutable();
  const auto inherited = parent.allProperties();
  [&]<std::size_t... index>(std::index_sequence<index...>) {
    (InheritExternalProperty(std::get<index>(destination), std::get<index>(inherited)), ...);
  }(std::make_index_sequence<PropertyRegistry::numProperties()>{});
  properties.textIndentAncestorHops =
      inheritsTextIndent ? (parent.textIndentAncestorHops < std::numeric_limits<uint16_t>::max()
                                ? static_cast<uint16_t>(parent.textIndentAncestorHops + 1)
                                : std::numeric_limits<uint16_t>::max())
                         : 0;
  properties.clipPathAncestorHops =
      inheritsClipPath ? (parent.clipPathAncestorHops < std::numeric_limits<uint16_t>::max()
                              ? static_cast<uint16_t>(parent.clipPathAncestorHops + 1)
                              : std::numeric_limits<uint16_t>::max())
                       : 0;
}

void StyleSystem::inheritProperties(const Registry& registry, Entity parent,
                                    PropertyRegistry& properties) {
  if (parent == entt::null) {
    return;
  }
  const auto& parentStyleComponent = registry.get<ComputedStyleComponent>(parent);
  const PropertyInheritOptions inheritOptions = registry.all_of<DoNotInheritFillOrStrokeTag>(parent)
                                                    ? PropertyInheritOptions::NoPaint
                                                    : PropertyInheritOptions::All;
  properties.inherit(*parentStyleComponent.properties(), inheritOptions);
}

void StyleSystem::resolveRelativeFontProperties(const Registry& registry, Entity parent,
                                                PropertyRegistry& properties) {
  double parentFontSizePx = 12.0;
  int parentFontWeight = 400;
  int parentFontStretch = static_cast<int>(FontStretch::Normal);
  if (parent != entt::null) {
    if (const PropertyRegistry* parentProperties =
            registry.get<ComputedStyleComponent>(parent).properties()) {
      parentFontSizePx = parentProperties->fontSize.get().value().value;
      parentFontWeight = parentProperties->fontWeight.get().value();
      parentFontStretch = parentProperties->fontStretch.get().value();
    }
  }
  properties.resolveFontSize(parentFontSizePx);
  properties.resolveFontWeight(parentFontWeight);
  properties.resolveFontStretch(parentFontStretch);
}

[[gnu::always_inline]] inline bool StyleSystem::computeCustomProperties(
    ComputedStyle& record, const ComputedStyleComponent* parent, CascadePass& pass,
    ParseWarningSink& warnings) {
  if (parent && parent->style && parent->style->customProperties) {
    record.customProperties = parent->style->customProperties;
  }
  if (!HasLocalCustomProperties(record.properties)) {
    return true;
  }
  if (pass.staging) {
    // Retained maps and token sequences are charged in canonical document order.
    pass.staging->declined_ = true;
    return false;
  }
  ResolveCustomProperties(record, pass, warnings);
  return true;
}

[[gnu::always_inline]] inline bool StyleSystem::resolveComputedVariables(
    ComputedStyle& record, const ComputedStyleComponent* parent, CascadePass& pass,
    ParseWarningSink& warnings) {
  return computeCustomProperties(record, parent, pass, warnings) &&
         (!record.properties.mayHaveVariableInputs() ||
          resolvePendingVariables(record, pass, warnings));
}

[[gnu::noinline]] bool StyleSystem::resolvePendingVariables(ComputedStyle& record,
                                                            CascadePass& pass,
                                                            ParseWarningSink& warnings) {
  if (!record.properties.hasPendingVariableDeclarations()) {
    return true;
  }
  if (pass.staging) {
    // Generated work must use the canonical owner's declaration budget.
    pass.staging->declined_ = true;
    return false;
  }
  const auto exhaustedAt = record.properties.resolveVariableDeclarations(
      [&](std::string_view name) -> std::optional<std::span<const css::ComponentValue>> {
        const auto* sequence =
            record.customProperties ? record.customProperties->find(name) : nullptr;
        return sequence ? std::optional(sequence->tokens()) : std::nullopt;
      },
      [&](std::size_t count, std::size_t bytes) {
        return pass.budget.reserveGeneratedDeclarationWork(count, bytes);
      });
  if (exhaustedAt && pass.budget.reportVariableLimitWarning()) {
    warnings.add(ParseDiagnostic::Warning("CSS variable expansion exceeds the style work limit",
                                          *exhaustedAt));
  }
  return true;
}

namespace {

bool HasInlineVariableInputs(const StyleComponent* local) {
  return local && local->properties().mayHaveVariableInputs() &&
         std::ranges::any_of(local->properties().unparsedProperties, [](const auto& item) {
           return item.second.sourceDeclaration().variableReferences ==
                      css::VariableReferences::Valid ||
                  item.second.presentationVariable;
         });
}

bool CanShareDeclarationValues(bool streamedOrVariable, const StyleComponent* local) {
  return !streamedOrVariable && !HasInlineVariableInputs(local);
}

constexpr std::array<std::string_view, 4> kSizedElementGeometryNames = {"x", "y", "width",
                                                                        "height"};

/// Put back each XML `var()` size attribute that a CSS declaration replaced without applying to the
/// element. Attributes without `var()` are stored outside the property registry.
void RestoreSizeAttributeVariables(const Registry& registry, Entity dataEntity,
                                   const StyleComponent* local, PropertyRegistry& properties) {
  if (!local || !local->properties().mayHaveVariableInputs()) {
    return;
  }
  for (const std::string_view geometryName : kSizedElementGeometryNames) {
    const RcString name(geometryName);
    const auto winner = properties.unparsedProperties.find(name);
    if (winner != properties.unparsedProperties.end() &&
        !StyleSystem::acceptsSizedElementDeclaration(registry, dataEntity, geometryName,
                                                     winner->second)) {
      properties.restorePresentationVariable(name, local->properties());
    }
  }
}

Entity ResolveStyleInheritanceParent(const Registry& registry,
                                     entt::basic_handle<const Registry> handle, Entity dataEntity,
                                     const ShadowEntityComponent* shadowComponent) {
  const Entity treeParent = handle.get<donner::components::TreeComponent>().parent();
  if (treeParent == entt::null && shadowComponent != nullptr) {
    // Detached offscreen shadow roots (patterns, masks, markers) inherit CSS properties from
    // their light element's DOM parent. The light element can already be destroyed, because the
    // shadow tree is only rebuilt with the next frame.
    const auto* lightTree = registry.try_get<donner::components::TreeComponent>(dataEntity);
    return lightTree != nullptr ? lightTree->parent() : Entity(entt::null);
  }
  return treeParent;
}

}  // namespace

bool StyleSystem::acceptsSizedElementDeclaration(const Registry& registry, Entity entity,
                                                 std::string_view name,
                                                 const parser::UnparsedProperty& declaration) {
  if (declaration.variableFromPresentation ||
      std::ranges::find(kSizedElementGeometryNames, name) == kSizedElementGeometryNames.end()) {
    return true;
  }
  if (const auto* shadow = registry.try_get<ShadowEntityComponent>(entity)) {
    entity = shadow->lightEntity;
  }
  const auto* elementType = registry.try_get<ElementTypeComponent>(entity);
  if (!elementType) {
    return true;
  }
  const ElementType type = elementType->type();
  const bool isPosition = name == "x" || name == "y";
  if (type == ElementType::SVG) {
    const auto* document = registry.ctx().find<SVGDocumentContext>();
    return isPosition || (document && document->rootEntity == entity);
  }
  if (type == ElementType::Use) {
    return isPosition;
  }
  constexpr std::array kFullCssGeometryTypes = {ElementType::Image, ElementType::ForeignObject,
                                                ElementType::Rect, ElementType::Pattern};
  return std::ranges::find(kFullCssGeometryTypes, type) != kFullCssGeometryTypes.end();
}

void StyleSystem::computePropertiesInto(const Registry& registry, Entity entity,
                                        ComputedStyleComponent& computedStyle, CascadePass& pass,
                                        ParseWarningSink& warningSink, SerialCascade* serial,
                                        RuleTrace* capture, ParseWarningSink* workerAfter,
                                        RuleTrace* replay) {
  if (computedStyle.style) {
    return;  // Already computed.
  }

  const entt::basic_handle<const Registry> handle(registry, entity);
  auto& styleBudget = pass.budget;
  const RegistryCopyCount copyCount(pass);
  auto& counters = pass.counters;
  ++counters.elementsCascaded;

  const auto* shadowComponent = handle.try_get<ShadowEntityComponent>();
  const Entity dataEntity = shadowComponent ? shadowComponent->lightEntity : handle.entity();
  const Entity parent =
      ResolveStyleInheritanceParent(registry, handle, dataEntity, shadowComponent);
  const auto* occurrence = ExternalRootContext(registry, handle.entity());
  const auto* styleComponent = registry.try_get<StyleComponent>(dataEntity);
  auto diagnostics = RuleTrace::diagnosticsFor(replay, warningSink, workerAfter);
  auto& early = diagnostics.before();
  const std::size_t warningAttemptsBefore = early.warningAttempts();

  MatchedPropertiesKey cacheKey;
  PendingStyleDeclarations declarations;
  applyStylesheetRules(registry, handle.entity(), dataEntity, styleBudget, counters, cacheKey,
                       styleComponent, early, declarations, capture, replay, pass.ancestorFilter,
                       pass.testFilter, pass.layers);

  PopulateMatchedPropertiesKey(registry, handle, dataEntity, parent, styleComponent, cacheKey);
  MatchedCacheState cacheState = PrepareMatchedCacheState(
      registry, dataEntity, parent, occurrence,
      !CanShareDeclarationValues(declarations.requiresPrivateResolution(), styleComponent),
      cacheKey, styleBudget);
  if (!serial) {
    RuleTrace::bindPreparedInputs(capture, registry, parent, cacheKey, cacheState);
  }
  if (TryInstallMatchedStyle(registry, pass.cache, parent, cacheKey, declarations.entries.size(),
                             styleBudget, counters, computedStyle, cacheState)) {
    RuleTrace::rememberCacheOutcome(capture, replay, pass.cache);
    return;
  }

  // A complete warning-free trace has already parsed these immutable inputs, or found
  // a worker entry whose original parse produced no warnings. With an unpublished parent,
  // defer the redundant local parse until after the ordinary late cache probe.
  const bool deferMaterialization = RuleTrace::mayDeferMaterialization(replay, cacheState);
  auto record = declarations.materializeWhenRequested(styleComponent, early, deferMaterialization);
  auto* animationBudget = serial ? serial->animationBudget() : nullptr;
  const bool warningBeforeParent = early.warningAttempts() != warningAttemptsBefore;
  diagnostics.beforeParent();
  SerialCascade::publishMissingParent(serial, parent, cacheState);
  auto& late = diagnostics.after();
  const std::size_t warningAttemptsAfterParent = late.warningAttempts();
  if (TryInstallLateMatchedStyle(registry, pass.cache, parent, cacheKey, warningBeforeParent,
                                 styleBudget, counters, computedStyle, cacheState)) {
    RuleTrace::rememberCacheOutcome(capture, replay, pass.cache);
    return;
  }
  record = declarations.finishMaterialization(styleComponent, early, std::move(record));
  ApplyUserAgentRootColor(registry, handle.entity(), record->properties);
  RestoreSizeAttributeVariables(registry, dataEntity, styleComponent, record->properties);
  if (!resolveComputedVariables(*record, cacheState.parentStyle, pass, late)) {
    return;
  }
  PropertyRegistry& properties = record->properties;
  ApplyAnimatedStyle(registry, dataEntity, properties);
  ApplyContextualFontSize(registry, animationBudget, dataEntity, cacheState.parentStyle,
                          properties);
  const auto resourceOpacities = ApplyScalarAnimationStyles(
      registry, animationBudget, dataEntity, cacheState.parentStyle, properties, styleBudget, late);
  ApplySymbolInstanceDisplay(handle, dataEntity, properties);
  properties.resolveElementColors(late);
  const bool inheritPaint = CanInheritPaint(registry, parent, occurrence);
  ApplyPaintAnimationStyles(registry, animationBudget, dataEntity, cacheState.parentStyle,
                            inheritPaint, properties);
  const PropertyState fillState = properties.fill.state;
  const PropertyState strokeState = properties.stroke.state;

  // Inherit from parent, then charge the dynamic bytes retained by the final computed style.
  // Charging the parent's source value alone misses large locally parsed vectors and can also
  // differ from the actual value selected by the cascade.
  inheritComputedParent(registry, entity, parent, properties, computedStyle, late, serial);

  record->cachePlacement = static_cast<std::uint32_t>(entity);
  RetainComputedRecord(pass, *record, computedStyle, resourceOpacities);

  // Resolve font-size to absolute pixels. CSS spec requires the computed value of font-size to
  // always be an absolute length. Relative units (em, %, ex) resolve against the parent's computed
  // font-size, and percentages resolve against the parent font-size (not the viewBox). Local
  // text-indent em lengths compute from that result before descendants inherit them.
  resolveComputedParentFonts(registry, entity, parent, properties, pass.staging);
  const double rootFontSizePx = ComputedRootFontSize(registry, handle.entity(), properties);
  properties.resolveTextDecorationThickness(rootFontSizePx);
  properties.resolveInsetClipLengths(rootFontSizePx);
  const std::shared_ptr<ComputedStyle> serialRecord = record;
  computedStyle.style = pass.staging ? pass.staging->retain(*record) : std::move(record);
  ResolveFontMetricInheritedLengthsIfPresent(registry, entity, pass.staging == nullptr,
                                             serialRecord);
  if (!computedStyle.style) {
    computedStyle = {};
    return;
  }

  if (FinishMatchedCacheMiss(registry, pass.cache, cacheKey, fillState, strokeState,
                             warningBeforeParent, warningAttemptsAfterParent, late, styleBudget,
                             counters, computedStyle, cacheState)) {
    RuleTrace::rememberCacheOutcome(capture, replay, pass.cache);
  }
}

namespace {

enum class StylesheetSourceMapMode {
  Exact,
  Bounded,
};

std::optional<SourceRange> MapEmbeddedStylesheetRange(Registry& registry, Entity stylesheetEntity,
                                                      const SourceRange& cssRange,
                                                      StylesheetSourceMapMode mode);

MatchedStyleRule BuildMatchedStyleRule(Registry& registry, const StylesheetComponent& stylesheet,
                                       Entity stylesheetEntity, const css::SelectorRule& rule,
                                       std::size_t ruleIndex, std::size_t selectorEntryIndex,
                                       css::Specificity specificity, bool includeDeclarations) {
  const auto& selector = selectorEntryIndex < rule.selectorEntrySourceRanges.size()
                             ? rule.selectorEntrySourceRanges[selectorEntryIndex]
                             : rule.selectorSourceRange;
  const auto project = [&](const SourceRange& range) {
    return MapEmbeddedStylesheetRange(registry, stylesheetEntity, range,
                                      StylesheetSourceMapMode::Bounded);
  };
  MatchedStyleRule matchedRule;
  matchedRule.stylesheetEntity = stylesheetEntity;
  matchedRule.ruleIndex = stylesheet.stylesheet.sourceRuleIndex(ruleIndex);
  matchedRule.selectorEntryIndex = selectorEntryIndex;
  matchedRule.specificity = specificity;
  matchedRule.isUserAgentStylesheet = stylesheet.isUserAgentStylesheet;
  matchedRule.ruleCssRange = rule.ruleSourceRange;
  matchedRule.selectorCssRange = selector;
  matchedRule.ruleSourceRange = project(rule.ruleSourceRange);
  matchedRule.selectorSourceRange = project(selector);
  if (!includeDeclarations) {
    return matchedRule;
  }
  for (const css::Declaration& declaration : rule.declarations) {
    if (const auto range =
            project(declaration.authoredDeclarationRange().value_or(declaration.sourceRange))) {
      matchedRule.declarationSourceRanges.push_back(*range);
    }
  }
  return matchedRule;
}

}  // namespace

namespace {

bool CollectMatchedRulesForStylesheet(
    Registry& registry, const StylesheetComponent& stylesheet, Entity stylesheetEntity,
    Entity dataEntity, const DocumentLayerOrder* layers, const ShadowedElementAdapter& adapter,
    const RuleIndexElementView& elementKeys, bool unindexed, bool includeDeclarations,
    StyleResourceBudget& styleBudget, css::SelectorTraversalBudget* traversalBudget,
    std::vector<std::uint32_t>& candidates, std::vector<MatchedStyleRule>& result) {
  if (!IsApplicableStylesheet(registry, stylesheet, stylesheetEntity, dataEntity)) {
    return true;
  }
  const RuleLayerRanks ranks(layers, stylesheet.isUserAgentStylesheet, stylesheet.stylesheet);
  const std::span<const css::SelectorRule> rules = stylesheet.stylesheet.rules();
  CollectCandidateRules(rules, stylesheet.ruleIndex, elementKeys, unindexed, candidates);

  for (const std::uint32_t ruleIndex : candidates) {
    const css::SelectorRule& rule = rules[ruleIndex];
    const auto rank = ranks.rank(rule.layer);
    if (!rank) {
      continue;
    }
    if (!styleBudget.reserveRuleElementMatch() || traversalBudget->rejected()) {
      return false;
    }
    std::optional<MatchedSelectorEntry> match = MatchSelectorRule(rule, adapter, traversalBudget);
    if (traversalBudget->rejected()) {
      return false;
    }
    if (!match.has_value()) {
      continue;
    }

    const auto specificity = CascadeSpecificity(match->specificity.withLayerRank(*rank),
                                                stylesheet.isUserAgentStylesheet);
    result.push_back(BuildMatchedStyleRule(registry, stylesheet, stylesheetEntity, rule, ruleIndex,
                                           match->selectorEntryIndex, specificity,
                                           includeDeclarations));
  }
  return true;
}

}  // namespace

std::vector<MatchedStyleRule> StyleSystem::collectMatchedStyleRules(
    EntityHandle handle, bool includeDeclarations,
    css::SelectorTraversalBudget* traversalBudget) const {
  Registry& registry = *handle.registry();

  const auto* shadowComponent = handle.try_get<ShadowEntityComponent>();
  const Entity dataEntity = shadowComponent ? shadowComponent->lightEntity : handle.entity();

  std::vector<MatchedStyleRule> result;
  if (traversalBudget != nullptr && traversalBudget->rejected()) {
    return result;
  }

  StyleResourceBudget styleBudget;
  css::SelectorTraversalBudget* const activeTraversalBudget =
      traversalBudget != nullptr ? traversalBudget : &styleBudget.selectorTraversal();
  const ShadowedElementAdapter adapter(registry, handle.entity(), dataEntity);
  const RuleIndexElementView elementKeys(registry, handle.entity(), dataEntity);
  const bool unindexed = registry.ctx().contains<UnindexedCascadeForTesting>();
  std::vector<std::uint32_t> candidates;
  const auto layers = DocumentLayerOrder::Build(registry);
  VisitCascadeStylesheets(
      registry, layers.get(), [&](const StylesheetComponent& stylesheet, Entity stylesheetEntity) {
        return CollectMatchedRulesForStylesheet(
            registry, stylesheet, stylesheetEntity, dataEntity, layers.get(), adapter, elementKeys,
            unindexed, includeDeclarations, styleBudget, activeTraversalBudget, candidates, result);
      });

  return result;
}

namespace {

constexpr std::size_t kMaximumStyleQueryImportedSheets = 256;
constexpr std::size_t kMaximumStyleQueryMatches = 4096;
constexpr std::size_t kMaximumStyleQueryCompoundSelectors = 16 * 1024;
bool ChargeStyleQuerySelector(const css::ComplexSelector& selector, std::size_t& compounds) {
  for (const auto& complexEntry : selector.entries) {
    if (++compounds > kMaximumStyleQueryCompoundSelectors) {
      return false;
    }
    for (const auto& simple : complexEntry.compoundSelector.entries) {
      const auto* pseudo = std::get_if<css::PseudoClassSelector>(&simple);
      if (!pseudo || !pseudo->selector) {
        continue;
      }
      for (const css::ComplexSelector& nested : pseudo->selector->entries) {
        if (!ChargeStyleQuerySelector(nested, compounds)) {
          return false;
        }
      }
    }
  }
  return true;
}

class MatchedStyleSelectorCollector {
public:
  MatchedStyleSelectorCollector(Registry& registry, Entity treeEntity, Entity dataEntity,
                                const DocumentLayerOrder* layers,
                                css::SelectorTraversalBudget& traversalBudget,
                                MatchedStyleDeclarationBudget& declarations)
      : registry_(registry),
        dataEntity_(dataEntity),
        layers_(layers),
        traversalBudget_(traversalBudget),
        declarations_(declarations),
        adapter_(registry, treeEntity, dataEntity),
        elementKeys_(registry, treeEntity, dataEntity),
        unindexed_(registry.ctx().contains<UnindexedCascadeForTesting>()) {}

  bool visitComponent(const StylesheetComponent& component, Entity componentEntity) {
    if (!IsApplicableStylesheet(registry_, component, componentEntity, dataEntity_)) {
      return true;
    }
    const auto imported = [&](std::uint64_t, std::size_t, const css::Stylesheet& sheet,
                              const RuleIndex& index, bool userAgent) {
      if (++importedSheets_ > kMaximumStyleQueryImportedSheets) {
        result_.rejected = true;
        return false;
      }
      return visitSheet(sheet, index, userAgent, entt::null);
    };
    return VisitCascadeImports(component, layers_, imported) &&
           visitSheet(component.stylesheet, component.ruleIndex, component.isUserAgentStylesheet,
                      componentEntity);
  }

  MatchedStyleSelectorResult takeResult() { return std::move(result_); }

private:
  void reject() { result_.rejected = true; }

  std::optional<MatchedSelectorEntry> matchRule(const css::SelectorRule& rule) {
    if (!styleBudget_.reserveRuleElementMatch() || traversalBudget_.rejected()) {
      reject();
      return std::nullopt;
    }
    const std::optional<MatchedSelectorEntry> match =
        MatchSelectorRule(rule, adapter_, &traversalBudget_);
    if (traversalBudget_.rejected()) {
      reject();
      return std::nullopt;
    }
    return match;
  }

  bool chargeDeclaration(const css::Declaration& declaration) {
    if (declarations_.count == 0) {
      reject();
      return false;
    }
    const std::size_t bytes = declaration.toCssText().size();
    if (bytes > declarations_.bytes) {
      reject();
      return false;
    }
    --declarations_.count;
    declarations_.bytes -= bytes;
    return true;
  }

  bool retainMatch(const css::SelectorRule& rule, const MatchedSelectorEntry& match,
                   css::Specificity specificity, bool userAgent, Entity stylesheetEntity) {
    if (result_.selectors.size() >= kMaximumStyleQueryMatches ||
        !ChargeStyleQuerySelector(rule.selector.entries[match.selectorEntryIndex],
                                  compoundSelectors_)) {
      reject();
      return false;
    }
    if (!std::ranges::all_of(rule.declarations, [&](const css::Declaration& declaration) {
          return chargeDeclaration(declaration);
        })) {
      return false;
    }
    result_.selectors.push_back(MatchedStyleSelector{
        .stylesheetEntity = stylesheetEntity,
        .selector = rule.selector.entries[match.selectorEntryIndex],
        .specificity = specificity,
        .isUserAgentStylesheet = userAgent,
        .declarations = rule.declarations,
    });
    return true;
  }

  bool visitRule(const css::SelectorRule& rule, const RuleLayerRanks& ranks, bool userAgent,
                 Entity stylesheetEntity) {
    const std::optional<std::uint16_t> rank = ranks.rank(rule.layer);
    if (!rank.has_value()) {
      return true;
    }
    const std::optional<MatchedSelectorEntry> match = matchRule(rule);
    if (result_.rejected) {
      return false;
    }
    if (!match.has_value()) {
      return true;
    }
    const css::Specificity specificity =
        CascadeSpecificity(match->specificity.withLayerRank(*rank), userAgent);
    return retainMatch(rule, *match, specificity, userAgent, stylesheetEntity);
  }

  bool visitSheet(const css::Stylesheet& sheet, const RuleIndex& index, bool userAgent,
                  Entity stylesheetEntity) {
    const RuleLayerRanks ranks(layers_, userAgent, sheet);
    const std::span<const css::SelectorRule> rules = sheet.rules();
    CollectCandidateRules(rules, index, elementKeys_, unindexed_, candidates_);
    for (const std::uint32_t position : candidates_) {
      if (!visitRule(rules[position], ranks, userAgent, stylesheetEntity)) {
        return false;
      }
    }
    return true;
  }

  Registry& registry_;
  Entity dataEntity_;
  const DocumentLayerOrder* layers_;
  css::SelectorTraversalBudget& traversalBudget_;
  MatchedStyleDeclarationBudget& declarations_;
  ShadowedElementAdapter adapter_;
  RuleIndexElementView elementKeys_;
  bool unindexed_;
  StyleResourceBudget styleBudget_;
  std::vector<std::uint32_t> candidates_;
  std::size_t importedSheets_ = 0;
  std::size_t compoundSelectors_ = 0;
  MatchedStyleSelectorResult result_;
};

}  // namespace

MatchedStyleSelectorResult StyleSystem::collectMatchedStyleSelectors(
    EntityHandle handle, css::SelectorTraversalBudget& traversalBudget,
    MatchedStyleDeclarationBudget& declarations) const {
  Registry& registry = *handle.registry();
  const auto* shadowComponent = handle.try_get<ShadowEntityComponent>();
  const Entity dataEntity = shadowComponent ? shadowComponent->lightEntity : handle.entity();
  if (traversalBudget.rejected()) {
    return MatchedStyleSelectorResult{.rejected = true};
  }
  const auto layers = DocumentLayerOrder::Build(registry);
  MatchedStyleSelectorCollector collector(registry, handle.entity(), dataEntity, layers.get(),
                                          traversalBudget, declarations);
  VisitCascadeStylesheets(registry, layers.get(),
                          [&](const StylesheetComponent& component, Entity componentEntity) {
                            return collector.visitComponent(component, componentEntity);
                          });
  return collector.takeResult();
}

namespace {

struct CustomPropertyWinner {
  const css::Declaration* declaration = nullptr;
  css::Specificity specificity;
  // Two null entities represent a source-less rule.
  Entity inlineEntity = entt::null;
  Entity sheetEntity = entt::null;
};

// Allow a full source-focus partition to resolve its retained endpoints in one batch.
constexpr std::size_t kMaximumCustomPropertyQueryNames = 1024;
constexpr std::size_t kMaximumCustomPropertyQueryInputBytes = 64 * 1024;

class CustomPropertyProvenanceWork {
public:
  explicit CustomPropertyProvenanceWork(std::size_t maximum) : maximum_(maximum) {}

  bool consume(std::size_t amount) {
    if (exceeded_ || amount > maximum_ - work_) {
      refuse();
      return false;
    }
    work_ += amount;
    return true;
  }

  void refuse() {
    work_ = maximum_;
    exceeded_ = true;
  }

  std::size_t remaining() const { return maximum_ - work_; }
  std::size_t work() const { return work_; }
  bool exceeded() const { return exceeded_; }

private:
  std::size_t maximum_;
  std::size_t work_ = 0;
  bool exceeded_ = false;
};

struct CustomPropertyQueryEntry {
  std::string_view name;
  std::vector<std::size_t> outputs;
  CustomPropertyWinner winner;
  std::optional<SourceRange> declaration;
  bool resolved = false;
};

bool ChargeDeclarationScan(CustomPropertyProvenanceWork& work,
                           const css::Declaration& declaration) {
  return work.consume(1) && work.consume(declaration.values.size()) &&
         work.consume(declaration.sourceByteSize);
}

bool ChargeStylesheetLayerInputs(const css::Stylesheet& sheet, CustomPropertyProvenanceWork& work) {
  if (!work.consume(1) || !work.consume(sheet.imports().size())) {
    return false;
  }
  const auto* layers = sheet.layers();
  return !layers || (work.consume(layers->nodes.size()) && work.consume(layers->events.size()) &&
                     work.consume(layers->fontFaceLayers.size()));
}

bool ChargeStylesheetComponentLayerInputs(const StylesheetComponent& sheet,
                                          CustomPropertyProvenanceWork& work) {
  if (!work.consume(1) || !work.consume(sheet.importOrigins.size()) ||
      !ChargeStylesheetLayerInputs(sheet.stylesheet, work)) {
    return false;
  }
  return std::ranges::all_of(sheet.importedStylesheets, [&](const css::Stylesheet& imported) {
    return ChargeStylesheetLayerInputs(imported, work);
  });
}

bool ChargeLayerInputs(const Registry& registry, CustomPropertyProvenanceWork& work) {
  if (!work.consume(registry.storage<Entity>()->size())) {
    return false;
  }
  for (auto view = registry.view<const StylesheetComponent>(); const Entity entity : view) {
    const auto& sheet = view.get<const StylesheetComponent>(entity);
    if (!ChargeStylesheetComponentLayerInputs(sheet, work)) {
      return false;
    }
  }
  return true;
}

void ConsiderCustomProperty(CustomPropertyQueryEntry& entry, const css::Declaration& declaration,
                            css::Specificity priority, Entity sheetEntity) {
  if (entry.resolved || declaration.variableReferences == css::VariableReferences::Invalid) {
    return;
  }
  if (declaration.important) {
    priority = css::Specificity::Important(priority);
  }
  if (!entry.winner.declaration || entry.winner.specificity <= priority) {
    entry.winner = {&declaration, priority, entt::null, sheetEntity};
  }
}

using CustomPropertyEntryIndex = std::unordered_map<std::string_view, std::size_t>;

struct CustomPropertySearch {
  const ShadowedElementAdapter& adapter;
  const RuleIndexElementView& keys;
  const DocumentLayerOrder* layers;
  CustomPropertyProvenanceWork& work;
  bool unindexed;
  std::span<CustomPropertyQueryEntry> entries;
  const CustomPropertyEntryIndex& entriesByName;
  std::vector<std::uint32_t> candidates;

  bool chargeCandidateCollection(std::span<const css::SelectorRule> rules, const RuleIndex& index) {
    return work.consume(1) && work.consume(unindexed ? rules.size() : index.entryCount()) &&
           work.consume(keys.className().size()) && work.consume(keys.attributeCount());
  }

  std::optional<MatchedSelectorEntry> match(const css::SelectorRule& rule, const RuleIndex& index,
                                            std::uint32_t position) {
    if (!work.consume(1)) {
      return std::nullopt;
    }
    css::SelectorTraversalBudget traversal(work.remaining());
    const auto result =
        MatchSelectorRule(rule, adapter, &traversal, unindexed ? nullptr : &index, position);
    if (traversal.rejected()) {
      work.refuse();
      return std::nullopt;
    }
    if (!work.consume(traversal.steps())) {
      return std::nullopt;
    }
    return result;
  }

  bool scanDeclarations(const css::SelectorRule& rule, css::Specificity priority,
                        Entity sourceEntity) {
    for (const css::Declaration& declaration : rule.declarations) {
      if (!ChargeDeclarationScan(work, declaration)) {
        return false;
      }
      if (const auto found = entriesByName.find(std::string_view(declaration.name));
          found != entriesByName.end()) {
        ConsiderCustomProperty(entries[found->second], declaration, priority, sourceEntity);
      }
    }
    return true;
  }

  bool visit(const css::Stylesheet& sheet, const RuleIndex& index, bool userAgent,
             Entity sourceEntity) {
    const RuleLayerRanks ranks(layers, userAgent, sheet);
    const auto rules = sheet.rules();
    if (!chargeCandidateCollection(rules, index)) {
      return false;
    }
    CollectCandidateRules(rules, index, keys, unindexed, candidates);
    for (const auto position : candidates) {
      const auto& rule = rules[position];
      const auto rank = ranks.rank(rule.layer);
      if (!rank) {
        continue;
      }
      const auto matched = match(rule, index, position);
      if (work.exceeded()) {
        return false;
      }
      if (!matched) {
        continue;
      }
      const auto priority =
          CascadeSpecificity(matched->specificity.withLayerRank(*rank), userAgent);
      if (!scanDeclarations(rule, priority, sourceEntity)) {
        return false;
      }
    }
    return true;
  }
};

bool FindLocalCustomProperties(const Registry& registry, Entity treeEntity, Entity dataEntity,
                               const DocumentLayerOrder* layers,
                               std::span<CustomPropertyQueryEntry> entries,
                               const CustomPropertyEntryIndex& entriesByName,
                               CustomPropertyProvenanceWork& work) {
  const ShadowedElementAdapter adapter(registry, treeEntity, dataEntity);
  const RuleIndexElementView keys(registry, treeEntity, dataEntity);
  CustomPropertySearch search{
      adapter, keys,          layers, work, registry.ctx().contains<UnindexedCascadeForTesting>(),
      entries, entriesByName, {}};
  if (const auto* style = registry.try_get<StyleComponent>(dataEntity)) {
    const auto& properties = style->properties().unparsedProperties;
    for (auto& entry : entries) {
      if (entry.resolved || !work.consume(1)) {
        if (work.exceeded()) {
          return false;
        }
        continue;
      }
      if (const auto local = properties.find(RcString(entry.name)); local != properties.end()) {
        if (!ChargeDeclarationScan(work, local->second.declaration)) {
          return false;
        }
        entry.winner = {&local->second.declaration, local->second.specificity, dataEntity};
      }
    }
  }
  bool complete = true;
  VisitCascadeStylesheets(
      registry, layers, [&](const StylesheetComponent& stylesheet, Entity sheetEntity) {
        if (!IsApplicableStylesheet(registry, stylesheet, sheetEntity, dataEntity)) {
          return true;
        }
        const auto imported = [&](std::uint64_t, std::size_t, const css::Stylesheet& sheet,
                                  const RuleIndex& index, bool userAgent) {
          return search.visit(sheet, index, userAgent, entt::null);
        };
        complete = VisitCascadeImports(stylesheet, layers, imported) &&
                   search.visit(stylesheet.stylesheet, stylesheet.ruleIndex,
                                stylesheet.isUserAgentStylesheet,
                                stylesheet.isUserAgentStylesheet ? entt::null : sheetEntity);
        return complete;
      });
  return complete;
}

constexpr std::size_t kMaximumStylesheetSourceIndices =
    xml::components::XMLDocumentContext::kDefaultMaximumSourceEditTreeNodes;
constexpr std::size_t kMaximumStylesheetSourceIndexRetainedBytes = 16 * 1024 * 1024;

struct StylesheetSourceIndexEntry {
  std::uint64_t stylesheetRevision = 0;
  std::size_t retainedBytes = 0;
  std::optional<xml::XMLDecodedTextSourceMap> mapping;
  bool budgetRefused = false;
};

struct StylesheetSourceIndexCache {
  std::weak_ptr<xml::XMLSourceStore> source;
  std::uint64_t sourceVersion = 0;
  std::unordered_map<Entity, StylesheetSourceIndexEntry> entries;
  std::size_t retainedBytes = 0;
  std::size_t maximumRetainedBytes = kMaximumStylesheetSourceIndexRetainedBytes;
  Entity transientEntity = entt::null;
  std::uint64_t transientRevision = 0;
  std::optional<xml::XMLDecodedTextSourceMap> transientMapping;
  std::size_t builds = 0;
  std::uint64_t probes = 0;

  void recordLookup(Entity entity) {
    if (entries.bucket_count() != 0) {
      probes += entries.bucket_size(entries.bucket(entity));
    }
  }

  void reset(const std::shared_ptr<xml::XMLSourceStore>& newSource, std::uint64_t newSourceVersion,
             std::size_t newMaximumRetainedBytes) {
    source = newSource;
    sourceVersion = newSourceVersion;
    entries.clear();
    retainedBytes = 0;
    maximumRetainedBytes = newMaximumRetainedBytes;
    clearTransient();
  }

  void clearTransient() {
    transientEntity = entt::null;
    transientRevision = 0;
    transientMapping.reset();
  }

  template <typename Build>
  const xml::XMLDecodedTextSourceMap* transient(Entity entity, std::uint64_t stylesheetRevision,
                                                Build&& build) {
    if (transientEntity != entity || transientRevision != stylesheetRevision) {
      clearTransient();
      transientMapping = build();
      transientEntity = entity;
      transientRevision = stylesheetRevision;
      ++builds;
    }
    return transientMapping ? &*transientMapping : nullptr;
  }

  const xml::XMLDecodedTextSourceMap* store(Entity entity, std::uint64_t stylesheetRevision,
                                            StylesheetSourceMapMode mode,
                                            std::optional<xml::XMLDecodedTextSourceMap> mapping) {
    std::size_t mappingBytes = mapping ? mapping->retainedCapacityBytes() : 0;
    const bool budgetRefused = mappingBytes > maximumRetainedBytes - retainedBytes;
    if (budgetRefused) {
      mappingBytes = 0;
    }
    recordLookup(entity);
    auto [inserted, didInsert] = entries.try_emplace(
        entity, StylesheetSourceIndexEntry{stylesheetRevision, mappingBytes,
                                           budgetRefused ? std::nullopt : std::move(mapping),
                                           budgetRefused});
    if (budgetRefused && mode == StylesheetSourceMapMode::Exact) {
      transientEntity = entity;
      transientRevision = stylesheetRevision;
      transientMapping = std::move(mapping);
      return transientMapping ? &*transientMapping : nullptr;
    }
    retainedBytes += mappingBytes;
    return inserted->second.mapping ? &*inserted->second.mapping : nullptr;
  }

  template <typename Build>
  const xml::XMLDecodedTextSourceMap* get(Entity entity, std::uint64_t stylesheetRevision,
                                          StylesheetSourceMapMode mode, Build&& build) {
    if (mode == StylesheetSourceMapMode::Bounded) {
      clearTransient();
    }
    recordLookup(entity);
    if (auto it = entries.find(entity); it != entries.end()) {
      auto& existing = it->second;
      if (existing.stylesheetRevision == stylesheetRevision) {
        if (existing.mapping) {
          return &*existing.mapping;
        }
        return (existing.budgetRefused && mode == StylesheetSourceMapMode::Exact)
                   ? transient(entity, stylesheetRevision, build)
                   : nullptr;
      }
      retainedBytes -= existing.retainedBytes;
      entries.erase(it);
    }
    if (entries.size() >= kMaximumStylesheetSourceIndices) {
      return mode == StylesheetSourceMapMode::Exact ? transient(entity, stylesheetRevision, build)
                                                    : nullptr;
    }
    if (mode == StylesheetSourceMapMode::Exact) {
      clearTransient();
    }
    auto mapping = build();
    ++builds;
    return store(entity, stylesheetRevision, mode, std::move(mapping));
  }
};

StylesheetSourceIndexCache& SourceIndexCache() {
  thread_local StylesheetSourceIndexCache cache;
  return cache;
}

const xml::XMLDecodedTextSourceMap* MapForStylesheet(Registry& registry, Entity entity,
                                                     const StylesheetComponent& sheet,
                                                     StylesheetSourceMapMode mode) {
  const auto* document = registry.ctx().find<xml::components::XMLDocumentContext>();
  if (!document || !document->sourceStoreHolder->store) {
    return nullptr;
  }
  const auto& source = document->sourceStoreHolder->store;
  auto& cache = SourceIndexCache();
  const auto version = source->sourceVersion();
  const std::size_t maximumRetainedBytes = std::min(kMaximumStylesheetSourceIndexRetainedBytes,
                                                    source->resourceLimits().maximumSourceSize);
  if (cache.source.lock() != source || cache.sourceVersion != version) {
    cache.reset(source, version, maximumRetainedBytes);
  } else if (cache.maximumRetainedBytes != maximumRetainedBytes) {
    cache.reset(source, version, maximumRetainedBytes);
  }

  const auto build = [&]() {
    const auto node = xml::XMLNode::TryCast(EntityHandle(registry, entity));
    return node ? node->decodedTextSourceMap(sheet.text) : std::nullopt;
  };
  return cache.get(entity, sheet.contentRevision(), mode, build);
}

bool HasCurrentSourceProjection(const Registry& registry) {
  const auto* document = registry.ctx().find<xml::components::XMLDocumentContext>();
  return document && document->sourceStoreHolder->store &&
         !document->sourceRequiresDocumentReparse && document->unreparsedSpans.empty();
}

std::optional<SourceRange> MapEmbeddedStylesheetRange(Registry& registry, Entity stylesheetEntity,
                                                      const SourceRange& cssRange,
                                                      StylesheetSourceMapMode mode) {
  const auto* sheet = registry.try_get<StylesheetComponent>(stylesheetEntity);
  if (!sheet || sheet->isUserAgentStylesheet) {
    return std::nullopt;
  }
  const auto start = cssRange.start.offset;
  const auto end = cssRange.end.offset;
  if (!start || !end || *end < *start || *end > sheet->text.size()) {
    return std::nullopt;
  }
  const auto* mapping = MapForStylesheet(registry, stylesheetEntity, *sheet, mode);
  return mapping ? mapping->mapRange(cssRange) : std::nullopt;
}

std::optional<SourceRange> MapCustomPropertyWinner(Registry& registry,
                                                   const CustomPropertyWinner& winner,
                                                   const xml::XMLDecodedTextSourceMap* inlineMap) {
  const auto start = winner.declaration->sourceOffset.offset;
  const std::size_t length = winner.declaration->nameSourceByteLength;
  if (!start || length == 0 || length > std::numeric_limits<std::size_t>::max() - *start) {
    return std::nullopt;
  }
  const auto end = *start + length;
  const SourceRange local{FileOffset::Offset(*start), FileOffset::Offset(end)};
  if (winner.inlineEntity != entt::null) {
    return inlineMap ? inlineMap->mapRange(local) : std::nullopt;
  }
  return winner.sheetEntity != entt::null
             ? MapEmbeddedStylesheetRange(registry, winner.sheetEntity, local,
                                          StylesheetSourceMapMode::Exact)
             : std::nullopt;
}

enum class CustomPropertyQueryStatus {
  Complete,
  Unavailable,
  BudgetExceeded,
};

bool AllCustomPropertyEntriesResolved(std::span<const CustomPropertyQueryEntry> entries) {
  return std::ranges::all_of(entries, &CustomPropertyQueryEntry::resolved);
}

bool BuildCustomPropertyQueryEntries(std::span<const std::string_view> names,
                                     CustomPropertyProvenanceWork& work,
                                     std::vector<CustomPropertyQueryEntry>& entries,
                                     CustomPropertyEntryIndex& entriesByName) {
  std::size_t inputBytes = 0;
  for (std::size_t i = 0; i < names.size(); ++i) {
    const std::string_view name = names[i];
    if (name.size() > kMaximumCustomPropertyQueryInputBytes - inputBytes || !work.consume(1) ||
        !work.consume(name.size())) {
      work.refuse();
      return false;
    }
    inputBytes += name.size();
    if (name.size() <= 2 || !name.starts_with("--")) {
      continue;
    }
    const auto [found, inserted] = entriesByName.try_emplace(name, entries.size());
    if (inserted) {
      entries.push_back(CustomPropertyQueryEntry{.name = name});
    }
    entries[found->second].outputs.push_back(i);
  }
  return true;
}

CustomPropertyQueryStatus PrepareCustomPropertyQueryEntries(
    EntityHandle handle, std::span<CustomPropertyQueryEntry> entries,
    CustomPropertyProvenanceWork& work) {
  if (!handle || !HasCurrentSourceProjection(*handle.registry())) {
    return CustomPropertyQueryStatus::Unavailable;
  }
  Registry& registry = *handle.registry();
  const auto* documentBudget = registry.ctx().find<StyleResourceBudget>();
  const auto* computed = handle.try_get<ComputedStyleComponent>();
  if ((documentBudget && documentBudget->rejected()) || !computed || !computed->style) {
    return CustomPropertyQueryStatus::Unavailable;
  }
  const auto& prepared = computed->style->customProperties;
  for (auto& entry : entries) {
    if (!work.consume(1)) {
      return CustomPropertyQueryStatus::BudgetExceeded;
    }
    entry.resolved = !prepared || !prepared->find(entry.name);
  }
  return CustomPropertyQueryStatus::Complete;
}

void ResetCustomPropertyWinners(std::span<CustomPropertyQueryEntry> entries) {
  for (auto& entry : entries) {
    if (!entry.resolved) {
      entry.winner = {};
    }
  }
}

void ApplyCustomPropertyWinners(std::span<CustomPropertyQueryEntry> entries) {
  for (auto& entry : entries) {
    if (entry.resolved) {
      continue;
    }
    using Action = CustomPropertyMap::Action;
    const auto action = entry.winner.declaration ? CustomPropertyAction(*entry.winner.declaration)
                                                 : Action::Inherit;
    if (action == Action::Set) {
      entry.resolved = true;
    } else if (action == Action::Initial) {
      entry.winner = {};
      entry.resolved = true;
    }
  }
}

void StopCustomPropertyInheritanceAtExternalRoot(const Registry& registry, Entity current,
                                                 std::span<CustomPropertyQueryEntry> entries) {
  if (AllCustomPropertyEntriesResolved(entries) || !ExternalRootContext(registry, current)) {
    return;
  }
  for (auto& entry : entries) {
    if (!entry.resolved) {
      entry.resolved = true;
      entry.winner = {};
    }
  }
}

CustomPropertyQueryStatus ResolveCustomPropertyAncestor(
    Registry& registry, Entity& current, const DocumentLayerOrder* layers,
    std::span<CustomPropertyQueryEntry> entries, const CustomPropertyEntryIndex& entriesByName,
    CustomPropertyProvenanceWork& work) {
  if (!work.consume(1)) {
    return CustomPropertyQueryStatus::BudgetExceeded;
  }
  const auto* tree = registry.try_get<donner::components::TreeComponent>(current);
  if (!tree) {
    return CustomPropertyQueryStatus::Unavailable;
  }
  const auto* shadow = registry.try_get<ShadowEntityComponent>(current);
  const Entity dataEntity = shadow ? shadow->lightEntity : current;
  ResetCustomPropertyWinners(entries);
  if (!FindLocalCustomProperties(registry, current, dataEntity, layers, entries, entriesByName,
                                 work)) {
    return work.exceeded() ? CustomPropertyQueryStatus::BudgetExceeded
                           : CustomPropertyQueryStatus::Unavailable;
  }
  ApplyCustomPropertyWinners(entries);
  StopCustomPropertyInheritanceAtExternalRoot(registry, current, entries);
  current = tree->parent();
  return CustomPropertyQueryStatus::Complete;
}

CustomPropertyQueryStatus ResolveCustomPropertyQueryEntries(
    Registry& registry, Entity start, std::span<CustomPropertyQueryEntry> entries,
    const CustomPropertyEntryIndex& entriesByName, CustomPropertyProvenanceWork& work) {
  if (AllCustomPropertyEntriesResolved(entries)) {
    return CustomPropertyQueryStatus::Complete;
  }
  if (!ChargeLayerInputs(registry, work)) {
    return CustomPropertyQueryStatus::BudgetExceeded;
  }
  const auto layers = DocumentLayerOrder::Build(registry);
  for (Entity current = start;
       current != entt::null && !AllCustomPropertyEntriesResolved(entries);) {
    const auto status = ResolveCustomPropertyAncestor(registry, current, layers.get(), entries,
                                                      entriesByName, work);
    if (status != CustomPropertyQueryStatus::Complete) {
      return status;
    }
  }
  return CustomPropertyQueryStatus::Complete;
}

bool ChargeCustomPropertySourceMapping(const Registry& registry, const CustomPropertyWinner& winner,
                                       CustomPropertyProvenanceWork& work) {
  if (!work.consume(1) || !work.consume(winner.declaration->nameSourceByteLength)) {
    return false;
  }
  if (winner.sheetEntity == entt::null) {
    return true;
  }
  const auto* sheet = registry.try_get<StylesheetComponent>(winner.sheetEntity);
  return !sheet || work.consume(sheet->text.size());
}

using InlineStyleSourceMaps =
    std::unordered_map<Entity, std::optional<xml::XMLDecodedTextSourceMap>>;

std::uint64_t& InlineStyleSourceMapProbes() {
  thread_local std::uint64_t probes = 0;
  return probes;
}

const xml::XMLDecodedTextSourceMap* InlineStyleSourceMapFor(Registry& registry, Entity owner,
                                                            InlineStyleSourceMaps& maps,
                                                            CustomPropertyProvenanceWork& work) {
  if (owner == entt::null) {
    return nullptr;
  }
  if (maps.bucket_count() != 0) {
    InlineStyleSourceMapProbes() += maps.bucket_size(maps.bucket(owner));
  }
  const auto [entry, inserted] = maps.try_emplace(owner);
  if (inserted) {
    const auto node = xml::XMLNode::TryCast(EntityHandle(registry, owner));
    const xml::XMLQualifiedNameRef attr("style");
    const auto sourceWork = node ? node->decodedAttributeSourceWork(attr) : std::nullopt;
    if (sourceWork && work.consume(*sourceWork)) {
      entry->second = node->decodedAttributeSourceMap(attr);
    }
  }
  return entry->second ? &*entry->second : nullptr;
}

bool MapCustomPropertyQueryEntries(Registry& registry, std::span<CustomPropertyQueryEntry> entries,
                                   std::span<std::optional<SourceRange>> declarations,
                                   CustomPropertyProvenanceWork& work) {
  InlineStyleSourceMaps inlineSources;
  for (auto& entry : entries) {
    if (entry.winner.declaration) {
      if (!ChargeCustomPropertySourceMapping(registry, entry.winner, work)) {
        return false;
      }
      const auto* inlineMap =
          InlineStyleSourceMapFor(registry, entry.winner.inlineEntity, inlineSources, work);
      if (work.exceeded()) {
        return false;
      }
      entry.declaration = MapCustomPropertyWinner(registry, entry.winner, inlineMap);
    }
    for (const std::size_t output : entry.outputs) {
      declarations[output] = entry.declaration;
    }
  }
  return true;
}

}  // namespace

std::size_t StyleSystem::StylesheetSourceIndexBuildsForTesting() {
  return SourceIndexCache().builds;
}

std::uint64_t StyleSystem::StylesheetSourceIndexProbesForTesting() {
  return SourceIndexCache().probes;
}

std::uint64_t StyleSystem::InlineStyleSourceMapProbesForTesting() {
  return InlineStyleSourceMapProbes();
}

std::optional<SourceRange> StyleSystem::mapStylesheetSourceRange(
    Registry& registry, Entity stylesheetEntity, const SourceRange& cssRange) const {
  if (!HasCurrentSourceProjection(registry) || !registry.valid(stylesheetEntity)) {
    return std::nullopt;
  }
  return MapEmbeddedStylesheetRange(registry, stylesheetEntity, cssRange,
                                    StylesheetSourceMapMode::Exact);
}

std::optional<bool> StyleSystem::preparedCustomPropertyHasValue(EntityHandle handle,
                                                                std::string_view name) {
  if (!handle || !HasCurrentSourceProjection(*handle.registry())) {
    return std::nullopt;
  }
  const auto* budget = handle.registry()->ctx().find<StyleResourceBudget>();
  const auto* computed = handle.try_get<ComputedStyleComponent>();
  if ((budget && budget->rejected()) || !computed || !computed->style) {
    return std::nullopt;
  }
  const auto& map = computed->style->customProperties;
  return map && map->find(name);
}

CustomPropertyDeclarationBatchResult StyleSystem::findCustomPropertyDeclarations(
    EntityHandle handle, std::span<const std::string_view> names, std::size_t maxWork) const {
  CustomPropertyDeclarationBatchResult result;
  CustomPropertyProvenanceWork work(maxWork);
  if (names.size() > kMaximumCustomPropertyQueryNames) {
    work.refuse();
    result.work = work.work();
    result.budgetExceeded = true;
    return result;
  }
  result.declarations.resize(names.size());
  if (names.empty()) {
    result.complete = true;
    return result;
  }
  std::vector<CustomPropertyQueryEntry> entries;
  entries.reserve(names.size());
  CustomPropertyEntryIndex entriesByName;
  entriesByName.reserve(names.size());
  if (!BuildCustomPropertyQueryEntries(names, work, entries, entriesByName)) {
    result.work = work.work();
    result.budgetExceeded = true;
    return result;
  }
  if (entries.empty()) {
    result.work = work.work();
    result.complete = true;
    return result;
  }
  const auto prepared = PrepareCustomPropertyQueryEntries(handle, entries, work);
  const auto resolved = prepared == CustomPropertyQueryStatus::Complete
                            ? ResolveCustomPropertyQueryEntries(*handle.registry(), handle.entity(),
                                                                entries, entriesByName, work)
                            : prepared;
  const bool mapped =
      resolved == CustomPropertyQueryStatus::Complete &&
      MapCustomPropertyQueryEntries(*handle.registry(), entries, result.declarations, work);
  result.work = work.work();
  result.budgetExceeded = resolved == CustomPropertyQueryStatus::BudgetExceeded || work.exceeded();
  result.complete = mapped;
  if (!mapped) {
    result.declarations.assign(names.size(), std::nullopt);
  }
  return result;
}

std::optional<StyleRuleAtSourceOffset> StyleSystem::findStyleRuleAtSourceOffset(
    Registry& registry, std::size_t documentSourceOffset) const {
  for (auto view = registry.view<StylesheetComponent>(); auto stylesheetEntity : view) {
    const auto& stylesheet = view.get<StylesheetComponent>(stylesheetEntity);
    if (!IsSourceMappedAuthorStylesheet(registry, stylesheetEntity, stylesheet)) {
      continue;
    }

    std::optional<std::size_t> localOffset =
        stylesheet.sourceMap.mapToLocalCssOffset(documentSourceOffset);
    if (!localOffset.has_value()) {
      continue;
    }

    const std::span<const css::SelectorRule> rules = stylesheet.stylesheet.rulesInAnyMedia();
    for (std::size_t ruleIndex = 0; ruleIndex < rules.size(); ++ruleIndex) {
      const css::SelectorRule& rule = rules[ruleIndex];
      if (!LocalRangeContainsOffset(rule.ruleSourceRange, *localOffset)) {
        continue;
      }

      std::optional<SourceRange> ruleSourceRange =
          stylesheet.sourceMap.mapToDocumentSource(rule.ruleSourceRange);
      std::optional<SourceRange> selectorSourceRange =
          stylesheet.sourceMap.mapToDocumentSource(rule.selectorSourceRange);
      if (!ruleSourceRange.has_value() || !selectorSourceRange.has_value()) {
        continue;
      }

      StyleRuleAtSourceOffset result;
      result.stylesheetEntity = stylesheetEntity;
      result.ruleIndex = ruleIndex;
      result.ruleSourceRange = *ruleSourceRange;
      result.selectorSourceRange = *selectorSourceRange;

      for (std::size_t selectorEntryIndex = 0;
           selectorEntryIndex < rule.selectorEntrySourceRanges.size(); ++selectorEntryIndex) {
        if (!LocalRangeContainsOffset(rule.selectorEntrySourceRanges[selectorEntryIndex],
                                      *localOffset)) {
          continue;
        }

        result.selectorEntryIndex = selectorEntryIndex;
        if (std::optional<SourceRange> entrySourceRange = stylesheet.sourceMap.mapToDocumentSource(
                rule.selectorEntrySourceRanges[selectorEntryIndex])) {
          result.selectorSourceRange = *entrySourceRange;
        }
        break;
      }

      return result;
    }
  }

  return std::nullopt;
}

namespace {

class StylesheetFontOrder {
public:
  explicit StylesheetFontOrder(ResourceManagerContext& resources) : resources_(resources) {}

  /// Whether a face was left out because too many are registered.
  bool refusedFace() const { return refusedFace_; }

  void add(const css::Stylesheet& sheet, const DocumentLayerOrder* layers) {
    const auto faces = sheet.fontFaces();
    const auto ranks = layers ? layers->ranksFor(sheet) : DocumentLayerOrder::SheetRanks{};
    for (std::size_t i = 0; i < faces.size(); ++i) {
      const std::uint16_t rank = layers ? ranks.forLayer(sheet.fontFaceLayer(i)) : 1;
      if (rank != 0) {
        addFace(faces[i], rank);
      }
    }
  }

  std::vector<std::size_t> ordered() const {
    std::vector<std::size_t> result;
    for (std::size_t index = 0; index < priorities_.size(); ++index) {
      if (priorities_[index].rank != 0) {
        result.push_back(index);
      }
    }
    const auto precedes = [&](std::size_t left, std::size_t right) {
      return priorities_[left] < priorities_[right];
    };
    std::ranges::make_heap(result, precedes);
    std::ranges::sort_heap(result, precedes);
    return result;
  }

private:
  struct Priority {
    std::uint16_t rank = 0;
    std::size_t sourcePosition = 0;
    auto operator<=>(const Priority&) const = default;
  };

  void addFace(const css::FontFace& face, std::uint16_t rank) {
    const auto index = resources_.registerStylesheetFontFace(face);
    if (!index) {
      refusedFace_ = true;
    } else {
      if (*index >= priorities_.size()) {
        priorities_.resize(*index + 1);
      }
      const Priority priority(rank, next_++);
      priorities_[*index] = std::max(priorities_[*index], priority);
    }
  }

  ResourceManagerContext& resources_;
  bool refusedFace_ = false;
  // By index into the registered faces, which stays the same while this order is built. A zero rank
  // denotes an entry that does not participate in authored layer order.
  std::vector<Priority> priorities_;
  std::size_t next_ = 0;
};

void AddStylesheetFontLayers(StylesheetFontOrder& order, const StylesheetComponent& sheet,
                             const DocumentLayerOrder* layers) {
  if (!layers || layers->allowsImportsOf(sheet.stylesheet)) {
    for (const auto& imported : sheet.importedStylesheets) {
      order.add(imported, layers);
    }
  }
  order.add(sheet.stylesheet, layers);
}

/// Register the font faces that apply and set \p result to their indexes, the strongest one last.
/// Returns false if some were left out because too many faces are registered.
bool TryOrderStylesheetFonts(const Registry& registry, ResourceManagerContext& resources,
                             std::vector<std::size_t>& result) {
  const auto layers = DocumentLayerOrder::Build(registry);
  const auto* activeLayers = layers && layers->hasRanks() ? layers.get() : nullptr;
  StylesheetFontOrder order(resources);
  const auto add = [&](Entity entity) {
    const auto& sheet = registry.get<StylesheetComponent>(entity);
    if (sheet.isActive() &&
        (sheet.isDocumentLinkedStylesheet || HasSvgNamespace(registry, entity))) {
      AddStylesheetFontLayers(order, sheet, activeLayers);
    }
  };
  if (layers) {
    std::ranges::for_each(layers->stylesheets(), add);
  } else {
    std::ranges::for_each(DocumentLayerOrder::StylesheetsInDocumentOrder(registry), add);
  }
  result = order.ordered();
  return !order.refusedFace();
}

}  // namespace

void StyleSystem::synchronizeDocumentFontFaces(Registry& registry) {
  auto& resources = registry.ctx().get<ResourceManagerContext>();
  const auto view = registry.view<const StylesheetComponent>();
  const auto hasFontFaces = [&](Entity entity) {
    return !view.get<const StylesheetComponent>(entity).cascadeFontFaces().empty();
  };
  if (!resources.layeredFontFaceOrder() && std::ranges::none_of(view, hasFontFaces)) {
    return;
  }

  // The revision does not change between the edits of a mutation batch.
  const auto* document = registry.ctx().find<SVGDocumentContext>();
  const auto revision = document && !document->hasUncountedMutation()
                            ? std::optional(document->mutationRevision())
                            : std::nullopt;
  if (revision && resources.hasLayeredFontOrderFor(*revision)) {
    return;
  }
  std::vector<std::size_t> order;
  if (!TryOrderStylesheetFonts(registry, resources, order) &&
      resources.removeUnusedStylesheetFontFaces(order)) {
    std::ignore = TryOrderStylesheetFonts(registry, resources, order);
  }
  resources.setLayeredStylesheetFontOrder(std::move(order), revision);
}

namespace {

bool HasAnyPseudoElementRules(const Registry& registry) {
  for (const auto view = registry.view<const StylesheetComponent>(); const Entity entity : view) {
    const auto& sheet = view.get<const StylesheetComponent>(entity);
    if ((!sheet.isDocumentLinkedStylesheet && !HasSvgNamespace(registry, entity)) ||
        !sheet.isActive()) {
      continue;
    }
    if (sheet.ruleIndex.hasPseudoElementRules()) {
      return true;
    }
    for (const RuleIndex& importedIndex : sheet.importedRuleIndexes) {
      if (importedIndex.hasPseudoElementRules()) {
        return true;
      }
    }
  }
  return false;
}

template <typename Prop>
void CopyAllowedPseudoProperty(const Prop& src, const Prop& base, Prop& dst, bool& anySet) {
  if (!src.isSpecified()) {
    return;
  }
  Prop resolved = src;
  if (resolved.state == PropertyState::Inherit || (resolved.state == PropertyState::ExplicitUnset &&
                                                   Prop::kCascadeMode != PropertyCascade::None)) {
    resolved.value = base.get();
    resolved.state = resolved.value.has_value() ? PropertyState::Set : PropertyState::NotSet;
  } else if (resolved.state == PropertyState::ExplicitInitial ||
             resolved.state == PropertyState::ExplicitUnset) {
    resolved.value = resolved.getInitialFn();
    resolved.state = resolved.value.has_value() ? PropertyState::Set : PropertyState::NotSet;
  }
  dst = resolved;
  anySet = anySet || resolved.isSpecified();
}

PropertyRegistry BuildEffectivePseudoFontProperties(const PropertyRegistry& base,
                                                    const PropertyRegistry& filtered) {
  PropertyRegistry effective = base;
  const auto copyIfSpecified = [](auto& dst, const auto& src) {
    if (src.isSpecified()) {
      dst = src;
    }
  };
  copyIfSpecified(effective.fontFamily, filtered.fontFamily);
  copyIfSpecified(effective.fontSize, filtered.fontSize);
  copyIfSpecified(effective.fontWeight, filtered.fontWeight);
  copyIfSpecified(effective.fontStyle, filtered.fontStyle);
  copyIfSpecified(effective.fontStretch, filtered.fontStretch);
  copyIfSpecified(effective.fontOpticalSizing, filtered.fontOpticalSizing);
  copyIfSpecified(effective.fontVariationSettings, filtered.fontVariationSettings);
  copyIfSpecified(effective.fontSizeAdjust, filtered.fontSizeAdjust);
  copyIfSpecified(effective.lineHeight, filtered.lineHeight);
  copyIfSpecified(effective.writingMode, filtered.writingMode);
  copyIfSpecified(effective.textOrientation, filtered.textOrientation);
  return effective;
}

std::optional<double> ComputePseudoLineHeightPx(
    const Registry& registry, Entity entity, const PropertyRegistry& props,
    const RootFontEvalContext& rootCtx, std::optional<double> inheritedLhPx = std::nullopt) {
  const LineHeight lh = props.lineHeight.get().value();
  if (lh.ancestorHops > 0) {
    if (const auto inherited = ResolveInheritedEntityLineHeightPx(
            registry, entity, props, lh, rootCtx.viewportBox, rootCtx.rootFontSizePx,
            rootCtx.rootLineHeightPx, rootCtx.rootVertical, /*depth=*/0)) {
      return inherited;
    }
  }
  std::optional<double> parentLh = inheritedLhPx;
  if (!parentLh.has_value() && LineHeightNeedsParentContext(lh)) {
    parentLh =
        ComputeEntityLineHeightPx(registry, entity, rootCtx.viewportBox, rootCtx.rootFontSizePx,
                                  rootCtx.rootLineHeightPx, rootCtx.rootVertical);
  }
  return ComputeLineHeightPxForProperties(&props, rootCtx.viewportBox, rootCtx.rootFontSizePx,
                                          parentLh, rootCtx.rootLineHeightPx, rootCtx.rootVertical);
}

bool RecordPseudoFontSizeUnitStates(const Registry& registry, const Lengthd& fontSize) {
  if (fontSize.usesViewportUnit()) {
    if (const auto* state = registry.ctx().find<ViewportFontSizeState>()) {
      state->present.store(true, std::memory_order_relaxed);
      if (!registry.ctx().contains<OwnerMeasuredViewportContext>()) {
        state->needsOwnerReplay.store(true, std::memory_order_relaxed);
      }
    }
  }
  if (!fontSize.usesFontMetricUnit()) {
    return false;
  }
  if (const auto* fsState = registry.ctx().find<FontMetricFontSizeState>()) {
    fsState->present.store(true, std::memory_order_relaxed);
  }
  return true;
}

bool LineHeightUsesInheritedContext(const LineHeight& lh) {
  return lh.ancestorHops > 0 || LineHeightNeedsParentContext(lh);
}

std::optional<FontMetrics> TryResolvePseudoParentFontMetrics(
    const Registry& registry, Entity entity, const PropertyRegistry& base,
    const PropertyRegistry& filtered, const RootFontEvalContext& rootCtx,
    std::optional<double> parentLineHeightPx) {
  if (!RecordPseudoFontSizeUnitStates(registry, filtered.fontSize.get().value()) ||
      rootCtx.isRootElement) {
    return std::nullopt;
  }
  const auto* provider = registry.ctx().find<FontMetricsProvider>();
  if (!provider) {
    return std::nullopt;
  }
  const LineHeight baseLh = base.lineHeight.get().value();
  if (provider->resolveForPropertiesReadOnly) {
    FontMetrics resolved =
        provider->resolveForPropertiesReadOnly(registry, entity, base, rootCtx.viewportBox);
    if (parentLineHeightPx.has_value() && LineHeightUsesInheritedContext(baseLh)) {
      resolved.lhPx = parentLineHeightPx;
    }
    return resolved;
  }
  if (!provider->resolveReadOnly) {
    return std::nullopt;
  }
  FontMetrics resolved = provider->resolveReadOnly(registry, entity, rootCtx.viewportBox);
  resolved.fontSize = base.fontSize.get().value().value;
  if (parentLineHeightPx.has_value() && !baseLh.isNormal()) {
    resolved.lhPx = parentLineHeightPx;
  }
  return resolved;
}

void ApplyPseudoEffectiveLineHeightMetrics(const Registry& registry, Entity entity,
                                           const PropertyRegistry& effectiveProps,
                                           const RootFontEvalContext& rootCtx,
                                           std::optional<double> parentLineHeightPx,
                                           bool resolvedFromPropertiesProvider,
                                           FontMetrics& effectiveMetrics) {
  const LineHeight effectiveLh = effectiveProps.lineHeight.get().value();
  if (resolvedFromPropertiesProvider && !LineHeightUsesInheritedContext(effectiveLh)) {
    return;
  }
  if (const auto computedLh =
          ComputePseudoLineHeightPx(registry, entity, effectiveProps, rootCtx, parentLineHeightPx);
      computedLh.has_value() && (!resolvedFromPropertiesProvider || !effectiveLh.isNormal())) {
    effectiveMetrics.lhPx = computedLh;
  }
  if (!resolvedFromPropertiesProvider) {
    effectiveMetrics.rootLhPx = rootCtx.rootLineHeightPx;
    effectiveMetrics.rootVerticalWritingMode = rootCtx.rootVertical;
  }
}

/// Resolves font-metric inherited lengths on a text pseudo-element using the installed
/// `FontMetricsProvider` against the pseudo-element's effective font properties.
void ResolvePseudoFontMetricLengths(
    const Registry& registry, Entity entity, const PropertyRegistry& base,
    const RootFontEvalContext& rootCtx, const FontMetrics* resolvedParentMetrics,
    double parentFontSizePx, std::optional<double> parentLineHeightPx, PropertyRegistry& filtered) {
  if (!HasFontMetricInheritedLengths(filtered)) {
    return;
  }
  if (const auto* fsState = registry.ctx().find<FontMetricFontSizeState>()) {
    fsState->present.store(true, std::memory_order_relaxed);
  }
  const PropertyRegistry effectiveProps = BuildEffectivePseudoFontProperties(base, filtered);
  FontMetrics effectiveMetrics = FontMetrics::DefaultsWithFontSize(parentFontSizePx);
  bool resolvedFromPropertiesProvider = false;
  if (const auto* provider = registry.ctx().find<FontMetricsProvider>();
      provider && provider->resolveForPropertiesReadOnly) {
    effectiveMetrics = provider->resolveForPropertiesReadOnly(registry, entity, effectiveProps,
                                                              rootCtx.viewportBox);
    resolvedFromPropertiesProvider = true;
  } else if (resolvedParentMetrics != nullptr) {
    effectiveMetrics = *resolvedParentMetrics;
  } else if (const auto* fallbackProvider = registry.ctx().find<FontMetricsProvider>();
             fallbackProvider && fallbackProvider->resolveReadOnly) {
    effectiveMetrics = fallbackProvider->resolveReadOnly(registry, entity, rootCtx.viewportBox);
  }
  effectiveMetrics.fontSize = filtered.fontSize.get().value().value;
  effectiveMetrics.rootFontSize = rootCtx.rootFontSizePx;
  ApplyPseudoEffectiveLineHeightMetrics(registry, entity, effectiveProps, rootCtx,
                                        parentLineHeightPx, resolvedFromPropertiesProvider,
                                        effectiveMetrics);
  ResolveFontMetricInheritedLengths(filtered, effectiveMetrics);
}

/// Resolves relative font properties (`font-size`, `line-height`, `font-weight`, `font-stretch`)
/// and font-relative stroke/spacing/decoration lengths declared on a text pseudo-element against
/// its inherited (originating element or `::first-line`) computed font.
void ResolvePseudoRelativeFontProperties(const Registry& registry, Entity entity,
                                         const PropertyRegistry& base, PropertyRegistry& filtered) {
  const bool hadFontSize = filtered.fontSize.isSpecified();
  const bool hadLineHeight = filtered.lineHeight.isSpecified();
  const auto* document = registry.ctx().find<SVGDocumentContext>();
  const RootFontEvalContext rootCtx =
      BuildRootFontEvalContext(registry, document, entity, filtered);
  const double parentFontSizePx = base.fontSize.get().value().value;
  const auto parentLineHeightPx = ComputePseudoLineHeightPx(registry, entity, base, rootCtx);
  const std::optional<FontMetrics> resolvedParentMetrics = TryResolvePseudoParentFontMetrics(
      registry, entity, base, filtered, rootCtx, parentLineHeightPx);
  const FontMetrics* resolvedPtr = resolvedParentMetrics ? &*resolvedParentMetrics : nullptr;
  if (filtered.fontWeight.isSpecified()) {
    filtered.resolveFontWeight(base.fontWeight.get().value());
  }
  if (filtered.fontStretch.isSpecified()) {
    filtered.resolveFontStretch(base.fontStretch.get().value());
  }
  if (!hadFontSize) {
    filtered.fontSize.state = PropertyState::Set;
    filtered.fontSize.value = base.fontSize.get().value();
  }
  filtered.resolveFontSize(parentFontSizePx, rootCtx.rootFontSizePx, rootCtx.viewportBox,
                           /*isRootElement=*/false, parentLineHeightPx, rootCtx.rootLineHeightPx,
                           rootCtx.rootVertical, resolvedPtr);
  filtered.resolveTextDecorationThickness(rootCtx.rootFontSizePx);
  ResolvePseudoFontMetricLengths(registry, entity, base, rootCtx, resolvedPtr, parentFontSizePx,
                                 parentLineHeightPx, filtered);
  if (!hadFontSize) {
    filtered.fontSize.state = PropertyState::NotSet;
    filtered.fontSize.value.reset();
  }
  if (!hadLineHeight) {
    filtered.lineHeight.value.reset();
  }
  filtered.textIndent.value.reset();
}

void ResolvePseudoPendingVariables(ComputedStyle& rawRecord, StyleSystem::CascadePass& pass,
                                   ParseWarningSink& warningSink) {
  if (!rawRecord.properties.hasPendingVariableDeclarations()) {
    return;
  }
  const auto exhaustedAt = rawRecord.properties.resolveVariableDeclarations(
      [&](std::string_view name) -> std::optional<std::span<const css::ComponentValue>> {
        const auto* sequence =
            rawRecord.customProperties ? rawRecord.customProperties->find(name) : nullptr;
        return sequence ? std::optional(sequence->tokens()) : std::nullopt;
      },
      [&](std::size_t count, std::size_t bytes) {
        return pass.budget.reserveGeneratedDeclarationWork(count, bytes);
      });
  if (exhaustedAt && pass.budget.reportVariableLimitWarning()) {
    warningSink.add(ParseDiagnostic::Warning("CSS variable expansion exceeds the style work limit",
                                             *exhaustedAt));
  }
}

bool ResolvePseudoVariables(ComputedStyle& rawRecord, StyleResourceBudget& styleBudget,
                            StyleCascadeMetrics& metrics, const DocumentLayerOrder* layers,
                            ParseWarningSink& warningSink) {
  if (rawRecord.properties.unparsedProperties.empty() &&
      !rawRecord.properties.hasPendingVariableDeclarations()) {
    return true;
  }
  MatchedPropertiesCache tempCache;
  StyleSystem::CascadePass pass{
      .budget = styleBudget,
      .counters = metrics.counters,
      .cache = tempCache,
      .layers = layers,
  };
  if (HasLocalCustomProperties(rawRecord.properties)) {
    ResolveCustomProperties(rawRecord, pass, warningSink);
  }
  ResolvePseudoPendingVariables(rawRecord, pass, warningSink);
  return !styleBudget.rejected();
}

const std::bitset<PropertyRegistry::numProperties()>& AllowedTextPseudoPropertyMask() {
  static const auto kMask = []() {
    std::bitset<PropertyRegistry::numProperties()> mask;
    const PropertyRegistry proto;
    const auto tuple = proto.allProperties();
    const auto mark = [&](const auto& target) {
      PropertyRegistry::forEachProperty<0, PropertyRegistry::numProperties()>([&](auto index) {
        if constexpr (std::is_same_v<decltype(std::get<index.value>(tuple)), decltype(target)>) {
          if (&std::get<index.value>(tuple) == &target) {
            mask.set(index.value);
          }
        }
      });
    };
    mark(proto.color);
    mark(proto.opacity);
    mark(proto.fill);
    mark(proto.fillRule);
    mark(proto.fillOpacity);
    mark(proto.stroke);
    mark(proto.strokeOpacity);
    mark(proto.strokeWidth);
    mark(proto.strokeLinecap);
    mark(proto.strokeLinejoin);
    mark(proto.strokeMiterlimit);
    mark(proto.strokeDasharray);
    mark(proto.strokeDashoffset);
    mark(proto.paintOrder);
    mark(proto.fontFamily);
    mark(proto.fontSize);
    mark(proto.lineHeight);
    mark(proto.fontWeight);
    mark(proto.fontStyle);
    mark(proto.fontStretch);
    mark(proto.fontOpticalSizing);
    mark(proto.fontVariationSettings);
    mark(proto.fontVariant);
    mark(proto.fontSynthesisSmallCaps);
    mark(proto.fontSynthesisStyle);
    mark(proto.fontKerning);
    mark(proto.fontSizeAdjust);
    mark(proto.textTransform);
    mark(proto.textDecoration);
    mark(proto.textDecorationStyle);
    mark(proto.textDecorationColor);
    mark(proto.textDecorationThickness);
    mark(proto.dominantBaseline);
    mark(proto.letterSpacing);
    mark(proto.wordSpacing);
    mark(proto.baselineShift);
    mark(proto.alignmentBaseline);
    return mask;
  }();
  return kMask;
}

std::shared_ptr<const PropertyRegistry> MakeRetainedPseudoProperties(StyleResourceBudget& budget,
                                                                     PropertyRegistry&& props) {
  const std::size_t bytes = sizeof(PropertyRegistry) + props.complexPropertyBytes();
  const auto account = budget.retainedStyleBytes();
  if (account && !account->reserve(bytes)) {
    budget.noteRetainedCustomPropertyRefusal();
    return nullptr;
  }
  auto* heapProps = new PropertyRegistry(std::move(props));
  auto deleter = [account, bytes](const PropertyRegistry* ptr) {
    delete ptr;
    if (account) {
      account->release(bytes);
    }
  };
  return std::shared_ptr<const PropertyRegistry>(heapProps, std::move(deleter));
}

std::shared_ptr<const PropertyRegistry> FilterAllowedTextPseudoProperties(
    const Registry& registry, Entity entity, const PropertyRegistry& raw,
    const PropertyRegistry& base, PropertyRegistry&& preVarRaw, StyleResourceBudget& styleBudget,
    std::shared_ptr<const PropertyRegistry>* outRawFiltered) {
  PropertyRegistry filtered;
  bool anySet = false;
  const auto& allowedMask = AllowedTextPseudoPropertyMask();
  const auto rawTuple = raw.allProperties();
  const auto baseTuple = base.allProperties();
  auto dstTuple = filtered.allPropertiesMutable();
  PropertyRegistry::forEachProperty<0, PropertyRegistry::numProperties()>([&](auto index) {
    if (allowedMask.test(index.value)) {
      CopyAllowedPseudoProperty(std::get<index.value>(rawTuple), std::get<index.value>(baseTuple),
                                std::get<index.value>(dstTuple), anySet);
    }
  });

  const bool hasPendingVars = preVarRaw.hasPendingVariableDeclarations();
  if (!anySet && !hasPendingVars) {
    return nullptr;
  }
  if (outRawFiltered != nullptr) {
    *outRawFiltered = MakeRetainedPseudoProperties(styleBudget, std::move(preVarRaw));
  }
  if (anySet) {
    ResolvePseudoRelativeFontProperties(registry, entity, base, filtered);
  }
  return MakeRetainedPseudoProperties(styleBudget, std::move(filtered));
}

bool ApplyPseudoSheetRules(const css::Stylesheet& sheet, const RuleIndex& index,
                           bool isUserAgentStylesheet, const DocumentLayerOrder* layers,
                           const ShadowedElementAdapter& adapter,
                           const RuleIndexElementView& elementKeys,
                           const css::SelectorMatchOptions<ShadowedElementAdapter>& options,
                           StyleResourceBudget& styleBudget, std::vector<std::uint32_t>& candidates,
                           ComputedStyle& rawRecord, bool& anyMatched,
                           ParseWarningSink& warningSink) {
  if (!index.hasPseudoElementRules()) {
    return true;
  }
  const RuleLayerRanks ranks(layers, isUserAgentStylesheet, sheet);
  const std::span<const css::SelectorRule> rules = sheet.rules();
  CollectCandidateRules(rules, index, elementKeys, false, candidates);
  for (const std::uint32_t position : candidates) {
    const css::SelectorRule& rule = rules[position];
    const auto rank = ranks.rank(rule.layer);
    if (!rank) {
      continue;
    }
    if (!styleBudget.reserveRuleElementMatch()) {
      return false;
    }
    const css::SelectorMatchResult match = rule.selector.matches(adapter, options);
    if (!match) {
      continue;
    }
    anyMatched = true;
    const css::Specificity specificity =
        CascadeSpecificity(match.specificity.withLayerRank(*rank), isUserAgentStylesheet);
    for (const css::Declaration& declaration : rule.declarations) {
      if (auto error = rawRecord.properties.parseProperty(declaration, specificity)) {
        warningSink.add(std::move(*error));
      }
    }
  }
  return true;
}

bool HasNonWhitespaceText(std::string_view text) {
  return std::ranges::any_of(text, [](unsigned char ch) {
    return ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n' && ch != '\f' && ch != '\v';
  });
}

bool IsHiddenTextPathForFirstLetter(const Registry& registry, Entity current) {
  const auto* textPath = registry.try_get<TextPathComponent>(current);
  if (!textPath) {
    return false;
  }
  const bool hasSource =
      (textPath->inlinePath && !textPath->inlinePath->empty()) || !textPath->href.empty();
  if (!hasSource) {
    return true;
  }
  const auto* tree = registry.try_get<donner::components::TreeComponent>(current);
  return !tree || tree->parent() == entt::null ||
         !registry.any_of<TextRootComponent>(tree->parent());
}

bool CanCollectFirstLetterSpan(const Registry& registry, Entity current, std::size_t depth) {
  return registry.all_of<TextComponent, TextPositioningComponent>(current) &&
         HasSvgNamespace(registry, current) &&
         (depth == 0 || !registry.all_of<TextRootComponent>(current));
}

bool IsHiddenSpanForFirstLetter(const Registry& registry, Entity current,
                                const ConditionalProcessingContext& conditionalContext) {
  if (const auto* style = registry.try_get<ComputedStyleComponent>(current);
      style && style->properties() && style->properties()->display.get().value() == Display::None) {
    return true;
  }
  if (const auto* conditional = registry.try_get<ConditionalProcessingComponent>(current);
      conditional && !EvaluateConditionalProcessing(*conditional, conditionalContext)) {
    return true;
  }
  return IsHiddenTextPathForFirstLetter(registry, current);
}

Entity FindFirstLetterContainingEntityRecursive(
    Registry& registry, Entity current, std::size_t depth,
    const ConditionalProcessingContext& conditionalContext) {
  if (!CanCollectFirstLetterSpan(registry, current, depth) ||
      IsHiddenSpanForFirstLetter(registry, current, conditionalContext)) {
    return entt::null;
  }
  const auto& text = registry.get<TextComponent>(current);
  if (text.textChunks.empty() && HasNonWhitespaceText(text.text)) {
    return current;
  }
  Entity found = entt::null;
  std::size_t chunkBegin = 0;
  ForAllChildrenSplittingText(EntityHandle(registry, current), [&](EntityHandle child) {
    if (found != entt::null) {
      return;
    }
    const std::size_t chunkEnd = FirstChunkAfterChild(text, child, chunkBegin);
    if (HasNonWhitespaceText(JoinTextChunks(text, chunkBegin, chunkEnd))) {
      found = current;
      return;
    }
    found = FindFirstLetterContainingEntityRecursive(registry, child.entity(), depth + 1,
                                                     conditionalContext);
    chunkBegin = chunkEnd;
  });
  if (found != entt::null) {
    return found;
  }
  return HasNonWhitespaceText(JoinTextChunks(text, chunkBegin, text.textChunks.size()))
             ? current
             : entt::null;
}

Entity FindFirstLetterContainingEntity(Registry& registry, Entity rootEntity) {
  std::vector<RcString> defaultLanguages = {RcString("en")};
  std::vector<RcString> defaultExtensions;
  ConditionalProcessingContext conditionalContext{
      .userLanguages = defaultLanguages,
      .supportedExtensions = defaultExtensions,
  };
  if (const auto* documentContext = registry.ctx().find<SVGDocumentContext>()) {
    conditionalContext.userLanguages = documentContext->userLanguages;
    conditionalContext.supportedExtensions = documentContext->supportedExtensions;
  }
  const Entity found =
      FindFirstLetterContainingEntityRecursive(registry, rootEntity, 0, conditionalContext);
  return found != entt::null ? found : rootEntity;
}

template <typename Prop, typename Getter>
bool DescendantSpecifiedPseudoProperty(const Registry& registry, Entity rootEntity,
                                       Entity spanEntity, Getter&& getProp) {
  Entity current = spanEntity;
  while (current != entt::null && current != rootEntity) {
    if (const auto* authored = registry.try_get<StyleComponent>(current);
        authored && getProp(authored->properties()).isSpecified()) {
      return true;
    }
    if (const auto* style = registry.try_get<ComputedStyleComponent>(current);
        style && style->properties() &&
        getProp(*style->properties()).specificity != css::Specificity()) {
      return true;
    }
    const auto* tree = registry.try_get<donner::components::TreeComponent>(current);
    current = tree ? tree->parent() : entt::null;
  }
  return false;
}

PropertyRegistry BuildPseudoInheritanceBase(const Registry& registry, Entity rootEntity,
                                            Entity containerEntity, const PropertyRegistry& base,
                                            const PropertyRegistry& overlay) {
  PropertyRegistry merged = base;
  const auto overlayTuple = overlay.allProperties();
  auto mergedTuple = merged.allPropertiesMutable();
  const bool isDescendant = containerEntity != rootEntity;
  [&]<std::size_t... index>(std::index_sequence<index...>) {
    (
        [&]() {
          const auto& src = std::get<index>(overlayTuple);
          if (!src.isSpecified()) {
            return;
          }
          using PropType = std::decay_t<decltype(src)>;
          if (isDescendant) {
            if constexpr (PropType::kCascadeMode == PropertyCascade::None) {
              return;
            } else if (DescendantSpecifiedPseudoProperty<PropType>(
                           registry, rootEntity, containerEntity,
                           [](const PropertyRegistry& props) -> const PropType& {
                             return std::get<index>(props.allProperties());
                           })) {
              return;
            }
          }
          std::get<index>(mergedTuple) = src;
        }(),
        ...);
  }(std::make_index_sequence<PropertyRegistry::numProperties()>{});
  return merged;
}

std::shared_ptr<const PropertyRegistry> ComputePseudoElementProperties(
    Registry& registry, Entity entity, Entity inheritanceEntity,
    css::PseudoElementKind pseudoElement, const PropertyRegistry& inheritedProperties,
    const std::shared_ptr<const CustomPropertyMap>& inheritedCustomProperties,
    const DocumentLayerOrder* layers, ParseWarningSink& warningSink,
    std::shared_ptr<const CustomPropertyMap>* outCustomProperties = nullptr,
    std::shared_ptr<const PropertyRegistry>* outRawFiltered = nullptr) {
  auto& styleBudget = GetStyleResourceBudget(registry);
  StyleCascadeMetrics& metrics = GetStyleCascadeMetrics(registry);
  const ShadowedElementAdapter adapter(registry, entity, entity);
  const RuleIndexElementView elementKeys(registry, entity, entity);
  css::SelectorMatchOptions<ShadowedElementAdapter> options;
  options.traversalBudget = &styleBudget.selectorTraversal();
  options.pseudoElement = pseudoElement;

  ComputedStyle rawRecord;
  rawRecord.customProperties = inheritedCustomProperties;
  bool anyMatched = false;
  bool budgetExhausted = false;

  std::vector<std::uint32_t> candidates;
  const auto applySheet = [&](const css::Stylesheet& sheet, const RuleIndex& index,
                              bool isUserAgentStylesheet) {
    if (!ApplyPseudoSheetRules(sheet, index, isUserAgentStylesheet, layers, adapter, elementKeys,
                               options, styleBudget, candidates, rawRecord, anyMatched,
                               warningSink)) {
      budgetExhausted = true;
      return false;
    }
    return true;
  };

  VisitCascadeStylesheets(registry, layers, [&](const StylesheetComponent& stylesheet, Entity se) {
    if (!IsApplicableStylesheet(registry, stylesheet, se, entity)) {
      return true;
    }
    for (std::size_t i = 0; i < stylesheet.importedStylesheets.size(); ++i) {
      if (i < stylesheet.importedRuleIndexes.size() &&
          !applySheet(stylesheet.importedStylesheets[i], stylesheet.importedRuleIndexes[i],
                      stylesheet.isUserAgentStylesheet)) {
        return false;
      }
    }
    return applySheet(stylesheet.stylesheet, stylesheet.ruleIndex,
                      stylesheet.isUserAgentStylesheet);
  });

  if (budgetExhausted || styleBudget.rejected() || !anyMatched) {
    return nullptr;
  }
  PropertyRegistry preVarRaw = rawRecord.properties;
  if (!ResolvePseudoVariables(rawRecord, styleBudget, metrics, layers, warningSink)) {
    return nullptr;
  }
  if (outCustomProperties != nullptr) {
    *outCustomProperties = rawRecord.customProperties;
  }

  return FilterAllowedTextPseudoProperties(registry, inheritanceEntity, rawRecord.properties,
                                           inheritedProperties, std::move(preVarRaw), styleBudget,
                                           outRawFiltered);
}

bool ApplyDescendantCustomPropSheetRules(
    const css::Stylesheet& sheet, const RuleIndex& index, bool isUserAgentStylesheet,
    const DocumentLayerOrder* layers, const ShadowedElementAdapter& adapter,
    const RuleIndexElementView& elementKeys,
    const css::SelectorMatchOptions<ShadowedElementAdapter>& options,
    StyleResourceBudget& styleBudget, std::vector<std::uint32_t>& candidates,
    ComputedStyle& descRecord, ParseWarningSink& warningSink) {
  const RuleLayerRanks ranks(layers, isUserAgentStylesheet, sheet);
  const std::span<const css::SelectorRule> rules = sheet.rules();
  CollectCandidateRules(rules, index, elementKeys, false, candidates);
  for (const std::uint32_t position : candidates) {
    const css::SelectorRule& rule = rules[position];
    const auto rank = ranks.rank(rule.layer);
    if (!rank) {
      continue;
    }
    if (!styleBudget.reserveRuleElementMatch()) {
      return false;
    }
    const css::SelectorMatchResult match = rule.selector.matches(adapter, options);
    if (!match) {
      continue;
    }
    const css::Specificity specificity =
        CascadeSpecificity(match.specificity.withLayerRank(*rank), isUserAgentStylesheet);
    for (const css::Declaration& declaration : rule.declarations) {
      if (std::string_view(declaration.name).starts_with("--")) {
        if (auto error = descRecord.properties.parseProperty(declaration, specificity)) {
          warningSink.add(std::move(*error));
        }
      }
    }
  }
  return true;
}

void ApplyDescendantInlineCustomProperties(const Registry& registry, Entity descEntity,
                                           ComputedStyle& descRecord,
                                           ParseWarningSink& warningSink) {
  const auto* inlineStyle = registry.try_get<StyleComponent>(descEntity);
  if (!inlineStyle) {
    return;
  }
  for (const auto& [name, entry] : inlineStyle->properties().unparsedProperties) {
    if (std::string_view(name).starts_with("--")) {
      if (auto error = descRecord.properties.parseProperty(entry.declaration, entry.specificity)) {
        warningSink.add(std::move(*error));
      }
    }
  }
}

bool CollectDescendantCustomProperties(Registry& registry, Entity descEntity,
                                       const DocumentLayerOrder* layers,
                                       StyleResourceBudget& styleBudget, ComputedStyle& descRecord,
                                       ParseWarningSink& warningSink) {
  const ShadowedElementAdapter adapter(registry, descEntity, descEntity);
  const RuleIndexElementView elementKeys(registry, descEntity, descEntity);
  css::SelectorMatchOptions<ShadowedElementAdapter> options;
  options.traversalBudget = &styleBudget.selectorTraversal();
  std::vector<std::uint32_t> candidates;
  bool budgetExhausted = false;

  const auto applySheet = [&](const css::Stylesheet& sheet, const RuleIndex& index,
                              bool isUserAgentStylesheet) {
    if (!ApplyDescendantCustomPropSheetRules(sheet, index, isUserAgentStylesheet, layers, adapter,
                                             elementKeys, options, styleBudget, candidates,
                                             descRecord, warningSink)) {
      budgetExhausted = true;
      return false;
    }
    return true;
  };

  VisitCascadeStylesheets(registry, layers, [&](const StylesheetComponent& stylesheet, Entity se) {
    if (!IsApplicableStylesheet(registry, stylesheet, se, descEntity)) {
      return true;
    }
    for (std::size_t i = 0; i < stylesheet.importedStylesheets.size(); ++i) {
      if (i < stylesheet.importedRuleIndexes.size() &&
          !applySheet(stylesheet.importedStylesheets[i], stylesheet.importedRuleIndexes[i],
                      stylesheet.isUserAgentStylesheet)) {
        return false;
      }
    }
    return applySheet(stylesheet.stylesheet, stylesheet.ruleIndex,
                      stylesheet.isUserAgentStylesheet);
  });

  if (budgetExhausted || styleBudget.rejected()) {
    return false;
  }
  ApplyDescendantInlineCustomProperties(registry, descEntity, descRecord, warningSink);
  return true;
}

std::shared_ptr<const CustomPropertyMap> BuildFirstLetterCustomProperties(
    Registry& registry, Entity rootEntity, Entity containerEntity,
    const std::shared_ptr<const CustomPropertyMap>& baseMap,
    const std::shared_ptr<const CustomPropertyMap>& firstLineMap,
    const std::shared_ptr<const CustomPropertyMap>& containerMap, const DocumentLayerOrder* layers,
    ParseWarningSink& warningSink) {
  if (firstLineMap == baseMap) {
    return containerMap;
  }
  std::vector<Entity> chain;
  for (Entity cur = containerEntity; cur != entt::null && cur != rootEntity;) {
    chain.push_back(cur);
    const auto* tree = registry.try_get<donner::components::TreeComponent>(cur);
    cur = tree ? tree->parent() : entt::null;
  }
  std::reverse(chain.begin(), chain.end());

  auto& styleBudget = GetStyleResourceBudget(registry);
  StyleCascadeMetrics& metrics = GetStyleCascadeMetrics(registry);
  MatchedPropertiesCache tempCache;
  StyleSystem::CascadePass pass{
      .budget = styleBudget,
      .counters = metrics.counters,
      .cache = tempCache,
      .layers = layers,
  };

  std::shared_ptr<const CustomPropertyMap> currentMap = firstLineMap;
  for (const Entity descEntity : chain) {
    ComputedStyle descRecord;
    descRecord.customProperties = currentMap;
    if (!CollectDescendantCustomProperties(registry, descEntity, layers, styleBudget, descRecord,
                                           warningSink)) {
      return nullptr;
    }
    if (HasLocalCustomProperties(descRecord.properties)) {
      ResolveCustomProperties(descRecord, pass, warningSink);
      if (styleBudget.rejected()) {
        return nullptr;
      }
    }
    currentMap = std::move(descRecord.customProperties);
  }
  return currentMap;
}

void ComputeTextPseudoStylesForEntityWithLayers(Registry& registry, Entity entity,
                                                const DocumentLayerOrder* layers,
                                                ParseWarningSink& warningSink) {
  const auto* baseStyle = registry.try_get<ComputedStyleComponent>(entity);
  if (!baseStyle || !baseStyle->style) {
    registry.remove<ComputedTextPseudoStylesComponent>(entity);
    return;
  }
  std::shared_ptr<const CustomPropertyMap> firstLineCustomProperties =
      baseStyle->style->customProperties;
  std::shared_ptr<const PropertyRegistry> firstLineRaw;
  auto firstLine = ComputePseudoElementProperties(
      registry, entity, entity, css::PseudoElementKind::FirstLine, *baseStyle->properties(),
      baseStyle->style->customProperties, layers, warningSink, &firstLineCustomProperties,
      &firstLineRaw);

  const Entity containerEntity = FindFirstLetterContainingEntity(registry, entity);
  const auto* containerStyle = registry.try_get<ComputedStyleComponent>(containerEntity);
  const ComputedStyleComponent& effectiveContainerStyle =
      (containerStyle && containerStyle->style) ? *containerStyle : *baseStyle;
  std::optional<PropertyRegistry> firstLetterBaseStorage;
  if (firstLine) {
    firstLetterBaseStorage.emplace(BuildPseudoInheritanceBase(
        registry, entity, containerEntity, *effectiveContainerStyle.properties(), *firstLine));
  }
  const PropertyRegistry& firstLetterBase =
      firstLetterBaseStorage ? *firstLetterBaseStorage : *effectiveContainerStyle.properties();
  std::shared_ptr<const CustomPropertyMap> firstLetterCustomProperties = firstLineCustomProperties;
  if (containerEntity != entity) {
    firstLetterCustomProperties = BuildFirstLetterCustomProperties(
        registry, entity, containerEntity, baseStyle->style->customProperties,
        firstLineCustomProperties, effectiveContainerStyle.style->customProperties, layers,
        warningSink);
  }
  std::shared_ptr<const PropertyRegistry> firstLetterRaw;
  auto firstLetter = ComputePseudoElementProperties(
      registry, entity, containerEntity, css::PseudoElementKind::FirstLetter, firstLetterBase,
      firstLetterCustomProperties, layers, warningSink, nullptr, &firstLetterRaw);
  if (firstLine || firstLetter) {
    registry.emplace_or_replace<ComputedTextPseudoStylesComponent>(
        entity,
        ComputedTextPseudoStylesComponent{std::move(firstLine), std::move(firstLetter),
                                          std::move(firstLineRaw), std::move(firstLetterRaw)});
  } else {
    registry.remove<ComputedTextPseudoStylesComponent>(entity);
  }
}

void ComputeAllTextPseudoStyles(Registry& registry, ParseWarningSink& warningSink) {
  if (!HasAnyPseudoElementRules(registry)) {
    registry.clear<ComputedTextPseudoStylesComponent>();
    return;
  }
  const auto layers = DocumentLayerOrder::Build(registry);
  const DocumentLayerOrder* activeLayers = layers.get();
  for (auto view = registry.view<const ElementTypeComponent, const ComputedStyleComponent>();
       const Entity entity : view) {
    if (view.get<const ElementTypeComponent>(entity).type() != ElementType::Text) {
      continue;
    }
    ComputeTextPseudoStylesForEntityWithLayers(registry, entity, activeLayers, warningSink);
  }
}

bool ResolveOccurrencePseudoVariables(
    Registry& registry, const PropertyRegistry& rawLayer,
    std::shared_ptr<const CustomPropertyMap>& currentCustomProperties,
    PropertyRegistry& outResolved) {
  if (!rawLayer.hasPendingVariableDeclarations() && !HasLocalCustomProperties(rawLayer)) {
    return false;
  }
  auto& styleBudget = GetStyleResourceBudget(registry);
  if (styleBudget.rejected()) {
    return false;
  }
  StyleCascadeMetrics& metrics = GetStyleCascadeMetrics(registry);
  ComputedStyle tempRecord;
  tempRecord.properties = rawLayer;
  tempRecord.customProperties = currentCustomProperties;
  ParseWarningSink localWarnings;
  if (!ResolvePseudoVariables(tempRecord, styleBudget, metrics, /*layers=*/nullptr,
                              localWarnings)) {
    return false;
  }
  currentCustomProperties = std::move(tempRecord.customProperties);
  outResolved = std::move(tempRecord.properties);
  return true;
}

template <typename PropType, std::size_t Index>
bool CanAdmitUnmaskedPseudoVar(const Registry& registry, Entity textRootEntity,
                               Entity spanSourceEntity, bool allowAllResolvedVars,
                               bool allowInheritedResolvedVars) {
  if (allowAllResolvedVars) {
    return true;
  }
  if (!allowInheritedResolvedVars || PropType::kCascadeMode == PropertyCascade::None) {
    return false;
  }
  return !DescendantSpecifiedPseudoProperty<PropType>(
      registry, textRootEntity, spanSourceEntity,
      [](const PropertyRegistry& props) -> const PropType& {
        return std::get<Index>(props.allProperties());
      });
}

void AccumulateOccurrencePseudoOpacity(const PropertyRegistry& activeLayer,
                                       const PropertyRegistry& merged,
                                       StyleSystem::OccurrencePseudoMetadata& outMeta) {
  if (!activeLayer.opacity.isSpecified()) {
    return;
  }
  Property<double, PropertyCascade::None> resolvedOpacity(
      "opacity", []() -> std::optional<double> { return 1.0; });
  bool anySet = false;
  CopyAllowedPseudoProperty(activeLayer.opacity, merged.opacity, resolvedOpacity, anySet);
  if (!anySet || !resolvedOpacity.get().has_value()) {
    return;
  }
  const double alpha = resolvedOpacity.get().value();
  outMeta.pseudoOpacity =
      outMeta.pseudoOpacity.has_value() ? (*outMeta.pseudoOpacity * alpha) : alpha;
}

void RecordOccurrencePseudoPaintOverrides(const PropertyRegistry& filtered,
                                          StyleSystem::OccurrencePseudoMetadata& outMeta) {
  if (filtered.fill.isSpecified()) {
    outMeta.overridesFill = true;
  }
  if (filtered.stroke.isSpecified()) {
    outMeta.overridesStroke = true;
  }
}

void ApplyRawPseudoLayerToOccurrence(
    Registry& registry, Entity textRootEntity, Entity spanSourceEntity, Entity styleEntity,
    const PropertyRegistry& rawLayer, const std::bitset<PropertyRegistry::numProperties()>& mask,
    bool allowAllResolvedVars, bool allowInheritedResolvedVars,
    std::shared_ptr<const CustomPropertyMap>& currentCustomProperties, PropertyRegistry& merged,
    StyleSystem::OccurrencePseudoMetadata* outMeta) {
  PropertyRegistry varResolved;
  const bool resolvedVars =
      ResolveOccurrencePseudoVariables(registry, rawLayer, currentCustomProperties, varResolved);
  const PropertyRegistry& activeLayer = resolvedVars ? varResolved : rawLayer;
  if (outMeta != nullptr) {
    AccumulateOccurrencePseudoOpacity(activeLayer, merged, *outMeta);
  }

  PropertyRegistry filtered;
  bool anySet = false;
  const auto& allowedMask = AllowedTextPseudoPropertyMask();
  const auto rawTuple = activeLayer.allProperties();
  const auto baseTuple = merged.allProperties();
  auto dstTuple = filtered.allPropertiesMutable();
  PropertyRegistry::forEachProperty<0, PropertyRegistry::numProperties()>([&](auto index) {
    if (!allowedMask.test(index.value)) {
      return;
    }
    using PropType = std::decay_t<decltype(std::get<index.value>(rawTuple))>;
    const bool admit = mask.test(index.value) ||
                       (resolvedVars && CanAdmitUnmaskedPseudoVar<PropType, index.value>(
                                            registry, textRootEntity, spanSourceEntity,
                                            allowAllResolvedVars, allowInheritedResolvedVars));
    if (admit) {
      CopyAllowedPseudoProperty(std::get<index.value>(rawTuple), std::get<index.value>(baseTuple),
                                std::get<index.value>(dstTuple), anySet);
    }
  });
  if (!anySet) {
    return;
  }
  if (outMeta != nullptr) {
    RecordOccurrencePseudoPaintOverrides(filtered, *outMeta);
  }
  ResolvePseudoRelativeFontProperties(registry, styleEntity, merged, filtered);
  const auto resolvedTuple = filtered.allProperties();
  auto mergedTuple = merged.allPropertiesMutable();
  PropertyRegistry::forEachProperty<0, PropertyRegistry::numProperties()>([&](auto index) {
    if (std::get<index.value>(resolvedTuple).isSpecified()) {
      std::get<index.value>(mergedTuple) = std::get<index.value>(resolvedTuple);
    }
  });
}

}  // namespace

void StyleSystem::computeTextPseudoStylesForEntity(Registry& registry, Entity entity,
                                                   ParseWarningSink& warningSink) const {
  if (!HasAnyPseudoElementRules(registry)) {
    registry.remove<ComputedTextPseudoStylesComponent>(entity);
    return;
  }
  const auto layers = DocumentLayerOrder::Build(registry);
  ComputeTextPseudoStylesForEntityWithLayers(registry, entity, layers.get(), warningSink);
}

PropertyRegistry StyleSystem::resolveOccurrencePseudoStyle(
    Registry& registry, Entity textRootEntity, Entity spanSourceEntity, Entity styleEntity,
    const PropertyRegistry& occurrenceStyle, bool hasFirstLine, bool hasFirstLetter,
    const std::bitset<PropertyRegistry::numProperties()>& firstLineMask,
    const std::bitset<PropertyRegistry::numProperties()>& firstLetterMask,
    OccurrencePseudoMetadata* outMeta) {
  if (outMeta != nullptr) {
    *outMeta = OccurrencePseudoMetadata{};
  }
  PropertyRegistry merged = occurrenceStyle;
  if (GetStyleResourceBudget(registry).rejected()) {
    return merged;
  }
  const auto* pseudo = registry.try_get<ComputedTextPseudoStylesComponent>(textRootEntity);
  if (!pseudo) {
    return merged;
  }
  const auto* occStyle = registry.try_get<ComputedStyleComponent>(styleEntity);
  std::shared_ptr<const CustomPropertyMap> currentCustomProperties =
      (occStyle && occStyle->style) ? occStyle->style->customProperties : nullptr;
  const bool isRootSpan = spanSourceEntity == textRootEntity;
  if (hasFirstLine && pseudo->firstLineRaw) {
    ApplyRawPseudoLayerToOccurrence(registry, textRootEntity, spanSourceEntity, styleEntity,
                                    *pseudo->firstLineRaw, firstLineMask,
                                    /*allowAllResolvedVars=*/isRootSpan,
                                    /*allowInheritedResolvedVars=*/!isRootSpan,
                                    currentCustomProperties, merged, outMeta);
  }
  if (hasFirstLetter && pseudo->firstLetterRaw) {
    ApplyRawPseudoLayerToOccurrence(registry, textRootEntity, spanSourceEntity, styleEntity,
                                    *pseudo->firstLetterRaw, firstLetterMask,
                                    /*allowAllResolvedVars=*/true,
                                    /*allowInheritedResolvedVars=*/true, currentCustomProperties,
                                    merged, outMeta);
  }
  return merged;
}

void StyleSystem::computeAllStyles(Registry& registry, ParseWarningSink& warningSink,
                                   FullRestyle fullRestyle, StylePassScheduler scheduler) {
  if (!registry.ctx().contains<FontMetricFontSizeState>()) {
    registry.ctx().emplace<FontMetricFontSizeState>();
  }
  if (!registry.ctx().contains<ViewportFontSizeState>()) {
    registry.ctx().emplace<ViewportFontSizeState>();
  }
  StyleCascadeMetrics& metrics = GetStyleCascadeMetrics(registry);
  const StyleTimeScope timeScope(metrics);
  auto& styleBudget = GetStyleResourceBudget(registry);
  styleBudget.reset();
  const PassRejectionCount rejectionCount(styleBudget, metrics.counters);
  const auto* renderState = registry.ctx().find<RenderTreeState>();
  const bool hasBeenBuilt = renderState != nullptr && renderState->hasBeenBuilt;
  const bool needsFullStyleRecompute =
      renderState != nullptr && renderState->needsFullStyleRecompute;
  const bool hasDirtyEntities = !registry.view<DirtyFlagsComponent>().empty();

  // Selective pass: recompute only the entities flagged dirty. This depends on a two-part
  // invariant that mutation hooks must uphold together, because either half alone is inert:
  //
  //   1. The entity's cached ComputedStyleComponent must have been removed. computeStyle() is
  //      memoized (see computePropertiesInto, which returns early once `style` is set), so
  //      a Style dirty flag on an entity whose cached style is still populated does nothing.
  //   2. The entity must be flagged DirtyFlagsComponent::Style. Removing the cached style without
  //      flagging it leaves the entity with no computed style at all, which later passes that
  //      walk ComputedStyleComponent would then skip or dereference.
  //
  // Writers that cannot bound the affected entities, such as stylesheet or structural edits,
  // instead request RenderTreeState::needsFullStyleRecompute.
  if (hasBeenBuilt && hasDirtyEntities && !needsFullStyleRecompute) {
    computeDirtyStyles(registry, warningSink, scheduler);
  } else {
    if (hasBeenBuilt && needsFullStyleRecompute &&
        fullRestyle == FullRestyle::DiscardAndRecompute) {
      discardComputedStylesForFullRestyle(registry);
    }
    computeMissingStyles(registry, warningSink, scheduler);
  }

  ComputeAllTextPseudoStyles(registry, warningSink);
  synchronizeDocumentFontFaces(registry);
}

void StyleSystem::computeDirtyStyles(Registry& registry, ParseWarningSink& warningSink,
                                     StylePassScheduler scheduler) {
  if (scheduler.tryCompute(registry, warningSink, StylePassSelection::Dirty)) {
    return;
  }
  SerialCascade cascade(registry, warningSink, nullptr, true, true);
  for (auto entity : registry.view<DirtyFlagsComponent>()) {
    if (!registry.get<DirtyFlagsComponent>(entity).test(DirtyFlagsComponent::Style)) {
      continue;
    }

    cascade.compute(entity);
  }
}

void StyleSystem::computeMissingStyles(Registry& registry, ParseWarningSink& warningSink,
                                       StylePassScheduler scheduler) {
  // Create placeholder ComputedStyleComponents for all elements in the range, since creating
  // computed style components also creates the parents, and we can't modify the component list
  // while iterating it.
  auto view = registry.view<donner::components::TreeComponent>();
  for (auto entity : view) {
    std::ignore = registry.get_or_emplace<ComputedStyleComponent>(entity);
  }

  if (scheduler.tryCompute(registry, warningSink, StylePassSelection::Missing)) {
    return;
  }
  SerialCascade cascade(registry, warningSink, nullptr, true, true);
  // Compute the styles for all elements; computeStyle returns early for computed ones.
  for (auto entity : view) {
    cascade.compute(entity);
  }
}

void StyleSystem::discardComputedStyles(Registry& registry) {
  if (const auto* fsState = registry.ctx().find<FontMetricFontSizeState>()) {
    fsState->present.store(false, std::memory_order_relaxed);
  }
  if (const auto* viewportState = registry.ctx().find<ViewportFontSizeState>()) {
    viewportState->present.store(false, std::memory_order_relaxed);
    viewportState->needsOwnerReplay.store(false, std::memory_order_relaxed);
  }
  registry.clear<ComputedTextPseudoStylesComponent>();
  MatchedPropertiesCache::discardComputedStyles(registry);
}

bool StyleSystem::invalidateFontMetricStyles(Registry& registry) {
  const auto* state = registry.ctx().find<FontMetricFontSizeState>();
  if (!state || !state->present.load(std::memory_order_relaxed)) {
    return false;
  }
  // A partial rebuild can enter here with only one dirty element. Once every style is
  // discarded, recomputing just that element would leave its clean siblings without styles.
  if (auto* renderState = registry.ctx().find<RenderTreeState>()) {
    renderState->requestFullStyleRecompute();
  }
  discardComputedStyles(registry);
  return true;
}

void StyleSystem::preparePendingStylesForPublicQuery(Registry& registry) {
  auto* state = registry.ctx().find<RenderTreeState>();
  if (!state || !state->needsFullStyleRecompute || state->preRenderStylesCurrent) {
    return;
  }
  if (registry.view<const ComputedStyleComponent>().empty()) {
    state->preRenderStylesCurrent = true;
    return;
  }
  discardComputedStyles(registry);
  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  StyleSystem().computeAllStyles(registry, disabledSink);
  state->preRenderStylesCurrent = true;
  state->preRenderLayoutCurrent = false;
  state->preRenderGeometryCurrent = false;
  state->preRenderTextGeometryCurrent = false;
}

void StyleSystem::discardComputedStylesForFullRestyle(Registry& registry) {
  StyleCascadeMetrics& metrics = GetStyleCascadeMetrics(registry);
  const StyleTimeScope timeScope(metrics);
  ++metrics.counters.fullClears;
  discardComputedStyles(registry);
}

void StyleSystem::computeStylesFor(Registry& registry, std::span<const Entity> entities,
                                   ParseWarningSink& warningSink) {
  SerialCascade cascade(registry, warningSink, nullptr, true, true);
  const StyleTimeScope timeScope(GetStyleCascadeMetrics(registry));
  for (Entity entity : entities) {
    cascade.compute(entity);
  }
}

bool StyleSystem::anyStylesheetUsesAttributeInSelector(Registry& registry,
                                                       std::string_view localName) const {
  for (auto view = registry.view<StylesheetComponent>(); auto stylesheetEntity : view) {
    const auto& sheet = view.get<StylesheetComponent>(stylesheetEntity);
    if (!sheet.isDocumentLinkedStylesheet && !HasSvgNamespace(registry, stylesheetEntity)) {
      continue;
    }
    // The UA stylesheet's `a:link, a:visited` rule only depends on `href` for `<a>` elements,
    // whose attribute writes already request a full style recompute; `<use>` retargeting does not.
    if (sheet.isUserAgentStylesheet && localName == "href") {
      continue;
    }
    if (sheet.usesAttributeInSelector(localName)) {
      return true;
    }
  }

  return false;
}

namespace {

bool RequiresFullStyleBudgetReplay(const Registry& registry) {
  const auto* budget = registry.ctx().find<StyleResourceBudget>();
  const auto* metrics = registry.ctx().find<StyleCascadeMetrics>();
  return (budget && (budget->rejected() || budget->limits() != StyleResourceBudget::Limits())) ||
         (metrics && metrics->counters.budgetRejections != 0);
}

}  // namespace

bool StyleSystem::computeEditedFrameStyles(Registry& registry, ParseWarningSink& warnings,
                                           StylePassScheduler scheduler,
                                           RenderTreeState::ComputeFrameStyles compute) {
  auto tentative = warnings.remainingAllowance();
  const auto rejected = [](const Registry& current) {
    return current.ctx().get<StyleResourceBudget>().rejected();
  };
  if (!compute(registry, tentative, scheduler, rejected)) {
    return false;
  }
  warnings.merge(std::move(tentative));
  return true;
}

namespace {

bool CanScanStylesheetEdit(const Registry& registry, const RenderTreeState* state,
                           std::size_t removedCount, std::size_t addedCount) {
  constexpr std::size_t kMaximumRulesPerEdit = 32;
  return state && state->hasBeenBuilt && !state->needsFullRebuild &&
         !state->needsFullStyleRecompute && !RequiresFullStyleBudgetReplay(registry) &&
         removedCount <= kMaximumRulesPerEdit && addedCount <= kMaximumRulesPerEdit &&
         registry.view<const donner::components::TreeComponent>().size() <=
             StyleSystem::PreparedBatch::kMaximumElements;
}

bool NeedsRuleEditProbe(const Registry& registry, Entity entity) {
  if (registry.all_of<ComputedStyleComponent>(entity)) {
    return true;
  }
  // A prior live edit can remove the computed record before the next frame.
  const auto* dirty = registry.try_get<DirtyFlagsComponent>(entity);
  return dirty && dirty->test(DirtyFlagsComponent::Style);
}

bool MatchChangedRules(const Registry& registry, std::span<const css::SelectorRule> rules,
                       StyleResourceBudget& budget, std::vector<Entity>& matches) {
  if (rules.empty()) {
    return true;
  }
  const RuleIndex index(rules);
  if (index.hasPseudoElementRules()) {
    // Pseudo-element rules affect span splitting, pseudo style components, and offscreen
    // pseudo-pattern branches beyond ordinary element styles; fall back to full invalidation.
    return false;
  }
  std::vector<std::uint32_t> candidates;
  for (const Entity entity : registry.view<const donner::components::TreeComponent>()) {
    if (!NeedsRuleEditProbe(registry, entity)) {
      continue;
    }
    const Entity source = StyleDataEntity(registry, entity);
    if (!IsSelectorElement(registry, source)) {
      continue;
    }
    const RuleIndexElementView keys(registry, entity, source);
    CollectCandidateRules(rules, index, keys, false, candidates);
    const ShadowedElementAdapter adapter(registry, entity, source);
    for (const auto candidate : candidates) {
      if (!budget.reserveRuleElementMatch()) {
        return false;
      }
      if (MatchSelectorRule(rules[candidate], adapter, &budget.selectorTraversal())) {
        matches.push_back(entity);
        break;
      }
      if (budget.rejected()) {
        return false;
      }
    }
  }
  return true;
}

bool CrossesStyleEditBoundary(const Registry& registry, Entity entity) {
  using Tree = donner::components::TreeComponent;
  for (Entity current = entity; current != entt::null;
       current = registry.get<Tree>(current).parent()) {
    const Entity source = StyleDataEntity(registry, current);
    if (StyleSystem::isStyleEditSubtreeBoundary(registry, source) ||
        registry.all_of<ExternalUseComponent>(source)) {
      return true;
    }
  }
  return false;
}

bool ExpandChangedStyleSubtrees(Registry& registry, std::vector<Entity>& affected) {
  using Tree = donner::components::TreeComponent;
  entt::sparse_set seen;
  std::erase_if(affected, [&](Entity entity) {
    if (seen.contains(entity)) {
      return true;
    }
    std::ignore = seen.push(entity);
    return false;
  });
  if (std::ranges::any_of(
          affected, [&](Entity entity) { return CrossesStyleEditBoundary(registry, entity); })) {
    return false;
  }
  for (std::size_t i = 0; i < affected.size(); ++i) {
    const Entity entity = affected[i];
    const Entity source = StyleDataEntity(registry, entity);
    if (StyleSystem::isStyleEditSubtreeBoundary(registry, source)) {
      return false;
    }
    for (Entity child = registry.get<Tree>(entity).firstChild(); child != entt::null;
         child = registry.get<Tree>(child).nextSibling()) {
      if (!seen.contains(child)) {
        std::ignore = seen.push(child);
        affected.push_back(child);
      }
    }
  }
  return ShadowTreeSystem::appendStyleOccurrences(registry, affected);
}

}  // namespace

void StyleSystem::markEditedStyleTargets(Registry& registry, std::span<const Entity> affected,
                                         ApplyRetainedStyle applyRetained) {
  if (affected.empty()) {
    return;
  }
  auto& state = registry.ctx().get<RenderTreeState>();
  std::vector<uint32_t> oldOrder;
  oldOrder.reserve(affected.size());
  for (Entity entity : affected) {
    const auto order = StyleSystem::retainedStyleOrder(registry, entity);
    if (!order) {
      break;
    }
    oldOrder.push_back(*order);
  }
  const bool retainable = applyRetained && oldOrder.size() == affected.size();
  if (retainable) {
    state.applyLiveStyleUpdate = applyRetained;
  } else {
    // Sizes and transforms in em follow the font size, also those of descendants. A query before
    // the next frame must not answer from the last one.
    state.preRenderLayoutCurrent = false;
  }
  constexpr uint16_t kNarrowed = DirtyFlagsComponent::Style | DirtyFlagsComponent::RenderInstance |
                                 DirtyFlagsComponent::NarrowedStyle;
  const uint16_t flags = retainable ? kNarrowed : DirtyFlagsComponent::StyleCascade;
  for (std::size_t i = 0; i < affected.size(); ++i) {
    const EntityHandle node(registry, affected[i]);
    StyleSystem().invalidateComputed(node);
    node.remove<ComputedStopComponent>();
    if (retainable) {
      // The other layout stays. The retained frame computes these again, a query before it too.
      node.remove<ComputedAbsoluteTransformComponent, ComputedSizedElementComponent>();
    }
    auto& dirty = node.get_or_emplace<DirtyFlagsComponent>();
    // A computed-style read between edits can materialize the intermediate style.
    // Compare against the last prepared frame's order, recorded by the first edit.
    if (retainable && !dirty.test(DirtyFlagsComponent::NarrowedStyle)) {
      dirty.narrowedStyleOrder = oldOrder[i];
    }
    dirty.mark(flags);
  }
  state.computeEditedFrameStyles = StyleSystem::computeEditedFrameStyles;
}

bool StyleSystem::invalidateStylesheetRules(Registry& registry,
                                            std::span<const css::SelectorRule> removed,
                                            std::span<const css::SelectorRule> added,
                                            ApplyRetainedStyle applyRetained) {
  auto* state = registry.ctx().find<RenderTreeState>();
  if (!CanScanStylesheetEdit(registry, state, removed.size(), added.size())) {
    return false;
  }
  const auto* existing = registry.ctx().find<StyleResourceBudget>();
  StyleResourceBudget::Limits scanLimits =
      existing ? existing->limits() : StyleResourceBudget::Limits();
  if (const auto* testing = registry.ctx().find<StylesheetEditScanLimitsForTesting>()) {
    scanLimits.ruleElementMatches =
        std::min(scanLimits.ruleElementMatches, testing->ruleElementMatches);
  }
  StyleResourceBudget scan(scanLimits);
  std::vector<Entity> affected;
  if (!MatchChangedRules(registry, removed, scan, affected) ||
      !MatchChangedRules(registry, added, scan, affected) ||
      !ExpandChangedStyleSubtrees(registry, affected)) {
    return false;
  }
  if (auto* cache = registry.ctx().find<MatchedPropertiesCache>()) {
    cache->clear();
  }
  markEditedStyleTargets(registry, affected, applyRetained);
  return true;
}

std::uint8_t StyleSystem::styleEditDependencies(const Registry& registry,
                                                std::string_view attribute,
                                                std::span<const std::string_view> changedClasses) {
  if (RequiresFullStyleBudgetReplay(registry)) {
    // Prior refusals can leave fallback values. A custom budget can also change admission order
    // during a narrow pass even when the previous full pass succeeded.
    return SelectorDependency::Ancestors;
  }
  std::uint8_t relations = 0;
  for (auto view = registry.view<const StylesheetComponent>(); auto entity : view) {
    const auto& sheet = view.get<const StylesheetComponent>(entity);
    if ((!sheet.isDocumentLinkedStylesheet && !HasSvgNamespace(registry, entity)) ||
        !sheet.isActive()) {
      continue;
    }
    const auto& summary = sheet.dependencySummary;
    if (summary.usesHas() || summary.usesAnyAttributeName()) {
      return SelectorDependency::Ancestors;
    }
    if (!attribute.empty()) {
      relations |= summary.attributeDependency(attribute);
    }
    for (std::string_view name : changedClasses) {
      relations |= summary.classDependency(name);
    }
  }
  return relations;
}

bool StyleSystem::isStyleEditSubtreeBoundary(const Registry& registry, Entity entity) {
  static constexpr auto boundaries = [] {
    std::array<bool, kElementTypeCount> result{};
    for (ElementType type :
         {ElementType::ClipPath, ElementType::Filter, ElementType::LinearGradient,
          ElementType::Marker, ElementType::Mask, ElementType::Pattern, ElementType::RadialGradient,
          ElementType::Stop, ElementType::Text, ElementType::TextPath, ElementType::TSpan}) {
      result[static_cast<std::size_t>(type)] = true;
    }
    return result;
  }();
  const auto* type = registry.try_get<ElementTypeComponent>(entity);
  return type && type->inSvgNamespace() && boundaries[static_cast<std::size_t>(type->type())];
}

namespace {

bool StyleEditTouchesNonlocalSource(const Registry& registry, Entity entity) {
  using Tree = donner::components::TreeComponent;
  for (Entity current = entity; current != entt::null;
       current = registry.get<Tree>(current).parent()) {
    const Entity source = StyleDataEntity(registry, current);
    const auto* type = registry.try_get<ElementTypeComponent>(source);
    if (StyleSystem::isStyleEditSubtreeBoundary(registry, source) ||
        (type && type->type() == ElementType::Symbol) ||
        registry.all_of<ExternalUseComponent>(source)) {
      return true;
    }
  }
  return false;
}

bool HasLocalDeferredStyleGeometry(const PropertyRegistry& style, ElementType type) {
  if (type == ElementType::SVG || (type == ElementType::Use && !style.unparsedProperties.empty())) {
    return false;
  }
  constexpr std::string_view kGeometryNames[] = {"d", "width", "height", "x",  "y",  "cx", "cy",
                                                 "r", "rx",    "ry",     "x1", "x2", "y1", "y2"};
  return std::ranges::all_of(style.unparsedProperties, [&](const auto& entry) {
    return std::ranges::find(kGeometryNames, std::string_view(entry.first)) !=
           std::end(kGeometryNames);
  });
}

bool HasLocalStyleTransform(const PropertyRegistry& style) {
  const auto origin = style.transformOrigin.get();
  // The SVG user-agent sheet explicitly sets 0 0. Units do not change a zero-length origin.
  return origin && origin->x.value == 0 && origin->y.value == 0 &&
         style.transformBox.get() == TransformBox::ViewBox &&
         style.vectorEffect.get() == VectorEffect::None && style.isolation.get() == Isolation::Auto;
}

bool HasLocalStylePaint(const PropertyRegistry& style) {
  const auto localPaint = [](const auto& paint) {
    return !paint || paint->template is<PaintServer::None>() ||
           paint->template is<PaintServer::Solid>();
  };
  return localPaint(style.fill.get()) && localPaint(style.stroke.get());
}

bool HasStyleResourceEffects(const PropertyRegistry& style) {
  return style.clipPath.get() || style.mask.get() || style.markerStart.get() ||
         style.markerMid.get() || style.markerEnd.get() ||
         (style.filter.value && !style.filter.value->empty());
}

}  // namespace

std::optional<uint32_t> StyleSystem::retainedStyleOrder(const Registry& registry, Entity entity) {
  const auto* computed = registry.try_get<ComputedStyleComponent>(entity);
  if (!computed || !computed->style || computed->externalFill || computed->externalStroke ||
      StyleEditTouchesNonlocalSource(registry, entity)) {
    return std::nullopt;
  }

  const auto& style = *computed->properties();
  const auto* type = registry.try_get<ElementTypeComponent>(StyleDataEntity(registry, entity));
  if (!HasLocalDeferredStyleGeometry(style, type ? type->type() : ElementType::Unknown) ||
      !HasLocalStyleTransform(style) || !HasLocalStylePaint(style) ||
      HasStyleResourceEffects(style)) {
    return std::nullopt;
  }

  // Compare order and visibility inputs without retaining the old computed style.
  return static_cast<uint32_t>(*style.display.get()) |
         (static_cast<uint32_t>(*style.visibility.get()) << 8) |
         (static_cast<uint32_t>(*style.overflow.get()) << 16) |
         (static_cast<uint32_t>(*style.mixBlendMode.get()) << 24);
}

void StyleSystem::invalidateComputed(EntityHandle handle) {
  handle.remove<ComputedStyleComponent>();
}

void StyleSystem::invalidateForInteractiveStateChange(EntityHandle handle) {
  if (!handle) {
    return;
  }
  Registry& registry = *handle.registry();
  discardComputedStyles(registry);
  if (auto* renderState = registry.ctx().find<RenderTreeState>()) {
    renderState->requestFullStyleRecompute();
  }
}

void StyleSystem::invalidateAll(EntityHandle handle) {
  invalidateComputed(handle);
  // TODO: Reparse attributes.
}

}  // namespace donner::svg::components

#if defined(DONNER_APPLE_STYLE_SYSTEM_MINSIZE)
#pragma clang attribute pop
#undef DONNER_APPLE_STYLE_SYSTEM_MINSIZE
#endif
