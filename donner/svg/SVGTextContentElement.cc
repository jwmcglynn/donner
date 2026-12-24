#include "donner/svg/SVGTextContentElement.h"

#include "donner/base/ParseWarningSink.h"
#include "donner/base/Vector2.h"
#include "donner/svg/components/DirtyFlagsComponent.h"
#include "donner/svg/components/TreeMutation.h"
#include "donner/svg/components/layout/LayoutSystem.h"
#include "donner/svg/components/shape/ShapeSystem.h"
#include "donner/svg/components/style/SelectorContent.h"
#include "donner/svg/components/text/ComputedTextGeometryComponent.h"
#include "donner/svg/components/text/TextComponent.h"
#include "donner/svg/components/text/TextContentProjection.h"
#include "donner/svg/components/text/TextInvalidation.h"
#include "donner/svg/components/text/TextPathComponent.h"
#include "donner/svg/core/FontMetricsProvider.h"
#include "donner/svg/renderer/ExternalUseStyleRetention.h"
#include "donner/svg/text/TextEngine.h"

namespace donner::svg {

namespace {

TextEngine& getPreparedTextEngine(EntityHandle handle) {
  Registry& registry = *handle.registry();
  components::ExternalUseStyleRetention::RestoreStandaloneForRead(registry);
  if (registry.view<const components::TextPathComponent>().empty()) {
    components::LayoutSystem::preparePendingLayoutForPublicQuery(registry);
  } else {
    if (!registry.ctx().contains<FontMetricsProvider>()) {
      TextEngine::ensureDocumentFontsPrepared(registry);
    }
    components::ShapeSystem::preparePendingGeometryForPublicQuery(registry);
  }
  if (auto* state = registry.ctx().find<components::RenderTreeState>();
      state && !state->preRenderTextGeometryCurrent) {
    registry.clear<components::ComputedTextGeometryComponent>();
    state->preRenderTextGeometryCurrent = true;
  }
  auto* textEngine = registry.ctx().find<TextEngine>();
  if (!textEngine) {
    auto& fontManager = registry.ctx().contains<FontManager>()
                            ? registry.ctx().get<FontManager>()
                            : registry.ctx().emplace<FontManager>(registry);
    textEngine = &registry.ctx().emplace<TextEngine>(fontManager, registry);
    TextEngine::installFontMetricsProvider(registry, *textEngine);
  }

  ParseWarningSink warningSink;
  textEngine->prepareForElement(handle, warningSink);
  return *textEngine;
}

Unexpected<DomError> CharacterIndexError() {
  return Unexpected(DomError{DomErrorType::IndexSizeError, "Character index out of range"});
}

/// The text engine returns an empty result only for a character index that is out of range.
template <typename T>
Expected<T, DomError> ValueOrIndexSizeError(const std::optional<T>& result) {
  if (!result) {
    return CharacterIndexError();
  }
  return *result;
}

}  // namespace

SVGTextContentElement::SVGTextContentElement(EntityHandle handle) : SVGGraphicsElement(handle) {
  handle.emplace<components::TextComponent>();
}

void SVGTextContentElement::invalidateTextGeometry() {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  (void)components::InvalidateTextLayout(handle_);
}

std::vector<Path> SVGTextContentElement::computedGlyphPaths() const {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  return getPreparedTextEngine(handle_).computedGlyphPaths(handle_);
}

std::vector<TextGlyphOutline> SVGTextContentElement::computedGlyphOutlines() const {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  Registry& registry = *handle_.registry();
  const std::vector<TextEngine::GlyphOutline> raw =
      getPreparedTextEngine(handle_).computedGlyphOutlines(handle_);

  std::vector<TextGlyphOutline> result;
  result.reserve(raw.size());
  for (const TextEngine::GlyphOutline& glyph : raw) {
    // Wrap the glyph's painting source (text/tspan) as a public element so callers can resolve its
    // computed style. Fall back to this element when the source is unresolvable.
    SVGElement source =
        glyph.sourceEntity != entt::null
            ? SVGElement::CreateFromEntityHandle(EntityHandle(registry, glyph.sourceEntity))
            : SVGElement::CreateFromEntityHandle(handle_);
    result.push_back(TextGlyphOutline{glyph.path, source, glyph.run, glyph.startsTextChunk});
  }
  return result;
}

Box2d SVGTextContentElement::computedInkBounds() const {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  return getPreparedTextEngine(handle_).computedInkBounds(handle_);
}

Box2d SVGTextContentElement::computedObjectBoundingBox() const {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  return getPreparedTextEngine(handle_).computedObjectBoundingBox(handle_);
}

std::optional<Lengthd> SVGTextContentElement::textLength() const {
  const auto* component = handle_.try_get<components::TextComponent>();
  return component ? component->textLength : std::nullopt;
}

void SVGTextContentElement::setTextLength(std::optional<Lengthd> value) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  DocumentWriteAccess& access = mutation.access();
  handle_.get_or_emplace<components::TextComponent>(access).textLength = value;
  invalidateTextGeometry();
}

LengthAdjust SVGTextContentElement::lengthAdjust() const {
  const auto* component = handle_.try_get<components::TextComponent>();
  return component ? component->lengthAdjust : components::TextComponent().lengthAdjust;
}

void SVGTextContentElement::setLengthAdjust(LengthAdjust value) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  DocumentWriteAccess& access = mutation.access();
  handle_.get_or_emplace<components::TextComponent>(access).lengthAdjust = value;
  invalidateTextGeometry();
}

long SVGTextContentElement::getNumberOfChars() const {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  return getPreparedTextEngine(handle_).getNumberOfChars(handle_);
}

double SVGTextContentElement::getComputedTextLength() const {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  return getPreparedTextEngine(handle_).getComputedTextLength(handle_);
}

Expected<double, DomError> SVGTextContentElement::getSubStringLength(std::size_t charnum,
                                                                     std::size_t nchars) const {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  return ValueOrIndexSizeError(
      getPreparedTextEngine(handle_).getSubStringLength(handle_, charnum, nchars));
}

Expected<Vector2d, DomError> SVGTextContentElement::getStartPositionOfChar(
    std::size_t charnum) const {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  return ValueOrIndexSizeError(
      getPreparedTextEngine(handle_).getStartPositionOfChar(handle_, charnum));
}

Expected<Vector2d, DomError> SVGTextContentElement::getEndPositionOfChar(
    std::size_t charnum) const {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  return ValueOrIndexSizeError(
      getPreparedTextEngine(handle_).getEndPositionOfChar(handle_, charnum));
}

Expected<Box2d, DomError> SVGTextContentElement::getExtentOfChar(std::size_t charnum) const {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  return ValueOrIndexSizeError(getPreparedTextEngine(handle_).getExtentOfChar(handle_, charnum));
}

Expected<double, DomError> SVGTextContentElement::getRotationOfChar(std::size_t charnum) const {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  return ValueOrIndexSizeError(getPreparedTextEngine(handle_).getRotationOfChar(handle_, charnum));
}

long SVGTextContentElement::getCharNumAtPosition(const Vector2d& point) const {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  return getPreparedTextEngine(handle_).getCharNumAtPosition(handle_, point);
}

Expected<void, DomError> SVGTextContentElement::selectSubString(std::size_t charnum,
                                                                std::size_t nchars) {
  const auto count = static_cast<std::size_t>(getNumberOfChars());
  if (charnum >= count || nchars >= count - charnum) {
    return CharacterIndexError();
  }
  // TODO: implement selection highlighting
  return {};
}

void SVGTextContentElement::appendText(std::string_view text) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  DocumentWriteAccess& access = mutation.access();
  const EntityHandle selectorHandle = unsafeEntityHandle();
  const bool wasEmpty =
      components::IsSelectorEmpty(*selectorHandle.registry(), selectorHandle.entity(), nullptr);
  components::RecordAppendedSelectorText(selectorHandle, text);
  auto& textComponent = handle_.get_or_emplace<components::TextComponent>(access);

  if (textComponent.text.empty()) {
    textComponent.text = text;
  } else {
    textComponent.text = textComponent.text + text;
  }

  if (textComponent.textChunks.empty()) {
    components::PlaceTextBeforeChildren(selectorHandle);
  }
  textComponent.appendToLastChunk(text);

  invalidateTextGeometry();
  if (wasEmpty !=
      components::IsSelectorEmpty(*selectorHandle.registry(), selectorHandle.entity(), nullptr)) {
    components::TreeMutation::InvalidateTextContentStyles(selectorHandle);
  }
}

void SVGTextContentElement::advanceTextChunk() {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  DocumentWriteAccess& access = mutation.access();
  if (handle_.get_or_emplace<components::TextComponent>(access).textChunks.empty()) {
    components::PlaceTextBeforeChildren(unsafeEntityHandle());
  }
  invalidateTextGeometry();
}

void SVGTextContentElement::setTextContent(std::string_view text) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  DocumentWriteAccess& access = mutation.access();
  const EntityHandle selectorHandle = unsafeEntityHandle();
  const bool wasEmpty =
      components::IsSelectorEmpty(*selectorHandle.registry(), selectorHandle.entity(), nullptr);
  components::ResetSelectorTextContent(unsafeEntityHandle());
  auto& textComponent = handle_.get_or_emplace<components::TextComponent>(access);
  textComponent.text = text;
  textComponent.textChunks.clear();
  textComponent.textChunks.emplace_back(text);
  components::PlaceTextBeforeChildren(selectorHandle);
  invalidateTextGeometry();
  if (wasEmpty !=
      components::IsSelectorEmpty(*selectorHandle.registry(), selectorHandle.entity(), nullptr)) {
    components::TreeMutation::InvalidateTextContentStyles(selectorHandle);
  }
}

RcString SVGTextContentElement::textContent() const {
  const auto* component = handle_.try_get<components::TextComponent>();
  return component ? component->text : "";
}

}  // namespace donner::svg
