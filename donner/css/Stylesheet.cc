#include "donner/css/Stylesheet.h"

#include <utility>

namespace donner::css {

namespace {

/// Copy the entries of \p all whose index satisfies \p applies.
template <typename T>
std::vector<T> SelectIf(const std::vector<T>& all, const auto& applies) {
  std::vector<T> result;
  for (std::size_t i = 0; i < all.size(); ++i) {
    if (applies(i)) {
      result.push_back(all[i]);
    }
  }
  return result;
}

/// Copy the layer syntax, leaving out events and font faces of conditions that do not hold.
std::shared_ptr<const StylesheetLayers> SelectLayers(const ConditionalStylesheetContent& content,
                                                     const auto& applies) {
  if (!content.layers) {
    return nullptr;
  }
  auto result = std::make_shared<StylesheetLayers>();
  result->nodes = content.layers->nodes;
  std::uint32_t nextImport = 0;
  for (LayerEvent event : content.layers->events) {
    if (event.kind == LayerEvent::Kind::Import) {
      if (!applies(content.imports[event.index].condition)) {
        continue;
      }
      event.index = nextImport++;
    } else if (!applies(event.condition)) {
      continue;
    }
    result->events.push_back(event);
  }
  const auto& faceLayers = content.layers->fontFaceLayers;
  for (std::size_t i = 0; i < faceLayers.size(); ++i) {
    if (applies(content.fontFaceConditions[i])) {
      result->fontFaceLayers.push_back(faceLayers[i]);
    }
  }
  return result;
}

}  // namespace

bool Stylesheet::selectConditions(
    const std::function<bool(std::span<const ComponentValue> query)>& matches) {
  if (!conditional_) {
    return false;
  }
  const ConditionalStylesheetContent& content = *conditional_;
  std::vector<bool> active;
  active.reserve(content.conditions.size());
  const auto applies = [&active](ConditionId condition) {
    return condition == kUnconditional || active[condition];
  };
  for (const auto& condition : content.conditions) {
    active.push_back(applies(condition.parent) && matches(condition.query));
  }
  if (active == activeConditions_) {
    return false;
  }

  rules_.clear();
  activeRuleIndices_.clear();
  for (std::size_t i = 0; i < content.rules.size(); ++i) {
    if (applies(content.rules[i].condition)) {
      rules_.push_back(content.rules[i]);
      activeRuleIndices_.push_back(i);
    }
  }
  fontFaces_ = SelectIf(content.fontFaces,
                        [&](std::size_t i) { return applies(content.fontFaceConditions[i]); });
  imports_ = SelectIf(content.imports,
                      [&](std::size_t i) { return applies(content.imports[i].condition); });
  layers_ = SelectLayers(content, applies);
  activeConditions_ = std::move(active);
  return true;
}

void Stylesheet::editFontFaces(const std::function<void(FontFace&)>& edit) {
  for (FontFace& fontFace : fontFaces_) {
    edit(fontFace);
  }
  if (conditional_ && !conditional_->fontFaces.empty()) {
    auto edited = std::make_shared<ConditionalStylesheetContent>(*conditional_);
    for (FontFace& fontFace : edited->fontFaces) {
      edit(fontFace);
    }
    conditional_ = std::move(edited);
  }
}

}  // namespace donner::css
