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
  // An element with another type keeps its text but refuses new text, so set the type last.
  style->setContents(copyText ? stylesheet->text : RcString());
  style->setType(type);
  std::ignore = components::GetOrCreateStylesheet(target).setMedia(media);
}

void CopySelectorText(EntityHandle source, EntityHandle target) {
  if (source.all_of<components::ProjectedNonWhitespaceTextTag>()) {
    target.get_or_emplace<components::ProjectedNonWhitespaceTextTag>();
  } else if (const std::optional<xml::XMLNode> node = xml::XMLNode::TryCast(source)) {
    components::RecordDiscardedSelectorText(target, *node);
  }
}

void ClearText(EntityHandle handle) {
  if (auto* text = handle.try_get<components::TextComponent>()) {
    text->text = RcString();
    text->textChunks.clear();
  }
  handle.remove<components::DescriptiveTextComponent>();
}

/// One text node or CDATA section.
struct TextPiece {
  RcString value;
  bool isCData = false;
};

/// The text before the first copied child element, between each two of them and after the last one.
using SplitText = std::vector<std::vector<TextPiece>>;

/// Whether `cloneNode` copies \p child. It leaves out XML elements that have no SVG element.
bool IsCopiedElement(EntityHandle child) {
  return child.all_of<components::ElementTypeComponent>() &&
         !child.all_of<components::ShadowTreeRootComponent>();
}

/// A child node, and where the source continues at or after it. A node that is only in the tree has
/// no source offset of its own.
struct ChildPosition {
  EntityHandle handle;
  std::optional<std::size_t> sourceOffset;
};

std::vector<ChildPosition> ChildPositions(EntityHandle element) {
  std::vector<ChildPosition> result;
  donner::components::ForAllChildren(element, [&result](EntityHandle handle) {
    const std::optional<xml::XMLNode> node = xml::XMLNode::TryCast(handle);
    const std::optional<FileOffset> start = node ? node->sourceStartOffset() : std::nullopt;
    result.push_back({handle, start ? start->offset : std::nullopt});
  });
  std::optional<std::size_t> next;
  for (auto child = result.rbegin(); child != result.rend(); ++child) {
    if (child->sourceOffset) {
      next = child->sourceOffset;
    } else {
      child->sourceOffset = next;
    }
  }
  return result;
}

/// The direct text of \p element in the XML tree. With \p includeProjected, this includes the text
/// nodes that the SVG parser took out of the tree, for which the element keeps a record. The
/// element and its child elements do not need to be XML nodes: elements that were not inserted yet
/// are not.
SplitText XmlDirectText(EntityHandle element, bool includeProjected) {
  const std::optional<xml::XMLNode> elementNode = xml::XMLNode::TryCast(element);
  const std::vector<xml::XMLNode::ProjectedTextChild> removed =
      elementNode && includeProjected ? elementNode->projectedTextChildren()
                                      : std::vector<xml::XMLNode::ProjectedTextChild>();
  auto nextRemoved = removed.begin();
  SplitText result(1);
  const auto addRemovedBefore = [&](const std::optional<std::size_t>& offset) {
    for (; nextRemoved != removed.end() && (!offset || nextRemoved->start < *offset);
         ++nextRemoved) {
      result.back().push_back({nextRemoved->value, nextRemoved->type == xml::XMLNode::Type::CData});
    }
  };

  for (const ChildPosition& position : ChildPositions(element)) {
    addRemovedBefore(position.sourceOffset);
    if (IsCopiedElement(position.handle)) {
      result.emplace_back();
    } else if (const auto child = xml::XMLNode::TryCast(position.handle);
               child && (child->type() == xml::XMLNode::Type::Data ||
                         child->type() == xml::XMLNode::Type::CData)) {
      result.back().push_back(
          {child->value().value_or(RcString()), child->type() == xml::XMLNode::Type::CData});
    }
  }
  addRemovedBefore(std::nullopt);
  return result;
}

/// The direct text that \p element stores, split at its copied child elements, or std::nullopt if
/// it does not store any. An element that does not record where its text was returns one part.
/// Unlike the function with this name in SVGDocument.cc, which reads the text to write on
/// insertion, this includes the text of a `<style>` whose type is not CSS.
std::optional<std::vector<std::string>> StoredDirectText(EntityHandle element) {
  if (const auto* text = element.try_get<components::TextComponent>()) {
    std::vector<std::string> parts;
    std::size_t begin = 0;
    std::size_t end = 0;
    components::ForAllChildrenSplittingText(element, [&](EntityHandle child) {
      end = components::FirstChunkAfterChild(*text, child, end);
      if (IsCopiedElement(child)) {
        parts.push_back(components::JoinTextChunks(*text, begin, end).str());
        begin = end;
      }
    });
    parts.push_back(components::JoinTextChunks(*text, begin, text->textChunks.size()).str());
    return parts;
  }
  if (const auto* text = element.try_get<components::DescriptiveTextComponent>()) {
    return std::vector<std::string>{text->text.str()};
  }
  if (const auto* style = element.try_get<components::StylesheetComponent>();
      style != nullptr && (style->isCssType() || !style->text.empty()) &&
      element.get<components::ElementTypeComponent>().type() == ElementType::Style) {
    return std::vector<std::string>{style->text.str()};
  }
  return std::nullopt;
}

/// The text of each part of \p split.
std::vector<std::string> JoinPieces(const SplitText& split) {
  std::vector<std::string> parts;
  for (const std::vector<TextPiece>& pieces : split) {
    std::string& part = parts.emplace_back();
    for (const TextPiece& piece : pieces) {
      part += std::string_view(piece.value);
    }
  }
  return parts;
}

/// Whether \p stored is the same text as \p split.
bool HasSameText(const SplitText& split, const std::vector<std::string>& stored) {
  const std::vector<std::string> parts = JoinPieces(split);
  return stored == parts ||
         (stored.size() == 1 &&
          stored.front() == std::accumulate(parts.begin(), parts.end(), std::string()));
}

/// The current direct text of \p element, split at the \p childCount child elements that are
/// copied. \p stored is its stored text.
SplitText CurrentDirectText(EntityHandle element,
                            const std::optional<std::vector<std::string>>& stored,
                            std::size_t childCount) {
  const bool treeHoldsText = stored && components::TreeHoldsText(element);
  SplitText result = XmlDirectText(element, /*includeProjected=*/!treeHoldsText);
  if (result.size() != childCount + 1 ||
      (stored && !treeHoldsText && !HasSameText(result, *stored))) {
    result.assign(childCount + 1, {});
    for (std::size_t i = 0; stored && i < std::min(stored->size(), result.size()); ++i) {
      result[i].push_back({RcString((*stored)[i])});
    }
  }
  return result;
}

/// Whether inserting a copy of \p source writes \p text from what the copy stores, so that it needs
/// no text nodes. Text that is appended to such a copy is written too. A stylesheet that was copied
/// without its text, because of the resource limits, is written without it.
bool IsWrittenFromStoredText(EntityHandle source, std::vector<std::string> stored,
                             const SplitText& text) {
  const auto* style = source.try_get<components::StylesheetComponent>();
  const bool hasCData = std::ranges::any_of(text, [](const std::vector<TextPiece>& pieces) {
    return std::ranges::any_of(pieces, &TextPiece::isCData);
  });
  if ((style != nullptr && !style->isCssType()) || hasCData) {
    return false;
  }
  stored.resize(std::max(stored.size(), text.size()));
  return JoinPieces(text) == stored;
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

  if (copyText) {
    CopySelectorText(source, target);
  } else {
    ClearText(target);
  }
}

void CopyTextNodes(xml::XMLDocument document,
                   std::span<const std::pair<EntityHandle, EntityHandle>> clones) {
  for (const auto& [source, clone] : clones) {
    std::vector<EntityHandle> children;
    donner::components::ForAllChildren(
        clone, [&children](EntityHandle child) { children.push_back(child); });

    const std::optional<std::vector<std::string>> stored = StoredDirectText(source);
    const SplitText text = CurrentDirectText(source, stored, children.size());
    if (stored) {
      if (IsWrittenFromStoredText(source, *stored, text)) {
        continue;
      }
      // Write the text nodes instead of the stored text, also if there are none.
      clone.emplace_or_replace<components::TextInTreeTag>();
    }
    for (std::size_t i = 0; i < text.size(); ++i) {
      const EntityHandle next = i < children.size() ? children[i] : EntityHandle();
      for (const TextPiece& piece : text[i]) {
        // Text that XML cannot represent would make the whole insertion fail.
        if (piece.value.empty() || !xml::EscapeTextContent(piece.value)) {
          continue;
        }
        const xml::XMLNode node = piece.isCData
                                      ? xml::XMLNode::CreateCDataNode(document, piece.value)
                                      : xml::XMLNode::CreateDataNode(document, piece.value);
        components::TreeMutation::InsertBefore(clone, node.entityHandle(), next);
      }
    }
  }
}

}  // namespace donner::svg::details
