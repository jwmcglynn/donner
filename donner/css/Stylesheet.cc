#include "donner/css/Stylesheet.h"

#include <utility>

namespace donner::css {

namespace {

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
  for (const SelectorRule& rule : content.rules) {
    if (applies(rule.condition)) {
      rules_.push_back(rule);
    }
  }
  fontFaces_.clear();
  for (std::size_t i = 0; i < content.fontFaces.size(); ++i) {
    if (applies(content.fontFaceConditions[i])) {
      fontFaces_.push_back(content.fontFaces[i]);
    }
  }
  imports_.clear();
  for (const ImportRule& import : content.imports) {
    if (applies(import.condition)) {
      imports_.push_back(import);
    }
  }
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
