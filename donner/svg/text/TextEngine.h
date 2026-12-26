#pragma once
/// @file

#include <algorithm>
#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "donner/base/Mutex.h"
#include "donner/base/ParseDiagnostic.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/css/FontFace.h"
#include "donner/svg/components/text/ComputedTextComponent.h"
#include "donner/svg/components/text/ComputedTextGeometryComponent.h"
#include "donner/svg/core/TextOrientation.h"
#include "donner/svg/resources/FontManager.h"
#include "donner/svg/text/TextBackend.h"
#include "donner/svg/text/TextLayoutParams.h"
#include "donner/svg/text/TextTypes.h"

namespace donner::svg {

/// Internal, frame-owned mapping from authored text entities to one rendered instance's styles.
/// Callers pass it synchronously; layout and draw results retain no reference to this map.
struct TextStyleContext {
  Entity rootEntity = entt::null;  ///< Instance root supplying viewport and root style.
  std::unordered_map<Entity, Entity> entities;  ///< Authored entity to instance style entity.

  /// Find an instance style without falling back to another instance.
  /// @param source Authored span entity. @return Matching style entity, or null when absent.
  Entity styleEntityFor(Entity source) const {
    const auto found = entities.find(source);
    return found == entities.end() ? entt::null : found->second;
  }
};

/// Build the bounded authored-to-occurrence style mapping for one shadow text root.
std::optional<TextStyleContext> BuildShadowTextStyleContext(
    Registry& registry, Entity root, const components::ComputedTextComponent& text,
    std::size_t* remainingWork = nullptr);

/**
 * Shared SVG text engine.
 *
 * Owns the selected text backend and provides layout plus font-related operations while hiding
 * backend selection from callers.
 *
 * Usage:
 * @code
 *   Registry registry;
 *   auto& fontManager = registry.ctx().emplace<FontManager>(registry);
 *   auto& engine = registry.ctx().emplace<TextEngine>(fontManager, registry);
 *   std::vector<TextRun> runs = engine.layout(text, params);
 * @endcode
 */
class TextEngine {
public:
  /// Construct a text engine using the provided font manager and ECS registry.
  TextEngine(FontManager& fontManager, Registry& registry);

  /// Test-only constructor that injects a custom TextBackend.
  TextEngine(FontManager& fontManager, Registry& registry, std::unique_ptr<TextBackend> backend);

  ~TextEngine();

  TextEngine(const TextEngine&) = delete;
  TextEngine& operator=(const TextEngine&) = delete;

  /// Register a single \p face with the engine's font manager.
  void addFontFace(const css::FontFace& face);
  /// Register a batch of \p faces with the engine's font manager.
  void addFontFaces(std::span<const css::FontFace> faces);

  /// Prepare text dependencies for the text root containing \p handle.
  void prepareForElement(EntityHandle handle, ParseWarningSink& warningSink);

  /// The font check for \ref components::ResourceManagerContext::loadResources. It parses with the
  /// `FontManager` of \p registry, which keeps the parsed font for text, and installs one if there
  /// is none. The result must not outlive \p registry.
  static std::function<FontSourceVerdict(const css::FontFaceSource&)> fontSourceCheck(
      Registry& registry);

  /// Synchronize document `@font-face` declarations, load font resources, and ensure `FontManager`
  /// and `TextEngine` (with `FontMetricsProvider`) are installed on \p registry.
  ///
  /// Installs nothing if the application would have to fetch a font while this thread holds write
  /// access to a concurrent document. Font units then resolve without font data until a later call.
  static void ensureDocumentFontsPrepared(Registry& registry);

  /// Install a \ref FontMetricsProvider backed by \p engine onto \p registry's context. The first
  /// one discards the layout that was computed without fonts.
  /// Must be called after `registry.ctx().emplace<TextEngine>(...)` returns so `registry.ctx()`
  /// is never re-entered during `emplace`.
  static void installFontMetricsProvider(Registry& registry, TextEngine& engine);

  /// Adopt pending face resolutions under serialized document access and invalidate only the
  /// text roots whose cached runs used a changed face. A family selection change (default family,
  /// generic mapping or font provider) invalidates every result prepared before it, including
  /// computed shapes, whose `ch` lengths may have measured the replaced face. Call before the
  /// renderer's dirty snapshot.
  std::vector<Entity> refreshFontResources();
  /// Whether changed or pending font resources require another text preparation pass.
  bool needsFontResourceRefresh() const;

  /// Lay out all spans, returning positioned glyph runs.
  std::vector<TextRun> layout(const components::ComputedTextComponent& text,
                              const TextLayoutParams& params);

  /// Number of full text layouts performed by this engine, for CPU-work regression tests.
  [[nodiscard]] std::size_t layoutCallCountForTesting() const { return layoutCallCount_; }

  /// Most face and codepoint coverage answers that font fallback retains for one text element.
  static constexpr std::size_t kMaximumFallbackCoverageEntries = 16384;

  /// Coverage answers that font fallback retained during the most recent layout, for
  /// memory-bound regression tests.
  [[nodiscard]] std::size_t fallbackCoverageEntriesForTesting() const {
    return fallbackCoverageEntries_;
  }

  /// Times the most recent layout read the registered faces' family list for cluster fallback,
  /// for CPU-work regression tests.
  [[nodiscard]] std::size_t declaredFamilyListBuildsForTesting() const {
    return declaredFamilyListBuilds_;
  }

  /// Run candidates examined by paragraph intersections, including binary-search comparisons.
  [[nodiscard]] std::size_t bidiRunCandidatesForTesting() const { return bidiRunCandidates_; }

  /// Set a per-layout allowance for deterministic candidate-admission tests on this engine.
  void setBidiRunCandidateLimitForTesting(std::size_t limit) { bidiRunCandidateLimit_ = limit; }

  /// Lower the variable glyph work that one layout or one font unit measurement may spend, for
  /// limit tests on this engine.
  /// @param limit Work allowance, which cannot exceed \ref fonts::kMaximumGlyphOutlineWork.
  void setVariationWorkLimitForTesting(std::size_t limit) {
    variationWorkLimit_ = std::min(limit, fonts::kMaximumGlyphOutlineWork);
  }

  /// Whether the last layout preserved legacy ordering for unsupported nested length owners.
  [[nodiscard]] bool bidiNestedOwnersPreservedForTesting() const {
    return bidiNestedOwnersPreserved_;
  }

  /// Span bounding-box entries examined while building or answering object-box queries.
  [[nodiscard]] std::size_t objectBoundingBoxSpanVisitsForTesting() const {
    return objectBoundingBoxSpanVisits_;
  }

  /// Count characters and glyphs that an element-image bounds query examined.
  void recordElementBoundsVisits(std::size_t count) { elementBoundsVisits_ += count; }

  /// Characters and glyphs examined by element-image bounds queries, for CPU-work regression tests.
  [[nodiscard]] std::size_t elementBoundsVisitsForTesting() const { return elementBoundsVisits_; }

  /// Resolve a style owner's face and adjusted used size for declaring-element font metrics.
  ResolvedTextFont resolveUsedFont(EntityHandle styleOwner, const Box2d& viewBox,
                                   const FontMetrics& fontMetrics) const;
  /// Resolve the used font for an explicit property set (e.g. a text pseudo-element style).
  ResolvedTextFont resolveUsedFont(const PropertyRegistry& properties, const Box2d& viewBox,
                                   const FontMetrics& fontMetrics) const;

  /// Resolve a style owner's used font as \ref resolveUsedFont does, with the variation
  /// coordinates at which its text is drawn.
  ResolvedTextInstance resolveUsedInstance(EntityHandle styleOwner, const Box2d& viewBox,
                                           const FontMetrics& fontMetrics) const;
  /// Resolve the used font and variation coordinates for an explicit property set.
  ResolvedTextInstance resolveUsedInstance(const PropertyRegistry& properties, const Box2d& viewBox,
                                           const FontMetrics& fontMetrics) const;

  /// Compute full CSS Values 4 `FontMetrics` for \p entity, including font-table-derived units
  /// (`ex`, `cap`, `ch`, `ic`, `lh` and their root `r*` variants).
  /// When \p recordDependencies is true, records \ref components::FontMetricDependenciesComponent
  /// on \p entity so font refreshes invalidate cached shapes, transforms, and sizing.
  FontMetrics resolveEntityFontMetrics(Entity entity, const Box2d& viewBox,
                                       bool recordDependencies = true) const;
  /// Compute full CSS Values 4 `FontMetrics` using an explicit \p properties set (for example a
  /// text pseudo-element's effective font properties) without mutating the registry.
  FontMetrics resolveFontMetricsForProperties(Entity entity, const PropertyRegistry& properties,
                                              const Box2d& viewBox) const;

  /// Return vertical font metrics for \p font.
  FontVMetrics fontVMetrics(FontHandle font) const;
  /// Return the scale factor mapping design units to \p pixelHeight pixels for \p font.
  float scaleForPixelHeight(FontHandle font, float pixelHeight) const;
  /// Return the scale factor mapping one em to \p pixelHeight pixels for \p font.
  float scaleForEmToPixels(FontHandle font, float pixelHeight) const;
  /// Return underline position/thickness for \p font, if available.
  std::optional<UnderlineMetrics> underlineMetrics(FontHandle font) const;
  /// Return strikeout position/thickness for \p font, if available.
  std::optional<UnderlineMetrics> strikeoutMetrics(FontHandle font) const;
  /// Return subscript/superscript offset metrics for \p font, if available.
  std::optional<SubSuperMetrics> subSuperMetrics(FontHandle font) const;
  /// Return the vector outline for \p glyphIndex in \p font at the given \p scale.
  Path glyphOutline(FontHandle font, int glyphIndex, float scale) const;
  /// Extract an outline without changing the shared face's synthesis configuration.
  /// @param font Face whose glyph is extracted.
  /// @param glyphIndex Glyph index in the face.
  /// @param scale Font-unit to pixel scale.
  /// @param allowSyntheticOblique Per-glyph permission to synthesize an oblique outline.
  /// @return The glyph outline, preserving native style and variation axes.
  Path glyphOutline(FontHandle font, int glyphIndex, float scale, bool allowSyntheticOblique) const;
  /// Extract an outline at the effective OpenType variation coordinates.
  Path glyphOutline(FontHandle font, int glyphIndex, float scale, bool allowSyntheticOblique,
                    const FontVariationSettings& variations) const;
  /// Return the requested coordinates that \p font can apply, clamped to its axis ranges. Static
  /// faces return an empty list, so caches can share their glyphs between requests.
  FontVariationSettings appliedFontVariations(FontHandle font,
                                              const FontVariationSettings& requested) const;
  /// Return the glyph's base complexity plus any backend-specific variation decode work.
  std::optional<FontManager::GlyphOutlineComplexity> glyphOutlineComplexity(
      FontHandle font, int glyphIndex, const FontVariationSettings& variations) const;
  /// Return true if \p font only contains bitmap glyphs (e.g. color emoji).
  bool isBitmapOnly(FontHandle font) const;
  /// Return a rasterized bitmap glyph for \p glyphIndex in \p font at the given \p scale.
  std::optional<TextBackend::BitmapGlyph> bitmapGlyph(FontHandle font, int glyphIndex,
                                                      float scale) const;

  /// Query bitmap cost and placement without decoding pixels.
  /// @param font Font to query.
  /// @param glyphIndex Glyph within the font.
  /// @param scale Requested scale.
  std::optional<TextBackend::BitmapGlyphMetrics> bitmapGlyphMetrics(FontHandle font, int glyphIndex,
                                                                    float scale) const;

  /// Decode an admitted bitmap only after revalidating its metadata and RGBA byte cap.
  /// @param font Font to decode.
  /// @param glyphIndex Glyph within the font.
  /// @param scale Requested scale.
  /// @param admitted Metadata whose cost the caller has reserved.
  /// @param maximumRgbaBytes Maximum converted RGBA storage allowed by that reservation.
  std::optional<TextBackend::BitmapGlyph> bitmapGlyph(
      FontHandle font, int glyphIndex, float scale, const TextBackend::BitmapGlyphMetrics& admitted,
      std::size_t maximumRgbaBytes) const;

  /// Actual result of an attempted bounded bitmap decode.
  enum class BitmapGlyphDecodeResult {
    Unavailable,  ///< Exact metadata produced no pixels; scalable geometry remains eligible.
    Decoded,      ///< Exact metadata produced the admitted bitmap pixels.
  };

  /// Record an actual bounded bitmap decode result for geometry selection.
  /// @param metrics Exact metadata revalidated by the attempted decode.
  /// @param result Whether the decoder produced the admitted pixels.
  void recordBitmapGlyphDecodeResult(const TextBackend::BitmapGlyphMetrics& metrics,
                                     BitmapGlyphDecodeResult result);

  /// Return the latest actual decode result for exact metadata, if one was attempted.
  /// @param metrics Exact bitmap metadata to look up.
  /// @return Latest decoder result, or no value before an actual bounded decode.
  std::optional<BitmapGlyphDecodeResult> bitmapGlyphDecodeResult(
      const TextBackend::BitmapGlyphMetrics& metrics) const;

  /// Return the monotonic revision of recorded bitmap decode outcomes.
  /// @return Document-local decode outcome revision.
  std::uint64_t bitmapGlyphDecodeRevision() const;

  /// Measure the `ch` unit in ems for the given font-family cascade.
  std::optional<double> measureChUnitInEm(std::span<const RcString> fontFamilies,
                                          Entity geometryOwner = entt::null);

  /// Resolve per-span layout-affecting style state on a computed text tree.
  void resolvePerSpanLayoutStyles(EntityHandle textRootHandle,
                                  components::ComputedTextComponent& text,
                                  const TextStyleContext* styleContext = nullptr) const;

  /// Ensure cached text geometry exists for the text root containing \p handle.
  const components::ComputedTextGeometryComponent& ensureComputedTextGeometryComponent(
      EntityHandle handle) const;

  /// A placed glyph outline paired with the source element that produced it.
  struct GlyphOutline {
    Path path;                         ///< Glyph outline in text-element local coordinates.
    Entity sourceEntity = entt::null;  ///< Span source entity (text/tspan) that owns this glyph.
    std::size_t run = 0;               ///< Layout run (one per text span) that placed the glyph.
    bool startsTextChunk = false;      ///< Whether a text chunk of its run starts here.
  };

  /// Visibility-independent reference geometry in text-root local coordinates.
  struct ReferenceGeometry {
    std::optional<Box2d> objectBounds;   ///< Full glyph-cell union, including hidden glyphs.
    std::vector<GlyphOutline> outlines;  ///< Optional source-tagged outlines for stroke bounds.
    std::vector<FontFaceDependency> fontDependencies;  ///< Faces consulted by this query.
  };

  /// Internal rendering query for horizontal reference geometry without a painted-ink cache.
  /// @internal
  /// Vertical glyph-cell geometry is unsupported and explicitly refused.
  /// @param handle Text content subtree to include.
  /// @param includeOutlines Whether stroke-reference outlines are required.
  /// @param remainingWork Shared input, decode and geometry work allowance; zeroed on refusal.
  /// @return Empty optional on refusal, otherwise the admitted geometry (which can be empty).
  std::optional<ReferenceGeometry> referenceGeometry(
      EntityHandle handle, bool includeOutlines, std::size_t& remainingWork,
      const TextStyleContext* styleContext = nullptr) const;

  /// Return glyph outlines for the text subtree rooted at \p handle.
  std::vector<Path> computedGlyphPaths(EntityHandle handle) const;

  /// Include the scalable contours behind intrinsic images for clip-path construction.
  /// @param handle Text subtree whose glyphs define the clip.
  /// @return Placed paths in text-local coordinates, excluding bitmap-only faces.
  std::vector<Path> computedClipGlyphPaths(EntityHandle handle) const;

  /// Return glyph outlines paired with their source entities for the subtree rooted at \p handle.
  /// The paint that colored each glyph lives on its source entity's computed style; callers that
  /// must preserve per-span paint (e.g. text-to-outlines) resolve style from `sourceEntity`.
  std::vector<GlyphOutline> computedGlyphOutlines(EntityHandle handle) const;

  /// Return the ink bounds for the text subtree rooted at \p handle.
  Box2d computedInkBounds(EntityHandle handle) const;

  /// Return occurrence-specific ink bounds using the styles inherited by one shadow instance.
  /// @param handle Authored text subtree to measure.
  /// @param styleContext Authored-to-occurrence style mapping for the rendered instance.
  Box2d computedInkBounds(EntityHandle handle, const TextStyleContext& styleContext) const;

  /// Compute transient character and frame geometry for one styled shadow occurrence.
  components::ComputedTextGeometryComponent occurrenceGeometry(EntityHandle handle,
                                                               const TextStyleContext& styleContext,
                                                               bool retainOutlines = false) const;

  /// Return the object bounding box for the text subtree rooted at \p handle.
  Box2d computedObjectBoundingBox(EntityHandle handle) const;

  /**
   * @brief The root \ref xml_text element that \p handle takes part in, if any.
   *
   * Every geometry query here resolves through the text root and requires one to exist. Element
   * types that carry text components without always being text content, notably \ref xml_a, reach
   * those queries from outside any text element, so callers test this first.
   *
   * @param handle The element to resolve.
   * @return The root text entity, or `entt::null` when \p handle is not inside a text element.
   */
  Entity textRootEntity(EntityHandle handle) const;

  /// Return the number of addressable characters for the text subtree rooted at \p handle.
  long getNumberOfChars(EntityHandle handle) const;

  /// Return the computed text length for the text subtree rooted at \p handle.
  double getComputedTextLength(EntityHandle handle) const;

  /// Return the substring length for the text subtree rooted at \p handle, clamping the range to
  /// the last character, or `std::nullopt` when \p charnum is not less than the character count.
  std::optional<double> getSubStringLength(EntityHandle handle, std::size_t charnum,
                                           std::size_t nchars) const;

  /// Return the start position of a character for the text subtree rooted at \p handle, or
  /// `std::nullopt` when \p charnum is out of range.
  std::optional<Vector2d> getStartPositionOfChar(EntityHandle handle, std::size_t charnum) const;

  /// Return the end position of a character for the text subtree rooted at \p handle, or
  /// `std::nullopt` when \p charnum is out of range.
  std::optional<Vector2d> getEndPositionOfChar(EntityHandle handle, std::size_t charnum) const;

  /// Return the extent of a character for the text subtree rooted at \p handle, or
  /// `std::nullopt` when \p charnum is out of range.
  std::optional<Box2d> getExtentOfChar(EntityHandle handle, std::size_t charnum) const;

  /// Return the rotation of a character for the text subtree rooted at \p handle, or
  /// `std::nullopt` when \p charnum is out of range.
  std::optional<double> getRotationOfChar(EntityHandle handle, std::size_t charnum) const;

  /// Return the character index at the given point for the text subtree rooted at \p handle.
  long getCharNumAtPosition(EntityHandle handle, const Vector2d& point) const;

  /// Cached per-face relative unit ratios (`ex`, `cap`, `ch`, `ic`, normal `lh`).
  struct CachedFaceUnits {
    double exInEm = 0.5;        ///< `1ex / 1em`.
    double capInEm = 0.7;       ///< `1cap / 1em`.
    double chInEm = 0.5;        ///< `1ch / 1em`.
    double icInEm = 1.0;        ///< `1ic / 1em`.
    double normalLhInEm = 1.2;  ///< Normal line-height / `1em`.
  };

  /// Most face unit ratios to retain. The cache starts again when it is full, so memory does not
  /// grow with the number of sizes and variable font instances.
  static constexpr std::size_t kMaximumCachedFaceUnits = 1024;

  /// Look up or populate cached face unit ratios for a resolved font at a quantized size.
  ///
  /// `ch` and `ic` are advances of the requested variable font instance, along the writing mode and
  /// in the given orientation. Horizontal text ignores the orientation. The other ratios come from
  /// font-wide metrics, which stay at the default instance. A glyph that exceeds the variation work
  /// allowance of a layout is measured at the default instance.
  CachedFaceUnits cachedFaceUnits(FontHandle font, float shapeSize, double fontSizePx,
                                  bool vertical, TextOrientation orientation,
                                  const FontVariationSettings& variations) const;

  /// Face unit ratios that the cache holds, for memory-bound regression tests.
  [[nodiscard]] std::size_t cachedFaceUnitsCountForTesting() const {
    LockGuard lock(faceUnitsCacheMutex_);
    return faceUnitsCache_.size();
  }

private:
  std::vector<TextRun> layoutWithResourceStatus(const components::ComputedTextComponent& text,
                                                const TextLayoutParams& params,
                                                bool& resourceRejected);
  /// Face, quantized size, direction and orientation, with the coordinates that the face applies.
  struct FaceUnitsKey {
    uint64_t face = 0;
    TextOrientation orientation = TextOrientation::Mixed;
    FontVariationSettings applied;

    bool operator==(const FaceUnitsKey& other) const = default;
  };
  struct FaceUnitsKeyHash {
    std::size_t operator()(const FaceUnitsKey& key) const {
      return static_cast<std::size_t>(
          (key.applied.digest() ^ key.face ^ (static_cast<uint64_t>(key.orientation) << 62)) *
          1099511628211ull);
    }
  };

  /// Advance of one character in ems at \p variations, or \p fallback when the face lacks it.
  double measureAdvanceInEm(FontHandle font, float shapeSize, std::string_view utf8, bool vertical,
                            TextOrientation orientation, const FontVariationSettings& variations,
                            double fallback) const;

  FontManager& fontManager_;
  Registry& registry_;
  std::unique_ptr<TextBackend> backend_;
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
  size_t registeredFontFaceCount_ = 0;
  uint64_t observedFontResourceRevision_;
  uint64_t observedHostFontKey_ = 0;
  std::size_t layoutCallCount_ = 0;
  std::size_t fallbackCoverageEntries_ = 0;
  std::size_t declaredFamilyListBuilds_ = 0;
  std::size_t bidiRunCandidates_ = 0;
  std::optional<std::size_t> bidiRunCandidateLimit_;
  std::size_t variationWorkLimit_ = fonts::kMaximumGlyphOutlineWork;
  bool bidiNestedOwnersPreserved_ = false;
  mutable std::size_t objectBoundingBoxSpanVisits_ = 0;
  std::size_t elementBoundsVisits_ = 0;
  mutable Mutex faceUnitsCacheMutex_;
  mutable std::unordered_map<FaceUnitsKey, CachedFaceUnits, FaceUnitsKeyHash> faceUnitsCache_;
};

}  // namespace donner::svg
