#include "donner/svg/components/filter/FilterSystem.h"

#include <array>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "donner/base/xml/components/TreeComponent.h"
#include "donner/css/parser/ColorParser.h"
#include "donner/svg/components/DocumentResourceFamilyBudget.h"
#include "donner/svg/components/ElementTypeComponent.h"
#include "donner/svg/components/IdComponent.h"
#include "donner/svg/components/PreserveAspectRatioComponent.h"
#include "donner/svg/components/ReferenceResolutionBudget.h"
#include "donner/svg/components/animation/AnimatedValuesComponent.h"
#include "donner/svg/components/filter/ComputedFilterResourceBudget.h"
#include "donner/svg/components/filter/FilterPrimitiveComponent.h"
#include "donner/svg/components/resources/ImageComponent.h"
#include "donner/svg/components/style/ComputedStyleComponent.h"
#include "donner/svg/core/ImageRendering.h"
#include "donner/svg/graph/RecursionGuard.h"
#include "donner/svg/graph/Reference.h"
#include "donner/svg/properties/PropertyParsing.h"

namespace donner::svg::components {

namespace {

struct ComputedFilterBudgetListenerInstalled {};

void OnComputedFilterDestroyed(Registry& registry, Entity entity) {
  if (auto* budget = registry.ctx().find<ComputedFilterResourceBudget>()) {
    budget->release(entity);
  }
}

ReferenceResolutionBudget& GetReferenceResolutionBudget(Registry& registry) {
  if (!registry.ctx().contains<ReferenceResolutionBudget>()) {
    registry.ctx().emplace<ReferenceResolutionBudget>();
  }
  return registry.ctx().get<ReferenceResolutionBudget>();
}

ComputedFilterResourceBudget& GetComputedFilterResourceBudget(Registry& registry) {
  if (!registry.ctx().contains<ComputedFilterResourceBudget>()) {
    std::shared_ptr<DocumentResourceFamilyBudget> family;
    if (const auto* context = registry.ctx().find<DocumentResourceFamilyContext>()) {
      family = context->budget;
    }
    registry.ctx().emplace<ComputedFilterResourceBudget>(std::move(family));
  }
  if (!registry.ctx().contains<ComputedFilterBudgetListenerInstalled>()) {
    registry.ctx().emplace<ComputedFilterBudgetListenerInstalled>();
    static_cast<void>(registry.storage<ComputedFilterComponent>());
    registry.on_destroy<ComputedFilterComponent>().connect<&OnComputedFilterDestroyed>();
  }
  return registry.ctx().get<ComputedFilterResourceBudget>();
}

bool AddRetainedBytes(std::size_t& total, std::size_t additional) {
  if (additional > std::numeric_limits<std::size_t>::max() - total) {
    return false;
  }
  total += additional;
  return true;
}

bool AddRetainedProduct(std::size_t& total, std::size_t count, std::size_t elementSize) {
  if (elementSize != 0 && count > std::numeric_limits<std::size_t>::max() / elementSize) {
    return false;
  }
  return AddRetainedBytes(total, count * elementSize);
}

bool AddAnimatedRegionRetainedBytes(std::size_t& bytes, const FilterNode& node) {
  for (const auto& recipe : node.animatedRegion) {
    if (recipe && !AddRetainedBytes(bytes, recipe->retainedBytes)) {
      return false;
    }
  }
  return true;
}

bool AddFilterInputRetainedBytes(std::size_t& bytes, const FilterNode& node) {
  if (!AddRetainedProduct(bytes, node.inputs.capacity(), sizeof(FilterInput)) ||
      !AddRetainedBytes(bytes,
                        static_cast<std::size_t>(FilterPrimitivePayloadBytes(node.primitive)))) {
    return false;
  }
  for (const FilterInput& input : node.inputs) {
    const auto* named = std::get_if<FilterInput::Named>(&input.value);
    if (named && !AddRetainedBytes(bytes, named->name.size())) {
      return false;
    }
  }
  return true;
}

bool AddFilterImageRetainedBytes(std::size_t& bytes, const FilterNode& node) {
  const auto* image = std::get_if<filter_primitive::Image>(&node.primitive);
  if (!image) {
    return true;
  }
  return AddRetainedBytes(bytes, image->href.size()) &&
         AddRetainedBytes(bytes, image->fragmentId.size());
}

bool AddFilterNodeRetainedBytes(std::size_t& bytes, const FilterNode& node) {
  if (!AddAnimatedRegionRetainedBytes(bytes, node) || !AddFilterInputRetainedBytes(bytes, node)) {
    return false;
  }
  if (node.result && !AddRetainedBytes(bytes, node.result->size())) {
    return false;
  }
  return AddFilterImageRetainedBytes(bytes, node);
}

std::optional<std::size_t> ComputedFilterRetainedBytes(
    const FilterGraph& graph, const std::vector<FilterEffect>& effectChain) {
  std::size_t bytes = sizeof(ComputedFilterComponent);
  if (!AddRetainedProduct(bytes, effectChain.capacity(), sizeof(FilterEffect)) ||
      !AddRetainedProduct(bytes, graph.nodes.capacity(), sizeof(FilterNode))) {
    return std::nullopt;
  }
  for (const FilterNode& node : graph.nodes) {
    if (!AddFilterNodeRetainedBytes(bytes, node)) {
      return std::nullopt;
    }
  }
  return bytes;
}

void RemoveComputedFilter(EntityHandle handle) {
  GetComputedFilterResourceBudget(*handle.registry());
  handle.remove<ComputedFilterComponent>();
}

/// Parse the `in` attribute from a FilterPrimitiveComponent into a FilterInput.
FilterInput toFilterInput(const FilterPrimitiveComponent& primitive) {
  if (!primitive.in.has_value()) {
    return FilterInput{FilterInput::Previous{}};
  }
  return primitive.in.value();
}

/// Convert optional `in2` to a FilterInput (defaults to Previous).
FilterInput toFilterInput2(const FilterPrimitiveComponent& primitive) {
  if (!primitive.in2.has_value()) {
    return FilterInput{FilterInput::Previous{}};
  }
  return primitive.in2.value();
}

/// Populate the common FilterNode fields from the primitive's standard attributes.
/// For single-input primitives.
FilterNode makeFilterNode(FilterPrimitive primitive, const FilterPrimitiveComponent& attrs,
                          std::optional<ColorInterpolationFilters> cif = std::nullopt) {
  FilterNode node;
  node.primitive = std::move(primitive);
  node.inputs.push_back(toFilterInput(attrs));
  node.result = attrs.result;
  node.x = attrs.x;
  node.y = attrs.y;
  node.width = attrs.width;
  node.height = attrs.height;
  node.colorInterpolationFilters = cif;
  return node;
}

/// Populate the common FilterNode fields for two-input primitives (in + in2).
FilterNode makeFilterNode2(FilterPrimitive primitive, const FilterPrimitiveComponent& attrs,
                           std::optional<ColorInterpolationFilters> cif = std::nullopt) {
  FilterNode node;
  node.primitive = std::move(primitive);
  node.inputs.push_back(toFilterInput(attrs));
  node.inputs.push_back(toFilterInput2(attrs));
  node.result = attrs.result;
  node.x = attrs.x;
  node.y = attrs.y;
  node.width = attrs.width;
  node.height = attrs.height;
  node.colorInterpolationFilters = cif;
  return node;
}

/// Apply canonical flood opacity, or parse the declaration of a manually constructed style.
/// @param opacity Destination property. @param style Source style. @param warnings Parse
/// diagnostics.
void ApplyFloodOpacity(Property<double>& opacity, const ComputedStyleComponent& style,
                       ParseWarningSink& warnings) {
  if (style.resourceOpacities()) {
    opacity.set(style.resourceOpacities()->floodOpacity,
                style.resourceOpacities()->floodSpecificity);
    return;
  }
  if (!style.properties()) {
    return;
  }
  const auto found = style.properties()->unparsedProperties.find(RcString("flood-opacity"));
  if (found == style.properties()->unparsedProperties.end()) {
    return;
  }
  const auto params =
      parser::PropertyParseFnParams::Create(found->second.declaration, found->second.specificity,
                                            parser::PropertyParseBehavior::AllowUserUnits);
  if (auto error = Parse(
          params,
          [](const parser::PropertyParseFnParams& input) {
            return parser::ParseAlphaValue(input.components());
          },
          &opacity)) {
    warnings.add(std::move(*error));
  }
}

template <typename Component>
void ApplyFloodStyle(Component& properties, const ComputedStyleComponent& style,
                     ParseWarningSink& warnings) {
  ApplyFloodOpacity(properties.floodOpacity, style, warnings);
  if (!style.properties()) {
    return;
  }
  const auto& color = style.properties()->floodColor;
  if (color.isSpecified() && color.specificity >= properties.floodColor.specificity) {
    properties.floodColor = color;
  }
  if (properties.floodColor.isSpecified() && properties.floodColor.get().value().isCurrentColor()) {
    const auto& currentColor = style.properties()->color;
    properties.floodColor.set(currentColor.get().value(), currentColor.specificity);
  }
}

template <typename Component>
filter_primitive::Flood ResolveFloodPaint(const Registry& registry, Entity entity,
                                          Component properties, ParseWarningSink& warnings) {
  if (const auto* style = registry.try_get<ComputedStyleComponent>(entity)) {
    ApplyFloodStyle(properties, *style, warnings);
  }
  filter_primitive::Flood result;
  if (properties.floodColor.isSpecified()) {
    result.floodColor = properties.floodColor.get().value();
  }
  if (properties.floodOpacity.isSpecified()) {
    result.floodOpacity = properties.floodOpacity.get().value();
  }
  return result;
}

/// Resolve lighting-color from component and computed-style values in cascade priority order.
template <typename LightingComponent>
css::Color resolveLightingColor(const Registry& registry, entt::entity cur,
                                ParseWarningSink& warningSink) {
  Property<css::Color> lightingColor{"lighting-color", []() -> std::optional<css::Color> {
                                       return css::Color(css::RGBA(0xFF, 0xFF, 0xFF, 0xFF));
                                     }};
  if (const auto* comp = registry.try_get<LightingComponent>(cur)) {
    lightingColor = comp->lightingColor;
  }

  // Overlay computed CSS properties (from attributes, inline styles, or stylesheet rules).
  if (const auto* style = registry.try_get<ComputedStyleComponent>(cur)) {
    if (style->properties()) {
      const auto& computedColor = style->properties()->lightingColor;
      if (computedColor.isSpecified() && computedColor.specificity >= lightingColor.specificity) {
        lightingColor = computedColor;
      }
      for (const auto& [name, unparsedProperty] : style->properties()->unparsedProperties) {
        if (name == "lighting-color") {
          const parser::PropertyParseFnParams params = parser::PropertyParseFnParams::Create(
              unparsedProperty.declaration, unparsedProperty.specificity,
              parser::PropertyParseBehavior::AllowUserUnits);

          if (auto maybeError = Parse(
                  params,
                  [](const parser::PropertyParseFnParams& params) {
                    return css::parser::ColorParser::Parse(params.components());
                  },
                  &lightingColor)) {
            warningSink.add(std::move(maybeError.value()));
          }
        }
      }
    }

    // Resolve currentColor.
    if (lightingColor.isSpecified() && lightingColor.get().value().isCurrentColor()) {
      const auto& currentColor = style->properties()->color;
      lightingColor.set(currentColor.get().value(), currentColor.specificity);
    }
  }

  return lightingColor.get().value();
}

/// Resolve color-interpolation-filters on an individual filter primitive entity.
/// Returns the per-primitive value if explicitly set, or std::nullopt if the filter-level
/// default should be used.
std::optional<ColorInterpolationFilters> resolveColorInterpolationFilters(const Registry& registry,
                                                                          entt::entity cur) {
  if (const auto* style = registry.try_get<ComputedStyleComponent>(cur)) {
    if (style->properties() && style->properties()->colorInterpolationFilters.isSpecified()) {
      return style->properties()->colorInterpolationFilters.get().value();
    }
  }
  return std::nullopt;
}

template <typename Component>
const Component* ActiveFilterComponent(const Registry& registry, Entity entity) {
  return HasSvgNamespace(registry, entity) ? registry.try_get<Component>(entity) : nullptr;
}

bool hasFilterPrimitiveChildren(const Registry& registry, EntityHandle handle) {
  const auto& tree = handle.get<donner::components::TreeComponent>();
  for (auto cur = tree.firstChild(); cur != entt::null;
       cur = registry.get<donner::components::TreeComponent>(cur).nextSibling()) {
    if (HasSvgNamespace(registry, cur) &&
        registry.try_get<FilterPrimitiveComponent>(cur) != nullptr) {
      return true;
    }
  }

  return false;
}

std::vector<EntityHandle> getInheritanceChain(EntityHandle handle, ParseWarningSink& warningSink) {
  Registry& registry = *handle.registry();
  auto& budget = GetReferenceResolutionBudget(registry);

  std::vector<EntityHandle> inheritanceChain;
  inheritanceChain.push_back(handle);

  RecursionGuard guard;
  guard.add(handle);

  EntityHandle current = handle;
  while (const auto* filter = current.try_get<FilterComponent>()) {
    if (!filter->href.has_value()) {
      break;
    }
    const bool alreadyRejected = budget.stats(ReferenceResolutionBudget::Kind::Filter).rejected;
    if (!budget.reserve(ReferenceResolutionBudget::Kind::Filter, inheritanceChain.size())) {
      if (!alreadyRejected) {
        warningSink.add(ParseDiagnostic::Warning("Filter inheritance resource limit exceeded",
                                                 FileOffset::Offset(0)));
      }
      return {};
    }

    auto resolvedReference = filter->href->resolve(registry);
    if (!resolvedReference.has_value()) {
      ParseDiagnostic err;
      err.reason = "Filter element href=\"" + filter->href->href + "\" failed to resolve";
      warningSink.add(std::move(err));
      break;
    }

    EntityHandle target = resolvedReference->handle;
    if (!target.valid() || !target.all_of<FilterComponent>()) {
      ParseDiagnostic err;
      err.reason =
          "Filter element href=\"" + filter->href->href + "\" does not reference a <filter>";
      warningSink.add(std::move(err));
      break;
    }

    if (guard.hasRecursion(target)) {
      ParseDiagnostic err;
      err.reason = "Circular filter inheritance detected";
      warningSink.add(std::move(err));
      break;
    }

    inheritanceChain.push_back(target);
    guard.add(target);
    current = target;
  }

  return inheritanceChain;
}

/// Appends an feComponentTransfer node. @return False, appending nothing, when a channel table
/// exceeds \ref kMaximumFilterTableValues.
bool AppendComponentTransferNode(Registry& registry, Entity current, FilterGraph& graph,
                                 const FilterPrimitiveComponent& attributes,
                                 std::optional<ColorInterpolationFilters> colorInterpolation) {
  filter_primitive::ComponentTransfer primitive;
  const auto& tree = registry.get<donner::components::TreeComponent>(current);
  for (Entity child = tree.firstChild(); child != entt::null;
       child = registry.get<donner::components::TreeComponent>(child).nextSibling()) {
    const auto* authored = ActiveFilterComponent<FEFuncComponent>(registry, child);
    if (!authored) {
      continue;
    }
    using Animated = AnimatedFEFuncComponent;
    const auto* animated = registry.try_get<Animated>(child);
    const std::vector<double>& tableValues =
        PresentedField(authored->tableValues, animated, &Animated::tableValues);
    if (tableValues.size() > kMaximumFilterTableValues) {
      return false;
    }
    filter_primitive::ComponentTransfer::Func value;
    value.type = static_cast<filter_primitive::ComponentTransfer::FuncType>(
        PresentedField(authored->type, animated, &Animated::type));
    value.tableValues = tableValues;
    value.slope = PresentedField(authored->slope, animated, &Animated::slope);
    value.intercept = PresentedField(authored->intercept, animated, &Animated::intercept);
    value.amplitude = PresentedField(authored->amplitude, animated, &Animated::amplitude);
    value.exponent = PresentedField(authored->exponent, animated, &Animated::exponent);
    value.offset = PresentedField(authored->offset, animated, &Animated::offset);
    switch (authored->channel) {
      case FEFuncComponent::Channel::R: primitive.funcR = std::move(value); break;
      case FEFuncComponent::Channel::G: primitive.funcG = std::move(value); break;
      case FEFuncComponent::Channel::B: primitive.funcB = std::move(value); break;
      case FEFuncComponent::Channel::A: primitive.funcA = std::move(value); break;
    }
  }
  graph.nodes.push_back(makeFilterNode(std::move(primitive), attributes, colorInterpolation));
  return true;
}

/// Appends an feMerge node. @return False, appending nothing, when it has more than
/// \ref kMaximumFilterMergeInputs inputs.
bool AppendMergeNode(Registry& registry, Entity current, FilterGraph& graph,
                     const FilterPrimitiveComponent& attributes,
                     std::optional<ColorInterpolationFilters> colorInterpolation) {
  FilterNode node;
  node.primitive = filter_primitive::Merge{};
  node.result = attributes.result;
  node.x = attributes.x;
  node.y = attributes.y;
  node.width = attributes.width;
  node.height = attributes.height;
  node.colorInterpolationFilters = colorInterpolation;
  const auto& tree = registry.get<donner::components::TreeComponent>(current);
  for (Entity child = tree.firstChild(); child != entt::null;
       child = registry.get<donner::components::TreeComponent>(child).nextSibling()) {
    if (const auto* mergeNode = ActiveFilterComponent<FEMergeNodeComponent>(registry, child)) {
      if (node.inputs.size() == kMaximumFilterMergeInputs) {
        return false;
      }
      node.inputs.push_back(
          PresentedFilterParameters<AnimatedFEMergeNodeComponent>(registry, child, *mergeNode)
              .in.value_or(FilterInput{FilterInput::Previous{}}));
    }
  }
  graph.nodes.push_back(std::move(node));
  return true;
}

/// The order of an feConvolveMatrix, with the override in \p animated applied.
AnimatedFEConvolveMatrixComponent::Order PresentedConvolveOrder(
    const FEConvolveMatrixComponent& authored, const AnimatedFEConvolveMatrixComponent* animated) {
  if (animated && animated->order) {
    return *animated->order;
  }
  return {authored.orderX, authored.orderY, authored.orderExceedsLimit};
}

/// Whether an feConvolveMatrix exceeds the order or kernel value limits.
bool ConvolveExceedsLimits(const AnimatedFEConvolveMatrixComponent::Order& order,
                           const std::vector<double>& kernelMatrix) {
  return order.exceedsLimit || order.x > kMaximumFilterConvolveOrder ||
         order.y > kMaximumFilterConvolveOrder || kernelMatrix.size() > kMaximumFilterKernelValues;
}

void AppendImageNode(Registry& registry, Entity current, FilterGraph& graph,
                     const FEImageComponent& component, const FilterPrimitiveComponent& attributes,
                     std::optional<ColorInterpolationFilters> colorInterpolation,
                     ComputedFilterResourceBudget& budget) {
  filter_primitive::Image primitive;
  primitive.href = component.href;
  const auto* animatedAspectRatio = registry.try_get<AnimatedPreserveAspectRatioComponent>(current);
  primitive.preserveAspectRatio = animatedAspectRatio ? animatedAspectRatio->preserveAspectRatio
                                                      : component.preserveAspectRatio;
  if (const auto* style = registry.try_get<ComputedStyleComponent>(current);
      style && style->properties()) {
    primitive.imageRendering = style->properties()->imageRendering.get().value();
  }
  if (const auto* loaded = registry.try_get<LoadedImageComponent>(current);
      loaded && loaded->image.has_value()) {
    primitive.imageData = budget.shareImage(current, loaded->revision(), loaded->image->data);
    if (!primitive.imageData) {
      return;
    }
    primitive.imageWidth = loaded->image->width;
    primitive.imageHeight = loaded->image->height;
  } else if (const auto* svgLoaded = registry.try_get<LoadedSVGImageComponent>(current);
             svgLoaded && svgLoaded->subDocument) {
    primitive.svgSubDocument = svgLoaded->subDocument;
  } else if (const RcString url = Reference(component.href).url();
             std::string_view(url).starts_with('#')) {
    primitive.fragmentId = url.substr(1);
    primitive.isFragmentReference = true;
  }
  FilterNode node;
  node.primitive = std::move(primitive);
  node.result = attributes.result;
  node.x = attributes.x;
  node.y = attributes.y;
  node.width = attributes.width;
  node.height = attributes.height;
  node.colorInterpolationFilters = colorInterpolation;
  graph.nodes.push_back(std::move(node));
}

/// Whether an active primitive adds a graph node. An feConvolveMatrix with an order of 0 or less,
/// possible only for a component built in code, adds none; one over the kernel limits counts,
/// since it rejects the filter.
bool PrimitiveAddsNode(const Registry& registry, Entity entity) {
  const auto* authored = registry.try_get<FEConvolveMatrixComponent>(entity);
  if (!authored) {
    return true;
  }
  using Animated = AnimatedFEConvolveMatrixComponent;
  const auto* animated = registry.try_get<Animated>(entity);
  const Animated::Order order = PresentedConvolveOrder(*authored, animated);
  return (order.x > 0 && order.y > 0) ||
         ConvolveExceedsLimits(
             order, PresentedField(authored->kernelMatrix, animated, &Animated::kernelMatrix));
}

/// Fails a filter over a resource limit closed instead of truncating or partially applying it, so
/// the element referencing it is not rendered.
void RejectFilterOverLimit(EntityHandle handle, std::string_view reason,
                           ParseWarningSink& warningSink) {
  std::string message(reason);
  if (const auto* id = handle.try_get<IdComponent>()) {
    message += " in filter \"" + std::string(id->id().str()) + "\"";
  }
  warningSink.add(ParseDiagnostic::Warning(RcString(message), FileOffset::Offset(0)));
  RemoveComputedFilter(handle);
}

void AttachAnimatedRegion(Registry& registry, Entity primitive, FilterGraph& graph,
                          std::size_t previousSize) {
  const auto* values = registry.try_get<AnimatedValuesComponent>(primitive);
  if (!values || graph.nodes.size() == previousSize) {
    return;
  }
  const std::array<std::string_view, 4> names = {"x", "y", "width", "height"};
  for (std::size_t i = 0; i < names.size(); ++i) {
    const auto found = values->contextualLengths.find(std::string(names[i]));
    if (found != values->contextualLengths.end()) {
      graph.nodes.back().animatedRegion[i] = found->second;
    }
  }
}

void StoreComputedFilter(EntityHandle handle, ComputedFilterResourceBudget& budget,
                         std::vector<FilterEffect> effects, FilterGraph graph, Lengthd x, Lengthd y,
                         Lengthd width, Lengthd height, FilterUnits filterUnits,
                         PrimitiveUnits primitiveUnits,
                         ColorInterpolationFilters colorInterpolation) {
  if (budget.rejected()) {
    RemoveComputedFilter(handle);
    return;
  }
  const auto retainedBytes = ComputedFilterRetainedBytes(graph, effects);
  if (!retainedBytes.has_value() || !budget.reserve(handle.entity(), *retainedBytes)) {
    RemoveComputedFilter(handle);
    return;
  }
  ComputedFilterComponent& computed = handle.emplace_or_replace<ComputedFilterComponent>();
  computed.effectChain = std::move(effects);
  computed.filterGraph = std::move(graph);
  computed.x = x;
  computed.y = y;
  computed.width = width;
  computed.height = height;
  computed.filterUnits = filterUnits;
  computed.primitiveUnits = primitiveUnits;
  computed.colorInterpolationFilters = colorInterpolation;
  computed.filterGraph.colorInterpolationFilters = colorInterpolation;
  computed.filterGraph.primitiveUnits = primitiveUnits;
}

/// Borrowed inputs for synchronous primitive dispatch; no builder retains this context.
struct PrimitiveBuildContext {
  Registry& registry;
  Entity entity;
  FilterGraph& graph;
  std::vector<FilterEffect>& effects;
  const FilterPrimitiveComponent& attributes;
  std::optional<ColorInterpolationFilters> colorInterpolation;
  ComputedFilterResourceBudget& budget;
  ParseWarningSink& warnings;
  /// Set to the reason when the primitive exceeds a per-primitive resource limit.
  std::optional<std::string_view>& limitExceeded;
};

std::optional<filter_primitive::LightSource> FindLightSource(const Registry& registry,
                                                             Entity entity) {
  const auto& tree = registry.get<donner::components::TreeComponent>(entity);
  for (Entity child = tree.firstChild(); child != entt::null;
       child = registry.get<donner::components::TreeComponent>(child).nextSibling()) {
    if (const auto* authored = ActiveFilterComponent<LightSourceComponent>(registry, child)) {
      const LightSourceComponent component =
          PresentedFilterParameters<AnimatedLightSourceComponent>(registry, child, *authored);
      filter_primitive::LightSource light;
      light.type = static_cast<filter_primitive::LightSource::Type>(component.type);
      light.azimuth = component.azimuth;
      light.elevation = component.elevation;
      light.x = component.x;
      light.y = component.y;
      light.z = component.z;
      light.pointsAtX = component.pointsAtX;
      light.pointsAtY = component.pointsAtY;
      light.pointsAtZ = component.pointsAtZ;
      light.spotExponent = component.spotExponent;
      light.limitingConeAngle = component.limitingConeAngle;
      return light;
    }
  }
  return std::nullopt;
}

void AppendPrimitive(const PrimitiveBuildContext& context,
                     const FEGaussianBlurComponent& component) {
  context.effects.emplace_back(FilterEffect::Blur{
      .stdDeviationX = Lengthd(component.stdDeviationX),
      .stdDeviationY = Lengthd(component.stdDeviationY),
  });

  context.graph.nodes.push_back(makeFilterNode(
      filter_primitive::GaussianBlur{
          .stdDeviationX = component.stdDeviationX,
          .stdDeviationY = component.stdDeviationY,
          .edgeMode = static_cast<filter_primitive::GaussianBlur::EdgeMode>(component.edgeMode),
      },
      context.attributes, context.colorInterpolation));
}

void AppendPrimitive(const PrimitiveBuildContext& context, const FEFloodComponent& component) {
  context.graph.nodes.push_back(makeFilterNode(
      ResolveFloodPaint(context.registry, context.entity, component, context.warnings),
      context.attributes, context.colorInterpolation));
}

void AppendPrimitive(const PrimitiveBuildContext& context, const FEOffsetComponent& component) {
  context.graph.nodes.push_back(makeFilterNode(
      filter_primitive::Offset{
          .dx = component.dx,
          .dy = component.dy,
      },
      context.attributes, context.colorInterpolation));
}

/// Converts an `operator` value to the filter graph's compositing operator.
filter_primitive::Composite::Operator ToGraphCompositeOperator(CompositeOperator op) {
  using Operator = filter_primitive::Composite::Operator;
  switch (op) {
    case CompositeOperator::Over: return Operator::Over;
    case CompositeOperator::In: return Operator::In;
    case CompositeOperator::Out: return Operator::Out;
    case CompositeOperator::Atop: return Operator::Atop;
    case CompositeOperator::Xor: return Operator::Xor;
    case CompositeOperator::Lighter: return Operator::Lighter;
    case CompositeOperator::Arithmetic: return Operator::Arithmetic;
  }

  UTILS_UNREACHABLE();  // LCOV_EXCL_LINE
}

void AppendPrimitive(const PrimitiveBuildContext& context, const FECompositeComponent& component) {
  filter_primitive::Composite prim;
  prim.op = ToGraphCompositeOperator(component.op);
  prim.k1 = component.k1;
  prim.k2 = component.k2;
  prim.k3 = component.k3;
  prim.k4 = component.k4;
  context.graph.nodes.push_back(
      makeFilterNode2(std::move(prim), context.attributes, context.colorInterpolation));
}

void AppendPrimitive(const PrimitiveBuildContext& context, const FEColorMatrixComponent& authored) {
  using Animated = AnimatedFEColorMatrixComponent;
  const auto* animated = context.registry.try_get<Animated>(context.entity);
  filter_primitive::ColorMatrix primitive;
  primitive.type = static_cast<filter_primitive::ColorMatrix::Type>(
      PresentedField(authored.type, animated, &Animated::type));
  const std::vector<double>& values = PresentedField(authored.values, animated, &Animated::values);
  if (values.size() <= kMaximumFilterColorMatrixValues) {
    primitive.values = values;
  }
  context.graph.nodes.push_back(
      makeFilterNode(std::move(primitive), context.attributes, context.colorInterpolation));
}

/// Converts a `mode` value to the filter graph's blend mode, which lists the modes in another
/// order.
filter_primitive::Blend::Mode ToGraphBlendMode(MixBlendMode mode) {
  using Mode = filter_primitive::Blend::Mode;
  static constexpr std::pair<MixBlendMode, Mode> kModes[] = {
      {MixBlendMode::Normal, Mode::Normal},
      {MixBlendMode::Multiply, Mode::Multiply},
      {MixBlendMode::Screen, Mode::Screen},
      {MixBlendMode::Overlay, Mode::Overlay},
      {MixBlendMode::Darken, Mode::Darken},
      {MixBlendMode::Lighten, Mode::Lighten},
      {MixBlendMode::ColorDodge, Mode::ColorDodge},
      {MixBlendMode::ColorBurn, Mode::ColorBurn},
      {MixBlendMode::HardLight, Mode::HardLight},
      {MixBlendMode::SoftLight, Mode::SoftLight},
      {MixBlendMode::Difference, Mode::Difference},
      {MixBlendMode::Exclusion, Mode::Exclusion},
      {MixBlendMode::Hue, Mode::Hue},
      {MixBlendMode::Saturation, Mode::Saturation},
      {MixBlendMode::Color, Mode::Color},
      {MixBlendMode::Luminosity, Mode::Luminosity},
  };
  for (const auto& [value, graphMode] : kModes) {
    if (value == mode) {
      return graphMode;
    }
  }

  UTILS_UNREACHABLE();  // LCOV_EXCL_LINE
}

void AppendPrimitive(const PrimitiveBuildContext& context, const FEBlendComponent& component) {
  filter_primitive::Blend prim;
  prim.mode = ToGraphBlendMode(component.mode);
  context.graph.nodes.push_back(
      makeFilterNode2(std::move(prim), context.attributes, context.colorInterpolation));
}

void AppendPrimitive(const PrimitiveBuildContext& context, const FEComponentTransferComponent&) {
  if (!AppendComponentTransferNode(context.registry, context.entity, context.graph,
                                   context.attributes, context.colorInterpolation)) {
    context.limitExceeded = "Filter transfer table limit exceeded";
  }
}

void AppendPrimitive(const PrimitiveBuildContext& context, const FEMergeComponent&) {
  if (!AppendMergeNode(context.registry, context.entity, context.graph, context.attributes,
                       context.colorInterpolation)) {
    context.limitExceeded = "Filter merge input limit exceeded";
  }
}

void AppendPrimitive(const PrimitiveBuildContext& context, const FEDropShadowComponent& component) {
  filter_primitive::DropShadow prim;
  prim.dx = component.dx;
  prim.dy = component.dy;
  prim.stdDeviationX = component.stdDeviationX;
  prim.stdDeviationY = component.stdDeviationY;
  const auto paint =
      ResolveFloodPaint(context.registry, context.entity, component, context.warnings);
  prim.floodColor = paint.floodColor;
  prim.floodOpacity = paint.floodOpacity;
  context.graph.nodes.push_back(
      makeFilterNode(prim, context.attributes, context.colorInterpolation));
}

void AppendPrimitive(const PrimitiveBuildContext& context, const FEMorphologyComponent& component) {
  filter_primitive::Morphology prim;
  prim.op = static_cast<filter_primitive::Morphology::Operator>(component.op);
  prim.radiusX = component.radiusX;
  prim.radiusY = component.radiusY;
  context.graph.nodes.push_back(
      makeFilterNode(prim, context.attributes, context.colorInterpolation));
}

/// Appends an feConvolveMatrix node. An order of 0 or less, which the parser and animation never
/// produce but a component built in code can hold, appends nothing.
void AppendPrimitive(const PrimitiveBuildContext& context,
                     const FEConvolveMatrixComponent& authored) {
  using Animated = AnimatedFEConvolveMatrixComponent;
  const auto* animated = context.registry.try_get<Animated>(context.entity);
  const Animated::Order order = PresentedConvolveOrder(authored, animated);
  const std::vector<double>& kernelMatrix =
      PresentedField(authored.kernelMatrix, animated, &Animated::kernelMatrix);
  if (ConvolveExceedsLimits(order, kernelMatrix)) {
    context.limitExceeded = "Filter convolution kernel limit exceeded";
    return;
  }
  if (order.x <= 0 || order.y <= 0) {
    return;
  }
  filter_primitive::ConvolveMatrix primitive;
  primitive.orderX = order.x;
  primitive.orderY = order.y;
  primitive.kernelMatrix = kernelMatrix;
  primitive.divisor = PresentedField(authored.divisor, animated, &Animated::divisor);
  primitive.bias = PresentedField(authored.bias, animated, &Animated::bias);
  primitive.targetX = PresentedField(authored.targetX, animated, &Animated::targetX);
  primitive.targetY = PresentedField(authored.targetY, animated, &Animated::targetY);
  primitive.edgeMode = static_cast<filter_primitive::ConvolveMatrix::EdgeMode>(
      PresentedField(authored.edgeMode, animated, &Animated::edgeMode));
  primitive.preserveAlpha =
      PresentedField(authored.preserveAlpha, animated, &Animated::preserveAlpha);
  context.graph.nodes.push_back(
      makeFilterNode(std::move(primitive), context.attributes, context.colorInterpolation));
}

void AppendPrimitive(const PrimitiveBuildContext& context, const FETileComponent&) {
  context.graph.nodes.push_back(
      makeFilterNode(filter_primitive::Tile{}, context.attributes, context.colorInterpolation));
}

void AppendPrimitive(const PrimitiveBuildContext& context, const FETurbulenceComponent& component) {
  filter_primitive::Turbulence prim;
  prim.type = static_cast<filter_primitive::Turbulence::Type>(component.type);
  prim.baseFrequencyX = component.baseFrequencyX;
  prim.baseFrequencyY = component.baseFrequencyY;
  prim.numOctaves = component.numOctaves;
  prim.seed = component.seed;
  prim.stitchTiles = component.stitchTiles;
  context.graph.nodes.push_back(
      makeFilterNode(prim, context.attributes, context.colorInterpolation));
}

void AppendPrimitive(const PrimitiveBuildContext& context,
                     const FEDisplacementMapComponent& component) {
  filter_primitive::DisplacementMap prim;
  prim.scale = component.scale;
  prim.xChannelSelector =
      static_cast<filter_primitive::DisplacementMap::Channel>(component.xChannelSelector);
  prim.yChannelSelector =
      static_cast<filter_primitive::DisplacementMap::Channel>(component.yChannelSelector);
  context.graph.nodes.push_back(
      makeFilterNode2(prim, context.attributes, context.colorInterpolation));
}

void AppendPrimitive(const PrimitiveBuildContext& context,
                     const FEDiffuseLightingComponent& component) {
  filter_primitive::DiffuseLighting prim;
  prim.surfaceScale = component.surfaceScale;
  prim.diffuseConstant = component.diffuseConstant;
  prim.lightingColor = resolveLightingColor<FEDiffuseLightingComponent>(
      context.registry, context.entity, context.warnings);

  prim.light = FindLightSource(context.registry, context.entity);

  context.graph.nodes.push_back(
      makeFilterNode(std::move(prim), context.attributes, context.colorInterpolation));
}

void AppendPrimitive(const PrimitiveBuildContext& context,
                     const FESpecularLightingComponent& component) {
  filter_primitive::SpecularLighting prim;
  prim.surfaceScale = component.surfaceScale;
  prim.specularConstant = component.specularConstant;
  prim.specularExponent = component.specularExponent;
  prim.lightingColor = resolveLightingColor<FESpecularLightingComponent>(
      context.registry, context.entity, context.warnings);

  prim.light = FindLightSource(context.registry, context.entity);

  context.graph.nodes.push_back(
      makeFilterNode(std::move(prim), context.attributes, context.colorInterpolation));
}

void AppendPrimitive(const PrimitiveBuildContext& context, const FEImageComponent& component) {
  AppendImageNode(context.registry, context.entity, context.graph, component, context.attributes,
                  context.colorInterpolation, context.budget);
}

/// Append the entity's \p Component, if it has one, with the overrides in \p Animated applied. An
/// \p Animated of void is for components without animated parameters, which includes parameters
/// that the computed style resolves, and for components with a list, whose builder applies the
/// overrides itself.
template <typename Component, typename Animated = void>
bool TryAppendPrimitive(const PrimitiveBuildContext& context) {
  const auto* component = context.registry.try_get<Component>(context.entity);
  if (!component) {
    return false;
  }
  if constexpr (std::is_void_v<Animated>) {
    AppendPrimitive(context, *component);
  } else if (const auto* animated = context.registry.try_get<Animated>(context.entity)) {
    AppendPrimitive(context, animated->applyTo(*component));
  } else {
    AppendPrimitive(context, *component);
  }
  return true;
}

void AppendPrimitiveNode(const PrimitiveBuildContext& context) {
  using Builder = bool (*)(const PrimitiveBuildContext&);
  static constexpr std::array<Builder, 17> builders = {
      &TryAppendPrimitive<FEGaussianBlurComponent, AnimatedFEGaussianBlurComponent>,
      &TryAppendPrimitive<FEFloodComponent>,
      &TryAppendPrimitive<FEOffsetComponent, AnimatedFEOffsetComponent>,
      &TryAppendPrimitive<FECompositeComponent, AnimatedFECompositeComponent>,
      &TryAppendPrimitive<FEColorMatrixComponent>,
      &TryAppendPrimitive<FEBlendComponent, AnimatedFEBlendComponent>,
      &TryAppendPrimitive<FEComponentTransferComponent>,
      &TryAppendPrimitive<FEMergeComponent>,
      &TryAppendPrimitive<FEDropShadowComponent, AnimatedFEDropShadowComponent>,
      &TryAppendPrimitive<FEMorphologyComponent, AnimatedFEMorphologyComponent>,
      &TryAppendPrimitive<FEConvolveMatrixComponent>,
      &TryAppendPrimitive<FETileComponent>,
      &TryAppendPrimitive<FETurbulenceComponent, AnimatedFETurbulenceComponent>,
      &TryAppendPrimitive<FEDisplacementMapComponent, AnimatedFEDisplacementMapComponent>,
      &TryAppendPrimitive<FEDiffuseLightingComponent, AnimatedFEDiffuseLightingComponent>,
      &TryAppendPrimitive<FESpecularLightingComponent, AnimatedFESpecularLightingComponent>,
      &TryAppendPrimitive<FEImageComponent>,
  };
  for (const auto build : builders) {
    if (build(context)) {
      return;
    }
  }
}

struct ResolvedFilterAttributes {
  Lengthd x = Lengthd(-10.0, Lengthd::Unit::Percent);
  Lengthd y = Lengthd(-10.0, Lengthd::Unit::Percent);
  Lengthd width = Lengthd(120.0, Lengthd::Unit::Percent);
  Lengthd height = Lengthd(120.0, Lengthd::Unit::Percent);
  FilterUnits filterUnits = FilterUnits::Default;
  PrimitiveUnits primitiveUnits = PrimitiveUnits::Default;
  ColorInterpolationFilters colorInterpolationFilters = ColorInterpolationFilters::Default;
};

ResolvedFilterAttributes ResolveFilterInheritanceAttributes(
    const Registry& registry, const std::vector<EntityHandle>& inheritanceChain) {
  ResolvedFilterAttributes resolved;
  for (auto it = inheritanceChain.rbegin(); it != inheritanceChain.rend(); ++it) {
    const FilterComponent current = PresentedFilterComponent(registry, it->entity());
    resolved.x = current.x.value_or(resolved.x);
    resolved.y = current.y.value_or(resolved.y);
    resolved.width = current.width.value_or(resolved.width);
    resolved.height = current.height.value_or(resolved.height);
    resolved.filterUnits = current.filterUnits.value_or(resolved.filterUnits);
    resolved.primitiveUnits = current.primitiveUnits.value_or(resolved.primitiveUnits);
    resolved.colorInterpolationFilters =
        current.colorInterpolationFilters.value_or(resolved.colorInterpolationFilters);
  }
  return resolved;
}

EntityHandle ResolveFilterPrimitiveSource(const Registry& registry, EntityHandle handle,
                                          const std::vector<EntityHandle>& inheritanceChain) {
  for (EntityHandle candidate : inheritanceChain) {
    if (hasFilterPrimitiveChildren(registry, candidate)) {
      return candidate;
    }
  }
  return handle;
}

}  // namespace

void FilterSystem::createComputedFilter(EntityHandle handle, const FilterComponent& component,
                                        ParseWarningSink& warningSink) {
  (void)component;

  Registry& registry = *handle.registry();
  auto& computedBudget = GetComputedFilterResourceBudget(registry);

  const std::vector<EntityHandle> inheritanceChain = getInheritanceChain(handle, warningSink);
  if (inheritanceChain.empty()) {
    RemoveComputedFilter(handle);
    return;
  }

  const EntityHandle primitiveSource =
      ResolveFilterPrimitiveSource(registry, handle, inheritanceChain);
  const ResolvedFilterAttributes resolved =
      ResolveFilterInheritanceAttributes(registry, inheritanceChain);

  std::vector<FilterEffect> effectChain;
  FilterGraph filterGraph;

  // Find the first filter in the inheritance chain that contributes primitive children.
  const donner::components::TreeComponent& tree =
      primitiveSource.get<donner::components::TreeComponent>();
  for (auto cur = tree.firstChild(); cur != entt::null;
       cur = registry.get<donner::components::TreeComponent>(cur).nextSibling()) {
    const auto* authored = ActiveFilterComponent<FilterPrimitiveComponent>(registry, cur);
    if (!authored) {
      continue;
    }
    const FilterPrimitiveComponent primitive =
        PresentedFilterParameters<AnimatedFilterPrimitiveComponent>(registry, cur, *authored);

    // Resolve per-primitive color-interpolation-filters (overrides filter-level default).
    const auto primitiveCIF = resolveColorInterpolationFilters(registry, cur);

    // Checked before building, so an extra feImage never copies its pixels.
    if (filterGraph.nodes.size() >= kMaximumFilterGraphNodes && PrimitiveAddsNode(registry, cur)) {
      RejectFilterOverLimit(handle, "Filter primitive limit exceeded", warningSink);
      return;
    }

    const std::size_t previousNodeCount = filterGraph.nodes.size();
    std::optional<std::string_view> limitExceeded;
    // Determine which filter primitive we have.
    AppendPrimitiveNode({registry, cur, filterGraph, effectChain, primitive, primitiveCIF,
                         computedBudget, warningSink, limitExceeded});
    if (limitExceeded) {
      RejectFilterOverLimit(handle, *limitExceeded, warningSink);
      return;
    }
    AttachAnimatedRegion(registry, cur, filterGraph, previousNodeCount);
  }

  StoreComputedFilter(handle, computedBudget, std::move(effectChain), std::move(filterGraph),
                      resolved.x, resolved.y, resolved.width, resolved.height, resolved.filterUnits,
                      resolved.primitiveUnits, resolved.colorInterpolationFilters);
}

void FilterSystem::instantiateAllComputedComponents(Registry& registry,
                                                    ParseWarningSink& warningSink) {
  GetReferenceResolutionBudget(registry).reset(ReferenceResolutionBudget::Kind::Filter);
  GetComputedFilterResourceBudget(registry);
  for (auto entity : registry.view<FilterComponent>()) {
    if (!HasSvgNamespace(registry, entity)) {
      RemoveComputedFilter(EntityHandle(registry, entity));
      continue;
    }
    createComputedFilter(EntityHandle(registry, entity), registry.get<FilterComponent>(entity),
                         warningSink);
  }
}

}  // namespace donner::svg::components
