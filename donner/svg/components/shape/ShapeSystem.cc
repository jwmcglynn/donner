#include "donner/svg/components/shape/ShapeSystem.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <concepts>
#include <limits>
#include <memory>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/SmallVector.h"
#include "donner/base/xml/components/TreeComponent.h"
#include "donner/svg/components/ConditionalProcessingComponent.h"
#include "donner/svg/components/DirtyFlagsComponent.h"
#include "donner/svg/components/DocumentResourceFamilyBudget.h"
#include "donner/svg/components/ElementTypeComponent.h"
#include "donner/svg/components/GeometryPreparationResourceBudget.h"
#include "donner/svg/components/RenderingBehaviorComponent.h"
#include "donner/svg/components/SVGDocumentContext.h"
#include "donner/svg/components/animation/AnimationBaseValue.h"
#include "donner/svg/components/animation/AnimationValueSampler.h"
#include "donner/svg/components/layout/LayoutSystem.h"
#include "donner/svg/components/layout/SizedElementComponent.h"
#include "donner/svg/components/shadow/ShadowEntityComponent.h"
#include "donner/svg/components/shadow/ShadowTreeSystem.h"
#ifdef DONNER_TEXT_ENABLED
#include "donner/svg/text/TextEngine.h"
#endif
#include "donner/svg/components/shape/ComputedPathComponent.h"
#include "donner/svg/components/shape/RectComponent.h"
#include "donner/svg/components/style/ComputedStyleComponent.h"
#include "donner/svg/components/style/StyleSystem.h"
#include "donner/svg/core/NonScalingStroke.h"
#include "donner/svg/core/TransformReferenceBoxProvider.h"
#include "donner/svg/parser/PathParser.h"
#include "donner/svg/properties/PropertyParsing.h"

namespace donner::svg::components {

namespace {

class ScopedTextPathBoundsWorkEpoch {
public:
  explicit ScopedTextPathBoundsWorkEpoch(Registry& registry) {
    auto& context = registry.ctx();
    if (!context.contains<DocumentResourceFamilyContext>()) {
      context.emplace<DocumentResourceFamilyContext>();
    }
    auto& familyContext = context.get<DocumentResourceFamilyContext>();
    if (!familyContext.budget) {
      familyContext.budget = std::make_shared<DocumentResourceFamilyBudget>();
    }
    family_ = familyContext.budget;
    family_->beginTextPathMeasurementWorkEpoch();
  }
  ~ScopedTextPathBoundsWorkEpoch() { family_->endTextPathMeasurementWorkEpoch(); }

  ScopedTextPathBoundsWorkEpoch(const ScopedTextPathBoundsWorkEpoch&) = delete;
  ScopedTextPathBoundsWorkEpoch& operator=(const ScopedTextPathBoundsWorkEpoch&) = delete;

private:
  std::shared_ptr<DocumentResourceFamilyBudget> family_;
};

bool LengthPropUsesFontMetrics(const std::optional<Lengthd>& value) {
  return value.has_value() && value->usesFontMetricUnit();
}

template <typename ShapeType>
bool ShapeUsesFontMetricUnit(const ShapeType&, const ComputedStyleComponent& style) {
  return style.properties() && !style.properties()->unparsedProperties.empty();
}

bool ShapeUsesFontMetricUnit(const RectComponent& rect, const ComputedStyleComponent& style) {
  if (style.properties() && !style.properties()->unparsedProperties.empty()) {
    return true;
  }
  const auto& p = rect.properties;
  return LengthPropUsesFontMetrics(p.x.get()) || LengthPropUsesFontMetrics(p.y.get()) ||
         LengthPropUsesFontMetrics(p.width.get()) || LengthPropUsesFontMetrics(p.height.get()) ||
         LengthPropUsesFontMetrics(p.rx.get()) || LengthPropUsesFontMetrics(p.ry.get());
}

bool ShapeUsesFontMetricUnit(const CircleComponent& circle, const ComputedStyleComponent& style) {
  if (style.properties() && !style.properties()->unparsedProperties.empty()) {
    return true;
  }
  const auto& p = circle.properties;
  return LengthPropUsesFontMetrics(p.cx.get()) || LengthPropUsesFontMetrics(p.cy.get()) ||
         LengthPropUsesFontMetrics(p.r.get());
}

bool ShapeUsesFontMetricUnit(const EllipseComponent& ellipse, const ComputedStyleComponent& style) {
  if (style.properties() && !style.properties()->unparsedProperties.empty()) {
    return true;
  }
  const auto& p = ellipse.properties;
  return LengthPropUsesFontMetrics(p.cx.get()) || LengthPropUsesFontMetrics(p.cy.get()) ||
         LengthPropUsesFontMetrics(p.rx.get()) || LengthPropUsesFontMetrics(p.ry.get());
}

bool ShapeUsesFontMetricUnit(const LineComponent& line, const ComputedStyleComponent& style) {
  if (style.properties() && !style.properties()->unparsedProperties.empty()) {
    return true;
  }
  return line.x1.usesFontMetricUnit() || line.y1.usesFontMetricUnit() ||
         line.x2.usesFontMetricUnit() || line.y2.usesFontMetricUnit();
}

/// Create a FontMetrics with viewport size and full CSS Values 4 font-metric context
/// (em/ex/cap/ch/ic/lh/rem/r*/vw/vh/vi/vb/vmin/vmax/sv*/lv*/dv*).
FontMetrics fontMetricsForElement(Registry& registry, Entity entity,
                                  bool needsFontTableMetrics = true) {
  FontMetrics metrics =
      LayoutSystem::resolveFontMetrics(registry, entity, Box2d(), needsFontTableMetrics);

  if (auto* ctx = registry.ctx().find<SVGDocumentContext>()) {
    if (ctx->canvasSize) {
      metrics.viewportSize = Vector2d(static_cast<double>(ctx->canvasSize->x),
                                      static_cast<double>(ctx->canvasSize->y));
    }
    // Root font-size for rem units.
    if (ctx->rootEntity != entt::null) {
      if (const auto* rootStyle = registry.try_get<ComputedStyleComponent>(ctx->rootEntity)) {
        if (rootStyle->properties()) {
          // Use default FontMetrics for resolving root font-size (avoids circular dependency).
          metrics.rootFontSize = rootStyle->properties()->fontSize.get().value().toPixels(
              Box2d(), FontMetrics(), Lengthd::Extent::Mixed);
          metrics.rootVerticalWritingMode =
              isVertical(rootStyle->properties()->writingMode.get().value());
        }
      }
    }
  }
  return metrics;
}

FontMetrics clipPathFontMetrics(EntityHandle handle, const PropertyRegistry& properties) {
  Entity declaring = handle.entity();
  for (uint16_t hops = properties.clipPathAncestorHops; hops > 0; --hops) {
    const auto* tree = handle.registry()->try_get<donner::components::TreeComponent>(declaring);
    if (!tree || tree->parent() == entt::null) {
      break;
    }
    declaring = tree->parent();
  }
  return fontMetricsForElement(*handle.registry(), declaring);
}

LineCap ToLineCap(StrokeLinecap cap) {
  switch (cap) {
    case StrokeLinecap::Butt: return LineCap::Butt;
    case StrokeLinecap::Round: return LineCap::Round;
    case StrokeLinecap::Square: return LineCap::Square;
  }
  return LineCap::Butt;
}

LineJoin ToLineJoin(StrokeLinejoin join) {
  switch (join) {
    case StrokeLinejoin::Miter: return LineJoin::Miter;
    case StrokeLinejoin::Round: return LineJoin::Round;
    case StrokeLinejoin::Bevel: return LineJoin::Bevel;
  }
  return LineJoin::Miter;
}

void RejectGeometry(CircleClipGeometryBudget* budget, bool& failed) {
  failed = true;
  if (budget) {
    budget->reject();
  }
}

bool IsFiniteBox(const Box2d& box) {
  return std::isfinite(box.topLeft.x) && std::isfinite(box.topLeft.y) &&
         std::isfinite(box.bottomRight.x) && std::isfinite(box.bottomRight.y);
}

std::optional<StrokeStyle> StrokeStyleFor(EntityHandle handle, double widthScale,
                                          CircleClipGeometryBudget* budget, bool& failed) {
  const auto* style = handle.try_get<ComputedStyleComponent>();
  if (!style || !style->properties()) {
    return std::nullopt;
  }
  const auto& properties = *style->properties();
  const FontMetrics metrics = fontMetricsForElement(*handle.registry(), handle.entity());
  const double width = properties.strokeWidth.get().value().toPixels(
                           LayoutSystem().getViewBox(handle), metrics, Lengthd::Extent::Mixed) *
                       widthScale;
  if (!std::isfinite(width)) {
    RejectGeometry(budget, failed);
    return std::nullopt;
  }
  if (!(width > 0.0)) {
    return std::nullopt;
  }

  return StrokeStyle{.width = width,
                     .cap = ToLineCap(properties.strokeLinecap.get().value()),
                     .join = ToLineJoin(properties.strokeLinejoin.get().value()),
                     .miterLimit = properties.strokeMiterlimit.get().value()};
}

bool ReservePathGeometry(CircleClipGeometryBudget* budget, const Path& path) {
  // Reserve separately so a combined command/point count cannot overflow before admission.
  return !budget ||
         (budget->reserve(path.commands().size()) && budget->reserve(path.points().size()));
}

const Path* PrepareStrokeSource(const Path& centerline, const Transform2d& worldFromGeometry,
                                bool hostSpace, CircleClipGeometryBudget* budget, bool& failed,
                                std::optional<Path>& transformed) {
  if (!ReservePathGeometry(budget, centerline)) {
    RejectGeometry(budget, failed);
    return nullptr;
  }
  if (hostSpace) {
    transformed = centerline.transformed(worldFromGeometry);
  }
  const Path* source = transformed ? &*transformed : &centerline;
  if (!IsFiniteBox(source->bounds())) {
    RejectGeometry(budget, failed);
    return nullptr;
  }
  return source;
}

struct StrokeOutline {
  Path path;
  Transform2d worldFromOutline;
  bool usedCoarserOutline = false;  ///< See \ref Path::strokeToFill.
};

bool HasApplicableStrokeStyle(EntityHandle styleHandle, bool includeUnpainted) {
  const auto* style = styleHandle.try_get<ComputedStyleComponent>();
  return style && style->properties() &&
         (includeUnpainted || style->properties()->stroke.get().value() != PaintServer::None());
}

std::optional<StrokeOutline> MakeStrokeOutline(EntityHandle styleHandle, const Path& centerline,
                                               const Transform2d& worldFromGeometry,
                                               CircleClipGeometryBudget* budget,
                                               bool geometryMustStayLocal, bool includeUnpainted,
                                               bool& failed) {
  if (!HasApplicableStrokeStyle(styleHandle, includeUnpainted)) {
    return std::nullopt;
  }
  const auto& style = styleHandle.get<ComputedStyleComponent>();
  const NonScalingStrokeMode mode =
      ResolveNonScalingStrokeMode(style.properties()->vectorEffect.getOr(VectorEffect::None),
                                  worldFromGeometry, geometryMustStayLocal);
  const double authoredWidthScale = mode == NonScalingStrokeMode::ScaledLocal
                                        ? EffectiveStrokeWidth(1.0, mode, worldFromGeometry)
                                        : 1.0;
  const auto strokeStyle = StrokeStyleFor(styleHandle, authoredWidthScale, budget, failed);
  if (!strokeStyle) {
    return std::nullopt;
  }

  const bool hostSpace = mode == NonScalingStrokeMode::HostSpace;
  std::optional<Path> hostCenterline;
  const Path* strokeSource =
      PrepareStrokeSource(centerline, worldFromGeometry, hostSpace, budget, failed, hostCenterline);
  if (!strokeSource) {
    return std::nullopt;
  }
  bool usedCoarserOutline = false;
  bool refused = false;
  Path outline = strokeSource->strokeToFill(*strokeStyle, Path::kLocalFlattenTolerance,
                                            &usedCoarserOutline, &refused);
  if (outline.empty()) {
    if (refused) {
      RejectGeometry(budget, failed);
    }
    return std::nullopt;
  }
  if (!ReservePathGeometry(budget, outline)) {
    failed = true;
    return std::nullopt;
  }
  return StrokeOutline{std::move(outline), hostSpace ? Transform2d() : worldFromGeometry,
                       usedCoarserOutline};
}

std::optional<Box2d> StrokeBounds(EntityHandle styleHandle, const Path& centerline,
                                  const Transform2d& worldFromGeometry,
                                  const Transform2d& targetFromWorld,
                                  CircleClipGeometryBudget* budget, bool geometryMustStayLocal,
                                  bool& failed) {
  const auto outline =
      MakeStrokeOutline(styleHandle, centerline, worldFromGeometry, budget, geometryMustStayLocal,
                        /*includeUnpainted=*/false, failed);
  if (!outline) {
    return std::nullopt;
  }
  return outline->path.transformed(outline->worldFromOutline * targetFromWorld).bounds();
}

constexpr std::array<std::string_view, 13> kShapeLengthAttributes = {
    "x", "y", "width", "height", "cx", "cy", "r", "rx", "ry", "x1", "y1", "x2", "y2"};

bool HasContextualShapeLengths(EntityHandle handle) {
  return std::any_of(
      kShapeLengthAttributes.begin(), kShapeLengthAttributes.end(), [&](std::string_view name) {
        return ContextualLengthFor(*handle.registry(), handle.entity(), name) != nullptr;
      });
}

Lengthd::Extent ShapeLengthExtent(std::string_view name) {
  if (name == "x" || name == "width" || name == "cx" || name == "rx" || name == "x1" ||
      name == "x2") {
    return Lengthd::Extent::X;
  }
  if (name == "y" || name == "height" || name == "cy" || name == "ry" || name == "y1" ||
      name == "y2") {
    return Lengthd::Extent::Y;
  }
  return Lengthd::Extent::Mixed;
}

bool ReserveShapeStyleWork(EntityHandle handle, const ComputedStyleComponent& style) {
  auto* budget = handle.registry()->ctx().find<AnimationResourceBudget>();
  const auto bytes = style.properties()->complexPropertyBytes();
  return budget && bytes <= AnimationResourceBudget::kMaximumContextualWork / 6 &&
         budget->reserveContextualWork(bytes * 6);
}

/// Contextual work to sample the shape's animated lengths, or \c std::nullopt if it exceeds the
/// per-preparation limit.
std::optional<std::size_t> ShapeRecipeWork(EntityHandle handle,
                                           const ComputedStyleComponent& style) {
  const auto bytes = style.properties()->complexPropertyBytes();
  if (bytes > AnimationResourceBudget::kMaximumContextualWork / 6) {
    return std::nullopt;
  }
  std::size_t work = bytes * 6;
  for (std::string_view name : kShapeLengthAttributes) {
    const auto recipe = ContextualLengthFor(*handle.registry(), handle.entity(), name);
    if (recipe) {
      if (recipe->evaluationWork > AnimationResourceBudget::kMaximumContextualWork - work) {
        return std::nullopt;
      }
      work += recipe->evaluationWork;
    }
  }
  return work;
}

bool ReserveShapeRecipeWork(EntityHandle handle, const ComputedStyleComponent& style) {
  auto* budget = handle.registry()->ctx().find<AnimationResourceBudget>();
  if (!budget) {
    return false;
  }
  const std::optional<std::size_t> work = ShapeRecipeWork(handle, style);
  return work.has_value() && budget->reserveContextualWork(*work);
}

/// The length that `auto` stands for in \p attribute: the other radius, or zero for a size.
template <typename Properties>
Lengthd ShapeAutoLength(Properties properties, std::string_view attribute,
                        const AnimationValueContext& context) {
  if constexpr (requires { properties.calculateRx(context.viewBox, context.fontMetrics); }) {
    if (attribute == "rx") {
      properties.rx.clear();
      return std::get<0>(properties.calculateRx(context.viewBox, context.fontMetrics));
    }
    if (attribute == "ry") {
      properties.ry.clear();
      return std::get<0>(properties.calculateRy(context.viewBox, context.fontMetrics));
    }
  }
  return Lengthd();
}

bool ShapePropertyTakesAuto(std::string_view name) {
  return name == "width" || name == "height" || name == "rx" || name == "ry";
}

template <typename Properties>
bool SampleShapeProperty(EntityHandle handle, const Properties& bases,
                         const Property<Lengthd>& base, Property<Lengthd>& destination,
                         AnimationValueContext context) {
  const auto recipe = ContextualLengthFor(*handle.registry(), handle.entity(), destination.name);
  if (!recipe) {
    return false;
  }
  context.extent = ShapeLengthExtent(destination.name);
  std::optional<Lengthd> value;
  if (ShapePropertyTakesAuto(destination.name)) {
    const Lengthd autoLength = ShapeAutoLength(bases, destination.name, context);
    const auto sampled =
        SampleContextualLengthOrAutoRecipe(*recipe, base.getOr(autoLength), autoLength, context);
    if (!sampled) {
      return false;
    }
    // `auto` is the initial value of these properties.
    value = sampled->isAuto ? destination.getInitialFn() : sampled->length;
  } else {
    value = SampleContextualLengthRecipe(*recipe, base.getOr(Lengthd()), context);
    if (!value) {
      return false;
    }
  }
  destination.substitute(value);
  destination.specificity = css::Specificity::Animation();
  return true;
}

#if defined(__clang__) && defined(__APPLE__) && defined(__OPTIMIZE__)
#if !__has_feature(address_sanitizer) && !__has_feature(thread_sanitizer) && \
    !__has_feature(undefined_behavior_sanitizer)
#define DONNER_APPLE_PREPARATION_MINSIZE 1
#endif
#endif

// The prepared shape kernels are shared by ordinary and retained rendering. Limit size
// optimization to preparation, leaving bounds, clipping, and hit testing at the normal level.
#if defined(DONNER_APPLE_PREPARATION_MINSIZE)
#pragma clang attribute push(__attribute__((minsize)), apply_to = function)
#endif

template <typename Component, typename Computed, typename Output>
auto EffectiveShapeProperties(EntityHandle handle, const Component& shape,
                              const ComputedStyleComponent& style, const FontMetrics& metrics,
                              ParseWarningSink& warningSink, Output& output)
    -> std::optional<decltype(shape.properties)> {
  if (handle.all_of<ShadowEntityComponent>() && !handle.all_of<Computed>() &&
      !output.admitStyleWork(handle, style)) {
    return std::nullopt;
  }
  Computed computed(shape.properties, style.properties()->unparsedProperties, warningSink);
  auto bases = computed.properties;
  if (HasContextualShapeLengths(handle) && output.admitRecipeWork(handle, style)) {
    auto properties = shape.properties;
    auto source = bases.allProperties();
    auto destination = properties.allProperties();
    AnimationValueContext context;
    context.viewBox = LayoutSystem().getViewBox(handle);
    context.fontMetrics = metrics;
    bool changed = false;
    [&]<std::size_t... I>(std::index_sequence<I...>) {
      ((changed |=
        SampleShapeProperty(handle, bases, std::get<I>(source), std::get<I>(destination), context)),
       ...);
    }(std::make_index_sequence<std::tuple_size_v<decltype(source)>>{});
    if (changed) {
      computed = Computed(properties, style.properties()->unparsedProperties, warningSink);
    }
  }
  auto result = computed.properties;
  handle.emplace_or_replace<Computed>(std::move(computed));
  return result;
}

template <typename Output>
LineComponent EffectiveLine(EntityHandle handle, const LineComponent& line,
                            const ComputedStyleComponent& style, const FontMetrics& metrics,
                            Output& output) {
  LineComponent result = line;
  if (!HasContextualShapeLengths(handle) || !output.admitRecipeWork(handle, style)) {
    return result;
  }
  using Field = Lengthd LineComponent::*;
  const std::pair<std::string_view, Field> fields[] = {{"x1", &LineComponent::x1},
                                                       {"y1", &LineComponent::y1},
                                                       {"x2", &LineComponent::x2},
                                                       {"y2", &LineComponent::y2}};
  AnimationValueContext context;
  context.viewBox = LayoutSystem().getViewBox(handle);
  context.fontMetrics = metrics;
  for (const auto& [name, field] : fields) {
    if (const auto recipe = ContextualLengthFor(*handle.registry(), handle.entity(), name)) {
      context.extent = ShapeLengthExtent(name);
      if (const auto value = SampleContextualLengthRecipe(*recipe, line.*field, context)) {
        result.*field = *value;
      }
    }
  }
  return result;
}

#if defined(DONNER_APPLE_PREPARATION_MINSIZE)
#pragma clang attribute pop
#endif

bool ReserveComputedPathPayload(EntityHandle handle, const Path& path) {
  auto& registryContext = handle.registry()->ctx();
  if (!registryContext.contains<GeometryPreparationResourceBudget>()) {
    std::shared_ptr<DocumentResourceFamilyBudget> family;
    if (const auto* context = registryContext.find<DocumentResourceFamilyContext>()) {
      family = context->budget;
    }
    registryContext.emplace<GeometryPreparationResourceBudget>(std::move(family));
  }

  const std::optional<std::size_t> retainedBytes = path.retainedBytes();
  return retainedBytes.has_value() &&
         registryContext.get<GeometryPreparationResourceBudget>().reserve(handle.entity(),
                                                                          *retainedBytes);
}

void RemoveComputedPath(EntityHandle handle) {
  handle.remove<ComputedPathComponent>();
  if (auto* budget = handle.registry()->ctx().find<GeometryPreparationResourceBudget>()) {
    budget->release(handle.entity());
  }
}

std::optional<ParseDiagnostic> ParseDFromAttributes(PathComponent& properties,
                                                    const parser::PropertyParseFnParams& params) {
  if (params.explicitState != PropertyState::NotSet) {
    properties.d.set(params.explicitState, params.specificity);
    return std::nullopt;
  }

  if (const std::string_view* str = std::get_if<std::string_view>(&params.valueOrComponents)) {
    properties.d.set(RcString(*str), params.specificity);
  } else {
    auto maybeError = Parse(
        params,
        [](const parser::PropertyParseFnParams& params) {
          return parser::ParsePathDataProperty(params.components());
        },
        &properties.d);
    if (maybeError) {
      return std::move(maybeError.value());
    }
  }

  return std::nullopt;
}

/// Emplace or replace ComputedPathComponent only if the newly computed
/// path differs from any existing one. Suppressing the write when the
/// geometry is unchanged keeps entt's on_update<ComputedPathComponent>
/// signal a precise "geometry actually changed" edge - downstream
/// caches (e.g. the Geode path-encode cache) listen on that signal and rely
/// on it not firing for no-op regenerations.
///
/// \p sourcePathData records the path-data string the spline was parsed from, so a later pass
/// can recognize the spline as still current and skip the parse. Callers that did not produce
/// the spline by parsing path data leave it unset, which clears any key a previous producer
/// left behind - only a parse of path data may leave a key that matches a path-data string.
ComputedPathComponent* emplaceComputedPathIfChanged(
    EntityHandle handle, Path newPath, std::optional<RcString> sourcePathData = std::nullopt) {
  if (!ReserveComputedPathPayload(handle, newPath)) {
    RemoveComputedPath(handle);
    return nullptr;
  }
  if (auto* existing = handle.try_get<ComputedPathComponent>()) {
    if (existing->spline == newPath) {
      // Assign through the reference rather than re-emplacing, so the unchanged-geometry case
      // still does not fire on_update<ComputedPathComponent>.
      existing->sourcePathData = std::move(sourcePathData);
      return existing;
    }
  }

  // Aggregate-initialize the component complete with its key, rather than filling the key in
  // afterwards: `on_construct` and `on_update` listeners run inside `emplace_or_replace`, and a
  // two-step write would let them observe a keyless component. The arguments are positional, so
  // they track ComputedPathComponent's member order.
  return &handle.emplace_or_replace<ComputedPathComponent>(
      std::move(newPath), /*cachedLocalBounds=*/std::nullopt, std::move(sourcePathData));
}

/**
 * Concept for the callback type of \c ForEachShape
 *
 * Matches lambdas with this signature:
 * ```
 * template<typename T>
 * bool callback<T>();
 * ```
 *
 * For example:
 * ```
 * [&]<typename ShapeType>() -> bool {
 *    const auto& shape = registry.get<ShapeType>(entity);
 *    return shouldExit;
 * }
 * ```
 */
template <typename F, typename ComponentType>
concept ForEachCallback = requires(const F& f) {
  { f.template operator()<ComponentType>() } -> std::same_as<bool>;
};

/**
 * Helper to call the callback on each entt::type_list element. Short-circuits if the callback
returns true.
 *
 * @tparam TypeList Tuple of types to iterate over.
 * @tparam F Callback type. Must be callable with a single type parameter.
 * @tparam Indices Indices of the tuple.
 * @param f Callback.
 * @return true if the callback returns true for any element.
 * @return false if the callback returns false for all elements.
 */
template <typename TypeList, typename F, std::size_t... Indices>
  requires(ForEachCallback<F, typename entt::type_list_element<Indices, TypeList>::type> && ...)
constexpr bool ForEachShapeImpl(const F& f, std::index_sequence<Indices...>) {
  return (f.template operator()<typename entt::type_list_element<Indices, TypeList>::type>() ||
          ...);
}

/**
 * Iterate over a tuple at compile time, calling the callback on each element. Short-circuits if
 * the callback returns true.
 *
 * @tparam TypeList Tuple of types to iterate over.
 * @tparam F Callback type. Must be callable with a single type parameter.
 * @param f Callback.
 * @return true if the callback returns true for any element.
 */
template <typename TypeList, typename F>
constexpr bool ForEachShape(const F& f) {
  return ForEachShapeImpl<TypeList>(f, std::make_index_sequence<TypeList::size>{});
}

bool IsDisplayNone(EntityHandle handle, ParseWarningSink& warningSink) {
  const ComputedStyleComponent& style = StyleSystem().computeStyle(handle, warningSink);
  return style.properties() && style.properties()->display.get().value() == Display::None;
}

double CircleRadius(const CircleClipPath& circle, const Box2d& box, double x, double y,
                    const FontMetrics& metrics) {
  if (circle.radiusType == CircleClipPath::Radius::Length) {
    return circle.radius.toPixels(box, metrics, Lengthd::Extent::Mixed);
  }
  const std::array<double, 4> distances = {std::abs(x), std::abs(box.width() - x), std::abs(y),
                                           std::abs(box.height() - y)};
  return circle.radiusType == CircleClipPath::Radius::ClosestSide
             ? *std::min_element(distances.begin(), distances.end())
             : *std::max_element(distances.begin(), distances.end());
}

double EllipseRadius(RadialClipPath::Radius type, const Lengthd& radius, const Box2d& box,
                     const FontMetrics& metrics, Lengthd::Extent axis, double position) {
  if (type == RadialClipPath::Radius::Length) {
    return radius.toPixels(box, metrics, axis);
  }
  const double size = axis == Lengthd::Extent::X ? box.width() : box.height();
  return type == RadialClipPath::Radius::ClosestSide
             ? std::min(std::abs(position), std::abs(size - position))
             : std::max(std::abs(position), std::abs(size - position));
}

bool IsFiniteCircle(const Vector2d& center, double radius) {
  return radius > 0.0 && std::isfinite(center.x - radius) && std::isfinite(center.x + radius) &&
         std::isfinite(center.y - radius) && std::isfinite(center.y + radius);
}

bool IsFiniteEllipse(const Vector2d& center, double rx, double ry) {
  // The path builder also adds endpoints and subtracts bounds to obtain its center and radii.
  const std::array<double, 8> coordinates = {center.x - rx, center.x + rx, center.y - ry,
                                             center.y + ry, center.x * 2,  center.y * 2,
                                             rx * 2,        ry * 2};
  return rx > 0.0 && ry > 0.0 &&
         std::all_of(coordinates.begin(), coordinates.end(),
                     [](double value) { return std::isfinite(value); });
}

bool IsRenderableClipCoordinate(double value) {
  return std::isfinite(value) && std::abs(value) <= std::numeric_limits<float>::max();
}

using InsetCornerRadii = std::array<Vector2d, 4>;

/// Limit the used largest radius without overflowing sums or underflowing a common factor.
double InsetRadiusLimit(double largest, double first, double second, double side) {
  const double pairLargest = std::max(first, second);
  if (pairLargest == 0) {
    return largest;
  }
  const double sum = first / pairLargest + second / pairLargest;
  int largestExponent, sideExponent, pairExponent, adjustment;
  const double largestMantissa = std::frexp(largest, &largestExponent);
  const double sideMantissa = std::frexp(side, &sideExponent);
  const double pairMantissa = std::frexp(pairLargest, &pairExponent);
  const double mantissa =
      std::frexp(largestMantissa * sideMantissa / (pairMantissa * sum), &adjustment);
  const int exponent = largestExponent + sideExponent - pairExponent + adjustment;
  if (exponent > largestExponent || (exponent == largestExponent && mantissa >= largestMantissa)) {
    return largest;
  }
  return std::ldexp(mantissa, exponent);
}

double ScaleInsetRadius(double radius, double largest, double usedLargest) {
  if (usedLargest >= 1) {
    return radius * (usedLargest / largest);
  }
  return (radius / largest) * usedLargest;
}

void ConstrainInsetRadii(InsetCornerRadii& radii, const Vector2d& size) {
  double largest = 0;
  for (const Vector2d& radius : radii) {
    largest = std::max({largest, radius.x, radius.y});
  }
  if (largest == 0) {
    return;
  }
  const double usedLargest =
      std::min({largest, InsetRadiusLimit(largest, radii[0].x, radii[1].x, size.x),
                InsetRadiusLimit(largest, radii[1].y, radii[2].y, size.y),
                InsetRadiusLimit(largest, radii[2].x, radii[3].x, size.x),
                InsetRadiusLimit(largest, radii[3].y, radii[0].y, size.y)});
  for (Vector2d& radius : radii) {
    if (usedLargest < largest) {
      radius.x = ScaleInsetRadius(radius.x, largest, usedLargest);
      radius.y = ScaleInsetRadius(radius.y, largest, usedLargest);
    }
    if (radius.x == 0 || radius.y == 0) {
      radius = Vector2d();
    }
  }
}

double InsetRadiusPixels(const Lengthd& radius, const Box2d& reference, const FontMetrics& metrics,
                         Lengthd::Extent axis) {
  if (!std::isfinite(radius.value) || radius.value < 0) {
    return std::numeric_limits<double>::quiet_NaN();
  }
  if (radius.unit != Lengthd::Unit::Percent) {
    return radius.toPixels(reference, metrics, axis);
  }
  const double extent = axis == Lengthd::Extent::X ? reference.width() : reference.height();
  if (!std::isfinite(extent)) {
    return std::numeric_limits<double>::quiet_NaN();
  }
  int radiusExponent, extentExponent;
  const double radiusMantissa = std::frexp(radius.value, &radiusExponent);
  const double extentMantissa = std::frexp(extent, &extentExponent);
  return std::ldexp(radiusMantissa * extentMantissa / 100, radiusExponent + extentExponent);
}

std::optional<InsetCornerRadii> ResolveInsetRadii(const InsetClipPath& inset,
                                                  const Box2d& reference,
                                                  const FontMetrics& metrics,
                                                  const Vector2d& size) {
  InsetCornerRadii radii;
  for (std::size_t i = 0; i < radii.size(); ++i) {
    radii[i] = Vector2d(InsetRadiusPixels(inset.radiiX[i], reference, metrics, Lengthd::Extent::X),
                        InsetRadiusPixels(inset.radiiY[i], reference, metrics, Lengthd::Extent::Y));
    if (!std::isfinite(radii[i].x) || !std::isfinite(radii[i].y) || radii[i].x < 0 ||
        radii[i].y < 0) {
      return std::nullopt;
    }
  }
  ConstrainInsetRadii(radii, size);
  return radii;
}

Path BuildRoundedInsetClip(const Box2d& rect, const InsetCornerRadii& radii) {
  if (std::all_of(radii.begin(), radii.end(),
                  [](const Vector2d& radius) { return radius.x == 0 && radius.y == 0; })) {
    return PathBuilder(4).addRect(rect).build();
  }
  constexpr double kKappa = 0.5522847498;
  const double left = rect.topLeft.x, top = rect.topLeft.y;
  const double right = rect.bottomRight.x, bottom = rect.bottomRight.y;
  const Vector2d& tl = radii[0];
  const Vector2d& tr = radii[1];
  const Vector2d& br = radii[2];
  const Vector2d& bl = radii[3];
  PathBuilder builder(17);
  builder.moveTo({left + tl.x, top}).lineTo({right - tr.x, top});
  if (tr.x > 0) {
    builder.curveTo({right - tr.x + tr.x * kKappa, top}, {right, top + tr.y - tr.y * kKappa},
                    {right, top + tr.y});
  }
  builder.lineTo({right, bottom - br.y});
  if (br.x > 0) {
    builder.curveTo({right, bottom - br.y + br.y * kKappa}, {right - br.x + br.x * kKappa, bottom},
                    {right - br.x, bottom});
  }
  builder.lineTo({left + bl.x, bottom});
  if (bl.x > 0) {
    builder.curveTo({left + bl.x - bl.x * kKappa, bottom}, {left, bottom - bl.y + bl.y * kKappa},
                    {left, bottom - bl.y});
  }
  builder.lineTo({left, top + tl.y});
  if (tl.x > 0) {
    builder.curveTo({left, top + tl.y - tl.y * kKappa}, {left + tl.x - tl.x * kKappa, top},
                    {left + tl.x, top});
  }
  return builder.closePath().build();
}

Path BuildPolygonClipPath(const PolygonClipPath& polygon, const Box2d& box,
                          const FontMetrics& metrics) {
  PathBuilder builder(polygon.vertices.size());
  bool first = true;
  for (const auto& vertex : polygon.vertices) {
    const Vector2d point =
        box.topLeft + Vector2d(vertex.x.toPixels(box, metrics, Lengthd::Extent::X),
                               vertex.y.toPixels(box, metrics, Lengthd::Extent::Y));
    if (!IsRenderableClipCoordinate(point.x) || !IsRenderableClipCoordinate(point.y)) {
      return {};
    }
    if (first) {
      builder.moveTo(point);
      first = false;
    } else {
      builder.lineTo(point);
    }
  }
  Path path = builder.closePath().build();
  const Box2d bounds = path.bounds();
  if (!IsRenderableClipCoordinate(bounds.width()) || !IsRenderableClipCoordinate(bounds.height())) {
    return {};
  }
  return path;
}

bool PathClipCoordinatesFit(const Path& path, const Vector2d& origin) {
  if (path.points().empty()) {
    return false;
  }
  Box2d bounds = Box2d::CreateEmpty(path.points().front() + origin);
  for (const Vector2d& source : path.points()) {
    const Vector2d point = source + origin;
    if (!IsRenderableClipCoordinate(point.x) || !IsRenderableClipCoordinate(point.y)) {
      return false;
    }
    bounds.addPoint(point);
  }
  return IsRenderableClipCoordinate(bounds.width()) && IsRenderableClipCoordinate(bounds.height());
}

Path BuildClosedPathClip(const Path& path, const Vector2d& origin) {
  PathBuilder builder(path.points().size());
  path.forEach([&](Path::Verb verb, std::span<const Vector2d> points) {
    switch (verb) {
      case Path::Verb::MoveTo: builder.closePath().moveTo(points[0] + origin); break;
      case Path::Verb::LineTo: builder.lineTo(points[0] + origin); break;
      case Path::Verb::QuadTo: builder.quadTo(points[0] + origin, points[1] + origin); break;
      case Path::Verb::CurveTo:
        builder.curveTo(points[0] + origin, points[1] + origin, points[2] + origin);
        break;
      case Path::Verb::ClosePath: builder.closePath(); break;
    }
  });
  return builder.closePath().build();
}

struct ActiveTransformBoxEntities {
  SmallVector<Entity, 8> entities;
};

class ScopedActiveTransformBox {
public:
  ScopedActiveTransformBox(Registry& registry, Entity entity)
      : state_(registry.ctx().contains<ActiveTransformBoxEntities>()
                   ? registry.ctx().get<ActiveTransformBoxEntities>()
                   : registry.ctx().emplace<ActiveTransformBoxEntities>()) {
    for (Entity active : state_.entities) {
      if (active == entity) {
        return;
      }
    }
    state_.entities.push_back(entity);
    active_ = true;
  }

  ~ScopedActiveTransformBox() {
    if (active_) {
      state_.entities.pop_back();
    }
  }

  ScopedActiveTransformBox(const ScopedActiveTransformBox&) = delete;
  ScopedActiveTransformBox& operator=(const ScopedActiveTransformBox&) = delete;

  bool entered() const { return active_; }

private:
  ActiveTransformBoxEntities& state_;
  bool active_ = false;
};

class ReferenceBoundsAccumulator {
public:
  /// With @p collector, the accumulator collects geometry there instead of bounding it.
  ReferenceBoundsAccumulator(ShapeSystem& shapes, EntityHandle root,
                             const Transform2d& targetFromWorld, bool includeStroke,
                             CircleClipGeometryBudget* budget,
                             const BoundsGeometryCollector* collector = nullptr,
                             bool relativeToRoot = false)
      : shapes_(shapes),
        root_(root),
        targetFromWorld_(targetFromWorld),
        includeStroke_(includeStroke),
        budget_(budget),
        collector_(collector),
        relativeToRoot_(relativeToRoot) {
    if (const auto* document = root.registry()->ctx().find<SVGDocumentContext>()) {
      conditionalContext_ = {.userLanguages = document->userLanguages,
                             .supportedExtensions = document->supportedExtensions};
    } else {
      static const std::vector<RcString> kDefaultUserLanguages = {RcString("en")};
      conditionalContext_ = {.userLanguages = kDefaultUserLanguages};
    }
  }

  void run(EntityHandle root) {
    Registry& registry = *root.registry();
    SmallVector<Entity, 4> stack;
    stack.push_back(root.entity());
    while (!stack.empty()) {
      const Entity entity = stack[stack.size() - 1];
      stack.pop_back();
      const EntityHandle current(registry, entity);
      if (!visit(current)) {
        continue;
      }
      const EntityHandle light = LightElement(current);
      const auto* type = light.try_get<ElementTypeComponent>();
      if (type && type->type() == ElementType::Switch) {
        const Entity selected = SelectSwitchChild(registry, entity, conditionalContext_);
        if (selected != entt::null) {
          stack.push_back(selected);
        }
        continue;
      }
      const auto& tree = current.get<donner::components::TreeComponent>();
      for (Entity child = tree.lastChild(); child != entt::null;
           child = registry.get<donner::components::TreeComponent>(child).previousSibling()) {
        stack.push_back(child);
      }
    }
  }

  void runRelativeToRoot(EntityHandle root) {
    Registry& registry = *root.registry();
    struct StackEntry {
      Entity entity;
      Transform2d rootFromEntity;
    };
    SmallVector<StackEntry, 8> stack;
    stack.push_back({root.entity(), Transform2d()});
    while (!stack.empty()) {
      const StackEntry entry = stack[stack.size() - 1];
      stack.pop_back();
      const EntityHandle current(registry, entry.entity);
      if (!visitRelative(current, entry.rootFromEntity)) {
        continue;
      }
      const Transform2d rootFromContent =
          LayoutSystem().getEntityContentFromEntityTransform(current) * entry.rootFromEntity;
      pushRelativeChildren(current, rootFromContent, stack);
    }
  }

  bool visitRelative(EntityHandle child, const Transform2d& rootFromChild) {
    if (failed_ || (budget_ && !budget_->reserve(1))) {
      failed_ = true;
      return false;
    }
    const EntityHandle light = LightElement(child);
    if (shouldSkipForBounds(child, light)) {
      return false;
    }
    accumulatePath(child, rootFromChild);
    if (failed_) {
      return false;
    }
    accumulateSizedElement(child, rootFromChild);
    if (failed_ || accumulateText(child, &rootFromChild) || failed_) {
      return false;
    }
    return !RendersWithoutChildren(light.try_get<RenderingBehaviorComponent>());
  }

  bool visit(EntityHandle child) {
    if (failed_ || (budget_ && !budget_->reserve(1))) {
      failed_ = true;
      return false;
    }
    const EntityHandle light = LightElement(child);
    if (shouldSkipForBounds(child, light)) {
      return false;
    }

    const auto& absoluteTransform = LayoutSystem().getAbsoluteTransformComponent(child);
    if (!absoluteTransform.valid) {
      return false;
    }
    const Transform2d worldFromChild = absoluteTransform.worldFromEntity;
    accumulatePath(child, worldFromChild);
    if (failed_) {
      return false;
    }
    accumulateSizedElement(child, worldFromChild * targetFromWorld_);
    if (failed_ || accumulateText(child) || failed_) {
      return false;
    }
    // Children that are never rendered on their own, such as foreignObject content, add nothing.
    return !RendersWithoutChildren(light.try_get<RenderingBehaviorComponent>());
  }

  std::optional<Box2d> result() const { return failed_ ? std::nullopt : bounds_; }

  bool failed() const { return failed_; }

private:
  template <typename Stack>
  void pushRelativeChild(Registry& registry, Entity childEntity, const Transform2d& rootFromContent,
                         Stack& stack) const {
    const EntityHandle childHandle(registry, childEntity);
    const EntityHandle childLight = LightElement(childHandle);
    const auto* behavior = childLight.try_get<RenderingBehaviorComponent>();
    Transform2d parentFromChild;
    if (!behavior || behavior->appliesSelfTransform) {
      const std::optional<Transform2d> maybeParentFromChild =
          LayoutSystem().tryGetEntityFromParentTransform(childHandle);
      if (!maybeParentFromChild.has_value()) {
        return;
      }
      parentFromChild = *maybeParentFromChild;
    }
    stack.push_back({childEntity, parentFromChild * rootFromContent});
  }

  template <typename Stack>
  void pushRelativeChildren(EntityHandle current, const Transform2d& rootFromContent,
                            Stack& stack) const {
    Registry& registry = *current.registry();
    const EntityHandle light = LightElement(current);
    const auto* type = light.try_get<ElementTypeComponent>();
    if (type && type->type() == ElementType::Switch) {
      const Entity selected = SelectSwitchChild(registry, current.entity(), conditionalContext_);
      if (selected != entt::null) {
        pushRelativeChild(registry, selected, rootFromContent, stack);
      }
      return;
    }
    const auto& tree = current.get<donner::components::TreeComponent>();
    for (Entity child = tree.lastChild(); child != entt::null;
         child = registry.get<donner::components::TreeComponent>(child).previousSibling()) {
      pushRelativeChild(registry, child, rootFromContent, stack);
    }
  }

  bool shouldSkipForBounds(EntityHandle child, EntityHandle light) {
    const bool isRoot = child.entity() == root_.entity();
    if (IsNonrenderedForBounds(child, light, isRoot) || isHiddenByDisplay(child)) {
      return true;
    }
    if (isRoot) {
      return false;
    }
    const auto* conditional = light.try_get<ConditionalProcessingComponent>();
    return conditional && !EvaluateConditionalProcessing(*conditional, conditionalContext_);
  }

  /// Add a box already in the target space.
  void add(const Box2d& bounds) {
    if (collector_) {
      addBox(bounds, Transform2d());
    } else {
      accumulate(bounds);
    }
  }

  void addBox(const Box2d& box, const Transform2d& targetFromBox) {
    if (collector_) {
      if (!IsFiniteBox(box)) {
        RejectGeometry(budget_, failed_);
        return;
      }
      collector_->pieces.push_back(
          BoundsGeometryPiece{.spaceFromPiece = targetFromBox, .geometry = box});
      return;
    }
    accumulate(targetFromBox.transformBox(box));
  }

  void addPath(EntityHandle source, const Path& path, const Transform2d& targetFromPath) {
    if (collector_) {
      std::shared_ptr<const Path> shared =
          collector_->paths.share(*source.registry(), source.entity(), path, collector_->budget);
      if (!shared) {
        // Past the allowance, or on a rare hash collision, the path's own box stands in for it.
        // Under a rotation or skew that box bounds the path more loosely, so objectBoundingBox
        // effects scale against a larger box than in-document: an intended degradation, and the
        // bound still contains the path.
        addBox(path.bounds(), targetFromPath);
        return;
      }
      collector_->pieces.push_back(
          BoundsGeometryPiece{.spaceFromPiece = targetFromPath, .geometry = std::move(shared)});
      return;
    }
    accumulate(path.transformedBounds(targetFromPath));
  }

  void accumulate(const Box2d& bounds) {
    if (!IsFiniteBox(bounds)) {
      RejectGeometry(budget_, failed_);
      return;
    }
    bounds_ = bounds_ ? Box2d::Union(*bounds_, bounds) : bounds;
  }

  ComputedPathComponent* referencePath(EntityHandle child) {
    if (const auto* shadow = child.try_get<ShadowEntityComponent>()) {
      // Reference bounds do not need the renderer's cache-sharing identity. Selecting the
      // occurrence's prepared path directly avoids an unadmitted full-path equality scan.
      const Entity owner =
          child.all_of<ComputedInstanceGeometryComponent>() ? child.entity() : shadow->lightEntity;
      return child.registry()->try_get<ComputedPathComponent>(owner);
    }
    return shapes_.createComputedPathIfShape(
        child, LayoutSystem::resolveFontMetrics(*child.registry(), child.entity(), Box2d()),
        warningSink_);
  }

  void accumulatePath(EntityHandle child, const Transform2d& worldFromChild) {
    ComputedPathComponent* path = referencePath(child);
    if (!path) {
      return;
    }
    // Even a fill-only reference box scans the entire path; admit that scan before it begins.
    if (!ReservePathGeometry(budget_, path->spline)) {
      RejectGeometry(budget_, failed_);
      return;
    }
    addPath(child, path->spline, worldFromChild * targetFromWorld_);
    if (!includeStroke_) {
      return;
    }
    if (const auto bounds = StrokeBounds(child, path->spline, worldFromChild, targetFromWorld_,
                                         budget_, relativeToRoot_, failed_)) {
      add(*bounds);
    }
  }

  /// The element \p child instantiates, or \p child itself outside a shadow tree.
  static EntityHandle LightElement(EntityHandle child) {
    if (const auto* shadow = child.try_get<ShadowEntityComponent>()) {
      return EntityHandle(*child.registry(), shadow->lightEntity);
    }
    return child;
  }

  /// Whether \p handle is an instantiated shadow-only root (such as a `<use>` copy of `<symbol>`).
  static bool IsShadowOnlyInstanceRoot(EntityHandle handle, EntityHandle light) {
    if (handle.all_of<ShadowTreeRootComponent>()) {
      return true;
    }
    const auto* type = light.try_get<ElementTypeComponent>();
    return handle.entity() == ExternalUseInstanceRoot(*handle.registry()) && type &&
           type->type() == ElementType::Symbol;
  }

  /// Whether @p type is an SVG container whose direct bounds query traverses its rendered children
  /// even though it is not rendered on its own as a descendant of an ancestor container.
  static bool IsNonrenderedContainerType(ElementType type) {
    switch (type) {
      case ElementType::ClipPath:
      case ElementType::Defs:
      case ElementType::Marker:
      case ElementType::Mask:
      case ElementType::Pattern:
      case ElementType::Symbol: return true;
      default: return false;
    }
  }

  /// Per SVG 2 section 7.12, never-rendered elements and their subtrees do not contribute to an
  /// ancestor's bounding box, while container elements still bound their own children when queried
  /// directly (for example CSS basic-shape `clip-path` reference boxes on `<clipPath>`).
  static bool IsNonrenderedForBounds(EntityHandle child, EntityHandle light, bool isRoot) {
    const auto* type = light.try_get<ElementTypeComponent>();
    if (type && (type->type() == ElementType::Unknown || IsFilterElementFamily(type->type()))) {
      return true;
    }
    if (isRoot && type && IsNonrenderedContainerType(type->type())) {
      return false;
    }
    const auto* behavior = light.try_get<RenderingBehaviorComponent>();
    if (!behavior) {
      return false;
    }
    if (behavior->behavior == RenderingBehavior::Nonrenderable) {
      return true;
    }
    return behavior->behavior == RenderingBehavior::ShadowOnlyChildren &&
           !IsShadowOnlyInstanceRoot(child, light);
  }

  /// Whether `display: none` removes \p child from the bounds. It does not empty the content of a
  /// referenced pattern or marker.
  bool isHiddenByDisplay(EntityHandle child) {
    return IsDisplayNone(child, warningSink_) &&
           ReferencedPatternOrMarkerRoot(*child.registry(), child.entity()) == entt::null;
  }

  void accumulateSizedElement(EntityHandle child, const Transform2d& targetFromChild) {
    const EntityHandle light = LightElement(child);
    const auto* type = light.try_get<ElementTypeComponent>();
    if (!type ||
        (type->type() != ElementType::Image && type->type() != ElementType::ForeignObject)) {
      return;
    }
    // Structural type and fallback dimensions live on the light element. Any instance sizing
    // wins, while the caller always supplies the occurrence's transform.
    if (const auto* sized = child.try_get<ComputedShadowSizedElementComponent>()) {
      addBox(sized->bounds, targetFromChild);
    } else if (const auto* sized = child.try_get<ComputedSizedElementComponent>()) {
      addBox(sized->bounds, targetFromChild);
    } else if (const auto* sized = light.try_get<ComputedSizedElementComponent>()) {
      addBox(sized->bounds, targetFromChild);
    } else if (light.all_of<SizedElementComponent, donner::components::TreeComponent>()) {
      const ComputedStyleComponent& style = StyleSystem().computeStyle(light, warningSink_);
      const ComputedSizedElementComponent& computed =
          LayoutSystem().createComputedSizedElementComponentWithStyle(
              light, style,
              LayoutSystem::resolveFontMetrics(*light.registry(), light.entity(), Box2d()),
              warningSink_);
      addBox(computed.bounds, targetFromChild);
    }
  }

  bool accumulateText(EntityHandle entity, const Transform2d* rootFromChild = nullptr) {
#ifdef DONNER_TEXT_ENABLED
    auto* textEngine = entity.registry()->ctx().find<TextEngine>();
    if (!textEngine) {
      return false;
    }
    EntityHandle geometryEntity = entity;
    EntityHandle transformEntity = entity;
    const components::ComputedTextComponent* authoredText = nullptr;
    if (const auto* shadow = entity.try_get<ShadowEntityComponent>()) {
      geometryEntity = EntityHandle(*entity.registry(), shadow->lightEntity);
    }
    const Entity textRoot = textEngine->textRootEntity(geometryEntity);
    if (textRoot == entt::null ||
        (entity.entity() != root_.entity() && geometryEntity.entity() != textRoot)) {
      return false;
    }
    std::size_t localWork = CircleClipGeometryBudget::kMaximumWork;
    std::size_t& remainingWork = budget_ ? budget_->remainingWork : localWork;
    std::optional<TextStyleContext> styleContext;
    if (entity.all_of<ShadowEntityComponent>()) {
      authoredText = entity.registry()->try_get<components::ComputedTextComponent>(textRoot);
      if (!authoredText) {
        RejectGeometry(budget_, failed_);
        return true;
      }
      styleContext = BuildShadowTextStyleContext(*entity.registry(), entity.entity(), *authoredText,
                                                 &remainingWork);
      if (!styleContext) {
        RejectGeometry(budget_, failed_);
        return true;
      }
    } else {
      transformEntity = EntityHandle(*entity.registry(), textRoot);
    }
    accumulateTextGeometry(*textEngine, geometryEntity, transformEntity, std::move(styleContext),
                           remainingWork, rootFromChild);
    return true;
#else
    (void)entity;
    (void)rootFromChild;
    return false;
#endif
  }

#ifdef DONNER_TEXT_ENABLED
  static Transform2d ResolveTextTransform(EntityHandle transformEntity,
                                          const Transform2d* rootFromChild) {
    return rootFromChild ? *rootFromChild
                         : LayoutSystem().getEntityFromWorldTransform(transformEntity);
  }

  void accumulateTextGeometry(TextEngine& textEngine, EntityHandle geometryEntity,
                              EntityHandle transformEntity,
                              std::optional<TextStyleContext> styleContext,
                              std::size_t& remainingWork,
                              const Transform2d* rootFromChild = nullptr) {
    const Transform2d worldFromText = ResolveTextTransform(transformEntity, rootFromChild);
    if (!budget_ && !includeStroke_ && !styleContext) {
      // Preserve the existing public object-bounds query; circle reference queries always carry
      // a budget and must not enter this painted-cache construction path.
      const Box2d bounds = textEngine.computedObjectBoundingBox(geometryEntity);
      if (!bounds.isEmpty()) {
        addBox(bounds, worldFromText * targetFromWorld_);
      }
      return;
    }
    const auto geometry = textEngine.referenceGeometry(
        geometryEntity, includeStroke_, remainingWork, styleContext ? &*styleContext : nullptr);
    if (!geometry) {
      RejectGeometry(budget_, failed_);
      return;
    }
    if (geometry->objectBounds) {
      addBox(*geometry->objectBounds, worldFromText * targetFromWorld_);
    }
    for (const auto& glyph : geometry->outlines) {
      const EntityHandle source(*geometryEntity.registry(), glyph.sourceEntity);
      if (const auto bounds = StrokeBounds(source, glyph.path, worldFromText, targetFromWorld_,
                                           budget_, true, failed_)) {
        add(*bounds);
      }
      if (failed_) {
        return;
      }
    }
  }

#endif

  ShapeSystem& shapes_;
  EntityHandle root_;
  const Transform2d& targetFromWorld_;
  bool includeStroke_;
  CircleClipGeometryBudget* budget_;
  const BoundsGeometryCollector* collector_;
  bool relativeToRoot_;
  ConditionalProcessingContext conditionalContext_;
  ParseWarningSink warningSink_ = ParseWarningSink::Disabled();
  std::optional<Box2d> bounds_;
  bool failed_ = false;
};

}  // namespace

double ResolveComputedStrokeWidth(EntityHandle handle) {
  const auto* style = handle.try_get<ComputedStyleComponent>();
  if (style == nullptr || style->properties() == nullptr) {
    return 0.0;
  }
  return LayoutSystem::resolveStrokeWidth(handle, handle,
                                          style->properties()->strokeWidth.get().value());
}

EntityHandle ShapeSystem::geometryHandle(EntityHandle instance) {
  const auto* shadow = instance.try_get<ShadowEntityComponent>();
  if (!shadow) {
    return instance;
  }
  const EntityHandle light(*instance.registry(), shadow->lightEntity);
  if (!instance.all_of<ComputedInstanceGeometryComponent>()) {
    return light;
  }
  const auto* instancePath = instance.try_get<ComputedPathComponent>();
  const auto* lightPath = light.try_get<ComputedPathComponent>();
  // Identical instance geometry retains the source's renderer cache and batching identity.
  return instancePath && lightPath && HasIdenticalPathData(instancePath->spline, lightPath->spline)
             ? light
             : instance;
}

void ShapeSystem::instantiateShadowComputedPaths(Registry& registry,
                                                 std::span<const Entity> entities,
                                                 ParseWarningSink& warningSink) {
  for (Entity entity : entities) {
    instantiateShadowComputedPath(EntityHandle(registry, entity), warningSink);
  }
}

ComputedPathComponent* ShapeSystem::createComputedPathIfShape(EntityHandle handle,
                                                              const FontMetrics& fontMetrics,
                                                              ParseWarningSink& warningSink) {
  const EntityHandle geometry = geometryHandle(handle);
  if (geometry.entity() != handle.entity()) {
    return geometry.try_get<ComputedPathComponent>();
  }
  ComputedPathComponent* computedPath = handle.try_get<ComputedPathComponent>();
  const auto* renderState = handle.registry()->ctx().find<RenderTreeState>();
  const bool needsRestyle = renderState && renderState->needsFullStyleRecompute;
  if (computedPath && !needsRestyle) {
    return computedPath;
  }

  ForEachShape<AllShapes>([&]<typename ShapeType>() -> bool {
    using ShapeComponent = ShapeType;
    bool shouldExit = false;

    if (handle.all_of<ShapeComponent>()) {
      const ComputedStyleComponent& style = StyleSystem().computeStyle(handle, warningSink);
      computedPath = createComputedShapeWithStyle(handle, handle.get<ShapeComponent>(), style,
                                                  fontMetrics, warningSink);
      // Note the computedPath may be null if the shape failed to instantiate due to an error (like
      // having zero points), when this occurs no other shapes will match and we should exit early.
      shouldExit = true;
    }

    return shouldExit;
  });

  return computedPath;
}

void ShapeSystem::preparePendingGeometryForPublicQuery(Registry& registry) {
  LayoutSystem::preparePendingLayoutForPublicQuery(registry);
  auto* state = registry.ctx().find<RenderTreeState>();
  if (state && !state->preRenderGeometryCurrent) {
    ParseWarningSink disabledSink = ParseWarningSink::Disabled();
    StyleSystem().computeAllStyles(registry, disabledSink,
                                   StyleSystem::FullRestyle::ComputeMissing);
    ShapeSystem().instantiateAllComputedPaths(registry, disabledSink);
    state->preRenderGeometryCurrent = true;
  }
}

void ShapeSystem::preparePendingGeometryForPublicQuery(EntityHandle handle) {
  Registry& registry = *handle.registry();
  preparePendingGeometryForPublicQuery(registry);
  // During a pending full restyle, createComputedPathIfShape() computes the path again anyway.
  const auto* renderState = registry.ctx().find<RenderTreeState>();
  const auto* dirty = handle.try_get<DirtyFlagsComponent>();
  if ((renderState && renderState->needsFullStyleRecompute) || !dirty ||
      !dirty->test(DirtyFlagsComponent::Style)) {
    return;
  }

  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  const ComputedStyleComponent& style = StyleSystem().computeStyle(handle, disabledSink);
  ForEachShape<AllShapes>([&]<typename ShapeType>() {
    const auto* shape = handle.try_get<ShapeType>();
    if (shape) {
      ShapeSystem().createComputedShapeWithStyle(
          handle, *shape, style, fontMetricsForElement(registry, handle.entity()), disabledSink);
    }
    return shape != nullptr;
  });
}

void ShapeSystem::ensureTransformReferenceBoxProvider(Registry& registry) {
  if (!registry.ctx().contains<TransformReferenceBoxProvider>()) {
    registry.ctx().emplace<TransformReferenceBoxProvider>(TransformReferenceBoxProvider{
        .resolve = [](Registry& reg, Entity entity, bool includeStroke) -> std::optional<Box2d> {
          return ShapeSystem().getLocalTransformReferenceBox(EntityHandle(reg, entity),
                                                             includeStroke);
        },
    });
  }
}

std::optional<Box2d> ShapeSystem::getLocalTransformReferenceBox(EntityHandle handle,
                                                                bool includeStroke) {
  ScopedActiveTransformBox activeGuard(*handle.registry(), handle.entity());
  if (!activeGuard.entered()) {
    return std::nullopt;
  }
  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  if (IsDisplayNone(handle, disabledSink)) {
    return std::nullopt;
  }
  const ScopedTextPathBoundsWorkEpoch textPathWorkEpoch(*handle.registry());
  const Transform2d identity;
  ReferenceBoundsAccumulator accumulator(*this, handle, identity, includeStroke,
                                         /*budget=*/nullptr, /*collector=*/nullptr,
                                         /*relativeToRoot=*/true);
  accumulator.runRelativeToRoot(handle);
  return accumulator.result();
}

void ShapeSystem::instantiateAllComputedPaths(Registry& registry, ParseWarningSink& warningSink) {
  ensureTransformReferenceBoxProvider(registry);
  for (auto [entity, state] : registry.view<ComputedInstanceGeometryComponent>().each()) {
    state.prepared = false;
  }
  ForEachShape<AllShapes>([&]<typename ShapeType>() {
    for (auto view = registry.view<ShapeType, ComputedStyleComponent>(); auto entity : view) {
      auto [shape, style] = view.get(entity);
      const bool needsFontTableMetrics = ShapeUsesFontMetricUnit(shape, style);
      const FontMetrics metrics = fontMetricsForElement(registry, entity, needsFontTableMetrics);
      createComputedShapeWithStyle(EntityHandle(registry, entity), shape, style, metrics,
                                   warningSink);
    }

    const bool shouldExit = false;
    return shouldExit;
  });
  for (Entity entity : registry.view<ShadowEntityComponent, ComputedStyleComponent>()) {
    instantiateShadowComputedPath(EntityHandle(registry, entity), warningSink);
  }
}

std::optional<Box2d> ShapeSystem::getShapeBounds(EntityHandle handle,
                                                 CircleClipGeometryBudget* budget) {
  const auto& absoluteTransform = LayoutSystem().getAbsoluteTransformComponent(handle);
  if (!absoluteTransform.valid) {
    return std::nullopt;
  }
  const Transform2d outerEntityFromWorld = absoluteTransform.worldFromEntity.inverse();

  return getTransformedShapeBounds(handle, outerEntityFromWorld, /*includeStroke=*/false, budget);
}

bool ShapeSystem::collectShapeGeometry(EntityHandle handle, const Transform2d& spaceFromEntity,
                                       const BoundsGeometryCollector& collector) {
  const auto& absoluteTransform = LayoutSystem().getAbsoluteTransformComponent(handle);
  if (!absoluteTransform.valid) {
    return true;
  }
  const Transform2d spaceFromWorld = absoluteTransform.worldFromEntity.inverse() * spaceFromEntity;
  const ScopedTextPathBoundsWorkEpoch textPathWorkEpoch(*handle.registry());
  std::vector<BoundsGeometryPiece>& pieces = collector.pieces;
  const std::size_t firstPiece = pieces.size();
  ReferenceBoundsAccumulator accumulator(*this, handle, spaceFromWorld, false, nullptr, &collector);
  accumulator.run(handle);
  if (accumulator.failed()) {
    pieces.erase(pieces.begin() + static_cast<std::ptrdiff_t>(firstPiece), pieces.end());
    return false;
  }
  return true;
}

Path ShapeSystem::strokeOutlineInWorld(EntityHandle handle, const Path& path,
                                       const Transform2d& worldFromPath, bool includeUnpainted,
                                       bool* usedCoarserOutline, bool* outlineRefused) {
  bool failed = false;
  const auto outline = MakeStrokeOutline(handle, path, worldFromPath, nullptr,
                                         /*geometryMustStayLocal=*/false, includeUnpainted, failed);
  if (usedCoarserOutline != nullptr) {
    *usedCoarserOutline = outline && outline->usedCoarserOutline;
  }
  if (outlineRefused != nullptr) {
    *outlineRefused = !outline && failed;
  }
  return outline ? outline->path.transformed(outline->worldFromOutline) : Path();
}

std::optional<Box2d> ShapeSystem::getStrokeBounds(EntityHandle handle) {
  const auto& absoluteTransform = LayoutSystem().getAbsoluteTransformComponent(handle);
  if (!absoluteTransform.valid) {
    return std::nullopt;
  }
  const Transform2d outerEntityFromWorld = absoluteTransform.worldFromEntity.inverse();
  return getTransformedShapeBounds(handle, outerEntityFromWorld, true);
}

Path ShapeSystem::circleClipPath(EntityHandle handle, const CircleClipPath& circle,
                                 CircleClipGeometryBudget& budget) {
  if (budget.rejected) {
    return {};
  }
  const std::optional<Box2d> box = getCircleReferenceBox(handle, circle.box, budget);
  const auto* style = handle.try_get<ComputedStyleComponent>();
  if (!box || !style || !style->properties()) {
    return {};
  }
  const FontMetrics metrics = clipPathFontMetrics(handle, *style->properties());
  const double offsetX = circle.x.offset.toPixels(*box, metrics, Lengthd::Extent::X);
  const double offsetY = circle.y.offset.toPixels(*box, metrics, Lengthd::Extent::Y);
  const double x = circle.x.fromFarEdge ? box->width() - offsetX : offsetX;
  const double y = circle.y.fromFarEdge ? box->height() - offsetY : offsetY;
  const double radius = CircleRadius(circle, *box, x, y, metrics);
  const Vector2d center = box->topLeft + Vector2d(x, y);
  if (!IsFiniteCircle(center, radius)) {
    return {};
  }
  Path result = PathBuilder(32).addCircle(center, radius).build();
  if (!ReservePathGeometry(&budget, result)) {
    return {};
  }
  return result;
}

Path ShapeSystem::ellipseClipPath(EntityHandle handle, const EllipseClipPath& ellipse,
                                  CircleClipGeometryBudget& budget) {
  if (budget.rejected) {
    return {};
  }
  const std::optional<Box2d> box = getCircleReferenceBox(handle, ellipse.box, budget);
  const auto* style = handle.try_get<ComputedStyleComponent>();
  if (!box || !style || !style->properties()) {
    return {};
  }
  const FontMetrics metrics = clipPathFontMetrics(handle, *style->properties());
  const double offsetX = ellipse.x.offset.toPixels(*box, metrics, Lengthd::Extent::X);
  const double offsetY = ellipse.y.offset.toPixels(*box, metrics, Lengthd::Extent::Y);
  const double x = ellipse.x.fromFarEdge ? box->width() - offsetX : offsetX;
  const double y = ellipse.y.fromFarEdge ? box->height() - offsetY : offsetY;
  const double rx =
      EllipseRadius(ellipse.radiusXType, ellipse.radiusX, *box, metrics, Lengthd::Extent::X, x);
  const double ry =
      EllipseRadius(ellipse.radiusYType, ellipse.radiusY, *box, metrics, Lengthd::Extent::Y, y);
  const Vector2d center = box->topLeft + Vector2d(x, y);
  if (!IsFiniteEllipse(center, rx, ry)) {
    return {};
  }
  Path result = PathBuilder(32)
                    .addEllipse(Box2d(center - Vector2d(rx, ry), center + Vector2d(rx, ry)))
                    .build();
  if (!ReservePathGeometry(&budget, result)) {
    return {};
  }
  return result;
}

Path ShapeSystem::polygonClipPath(EntityHandle handle, const PolygonClipPath& polygon,
                                  CircleClipGeometryBudget& budget) {
  const std::size_t count = polygon.vertices.size();
  if (count > PolygonClipPath::kMaximumVertices || !budget.reserve(count * 2 + 1)) {
    return {};
  }
  if (count < 3) {
    return {};
  }
  const std::optional<Box2d> box = getCircleReferenceBox(handle, polygon.box, budget);
  const auto* style = handle.try_get<ComputedStyleComponent>();
  if (!box || !style || !style->properties()) {
    return {};
  }
  const FontMetrics metrics = clipPathFontMetrics(handle, *style->properties());
  return BuildPolygonClipPath(polygon, *box, metrics);
}

Path ShapeSystem::insetClipPath(EntityHandle handle, const InsetClipPath& inset,
                                CircleClipGeometryBudget& budget) {
  if (!budget.reserve(inset.hasRoundedCorners() ? 27 : 9)) {
    return {};
  }
  const std::optional<Box2d> box = getCircleReferenceBox(handle, inset.box, budget);
  const auto* style = handle.try_get<ComputedStyleComponent>();
  if (!box || !style || !style->properties()) {
    return {};
  }
  const FontMetrics metrics = clipPathFontMetrics(handle, *style->properties());
  const double top = box->topLeft.y + inset.offsets[0].toPixels(*box, metrics, Lengthd::Extent::Y);
  const double right =
      box->bottomRight.x - inset.offsets[1].toPixels(*box, metrics, Lengthd::Extent::X);
  const double bottom =
      box->bottomRight.y - inset.offsets[2].toPixels(*box, metrics, Lengthd::Extent::Y);
  const double left = box->topLeft.x + inset.offsets[3].toPixels(*box, metrics, Lengthd::Extent::X);
  const std::array<double, 6> coordinates = {left, top, right, bottom, right - left, bottom - top};
  if (!std::all_of(coordinates.begin(), coordinates.end(), IsRenderableClipCoordinate)) {
    return {};
  }
  // Proportional reduction of oversized opposing insets has zero area for clipping.
  if (right <= left || bottom <= top) {
    return {};
  }
  const Box2d rect({left, top}, {right, bottom});
  const auto radii = ResolveInsetRadii(inset, *box, metrics, rect.size());
  if (!radii) {
    return {};
  }
  return BuildRoundedInsetClip(rect, *radii);
}

Path ShapeSystem::pathClipPath(EntityHandle handle, const PathClipPath& path,
                               CircleClipGeometryBudget& budget) {
  const std::size_t points = path.data.points().size();
  const std::size_t commands = path.data.commands().size();
  if (points > parser::PathParser::kMaximumPoints ||
      commands > parser::PathParser::kMaximumCommands) {
    budget.reject();
    return {};
  }
  // Charge validation, translated copies and an implicit close for every possible contour.
  if (!budget.reserve(2 * points + 2 * commands + 1)) {
    return {};
  }
  const std::optional<Box2d> box = getCircleReferenceBox(handle, path.box, budget);
  if (!box || !PathClipCoordinatesFit(path.data, box->topLeft)) {
    return {};
  }
  return BuildClosedPathClip(path.data, box->topLeft);
}

std::optional<Box2d> ShapeSystem::getCircleReferenceBox(EntityHandle handle,
                                                        CircleClipPath::Box box,
                                                        CircleClipGeometryBudget& budget) {
  const auto& absoluteTransform = LayoutSystem().getAbsoluteTransformComponent(handle);
  if (!absoluteTransform.valid) {
    return std::nullopt;
  }
  const Transform2d localFromWorld = absoluteTransform.worldFromEntity.inverse();
  switch (box) {
    case CircleClipPath::Box::Fill:
      return getTransformedShapeBounds(handle, localFromWorld, false, &budget);
    case CircleClipPath::Box::Stroke:
      return getTransformedShapeBounds(handle, localFromWorld, true, &budget);
    case CircleClipPath::Box::View: return LayoutSystem().getViewBox(handle);
  }
  return std::nullopt;
}

std::optional<Box2d> ShapeSystem::getShapeWorldBounds(EntityHandle handle, bool includeStroke) {
  return getTransformedShapeBounds(handle, Transform2d(), includeStroke);
}

bool ShapeSystem::pathFillIntersects(EntityHandle handle, const Vector2d& point,
                                     FillRule fillRule) {
  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  if (ComputedPathComponent* computedPath = createComputedPathIfShape(
          handle, LayoutSystem::resolveFontMetrics(*handle.registry(), handle.entity(), Box2d()),
          disabledSink)) {
    return computedPath->spline.isInside(point, fillRule);
  }

  return false;
}

bool ShapeSystem::pathStrokeIntersects(EntityHandle handle, const Vector2d& point,
                                       double strokeWidth) {
  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  if (ComputedPathComponent* computedPath = createComputedPathIfShape(
          handle, LayoutSystem::resolveFontMetrics(*handle.registry(), handle.entity(), Box2d()),
          disabledSink)) {
    return computedPath->spline.isOnPath(point, strokeWidth * 0.5);
  }

  return false;
}

std::optional<Box2d> ShapeSystem::getTransformedShapeBounds(EntityHandle handle,
                                                            const Transform2d& targetFromWorld,
                                                            bool includeStroke,
                                                            CircleClipGeometryBudget* budget) {
  if (!LayoutSystem().getAbsoluteTransformComponent(handle).valid) {
    return std::nullopt;
  }
  const ScopedTextPathBoundsWorkEpoch textPathWorkEpoch(*handle.registry());
  ReferenceBoundsAccumulator accumulator(*this, handle, targetFromWorld, includeStroke, budget);
  accumulator.run(handle);
  return accumulator.result();
}

#if defined(DONNER_APPLE_PREPARATION_MINSIZE)
#pragma clang attribute push(__attribute__((minsize)), apply_to = function)
#endif

namespace {

struct PublishedShapePaths {
  static bool admitStyleWork(EntityHandle handle, const ComputedStyleComponent& style) {
    return ReserveShapeStyleWork(handle, style);
  }
  static bool admitRecipeWork(EntityHandle handle, const ComputedStyleComponent& style) {
    return ReserveShapeRecipeWork(handle, style);
  }
  static ComputedPathComponent* set(EntityHandle handle, Path path,
                                    std::optional<RcString> sourcePathData = std::nullopt) {
    return emplaceComputedPathIfChanged(handle, std::move(path), std::move(sourcePathData));
  }
  static void erase(EntityHandle handle) { RemoveComputedPath(handle); }
};

template <typename Output>
ComputedPathComponent* PrepareShapePath(EntityHandle handle, const CircleComponent& circle,
                                        const ComputedStyleComponent& style,
                                        const FontMetrics& fontMetrics,
                                        ParseWarningSink& warningSink, Output& output) {
  const auto effective = EffectiveShapeProperties<CircleComponent, ComputedCircleComponent>(
      handle, circle, style, fontMetrics, warningSink, output);
  if (!effective) {
    output.erase(handle);
    return nullptr;
  }

  const Box2d viewport = LayoutSystem().getViewBox(handle);

  const Vector2d center(
      effective->cx.get().value().toPixels(viewport, fontMetrics, Lengthd::Extent::X),
      effective->cy.get().value().toPixels(viewport, fontMetrics, Lengthd::Extent::Y));
  const double radius = effective->r.get().value().toPixels(viewport, fontMetrics);

  if (radius > 0.0) {
    Path path = PathBuilder().addCircle(center, radius).build();

    return output.set(handle, std::move(path));
  } else {
    output.erase(handle);
    return nullptr;
  }
}

template <typename Output>
ComputedPathComponent* PrepareShapePath(EntityHandle handle, const EllipseComponent& ellipse,
                                        const ComputedStyleComponent& style,
                                        const FontMetrics& fontMetrics,
                                        ParseWarningSink& warningSink, Output& output) {
  const auto effective = EffectiveShapeProperties<EllipseComponent, ComputedEllipseComponent>(
      handle, ellipse, style, fontMetrics, warningSink, output);
  if (!effective) {
    output.erase(handle);
    return nullptr;
  }

  const Box2d viewport = LayoutSystem().getViewBox(handle);

  const Vector2d center(
      effective->cx.get().value().toPixels(viewport, fontMetrics, Lengthd::Extent::X),
      effective->cy.get().value().toPixels(viewport, fontMetrics, Lengthd::Extent::Y));
  const Vector2d radius(std::get<1>(effective->calculateRx(viewport, fontMetrics)),
                        std::get<1>(effective->calculateRy(viewport, fontMetrics)));

  if (radius.x > 0.0 && radius.y > 0.0) {
    Path path = PathBuilder().addEllipse(Box2d(center - radius, center + radius)).build();

    return output.set(handle, std::move(path));
  } else {
    output.erase(handle);
    return nullptr;
  }
}

template <typename Output>
ComputedPathComponent* PrepareShapePath(EntityHandle handle, const LineComponent& line,
                                        const ComputedStyleComponent& style,
                                        const FontMetrics& fontMetrics,
                                        ParseWarningSink& warningSink, Output& output) {
  const LineComponent effective = EffectiveLine(handle, line, style, fontMetrics, output);
  const Box2d viewport = LayoutSystem().getViewBox(handle);

  const Vector2d start(effective.x1.toPixels(viewport, fontMetrics, Lengthd::Extent::X),
                       effective.y1.toPixels(viewport, fontMetrics, Lengthd::Extent::Y));
  const Vector2d end(effective.x2.toPixels(viewport, fontMetrics, Lengthd::Extent::X),
                     effective.y2.toPixels(viewport, fontMetrics, Lengthd::Extent::Y));

  Path path = PathBuilder().moveTo(start).lineTo(end).build();
  return output.set(handle, std::move(path));
}

void ApplyStyledPathData(const ComputedStyleComponent& style, Property<RcString>& actualD,
                         ParseWarningSink& warningSink) {
  const auto& properties = style.properties()->unparsedProperties;
  if (auto it = properties.find("d"); it != properties.end()) {
    auto maybeError = Parse(
        parser::PropertyParseFnParams::Create(it->second,
                                              parser::PropertyParseBehavior::AllowUserUnits),
        [](const parser::PropertyParseFnParams& params) {
          return parser::ParsePathDataProperty(params.components());
        },
        &actualD);
    if (maybeError) {
      warningSink.add(std::move(maybeError.value()));
    }
  }
}

std::optional<RcString> ResolvePresentedPathData(const AnimatedPathComponent* animated,
                                                 const PathComponent& path,
                                                 const ComputedStyleComponent& style,
                                                 ParseWarningSink& warningSink) {
  Property<RcString> actualD = path.d;
  if (animated) {
    actualD.substitute(animated->d);
    actualD.specificity = css::Specificity::Animation();
  }
  ApplyStyledPathData(style, actualD, warningSink);
  return actualD.get();
}

ComputedPathComponent* FindRetainedPathForData(EntityHandle handle, const RcString& pathData) {
  ComputedPathComponent* existing = handle.try_get<ComputedPathComponent>();
  if (existing && existing->sourcePathData && existing->sourcePathData.value() == pathData) {
    return existing;
  }
  return nullptr;
}

template <typename Output>
ComputedPathComponent* PrepareShapePath(EntityHandle handle, const PathComponent& path,
                                        const ComputedStyleComponent& style,
                                        const FontMetrics& fontMetrics,
                                        ParseWarningSink& warningSink, Output& output) {
  const auto* animated = handle.try_get<AnimatedPathComponent>();
  const std::optional<RcString> data = ResolvePresentedPathData(animated, path, style, warningSink);

  if (path.splineOverride && !animated) {
    return output.set(handle, path.splineOverride.value());
  } else if (data) {
    const RcString& pathData = *data;

    // Reuse the retained spline when it was parsed from this exact string. The shape pass runs
    // over every shape on every prepare, and re-parsing path data that has not changed is the
    // single most expensive thing it does. `pathData` is resolved fresh here from the current
    // presentation attribute and the current computed style, so any change to either - however
    // it was made - produces a different string and falls through to the parse below.
    if (ComputedPathComponent* existing = FindRetainedPathForData(handle, pathData)) {
      return existing;
    }

    auto maybePath = parser::PathParser::Parse(pathData);
    const bool hadDiagnostic = maybePath.hasError();
    if (hadDiagnostic) {
      // Propagate warnings, which may be set on success too.
      warningSink.add(std::move(maybePath.error()));
    }

    if (maybePath.hasResult() && !maybePath.result().empty()) {
      // Success: Return path. Only remember the source string when the parse was clean; path
      // data that produces a diagnostic must be re-parsed by every pass so the diagnostic keeps
      // reaching the sink for as long as the malformed data is present.
      std::optional<RcString> cacheKey;
      if (!hadDiagnostic) {
        cacheKey = pathData;
      }

      return output.set(handle, std::move(maybePath.result()), std::move(cacheKey));
    }
  }

  // Failed: Could not parse path
  output.erase(handle);
  return nullptr;
}

template <typename Output>
ComputedPathComponent* PrepareShapePath(EntityHandle handle, const PolyComponent& poly,
                                        const ComputedStyleComponent& style,
                                        const FontMetrics& fontMetrics,
                                        ParseWarningSink& warningSink, Output& output) {
  const auto* animated = handle.try_get<AnimatedPolyComponent>();
  const std::vector<Vector2d>& points = animated ? animated->points : poly.points;
  if (points.empty()) {
    // Without a path, the element has no bounding box either.
    output.erase(handle);
    return nullptr;
  }

  PathBuilder builder;
  builder.moveTo(points[0]);
  for (size_t i = 1; i < points.size(); ++i) {
    builder.lineTo(points[i]);
  }

  if (poly.type == PolyComponent::Type::Polygon) {
    builder.closePath();
  }

  return output.set(handle, builder.build());
}

template <typename Output>
ComputedPathComponent* PrepareShapePath(EntityHandle handle, const RectComponent& rect,
                                        const ComputedStyleComponent& style,
                                        const FontMetrics& fontMetrics,
                                        ParseWarningSink& warningSink, Output& output) {
  const auto effective = EffectiveShapeProperties<RectComponent, ComputedRectComponent>(
      handle, rect, style, fontMetrics, warningSink, output);
  if (!effective) {
    output.erase(handle);
    return nullptr;
  }

  const Box2d viewport = LayoutSystem().getViewBox(handle);

  const Vector2d pos(
      effective->x.get().value().toPixels(viewport, fontMetrics, Lengthd::Extent::X),
      effective->y.get().value().toPixels(viewport, fontMetrics, Lengthd::Extent::Y));
  const Vector2d size(
      effective->width.get().value().toPixels(viewport, fontMetrics, Lengthd::Extent::X),
      effective->height.get().value().toPixels(viewport, fontMetrics, Lengthd::Extent::Y));

  if (size.x > 0.0 && size.y > 0.0) {
    if (effective->rx.isSpecified() || effective->ry.isSpecified()) {
      const Vector2d radius(
          Clamp(std::get<1>(effective->calculateRx(viewport, fontMetrics)), 0.0, size.x * 0.5),
          Clamp(std::get<1>(effective->calculateRy(viewport, fontMetrics)), 0.0, size.y * 0.5));

      // Success: Draw a rect with rounded corners.
      Path path = PathBuilder().addRoundedRect(Box2d(pos, pos + size), radius.x, radius.y).build();

      return output.set(handle, std::move(path));

    } else {
      // Success: Draw a rect with sharp corners
      Path path = PathBuilder().addRect(Box2d(pos, pos + size)).build();

      return output.set(handle, std::move(path));
    }
  }

  // Failed: Invalid width or height, don't generate a path.
  output.erase(handle);
  return nullptr;
}

template <typename Output>
void PrepareShadowPath(EntityHandle handle, ParseWarningSink& warningSink, Output& output) {
  const auto* shadow = handle.try_get<ShadowEntityComponent>();
  const auto* style = handle.try_get<ComputedStyleComponent>();
  if (!shadow || !style || !style->properties()) {
    return;
  }
  const EntityHandle light(*handle.registry(), shadow->lightEntity);
  if (!light.any_of<CircleComponent, EllipseComponent, LineComponent, RectComponent>()) {
    if (handle.all_of<ComputedInstanceGeometryComponent>()) {
      output.erase(handle);
      handle.remove<ComputedInstanceGeometryComponent, ComputedCircleComponent,
                    ComputedEllipseComponent, ComputedRectComponent>();
    }
    return;
  }
  auto& prepared = handle.get_or_emplace<ComputedInstanceGeometryComponent>();
  if (prepared.prepared) {
    return;
  }
  prepared.prepared = true;
  handle.remove<ComputedCircleComponent, ComputedEllipseComponent, ComputedRectComponent>();
  const FontMetrics metrics = fontMetricsForElement(*handle.registry(), handle.entity());
  ForEachShape<entt::type_list<CircleComponent, EllipseComponent, LineComponent, RectComponent>>(
      [&]<typename Shape>() {
        if (const auto* component = light.try_get<Shape>()) {
          PrepareShapePath(handle, *component, *style, metrics, warningSink, output);
          return true;
        }
        return false;
      });
}

bool SamePreparedPath(const ComputedPathComponent* old, const ComputedPathComponent* next) {
  if (!old || !next) {
    return old == next;
  }
  return old->spline == next->spline && old->sourcePathData == next->sourcePathData;
}

class PreparedRetainedPaths {
public:
  explicit PreparedRetainedPaths(Registry& registry)
      : registry_(registry), contextualBudget_(registry.ctx().find<AnimationResourceBudget>()) {}

  void decline() { declined_ = true; }

  bool admitContextualWork(std::size_t work) {
    if (declined_ || !contextualBudget_ ||
        work > contextualBudget_->remainingContextualWork() - contextualWork_) {
      decline();
      return false;
    }
    contextualWork_ += work;
    return true;
  }

  bool admitStyleWork(EntityHandle, const ComputedStyleComponent& style) {
    const auto bytes = style.properties()->complexPropertyBytes();
    if (bytes > AnimationResourceBudget::kMaximumContextualWork / 6) {
      decline();
      return false;
    }
    return admitContextualWork(bytes * 6);
  }

  bool admitRecipeWork(EntityHandle, const ComputedStyleComponent&) {
    decline();
    return false;
  }

  ComputedPathComponent* set(EntityHandle handle, Path spline,
                             std::optional<RcString> sourcePathData = std::nullopt) {
    ComputedPathComponent prepared{std::move(spline), std::nullopt, std::move(sourcePathData)};
    stage(handle.entity(), &prepared);
    return nullptr;
  }

  void erase(EntityHandle handle) { stage(handle.entity(), nullptr); }

  void stage(Entity entity, ComputedPathComponent* path) {
    if (declined_) {
      return;
    }
    const auto* old = registry_.try_get<ComputedPathComponent>(entity);
    if (SamePreparedPath(old, path)) {
      return;
    }
    const auto bytes = path ? path->spline.retainedBytes() : std::optional<std::size_t>(0);
    constexpr std::size_t kMaximumStagedBytes = 1024 * 1024;
    constexpr std::size_t kMaximumStagedPaths = 512;
    if (!bytes || *bytes > kMaximumStagedBytes - stagedBytes_ ||
        updates_.size() == kMaximumStagedPaths ||
        std::ranges::find(charges_, entity,
                          &GeometryPreparationResourceBudget::PathReplacement::entity) !=
            charges_.end()) {
      declined_ = true;
      return;
    }
    stagedBytes_ += *bytes;
    charges_.push_back({entity, *bytes});
    updates_.push_back(path ? std::optional(std::move(*path)) : std::nullopt);
  }

  bool commit(GeometryPreparationResourceBudget& budget) {
    if (declined_) {
      return false;
    }
    const auto shrink =
        charges_.empty() ? std::optional<std::size_t>(0) : budget.tryReplacePaths(charges_);
    if (!shrink) {
      return false;
    }
    // The contextual work allowance belongs to serialized preparation; all stage admissions
    // succeeded against this same counter and no other consumer runs between them and commit.
    if (contextualWork_ != 0) {
      UTILS_RELEASE_ASSERT(contextualBudget_->reserveContextualWork(contextualWork_));
    }
    for (std::size_t i = 0; i < charges_.size(); ++i) {
      const Entity entity = charges_[i].entity;
      if (auto& update = updates_[i]) {
        auto* existing = registry_.try_get<ComputedPathComponent>(entity);
        if (existing && existing->spline == update->spline) {
          existing->sourcePathData = std::move(update->sourcePathData);
        } else {
          registry_.emplace_or_replace<ComputedPathComponent>(entity, std::move(*update));
        }
      } else {
        registry_.remove<ComputedPathComponent>(entity);
      }
    }
    budget.finishPathReplacements(*shrink);
    return true;
  }

private:
  Registry& registry_;
  AnimationResourceBudget* contextualBudget_;
  std::size_t contextualWork_ = 0;
  std::size_t stagedBytes_ = 0;
  bool declined_ = false;
  std::vector<GeometryPreparationResourceBudget::PathReplacement> charges_;
  std::vector<std::optional<ComputedPathComponent>> updates_;
};

}  // namespace

ComputedPathComponent* ShapeSystem::createComputedShapeWithStyle(
    EntityHandle handle, const CircleComponent& circle, const ComputedStyleComponent& style,
    const FontMetrics& fontMetrics, ParseWarningSink& warningSink) {
  PublishedShapePaths output;
  return PrepareShapePath(handle, circle, style, fontMetrics, warningSink, output);
}

ComputedPathComponent* ShapeSystem::createComputedShapeWithStyle(
    EntityHandle handle, const EllipseComponent& ellipse, const ComputedStyleComponent& style,
    const FontMetrics& fontMetrics, ParseWarningSink& warningSink) {
  PublishedShapePaths output;
  return PrepareShapePath(handle, ellipse, style, fontMetrics, warningSink, output);
}

ComputedPathComponent* ShapeSystem::createComputedShapeWithStyle(
    EntityHandle handle, const LineComponent& line, const ComputedStyleComponent& style,
    const FontMetrics& fontMetrics, ParseWarningSink& warningSink) {
  PublishedShapePaths output;
  return PrepareShapePath(handle, line, style, fontMetrics, warningSink, output);
}

LineComponent ShapeSystem::computeEffectiveLine(EntityHandle handle, const LineComponent& line,
                                                ParseWarningSink& warningSink) {
  // A query admits the same bounded work as preparation without drawing on the frame's allowance.
  struct QueryAdmission {
    static bool admitRecipeWork(EntityHandle handle, const ComputedStyleComponent& style) {
      return handle.registry()->ctx().contains<AnimationResourceBudget>() &&
             ShapeRecipeWork(handle, style).has_value();
    }
  };

  const ComputedStyleComponent& style = StyleSystem().computeStyle(handle, warningSink);
  const FontMetrics metrics = fontMetricsForElement(*handle.registry(), handle.entity(),
                                                    ShapeUsesFontMetricUnit(line, style));
  QueryAdmission admission;
  return EffectiveLine(handle, line, style, metrics, admission);
}

ComputedPathComponent* ShapeSystem::createComputedShapeWithStyle(
    EntityHandle handle, const PathComponent& path, const ComputedStyleComponent& style,
    const FontMetrics& fontMetrics, ParseWarningSink& warningSink) {
  PublishedShapePaths output;
  return PrepareShapePath(handle, path, style, fontMetrics, warningSink, output);
}

ComputedPathComponent* ShapeSystem::createComputedShapeWithStyle(
    EntityHandle handle, const PolyComponent& poly, const ComputedStyleComponent& style,
    const FontMetrics& fontMetrics, ParseWarningSink& warningSink) {
  PublishedShapePaths output;
  return PrepareShapePath(handle, poly, style, fontMetrics, warningSink, output);
}

ComputedPathComponent* ShapeSystem::createComputedShapeWithStyle(
    EntityHandle handle, const RectComponent& rect, const ComputedStyleComponent& style,
    const FontMetrics& fontMetrics, ParseWarningSink& warningSink) {
  PublishedShapePaths output;
  return PrepareShapePath(handle, rect, style, fontMetrics, warningSink, output);
}

void ShapeSystem::instantiateShadowComputedPath(EntityHandle handle,
                                                ParseWarningSink& warningSink) {
  PublishedShapePaths output;
  PrepareShadowPath(handle, warningSink, output);
}

bool ShapeSystem::recomputeStyledPaths(Registry& registry, std::span<const Entity> entities,
                                       ParseWarningSink& warningSink) {
  auto& context = registry.ctx();
  if (!context.contains<GeometryPreparationResourceBudget>()) {
    const auto* family = context.find<DocumentResourceFamilyContext>();
    context.emplace<GeometryPreparationResourceBudget>(family ? family->budget : nullptr);
  }
  auto& budget = context.get<GeometryPreparationResourceBudget>();
  PreparedRetainedPaths output(registry);
  for (Entity entity : entities) {
    EntityHandle handle(registry, entity);
    const auto& style = handle.get<ComputedStyleComponent>();
    ForEachShape<AllShapes>([&]<typename Shape>() {
      if (const auto* shape = handle.try_get<Shape>()) {
        const FontMetrics metrics = fontMetricsForElement(registry, entity);
        PrepareShapePath(handle, *shape, style, metrics, warningSink, output);
        return true;
      }
      return false;
    });
  }
  for (Entity entity : entities) {
    EntityHandle handle(registry, entity);
    if (auto* instance = handle.try_get<ComputedInstanceGeometryComponent>()) {
      instance->prepared = false;
    }
    PrepareShadowPath(handle, warningSink, output);
  }
  return output.commit(budget);
}

#if defined(DONNER_APPLE_PREPARATION_MINSIZE)
#pragma clang attribute pop
#endif

ParseResult<bool> ParsePathPresentationAttribute(EntityHandle handle, std::string_view name,
                                                 const parser::PropertyParseFnParams& params) {
  if (name == "d") {
    auto maybeError = ParseDFromAttributes(handle.get_or_emplace<PathComponent>(), params);
    if (maybeError) {
      return std::move(maybeError).value();
    } else {
      // Property found and parsed successfully. Drop any previously instantiated
      // computed path so on-demand readers (computedSpline, worldBounds, editor
      // overlay chrome) see the new geometry instead of a stale cache - matching
      // SVGPathElement::setD().
      RemoveComputedPath(handle);
      return true;
    }
  }
  return false;
}

}  // namespace donner::svg::components
