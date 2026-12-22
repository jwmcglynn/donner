#include "donner/svg/renderer/OpenTypeSvgGlyphRenderer.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <span>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "donner/base/MathUtils.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/base/RcString.h"
#include "donner/base/xml/XMLQualifiedName.h"
#include "donner/base/xml/components/AttributesComponent.h"
#include "donner/base/xml/components/TreeComponent.h"
#include "donner/svg/ElementType.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/components/AttachedIdLookup.h"
#include "donner/svg/components/DocumentResourceFamilyBudget.h"
#include "donner/svg/components/ElementTypeComponent.h"
#include "donner/svg/components/IdComponent.h"
#include "donner/svg/components/ParsedPayloadResourceBudget.h"
#include "donner/svg/components/RenderingBehaviorComponent.h"
#include "donner/svg/components/RenderingInstanceComponent.h"
#include "donner/svg/components/SVGDocumentContext.h"
#include "donner/svg/components/StylesheetComponent.h"
#include "donner/svg/components/TreeMutation.h"
#include "donner/svg/components/layout/SizedElementComponent.h"
#include "donner/svg/components/layout/TransformComponent.h"
#include "donner/svg/components/shadow/ShadowTreeComponent.h"
#include "donner/svg/components/style/StyleComponent.h"
#include "donner/svg/components/style/StyleSystem.h"
#include "donner/svg/core/UserAgentStylesheet.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/RendererDriver.h"
#include "donner/svg/renderer/RendererUtils.h"
#include "donner/svg/renderer/RenderingContext.h"
#include "donner/svg/resources/NullResourceLoader.h"
#include "donner/svg/text/OpenTypeSvgGlyph.h"

namespace donner::svg {
namespace {

std::uint64_t GlyphKey(FontHandle font, int glyphIndex) {
  return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(font.entity())) << 32u) |
         static_cast<std::uint32_t>(glyphIndex);
}

/// A parsed glyph document and the entity whose render range draws the isolated glyph.
struct LoadedGlyphDocument {
  SVGDocumentHandle document;
  std::shared_ptr<components::DocumentResourceFamilyBudget> budget;
  /// The document root entity; its render tree is restricted to the glyph and its ancestor chain.
  Entity glyphEntity = entt::null;
  std::uint16_t unitsPerEm = 0;
  std::uint32_t userAgentColor = 0;
};

struct CachedGlyphDocument {
  std::uint64_t key = 0;
  LoadedGlyphDocument loaded;
  std::uint64_t lastUse = 0;
};

/// What the renderer needs from a resolution beyond the part text geometry sees.
struct ResolvedGlyph {
  OpenTypeSvgGlyphResolution resolution;
  /// Ink bounds when the host also supplies a stroke, which `context-stroke` can then paint.
  std::optional<Box2d> strokedInkBounds;
};

struct OpenTypeSvgGlyphDocumentCache {
  std::unordered_map<std::uint64_t, ResolvedGlyph> resolutions;
  std::vector<CachedGlyphDocument> documents;
  std::uint64_t tick = 0;
};

// A glyph document never draws text, so resolving or drawing one cannot reach another. This
// guard keeps that true even if a later change lets text survive in a glyph document.
thread_local bool gInsideGlyphDocument = false;

class ScopedGlyphDocumentWork {
public:
  ScopedGlyphDocumentWork() : entered_(!gInsideGlyphDocument) { gInsideGlyphDocument = true; }
  ~ScopedGlyphDocumentWork() {
    if (entered_) {
      gInsideGlyphDocument = false;
    }
  }

  ScopedGlyphDocumentWork(const ScopedGlyphDocumentWork&) = delete;
  ScopedGlyphDocumentWork& operator=(const ScopedGlyphDocumentWork&) = delete;
  ScopedGlyphDocumentWork(ScopedGlyphDocumentWork&&) = delete;
  ScopedGlyphDocumentWork& operator=(ScopedGlyphDocumentWork&&) = delete;

  /// False when this thread was already working inside a glyph document.
  [[nodiscard]] bool entered() const { return entered_; }

private:
  bool entered_;
};

/// A host paint as the glyph document can use it: a solid color, with `currentColor` resolved
/// against the host's color so that the glyph's own `color` cannot change it, or no paint.
components::ResolvedPaintServer SupportedContextPaint(const components::ResolvedPaintServer& paint,
                                                      const css::RGBA& hostColor) {
  const auto solid = [&](const css::Color& color) {
    return components::ResolvedPaintServer(
        PaintServer::Solid(css::Color(color.resolve(hostColor, 1.0f))));
  };
  if (std::holds_alternative<PaintServer::None>(paint)) {
    return paint;
  }
  if (const auto* color = std::get_if<PaintServer::Solid>(&paint)) {
    return solid(color->color);
  }
  const auto& reference = std::get<components::PaintResolvedReference>(paint);
  return reference.fallback ? solid(*reference.fallback)
                            : components::ResolvedPaintServer(PaintServer::None());
}

OpenTypeSvgGlyphContextPaint SupportedGlyphContextPaint(const OpenTypeSvgGlyphContextPaint& paint) {
  return OpenTypeSvgGlyphContextPaint{
      .fill = SupportedContextPaint(paint.fill, paint.currentColor),
      .stroke = SupportedContextPaint(paint.stroke, paint.currentColor),
      .currentColor = paint.currentColor};
}

std::uint64_t ContextPaintIdentity(const components::ResolvedPaintServer& paint,
                                   const css::RGBA& currentColor) {
  const auto* solid = std::get_if<PaintServer::Solid>(&paint);
  if (solid == nullptr) {
    return 0;
  }
  const css::RGBA color = solid->color.resolve(currentColor, 1.0f);
  return (std::uint64_t{1} << 32) | (static_cast<std::uint64_t>(color.r) << 24) |
         (static_cast<std::uint64_t>(color.g) << 16) | (static_cast<std::uint64_t>(color.b) << 8) |
         color.a;
}

class ScopedGlyphContextPaint {
public:
  ScopedGlyphContextPaint(SVGDocument& document, const OpenTypeSvgGlyphContextPaint& paint)
      : registry_(document.registry()) {
    if (!registry_.ctx().contains<components::RenderingContext>()) {
      registry_.ctx().emplace<components::RenderingContext>(registry_);
    }
    registry_.ctx().get<components::RenderingContext>().setInitialContextPaint(paint.fill,
                                                                               paint.stroke);
  }

  ~ScopedGlyphContextPaint() {
    registry_.ctx().get<components::RenderingContext>().clearInitialContextPaint();
  }

  ScopedGlyphContextPaint(const ScopedGlyphContextPaint&) = delete;
  ScopedGlyphContextPaint& operator=(const ScopedGlyphContextPaint&) = delete;
  ScopedGlyphContextPaint(ScopedGlyphContextPaint&&) = delete;
  ScopedGlyphContextPaint& operator=(ScopedGlyphContextPaint&&) = delete;

private:
  Registry& registry_;
};

bool Cancelled(const std::function<bool()>& shouldCancel) {
  return shouldCancel && shouldCancel();
}

/// Elements the OpenType SVG profile forbids, and raster images, whose ink this renderer cannot
/// bound without decoding them. A document holding any of them is ineligible as a whole, which
/// leaves the glyph its bitmap or outline and never spends work removing them.
bool IsUnsupportedGlyphElement(const Registry& registry, Entity entity) {
  switch (registry.get<components::ElementTypeComponent>(entity).type()) {
    case ElementType::A:
    case ElementType::ForeignObject:
    case ElementType::Image:
    case ElementType::Switch:
    case ElementType::Text: return true;
    default: break;
  }
  const RcString& tag = registry.get<donner::components::TreeComponent>(entity).tagName().name;
  return tag == "font" || tag == "script" || tag == "view";
}

void EnqueueTreeNeighbors(const donner::components::TreeComponent* tree, bool includeChildren,
                          std::vector<Entity>& pending) {
  if (tree == nullptr) {
    return;
  }
  if (tree->nextSibling() != entt::null) {
    pending.push_back(tree->nextSibling());
  }
  if (includeChildren && tree->firstChild() != entt::null) {
    pending.push_back(tree->firstChild());
  }
}

bool HasUnsupportedGlyphElement(const Registry& registry) {
  const Entity rootEntity = registry.ctx().get<components::SVGDocumentContext>().rootEntity;
  if (rootEntity == entt::null || !registry.all_of<donner::components::TreeComponent>(rootEntity)) {
    return true;
  }
  std::vector<Entity> pending;
  if (const Entity firstChild =
          registry.get<donner::components::TreeComponent>(rootEntity).firstChild();
      firstChild != entt::null) {
    pending.push_back(firstChild);
  }
  std::size_t visited = 0;
  while (!pending.empty()) {
    const Entity entity = pending.back();
    pending.pop_back();
    const auto* tree = registry.try_get<donner::components::TreeComponent>(entity);
    if (!registry.all_of<components::ElementTypeComponent>(entity)) {
      EnqueueTreeNeighbors(tree, /*includeChildren=*/false, pending);
      continue;
    }
    if (++visited > OpenTypeSvgGlyphLimits::kMaximumElements ||
        IsUnsupportedGlyphElement(registry, entity)) {
      return true;
    }
    EnqueueTreeNeighbors(tree, /*includeChildren=*/true, pending);
  }
  return false;
}

parser::SVGParser::Options GlyphParserOptions() {
  parser::SVGParser::Options options;
  options.maximumInputSize = kMaximumOpenTypeSvgGlyphDocumentBytes;
  options.maximumParsedPayloadSize = OpenTypeSvgGlyphLimits::kMaximumParsedPayloadBytes;
  options.maximumContentProjectionChunks = 1024;
  options.maximumTreeNodes = OpenTypeSvgGlyphLimits::kMaximumElements;
  options.maximumTreeDepth = OpenTypeSvgGlyphLimits::kMaximumElementDepth;
  return options;
}

std::shared_ptr<components::DocumentResourceFamilyBudget> MakeGlyphDocumentBudget() {
  // Each glyph document answers to its own envelope, never the host family's: the outcome is then
  // a function of the font alone, and a hostile glyph cannot exhaust or latch the host's budget.
  components::DocumentResourceFamilyBudget::Limits limits;
  limits.maximumTotalRetainedBytes = OpenTypeSvgGlyphLimits::kMaximumRetainedBytes;
  limits.decodedImageBytes = 0;
  limits.textPathMeasurementWorkUnits = 0;
  return std::make_shared<components::DocumentResourceFamilyBudget>(limits);
}

std::uint32_t PackedColor(const css::RGBA& color) {
  return (static_cast<std::uint32_t>(color.r) << 24) | (static_cast<std::uint32_t>(color.g) << 16) |
         (static_cast<std::uint32_t>(color.b) << 8) | color.a;
}

void SetGlyphUserAgentColor(Registry& registry, const css::RGBA& currentColor) {
  registry.ctx().insert_or_assign<components::UserAgentRootColorContext>(
      components::UserAgentRootColorContext{.color = currentColor});
  components::StyleSystem::discardComputedStylesForFullRestyle(registry);
  if (auto* renderContext = registry.ctx().find<components::RenderingContext>()) {
    renderContext->invalidateRenderTree();
  }
}

bool IsDirectlyRenderedGlyphContainer(const Registry& registry, Entity entity) {
  const auto* type = registry.try_get<components::ElementTypeComponent>(entity);
  if (type == nullptr || type->type() == ElementType::Unknown) {
    return false;
  }
  const auto* behavior = registry.try_get<components::RenderingBehaviorComponent>(entity);
  return behavior == nullptr || behavior->behavior == components::RenderingBehavior::Default;
}

Entity AppendSynthesizedGlyphUse(Registry& registry, Entity parentEntity, int glyphIndex) {
  // Attach the synthesized `<use>` entity directly to the ECS tree without mutating XML source
  // text or charging the font document's parsed element count.
  const RcString reference = RcString::fromFormat("#glyph{}", glyphIndex);
  const Entity useEntity = registry.create();
  registry.emplace<donner::components::TreeComponent>(useEntity, xml::XMLQualifiedNameRef("use"));
  registry.emplace<components::ElementTypeComponent>(useEntity, ElementType::Use);
  registry.emplace<components::TransformComponent>(useEntity);
  registry.emplace<components::SizedElementComponent>(useEntity).applyTranslationForUseElement =
      true;
  auto& shadowTree = registry.emplace<components::ShadowTreeComponent>(useEntity);
  shadowTree.setMainHref(reference);
  // Keep `setsContextColors` false so `context-fill` and `context-stroke` still refer to the host
  // text element rather than inherited paint on an enclosing `<svg>` or `<g>`.
  registry.emplace<donner::components::AttributesComponent>(useEntity).setAttribute(
      registry, xml::XMLQualifiedName("href"), reference);
  components::TreeMutation::AppendChild(EntityHandle(registry, parentEntity),
                                        EntityHandle(registry, useEntity));
  return useEntity;
}

/// Walk ancestors from \p targetEntity to \p rootEntity, setting \p outHighestNonRendered to the
/// highest non-default container below \p rootEntity, or returning false if detached or too deep.
bool FindGlyphAncestorChain(const Registry& registry, Entity rootEntity, Entity targetEntity,
                            Entity& outHighestNonRendered) {
  outHighestNonRendered = entt::null;
  Entity cursor = targetEntity;
  for (std::size_t depth = 0; depth <= OpenTypeSvgGlyphLimits::kMaximumElementDepth + 1; ++depth) {
    const auto* tree = registry.try_get<donner::components::TreeComponent>(cursor);
    const Entity parent = tree != nullptr ? tree->parent() : Entity(entt::null);
    if (parent == entt::null) {
      return false;
    }
    if (parent == rootEntity) {
      return true;
    }
    if (!IsDirectlyRenderedGlyphContainer(registry, parent)) {
      outHighestNonRendered = parent;
    }
    cursor = parent;
  }
  return false;
}

bool IsSymbolElement(const Registry& registry, Entity entity) {
  const auto* targetType = registry.try_get<components::ElementTypeComponent>(entity);
  return targetType != nullptr && targetType->type() == ElementType::Symbol;
}

/// Select the isolated target entity that draws the glyph within the document root's ancestor
/// chain: the glyph element itself when every strict ancestor is a directly rendered container, or
/// a synthesized `<use>` attached under the lowest directly rendered ancestor when the glyph lives
/// inside `<defs>` or is a `<symbol>`.
std::optional<Entity> SelectGlyphIsolatedTarget(Registry& registry, int glyphIndex) {
  const Entity rootEntity = registry.ctx().get<components::SVGDocumentContext>().rootEntity;
  if (rootEntity == entt::null) {
    return std::nullopt;
  }
  const RcString targetId = RcString::fromFormat("glyph{}", glyphIndex);
  const auto* rootId = registry.try_get<components::IdComponent>(rootEntity);
  if (rootId != nullptr && rootId->id() == targetId) {
    return rootEntity;
  }
  const Entity targetEntity = components::FindAttachedEntityById(registry, targetId);
  Entity highestNonRenderedAncestor = entt::null;
  if (targetEntity == entt::null ||
      !FindGlyphAncestorChain(registry, rootEntity, targetEntity, highestNonRenderedAncestor)) {
    return std::nullopt;
  }
  const Entity useAnchor =
      highestNonRenderedAncestor != entt::null
          ? highestNonRenderedAncestor
          : (IsSymbolElement(registry, targetEntity) ? targetEntity : Entity(entt::null));
  if (useAnchor != entt::null) {
    const Entity useParent = registry.get<donner::components::TreeComponent>(useAnchor).parent();
    return AppendSynthesizedGlyphUse(registry, useParent, glyphIndex);
  }
  return targetEntity;
}

/// True when any bound refused part of the glyph document: its resource budget, its parsed
/// payload, or a stylesheet's rule or declaration caps. The parsers keep going past what they
/// refuse, so such a document is incomplete and is never drawn.
bool GlyphDocumentRefused(SVGDocument& document,
                          const components::DocumentResourceFamilyBudget& budget) {
  Registry& registry = document.registry();
  const auto* payload = registry.ctx().find<components::ParsedPayloadResourceBudget>();
  if (budget.securityStats().rejected || (payload && payload->securityStats().rejected)) {
    return true;
  }
  const auto sheets = registry.view<const components::StylesheetComponent>();
  return std::ranges::any_of(sheets, [&](Entity entity) {
    const auto& component = sheets.get<const components::StylesheetComponent>(entity);
    return component.stylesheet.securityStats().rejected ||
           std::ranges::any_of(component.importedStylesheets, [](const css::Stylesheet& sheet) {
             return sheet.securityStats().rejected;
           });
  });
}

std::optional<LoadedGlyphDocument> ParseGlyphDocument(const OpenTypeSvgGlyphDocument& decoded) {
  if (decoded.bytes.empty() || decoded.bytes.size() > kMaximumOpenTypeSvgGlyphDocumentBytes) {
    return std::nullopt;
  }
  LoadedGlyphDocument loaded;
  loaded.budget = MakeGlyphDocumentBudget();
  loaded.unitsPerEm = decoded.unitsPerEm;
  SVGDocument::Settings settings;
  settings.resourceLoader = std::make_unique<NullResourceLoader>();
  settings.processingMode = ProcessingMode::SecureStatic;
  settings.resourceFamilyBudget = loaded.budget;
  settings.userAgentStylesheet = kOpenTypeSvgGlyphUserAgentStylesheet;
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  const std::string_view source(reinterpret_cast<const char*>(decoded.bytes.data()),
                                decoded.bytes.size());
  auto parsed =
      parser::SVGParser::ParseSVG(source, warnings, GlyphParserOptions(), std::move(settings));
  if (parsed.hasError()) {
    return std::nullopt;
  }
  SVGDocument document = std::move(parsed.result());
  Registry& registry = document.registry();
  if (GlyphDocumentRefused(document, *loaded.budget) || HasUnsupportedGlyphElement(registry)) {
    return std::nullopt;
  }
  const std::optional<Entity> isolatedTarget =
      SelectGlyphIsolatedTarget(registry, decoded.glyphIndex);
  if (!isolatedTarget) {
    return std::nullopt;
  }
  const Entity rootEntity = registry.ctx().get<components::SVGDocumentContext>().rootEntity;
  loaded.glyphEntity = rootEntity;
  if (*isolatedTarget != rootEntity) {
    if (!registry.ctx().contains<components::RenderingContext>()) {
      registry.ctx().emplace<components::RenderingContext>(registry);
    }
    registry.ctx().get<components::RenderingContext>().setIsolatedTarget(*isolatedTarget);
  }
  const css::RGBA black = css::RGBA::RGB(0, 0, 0);
  registry.ctx().insert_or_assign<components::UserAgentRootColorContext>(
      components::UserAgentRootColorContext{.color = black});
  loaded.userAgentColor = PackedColor(black);
  std::ignore =
      registry.get_or_emplace<components::StyleComponent>(rootEntity)
          .trySetPresentationAttribute(EntityHandle(registry, rootEntity), "overflow", "visible");
  document.setCanvasSize(decoded.unitsPerEm, decoded.unitsPerEm);
  auto& sized = registry.get_or_emplace<components::SizedElementComponent>(rootEntity);
  const css::Specificity uaRootSpecificity =
      css::Specificity::FromABC(0, 1, 0).toUserAgentSpecificity();
  if (!sized.properties.width.get()) {
    sized.properties.width.set(Lengthd(decoded.unitsPerEm), uaRootSpecificity);
  }
  if (!sized.properties.height.get()) {
    sized.properties.height.set(Lengthd(decoded.unitsPerEm), uaRootSpecificity);
  }
  loaded.document = document.handle();
  return loaded;
}

struct DecodedGlyphDocument {
  std::optional<LoadedGlyphDocument> loaded;
  /// Encoded bytes read plus decoded bytes produced, bounded even when decoding fails.
  std::size_t workBytes = 0;
};

/// Decode and parse the document \p metrics locates; the decode revalidates it against the font.
DecodedGlyphDocument DecodeAndParseGlyphDocument(const FontManager& fontManager,
                                                 const OpenTypeSvgGlyphMetrics& metrics) {
  if (metrics.encodedLength > kMaximumOpenTypeSvgGlyphDocumentBytes) {
    return {.loaded = std::nullopt, .workBytes = 0};
  }
  const std::optional<OpenTypeSvgGlyphDocument> decoded =
      DecodeOpenTypeSvgGlyph(fontManager, metrics, kMaximumOpenTypeSvgGlyphDocumentBytes);
  if (!decoded) {
    return {.loaded = std::nullopt,
            .workBytes = metrics.encodedLength + kMaximumOpenTypeSvgGlyphDocumentBytes};
  }
  return {.loaded = ParseGlyphDocument(*decoded),
          .workBytes = metrics.encodedLength + decoded->bytes.size()};
}

OpenTypeSvgGlyphDocumentCache& GlyphDocumentCache(Registry& registry) {
  OpenTypeSvgGlyphDocumentCache* cache = registry.ctx().find<OpenTypeSvgGlyphDocumentCache>();
  return cache != nullptr ? *cache : registry.ctx().emplace<OpenTypeSvgGlyphDocumentCache>();
}

CachedGlyphDocument* FindCachedGlyphDocument(OpenTypeSvgGlyphDocumentCache& cache,
                                             std::uint64_t key) {
  const auto found = std::ranges::find(cache.documents, key, &CachedGlyphDocument::key);
  if (found == cache.documents.end()) {
    return nullptr;
  }
  found->lastUse = ++cache.tick;
  return &*found;
}

std::size_t RetainedBytes(const CachedGlyphDocument& entry) {
  return entry.loaded.budget->securityStats().totalRetainedBytes;
}

/// Drop least recently used documents until the cache is within its count and byte bounds,
/// keeping the most recently used one.
void TrimGlyphDocumentCache(OpenTypeSvgGlyphDocumentCache& cache) {
  const auto overBounds = [&] {
    if (cache.documents.size() > OpenTypeSvgGlyphLimits::kMaximumCachedDocuments) {
      return true;
    }
    std::size_t retained = 0;
    for (const CachedGlyphDocument& entry : cache.documents) {
      retained += RetainedBytes(entry);
    }
    return retained > OpenTypeSvgGlyphLimits::kMaximumCachedRetainedBytes;
  };
  while (cache.documents.size() > 1 && overBounds()) {
    cache.documents.erase(
        std::ranges::min_element(cache.documents, {}, &CachedGlyphDocument::lastUse));
  }
}

CachedGlyphDocument& StoreCachedGlyphDocument(OpenTypeSvgGlyphDocumentCache& cache,
                                              std::uint64_t key, LoadedGlyphDocument loaded) {
  cache.documents.push_back(CachedGlyphDocument{key, std::move(loaded), ++cache.tick});
  TrimGlyphDocumentCache(cache);
  return *FindCachedGlyphDocument(cache, key);
}

bool FiniteBounds(const Box2d& bounds) {
  return std::isfinite(bounds.topLeft.x) && std::isfinite(bounds.topLeft.y) &&
         std::isfinite(bounds.bottomRight.x) && std::isfinite(bounds.bottomRight.y);
}

/// The prepared render range of the glyph entity, or no value when it draws nothing.
std::optional<std::pair<Entity, Entity>> GlyphRenderRange(Registry& registry, Entity glyphEntity) {
  const auto* instance = registry.try_get<components::RenderingInstanceComponent>(glyphEntity);
  if (instance == nullptr) {
    return std::nullopt;
  }
  return std::pair(glyphEntity, instance->subtreeLastEntity == entt::null
                                    ? glyphEntity
                                    : instance->subtreeLastEntity);
}

struct MeasuredGlyphInk {
  std::optional<Box2d> bounds;
  bool unknown = false;
};

/// Bound the glyph's ink in design units for a host that fills, and strokes when \p hostStrokes.
MeasuredGlyphInk MeasureGlyphInk(const LoadedGlyphDocument& loaded, bool hostStrokes) {
  SVGDocument document = SVGDocument::CreateFromHandle(loaded.document);
  const css::Color black(css::RGBA::RGB(0, 0, 0));
  const ScopedGlyphContextPaint contextScope(
      document,
      OpenTypeSvgGlyphContextPaint{
          .fill = PaintServer::Solid(black),
          .stroke = hostStrokes ? components::ResolvedPaintServer(PaintServer::Solid(black))
                                : components::ResolvedPaintServer(PaintServer::None()),
          .currentColor = css::RGBA::RGB(0, 0, 0)});
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  RendererUtils::prepareDocumentForRendering(document, /*verbose=*/false, warnings);
  if (GlyphDocumentRefused(document, *loaded.budget)) {
    return {.bounds = std::nullopt, .unknown = true};
  }
  Registry& registry = document.registry();
  const auto range = GlyphRenderRange(registry, loaded.glyphEntity);
  if (!range) {
    return {};
  }
  MeasuredGlyphInk measured;
  measured.bounds = RendererDriver::ComputeScaleInvariantRangeBounds(
      registry, range->first, range->second, measured.unknown);
  if (measured.bounds && !FiniteBounds(*measured.bounds)) {
    return {.bounds = std::nullopt, .unknown = true};
  }
  return measured;
}

/// Resolve without consulting the remembered resolutions. On success the parsed document is
/// returned too, so a first draw need not parse it again.
ResolvedGlyph ResolveGlyphDocument(const FontManager& fontManager, FontHandle font, int glyphIndex,
                                   const OpenTypeSvgGlyphMetrics* known,
                                   std::optional<LoadedGlyphDocument>& outLoaded) {
  ResolvedGlyph resolved;
  const ScopedGlyphDocumentWork work;
  if (!work.entered()) {
    return resolved;
  }
  const std::optional<OpenTypeSvgGlyphMetrics> metrics =
      known != nullptr ? std::optional(*known)
                       : QueryOpenTypeSvgGlyph(fontManager, font, glyphIndex);
  if (!metrics) {
    return resolved;
  }
  DecodedGlyphDocument decoded = DecodeAndParseGlyphDocument(fontManager, *metrics);
  resolved.resolution.workBytes = decoded.workBytes;
  if (!decoded.loaded) {
    return resolved;
  }
  const MeasuredGlyphInk filled = MeasureGlyphInk(*decoded.loaded, /*hostStrokes=*/false);
  if (filled.unknown) {
    return resolved;
  }
  const MeasuredGlyphInk stroked = MeasureGlyphInk(*decoded.loaded, /*hostStrokes=*/true);
  if (stroked.unknown) {
    return resolved;
  }
  resolved.resolution.eligible = true;
  resolved.resolution.unitsPerEm = decoded.loaded->unitsPerEm;
  resolved.resolution.inkBounds = filled.bounds;
  resolved.strokedInkBounds = stroked.bounds;
  outLoaded = std::move(decoded.loaded);
  return resolved;
}

/// The remembered resolution of a glyph, resolving it first if needed. \p known, when given, is
/// the glyph's located document and saves locating it again.
const ResolvedGlyph& ResolvedGlyphFor(Registry& hostRegistry, const FontManager& fontManager,
                                      FontHandle font, int glyphIndex,
                                      const OpenTypeSvgGlyphMetrics* known = nullptr) {
  OpenTypeSvgGlyphDocumentCache& cache = GlyphDocumentCache(hostRegistry);
  const std::uint64_t key = GlyphKey(font, glyphIndex);
  if (const auto found = cache.resolutions.find(key); found != cache.resolutions.end()) {
    return found->second;
  }
  if (gInsideGlyphDocument) {
    // Refused for this nested call only, so the glyph still resolves from ordinary text.
    static const ResolvedGlyph kRefused;
    return kRefused;
  }
  std::optional<LoadedGlyphDocument> loaded;
  ResolvedGlyph resolved = ResolveGlyphDocument(fontManager, font, glyphIndex, known, loaded);
  if (cache.resolutions.size() >= OpenTypeSvgGlyphLimits::kMaximumCachedResolutions) {
    cache.resolutions.clear();
  }
  if (loaded && FindCachedGlyphDocument(cache, key) == nullptr) {
    StoreCachedGlyphDocument(cache, key, std::move(*loaded));
  }
  return cache.resolutions.insert_or_assign(key, std::move(resolved)).first->second;
}

/// Return the parsed document of an eligible glyph, parsing it again when it was evicted.
CachedGlyphDocument* GlyphDocumentForDraw(Registry& hostRegistry, const FontManager& fontManager,
                                          FontHandle font, int glyphIndex,
                                          RendererTextMaterializationBudget& textBudget) {
  OpenTypeSvgGlyphDocumentCache& cache = GlyphDocumentCache(hostRegistry);
  const std::uint64_t key = GlyphKey(font, glyphIndex);
  if (CachedGlyphDocument* found = FindCachedGlyphDocument(cache, key)) {
    return textBudget.reserve({.uniqueOutlines = 1}) ? found : nullptr;
  }
  const std::optional<OpenTypeSvgGlyphMetrics> metrics =
      QueryOpenTypeSvgGlyph(fontManager, font, glyphIndex);
  if (!metrics || !textBudget.reserve({.uniqueOutlines = 1,
                                       .bytes = kMaximumOpenTypeSvgGlyphDocumentBytes,
                                       .decodeWork = metrics->encodedLength})) {
    return nullptr;
  }
  DecodedGlyphDocument decoded = DecodeAndParseGlyphDocument(fontManager, *metrics);
  if (!decoded.loaded) {
    return nullptr;
  }
  return &StoreCachedGlyphDocument(cache, key, std::move(*decoded.loaded));
}

struct GlyphRasterPlan {
  Vector2i dimensions = Vector2i::Zero();
  Transform2d surfaceFromGlyph;
  Box2d targetRect;
  std::uint64_t bytes = 0;
};

bool ValidRasterScales(double localPerDesign, double devicePerDesignX, double devicePerDesignY) {
  return std::isfinite(localPerDesign) && localPerDesign > 0.0 && std::isfinite(devicePerDesignX) &&
         std::isfinite(devicePerDesignY) && devicePerDesignX > 0.0 && devicePerDesignY > 0.0;
}

std::optional<Vector2i> CheckedRasterDimensions(double minimumWidth, double minimumHeight,
                                                double devicePerDesignX, double devicePerDesignY) {
  const double pixelWidth = std::ceil(minimumWidth * devicePerDesignX);
  const double pixelHeight = std::ceil(minimumHeight * devicePerDesignY);
  if (!std::isfinite(pixelWidth) || !std::isfinite(pixelHeight) || pixelWidth <= 0.0 ||
      pixelHeight <= 0.0 || pixelWidth > OpenTypeSvgGlyphLimits::kMaximumRasterDimension ||
      pixelHeight > OpenTypeSvgGlyphLimits::kMaximumRasterDimension) {
    return std::nullopt;
  }
  return Vector2i(static_cast<int>(pixelWidth), static_cast<int>(pixelHeight));
}

std::optional<GlyphRasterPlan> PlanGlyphRaster(const Box2d& designBounds, std::uint16_t unitsPerEm,
                                               double pixelEmSize,
                                               const Transform2d& deviceFromGlyph) {
  const double localPerDesign = pixelEmSize / unitsPerEm;
  const double devicePerLocalX = deviceFromGlyph.transformVector(Vector2d(1.0, 0.0)).length();
  const double devicePerLocalY = deviceFromGlyph.transformVector(Vector2d(0.0, 1.0)).length();
  const double devicePerDesignX = localPerDesign * devicePerLocalX;
  const double devicePerDesignY = localPerDesign * devicePerLocalY;
  if (!ValidRasterScales(localPerDesign, devicePerDesignX, devicePerDesignY)) {
    return std::nullopt;
  }

  Vector2d captureTopLeft(designBounds.topLeft.x - 1.0 / devicePerDesignX,
                          designBounds.topLeft.y - 1.0 / devicePerDesignY);
  const Transform2d deviceFromDesign = Transform2d::Scale(localPerDesign) * deviceFromGlyph;
  if (deviceFromDesign.data[1] == 0.0 && deviceFromDesign.data[2] == 0.0) {
    const Vector2d deviceTopLeft = deviceFromDesign.transformPosition(captureTopLeft);
    captureTopLeft = deviceFromDesign.inverse().transformPosition(
        Vector2d(std::floor(deviceTopLeft.x), std::floor(deviceTopLeft.y)));
  }
  const double minimumWidth =
      designBounds.bottomRight.x + 1.0 / devicePerDesignX - captureTopLeft.x;
  const double minimumHeight =
      designBounds.bottomRight.y + 1.0 / devicePerDesignY - captureTopLeft.y;
  const std::optional<Vector2i> dimensions =
      CheckedRasterDimensions(minimumWidth, minimumHeight, devicePerDesignX, devicePerDesignY);
  if (!dimensions) {
    return std::nullopt;
  }
  const Vector2d captureBottomRight(captureTopLeft.x + dimensions->x / devicePerDesignX,
                                    captureTopLeft.y + dimensions->y / devicePerDesignY);
  const std::uint64_t bytes = static_cast<std::uint64_t>(dimensions->x) * dimensions->y * 4u;
  return GlyphRasterPlan{
      .dimensions = *dimensions,
      .surfaceFromGlyph = Transform2d::Translate(-captureTopLeft) *
                          Transform2d::Scale(devicePerDesignX, devicePerDesignY),
      .targetRect = Box2d(captureTopLeft * localPerDesign, captureBottomRight * localPerDesign),
      .bytes = bytes,
  };
}

// Take the offscreen result in the form the host renderer composites: a premultiplied texture for
// a renderer that composites textures, otherwise a bitmap.
std::optional<RendererImage> TakeGlyphImage(const RendererInterface& renderer,
                                            RendererInterface& offscreen,
                                            const GlyphRasterPlan& plan) {
  if (renderer.supportsTextureSnapshotCompositing()) {
    std::shared_ptr<const RendererTextureSnapshot> texture = offscreen.takeTextureSnapshot();
    if (!texture || texture->alphaType() != AlphaType::Premultiplied ||
        texture->dimensions() != plan.dimensions) {
      return std::nullopt;
    }
    return RendererImage(std::move(texture));
  }
  RendererBitmap bitmap = offscreen.takeSnapshot();
  if (bitmap.empty() || bitmap.dimensions != plan.dimensions) {
    return std::nullopt;
  }
  return RendererImage(std::move(bitmap));
}

std::optional<RendererImage> RenderGlyphImage(RendererInterface& renderer,
                                              const LoadedGlyphDocument& loaded,
                                              const GlyphRasterPlan& plan,
                                              const std::function<bool()>& shouldCancel) {
  SVGDocument document = SVGDocument::CreateFromHandle(loaded.document);
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  if (!RendererUtils::prepareDocumentForRenderingInterruptibly(document, /*verbose=*/false,
                                                               warnings, shouldCancel) ||
      GlyphDocumentRefused(document, *loaded.budget)) {
    return std::nullopt;
  }
  Registry& registry = document.registry();
  const auto range = GlyphRenderRange(registry, loaded.glyphEntity);
  std::unique_ptr<RendererInterface> offscreen = renderer.createOffscreenInstance();
  if (!range || !offscreen) {
    return std::nullopt;
  }
  const RenderViewport viewport{.size = Vector2d(plan.dimensions.x, plan.dimensions.y),
                                .devicePixelRatio = 1.0};
  RendererDriver driver(*offscreen);
  // A glyph has no canvas, so a `background-color` on a glyph root paints nothing.
  driver.setDrawsWithoutCanvas(true);
  if (!driver.drawEntityRangeInterruptibly(registry, range->first, range->second, viewport,
                                           plan.surfaceFromGlyph, shouldCancel) ||
      Cancelled(shouldCancel)) {
    return std::nullopt;
  }
  return TakeGlyphImage(renderer, *offscreen, plan);
}

}  // namespace

OpenTypeSvgGlyphResolution ResolveOpenTypeSvgGlyphDocument(Registry& hostRegistry,
                                                           const FontManager& fontManager,
                                                           FontHandle font, int glyphIndex) {
  if (!font || glyphIndex < 0) {
    return {};
  }
  return ResolvedGlyphFor(hostRegistry, fontManager, font, glyphIndex).resolution;
}

OpenTypeSvgGlyphCacheUsage OpenTypeSvgGlyphCacheUsageForTesting(Registry& hostRegistry) {
  const OpenTypeSvgGlyphDocumentCache& cache = GlyphDocumentCache(hostRegistry);
  OpenTypeSvgGlyphCacheUsage usage{.documents = cache.documents.size(),
                                   .resolutions = cache.resolutions.size()};
  for (const CachedGlyphDocument& entry : cache.documents) {
    usage.retainedBytes += RetainedBytes(entry);
  }
  return usage;
}

void RunInsideOpenTypeSvgGlyphDocumentForTesting(const std::function<void()>& work) {
  const ScopedGlyphDocumentWork scope;
  work();
}

namespace {

OpenTypeSvgGlyphResolution ResolveLocatedGlyphDocument(Registry& hostRegistry,
                                                       const FontManager& fontManager,
                                                       const OpenTypeSvgGlyphMetrics& metrics) {
  return ResolvedGlyphFor(hostRegistry, fontManager, metrics.font, metrics.glyphIndex, &metrics)
      .resolution;
}

// Linking a renderer is what makes SVG glyphs drawable, so that is what makes them eligible.
struct OpenTypeSvgGlyphResolverRegistrar {
  OpenTypeSvgGlyphResolverRegistrar() {
    SetDefaultOpenTypeSvgGlyphResolver(&ResolveLocatedGlyphDocument);
  }
};

const OpenTypeSvgGlyphResolverRegistrar kOpenTypeSvgGlyphResolverRegistrar;

}  // namespace

namespace {

// Load the glyph's document for drawing, apply the context paint and draw it under \p plan. Nested
// glyph work is refused.
std::optional<RendererImage> RenderGlyphDocument(
    RendererInterface& renderer, Registry& hostRegistry, const FontManager& fontManager,
    FontHandle font, int glyphIndex, const OpenTypeSvgGlyphContextPaint& supportedContext,
    const GlyphRasterPlan& plan, RendererTextMaterializationBudget& textBudget,
    const std::function<bool()>& shouldCancel) {
  const ScopedGlyphDocumentWork work;
  if (!work.entered()) {
    return std::nullopt;
  }
  CachedGlyphDocument* entry =
      GlyphDocumentForDraw(hostRegistry, fontManager, font, glyphIndex, textBudget);
  if (entry == nullptr) {
    return std::nullopt;
  }
  SVGDocument document = SVGDocument::CreateFromHandle(entry->loaded.document);
  const std::uint32_t userAgentColor = PackedColor(supportedContext.currentColor);
  if (entry->loaded.userAgentColor != userAgentColor) {
    SetGlyphUserAgentColor(document.registry(), supportedContext.currentColor);
    entry->loaded.userAgentColor = userAgentColor;
  }
  const ScopedGlyphContextPaint contextScope(document, supportedContext);
  return RenderGlyphImage(renderer, entry->loaded, plan, shouldCancel);
}

bool DrawableGlyphRequest(FontHandle font, int glyphIndex, double pixelEmSize,
                          const std::function<bool()>& shouldCancel) {
  return font && glyphIndex >= 0 && std::isfinite(pixelEmSize) && pixelEmSize > 0.0 &&
         !Cancelled(shouldCancel);
}

}  // namespace

std::optional<PreparedOpenTypeSvgGlyph> PrepareOpenTypeSvgGlyph(
    RendererInterface& renderer, Registry& hostRegistry, const FontManager& fontManager,
    FontHandle font, int glyphIndex, double pixelEmSize, const Transform2d& deviceFromGlyph,
    const OpenTypeSvgGlyphContextPaint& contextPaint, RendererTextMaterializationBudget& textBudget,
    const std::function<bool()>& shouldCancel) {
  if (!DrawableGlyphRequest(font, glyphIndex, pixelEmSize, shouldCancel)) {
    return std::nullopt;
  }
  // Copied: loading the document below can replace the remembered resolutions.
  const ResolvedGlyph resolved = ResolvedGlyphFor(hostRegistry, fontManager, font, glyphIndex);
  if (!resolved.resolution.eligible) {
    return std::nullopt;
  }
  const OpenTypeSvgGlyphContextPaint supportedContext = SupportedGlyphContextPaint(contextPaint);
  const std::optional<Box2d>& inkBounds = components::HasPaint(supportedContext.stroke)
                                              ? resolved.strokedInkBounds
                                              : resolved.resolution.inkBounds;
  if (!inkBounds) {
    return PreparedOpenTypeSvgGlyph{
        .image = RendererImage(), .targetRect = Box2d(), .hasInk = false};
  }
  const std::optional<GlyphRasterPlan> plan =
      PlanGlyphRaster(*inkBounds, resolved.resolution.unitsPerEm, pixelEmSize, deviceFromGlyph);
  if (!plan || !textBudget.reserve({.bytes = plan->bytes})) {
    return std::nullopt;
  }
  std::optional<RendererImage> image =
      RenderGlyphDocument(renderer, hostRegistry, fontManager, font, glyphIndex, supportedContext,
                          *plan, textBudget, shouldCancel);
  if (!image) {
    return std::nullopt;
  }
  return PreparedOpenTypeSvgGlyph{
      .image = std::move(*image), .targetRect = plan->targetRect, .hasInk = true};
}

bool DrawPreparedOpenTypeSvgGlyph(RendererInterface& renderer,
                                  const PreparedOpenTypeSvgGlyph& glyph,
                                  const Transform2d& localFromGlyph, double opacity) {
  if (!glyph.hasInk) {
    return true;
  }
  if (glyph.image.empty() || !std::isfinite(opacity) || opacity <= 0.0) {
    return false;
  }
  renderer.pushTransform(localFromGlyph);
  bool drawn = false;
  if (const std::shared_ptr<const RendererTextureSnapshot>& texture =
          glyph.image.textureSnapshot()) {
    drawn = renderer.drawTextureSnapshot(*texture, glyph.targetRect, std::min(opacity, 1.0),
                                         /*pixelated=*/true);
  } else if (!renderer.supportsTextureSnapshotCompositing()) {
    const RendererBitmap& bitmap = glyph.image.bitmap();
    if (!bitmap.empty()) {
      renderer.drawBitmap(bitmap, ImageParams{.targetRect = glyph.targetRect,
                                              .imageRendering = ImageRendering::CrispEdges,
                                              .opacity = std::min(opacity, 1.0)});
      drawn = true;
    }
  }
  renderer.popTransform();
  return drawn;
}

OpenTypeSvgGlyphContextPaint TextRunSvgGlyphContextPaint(
    const OpenTypeSvgGlyphContextPaint& element, const components::ComputedTextComponent& text,
    std::size_t runIndex) {
  if (runIndex >= text.spans.size() || !text.spans[runIndex].hasComputedPaint) {
    return element;
  }
  const auto& span = text.spans[runIndex];
  return {
      .fill = span.resolvedFill, .stroke = span.resolvedStroke, .currentColor = span.currentColor};
}

Transform2d OpenTypeSvgGlyphPlacementTransform(const TextGlyph& glyph) {
  return Transform2d::Scale(glyph.stretchScaleX, glyph.stretchScaleY) *
         Transform2d::Rotate(glyph.rotateDegrees * MathConstants<double>::kPi / 180.0) *
         Transform2d::Translate(glyph.xPosition, glyph.yPosition);
}

bool ValidRunCacheKey(double pixelEmSize, double deviceScaleX, double deviceScaleY,
                      const Transform2d& deviceFromGlyph) {
  return std::isfinite(pixelEmSize) && pixelEmSize > 0.0 && std::isfinite(deviceScaleX) &&
         std::isfinite(deviceScaleY) && deviceScaleX > 0.0 && deviceScaleY > 0.0 &&
         std::isfinite(deviceFromGlyph.data[4]) && std::isfinite(deviceFromGlyph.data[5]);
}

std::shared_ptr<const PreparedOpenTypeSvgGlyph> OpenTypeSvgGlyphTextCache::prepare(
    RendererInterface& renderer, Registry& hostRegistry, const FontManager& fontManager,
    FontHandle font, int glyphIndex, double pixelEmSize, const Transform2d& deviceFromGlyph,
    const OpenTypeSvgGlyphContextPaint& contextPaint, RendererTextMaterializationBudget& textBudget,
    const std::function<bool()>& shouldCancel) {
  if (Cancelled(shouldCancel) ||
      (sharedSelector_ ? *sharedSelector_ : ownSelector_)
              .select(hostRegistry, fontManager, font, glyphIndex) == nullptr) {
    return nullptr;
  }
  const std::uint32_t fontId = static_cast<std::uint32_t>(font.entity());
  const double deviceScaleX = deviceFromGlyph.transformVector(Vector2d(1.0, 0.0)).length();
  const double deviceScaleY = deviceFromGlyph.transformVector(Vector2d(0.0, 1.0)).length();
  if (!ValidRunCacheKey(pixelEmSize, deviceScaleX, deviceScaleY, deviceFromGlyph)) {
    return nullptr;
  }
  const OpenTypeSvgGlyphContextPaint supportedContext = SupportedGlyphContextPaint(contextPaint);
  const double phaseX = deviceFromGlyph.data[4] - std::floor(deviceFromGlyph.data[4]);
  const double phaseY = deviceFromGlyph.data[5] - std::floor(deviceFromGlyph.data[5]);
  const css::RGBA currentColor = contextPaint.currentColor;
  const std::uint32_t color = (static_cast<std::uint32_t>(currentColor.r) << 24) |
                              (static_cast<std::uint32_t>(currentColor.g) << 16) |
                              (static_cast<std::uint32_t>(currentColor.b) << 8) | currentColor.a;
  const Key key(fontId, glyphIndex, pixelEmSize, deviceScaleX, deviceScaleY, phaseX, phaseY, color,
                ContextPaintIdentity(supportedContext.fill, currentColor),
                ContextPaintIdentity(supportedContext.stroke, currentColor));
  const auto found = entries_.find(key);
  if (found != entries_.end()) {
    return found->second;
  }
  std::optional<PreparedOpenTypeSvgGlyph> prepared =
      PrepareOpenTypeSvgGlyph(renderer, hostRegistry, fontManager, font, glyphIndex, pixelEmSize,
                              deviceFromGlyph, supportedContext, textBudget, shouldCancel);
  if (Cancelled(shouldCancel)) {
    return nullptr;
  }
  std::shared_ptr<const PreparedOpenTypeSvgGlyph> retained;
  if (prepared) {
    retained = std::make_shared<const PreparedOpenTypeSvgGlyph>(std::move(*prepared));
  }
  entries_.emplace(key, retained);
  return retained;
}

}  // namespace donner::svg
