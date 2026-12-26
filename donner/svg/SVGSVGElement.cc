#include "donner/svg/SVGSVGElement.h"

#include <cmath>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/xml/components/TreeComponent.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGGeometryElement.h"
#include "donner/svg/SVGQuerySelector.h"
#include "donner/svg/SizedElementAttributes.h"
#include "donner/svg/components/ConditionalProcessingComponent.h"
#include "donner/svg/components/DirtyFlagsComponent.h"
#include "donner/svg/components/ElementTypeComponent.h"
#include "donner/svg/components/PreserveAspectRatioComponent.h"
#include "donner/svg/components/SVGDocumentContext.h"
#include "donner/svg/components/StylesheetComponent.h"
#include "donner/svg/components/layout/LayoutSystem.h"
#include "donner/svg/components/layout/SizedElementComponent.h"
#include "donner/svg/components/layout/ViewBoxComponent.h"
#include "donner/svg/core/UserAgentStylesheet.h"
#include "donner/svg/renderer/RenderingContext.h"

namespace donner::svg {

using components::SizedElementProperties;

namespace {

bool IsFinite(const Vector2d& point) {
  return std::isfinite(point.x) && std::isfinite(point.y);
}

/// Whether \p ancestor is \p element or one of its ancestors.
bool IsInclusiveAncestor(const SVGElement& ancestor, const SVGElement& element) {
  for (std::optional<SVGElement> current = element; current; current = current->parentElement()) {
    if (*current == ancestor) {
      return true;
    }
  }
  return false;
}

/// Whether rectangle queries test an element itself instead of searching its children.
bool IsRectQueryElement(ElementType type) {
  return SVGGeometryElement::IsBaseOf(type) || type == ElementType::ForeignObject ||
         type == ElementType::Image || type == ElementType::Text || type == ElementType::Use;
}

/// Whether rectangle queries search the children of an element. Definitions, such as in `defs`, are
/// not rendered where they appear.
bool IsRectQueryContainer(ElementType type) {
  return type == ElementType::SVG || type == ElementType::G || type == ElementType::A ||
         type == ElementType::Switch;
}

/// Finds the children that a `switch` did not choose. Remembers the last `switch`, because choosing
/// looks at all of its children.
class SwitchBranchFilter {
public:
  explicit SwitchBranchFilter(Registry& registry) : registry_(registry) {}

  /// Whether \p entity is a child of a `switch` that chose another child, or none.
  bool isUnchosenBranch(Entity entity) {
    const Entity parent = registry_.get<donner::components::TreeComponent>(entity).parent();
    const auto* parentType = parent != entt::null
                                 ? registry_.try_get<components::ElementTypeComponent>(parent)
                                 : nullptr;
    if (!parentType || parentType->type() != ElementType::Switch) {
      return false;
    }
    if (parent != switch_) {
      const auto& context = registry_.ctx().get<components::SVGDocumentContext>();
      switch_ = parent;
      chosen_ = components::SelectSwitchChild(registry_, parent,
                                              {.userLanguages = context.userLanguages,
                                               .supportedExtensions = context.supportedExtensions});
    }
    return entity != chosen_;
  }

private:
  Registry& registry_;
  Entity switch_ = entt::null;
  Entity chosen_ = entt::null;
};

/// Call \p visit, in document order, for each element at or below \p root that rectangle queries
/// test, until it returns false.
template <typename Visitor>
void VisitRectQueryElements(EntityHandle root, const Visitor& visit) {
  bool done = false;
  SwitchBranchFilter switchFilter(*root.registry());
  donner::components::ForAllChildrenRecursivePruned(root, [&](EntityHandle handle) {
    const auto* type = handle.try_get<components::ElementTypeComponent>();
    if (done || !type || switchFilter.isUnchosenBranch(handle.entity())) {
      return false;
    }
    if (IsRectQueryElement(type->type())) {
      done = !visit(handle);
    }
    return !done && IsRectQueryContainer(type->type());
  });
}

}  // namespace

SVGSVGElement SVGSVGElement::CreateOn(EntityHandle handle, std::string_view userAgentStylesheet) {
  CreateEntityOn(handle, Tag, Type);
  handle.emplace<components::ViewBoxComponent>();
  handle.emplace<components::PreserveAspectRatioComponent>();
  handle.emplace<components::SizedElementComponent>();

  auto& stylesheetComponent = handle.emplace<components::StylesheetComponent>();
  stylesheetComponent.isUserAgentStylesheet = true;

  // From https://www.w3.org/TR/SVG2/styling.html#UAStyleSheet
  stylesheetComponent.parseStylesheet(userAgentStylesheet.empty() ? kUserAgentStylesheet
                                                                  : userAgentStylesheet);
  return SVGSVGElement(handle);
}

std::optional<Box2d> SVGSVGElement::viewBox() const {
  return handle_.get<components::ViewBoxComponent>().viewBox;
}

PreserveAspectRatio SVGSVGElement::preserveAspectRatio() const {
  return handle_.get<components::PreserveAspectRatioComponent>().preserveAspectRatio;
}

Lengthd SVGSVGElement::x() const {
  return details::GetSizedElementLength(handle_, &SizedElementProperties::x).value();
}

Lengthd SVGSVGElement::y() const {
  return details::GetSizedElementLength(handle_, &SizedElementProperties::y).value();
}

std::optional<Lengthd> SVGSVGElement::width() const {
  return details::GetSizedElementLength(handle_, &SizedElementProperties::width);
}

std::optional<Lengthd> SVGSVGElement::height() const {
  return details::GetSizedElementLength(handle_, &SizedElementProperties::height);
}

Lengthd SVGSVGElement::computedX() const {
  return details::GetComputedSizedElementLength(handle_, &SizedElementProperties::x).value();
}

Lengthd SVGSVGElement::computedY() const {
  return details::GetComputedSizedElementLength(handle_, &SizedElementProperties::y).value();
}

std::optional<Lengthd> SVGSVGElement::computedWidth() const {
  return details::GetComputedSizedElementLength(handle_, &SizedElementProperties::width);
}

std::optional<Lengthd> SVGSVGElement::computedHeight() const {
  return details::GetComputedSizedElementLength(handle_, &SizedElementProperties::height);
}

void SVGSVGElement::setViewBox(std::optional<Box2d> viewBox) {
  auto mutation = mutationScope(
      [this]() { components::LayoutSystem().invalidate(handle_, /*viewportChanged=*/true); });
  DocumentWriteAccess& access = mutation.access();
  handle_.get<components::ViewBoxComponent>(access).viewBox = viewBox;
}

void SVGSVGElement::setPreserveAspectRatio(PreserveAspectRatio preserveAspectRatio) {
  auto mutation = mutationScope(
      [this]() { components::LayoutSystem().invalidate(handle_, /*viewportChanged=*/true); });
  DocumentWriteAccess& access = mutation.access();
  handle_.get<components::PreserveAspectRatioComponent>(access).preserveAspectRatio =
      preserveAspectRatio;
}

void SVGSVGElement::setX(Lengthd value) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  details::SetSizedElementLength(handle_, mutation.access(), &SizedElementProperties::x, value);
}

void SVGSVGElement::setY(Lengthd value) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  details::SetSizedElementLength(handle_, mutation.access(), &SizedElementProperties::y, value);
}

void SVGSVGElement::setWidth(std::optional<Lengthd> value) {
  auto mutation = mutationScope(
      [this]() { components::LayoutSystem().invalidate(handle_, /*viewportChanged=*/true); });
  details::SetSizedElementLength(handle_, mutation.access(), &SizedElementProperties::width, value);
}

void SVGSVGElement::setHeight(std::optional<Lengthd> value) {
  auto mutation = mutationScope(
      [this]() { components::LayoutSystem().invalidate(handle_, /*viewportChanged=*/true); });
  details::SetSizedElementLength(handle_, mutation.access(), &SizedElementProperties::height,
                                 value);
}

double SVGSVGElement::currentScale() const {
  [[maybe_unused]] DocumentReadAccess access = handle_.readAccess();
  const auto& context = handle_.registry()->ctx().get<components::SVGDocumentContext>();
  return context.rootEntity == handle_.entity() ? context.currentScale : 1.0;
}

void SVGSVGElement::setCurrentScale(double scale) {
  if (std::isfinite(scale)) {
    setZoomAndPan(scale, std::nullopt);
  }
}

Vector2d SVGSVGElement::currentTranslate() const {
  [[maybe_unused]] DocumentReadAccess access = handle_.readAccess();
  const auto& context = handle_.registry()->ctx().get<components::SVGDocumentContext>();
  return context.rootEntity == handle_.entity() ? context.currentTranslate : Vector2d();
}

void SVGSVGElement::setCurrentTranslate(const Vector2d& translate) {
  if (IsFinite(translate)) {
    setZoomAndPan(std::nullopt, translate);
  }
}

void SVGSVGElement::setZoomAndPan(std::optional<double> scale, std::optional<Vector2d> translate) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  auto& context = handle_.registry()->ctx().get<components::SVGDocumentContext>();
  if (context.rootEntity != handle_.entity()) {
    mutation.cancel();
    return;
  }

  const double newScale = scale.value_or(context.currentScale);
  const Vector2d newTranslate = translate.value_or(context.currentTranslate);
  // `Vector2d` compares with a tolerance, which would drop a small pan.
  if (newScale == context.currentScale && newTranslate.x == context.currentTranslate.x &&
      newTranslate.y == context.currentTranslate.y) {
    mutation.cancel();
    return;
  }

  context.currentScale = newScale;
  context.currentTranslate = newTranslate;
  components::LayoutSystem().invalidate(handle_, /*viewportChanged=*/false);
  // Everything on the canvas moves or scales, which the dirty flags of the root do not say.
  if (auto* renderState = handle_.registry()->ctx().find<components::RenderTreeState>()) {
    renderState->needsFullRebuild = true;
  }
}

std::optional<SVGElement> SVGSVGElement::getElementById(std::string_view id) const {
  [[maybe_unused]] DocumentReadAccess access = handle_.readAccess();
  return details::FindDescendantById(id, handle_.resolve());
}

std::vector<SVGGraphicsElement> SVGSVGElement::getIntersectionList(
    const Box2d& rect, const std::optional<SVGElement>& referenceElement) const {
  return elementsMatchingRect(rect, referenceElement, components::RectMatch::Intersects);
}

std::vector<SVGGraphicsElement> SVGSVGElement::getEnclosureList(
    const Box2d& rect, const std::optional<SVGElement>& referenceElement) const {
  return elementsMatchingRect(rect, referenceElement, components::RectMatch::Encloses);
}

bool SVGSVGElement::checkIntersection(const SVGElement& element, const Box2d& rect) const {
  return allContentMatchesRect(element, rect, components::RectMatch::Intersects);
}

bool SVGSVGElement::checkEnclosure(const SVGElement& element, const Box2d& rect) const {
  return allContentMatchesRect(element, rect, components::RectMatch::Encloses);
}

std::vector<SVGGraphicsElement> SVGSVGElement::elementsMatchingRect(
    const Box2d& rect, const std::optional<SVGElement>& referenceElement,
    components::RectMatch match) const {
  [[maybe_unused]] const auto access = handle_.writeAccess();
  std::vector<SVGGraphicsElement> result;

  // Descendants of both this element and the reference element are below whichever is deeper.
  SVGElement root = *this;
  if (referenceElement && !IsInclusiveAncestor(*referenceElement, *this)) {
    if (!IsInclusiveAncestor(*this, *referenceElement)) {
      return result;
    }
    root = *referenceElement;
  }

  const std::optional<Transform2d> rectFromDocument = prepareRectQuery(rect);
  if (!rectFromDocument) {
    return result;
  }
  components::RenderingContext context(*handle_.registry());
  components::StrokeHitBudget budget = components::StrokeHitBudget::ForRectQuery();
  VisitRectQueryElements(root.entityHandle(), [&](EntityHandle handle) {
    if (handle.entity() != root.entityHandle().entity() &&
        context.matchesRect(handle.entity(), rect, *rectFromDocument, match, budget)) {
      result.push_back(CreateFromEntityHandle(handle).cast<SVGGraphicsElement>());
    }
    return true;
  });
  return result;
}

bool SVGSVGElement::allContentMatchesRect(const SVGElement& element, const Box2d& rect,
                                          components::RectMatch match) const {
  [[maybe_unused]] const auto access = handle_.writeAccess();
  if (!IsInclusiveAncestor(*this, element)) {
    return false;
  }
  const std::optional<Transform2d> rectFromDocument = prepareRectQuery(rect);
  if (!rectFromDocument) {
    return false;
  }
  components::RenderingContext context(*handle_.registry());
  components::StrokeHitBudget budget = components::StrokeHitBudget::ForRectQuery();
  bool foundAny = false;
  bool allMatch = true;
  VisitRectQueryElements(element.entityHandle(), [&](EntityHandle handle) {
    foundAny = true;
    allMatch = context.matchesRect(handle.entity(), rect, *rectFromDocument, match, budget);
    return allMatch;
  });
  return foundAny && allMatch;
}

std::optional<Transform2d> SVGSVGElement::prepareRectQuery(const Box2d& rect) const {
  const Vector2d size = rect.size();
  if (!IsFinite(rect.topLeft) || !IsFinite(rect.bottomRight) || size.x < 0.0 || size.y < 0.0) {
    return std::nullopt;
  }

  Registry& registry = *handle_.registry();
  restoreStandaloneState();
  ParseWarningSink sink = ParseWarningSink::Disabled();
  components::RenderingContext(registry).instantiateRenderTree(/*verbose=*/false, sink);

  components::LayoutSystem layoutSystem;
  if (handle_.entity() == registry.ctx().get<components::SVGDocumentContext>().rootEntity) {
    return layoutSystem.getRootViewBoxTransform(registry);
  }
  const std::optional<SVGElement> parent = parentElement();
  if (!parent) {
    return std::nullopt;
  }
  const Transform2d documentFromParent =
      layoutSystem.getEntityFromWorldTransform(parent->entityHandle());
  if (documentFromParent.determinant() == 0.0) {
    return std::nullopt;
  }
  return documentFromParent.inverse();
}

}  // namespace donner::svg
