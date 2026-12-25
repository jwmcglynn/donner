#include "donner/svg/SVGLength.h"

#include <cmath>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/xml/components/TreeComponent.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/components/SVGDocumentContext.h"
#include "donner/svg/components/layout/LayoutSystem.h"
#include "donner/svg/components/style/StyleSystem.h"
#include "donner/svg/core/FontMetricsProvider.h"
#include "donner/svg/renderer/ExternalUseStyleRetention.h"
#include "donner/svg/text/TextEngine.h"

namespace donner::svg {
namespace {

/// What the relative units of a length refer to.
struct LengthBasis {
  Box2d viewBox;
  FontMetrics fontMetrics;
};

/// Whether \p entity is the outermost svg element or one of its descendants.
bool IsInDocumentTree(const Registry& registry, Entity entity) {
  const Entity root = registry.ctx().get<components::SVGDocumentContext>().rootEntity;
  while (entity != entt::null && entity != root) {
    entity = registry.get<donner::components::TreeComponent>(entity).parent();
  }
  return entity != entt::null;
}

/// The box that a percentage on \p handle refers to, for an element in the document tree.
Box2d PercentageBox(EntityHandle handle, const components::ComputedStyleComponent& style,
                    ParseWarningSink& sink) {
  Registry& registry = *handle.registry();
  components::LayoutSystem layout;
  if (handle.entity() == registry.ctx().get<components::SVGDocumentContext>().rootEntity) {
    const FontMetrics fontMetrics =
        components::LayoutSystem::resolveFontMetrics(registry, handle.entity(), Box2d());
    return Box2d::WithSize(
        layout.createComputedSizedElementComponentWithStyle(handle, style, fontMetrics, sink)
            .bounds.size());
  }
  // An element that establishes a viewport is itself placed in the one around it.
  const Entity parent = handle.get<donner::components::TreeComponent>().parent();
  return layout.getViewBox(EntityHandle(registry, parent));
}

/// The basis of the relative units for \p element, or an error if it is not in the document tree.
Expected<LengthBasis, DomError> ResolveLengthBasis(const SVGElement& element,
                                                   bool needsFontTableMetrics) {
  // SVGElement::withWriteAccess() is for edits: it takes the animated values off the element.
  const SVGDocument document = SVGElement(element).ownerDocument();
  const DocumentWriteAccess access(*document.handle());
  const EntityHandle handle = element.entityHandle();
  Registry& registry = *handle.registry();
  if (!IsInDocumentTree(registry, handle.entity())) {
    return Unexpected(DomError{DomErrorType::NotSupportedError,
                               "Relative lengths need an element in the document tree"});
  }
  components::ExternalUseStyleRetention::RestoreStandaloneForRead(registry);
  // The font size and the viewports around the element can depend on font metrics too, so prepare
  // the fonts first, whatever the unit of the length.
  if (!registry.ctx().contains<FontMetricsProvider>()) {
    TextEngine::ensureDocumentFontsPrepared(registry);
  }
  components::LayoutSystem::preparePendingLayoutForPublicQuery(registry);
  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  const components::ComputedStyleComponent& style =
      components::StyleSystem().computeStyle(handle, disabledSink);
  LengthBasis basis;
  basis.viewBox = PercentageBox(handle, style, disabledSink);
  basis.fontMetrics = components::LayoutSystem::resolveFontMetrics(
      registry, handle.entity(), basis.viewBox, needsFontTableMetrics);
  return basis;
}

}  // namespace

Expected<double, DomError> LengthToUserUnits(const SVGElement& element, const Lengthd& length,
                                             Lengthd::Extent extent) {
  if (length.isAbsoluteSize()) {
    return length.toPixels(Box2d(), FontMetrics(), extent);
  }
  const Expected<LengthBasis, DomError> basis =
      ResolveLengthBasis(element, length.usesFontMetricUnit());
  if (!basis) {
    return Unexpected(basis.error());
  }
  return length.toPixels(basis->viewBox, basis->fontMetrics, extent);
}

Expected<Lengthd, DomError> ConvertLengthToUnit(const SVGElement& element, const Lengthd& length,
                                                Lengthd::Unit unit, Lengthd::Extent extent) {
  const Lengthd one(1.0, unit);
  Expected<LengthBasis, DomError> basis = LengthBasis();
  if (!length.isAbsoluteSize() || !one.isAbsoluteSize()) {
    basis = ResolveLengthBasis(element, length.usesFontMetricUnit() || one.usesFontMetricUnit());
  }
  if (!basis) {
    return Unexpected(basis.error());
  }
  // Every unit is a multiple of a user unit, so the size of one of them is all that is needed.
  const double value = length.toPixels(basis->viewBox, basis->fontMetrics, extent) /
                       one.toPixels(basis->viewBox, basis->fontMetrics, extent);
  if (!std::isfinite(value)) {
    return Unexpected(
        DomError{DomErrorType::OperationError, "The length cannot be expressed in this unit"});
  }
  return Lengthd(value, unit);
}

}  // namespace donner::svg
