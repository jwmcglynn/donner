#include "donner/svg/ElementText.h"

#include <vector>

#include "donner/base/xml/components/TreeComponent.h"
#include "donner/svg/ElementFactory.h"
#include "donner/svg/SVGStyleElement.h"
#include "donner/svg/components/DescriptiveTextComponent.h"
#include "donner/svg/components/ElementTypeComponent.h"
#include "donner/svg/components/ParsedPayloadResourceBudget.h"
#include "donner/svg/components/StylesheetComponent.h"
#include "donner/svg/components/TreeMutation.h"
#include "donner/svg/components/shadow/ShadowEntityComponent.h"
#include "donner/svg/components/style/SelectorContent.h"
#include "donner/svg/components/text/TextComponent.h"
#include "donner/svg/components/text/TextContentProjection.h"
#include "donner/svg/components/text/TextInvalidation.h"

namespace donner::svg::details {

namespace {

using donner::components::TreeComponent;
using Budget = components::ParsedPayloadResourceBudget;

/// How an element stores its direct text.
enum class TextStorage {
  None,         //!< Not stored.
  Direct,       //!< In a \ref components::TextComponent, split at the child elements.
  Descriptive,  //!< As one string, for `<title>`, `<desc>` and `<metadata>`.
  Stylesheet,   //!< As CSS.
};

TextStorage StorageOf(EntityHandle element) {
  if (element.all_of<components::TextComponent>()) {
    return TextStorage::Direct;
  }
  const auto* type = element.try_get<components::ElementTypeComponent>();
  switch (type != nullptr ? type->type() : ElementType::Unknown) {
    case ElementType::Title:
    case ElementType::Desc:
    case ElementType::Metadata: return TextStorage::Descriptive;
    case ElementType::Style: {
      const auto* style = element.try_get<components::StylesheetComponent>();
      return style == nullptr || style->isCssType() ? TextStorage::Stylesheet : TextStorage::None;
    }
    default: return TextStorage::None;
  }
}

/// An element whose text is being read.
struct ReadPosition {
  EntityHandle element;
  Entity nextChild = entt::null;
  std::size_t nextChunk = 0;  //!< First chunk of direct text that has not been read.
};

ReadPosition StartReading(EntityHandle element, std::string& result) {
  switch (StorageOf(element)) {
    case TextStorage::Descriptive:
      if (const auto* text = element.try_get<components::DescriptiveTextComponent>()) {
        result += std::string_view(text->text);
      }
      break;
    case TextStorage::Stylesheet:
      if (const auto* style = element.try_get<components::StylesheetComponent>()) {
        result += std::string_view(style->text);
      }
      break;
    case TextStorage::Direct:
    case TextStorage::None: break;
  }
  return {.element = element, .nextChild = element.get<TreeComponent>().firstChild()};
}

/// Read the direct text of an element up to chunk \p end.
void ReadChunks(ReadPosition& position, std::size_t end, std::string& result) {
  const auto& text = position.element.get<components::TextComponent>();
  result += std::string_view(components::JoinTextChunks(text, position.nextChunk, end));
  position.nextChunk = end;
}

}  // namespace

std::string ReadTextContent(EntityHandle element) {
  Registry& registry = *element.registry();
  std::string result;
  std::vector<ReadPosition> open{StartReading(element, result)};
  while (!open.empty()) {
    ReadPosition& position = open.back();
    const auto* text = position.element.try_get<components::TextComponent>();
    if (position.nextChild == entt::null) {
      if (text != nullptr) {
        ReadChunks(position, text->textChunks.size(), result);
      }
      open.pop_back();
      continue;
    }

    const EntityHandle child(registry, position.nextChild);
    position.nextChild = child.get<TreeComponent>().nextSibling();
    if (child.all_of<components::ShadowEntityComponent>() || !components::SplitsDirectText(child)) {
      continue;
    }
    if (text != nullptr) {
      ReadChunks(position, components::FirstChunkAfterChild(*text, child, position.nextChunk),
                 result);
    }
    open.push_back(StartReading(child, result));
  }
  return result;
}

std::optional<RcString> WhyTextCannotBeStored(EntityHandle element, std::size_t bytes) {
  if (bytes == 0) {
    return std::nullopt;
  }
  const TextStorage storage = StorageOf(element);
  if (storage == TextStorage::None) {
    return RcString("Text is not supported directly in this element");
  }

  std::optional<std::size_t> retainedBytes = Budget::estimateProjectedContentBytes(bytes, 1);
  Budget::Category category = Budget::Category::ProjectedText;
  if (storage == TextStorage::Stylesheet && retainedBytes.has_value()) {
    retainedBytes = Budget::estimateStylesheetPreflightBytes(bytes, *retainedBytes);
    category = Budget::Category::Stylesheet;
  }
  const auto* budget = element.registry()->ctx().find<Budget>();
  if (!retainedBytes.has_value() ||
      (budget != nullptr && !budget->canReserve(element.entity(), *retainedBytes, category))) {
    return RcString("The text exceeds the memory limit of the document");
  }
  return std::nullopt;
}

void ReplaceContentWithText(EntityHandle element, const RcString& text) {
  Registry& registry = *element.registry();
  for (Entity child = element.get<TreeComponent>().firstChild(); child != entt::null;) {
    const Entity next = registry.get<TreeComponent>(child).nextSibling();
    if (!registry.all_of<components::ShadowEntityComponent>(child)) {
      components::TreeMutation::RemoveChild(element, EntityHandle(registry, child));
    }
    child = next;
  }

  const bool wasEmpty = components::IsSelectorEmpty(registry, element.entity(), nullptr);
  components::ResetSelectorTextContent(element);
  switch (StorageOf(element)) {
    case TextStorage::Direct: {
      auto& component = element.get<components::TextComponent>();
      component.text = text;
      component.textChunks.clear();
      component.textChunks.emplace_back(text);
      (void)components::InvalidateTextLayout(element);
      break;
    }
    case TextStorage::Descriptive:
      element.get_or_emplace<components::DescriptiveTextComponent>().text = text;
      break;
    case TextStorage::Stylesheet: ElementFactory::TryWrapStyle(element)->setContents(text); break;
    case TextStorage::None: break;
  }
  if (wasEmpty != components::IsSelectorEmpty(registry, element.entity(), nullptr)) {
    components::TreeMutation::InvalidateTextContentStyles(element);
  }
}

}  // namespace donner::svg::details
