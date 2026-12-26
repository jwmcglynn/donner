#include "donner/svg/SVGTextContentElement.h"

#include <optional>
#include <utility>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/Vector2.h"
#include "donner/base/xml/XMLNode.h"
#include "donner/base/xml/internal/XMLDocumentRegistry.h"
#include "donner/svg/NumericSetterGuards.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/components/DirtyFlagsComponent.h"
#include "donner/svg/components/SVGDocumentContext.h"
#include "donner/svg/components/TreeMutation.h"
#include "donner/svg/components/layout/LayoutSystem.h"
#include "donner/svg/components/resources/ResourceManagerContext.h"
#include "donner/svg/components/shape/ShapeSystem.h"
#include "donner/svg/components/style/SelectorContent.h"
#include "donner/svg/components/style/StyleSystem.h"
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

bool CommitTextQueryBatch(
    SVGDocument& document, const ElementAnchor& handle,
    const components::ResourceManagerContext::PendingExternalFetches& pending,
    size_t attemptedCount,
    std::vector<std::pair<std::string, components::ResourceManagerContext::FetchedExternalResource>>
        fetched) {
  if (auto* currentManager = document.registry().ctx().find<components::ResourceManagerContext>()) {
    if (pending.attemptsReserved) {
      currentManager->releaseUnusedFetchAttempts(
          pending.cacheGeneration, pending.urls.size() - attemptedCount, attemptedCount);
    }
    if (handle.valid()) {
      currentManager->commitFetchedExternalResources(pending.cacheGeneration, pending.urls,
                                                     std::move(fetched), pending.attemptsReserved);
    }
  }
  return handle.valid();
}

DocumentWriteAccess acquireWriteAccessForTextQuery(const SVGTextContentElement& element,
                                                   const ElementAnchor& handle) {
  SVGDocument document = const_cast<SVGTextContentElement&>(element).ownerDocument();

  if (document.threadingMode() != ThreadingMode::ConcurrentDom ||
      document.handle()->currentThreadHasAccess()) {
    return document.writeAccess();
  }

  for (;;) {
    std::optional<DocumentWriteAccess> access(document.writeAccess());
    Registry& registry = document.registry();
    auto* resourceManager = registry.ctx().find<components::ResourceManagerContext>();
    if (resourceManager == nullptr) {
      return std::move(*access);
    }

    components::StyleSystem::synchronizeDocumentFontFaces(registry);
    ParseWarningSink disabledSink = ParseWarningSink::Disabled();
    if (resourceManager->loadResourcesForFontQuery(disabledSink,
                                                   TextEngine::fontSourceCheck(registry))) {
      return std::move(*access);
    }

    const auto pending = resourceManager->collectPendingExternalFetches(
        /*includeImages=*/false, /*includeStylesheetImports=*/false, /*includeFonts=*/true);
    if (pending.urls.empty()) {
      return std::move(*access);
    }

    access.reset();
    size_t attemptedCount = 0;
    auto fetched = components::ResourceManagerContext::fetchPendingExternalResources(
        pending, {}, &attemptedCount);
    access.emplace(document.writeAccess());
    if (!CommitTextQueryBatch(document, handle, pending, attemptedCount, std::move(fetched))) {
      return std::move(*access);
    }
  }
}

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
  [[maybe_unused]] DocumentWriteAccess access = acquireWriteAccessForTextQuery(*this, handle_);
  if (!handle_.valid()) {
    return {};
  }
  return getPreparedTextEngine(handle_).computedGlyphPaths(handle_);
}

std::vector<TextGlyphOutline> SVGTextContentElement::computedGlyphOutlines() const {
  [[maybe_unused]] DocumentWriteAccess access = acquireWriteAccessForTextQuery(*this, handle_);
  if (!handle_.valid()) {
    return {};
  }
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
  [[maybe_unused]] DocumentWriteAccess access = acquireWriteAccessForTextQuery(*this, handle_);
  if (!handle_.valid()) {
    return Box2d();
  }
  return getPreparedTextEngine(handle_).computedInkBounds(handle_);
}

Box2d SVGTextContentElement::computedObjectBoundingBox() const {
  [[maybe_unused]] DocumentWriteAccess access = acquireWriteAccessForTextQuery(*this, handle_);
  if (!handle_.valid()) {
    return Box2d();
  }
  return getPreparedTextEngine(handle_).computedObjectBoundingBox(handle_);
}

std::optional<Lengthd> SVGTextContentElement::textLength() const {
  const auto* component = handle_.try_get<components::TextComponent>();
  return component ? component->textLength : std::nullopt;
}

void SVGTextContentElement::setTextLength(std::optional<Lengthd> value) {
  if (value) {
    if (!details::IsFiniteLength(*value)) {
      return;
    }
    (void)setAttribute("textLength", value->toRcString());
  } else {
    removeAttribute("textLength");
  }
}

LengthAdjust SVGTextContentElement::lengthAdjust() const {
  const auto* component = handle_.try_get<components::TextComponent>();
  return component ? component->lengthAdjust : components::TextComponent().lengthAdjust;
}

void SVGTextContentElement::setLengthAdjust(LengthAdjust value) {
  (void)setAttribute("lengthAdjust",
                     value == LengthAdjust::SpacingAndGlyphs ? "spacingAndGlyphs" : "spacing");
}

long SVGTextContentElement::getNumberOfChars() const {
  [[maybe_unused]] DocumentWriteAccess access = acquireWriteAccessForTextQuery(*this, handle_);
  if (!handle_.valid()) {
    return 0;
  }
  return getPreparedTextEngine(handle_).getNumberOfChars(handle_);
}

double SVGTextContentElement::getComputedTextLength() const {
  [[maybe_unused]] DocumentWriteAccess access = acquireWriteAccessForTextQuery(*this, handle_);
  if (!handle_.valid()) {
    return 0.0;
  }
  return getPreparedTextEngine(handle_).getComputedTextLength(handle_);
}

Expected<double, DomError> SVGTextContentElement::getSubStringLength(std::size_t charnum,
                                                                     std::size_t nchars) const {
  [[maybe_unused]] DocumentWriteAccess access = acquireWriteAccessForTextQuery(*this, handle_);
  if (!handle_.valid()) {
    return CharacterIndexError();
  }
  return ValueOrIndexSizeError(
      getPreparedTextEngine(handle_).getSubStringLength(handle_, charnum, nchars));
}

Expected<Vector2d, DomError> SVGTextContentElement::getStartPositionOfChar(
    std::size_t charnum) const {
  [[maybe_unused]] DocumentWriteAccess access = acquireWriteAccessForTextQuery(*this, handle_);
  if (!handle_.valid()) {
    return CharacterIndexError();
  }
  return ValueOrIndexSizeError(
      getPreparedTextEngine(handle_).getStartPositionOfChar(handle_, charnum));
}

Expected<Vector2d, DomError> SVGTextContentElement::getEndPositionOfChar(
    std::size_t charnum) const {
  [[maybe_unused]] DocumentWriteAccess access = acquireWriteAccessForTextQuery(*this, handle_);
  if (!handle_.valid()) {
    return CharacterIndexError();
  }
  return ValueOrIndexSizeError(
      getPreparedTextEngine(handle_).getEndPositionOfChar(handle_, charnum));
}

Expected<Box2d, DomError> SVGTextContentElement::getExtentOfChar(std::size_t charnum) const {
  [[maybe_unused]] DocumentWriteAccess access = acquireWriteAccessForTextQuery(*this, handle_);
  if (!handle_.valid()) {
    return CharacterIndexError();
  }
  return ValueOrIndexSizeError(getPreparedTextEngine(handle_).getExtentOfChar(handle_, charnum));
}

Expected<double, DomError> SVGTextContentElement::getRotationOfChar(std::size_t charnum) const {
  [[maybe_unused]] DocumentWriteAccess access = acquireWriteAccessForTextQuery(*this, handle_);
  if (!handle_.valid()) {
    return CharacterIndexError();
  }
  return ValueOrIndexSizeError(getPreparedTextEngine(handle_).getRotationOfChar(handle_, charnum));
}

long SVGTextContentElement::getCharNumAtPosition(const Vector2d& point) const {
  [[maybe_unused]] DocumentWriteAccess access = acquireWriteAccessForTextQuery(*this, handle_);
  if (!handle_.valid()) {
    return -1;
  }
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
  if (!text.empty()) {
    xml::XMLDocument xmlDoc = xml::internal::EnsureXMLDocumentFromRegistry(
        selectorHandle.registry()->ctx().get<components::SVGDocumentContext>().sharedRegistry());
    xml::XMLNode data = xml::XMLNode::CreateDataNode(xmlDoc, text);
    components::TreeMutation::AppendChild(selectorHandle, data.entityHandle());
  }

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

}  // namespace donner::svg
