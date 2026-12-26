#include "donner/svg/SVGGraphicsElement.h"

#include <algorithm>
#include <cmath>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "donner/base/ParseWarningSink.h"
#include "donner/svg/SVGGeometryElement.h"
#include "donner/svg/components/ComputedClipPathsComponent.h"
#include "donner/svg/components/ConditionalProcessingComponent.h"
#include "donner/svg/components/ParsedPayloadResourceBudget.h"
#include "donner/svg/components/RenderingInstanceComponent.h"
#include "donner/svg/components/ScopedRenderInvalidationRestore.h"
#include "donner/svg/components/layout/LayoutSystem.h"
#include "donner/svg/components/shape/ComputedPathComponent.h"
#include "donner/svg/components/shape/ShapeSystem.h"
#include "donner/svg/components/style/StyleSystem.h"
#include "donner/svg/core/FontMetricsProvider.h"
#include "donner/svg/renderer/BoundingBoxQuery.h"
#include "donner/svg/renderer/RenderingContext.h"
#include "donner/svg/text/TextEngine.h"

namespace donner::svg {

namespace {

bool FiniteTransform(const Transform2d& transform) {
  return std::ranges::all_of(transform.data, [](double value) { return std::isfinite(value); });
}

bool FiniteBox(const Box2d& box) {
  return std::isfinite(box.topLeft.x) && std::isfinite(box.topLeft.y) &&
         std::isfinite(box.bottomRight.x) && std::isfinite(box.bottomRight.y) && !box.isEmpty();
}

bool FinitePathPoints(const Path& path) {
  return std::ranges::all_of(path.points(), [](const Vector2d& point) {
    return std::isfinite(point.x) && std::isfinite(point.y);
  });
}

bool SourceWithinOutlineBudget(const Path& path, std::size_t maxVerbs, std::size_t maxPoints,
                               std::size_t maxBytes) {
  const std::optional<std::size_t> bytes = path.retainedBytes();
  return !path.empty() && bytes.has_value() && path.verbCount() <= maxVerbs &&
         path.points().size() <= maxPoints && *bytes <= maxBytes && FinitePathPoints(path);
}

std::optional<Transform2d> ClipUnitsTransform(
    const SVGGraphicsElement& owner, Registry& registry,
    const components::RenderingInstanceComponent& instance) {
  if (instance.basicClipPath) {
    return Transform2d();
  }
  if (!instance.clipPath) {
    return std::nullopt;
  }
  const Transform2d clipPathSelfTransform =
      components::LayoutSystem()
          .getAbsoluteTransformComponent(instance.clipPath->reference.handle)
          .worldFromEntity;
  if (instance.clipPath->units == ClipPathUnits::UserSpaceOnUse) {
    return clipPathSelfTransform;
  }
  if (instance.clipPath->units != ClipPathUnits::ObjectBoundingBox ||
      !owner.isa<SVGGeometryElement>()) {
    return std::nullopt;
  }
  // The renderer uses the owner's local object box. A path-backed shape has an exact bounded
  // box; group/text boxes can require a descendant/font traversal and are not previewed.
  const auto* shape = instance.dataHandle(registry).try_get<components::ComputedPathComponent>();
  if (shape == nullptr) {
    return std::nullopt;
  }
  const Box2d bounds = shape->spline.bounds();
  if (!FiniteBox(bounds)) {
    return std::nullopt;
  }
  return Transform2d::Scale(bounds.size()) * Transform2d::Translate(bounds.topLeft) *
         clipPathSelfTransform;
}

/// Whether an attribute with a value of \p valueSize bytes can fit the document's limit for parsed
/// values. The estimate allows for more memory than building a list of the entries takes. It does
/// not depend on what else the document holds, so a value that a setter wrote can be read again.
bool ListAttributeFits(const ElementAnchor& handle, std::string_view name, std::size_t valueSize) {
  using Budget = components::ParsedPayloadResourceBudget;
  [[maybe_unused]] DocumentReadAccess access = handle.readAccess();
  const std::optional<std::size_t> bytes =
      Budget::estimateAttributeBytes(name.size() + valueSize, /*attributeCount=*/1);
  return bytes && *bytes <= handle.registry()->ctx().get<Budget>().maximumRetainedBytes();
}

/// Joins \p values to the value of a list attribute, or returns \c std::nullopt if it does not fit
/// the document's limit, see \ref ListAttributeFits.
std::optional<std::string> JoinListAttribute(const ElementAnchor& handle, std::string_view name,
                                             std::span<const RcString> values,
                                             std::string_view separator) {
  std::string result;
  for (const RcString& value : values) {
    const std::size_t separatorSize = result.empty() ? 0 : separator.size();
    if (!ListAttributeFits(handle, name, result.size() + separatorSize + value.size())) {
      return std::nullopt;
    }
    result += separator.substr(0, separatorSize);
    result += std::string_view(value);
  }
  return result;
}

DomError ListTooLargeError() {
  return DomError{DomErrorType::OperationError,
                  "The list exceeds the document's limit for parsed values"};
}

struct SimpleClipSource {
  const Path* path = nullptr;
  Transform2d unitsTransform;
  Transform2d parentFromEntity;
};

std::optional<SimpleClipSource> ResolveSimpleClipSource(
    const SVGGraphicsElement& owner, Registry& registry,
    const components::RenderingInstanceComponent& instance, std::size_t maxVerbs,
    std::size_t maxPoints, std::size_t maxBytes) {
  if (!instance.hasClipPath() || (instance.clipPath && !instance.clipPath->valid())) {
    return std::nullopt;
  }
  const auto* computed =
      instance.styleHandle(registry).try_get<components::ComputedClipPathsComponent>();
  const std::optional<components::ComputedClipPathsComponent::ClipPath> singleClip =
      computed != nullptr ? computed->singleLayerZeroClipPath() : std::nullopt;
  if (!singleClip.has_value()) {
    return std::nullopt;
  }
  const Path& path = *singleClip->path;
  const std::optional<Transform2d> units = ClipUnitsTransform(owner, registry, instance);
  if (!SourceWithinOutlineBudget(path, maxVerbs, maxPoints, maxBytes) || !units.has_value()) {
    return std::nullopt;
  }
  return SimpleClipSource{&path, *units, singleClip->parentFromEntity};
}

std::optional<Path> TransformClipOutline(const Path& source, const Transform2d& documentFromClip,
                                         std::size_t maxBytes) {
  if (!FiniteTransform(documentFromClip) ||
      !std::ranges::all_of(source.points(), [&](const Vector2d& point) {
        const Vector2d transformed = documentFromClip.transformPosition(point);
        return std::isfinite(transformed.x) && std::isfinite(transformed.y);
      })) {
    return std::nullopt;
  }
  Path documentPath = source.transformed(documentFromClip);
  const std::optional<std::size_t> bytes = documentPath.retainedBytes();
  if (!bytes.has_value() || *bytes > maxBytes || !FiniteBox(documentPath.bounds())) {
    return std::nullopt;
  }
  return documentPath;
}

}  // namespace

SVGGraphicsElement::SVGGraphicsElement(EntityHandle handle) : SVGElement(handle) {}

Transform2d SVGGraphicsElement::transform() const {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  restoreStandaloneState();
  components::LayoutSystem::preparePendingLayoutForPublicQuery(*handle_.registry());
  components::ShapeSystem::ensureTransformReferenceBoxProvider(*handle_.registry());
  return components::LayoutSystem().getRawEntityFromParentTransform(handle_);
}

void SVGGraphicsElement::setTransform(const Transform2d& transform) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  components::LayoutSystem().setRawEntityFromParentTransform(handle_, transform);
}

std::vector<TransformFunction> SVGGraphicsElement::transformList() const {
  return transformListAttribute("transform");
}

bool SVGGraphicsElement::setTransformList(const std::vector<TransformFunction>& functions) {
  return setTransformListAttribute("transform", functions);
}

Transform2d SVGGraphicsElement::elementFromWorld() const {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  restoreStandaloneState();
  components::LayoutSystem::preparePendingLayoutForPublicQuery(*handle_.registry());
  components::ShapeSystem::ensureTransformReferenceBoxProvider(*handle_.registry());
  return components::LayoutSystem().getEntityFromWorldTransform(handle_);
}

std::optional<Transform2d> SVGGraphicsElement::getCTM() const {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  restoreStandaloneState();
  components::LayoutSystem::preparePendingLayoutForPublicQuery(*handle_.registry());
  components::ShapeSystem::ensureTransformReferenceBoxProvider(*handle_.registry());
  return components::LayoutSystem().getNearestViewportFromEntityTransform(handle_);
}

std::optional<Transform2d> SVGGraphicsElement::getScreenCTM() const {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  restoreStandaloneState();
  components::LayoutSystem::preparePendingLayoutForPublicQuery(*handle_.registry());
  components::ShapeSystem::ensureTransformReferenceBoxProvider(*handle_.registry());
  return components::LayoutSystem().getCanvasFromEntityTransform(handle_);
}

Box2d SVGGraphicsElement::getBBox(const SVGBoundingBoxOptions& options) const {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  restoreStandaloneState();
  Registry& registry = *handle_.registry();
  if (!registry.ctx().contains<FontMetricsProvider>()) {
    TextEngine::ensureDocumentFontsPrepared(registry);
  }
  // `use` shadow trees, computed styles and shape paths come from the render tree preparation,
  // which must not consume the invalidations the next draw depends on.
  components::ScopedRenderInvalidationRestore restoreInvalidation(registry);
  auto* context = registry.ctx().find<components::RenderingContext>();
  if (!context) {
    context = &registry.ctx().emplace<components::RenderingContext>(registry);
  }
  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  context->instantiateRenderTree(false, disabledSink);
  return components::ComputeBoundingBox(handle_, components::BoundingBoxOptions{
                                                     .fill = options.fill,
                                                     .stroke = options.stroke,
                                                     .markers = options.markers,
                                                     .clipped = options.clipped,
                                                 });
}

Expected<std::optional<std::vector<RcString>>, DomError> SVGGraphicsElement::requiredExtensions()
    const {
  const std::optional<RcString> value = getAttribute("requiredExtensions");
  if (!value) {
    return std::optional<std::vector<RcString>>();
  }
  if (!ListAttributeFits(handle_, "requiredExtensions", value->size())) {
    return Unexpected(ListTooLargeError());
  }
  return std::make_optional(components::SplitRequiredExtensions(*value));
}

Expected<void, DomError> SVGGraphicsElement::setRequiredExtensions(
    const std::optional<std::vector<RcString>>& value) {
  if (!value) {
    removeAttributeFromXMLMutation("requiredExtensions");
    return {};
  }
  const std::optional<std::string> joined =
      JoinListAttribute(handle_, "requiredExtensions", *value, " ");
  if (!joined) {
    return Unexpected(ListTooLargeError());
  }
  (void)setAttributeFromXMLMutation("requiredExtensions", *joined);
  return {};
}

Expected<std::optional<std::vector<RcString>>, DomError> SVGGraphicsElement::systemLanguage()
    const {
  const std::optional<RcString> value = getAttribute("systemLanguage");
  if (!value) {
    return std::optional<std::vector<RcString>>();
  }
  if (!ListAttributeFits(handle_, "systemLanguage", value->size())) {
    return Unexpected(ListTooLargeError());
  }
  return std::make_optional(components::SplitSystemLanguage(*value));
}

Expected<void, DomError> SVGGraphicsElement::setSystemLanguage(
    const std::optional<std::vector<RcString>>& value) {
  if (!value) {
    removeAttributeFromXMLMutation("systemLanguage");
    return {};
  }
  const std::optional<std::string> joined =
      JoinListAttribute(handle_, "systemLanguage", *value, ", ");
  if (!joined) {
    return Unexpected(ListTooLargeError());
  }
  (void)setAttributeFromXMLMutation("systemLanguage", *joined);
  return {};
}

double SVGGraphicsElement::computedStrokeWidth() const {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  restoreStandaloneState();
  Registry& registry = *handle_.registry();
  components::LayoutSystem::preparePendingLayoutForPublicQuery(registry);
  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  const components::ComputedStyleComponent& computedStyle =
      components::StyleSystem().computeStyle(handle_, disabledSink);
  const Lengthd strokeWidth = computedStyle.properties()->strokeWidth.get().value();
  if (strokeWidth.usesFontMetricUnit() && !registry.ctx().contains<FontMetricsProvider>()) {
    TextEngine::ensureDocumentFontsPrepared(registry);
  }
  return components::LayoutSystem::resolveStrokeWidth(handle_, handle_, strokeWidth);
}

std::optional<Transform2d> SVGGraphicsElement::localTransformForDocumentPose(
    const Transform2d& documentFromElement) const {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  restoreStandaloneState();
  const auto parent = parentElement();
  if (!parent) {
    return std::nullopt;
  }
  components::LayoutSystem layout;
  const Transform2d documentFromParent = layout.getEntityFromWorldTransform(parent->entityHandle());
  const Transform2d elementFromContent = layout.getEntityContentFromEntityTransform(handle_);
  if (documentFromParent.determinant() == 0.0 || elementFromContent.determinant() == 0.0) {
    return std::nullopt;
  }
  const Transform2d result =
      elementFromContent.inverse() * documentFromElement * documentFromParent.inverse();
  return FiniteTransform(result) ? std::optional<Transform2d>(result) : std::nullopt;
}

std::optional<Path> SVGGraphicsElement::resolvedSimpleClipPathOutline(std::size_t maxVerbs,
                                                                      std::size_t maxPoints,
                                                                      std::size_t maxBytes,
                                                                      bool* hasClipPath) const {
  if (hasClipPath != nullptr) {
    *hasClipPath = false;
  }
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  restoreStandaloneState();
  Registry& registry = *handle_.registry();
  components::LayoutSystem::preparePendingLayoutForPublicQuery(registry);
  const auto* instance = registry.try_get<components::RenderingInstanceComponent>(handle_.entity());
  if (instance == nullptr || !instance->visible) {
    return std::nullopt;
  }
  if (hasClipPath != nullptr) {
    *hasClipPath = instance->hasClipPath();
  }
  const std::optional<SimpleClipSource> source =
      ResolveSimpleClipSource(*this, registry, *instance, maxVerbs, maxPoints, maxBytes);
  if (!source.has_value()) {
    return std::nullopt;
  }
  const Transform2d documentFromClip =
      source->parentFromEntity * source->unitsTransform *
      components::LayoutSystem().getEntityFromWorldTransform(handle_);
  return TransformClipOutline(*source->path, documentFromClip, maxBytes);
}

}  // namespace donner::svg
