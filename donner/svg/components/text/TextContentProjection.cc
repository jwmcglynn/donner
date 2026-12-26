#include "donner/svg/components/text/TextContentProjection.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "donner/base/xml/XMLNode.h"
#include "donner/base/xml/XMLNodeTypeComponent.h"
#include "donner/base/xml/components/TreeComponent.h"

namespace donner::svg::components {
namespace {

/// Give \p target the same position in the text as \p source.
void CopyChunkPosition(EntityHandle target, EntityHandle source) {
  if (const auto* position = source.try_get<TextChunkPositionComponent>()) {
    const TextChunkPositionComponent copy = *position;
    target.emplace_or_replace<TextChunkPositionComponent>(copy);
  } else {
    target.remove<TextChunkPositionComponent>();
  }
}

/// Leave one chunk between each pair of child elements, as after a parse.
void JoinAdjacentChunks(EntityHandle element, TextComponent& text) {
  SmallVector<RcString, 1> joined;
  std::size_t begin = 0;
  ForAllChildrenSplittingText(element, [&](EntityHandle child) {
    const std::size_t end = FirstChunkAfterChild(text, child, begin);
    joined.emplace_back(JoinTextChunks(text, begin, end));
    child.emplace_or_replace<TextChunkPositionComponent>(joined.size());
    begin = end;
  });
  joined.emplace_back(JoinTextChunks(text, begin, text.textChunks.size()));
  text.textChunks = std::move(joined);
  text.joinChunksAt = static_cast<std::uint32_t>(std::clamp<std::size_t>(
      2 * text.textChunks.size(), 16, std::numeric_limits<std::uint32_t>::max()));
}

/// Make the last chunk of \p element empty and return its index.
std::size_t StartEmptyChunk(EntityHandle element) {
  auto& text = element.get<TextComponent>();
  if (text.textChunks.empty() || !text.textChunks.back().empty()) {
    if (text.textChunks.size() >= text.joinChunksAt) {
      JoinAdjacentChunks(element, text);
    }
    text.textChunks.emplace_back(RcString());
  }
  return text.textChunks.size() - 1;
}

/// The closest sibling before \p child that splits the text, or an invalid handle.
EntityHandle SplittingSiblingBefore(EntityHandle child) {
  Registry& registry = *child.registry();
  Entity sibling = child.get<donner::components::TreeComponent>().previousSibling();
  while (sibling != entt::null && !SplitsDirectText(EntityHandle(registry, sibling))) {
    sibling = registry.get<donner::components::TreeComponent>(sibling).previousSibling();
  }
  return sibling == entt::null ? EntityHandle() : EntityHandle(registry, sibling);
}

}  // namespace

void ProjectDirectText(TextComponent& text, const xml::XMLNode& node, std::size_t contentBytes) {
  std::string combined;
  combined.reserve(contentBytes);
  text.textChunks.clear();

  // Joining a whole chunk before storing it keeps many small text nodes linear.
  std::size_t chunkStart = 0;
  bool chunkHasText = false;
  const auto storeChunk = [&] {
    if (chunkHasText) {
      text.appendToLastChunk(std::string_view(combined).substr(chunkStart));
    }
    chunkStart = combined.size();
    chunkHasText = false;
  };

  for (std::optional<xml::XMLNode> child = node.firstChild(); child; child = child->nextSibling()) {
    if (child->type() == xml::XMLNode::Type::Data || child->type() == xml::XMLNode::Type::CData) {
      const RcString value = child->value().value_or(RcString());
      combined.append(value.data(), value.size());
      chunkHasText = true;
    } else if (child->type() == xml::XMLNode::Type::Element) {
      storeChunk();
      text.beginChunkAfterChild();
      child->entityHandle().emplace_or_replace<TextChunkPositionComponent>(text.textChunks.size() -
                                                                           1);
    }
  }
  storeChunk();
  text.text = RcString(combined);
}

bool SplitsDirectText(EntityHandle child) {
  const auto* type = child.try_get<xml::components::XMLNodeTypeComponent>();
  return type == nullptr || type->type() == xml::XMLNode::Type::Element;
}

void PlaceTextBeforeChildren(EntityHandle element) {
  const std::size_t end = StartEmptyChunk(element);
  ForAllChildrenSplittingText(element, [end](EntityHandle child) {
    child.emplace_or_replace<TextChunkPositionComponent>(end);
  });
}

void SplitDirectTextAtInsertedChild(EntityHandle child) {
  Registry& registry = *child.registry();
  const auto& tree = child.get<donner::components::TreeComponent>();
  if (!registry.all_of<TextComponent>(tree.parent()) || !SplitsDirectText(child)) {
    return;
  }

  if (tree.nextSibling() == entt::null) {
    child.emplace_or_replace<TextChunkPositionComponent>(
        StartEmptyChunk(EntityHandle(registry, tree.parent())));
  } else if (const EntityHandle next(registry, tree.nextSibling()); SplitsDirectText(next)) {
    // Text before the next element stays in front of the inserted child.
    CopyChunkPosition(child, next);
  } else if (const EntityHandle previous = SplittingSiblingBefore(child)) {
    CopyChunkPosition(child, previous);
  } else {
    child.emplace_or_replace<TextChunkPositionComponent>(std::size_t(0));
  }
}

void SplitDirectTextAtReplacedChild(EntityHandle newChild, EntityHandle oldChild) {
  if (SplitsDirectText(newChild) && SplitsDirectText(oldChild)) {
    CopyChunkPosition(newChild, oldChild);
  } else {
    SplitDirectTextAtInsertedChild(newChild);
  }
}

RcString JoinTextChunks(const TextComponent& text, std::size_t begin, std::size_t end) {
  if (begin >= end) {
    return RcString();
  }
  if (end - begin == 1) {
    return text.textChunks[begin];
  }

  std::string joined;
  for (std::size_t i = begin; i < end; ++i) {
    joined.append(text.textChunks[i].data(), text.textChunks[i].size());
  }
  return RcString(joined);
}

std::size_t FirstChunkAfterChild(const TextComponent& text, EntityHandle child,
                                 std::size_t previous) {
  const std::size_t chunkCount = text.textChunks.size();
  // A child without a position belongs to content that was rejected; the old text is still there.
  const auto* position = child.try_get<TextChunkPositionComponent>();
  return position ? std::clamp(position->firstChunkAfter, previous, chunkCount)
                  : std::min(previous + 1, chunkCount);
}

}  // namespace donner::svg::components

DONNER_INSTANTIATE_ECS_STORAGE(::donner::svg::components::TextComponent)
