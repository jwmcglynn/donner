#include "donner/svg/ElementClone.h"

#include <algorithm>
#include <cstddef>
#include <numeric>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "donner/base/xml/XMLEscape.h"
#include "donner/base/xml/XMLNode.h"
#include "donner/base/xml/components/AttributesComponent.h"
#include "donner/base/xml/components/TreeComponent.h"
#include "donner/svg/ElementFactory.h"
#include "donner/svg/SVGStyleElement.h"
#include "donner/svg/UseReference.h"
#include "donner/svg/components/ClassComponent.h"
#include "donner/svg/components/ConditionalProcessingComponent.h"
#include "donner/svg/components/DescriptiveTextComponent.h"
#include "donner/svg/components/DocumentMedia.h"
#include "donner/svg/components/ElementTypeComponent.h"
#include "donner/svg/components/HyperlinkComponent.h"
#include "donner/svg/components/IdComponent.h"
#include "donner/svg/components/PathLengthComponent.h"
#include "donner/svg/components/PreserveAspectRatioComponent.h"
#include "donner/svg/components/RenderingBehaviorComponent.h"
#include "donner/svg/components/StylesheetComponent.h"
#include "donner/svg/components/TreeMutation.h"
#include "donner/svg/components/animation/AnimateMotionComponent.h"
#include "donner/svg/components/animation/AnimateTransformComponent.h"
#include "donner/svg/components/animation/AnimateValueComponent.h"
#include "donner/svg/components/animation/AnimationTimingComponent.h"
#include "donner/svg/components/animation/SetAnimationComponent.h"
#include "donner/svg/components/filter/FilterComponent.h"
#include "donner/svg/components/filter/FilterPrimitiveComponent.h"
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
#include "donner/svg/components/resources/ImageComponent.h"
#include "donner/svg/components/shadow/ShadowEntityComponent.h"
#include "donner/svg/components/shape/CircleComponent.h"
#include "donner/svg/components/shape/EllipseComponent.h"
#include "donner/svg/components/shape/LineComponent.h"
#include "donner/svg/components/shape/PathComponent.h"
#include "donner/svg/components/shape/PolyComponent.h"
#include "donner/svg/components/shape/RectComponent.h"
#include "donner/svg/components/style/SelectorContent.h"
#include "donner/svg/components/style/StyleComponent.h"
#include "donner/svg/components/text/TextComponent.h"
#include "donner/svg/components/text/TextContentProjection.h"
#include "donner/svg/components/text/TextPathComponent.h"
#include "donner/svg/components/text/TextPositioningComponent.h"
#include "donner/svg/components/text/TextRootComponent.h"
#include "donner/svg/renderer/AnimationPresentation.h"

namespace donner::svg::details {

namespace {

/// Components that hold what the author wrote. Attributes and stylesheets are copied separately.
using AuthoredComponents = entt::type_list<
    components::AnimateMotionComponent, components::AnimateTransformComponent,
    components::AnimateValueComponent, components::AnimationTimingComponent,
    components::CircleComponent, components::ClassComponent, components::ClipPathComponent,
    components::ConditionalProcessingComponent, components::DescriptiveTextComponent,
    components::ElementTypeComponent, components::EllipseComponent, components::FEBlendComponent,
    components::FEColorMatrixComponent, components::FEComponentTransferComponent,
    components::FECompositeComponent, components::FEConvolveMatrixComponent,
    components::FEDiffuseLightingComponent, components::FEDisplacementMapComponent,
    components::FEDropShadowComponent, components::FEFloodComponent, components::FEFuncComponent,
    components::FEGaussianBlurComponent, components::FEImageComponent, components::FEMergeComponent,
    components::FEMergeNodeComponent, components::FEMorphologyComponent,
    components::FEOffsetComponent, components::FESpecularLightingComponent,
    components::FETileComponent, components::FETurbulenceComponent, components::FilterComponent,
    components::FilterPrimitiveComponent, components::GradientComponent,
    components::HyperlinkComponent, components::IdComponent, components::ImageComponent,
    components::LightSourceComponent, components::LineComponent,
    components::LinearGradientComponent, components::MPathComponent, components::MarkerComponent,
    components::MaskComponent, components::PathComponent, components::PathLengthComponent,
    components::PatternComponent, components::PolyComponent,
    components::PreserveAspectRatioComponent, components::RadialGradientComponent,
    components::RectComponent, components::RenderingBehaviorComponent,
    components::SetAnimationComponent, components::SizedElementComponent, components::StopComponent,
    components::StyleComponent, components::SymbolComponent, components::TextChunkPositionComponent,
    components::TextComponent, components::TextPathComponent, components::TextPositioningComponent,
    components::TextRootComponent, components::TransformComponent, components::ViewBoxComponent>;

template <typename Component>
void CopyComponent(EntityHandle source, EntityHandle target) {
  if (!source.all_of<Component>()) {
    target.remove<Component>();
  } else if constexpr (std::is_empty_v<Component>) {
    target.emplace_or_replace<Component>();
  } else {
    Component copy = source.get<Component>();
    target.emplace_or_replace<Component>(std::move(copy));
  }
}

void CopyAttributes(EntityHandle source, EntityHandle target) {
  const auto* attributes = source.try_get<donner::components::AttributesComponent>();
  if (attributes == nullptr) {
    return;
  }
  auto& targetAttributes = target.get_or_emplace<donner::components::AttributesComponent>();
  for (const xml::XMLQualifiedNameRef& name : attributes->attributes()) {
    targetAttributes.setAttribute(*target.registry(), name, attributes->getAttribute(name).value());
  }
}

/// Parse the contents again, since the source map of the original does not apply to the copy.
void CopyStylesheet(EntityHandle source, EntityHandle target, bool copyText) {
  std::optional<SVGStyleElement> style = ElementFactory::TryWrapStyle(target);
  const auto* stylesheet = source.try_get<components::StylesheetComponent>();
  if (!style.has_value() || stylesheet == nullptr) {
    return;
  }
  const RcString type = stylesheet->type;
  const RcString media = stylesheet->media;
  const bool disabled = stylesheet->disabled;
  style->setContents(copyText ? stylesheet->text : RcString());
  auto& targetStylesheet = components::GetOrCreateStylesheet(target);
  targetStylesheet.type = type;
  targetStylesheet.disabled = disabled;
  if (!targetStylesheet.isCssType()) {
    const RcString retainedText = targetStylesheet.text;
    targetStylesheet = targetStylesheet.withoutContents();
    targetStylesheet.text = retainedText;
    targetStylesheet.disabled = disabled;
  }
  std::ignore = targetStylesheet.setMedia(media);
}

void ClearText(EntityHandle handle) {
  if (auto* text = handle.try_get<components::TextComponent>()) {
    text->text = RcString();
    text->textChunks.clear();
  }
  handle.remove<components::DescriptiveTextComponent>();
}

/// Whether `cloneNode` copies \p child. It leaves out XML elements that have no SVG element.
bool IsCopiedElement(EntityHandle child) {
  return child.all_of<components::ElementTypeComponent>() &&
         !child.all_of<components::ShadowTreeRootComponent>();
}

void CloneDirectTextChild(xml::XMLDocument& document, EntityHandle clone, EntityHandle child,
                          EntityHandle nextCloneElement) {
  const std::optional<xml::XMLNode> node = xml::XMLNode::TryCast(child);
  if (!node.has_value() ||
      (node->type() != xml::XMLNode::Type::Data && node->type() != xml::XMLNode::Type::CData)) {
    return;
  }
  const RcString value = node->value().value_or(RcString());
  if (value.empty()) {
    return;
  }
  const xml::XMLNode copy = node->type() == xml::XMLNode::Type::CData
                                ? xml::XMLNode::CreateCDataNode(document, value)
                                : xml::XMLNode::CreateDataNode(document, value);
  components::TreeMutation::InsertBefore(clone, copy.entityHandle(), nextCloneElement);
}

}  // namespace

void CopyElementState(EntityHandle source, EntityHandle target, bool copyText) {
  // A running animation can keep its value in place of the authored one.
  components::RestoreAnimationPresentationForMutation(*source.registry(), source.entity());

  [&]<typename... Components>(entt::type_list<Components...>) {
    (CopyComponent<Components>(source, target), ...);
  }(AuthoredComponents{});
  CopyAttributes(source, target);
  if (target.get<components::ElementTypeComponent>().type() == ElementType::Use) {
    RetargetUseFromAttributes(target);
  }
  CopyStylesheet(source, target, copyText);

  if (!copyText) {
    ClearText(target);
  }
}

void CopyTextNodes(xml::XMLDocument document,
                   std::span<const std::pair<EntityHandle, EntityHandle>> clones) {
  for (const auto& [source, clone] : clones) {
    if (clone.get<components::ElementTypeComponent>().type() == ElementType::Style) {
      components::ResetSelectorTextContent(clone);
    }
    std::vector<EntityHandle> cloneChildren;
    donner::components::ForAllChildren(
        clone, [&cloneChildren](EntityHandle child) { cloneChildren.push_back(child); });

    std::size_t nextElementIndex = 0;
    donner::components::ForAllChildren(source, [&](EntityHandle child) {
      if (IsCopiedElement(child)) {
        if (nextElementIndex < cloneChildren.size()) {
          ++nextElementIndex;
        }
        return;
      }
      const EntityHandle next = nextElementIndex < cloneChildren.size()
                                    ? cloneChildren[nextElementIndex]
                                    : EntityHandle();
      CloneDirectTextChild(document, clone, child, next);
    });
  }
}

}  // namespace donner::svg::details
